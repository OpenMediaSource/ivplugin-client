#include "imageplugin_client.h"

#include "imageplugin/ai.h"
#include "imageplugin/configs.h"
#include "imageplugin/host.h"
#include "imageplugin/types.h"
#include "ivplugin_log.h"
#include "plugin_format.h"
#include "plugin_manifest.h"
#include <imageplugin/wire_ext.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#elif defined(__APPLE__)
#  include <climits>
#  include <cstdint>
#  include <mach-o/dyld.h>
#  include <stdlib.h>
#else
#  include <unistd.h>
#endif

namespace Application
{
    namespace Plugins
    {
        struct PluginHostState
        {
            // Discovery/configuration fields are immutable after publication.
            std::string id;
            std::string modulePath;
            std::string sandboxPath;
            int32_t priority = 0;
            std::map<uint32_t, int32_t> opPriority;
            bool configured = false;
            std::string configError;

            // Runtime metadata is atomic so menu queries never queue behind a
            // blocked sandbox round trip.
            std::atomic<bool> available{ false };
            std::atomic<uint32_t> capabilities{ 0 };
            std::atomic<uint32_t> childPid{ 0 };
            std::atomic<bool> retiring{ false };

            // Last performance snapshot that parsed, and the moment it did.
            // Guarded separately from invokeMutex so a panel never waits on a
            // sandbox round trip to read what it already has.
            std::mutex perfMutex;
            PluginPerfSnapshot perfSnapshot;

            // Protected by lifecycleMutex. `host` and process creation belong
            // to the same lifecycle, while invokeMutex serializes calls on it.
            std::mutex lifecycleMutex;
            int64_t nextRetryMs = 0;

            std::mutex infoMutex;
            std::string error;
            std::string pluginName;
            std::string pluginVersion;
            uint32_t protocolVersion = 0;
            uint32_t abiVersion = 0;

            std::mutex invokeMutex;
            std::shared_mutex handleMutex;
            IvpHost* host = nullptr;

            // 1 = supported, -1 = known failure for this sandbox instance.
            std::mutex supportMutex;
            std::map<uint64_t, int8_t> convertPairs;

            // Only one thread tears a host down; the others wait for it so a
            // reload/shutdown never returns while a stale sandbox is alive.
            std::mutex retireMutex;
            std::condition_variable retireCv;
            bool retireInProgress = false;
        };

        struct ImagePluginClientState
        {
            ImagePluginClient* owner = nullptr;
            std::mutex initMutex;
            bool discovered = false;

            std::mutex hostsMutex;
            std::vector<std::shared_ptr<PluginHostState>> hosts;
            std::set<std::string> publishedIds;

            std::mutex errorMutex;
            std::string error;
        };

        void PublishHost(ImagePluginClientState* clientState,
            const std::shared_ptr<PluginHostState>& host);

        namespace
        {
#ifdef _WIN32
            const char* kPluginFileName = "imagegl_plugin.dll";
            const char* kSandboxFileName = "ivplugin-host.exe";
#elif defined(__APPLE__)
            const char* kPluginFileName = "libimagegl_plugin.dylib";
            const char* kSandboxFileName = "ivplugin-host";
#else
            const char* kPluginFileName = "libimagegl_plugin.so";
            const char* kSandboxFileName = "ivplugin-host";
#endif

            const int64_t kRetryThrottleMs = 2000;

            // Guards the process-wide plugin registry: the UI snapshots it every
            // frame while workers republish entries after a load or reload.
            std::mutex& RegistryMutex()
            {
                static std::mutex mutex;
                return mutex;
            }

            std::string ExecutableDir()
            {
#ifdef _WIN32
                char buffer[MAX_PATH] = {};
                DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
                std::string path(buffer, length);
#elif defined(__APPLE__)
                uint32_t size = 0;
                _NSGetExecutablePath(nullptr, &size);
                std::vector<char> raw(size > 0 ? size : PATH_MAX);
                std::string path;
                if (size > 0 && _NSGetExecutablePath(raw.data(), &size) == 0 &&
                    raw[0] != '\0')
                {
                    char resolved[PATH_MAX] = {};
                    if (realpath(raw.data(), resolved) != nullptr)
                        path = resolved;
                    else
                        path = raw.data();
                }
#else
                char buffer[4096] = {};
                ssize_t length = readlink("/proc/self/exe", buffer,
                    sizeof(buffer) - 1);
                std::string path = length > 0 ? std::string(buffer, length)
                    : std::string();
#endif
                const size_t slash = path.find_last_of("\\/");
                if (slash == std::string::npos)
                    return ".";
                return path.substr(0, slash);
            }

            bool FileExists(const std::string& path)
            {
                std::ifstream file(path, std::ios::binary);
                return file.good();
            }

            std::string EnvOrEmpty(const char* name)
            {
                const char* value = std::getenv(name);
                return value != nullptr ? std::string(value) : std::string();
            }

            std::string JoinPath(const std::string& a, const std::string& b)
            {
                if (a.empty())
                    return b;
                if (b.empty())
                    return a;
                const char last = a.back();
                if (last == '/' || last == '\\')
                    return a + b;
                return a + "/" + b;
            }

            std::string ResolveAgainstExe(const std::string& value,
                const std::string& exeDir)
            {
                if (value.empty())
                    return std::string();
                std::filesystem::path path(value);
                if (!path.is_absolute())
                    path = std::filesystem::path(exeDir) / path;
                return path.lexically_normal().string();
            }

            struct PluginDiscoveryLayout
            {
                std::string exeDir;
                std::string pluginRoot;
                bool externalPlugins = false;
            };

            // A macOS .app keeps the sandbox in Contents/MacOS, but plugins
            // must live outside the signed bundle. Resolve plugin assets from
            // the directory containing the .app, while sandbox paths keep
            // using the executable directory. External plugin assets are
            // always searched before legacy in-bundle locations.
            PluginDiscoveryLayout ResolveDiscoveryLayout(
                const std::string& exeDir)
            {
                PluginDiscoveryLayout layout;
                layout.exeDir = exeDir;
                layout.pluginRoot = exeDir;
#ifdef __APPLE__
                const std::filesystem::path dir(exeDir);
                if (dir.filename() == "MacOS")
                {
                    const std::filesystem::path contents = dir.parent_path();
                    if (contents.filename() == "Contents")
                    {
                        const std::filesystem::path bundle =
                            contents.parent_path();
                        if (bundle.extension() == ".app")
                        {
                            const std::filesystem::path parent =
                                bundle.parent_path();
                            if (!parent.empty())
                            {
                                layout.pluginRoot =
                                    parent.lexically_normal().string();
                                layout.externalPlugins =
                                    layout.pluginRoot != exeDir;
                            }
                        }
                    }
                }
#endif
                return layout;
            }

            int64_t NowMs()
            {
                return std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
            }

            uint32_t CapabilityBit(uint32_t opcode)
            {
                if (opcode == 0 || opcode > 31)
                    return 0;
                return 1u << (opcode - 1);
            }

            bool HasCapability(uint32_t capabilities, uint32_t opcode)
            {
                const uint32_t bit = CapabilityBit(opcode);
                return bit != 0 && (capabilities & bit) != 0;
            }

            int32_t EffectivePriority(const PluginHostState& host, uint32_t opcode)
            {
                if (opcode != 0)
                {
                    const std::map<uint32_t, int32_t>::const_iterator it =
                        host.opPriority.find(opcode);
                    if (it != host.opPriority.end())
                        return it->second;
                }
                return host.priority;
            }

            std::shared_ptr<PluginHostState> MakeHostState(const std::string& id,
                const std::string& modulePath, const std::string& sandboxPath,
                int32_t priority,
                const std::map<uint32_t, int32_t>& opPriority,
                const std::string& configError)
            {
                std::shared_ptr<PluginHostState> host =
                    std::make_shared<PluginHostState>();
                host->id = id;
                host->modulePath = modulePath;
                host->sandboxPath = sandboxPath;
                host->priority = priority;
                host->opPriority = opPriority;
                host->configured = configError.empty();
                host->configError = configError;
                if (!configError.empty())
                    host->error = configError;
                return host;
            }

            std::string ReadHostError(PluginHostState& host)
            {
                std::lock_guard<std::mutex> lock(host.infoMutex);
                return host.error;
            }

            void SetHostError(const std::shared_ptr<PluginHostState>& host,
                const std::string& error)
            {
                if (host == nullptr)
                    return;
                std::lock_guard<std::mutex> lock(host->infoMutex);
                host->error = error;
            }

            void SetClientError(ImagePluginClientState* state,
                const std::string& error)
            {
                if (state == nullptr)
                    return;
                std::lock_guard<std::mutex> lock(state->errorMutex);
                state->error = error;
            }

            void ClearClientError(ImagePluginClientState* state)
            {
                if (state == nullptr)
                    return;
                std::lock_guard<std::mutex> lock(state->errorMutex);
                state->error.clear();
            }

            void AppendReason(std::string& reasons, const std::string& text)
            {
                if (text.empty())
                    return;
                if (!reasons.empty())
                    reasons += "; ";
                reasons += text;
            }

            void CancelHost(const std::shared_ptr<PluginHostState>& state)
            {
                if (state == nullptr)
                    return;
                std::shared_lock<std::shared_mutex> handleLock(state->handleMutex);
                if (state->host != nullptr)
                    ivp_host_cancel_current(state->host);
            }

            // Destroy one sandbox without touching the discovery configuration.
            // `throttle` records the retry cooldown for a transport failure.
            void RetireHost(const std::shared_ptr<PluginHostState>& host,
                bool throttle)
            {
                if (host == nullptr)
                    return;
                {
                    std::unique_lock<std::mutex> retireLock(host->retireMutex);
                    if (host->retireInProgress)
                    {
                        host->retireCv.wait(retireLock,
                            [&host]() { return !host->retireInProgress; });
                        return;
                    }
                    host->retireInProgress = true;
                    host->retiring.store(true);
                }

                // Wake a blocked invoke first, then wait for its invokeMutex.
                // StopHost() waits for the child, so it must run without an
                // active invoke holding the handle lock.
                CancelHost(host);
                {
                    std::lock_guard<std::mutex> lifecycleLock(
                        host->lifecycleMutex);
                    std::lock_guard<std::mutex> invokeLock(host->invokeMutex);
                    {
                        std::unique_lock<std::shared_mutex> handleLock(
                            host->handleMutex);
                        if (host->host != nullptr)
                        {
                            ivp_host_shutdown(host->host);
                            ivp_host_destroy(host->host);
                            host->host = nullptr;
                        }
                    }
                    host->available.store(false);
                    host->capabilities.store(0);
                    host->childPid.store(0);
                    host->nextRetryMs = throttle ? NowMs() + kRetryThrottleMs : 0;
                }
                if (throttle)
                {
                    std::lock_guard<std::mutex> infoLock(host->infoMutex);
                    if (host->error.empty())
                        host->error = "image plugin sandbox exited";
                }

                {
                    std::lock_guard<std::mutex> retireLock(host->retireMutex);
                    host->retireInProgress = false;
                    host->retiring.store(false);
                }
                host->retireCv.notify_all();
            }

            bool EnsureHost(const std::shared_ptr<PluginHostState>& host)
            {
                if (host == nullptr || !host->configured)
                    return false;
                std::lock_guard<std::mutex> lifecycleLock(host->lifecycleMutex);
                if (host->retiring.load())
                    return false;
                if (host->host != nullptr)
                    return true;
                if (!host->configError.empty())
                    return false;

                const int64_t now = NowMs();
                if (now < host->nextRetryMs)
                    return false;

                if (!FileExists(host->modulePath))
                {
                    host->nextRetryMs = now + kRetryThrottleMs;
                    const std::string message =
                        "image plugin not found: " + host->modulePath;
                    SetHostError(host, message);
                    LOGE("image plugin: %s not found", host->modulePath.c_str());
                    return false;
                }
                if (!FileExists(host->sandboxPath))
                {
                    host->nextRetryMs = now + kRetryThrottleMs;
                    const std::string message =
                        "ivplugin-host not found: " + host->sandboxPath;
                    SetHostError(host, message);
                    LOGE("image plugin: sandbox %s not found",
                        host->sandboxPath.c_str());
                    return false;
                }

                IvpHostOptions options{};
                options.struct_size = sizeof(options);
                options.helper_executable = host->sandboxPath.c_str();
                options.plugin_path = host->modulePath.c_str();
                options.connect_timeout_ms = 5000;
                options.invoke_timeout_ms = 120000;
                options.max_payload_bytes = 0;
                options.flags = 0;

                IvpHost* created = nullptr;
                IvpStatus status = ivp_host_create(&options, &created);
                if (status != IVP_STATUS_OK || created == nullptr)
                {
                    host->nextRetryMs = now + kRetryThrottleMs;
                    const std::string message =
                        "failed to start image plugin sandbox (" +
                        std::to_string(static_cast<int>(status)) + ") for " +
                        host->modulePath;
                    SetHostError(host, message);
                    LOGE("image plugin: sandbox failed to start (%d) for %s",
                        static_cast<int>(status), host->modulePath.c_str());
                    return false;
                }

                IvpHostInfo info{};
                info.struct_size = sizeof(info);
                if (ivp_host_info(created, &info) != IVP_STATUS_OK)
                {
                    ivp_host_destroy(created);
                    host->nextRetryMs = now + kRetryThrottleMs;
                    const std::string message =
                        "failed to query image plugin: " + host->modulePath;
                    SetHostError(host, message);
                    LOGE("image plugin: no info block from %s",
                        host->modulePath.c_str());
                    return false;
                }

                {
                    std::lock_guard<std::mutex> infoLock(host->infoMutex);
                    host->error.clear();
                    host->pluginName = info.plugin_name;
                    host->pluginVersion = info.plugin_version;
                    host->protocolVersion = info.protocol_version;
                    host->abiVersion = info.plugin_abi_version;
                }
                {
                    std::unique_lock<std::shared_mutex> handleLock(
                        host->handleMutex);
                    host->host = created;
                }
                host->capabilities.store(info.capabilities);
                host->childPid.store(info.child_pid);
                host->available.store(true);
                host->nextRetryMs = 0;
                LOGI("image plugin [%s]: loaded %s (caps 0x%08x)",
                    host->id.c_str(), host->modulePath.c_str(),
                    info.capabilities);
                return true;
            }

            int ScalePresetIndex(const std::string& preset)
            {
                if (preset == "off") return IVP_SCALE_PRESET_OFF;
                if (preset == "hq-a") return IVP_SCALE_PRESET_HQ_A;
                if (preset == "hq-b") return IVP_SCALE_PRESET_HQ_B;
                if (preset == "hq-c") return IVP_SCALE_PRESET_HQ_C;
                if (preset == "hq-d") return IVP_SCALE_PRESET_HQ_D;
                if (preset == "fast-a") return IVP_SCALE_PRESET_FAST_A;
                if (preset == "fast-b") return IVP_SCALE_PRESET_FAST_B;
                if (preset == "fast-c") return IVP_SCALE_PRESET_FAST_C;
                if (preset == "fast-d") return IVP_SCALE_PRESET_FAST_D;
                return IVP_SCALE_PRESET_HQ_A;
            }

            bool FillBuffer(IvpHostBuffer& buffer, uint32_t role,
                const void* in, void* out, size_t bytes, int width, int height,
                uint32_t format, size_t stride, int channels = 0)
            {
                if (width <= 0 || height <= 0 || bytes == 0)
                    return false;
                // Formats outside the IVP_FORMAT_* table (raw HDR samples) have
                // no derivable channel count, so callers pass it explicitly.
                if (channels <= 0)
                    channels = IvpChannelsForFormat(format);
                std::memset(&buffer, 0, sizeof(buffer));
                buffer.struct_size = sizeof(buffer);
                buffer.desc.struct_size = sizeof(IvpBufferDesc);
                buffer.desc.role = role;
                buffer.desc.format = format;
                buffer.desc.width = width;
                buffer.desc.height = height;
                buffer.desc.channels = channels;
                buffer.desc.stride = stride;
                buffer.desc.size = static_cast<uint64_t>(bytes);
                buffer.input = role == IVP_ROLE_INPUT ? in : nullptr;
                buffer.output = role == IVP_ROLE_OUTPUT ? out : nullptr;
                return true;
            }

            bool FillRgbaBuffer(IvpHostBuffer& buffer, uint32_t role,
                const unsigned char* data, int width, int height)
            {
                if (width <= 0 || height <= 0)
                    return false;
                const size_t stride = static_cast<size_t>(width) * 4u;
                const size_t bytes = stride * static_cast<size_t>(height);
                return FillBuffer(buffer, role,
                    role == IVP_ROLE_INPUT ? data : nullptr,
                    role == IVP_ROLE_OUTPUT
                        ? const_cast<unsigned char*>(data) : nullptr,
                    bytes, width, height, IVP_FORMAT_RGBA8, stride);
            }

            uint64_t FormatPairKey(uint32_t src, uint32_t dst)
            {
                return (static_cast<uint64_t>(src) << 32) |
                    static_cast<uint64_t>(dst);
            }

            // Fixed-size manifest strings are NUL-terminated, but a peer may
            // fill the array without one: stop at whichever comes first.
            std::string FixedString(const char* text, size_t capacity)
            {
                size_t length = 0;
                while (length < capacity && text[length] != '\0')
                    ++length;
                return std::string(text, length);
            }

            // AI ops take the same config struct whatever the opcode is, so one
            // filler covers super-resolution, restore and denoise.
            void FillAiConfig(IvpAiConfig& config, const AiParams& params)
            {
                std::memset(&config, 0, sizeof(config));
                config.struct_size = sizeof(config);
                config.enabled = 1;
                config.backend = params.backend;
                config.scale = params.scale;
                // Tiling is the caller's: the plugin must not second-guess a
                // tile edge that a job already committed to.
                config.tile_size = 0;
                config.overlap = params.overlap;
                config.max_vram_mb = params.maxVramMb;
                config.precision = params.precision;
                config.warmup = params.warmup ? 1 : 0;
                const size_t idBytes = params.modelId.size() < IVP_AI_MODEL_ID_MAX - 1
                    ? params.modelId.size() : static_cast<size_t>(IVP_AI_MODEL_ID_MAX - 1);
                std::memcpy(config.model_id, params.modelId.data(), idBytes);
                config.model_id[idBytes] = '\0';
            }

            // A host dropped by a transport failure cannot work again
            // (shutdownDone is sticky in the host runtime). Retire it so the
            // next operation respawns a fresh sandbox instead of returning
            // transport errors until the app restarts.
            bool InvokeHost(ImagePluginClientState* clientState,
                const std::shared_ptr<PluginHostState>& hostState,
                IvpInvokeCall& call, IvpInvokeResult& result,
                std::string& error)
            {
                if (clientState == nullptr || hostState == nullptr)
                {
                    error = "image plugin is not available";
                    return false;
                }

                std::unique_lock<std::mutex> invokeLock(hostState->invokeMutex);
                if (hostState->retiring.load())
                {
                    error = "image plugin is restarting";
                    return false;
                }

                IvpStatus status = IVP_STATUS_IO_ERROR;
                {
                    std::shared_lock<std::shared_mutex> handleLock(
                        hostState->handleMutex);
                    if (hostState->host == nullptr)
                    {
                        error = ReadHostError(*hostState);
                        if (error.empty())
                            error = "image plugin is not available";
                        return false;
                    }
                    status = ivp_host_invoke(hostState->host, &call, &result);
                }

                if (status != IVP_STATUS_OK)
                {
                    if (status == IVP_STATUS_TIMEOUT ||
                        status == IVP_STATUS_IO_ERROR ||
                        status == IVP_STATUS_PROTOCOL_ERROR)
                    {
                        const bool timedOut = status == IVP_STATUS_TIMEOUT;
                        error = timedOut ? "image plugin timed out"
                            : "image plugin sandbox exited";
                        invokeLock.unlock();
                        SetHostError(hostState, error);
                        RetireHost(hostState, true);
                        SetClientError(clientState, error);
                        PublishHost(clientState, hostState);
                        return false;
                    }
                    error = "plugin transport error (" +
                        std::to_string(static_cast<int>(status)) + ")";
                    SetClientError(clientState, error);
                    return false;
                }
                if (result.plugin_status != IVP_STATUS_OK)
                {
                    error = result.error_text[0] != '\0'
                        ? std::string(result.error_text)
                        : std::string("plugin operation failed");
                    SetClientError(clientState, error);
                    return false;
                }
                ClearClientError(clientState);
                return true;
            }

            // Shared tail of every op: build the call from the already-filled
            // buffers and hand it to the selected sandbox.
            bool InvokeOp(ImagePluginClientState* clientState,
                const std::shared_ptr<PluginHostState>& hostState,
                uint32_t opcode, uint32_t configKind, const void* config,
                size_t configSize, IvpHostBuffer* buffers, uint32_t timeoutMs,
                std::string& error, uint32_t bufferCount = 2)
            {
                IvpInvokeCall call{};
                call.struct_size = sizeof(call);
                call.opcode = opcode;
                call.config_kind = configKind;
                call.config_size = configSize;
                call.config = config;
                call.buffer_count = bufferCount;
                call.buffers = buffers;
                call.timeout_ms = timeoutMs;

                IvpInvokeResult result{};
                result.struct_size = sizeof(result);
                return InvokeHost(clientState, hostState, call, result, error);
            }

            std::vector<std::shared_ptr<PluginHostState>> SnapshotHosts(
                ImagePluginClientState* state)
            {
                if (state == nullptr)
                    return std::vector<std::shared_ptr<PluginHostState>>();
                std::lock_guard<std::mutex> lock(state->hostsMutex);
                return state->hosts;
            }

            std::vector<std::shared_ptr<PluginHostState>> BuildManifestHosts(
                const std::string& manifestPath,
                const std::string& pluginBaseDir,
                const std::string& exeDir)
            {
                std::vector<std::shared_ptr<PluginHostState>> hosts;
                std::string defaultSandbox =
                    JoinPath(exeDir, kSandboxFileName);
                const std::string sandboxOverride =
                    EnvOrEmpty("IMAGEVIEWER_PLUGIN_SANDBOX");
                if (!sandboxOverride.empty())
                {
                    defaultSandbox =
                        ResolveAgainstExe(sandboxOverride, exeDir);
                }

                std::vector<PluginManifestEntry> entries;
                std::vector<PluginManifestIssue> issues;
                std::string parseError;
                if (!ParsePluginManifest(manifestPath, pluginBaseDir, exeDir,
                        entries, issues, parseError))
                {
                    hosts.push_back(MakeHostState("plugins.conf", manifestPath,
                        defaultSandbox, std::numeric_limits<int32_t>::min(),
                        std::map<uint32_t, int32_t>(),
                        parseError.empty() ? "failed to read plugin manifest"
                            : parseError));
                    LOGE("image plugin manifest: %s", parseError.c_str());
                    return hosts;
                }

                for (const PluginManifestEntry& entry : entries)
                {
                    std::string sandbox = entry.sandboxPath.empty()
                        ? defaultSandbox : entry.sandboxPath;
                    if (!sandboxOverride.empty())
                        sandbox = defaultSandbox;
                    std::string configError = entry.error;
                    if (configError == "missing path=")
                    {
                        configError = "plugin '" + entry.id +
                            "' is missing path= in " + manifestPath;
                    }
                    hosts.push_back(MakeHostState(entry.id,
                        entry.modulePath, sandbox, entry.priority,
                        entry.opPriority, configError));
                }

                const std::string pluginOverride =
                    EnvOrEmpty("IMAGEVIEWER_PLUGIN_DLL");
                if (!pluginOverride.empty())
                {
                    const std::string resolvedPlugin =
                        ResolveAgainstExe(pluginOverride, exeDir);
                    std::shared_ptr<PluginHostState> imagegl;
                    for (const std::shared_ptr<PluginHostState>& host : hosts)
                    {
                        if (host->id == "imagegl")
                        {
                            imagegl = host;
                            break;
                        }
                    }
                    if (imagegl != nullptr)
                    {
                        imagegl->modulePath = resolvedPlugin;
                        if (!imagegl->configured &&
                            imagegl->configError.find("missing path=") !=
                            std::string::npos)
                        {
                            imagegl->configError.clear();
                            imagegl->configured = true;
                            SetHostError(imagegl, std::string());
                        }
                    }
                    else
                    {
                        hosts.push_back(MakeHostState("imagegl",
                            resolvedPlugin, defaultSandbox, 0,
                            std::map<uint32_t, int32_t>(), std::string()));
                    }
                }

                if (entries.empty() && issues.empty())
                {
                    hosts.push_back(MakeHostState("plugins.conf", manifestPath,
                        defaultSandbox, std::numeric_limits<int32_t>::min(),
                        std::map<uint32_t, int32_t>(),
                        "plugin manifest has no plugins: " + manifestPath));
                }
                else if (!issues.empty())
                {
                    std::string combined;
                    for (const PluginManifestIssue& issue : issues)
                    {
                        AppendReason(combined, (issue.id.empty() ? std::string()
                            : issue.id + ": ") + issue.message);
                        LOGE("image plugin manifest [%s]: %s",
                            issue.id.c_str(), issue.message.c_str());
                    }
                    hosts.push_back(MakeHostState("plugins.conf", manifestPath,
                        defaultSandbox, std::numeric_limits<int32_t>::min(),
                        std::map<uint32_t, int32_t>(), combined));
                }
                return hosts;
            }

            void AppendPluginCandidates(const std::string& root,
                bool includeNested, std::vector<std::string>& candidates)
            {
                candidates.push_back(
                    JoinPath(JoinPath(root, "plugins/imagegl"), kPluginFileName));
                candidates.push_back(
                    JoinPath(JoinPath(root, "plugins"), kPluginFileName));
                candidates.push_back(JoinPath(root, kPluginFileName));

                if (!includeNested)
                    return;

                // <exe>/<bundle-dir>/plugins/imagegl/imagegl_plugin.dll
                std::error_code ec;
                for (std::filesystem::directory_iterator it(root, ec), end;
                    !ec && it != end; it.increment(ec))
                {
                    std::error_code typeError;
                    if (!it->is_directory(typeError) || typeError)
                        continue;
                    candidates.push_back(JoinPath(
                        JoinPath(it->path().string(), "plugins/imagegl"),
                        kPluginFileName));
                }
            }

            std::string JoinForLog(const std::vector<std::string>& paths)
            {
                if (paths.empty())
                    return "(none)";
                std::string joined;
                for (const std::string& path : paths)
                {
                    if (!joined.empty())
                        joined += ", ";
                    joined += path;
                }
                return joined;
            }

            std::vector<std::shared_ptr<PluginHostState>> BuildLegacyHosts(
                const PluginDiscoveryLayout& layout)
            {
                const std::string& exeDir = layout.exeDir;
                std::vector<std::shared_ptr<PluginHostState>> hosts;
                std::string sandbox = EnvOrEmpty("IMAGEVIEWER_PLUGIN_SANDBOX");
                if (sandbox.empty())
                    sandbox = JoinPath(exeDir, kSandboxFileName);
                else
                    sandbox = ResolveAgainstExe(sandbox, exeDir);

                std::string plugin = EnvOrEmpty("IMAGEVIEWER_PLUGIN_DLL");
                std::vector<std::string> candidates;
                if (!plugin.empty())
                {
                    plugin = ResolveAgainstExe(plugin, exeDir);
                }
                else
                {
                    const std::string dir = EnvOrEmpty("IMAGEVIEWER_PLUGIN_DIR");
                    if (!dir.empty())
                    {
                        plugin = JoinPath(dir, kPluginFileName);
                        candidates.push_back(plugin);
                    }
                    else
                    {
                        if (layout.externalPlugins)
                            AppendPluginCandidates(layout.pluginRoot, false,
                                candidates);
                        AppendPluginCandidates(exeDir, true, candidates);
                        for (const std::string& candidate : candidates)
                        {
                            if (FileExists(candidate))
                            {
                                plugin = candidate;
                                break;
                            }
                        }
                    }
                }

                if (plugin.empty())
                {
                    const std::string searched = JoinForLog(candidates);
                    LOGE("image plugin: %s not found (searched: %s)",
                        kPluginFileName, searched.c_str());
                    hosts.push_back(MakeHostState("imagegl", std::string(),
                        sandbox, 0, std::map<uint32_t, int32_t>(),
                        "image plugin not found (searched: " + searched + ")"));
                    return hosts;
                }

                hosts.push_back(MakeHostState("imagegl", plugin, sandbox, 0,
                    std::map<uint32_t, int32_t>(), std::string()));
                return hosts;
            }

            std::vector<std::shared_ptr<PluginHostState>> DiscoverHostStates()
            {
                const std::string exeDir = ExecutableDir();
                const PluginDiscoveryLayout layout =
                    ResolveDiscoveryLayout(exeDir);

                const std::string envManifest =
                    EnvOrEmpty("IMAGEVIEWER_PLUGIN_MANIFEST");
                if (!envManifest.empty())
                {
                    const std::string manifestPath =
                        ResolveAgainstExe(envManifest, exeDir);
                    if (!FileExists(manifestPath))
                    {
                        std::string defaultSandbox =
                            JoinPath(exeDir, kSandboxFileName);
                        const std::string sandboxOverride =
                            EnvOrEmpty("IMAGEVIEWER_PLUGIN_SANDBOX");
                        if (!sandboxOverride.empty())
                        {
                            defaultSandbox = ResolveAgainstExe(
                                sandboxOverride, exeDir);
                        }
                        LOGE("image plugin manifest not found: %s",
                            manifestPath.c_str());
                        std::vector<std::shared_ptr<PluginHostState>> hosts;
                        hosts.push_back(MakeHostState("plugins.conf",
                            manifestPath, defaultSandbox,
                            std::numeric_limits<int32_t>::min(),
                            std::map<uint32_t, int32_t>(),
                            "plugin manifest not found: " + manifestPath));
                        return hosts;
                    }
                    return BuildManifestHosts(manifestPath, exeDir, exeDir);
                }

                if (layout.externalPlugins)
                {
                    const std::string bundledManifest =
                        JoinPath(JoinPath(layout.pluginRoot, "plugins"),
                            "plugins.conf");
                    if (FileExists(bundledManifest))
                        return BuildManifestHosts(bundledManifest,
                            layout.pluginRoot, exeDir);
                }

                const std::string defaultPath =
                    JoinPath(JoinPath(exeDir, "plugins"), "plugins.conf");
                if (FileExists(defaultPath))
                    return BuildManifestHosts(defaultPath, exeDir, exeDir);
                return BuildLegacyHosts(layout);
            }

            std::shared_ptr<PluginHostState> SelectHostForOp(
                ImagePluginClientState* state, uint32_t opcode,
                std::string* failure)
            {
                std::vector<std::shared_ptr<PluginHostState>> hosts =
                    SnapshotHosts(state);
                std::stable_sort(hosts.begin(), hosts.end(),
                    [opcode](const std::shared_ptr<PluginHostState>& a,
                        const std::shared_ptr<PluginHostState>& b)
                    {
                        return EffectivePriority(*a, opcode) >
                            EffectivePriority(*b, opcode);
                    });

                std::string reasons;
                for (const std::shared_ptr<PluginHostState>& host : hosts)
                {
                    if (!host->configured)
                    {
                        const std::string why = ReadHostError(*host);
                        if (!why.empty())
                            AppendReason(reasons, host->id + ": " + why);
                        continue;
                    }
                    if (!EnsureHost(host))
                    {
                        const std::string why = ReadHostError(*host);
                        if (!why.empty())
                            AppendReason(reasons, host->id + ": " + why);
                        continue;
                    }
                    const uint32_t capabilities = host->capabilities.load();
                    if (opcode != 0 &&
                        !HasCapability(capabilities, opcode))
                    {
                        AppendReason(reasons, host->id +
                            ": operation " + std::to_string(opcode) +
                            " is not supported");
                        continue;
                    }
                    PublishHost(state, host);
                    return host;
                }

                if (failure != nullptr)
                {
                    *failure = reasons.empty()
                        ? std::string("image plugin is not available")
                        : reasons;
                }
                return std::shared_ptr<PluginHostState>();
            }

            // Query-class selection: the plugin that answers must advertise the
            // query opcode, so a round trip that can only fail is skipped.
            // `label` only shapes the failure text ("does not report <label>").
            std::shared_ptr<PluginHostState> SelectHostForQuery(
                ImagePluginClientState* state, uint32_t opcode,
                const std::string& pluginId, const char* label,
                std::string* failure)
            {
                std::vector<std::shared_ptr<PluginHostState>> hosts =
                    SnapshotHosts(state);
                std::stable_sort(hosts.begin(), hosts.end(),
                    [opcode](const std::shared_ptr<PluginHostState>& a,
                        const std::shared_ptr<PluginHostState>& b)
                    {
                        return EffectivePriority(*a, opcode) >
                            EffectivePriority(*b, opcode);
                    });

                std::string reasons;
                for (const std::shared_ptr<PluginHostState>& host : hosts)
                {
                    if (!pluginId.empty() && host->id != pluginId)
                        continue;
                    if (!host->configured)
                    {
                        const std::string why = ReadHostError(*host);
                        if (!why.empty())
                            AppendReason(reasons, host->id + ": " + why);
                        continue;
                    }
                    if (!EnsureHost(host))
                    {
                        const std::string why = ReadHostError(*host);
                        if (!why.empty())
                            AppendReason(reasons, host->id + ": " + why);
                        continue;
                    }
                    if (!HasCapability(host->capabilities.load(), opcode))
                    {
                        AppendReason(reasons, host->id +
                            ": does not report " + label);
                        continue;
                    }
                    PublishHost(state, host);
                    return host;
                }

                if (failure != nullptr)
                {
                    if (!reasons.empty())
                        *failure = reasons;
                    else if (!pluginId.empty())
                        *failure = "unknown plugin '" + pluginId + "'";
                    else
                        *failure = std::string("no plugin reports ") + label;
                }
                return std::shared_ptr<PluginHostState>();
            }

            std::shared_ptr<PluginHostState> SelectHostForPerf(
                ImagePluginClientState* state, const std::string& pluginId,
                std::string* failure)
            {
                return SelectHostForQuery(state, IVP_OP_QUERY_PERF, pluginId,
                    "performance", failure);
            }

            // One AI tile end to end: pick the sandbox that advertises the
            // opcode, describe the two RGBA8 buffers and invoke. No timeout
            // override: the first tile of a session pays model load and graph
            // initialisation, which the host's default covers.
            bool InvokeAiTile(ImagePluginClientState* state, uint32_t opcode,
                const char* label, const unsigned char* rgba, int width,
                int height, unsigned char* out, int dstWidth, int dstHeight,
                const AiParams& params, std::string& error)
            {
                std::string reason;
                std::shared_ptr<PluginHostState> hostState =
                    SelectHostForOp(state, opcode, &reason);
                if (hostState == nullptr)
                {
                    error = reason.empty()
                        ? std::string(label) + " plugin unavailable" : reason;
                    SetClientError(state, error);
                    return false;
                }
                if (rgba == nullptr || out == nullptr)
                {
                    error = "invalid buffer";
                    return false;
                }

                IvpAiConfig config{};
                FillAiConfig(config, params);

                IvpHostBuffer buffers[2];
                if (!FillRgbaBuffer(buffers[0], IVP_ROLE_INPUT, rgba, width,
                        height) ||
                    !FillRgbaBuffer(buffers[1], IVP_ROLE_OUTPUT, out, dstWidth,
                        dstHeight))
                {
                    error = "invalid dimensions";
                    return false;
                }

                return InvokeOp(state, hostState, opcode, IVP_CONFIG_AI, &config,
                    sizeof(config), buffers, 0, error);
            }

        } // namespace

        ImagePluginClient::ImagePluginClient()
        {
            state_ = new ImagePluginClientState();
            state_->owner = this;
        }

        bool ImagePluginClient::Initialize()
        {
            if (state_ == nullptr)
                return false;
            std::lock_guard<std::mutex> initLock(state_->initMutex);
            if (!state_->discovered)
            {
                std::vector<std::shared_ptr<PluginHostState>> discovered =
                    DiscoverHostStates();
                {
                    std::lock_guard<std::mutex> lock(state_->hostsMutex);
                    state_->hosts = std::move(discovered);
                }
                state_->discovered = true;
            }

            bool anyAvailable = false;
            const std::vector<std::shared_ptr<PluginHostState>> hosts =
                SnapshotHosts(state_);
            for (const std::shared_ptr<PluginHostState>& host : hosts)
            {
                if (host->configured && EnsureHost(host))
                    anyAvailable = true;
            }

            if (anyAvailable)
            {
                ClearClientError(state_);
            }
            else
            {
                std::string reasons;
                for (const std::shared_ptr<PluginHostState>& host : hosts)
                {
                    const std::string why = ReadHostError(*host);
                    if (!why.empty())
                        AppendReason(reasons, host->id + ": " + why);
                }
                SetClientError(state_, reasons.empty()
                    ? "image plugin is not available" : reasons);
            }

            ImagePluginClientState* clientState = state_;
            const std::vector<std::shared_ptr<PluginHostState>> snapshot =
                SnapshotHosts(state_);
            std::set<std::string> currentIds;
            for (const std::shared_ptr<PluginHostState>& host : snapshot)
            {
                PublishHost(clientState, host);
                currentIds.insert(host->id);
            }
            std::set<std::string> staleIds;
            {
                std::lock_guard<std::mutex> lock(clientState->hostsMutex);
                for (const std::string& id : clientState->publishedIds)
                {
                    if (currentIds.find(id) == currentIds.end())
                        staleIds.insert(id);
                }
                clientState->publishedIds = currentIds;
            }
            for (const std::string& id : staleIds)
                GetPluginRegistry().Remove(id);

            return anyAvailable;
        }

        void PublishHost(ImagePluginClientState* clientState,
            const std::shared_ptr<PluginHostState>& host)
        {
            if (clientState == nullptr || host == nullptr)
                return;
            PluginInfo info;
            info.id = host->id;
            {
                std::lock_guard<std::mutex> lock(host->infoMutex);
                info.name = host->pluginName;
                info.version = host->pluginVersion;
                info.abiVersion = host->abiVersion;
                info.protocolVersion = host->protocolVersion;
                info.error = host->error;
            }
            info.path = host->modulePath;
            info.sandboxPath = host->sandboxPath;
            info.capabilities = host->capabilities.load();
            info.childPid = host->childPid.load();
            info.priority = host->priority;
            info.available = host->available.load();
            info.hasPerfQuery = HasCapability(info.capabilities,
                IVP_OP_QUERY_PERF);
            ImagePluginClient* owner = clientState->owner;
            const std::string id = host->id;
            info.reload = [owner, id]() {
                if (owner != nullptr)
                    owner->ReloadPlugin(id);
            };
            GetPluginRegistry().Publish(info);
        }

        bool ImagePluginClient::Available() const
        {
            if (state_ == nullptr)
                return false;
            const std::vector<std::shared_ptr<PluginHostState>> hosts =
                SnapshotHosts(state_);
            for (const std::shared_ptr<PluginHostState>& host : hosts)
            {
                if (host->available.load())
                    return true;
            }
            return false;
        }

        bool ImagePluginClient::HasOp(uint32_t opcode) const
        {
            if (state_ == nullptr || opcode == 0 || opcode > 31)
                return false;
            const std::vector<std::shared_ptr<PluginHostState>> hosts =
                SnapshotHosts(state_);
            for (const std::shared_ptr<PluginHostState>& host : hosts)
            {
                if (host->available.load() &&
                    HasCapability(host->capabilities.load(), opcode))
                    return true;
            }
            return false;
        }

        uint32_t ImagePluginClient::Capabilities() const
        {
            if (state_ == nullptr)
                return 0;
            uint32_t combined = 0;
            const std::vector<std::shared_ptr<PluginHostState>> hosts =
                SnapshotHosts(state_);
            for (const std::shared_ptr<PluginHostState>& host : hosts)
            {
                if (host->available.load())
                    combined |= host->capabilities.load();
            }
            return combined;
        }

        const std::string& ImagePluginClient::LastError() const
        {
            static thread_local std::string snapshot;
            snapshot.clear();
            if (state_ != nullptr)
            {
                std::lock_guard<std::mutex> lock(state_->errorMutex);
                snapshot = state_->error;
            }
            return snapshot;
        }

        bool ImagePluginClient::Scale(const unsigned char* rgba, int width,
            int height, unsigned char* out, int dstWidth, int dstHeight,
            const ScaleParams& params, std::string& error)
        {
            std::shared_ptr<PluginHostState> hostState;
            if (!Initialize())
            {
                error = LastError().empty() ? "scale plugin unavailable"
                    : LastError();
                return false;
            }
            std::string reason;
            hostState = SelectHostForOp(state_, IVP_OP_SCALE, &reason);
            if (hostState == nullptr)
            {
                error = reason.empty() ? "scale plugin unavailable" : reason;
                SetClientError(state_, error);
                return false;
            }
            if (rgba == nullptr || out == nullptr)
            {
                error = "invalid buffer";
                return false;
            }

            IvpScaleConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.preset = ScalePresetIndex(params.preset);
            config.backend = IVP_BACKEND_AUTO;
            config.allow_approximate = params.allowApproximate ? 1 : 0;
            config.max_texture_mb = params.maxTextureMb;
            config.debug_log = 0;

            IvpHostBuffer buffers[2];
            if (!FillRgbaBuffer(buffers[0], IVP_ROLE_INPUT, rgba, width, height) ||
                !FillRgbaBuffer(buffers[1], IVP_ROLE_OUTPUT, out, dstWidth,
                    dstHeight))
            {
                error = "invalid dimensions";
                return false;
            }

            return InvokeOp(state_, hostState, IVP_OP_SCALE, IVP_CONFIG_SCALE,
                &config, sizeof(config), buffers, 0, error);
        }

        bool ImagePluginClient::Restore(const unsigned char* rgba, int width,
            int height, unsigned char* out, int mode, std::string& error)
        {
            if (!Initialize())
            {
                error = LastError().empty() ? "restore plugin unavailable"
                    : LastError();
                return false;
            }
            std::string reason;
            std::shared_ptr<PluginHostState> hostState =
                SelectHostForOp(state_, IVP_OP_RESTORE, &reason);
            if (hostState == nullptr)
            {
                error = reason.empty() ? "restore plugin unavailable" : reason;
                SetClientError(state_, error);
                return false;
            }
            if (rgba == nullptr || out == nullptr)
            {
                error = "invalid buffer";
                return false;
            }

            IvpRestoreConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.mode = mode;
            config.backend = IVP_BACKEND_AUTO;
            config.max_texture_mb = 0;
            config.debug_log = 0;

            IvpHostBuffer buffers[2];
            if (!FillRgbaBuffer(buffers[0], IVP_ROLE_INPUT, rgba, width, height) ||
                !FillRgbaBuffer(buffers[1], IVP_ROLE_OUTPUT, out, width, height))
            {
                error = "invalid dimensions";
                return false;
            }

            return InvokeOp(state_, hostState, IVP_OP_RESTORE,
                IVP_CONFIG_RESTORE, &config, sizeof(config), buffers, 0, error);
        }

        bool ImagePluginClient::Denoise(const unsigned char* rgba, int width,
            int height, unsigned char* out, const DenoiseParams& params,
            std::string& error)
        {
            if (!Initialize())
            {
                error = LastError().empty() ? "denoise plugin unavailable"
                    : LastError();
                return false;
            }
            std::string reason;
            std::shared_ptr<PluginHostState> hostState =
                SelectHostForOp(state_, IVP_OP_DENOISE, &reason);
            if (hostState == nullptr)
            {
                error = reason.empty() ? "denoise plugin unavailable" : reason;
                SetClientError(state_, error);
                return false;
            }
            if (rgba == nullptr || out == nullptr)
            {
                error = "invalid buffer";
                return false;
            }

            IvpDenoiseConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.mode = params.mode;
            config.backend = IVP_BACKEND_AUTO;
            config.max_texture_mb = params.maxTextureMb;
            config.debug_log = 0;

            IvpHostBuffer buffers[2];
            if (!FillRgbaBuffer(buffers[0], IVP_ROLE_INPUT, rgba, width, height) ||
                !FillRgbaBuffer(buffers[1], IVP_ROLE_OUTPUT, out, width, height))
            {
                error = "invalid dimensions";
                return false;
            }
            return InvokeOp(state_, hostState, IVP_OP_DENOISE,
                IVP_CONFIG_DENOISE, &config, sizeof(config), buffers, 10000,
                error);
        }

        bool ImagePluginClient::Deblur(const unsigned char* rgba, int width,
            int height, unsigned char* out, const DeblurParams& params,
            std::string& error)
        {
            if (!Initialize())
            {
                error = LastError().empty() ? "deblur plugin unavailable"
                    : LastError();
                return false;
            }
            std::string reason;
            std::shared_ptr<PluginHostState> hostState =
                SelectHostForOp(state_, IVP_OP_DEBLUR, &reason);
            if (hostState == nullptr)
            {
                error = reason.empty() ? "deblur plugin unavailable" : reason;
                SetClientError(state_, error);
                return false;
            }
            if (rgba == nullptr || out == nullptr)
            {
                error = "invalid buffer";
                return false;
            }

            IvpDeblurConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.mode = params.mode;
            config.backend = IVP_BACKEND_AUTO;
            config.max_texture_mb = params.maxTextureMb;
            config.debug_log = 0;

            IvpHostBuffer buffers[2];
            if (!FillRgbaBuffer(buffers[0], IVP_ROLE_INPUT, rgba, width, height) ||
                !FillRgbaBuffer(buffers[1], IVP_ROLE_OUTPUT, out, width, height))
            {
                error = "invalid dimensions";
                return false;
            }
            // Anime4K deblur is a multi-pass shader chain, so it gets the same
            // budget as denoise rather than the 120s host default.
            return InvokeOp(state_, hostState, IVP_OP_DEBLUR,
                IVP_CONFIG_DEBLUR, &config, sizeof(config), buffers, 10000,
                error);
        }

        bool ImagePluginClient::Postprocess(const unsigned char* rgba, int width,
            int height, unsigned char* out, const PostprocessParams& params,
            std::string& error)
        {
            if (!Initialize())
            {
                error = LastError().empty() ? "postprocess plugin unavailable"
                    : LastError();
                return false;
            }
            std::string reason;
            std::shared_ptr<PluginHostState> hostState =
                SelectHostForOp(state_, IVP_OP_POSTPROCESS, &reason);
            if (hostState == nullptr)
            {
                error = reason.empty() ? "postprocess plugin unavailable"
                    : reason;
                SetClientError(state_, error);
                return false;
            }
            if (rgba == nullptr || out == nullptr)
            {
                error = "invalid buffer";
                return false;
            }
            if (params.denoise == IVP_DENOISE_OFF &&
                params.sharpen == IVP_SHARPEN_OFF &&
                params.process == IVP_PROCESS_OFF)
            {
                error = "postprocess has no stage selected";
                return false;
            }

            IvpVideoPostConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.denoise = params.denoise;
            config.sharpen = params.sharpen;
            config.process = params.process;
            config.backend = IVP_BACKEND_AUTO;
            config.max_texture_mb = params.maxTextureMb;
            config.debug_log = 0;

            IvpHostBuffer buffers[2];
            if (!FillRgbaBuffer(buffers[0], IVP_ROLE_INPUT, rgba, width, height) ||
                !FillRgbaBuffer(buffers[1], IVP_ROLE_OUTPUT, out, width, height))
            {
                error = "invalid dimensions";
                return false;
            }
            return InvokeOp(state_, hostState, IVP_OP_POSTPROCESS,
                IVP_CONFIG_POSTPROCESS, &config, sizeof(config), buffers,
                10000, error);
        }

        bool ImagePluginClient::Watermark(const unsigned char* rgba, int width,
            int height, unsigned char* out, const WatermarkParams& params,
            std::string& error)
        {
            if (!Initialize())
            {
                error = LastError().empty() ? "watermark plugin unavailable"
                    : LastError();
                return false;
            }
            std::string reason;
            std::shared_ptr<PluginHostState> hostState =
                SelectHostForOp(state_, IVP_OP_WATERMARK, &reason);
            if (hostState == nullptr)
            {
                error = reason.empty() ? "watermark plugin unavailable" : reason;
                SetClientError(state_, error);
                return false;
            }
            if (rgba == nullptr || out == nullptr)
            {
                error = "invalid buffer";
                return false;
            }
            if (params.text.size() >= IVP_WATERMARK_TEXT_MAX)
            {
                error = "watermark text is too long";
                return false;
            }

            IvpWatermarkConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.font_pixel_height = params.fontPixelHeight;
            config.tile = params.tile ? 1 : 0;
            config.backend = IVP_BACKEND_AUTO;
            config.max_texture_mb = params.maxTextureMb;
            config.debug_log = 0;
            config.color[0] = params.color[0];
            config.color[1] = params.color[1];
            config.color[2] = params.color[2];
            config.opacity = params.opacity;
            config.center_x = params.centerX;
            config.center_y = params.centerY;
            config.height = params.height;
            config.rotation_degrees = params.rotationDegrees;
            config.tile_spacing = params.tileSpacing;
            std::memcpy(config.text, params.text.c_str(),
                params.text.size() + 1);

            IvpHostBuffer buffers[2];
            if (!FillRgbaBuffer(buffers[0], IVP_ROLE_INPUT, rgba, width, height) ||
                !FillRgbaBuffer(buffers[1], IVP_ROLE_OUTPUT, out, width, height))
            {
                error = "invalid dimensions";
                return false;
            }
            return InvokeOp(state_, hostState, IVP_OP_WATERMARK,
                IVP_CONFIG_WATERMARK, &config, sizeof(config), buffers, 10000,
                error);
        }

        bool ImagePluginClient::Sdr2Hdr(const unsigned char* rgba, int width,
            int height, unsigned char* rgb10, size_t rgb10Bytes,
            const Sdr2HdrParams& params, std::string& error)
        {
            if (!Initialize())
            {
                error = LastError().empty() ? "sdr2hdr plugin unavailable"
                    : LastError();
                return false;
            }
            std::string reason;
            std::shared_ptr<PluginHostState> hostState =
                SelectHostForOp(state_, IVP_OP_SDR2HDR, &reason);
            if (hostState == nullptr)
            {
                error = reason.empty() ? "sdr2hdr plugin unavailable" : reason;
                SetClientError(state_, error);
                return false;
            }
            if (rgba == nullptr || rgb10 == nullptr)
            {
                error = "invalid buffer";
                return false;
            }
            if (width <= 0 || height <= 0)
            {
                error = "invalid dimensions";
                return false;
            }

            // The plugin writes 3 x uint16 per pixel and never looks at the
            // output descriptor, so the capacity check has to happen here.
            const size_t need = static_cast<size_t>(width) *
                static_cast<size_t>(height) * 6u;
            if (rgb10Bytes < need)
            {
                error = "output buffer too small";
                return false;
            }

            IvpSdr2HdrConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.sdr_white_nits = params.sdrWhiteNits;
            config.diffuse_white_nits = params.diffuseWhiteNits;
            config.peak_nits = params.peakNits;
            config.highlight_knee = params.highlightKnee;
            config.highlight_gamma = params.highlightGamma;

            const size_t srcStride = static_cast<size_t>(width) * 4u;
            const size_t srcBytes = srcStride * static_cast<size_t>(height);
            IvpHostBuffer buffers[2];
            // Input: RGBA8 (tight rows). Output: no IVP_FORMAT_* value matches
            // packed RGB10 as this op writes it, so the descriptor stays
            // UNKNOWN and the plugin's stride guard skips it.
            if (!FillBuffer(buffers[0], IVP_ROLE_INPUT, rgba, nullptr, srcBytes,
                    width, height, IVP_FORMAT_RGBA8, srcStride) ||
                !FillBuffer(buffers[1], IVP_ROLE_OUTPUT, nullptr, rgb10, need,
                    width, height, IVP_FORMAT_UNKNOWN, 0, 3))
            {
                error = "invalid dimensions";
                return false;
            }
            return InvokeOp(state_, hostState, IVP_OP_SDR2HDR,
                IVP_CONFIG_SDR2HDR, &config, sizeof(config), buffers, 10000,
                error);
        }

        bool ImagePluginClient::Hdr2Sdr(const void* src, size_t srcBytes,
            int width, int height, const Hdr2SdrParams& params,
            unsigned char* dst, size_t dstBytes, std::string& error)
        {
            if (!Initialize())
            {
                error = LastError().empty() ? "hdr2sdr plugin unavailable"
                    : LastError();
                return false;
            }
            std::string reason;
            std::shared_ptr<PluginHostState> hostState =
                SelectHostForOp(state_, IVP_OP_HDR2SDR, &reason);
            if (hostState == nullptr)
            {
                error = reason.empty() ? "hdr2sdr plugin unavailable" : reason;
                SetClientError(state_, error);
                return false;
            }
            if (src == nullptr || dst == nullptr)
            {
                error = "invalid buffer";
                return false;
            }
            if (width <= 0 || height <= 0)
            {
                error = "invalid dimensions";
                return false;
            }
            if (params.srcChannels != 3 && params.srcChannels != 4)
            {
                error = "unsupported source channel count";
                return false;
            }

            const bool radiance =
                params.variant == IVP_HDR2SDR_VARIANT_RADIANCE;
            const int dstChannels = params.dstChannels == 3 ? 3 : 4;
            const size_t elemBytes = radiance ? sizeof(float)
                : sizeof(uint16_t);
            const size_t tightStride = static_cast<size_t>(width) *
                static_cast<size_t>(params.srcChannels) * elemBytes;
            // The Radiance entry point has no stride argument, so its buffer
            // must be compact and the descriptor must say "tight" (0).
            const size_t srcStride = radiance ? 0
                : (params.srcStride > 0
                    ? static_cast<size_t>(params.srcStride) : tightStride);
            const size_t srcNeed = (radiance ? tightStride : srcStride) *
                static_cast<size_t>(height);
            if (srcBytes < srcNeed)
            {
                error = "source buffer too small";
                return false;
            }
            const size_t dstStride = static_cast<size_t>(width) *
                static_cast<size_t>(dstChannels);
            if (dstBytes < dstStride * static_cast<size_t>(height))
            {
                error = "output buffer too small";
                return false;
            }

            IvpHdr2SdrConfig config{};
            config.struct_size = sizeof(config);
            config.enabled = 1;
            config.op = params.op;
            config.variant = params.variant;
            config.transfer = params.transfer;
            config.bits_per_channel = params.bitsPerChannel;
            config.bt2020_primaries = params.bt2020Primaries ? 1 : 0;
            config.dst_channels = dstChannels;
            config.target_nits = params.targetNits > 1.0f
                ? params.targetNits : 1.0f;
            config.source_peak_nits = params.sourcePeakNits > 0.0f
                ? params.sourcePeakNits : 0.0f;
            config.exposure = params.exposure;

            IvpHostBuffer buffers[2];
            if (!FillBuffer(buffers[0], IVP_ROLE_INPUT, src, nullptr, srcBytes,
                    width, height, IVP_FORMAT_UNKNOWN, srcStride,
                    params.srcChannels) ||
                !FillBuffer(buffers[1], IVP_ROLE_OUTPUT, nullptr, dst, dstBytes,
                    width, height,
                    dstChannels == 3 ? IVP_FORMAT_RGB8 : IVP_FORMAT_RGBA8,
                    dstStride, dstChannels))
            {
                error = "invalid dimensions";
                return false;
            }
            return InvokeOp(state_, hostState, IVP_OP_HDR2SDR,
                IVP_CONFIG_HDR2SDR, &config, sizeof(config), buffers, 10000,
                error);
        }

        bool ImagePluginClient::FormatConvert(const unsigned char* src,
            size_t srcBytes, int width, int height, uint32_t srcFormat,
            unsigned char* dst, size_t dstBytes, uint32_t dstFormat,
            std::string& error, uint32_t timeoutMs)
        {
            if (!Initialize())
            {
                error = LastError().empty()
                    ? "format convert plugin unavailable" : LastError();
                return false;
            }
            std::string reason;
            std::shared_ptr<PluginHostState> hostState =
                SelectHostForOp(state_, IVP_OP_FORMAT_CONVERT, &reason);
            if (hostState == nullptr)
            {
                error = reason.empty() ? "format convert plugin unavailable"
                    : reason;
                SetClientError(state_, error);
                return false;
            }
            if (src == nullptr || dst == nullptr)
            {
                error = "invalid buffer";
                return false;
            }
            if (!IvpFormatDimOk(srcFormat, dstFormat, width, height))
            {
                error = "unsupported dimensions for this format";
                return false;
            }

            IvpFormatConvertConfig config{};
            config.struct_size = sizeof(config);
            config.src_format = static_cast<int32_t>(srcFormat);
            config.dst_format = static_cast<int32_t>(dstFormat);
            config.width = width;
            config.height = height;

            // Tight rows only: the plugin rejects a padded planar source and
            // callers hand in exactly-sized buffers.
            IvpHostBuffer buffers[2];
            if (!FillBuffer(buffers[0], IVP_ROLE_INPUT, src, nullptr, srcBytes,
                    width, height, srcFormat, 0) ||
                !FillBuffer(buffers[1], IVP_ROLE_OUTPUT, nullptr, dst, dstBytes,
                    width, height, dstFormat, 0))
            {
                error = "invalid buffer size";
                return false;
            }

            IvpInvokeCall call{};
            call.struct_size = sizeof(call);
            call.opcode = IVP_OP_FORMAT_CONVERT;
            call.config_kind = IVP_CONFIG_FORMAT_CONVERT;
            call.config_size = sizeof(config);
            call.config = &config;
            call.buffer_count = 2;
            call.buffers = buffers;
            call.timeout_ms = timeoutMs;

            IvpInvokeResult result{};
            result.struct_size = sizeof(result);
            if (!InvokeHost(state_, hostState, call, result, error))
            {
                // The plugin rejected this pair: it will keep rejecting it
                // until the sandbox respawns, so remember it. A transport
                // failure retired the host and cleared `available`, in which
                // case no cache is written.
                if (hostState->available.load())
                {
                    std::lock_guard<std::mutex> lock(hostState->supportMutex);
                    hostState->convertPairs[
                        FormatPairKey(srcFormat, dstFormat)] = -1;
                }
                return false;
            }
            {
                std::lock_guard<std::mutex> lock(hostState->supportMutex);
                hostState->convertPairs[
                    FormatPairKey(srcFormat, dstFormat)] = 1;
            }
            return true;
        }

        bool ImagePluginClient::FormatConvertSupport(uint32_t srcFormat,
            uint32_t dstFormat, std::string* reason)
        {
            if (!IvpFormatConvertSupported(srcFormat, dstFormat))
            {
                if (reason != nullptr)
                    *reason = "format pair has no conversion shader";
                return false;
            }
            if (!Initialize())
            {
                if (reason != nullptr)
                    *reason = LastError().empty()
                        ? "format convert plugin unavailable" : LastError();
                return false;
            }
            std::string selectError;
            std::shared_ptr<PluginHostState> hostState =
                SelectHostForOp(state_, IVP_OP_FORMAT_CONVERT, &selectError);
            if (hostState == nullptr)
            {
                if (reason != nullptr)
                    *reason = selectError.empty()
                        ? "format convert plugin unavailable" : selectError;
                return false;
            }
            {
                std::lock_guard<std::mutex> lock(hostState->supportMutex);
                const std::map<uint64_t, int8_t>::const_iterator it =
                    hostState->convertPairs.find(
                        FormatPairKey(srcFormat, dstFormat));
                if (it != hostState->convertPairs.end() && it->second < 0)
                {
                    if (reason != nullptr)
                        *reason = "format pair failed earlier in this session";
                    return false;
                }
            }
            return true;
        }

        bool ImagePluginClient::AiSuperres(const unsigned char* rgba, int width,
            int height, unsigned char* out, int dstWidth, int dstHeight,
            const AiParams& params, std::string& error)
        {
            if (!Initialize())
            {
                error = LastError().empty() ? "AI plugin unavailable"
                    : LastError();
                return false;
            }
            return InvokeAiTile(state_, IVP_OP_AI_SUPERRES, "AI super-resolution",
                rgba, width, height, out, dstWidth, dstHeight, params, error);
        }

        bool ImagePluginClient::AiDenoise(const unsigned char* rgba, int width,
            int height, unsigned char* out, const AiParams& params,
            std::string& error)
        {
            if (!Initialize())
            {
                error = LastError().empty() ? "AI plugin unavailable"
                    : LastError();
                return false;
            }
            return InvokeAiTile(state_, IVP_OP_AI_DENOISE, "AI denoise", rgba,
                width, height, out, width, height, params, error);
        }

        bool ImagePluginClient::QueryAiModels(std::vector<AiModelInfo>& models,
            std::string& error, uint32_t opcodeFilter, bool includeUnavailable,
            const std::string& pluginId)
        {
            models.clear();
            error.clear();
            if (state_ == nullptr)
            {
                error = "image plugin is not available";
                return false;
            }

            std::string reason;
            std::shared_ptr<PluginHostState> hostState = SelectHostForQuery(
                state_, IVP_OP_QUERY_MODELS, pluginId, "AI models", &reason);
            if (hostState == nullptr)
            {
                error = reason.empty() ? std::string("no plugin reports AI models")
                                       : reason;
                return false;
            }

            IvpQueryModelsConfig config{};
            config.struct_size = sizeof(config);
            config.opcode_filter = opcodeFilter;
            config.flags = includeUnavailable
                ? static_cast<uint32_t>(IVP_MODELS_QUERY_INCLUDE_UNAVAILABLE)
                : 0u;

            // The blob is bounded by the contract (IVP_AI_MAX_MODELS records),
            // so the capacity is a constant instead of a caller-supplied size.
            const size_t capacity = IVP_AI_MODELS_BYTES(IVP_AI_MAX_MODELS);
            std::vector<unsigned char> storage(capacity, 0);
            IvpHostBuffer buffers[1]{};
            if (!FillBuffer(buffers[0], IVP_ROLE_OUTPUT, nullptr, storage.data(),
                    capacity, 1, 1, IVP_FORMAT_BYTES, 0, 1))
            {
                error = "failed to describe the model manifest buffer";
                return false;
            }

            if (!InvokeOp(state_, hostState, IVP_OP_QUERY_MODELS,
                    IVP_CONFIG_QUERY_MODELS, &config, sizeof(config), buffers, 0,
                    error, 1))
            {
                return false;
            }

            const size_t written = static_cast<size_t>(buffers[0].desc.size);
            if (written < sizeof(IvpAiModelHeader) || written > capacity)
            {
                error = "plugin returned a malformed model manifest";
                return false;
            }

            IvpAiModelHeader header{};
            std::memcpy(&header, storage.data(), sizeof(header));
            if (header.magic != IVP_AI_MODELS_MAGIC)
            {
                error = "plugin returned a model manifest with a wrong magic";
                return false;
            }
            if (header.version != IVP_AI_MODELS_VERSION)
            {
                error = "model manifest version " +
                    std::to_string(header.version) + " is not supported";
                return false;
            }

            // A record may grow in a later SDK; walk with the stride the header
            // advertises so an older host still reads what it understands.
            const size_t recordStride = header.record_size >= sizeof(IvpAiModelInfo)
                ? static_cast<size_t>(header.record_size)
                : sizeof(IvpAiModelInfo);
            size_t offset = sizeof(IvpAiModelHeader);
            uint32_t count = 0;
            while (count < header.record_count &&
                offset + sizeof(IvpAiModelInfo) <= written)
            {
                IvpAiModelInfo record{};
                std::memcpy(&record, storage.data() + offset, sizeof(record));
                offset += recordStride;
                ++count;

                AiModelInfo info;
                info.id = FixedString(record.id, sizeof(record.id));
                info.name = FixedString(record.name, sizeof(record.name));
                info.version = FixedString(record.version, sizeof(record.version));
                info.license = FixedString(record.license, sizeof(record.license));
                info.opMask = record.op_mask;
                info.backendMask = record.backend_mask;
                info.scale = record.scale;
                info.tileSize = record.tile_size;
                info.overlap = record.overlap;
                info.weightBytes = record.weight_bytes;
                info.vramBytes = record.vram_bytes;
                info.installed = (record.flags & IVP_AI_MODEL_FLAG_INSTALLED) != 0;
                info.usable = (record.flags & IVP_AI_MODEL_FLAG_AVAILABLE) != 0;
                info.reason = FixedString(record.reason, sizeof(record.reason));
                models.push_back(std::move(info));
            }
            return true;
        }

        void ImagePluginClient::ResetScale() {}
        void ImagePluginClient::ResetRestore() {}

        unsigned char* ImagePluginClient::AllocateArena(size_t bytes)
        {
            return AllocateArenaFor(0, bytes);
        }

        unsigned char* ImagePluginClient::AllocateArenaFor(uint32_t opcode,
            size_t bytes)
        {
            if (state_ == nullptr || bytes == 0 || !Initialize())
                return nullptr;
            std::string reason;
            std::shared_ptr<PluginHostState> hostState =
                SelectHostForOp(state_, opcode, &reason);
            if (hostState == nullptr)
            {
                if (!reason.empty())
                    SetClientError(state_, reason);
                return nullptr;
            }
            std::shared_lock<std::shared_mutex> handleLock(hostState->handleMutex);
            if (hostState->host == nullptr)
                return nullptr;
            return static_cast<unsigned char*>(
                ivp_host_arena_alloc(hostState->host, bytes));
        }

        void ImagePluginClient::ReleaseArena(unsigned char* ptr)
        {
            if (state_ == nullptr || ptr == nullptr)
                return;
            const std::vector<std::shared_ptr<PluginHostState>> hosts =
                SnapshotHosts(state_);
            for (const std::shared_ptr<PluginHostState>& host : hosts)
            {
                std::shared_lock<std::shared_mutex> handleLock(host->handleMutex);
                if (host->host != nullptr)
                    ivp_host_arena_free(host->host, ptr);
            }
        }

        bool ImagePluginClient::ReloadPlugin(const std::string& id)
        {
            if (state_ == nullptr)
                return false;
            if (id.empty() || id == "plugins.conf")
            {
                Shutdown();
                return Initialize();
            }

            Initialize();
            std::lock_guard<std::mutex> initLock(state_->initMutex);
            const std::vector<std::shared_ptr<PluginHostState>> fresh =
                DiscoverHostStates();
            std::shared_ptr<PluginHostState> replacement;
            for (const std::shared_ptr<PluginHostState>& candidate : fresh)
            {
                if (candidate->id == id)
                {
                    replacement = candidate;
                    break;
                }
            }

            std::shared_ptr<PluginHostState> old;
            bool foundExisting = false;
            {
                std::lock_guard<std::mutex> lock(state_->hostsMutex);
                for (size_t i = 0; i < state_->hosts.size(); ++i)
                {
                    if (state_->hosts[i]->id != id)
                        continue;
                    foundExisting = true;
                    old = state_->hosts[i];
                    if (replacement != nullptr)
                    {
                        state_->hosts[i] = replacement;
                    }
                    else
                    {
                        state_->hosts[i] = MakeHostState(id, old->modulePath,
                            old->sandboxPath, old->priority, old->opPriority,
                            "plugin '" + id +
                            "' is no longer listed in the plugin manifest");
                        replacement = state_->hosts[i];
                    }
                    break;
                }
            }
            if (!foundExisting)
                return Available();

            RetireHost(old, false);
            if (replacement->configured)
                EnsureHost(replacement);
            PublishHost(state_, replacement);

            std::set<std::string> currentIds;
            const std::vector<std::shared_ptr<PluginHostState>> snapshot =
                SnapshotHosts(state_);
            for (const std::shared_ptr<PluginHostState>& host : snapshot)
            {
                currentIds.insert(host->id);
                if (host != replacement && host != old)
                    PublishHost(state_, host);
            }
            {
                std::lock_guard<std::mutex> lock(state_->hostsMutex);
                state_->publishedIds.insert(currentIds.begin(),
                    currentIds.end());
            }

            if (replacement->available.load())
            {
                ClearClientError(state_);
                return true;
            }
            const std::string why = ReadHostError(*replacement);
            SetClientError(state_, why.empty()
                ? "plugin '" + id + "' is unavailable" : why);
            return false;
        }

        bool ImagePluginClient::QueryPerf(const PerfQueryOptions& options,
            PluginPerfSnapshot& out, std::string& error,
            const std::string& pluginId)
        {
            error.clear();
            if (state_ == nullptr)
            {
                error = "image plugin is not available";
                return false;
            }
            if (options.capacityBytes < sizeof(IvpPerfHeader))
            {
                error = "performance buffer is too small";
                return false;
            }

            std::string reason;
            std::shared_ptr<PluginHostState> hostState =
                SelectHostForPerf(state_, pluginId, &reason);
            if (hostState == nullptr)
            {
                error = reason.empty()
                    ? std::string("no plugin reports performance") : reason;
                return false;
            }

            IvpQueryPerfConfig config{};
            config.struct_size = sizeof(config);
            const uint32_t sampleFlag = options.includeSamples
                ? static_cast<uint32_t>(IVP_PERF_QUERY_INCLUDE_SAMPLES) : 0u;
            const uint32_t resetFlag = options.reset
                ? static_cast<uint32_t>(IVP_PERF_QUERY_RESET) : 0u;
            config.flags = sampleFlag | resetFlag;
            config.opcode_filter = options.opcodeFilter;
            config.max_samples = options.maxSamples;

            // Opaque byte blob: one output buffer, no pixel layout. The plugin
            // shrinks desc.size to what it actually wrote.
            std::vector<unsigned char> storage(options.capacityBytes, 0);
            IvpHostBuffer buffers[1]{};
            if (!FillBuffer(buffers[0], IVP_ROLE_OUTPUT, nullptr,
                    storage.data(), options.capacityBytes, 1, 1,
                    IVP_FORMAT_BYTES, 0, 1))
            {
                error = "failed to describe the performance buffer";
                return false;
            }

            if (!InvokeOp(state_, hostState, IVP_OP_QUERY_PERF,
                    IVP_CONFIG_QUERY_PERF, &config, sizeof(config), buffers, 0,
                    error, 1))
            {
                return false;
            }

            const size_t written = static_cast<size_t>(buffers[0].desc.size);
            if (written == 0)
            {
                error = "plugin returned an empty performance snapshot";
                return false;
            }
            if (written > storage.size())
            {
                error = "plugin reported more performance bytes than the "
                    "buffer holds";
                return false;
            }

            PluginPerfSnapshot snapshot;
            if (!ParsePluginPerfSnapshot(storage.data(), written, snapshot,
                    &error))
            {
                return false;
            }

            snapshot.pluginId = hostState->id;
            {
                std::lock_guard<std::mutex> lock(hostState->infoMutex);
                snapshot.pluginName = hostState->pluginName;
                snapshot.pluginVersion = hostState->pluginVersion;
            }
            snapshot.hostRecvMs = NowMs();

            {
                std::lock_guard<std::mutex> lock(hostState->perfMutex);
                hostState->perfSnapshot = snapshot;
            }
            out = std::move(snapshot);
            return true;
        }

        bool ImagePluginClient::CachedPerf(PluginPerfSnapshot& out,
            const std::string& pluginId) const
        {
            if (state_ == nullptr)
                return false;
            const std::vector<std::shared_ptr<PluginHostState>> hosts =
                SnapshotHosts(state_);
            for (const std::shared_ptr<PluginHostState>& host : hosts)
            {
                if (!pluginId.empty() && host->id != pluginId)
                    continue;
                std::lock_guard<std::mutex> lock(host->perfMutex);
                if (!host->perfSnapshot.Valid())
                    continue;
                out = host->perfSnapshot;
                return true;
            }
            return false;
        }

        void ImagePluginClient::CancelCurrent()
        {
            if (state_ == nullptr)
                return;
            const std::vector<std::shared_ptr<PluginHostState>> hosts =
                SnapshotHosts(state_);
            for (const std::shared_ptr<PluginHostState>& host : hosts)
                CancelHost(host);
        }

        void ImagePluginClient::Shutdown()
        {
            if (state_ == nullptr)
                return;
            std::lock_guard<std::mutex> initLock(state_->initMutex);
            const std::vector<std::shared_ptr<PluginHostState>> hosts =
                SnapshotHosts(state_);
            for (const std::shared_ptr<PluginHostState>& host : hosts)
                RetireHost(host, false);
            {
                std::lock_guard<std::mutex> lock(state_->hostsMutex);
                state_->discovered = false;
            }
            for (const std::shared_ptr<PluginHostState>& host : hosts)
                PublishHost(state_, host);
        }

        void PluginRegistry::Publish(const PluginInfo& info)
        {
            // One process-wide lock for both accessors: the UI copies the list
            // while workers republish their entry after a load or reload.
            std::lock_guard<std::mutex> lock(RegistryMutex());
            for (PluginInfo& entry : entries_)
            {
                if (entry.id == info.id)
                {
                    entry = info;
                    return;
                }
            }
            entries_.push_back(info);
        }

        void PluginRegistry::Remove(const std::string& id)
        {
            std::lock_guard<std::mutex> lock(RegistryMutex());
            entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                [&id](const PluginInfo& entry) { return entry.id == id; }),
                entries_.end());
        }

        std::vector<PluginInfo> PluginRegistry::Snapshot() const
        {
            std::lock_guard<std::mutex> lock(RegistryMutex());
            return entries_;
        }

        PluginRegistry& GetPluginRegistry()
        {
            static PluginRegistry registry;
            return registry;
        }

        ImagePluginClient& GetImagePluginClient()
        {
            static ImagePluginClient client;
            return client;
        }

    } // namespace Plugins
} // namespace Application
