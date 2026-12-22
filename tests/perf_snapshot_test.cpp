// Parser test for the plugin performance snapshot (IVP_OP_QUERY_PERF).
//
// The blob is plugin output, i.e. hostile input: every structural problem has to
// be rejected whole instead of being partially trusted. The cases below build a
// blob by hand so a regression cannot hide behind a working plugin.

#include "plugin_perf.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{
    int Fail(const char* message)
    {
        std::fprintf(stderr, "perf snapshot test: %s\n", message);
        return 1;
    }

    struct BlobBuilder
    {
        std::vector<unsigned char> bytes;

        void Header(uint32_t recordCount, uint32_t sampleCount,
            uint32_t recordSize, uint32_t sampleSize, uint32_t flags)
        {
            IvpPerfHeader header{};
            header.magic = IVP_PERF_MAGIC;
            header.version = IVP_PERF_VERSION;
            header.struct_size = sizeof(IvpPerfHeader);
            header.record_size = recordSize;
            header.sample_size = sampleSize;
            header.record_count = recordCount;
            header.sample_count = sampleCount;
            header.flags = flags;
            header.uptime_us = 1234567;
            header.total_calls = 42;
            header.dropped_samples = 7;
            bytes.resize(sizeof(header));
            std::memcpy(bytes.data(), &header, sizeof(header));
        }

        void Record(uint32_t opcode, const char* name, uint64_t count,
            uint64_t failures, double totalUs, uint32_t stride)
        {
            IvpPerfRecord record{};
            record.struct_size = sizeof(IvpPerfRecord);
            record.opcode = opcode;
            record.count = count;
            record.failures = failures;
            record.last_us = 500.0;
            record.min_us = 400.0;
            record.max_us = 700.0;
            record.total_us = totalUs;
            record.gpu_last_us = 450.0;
            record.gpu_total_us = 450.0 * static_cast<double>(count);
            std::snprintf(record.name, sizeof(record.name), "%s", name);
            Append(&record, sizeof(record), stride);
        }

        void Sample(uint32_t opcode, uint64_t seq, uint64_t startUs,
            uint64_t durationUs, uint32_t stride)
        {
            IvpPerfSample sample{};
            sample.struct_size = sizeof(IvpPerfSample);
            sample.opcode = opcode;
            sample.seq = seq;
            sample.start_us = startUs;
            sample.duration_us = durationUs;
            sample.gpu_us = durationUs / 2;
            Append(&sample, sizeof(sample), stride);
        }

    private:
        void Append(const void* data, size_t size, uint32_t stride)
        {
            const size_t offset = bytes.size();
            // stride larger than the known struct models a newer plugin that
            // appended fields: the parser must skip the padding.
            bytes.resize(offset + (stride != 0 ? stride : size), 0);
            std::memcpy(bytes.data() + offset, data, size);
        }
    };

    bool ExpectRejected(const std::vector<unsigned char>& blob,
        const char* what)
    {
        Application::Plugins::PluginPerfSnapshot snapshot;
        // Sentinels: a rejected blob must not touch the caller's snapshot.
        snapshot.pluginId = "untouched";
        std::string error;
        const bool parsed = Application::Plugins::ParsePluginPerfSnapshot(
            blob.data(), blob.size(), snapshot, &error);
        if (parsed)
        {
            std::fprintf(stderr, "perf snapshot test: %s was accepted\n", what);
            return false;
        }
        if (error.empty())
        {
            std::fprintf(stderr, "perf snapshot test: %s gave no reason\n", what);
            return false;
        }
        if (snapshot.pluginId != "untouched")
        {
            std::fprintf(stderr,
                "perf snapshot test: %s touched the output\n", what);
            return false;
        }
        return true;
    }
}

int main()
{
    using namespace Application::Plugins;

    const uint32_t paddedRecord = sizeof(IvpPerfRecord) + 16;
    const uint32_t paddedSample = sizeof(IvpPerfSample) + 8;

    // ---- Valid snapshot, padded strides (forward compatibility) -------------
    {
        BlobBuilder builder;
        builder.Header(2, 3, paddedRecord, paddedSample,
            IVP_PERF_FLAG_GPU_TIMING);
        builder.Record(IVP_OP_SCALE, "scale", 4, 1, 2400.0, paddedRecord);
        builder.Record(IVP_OP_SDR2HDR, "sdr2hdr", 1, 0, 120.0, paddedRecord);
        builder.Sample(IVP_OP_SCALE, 7, 1000, 640, paddedSample);
        builder.Sample(IVP_OP_SCALE, 8, 2000, 610, paddedSample);
        builder.Sample(IVP_OP_SDR2HDR, 9, 3000, 120, paddedSample);

        PluginPerfSnapshot snapshot;
        std::string error;
        if (!ParsePluginPerfSnapshot(builder.bytes.data(),
                builder.bytes.size(), snapshot, &error))
        {
            std::fprintf(stderr, "perf snapshot test: valid blob rejected: %s\n",
                error.c_str());
            return 1;
        }
        if (snapshot.ops.size() != 2 || snapshot.samples.size() != 3)
            return Fail("section counts were not preserved");
        if (snapshot.uptimeUs != 1234567 || snapshot.totalCalls != 42 ||
            snapshot.droppedSamples != 7)
            return Fail("header counters were not copied");
        if (!snapshot.gpuTiming || snapshot.truncated)
            return Fail("header flags were misread");
        const PluginPerfOp* scale = snapshot.Find(IVP_OP_SCALE);
        if (scale == nullptr || scale->name != "scale" || scale->count != 4 ||
            scale->failures != 1 || scale->totalUs != 2400.0)
            return Fail("scale record was misread");
        if (scale->AverageUs() != 600.0)
            return Fail("average was not derived from count and total");
        if (snapshot.Find(IVP_OP_DENOISE) != nullptr)
            return Fail("absent opcode was reported as present");
        if (snapshot.samples[2].opcode != IVP_OP_SDR2HDR ||
            snapshot.samples[2].seq != 9 ||
            snapshot.samples[2].gpuUs != 60)
            return Fail("sample fields were misread");
    }

    // ---- Truncated sample section ------------------------------------------
    {
        BlobBuilder builder;
        builder.Header(1, 2, sizeof(IvpPerfRecord), sizeof(IvpPerfSample), 0);
        builder.Record(IVP_OP_SCALE, "scale", 1, 0, 500.0,
            sizeof(IvpPerfRecord));
        builder.Sample(IVP_OP_SCALE, 1, 0, 500, sizeof(IvpPerfSample));
        builder.bytes.resize(builder.bytes.size() - 8);  // one sample short
        if (!ExpectRejected(builder.bytes, "truncated samples"))
            return 1;
    }

    // ---- Short buffer, bad magic, bad version, bad strides, too many ops ----
    {
        BlobBuilder builder;
        builder.Header(1, 0, sizeof(IvpPerfRecord), sizeof(IvpPerfSample), 0);
        builder.Record(IVP_OP_SCALE, "scale", 1, 0, 500.0,
            sizeof(IvpPerfRecord));

        std::vector<unsigned char> shortBlob = builder.bytes;
        shortBlob.resize(sizeof(IvpPerfHeader) / 2);
        if (!ExpectRejected(shortBlob, "short header"))
            return 1;

        std::vector<unsigned char> badMagic = builder.bytes;
        const uint32_t wrongMagic = IVP_PERF_MAGIC ^ 0x1u;
        std::memcpy(badMagic.data(), &wrongMagic, sizeof(wrongMagic));
        if (!ExpectRejected(badMagic, "bad magic"))
            return 1;

        std::vector<unsigned char> badVersion = builder.bytes;
        const uint32_t wrongVersion = IVP_PERF_VERSION + 1u;
        std::memcpy(badVersion.data() + 4, &wrongVersion,
            sizeof(wrongVersion));
        if (!ExpectRejected(badVersion, "unsupported version"))
            return 1;

        std::vector<unsigned char> narrowRecord = builder.bytes;
        const uint32_t narrowStride =
            static_cast<uint32_t>(sizeof(IvpPerfRecord) - 1);
        std::memcpy(narrowRecord.data() + 12, &narrowStride,
            sizeof(narrowStride));
        if (!ExpectRejected(narrowRecord, "narrow record stride"))
            return 1;

        std::vector<unsigned char> narrowSample = builder.bytes;
        const uint32_t narrowSampleStride =
            static_cast<uint32_t>(sizeof(IvpPerfSample) - 1);
        std::memcpy(narrowSample.data() + 20, &narrowSampleStride,
            sizeof(narrowSampleStride));
        if (!ExpectRejected(narrowSample, "narrow sample stride"))
            return 1;

        std::vector<unsigned char> tooManyOps = builder.bytes;
        const uint32_t oversizedCount = IVP_MAX_PERF_RECORDS + 1;
        std::memcpy(tooManyOps.data() + 16, &oversizedCount,
            sizeof(oversizedCount));
        if (!ExpectRejected(tooManyOps, "record count over the limit"))
            return 1;

        if (!ExpectRejected(std::vector<unsigned char>(), "empty blob"))
            return 1;
    }

    std::printf("perf snapshot test: ok\n");
    return 0;
}
