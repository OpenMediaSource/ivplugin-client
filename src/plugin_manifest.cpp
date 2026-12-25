#include "plugin_manifest.h"

#include "imageplugin/types.h"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

namespace Application
{
    namespace Plugins
    {
        namespace
        {
            std::string Trim(const std::string& text)
            {
                const char* whitespace = " \t\r\n";
                const size_t first = text.find_first_not_of(whitespace);
                if (first == std::string::npos)
                    return std::string();
                const size_t last = text.find_last_not_of(whitespace);
                return text.substr(first, last - first + 1);
            }

            std::string Lower(std::string text)
            {
                for (char& ch : text)
                {
                    if (ch >= 'A' && ch <= 'Z')
                        ch = static_cast<char>(ch - 'A' + 'a');
                }
                return text;
            }

            bool ParseInt32(const std::string& text, int32_t& out)
            {
                if (text.empty())
                    return false;
                errno = 0;
                char* end = nullptr;
                const long long value = std::strtoll(text.c_str(), &end, 10);
                if (errno == ERANGE || end == text.c_str() || *end != '\0' ||
                    value < INT32_MIN || value > INT32_MAX)
                    return false;
                out = static_cast<int32_t>(value);
                return true;
            }

            std::string ResolvePath(const std::string& value,
                const std::string& exeDir)
            {
                if (value.empty())
                    return std::string();
                std::filesystem::path path(value);
                if (!path.is_absolute())
                    path = std::filesystem::path(exeDir) / path;
                return path.lexically_normal().string();
            }
        } // namespace

        bool ParseOpcodeName(const std::string& name, uint32_t& opcode)
        {
            const std::string key = Lower(name);
            if (key == "format_convert") opcode = IVP_OP_FORMAT_CONVERT;
            else if (key == "scale") opcode = IVP_OP_SCALE;
            else if (key == "denoise") opcode = IVP_OP_DENOISE;
            else if (key == "restore") opcode = IVP_OP_RESTORE;
            else if (key == "deblur") opcode = IVP_OP_DEBLUR;
            else if (key == "postprocess") opcode = IVP_OP_POSTPROCESS;
            else if (key == "watermark") opcode = IVP_OP_WATERMARK;
            else if (key == "sdr2hdr") opcode = IVP_OP_SDR2HDR;
            else if (key == "hdr2sdr") opcode = IVP_OP_HDR2SDR;
            else if (key == "query_perf") opcode = IVP_OP_QUERY_PERF;
            // AI operations (SDK 1.5.0). They are separate opcodes on purpose:
            // sharing IVP_OP_SCALE / IVP_OP_DENOISE would let a priority tie
            // hand an Anime4K request to the inference plugin.
            else if (key == "ai_superres") opcode = IVP_OP_AI_SUPERRES;
            else if (key == "ai_restore") opcode = IVP_OP_AI_RESTORE;
            else if (key == "ai_denoise") opcode = IVP_OP_AI_DENOISE;
            else if (key == "ai_matting") opcode = IVP_OP_AI_MATTING;
            else if (key == "ai_inpaint") opcode = IVP_OP_AI_INPAINT;
            else if (key == "ai_segment") opcode = IVP_OP_AI_SEGMENT;
            else if (key == "ai_caption") opcode = IVP_OP_AI_CAPTION;
            else if (key == "query_models") opcode = IVP_OP_QUERY_MODELS;
            else return false;
            return true;
        }

        bool ParsePluginManifest(const std::string& path,
            const std::string& pluginBaseDir,
            const std::string& sandboxBaseDir,
            std::vector<PluginManifestEntry>& entries,
            std::vector<PluginManifestIssue>& issues, std::string& error)
        {
            entries.clear();
            issues.clear();
            error.clear();

            std::ifstream file(path, std::ios::binary);
            if (!file)
            {
                error = "failed to open plugin manifest: " + path;
                return false;
            }

            std::set<std::string> seenIds;
            bool sectionOpen = false;
            bool duplicateSection = false;
            std::string sectionId;
            PluginManifestEntry current;

            auto addIssue = [&issues](const std::string& id,
                const std::string& message)
            {
                PluginManifestIssue issue;
                issue.id = id;
                issue.message = message;
                issues.push_back(issue);
            };

            auto flushSection = [&]()
            {
                if (!sectionOpen)
                    return;
                if (!duplicateSection && !sectionId.empty())
                {
                    current.id = sectionId;
                    if (current.modulePath.empty())
                        current.error = "missing path=";
                    entries.push_back(current);
                    seenIds.insert(sectionId);
                }
                current = PluginManifestEntry();
                sectionOpen = false;
                duplicateSection = false;
                sectionId.clear();
            };

            std::string line;
            int lineNumber = 0;
            while (std::getline(file, line))
            {
                ++lineNumber;
                const std::string text = Trim(line);
                if (text.empty() || text[0] == '#' || text[0] == ';')
                    continue;

                if (text[0] == '[')
                {
                    flushSection();
                    if (text.back() != ']')
                    {
                        addIssue(std::string(), "line " +
                            std::to_string(lineNumber) +
                            ": malformed section header");
                        continue;
                    }
                    const std::string id = Trim(
                        text.substr(1, text.size() - 2));
                    if (id.empty())
                    {
                        addIssue(std::string(), "line " +
                            std::to_string(lineNumber) +
                            ": empty section name");
                        continue;
                    }
                    sectionOpen = true;
                    sectionId = id;
                    duplicateSection = seenIds.find(id) != seenIds.end();
                    if (duplicateSection)
                    {
                        addIssue(id, "duplicate plugin id; section on line " +
                            std::to_string(lineNumber) + " ignored");
                    }
                    continue;
                }

                if (!sectionOpen)
                {
                    addIssue(std::string(), "line " +
                        std::to_string(lineNumber) +
                        ": entry outside [section] ignored");
                    continue;
                }
                if (duplicateSection)
                    continue;

                const size_t equals = text.find('=');
                if (equals == std::string::npos)
                {
                    addIssue(sectionId, "line " +
                        std::to_string(lineNumber) +
                        ": expected key=value");
                    continue;
                }
                const std::string key = Lower(Trim(text.substr(0, equals)));
                const std::string value = Trim(text.substr(equals + 1));

                if (key == "path")
                {
                    current.modulePath = ResolvePath(value, pluginBaseDir);
                }
                else if (key == "sandbox")
                {
                    current.sandboxPath = ResolvePath(value, sandboxBaseDir);
                }
                else if (key == "priority")
                {
                    int32_t parsed = 0;
                    if (ParseInt32(value, parsed))
                        current.priority = parsed;
                    else
                        addIssue(sectionId, "line " +
                            std::to_string(lineNumber) +
                            ": invalid priority '" + value + "'");
                }
                else if (key.compare(0, 3, "op.") == 0)
                {
                    const std::string opName = key.substr(3);
                    uint32_t opcode = 0;
                    bool opcodeOk = ParseOpcodeName(opName, opcode);
                    if (!opcodeOk)
                    {
                        const bool numeric = !opName.empty() &&
                            opName.find_first_of("0123456789") == 0;
                        if (numeric)
                        {
                            int32_t parsedOpcode = 0;
                            if (ParseInt32(opName, parsedOpcode) &&
                                parsedOpcode >= 1 && parsedOpcode <= 31)
                            {
                                opcode = static_cast<uint32_t>(parsedOpcode);
                                opcodeOk = true;
                            }
                        }
                    }
                    int32_t parsedPriority = 0;
                    if (!opcodeOk)
                    {
                        addIssue(sectionId, "line " +
                            std::to_string(lineNumber) +
                            ": unknown opcode name '" + opName + "'");
                    }
                    else if (!ParseInt32(value, parsedPriority))
                    {
                        addIssue(sectionId, "line " +
                            std::to_string(lineNumber) +
                            ": invalid priority for op." + opName + " '" +
                            value + "'");
                    }
                    else
                    {
                        current.opPriority[opcode] = parsedPriority;
                    }
                }
                else
                {
                    addIssue(sectionId, "line " +
                        std::to_string(lineNumber) +
                        ": unknown key '" + key + "' ignored");
                }
            }

            flushSection();
            return true;
        }

        bool ParsePluginManifest(const std::string& path,
            const std::string& exeDir,
            std::vector<PluginManifestEntry>& entries,
            std::vector<PluginManifestIssue>& issues, std::string& error)
        {
            return ParsePluginManifest(path, exeDir, exeDir, entries, issues,
                error);
        }
    }
}
