# ivplugin-client

Client library for the out-of-process image plugin host defined by
[image-plugin-sdk](https://github.com/OpenMediaSource/image-plugin-sdk).

It is the half that lives inside the application: it discovers a plugin module
and the sandbox executable, spawns the sandbox lazily, speaks the framed
protocol over its stdin/stdout and exposes typed operations. It knows nothing
about a particular application, image format library or GUI toolkit, so a viewer,
a CLI or a batch service can link it as is.

```text
+------------------+   frames over stdin/stdout   +----------------+   C ABI   +-------------+
| your application | <--------------------------> | ivplugin-host  | <-------> | plugin.dll  |
| (this library)   |                              | (sandbox)      |           | (.so/.dll)  |
+------------------+                              +----------------+           +-------------+
```

The sandbox executable and the transfer benchmark live in the separate
[ivplugin-host](https://github.com/OpenMediaSource/ivplugin-host) repository. This
repository ships no executable.

## Layout

```
include/imageplugin_client.h   ImagePluginClient, PluginRegistry, op parameter
                               structs, arena allocator (ivp_host_arena_*)
include/plugin_manifest.h       plugins.conf parser (sections, paths, priorities)
include/plugin_perf.h           IVP_OP_QUERY_PERF blob -> PluginPerfSnapshot parser
include/plugin_format.h         IVP_FORMAT_* rules for the format-convert op
include/plugin_wire_ext.h       Compatibility shim: re-exports the SDK's
                               <imageplugin/wire_ext.h>
include/ivplugin_log.h          LOGI/LOGE shim: consumer log.h or stderr
src/imageplugin_host.cpp        host.h implementation: process, pipes, arena, framing
src/imageplugin_client.cpp      High-level multi-plugin dispatcher on top of it
src/plugin_manifest.cpp         Manifest parsing and opcode-name resolution
tests/client_smoke.cpp          Links the library and checks a clean failure path
tests/plugin_manifest_test.cpp  Manifest syntax, path resolution and warnings
```

One CMake target, plus an alias:

| Target | Type | Notes |
|--------|------|-------|
| `imageplugin_runtime` | static lib | Public headers, `ImagePluginSdk` transitive |
| `ivplugin::client` | alias | Same target under a namespaced name |

## Build

```bash
git submodule update --init --recursive

cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure

# single-config generators
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Options: `IVPLUGIN_SDK_DIR` (SDK checkout, defaults to `./image-plugin-sdk`) and
`IVPLUGIN_BUILD_TESTS` (`ON`).

## Consuming

```cmake
add_subdirectory(third_party/ivplugin-client)
target_link_libraries(MyApp PRIVATE imageplugin_runtime)

# Route LOGI/LOGE into the application's own logger, e.g. a file sink:
target_compile_definitions(imageplugin_runtime PRIVATE IVPLUGIN_USE_EXTERNAL_LOG)
target_include_directories(imageplugin_runtime PRIVATE <path-to-log-h>)
```

Without `IVPLUGIN_USE_EXTERNAL_LOG` the library writes to stderr, which is what a
standalone tool or a test wants.

At runtime the library discovers a list of plugins. Each entry owns its own
`IvpHost` sandbox, so one plugin crashing or timing out does not take the others
down with it.

Discovery order:

1. `IMAGEVIEWER_PLUGIN_MANIFEST` (explicit path; missing/invalid is a diagnostic,
   never a silent fallback; `path=`/`sandbox=` still resolve against `<exeDir>`);
2. on macOS, when `<exeDir>` is an app bundle's `Contents/MacOS`, the sibling
   layout `<app-parent>/plugins/plugins.conf` (plugins live beside the signed
   `.app`, not inside it); its `path=` resolves against `<app-parent>` while
   `sandbox=` still resolves against `<exeDir>`;
3. `<exeDir>/plugins/plugins.conf`;
4. legacy single-plugin lookup when no manifest exists: `IMAGEVIEWER_PLUGIN_DLL`,
   otherwise `IMAGEVIEWER_PLUGIN_DIR`, otherwise `plugins/imagegl/`, `plugins/`
   and the application directory. On macOS the external
   `<app-parent>/plugins/imagegl/` candidates are tried before the in-bundle
   locations.

Plugin file names are `imagegl_plugin.dll` (Windows),
`libimagegl_plugin.so` (Linux) and `libimagegl_plugin.dylib` (macOS); the sandbox
is `ivplugin-host.exe` on Windows and `ivplugin-host` elsewhere.

`plugins.conf` is line-oriented, comment lines start with `#` or `;`. Relative
`path=` values resolve against the plugin root (`<exeDir>`, or `<app-parent>` for
the macOS external manifest); relative `sandbox=` values always resolve against
`<exeDir>`:

```ini
[imagegl]
path=plugins/imagegl/imagegl_plugin.dll
sandbox=ivplugin-host.exe
priority=20
op.scale=30

[other]
path=plugins/other/other_plugin.dll
priority=10
```

- `priority` defaults to `0`; larger values win. Ties keep manifest order.
- `op.<name>=<priority>` overrides the default priority for one operation.
  Names are case-insensitive: `format_convert`, `scale`, `denoise`, `restore`,
  `deblur`, `postprocess`, `watermark`, `sdr2hdr`, `hdr2sdr` (a numeric opcode
  from 1 to 31 is also accepted).
- Missing `path=` or syntax warnings appear as a `plugins.conf` diagnostic row in
  `PluginRegistry` instead of being hidden.
- Environment overrides: `IMAGEVIEWER_PLUGIN_SANDBOX` overrides the sandbox for
  every entry; `IMAGEVIEWER_PLUGIN_DLL` overrides the `imagegl` entry or appends
  it at priority 0.

An unavailable host is retried on the next operation after a 2 second cooldown.
Nothing throws; failures are reported through return values, out-strings,
`LastError()` and the per-plugin registry rows.

## API

```cpp
using namespace Application::Plugins;

ImagePluginClient& client = GetImagePluginClient();
if (!client.Initialize())            // spawn the sandbox, HELLO handshake
    return client.LastError();

if (client.HasOp(IVP_OP_SCALE))      // capabilities reported by the plugin
    client.Scale(rgba, w, h, out, w * 2, h * 2, ScaleParams{}, error);
```

Operations: `Scale`, `Restore`, `Denoise`, `Deblur`, `Postprocess`, `Watermark`,
`Sdr2Hdr`, `Hdr2Sdr`, `FormatConvert`. `QueryPerf` is a query-class opcode: it
reuses the invoke path but is not an image operation. Each operation selects the highest
priority available host advertising the matching `IVP_CAP_*` bit; a business
failure does not silently fall back to a lower-priority plugin, while transport
failures retire only that sandbox. Hosts can run in parallel; calls on one host
are serialized. `CancelCurrent()` may be called from another thread while an
invoke is blocked.

`AllocateArena` / `ReleaseArena` hand out pixels inside a shared arena mapped by
a sandbox: the plugin reads and writes that memory directly, so the pixels never
cross a pipe. `AllocateArenaFor(opcode, bytes)` picks the same host that will
execute `opcode`, so the allocation is owned by the consuming sandbox. Returns
`nullptr` when the arena is unavailable (Linux, an older sandbox, or
`IMAGEVIEWER_PLUGIN_ARENA_MB=0`); callers then fall back to ordinary buffers.
`ReleaseArena` locates the owning host across all live sandboxes.

`QueryPerf` / `CachedPerf` fetch a plugin's own performance snapshot:
`QueryPerf` sends `IVP_OP_QUERY_PERF` with a `IvpQueryPerfConfig`, parses the
`imageplugin/perf.h` blob out of a single output buffer and (on success) stores
it for `CachedPerf`. Timing happens inside the plugin - the client never
instruments its own call path - so the numbers cover the work itself rather than
queueing and pipe latency. `PluginInfo::hasPerfQuery` tells a UI whether the
loaded plugin answers the query at all; `QueryPerf` fails cleanly when no host
advertises `IVP_CAP_QUERY_PERF`. Pass `PerfQueryOptions::includeSamples` to also
receive the newest per-call samples and `reset` to zero the plugin counters
after the snapshot is taken.

`PluginRegistry` publishes one entry per plugin for UI consumption (id, name,
version, path, priority, capabilities, failure reason, reload callback). It is
optional: a headless consumer can ignore it. `ReloadPlugin(id)` refreshes one
entry from the manifest, while an empty id (and the `plugins.conf` diagnostic
row) performs a full rediscovery; newly added ids in a single-id reload require
a full reload or restart. `Shutdown()` and `Initialize()` are serialized, and
reloading keeps the published row visible when the updated entry is invalid.

## Wire extensions

The negotiated transport bits live in the contract now:
`<imageplugin/wire_ext.h>` (SDK 1.1.0). This repository re-exports them through
`plugin_wire_ext.h` for older sources; new code should include the SDK header.

| Flag | Direction | Meaning |
|------|-----------|---------|
| `IVP_BUFFER_FLAG_OMIT_DATA` | client -> sandbox | Output descriptor arrives without capacity bytes; the sandbox allocates locally and streams pixels back |
| `IVP_ACK_FLAG_STREAM_OUTPUTS` | sandbox -> client | Sandbox understands `OMIT_DATA` |
| `IVP_BUFFER_FLAG_SHARED` | client -> sandbox | Pixels live in the shared arena at `desc.offset`; nothing travels on the wire |
| `IVP_ACK_FLAG_SHARED_ARENA` | sandbox -> client | Sandbox can map the arena section |
| `IVP_MSG_ATTACH` | client -> sandbox | Map this section once, before the first `INVOKE` |

Handing regions out of the mapped section is host runtime behaviour, not
protocol: `ivp_host_arena_alloc` / `ivp_host_arena_free` are declared by
`imageplugin_client.h`.

## Compatibility

- This library and the `ivplugin-host` sandbox are two halves of one protocol.
  They are developed together; an extension is only active when the sandbox
  advertises the matching `HELLO_ACK` bit, so an older sandbox silently keeps the
  previous transport instead of failing.
- Wire structs are fixed-width, `struct_size`-versioned and append-only.
- The protocol version, the plugin ABI and the extension bits come from
  image-plugin-sdk; do not fork them here. Additive behaviour belongs in
  `<imageplugin/wire_ext.h>` and is negotiated, never assumed.
- Neither half includes the other repository: the sandbox compiles against the
  SDK alone.
- The sandbox reserves stdout for protocol bytes; diagnostics go to stderr.

## License

MIT — see `LICENSE`.