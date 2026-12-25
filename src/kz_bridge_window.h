#pragma once

// The part of the external renderer's link that lets the player choose one of the two windows. F2 changes to the other one, in
// either window, while a renderer is connected: the window that appears takes the place of the one that goes. The game runs on
// all the time. Its own window is only hidden once the other one can be seen, and it comes back when the renderer ends.

#include "kz_bridge_format.h"

#include <cstdint>

struct SDL_Window;
union SDL_Event;

namespace kz_bridge
{
    class WindowSwitch
    {
    public:
        // What happens to the window; the self-test has its own.
        struct Target
        {
            // `other` is the renderer's window, or 0. The game's own one appears in its place, with the focus, or gives it the
            // focus and goes.
            void (*show)(SDL_Window *window, uint64_t other);
            void (*hide)(SDL_Window *window, uint64_t other);
            // Windows lets no other program bring its window to the front without this.
            void (*allowFocus)(uint32_t process);
        };

        WindowSwitch(); // SDL's windows
        explicit WindowSwitch(const Target &target) : m_target(target) {}

        // `window` is null if it cannot be seen anyway. Then there is nothing to choose.
        void open(Header *header, const Input *input, SDL_Window *window);
        // Whether the event belongs to the key that switches, so the game should not get it. Window thread, like the next one.
        bool take(const SDL_Event &event);
        // What the renderer says about the windows. BothWindows if it has gone.
        void change(View view);

    private:
        Target m_target;
        Header *m_header = nullptr;
        const Input *m_input = nullptr;
        SDL_Window *m_window = nullptr;
        bool m_isHidden = false;
    };

    int windowSelfTest();
}
