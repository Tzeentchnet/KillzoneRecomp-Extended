// Killzone runner entry point. Replaces ps2xRuntime/src/main.cpp so we control boot paths.
//
// Usage: killzone.exe [--elf <supported boot ELF>] [--iso <path to Killzone ISO>] [--sample <seconds>]
//                     [--upscaler off|fsr1|fsr3|dlss|xess] [--upscaler-sharpening 0..100]
// Defaults: the ELF extracted from the disc image (killzone.ini [Paths] ISO, or --iso) into the region-specific
// boot folder next to the settings file. The disc or explicit ELF selects SCUS-97402, SCES-52893, or SCES-52004.
// With an ISO, its extracted boot files are mounted as cdrom0: and the image backs raw sceCdRead sector reads.

#include "ps2_runtime.h"
#include "kz_host/core.h"

#ifdef KZ_PGO_GEN
extern "C" int __llvm_profile_write_file(void);
#endif
#include "kz_config.h"
#include "kz_input.h"
#include "kz_iso.h"
#include "kz_region.h"
#include "kz_language.h"
#include "kz_launcher.h"
#include "kz_gs.h"
#include "kz_timing.h"
#include "kz_vu.h"
#include "kz_ipu.h"
#include "kz_aim.h"
#include "kz_bridge.h"
#include "kz_movies.h"
#include "kz_post.h"
#include "kz_widescreen.h"
#include "kz_prompts.h"
#include "kz_timefix.h"
#include "kz_testing.h"
#include "kz_win06_watch.h"
#include "runtime/ps2_host_arena.h"
#include "ps2x/iop/iop_subsystem.h"
#include "kz_audio.h"
#include "kz_sdl_host.h"

#include <SDL3/SDL.h>
#include <cstdio>
#include <io.h>

#include <algorithm>
#include <chrono>
#include <vector>
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>
#include "runtime/ps2_pad_provider.h"

#include <cstdlib>
#include <cerrno>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

namespace
{
    struct Options
    {
        std::filesystem::path elf = "game/SCUS_974.02";
        bool elfGiven = false;
        std::filesystem::path iso;
        int sampleSeconds = 0; // --sample N: dump all thread stacks to work/stacks.txt every N seconds
        bool selfTest = false;  // --selftest: run unit checks (config, input, disc, launcher render) and exit
        bool noLauncher = false; // --no-launcher: boot straight into the game
        bool forceLauncher = false; // --launcher: show the launcher even if it is turned off in killzone.ini
        bool valid = true;
        KzgsUpscalerOverrides upscalerOverrides;
    };

    Options parseArgs(int argc, char *argv[])
    {
        Options opts;
        for (int i = 1; i < argc; ++i)
        {
            const std::string_view arg = argv[i];
            bool consumeNext = false;
            const KzgsUpscalerOptionResult upscalerOption = kzgsParseUpscalerOption(
                arg, i + 1 < argc ? argv[i + 1] : nullptr, opts.upscalerOverrides, consumeNext, std::cerr);
            if (upscalerOption == KzgsUpscalerOptionResult::Error)
            {
                opts.valid = false;
                return opts;
            }
            if (upscalerOption == KzgsUpscalerOptionResult::Parsed)
            {
                if (consumeNext)
                    ++i;
                continue;
            }
            if (arg == "--elf" && i + 1 < argc)
            {
                opts.elf = argv[++i];
                opts.elfGiven = true;
            }
            else if (arg == "--iso" && i + 1 < argc)
                opts.iso = argv[++i];
            else if (arg == "--sample" && i + 1 < argc)
                opts.sampleSeconds = std::atoi(argv[++i]);
            else if (arg == "--selftest")
                opts.selfTest = true;
            else if (arg == "--no-launcher")
                opts.noLauncher = true;
            else if (arg == "--launcher")
                opts.forceLauncher = true;
            else
                std::cerr << "[kz] ignoring unknown argument: " << arg << std::endl;
        }
        return opts;
    }
}

namespace
{
    SDL_Window *createGameWindow(const KzConfig &cfg)
    {
        const SDL_DisplayID display = SDL_GetPrimaryDisplay();
        const SDL_DisplayMode *desktop = SDL_GetDesktopDisplayMode(display);
        const int deskW = desktop ? desktop->w : 1920, deskH = desktop ? desktop->h : 1080;
        int w = cfg.width > 0 ? cfg.width : deskW;
        int h = cfg.height > 0 ? cfg.height : deskH;
        SDL_WindowFlags flags = SDL_WINDOW_HIGH_PIXEL_DENSITY;
        if (cfg.windowMode == KzWindowMode::Windowed)
        {
            if (cfg.width == 0)
            {
                w = deskW * 3 / 4;
                h = deskH * 3 / 4;
            }
            flags |= SDL_WINDOW_RESIZABLE;
        }
        else
        {
            flags |= SDL_WINDOW_FULLSCREEN;
        }
        SDL_Window *win = SDL_CreateWindow("Killzone", w, h, flags);
        if (!win)
            return nullptr;
        if (cfg.windowMode == KzWindowMode::Fullscreen)
        {
            SDL_DisplayMode mode{};
            if (SDL_GetClosestFullscreenDisplayMode(display, w, h, 0.0f, true, &mode))
                SDL_SetWindowFullscreenMode(win, &mode); // exclusive
        }
        else if (cfg.windowMode == KzWindowMode::Borderless)
        {
            SDL_SetWindowFullscreenMode(win, nullptr); // borderless desktop
        }
        SDL_SyncWindow(win);
        return win;
    }

    int runSelfTest()
    {
        int failures = kzConfigSelfTest();
        failures += kzLanguageSelfTest();
        failures += kzWideSelfTest();
        failures += kzMoviesSelfTest();
        failures += kzGsSelfTest();
        failures += kzPostSelfTest();
        failures += kzBridgeSelfTest();
        kzInputInit(std::filesystem::temp_directory_path() / "kz_missing.ini");
        failures += kzInputSelfTest();
        failures += kzPromptsSelfTest();
        failures += kzTestingSelfTest();
        failures += kzIsoSelfTest();
        failures += kzLauncherSelfTest();
        // disc check against the user's image when present (not required for the test to pass)
        const KzConfig saved = kzLoadConfig(kzConfigPath());
        if (!saved.isoPath.empty())
            std::cout << "[selftest] disc: " << kzCheckDisc(saved.isoPath).message << std::endl;
        if (kzCheckDisc(std::filesystem::temp_directory_path() / "kz_missing.iso").ok)
        {
            std::cerr << "[selftest] FAIL: missing disc accepted" << std::endl;
            ++failures;
        }
        KzConfig shot = saved;
        const std::string png = (std::filesystem::current_path() / "work" / "launcher.png").string();
        std::cout << "[selftest] launcher render -> " << png << ": " << (kzLauncherScreenshot(shot, png.c_str()) ? "ok" : "unavailable") << std::endl;
        std::cout << "[selftest] " << (failures ? "FAILED" : "passed") << " (" << failures << " failures)" << std::endl;
        return failures ? 1 : 0;
    }
}

namespace
{
    // A player starts the game without a console, so its output would be lost. When stdout is not already going
    // somewhere (console, pipe or file), stdout and stderr are written to killzone.log next to the settings file; the
    // previous run's log is kept as killzone.prev.log. Returns true when the log file is in use.
    bool openLogFile()
    {
        const std::filesystem::path directory = kzConfigPath().parent_path();
        return kz::host::redirectStandardStreams(
                   directory / "killzone.log",
                   directory / "killzone.prev.log") == kz::host::StandardStreamRedirection::Redirected;
    }
}

int main(int argc, char *argv[])
{
    try
    {
        kz::host::setCurrentThreadName("Killzone Main");
        kz::host::installCrashReporterIfRequested();
        const Options opts = parseArgs(argc, argv);
        if (!opts.valid)
            return 2;
        if (opts.selfTest)
            return runSelfTest();
        if (openLogFile())
        {
            kz::host::setEnvironment(
                "KZ_AUDIO_STATS",
                std::getenv("KZ_AUDIO_STATS") ? std::getenv("KZ_AUDIO_STATS") : "30");
            std::cout << "[kz] log file opened (killzone.log)" << std::endl;
        }
        kzConfig() = kzLoadConfig(kzConfigPath());
        KzConfig &cfg = kzConfig();
        kzgsMergeUpscalerOverrides(cfg.upscalerOverrides, opts.upscalerOverrides);
        if (!opts.iso.empty())
            cfg.isoPath = std::filesystem::absolute(opts.iso).string();
        const bool headless = std::getenv("PS2X_HEADLESS") && std::getenv("PS2X_HEADLESS")[0] == '1';
        if (!headless && !opts.noLauncher && (opts.forceLauncher || cfg.showLauncher || !kzCheckDisc(cfg.isoPath).ok))
        {
            if (!kzRunLauncher(cfg))
                return 0;
        }
        // Extract disc boot files even with an explicit development ELF so cdrom0: still contains the matching IRX modules.
        std::filesystem::path elf;
        std::filesystem::path preparedElf;
        KzRegion region = KzRegion::Us;
        if (opts.elfGiven)
        {
            elf = std::filesystem::absolute(opts.elf).lexically_normal();
            std::string note;
            if (std::filesystem::exists(elf) && !kzDetectElfRegion(elf, region, &note))
            {
                std::cerr << "[kz] --elf: " << note << std::endl;
                return 1;
            }
        }
        if (!cfg.isoPath.empty())
        {
            const KzDiscCheck check = kzCheckDisc(cfg.isoPath);
            std::string prepError = check.message;
            if (check.ok)
            {
                if (opts.elfGiven && check.region != region)
                {
                    std::cerr << "[kz] the explicit ELF and disc image are from different game regions" << std::endl;
                    return 1;
                }
                region = check.region;
                preparedElf =
                    kzPrepareDiscFiles(cfg.isoPath, kzConfigPath().parent_path() / kzRegionBootFolder(region), &prepError);
            }
            if (preparedElf.empty())
            {
                const std::string msg = "Can't use the game disc image: " + prepError;
                std::cerr << "[kz] " << msg << std::endl;
                if (!headless)
                    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Killzone", msg.c_str(), nullptr);
                return 1;
            }
            if (!opts.elfGiven)
                elf = preparedElf;
        }
        if (elf.empty())
        {
            const std::string msg = "No game disc image is selected. Choose your Killzone disc image in the launcher.";
            std::cerr << "[kz] " << msg << std::endl;
            if (!headless)
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Killzone", msg.c_str(), nullptr);
            return 1;
        }
        if (!std::filesystem::exists(elf))
        {
            std::cerr << "[kz] ELF not found: " << elf.string() << std::endl;
            return 1;
        }
        // Before anything writes the function table (kzIpuBindRuntime, loadELF's overrides, the hooks): for PAL this puts
        // the PAL code into the table, and every hook below reads its guest addresses from kzAddrs().
        {
            std::string regionError;
            if (!kzSelectRegion(region, &regionError))
            {
                if (!headless)
                    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Killzone", regionError.c_str(), nullptr);
                return 1;
            }
        }

        if (opts.sampleSeconds > 0)
            kz::host::startStackSampler(opts.sampleSeconds, 24, "work/stacks.txt");
        if (const char *prof = std::getenv("KZ_PROFILE"))
        {
            double start = 0, duration = 20;
            std::sscanf(prof, "%lf,%lf", &start, &duration);
            // KZ_PROFILE_OUT=<file> keeps concurrent runs from overwriting each other's profile.
            const char *profOut = std::getenv("KZ_PROFILE_OUT");
            kz::host::startProfiler(start, duration, profOut && *profOut ? profOut : "work/profile.txt");
        }

        PS2Runtime::IoPaths paths = PS2Runtime::getIoPaths();
        if (!cfg.isoPath.empty())
        {
            paths.cdImage = std::filesystem::path(cfg.isoPath).lexically_normal();
            paths.cdRoot = preparedElf.parent_path();
            std::cout << "[kz] CD image: " << paths.cdImage.string() << std::endl;
        }
        PS2Runtime::setIoPaths(paths);

        kzInputInit(kzConfigPath());
        ps2SetPadProvider(&kzPadProvider);
        ps2SetPadRumbleProvider(&kzPadRumbleProvider);

        // The runtime's raylib window/present loop is replaced by our SDL window + kzgs, so the runtime always runs
        // window-less. Automation (PS2X_HEADLESS=1 already set by the caller) also skips our window: kzgs renders
        // offscreen and KZ_SHOT_DIR/KZ_SHOT_INTERVAL save frames.
        const bool automation = headless;
        kz::host::setEnvironment("PS2X_HEADLESS", "1");

        // VIF1/VU1/GIF worker thread: read from the environment when runtime.initialize() binds it, so decide here, before the
        // runtime exists. An explicitly set PS2X_VIF1_THREAD (automation) wins over the ini option.
        if (const char *t = std::getenv("PS2X_VIF1_THREAD"); t && *t)
            std::cout << "[kz] threaded graphics (VIF1 worker): PS2X_VIF1_THREAD=" << t << " (environment)" << std::endl;
        else
        {
            // Auto: on for the US disc; off for the European disc, where the worker's race corrupts memory in some runs.
            const bool on = cfg.threadedGraphics < 0 ? region == KzRegion::Us : cfg.threadedGraphics != 0;
            _putenv_s("PS2X_VIF1_THREAD", on ? "1" : "0");
            std::cout << "[kz] threaded graphics (VIF1 worker): " << (on ? "on" : "off") << (cfg.threadedGraphics < 0 ? " (auto)" : "")
                      << std::endl;
        }

        SDL_Window *window = nullptr;
        kz::host::NativeWindow nativeWindow;
        int winW = 1280, winH = 896;
        if (automation)
        {
            // Automation still renders into a real (hidden) window: kzgs is exercised the same way as in the game.
            // KZ_WINDOW_SIZE=WxH sets its size (e.g. 2560x1440 to reproduce a 1440p monitor).
            if (const char *v = std::getenv("KZ_WINDOW_SIZE"))
                std::sscanf(v, "%dx%d", &winW, &winH);
            if (SDL_InitSubSystem(SDL_INIT_VIDEO))
            {
                window = SDL_CreateWindow("Killzone (automation)", winW, winH, SDL_WINDOW_HIDDEN);
                if (window)
                    nativeWindow = kzNativeWindow(window);
            }
        }
        else
        {
            if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
            {
                std::cerr << "[kz] SDL video init failed: " << SDL_GetError() << std::endl;
                return 1;
            }
            window = createGameWindow(cfg);
            if (!window)
            {
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Killzone", SDL_GetError(), nullptr);
                return 1;
            }
            nativeWindow = kzNativeWindow(window);
            SDL_GetWindowSizeInPixels(window, &winW, &winH);
            SDL_SetWindowRelativeMouseMode(window, true);
            kzInputSetCaptured(true);
        }

        std::string vuError;
        if (!kzVuInstall(&vuError))
        {
            std::cerr << "[kz] VU1 recompiler init failed: " << vuError << std::endl;
            return 1;
        }
        kzIpuInstall();
        kzAudioInstall(!automation);
        PS2Runtime runtime;
        kzVuBindRuntime(runtime);
        kzIpuBindRuntime(runtime);
        kzAudioBindRuntime(runtime);
        static PS2Runtime *s_runtime = &runtime;
        kzInputSetScriptClock([]() -> double {
            return static_cast<double>(s_runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed)) / kzTimingRate();
        });
        if (!runtime.initialize("Killzone"))
        {
            std::cerr << "[kz] failed to initialize PS2 runtime" << std::endl;
            return 1;
        }
        std::string gsError;
        const bool cpuGs = std::getenv("KZ_GS") && std::strcmp(std::getenv("KZ_GS"), "cpu") == 0; // debug: software GS
        if (cpuGs)
            std::cout << "[kz] KZ_GS=cpu: using the runtime's software GS (PS2X_HEADLESS_SHOTS for frames)" << std::endl;
        else if (!kzGsAttach(runtime, nativeWindow, winW, winH, cfg, &gsError))
        {
            const std::string msg = "Could not start the renderer: " + gsError;
            std::cerr << "[kz] " << msg << std::endl;
            if (window)
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Killzone", msg.c_str(), window);
            return 1;
        }
        if (const char *dir = std::getenv("KZ_SHOT_DIR"))
            kzGsSetScreenshotSchedule(dir, std::getenv("KZ_SHOT_INTERVAL") ? std::atoi(std::getenv("KZ_SHOT_INTERVAL")) : 5);
        // Killzone's allocator owns all RAM from the end of the ELF (0x5913F8) to the top (SetupHeap(end, -1)), and its
        // main stack is 0x100000-0x140000. The runtime's own buffers and interrupt stacks go into the unused kernel area.
        ps2SetRuntimeArena(0x00080000u, 0x000B0000u, 0x000B0000u, 0x00100000u);
        // The HLE kernel's SIF RPC packet/server descriptors, TLS blocks and boot-mode table (0x31000 bytes) default to
        // 0x01F00000, inside that heap: once the heap grew past 31 MB, every sound RPC wrote server fields and copied its
        // send buffer (the PSOUND_R command batch) over live game objects, which surfaced as the checkpoint-reload
        // freezes and the WIN-06 allocator corruption. 0x20000-0x60000 of the kernel area is unused (zero in late
        // gameplay RAM images).
        ps2SetRuntimeHlePools(0x00020000u);
        if (!runtime.loadELF(elf.string()))
        {
            std::cerr << "[kz] failed to load ELF: " << elf.string() << std::endl;
            return 1;
        }
        if (!preparedElf.empty())
        {
            paths = PS2Runtime::getIoPaths();
            paths.cdRoot = preparedElf.parent_path();
            PS2Runtime::setIoPaths(paths);
        }
        kzLanguageInstall(runtime, kzRegion(), cfg.language);
        kzAimInstall(runtime);
        kzTimeFixInstall(runtime);
        kzBridgeInstall(runtime, automation ? nullptr : window); // KZ_BRIDGE only; before the hooks that change what it reads
        kzPostInstall(runtime);
        kzWin06WatchInstall(runtime); // KZ_WIN06_WATCH=1 only
        // Ultrawide hooks only when an ultrawide aspect or a field of view other than the game's is chosen (or forced for tests):
        // otherwise the game's own path is kept. The field of view uses the same render hooks (kz_widescreen.cpp).
        kzWideSetFov(cfg.fov, cfg.weaponFov);
        const bool wide = cfg.aspect == KzAspect::UltrawideAuto || cfg.aspect == KzAspect::Ultrawide21x9 ||
                          cfg.aspect == KzAspect::Ultrawide32x9 || std::getenv("KZ_WIDE_ASPECT");
        const KzgsUpscaler requestedUpscaler = cfg.upscalerOverrides.provider.value_or(cfg.upscaler);
        const char *temporalEnv = std::getenv("KZGS_TEMPORAL_DIAGNOSTICS");
        const bool temporalDiagnostics = (temporalEnv && std::strcmp(temporalEnv, "1") == 0) ||
            kzgsIsTemporalUpscaler(requestedUpscaler);
        if (wide || cfg.fov > 0.0f || cfg.weaponFov > 0.0f || temporalDiagnostics)
            kzWideInstall(runtime, temporalDiagnostics);
        kzPromptsInstall(runtime); // after kzWideInstall: wraps the same text function
        kzMoviesInstall(runtime, temporalDiagnostics);
        if (kzIsPal())
            std::cout << "[kz] PAL disc (" << kzRegionSerial(kzRegion()) << "): every hook uses its "
                      << kzRegionBootElf(kzRegion()) << " address (src/kz_addrs.cpp). "
                      << "On: mouse aim, keyboard text entry, frame-rate fixes, post-process switches, movie fixes, native 16:9; "
                      << "ultrawide " << (wide ? "on" : "off (aspect setting)") << "; button prompts "
                      << (cfg.buttonPrompts ? "keyboard auto" : "keyboard off") << ", controller glyphs "
                      << (cfg.controllerGlyphs ? "matched" : "original PlayStation")
                      << "; game video forced to NTSC 60 Hz. Boot files and memory card: "
                      << kzRegionBootFolder(kzRegion()) << std::endl;
        // Tests: a separate (e.g. empty) memory card folder. After loadELF, which resets the roots to the ELF folder.
        // [Testing] TestMemoryCard=1 does the same with "testcard" next to killzone.ini; KZ_MC_ROOT wins.
        std::filesystem::path mcRoot;
        if (const char *mc = std::getenv("KZ_MC_ROOT"); mc && *mc)
            mcRoot = std::filesystem::path(mc).lexically_normal();
        else if (cfg.testMemoryCard)
        {
            mcRoot = kzConfigPath().parent_path() / "testcard";
            std::error_code ec;
            std::filesystem::create_directories(mcRoot, ec);
            if (ec)
            {
                std::cerr << "[kz] could not create isolated memory card root " << mcRoot.string() << ": "
                          << ec.message() << std::endl;
                return 1;
            }
        }
        if (!mcRoot.empty())
        {
            PS2Runtime::IoPaths mcPaths = PS2Runtime::getIoPaths();
            mcPaths.mcRoot = mcRoot;
            PS2Runtime::setIoPaths(mcPaths);
        }
        const PS2Runtime::IoPaths selectedPaths = PS2Runtime::getIoPaths();
        std::cout << "[kz] memory card root: " << selectedPaths.mcRoot.string()
                  << (mcRoot.empty() ? " (normal card)" : " (isolated testing card)") << std::endl;
        kzTestingInstall(runtime, !mcRoot.empty());

        // Guest vblank rate = target frame rate (kz_timing.h). Automation can force it with KZ_FPS.
        int displayHz = 60;
        if (window)
        {
            if (const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window)))
                displayHz = static_cast<int>(std::lround(mode->refresh_rate));
        }
        const int fps = std::getenv("KZ_FPS") ? std::atoi(std::getenv("KZ_FPS")) : cfg.fpsLimit;
        kzTimingInit(fps, displayHz);
        // Even pacing runs at the guest vblank rate, which is fixed from here on. KZ_FRAME_PACING=0|1 overrides one run.
        bool framePacing = cfg.framePacing;
        if (const char *value = std::getenv("KZ_FRAME_PACING"); value && *value)
            framePacing = *value != '0';
        kzgsSetPresentPacing(framePacing ? static_cast<double>(kzTimingRate()) : 0.0);
        if (framePacing)
            std::cout << "[kz] even frame pacing at " << kzTimingRate() << " Hz" << std::endl;
        uint64_t gameplayStopFrames = 0;
        if (headless)
        {
            if (const char *value = std::getenv("KZ_HEADLESS_GAMEPLAY_SECONDS"); value && *value)
            {
                errno = 0;
                char *end = nullptr;
                const double seconds = std::strtod(value, &end);
                if (end == value || *end != '\0' || errno == ERANGE || !std::isfinite(seconds) || seconds <= 0.0)
                {
                    std::cerr << "[kz] KZ_HEADLESS_GAMEPLAY_SECONDS=" << value
                              << " must be a positive finite number" << std::endl;
                    return 1;
                }
                gameplayStopFrames = static_cast<uint64_t>(std::llround(seconds * kzTimingRate()));
                std::cout << "[kz] headless gameplay limit: " << seconds << " s (" << gameplayStopFrames
                          << " rendered frames)" << std::endl;
            }
        }

        std::atomic<bool> runtimeDone{false};
        std::exception_ptr runtimeFailure;
        std::thread runtimeThread([&]() {
            try
            {
                kz::host::setCurrentThreadName("Killzone EE");
                kz::host::configureGuestFloatingPoint();
                runtime.run();
            }
            catch (...)
            {
                runtimeFailure = std::current_exception();
            }
            runtimeDone.store(true);
        });

        bool focused = true;
        // KZ_PUMP_PROBE=1 (latency measurement): a thread pushes a user event every 2 ms; the pump reports how long
        // each one waited in the event queue (the time a mouse motion event waits before kzInputOnEvent sees it).
        static std::atomic<bool> s_probeStop{false};
        std::thread probeThread;
        std::vector<double> probeLatencyUs;
        const bool pumpProbe = window && std::getenv("KZ_PUMP_PROBE") && std::getenv("KZ_PUMP_PROBE")[0] == '1';
        if (pumpProbe)
            probeThread = std::thread([]() {
                while (!s_probeStop.load())
                {
                    SDL_Event pe{};
                    pe.type = SDL_EVENT_USER;
                    pe.user.timestamp = SDL_GetTicksNS();
                    SDL_PushEvent(&pe);
                    kz::host::sleepFor(std::chrono::microseconds(2000));
                }
            });
        auto probeReport = [&]() {
            if (probeLatencyUs.size() < 100)
                return;
            std::sort(probeLatencyUs.begin(), probeLatencyUs.end());
            auto pc = [&](double q) { return probeLatencyUs[static_cast<size_t>(q * (probeLatencyUs.size() - 1))]; };
            std::fprintf(stderr, "[kz] event pump latency (%zu events): median %.0f us, p90 %.0f us, p99 %.0f us, max %.0f us\n",
                         probeLatencyUs.size(), pc(0.5), pc(0.9), pc(0.99), probeLatencyUs.back());
            probeLatencyUs.clear();
        };
        auto probeNext = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!runtimeDone.load())
        {
            if (gameplayStopFrames > 0 && kzGsGameplayFrameCount() >= gameplayStopFrames)
            {
                std::cout << "[kz] headless gameplay limit reached at "
                          << kzGsGameplayFrameCount() << " rendered frames" << std::endl;
                gameplayStopFrames = 0;
                runtime.requestStop();
            }
            if (pumpProbe && std::chrono::steady_clock::now() >= probeNext)
            {
                probeReport();
                probeNext += std::chrono::seconds(10);
            }
            if (window)
            {
                SDL_Event e;
                while (SDL_PollEvent(&e))
                {
                    if (pumpProbe && e.type == SDL_EVENT_USER)
                        probeLatencyUs.push_back(static_cast<double>(SDL_GetTicksNS() - e.user.timestamp) / 1000.0);
                    if (!kzBridgeTakeEvent(e)) // KZ_BRIDGE only: the key that switches to the external renderer
                        kzInputOnEvent(e);
                    switch (e.type)
                    {
                    case SDL_EVENT_QUIT:
                    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                        runtime.requestStop();
                        break;
                    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                        kzGsResize(e.window.data1, e.window.data2);
                        break;
                    case SDL_EVENT_WINDOW_FOCUS_LOST:
                        focused = false;
                        SDL_SetWindowRelativeMouseMode(window, false);
                        kzInputSetCaptured(false);
                        break;
                    case SDL_EVENT_WINDOW_FOCUS_GAINED:
                    case SDL_EVENT_MOUSE_BUTTON_DOWN:
                        if (!focused || !SDL_GetWindowRelativeMouseMode(window))
                        {
                            focused = true;
                            SDL_SetWindowRelativeMouseMode(window, true);
                            kzInputSetCaptured(true);
                        }
                        break;
                    default:
                        break;
                    }
                }
            }
            kzBridgePollInput(); // KZ_BRIDGE only: from the window of an external renderer
            kzInputPoll();
            kzTestingPoll();
            SDL_Delay(1);
        }
        if (pumpProbe)
        {
            s_probeStop = true;
            probeThread.join();
            probeReport();
        }
        runtime.requestStop();
        runtimeThread.join();
        if (const char *dump = std::getenv("KZ_DUMP_RAM")) // debugging: EE RAM image after the game thread stops
        {
            if (FILE *f = std::fopen(dump, "wb"))
            {
                std::fwrite(runtime.memory().getRDRAM(), 1, PS2_RAM_SIZE, f);
                std::fclose(f);
            }
            // <file>.iop: the emulated IOP's 2 MB RAM (IRX state such as PSOUND's SPU allocation table).
            if (ps2x::iop::IopSubsystem *iop = runtime.iopSubsystem())
            {
                std::vector<uint8_t> iopRam(2u * 1024u * 1024u);
                if (iop->readMemory(0, iopRam.data(), iopRam.size()))
                {
                    if (FILE *f = std::fopen((std::string(dump) + ".iop").c_str(), "wb"))
                    {
                        std::fwrite(iopRam.data(), 1, iopRam.size(), f);
                        std::fclose(f);
                    }
                }
                else
                    std::cerr << "[kz] KZ_DUMP_RAM: IOP RAM read failed" << std::endl;
            }
        }
        kzGsDetach();
        ps2SetPadRumbleProvider(nullptr);
        ps2SetPadProvider(nullptr);
        kzInputShutdown();
        if (window)
            SDL_DestroyWindow(window);
        if (runtimeFailure)
            std::rethrow_exception(runtimeFailure);

        const int exitCode = runtime.hasFatalError() ? 1 : 0;
        std::cout.flush();
        std::cerr.flush();
#ifdef KZ_PGO_GEN
        __llvm_profile_write_file(); // std::_Exit skips the profile runtime's atexit writer (KZ_CLANG_PGO_GEN builds)
#endif
        std::_Exit(exitCode);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[kz] fatal exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[kz] fatal exception: unknown" << std::endl;
    }
    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}
