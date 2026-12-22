#ifndef IMAGEVIEW_PLUGIN_PERF_H
#define IMAGEVIEW_PLUGIN_PERF_H

// Snapshot of the plugin's own performance counters (IVP_OP_QUERY_PERF).
//
// The plugin owns the timers: it measures every invoke() with its steady clock
// and, when the platform allows it, accumulates GPU time from timer queries.
// The host's job is only to ask and parse, so a plugin-side stall or a slow GPU
// stage shows up here instead of being hidden inside one round-trip number.
//
// The wire layout lives in <imageplugin/perf.h>. This header turns that blob
// into something an application can hand to a UI, and validates it defensively:
// a plugin is hostile input, so a malformed snapshot is rejected whole rather
// than partially trusted.

#include "imageplugin/perf.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace Application
{
    namespace Plugins
    {
        struct PerfQueryOptions
        {
            // Clear the plugin's counters and sample ring after the snapshot.
            bool reset = false;
            // Ask for the per-call sample ring, not just the aggregates.
            bool includeSamples = true;
            // 0 = every opcode.
            uint32_t opcodeFilter = 0;
            // Sample budget; 0 means "aggregates only".
            uint32_t maxSamples = 0;
            // Output capacity handed to the plugin. The default fits the
            // reference ring (header + aggregates + 512 samples).
            size_t capacityBytes = IVP_PERF_SNAPSHOT_BYTES;
        };

        struct PluginPerfOp
        {
            uint32_t opcode = 0;
            std::string name;
            uint64_t count = 0;      // completed calls, failures included
            uint64_t failures = 0;
            double lastUs = 0.0;
            double minUs = 0.0;
            double maxUs = 0.0;
            double totalUs = 0.0;
            double gpuLastUs = 0.0;
            double gpuTotalUs = 0.0;

            // Derived on purpose: the plugin never stores an average, so there
            // is exactly one source of truth.
            double AverageUs() const
            {
                return count != 0 ? totalUs / static_cast<double>(count) : 0.0;
            }
        };

        struct PluginPerfSample
        {
            uint32_t opcode = 0;
            uint64_t seq = 0;
            uint64_t startUs = 0;
            uint64_t durationUs = 0;
            uint64_t gpuUs = 0;
        };

        struct PluginPerfSnapshot
        {
            // Which plugin answered, and when the host received the answer. The
            // timeline is laid out from hostRecvMs: plugin timestamps come from
            // a different clock and are only good for durations.
            std::string pluginId;
            std::string pluginName;
            std::string pluginVersion;
            int64_t hostRecvMs = 0;

            uint64_t uptimeUs = 0;
            uint64_t totalCalls = 0;
            uint64_t droppedSamples = 0;
            bool truncated = false;
            bool gpuTiming = false;

            std::vector<PluginPerfOp> ops;
            std::vector<PluginPerfSample> samples;

            bool Valid() const { return !pluginId.empty(); }

            const PluginPerfOp* Find(uint32_t opcode) const
            {
                for (const PluginPerfOp& op : ops)
                {
                    if (op.opcode == opcode)
                        return &op;
                }
                return nullptr;
            }
        };

        namespace PerfDetail
        {
            inline std::string FixedName(const char* text, size_t capacity)
            {
                size_t length = 0;
                while (length < capacity && text[length] != '\0')
                    ++length;
                return std::string(text, length);
            }
        }

        // Parses one snapshot blob. Returns false and leaves `out` untouched on
        // any structural problem: short buffer, bad magic/version, a record
        // stride smaller than the known struct, a count past the limit, or a
        // section that would run past the end of the blob.
        inline bool ParsePluginPerfSnapshot(const void* data, size_t bytes,
            PluginPerfSnapshot& out, std::string* error)
        {
            const auto fail = [error](const char* why)
            {
                if (error != nullptr)
                    *error = why;
                return false;
            };

            if (data == nullptr || bytes < sizeof(IvpPerfHeader))
                return fail("performance snapshot is too short");

            IvpPerfHeader header{};
            std::memcpy(&header, data, sizeof(header));
            if (header.magic != IVP_PERF_MAGIC)
                return fail("performance snapshot has a bad magic");
            if (header.version != IVP_PERF_VERSION)
                return fail("performance snapshot version is not supported");
            if (header.record_size < sizeof(IvpPerfRecord) ||
                header.sample_size < sizeof(IvpPerfSample))
                return fail("performance snapshot has a bad record stride");
            if (header.record_count > IVP_MAX_PERF_RECORDS)
                return fail("performance snapshot has too many records");

            const uint64_t recordsBytes =
                static_cast<uint64_t>(header.record_count) * header.record_size;
            const uint64_t samplesBytes =
                static_cast<uint64_t>(header.sample_count) * header.sample_size;
            const uint64_t needed = static_cast<uint64_t>(sizeof(IvpPerfHeader)) +
                recordsBytes + samplesBytes;
            if (needed > bytes)
                return fail("performance snapshot is truncated");

            PluginPerfSnapshot snapshot;
            snapshot.uptimeUs = header.uptime_us;
            snapshot.totalCalls = header.total_calls;
            snapshot.droppedSamples = header.dropped_samples;
            snapshot.truncated = (header.flags & IVP_PERF_FLAG_TRUNCATED) != 0;
            snapshot.gpuTiming = (header.flags & IVP_PERF_FLAG_GPU_TIMING) != 0;

            const unsigned char* cursor =
                static_cast<const unsigned char*>(data) + sizeof(IvpPerfHeader);
            snapshot.ops.reserve(header.record_count);
            for (uint32_t i = 0; i < header.record_count; ++i)
            {
                IvpPerfRecord record{};
                std::memcpy(&record, cursor, sizeof(record));
                cursor += header.record_size;

                PluginPerfOp op;
                op.opcode = record.opcode;
                op.name = PerfDetail::FixedName(record.name,
                    IVP_PERF_NAME_MAX);
                op.count = record.count;
                op.failures = record.failures;
                op.lastUs = record.last_us;
                op.minUs = record.min_us;
                op.maxUs = record.max_us;
                op.totalUs = record.total_us;
                op.gpuLastUs = record.gpu_last_us;
                op.gpuTotalUs = record.gpu_total_us;
                snapshot.ops.push_back(std::move(op));
            }

            snapshot.samples.reserve(header.sample_count);
            for (uint32_t i = 0; i < header.sample_count; ++i)
            {
                IvpPerfSample record{};
                std::memcpy(&record, cursor, sizeof(record));
                cursor += header.sample_size;

                PluginPerfSample sample;
                sample.opcode = record.opcode;
                sample.seq = record.seq;
                sample.startUs = record.start_us;
                sample.durationUs = record.duration_us;
                sample.gpuUs = record.gpu_us;
                snapshot.samples.push_back(sample);
            }

            if (error != nullptr)
                error->clear();
            out = std::move(snapshot);
            return true;
        }

    } // namespace Plugins
} // namespace Application

#endif // IMAGEVIEW_PLUGIN_PERF_H
