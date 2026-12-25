#pragma once

// Host input -> PS2 DualShock 2 state, plus raw mouse deltas for the engine aim patch.
//
// Threading: the window thread feeds events (kzInputOnEvent), polls gamepads, and applies rumble (kzInputPoll); the game
// thread reads through kzPadProvider, publishes rumble through kzPadRumbleProvider, and takes mouse deltas. State is
// guarded by a mutex.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

union SDL_Event;

// PS2 pad button masks (active-low in the pad reply).
enum KzPadButton : uint16_t
{
    KZ_PAD_SELECT = 0x0001, KZ_PAD_L3 = 0x0002, KZ_PAD_R3 = 0x0004, KZ_PAD_START = 0x0008,
    KZ_PAD_UP = 0x0010, KZ_PAD_RIGHT = 0x0020, KZ_PAD_DOWN = 0x0040, KZ_PAD_LEFT = 0x0080,
    KZ_PAD_L2 = 0x0100, KZ_PAD_R2 = 0x0200, KZ_PAD_L1 = 0x0400, KZ_PAD_R1 = 0x0800,
    KZ_PAD_TRIANGLE = 0x1000, KZ_PAD_CIRCLE = 0x2000, KZ_PAD_CROSS = 0x4000, KZ_PAD_SQUARE = 0x8000,
};

// Keyboard/mouse virtual stick directions, bindable like buttons.
enum class KzVirtualAxis
{
    None,
    MoveForward, MoveBack, StrafeLeft, StrafeRight,
    LookUp, LookDown, LookLeft, LookRight,
    // D-pad presses that only act outside gameplay (menus). In gameplay the D-pad is the scope zoom axis.
    MenuUp, MenuDown, MenuLeft, MenuRight,
    // Weapon cycling in either direction (kz_weapons.cpp). Not axes: a press (key down, mouse button down, wheel notch)
    // queues one step, taken by kzInputPeekWeaponStep().
    NextWeapon, PrevWeapon,
};

void kzInputInit(const std::filesystem::path &bindingsIni);
void kzInputShutdown();
void kzInputOnEvent(const SDL_Event &event);
void kzInputPoll(); // once per host frame

// The windows that input can come from: the game's own one, and that of an external renderer (kz_bridge_input.h).
enum class KzInputWindow
{
    Own,
    Renderer,
};
// Whether that window has the focus and the mouse is captured by it (relative mode). False lets go of all keys and buttons.
void kzInputSetCaptured(bool captured, KzInputWindow window = KzInputWindow::Own);

// Registered with ps2SetPadProvider. Port 0 slot 0 only; returns false for other ports so they report disconnected.
bool kzPadProvider(int port, int slot, uint8_t *data, size_t size);
// Registered with ps2SetPadRumbleProvider. Publishes DS2 small/large motor levels for the window thread.
void kzPadRumbleProvider(int port, int slot, uint8_t smallMotor, uint8_t largeMotor);

// Mouse motion accumulated since the last call, in counts, sensitivity/invert already applied.
struct KzMouseDelta
{
    float dx = 0.0f;
    float dy = 0.0f;
};
KzMouseDelta kzInputTakeMouseDelta();

// True when the most recent input came from keyboard/mouse rather than a gamepad (pad-only assists are then disabled).
bool kzInputUsingKeyboardMouse();

enum class KzControllerGlyphFamily
{
    Original,
    Xbox,
    Nintendo,
};

// Glyph family for the active gamepad. PlayStation, unknown, and unsupported layouts use the original game atlas.
KzControllerGlyphFamily kzInputControllerGlyphFamily();

// Hold-to-aim support (kz_aim): true while a key/mouse binding to R3 (the game's zoom toggle) or the controller's R3
// is held; with [Input] AimMode=Hold in gameplay they then do not press R3 themselves. kzInputPulseButton presses pad buttons for a
// short time (the aim patch pulses R3 to bring the game's zoom state in line).
bool kzInputZoomHeld();
void kzInputPulseButton(uint16_t padMask, uint32_t milliseconds);

// When the engine aim patch is active, mouse motion goes there; otherwise it is mapped onto the right stick.
void kzInputSetAimPatchActive(bool active);
// Records the first validated local-player controller update for gameplay-relative automation.
void kzInputMarkGameplayStarted();

// Next / previous weapon (bindings NextWeapon / PrevWeapon, or KZ_INPUT_SCRIPT "t:nextweapon" / "t:prevweapon"). Each press
// queues one step; a step the game could not take (a weapon change is still running) stays queued for 0.4 s, then is dropped.
// Peek returns the oldest live step (+1 next, -1 previous, 0 none) without removing it; Pop removes it.
int kzInputPeekWeaponStep();
void kzInputPopWeaponStep();

// Text entry (the game's on-screen keyboard, e.g. the profile name). The game thread calls kzInputSetTextEntryActive()
// every frame the keyboard screen is open; while it is, typing keys are queued as text instead of driving pad buttons.
// kzInputTakeTextKey() pops one key: a printable ASCII character, or KZ_TEXT_ENTER / KZ_TEXT_CANCEL / KZ_TEXT_BACKSPACE.
enum : uint16_t
{
    KZ_TEXT_BACKSPACE = 0x08,
    KZ_TEXT_ENTER = 0x0D,
    KZ_TEXT_CANCEL = 0x1B,
};
void kzInputSetTextEntryActive();
bool kzInputTakeTextKey(uint16_t &key);
// True while the on-screen keyboard is open. Text queued before it opens is discarded when it opens.
bool kzInputTextEntryOpen();
// Queues keys for the open on-screen keyboard as if typed (printable ASCII or the KZ_TEXT_* codes).
void kzInputQueueText(const std::string &text);
// KZ_INPUT_SCRIPT "t:type=abc" queues text at t (automated tests of text entry; "\n" is not available, use t:enter).

// Clock for KZ_INPUT_SCRIPT event times (seconds). Default: wall time. Prefix an event time with `g` to count from
// the first gameplay frame, or `v` to count from the first text-entry Enter.
void kzInputSetScriptClock(double (*clock)());

// Raw Key=Target pairs from killzone.ini [Bindings], or the defaults when the section is missing.
std::vector<std::pair<std::string, std::string>> kzInputBindingPairs(const std::filesystem::path &bindingsIni);

// Current key -> in-game action list (defaults or killzone.ini [Bindings]) for the launcher.
std::vector<std::pair<std::string, std::string>> kzInputDescribeBindings(const std::filesystem::path &bindingsIni);

// Self-test of binding parsing and pad composition (no devices needed). Returns number of failures.
int kzInputSelfTest();
