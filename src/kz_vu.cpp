#include "kz_vu.h"

#include "kzvu.h"
#include "kzvu0_capture.h"

#include "ps2_runtime.h"
#include "runtime/ps2_host_vu.h"
#include "runtime/ps2_host_vu0.h"
#include "runtime/ps2_dma_stats.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <utility>

namespace
{
    PS2Runtime *g_runtime = nullptr;
    uint64_t g_codeGeneration = ~0ull;
    bool g_vu1WatchdogTripped = false;
    constexpr uint32_t kSliceCycles = 65536u;
    constexpr uint32_t kDefaultProgramCycleLimit = 3000000u;
    uint32_t g_programCycleLimit = kDefaultProgramCycleLimit;

    void onXgkick(void *, const uint8_t *packet, uint32_t bytes, uint32_t)
    {
        static const bool dmaStats = ps2DmaStatsEnabled();
        if (dmaStats)
        {
            PS2DmaStats &st = ps2DmaStats();
            st.vu1Xgkick.fetch_add(1, std::memory_order_relaxed);
            st.vu1XgkickBytes.fetch_add(bytes, std::memory_order_relaxed);
            if (bytes >= 16u)
            {
                uint64_t tag = 0;
                std::memcpy(&tag, packet, sizeof(tag));
                if ((tag >> 46) & 1u)
                    st.vu1XgkickPrim[(tag >> 47) & 7u].fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (g_runtime)
            g_runtime->memory().submitGifPacket(GifPathId::Path1, packet, bytes);
    }

    constexpr uint32_t kDefaultVu1CacheMB = 256;

    // KZ_VU_STATS=1: every 10 s one line about microVU1's recompiler activity (all on the VU1 thread): MSCAL/MSCNT calls,
    // how many of them emitted JIT code and how much, code cache resets, new microPrograms, MPG generation changes.
    // The first KZ_VU_STATS_DIFF (default 40) new programs also log which micro-memory word differs from the newest
    // cached program for the same start PC (why the cached one did not match).
    struct Vu1Stats
    {
        bool enabled = false;
        int diffBudget = 40;
        uint64_t calls = 0, emitting = 0, bytes = 0, resets = 0, created = 0, generations = 0, sameContentMpg = 0;
        uint64_t lastCode = 0;
        uint32_t lastCreated = 0;
        uint64_t lastCmpCalls = 0, lastCmpBytes = 0, lastCmpCycles = 0; // KZVU_SEARCH_STATS builds only
        uint64_t lastMemo[6] = {}, lastMemoCycles = 0;
        std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point start = last;
    };
    Vu1Stats g_vu1Stats;

    struct Vu1WatchdogCapture
    {
        bool valid = false;
        bool hasRuntimeState = false;
        uint64_t callSequence = 0u;
        uint32_t startPc = 0u;
        uint32_t top = 0u;
        uint32_t itop = 0u;
        uint32_t fbrst = 0u;
        uint64_t codeGeneration = 0u;
        uint32_t headerQw = 0u;
        uint32_t header[4] = {};
        VIFRegisters vif{};
        Vif1UnpackTrace headerWriter{};
        std::array<uint8_t, kKzvuDataSize> data{};
    };

    struct Vu1WatchdogDebug
    {
        bool enabled = false;
        bool unpackTraceEnabled = true;
        std::filesystem::path dir;
        uint64_t calls = 0u;
        Vu1WatchdogCapture capture;
    };
    Vu1WatchdogDebug g_vu1WatchdogDebug;

    const char *unpackSourceKindName(Vif1UnpackSourceKind kind)
    {
        switch (kind)
        {
        case Vif1UnpackSourceKind::GuestData:
            return "guest-data";
        case Vif1UnpackSourceKind::Row:
            return "row";
        case Vif1UnpackSourceKind::Column:
            return "column";
        case Vif1UnpackSourceKind::Protected:
            return "protected";
        case Vif1UnpackSourceKind::Unchanged:
            return "unchanged";
        default:
            return "unknown";
        }
    }

    void setupVu1WatchdogDebug()
    {
        g_vu1WatchdogDebug = {};
        const char *dump = std::getenv("KZ_VU1_WATCHDOG_DUMP");
        if (!(dump && *dump))
            return;

        g_vu1WatchdogDebug.dir = dump;
        std::error_code ec;
        std::filesystem::create_directories(g_vu1WatchdogDebug.dir, ec);
        if (ec)
        {
            std::fprintf(stderr, "[kz] VU1 watchdog dump disabled: cannot create %s: %s\n",
                         g_vu1WatchdogDebug.dir.string().c_str(), ec.message().c_str());
            g_vu1WatchdogDebug.dir.clear();
            return;
        }
        g_vu1WatchdogDebug.enabled = true;
        if (const char *trace = std::getenv("KZ_VU1_UNPACK_TRACE"); trace && *trace == '0')
            g_vu1WatchdogDebug.unpackTraceEnabled = false;
        std::fprintf(stderr, "[kz] VU1 watchdog pre-state capture enabled: %s\n",
                     g_vu1WatchdogDebug.dir.string().c_str());
        if (!g_vu1WatchdogDebug.unpackTraceEnabled)
            std::fprintf(stderr, "[kz] VU1 UNPACK provenance tracing disabled\n");
    }

    void setupVu1WatchdogLimit()
    {
        g_programCycleLimit = kDefaultProgramCycleLimit;
        const char *value = std::getenv("KZ_VU1_WATCHDOG_CYCLES");
        if (!(value && *value))
            return;

        char *end = nullptr;
        const unsigned long parsed = std::strtoul(value, &end, 10);
        if (end == value || *end != '\0' || parsed == 0u || parsed > UINT32_MAX)
        {
            std::fprintf(stderr,
                         "[kz] ignoring invalid KZ_VU1_WATCHDOG_CYCLES=%s; using %u cycles\n",
                         value, kDefaultProgramCycleLimit);
            return;
        }
        g_programCycleLimit = static_cast<uint32_t>(parsed);
        std::fprintf(stderr, "[kz] VU1 watchdog diagnostic limit: %u cycles\n",
                     g_programCycleLimit);
    }

    void captureVu1WatchdogInput(uint32_t startPc, uint32_t top, uint32_t itop, uint32_t fbrst,
                                 uint64_t codeGeneration)
    {
        Vu1WatchdogDebug &debug = g_vu1WatchdogDebug;
        if (!debug.enabled)
            return;

        Vu1WatchdogCapture &capture = debug.capture;
        capture = {};
        capture.valid = true;
        capture.callSequence = ++debug.calls;
        capture.startPc = startPc;
        capture.top = top & 0x3FFu;
        capture.itop = itop & 0x3FFu;
        capture.fbrst = fbrst;
        capture.codeGeneration = codeGeneration;
        capture.headerQw = (capture.top + 473u) & 0x3FFu;
        std::memcpy(capture.data.data(), kzvuDataMem(), capture.data.size());
        std::memcpy(capture.header, capture.data.data() + capture.headerQw * 16u,
                    sizeof(capture.header));

        if (g_runtime)
        {
            const PS2Memory &memory = g_runtime->memory();
            capture.hasRuntimeState = true;
            capture.vif = memory.vif1_regs;
            capture.headerWriter = memory.m_vif1HeaderWriter[capture.headerQw];
        }
    }

    bool writeWatchdogBinary(const std::filesystem::path &path, const void *data, size_t size)
    {
        errno = 0;
        FILE *file = std::fopen(path.string().c_str(), "wb");
        if (!file)
        {
            std::fprintf(stderr, "[kz] VU1 watchdog dump failed to open %s: %s\n",
                         path.string().c_str(), std::strerror(errno));
            return false;
        }
        const size_t written = std::fwrite(data, 1u, size, file);
        const int closeResult = std::fclose(file);
        if (written != size || closeResult != 0)
        {
            std::fprintf(stderr, "[kz] VU1 watchdog dump failed to write %s\n",
                         path.string().c_str());
            return false;
        }
        return true;
    }

    void printUnpackTrace(FILE *file, const char *prefix, const Vif1UnpackTrace &trace)
    {
        std::fprintf(
            file,
            "%s sequence=%llu command=0x%08x stream_offset=0x%x source_bytes=0x%x "
            "payload_mapped=%u payload_source=0x%08x watched_source_kind=%s watched_mapped=%u "
            "watched_source=0x%08x tag=0x%08x tag_id=%u destination_qw=0x%03x vectors=%u "
            "tops=0x%03x cycle=0x%08x mode=%u mask=0x%08x watched_qw=0x%03x write_index=%u\n",
            prefix, static_cast<unsigned long long>(trace.sequence), trace.command, trace.streamOffset,
            trace.sourceBytes, trace.payloadSourceMapped ? 1u : 0u, trace.payloadSourceAddress,
            unpackSourceKindName(trace.watchedSourceKind), trace.watchedSourceMapped ? 1u : 0u,
            trace.watchedSourceAddress, trace.sourceTagAddress, trace.sourceTagId, trace.destinationQw,
            trace.writeVectors, trace.tops, trace.cycle, trace.mode, trace.mask, trace.watchedQw,
            trace.watchedWriteIndex);
    }

    void dumpVu1WatchdogState(uint64_t executionCycles, uint32_t tpc)
    {
        Vu1WatchdogDebug &debug = g_vu1WatchdogDebug;
        Vu1WatchdogCapture &capture = debug.capture;
        if (!debug.enabled || !capture.valid)
            return;

        char stem[128];
        if (capture.startPc == 0xFFFFFFFFu)
            std::snprintf(stem, sizeof(stem), "vu1_watchdog_%06llu_mscnt",
                          static_cast<unsigned long long>(capture.callSequence));
        else
            std::snprintf(stem, sizeof(stem), "vu1_watchdog_%06llu_mscal_%03x",
                          static_cast<unsigned long long>(capture.callSequence), capture.startPc);

        const std::filesystem::path preDataPath = debug.dir / (std::string(stem) + "_pre_data.bin");
        const std::filesystem::path postDataPath = debug.dir / (std::string(stem) + "_post_data.bin");
        const std::filesystem::path microPath = debug.dir / (std::string(stem) + "_micro.bin");
        const std::filesystem::path metadataPath = debug.dir / (std::string(stem) + ".txt");
        writeWatchdogBinary(preDataPath, capture.data.data(), capture.data.size());
        writeWatchdogBinary(postDataPath, kzvuDataMem(), kKzvuDataSize);
        writeWatchdogBinary(microPath, kzvuCodeMem(), kKzvuCodeSize);

        errno = 0;
        FILE *metadata = std::fopen(metadataPath.string().c_str(), "wb");
        if (!metadata)
        {
            std::fprintf(stderr, "[kz] VU1 watchdog dump failed to open %s: %s\n",
                         metadataPath.string().c_str(), std::strerror(errno));
            return;
        }

        std::fprintf(metadata, "format=2\ncall_sequence=%llu\ncall=%s\nstart_pc=0x%08x\n"
                               "tpc=0x%03x\nexecution_cycles=%llu\nabsolute_cycles=%llu\n"
                               "vpu_stat=0x%08x\ntop=0x%03x\nitop=0x%03x\nfbrst=0x%08x\n"
                               "code_generation=%llu\nunpack_trace_enabled=%u\n"
                               "header_qw=0x%03x\nheader_byte_offset=0x%04x\n"
                               "header_x=0x%08x\nheader_y=0x%08x\nheader_z=0x%08x\n"
                               "header_z_signed=%d\nheader_z_low16=0x%04x\nheader_z_low16_mod12=%u\n"
                               "header_w=0x%08x\n",
                     static_cast<unsigned long long>(capture.callSequence),
                     capture.startPc == 0xFFFFFFFFu ? "MSCNT" : "MSCAL", capture.startPc, tpc,
                     static_cast<unsigned long long>(executionCycles),
                     static_cast<unsigned long long>(kzvuCycles()), kzvuVpuStat(), capture.top,
                     capture.itop, capture.fbrst,
                     static_cast<unsigned long long>(capture.codeGeneration),
                     debug.unpackTraceEnabled ? 1u : 0u, capture.headerQw,
                     capture.headerQw * 16u + 8u, capture.header[0], capture.header[1],
                     capture.header[2], static_cast<int32_t>(capture.header[2]),
                     capture.header[2] & 0xFFFFu, (capture.header[2] & 0xFFFFu) % 12u,
                     capture.header[3]);

        if (capture.hasRuntimeState)
        {
            const VIFRegisters &vif = capture.vif;
            std::fprintf(metadata,
                         "vif_stat=0x%08x\nvif_fbrst=0x%08x\nvif_err=0x%08x\n"
                         "vif_mark=0x%08x\nvif_cycle=0x%08x\nvif_mode=0x%08x\n"
                         "vif_num=0x%08x\nvif_mask=0x%08x\nvif_code=0x%08x\n"
                         "vif_itops=0x%03x\nvif_base=0x%03x\nvif_ofst=0x%03x\n"
                         "vif_tops=0x%03x\nvif_itop=0x%03x\nvif_top=0x%03x\n"
                         "vif_row=%08x,%08x,%08x,%08x\nvif_col=%08x,%08x,%08x,%08x\n",
                         vif.stat, vif.fbrst, vif.err, vif.mark, vif.cycle, vif.mode, vif.num,
                         vif.mask, vif.code, vif.itops, vif.base, vif.ofst, vif.tops, vif.itop,
                         vif.top, vif.row[0], vif.row[1], vif.row[2], vif.row[3], vif.col[0],
                         vif.col[1], vif.col[2], vif.col[3]);
            printUnpackTrace(metadata, "header_writer", capture.headerWriter);

            const PS2Memory &memory = g_runtime->memory();
            const uint64_t traceEnd = memory.m_vif1UnpackTraceSequence;
            const uint64_t traceBegin =
                traceEnd > PS2Memory::kVif1UnpackTraceCapacity
                    ? traceEnd - PS2Memory::kVif1UnpackTraceCapacity + 1u
                    : 1u;
            for (uint64_t sequence = traceBegin; sequence <= traceEnd; ++sequence)
            {
                const Vif1UnpackTrace &trace =
                    memory.m_vif1UnpackTrace[(sequence - 1u) % memory.m_vif1UnpackTrace.size()];
                if (trace.sequence == sequence)
                    printUnpackTrace(metadata, "recent_unpack", trace);
            }
        }

        if (std::fclose(metadata) != 0)
        {
            std::fprintf(stderr, "[kz] VU1 watchdog dump failed to finish %s\n",
                         metadataPath.string().c_str());
            return;
        }
        std::fprintf(stderr, "[kz] VU1 watchdog state written: %s\n",
                     metadataPath.string().c_str());
    }

    void vu1StatsInit()
    {
        const char *v = std::getenv("KZ_VU_STATS");
        g_vu1Stats.enabled = v && *v && *v != '0';
        if (const char *d = std::getenv("KZ_VU_STATS_DIFF"))
            g_vu1Stats.diffBudget = std::atoi(d);
    }

    void vu1StatsSample(uint32_t startPc)
    {
        Vu1Stats &s = g_vu1Stats;
        uint64_t codeBytes = 0;
        uint32_t programsCreated = 0;
        kzvuVu1CodeCounters(&codeBytes, &programsCreated); // cheap; the full walk of the program lists is only done when printing
        ++s.calls;
        if (codeBytes > s.lastCode)
        {
            ++s.emitting;
            s.bytes += codeBytes - s.lastCode;
        }
        else if (codeBytes < s.lastCode)
        {
            ++s.resets;
            s.bytes += codeBytes;
        }
        s.lastCode = codeBytes;
        if (programsCreated != s.lastCreated)
        {
            const bool reset = programsCreated < s.lastCreated;
            s.created += reset ? programsCreated : programsCreated - s.lastCreated;
            if (!reset && s.diffBudget > 0 && startPc != 0xFFFFFFFFu)
            {
                --s.diffBudget;
                KzvuVu1ProgDiff d{};
                if (kzvuVu1DiffCachedProgram(startPc, 1, &d))
                    std::fprintf(stderr, "[kz] VU1 new microProgram start=0x%03x (%u for this pc, previous one: %u ranges): %s word 0x%04x %08x -> %08x\n",
                                 startPc, d.programs, d.ranges, d.wordIndex == ~0u ? "identical in its ranges;" : "first difference at",
                                 d.wordIndex == ~0u ? 0u : d.wordIndex * 4, d.oldWord, d.newWord);
                else
                    std::fprintf(stderr, "[kz] VU1 new microProgram start=0x%03x (first program for this pc)\n", startPc);
            }
        }
        s.lastCreated = programsCreated;
        const auto now = std::chrono::steady_clock::now();
        if (now - s.last >= std::chrono::seconds(10))
        {
            KzvuVu1CodeStats st;
            kzvuVu1CodeStats(&st);
            std::fprintf(stderr,
                         "[kz] VU1 t=%.0fs mscal=%llu emitted-code-in=%llu (%.1f KB) resets=%llu new-programs=%llu cached=%u code=%.1f/%.0f MB mpg-generations=%llu\n",
                         std::chrono::duration<double>(now - s.start).count(), static_cast<unsigned long long>(s.calls),
                         static_cast<unsigned long long>(s.emitting), s.bytes / 1024.0, static_cast<unsigned long long>(s.resets),
                         static_cast<unsigned long long>(s.created), st.programsCached, st.codeBytes / 1048576.0,
                         st.cacheBytes / 1048576.0, static_cast<unsigned long long>(s.generations));
            if (st.cmpCalls != 0)
            {
                std::fprintf(stderr, "[kz] VU1 program search: memcmp calls=%llu bytes=%.1f MB tsc=%.1f Mcycles\n",
                             static_cast<unsigned long long>(st.cmpCalls - s.lastCmpCalls), (st.cmpBytes - s.lastCmpBytes) / 1048576.0,
                             (st.cmpCycles - s.lastCmpCycles) / 1e6);
                s.lastCmpCalls = st.cmpCalls;
                s.lastCmpBytes = st.cmpBytes;
                s.lastCmpCycles = st.cmpCycles;
            }
            {
                const uint64_t cur[6] = {st.memoSwitches, st.memoHits, st.memoStale, st.memoNew, st.memoRestored, st.memoVerifyBad};
                std::fprintf(stderr,
                             "[kz] VU1 state memo: code changes=%llu table restored=%llu stale=%llu new-state=%llu entries-restored=%llu states=%llu verify-bad=%llu cost=%.1f Mcycles\n",
                             static_cast<unsigned long long>(cur[0] - s.lastMemo[0]), static_cast<unsigned long long>(cur[1] - s.lastMemo[1]),
                             static_cast<unsigned long long>(cur[2] - s.lastMemo[2]), static_cast<unsigned long long>(cur[3] - s.lastMemo[3]),
                             static_cast<unsigned long long>(cur[4] - s.lastMemo[4]), static_cast<unsigned long long>(st.memoStates),
                             static_cast<unsigned long long>(cur[5]), (st.memoCycles - s.lastMemoCycles) / 1e6);
                s.lastMemoCycles = st.memoCycles;
                std::memcpy(s.lastMemo, cur, sizeof(cur));
            }
            s.calls = s.emitting = s.bytes = s.resets = s.created = s.generations = 0;
            s.last = now;
        }
    }

    void prepare(uint32_t top, uint32_t itop, uint32_t fbrst, uint64_t codeGeneration)
    {
        if (codeGeneration != g_codeGeneration)
        {
            kzvuMicroWritten(0, kKzvuCodeSize);
            g_codeGeneration = codeGeneration;
            ++g_vu1Stats.generations;
        }
        kzvuSetFBRST(fbrst);
        kzvuSetTop(top, itop);
    }

    bool finish(uint32_t *vpuStat, uint32_t startPc, uint64_t cycleStart)
    {
        uint64_t cycles = kzvuCycles() - cycleStart;
        while (kzvuRunning() && (kzvuVpuStat() & 0x0600u) == 0u &&
               cycles < g_programCycleLimit && !(g_runtime && g_runtime->isStopRequested()))
        {
            const uint32_t remaining = static_cast<uint32_t>(g_programCycleLimit - cycles);
            kzvuContinue(remaining < kSliceCycles ? remaining : kSliceCycles);
            cycles = kzvuCycles() - cycleStart;
        }
        if (kzvuRunning() && (kzvuVpuStat() & 0x0600u) == 0u &&
            !(g_runtime && g_runtime->isStopRequested()))
        {
            if (startPc == 0xFFFFFFFFu)
                std::fprintf(stderr,
                             "[kz] fatal: VU1 MSCNT exceeded PCSX2's %u-cycle watchdog at TPC=0x%03x; stopping instead of releasing incomplete VU output\n",
                             g_programCycleLimit, kzvuTPC());
            else
                std::fprintf(stderr,
                             "[kz] fatal: VU1 MSCAL start=0x%03x exceeded PCSX2's %u-cycle watchdog at TPC=0x%03x; stopping instead of releasing incomplete VU output\n",
                             startPc, g_programCycleLimit, kzvuTPC());
            dumpVu1WatchdogState(cycles, kzvuTPC());
            g_vu1WatchdogTripped = true;
            if (g_runtime)
                g_runtime->requestFatalStop();
        }
        if (vpuStat)
            *vpuStat = (*vpuStat & ~0x0600u) | (kzvuVpuStat() & 0x0600u);
        return !g_vu1WatchdogTripped;
    }

    bool onMscal(uint32_t startPc, uint32_t top, uint32_t itop, uint32_t fbrst, uint64_t gen, uint32_t *vpuStat)
    {
        if (g_vu1WatchdogTripped)
            return false;
        captureVu1WatchdogInput(startPc, top, itop, fbrst, gen);
        prepare(top, itop, fbrst, gen);
        const uint64_t c0 = kzvuCycles();
        kzvuExecute(startPc, std::min(kSliceCycles, g_programCycleLimit));
        const bool completed = finish(vpuStat, startPc, c0);
        if (ps2DmaStatsEnabled())
            ps2DmaStats().vu1Cycles.fetch_add(kzvuCycles() - c0, std::memory_order_relaxed);
        if (g_vu1Stats.enabled)
            vu1StatsSample(startPc);
        return completed;
    }

    bool onMscnt(uint32_t top, uint32_t itop, uint32_t fbrst, uint64_t gen, uint32_t *vpuStat)
    {
        if (g_vu1WatchdogTripped)
            return false;
        captureVu1WatchdogInput(0xFFFFFFFFu, top, itop, fbrst, gen);
        prepare(top, itop, fbrst, gen);
        const uint64_t c0 = kzvuCycles();
        kzvuExecute(0xFFFFFFFFu, std::min(kSliceCycles, g_programCycleLimit));
        const bool completed = finish(vpuStat, 0xFFFFFFFFu, c0);
        if (g_vu1Stats.enabled)
            vu1StatsSample(0xFFFFFFFFu);
        return completed;
    }

    // ---- VU0 micro mode (VCALLMS / VCALLMSR) -------------------------------------------------------------------------
    // A VU0 program is at most 512 instruction pairs; 1M cycles is far beyond any real program and only stops a
    // runaway loop (kzvu force-stops it and warns).
    constexpr uint32_t kVu0Budget = 1u << 20;
    uint64_t g_vu0CodeGeneration = ~0ull;

    void contextToVu0(const R5900Context *ctx, Kzvu0Regs &r)
    {
        std::memcpy(r.vf, ctx->vu0_vf, sizeof(r.vf));
        for (int i = 0; i < 16; ++i)
            r.vi[i] = ctx->vi[i];
        std::memcpy(r.acc, &ctx->vu0_acc, sizeof(r.acc));
        r.status = ctx->vu0_status;
        r.mac = ctx->vu0_mac_flags;
        r.clip = ctx->vu0_clip_flags;
        std::memcpy(&r.r, &ctx->vu0_r, sizeof(r.r)); // lane 0
        std::memcpy(&r.i, &ctx->vu0_i, sizeof(r.i));
        std::memcpy(&r.q, &ctx->vu0_q, sizeof(r.q));
    }

    void vu0ToContext(const Kzvu0Regs &r, R5900Context *ctx)
    {
        std::memcpy(&ctx->vu0_vf[1], r.vf[1], 31 * 16);
        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
        for (int i = 1; i < 16; ++i)
            ctx->vi[i] = static_cast<uint16_t>(r.vi[i]);
        std::memcpy(&ctx->vu0_acc, r.acc, sizeof(r.acc));
        ctx->vu0_status = static_cast<uint16_t>(r.status);
        ctx->vu0_mac_flags = r.mac;
        ctx->vu0_clip_flags = r.clip;
        ctx->vu0_clip_flags2 = r.clip;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(r.r)));
        std::memcpy(&ctx->vu0_i, &r.i, sizeof(r.i));
        std::memcpy(&ctx->vu0_q, &r.q, sizeof(r.q));
    }

    // KZ_VU0_DUMP=<dir>: writes Kzvu0Capture files (ext/kzvu/include/kzvu0_capture.h) for ext/kzvu/test/kzvu0_test.
    //   KZ_VU0_DUMP_AFTER=<s>   start capturing this many seconds after startup (default 0)
    //   KZ_VU0_DUMP_PER=<n>     calls captured per (start PC, caller PC) pair (default 2)
    //   KZ_VU0_DUMP_MAX=<n>     total files (default 64)
    //   KZ_VU0_DUMP_FINITE=1    only calls whose input VF/ACC and data memory hold no NaN/Inf
    // KZ_VU0_STATS=1: every 10 s, one line with VU0 call count, VU cycles and host time spent in VU0.
    struct Vu0Debug
    {
        std::filesystem::path dir;
        double after = 0.0;
        uint32_t perSite = 2;
        uint32_t maxFiles = 64;
        bool finiteOnly = false;
        uint32_t written = 0;
        std::map<std::pair<uint32_t, uint32_t>, uint32_t> perSiteCount;
        bool stats = false;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point lastReport = start;
        uint64_t calls = 0;
        uint64_t hostNs = 0;
        uint64_t nanIn = 0;  // calls whose input VF/ACC held a NaN/Inf (the PS2 has neither)
        uint64_t nanNew = 0; // calls that produced a NaN/Inf from finite inputs
        int nanInLogged = 0;
        int nanNewLogged = 0;
        std::map<uint32_t, uint64_t> callsPerPc;
    };
    std::unique_ptr<Vu0Debug> g_vu0Debug;
    uint32_t g_vu0CallIndex = 0;
    // KZ_VU0_VERIFY=<n>: see verifyVu0Call.
    const uint32_t g_vu0VerifyEvery = []() {
        const char *v = std::getenv("KZ_VU0_VERIFY");
        return v ? static_cast<uint32_t>(std::strtoul(v, nullptr, 10)) : 0u;
    }();
    // KZ_VU0_DIRECT=0 restores the staged path (Kzvu0Regs copies in and out), for A/B measurements.
    const bool g_vu0Direct = []() {
        const char *v = std::getenv("KZ_VU0_DIRECT");
        return !(v && *v == '0');
    }();

    void setupVu0Debug()
    {
        const char *dump = std::getenv("KZ_VU0_DUMP");
        const char *stats = std::getenv("KZ_VU0_STATS");
        if (!(dump && *dump) && !(stats && std::strcmp(stats, "1") == 0))
            return;
        g_vu0Debug = std::make_unique<Vu0Debug>();
        g_vu0Debug->stats = stats && std::strcmp(stats, "1") == 0;
        if (dump && *dump)
        {
            g_vu0Debug->dir = dump;
            std::error_code ec;
            std::filesystem::create_directories(g_vu0Debug->dir, ec);
            if (const char *v = std::getenv("KZ_VU0_DUMP_AFTER"))
                g_vu0Debug->after = std::atof(v);
            if (const char *v = std::getenv("KZ_VU0_DUMP_PER"))
                g_vu0Debug->perSite = static_cast<uint32_t>(std::atoi(v));
            if (const char *v = std::getenv("KZ_VU0_DUMP_FINITE"))
                g_vu0Debug->finiteOnly = std::strcmp(v, "1") == 0;
            if (const char *v = std::getenv("KZ_VU0_DUMP_MAX"))
                g_vu0Debug->maxFiles = static_cast<uint32_t>(std::atoi(v));
            std::cout << "[kz] VU0: capturing calls to " << g_vu0Debug->dir.string() << " after "
                      << g_vu0Debug->after << " s" << std::endl;
        }
    }

    // First VF register (1-31, 32 = ACC) holding a NaN or Inf, or -1.
    int firstNonFinite(const Kzvu0Regs &r)
    {
        for (int i = 1; i < 33; ++i)
        {
            const uint32_t *v = i < 32 ? r.vf[i] : r.acc;
            for (int l = 0; l < 4; ++l)
                if ((v[l] & 0x7F800000u) == 0x7F800000u)
                    return i;
        }
        return -1;
    }

    void onVu0CallDebug(R5900Context *ctx, uint32_t startPc)
    {
        Vu0Debug &d = *g_vu0Debug;
        const auto t0 = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(t0 - d.start).count();

        std::unique_ptr<Kzvu0Capture> cap;
        if (!d.dir.empty() && d.written < d.maxFiles && elapsed >= d.after)
        {
            bool finite = true;
            if (d.finiteOnly)
            {
                Kzvu0Regs r;
                contextToVu0(ctx, r);
                finite = firstNonFinite(r) < 0;
                const uint32_t *mem = reinterpret_cast<const uint32_t *>(kzvu0DataMem());
                for (uint32_t w = 0; finite && w < kKzvu0DataSize / 4; ++w)
                    finite = (mem[w] & 0x7F800000u) != 0x7F800000u;
            }
            uint32_t &n = d.perSiteCount[{startPc, ctx->pc}];
            if (finite && n < d.perSite)
            {
                ++n;
                cap = std::make_unique<Kzvu0Capture>();
                cap->startPc = startPc;
                cap->callerPc = ctx->pc;
                cap->fbrst = ctx->vu0_fbrst;
                cap->callIndex = g_vu0CallIndex;
                cap->itop = ctx->vu0_itop;
                contextToVu0(ctx, cap->in);
                for (int i = 0; i < 32; ++i)
                {
                    kzvuGetVF(i, cap->vu1VfIn[i]);
                    cap->vu1ViIn[i] = kzvuGetVI(i);
                }
                std::memcpy(cap->code, kzvu0CodeMem(), kKzvu0CodeSize);
                std::memcpy(cap->dataIn, kzvu0DataMem(), kKzvu0DataSize);
            }
        }

        const uint64_t c0 = kzvu0Cycles();
        Kzvu0Regs regs;
        contextToVu0(ctx, regs);
        const int badIn = d.stats ? firstNonFinite(regs) : -1;
        kzvu0SetRegs(regs);
        kzvuSetFBRST(ctx->vu0_fbrst);
        kzvu0Execute(startPc, kVu0Budget);
        kzvu0GetRegs(regs);
        vu0ToContext(regs, ctx);
        const auto t1 = std::chrono::steady_clock::now();

        if (cap)
        {
            cap->out = regs;
            cap->outVpuStat = kzvu0VpuStat();
            cap->outTpc = kzvu0TPC();
            cap->cycles = static_cast<uint32_t>(kzvu0Cycles() - c0);
            for (int i = 0; i < 32; ++i)
            {
                kzvuGetVF(i, cap->vu1VfOut[i]);
                cap->vu1ViOut[i] = kzvuGetVI(i);
            }
            std::memcpy(cap->dataOut, kzvu0DataMem(), kKzvu0DataSize);
            char name[96];
            std::snprintf(name, sizeof(name), "vu0_%03u_pc%03x_ee%06x.bin", d.written, startPc, ctx->pc);
            if (FILE *f = std::fopen((d.dir / name).string().c_str(), "wb"))
            {
                std::fwrite(cap.get(), sizeof(Kzvu0Capture), 1, f);
                std::fclose(f);
                ++d.written;
            }
        }

        if (d.stats)
        {
            const int badOut = badIn < 0 ? firstNonFinite(regs) : -1;
            if (badIn >= 0)
            {
                d.nanIn++;
                if (d.nanInLogged++ < 5)
                    std::fprintf(stderr, "[kz] VU0 NaN/Inf in input vf%d: start 0x%03x caller 0x%06x call #%u\n", badIn,
                                 startPc, ctx->pc, g_vu0CallIndex);
            }
            if (badOut >= 0)
            {
                d.nanNew++;
                if (d.nanNewLogged++ < 5)
                    std::fprintf(stderr, "[kz] VU0 made NaN/Inf in vf%d from finite input: start 0x%03x caller 0x%06x call #%u\n",
                                 badOut, startPc, ctx->pc, g_vu0CallIndex);
            }
            d.calls++;
            d.hostNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            d.callsPerPc[startPc]++;
            if (t1 - d.lastReport >= std::chrono::seconds(10))
            {
                std::string top;
                for (const auto &[pc, n] : d.callsPerPc)
                {
                    char buf[32];
                    std::snprintf(buf, sizeof(buf), " %03x:%llu", pc, static_cast<unsigned long long>(n));
                    top += buf;
                }
                std::fprintf(stderr, "[kz] VU0 t=%.0fs calls=%llu nan-in=%llu nan-made=%llu vu0cycles=%llu host=%.1fms per-pc:%s\n",
                             std::chrono::duration<double>(t1 - d.start).count(),
                             static_cast<unsigned long long>(d.calls), static_cast<unsigned long long>(d.nanIn),
                             static_cast<unsigned long long>(d.nanNew),
                             static_cast<unsigned long long>(kzvu0Cycles()), d.hostNs / 1e6, top.c_str());
                d.lastReport = t1;
                d.calls = 0;
                d.hostNs = 0;
                d.nanIn = 0;
                d.nanNew = 0;
                d.callsPerPc.clear();
            }
        }
    }

    // The VU0 call itself, straight between the context's COP2 registers and VU0 (kzvu0Call), then the result registers
    // the runtime keeps in the context.
    void runVu0Direct(R5900Context *ctx, uint32_t startPc)
    {
        Kzvu0Host host;
        host.vf = reinterpret_cast<uint32_t(*)[4]>(ctx->vu0_vf);
        host.vi = ctx->vi;
        host.acc = reinterpret_cast<uint32_t *>(&ctx->vu0_acc);
        host.status = &ctx->vu0_status;
        host.mac = &ctx->vu0_mac_flags;
        host.clip = &ctx->vu0_clip_flags;
        host.clip2 = &ctx->vu0_clip_flags2;
        host.r = reinterpret_cast<uint32_t *>(&ctx->vu0_r);
        host.i = reinterpret_cast<uint32_t *>(&ctx->vu0_i);
        host.q = reinterpret_cast<uint32_t *>(&ctx->vu0_q);
        const Kzvu0CallOut out = kzvu0Call(host, startPc, kVu0Budget, ctx->vu0_fbrst);
        ctx->vu0_tpc = out.tpc;
        ctx->vu0_pc = out.tpc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & ~0xFFu) | out.vpuStat;
    }

    // The original path: context -> Kzvu0Regs -> VU0 and back (KZ_VU0_DIRECT=0).
    void runVu0Staged(R5900Context *ctx, uint32_t startPc)
    {
        Kzvu0Regs regs;
        contextToVu0(ctx, regs);
        kzvu0SetRegs(regs);
        kzvuSetFBRST(ctx->vu0_fbrst);
        kzvu0Execute(startPc, kVu0Budget);
        kzvu0GetRegs(regs);
        vu0ToContext(regs, ctx);
        const uint32_t tpc = kzvu0TPC();
        ctx->vu0_tpc = tpc;
        ctx->vu0_pc = tpc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & ~0xFFu) | (kzvu0VpuStat() & 0xFFu);
    }

    // KZ_VU0_VERIFY=<n>: every n-th call runs both paths from the same state (VU0 data memory restored in between) and
    // compares every register the runtime keeps, VU0 data memory and VPU_STAT/TPC. Prints a summary every 10 s.
    uint64_t g_vuVerifyChecked = 0, g_vuVerifyBad = 0;
    std::chrono::steady_clock::time_point g_vuVerifyLast = std::chrono::steady_clock::now();
    void verifyVu0Call(R5900Context *ctx, uint32_t startPc)
    {
        static uint8_t snap[kKzvu0DataSize], dataDirect[kKzvu0DataSize];
        std::memcpy(snap, kzvu0DataMem(), kKzvu0DataSize);
        auto direct = std::make_unique<R5900Context>(*ctx);
        auto staged = std::make_unique<R5900Context>(*ctx);
        runVu0Direct(direct.get(), startPc);
        std::memcpy(dataDirect, kzvu0DataMem(), kKzvu0DataSize);
        std::memcpy(kzvu0DataMem(), snap, kKzvu0DataSize);
        runVu0Staged(staged.get(), startPc);
        bool same = std::memcmp(dataDirect, kzvu0DataMem(), kKzvu0DataSize) == 0;
        same = same && std::memcmp(direct->vu0_vf, staged->vu0_vf, sizeof(direct->vu0_vf)) == 0;
        same = same && std::memcmp(direct->vi, staged->vi, sizeof(direct->vi)) == 0;
        same = same && std::memcmp(&direct->vu0_acc, &staged->vu0_acc, sizeof(direct->vu0_acc)) == 0;
        same = same && std::memcmp(&direct->vu0_r, &staged->vu0_r, sizeof(direct->vu0_r)) == 0;
        same = same && std::memcmp(&direct->vu0_i, &staged->vu0_i, 4) == 0 && std::memcmp(&direct->vu0_q, &staged->vu0_q, 4) == 0;
        same = same && direct->vu0_status == staged->vu0_status && direct->vu0_mac_flags == staged->vu0_mac_flags &&
               direct->vu0_clip_flags == staged->vu0_clip_flags && direct->vu0_clip_flags2 == staged->vu0_clip_flags2 &&
               direct->vu0_tpc == staged->vu0_tpc && direct->vu0_pc == staged->vu0_pc &&
               direct->vu0_vpu_stat == staged->vu0_vpu_stat;
        ++g_vuVerifyChecked;
        if (!same && g_vuVerifyBad++ < 5)
            std::fprintf(stderr, "[kz] VU0 verify MISMATCH at call #%u start 0x%03x caller 0x%06x\n", g_vu0CallIndex, startPc, ctx->pc);
        // Leave the state the direct path produced.
        std::memcpy(kzvu0DataMem(), dataDirect, kKzvu0DataSize);
        std::memcpy(ctx->vu0_vf, direct->vu0_vf, sizeof(ctx->vu0_vf));
        std::memcpy(ctx->vi, direct->vi, sizeof(ctx->vi));
        ctx->vu0_acc = direct->vu0_acc;
        ctx->vu0_r = direct->vu0_r;
        ctx->vu0_i = direct->vu0_i;
        ctx->vu0_q = direct->vu0_q;
        ctx->vu0_status = direct->vu0_status;
        ctx->vu0_mac_flags = direct->vu0_mac_flags;
        ctx->vu0_clip_flags = direct->vu0_clip_flags;
        ctx->vu0_clip_flags2 = direct->vu0_clip_flags2;
        ctx->vu0_tpc = direct->vu0_tpc;
        ctx->vu0_pc = direct->vu0_pc;
        ctx->vu0_vpu_stat = direct->vu0_vpu_stat;
        const auto now = std::chrono::steady_clock::now();
        if (now - g_vuVerifyLast >= std::chrono::seconds(10))
        {
            std::fprintf(stderr, "[kz] VU0 verify: %llu calls checked, %llu mismatches\n", static_cast<unsigned long long>(g_vuVerifyChecked),
                         static_cast<unsigned long long>(g_vuVerifyBad));
            g_vuVerifyLast = now;
        }
    }

    void onVu0Call(R5900Context *ctx, uint32_t startPc, uint64_t codeGeneration)
    {
        if (codeGeneration != g_vu0CodeGeneration)
        {
            kzvu0MicroWritten(0, kKzvu0CodeSize);
            g_vu0CodeGeneration = codeGeneration;
        }
        if (g_vu0Debug)
        {
            onVu0CallDebug(ctx, startPc);
            ++g_vu0CallIndex;
            const uint32_t tpc = kzvu0TPC();
            ctx->vu0_tpc = tpc;
            ctx->vu0_pc = tpc;
            ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & ~0xFFu) | (kzvu0VpuStat() & 0xFFu);
            return;
        }
        if (g_vu0VerifyEvery != 0u && g_vu0CallIndex % g_vu0VerifyEvery == 0u)
            verifyVu0Call(ctx, startPc);
        else if (g_vu0Direct)
            runVu0Direct(ctx, startPc);
        else
            runVu0Staged(ctx, startPc);
        ++g_vu0CallIndex;
    }
}

bool kzVuInstall(std::string *error)
{
    const char *mode = std::getenv("KZ_VU");
    const char *mode0 = std::getenv("KZ_VU0");
    const bool vu1Builtin = mode && std::strcmp(mode, "builtin") == 0;
    const bool vu0Builtin = mode0 && std::strcmp(mode0, "interp") == 0;
    g_vu1WatchdogDebug = {};
    if (vu1Builtin)
        std::cout << "[kz] VU1: PS2Recomp interpreter (KZ_VU=builtin)" << std::endl;
    if (vu0Builtin)
        std::cout << "[kz] VU0: PS2Recomp interpreter (KZ_VU0=interp)" << std::endl;
    if (vu1Builtin && vu0Builtin)
        return true;

    g_vu1WatchdogTripped = false;
    if (!vu1Builtin)
    {
        setupVu1WatchdogLimit();
        setupVu1WatchdogDebug();
    }
    else
    {
        g_programCycleLimit = kDefaultProgramCycleLimit;
    }
    vu1StatsInit();
    KzvuConfig vc; // Killzone GameIndex: vuClampMode 0 (both VUs), IbitHack on (the kzvu defaults)
    vc.useJit = !(mode && std::strcmp(mode, "interp") == 0);
    vc.vu0UseJit = !(mode0 && std::strcmp(mode0, "pcsx2interp") == 0);
    // VU0 clamp mode 3 (clamp operands and results to +-max, keep the sign), not the GameIndex's 0: in this port
    // NaN/Inf values (which the PS2 cannot produce) reach VU0 programs through memory from the EE side once a level
    // loads (KZ_VU0_STATS=1 counts them; VU0 itself never made one from finite inputs). Measured: with mode 0 they
    // propagate and gameplay drops to ~1.3 frames/s; mode 3 treats them like the old interpreter path did
    // (normalizeOperand) and like the PS2 treats exponent 255.
    vc.vu0ClampMode = 3;
    if (const char *clamp0 = std::getenv("KZ_VU0_CLAMP"))
        vc.vu0ClampMode = std::atoi(clamp0);
    // KZ_VU_IBITHACK=0: PCSX2's IbitHack off (the GameIndex has it on; off roughly doubles VU recompiles).
    if (const char *ib = std::getenv("KZ_VU_IBITHACK"); ib && *ib)
        vc.iBitHack = *ib != '0';
    // microVU1 code cache: 256 MB. PCSX2's 64 MB filled every 60-90 s in chapter 8, and each time microVU frees every
    // compiled VU1 program and recompiles on demand (docs/findings.md "VU1 recompiles"). The memory is committed up
    // front but only touched as programs are compiled. KZ_VU_CACHE_MB=<4..256> overrides the size: a small value makes
    // the "cache full" path run within seconds, for testing; killzone.log gets a "[kzvu] microVU1 program cache full"
    // line each time.
    vc.vu1CacheMB = kDefaultVu1CacheMB;
    const char *cacheOverride = std::getenv("KZ_VU_CACHE_MB");
    if (cacheOverride && *cacheOverride)
        vc.vu1CacheMB = static_cast<uint32_t>(std::strtoul(cacheOverride, nullptr, 10));
    vc.xgkick = &onXgkick;
    std::string cacheError;
    if (!kzvuInit(vc, &cacheError))
    {
        // Too little free commit for the large cache (small page file): PCSX2's size still runs the game.
        std::cerr << "[kz] VU1 code cache of " << vc.vu1CacheMB << " MB: " << cacheError << "; retrying with 64 MB"
                  << std::endl;
        vc.vu1CacheMB = 64;
        if (!kzvuInit(vc, error))
            return false;
    }
    if (!vu1Builtin)
    {
        PS2HostVu1 hooks;
        hooks.codeMem = kzvuCodeMem();
        hooks.dataMem = kzvuDataMem();
        hooks.mscal = &onMscal;
        hooks.mscnt = &onMscnt;
        // With the runtime's VIF1 worker thread (PS2X_VIF1_THREAD, default on) VU1 runs on that thread; VU0 stays on the
        // EE thread. bindWorkerThread makes kzvu keep the two VUs' VPU_STAT/FBRST words apart.
        hooks.bindWorkerThread = &kzvuBindVu1Thread;
        ps2SetHostVu1(hooks);
        std::cout << "[kz] VU1: " << (vc.useJit ? "microVU recompiler" : "PCSX2 interpreter") << ", code cache "
                  << vc.vu1CacheMB << " MB" << std::endl;
    }
    if (!vu0Builtin)
    {
        PS2HostVu0 hooks0;
        hooks0.codeMem = kzvu0CodeMem();
        hooks0.dataMem = kzvu0DataMem();
        hooks0.callms = &onVu0Call;
        ps2SetHostVu0(hooks0);
        setupVu0Debug();
        std::cout << "[kz] VU0: " << (vc.vu0UseJit ? "microVU recompiler" : "PCSX2 interpreter") << ", clamp mode "
                  << (vc.vu0ClampMode < 0 ? vc.clampMode : vc.vu0ClampMode) << std::endl;
    }
    return true;
}

void kzVuBindRuntime(PS2Runtime &runtime)
{
    g_runtime = &runtime;
    runtime.memory().setVif1UnpackTraceEnabled(
        g_vu1WatchdogDebug.enabled && g_vu1WatchdogDebug.unpackTraceEnabled);
}
