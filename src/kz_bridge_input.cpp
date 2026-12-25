#include "kz_bridge_input.h"

#include <SDL3/SDL.h>

#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace kz_bridge
{
    namespace
    {
        constexpr uint32_t kPollsPerCheck = 128; // how often to look whether the owner still runs

        // False if the event makes no sense. SDL's scancodes are the USB HID usages of the keyboard page.
        bool toSdl(const InputEvent &event, SDL_Event &out)
        {
            out = {};
            const bool isDown = (event.flags & InputDown) != 0;
            switch (event.kind)
            {
            case KeyInput:
                if (event.code == 0 || event.code >= SDL_SCANCODE_COUNT)
                    return false;
                out.type = isDown ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
                out.key.scancode = static_cast<SDL_Scancode>(event.code);
                out.key.mod = (event.flags & InputShifted) != 0 ? SDL_KMOD_LSHIFT : SDL_KMOD_NONE;
                out.key.down = isDown;
                out.key.repeat = (event.flags & InputRepeat) != 0;
                return true;
            case ButtonInput:
            {
                static constexpr Uint8 kButtons[] = {0, SDL_BUTTON_LEFT, SDL_BUTTON_RIGHT, SDL_BUTTON_MIDDLE, SDL_BUTTON_X1,
                                                     SDL_BUTTON_X2};
                if (event.code == 0 || event.code >= SDL_arraysize(kButtons))
                    return false;
                out.type = isDown ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
                out.button.button = kButtons[event.code];
                out.button.down = isDown;
                return true;
            }
            case WheelInput:
                if (!std::isfinite(event.y))
                    return false;
                out.type = SDL_EVENT_MOUSE_WHEEL;
                out.wheel.y = event.y;
                return true;
            case MotionInput:
                if (!std::isfinite(event.x) || !std::isfinite(event.y))
                    return false;
                out.type = SDL_EVENT_MOUSE_MOTION;
                out.motion.xrel = event.x;
                out.motion.yrel = event.y;
                return true;
            default:
                return false;
            }
        }
    }

    InputReader::~InputReader()
    {
#ifdef _WIN32
        if (m_process)
            CloseHandle(m_process);
#endif
    }

    void InputReader::poll()
    {
        if (!m_input)
            return;
        const uint32_t owner = m_input->owner.load(std::memory_order_acquire);
        if (owner != m_owner)
            changeOwner(owner);
        else if (owner && ++m_polls % kPollsPerCheck == 0 && ownerHasEnded())
        {
            // It could not say goodbye. Another program may take its place now.
            uint32_t expected = owner;
            m_input->owner.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
            changeOwner(0);
        }
        const uint64_t written = m_input->written.load(std::memory_order_acquire);
        uint64_t read = m_input->read.load(std::memory_order_relaxed);
        if (written - read > kMaxInput)
            read = written; // the other program has not kept to the rules
        for (; read != written; ++read)
            handle(m_input->events[read % kMaxInput]);
        m_input->read.store(read, std::memory_order_release);
    }

    void InputReader::changeOwner(uint32_t owner)
    {
        setFocus(false);
        m_target.view(BothWindows);
        m_owner = owner;
        m_polls = 0;
#ifdef _WIN32
        if (m_process)
            CloseHandle(m_process);
        m_process = owner ? OpenProcess(SYNCHRONIZE, FALSE, owner) : nullptr;
#endif
    }

    bool InputReader::ownerHasEnded() const
    {
#ifdef _WIN32
        return m_process && WaitForSingleObject(m_process, 0) == WAIT_OBJECT_0;
#else
        return false;
#endif
    }

    void InputReader::setFocus(bool isFocused)
    {
        // Also when it only says so again: the other program does that after it had to leave something out.
        if (m_isFocused)
            m_target.capture(false);
        if (isFocused)
            m_target.capture(true);
        m_isFocused = isFocused;
    }

    void InputReader::handle(const InputEvent &event)
    {
        if (event.kind == FocusInput)
        {
            setFocus(event.code != 0);
            return;
        }
        if (event.kind == ViewInput)
        {
            if (event.code == GameWindow || event.code == RendererWindow)
                m_target.view(static_cast<View>(event.code));
            return;
        }
        SDL_Event converted;
        if (m_isFocused && toSdl(event, converted))
            m_target.event(converted);
    }

    int inputSelfTest()
    {
        int failures = 0;
        const auto check = [&](bool condition, const char *label)
        {
            if (!condition)
            {
                std::fprintf(stderr, "[selftest] FAIL: bridge input: %s\n", label);
                ++failures;
            }
        };

        static std::vector<std::string> seen;
        seen.clear();
        const InputReader::Target target{
            [](bool isCaptured) { seen.push_back(isCaptured ? "capture" : "release"); },
            [](const SDL_Event &e)
            {
                char text[64] = "?";
                if (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP)
                    std::snprintf(text, sizeof(text), "%s %s%s%s", SDL_GetScancodeName(e.key.scancode), e.key.down ? "down" : "up",
                                  e.key.repeat ? " again" : "", (e.key.mod & SDL_KMOD_SHIFT) ? " shifted" : "");
                else if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP)
                    std::snprintf(text, sizeof(text), "button %d %s", e.button.button, e.button.down ? "down" : "up");
                else if (e.type == SDL_EVENT_MOUSE_WHEEL)
                    std::snprintf(text, sizeof(text), "wheel %g", e.wheel.y);
                else if (e.type == SDL_EVENT_MOUSE_MOTION)
                    std::snprintf(text, sizeof(text), "motion %g %g", e.motion.xrel, e.motion.yrel);
                seen.push_back(text);
            },
            [](View view) { seen.push_back("view " + std::to_string(view)); }};
        const auto input = std::make_unique<Input>();
        const auto send = [&](uint32_t kind, uint32_t code, uint32_t flags = 0, float x = 0.0f, float y = 0.0f)
        {
            const uint64_t number = input->written.load();
            input->events[number % kMaxInput] = {kind, code, flags, x, y, 0, 0};
            input->written.store(number + 1);
        };
        const auto expect = [&](const std::vector<std::string> &expected, const char *label)
        {
            check(seen == expected && input->read.load() == input->written.load(), label);
            seen.clear();
        };
#ifdef _WIN32
        const uint32_t self = GetCurrentProcessId();
#else
        const uint32_t self = 1;
#endif
        {
            InputReader reader(target);
            reader.poll();
            reader.open(input.get());
            reader.poll();
            expect({}, "nothing happens on its own");

            input->owner = self;
            send(KeyInput, SDL_SCANCODE_W, InputDown);
            reader.poll();
            expect({"view 0"}, "input without the focus is ignored");

            send(ViewInput, GameWindow);
            send(ViewInput, RendererWindow);
            send(ViewInput, BothWindows);
            send(ViewInput, 3);
            reader.poll();
            expect({"view 1", "view 2"}, "the windows can change without it");

            // The queue starts over in the middle of this.
            input->written = input->read = 3 * uint64_t{kMaxInput} - 4;
            send(FocusInput, 1);
            send(KeyInput, SDL_SCANCODE_W, InputDown);
            send(KeyInput, SDL_SCANCODE_W, InputDown | InputRepeat | InputShifted);
            send(KeyInput, SDL_SCANCODE_W);
            send(ButtonInput, 2, InputDown);
            send(ButtonInput, 5);
            send(WheelInput, 0, 0, 0.0f, -1.0f);
            send(MotionInput, 0, 0, 12.0f, -3.0f);
            reader.poll();
            expect({"capture", "W down", "W down again shifted", "W up", "button 3 down", "button 5 up", "wheel -1", "motion 12 -3"},
                   "events arrive in order");

            send(KeyInput, 0, InputDown);
            send(KeyInput, SDL_SCANCODE_COUNT, InputDown);
            send(ButtonInput, 6, InputDown);
            send(MotionInput, 0, 0, NAN, 0.0f);
            send(WheelInput, 0, 0, 0.0f, INFINITY);
            send(77, 1, InputDown);
            input->written += kMaxInput + 1;
            reader.poll();
            expect({}, "nonsense is ignored");
            send(KeyInput, SDL_SCANCODE_KP_ENTER, InputDown);
            send(MotionInput, 0, 0, NAN, 0.0f);
            send(FocusInput, 1);
            send(FocusInput, 0);
            send(FocusInput, 0);
            reader.poll();
            expect({"Keypad Enter down", "release", "capture", "release"}, "everything is let go with the focus");

            send(FocusInput, 1);
            reader.poll();
            for (uint32_t i = 0; i < 2 * kPollsPerCheck; ++i)
                reader.poll();
            check(input->owner == self, "a running owner stays");
            input->owner = 0;
            reader.poll();
            expect({"capture", "release", "view 0"}, "an owner that leaves takes the focus with it");
        }
#ifdef _WIN32
        // A program that ends without a word.
        STARTUPINFOA startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        char command[] = "cmd.exe /c exit";
        if (CreateProcessA(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup,
                           &process))
        {
            InputReader reader(target);
            reader.open(input.get());
            input->owner = process.dwProcessId;
            send(FocusInput, 1);
            reader.poll();
            expect({"view 0", "capture"}, "another program takes over");
            TerminateProcess(process.hProcess, 0);
            WaitForSingleObject(process.hProcess, 5000);
            for (uint32_t i = 0; i < kPollsPerCheck; ++i)
                reader.poll();
            expect({"release", "view 0"}, "an owner that ended is noticed");
            check(input->owner == 0, "and the next one can start");
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
        }
        else
            check(false, "a program can be started");
#endif
        return failures;
    }
}
