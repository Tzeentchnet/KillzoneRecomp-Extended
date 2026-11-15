#include "kz_gs.h"
#include "kz_addrs.h"
#include "kz_region.h"
#include "kz_timing.h"
#include "kz_testing.h"
#include "kz_patches.h"
#include "kz_gpu.h"
#include "kz_widescreen.h"
#include "kz_movies.h"
#include "kz_post.h"

#include "kzgs.h"

#include "ps2_runtime.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/ps2_host_gs.h"
#include "runtime/ps2_timeline.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>

namespace
{
    constexpr int kReferenceRenderHeight = 448;
    constexpr int kBalancedOutputHeightPerScale = 540;

    enum class RenderScaleMode
    {
        AutoOutputHeight,
        AutoBalanced,
        FixedInteger,
        AutomationOverride,
    };

    struct RenderScaleContract
    {
        RenderScaleMode mode = RenderScaleMode::AutoOutputHeight;
        int configuredScale = 0;
        int effectiveScale = 1;
    };

    const char *renderScaleModeName(RenderScaleMode mode)
    {
        switch (mode)
        {
        case RenderScaleMode::AutoOutputHeight: return "auto_output_height";
        case RenderScaleMode::AutoBalanced: return "auto_balanced";
        case RenderScaleMode::FixedInteger: return "fixed_integer";
        case RenderScaleMode::AutomationOverride: return "automation_override";
        }
        return "unknown";
    }

    RenderScaleContract resolveRenderScale(
        int configuredScale,
        KzRenderScalePolicy policy,
        int outputHeight,
        const char *automationOverride)
    {
        RenderScaleContract contract;
        contract.configuredScale = std::clamp(configuredScale, 0, 8);
        if (automationOverride && *automationOverride)
        {
            contract.mode = RenderScaleMode::AutomationOverride;
            contract.effectiveScale = std::clamp(std::atoi(automationOverride), 1, 8);
        }
        else if (contract.configuredScale > 0)
        {
            contract.mode = RenderScaleMode::FixedInteger;
            contract.effectiveScale = contract.configuredScale;
        }
        else
        {
            const bool balanced = policy == KzRenderScalePolicy::Balanced;
            const int outputHeightPerScale =
                balanced ? kBalancedOutputHeightPerScale : kReferenceRenderHeight;
            contract.mode = balanced ? RenderScaleMode::AutoBalanced : RenderScaleMode::AutoOutputHeight;
            contract.effectiveScale =
                std::clamp((std::max(outputHeight, kReferenceRenderHeight) + outputHeightPerScale - 1) /
                               outputHeightPerScale,
                           1, 8);
        }
        return contract;
    }

    // Delegates to the CPU backend for uploads/VRAM access but skips drawing and presentation, which kzgs does.
    class SkipDrawBackend final : public GSRasterBackend
    {
    public:
        void Initialize(uint8_t *vram, uint32_t vramSize) override { m_cpu.Initialize(vram, vramSize); }
        void Reset() override { m_cpu.Reset(); }
        void Submit(const GSPrimitiveBatch &) override {}
        void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override { m_cpu.LoadClut(tex0, texclut); }
        void BeginTransfer(const GSTransferCommand &command) override { m_cpu.BeginTransfer(command); }
        void UploadImage(const uint8_t *data, uint32_t sizeBytes) override { m_cpu.UploadImage(data, sizeBytes); }
        void Flush() override {}
        void TextureFlush() override {}
        void Sync(GSSyncReason reason) override { m_cpu.Sync(reason); }
        PresentationFrame Present(const GSPresentationRequest &) override { return {}; }
        bool ClearFramebuffer(const GSContext &, uint32_t) override { return true; }
        uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override { return m_cpu.ConsumeLocalToHostBytes(dst, maxBytes); }
        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override { return m_cpu.ReadVram(psm, base, bw, x, y); }
        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override { m_cpu.WriteVram(psm, base, bw, x, y, value); }
        void SnapshotVram(std::vector<uint8_t> &out) const override { m_cpu.SnapshotVram(out); }
        GSTransferSnapshot GetTransferSnapshot() const override { return m_cpu.GetTransferSnapshot(); }

    private:
        GSCpuBackend m_cpu;
    };

    struct TemporalDelivery
    {
        uint64_t pending = 0;

        void prepare(KzgsTemporalGuestObservation &observation)
        {
            pending |= observation.resetReasons;
            observation.resetReasons = pending;
        }

        void complete(bool queued, bool changed)
        {
            if (queued)
                pending = 0;
            else
                pending |= changed ? KZGS_TEMPORAL_RESET_SKIPPED : KZGS_TEMPORAL_RESET_DUPLICATE;
        }
    };

    struct GsState
    {
        PS2Runtime *runtime = nullptr;
        alignas(16) uint8_t privRegs[0x2000] = {};
        std::atomic<bool> attached{false};
        std::atomic<uint64_t> frames{0};

        std::mutex pendingMutex; // main thread -> game thread
        bool resizePending = false;
        int resizeW = 0, resizeH = 0;
        bool configPending = false;
        KzgsConfigV1 pendingConfig;
        RenderScaleContract pendingScale;
        KzgsConfigV1 activeConfig;
        RenderScaleContract activeScale;
        int windowWidth = 0;
        int windowHeight = 0;
        KzgsResolutionInfo reportedResolution;

        std::string shotDir;
        int shotInterval = 0;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point nextShot = std::chrono::steady_clock::now();
        int shotIndex = 0;
        bool captureMetadataOnly = false;
        uint64_t guestShotInterval = 0;
        uint64_t nextGuestShot = 0;
        uint64_t guestShotGameplayOffset = 0;
        std::atomic<uint64_t> gameplayStartVsync{0};
        std::atomic<uint64_t> gameplayFrames{0};
        std::atomic<bool> gameplayFramesActive{false};
        // KZ_SHOT_BURST=N: capture the next N GS frames without stalling the game, plus a CSV of guest vblanks.
        // Presentation-sized snapshots are diagnostic and need not correspond to successful presents.
        bool burstArmed = false;
        int burstIndex = 0;
        std::atomic<uint64_t> presentedSeq{0};
        std::atomic<uint64_t> currentGuestVsync{0};
        TemporalDelivery temporalDelivery; // VIF/GIF worker only
        std::vector<std::array<long long, 12>> vblankLog; // frame, field, presented, presentedSeq, ns, pmode, smode2, dispfb1, display1, dispfb2, display2, guestVsync

        std::mutex measurementMutex;
        FILE *measurementFile = nullptr;
        KzgsUpscalerStatus reportedUpscaler;
        bool hasReportedUpscaler = false;
        bool firePressed = false;
    };

    GsState &gs()
    {
        static GsState s;
        return s;
    }

    void applyUpscalerConfig(const KzConfig &config, KzgsConfigV1 &renderer)
    {
        renderer.upscaler = config.upscalerOverrides.provider.value_or(config.upscaler);
        renderer.upscalerSharpening =
            config.upscalerOverrides.sharpening.value_or(config.upscalerSharpening);
        renderer.fsr3InputMode =
            config.fsr3InputModeOverride.value_or(config.fsr3InputMode);
    }

    KzgsConfigV1 toKzgs(
        const KzConfig &c,
        int windowHeight,
        int windowWidth,
        RenderScaleContract *scaleContract = nullptr)
    {
        KzgsConfigV1 k;
        switch (c.renderer)
        {
        case KzRenderer::D3D11: k.renderer = KzgsRenderer::D3D11; break;
        case KzRenderer::D3D12: k.renderer = KzgsRenderer::D3D12; break;
        case KzRenderer::Vulkan: k.renderer = KzgsRenderer::Vulkan; break;
        }
        if (const char *r = std::getenv("KZ_RENDERER")) // automation override: d3d11 | d3d12 | vulkan | software
            k.renderer = _stricmp(r, "d3d12") == 0    ? KzgsRenderer::D3D12
                         : _stricmp(r, "vulkan") == 0 ? KzgsRenderer::Vulkan
                         : _stricmp(r, "software") == 0 || _stricmp(r, "sw") == 0
                             ? KzgsRenderer::Software
                             : KzgsRenderer::D3D11;
        RenderScaleContract scale =
            resolveRenderScale(c.upscale, c.renderScalePolicy, windowHeight, std::getenv("KZ_UPSCALE"));
        if ((scale.mode == RenderScaleMode::AutoOutputHeight || scale.mode == RenderScaleMode::AutoBalanced) &&
            kzWideTargetAspect() > 0.0f && windowWidth > 0)
        {
            const int outputWidthPerScale =
                scale.mode == RenderScaleMode::AutoBalanced ? 960 : 768;
            scale.effectiveScale = std::max(
                scale.effectiveScale,
                std::min(6, (windowWidth + outputWidthPerScale - 1) / outputWidthPerScale));
        }
        k.upscale = scale.effectiveScale;
        applyUpscalerConfig(c, k);
        if (scaleContract)
            *scaleContract = scale;
        k.textureFiltering = c.bilinear ? KzgsTextureFilter::PS2 : KzgsTextureFilter::Nearest;
        k.anisotropy = c.anisotropy;
        k.mipmapMode =
            c.mipmapMode == KzMipmapMode::HighestDetail ? KzgsMipmapMode::BaseOnly : KzgsMipmapMode::PS2;
        if (const char *mode = std::getenv("KZ_MIPMAP_MODE"); mode && *mode)
        {
            if (_stricmp(mode, "base") == 0 || _stricmp(mode, "highest") == 0)
                k.mipmapMode = KzgsMipmapMode::BaseOnly;
            else if (_stricmp(mode, "ps2") != 0 && _stricmp(mode, "original") != 0)
                std::fprintf(stderr, "[kz] KZ_MIPMAP_MODE=%s is invalid; using configured setting\n", mode);
        }
        k.fxaa = c.fxaa;
        k.smaa = c.smaa;
        kzgsSetSmaaThreshold(c.smaaThreshold);
        if (const char *v = std::getenv("KZ_SMAA_THRESHOLD")) // automation override
            kzgsSetSmaaThreshold(static_cast<float>(std::atof(v)));
        k.loadTextureReplacements = c.textureReplacement;
        k.sharpPresent = c.sharpScaling;
        k.casSharpness = c.sharpen;
        kzgsSetShowFps(c.showFps);
        if (const char *v = std::getenv("KZ_SHOW_FPS")) // automation override
            kzgsSetShowFps(std::atoi(v) != 0);
        if (const char *v = std::getenv("KZ_FXAA")) // automation overrides
            k.fxaa = std::atoi(v) != 0;
        // Interlace handling off: the game outputs full 448-line frames (FFMD=0) and PCSX2 Automatic mode never deinterlaces them
        // (bit-identical to Off, docs/findings.md "Menu jitter and blur"), but every other mode would: Bob shifts the image by one
        // line per field, Blend softens it. Off makes the field parity irrelevant by construction. KZ_INTERLACE=n restores a PCSX2 mode.
        k.interlaceMode = 1;
        if (const char *v = std::getenv("KZ_INTERLACE"))
            k.interlaceMode = std::clamp(std::atoi(v), 0, 9);
        if (const char *v = std::getenv("KZ_SMAA"))
            k.smaa = std::atoi(v) != 0;
        if (const char *v = std::getenv("KZ_TEX_DUMP")) // automation: dump every texture to textures/SCUS-97402/dumps
            k.dumpTextures = std::atoi(v) != 0;
        if (const char *v = std::getenv("KZ_TEX_REPLACE"))
            k.loadTextureReplacements = std::atoi(v) != 0;
        if (const char *v = std::getenv("KZ_SHARP_SCALING"))
            k.sharpPresent = std::atoi(v) != 0;
        if (const char *v = std::getenv("KZ_SHARPEN"))
            k.casSharpness = std::clamp(std::atoi(v), 0, 100);
        switch (c.aspect)
        {
        case KzAspect::Widescreen16x9:
        case KzAspect::UltrawideAuto: // wide frames are stretched to the wide ratio in kzgs, the others pillarboxed at 16:9
        case KzAspect::Ultrawide21x9:
        case KzAspect::Ultrawide32x9: k.aspect = KzgsAspect::Ratio16_9; break;
        case KzAspect::Classic4x3: k.aspect = KzgsAspect::Ratio4_3; break;
        case KzAspect::Stretch: k.aspect = KzgsAspect::Stretch; break;
        }
        k.vsync = c.vsync;
        if (const char *v = std::getenv("KZ_VSYNC")) // automation: force the present mode (latency measurements)
            k.vsync = std::atoi(v) != 0;
        if (const char *v = std::getenv("KZ_GS_QUEUE")) // automation: frames the game may run ahead of the GS thread
            k.maxQueuedFrames = std::clamp(std::atoi(v), 1, 8);
        // The game's GameIndex setting (halfPixelOffset=Native) leaves the top/left half native pixel of an upscaled frame
        // unwritten, so it shows stale VRAM as a dotted line (docs/findings.md, "Display edge artifacts"). The picture
        // starts 2 lines below the top edge (DISPLAY.DY), so the rim is on merged line 2 and column 0. Crop 4 columns
        // each side and 3/4 lines top/bottom: 8:7 in total, the 512:448 aspect, so the presented picture keeps its
        // shape and no letterbox row appears. KZ_CROP=l,t,r,b overrides (KZ_CROP=0,0,0,0 shows the uncropped frame).
        k.crop[0] = 4;
        k.crop[1] = 3;
        k.crop[2] = 4;
        k.crop[3] = 4;
        if (const char *cr = std::getenv("KZ_CROP"))
            std::sscanf(cr, "%d,%d,%d,%d", &k.crop[0], &k.crop[1], &k.crop[2], &k.crop[3]);
        // PCSX2's vertex-shader sprite expansion corrupts frames on NVIDIA under D3D11; the CPU path costs nothing measurable.
        k.vertexShaderExpand = k.renderer != KzgsRenderer::D3D11;
        if (const char *ve = std::getenv("KZ_VS_EXPAND")) // automation: force 0/1
            k.vertexShaderExpand = std::atoi(ve) != 0;
        static const std::string gpu = kzPreferredGpuName();
        k.adapter = gpu;
        return k;
    }

    const char *rendererName(KzgsRenderer renderer)
    {
        switch (renderer)
        {
        case KzgsRenderer::D3D11: return "d3d11";
        case KzgsRenderer::D3D12: return "d3d12";
        case KzgsRenderer::Vulkan: return "vulkan";
        case KzgsRenderer::Software: return "software";
        }
        return "unknown";
    }

    const char *aspectName(KzgsAspect aspect)
    {
        switch (aspect)
        {
        case KzgsAspect::Ratio4_3: return "4:3";
        case KzgsAspect::Ratio16_9: return "16:9";
        case KzgsAspect::Stretch: return "stretch";
        }
        return "unknown";
    }

    bool effectiveFxaa(const KzgsConfig &config)
    {
        return config.fxaa ||
               (config.smaa && config.renderer == KzgsRenderer::D3D11 && !kzgsSmaaEffective());
    }

    const char *effectiveAaName(const KzgsConfig &config)
    {
        if (config.smaa && config.renderer == KzgsRenderer::D3D11 && kzgsSmaaEffective())
            return "smaa";
        if (effectiveFxaa(config))
            return config.smaa && !config.fxaa ? "fxaa_fallback" : "fxaa";
        return "none";
    }

    const char *scalingName(const KzgsConfig &config)
    {
        if (!config.bilinearPresent)
            return "nearest";
        return config.sharpPresent ? "sharp_bilinear" : "bilinear";
    }

    std::string jsonEscape(const std::string &value)
    {
        std::string escaped;
        escaped.reserve(value.size());
        for (const unsigned char c : value)
        {
            switch (c)
            {
            case '\\': escaped += "\\\\"; break;
            case '"': escaped += "\\\""; break;
            case '\n': escaped += "\\n"; break;
            case '\r': escaped += "\\r"; break;
            case '\t': escaped += "\\t"; break;
            default:
                if (c >= 0x20u)
                    escaped.push_back(static_cast<char>(c));
                break;
            }
        }
        return escaped;
    }

    void writeConfigRecordLocked(GsState &s, const char *record)
    {
        if (!s.measurementFile)
            return;
        const KzgsConfig &k = s.activeConfig;
        const KzConfig &c = kzConfig();
        KzgsUpscalerStatus upscaler;
        const bool upscalerReported = kzgsGetUpscalerStatus(upscaler);
        s.reportedUpscaler = upscaler;
        s.hasReportedUpscaler = upscalerReported;
        const char *upscalerPipeline =
            upscaler.effective == KzgsUpscaler::FSR1 ?
                (upscaler.effectiveSharpening > 0 ? "\"fsr1_easu\",\"fsr1_rcas\"," : "\"fsr1_easu\",") :
            upscaler.effective == KzgsUpscaler::DLSS ? "\"provider_dlss\"," :
            upscaler.effective == KzgsUpscaler::XeSS ? "\"provider_xess\"," :
            upscaler.effective == KzgsUpscaler::FSR3 ? "\"provider_fsr3\"," : "";
        const bool preSharpHook = kzgsHasPreSharpPresentationHook();
        const char *fallbackPrescale = !preSharpHook || upscaler.effective == KzgsUpscaler::Off
                                           ? "\"sharp_prescale_if_upscaling\"," : "";
        const std::string adapter = jsonEscape(k.adapter);
        const auto envBool = [](const char *name, bool fallback)
        {
            const char *value = std::getenv(name);
            return value && *value ? std::atoi(value) != 0 : fallback;
        };
        const auto envInt = [](const char *name, int fallback)
        {
            const char *value = std::getenv(name);
            return value && *value ? std::atoi(value) : fallback;
        };
        const bool unlockAll = envBool("KZ_UNLOCK_ALL", c.unlockAllLevels);
        const int startLevel = std::clamp(envInt("KZ_START_LEVEL", c.startLevel), 0, 11);
        const bool skipIntro = kzTestingSkipIntroRequested(envBool("KZ_SKIP_INTRO", c.skipIntro), startLevel);
        const int startDifficulty = std::clamp(envInt("KZ_START_DIFFICULTY", c.startDifficulty), 0, 2);
        const KzPostDetailSettings detail = kzPostResolveDetailSettings(c, false);
        const char *cardMode = std::getenv("KZ_MC_ROOT") && std::getenv("KZ_MC_ROOT")[0] != '\0'
                                   ? "explicit_isolated"
                                   : c.testMemoryCard ? "test" : "normal";
        std::fprintf(
            s.measurementFile,
            "{\"schema_version\":1,\"record\":\"%s\",\"source_id\":\"%s\","
            "\"clock\":\"guest_vsync\",\"timing_rate_hz\":%d,\"renderer\":\"%s\",\"adapter\":\"%s\","
            "\"guest_vsync\":%llu,\"present_seq\":%llu,"
            "\"effective_config\":{\"upscale\":%d,"
            "\"render_scale\":{\"mode\":\"%s\",\"configured\":%d,\"effective\":%d,"
            "\"native_height\":%d,\"target_height\":%d},"
            "\"presentation_upscaler\":{\"reported\":%s,\"requested\":\"%s\",\"effective\":\"%s\","
            "\"reason\":\"%s\",\"sharpening_requested\":%d,\"sharpening_effective\":%d,"
            "\"provider_result\":%u,\"provider_reason\":%u,\"provider_native_code\":%d,"
            "\"temporal_observed\":%s,\"temporal_valid\":%s,\"temporal_frame\":%llu,"
            "\"temporal_valid_inputs\":%llu,\"temporal_missing_inputs\":%llu,"
            "\"temporal_invalid_inputs\":%llu,\"temporal_invalid_reasons\":%llu},"
            "\"output_resolution\":{\"width\":%d,\"height\":%d},"
            "\"pipeline_contract\":%d,\"pipeline\":[\"gs_merge\",\"aa\",%s"
            "\"crop_aspect\",%s\"cas\",\"present_filter\"],"
            "\"aspect\":\"%s\",\"anisotropy\":%d,\"mipmap_mode\":\"%s\","
            "\"render_distance\":%.3f,\"lod_scale\":%.3f,"
            "\"aa\":\"%s\",\"fxaa\":%s,\"smaa_requested\":%s,\"smaa_available\":%s,"
            "\"smaa_effective\":%s,\"texture_replacement\":%s,"
            "\"bilinear_present\":%s,\"sharp_present\":%s,\"cas_sharpness\":%d,\"vsync\":%s,"
            "\"crop\":[%d,%d,%d,%d],\"interlace_mode\":%d,\"vertex_shader_expand\":%s,"
            "\"max_queued_frames\":%d},"
            "\"testing\":{\"unlock_all_levels\":%s,\"skip_intro\":%s,\"start_level\":%d,"
            "\"start_difficulty\":%d,\"memory_card\":\"%s\"}}\n",
            record, kzRegionSerial(kzRegion()), kzTimingRate(), rendererName(k.renderer), adapter.c_str(),
            static_cast<unsigned long long>(s.currentGuestVsync.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(s.presentedSeq.load(std::memory_order_relaxed)), k.upscale,
            renderScaleModeName(s.activeScale.mode), s.activeScale.configuredScale, s.activeScale.effectiveScale,
            kReferenceRenderHeight, kReferenceRenderHeight * k.upscale,
            upscalerReported ? "true" : "false", kzgsUpscalerName(upscaler.requested),
            kzgsUpscalerName(upscaler.effective), kzgsUpscalerReasonName(upscaler.reason),
            upscaler.requestedSharpening, upscaler.effectiveSharpening,
            upscaler.providerResult, upscaler.providerReason, upscaler.providerNativeCode,
            upscaler.temporalObserved ? "true" : "false", upscaler.temporalValid ? "true" : "false",
            static_cast<unsigned long long>(upscaler.temporalFrameId),
            static_cast<unsigned long long>(upscaler.temporalValidInputs),
            static_cast<unsigned long long>(upscaler.temporalMissingInputs),
            static_cast<unsigned long long>(upscaler.temporalInvalidInputs),
            static_cast<unsigned long long>(upscaler.temporalInvalidReasons),
            s.windowWidth, s.windowHeight, preSharpHook ? 2 : 1, fallbackPrescale, upscalerPipeline, aspectName(k.aspect),
            k.anisotropy, k.mipmapMode == KzgsMipmapMode::BaseOnly ? "base_only" : "ps2",
            detail.renderDistance, detail.lodScale,
            effectiveAaName(k), effectiveFxaa(k) ? "true" : "false",
            k.smaa ? "true" : "false", kzgsSmaaAvailable() ? "true" : "false",
            kzgsSmaaEffective() ? "true" : "false",
            k.loadTextureReplacements ? "true" : "false", k.bilinearPresent ? "true" : "false",
            k.sharpPresent ? "true" : "false", k.casSharpness, k.vsync ? "true" : "false",
            k.crop[0], k.crop[1], k.crop[2], k.crop[3], k.interlaceMode,
            k.vertexShaderExpand ? "true" : "false", k.maxQueuedFrames,
            unlockAll ? "true" : "false", skipIntro ? "true" : "false", startLevel,
            startDifficulty, cardMode);
        std::fflush(s.measurementFile);
    }

    void reportUpscaler(GsState &s)
    {
        KzgsUpscalerStatus current;
        if (!kzgsGetUpscalerStatus(current))
            return;
        std::lock_guard<std::mutex> lock(s.measurementMutex);
        const KzgsUpscalerStatus &previous = s.reportedUpscaler;
        if (s.hasReportedUpscaler && current.requested == previous.requested &&
            current.effective == previous.effective && current.requestedSharpening == previous.requestedSharpening &&
            current.effectiveSharpening == previous.effectiveSharpening && current.reason == previous.reason &&
            current.providerResult == previous.providerResult && current.providerReason == previous.providerReason &&
            current.providerNativeCode == previous.providerNativeCode &&
            current.temporalObserved == previous.temporalObserved && current.temporalValid == previous.temporalValid &&
            current.temporalValidInputs == previous.temporalValidInputs &&
            current.temporalMissingInputs == previous.temporalMissingInputs &&
            current.temporalInvalidInputs == previous.temporalInvalidInputs &&
            current.temporalInvalidReasons == previous.temporalInvalidReasons)
            return;
        s.reportedUpscaler = current;
        s.hasReportedUpscaler = true;
        std::cout << "[kz] presentation upscaler: requested=" << kzgsUpscalerName(current.requested)
                  << ", effective=" << kzgsUpscalerName(current.effective)
                  << ", reason=" << kzgsUpscalerReasonName(current.reason)
                  << ", sharpening=" << current.effectiveSharpening;
        if (current.providerMessage[0])
            std::cout << ", detail=" << current.providerMessage;
        std::cout << std::endl;
        writeConfigRecordLocked(s, "config");
    }

    void reportResolution(GsState &s)
    {
        KzgsResolutionInfo current;
        if (!kzgsGetResolutionInfo(current) ||
            (current.renderWidth == s.reportedResolution.renderWidth &&
             current.renderHeight == s.reportedResolution.renderHeight &&
             current.outputWidth == s.reportedResolution.outputWidth &&
             current.outputHeight == s.reportedResolution.outputHeight))
            return;
        s.reportedResolution = current;
        const bool outputUpscale =
            current.outputWidth > current.renderWidth || current.outputHeight > current.renderHeight;
        std::cout << "[kz] effective resolution: render " << current.renderWidth << 'x' << current.renderHeight
                  << " -> output " << current.outputWidth << 'x' << current.outputHeight
                  << " (" << (outputUpscale ? "output upscale" : "native/downsample") << ')' << std::endl;

        std::lock_guard<std::mutex> lock(s.measurementMutex);
        if (!s.measurementFile)
            return;
        std::fprintf(
            s.measurementFile,
            "{\"schema_version\":1,\"record\":\"resolution\",\"guest_vsync\":%llu,"
            "\"render_width\":%d,\"render_height\":%d,\"output_width\":%d,\"output_height\":%d,"
            "\"output_upscale\":%s}\n",
            static_cast<unsigned long long>(s.currentGuestVsync.load(std::memory_order_relaxed)),
            current.renderWidth, current.renderHeight, current.outputWidth, current.outputHeight,
            outputUpscale ? "true" : "false");
        std::fflush(s.measurementFile);
    }

    void openMeasurement(GsState &s)
    {
        std::lock_guard<std::mutex> lock(s.measurementMutex);
        if (s.measurementFile)
        {
            std::fclose(s.measurementFile);
            s.measurementFile = nullptr;
        }
        s.firePressed = false;
        if (s.shotDir.empty())
            return;
        const std::filesystem::path path = std::filesystem::path(s.shotDir) / "capture.jsonl";
        s.measurementFile = std::fopen(path.string().c_str(), "w");
        if (!s.measurementFile)
        {
            std::fprintf(stderr, "[kz-measure] cannot open %s\n", path.string().c_str());
            return;
        }
        writeConfigRecordLocked(s, "run");
    }

    void closeMeasurement(GsState &s)
    {
        std::lock_guard<std::mutex> lock(s.measurementMutex);
        if (!s.measurementFile)
            return;
        std::fprintf(s.measurementFile,
                     "{\"schema_version\":1,\"record\":\"run_end\",\"guest_vsync\":%llu,"
                     "\"present_seq\":%llu}\n",
                     static_cast<unsigned long long>(s.currentGuestVsync.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(s.presentedSeq.load(std::memory_order_relaxed)));
        std::fclose(s.measurementFile);
        s.measurementFile = nullptr;
    }

    void recordCapture(GsState &s, const char *capturePoint, const char *file, int width, int height,
                       uint64_t guestVsync, uint64_t presentSeq)
    {
        std::lock_guard<std::mutex> lock(s.measurementMutex);
        if (!s.measurementFile)
            return;
        const uint64_t gameplayOrigin = s.gameplayStartVsync.load(std::memory_order_acquire);
        char gameplayOffset[32] = "null";
        if (s.guestShotGameplayOffset > 0 && gameplayOrigin > 0 && guestVsync >= gameplayOrigin)
            std::snprintf(gameplayOffset, sizeof(gameplayOffset), "%llu",
                         static_cast<unsigned long long>(guestVsync - gameplayOrigin));
        std::fprintf(
            s.measurementFile,
            "{\"schema_version\":1,\"record\":\"frame\",\"frame_id\":%llu,\"guest_vsync\":%llu,"
            "\"guest_time_s\":%.9f,\"gameplay_offset_vsync\":%s,"
            "\"present_seq\":%llu,\"capture_point\":\"%s\","
            "\"file\":\"%s\",\"width\":%d,\"height\":%d}\n",
            static_cast<unsigned long long>(guestVsync), static_cast<unsigned long long>(guestVsync),
            kzTimingRate() > 0 ? static_cast<double>(guestVsync) / kzTimingRate() : 0.0,
            gameplayOffset, static_cast<unsigned long long>(presentSeq), capturePoint, file, width, height);
        std::fflush(s.measurementFile);
    }

    void recordTimingSample(GsState &s, uint64_t guestVsync, uint64_t presentSeq)
    {
        std::lock_guard<std::mutex> lock(s.measurementMutex);
        if (!s.measurementFile)
            return;
        std::fprintf(
            s.measurementFile,
            "{\"schema_version\":1,\"record\":\"timing_sample\",\"guest_vsync\":%llu,"
            "\"guest_time_s\":%.9f,\"present_seq\":%llu}\n",
            static_cast<unsigned long long>(guestVsync),
            kzTimingRate() > 0 ? static_cast<double>(guestVsync) / kzTimingRate() : 0.0,
            static_cast<unsigned long long>(presentSeq));
        std::fflush(s.measurementFile);
    }

    // Runtime GSRegisters -> PCSX2 GSPrivRegSet layout (see kzgs.h), into `out` (0x2000 bytes).
    void snapshotPrivRegs(GsState &s, uint8_t *out)
    {
        const GSRegisters &r = s.runtime->memory().gs();
        auto put = [out](uint32_t off, uint64_t v) { std::memcpy(out + off, &v, 8); };
        // sceGsResetGraph is an HLE stub in the runtime and never programs the CRTC sync registers. PCSX2 derives the
        // video mode from SMODE1.CMOD/LC (0 = VESA, wrong display rules) and field flipping from SYNCV.VFP, so fall
        // back to the NTSC values libgraph writes.
        constexpr uint64_t kNtscSmode1 = 0x0000000740834504ull; // CMOD=2 (NTSC), LC=32
        constexpr uint64_t kNtscSyncv = 0x00C7800601A01801ull;  // VFP=1
        put(0x000, r.pmode);
        put(0x010, r.smode1 ? r.smode1 : kNtscSmode1);
        put(0x020, r.smode2);
        put(0x030, r.srfsh);
        put(0x040, r.synch1);
        put(0x050, r.synch2);
        put(0x060, r.syncv ? r.syncv : kNtscSyncv);
        put(0x070, r.dispfb1);
        put(0x080, r.display1);
        // Killzone's own interlace flicker filter: read circuit 2 starts one line below circuit 1 (DBY 1 instead of 0, one line less)
        // and PMODE blends the two 50/50. PCSX2's PCRTCAntiBlur removes the blend by realigning circuit 2, but then PCSX2 keeps two
        // render-target lookups for the same buffer (one per circuit) and some frames come out as a 50 % blend of two frames
        // (text doubled 1 to 3 lines apart; docs/findings.md "Menu jitter and blur"). Presenting circuit 1 alone is the same picture
        // without the second lookup. KZ_FLICKER_FILTER=1 passes the registers through unchanged.
        uint64_t dispfb2 = r.dispfb2, display2 = r.display2;
        static const bool keepFilter = std::getenv("KZ_FLICKER_FILTER") && std::getenv("KZ_FLICKER_FILTER")[0] == '1';
        if (!keepFilter && (r.pmode & 3u) == 3u)
        {
            const uint64_t fbLow = 0xFFFFFFFFull, dbxMask = 0x7FFull << 32, dbyMask = 0x7FFull << 43;
            const uint64_t dby1 = (r.dispfb1 & dbyMask) >> 43, dby2 = (r.dispfb2 & dbyMask) >> 43;
            const uint64_t dhMask = 0x7FFull << 44;
            const bool sameFb = (r.dispfb1 & (fbLow | dbxMask)) == (r.dispfb2 & (fbLow | dbxMask)) && dby2 >= dby1 && dby2 - dby1 <= 1;
            const uint64_t dh1 = (r.display1 & dhMask) >> 44, dh2 = (r.display2 & dhMask) >> 44;
            const bool sameWindow = (r.display1 & ~dhMask) == (r.display2 & ~dhMask) && dh1 >= dh2 && dh1 - dh2 <= 1;
            if (sameFb && sameWindow)
            {
                dispfb2 = r.dispfb1;
                display2 = r.display1;
            }
        }
        put(0x090, dispfb2);
        put(0x0A0, display2);
        put(0x0B0, r.extbuf);
        put(0x0C0, r.extdata);
        put(0x0D0, r.extwrite);
        put(0x0E0, r.bgcolor);
        put(0x1000, r.csr.load(std::memory_order_acquire));
        put(0x1010, r.imr);
        put(0x1040, r.busdir);
        put(0x1080, r.siglblid);
    }

    bool savePng(const char *path, std::vector<uint8_t> &rgba, int w, int h)
    {
        for (size_t i = 3; i < rgba.size(); i += 4)
            rgba[i] = 0xFF;
        SDL_Surface *surf = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_RGBA32, rgba.data(), w * 4);
        if (!surf)
            return false;
        const bool ok = SDL_SavePNG(surf, path);
        SDL_DestroySurface(surf);
        return ok;
    }

    // KZ_SHOT_DIR frames. gs_*.png = the GS output at internal resolution. KZ_SHOT_PRESENT=1 also writes gp_*.png = the
    // image as presented in the window (aspect-corrected and scaled to the window size, KZ_WINDOW_SIZE=WxH in automation).
    void saveShot(GsState &s, long long seconds)
    {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        char name[96];
        const int index = s.shotIndex++;
        const uint64_t guestVsync = s.currentGuestVsync.load(std::memory_order_relaxed);
        const uint64_t presentSeq = s.presentedSeq.load(std::memory_order_relaxed);
        if (kzgsReadback(rgba, w, h) && w > 0 && h > 0)
        {
            std::snprintf(name, sizeof(name), "/gs_%03d_t%llds_f%llu.png", index, seconds, static_cast<unsigned long long>(s.frames.load(std::memory_order_relaxed)));
            if (savePng((s.shotDir + name).c_str(), rgba, w, h))
                recordCapture(s, "gs_internal", name + 1, w, h, guestVsync, presentSeq);
            else
                std::fprintf(stderr, "[kz-measure] failed to save %s\n", (s.shotDir + name).c_str());
        }
        else
            std::fprintf(stderr, "[kz-measure] internal readback failed at guest vsync %llu\n",
                         static_cast<unsigned long long>(guestVsync));
        static const bool present = std::getenv("KZ_SHOT_PRESENT") && std::getenv("KZ_SHOT_PRESENT")[0] == '1';
        if (present)
        {
            int ww = 1280, wh = 896;
            if (const char *v = std::getenv("KZ_WINDOW_SIZE"))
                std::sscanf(v, "%dx%d", &ww, &wh);
            if (kzgsReadback(rgba, w, h, ww, wh) && w > 0 && h > 0)
            {
                std::snprintf(name, sizeof(name), "/gp_%03d_t%llds_f%llu.png", index, seconds, static_cast<unsigned long long>(s.frames.load(std::memory_order_relaxed)));
                if (savePng((s.shotDir + name).c_str(), rgba, w, h))
                    recordCapture(s, "presented_output", name + 1, w, h, guestVsync, presentSeq);
                else
                    std::fprintf(stderr, "[kz-measure] failed to save %s\n", (s.shotDir + name).c_str());
            }
            else
                std::fprintf(stderr, "[kz-measure] presented readback failed at guest vsync %llu\n",
                             static_cast<unsigned long long>(guestVsync));
        }
    }

    uint64_t rd64(const uint8_t *b, uint32_t off)
    {
        uint64_t v;
        std::memcpy(&v, b + off, 8);
        return v;
    }

    void burstFinish(GsState &s)
    {
        std::vector<KzgsBurstFrame> frames;
        KzgsBurstCapturePoint point = KzgsBurstCapturePoint::Unavailable;
        if (!kzgsBurstTakeEx(frames, point))
            return;
        s.burstArmed = false;
        const int index = s.burstIndex++;
        char name[160];
        for (auto &b : frames)
        {
            std::snprintf(name, sizeof(name), "/gb_%02d_%04llu_fld%d_sm%d_fb%d-%d-%d-%d%s.png", index, static_cast<unsigned long long>(b.seq), b.field, b.scanmask, b.rc[0], b.rc[1], b.rc[2], b.rc[3],
                          b.gameDeint ? "_deint" : "");
            uint64_t guestVsync = s.currentGuestVsync.load(std::memory_order_relaxed);
            uint64_t presentSeq = b.seq;
            for (const auto &line : s.vblankLog)
                if (static_cast<uint64_t>(line[3]) == b.seq + 1u)
                {
                    guestVsync = static_cast<uint64_t>(line[11]);
                    presentSeq = static_cast<uint64_t>(line[3]);
                    break;
                }
            if (savePng((s.shotDir + name).c_str(), b.rgba, b.width, b.height))
            {
                recordCapture(s, kzgsBurstCapturePointName(point), name + 1, b.width, b.height, guestVsync, presentSeq);
            }
            else
                std::fprintf(stderr, "[kz-measure] failed to save %s\n", (s.shotDir + name).c_str());
        }
        for (auto &b : frames)
        {
            std::snprintf(name, sizeof(name), "/gb_%02d_%04llu.tc.txt", index, static_cast<unsigned long long>(b.seq));
            if (FILE *f = std::fopen((s.shotDir + name).c_str(), "w"))
            {
                std::fputs(b.tcInfo.c_str(), f);
                std::fclose(f);
            }
        }
        std::snprintf(name, sizeof(name), "/gb_%02d.csv", index);
        if (FILE *f = std::fopen((s.shotDir + name).c_str(), "w"))
        {
            std::fprintf(f, "vblank_frame,field,presented,present_seq,ns,pmode,smode2,dispfb1,display1,dispfb2,display2,guest_vsync\n");
            for (auto &l : s.vblankLog)
                std::fprintf(f, "%lld,%lld,%lld,%lld,%lld,%llx,%llx,%llx,%llx,%llx,%llx,%lld\n", l[0], l[1], l[2], l[3], l[4],
                             static_cast<unsigned long long>(l[5]), static_cast<unsigned long long>(l[6]), static_cast<unsigned long long>(l[7]),
                             static_cast<unsigned long long>(l[8]), static_cast<unsigned long long>(l[9]), static_cast<unsigned long long>(l[10]), l[11]);
            std::fclose(f);
        }
        s.vblankLog.clear();
    }

    // GIF packets since the last presented vsync (runVsync skips presenting unchanged frames, see there).
    std::atomic<uint64_t> g_packetsSinceVsync{0};
    std::atomic<uint64_t> g_pathPackets[4]{};
    // Debug: last A+D writes of interest and primitive count (PACKED/REGLIST parsing, first 64 KB of each packet).
    std::atomic<uint64_t> g_lastFrame1{0}, g_lastFrame2{0}, g_lastPrim{0}, g_primWrites{0}, g_imageTransfers{0}, g_lastBitblt{0};

    void inspectGif(const uint8_t *data, uint32_t size)
    {
        uint32_t off = 0;
        while (off + 16 <= size)
        {
            uint64_t lo, hi;
            std::memcpy(&lo, data + off, 8);
            std::memcpy(&hi, data + off + 8, 8);
            off += 16;
            const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFF);
            const bool eop = (lo >> 15) & 1;
            const bool pre = (lo >> 46) & 1;
            const uint32_t flg = static_cast<uint32_t>((lo >> 58) & 3);
            uint32_t nreg = static_cast<uint32_t>((lo >> 60) & 0xF);
            if (nreg == 0)
                nreg = 16;
            if (pre)
                g_primWrites.fetch_add(1, std::memory_order_relaxed), g_lastPrim.store((lo >> 47) & 0x7FF);
            if (flg == 0) // PACKED
            {
                for (uint32_t l = 0; l < nloop && off + 16 <= size; ++l)
                    for (uint32_t r = 0; r < nreg && off + 16 <= size; ++r, off += 16)
                    {
                        const uint32_t reg = static_cast<uint32_t>((hi >> (4 * r)) & 0xF);
                        if (reg != 0xE)
                            continue;
                        uint64_t val, addr;
                        std::memcpy(&val, data + off, 8);
                        std::memcpy(&addr, data + off + 8, 8);
                        switch (addr & 0xFF)
                        {
                        case 0x4C: g_lastFrame1.store(val); break;
                        case 0x4D: g_lastFrame2.store(val); break;
                        case 0x00: g_primWrites.fetch_add(1, std::memory_order_relaxed); g_lastPrim.store(val); break;
                        case 0x50: g_lastBitblt.store(val); break;
                        case 0x53: g_imageTransfers.fetch_add(1, std::memory_order_relaxed); break;
                        default: break;
                        }
                    }
            }
            else if (flg == 1) // REGLIST
                off += ((nloop * nreg + 1) / 2) * 16;
            else // IMAGE
                off += nloop * 16;
            if (eop)
                break;
        }
    }
    std::atomic<uint64_t> g_pathQwords[4]{};

    // KZ_GS_TRACE=<file>: records GIF packets and the privileged register block at each vsync, from vsync
    // KZ_GS_TRACE_START for KZ_GS_TRACE_FRAMES frames (default 3000 / 120). Replayed by tools/gs_replay.
    struct Trace
    {
        FILE *f = nullptr;
        uint64_t start = 3000, frames = 120;
        bool active(uint64_t frame) const { return f && frame >= start && frame < start + frames; }
    };
    Trace &trace()
    {
        static Trace t = []() {
            Trace t;
            if (const char *path = std::getenv("KZ_GS_TRACE"))
            {
                t.f = std::fopen(path, "wb");
                if (const char *v = std::getenv("KZ_GS_TRACE_START")) t.start = std::strtoull(v, nullptr, 10);
                if (const char *v = std::getenv("KZ_GS_TRACE_FRAMES")) t.frames = std::strtoull(v, nullptr, 10);
            }
            return t;
        }();
        return t;
    }
    void traceRecord(uint32_t type, uint32_t arg, const void *data, uint32_t size)
    {
        Trace &t = trace();
        const uint32_t hdr[3] = {type, arg, size};
        std::fwrite(hdr, sizeof(hdr), 1, t.f);
        if (size)
            std::fwrite(data, size, 1, t.f);
    }

    // KZ_GS_HASH=1: one line per vsync with the number of GIF packets per path and an order-sensitive FNV-1a hash of
    // every packet since the previous vsync (path, size, bytes). Used to compare the packet stream of the synchronous
    // and the threaded VIF1 path (same game state -> same hashes). Only touched from the thread that feeds kzgs.
    struct FrameHash
    {
        bool enabled = std::getenv("KZ_GS_HASH") && std::getenv("KZ_GS_HASH")[0] == '1';
        uint64_t h = 0xcbf29ce484222325ull;
        uint32_t packets[4] = {};
        void add(const void *p, size_t n)
        {
            const uint8_t *b = static_cast<const uint8_t *>(p);
            for (size_t i = 0; i < n; ++i)
                h = (h ^ b[i]) * 0x100000001b3ull;
        }
    };
    FrameHash &frameHash()
    {
        static FrameHash f;
        return f;
    }

    void onGifPacket(int path, const uint8_t *data, uint32_t sizeBytes)
    {
        if (FrameHash &fh = frameHash(); fh.enabled)
        {
            const uint32_t hdr[2] = {static_cast<uint32_t>(path), sizeBytes};
            fh.add(hdr, sizeof(hdr));
            fh.add(data, sizeBytes);
            if (path >= 1 && path <= 3)
                ++fh.packets[path];
        }
        if (trace().active(gs().frames.load(std::memory_order_relaxed)))
            traceRecord(1, static_cast<uint32_t>(path), data, sizeBytes);
        if (path >= 1 && path <= 3)
        {
            // One thread feeds kzgs at a time (the VIF1 worker, or the EE thread with the worker idle): plain
            // load+store instead of a locked add.
            g_pathPackets[path].store(g_pathPackets[path].load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
            g_pathQwords[path].store(g_pathQwords[path].load(std::memory_order_relaxed) + sizeBytes / 16u, std::memory_order_relaxed);
            static const bool dbg = std::getenv("KZ_GS_DEBUG") && std::getenv("KZ_GS_DEBUG")[0] == '1';
            if (dbg)
                inspectGif(data, sizeBytes);
        }
        kzgsGifTransfer(path, data, sizeBytes / 16u);
        g_packetsSinceVsync.store(g_packetsSinceVsync.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
    }

    // KZ_GS_DEBUG=1: one line per ~second with display registers, fade level and GIF traffic.
    void debugLine(GsState &s)
    {
        static const bool enabled = std::getenv("KZ_GS_DEBUG") && std::getenv("KZ_GS_DEBUG")[0] == '1';
        if (!enabled || (s.frames.load() % 60u) != 0u)
            return;
        const GSRegisters &r = s.runtime->memory().gs();
        const uint8_t *ram = s.runtime->memory().getRDRAM();
        uint32_t fade = 0, vs = 0, countAcc = 0, countLast = 0;
        const KzAddrs &a = kzAddrs();
        std::memcpy(&fade, ram + a.fadeLevel, 4);
        std::memcpy(&vs, ram + a.vsyncCounter, 4);
        std::memcpy(&countAcc, ram + a.vsyncCountAcc, 4);
        std::memcpy(&countLast, ram + a.vsyncCountLast, 4);
        std::fprintf(stderr, "[gsdbg] smode1=%llx synch1=%llx synch2=%llx syncv=%llx srfsh=%llx\n",
                     static_cast<unsigned long long>(r.smode1), static_cast<unsigned long long>(r.synch1),
                     static_cast<unsigned long long>(r.synch2), static_cast<unsigned long long>(r.syncv),
                     static_cast<unsigned long long>(r.srfsh));
        std::fprintf(stderr, "[gsdbg] count acc=%u last=%u\n", countAcc, countLast);
        std::fprintf(stderr,
                     "[gsdbg] f=%llu vs=%u fade=%u pmode=%llx smode2=%llx dispfb1=%llx display1=%llx dispfb2=%llx display2=%llx bg=%llx "
                     "p1=%llu/%llu p2=%llu/%llu p3=%llu/%llu\n",
                     static_cast<unsigned long long>(s.frames.load()), vs, fade,
                     static_cast<unsigned long long>(r.pmode), static_cast<unsigned long long>(r.smode2),
                     static_cast<unsigned long long>(r.dispfb1), static_cast<unsigned long long>(r.display1),
                     static_cast<unsigned long long>(r.dispfb2), static_cast<unsigned long long>(r.display2),
                     static_cast<unsigned long long>(r.bgcolor),
                     static_cast<unsigned long long>(g_pathPackets[1].load()), static_cast<unsigned long long>(g_pathQwords[1].load()),
                     static_cast<unsigned long long>(g_pathPackets[2].load()), static_cast<unsigned long long>(g_pathQwords[2].load()),
                     static_cast<unsigned long long>(g_pathPackets[3].load()), static_cast<unsigned long long>(g_pathQwords[3].load()));
        std::fprintf(stderr, "[gsdbg]   frame1=%llx frame2=%llx prims=%llu lastprim=%llx trxdir=%llu bitblt=%llx\n",
                     static_cast<unsigned long long>(g_lastFrame1.load()), static_cast<unsigned long long>(g_lastFrame2.load()),
                     static_cast<unsigned long long>(g_primWrites.load()), static_cast<unsigned long long>(g_lastPrim.load()),
                     static_cast<unsigned long long>(g_imageTransfers.load()), static_cast<unsigned long long>(g_lastBitblt.load()));
    }

    // The GS half of a guest vblank. With the runtime's VIF1 worker thread it runs on that thread, after every GIF packet
    // queued before the vblank (PS2HostGs::vsyncOrdered); otherwise inline. `job` carries the privileged registers as the
    // EE saw them at the vblank.
    struct VsyncJob
    {
        uint64_t guestVsync = 0;
        int field = 0;
        bool wide = false; // frame drawn with a widened 3D view (kz_widescreen.cpp)
        KzgsTemporalGuestObservation temporal{};
        alignas(16) uint8_t regs[0x2000] = {};
    };

    // kzgs trace hook -> timeline recorder (KZ_TIMELINE); see ext/kzgs/include/kzgs.h for the ids.
    void onKzgsTrace(int id, uint32_t a)
    {
        using namespace ps2tl;
        static const Id map[] = {
            Count, GS_IDLE_B, GS_IDLE_E, GS_VSYNC_B, GS_VSYNC_E, GS_THROTTLE_B, GS_THROTTLE_E,
            GS_RING_B, GS_RING_E, GS_QUEUED, GS_UPLOAD_DRAW, GPU_FRAME, GS_MERGE_B, GS_MERGE_E,
            GS_UPSCALE_B, GS_UPSCALE_E, GS_SHARPEN_B, GS_SHARPEN_E, GS_PRESENT_B, GS_PRESENT_E,
            GPU_UPLOAD_DRAW, GPU_MERGE, GPU_UPSCALE, GPU_SHARPEN, GPU_PRESENT};
        if (id >= 1 && id < static_cast<int>(std::size(map)))
            rec(map[id], a);
    }

    void runVsyncBody(VsyncJob *rawJob);

    void runVsync(void *arg)
    {
        ps2tl::Span tl(ps2tl::VSYNC_B, ps2tl::VSYNC_E);
        runVsyncBody(static_cast<VsyncJob *>(arg));
    }

    void runVsyncBody(VsyncJob *rawJob)
    {
        std::unique_ptr<VsyncJob> job(rawJob);
        GsState &s = gs();
        if (!s.attached.load(std::memory_order_acquire))
            return;
        const int field = job->field;
        s.currentGuestVsync.store(job->guestVsync, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(s.pendingMutex);
            if (s.resizePending)
            {
                kzgsResize(s.resizeW, s.resizeH);
                if (s.resizeW > 0 && s.resizeH > 0)
                {
                    s.windowWidth = s.resizeW;
                    s.windowHeight = s.resizeH;
                }
                s.resizePending = false;
            }
            if (s.configPending)
            {
                const bool upscalerChanged = s.activeConfig.upscaler != s.pendingConfig.upscaler ||
                    s.activeConfig.upscalerSharpening != s.pendingConfig.upscalerSharpening;
                kzgsUpdateConfigV1(s.pendingConfig);
                if (upscalerChanged)
                    kzgsSync();
                s.activeConfig = s.pendingConfig;
                s.activeScale = s.pendingScale;
                {
                    std::lock_guard<std::mutex> measurementLock(s.measurementMutex);
                    writeConfigRecordLocked(s, "config");
                }
                s.configPending = false;
            }
        }
        std::memcpy(s.privRegs, job->regs, sizeof(s.privRegs));
        if (trace().active(s.frames.load(std::memory_order_relaxed)))
        {
            traceRecord(2, static_cast<uint32_t>(field), s.privRegs, sizeof(s.privRegs));
            std::fflush(trace().f);
        }
        else if (trace().f && s.frames.load(std::memory_order_relaxed) == trace().start + trace().frames)
            std::fflush(trace().f), std::fprintf(stderr, "[kz] GS trace complete\n");
        if (FrameHash &fh = frameHash(); fh.enabled)
        {
            std::fprintf(stderr, "[gshash] f=%llu p1=%u p2=%u p3=%u h=%016llx\n",
                         static_cast<unsigned long long>(s.frames.load(std::memory_order_relaxed)), fh.packets[1],
                         fh.packets[2], fh.packets[3], static_cast<unsigned long long>(fh.h));
            fh.h = 0xcbf29ce484222325ull;
            fh.packets[1] = fh.packets[2] = fh.packets[3] = 0;
        }
        // At high guest vblank rates most vblanks show a frame the GS already presented (no new GIF packets, same
        // display registers). Presenting it again costs a full GS vsync and blocks the VIF1 worker whenever the GS has
        // maxQueuedFrames queued, which is what capped high vblank rates. KZ_GS_PRESENT_ALL=1 presents every vblank.
        static const bool presentAll = std::getenv("KZ_GS_PRESENT_ALL") && std::getenv("KZ_GS_PRESENT_ALL")[0] == '1';
        static uint8_t lastDisplayRegs[0xF0] = {};
        static bool presentedOnce = false;
        // This runs on the VIF1/GIF worker and the EE waits for that worker (every VIF register write in the vblank handler
        // is a barrier), so it must never wait for the GS thread: when Present is slow (an external frame limiter such as
        // RTSS sleeps inside it, or a display slower than the guest vblank rate) a blocking kzgsVsync stalled the whole EE and
        // the loading screen crawled or hung (issue #9). A busy GS drops this vblank's presentation; the next one shows the
        // newest frame (the packets and register changes stay pending). This is the default; KZ_GS_BLOCK=1 brings back the old blocking throttle (A/B tests).
        static const bool blockingThrottle = std::getenv("KZ_GS_BLOCK") && std::getenv("KZ_GS_BLOCK")[0] == '1';
        const bool newPackets = g_packetsSinceVsync.load(std::memory_order_relaxed) != 0;
        const bool regsChanged = std::memcmp(lastDisplayRegs, s.privRegs, sizeof(lastDisplayRegs)) != 0;
        s.temporalDelivery.prepare(job->temporal);
        bool didPresent = false;
        if (presentAll || !presentedOnce || newPackets || regsChanged)
        {
            const bool firstPresent = !presentedOnce;
            if (blockingThrottle)
                kzgsVsyncTemporal(field, regsChanged || firstPresent, job->wide, &job->temporal), didPresent = true;
            else
                didPresent = kzgsVsyncTryTemporal(field, regsChanged || firstPresent, job->wide, &job->temporal);
            if (didPresent)
            {
                g_packetsSinceVsync.store(0, std::memory_order_relaxed);
                std::memcpy(lastDisplayRegs, s.privRegs, sizeof(lastDisplayRegs));
                presentedOnce = true;
            }
        }
        s.temporalDelivery.complete(didPresent, newPackets || regsChanged || !presentedOnce);
        reportResolution(s);
        reportUpscaler(s);
        if (didPresent)
        {
            s.presentedSeq.fetch_add(1, std::memory_order_relaxed);
            if (s.gameplayFramesActive.load(std::memory_order_acquire))
                s.gameplayFrames.fetch_add(1, std::memory_order_relaxed);
        }
        if (s.burstArmed)
        {
            s.vblankLog.push_back({static_cast<long long>(s.frames.load(std::memory_order_relaxed)), field, didPresent ? 1 : 0,
                                   static_cast<long long>(s.presentedSeq.load(std::memory_order_relaxed)),
                                   std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - s.start).count(),
                                   static_cast<long long>(rd64(s.privRegs, 0x00)), static_cast<long long>(rd64(s.privRegs, 0x20)),
                                   static_cast<long long>(rd64(s.privRegs, 0x70)), static_cast<long long>(rd64(s.privRegs, 0x80)),
                                   static_cast<long long>(rd64(s.privRegs, 0x90)), static_cast<long long>(rd64(s.privRegs, 0xA0)),
                                   static_cast<long long>(job->guestVsync)});
            burstFinish(s);
        }
        s.frames.fetch_add(1, std::memory_order_relaxed);
        debugLine(s);
        if (!s.shotDir.empty())
        {
            const auto now = std::chrono::steady_clock::now();
            const uint64_t guestVsync = s.currentGuestVsync.load(std::memory_order_relaxed);
            const bool guestScheduled = s.guestShotInterval > 0;
            if (guestScheduled && s.nextGuestShot == 0 && s.guestShotGameplayOffset > 0)
            {
                const uint64_t origin = s.gameplayStartVsync.load(std::memory_order_acquire);
                if (origin > 0)
                {
                    s.nextGuestShot = origin + s.guestShotGameplayOffset;
                    std::cout << "[kz-measure] gameplay capture origin " << origin << ", first "
                              << s.nextGuestShot << std::endl;
                }
            }
            if ((guestScheduled && s.nextGuestShot > 0 && guestVsync >= s.nextGuestShot) ||
                (!guestScheduled && now >= s.nextShot))
            {
                if (guestScheduled)
                {
                    do
                    {
                        s.nextGuestShot += s.guestShotInterval;
                    } while (s.nextGuestShot <= guestVsync);
                }
                else
                {
                    s.nextShot = now + std::chrono::seconds(s.shotInterval);
                }
                if (s.captureMetadataOnly)
                {
                    recordTimingSample(s, guestVsync, s.presentedSeq.load(std::memory_order_relaxed));
                }
                else
                {
                    static const int burstN = std::getenv("KZ_SHOT_BURST") ? std::atoi(std::getenv("KZ_SHOT_BURST")) : 0;
                    static const long long burstFrom = std::getenv("KZ_SHOT_BURST_FROM") ? std::atoll(std::getenv("KZ_SHOT_BURST_FROM")) : 0;
                    static const long long burstTo = std::getenv("KZ_SHOT_BURST_TO") ? std::atoll(std::getenv("KZ_SHOT_BURST_TO")) : 1000000;
                    const long long nowSec = std::chrono::duration_cast<std::chrono::seconds>(now - s.start).count();
                    if (burstN > 0 && !s.burstArmed && nowSec >= burstFrom && nowSec <= burstTo)
                    {
                        static const int burstPresent = std::getenv("KZ_SHOT_BURST_PRESENT") ? std::atoi(std::getenv("KZ_SHOT_BURST_PRESENT")) : 0; // 1: window-sized snapshot, 2: backbuffer or diagnostic recomposition
                        int ww = 0, wh = 0;
                        if (burstPresent == 2)
                            ww = -1, wh = -1;
                        else if (burstPresent == 1)
                        {
                            ww = 1280, wh = 896;
                            if (const char *v = std::getenv("KZ_WINDOW_SIZE"))
                                std::sscanf(v, "%dx%d", &ww, &wh);
                        }
                        s.vblankLog.clear();
                        s.burstArmed = true;
                        kzgsBurstArm(burstN, ww, wh);
                    }
                    if (burstN <= 0)
                    {
                        const long long captureSeconds =
                            guestScheduled && kzTimingRate() > 0
                                ? static_cast<long long>(guestVsync / static_cast<uint64_t>(kzTimingRate()))
                                : std::chrono::duration_cast<std::chrono::seconds>(now - s.start).count();
                        saveShot(s, captureSeconds);
                    }
                }
            }
        }
    }

    void onVsync(uint64_t guestVsync, int field)
    {
        GsState &s = gs();
        kzTimingOnVsync(s.runtime->memory().getRDRAM());
        kzPatchesApply(s.runtime->memory().getRDRAM(), kzConfig());
        auto *job = new VsyncJob;
        job->guestVsync = guestVsync;
        job->field = field;
        job->wide = kzWideTakeFrameFlag();
        job->temporal = kzWideTakeTemporalObservation();
        job->temporal.guestVsync = guestVsync;
        job->temporal.resetReasons |= kzMoviesTakeTemporalEvents();
        snapshotPrivRegs(s, job->regs);
        ps2RunAfterQueuedGif(&runVsync, job);
    }

    void onLog(int level, const char *msg)
    {
        static const bool verbose = std::getenv("KZ_GS_DEBUG") && std::getenv("KZ_GS_DEBUG")[0] == '1';
        if (level <= 1 || verbose)
            std::cerr << "[kzgs] " << msg << std::endl;
    }
}

bool kzGsAttach(
    PS2Runtime &runtime,
    const kz::host::NativeWindow &window,
    int windowWidth,
    int windowHeight,
    const KzConfig &cfg,
    std::string *error)
{
    GsState &s = gs();
    s.runtime = &runtime;
    s.temporalDelivery = {};
    kzgsSetLogCallback(&onLog);
    if (const char *tl = std::getenv("KZ_TIMELINE"); tl && *tl) // the hook costs a clock read per GS idle wait: only when recording
        kzgsSetTraceHook(&onKzgsTrace);
    const char *gpuTiming = std::getenv("KZ_GPU_TIMING");
    const bool gpuTimingEnabled = gpuTiming && *gpuTiming && *gpuTiming != '0';
    const char *gpuStageTiming = std::getenv("KZ_GPU_STAGE_TIMING");
    kzgsSetGpuStageTimingEnabled(gpuTimingEnabled && (!gpuStageTiming || *gpuStageTiming != '0'));
    kzgsSetGpuTimingEnabled(gpuTimingEnabled);
    s.windowWidth = windowWidth;
    s.windowHeight = windowHeight;
    s.reportedResolution = {};
    kzWideConfigure(cfg.aspect, windowWidth, windowHeight);
    snapshotPrivRegs(s, s.privRegs);
    RenderScaleContract scale;
    KzgsConfigV1 kc = toKzgs(cfg, windowHeight, windowWidth, &scale);
    if (!kzgsOpenV1(window, kc, s.privRegs, error))
        return false;
    runtime.gs().setRasterBackend(std::make_unique<SkipDrawBackend>());
    PS2HostGs hooks;
    hooks.gifPacket = &onGifPacket;
    hooks.vsync = &onVsync;
    hooks.vsyncOrdered = true; // onVsync sends its GS half through ps2RunAfterQueuedGif
    // Killzone never reads GS memory back (traces: only host->local transfers), so kzgs alone consumes the GIF
    // stream. KZ_SW_GS=1 keeps the runtime's software GS processing in parallel (debug).
    hooks.exclusive = !(std::getenv("KZ_SW_GS") && std::getenv("KZ_SW_GS")[0] == '1');
    ps2SetHostGs(hooks);
    s.attached = true;
    s.activeConfig = kc;
    s.activeScale = scale;
    s.frames.store(0, std::memory_order_relaxed);
    s.presentedSeq.store(0, std::memory_order_relaxed);
    s.currentGuestVsync.store(0, std::memory_order_relaxed);
    static const char *kRendererNames[] = {"D3D11", "D3D12", "Vulkan", "Software"};
    const int rendererIndex = static_cast<int>(kc.renderer);
    std::cout << "[kz] hardware GS attached (" << (rendererIndex >= 0 && rendererIndex < 3 ? kRendererNames[rendererIndex] : "?")
              << ", upscale " << kc.upscale << "x)" << std::endl;
    std::cout << "[kz] resolution contract: render_scale=" << renderScaleModeName(scale.mode)
              << " (configured " << scale.configuredScale << ", effective " << scale.effectiveScale
              << "x, target height " << kReferenceRenderHeight * scale.effectiveScale << "), output="
              << windowWidth << 'x' << windowHeight << "; resize changes output only" << std::endl;
    KzgsUpscalerStatus upscaler;
    if (kzgsGetUpscalerStatus(upscaler))
        std::cout << "[kz] presentation upscaler: requested=" << kzgsUpscalerName(upscaler.requested)
                  << ", effective=" << kzgsUpscalerName(upscaler.effective)
                  << ", reason=" << kzgsUpscalerReasonName(upscaler.reason)
                  << ", sharpening=" << upscaler.requestedSharpening << " requested / "
                  << upscaler.effectiveSharpening << " effective" << std::endl;
    std::cout << "[kz] effective post-process: aa=" << effectiveAaName(kc)
              << ", cas=" << kc.casSharpness
              << ", scaling=" << scalingName(kc)
              << ", crop=" << kc.crop[0] << ',' << kc.crop[1] << ',' << kc.crop[2] << ',' << kc.crop[3]
              << (kc.smaa && kc.renderer != KzgsRenderer::D3D11 ? " (SMAA requested but unavailable)" : "")
              << std::endl;
    std::cout << "[kz] texture mipmapping: "
              << (kc.mipmapMode == KzgsMipmapMode::BaseOnly ? "base level only (experimental)" : "PS2 transitions")
              << std::endl;
    return true;
}

void kzGsDetach()
{
    GsState &s = gs();
    if (!s.attached.load())
        return;
    ps2FlushQueuedGif(); // vsync jobs still queued on the VIF1 worker use kzgs
    s.attached = false;
    ps2SetHostGs(PS2HostGs{});
    closeMeasurement(s);
    kzgsClose();
}

void kzGsResize(int width, int height)
{
    GsState &s = gs();
    std::lock_guard<std::mutex> lock(s.pendingMutex);
    s.resizePending = true;
    s.resizeW = width;
    s.resizeH = height;
    s.windowHeight = height;
    s.windowWidth = width;
    kzWideConfigure(kzConfig().aspect, width, height);
}

void kzGsApplyConfig(const KzConfig &cfg)
{
    GsState &s = gs();
    std::lock_guard<std::mutex> lock(s.pendingMutex);
    kzWideConfigure(cfg.aspect, s.windowWidth, s.windowHeight);
    const int outputWidth = s.resizePending && s.resizeW > 0 ? s.resizeW : s.windowWidth;
    const int outputHeight = s.resizePending && s.resizeH > 0 ? s.resizeH : s.windowHeight;
    s.pendingConfig = toKzgs(cfg, outputHeight, outputWidth, &s.pendingScale);
    s.configPending = true;
}

void kzGsSetScreenshotSchedule(const std::string &dir, int intervalSeconds)
{
    GsState &s = gs();
    s.shotDir = dir;
    s.shotInterval = std::max(1, intervalSeconds);
    s.captureMetadataOnly =
        std::getenv("KZ_CAPTURE_METADATA_ONLY") && std::getenv("KZ_CAPTURE_METADATA_ONLY")[0] == '1';
    s.guestShotInterval = 0;
    s.nextGuestShot = 0;
    s.guestShotGameplayOffset = 0;
    s.gameplayStartVsync.store(0, std::memory_order_relaxed);
    s.gameplayFrames.store(0, std::memory_order_relaxed);
    s.gameplayFramesActive.store(false, std::memory_order_relaxed);
    const auto parsePositiveGuestVsync = [](const char *name, const char *value, uint64_t &result)
    {
        errno = 0;
        char *end = nullptr;
        const long long parsed = std::strtoll(value, &end, 10);
        if (end == value || *end != '\0' || errno == ERANGE || parsed <= 0)
        {
            std::fprintf(stderr, "[kz-measure] %s must be a positive integer\n", name);
            return false;
        }
        result = static_cast<uint64_t>(parsed);
        return true;
    };
    if (const char *value = std::getenv("KZ_SHOT_GUEST_INTERVAL"); value && *value)
    {
        if (parsePositiveGuestVsync("KZ_SHOT_GUEST_INTERVAL", value, s.guestShotInterval))
        {
            s.nextGuestShot = s.guestShotInterval;
            if (const char *from = std::getenv("KZ_SHOT_GUEST_FROM"); from && *from)
            {
                uint64_t first = 0;
                if ((*from == 'g' || *from == 'G') &&
                    parsePositiveGuestVsync("KZ_SHOT_GUEST_FROM", from + 1, first))
                {
                    s.guestShotGameplayOffset = first;
                    s.nextGuestShot = 0;
                }
                else if (*from != 'g' && *from != 'G' &&
                         parsePositiveGuestVsync("KZ_SHOT_GUEST_FROM", from, first))
                    s.nextGuestShot = first;
            }
            if (s.guestShotGameplayOffset > 0)
                std::cout << "[kz-measure] gameplay-relative capture schedule: first +"
                          << s.guestShotGameplayOffset << ", interval " << s.guestShotInterval << std::endl;
            else
                std::cout << "[kz-measure] guest-vsync capture schedule: first " << s.nextGuestShot
                          << ", interval " << s.guestShotInterval << std::endl;
        }
    }
    s.start = std::chrono::steady_clock::now();
    s.nextShot = s.start + std::chrono::seconds(s.shotInterval);
    if (!dir.empty())
        std::filesystem::create_directories(dir);
    openMeasurement(s);
}

void kzGsSetGameplayCaptureOrigin(uint64_t guestVsync)
{
    GsState &s = gs();
    uint64_t expected = 0;
    if (s.gameplayStartVsync.compare_exchange_strong(
            expected, guestVsync, std::memory_order_release, std::memory_order_relaxed))
    {
        s.gameplayFrames.store(0, std::memory_order_relaxed);
        s.gameplayFramesActive.store(true, std::memory_order_release);
    }
}

uint64_t kzGsGameplayOffsetVsync()
{
    const GsState &s = gs();
    const uint64_t origin = s.gameplayStartVsync.load(std::memory_order_acquire);
    const uint64_t current = s.currentGuestVsync.load(std::memory_order_relaxed);
    return origin > 0 && current >= origin ? current - origin : 0;
}

uint64_t kzGsGameplayFrameCount()
{
    return gs().gameplayFrames.load(std::memory_order_relaxed);
}

uint64_t kzGsFrameCount()
{
    return gs().frames.load(std::memory_order_relaxed);
}

int kzGsSelfTest()
{
    int failures = 0;
    const auto check = [&](bool condition, const char *label)
    {
        if (!condition)
        {
            std::cerr << "[selftest] FAIL: " << label << std::endl;
            ++failures;
        }
    };
    struct MatrixCase
    {
        int width;
        int height;
        int scale;
    };
    constexpr MatrixCase qualityMatrix[] = {
        {1280, 720, 2},
        {1920, 1080, 3},
        {2560, 1440, 4},
        {3840, 2160, 5},
    };
    for (const MatrixCase &entry : qualityMatrix)
    {
        const RenderScaleContract contract =
            resolveRenderScale(0, KzRenderScalePolicy::Quality, entry.height, nullptr);
        std::cout << "[selftest] resolution " << entry.width << 'x' << entry.height
                  << ": quality auto -> " << contract.effectiveScale << "x target height "
                  << kReferenceRenderHeight * contract.effectiveScale << std::endl;
        check(contract.mode == RenderScaleMode::AutoOutputHeight &&
                  std::strcmp(renderScaleModeName(contract.mode), "auto_output_height") == 0 &&
                  contract.configuredScale == 0 && contract.effectiveScale == entry.scale,
              "quality auto render/output matrix and metadata");
    }
    constexpr MatrixCase balancedMatrix[] = {
        {1280, 720, 2},
        {1920, 1080, 2},
        {2560, 1440, 3},
        {3840, 2160, 4},
    };
    for (const MatrixCase &entry : balancedMatrix)
    {
        const RenderScaleContract contract =
            resolveRenderScale(0, KzRenderScalePolicy::Balanced, entry.height, nullptr);
        std::cout << "[selftest] resolution " << entry.width << 'x' << entry.height
                  << ": balanced auto -> " << contract.effectiveScale << "x target height "
                  << kReferenceRenderHeight * contract.effectiveScale << std::endl;
        check(contract.mode == RenderScaleMode::AutoBalanced &&
                  std::strcmp(renderScaleModeName(contract.mode), "auto_balanced") == 0 &&
                  contract.configuredScale == 0 && contract.effectiveScale == entry.scale,
              "balanced auto render/output matrix and metadata");
    }
    check(resolveRenderScale(3, KzRenderScalePolicy::Balanced, 2160, nullptr).effectiveScale == 3,
          "legacy fixed Upscale remains independent of output");
    check(resolveRenderScale(0, KzRenderScalePolicy::Quality, 0, nullptr).effectiveScale == 1 &&
              resolveRenderScale(0, KzRenderScalePolicy::Balanced, 0, nullptr).effectiveScale == 1,
          "invalid/minimized output uses native fallback");
    const RenderScaleContract override =
        resolveRenderScale(0, KzRenderScalePolicy::Balanced, 2160, "2");
    check(override.mode == RenderScaleMode::AutomationOverride && override.effectiveScale == 2,
          "automation can request a controlled sub-output input");
    KzConfig legacy;
    check(legacy.sharpScaling, "SharpScaling defaults to enabled for presentation");
    KzgsConfigV1 renderer;
    check(legacy.renderer == KzRenderer::D3D12 && renderer.renderer == KzgsRenderer::D3D12,
          "product and KzGS configurations default to D3D12");
    renderer.upscale = 3;
    renderer.casSharpness = 30;
    applyUpscalerConfig(legacy, renderer);
    check(renderer.upscaler == KzgsUpscaler::Off && renderer.upscalerSharpening == 0 &&
              renderer.fsr3InputMode == KzgsFsr3InputMode::Strict &&
              renderer.upscale == 3 && renderer.casSharpness == 30,
          "legacy presentation settings use strict FSR 3 inputs and leave integer upscale and CAS unchanged");
    legacy.upscaler = KzgsUpscaler::FSR1;
    legacy.upscalerSharpening = 25;
    legacy.fsr3InputMode = KzgsFsr3InputMode::Experimental;
    legacy.upscalerOverrides.provider = KzgsUpscaler::DLSS;
    legacy.upscalerOverrides.sharpening = 80;
    legacy.fsr3InputModeOverride = KzgsFsr3InputMode::Strict;
    applyUpscalerConfig(legacy, renderer);
    check(renderer.upscaler == KzgsUpscaler::DLSS && renderer.upscalerSharpening == 80 &&
              renderer.fsr3InputMode == KzgsFsr3InputMode::Strict &&
              renderer.upscale == 3 && renderer.casSharpness == 30,
          "presentation request and one-run overrides map into V1 without changing integer upscale or CAS");
    legacy.fsr3InputModeOverride.reset();
    applyUpscalerConfig(legacy, renderer);
    check(renderer.fsr3InputMode == KzgsFsr3InputMode::Experimental,
          "configured experimental FSR 3 input mode maps into V1 without an override");
    struct LegacyConfigV1 : KzgsConfig
    {
        KzgsUpscaler upscaler = KzgsUpscaler::Off;
        int upscalerSharpening = 0;
        bool temporalDiagnostics = false;
    };
    LegacyConfigV1 legacyV1;
    std::string abiError;
    check(!kzgsOpenEx({}, &legacyV1, sizeof(legacyV1), KZGS_CONFIG_VERSION_1, nullptr, &abiError) &&
              abiError.find("privRegs") != std::string::npos,
          "legacy V1 struct size remains accepted");
    abiError.clear();
    check(!kzgsOpenEx({}, &renderer, sizeof(renderer) - 1, KZGS_CONFIG_VERSION_1, nullptr, &abiError) &&
              abiError.find("too small") != std::string::npos,
          "partial current V1 struct size remains rejected");
    KzgsConfigV1 invalidPolicy;
    invalidPolicy.fsr3InputMode = static_cast<KzgsFsr3InputMode>(2);
    std::array<uint8_t, 0x2000> registers{};
    abiError.clear();
    check(!kzgsOpenEx({}, &invalidPolicy, sizeof(invalidPolicy), KZGS_CONFIG_VERSION_1,
                      registers.data(), &abiError) &&
              abiError.find("FSR 3 input mode") != std::string::npos,
          "invalid renderer FSR 3 input mode fails closed");
    TemporalDelivery delivery;
    KzgsTemporalGuestObservation observation;
    observation.resetReasons = KZGS_TEMPORAL_RESET_MOVIE;
    delivery.prepare(observation);
    delivery.complete(false, true);
    observation = {};
    observation.resetReasons = KZGS_TEMPORAL_RESET_MENU;
    delivery.prepare(observation);
    check((observation.resetReasons & (KZGS_TEMPORAL_RESET_MOVIE | KZGS_TEMPORAL_RESET_MENU |
              KZGS_TEMPORAL_RESET_SKIPPED)) ==
              (KZGS_TEMPORAL_RESET_MOVIE | KZGS_TEMPORAL_RESET_MENU | KZGS_TEMPORAL_RESET_SKIPPED),
          "dropped VSync retains all ordered temporal discontinuities");
    delivery.complete(true, true);
    observation = {};
    delivery.prepare(observation);
    check(observation.resetReasons == 0, "accepted VSync consumes pending temporal discontinuities");
    delivery.complete(false, false);
    observation = {};
    delivery.prepare(observation);
    check(observation.resetReasons == KZGS_TEMPORAL_RESET_DUPLICATE,
          "suppressed unchanged VSync marks a possible duplicate");
    return failures;
}

void kzGsRecordFireButtonValue(float value)
{
    GsState &s = gs();
    const bool pressed = value > 0.1f;
    std::lock_guard<std::mutex> lock(s.measurementMutex);
    if (!s.measurementFile || pressed == s.firePressed)
        return;
    s.firePressed = pressed;
    const uint64_t guestVsync = s.currentGuestVsync.load(std::memory_order_relaxed);
    const uint64_t presentSeq = s.presentedSeq.load(std::memory_order_relaxed);
    std::fprintf(
        s.measurementFile,
        "{\"schema_version\":1,\"record\":\"event\",\"event\":\"player_fire_input\","
        "\"edge\":\"%s\",\"button_id\":9,\"guest_vsync\":%llu,\"guest_time_s\":%.9f,"
        "\"present_seq\":%llu}\n",
        pressed ? "press" : "release", static_cast<unsigned long long>(guestVsync),
        kzTimingRate() > 0 ? static_cast<double>(guestVsync) / kzTimingRate() : 0.0,
        static_cast<unsigned long long>(presentSeq));
    std::fflush(s.measurementFile);
}
