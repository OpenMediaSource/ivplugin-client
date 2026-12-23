#include "plugin_manifest.h"
#include "imageplugin/types.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace
{
    int Fail(const char* message)
    {
        std::fprintf(stderr, "manifest test: %s\n", message);
        return 1;
    }
}

int main()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path tempRoot = fs::temp_directory_path(ec) /
        "ivplugin-client-manifest-test";
    if (ec)
        return Fail("no temporary directory");
    fs::remove_all(tempRoot, ec);
    fs::create_directories(tempRoot, ec);
    if (ec)
        return Fail("failed to create temporary directory");

    const fs::path exeDir = tempRoot / "bin";
    fs::create_directories(exeDir, ec);
    const fs::path manifestPath = tempRoot / "plugins.conf";
    const fs::path absolutePlugin =
        (tempRoot / "plugins" / "b" / "b.dll").lexically_normal();

    {
        std::ofstream file(manifestPath, std::ios::binary);
        file << "# comment\n\n"
                "[alpha]\n"
                "path=plugins/alpha/a.dll\n"
                "sandbox=host.exe\n"
                "priority=20\n"
                "op.scale=40\n"
                "op.sdr2hdr=-5\n"
                "op.9=30\n"
                "\n"
                "[beta]\n"
                "path=" << absolutePlugin.string() << "\n"
                "priority=10\n";
    }

    std::vector<Application::Plugins::PluginManifestEntry> entries;
    std::vector<Application::Plugins::PluginManifestIssue> issues;
    std::string error;
    if (!Application::Plugins::ParsePluginManifest(manifestPath.string(),
            exeDir.string(), entries, issues, error))
        return Fail("valid manifest was rejected");
    if (!issues.empty())
        return Fail("valid manifest produced warnings");
    if (entries.size() != 2)
        return Fail("expected two entries");
    const Application::Plugins::PluginManifestEntry& alpha = entries[0];
    if (alpha.id != "alpha" || alpha.priority != 20 || !alpha.error.empty())
        return Fail("alpha fields were parsed incorrectly");
    const std::string expectedAlphaPath =
        (fs::path(exeDir) / "plugins" / "alpha" / "a.dll")
            .lexically_normal().string();
    if (alpha.modulePath != expectedAlphaPath)
        return Fail("relative module path was not resolved against exeDir");
    const std::string expectedSandbox =
        (fs::path(exeDir) / "host.exe").lexically_normal().string();
    if (alpha.sandboxPath != expectedSandbox)
        return Fail("relative sandbox path was not resolved against exeDir");
    if (alpha.opPriority.size() != 3 ||
        alpha.opPriority.at(IVP_OP_SCALE) != 40 ||
        alpha.opPriority.at(IVP_OP_SDR2HDR) != -5 ||
        alpha.opPriority.at(IVP_OP_HDR2SDR) != 30)
        return Fail("per-op priorities were parsed incorrectly");
    const std::string expectedBetaPath = absolutePlugin.string();
    if (entries[1].id != "beta" ||
        entries[1].modulePath != expectedBetaPath ||
        entries[1].priority != 10)
        return Fail("absolute path entry was parsed incorrectly");

    {
        // macOS app bundle layout: plugin assets resolve from the directory
        // containing the .app, while sandbox= still resolves from Contents/MacOS.
        const fs::path pluginRoot = tempRoot / "install";
        const fs::path bundleManifest = pluginRoot / "plugins" / "plugins.conf";
        fs::create_directories(bundleManifest.parent_path(), ec);
        std::ofstream file(bundleManifest, std::ios::binary);
        file << "[imagegl]\n"
                "path=plugins/imagegl/libimagegl_plugin.dylib\n"
                "sandbox=ivplugin-host\n"
                "priority=15\n";
    }
    {
        const fs::path pluginRoot = tempRoot / "install";
        const fs::path bundleManifest = pluginRoot / "plugins" / "plugins.conf";
        if (!Application::Plugins::ParsePluginManifest(bundleManifest.string(),
                pluginRoot.string(), exeDir.string(), entries, issues, error))
            return Fail("bundle-layout manifest was rejected");
        if (!issues.empty() || entries.size() != 1)
            return Fail("bundle-layout manifest produced unexpected entries");
        const std::string expectedPlugin =
            (pluginRoot / "plugins" / "imagegl" / "libimagegl_plugin.dylib")
                .lexically_normal().string();
        const std::string expectedSandbox =
            (fs::path(exeDir) / "ivplugin-host").lexically_normal().string();
        if (entries[0].modulePath != expectedPlugin ||
            entries[0].sandboxPath != expectedSandbox)
            return Fail("bundle-layout paths were resolved against wrong bases");
    }

    std::string badManifest = (tempRoot / "bad.conf").string();
    {
        std::ofstream file(badManifest, std::ios::binary);
        file << "orphan=1\n"
                "[broken\n"
                "[first]\n"
                "path=a.dll\n"
                "priority=oops\n"
                "op.nope=1\n"
                "unknown=value\n"
                "[first]\n"
                "path=b.dll\n"
                "[missing]\n"
                "priority=3\n";
    }
    if (!Application::Plugins::ParsePluginManifest(badManifest,
            exeDir.string(), entries, issues, error))
        return Fail("manifest with warnings should still be parsed");
    if (entries.size() != 2 ||
        entries[0].id != "first" || entries[0].priority != 0 ||
        !entries[0].error.empty())
        return Fail("bad manifest entries were misclassified");
    if (entries[1].id != "missing" || entries[1].error != "missing path=")
        return Fail("missing path= should be a per-entry error");
    if (issues.size() < 5)
        return Fail("expected syntax and value warnings");

    if (Application::Plugins::ParsePluginManifest(
            (tempRoot / "absent.conf").string(), exeDir.string(),
            entries, issues, error))
        return Fail("missing manifest should fail to open");
    if (error.empty())
        return Fail("missing manifest should report an error");

    uint32_t opcode = 0;
    if (!Application::Plugins::ParseOpcodeName("Format_Convert", opcode) ||
        opcode != IVP_OP_FORMAT_CONVERT)
        return Fail("opcode name lookup is not case-insensitive");
    if (Application::Plugins::ParseOpcodeName("unknown", opcode))
        return Fail("unknown opcode name was accepted");

    fs::remove_all(tempRoot, ec);
    std::printf("manifest test: ok\n");
    return 0;
}
