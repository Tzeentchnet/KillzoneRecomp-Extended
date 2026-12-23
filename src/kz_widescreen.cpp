#include "kz_widescreen.h"
#include "kz_addrs.h"

#include "kz_aim.h"
#include "kzgs.h"
#include "ps2_runtime.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <vector>

// Game functions (SCUS-97402; PAL addresses in kz_addrs.cpp), found with Ghidra (docs/findings.md "Ultrawide"):
//   0x1C1960 renders the 3D world for one view slot (a0 game, a1 render slot, a2 camera object, a3 render camera). The camera
//            (class at 0x3C8B78 ...) has near +0x68, far +0x6C, vertical field of view in degrees +0x70, aspect +0x74. The
//            player update 0x21E0A0 sets aspect = 4/3 * (16:9 flag ? 4/3 : 1) = 16/9 and fov = 75 * wide / aspect = 56.25.
//            The matrices and culling planes are built from the camera by 0x3C8E70, so widening +0x74 around the call
//            gives a wider view with the same vertical field of view.
//   0x220018 first-person weapon: its own frustum 0x16E2D8(f12 fov, f13 aspect, f14 near, a3 far, a0 out) with
//            aspect = camera+0x74 and fov = 60 * wide / aspect. The aspect passed to 0x16E2D8 is widened there.
//   0x16E420 orthographic matrix (f12 left, f13 right, f14 bottom, f15 top, f16 near, f17 far, a0 out), called by 0x151288
//            whenever the render context switches to 2D mode (screen pixels -> clip space). Widening [left, right] around
//            the centre compresses everything 2D into the middle of the frame.
//   0x167718 text (f12 x, f13 y, a0 -> float x/y scale, a1 string, a2 font, a3 colour): glyph positions are computed on the CPU in pixels.
//   0x15CF60 screen rectangle fill (f12 x, f13 y, f14 width, f15 height): full-width rectangles are extended over the widened area.
//   0x150090 the frame kick (D1 CHCR store).
//
// Field of view (FieldOfView / WeaponFieldOfView): the same hooks change the vertical field of view for rendering only.
//   World: camera +0x70 (vertical degrees) is changed next to the aspect in 0x1C1960 and held like it (sky, skyline and
//   the culling planes follow; the game logic keeps the original value). Only the local player's camera (player+0x3C)
//   is changed, so cutscene cameras keep their framing. Weapon: f12 of the weapon's 0x16E2D8 call. Both are scaled in
//   tangent space, tan(fov'/2) = tan(fov/2) * s, so the zoom levels (which lower the camera's fov) keep their
//   magnification relative to the new unzoomed view and the transitions stay smooth.
//   Model detail: 0x1C1960 also passes camera +0x70 to 0x1C2168 (f12 fov), which sets the scale the LOD selectors divide
//   distances by to k * tan(75/2) / tan(fov/2). With a wider view every model switched to its low-detail version closer
//   to the player, so that call gets the game's own value back. KZ_FOV_LOD=0: leave it widened (A/B runs).
namespace
{
    constexpr uint32_t kRamMask = 0x01FFFFFFu;
    // Guest addresses: kzAddrs() world, viewmodel, frustum, ortho, kick, frameLimiter, bufferIndex, text, rect, viewBuild (builds the
    // render camera's planes/matrices from the view struct that the world render filled; trace only).
    constexpr float kFrameWidth = 512.0f; // viewport of the render context (0x559118 -> scratchpad 0x70003A00, +0x10..+0x1C)
    constexpr float kNativeAspect = 16.0f / 9.0f;

    std::atomic<float> g_target{0.0f};
    bool g_log = false;
    bool g_worldWide = false; // EE thread: a widened world view was drawn in the frame being built
    // The game builds frame N into command buffer idx (*(0x55A6B4)), the vblank handler kicks that buffer later (flipping idx) while the game
    // already builds frame N+1, and it also kicks every vblank when nothing new was built. The frame type is therefore recorded per buffer
    // when the frame's build ends (the frame limiter 0x1BFF10 runs once per main-loop pass) and read when that buffer is kicked.
    bool g_bufWide[2] = {false, false};
    bool g_bufValid[2] = {false, false};
    bool g_temporalDiagnostics = false;
    KzgsTemporalGuestObservation g_temporalBuilding{}, g_temporalBuffers[2]{}, g_temporalLatched{};
    bool g_temporalBufferValid[2] = {false, false};
    uint64_t g_temporalNextBuild = 0, g_temporalCameraId = 0;
    uint32_t g_temporalCameraAddress = 0, g_temporalViewBuildOutput = 0;
    uint64_t g_jitterGeneration = 0, g_jitterBuildingGeneration = 0;
    uint32_t g_jitterNextPhase = 0;
    bool g_jitterNeedsZero = true;
    std::mutex g_temporalLatchMutex;
    bool g_built = false; // something was drawn since the last limiter call
    std::atomic<bool> g_latched{false};
    bool g_inViewmodel = false;
    // Wrappers that change something around a call of the original and undo it afterwards are only correct when the original ran to its end.
    // The guest yields at call checkpoints (vblank handler, thread switches: 100+ per second), the original then returns at once with
    // ctx->pc somewhere inside the function (or at a callee it was about to call) and continues later through the function table, not through
    // the wrapper. Undoing the change right then lets the rest of the call run unmodified: 0x1C1960 yielded before it had built the view
    // from the camera in a few percent of the frames, which were then built with the 16:9 camera and presented stretched (GitHub issue
    // #10, a flicker between the widened and the stretched 16:9 world). A change is therefore only undone at once when the call completed
    // (ctx->pc == $ra) and otherwise stays pending until the next hook that runs after the call has finished (flushPending).
    uint32_t g_pendCam = 0; // camera object whose aspect (+0x74) is still widened
    float g_pendCamAspect = 0.0f;
    uint32_t g_pendScale = 0; // text scale pointer whose x scale is still divided
    float g_pendScaleValue = 0.0f;
    uint32_t g_yields = 0;
    bool g_defer = true; // KZ_WIDE_DEFER=0: undo at once even after a yield (the behaviour before the issue #10 fix, for A/B runs)
    float g_k = 1.0f; // aspect factor of the widened view, valid while g_worldWide
    // Issue #13: the sky dome and the distant skyline cards are drawn after 0x1C1960 returned (0x1C1B48 and others read the camera's aspect
    // themselves), so with the camera put back at once they were built from the 16:9 aspect and shown stretched; only in frames where the guest
    // had yielded inside 0x1C1960 (camera still widened, see above) were they right: that was the flicker. The camera therefore stays widened until the
    // first hook after the world pass (first-person weapon, 2D setup, frame limiter, next view setup). KZ_WIDE_HOLD=0: undo at once (old behaviour, A/B).
    bool g_hold = true;
    // Field of view: tangent scale factors (1 = the game's own), set from the settings.
    std::atomic<float> g_fovScale{1.0f};
    std::atomic<float> g_weaponFovScale{1.0f};
    bool g_fovLod = true;
    bool g_fovLodLogged = false;
    float g_changedFov = 0.0f; // camera fov written by world(), 0 while no camera is changed
    float g_originalFov = 0.0f;
    uint32_t g_pendCamFovOn = 0; // the pending camera also has its fov (+0x70) changed
    float g_pendCamFov = 0.0f;
    uint32_t g_pendViewWindow = 0;
    float g_pendViewWindowValues[4]{};
    bool g_vmWide = false;   // the weapon pass belongs to a widened frame (its aspect is widened)
    bool g_vmLogged = false;
    constexpr float kPi = 3.14159265358979f;
    // Native fields of view, horizontal at 16:9 from the game's vertical ones (findings: 75 and 60 at 4:3 = 56.25 and 45 vertical).
    float hFrom(float vDeg) { return 2.0f * std::atan(std::tan(vDeg * kPi / 360.0f) * (16.0f / 9.0f)) * 180.0f / kPi; }
    float tanScale(float userH, float nativeH)
    {
        return userH > 1.0f ? std::tan(userH * kPi / 360.0f) / std::tan(nativeH * kPi / 360.0f) : 1.0f;
    }
    // fov' with tan(fov'/2) = tan(fov/2) * s; radians when fov < pi (the unit of a value is not documented for every caller).
    float scaleFov(float fov, float s)
    {
        const bool deg = fov > 3.2f;
        const float half = deg ? fov * kPi / 360.0f : fov * 0.5f;
        float r = 2.0f * std::atan(std::tan(half) * s);
        r = std::min(r, 170.0f * kPi / 180.0f);
        return deg ? r * 180.0f / kPi : r;
    }

    PS2Runtime::RecompiledFunction g_origViewBuild = nullptr, g_origWorld = nullptr, g_origViewmodel = nullptr, g_origFrustum = nullptr, g_origOrtho = nullptr, g_origKick = nullptr, g_origText = nullptr, g_origLimiter = nullptr, g_origRect = nullptr, g_origLodScale = nullptr;

    uint32_t rd32(const uint8_t *rdram, uint32_t a)
    {
        uint32_t v;
        std::memcpy(&v, rdram + (a & kRamMask), 4);
        return v;
    }
    float rdF(const uint8_t *rdram, uint32_t a)
    {
        float v;
        std::memcpy(&v, rdram + (a & kRamMask), 4);
        return v;
    }
    void wrF(uint8_t *rdram, uint32_t a, float v) { std::memcpy(rdram + (a & kRamMask), &v, 4); }
    bool ramPtr(uint32_t a) { return a >= 0x00100000u && a < 0x02000000u; }

    float halton(uint32_t index, uint32_t base)
    {
        float result = 0.0f;
        float fraction = 1.0f / static_cast<float>(base);
        while (index)
        {
            result += fraction * static_cast<float>(index % base);
            index /= base;
            fraction /= static_cast<float>(base);
        }
        return result;
    }

    uint32_t jitterPhaseCount(uint32_t sourceWidth, uint32_t displayWidth)
    {
        if (!sourceWidth || !displayWidth)
            return 0;
        const float ratio = static_cast<float>(displayWidth) / static_cast<float>(sourceWidth);
        return std::max(1u, static_cast<uint32_t>(8.0f * ratio * ratio));
    }

    void restorePendingViewWindow(uint8_t *rdram)
    {
        if (!g_pendViewWindow)
            return;
        for (uint32_t i = 0; i < 4; ++i)
            wrF(rdram, g_pendViewWindow + 0x30u + i * sizeof(float), g_pendViewWindowValues[i]);
        g_pendViewWindow = 0;
    }

    bool prepareJitter()
    {
        if (g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_JITTER_APPLIED)
            return true;
        KzgsFsr3JitterState state;
        if (!kzgsGetFsr3JitterState(state) || !state.enabled)
        {
            g_jitterGeneration = 0;
            g_jitterBuildingGeneration = 0;
            g_jitterNextPhase = 0;
            g_jitterNeedsZero = true;
            return false;
        }
        const uint32_t phaseCount = jitterPhaseCount(state.sourceWidth, state.displayWidth);
        if (!phaseCount)
            return false;
        if (state.generation != g_jitterGeneration)
        {
            g_jitterGeneration = state.generation;
            g_jitterNextPhase = 0;
            g_jitterNeedsZero = true;
        }
        g_temporalBuilding.jitterX =
            g_jitterNeedsZero ? 0.0f : halton((g_jitterNextPhase % phaseCount) + 1, 2) - 0.5f;
        g_temporalBuilding.jitterY =
            g_jitterNeedsZero ? 0.0f : halton((g_jitterNextPhase % phaseCount) + 1, 3) - 0.5f;
        g_temporalBuilding.jitterPhase = g_jitterNextPhase;
        g_temporalBuilding.jitterPhaseCount = phaseCount;
        g_temporalBuilding.jitterSourceWidth = state.sourceWidth;
        g_temporalBuilding.jitterSourceHeight = state.sourceHeight;
        g_temporalBuilding.jitterDisplayWidth = state.displayWidth;
        g_temporalBuilding.jitterDisplayHeight = state.displayHeight;
        g_temporalBuilding.flags |= KZGS_TEMPORAL_GUEST_JITTER_APPLIED;
        if (g_jitterNeedsZero)
            g_temporalBuilding.resetReasons |= KZGS_TEMPORAL_RESET_SIZE;
        g_jitterBuildingGeneration = state.generation;
        return true;
    }

    void rejectCameraCandidate()
    {
        g_temporalBuilding.flags |= KZGS_TEMPORAL_GUEST_AMBIGUOUS_CAMERA |
            KZGS_TEMPORAL_GUEST_AMBIGUOUS_CAMERA_MATRICES;
        g_temporalBuilding.flags &= ~(KZGS_TEMPORAL_GUEST_CAMERA_CANDIDATE |
            KZGS_TEMPORAL_GUEST_CAMERA_MATRICES_CANDIDATE);
        std::memset(g_temporalBuilding.renderCameraMatrix310, 0,
            sizeof(g_temporalBuilding.renderCameraMatrix310));
        std::memset(g_temporalBuilding.renderCameraMatrix400, 0,
            sizeof(g_temporalBuilding.renderCameraMatrix400));
    }

    void rejectCameraMatrices()
    {
        g_temporalBuilding.flags |= KZGS_TEMPORAL_GUEST_AMBIGUOUS_CAMERA_MATRICES;
        g_temporalBuilding.flags &= ~KZGS_TEMPORAL_GUEST_CAMERA_MATRICES_CANDIDATE;
        std::memset(g_temporalBuilding.renderCameraMatrix310, 0,
            sizeof(g_temporalBuilding.renderCameraMatrix310));
        std::memset(g_temporalBuilding.renderCameraMatrix400, 0,
            sizeof(g_temporalBuilding.renderCameraMatrix400));
    }

    bool validMatrix(const float (&matrix)[16])
    {
        double values[4][4]{};
        double scale = 1.0;
        for (size_t row = 0; row < 4; ++row)
            for (size_t column = 0; column < 4; ++column)
            {
                const float value = matrix[row * 4 + column];
                if (!std::isfinite(value))
                    return false;
                values[row][column] = value;
                scale = std::max(scale, std::fabs(static_cast<double>(value)));
            }
        for (size_t column = 0; column < 4; ++column)
        {
            size_t pivot = column;
            for (size_t row = column + 1; row < 4; ++row)
                if (std::fabs(values[row][column]) > std::fabs(values[pivot][column]))
                    pivot = row;
            if (std::fabs(values[pivot][column]) <= scale * 1.0e-10)
                return false;
            if (pivot != column)
                for (size_t i = 0; i < 4; ++i)
                    std::swap(values[pivot][i], values[column][i]);
            for (size_t row = column + 1; row < 4; ++row)
            {
                const double factor = values[row][column] / values[column][column];
                for (size_t i = column + 1; i < 4; ++i)
                    values[row][i] -= factor * values[column][i];
            }
        }
        return true;
    }

    bool sameMatrix(const float (&left)[16], const float (&right)[16])
    {
        for (size_t i = 0; i < 16; ++i)
        {
            const float tolerance = 1.0e-5f * std::max({1.0f, std::fabs(left[i]), std::fabs(right[i])});
            if (std::fabs(left[i] - right[i]) > tolerance)
                return false;
        }
        return true;
    }

    void observeCameraMatrices(const uint8_t *rdram, uint32_t renderCamera)
    {
        if (!g_temporalDiagnostics)
            return;
        if (!(g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_CAMERA_CANDIDATE) ||
            (g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_AMBIGUOUS_CAMERA) ||
            !ramPtr(renderCamera) || renderCamera > 0x02000000u - 0x440u)
        {
            rejectCameraMatrices();
            return;
        }
        float matrix310[16], matrix400[16];
        for (size_t i = 0; i < 16; ++i)
        {
            matrix310[i] = rdF(rdram, renderCamera + 0x310u + static_cast<uint32_t>(i * sizeof(float)));
            matrix400[i] = rdF(rdram, renderCamera + 0x400u + static_cast<uint32_t>(i * sizeof(float)));
        }
        if (!validMatrix(matrix310) || !validMatrix(matrix400) ||
            ((g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_CAMERA_MATRICES_CANDIDATE) &&
             (!sameMatrix(matrix310, g_temporalBuilding.renderCameraMatrix310) ||
              !sameMatrix(matrix400, g_temporalBuilding.renderCameraMatrix400))))
        {
            rejectCameraMatrices();
            return;
        }
        if (!(g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_AMBIGUOUS_CAMERA_MATRICES))
        {
            std::memcpy(g_temporalBuilding.renderCameraMatrix310, matrix310, sizeof(matrix310));
            std::memcpy(g_temporalBuilding.renderCameraMatrix400, matrix400, sizeof(matrix400));
            g_temporalBuilding.flags |= KZGS_TEMPORAL_GUEST_CAMERA_MATRICES_CANDIDATE;
        }
    }

    void capturePendingCameraMatrices(const uint8_t *rdram)
    {
        if (!g_temporalViewBuildOutput)
            return;
        const uint32_t renderCamera = g_temporalViewBuildOutput;
        g_temporalViewBuildOutput = 0;
        observeCameraMatrices(rdram, renderCamera);
    }

    void observeFrameTime(const uint8_t *rdram, uint32_t timer)
    {
        if (!g_temporalDiagnostics || !ramPtr(timer) || timer > 0x02000000u - 0x68u)
            return;
        const float secondsPerTick = rdF(rdram, timer + 0x50u);
        const float timeScale = rdF(rdram, timer + 0x54u);
        const uint32_t elapsedTicks = rd32(rdram, timer + 0x64u);
        const double milliseconds = static_cast<double>(elapsedTicks) * secondsPerTick * timeScale * 1000.0;
        if (!std::isfinite(secondsPerTick) || !std::isfinite(timeScale) ||
            !std::isfinite(milliseconds) || secondsPerTick <= 0.0f || secondsPerTick > 1.0f ||
            timeScale <= 0.0f || timeScale > 100.0f || !elapsedTicks ||
            milliseconds <= 0.0 || milliseconds > 1000.0)
            return;
        g_temporalBuilding.gameFrameTimeMs = static_cast<float>(milliseconds);
        g_temporalBuilding.flags |= KZGS_TEMPORAL_GUEST_FRAME_TIME_CANDIDATE;
    }

    void observeCamera(const uint8_t *rdram, uint32_t cam)
    {
        if (!g_temporalDiagnostics)
            return;
        g_temporalBuilding.flags |= KZGS_TEMPORAL_GUEST_WORLD;
        if (!ramPtr(cam) || cam > 0x02000000u - 0x78u)
        {
            rejectCameraCandidate();
            return;
        }
        if (cam != g_temporalCameraAddress)
        {
            g_temporalCameraAddress = cam;
            ++g_temporalCameraId;
        }
        if (g_temporalBuilding.cameraId && g_temporalBuilding.cameraId != g_temporalCameraId)
        {
            rejectCameraCandidate();
            return;
        }
        g_temporalBuilding.cameraId = g_temporalCameraId;
        const float nearPlane = rdF(rdram, cam + 0x68);
        const float farPlane = rdF(rdram, cam + 0x6C);
        const float fov = rdF(rdram, cam + 0x70);
        const float aspect = rdF(rdram, cam + 0x74);
        const bool valid = std::isfinite(nearPlane) && std::isfinite(farPlane) && std::isfinite(fov) &&
            std::isfinite(aspect) && nearPlane > 0.0f && farPlane > nearPlane &&
            fov > 0.0f && fov < 170.0f && aspect > 0.0f;
        const bool changed = (g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_CAMERA_CANDIDATE) &&
            (nearPlane != g_temporalBuilding.nearPlane || farPlane != g_temporalBuilding.farPlane ||
             fov != g_temporalBuilding.verticalFovDegrees || aspect != g_temporalBuilding.aspect);
        if (!valid || changed)
        {
            rejectCameraCandidate();
        }
        else if (!(g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_AMBIGUOUS_CAMERA))
        {
            g_temporalBuilding.nearPlane = nearPlane;
            g_temporalBuilding.farPlane = farPlane;
            g_temporalBuilding.verticalFovDegrees = fov;
            g_temporalBuilding.aspect = aspect;
            g_temporalBuilding.flags |= KZGS_TEMPORAL_GUEST_CAMERA_CANDIDATE;
        }
    }

    void captureTemporalBuild(uint32_t idx)
    {
        g_temporalBuilding.buildId = ++g_temporalNextBuild;
        g_temporalBuffers[idx] = g_temporalBuilding;
        g_temporalBufferValid[idx] = true;
        if ((g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_JITTER_APPLIED) &&
            g_jitterBuildingGeneration == g_jitterGeneration)
        {
            if (g_jitterNeedsZero)
                g_jitterNeedsZero = false;
            else if (g_temporalBuilding.jitterPhaseCount)
                g_jitterNextPhase =
                    (g_jitterNextPhase + 1) % g_temporalBuilding.jitterPhaseCount;
        }
        g_jitterBuildingGeneration = 0;
        g_temporalBuilding = {};
    }

    void latchTemporalBuild(uint32_t idx)
    {
        if (!g_temporalBufferValid[idx])
            return;
        std::lock_guard lock(g_temporalLatchMutex);
        g_temporalLatched = g_temporalBuffers[idx];
        g_temporalBufferValid[idx] = false;
    }

    void flushPending(uint8_t *rdram)
    {
        capturePendingCameraMatrices(rdram);
        restorePendingViewWindow(rdram);
        if (g_pendCam)
        {
            wrF(rdram, g_pendCam + 0x74, g_pendCamAspect);
            if (g_pendCamFovOn)
                wrF(rdram, g_pendCam + 0x70, g_pendCamFov);
            g_pendCam = 0;
            g_pendCamFovOn = 0;
            g_changedFov = 0.0f;
        }
        if (g_pendScale)
        {
            wrF(rdram, g_pendScale, g_pendScaleValue);
            g_pendScale = 0;
        }
        g_inViewmodel = false;
        g_vmWide = false;
    }

    float factor()
    {
        const float t = g_target.load(std::memory_order_relaxed);
        return t > kNativeAspect * 1.01f ? t / kNativeAspect : 1.0f;
    }

    void logEv(const char *what, uint32_t a = 0, float f = 0.0f)
    {
        if (g_log)
            std::printf("[kz-wide] %s %08x %.4f\n", what, a, f);
    }

    void world(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const bool entry = ctx->pc == kzAddrs().world;
        const uint32_t cam = getRegU32(ctx, 6);
        float saved = 0.0f, savedFov = 0.0f;
        bool widened = false, fovChanged = false;
        if (entry)
        {
            flushPending(rdram);
            logEv("world", rd32(rdram, kzAddrs().bufferIndex), 0.0f);
            if (g_log && ramPtr(cam))
                std::printf("[kz-wide] worldcall cam=%08x aspect=%.4f fov=%.2f ra=%08x a3=%08x\n", cam, rdF(rdram, cam + 0x74), rdF(rdram, cam + 0x70), getRegU32(ctx, 31), getRegU32(ctx, 7));
            const float k = factor();
            if (k > 1.0f && ramPtr(cam))
            {
                saved = rdF(rdram, cam + 0x74);
                if (std::fabs(saved - kNativeAspect) < 0.02f)
                {
                    wrF(rdram, cam + 0x74, saved * k);
                    widened = true;
                    g_worldWide = true;
                    g_k = k;
                }
            }
            const float s = g_fovScale.load(std::memory_order_relaxed);
            const uint32_t player = kzAimPlayer();
            if (s != 1.0f && ramPtr(cam) && ramPtr(player) && rd32(rdram, player + 0x3C) == cam)
            {
                savedFov = rdF(rdram, cam + 0x70);
                if (savedFov > 1.0f && savedFov < 170.0f)
                {
                    if (!widened)
                        saved = rdF(rdram, cam + 0x74);
                    g_originalFov = savedFov;
                    g_changedFov = scaleFov(savedFov, s);
                    wrF(rdram, cam + 0x70, g_changedFov);
                    fovChanged = true;
                }
            }
            observeCamera(rdram, cam);
        }
        const uint32_t ra = getRegU32(ctx, 31);
        g_origWorld(rdram, ctx, rt);
        if (widened || fovChanged)
        {
            if ((ctx->pc == ra && !g_hold) || !g_defer)
            {
                wrF(rdram, cam + 0x74, saved);
                if (fovChanged)
                {
                    wrF(rdram, cam + 0x70, savedFov);
                    g_changedFov = 0.0f;
                }
            }
            else // the guest yielded inside, or the sky passes after it still need it: the camera stays changed until the next flush
            {
                g_pendCam = cam;
                g_pendCamAspect = saved; // unchanged value when only the fov was changed
                g_pendCamFovOn = fovChanged ? 1u : 0u;
                g_pendCamFov = savedFov;
                ++g_yields;
                logEv("world-yield", ctx->pc, 1.0f);
            }
        }
    }

    // The fov the LOD scale is computed from: the game's own while world() has the camera changed, any other value as is.
    float lodFov(float requested, float changed, float original)
    {
        return changed > 0.0f && requested == changed ? original : requested;
    }

    void lodScale(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().lodScale)
        {
            const float before = ctx->f[12];
            ctx->f[12] = lodFov(before, g_changedFov, g_originalFov);
            if (ctx->f[12] != before && !g_fovLodLogged)
            {
                g_fovLodLogged = true;
                std::printf("[kz] model detail: computed for the original field of view (%.2f, not %.2f)\n", ctx->f[12], before);
            }
        }
        g_origLodScale(rdram, ctx, rt);
    }

    void viewBuild(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const bool worldCamera = ctx->pc == kzAddrs().viewBuild &&
            getRegU32(ctx, 31) == kzAddrs().viewBuildFromWorld;
        const uint32_t returnAddress = getRegU32(ctx, 31);
        const uint32_t s = getRegU32(ctx, 5);
        float savedWindow[4]{};
        bool jittered = false;
        if (worldCamera && g_temporalDiagnostics)
        {
            capturePendingCameraMatrices(rdram);
            restorePendingViewWindow(rdram);
            g_temporalViewBuildOutput = getRegU32(ctx, 4);
            if (ramPtr(s) && s <= 0x02000000u - 0x40u)
            {
                for (uint32_t i = 0; i < 4; ++i)
                    savedWindow[i] = rdF(rdram, s + 0x30u + i * sizeof(float));
                const float width = savedWindow[1] - savedWindow[0];
                const float height = savedWindow[2] - savedWindow[3];
                if (std::isfinite(width) && std::isfinite(height) &&
                    width > 0.0f && height > 0.0f && prepareJitter())
                {
                    const float shiftX = -g_temporalBuilding.jitterX * width /
                        static_cast<float>(g_temporalBuilding.jitterSourceWidth);
                    const float shiftY = g_temporalBuilding.jitterY * height /
                        static_cast<float>(g_temporalBuilding.jitterSourceHeight);
                    wrF(rdram, s + 0x30u, savedWindow[0] + shiftX);
                    wrF(rdram, s + 0x34u, savedWindow[1] + shiftX);
                    wrF(rdram, s + 0x38u, savedWindow[2] + shiftY);
                    wrF(rdram, s + 0x3Cu, savedWindow[3] + shiftY);
                    jittered = true;
                }
            }
        }
        if (g_log && worldCamera && ramPtr(s))
        {
            // struct +0x30..0x3C = left, right, top, bottom of the view window at the near plane: (right - left) / (top - bottom) is the aspect
            const float w = rdF(rdram, s + 0x34) - rdF(rdram, s + 0x30), h = rdF(rdram, s + 0x38) - rdF(rdram, s + 0x3C);
            std::printf("[kz-wide] viewbuild wide=%d aspect=%.4f\n", g_worldWide ? 1 : 0, h != 0.0f ? w / h : 0.0f);
        }
        g_origViewBuild(rdram, ctx, rt);
        if (jittered)
        {
            if (ctx->pc == returnAddress || !g_defer)
            {
                for (uint32_t i = 0; i < 4; ++i)
                    wrF(rdram, s + 0x30u + i * sizeof(float), savedWindow[i]);
            }
            else
            {
                g_pendViewWindow = s;
                std::copy(std::begin(savedWindow), std::end(savedWindow),
                    std::begin(g_pendViewWindowValues));
            }
        }
        if (worldCamera && ctx->pc == returnAddress)
            capturePendingCameraMatrices(rdram);
    }

    void viewmodel(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const bool entry = ctx->pc == kzAddrs().viewmodel;
        if (entry)
        {
            if (g_temporalDiagnostics)
                g_temporalBuilding.flags |= KZGS_TEMPORAL_GUEST_VIEWMODEL;
            flushPending(rdram);
            logEv("viewmodel");
            g_vmWide = g_worldWide;
            g_inViewmodel = g_worldWide || g_weaponFovScale.load(std::memory_order_relaxed) != 1.0f;
        }
        const uint32_t ra = getRegU32(ctx, 31);
        g_origViewmodel(rdram, ctx, rt);
        if (entry && (ctx->pc == ra || !g_defer)) // when it yielded inside, the flag stays set until the next flush
        {
            g_inViewmodel = false;
            g_vmWide = false;
        }
    }

    void frustum(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().frustum)
        {
            logEv("frustum", 0, ctx->f[13]);
            if (g_inViewmodel)
            {
                if (g_vmWide)
                    ctx->f[13] *= g_k;
                const float s = g_weaponFovScale.load(std::memory_order_relaxed);
                if (s != 1.0f && ctx->f[12] > 0.0f && ctx->f[12] < 170.0f)
                {
                    const float before = ctx->f[12];
                    ctx->f[12] = scaleFov(before, s);
                    if (!g_vmLogged)
                    {
                        std::printf("[kz] weapon field of view: %.3f -> %.3f\n", before, ctx->f[12]);
                        g_vmLogged = true;
                    }
                }
            }
        }
        g_origFrustum(rdram, ctx, rt);
    }

    void ortho(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().ortho)
        {
            if (g_temporalDiagnostics)
                g_temporalBuilding.flags |= KZGS_TEMPORAL_GUEST_2D;
            flushPending(rdram);
            g_built = true;
            // The render context lives in scratchpad (0x70003A00), so the viewport width is not read: the frame is 512 wide.
            const float vw = kFrameWidth;
            if (g_log)
                std::printf("[kz-wide] ortho f12=%.2f f13=%.2f wide=%d\n", ctx->f[12], ctx->f[13], g_worldWide ? 1 : 0);
            if (g_worldWide && vw > 0.0f && std::fabs(ctx->f[12]) < 0.5f && std::fabs(ctx->f[13] - vw) < 0.5f)
            {
                const float pad = vw * (g_k - 1.0f) * 0.5f;
                ctx->f[12] = -pad;
                ctx->f[13] = vw + pad;
            }
        }
        g_origOrtho(rdram, ctx, rt);
    }

    // Text is built on the CPU in screen pixels (not through the ortho matrix): start x and the glyph x scale are compressed here.
    void text(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const uint32_t scalePtr = getRegU32(ctx, 4);
        const uint32_t ra = getRegU32(ctx, 31);
        const bool entry = ctx->pc == kzAddrs().text;
        if (entry && g_pendScale)
            flushPending(rdram); // a previous string yielded in the middle: its scale is put back first
        const bool apply = entry && g_worldWide && ramPtr(scalePtr);
        float savedScale = 0.0f;
        if (apply)
        {
            const float c = kFrameWidth * 0.5f;
            savedScale = rdF(rdram, scalePtr);
            ctx->f[12] = c + (ctx->f[12] - c) / g_k;
            wrF(rdram, scalePtr, savedScale / g_k);
        }
        g_origText(rdram, ctx, rt);
        if (apply)
        {
            if (ctx->pc == ra || !g_defer)
                wrF(rdram, scalePtr, savedScale);
            else // yielded inside the string: the rest of it still needs the compressed scale
            {
                g_pendScale = scalePtr;
                g_pendScaleValue = savedScale;
            }
        }
    }

    void limiter(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const KzAddrs &a = kzAddrs();
        if (ctx->pc == a.frameLimiter)
            flushPending(rdram);
        if (ctx->pc == a.frameLimiter)
            logEv("limiter", (rd32(rdram, a.bufferIndex) & 1u) | (g_built ? 0x10u : 0u) | (g_worldWide ? 0x100u : 0u));
        if (ctx->pc == a.frameLimiter && g_temporalDiagnostics && (g_built || g_temporalBuilding.flags))
        {
            observeFrameTime(rdram, getRegU32(ctx, 4));
            const uint32_t idx = rd32(rdram, a.bufferIndex) & 1u;
            captureTemporalBuild(idx);
        }
        if (ctx->pc == a.frameLimiter && g_built)
        {
            g_built = false;
            const uint32_t idx = rd32(rdram, a.bufferIndex) & 1u;
            g_bufWide[idx] = g_worldWide;
            g_bufValid[idx] = true;
            g_worldWide = false;
        }
        g_origLimiter(rdram, ctx, rt);
    }

    // Screen rectangle fill (f12 x, f13 y, f14 width, f15 height, f16/f17 uv, a0 colour): a rectangle that covers the whole frame width
    // (fades, dimming, letterbox bars) is extended over the widened 2D area so it still covers the whole screen.
    void rect(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().rect && g_worldWide && std::fabs(ctx->f[12]) < 0.5f && std::fabs(ctx->f[14] - kFrameWidth) < 0.5f)
        {
            logEv("fullrect", getRegU32(ctx, 4), ctx->f[15]);
            const float pad = kFrameWidth * (g_k - 1.0f) * 0.5f;
            ctx->f[12] = -pad;
            ctx->f[14] = kFrameWidth + 2.0f * pad;
        }
        g_origRect(rdram, ctx, rt);
    }

    void kick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().kick)
        {
            const uint32_t idx = rd32(rdram, kzAddrs().bufferIndex) & 1u;
            if (g_bufValid[idx])
            {
                g_latched.store(g_bufWide[idx], std::memory_order_relaxed);
                g_bufValid[idx] = false;
            }
            if (g_temporalDiagnostics && g_temporalBufferValid[idx])
                latchTemporalBuild(idx);
            logEv("kick", idx, g_latched.load(std::memory_order_relaxed) ? 1.0f : 0.0f);
        }
        g_origKick(rdram, ctx, rt);
    }

    // KZ_WIDE_LOG: trace-only wrappers
    struct Trace
    {
        uint32_t addr = 0;
        const char *name = "";
        PS2Runtime::RecompiledFunction orig = nullptr;
    };
    template <int N>
    struct TraceWrap
    {
        static inline Trace t;
        static void fn(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
        {
            if (ctx->pc == t.addr)
                logEv(t.name, rd32(rdram, kzAddrs().bufferIndex), 0.0f);
            t.orig(rdram, ctx, rt);
        }
    };
    template <int N>
    void traceInstall(PS2Runtime &rt, uint32_t addr, const char *name)
    {
        TraceWrap<N>::t.addr = addr;
        TraceWrap<N>::t.name = name;
        TraceWrap<N>::t.orig = rt.hasFunction(addr) ? rt.lookupFunction(addr) : nullptr;
        if (TraceWrap<N>::t.orig)
            rt.replaceFunction(addr, &TraceWrap<N>::fn);
    }

    bool hook(PS2Runtime &rt, uint32_t addr, PS2Runtime::RecompiledFunction fn, PS2Runtime::RecompiledFunction &orig)
    {
        orig = rt.hasFunction(addr) ? rt.lookupFunction(addr) : nullptr;
        return orig && rt.replaceFunction(addr, fn);
    }
}

float kzWideTargetAspect() { return g_target.load(std::memory_order_relaxed); }

void kzWideConfigure(KzAspect aspect, int windowWidth, int windowHeight)
{
    float target = 0.0f;
    switch (aspect)
    {
    case KzAspect::UltrawideAuto:
        if (windowWidth > 0 && windowHeight > 0)
            target = static_cast<float>(windowWidth) / static_cast<float>(windowHeight);
        break;
    case KzAspect::Ultrawide21x9: target = 43.0f / 18.0f; break; // 3440x1440
    case KzAspect::Ultrawide32x9: target = 32.0f / 9.0f; break;
    default: break;
    }
    if (const char *v = std::getenv("KZ_WIDE_ASPECT")) // automation override
        target = static_cast<float>(std::atof(v));
    const float before = kzWideTargetAspect();
    kzWideSetTargetAspect(target);
    if (kzWideTargetAspect() != before)
        std::printf("[kz] ultrawide: view aspect %.4f (window %dx%d)\n",kzWideTargetAspect(), windowWidth, windowHeight);
}

void kzWideSetTargetAspect(float aspect)
{
    const float a = aspect > kNativeAspect * 1.01f ? aspect : 0.0f;
    g_target.store(a, std::memory_order_relaxed);
    kzgsSetWideRatio(a);
}

bool kzWideTakeFrameFlag() { return g_latched.load(std::memory_order_relaxed); }

KzgsTemporalGuestObservation kzWideTakeTemporalObservation()
{
    if (!g_temporalDiagnostics)
        return {};
    std::lock_guard lock(g_temporalLatchMutex);
    return g_temporalLatched;
}

float kzFovNativeWorld() { return hFrom(56.25f); }
float kzFovNativeWeapon() { return hFrom(45.0f); }

void kzWideSetFov(float worldDegrees, float weaponDegrees)
{
    const float sw = tanScale(worldDegrees, kzFovNativeWorld()), sv = tanScale(weaponDegrees, kzFovNativeWeapon());
    // Within a fraction of a degree of native: off, so the game's own values pass through untouched.
    g_fovScale.store(std::fabs(sw - 1.0f) < 0.005f ? 1.0f : sw, std::memory_order_relaxed);
    g_weaponFovScale.store(std::fabs(sv - 1.0f) < 0.005f ? 1.0f : sv, std::memory_order_relaxed);
    std::printf("[kz] field of view: world %.1f (x%.3f), weapon %.1f (x%.3f)\n", worldDegrees > 0.0f ? worldDegrees : kzFovNativeWorld(),
                g_fovScale.load(), weaponDegrees > 0.0f ? weaponDegrees : kzFovNativeWeapon(), g_weaponFovScale.load());
}

int kzWideSelfTest()
{
    int failures = 0;
    const auto check = [&](bool condition, const char *label)
    {
        if (!condition)
        {
            std::fprintf(stderr, "[selftest] FAIL: %s\n", label);
            ++failures;
        }
    };
    const auto near = [](float actual, float expected, float tolerance)
    {
        return std::fabs(actual - expected) <= tolerance;
    };

    const float nativeWorld = kzFovNativeWorld();
    const float nativeWeapon = kzFovNativeWeapon();
    check(near(nativeWorld, 87.08f, 0.02f), "native world horizontal FOV");
    check(near(nativeWeapon, 72.73f, 0.02f), "native weapon horizontal FOV");
    check(tanScale(0.0f, nativeWorld) == 1.0f && tanScale(0.0f, nativeWeapon) == 1.0f,
          "disabled FOV scale");
    check(near(tanScale(nativeWorld, nativeWorld), 1.0f, 0.00001f) &&
              near(tanScale(nativeWeapon, nativeWeapon), 1.0f, 0.00001f),
          "native FOV scale");

    const float worldScale = tanScale(110.0f, nativeWorld);
    check(near(hFrom(scaleFov(56.25f, worldScale)), 110.0f, 0.01f), "requested world horizontal FOV");
    const float weaponScale = tanScale(90.0f, nativeWeapon);
    check(near(hFrom(scaleFov(45.0f, weaponScale)), 90.0f, 0.01f), "requested weapon horizontal FOV");

    constexpr float zoomDegrees = 35.0f;
    const float degreeRatio =
        std::tan(scaleFov(zoomDegrees, worldScale) * kPi / 360.0f) /
        std::tan(zoomDegrees * kPi / 360.0f);
    check(near(degreeRatio, worldScale, 0.00001f), "degree FOV preserves tangent-space zoom ratio");

    constexpr float zoomRadians = 1.0f;
    const float radianRatio =
        std::tan(scaleFov(zoomRadians, weaponScale) * 0.5f) / std::tan(zoomRadians * 0.5f);
    check(near(radianRatio, weaponScale, 0.00001f), "radian FOV preserves tangent-space zoom ratio");
    check(near(scaleFov(56.25f, 1.0f), 56.25f, 0.00001f) &&
              near(scaleFov(zoomRadians, 1.0f), zoomRadians, 0.00001f),
          "unit FOV scale is a no-op");
    const float widened = scaleFov(56.25f, worldScale);
    check(lodFov(widened, widened, 56.25f) == 56.25f, "model detail uses the original FOV while the camera is widened");
    check(lodFov(75.0f, widened, 56.25f) == 75.0f && lodFov(56.25f, 0.0f, 0.0f) == 56.25f,
          "model detail keeps every other FOV");
    check(jitterPhaseCount(1280, 1920) == 18 && jitterPhaseCount(1920, 1920) == 8,
          "FSR 3 jitter phase count");
    check(near(halton(1, 2) - 0.5f, 0.0f, 0.00001f) &&
              near(halton(1, 3) - 0.5f, -1.0f / 6.0f, 0.00001f) &&
              near(halton(2, 2) - 0.5f, -0.25f, 0.00001f) &&
              near(halton(2, 3) - 0.5f, 1.0f / 6.0f, 0.00001f),
          "FSR 3 Halton offsets");
    constexpr float testWindowWidth = 2.0f, testWindowHeight = 1.0f;
    constexpr float testJitterX = 0.25f, testJitterY = -0.25f;
    check(near(-testJitterX * testWindowWidth / 100.0f, -0.005f, 0.00001f) &&
              near(testJitterY * testWindowHeight / 50.0f, -0.005f, 0.00001f),
          "FSR 3 view-window jitter signs");

    const bool savedDiagnostics = g_temporalDiagnostics;
    const auto savedBuilding = g_temporalBuilding, savedBuffer0 = g_temporalBuffers[0];
    const auto savedBuffer1 = g_temporalBuffers[1], savedLatched = g_temporalLatched;
    const bool savedValid0 = g_temporalBufferValid[0], savedValid1 = g_temporalBufferValid[1];
    const uint64_t savedBuild = g_temporalNextBuild, savedCamera = g_temporalCameraId;
    const uint32_t savedAddress = g_temporalCameraAddress, savedViewOutput = g_temporalViewBuildOutput;
    g_temporalDiagnostics = true;
    g_temporalBuilding = g_temporalBuffers[0] = g_temporalBuffers[1] = g_temporalLatched = {};
    g_temporalBufferValid[0] = g_temporalBufferValid[1] = false;
    g_temporalNextBuild = g_temporalCameraId = 0;
    g_temporalCameraAddress = g_temporalViewBuildOutput = 0;
    std::vector<uint8_t> ram(0x00101000);
    constexpr uint32_t camera1 = 0x00100000, camera2 = 0x00100100;
    constexpr uint32_t renderCamera = 0x00100200, timer = 0x00100800;
    for (uint32_t camera : {camera1, camera2})
    {
        wrF(ram.data(), camera + 0x68, 0.1f);
        wrF(ram.data(), camera + 0x6C, 1000.0f);
        wrF(ram.data(), camera + 0x70, 60.0f);
        wrF(ram.data(), camera + 0x74, 1.5f);
    }
    const auto writeMatrix = [&](uint32_t offset, float translation)
    {
        for (size_t i = 0; i < 16; ++i)
            wrF(ram.data(), renderCamera + offset + static_cast<uint32_t>(i * sizeof(float)),
                i % 5 == 0 ? 1.0f : (i == 12 ? translation : 0.0f));
    };
    wrF(ram.data(), timer + 0x50, 1.0f / 60.0f);
    wrF(ram.data(), timer + 0x54, 1.0f);
    uint32_t elapsedTicks = 2;
    std::memcpy(ram.data() + timer + 0x64, &elapsedTicks, sizeof(elapsedTicks));
    observeCamera(ram.data(), camera1);
    writeMatrix(0x310, 0.0f);
    writeMatrix(0x400, 0.0f);
    observeCameraMatrices(ram.data(), renderCamera);
    observeFrameTime(ram.data(), timer);
    g_temporalBuilding.flags |= KZGS_TEMPORAL_GUEST_2D;
    captureTemporalBuild(0);
    observeCamera(ram.data(), camera2);
    writeMatrix(0x310, 2.0f);
    writeMatrix(0x400, -2.0f);
    observeCameraMatrices(ram.data(), renderCamera);
    elapsedTicks = 1;
    std::memcpy(ram.data() + timer + 0x64, &elapsedTicks, sizeof(elapsedTicks));
    observeFrameTime(ram.data(), timer);
    captureTemporalBuild(1);
    latchTemporalBuild(0);
    auto observation = kzWideTakeTemporalObservation();
    check(observation.buildId == 1 && observation.cameraId == 1 &&
              (observation.flags & (KZGS_TEMPORAL_GUEST_WORLD | KZGS_TEMPORAL_GUEST_2D |
                  KZGS_TEMPORAL_GUEST_CAMERA_CANDIDATE |
                  KZGS_TEMPORAL_GUEST_CAMERA_MATRICES_CANDIDATE |
                  KZGS_TEMPORAL_GUEST_FRAME_TIME_CANDIDATE)) ==
                  (KZGS_TEMPORAL_GUEST_WORLD | KZGS_TEMPORAL_GUEST_2D |
                  KZGS_TEMPORAL_GUEST_CAMERA_CANDIDATE |
                  KZGS_TEMPORAL_GUEST_CAMERA_MATRICES_CANDIDATE |
                  KZGS_TEMPORAL_GUEST_FRAME_TIME_CANDIDATE) &&
              near(observation.gameFrameTimeMs, 1000.0f / 30.0f, 0.001f) &&
              observation.renderCameraMatrix310[0] == 1.0f &&
              observation.renderCameraMatrix400[15] == 1.0f,
          "temporal guest metadata follows the first kicked build buffer");
    latchTemporalBuild(1);
    observation = kzWideTakeTemporalObservation();
    check(observation.buildId == 2 && observation.cameraId == 2 &&
              !(observation.flags & KZGS_TEMPORAL_GUEST_2D) &&
              (observation.flags & KZGS_TEMPORAL_GUEST_CAMERA_MATRICES_CANDIDATE) &&
              (observation.flags & KZGS_TEMPORAL_GUEST_FRAME_TIME_CANDIDATE) &&
              near(observation.gameFrameTimeMs, 1000.0f / 60.0f, 0.001f) &&
              observation.renderCameraMatrix310[12] == 2.0f &&
              observation.renderCameraMatrix400[12] == -2.0f,
          "temporal guest buffers preserve their independent camera candidates");
    latchTemporalBuild(0);
    check(kzWideTakeTemporalObservation().buildId == 2,
          "a repeated kick cannot resurrect an already consumed build");
    observeCamera(ram.data(), camera1);
    wrF(ram.data(), camera1 + 0x68, std::numeric_limits<float>::quiet_NaN());
    observeCamera(ram.data(), camera1);
    check((g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_AMBIGUOUS_CAMERA) &&
              !(g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_CAMERA_CANDIDATE),
          "non-finite or inconsistent camera candidates fail closed");
    g_temporalBuilding = {};
    observeCamera(ram.data(), 0x01fffff0);
    check((g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_AMBIGUOUS_CAMERA) &&
              !(g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_CAMERA_CANDIDATE),
          "out-of-bounds camera candidates fail closed");
    g_temporalBuilding = {};
    wrF(ram.data(), camera1 + 0x68, 0.1f);
    observeCamera(ram.data(), camera1);
    writeMatrix(0x310, 0.0f);
    writeMatrix(0x400, 0.0f);
    observeCameraMatrices(ram.data(), renderCamera);
    writeMatrix(0x310, 1.0f);
    observeCameraMatrices(ram.data(), renderCamera);
    check((g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_AMBIGUOUS_CAMERA_MATRICES) &&
              !(g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_CAMERA_MATRICES_CANDIDATE) &&
              (g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_CAMERA_CANDIDATE),
          "incompatible render-camera matrices fail closed without discarding valid camera scalars");
    g_temporalBuilding = {};
    observeCamera(ram.data(), camera1);
    for (size_t i = 0; i < 16; ++i)
    {
        wrF(ram.data(), renderCamera + 0x310u + static_cast<uint32_t>(i * sizeof(float)), 0.0f);
        wrF(ram.data(), renderCamera + 0x400u + static_cast<uint32_t>(i * sizeof(float)), 0.0f);
    }
    observeCameraMatrices(ram.data(), renderCamera);
    check((g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_AMBIGUOUS_CAMERA_MATRICES) &&
              !(g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_CAMERA_MATRICES_CANDIDATE),
          "singular render-camera matrices fail closed");
    g_temporalBuilding = {};
    wrF(ram.data(), timer + 0x50, std::numeric_limits<float>::quiet_NaN());
    observeFrameTime(ram.data(), timer);
    check(!(g_temporalBuilding.flags & KZGS_TEMPORAL_GUEST_FRAME_TIME_CANDIDATE),
          "invalid simulation frame time is not exposed as a candidate");
    g_temporalBuilding = savedBuilding;
    g_temporalBuffers[0] = savedBuffer0;
    g_temporalBuffers[1] = savedBuffer1;
    g_temporalLatched = savedLatched;
    g_temporalBufferValid[0] = savedValid0;
    g_temporalBufferValid[1] = savedValid1;
    g_temporalNextBuild = savedBuild;
    g_temporalCameraId = savedCamera;
    g_temporalCameraAddress = savedAddress;
    g_temporalViewBuildOutput = savedViewOutput;
    g_temporalDiagnostics = savedDiagnostics;
    return failures;
}

void kzWideInstall(PS2Runtime &runtime, bool temporalDiagnostics)
{
    g_temporalDiagnostics = temporalDiagnostics;
    g_log = std::getenv("KZ_WIDE_LOG") != nullptr;
    g_defer = !(std::getenv("KZ_WIDE_DEFER") && std::getenv("KZ_WIDE_DEFER")[0] == '0');
    g_hold = !(std::getenv("KZ_WIDE_HOLD") && std::getenv("KZ_WIDE_HOLD")[0] == '0');
    if (const char *v = std::getenv("KZ_WIDE_ASPECT")) // automation: view aspect ratio of the widened frames
        kzWideSetTargetAspect(static_cast<float>(std::atof(v)));
    const KzAddrs &a = kzAddrs();
    bool ok = hook(runtime, a.world, &world, g_origWorld) && hook(runtime, a.viewmodel, &viewmodel, g_origViewmodel) &&
              hook(runtime, a.frustum, &frustum, g_origFrustum) && hook(runtime, a.ortho, &ortho, g_origOrtho) &&
              hook(runtime, a.kick, &kick, g_origKick) && hook(runtime, a.frameLimiter, &limiter, g_origLimiter) &&
              hook(runtime, a.text, &text, g_origText) && hook(runtime, a.rect, &rect, g_origRect);
    g_fovLod = !(std::getenv("KZ_FOV_LOD") && std::getenv("KZ_FOV_LOD")[0] == '0');
    if (g_fovLod && g_fovScale.load(std::memory_order_relaxed) != 1.0f)
        ok = hook(runtime, a.lodScale, &lodScale, g_origLodScale) && ok;
    if (g_log || g_temporalDiagnostics)
        ok = hook(runtime, a.viewBuild, &viewBuild, g_origViewBuild) && ok;
    if (g_log)
    {
        traceInstall<0>(runtime, a.renderFrameTrace, "renderframe");
        traceInstall<1>(runtime, a.hudTrace, "hud");
        traceInstall<2>(runtime, a.postRender, "postfx");
        traceInstall<3>(runtime, a.c3040Trace, "c3040");
    }
    std::printf("[kz] ultrawide/fov hooks: %s\n", ok ? "installed" : "FAILED");
}
