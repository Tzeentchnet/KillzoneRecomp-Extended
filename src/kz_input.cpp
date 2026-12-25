#include "kz_input.h"

#include "kz_config.h"
#include "kz_gs.h"
#include "kz_timing.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace
{
    // Binding source: a keyboard scancode, a mouse button, or a wheel direction.
    enum class SourceKind
    {
        Key,
        MouseButton,
        WheelUp,
        WheelDown,
    };

    struct Binding
    {
        SourceKind kind = SourceKind::Key;
        int code = 0; // SDL_Scancode or SDL mouse button index
        uint16_t padButton = 0;
        KzVirtualAxis axis = KzVirtualAxis::None;
    };

    struct NamedButton
    {
        const char *name;
        uint16_t mask;
    };
    constexpr NamedButton kButtonNames[] = {
        {"Cross", KZ_PAD_CROSS}, {"Circle", KZ_PAD_CIRCLE}, {"Square", KZ_PAD_SQUARE}, {"Triangle", KZ_PAD_TRIANGLE},
        {"L1", KZ_PAD_L1}, {"R1", KZ_PAD_R1}, {"L2", KZ_PAD_L2}, {"R2", KZ_PAD_R2}, {"L3", KZ_PAD_L3}, {"R3", KZ_PAD_R3},
        {"Start", KZ_PAD_START}, {"Select", KZ_PAD_SELECT}, {"Up", KZ_PAD_UP}, {"Down", KZ_PAD_DOWN},
        {"Left", KZ_PAD_LEFT}, {"Right", KZ_PAD_RIGHT},
    };

    struct NamedAxis
    {
        const char *name;
        KzVirtualAxis axis;
    };
    constexpr NamedAxis kAxisNames[] = {
        {"MoveForward", KzVirtualAxis::MoveForward}, {"MoveBack", KzVirtualAxis::MoveBack},
        {"StrafeLeft", KzVirtualAxis::StrafeLeft}, {"StrafeRight", KzVirtualAxis::StrafeRight},
        {"LookUp", KzVirtualAxis::LookUp}, {"LookDown", KzVirtualAxis::LookDown},
        {"LookLeft", KzVirtualAxis::LookLeft}, {"LookRight", KzVirtualAxis::LookRight},
        {"MenuUp", KzVirtualAxis::MenuUp}, {"MenuDown", KzVirtualAxis::MenuDown},
        {"MenuLeft", KzVirtualAxis::MenuLeft}, {"MenuRight", KzVirtualAxis::MenuRight},
        {"NextWeapon", KzVirtualAxis::NextWeapon}, {"PrevWeapon", KzVirtualAxis::PrevWeapon},
    };

    // PC defaults, derived from the game's own default controller map (profile settings +0xEC, docs/findings.md
    // "Controls"): R1 fire, R2 secondary fire, X action/use, O switch weapon, L1 grenade, square special item,
    // triangle reload, L2 crouch, L3 sprint, R3 zoom mode, Start pause, Select objectives. Killzone has no jump.
    // Every entry is overridable in killzone.ini [Bindings].
    constexpr std::pair<const char *, const char *> kDefaultBindings[] = {
        {"Mouse1", "R1"}, {"Mouse2", "R3"}, {"Mouse3", "R2"}, {"R", "Triangle"}, {"G", "L1"},
        {"E", "Cross"}, {"F", "Cross"}, {"Q", "Circle"}, {"WheelUp", "NextWeapon"}, {"WheelDown", "PrevWeapon"},
        {"C", "L2"}, {"Left Ctrl", "L2"}, {"Left Shift", "L3"}, {"X", "Square"}, {"Mouse4", "Square"},
        {"Space", "Cross"}, {"Return", "Cross"},
        {"W", "MoveForward"}, {"S", "MoveBack"}, {"A", "StrafeLeft"}, {"D", "StrafeRight"},
        {"Up", "LookUp"}, {"Down", "LookDown"}, {"Left", "LookLeft"}, {"Right", "LookRight"},
        // Arrow keys and WASD also press the D-pad in menus: the menus navigate with the D-pad only (measured: a
        // left-stick push did not move the Create Profile selection, D-pad down did). Not in gameplay, where the
        // D-pad is the scope zoom axis (controller map: zoom = axis 105 = D-pad up/down).
        {"Up", "MenuUp"}, {"Down", "MenuDown"}, {"Left", "MenuLeft"}, {"Right", "MenuRight"},
        {"W", "MenuUp"}, {"S", "MenuDown"}, {"A", "MenuLeft"}, {"D", "MenuRight"},
        {"Escape", "Start"}, {"Tab", "Select"}, {"Backspace", "Triangle"},
        {"1", "Up"}, {"2", "Right"}, {"3", "Down"}, {"4", "Left"},
    };

    // [Bindings] Version=<n>. Sections written before a version are upgraded by appending that version's additions.
    // Version 2 added the menu D-pad keys; version 3 made them menu-only (MenuUp ... instead of Up ...); version 4 moved
    // the mouse wheel from the game's weapon button (Circle, forward only) to NextWeapon / PrevWeapon.
    constexpr int kBindingsVersion = 4;
    constexpr std::pair<const char *, const char *> kBindingsV2Additions[] = {
        {"Up", "MenuUp"}, {"Down", "MenuDown"}, {"Left", "MenuLeft"}, {"Right", "MenuRight"},
        {"W", "MenuUp"}, {"S", "MenuDown"}, {"A", "MenuLeft"}, {"D", "MenuRight"},
    };

    constexpr uint64_t kWheelPulseMs = 60; // a wheel notch holds its button this long so the game sees one press
    constexpr uint64_t kRumbleLeaseMs = 500;

    struct RumbleState
    {
        uint8_t smallMotor = 0;
        uint8_t largeMotor = 0;
        uint64_t commandAt = 0;
        uint64_t deadline = 0;
        bool pending = false;
        bool active = false;
        bool errorReported = false;
    };

    struct State
    {
        std::mutex mutex;
        std::vector<Binding> bindings;
        std::array<bool, SDL_SCANCODE_COUNT> keys{};
        std::array<bool, 8> mouseButtons{};
        uint64_t wheelUpUntil = 0;
        uint64_t wheelDownUntil = 0;
        float mouseDx = 0.0f; // raw counts since last take
        float mouseDy = 0.0f;
        bool usingKbm = true; // last device with activity was keyboard/mouse (vs gamepad)
        bool kbmSeen = false; // any keyboard/mouse input has happened yet
        float stickMouseDx = 0.0f; // counts since last pad read (right-stick fallback)
        float stickMouseDy = 0.0f;
        std::array<bool, 2> capturedBy{}; // by KzInputWindow
        bool captured = false; // by any of them
        bool aimPatchActive = false;
        uint64_t gameplayUntil = 0; // SDL ticks: the aim patch ran recently (in gameplay, not paused / in a menu)
        uint16_t pulseMask = 0;     // kzInputPulseButton
        uint64_t pulseUntil = 0;
        // text entry (on-screen keyboard open in the game)
        uint64_t textEntryUntil = 0; // SDL ticks; active while now < this
        std::deque<uint16_t> textQueue;
        // next / previous weapon steps (+1 / -1) with the SDL tick they were pressed at
        std::deque<std::pair<int, uint64_t>> weaponSteps;
        std::array<bool, SDL_SCANCODE_COUNT> consumed{}; // held keys that must not act as pad buttons until released
        SDL_Gamepad *gamepad = nullptr;
        KzControllerGlyphFamily controllerGlyphFamily = KzControllerGlyphFamily::Original;
        RumbleState rumble;
        // latest gamepad snapshot, taken on the window thread
        uint16_t padButtons = 0; // active-high
        // [Input] SprintMode=Toggle (compose): latched sprint button, previous raw state, start of standing still
        bool sprintLatched = false;
        bool sprintWasDown = false;
        uint64_t sprintIdleSince = 0;
        float lx = 0, ly = 0, rx = 0, ry = 0, l2 = 0, r2 = 0;
    };

    KzControllerGlyphFamily controllerGlyphFamily(SDL_GamepadType type)
    {
        switch (type)
        {
        case SDL_GAMEPAD_TYPE_STANDARD:
        case SDL_GAMEPAD_TYPE_XBOX360:
        case SDL_GAMEPAD_TYPE_XBOXONE:
            return KzControllerGlyphFamily::Xbox;
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
            return KzControllerGlyphFamily::Nintendo;
        default:
            return KzControllerGlyphFamily::Original;
        }
    }

    State &state()
    {
        static State s;
        return s;
    }

    using RumbleGamepadFn = decltype(&SDL_RumbleGamepad);
    RumbleGamepadFn g_rumbleGamepad = &SDL_RumbleGamepad;

    struct RumbleTestCapture
    {
        int calls = 0;
        Uint16 lowFrequency = 0;
        Uint16 highFrequency = 0;
        Uint32 durationMs = 0;
    };

    RumbleTestCapture g_rumbleTestCapture;

    bool SDLCALL captureRumbleForTest(SDL_Gamepad *, Uint16 lowFrequency, Uint16 highFrequency, Uint32 durationMs)
    {
        ++g_rumbleTestCapture.calls;
        g_rumbleTestCapture.lowFrequency = lowFrequency;
        g_rumbleTestCapture.highFrequency = highFrequency;
        g_rumbleTestCapture.durationMs = durationMs;
        return true;
    }

    void logRumbleFailureLocked(State &s, const char *action)
    {
        if (s.rumble.errorReported)
            return;
        std::fprintf(stderr, "[kz-input] SDL gamepad rumble %s failed: %s\n", action, SDL_GetError());
        s.rumble.errorReported = true;
    }

    void clearRumbleLocked(State &s)
    {
        s.rumble.smallMotor = 0u;
        s.rumble.largeMotor = 0u;
        s.rumble.commandAt = 0u;
        s.rumble.deadline = 0u;
        s.rumble.pending = false;
        s.rumble.active = false;
    }

    void stopRumbleLocked(State &s)
    {
        const bool active = s.rumble.active;
        clearRumbleLocked(s);
        if (active && s.gamepad && !g_rumbleGamepad(s.gamepad, 0u, 0u, 0u))
            logRumbleFailureLocked(s, "stop");
    }

    void queueRumbleLocked(State &s, uint8_t smallMotor, uint8_t largeMotor, uint64_t now)
    {
        s.rumble.smallMotor = smallMotor != 0u ? 1u : 0u;
        s.rumble.largeMotor = largeMotor;
        s.rumble.commandAt = now;
        s.rumble.pending = true;
    }

    void applyRumbleLocked(State &s, uint64_t now)
    {
        if (!s.rumble.pending)
        {
            if (s.rumble.active && now >= s.rumble.deadline)
                stopRumbleLocked(s);
            return;
        }

        s.rumble.pending = false;
        const uint64_t age = now >= s.rumble.commandAt ? now - s.rumble.commandAt : 0u;
        if (!s.captured || !s.gamepad || age >= kRumbleLeaseMs)
        {
            stopRumbleLocked(s);
            return;
        }
        if (s.rumble.smallMotor == 0u && s.rumble.largeMotor == 0u)
        {
            stopRumbleLocked(s);
            return;
        }

        const Uint16 lowFrequency = static_cast<Uint16>(s.rumble.largeMotor * 257u);
        const Uint16 highFrequency = s.rumble.smallMotor != 0u ? 0xFFFFu : 0u;
        const Uint32 durationMs = static_cast<Uint32>(kRumbleLeaseMs - age);
        if (!g_rumbleGamepad(s.gamepad, lowFrequency, highFrequency, durationMs))
        {
            logRumbleFailureLocked(s, "start");
            clearRumbleLocked(s);
            return;
        }
        s.rumble.active = true;
        s.rumble.deadline = s.rumble.commandAt + kRumbleLeaseMs;
    }

    void setCapturedLocked(State &s, bool captured, KzInputWindow window = KzInputWindow::Own)
    {
        s.capturedBy[static_cast<size_t>(window)] = captured;
        // When the player goes from one window to the other, it can be both for a moment.
        s.captured = s.capturedBy[0] || s.capturedBy[1];
        if (!captured)
        {
            if (!s.captured)
                stopRumbleLocked(s);
            s.keys.fill(false);
            s.mouseButtons.fill(false);
        }
    }

    double (*g_scriptClock)() = nullptr;

    // KZ_INPUT_SCRIPT="t:button[:dur];..." for automated runs: presses `button` (a pad button name, or
    // lx/ly/rx/ry with =value e.g. ly=-1) at t seconds after the first pad read, for dur seconds (default 0.15).
    // Prefix t with `g` to count from the first gameplay frame or `v` to count from the first text-entry Enter.
    // mx/my=counts inject one raw mouse motion (after sensitivity) at t, e.g. "g0.5:mx=400".
    struct ScriptEvent
    {
        double t, dur;
        uint16_t mask;
        int axis; // 0 none, 1 lx, 2 ly, 3 rx, 4 ry, 5 mouse x, 6 mouse y, 7 text
        float value;
        bool fired = false;
        std::string text; // axis 7: keys queued as text entry
        bool afterText = false;
        bool afterGameplay = false;
        bool beforeText = false; // "b<t>": absolute time, dropped once the text entry Enter was handed over
    };

    double g_textEnteredAt = -1.0; // script clock when the first queued Enter was handed to the game
    double g_gameplayStartedAt = -1.0;

    void markGameplayStarted()
    {
        if (g_gameplayStartedAt >= 0.0)
            return;
        g_gameplayStartedAt = g_scriptClock ? g_scriptClock() : SDL_GetTicks() / 1000.0;
        kzGsSetGameplayCaptureOrigin(
            static_cast<uint64_t>(std::llround(g_gameplayStartedAt * kzTimingRate())));
    }

    std::vector<ScriptEvent> &script()
    {
        static std::vector<ScriptEvent> events = []() {
            std::vector<ScriptEvent> out;
            const char *env = std::getenv("KZ_INPUT_SCRIPT");
            if (!env)
                return out;
            std::string all(env);
            size_t pos = 0;
            while (pos < all.size())
            {
                size_t end = all.find(';', pos);
                std::string item = all.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                pos = end == std::string::npos ? all.size() : end + 1;
                const size_t c1 = item.find(':');
                if (c1 == std::string::npos)
                    continue;
                const bool afterText = item[0] == 'v' || item[0] == 'V';
                const bool afterGameplay = item[0] == 'g' || item[0] == 'G';
                const bool beforeText = item[0] == 'b' || item[0] == 'B';
                ScriptEvent ev{
                    std::atof(item.c_str() + (afterText || afterGameplay || beforeText ? 1 : 0)),
                    0.15,
                    0,
                    0,
                    0.0f,
                };
                ev.afterText = afterText;
                ev.afterGameplay = afterGameplay;
                ev.beforeText = beforeText;
                std::string what = item.substr(c1 + 1);
                if (const size_t c2 = what.find(':'); c2 != std::string::npos)
                {
                    ev.dur = std::atof(what.c_str() + c2 + 1);
                    what.resize(c2);
                }
                if (_strnicmp(what.c_str(), "type=", 5) == 0)
                {
                    ev.axis = 7;
                    ev.text = what.substr(5);
                }
                else if (_stricmp(what.c_str(), "zoomkey") == 0)
                    ev.axis = 8; // holds the zoom key (as a key bound to R3 would) for dur seconds
                else if (_stricmp(what.c_str(), "nextweapon") == 0)
                    ev.axis = 9; // one weapon step forward at t
                else if (_stricmp(what.c_str(), "prevweapon") == 0)
                    ev.axis = 10; // one weapon step back at t
                else if (_stricmp(what.c_str(), "textenter") == 0)
                    ev.axis = 7, ev.text = std::string(1, static_cast<char>(KZ_TEXT_ENTER));
                else if (_stricmp(what.c_str(), "textback") == 0)
                    ev.axis = 7, ev.text = std::string(1, static_cast<char>(KZ_TEXT_BACKSPACE));
                else if (_stricmp(what.c_str(), "textcancel") == 0)
                    ev.axis = 7, ev.text = std::string(1, static_cast<char>(KZ_TEXT_CANCEL));
                else if (const size_t eq = what.find('='); eq != std::string::npos)
                {
                    static const char *axes[] = {"", "lx", "ly", "rx", "ry", "mx", "my"};
                    for (int a = 1; a <= 6; ++a)
                        if (_stricmp(what.substr(0, eq).c_str(), axes[a]) == 0)
                            ev.axis = a;
                    ev.value = static_cast<float>(std::atof(what.c_str() + eq + 1));
                }
                else
                    for (const auto &n : kButtonNames)
                        if (_stricmp(n.name, what.c_str()) == 0)
                            ev.mask = n.mask;
                if (ev.mask || ev.axis)
                    out.push_back(ev);
            }
            return out;
        }();
        return events;
    }

    double scriptEventStart(const ScriptEvent &event)
    {
        if (event.afterText)
            return g_textEnteredAt < 0.0 ? 1e30 : g_textEnteredAt + event.t;
        if (event.afterGameplay)
            return g_gameplayStartedAt < 0.0 ? 1e30 : g_gameplayStartedAt + event.t;
        return event.t;
    }

    void applyScript(uint16_t &pressed, float &lx, float &ly, float &rx, float &ry)
    {
        auto &events = script();
        if (events.empty())
            return;
        const double t = g_scriptClock ? g_scriptClock() : SDL_GetTicks() / 1000.0;
        for (const ScriptEvent &e : events)
        {
            const double start = scriptEventStart(e);
            if (t < start || t >= start + e.dur || e.axis > 4 || (e.beforeText && g_textEnteredAt >= 0.0))
                continue;
            pressed |= e.mask;
            float *axis[] = {nullptr, &lx, &ly, &rx, &ry};
            if (e.axis)
                *axis[e.axis] = e.value;
        }
    }

    bool parseSource(const std::string &name, Binding &b)
    {
        if (_strnicmp(name.c_str(), "Mouse", 5) == 0 && name.size() == 6 && name[5] >= '1' && name[5] <= '5')
        {
            // Mouse1 left, Mouse2 right, Mouse3 middle, Mouse4/5 side buttons (SDL numbers middle 2, right 3).
            static constexpr int kSdlButton[6] = {0, SDL_BUTTON_LEFT, SDL_BUTTON_RIGHT, SDL_BUTTON_MIDDLE, SDL_BUTTON_X1, SDL_BUTTON_X2};
            b.kind = SourceKind::MouseButton;
            b.code = kSdlButton[name[5] - '0'];
            return true;
        }
        if (_stricmp(name.c_str(), "WheelUp") == 0)
        {
            b.kind = SourceKind::WheelUp;
            return true;
        }
        if (_stricmp(name.c_str(), "WheelDown") == 0)
        {
            b.kind = SourceKind::WheelDown;
            return true;
        }
        const SDL_Scancode sc = SDL_GetScancodeFromName(name.c_str());
        if (sc == SDL_SCANCODE_UNKNOWN)
            return false;
        b.kind = SourceKind::Key;
        b.code = sc;
        return true;
    }

    bool parseTarget(const std::string &name, Binding &b)
    {
        for (const auto &n : kButtonNames)
            if (_stricmp(n.name, name.c_str()) == 0)
            {
                b.padButton = n.mask;
                return true;
            }
        for (const auto &n : kAxisNames)
            if (_stricmp(n.name, name.c_str()) == 0)
            {
                b.axis = n.axis;
                return true;
            }
        return false;
    }

    std::string trim(std::string s)
    {
        const auto b = s.find_first_not_of(" \t\r");
        const auto e = s.find_last_not_of(" \t\r");
        return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
    }

    std::vector<std::pair<std::string, std::string>> loadBindingPairs(const std::filesystem::path &ini)
    {
        std::vector<std::pair<std::string, std::string>> pairs;
        std::ifstream in(ini);
        bool inSection = false, any = false;
        int version = 1;
        std::vector<size_t> pendingUpgrade;
        std::string line;
        while (in && std::getline(in, line))
        {
            line = trim(line);
            if (line.empty() || line[0] == ';')
                continue;
            if (line.front() == '[')
            {
                inSection = _stricmp(line.c_str(), "[Bindings]") == 0;
                continue;
            }
            const auto eq = line.find('=');
            if (inSection && eq != std::string::npos)
            {
                std::string key = trim(line.substr(0, eq));
                if (_stricmp(key.c_str(), "Version") == 0)
                {
                    version = std::atoi(line.c_str() + eq + 1);
                    continue;
                }
                pairs.emplace_back(std::move(key), trim(line.substr(eq + 1)));
                any = true;
                pendingUpgrade.push_back(pairs.size() - 1);
            }
        }
        if (!any)
            for (const auto &[k, v] : kDefaultBindings)
                pairs.emplace_back(k, v);
        else if (version < 2)
            for (const auto &[k, v] : kBindingsV2Additions)
                pairs.emplace_back(k, v);
        else if (version < 3)
        {
            // Version 2 files bound W/A/S/D and the arrows straight to the D-pad.
            for (size_t i : pendingUpgrade)
                for (const auto &[k, v] : kBindingsV2Additions)
                    if (_stricmp(pairs[i].first.c_str(), k) == 0 && _stricmp(pairs[i].second.c_str(), v + 4) == 0)
                        pairs[i].second = v;
        }
        if (any && version < 4)
        {
            // The old defaults sent both wheel directions to the weapon button; now the wheel steps through the weapons.
            for (size_t i : pendingUpgrade)
                if (_stricmp(pairs[i].second.c_str(), "Circle") == 0)
                {
                    if (_stricmp(pairs[i].first.c_str(), "WheelUp") == 0)
                        pairs[i].second = "NextWeapon";
                    else if (_stricmp(pairs[i].first.c_str(), "WheelDown") == 0)
                        pairs[i].second = "PrevWeapon";
                }
        }
        return pairs;
    }

    std::vector<Binding> loadBindings(const std::filesystem::path &ini)
    {
        const auto pairs = loadBindingPairs(ini);
        std::vector<Binding> out;
        for (const auto &[src, dst] : pairs)
        {
            Binding b;
            if (parseSource(src, b) && parseTarget(dst, b))
                out.push_back(b);
            else
                SDL_Log("[kz-input] ignoring binding '%s=%s'", src.c_str(), dst.c_str());
        }
        return out;
    }

    bool sourceActive(const State &s, const Binding &b, uint64_t now)
    {
        switch (b.kind)
        {
        case SourceKind::Key: return b.code > 0 && b.code < SDL_SCANCODE_COUNT && s.keys[b.code] && !s.consumed[b.code];
        case SourceKind::MouseButton: return b.code > 0 && b.code < static_cast<int>(s.mouseButtons.size()) && s.mouseButtons[b.code];
        case SourceKind::WheelUp: return now < s.wheelUpUntil;
        case SourceKind::WheelDown: return now < s.wheelDownUntil;
        }
        return false;
    }

    // A key press while the game's on-screen keyboard is open -> text key (0 = not a text key). Killzone's name entry
    // accepts letters, digits, space, '-', '_' and '.'.
    uint16_t textKey(SDL_Scancode sc, SDL_Keymod mod)
    {
        const bool shift = (mod & SDL_KMOD_SHIFT) != 0;
        const bool upper = shift != ((mod & SDL_KMOD_CAPS) != 0);
        if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z)
            return static_cast<uint16_t>((upper ? 'A' : 'a') + (sc - SDL_SCANCODE_A));
        if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9)
            return static_cast<uint16_t>('1' + (sc - SDL_SCANCODE_1));
        if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_9)
            return static_cast<uint16_t>('1' + (sc - SDL_SCANCODE_KP_1));
        switch (sc)
        {
        case SDL_SCANCODE_0:
        case SDL_SCANCODE_KP_0: return '0';
        case SDL_SCANCODE_SPACE: return ' ';
        case SDL_SCANCODE_MINUS: return shift ? '_' : '-';
        case SDL_SCANCODE_PERIOD:
        case SDL_SCANCODE_KP_PERIOD: return '.';
        case SDL_SCANCODE_RETURN:
        case SDL_SCANCODE_KP_ENTER: return KZ_TEXT_ENTER;
        case SDL_SCANCODE_ESCAPE: return KZ_TEXT_CANCEL;
        case SDL_SCANCODE_BACKSPACE: return KZ_TEXT_BACKSPACE;
        default: return 0;
        }
    }

    uint8_t toStickByte(float v)
    {
        v = std::clamp(v, -1.0f, 1.0f);
        return static_cast<uint8_t>(std::lround(127.5f + v * 127.5f));
    }

    // One stick from a modern controller to the range of a DualShock 2. The dead zone is radial (an axis-wise dead zone
    // also slowed diagonals). Modern sticks report a circle, so a full diagonal is only 0.71 per axis; a DualShock 2 reaches
    // nearly full on both axes in the corners, and Killzone cubes the stick value, so a diagonal walked or turned at about
    // a third of full speed (GitHub issue #11). Scaling by `range` (default 1.33, PCSX2's recommendation for modern pads)
    // and clamping each axis gives the PS2 pad's square-ish range; straight pushes are unchanged (clamped at 1).
    void stickToPs2(float x, float y, float dz, float range, float &ox, float &oy)
    {
        const float m = std::sqrt(x * x + y * y);
        if (m <= dz || m <= 0.0f)
        {
            ox = oy = 0.0f;
            return;
        }
        const float k = std::min(1.0f, (m - dz) / (1.0f - dz)) / m * range;
        ox = std::clamp(x * k, -1.0f, 1.0f);
        oy = std::clamp(y * k, -1.0f, 1.0f);
    }

    // A press of a source (key down, mouse button down, wheel notch): queue a weapon step for every NextWeapon / PrevWeapon
    // binding on it. Caller holds the mutex.
    void queueWeaponSteps(State &s, SourceKind kind, int code)
    {
        const uint64_t now = SDL_GetTicks();
        for (const Binding &b : s.bindings)
        {
            if (b.kind != kind || (kind != SourceKind::WheelUp && kind != SourceKind::WheelDown && b.code != code))
                continue;
            if (b.axis != KzVirtualAxis::NextWeapon && b.axis != KzVirtualAxis::PrevWeapon)
                continue;
            if (s.weaponSteps.size() < 4)
                s.weaponSteps.emplace_back(b.axis == KzVirtualAxis::NextWeapon ? 1 : -1, now);
        }
    }

    constexpr uint64_t kWeaponStepLifeMs = 400;

    // Script steps (KZ_INPUT_SCRIPT nextweapon / prevweapon) join the queue once their time has come. Caller holds the mutex.
    void queueScriptWeaponSteps(State &s)
    {
        auto &events = script();
        if (events.empty())
            return;
        const double t = g_scriptClock ? g_scriptClock() : SDL_GetTicks() / 1000.0;
        for (ScriptEvent &e : events)
            if ((e.axis == 9 || e.axis == 10) && !e.fired && t >= e.t)
            {
                e.fired = true;
                s.weaponSteps.emplace_back(e.axis == 9 ? 1 : -1, SDL_GetTicks());
            }
    }

    // Compose the 32-byte DualShock 2 reply from current state. Caller holds the mutex.
    void compose(State &s, uint8_t *data, uint64_t now)
    {
        uint16_t pressed = s.padButtons;
        float mx = 0, my = 0, lx = 0, ly = 0;
        uint16_t menuPad = 0;
        // Hold to aim (gameplay only): kz_aim drives R3 from kzInputZoomHeld(), for a key/mouse binding and for the
        // controller's own R3 alike, so neither presses R3 itself.
        const bool holdAimNow = kzConfig().holdAim && s.aimPatchActive && now < s.gameplayUntil;
        if (holdAimNow)
            pressed &= static_cast<uint16_t>(~KZ_PAD_R3);
        for (const Binding &b : s.bindings)
        {
            if (!sourceActive(s, b, now))
                continue;
            if (b.padButton == KZ_PAD_R3 && holdAimNow)
                continue;
            pressed |= b.padButton;
            switch (b.axis)
            {
            case KzVirtualAxis::MoveForward: ly -= 1; break;
            case KzVirtualAxis::MoveBack: ly += 1; break;
            case KzVirtualAxis::StrafeLeft: lx -= 1; break;
            case KzVirtualAxis::StrafeRight: lx += 1; break;
            case KzVirtualAxis::LookUp: my -= 1; break;
            case KzVirtualAxis::LookDown: my += 1; break;
            case KzVirtualAxis::LookLeft: mx -= 1; break;
            case KzVirtualAxis::LookRight: mx += 1; break;
            case KzVirtualAxis::MenuUp: menuPad |= KZ_PAD_UP; break;
            case KzVirtualAxis::MenuDown: menuPad |= KZ_PAD_DOWN; break;
            case KzVirtualAxis::MenuLeft: menuPad |= KZ_PAD_LEFT; break;
            case KzVirtualAxis::MenuRight: menuPad |= KZ_PAD_RIGHT; break;
            default: break;
            }
        }
        if (!s.aimPatchActive || now >= s.gameplayUntil)
            pressed |= menuPad;
        if (now < s.pulseUntil)
            pressed |= s.pulseMask;
        const KzConfig &config = kzConfig();
        float gamepadLx = 0.0f, gamepadLy = 0.0f, gamepadRx = 0.0f, gamepadRy = 0.0f;
        stickToPs2(s.lx, s.ly, config.stickDeadzone, config.stickRange, gamepadLx, gamepadLy);
        stickToPs2(s.rx, s.ry, config.stickDeadzone, config.stickRange, gamepadRx, gamepadRy);
        lx += gamepadLx;
        ly += gamepadLy;
        float rx = gamepadRx + mx;
        float ry = gamepadRy + my;
        if (!s.aimPatchActive)
        {
            // Fallback until the engine aim patch is active: mouse counts per pad read -> right stick deflection.
            constexpr float kCountsForFullDeflection = 12.0f;
            rx += s.stickMouseDx / kCountsForFullDeflection;
            ry += s.stickMouseDy / kCountsForFullDeflection;
        }
        s.stickMouseDx = s.stickMouseDy = 0.0f;
        applyScript(pressed, lx, ly, rx, ry);
        // Toggle sprint is gameplay-only; menus continue to see the raw L3 button.
        if (config.toggleSprint && s.aimPatchActive && now < s.gameplayUntil)
        {
            const bool down = (pressed & KZ_PAD_L3) != 0;
            if (down && !s.sprintWasDown)
                s.sprintLatched = !s.sprintLatched;
            s.sprintWasDown = down;
            if (std::fabs(lx) > 0.5f || std::fabs(ly) > 0.5f)
                s.sprintIdleSince = 0;
            else if (s.sprintIdleSince == 0)
                s.sprintIdleSince = now;
            if (s.sprintLatched && s.sprintIdleSince != 0 && now - s.sprintIdleSince > 300)
                s.sprintLatched = false;
            if (s.sprintLatched)
                pressed |= KZ_PAD_L3;
            else
                pressed &= static_cast<uint16_t>(~KZ_PAD_L3);
        }
        else
        {
            s.sprintLatched = false;
            s.sprintWasDown = false;
            s.sprintIdleSince = 0;
        }
        if (s.r2 > 0.5f) pressed |= KZ_PAD_R2;
        if (s.l2 > 0.5f) pressed |= KZ_PAD_L2;
        kzGsRecordFireButtonValue((pressed & KZ_PAD_R1) != 0u ? 1.0f : 0.0f);

        std::memset(data, 0, 32);
        data[0] = 0x00;
        data[1] = 0x73; // analog mode
        const uint16_t activeLow = static_cast<uint16_t>(~pressed);
        data[2] = static_cast<uint8_t>(activeLow & 0xFF);
        data[3] = static_cast<uint8_t>(activeLow >> 8);
        data[4] = toStickByte(rx);
        data[5] = toStickByte(ry);
        data[6] = toStickByte(lx);
        data[7] = toStickByte(ly);
        // DualShock 2 pressure bytes (used when the game switches the pad to pressure mode): right, left, up, down,
        // triangle, circle, cross, square, L1, R1, L2, R2.
        static constexpr uint16_t kPressureOrder[12] = {KZ_PAD_RIGHT, KZ_PAD_LEFT, KZ_PAD_UP, KZ_PAD_DOWN,
                                                        KZ_PAD_TRIANGLE, KZ_PAD_CIRCLE, KZ_PAD_CROSS, KZ_PAD_SQUARE,
                                                        KZ_PAD_L1, KZ_PAD_R1, KZ_PAD_L2, KZ_PAD_R2};
        for (int i = 0; i < 12; ++i)
            data[8 + i] = (pressed & kPressureOrder[i]) ? 0xFF : 0x00;
    }
}

void kzInputInit(const std::filesystem::path &bindingsIni)
{
    SDL_InitSubSystem(SDL_INIT_GAMEPAD | SDL_INIT_EVENTS);
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.bindings = loadBindings(bindingsIni);
    s.sprintLatched = false;
    s.sprintWasDown = false;
    s.sprintIdleSince = 0;
    if (std::getenv("KZ_INPUT_SCRIPT"))
        std::printf("[kz-input] loaded %zu scripted event(s)\n", script().size());
}

void kzInputShutdown()
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    stopRumbleLocked(s);
    if (s.gamepad)
        SDL_CloseGamepad(s.gamepad);
    s.gamepad = nullptr;
    s.controllerGlyphFamily = KzControllerGlyphFamily::Original;
}

void kzInputSetCaptured(bool captured, KzInputWindow window)
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    setCapturedLocked(s, captured, window);
}

void kzInputSetTextEntryActive()
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    const uint64_t now = SDL_GetTicks();
    if (now >= s.textEntryUntil)
    {
        // Just opened: keys still held from the menu (e.g. Return that selected "new profile") must not type or press.
        for (size_t i = 0; i < s.keys.size(); ++i)
            s.consumed[i] = s.keys[i];
        s.textQueue.clear();
    }
    s.textEntryUntil = now + 250;
}

bool kzInputTextEntryOpen()
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return SDL_GetTicks() < s.textEntryUntil;
}

void kzInputQueueText(const std::string &text)
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    for (char c : text)
        s.textQueue.push_back(static_cast<uint8_t>(c));
}

bool kzInputTakeTextKey(uint16_t &key)
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!script().empty())
    {
        const double t = g_scriptClock ? g_scriptClock() : SDL_GetTicks() / 1000.0;
        for (ScriptEvent &e : script())
            if (e.axis == 7 && !e.fired && t >= scriptEventStart(e))
            {
                e.fired = true;
                for (char c : e.text)
                    s.textQueue.push_back(static_cast<uint8_t>(c));
            }
    }
    if (s.textQueue.empty())
        return false;
    key = s.textQueue.front();
    if (key == KZ_TEXT_ENTER && g_textEnteredAt < 0.0)
        g_textEnteredAt = g_scriptClock ? g_scriptClock() : SDL_GetTicks() / 1000.0;
    s.textQueue.pop_front();
    return true;
}

void kzInputSetAimPatchActive(bool active)
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.aimPatchActive = active;
    if (active)
    {
        markGameplayStarted();
        s.gameplayUntil = SDL_GetTicks() + 250; // called every gameplay frame by the aim patch
    }
}

void kzInputMarkGameplayStarted()
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    markGameplayStarted();
}

bool kzInputZoomHeld()
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    const uint64_t now = SDL_GetTicks();
    if (s.padButtons & KZ_PAD_R3)
        return true; // the controller's zoom button (R3, the game's default)
    for (const Binding &b : s.bindings)
        if (b.padButton == KZ_PAD_R3 && sourceActive(s, b, now))
            return true;
    if (!script().empty())
    {
        const double t = g_scriptClock ? g_scriptClock() : SDL_GetTicks() / 1000.0;
        for (const ScriptEvent &e : script())
        {
            const double start = scriptEventStart(e);
            if (e.axis == 8 && t >= start && t < start + e.dur)
                return true;
        }
    }
    return false;
}

int kzInputPeekWeaponStep()
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    queueScriptWeaponSteps(s);
    const uint64_t now = SDL_GetTicks();
    while (!s.weaponSteps.empty() && now - s.weaponSteps.front().second > kWeaponStepLifeMs)
        s.weaponSteps.pop_front();
    return s.weaponSteps.empty() ? 0 : s.weaponSteps.front().first;
}

void kzInputPopWeaponStep()
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.weaponSteps.empty())
        s.weaponSteps.pop_front();
}

void kzInputPulseButton(uint16_t padMask, uint32_t milliseconds)
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.pulseMask = padMask;
    s.pulseUntil = SDL_GetTicks() + milliseconds;
}

void kzInputOnEvent(const SDL_Event &e)
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    switch (e.type)
    {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        if (e.key.scancode < SDL_SCANCODE_COUNT)
        {
            const bool down = e.type == SDL_EVENT_KEY_DOWN;
            s.keys[e.key.scancode] = down;
            if (!down)
                s.consumed[e.key.scancode] = false;
            else if (SDL_GetTicks() < s.textEntryUntil)
            {
                if (const uint16_t k = textKey(e.key.scancode, e.key.mod))
                {
                    s.textQueue.push_back(k); // key repeat events are queued too
                    s.consumed[e.key.scancode] = true;
                }
            }
            else if (!e.key.repeat)
                queueWeaponSteps(s, SourceKind::Key, e.key.scancode);
        }
        s.usingKbm = true;
        s.kbmSeen = true;
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (e.button.button < s.mouseButtons.size())
            s.mouseButtons[e.button.button] = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
            queueWeaponSteps(s, SourceKind::MouseButton, e.button.button);
        s.usingKbm = true;
        s.kbmSeen = true;
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        if (e.wheel.y > 0)
        {
            s.wheelUpUntil = SDL_GetTicks() + kWheelPulseMs;
            queueWeaponSteps(s, SourceKind::WheelUp, 0);
        }
        else if (e.wheel.y < 0)
        {
            s.wheelDownUntil = SDL_GetTicks() + kWheelPulseMs;
            queueWeaponSteps(s, SourceKind::WheelDown, 0);
        }
        break;
    case SDL_EVENT_MOUSE_MOTION:
        if (s.captured)
        {
            const KzConfig &cfg = kzConfig();
            const float dx = e.motion.xrel * cfg.mouseSensitivity;
            const float dy = e.motion.yrel * cfg.mouseSensitivity * (cfg.invertY ? -1.0f : 1.0f);
            s.mouseDx += dx;
            s.mouseDy += dy;
            s.stickMouseDx += dx;
            s.stickMouseDy += dy;
            s.usingKbm = true;
            s.kbmSeen = true;
        }
        break;
    case SDL_EVENT_GAMEPAD_ADDED:
        if (!s.gamepad)
        {
            s.gamepad = SDL_OpenGamepad(e.gdevice.which);
            clearRumbleLocked(s);
            s.rumble.errorReported = false;
            s.controllerGlyphFamily = s.gamepad ?
                controllerGlyphFamily(SDL_GetGamepadType(s.gamepad)) : KzControllerGlyphFamily::Original;
            if (s.gamepad && !s.kbmSeen)
                s.usingKbm = false; // controller-only player: start with controller prompts
        }
        break;
    case SDL_EVENT_GAMEPAD_REMOVED:
        if (s.gamepad && SDL_GetGamepadID(s.gamepad) == e.gdevice.which)
        {
            stopRumbleLocked(s);
            SDL_CloseGamepad(s.gamepad);
            s.gamepad = nullptr;
            s.controllerGlyphFamily = KzControllerGlyphFamily::Original;
        }
        break;
    default:
        break;
    }
}

void kzInputPoll()
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    applyRumbleLocked(s, SDL_GetTicks());
    s.padButtons = 0;
    s.lx = s.ly = s.rx = s.ry = s.l2 = s.r2 = 0.0f;
    SDL_Gamepad *g = s.gamepad;
    if (!g)
        return;
    struct Map
    {
        SDL_GamepadButton b;
        uint16_t mask;
    };
    static constexpr Map kMap[] = {
        {SDL_GAMEPAD_BUTTON_SOUTH, KZ_PAD_CROSS}, {SDL_GAMEPAD_BUTTON_EAST, KZ_PAD_CIRCLE},
        {SDL_GAMEPAD_BUTTON_WEST, KZ_PAD_SQUARE}, {SDL_GAMEPAD_BUTTON_NORTH, KZ_PAD_TRIANGLE},
        {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, KZ_PAD_L1}, {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, KZ_PAD_R1},
        {SDL_GAMEPAD_BUTTON_LEFT_STICK, KZ_PAD_L3}, {SDL_GAMEPAD_BUTTON_RIGHT_STICK, KZ_PAD_R3},
        {SDL_GAMEPAD_BUTTON_START, KZ_PAD_START}, {SDL_GAMEPAD_BUTTON_BACK, KZ_PAD_SELECT},
        {SDL_GAMEPAD_BUTTON_DPAD_UP, KZ_PAD_UP}, {SDL_GAMEPAD_BUTTON_DPAD_DOWN, KZ_PAD_DOWN},
        {SDL_GAMEPAD_BUTTON_DPAD_LEFT, KZ_PAD_LEFT}, {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, KZ_PAD_RIGHT},
    };
    for (const Map &m : kMap)
        if (SDL_GetGamepadButton(g, m.b))
            s.padButtons |= m.mask;
    auto axis = [g](SDL_GamepadAxis a) { return SDL_GetGamepadAxis(g, a) / 32767.0f; };
    s.lx = axis(SDL_GAMEPAD_AXIS_LEFTX);
    s.ly = axis(SDL_GAMEPAD_AXIS_LEFTY);
    s.rx = axis(SDL_GAMEPAD_AXIS_RIGHTX);
    s.ry = axis(SDL_GAMEPAD_AXIS_RIGHTY);
    s.l2 = axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
    s.r2 = axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
    if (s.padButtons || std::fabs(s.rx) > 0.3f || std::fabs(s.ry) > 0.3f || std::fabs(s.lx) > 0.3f || std::fabs(s.ly) > 0.3f)
        s.usingKbm = false;
}

bool kzInputUsingKeyboardMouse()
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.usingKbm;
}

KzControllerGlyphFamily kzInputControllerGlyphFamily()
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.controllerGlyphFamily;
}

bool kzPadProvider(int port, int slot, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;
    if (port != 0 || slot != 0)
    {
        // Only player 1 is mapped; other ports read as an idle pad (no buttons, sticks centered).
        std::memset(data, 0, 32);
        data[1] = 0x73;
        data[2] = data[3] = 0xFF;
        data[4] = data[5] = data[6] = data[7] = 0x80;
        return true;
    }

    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    compose(s, data, SDL_GetTicks());
    return true;
}

void kzPadRumbleProvider(int port, int slot, uint8_t smallMotor, uint8_t largeMotor)
{
    if (port != 0 || slot != 0)
        return;

    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.captured || !s.gamepad)
        return;
    queueRumbleLocked(s, smallMotor, largeMotor, SDL_GetTicks());
}

KzMouseDelta kzInputTakeMouseDelta()
{
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    KzMouseDelta d{s.mouseDx, s.mouseDy};
    s.mouseDx = s.mouseDy = 0.0f;
    if (!script().empty())
    {
        const KzConfig &cfg = kzConfig();
        const double t = g_scriptClock ? g_scriptClock() : SDL_GetTicks() / 1000.0;
        for (ScriptEvent &e : script())
            if ((e.axis == 5 || e.axis == 6) && !e.fired && t >= scriptEventStart(e))
            {
                e.fired = true;
                (e.axis == 5 ? d.dx : d.dy) += e.value * cfg.mouseSensitivity * (e.axis == 6 && cfg.invertY ? -1.0f : 1.0f);
            }
    }
    return d;
}

int kzInputSelfTest()
{
    int failures = 0;
    auto check = [&](bool ok, const char *what) {
        if (!ok)
        {
            SDL_Log("[kz-input selftest] FAIL: %s", what);
            ++failures;
        }
    };
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    const auto saved = s.bindings;
    KzConfig &config = kzConfig();
    const bool savedToggleSprint = config.toggleSprint;
    const float savedStickDeadzone = config.stickDeadzone;
    const float savedStickRange = config.stickRange;
    config.toggleSprint = false;
    config.stickDeadzone = 0.15f;
    config.stickRange = 1.33f;
    float stickX = 0.0f, stickY = 0.0f;
    stickToPs2(0.0f, 0.0f, 0.15f, 1.33f, stickX, stickY);
    check(stickX == 0.0f && stickY == 0.0f, "stick range: center");
    stickToPs2(0.15f, 0.0f, 0.15f, 1.33f, stickX, stickY);
    check(stickX == 0.0f && stickY == 0.0f, "stick range: dead-zone boundary");
    stickToPs2(1.0f, 0.0f, 0.15f, 1.33f, stickX, stickY);
    check(stickX == 1.0f && stickY == 0.0f, "stick range: cardinal");
    constexpr float kDiagonal = 0.70710678f;
    stickToPs2(kDiagonal, kDiagonal, 0.15f, 1.33f, stickX, stickY);
    check(std::fabs(stickX - 0.94045f) < 0.001f && std::fabs(stickY - 0.94045f) < 0.001f,
          "stick range: circular diagonal expansion");
    stickToPs2(1.0f, 1.0f, 0.15f, 1.5f, stickX, stickY);
    check(stickX == 1.0f && stickY == 1.0f, "stick range: per-axis clamp");
    check(controllerGlyphFamily(SDL_GAMEPAD_TYPE_STANDARD) == KzControllerGlyphFamily::Xbox &&
              controllerGlyphFamily(SDL_GAMEPAD_TYPE_XBOX360) == KzControllerGlyphFamily::Xbox &&
              controllerGlyphFamily(SDL_GAMEPAD_TYPE_XBOXONE) == KzControllerGlyphFamily::Xbox,
          "controller glyph family: standard and Xbox");
    check(controllerGlyphFamily(SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO) == KzControllerGlyphFamily::Nintendo &&
              controllerGlyphFamily(SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR) ==
                  KzControllerGlyphFamily::Nintendo,
          "controller glyph family: Nintendo");
    check(controllerGlyphFamily(SDL_GAMEPAD_TYPE_UNKNOWN) == KzControllerGlyphFamily::Original &&
              controllerGlyphFamily(SDL_GAMEPAD_TYPE_PS5) == KzControllerGlyphFamily::Original &&
              controllerGlyphFamily(SDL_GAMEPAD_TYPE_GAMECUBE) == KzControllerGlyphFamily::Original,
          "controller glyph family: safe original fallback");

    SDL_Gamepad *const savedGamepad = s.gamepad;
    const bool savedCaptured = s.captured;
    const RumbleState savedRumble = s.rumble;
    const RumbleGamepadFn savedRumbleGamepad = g_rumbleGamepad;
    s.gamepad = reinterpret_cast<SDL_Gamepad *>(uintptr_t{1});
    s.captured = true;
    s.rumble = {};
    g_rumbleTestCapture = {};
    g_rumbleGamepad = &captureRumbleForTest;
    queueRumbleLocked(s, 1u, 0x80u, 1000u);
    applyRumbleLocked(s, 1000u);
    check(g_rumbleTestCapture.calls == 1 &&
              g_rumbleTestCapture.lowFrequency == 0x8080u &&
              g_rumbleTestCapture.highFrequency == 0xFFFFu &&
              g_rumbleTestCapture.durationMs == kRumbleLeaseMs,
          "rumble: DS2 motor mapping and bounded lease");
    applyRumbleLocked(s, 1499u);
    check(g_rumbleTestCapture.calls == 1 && s.rumble.active, "rumble: remains active before lease expiry");
    applyRumbleLocked(s, 1500u);
    check(g_rumbleTestCapture.calls == 2 &&
              g_rumbleTestCapture.lowFrequency == 0u &&
              g_rumbleTestCapture.highFrequency == 0u &&
              g_rumbleTestCapture.durationMs == 0u &&
              !s.rumble.active,
          "rumble: stale command stops at lease expiry");
    queueRumbleLocked(s, 1u, 0x40u, 2000u);
    applyRumbleLocked(s, 2000u);
    setCapturedLocked(s, false);
    check(g_rumbleTestCapture.calls == 4 &&
              g_rumbleTestCapture.lowFrequency == 0u &&
              g_rumbleTestCapture.highFrequency == 0u &&
              !s.rumble.active && !s.rumble.pending,
          "rumble: focus loss stops and clears output");
    s.captured = true;
    queueRumbleLocked(s, 1u, 0x20u, 3000u);
    applyRumbleLocked(s, 3500u);
    check(g_rumbleTestCapture.calls == 4 && !s.rumble.active && !s.rumble.pending,
          "rumble: already-stale commands are discarded");
    setCapturedLocked(s, true, KzInputWindow::Renderer);
    setCapturedLocked(s, false, KzInputWindow::Own); // Windows tells the window that loses the focus last
    check(s.captured, "focus: the renderer's window keeps it");
    setCapturedLocked(s, true, KzInputWindow::Own);
    s.keys[SDL_SCANCODE_W] = true;
    setCapturedLocked(s, false, KzInputWindow::Renderer);
    check(s.captured && !s.keys[SDL_SCANCODE_W], "focus: back to the game's window, with nothing held down");
    setCapturedLocked(s, false, KzInputWindow::Own);
    check(!s.captured, "focus: neither window");
    g_rumbleGamepad = savedRumbleGamepad;
    s.gamepad = savedGamepad;
    s.captured = savedCaptured;
    s.rumble = savedRumble;

    s.bindings.clear();
    for (const auto &[k, v] : kDefaultBindings)
    {
        Binding b;
        const bool ok = parseSource(k, b) && parseTarget(v, b);
        check(ok, k);
        if (ok)
            s.bindings.push_back(b);
    }
    s.keys.fill(false);
    s.mouseButtons.fill(false);
    s.padButtons = 0;
    s.lx = s.ly = s.rx = s.ry = s.l2 = s.r2 = 0;
    s.aimPatchActive = true;
    uint8_t d[32];
    compose(s, d, 0);
    check(d[1] == 0x73 && d[2] == 0xFF && d[3] == 0xFF, "idle: analog mode, no buttons");
    check(d[4] == 0x80 && d[5] == 0x80 && d[6] == 0x80 && d[7] == 0x80, "idle: sticks centered");
    s.keys[SDL_SCANCODE_W] = true;
    s.keys[SDL_SCANCODE_D] = true;
    s.mouseButtons[SDL_BUTTON_LEFT] = true;
    compose(s, d, 0);
    check(d[7] == 0x00, "W: left stick full up");
    check(d[6] == 0xFF, "D: left stick full right");
    const uint16_t pressed = static_cast<uint16_t>(~(d[2] | (d[3] << 8)));
    check((pressed & KZ_PAD_R1) != 0, "Mouse1 -> R1");
    s.wheelUpUntil = 100;
    compose(s, d, 50);
    check((static_cast<uint16_t>(~(d[2] | (d[3] << 8))) & KZ_PAD_CIRCLE) == 0, "WheelUp is not the weapon button");
    check(d[17] == 0xFF, "R1 pressure byte");
    queueWeaponSteps(s, SourceKind::WheelUp, 0);
    queueWeaponSteps(s, SourceKind::WheelDown, 0);
    check(s.weaponSteps.size() == 2 && s.weaponSteps[0].first == 1 && s.weaponSteps[1].first == -1,
          "wheel up / down -> next / previous weapon step");
    s.weaponSteps.clear();
    s.keys.fill(false);
    s.mouseButtons.fill(false);
    s.keys[SDL_SCANCODE_UP] = true;
    compose(s, d, 300);
    check((static_cast<uint16_t>(~(d[2] | (d[3] << 8))) & KZ_PAD_UP) != 0, "Up arrow -> D-pad up (menus)");
    check(d[5] == 0x00, "Up arrow -> right stick up (look)");
    s.consumed[SDL_SCANCODE_UP] = true;
    compose(s, d, 300);
    check((static_cast<uint16_t>(~(d[2] | (d[3] << 8))) & KZ_PAD_UP) == 0, "key consumed by text entry is not a pad button");
    const double savedGameplayStartedAt = g_gameplayStartedAt;
    g_gameplayStartedAt = 12.0;
    ScriptEvent gameplayEvent{2.5, 0.15, KZ_PAD_START, 0, 0.0f};
    gameplayEvent.afterGameplay = true;
    check(scriptEventStart(gameplayEvent) == 14.5, "gameplay-relative script event");
    g_gameplayStartedAt = savedGameplayStartedAt;
    s.consumed.fill(false);
    s.keys.fill(false);
    s.wheelUpUntil = 0;

    config.toggleSprint = true;
    s.aimPatchActive = true;
    s.gameplayUntil = 2000;
    s.sprintLatched = false;
    s.sprintWasDown = false;
    s.sprintIdleSince = 0;
    s.padButtons = KZ_PAD_L3;
    s.lx = 0.0f;
    s.ly = -1.0f;
    compose(s, d, 100);
    check((static_cast<uint16_t>(~(d[2] | (d[3] << 8))) & KZ_PAD_L3) != 0,
          "toggle sprint: first press latches");
    s.padButtons = 0;
    compose(s, d, 120);
    check((static_cast<uint16_t>(~(d[2] | (d[3] << 8))) & KZ_PAD_L3) != 0,
          "toggle sprint: release stays latched");
    s.padButtons = KZ_PAD_L3;
    compose(s, d, 140);
    check((static_cast<uint16_t>(~(d[2] | (d[3] << 8))) & KZ_PAD_L3) == 0,
          "toggle sprint: second press releases");
    s.padButtons = 0;
    compose(s, d, 160);
    s.padButtons = KZ_PAD_L3;
    compose(s, d, 200);
    s.padButtons = 0;
    compose(s, d, 210);
    s.lx = s.ly = 0.0f;
    compose(s, d, 220);
    compose(s, d, 521);
    check((static_cast<uint16_t>(~(d[2] | (d[3] << 8))) & KZ_PAD_L3) == 0,
          "toggle sprint: idle release");

    s.sprintLatched = true;
    s.sprintWasDown = true;
    s.sprintIdleSince = 42;
    s.aimPatchActive = false;
    s.padButtons = KZ_PAD_L3;
    compose(s, d, 600);
    check((static_cast<uint16_t>(~(d[2] | (d[3] << 8))) & KZ_PAD_L3) != 0
              && !s.sprintLatched && !s.sprintWasDown && s.sprintIdleSince == 0,
          "toggle sprint: menus use raw button and reset state");

    config.toggleSprint = false;
    s.aimPatchActive = true;
    s.gameplayUntil = 1000;
    s.padButtons = KZ_PAD_L3;
    compose(s, d, 700);
    const bool disabledDown =
        (static_cast<uint16_t>(~(d[2] | (d[3] << 8))) & KZ_PAD_L3) != 0;
    s.padButtons = 0;
    compose(s, d, 710);
    const bool disabledUp =
        (static_cast<uint16_t>(~(d[2] | (d[3] << 8))) & KZ_PAD_L3) == 0;
    check(disabledDown && disabledUp, "toggle sprint: disabled preserves hold behavior");

    config.toggleSprint = savedToggleSprint;
    config.stickDeadzone = savedStickDeadzone;
    config.stickRange = savedStickRange;
    s.padButtons = 0;
    s.lx = s.ly = s.rx = s.ry = 0.0f;
    s.sprintLatched = false;
    s.sprintWasDown = false;
    s.sprintIdleSince = 0;
    s.bindings = saved;
    return failures;
}

void kzInputSetScriptClock(double (*clock)())
{
    g_scriptClock = clock;
}

std::vector<std::pair<std::string, std::string>> kzInputBindingPairs(const std::filesystem::path &bindingsIni);

std::vector<std::pair<std::string, std::string>> kzInputDescribeBindings(const std::filesystem::path &bindingsIni)
{
    // In-game meaning of each pad target under Killzone's default controller map.
    static const std::pair<const char *, const char *> kMeaning[] = {
        {"MoveForward", "Move forward"}, {"MoveBack", "Move back"}, {"StrafeLeft", "Strafe left"},
        {"StrafeRight", "Strafe right"}, {"LookUp", "Look up"}, {"LookDown", "Look down"}, {"LookLeft", "Look left"},
        {"LookRight", "Look right"}, {"R1", "Fire"}, {"R2", "Secondary fire"}, {"Cross", "Use / confirm"},
        {"Circle", "Switch weapon"}, {"NextWeapon", "Next weapon"}, {"PrevWeapon", "Previous weapon"}, {"L1", "Throw grenade"}, {"Square", "Special item"}, {"Triangle", "Reload / back"},
        {"L2", "Crouch"}, {"L3", "Sprint"}, {"R3", "Zoom"}, {"Start", "Pause"}, {"Select", "Objectives"},
        {"Up", "D-pad up"}, {"Down", "D-pad down"}, {"Left", "D-pad left"}, {"Right", "D-pad right"},
        {"MenuUp", "Menu up"}, {"MenuDown", "Menu down"}, {"MenuLeft", "Menu left"}, {"MenuRight", "Menu right"},
    };
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto &[src, dst] : kzInputBindingPairs(bindingsIni))
    {
        std::string meaning = dst;
        for (const auto &[pad, text] : kMeaning)
            if (_stricmp(pad, dst.c_str()) == 0)
                meaning = text;
        out.emplace_back(src, meaning);
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> kzInputBindingPairs(const std::filesystem::path &bindingsIni)
{
    return loadBindingPairs(bindingsIni);
}
