#pragma once

// Link to an external renderer that draws the game's world itself. KZ_BRIDGE=1 publishes a snapshot of every frame in
// shared memory: camera, fog, open stream files, moving lights, the drawn meshes, and every object of the level, also
// those out of view, with its meshes and the pose of its bones (kz_bridge_format.h). Meshes are named by their place on
// the disc. Any other value of KZ_BRIDGE is used as the name of the memory, so that several games can run side by side.
// The hooks only read, and nothing is hooked or allocated while KZ_BRIDGE is unset. What the player does in the renderer's
// window comes back the same way (kz_bridge_input.h), and F2 switches between that window and the game's own one
// (kz_bridge_window.h). Windows and the US disc only.

class PS2Runtime;
struct SDL_Window;
union SDL_Event;

// After loadELF. Install it before the hooks that change the camera or the fog (kz_post.cpp, kz_widescreen.cpp): they then
// run first, and the bridge sees the values that the picture is drawn with. `window` is null if it cannot be seen.
void kzBridgeInstall(PS2Runtime &runtime, SDL_Window *window);
// Whether the event was for the bridge, so the game should not get it. Window thread.
bool kzBridgeTakeEvent(const SDL_Event &event);
// Takes the input from the renderer's window. Window thread, next to kzInputPoll().
void kzBridgePollInput();
int kzBridgeSelfTest();
