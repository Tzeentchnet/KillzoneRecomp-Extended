#pragma once

// The part of the external renderer's link that leads back to the game: what the player does in the other program's window.
// Keys, mouse buttons, the wheel and mouse motion go to kz_input as if the game's own window had received them, so the
// bindings and settings apply. Controllers are still read here; while the player uses the other window, they work without
// the focus of the game's own one.

#include "kz_bridge_format.h"

#include <cstdint>

union SDL_Event;

namespace kz_bridge
{
    class InputReader
    {
    public:
        // Where the input goes; the self-test has its own.
        struct Target
        {
            void (*capture)(bool isCaptured); // false also lets go of everything that is held down
            void (*event)(const SDL_Event &event);
            void (*view)(View view); // BothWindows if the other program comes or goes
        };

        explicit InputReader(const Target &target) : m_target(target) {}
        ~InputReader();
        InputReader(const InputReader &) = delete;
        InputReader &operator=(const InputReader &) = delete;

        void open(Input *input) { m_input = input; }
        // Window thread, about once per millisecond.
        void poll();

    private:
        void changeOwner(uint32_t owner);
        bool ownerHasEnded() const;
        void setFocus(bool isFocused);
        void handle(const InputEvent &event);

        Target m_target;
        Input *m_input = nullptr;
        uint32_t m_owner = 0;
        void *m_process = nullptr; // handle of the owner, null if it cannot be watched
        uint32_t m_polls = 0;
        bool m_isFocused = false;
    };

    int inputSelfTest();
}
