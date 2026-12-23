#pragma once

// PC port settings, stored in killzone.ini next to the executable. Every field has a default so a missing or partial
// file is valid. The launcher edits these; the runtime reads them at boot (and some live, e.g. sensitivity).

#include "kzgs.h"

#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>

inline constexpr char KzDefaultProfileName[] = "Shooterman";

enum class KzWindowMode
{
    Windowed,
    Borderless,
    Fullscreen,
};

enum class KzRenderer
{
    D3D11,
    D3D12,
    Vulkan,
};

enum class KzRenderScalePolicy
{
    Quality,
    Balanced,
};

enum class KzAspect
{
    Widescreen16x9, // game's native widescreen mode (FOV + HUD handled by the engine)
    Classic4x3,
    Stretch,
    UltrawideAuto,
    Ultrawide21x9,
    Ultrawide32x9,
};

enum class KzMipmapMode
{
    PS2,
    HighestDetail,
};

// Languages of the six-language European disc (SCES-52004). The values are the PS2 system configuration's language codes.
enum class KzLanguage
{
    English = 1,
    French = 2,
    Spanish = 3,
    German = 4,
    Italian = 5,
    Dutch = 6,
};

struct KzConfig
{
    // Display
    KzWindowMode windowMode = KzWindowMode::Borderless;
    int width = 0;  // 0 = desktop resolution
    int height = 0;
    bool vsync = true;
    int fpsLimit = 0; // 0 = unlimited (display refresh with vsync); otherwise a cap, e.g. 120, 144, 240
    bool showFps = false;
    bool framePacing = false; // even spacing of presented frames at the game rate, for external frame generation
    int threadedGraphics = -1; // -1 = auto (US on, PAL off), 0 = off, 1 = on

    // Graphics
    KzRenderer renderer = KzRenderer::D3D12;
    KzRenderScalePolicy renderScalePolicy = KzRenderScalePolicy::Quality;
    int upscale = 0; // integer GS render multiplier; 0 = automatic policy from physical output size
    KzgsUpscaler upscaler = KzgsUpscaler::Off; // experimental presentation provider, independent of Upscale
    int upscalerSharpening = 0; // provider-owned sharpening, 0..100; independent of Sharpen/CAS
    KzgsFsr3InputMode fsr3InputMode = KzgsFsr3InputMode::Strict;
    KzgsUpscalerOverrides upscalerOverrides; // one-run environment/CLI values; never serialized
    std::optional<KzgsFsr3InputMode> fsr3InputModeOverride; // one-run environment/CLI value; never serialized
    KzAspect aspect = KzAspect::Widescreen16x9;
    int anisotropy = 16;     // 0/2/4/8/16
    KzMipmapMode mipmapMode = KzMipmapMode::PS2;
    bool fxaa = false;       // post-process blur AA; off by default (supersampling via Upscale is the sharp AA)
    bool smaa = true;        // SMAA 1x post-process (Direct3D 11 renderer only; measured: no frame-rate cost)
    float smaaThreshold = 0.2f; // SMAA edge threshold 0.05..0.5: 0.1 = SMAA HIGH preset (smooths more, softens textures: 73 % of the 8x-supersampled detail at 4x), higher keeps texture detail
    bool textureReplacement = true; // load textures from textures/SCUS-97402/replacements (PCSX2 texture replacement)
    bool bilinear = true;    // texture filtering
    bool sharpScaling = true; // final image -> window: sharp bilinear (crisp pixel edges) instead of smooth
    int sharpen = 30;        // Contrast Adaptive Sharpening, 0 = off, 1..100 (30: +55 % menu text detail, no visible halos; docs/findings.md "Menu jitter and blur")
    bool noiseFilter = false; // PS2 film-grain overlay (off by default on PC)
    // The game's own soft post passes (docs/findings.md "Post-process passes"); the colour grade is always kept.
    bool motionBlur = false; // blends the previous frame over the current one
    bool glow = false;       // blurred additive glow of emissive surfaces
    bool lensBlur = false;   // blur + overlay while the camera has a lens texture (rain)
    // View distance (docs/findings.md "Draw distance and LOD"). 1 = original.
    float renderDistance = 1.0f; // 1..2; farther views expose spawns and low-detail background geometry
    float lodScale = 1.0f;       // 1..4; higher keeps detailed model LODs farther away
    float fov = 0.0f;            // 0 = native; otherwise horizontal degrees at 16:9
    float weaponFov = 0.0f;      // 0 = native; otherwise first-person weapon horizontal degrees

    // Input
    float mouseSensitivity = 1.0f;
    bool invertY = false;
    bool rawMouse = true;
    bool holdAim = true;     // hold the zoom key to aim (the game's own zoom is a toggle)
    bool toggleSprint = false; // press sprint once to keep sprinting (the original is hold-to-sprint)
    float stickDeadzone = 0.15f;
    float stickRange = 1.33f; // expands a modern circular stick toward the DualShock 2's square-ish range
    bool buttonPrompts = true; // show keyboard/mouse prompts when the known game atlas is active
    bool controllerGlyphs = false; // opt in to Xbox/Nintendo labels; PlayStation and unknown pads keep the stock atlas

    // Audio
    int masterVolume = 100; // 0..100

    // Game
    bool skipLongIntro = false; // skip the long boot intro after the Sony and Guerrilla logos
    bool skipLogos = false;     // shorten the Sony and Guerrilla logo screens
    KzLanguage language = KzLanguage::English; // SCES-52004 only (kz_language.h)

    // Paths
    std::string isoPath; // user's supported Killzone disc image

    // Testing (docs/findings.md "Testing options"). All off by default; off = the original game.
    bool unlockAllLevels = false; // every campaign level, difficulty and animatic selectable; saves are not changed
    bool skipIntro = false;       // boot past the logos and the intro cinematic, straight to the front end
    int startLevel = 0;           // 0 = front end as usual; 1..11 = drive the menus into that campaign chapter
    int startDifficulty = 0;      // with startLevel: 0 Easy, 1 Normal, 2 Hard
    bool testMemoryCard = false;  // use the memory card folder "testcard" next to killzone.ini instead of the real one
    std::string defaultProfile = KzDefaultProfileName; // empty isolated-card profile created by the test autopilot

    bool showLauncher = true; // show the options launcher before booting
};

bool kzIsValidProfileName(std::string_view name);
std::filesystem::path kzConfigPath();
KzConfig kzLoadConfig(const std::filesystem::path &path);
bool kzSaveConfig(const std::filesystem::path &path, const KzConfig &cfg);
int kzConfigSelfTest();

// Process-wide settings (loaded once in main; the launcher may replace them before boot).
KzConfig &kzConfig();
bool kzRendererSupportsSmaa(KzRenderer renderer);

// Extends the runner's existing upscaler option dispatch with --fsr3-input-mode strict|experimental.
KzgsUpscalerOptionResult kzParseGraphicsOption(
    std::string_view argument, const char *next, KzgsUpscalerOverrides &overrides,
    bool &consumeNext, std::ostream &diagnostics);

#ifndef KZ_CONFIG_IMPLEMENTATION
#define kzgsParseUpscalerOption(...) kzParseGraphicsOption(__VA_ARGS__)
#endif
