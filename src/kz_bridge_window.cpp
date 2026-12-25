#include "kz_bridge_window.h"

#include <SDL3/SDL.h>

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
        constexpr SDL_Scancode kSwitchKey = SDL_SCANCODE_F2;

#ifdef _WIN32
        HWND windowOf(uint64_t handle) { return reinterpret_cast<HWND>(static_cast<uintptr_t>(handle)); }
#endif

        uint64_t handleOf(SDL_Window *window)
        {
#ifdef _WIN32
            void *handle = SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
            return reinterpret_cast<uintptr_t>(handle);
#else
            (void)window;
            return 0;
#endif
        }

#ifdef _WIN32
        // A window that covers the screen keeps doing so.
        void takePlace(SDL_Window *window, HWND other)
        {
            RECT area{};
            POINT corner{};
            if ((SDL_GetWindowFlags(window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED)) || !other || !IsWindowVisible(other) ||
                IsIconic(other) || !GetClientRect(other, &area) || !ClientToScreen(other, &corner) || IsRectEmpty(&area))
                return;
            SDL_SetWindowSize(window, area.right, area.bottom);
            SDL_SetWindowPosition(window, corner.x, corner.y);
            SDL_SyncWindow(window);
        }
#endif

        void showWindow(SDL_Window *window, uint64_t other)
        {
#ifdef _WIN32
            takePlace(window, windowOf(other));
#else
            (void)other;
#endif
            SDL_ShowWindow(window);
            if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED)
                SDL_RestoreWindow(window);
            SDL_RaiseWindow(window);
        }

        void hideWindow(SDL_Window *window, uint64_t other)
        {
#ifdef _WIN32
            // The other window tries this too, but Windows only always allows it to the program in front.
            if (other && GetForegroundWindow() == windowOf(handleOf(window)))
                SetForegroundWindow(windowOf(other));
#else
            (void)other;
#endif
            SDL_HideWindow(window);
        }

        void allowFocus(uint32_t process)
        {
#ifdef _WIN32
            AllowSetForegroundWindow(process);
#else
            (void)process;
#endif
        }
    }

    WindowSwitch::WindowSwitch() : m_target{&showWindow, &hideWindow, &allowFocus} {}

    void WindowSwitch::open(Header *header, const Input *input, SDL_Window *window)
    {
        m_header = header;
        m_input = input;
        m_window = window;
        if (window)
            header->window.store(handleOf(window), std::memory_order_release);
    }

    bool WindowSwitch::take(const SDL_Event &event)
    {
        if ((event.type != SDL_EVENT_KEY_DOWN && event.type != SDL_EVENT_KEY_UP) || event.key.scancode != kSwitchKey || !m_window)
            return false;
        const uint32_t owner = m_input->owner.load(std::memory_order_acquire);
        if (!owner)
            return false;
        // Not before the key is up, so the other window never sees it and does not switch back.
        if (event.type == SDL_EVENT_KEY_UP)
        {
            m_target.allowFocus(owner);
            m_header->view.store(RendererWindow, std::memory_order_release);
        }
        return true;
    }

    void WindowSwitch::change(View view)
    {
        if (!m_window)
            return;
        // The player may have changed their mind in the meantime.
        const bool isWanted = m_header->view.load(std::memory_order_relaxed) == view;
        const uint64_t other = m_input->window.load(std::memory_order_acquire);
        switch (view)
        {
        case RendererWindow:
            if (isWanted && !m_isHidden)
                m_target.hide(m_window, other);
            m_isHidden = m_isHidden || isWanted;
            return;
        case GameWindow:
            m_target.show(m_window, other);
            break;
        case BothWindows:
            if (m_isHidden)
                m_target.show(m_window, 0);
            break;
        }
        m_isHidden = false;
        // Only now, because the renderer's window goes as soon as it sees this.
        m_header->view.store(view, std::memory_order_release);
    }

    int windowSelfTest()
    {
        int failures = 0;
        const auto check = [&](bool condition, const char *label)
        {
            if (!condition)
            {
                std::fprintf(stderr, "[selftest] FAIL: bridge window: %s\n", label);
                ++failures;
            }
        };

        static std::vector<std::string> seen;
        seen.clear();
        const WindowSwitch::Target target{
            [](SDL_Window *, uint64_t other) { seen.push_back("show at " + std::to_string(other)); },
            [](SDL_Window *, uint64_t other) { seen.push_back("hide for " + std::to_string(other)); },
            [](uint32_t process) { seen.push_back("allow " + std::to_string(process)); }};
        const auto header = std::make_unique<Header>();
        const auto input = std::make_unique<Input>();
        const auto expect = [&](const std::vector<std::string> &expected, View view, const char *label)
        {
            check(seen == expected && header->view.load() == view, label);
            seen.clear();
        };
        const auto key = [](SDL_Scancode scancode, bool isDown)
        {
            SDL_Event event{};
            event.type = isDown ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            event.key.scancode = scancode;
            return event;
        };
        const auto press = [&](WindowSwitch &windows)
        {
            const bool isDownTaken = windows.take(key(kSwitchKey, true));
            return windows.take(key(kSwitchKey, false)) && isDownTaken;
        };

        {
            WindowSwitch windows(target);
            windows.open(header.get(), input.get(), nullptr);
            input->owner = 7;
            check(!press(windows), "without a window of its own, the game keeps the key");
            windows.change(GameWindow);
            windows.change(RendererWindow);
            windows.change(BothWindows);
            expect({}, BothWindows, "and nothing happens");
        }

        // Nothing looks at it here.
        const auto window = reinterpret_cast<SDL_Window *>(header.get());
        WindowSwitch windows(target);
        input->owner = 0;
        windows.open(header.get(), input.get(), window);
        check(!press(windows), "without a renderer, the game keeps the key");
        expect({}, BothWindows, "and both windows stay");

        input->owner = 7;
        input->window = 99;
        check(!windows.take(key(SDL_SCANCODE_F3, false)), "other keys are for the game");
        check(windows.take(key(kSwitchKey, true)), "the key is not for the game");
        expect({}, BothWindows, "it does nothing before it is up");
        check(windows.take(key(kSwitchKey, false)), "nor is its end");
        expect({"allow 7"}, RendererWindow, "the renderer is asked first");
        windows.change(RendererWindow);
        windows.change(RendererWindow);
        expect({"hide for 99"}, RendererWindow, "the window goes once the other one is there");
        windows.change(GameWindow);
        expect({"show at 99"}, GameWindow, "and comes back in its place");

        press(windows);
        windows.change(GameWindow);
        windows.change(RendererWindow);
        expect({"allow 7", "show at 99"}, GameWindow, "the last wish counts");

        windows.change(BothWindows);
        expect({}, BothWindows, "without the renderer, a window that is there stays as it is");
        press(windows);
        windows.change(RendererWindow);
        windows.change(BothWindows);
        expect({"allow 7", "hide for 99", "show at 0"}, BothWindows, "and a hidden one comes back");
        return failures;
    }
}
