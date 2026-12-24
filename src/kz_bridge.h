#pragma once

// Link to an external renderer that draws the game's world itself. KZ_BRIDGE=1 publishes a snapshot of every frame in
// shared memory: camera, fog, open stream files and the drawn meshes with their place on the disc (kz_bridge_format.h).
// Any other value of KZ_BRIDGE is used as the name of the memory, so that several games can run side by side. The hooks
// only read, and nothing is hooked or allocated while KZ_BRIDGE is unset. Windows and the US disc only.

class PS2Runtime;

// After loadELF. Install it before the hooks that change the camera or the fog (kz_post.cpp, kz_widescreen.cpp): they then
// run first, and the bridge sees the values that the picture is drawn with.
void kzBridgeInstall(PS2Runtime &runtime);
int kzBridgeSelfTest();
