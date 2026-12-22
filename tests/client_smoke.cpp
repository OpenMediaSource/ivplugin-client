// Link/smoke test for the client library.
//
// It runs without a sandbox or a plugin on disk on purpose: the point is to
// prove the library links on its own (no application logging or image framework
// symbols) and that a failed discovery degrades to Available() == false with a
// readable reason instead of throwing or aborting.

#include "imageplugin_client.h"
#include "plugin_format.h"

#include <cstdio>
#include <string>

int main()
{
    Application::Plugins::ImagePluginClient& client =
        Application::Plugins::GetImagePluginClient();

    // Nothing is installed next to this test binary, so initialisation must
    // fail cleanly and say why.
    const bool available = client.Initialize();
    if (available)
    {
        std::fprintf(stderr, "smoke: unexpected plugin found: %s\n",
            client.LastError().c_str());
        client.Shutdown();
        return 1;
    }

    const std::string& error = client.LastError();
    if (error.empty())
    {
        std::fprintf(stderr, "smoke: failed without a reason\n");
        return 1;
    }

    std::printf("smoke: unavailable as expected (%s)\n", error.c_str());

    // A performance query without a plugin must fail cleanly and leave the
    // caller's snapshot untouched - a panel polls this every second.
    {
        Application::Plugins::PerfQueryOptions options;
        Application::Plugins::PluginPerfSnapshot snapshot;
        std::string perfError;
        if (client.QueryPerf(options, snapshot, perfError))
        {
            std::fprintf(stderr, "smoke: QueryPerf succeeded without a plugin\n");
            client.Shutdown();
            return 1;
        }
        if (perfError.empty() || snapshot.Valid())
        {
            std::fprintf(stderr,
                "smoke: QueryPerf failed without a reason or wrote a snapshot\n");
            client.Shutdown();
            return 1;
        }
        if (!client.HasOp(IVP_OP_QUERY_PERF))
        {
            std::printf("smoke: QueryPerf refused as expected (%s)\n",
                perfError.c_str());
        }
    }
    std::printf("smoke: format-convert rule rgba8 -> nv12 = %d\n",
        Application::Plugins::IvpFormatConvertSupported(
            IVP_FORMAT_RGBA8, IVP_FORMAT_NV12) ? 1 : 0);
    client.Shutdown();
    return 0;
}