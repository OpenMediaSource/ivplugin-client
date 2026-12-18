#ifndef IMAGEVIEW_PLUGIN_MANIFEST_H
#define IMAGEVIEW_PLUGIN_MANIFEST_H

// Line-oriented plugin manifest shared by the client dispatcher and its tests.
//
// Format (INI-like, no JSON dependency):
//   [imagegl]
//   path=plugins/imagegl/imagegl_plugin.dll
//   sandbox=ivplugin-host.exe
//   priority=10
//   op.scale=20
//
// Relative paths are resolved against the application directory (exeDir), the
// same base used by the legacy plugin discovery. Unknown keys and invalid
// numbers are reported as warnings; a section without a module path still
// produces an entry with `error` set so the UI can show why it was rejected.

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Application
{
    namespace Plugins
    {
        struct PluginManifestEntry
        {
            std::string id;
            std::string modulePath;   // resolved path, empty when missing path=
            std::string sandboxPath;  // resolved path, empty = default sandbox
            int32_t priority = 0;
            std::map<uint32_t, int32_t> opPriority;
            std::string error;        // non-empty = validation error for this id
        };

        struct PluginManifestIssue
        {
            std::string id;
            std::string message;
        };

        // Maps a manifest op name (case-insensitive, e.g. "scale") to IVP_OP_*.
        // Numeric opcodes are handled by the parser directly.
        bool ParseOpcodeName(const std::string& name, uint32_t& opcode);

        // Opens and parses `path`. Returns false only when the file cannot be
        // read; syntax problems and invalid values are accumulated in `issues`
        // and per-section validation errors live on the returned entries.
        bool ParsePluginManifest(const std::string& path,
            const std::string& exeDir,
            std::vector<PluginManifestEntry>& entries,
            std::vector<PluginManifestIssue>& issues, std::string& error);
    }
}

#endif // IMAGEVIEW_PLUGIN_MANIFEST_H
