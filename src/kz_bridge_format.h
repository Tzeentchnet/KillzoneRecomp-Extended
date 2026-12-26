#pragma once

// Layout of the shared memory that kz_bridge.cpp writes for an external renderer. Both sides are little-endian and use
// the natural alignment of every field. Any change here needs a new kVersion: a reader refuses versions it does not know,
// and compares the sizes in the header with its own.
//
// The memory holds one Header, kSlots Snapshots, the TextureRing and the Input. A snapshot describes one frame that the game built. It
// is written when that frame is sent to the GS, into slot (sequence % kSlots), so the reader always has at least one frame's
// time to copy the newest one:
//   writer: lock = 2 * sequence - 1, contents, lock = 2 * sequence, Header::latest = sequence
//   reader: s = latest; the copy of slot (s % kSlots) is valid if lock was 2 * s before and after copying.
// Input goes the other way. It is the only part that the reader writes.

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace kz_bridge
{
    inline constexpr uint32_t kMagic = 0x52425A4Bu; // "KZBR"
    inline constexpr uint32_t kVersion = 9;
    inline constexpr uint32_t kSlots = 3;
    inline constexpr uint32_t kMaxFiles = 128;
    inline constexpr uint32_t kFileNameSize = 96;
    inline constexpr uint32_t kMaxDraws = 4096;
    inline constexpr uint32_t kMaxObjects = 4096;
    inline constexpr uint32_t kMaxParts = 8192;
    inline constexpr uint32_t kMaxBones = 16384;
    inline constexpr uint32_t kMaxLights = 256;
    inline constexpr uint32_t kMaxShapes = 2048;
    inline constexpr uint32_t kMaxLayers = 4096;
    inline constexpr uint32_t kMaxTextures = 512;
    inline constexpr uint32_t kMaxVertices = 65536;
    inline constexpr uint32_t kMaxEffects = 8;
    inline constexpr uint32_t kTextureBytes = 16u << 20;
    inline constexpr uint32_t kMaxInput = 1024;
    inline constexpr uint32_t kNone = 0xFFFFFFFFu;
    inline constexpr uint32_t kCaptured = 0xFFFFFFFEu;

    // Which of the two windows the player sees: the game's own one, or that of the other program.
    enum View : uint32_t
    {
        BothWindows = 0, // until the player chooses one
        GameWindow = 1,
        RendererWindow = 2,
    };

    struct Header
    {
        uint32_t magic;
        uint32_t version;
        uint32_t headerSize;
        uint32_t snapshotSize;
        uint32_t slots;
        uint32_t processId;
        std::atomic<uint32_t> running; // 1 until the game process closes the bridge
        uint32_t textureBytes;         // size of TextureRing::bytes
        std::atomic<uint64_t> latest; // sequence of the newest snapshot, 0 before the first one
        std::atomic<uint64_t> window; // handle of the game's own window, 0 if it cannot be seen
        std::atomic<uint32_t> view;   // a View: the window that the player wants. The renderer follows it with its own one
        uint32_t reserved;
        uint64_t reserved2;
    };

    enum SnapshotFlags : uint32_t
    {
        HasCamera = 1u << 0, // the 3D world was drawn; camera is set
        HasFog = 1u << 1,    // fog is set (it may still say "off")
        SplitScreen = 1u << 2, // the world was drawn from more than one camera; camera, fog and draws are the first one's
        HasWeapon = 1u << 3,   // the first-person weapon was drawn; weapon is set
        HasModels = 1u << 4,   // no world, but a menu shows 3D models: draws and shapes have them, and camera is set (object 0)
    };

    // Game axes: +Y forward and +Z up at zero rotation. Metres and degrees.
    struct Camera
    {
        uint32_t object; // address of the camera object: another one means another camera
        float position[3];
        float right[3];
        float forward[3];
        float up[3];
        float nearPlane;
        float farPlane;
        float verticalFov;
        float aspect; // of the picture as shown, not of its pixels
    };

    struct Fog
    {
        uint32_t on;
        float start;
        float end;
        float startDensity;
        float endDensity;
        uint32_t colour; // blue, green, red, alpha from the low byte
    };

    // The first-person weapon is drawn over the world, from the same place but with another lens.
    struct Weapon
    {
        float nearPlane;
        float verticalFov;
    };

    enum MeshKind : uint32_t
    {
        StaticMesh = 0,
        SkinnedMesh = 1,
    };

    enum MeshFlags : uint16_t
    {
        WithWeapon = 1u << 0, // of a drawn mesh: it was drawn through the lens of the first-person weapon, such as its muzzle flash
        BlankFace = 1u << 1,  // of a part: a face that can have expressions, but without one. When the game draws the character, it draws a
                              // shape with normals in its place
        OnScreen = 1u << 2,   // of a drawn mesh: it is flat on the screen, such as the scope of a rifle, and not in the world
    };

    // A mesh resource in the world: one that was drawn, or a part of an object. (file, offset) is where its packets start
    // in that CoreStream on the disc. In a Core file (see Snapshot::files), offset is the mesh's object ID instead.
    struct Mesh
    {
        uint32_t kind;
        uint32_t file; // index into Snapshot::files, or kNone if the game has no record of the resource
        uint32_t offset;
        uint32_t resource;  // address of the resource, for diagnostics
        uint32_t firstBone; // range in Snapshot::bones, only for skinned meshes
        uint32_t boneCount;
        uint32_t part;    // of a drawn mesh: the index in Snapshot::parts of what it shows, at any level of detail, or kNone
        uint16_t flags;
        // The game makes it from the materials. Among meshes that it does not sort by distance, it draws those with a lower
        // number first, and with the same number those whose resource comes first in memory.
        uint16_t sortKey;
        // Object to world, rows as in the game's memory. With OnScreen, it is object to screen: x goes from -1 (left) to 1 (right),
        // z from -1 (bottom) to 1 (top), and y is the depth.
        float matrix[16];
    };

    // Takes a point from a bone's space to the object's: x * rows[0] + y * rows[1] + z * rows[2] + rows[3].
    struct Bone
    {
        float rows[4][3];
    };

    enum ObjectKind : uint32_t
    {
        StaticObject = 0,
        AnimatedObject = 1, // moves its bones, such as a door
        ActorObject = 2,    // characters, vehicles, turrets
        BodyObject = 3,     // of a dead character
        DestructibleObject = 4,
        PickupObject = 5,
        ProjectileObject = 6,
        SensorObject = 7,
        PhysicsObject = 8,
        WeaponObject = 9, // in first person, with the arms; see Weapon
    };

    enum ObjectFlags : uint32_t
    {
        OwnBody = 1u << 0,   // the player, whose body the game leaves out of the picture in first person
        HasMiddle = 1u << 1, // Object::middle is set
    };

    // Something that the game draws whenever it is in view. Its parts have the highest level of detail.
    struct Object
    {
        uint32_t address; // the same for as long as the object exists; the game may use it for another one later
        uint32_t kind;
        uint32_t flags;
        uint32_t firstPart; // range in Snapshot::parts
        uint32_t partCount;
        float middle[3]; // of the box around it in the world, in its current pose; there the game looks up its light
    };

    // A light that comes and goes, such as a muzzle flash.
    struct Light
    {
        uint32_t address;
        float position[3];
        float range;
        float intensity;
        uint32_t colour; // blue, green, red, alpha from the low byte
    };

    enum ShapePass : uint32_t
    {
        WorldShape = 0,  // positions are in the world, seen through the camera
        WeaponShape = 1, // the same, but seen through the lens of the first-person weapon
        ScreenShape = 2, // positions are on the screen: x from -1 (left) to 1 (right), y from -1 (bottom) to 1 (top)
    };

    enum ShapeFlags : uint32_t
    {
        LineShape = 1u << 0,     // every two vertices are a line; otherwise every three are a triangle
        ColouredShape = 1u << 1, // the vertices have colours of their own
        NormalShape = 1u << 2,   // the vertices have normals
        DecalShape = 1u << 3,    // lies on a surface; its depth, from -1 to 1, is 1/16383 closer to the camera, so that it is in front
    };

    // Something that the game makes out of a few triangles each frame: particles, coronas, decals, and all of the HUD, menus
    // and text. The game draws the shapes in this order, and the layers of each one over each other.
    struct Shape
    {
        uint32_t pass;
        uint32_t flags;
        uint32_t firstVertex; // range in Snapshot::vertices
        uint32_t vertexCount;
        uint32_t firstLayer; // range in Snapshot::layers
        uint32_t layerCount;
        uint32_t drawsBefore; // how many of Snapshot::draws the game drew before it
        float scissor[4];     // for ScreenShape, the part of the screen that it can cover: left, bottom, right, top
    };

    struct Vertex
    {
        float position[3];
        float uv[4];       // two sets
        int16_t normal[4]; // 32767 is 1.0, and the fourth one means nothing; zero without NormalShape
        uint8_t colour[4]; // red, green, blue, alpha; 128 is 1.0
    };

    // How the GS draws a layer. The numbers are those that the game's own materials use.
    struct Layer
    {
        uint32_t texture; // index into Snapshot::textures, or kNone, or kCaptured for the picture that Snapshot::captures counts
        uint8_t operation;
        uint8_t culling;
        uint8_t depthTest;
        uint8_t writesDepth;
        uint8_t framebuffer;
        uint8_t alphaTest;
        uint8_t alphaReference; // the game halves it for the GS, where 128 is 1.0
        uint8_t clampU;
        uint8_t clampV;
        uint8_t filter;
        uint8_t lighting;
        uint8_t alphaSource;
        uint8_t alpha; // 255 is 1.0
        uint8_t fade;
        uint8_t coordinates;
        uint8_t ignoresFog;
        uint8_t litFromBothSides;
        uint8_t hasTransform;
        uint8_t invertedAlpha; // only for operations 6 and 17: the texture's alpha is already how much the layer leaves of what is below
        uint8_t reserved;
        float fadeDistances[4];
        float transform[6];
    };

    // Pixels and palette are in the ring at `start`, as the game's memory has them: in the order in which the console's
    // memory swizzles them, and palettes of 256 colours with entries 8-15 and 16-23 of every 32 swapped. The palette follows
    // right after the pixels. The picture of a movie is not like that: its columns are put together, and its alpha is 255, which
    // the console uses for it instead of the 128 in memory.
    struct Texture
    {
        uint64_t start;  // counted from the first byte that was ever written
        uint32_t id;     // never the same for different contents
        uint32_t width;
        uint32_t height;
        uint32_t bits;    // per pixel: 4 and 8 with a palette, 24 and 32 without
        uint32_t size;    // of the pixels, in bytes
        uint32_t colours; // in the palette, four bytes each: red, green, blue, alpha
    };

    // A byte that was written as number n is at bytes[n % kTextureBytes].
    //   writer: end = the end of what comes next, then the bytes, then a snapshot that mentions them
    //   reader: a copy that starts at n is valid if end <= n + kTextureBytes after copying.
    // A texture that is still in use is written again before that can happen, with the same id.
    struct TextureRing
    {
        std::atomic<uint64_t> end;
        uint64_t reserved[7];
        uint8_t bytes[kTextureBytes];
    };

    enum InputKind : uint32_t
    {
        FocusInput = 0,  // code 1: the player now uses the other program's window; 0: no longer. Nothing is held down after either
        KeyInput = 1,    // code: the key as a USB HID usage of the keyboard page, so its place on the keyboard
        ButtonInput = 2, // code: 1 left, 2 right, 3 middle, 4 and 5 at the side
        WheelInput = 3,  // y: notches, positive away from the player
        MotionInput = 4, // x to the right and y towards the player, in counts of the mouse
        ViewInput = 5,   // code GameWindow: the player wants the game's own window; RendererWindow: the other one can be seen
                         // now, as Header::view says, so the game's own one can go
    };

    enum InputFlags : uint32_t
    {
        InputDown = 1u << 0,    // for keys and buttons: pressed, not released
        InputRepeat = 1u << 1,  // the key was already down
        InputShifted = 1u << 2, // the key types its other character, such as a capital letter
    };

    struct InputEvent
    {
        uint32_t kind;
        uint32_t code;
        uint32_t flags;
        float x;
        float y;
        uint32_t reserved;
        uint64_t time; // when it was sent, on the clock of Snapshot::sentAt
    };

    // What the player does in the other program's window. One program at a time sends it: the one that has changed `owner` from
    // 0 to its process ID. It sets that back to 0 when it is done; if it cannot, the game does.
    //   owner: events[written % kMaxInput] = event, ++written; only while written - read < kMaxInput
    //   game:  takes events[read % kMaxInput], ++read; until read == written
    struct Input
    {
        std::atomic<uint32_t> owner;
        uint32_t reserved;
        std::atomic<uint64_t> written;
        std::atomic<uint64_t> read;
        std::atomic<uint64_t> window; // handle of the owner's window, or 0
        uint64_t reserved2[4];
        InputEvent events[kMaxInput];
    };

    enum EffectKind : uint32_t
    {
        GlowEffect = 0,  // the picture's alpha looks up colours in the palette; blurred, they are added to the picture
        GradeEffect = 1, // brightness looks up a colour in the palette, whose alpha says how much of the picture it replaces (128 is all)
        HeatEffect = 2,  // like GlowEffect, but with the brightness that the picture had before the last GradeEffect
        FrameBlendEffect = 3, // `strength` of the previous picture is mixed in
        LensBlurEffect = 4,   // the picture is blurred, as if through a wet lens
        BlurEffect = 5,       // a blurred copy of the picture, four times smaller in both directions, covers `strength` of it
    };

    // Something that changes everything that was drawn before it.
    struct Effect
    {
        uint32_t kind;
        uint32_t shapesBefore; // how many of Snapshot::shapes the game drew before it
        uint32_t drawsBefore;
        float strength;
        uint32_t steps; // of a BlurEffect: how often each pixel of the copy is mixed with its neighbours
        uint8_t palette[256][4]; // red, green, blue, alpha
    };

    struct Snapshot
    {
        std::atomic<uint64_t> lock;
        uint64_t sequence;
        // Nanoseconds of the monotonic clock (QueryPerformanceCounter on Windows)
        uint64_t builtAt; // the frame was complete
        uint64_t sentAt;  // it was sent to the GS
        uint64_t gsFrame; // GS vsyncs so far, the "_f" number in KZ_SHOT_DIR file names
        uint32_t vsync;   // the game's vblank counter
        uint32_t flags;
        float gameSeconds; // engine clock
        uint32_t dropped;  // things that did not fit into the lists below
        Camera camera;
        Fog fog;
        Weapon weapon;
        uint32_t fileCount;
        uint32_t drawCount;
        uint32_t objectCount;
        uint32_t partCount;
        uint32_t boneCount;
        uint32_t lightCount;
        uint32_t shapeCount;
        uint32_t layerCount;
        uint32_t textureCount;
        uint32_t vertexCount;
        uint32_t effectCount;
        // How often the game has kept a picture so far, to show it behind a dialog. When this changes, the game has just kept
        // the picture of the last snapshot before this one, at half its size and a little blurred.
        uint32_t captures;
        uint32_t reserved;
        // With HasModels: the light on all of them, from the sides -X, +X, -Y, +Y, -Z and +Z. Blue, green, red, alpha; 255 is 1.
        uint8_t modelLight[6][4];
        // The streams that the game has open, e.g. cache:Lumps/Level.7.1.beachhead.CoreStream, zero-terminated. In menus outside a
        // level, the Core files with meshes that have no stream follow, e.g. cache:Lumps/MenuScript.FrontEnd.core. Those are listed
        // as soon as the game has loaded them, before it shows a model from them.
        char files[kMaxFiles][kFileNameSize];
        // Only as many as counted above are written.
        Mesh draws[kMaxDraws]; // what the game has drawn, in this order
        Object objects[kMaxObjects];
        Mesh parts[kMaxParts];
        Bone bones[kMaxBones];
        Light lights[kMaxLights];
        Shape shapes[kMaxShapes];
        Layer layers[kMaxLayers];
        Texture textures[kMaxTextures];
        Vertex vertices[kMaxVertices];
        Effect effects[kMaxEffects];
    };

    static_assert(std::atomic<uint32_t>::is_always_lock_free && std::atomic<uint64_t>::is_always_lock_free);
    static_assert(sizeof(Header) == 64 && offsetof(Header, latest) == 32 && offsetof(Header, view) == 48);
    static_assert(sizeof(Camera) == 68 && sizeof(Fog) == 24 && sizeof(Weapon) == 8);
    static_assert(sizeof(Mesh) == 96 && sizeof(Bone) == 48 && sizeof(Object) == 32 && sizeof(Light) == 28);
    static_assert(sizeof(Shape) == 44 && sizeof(Vertex) == 40 && sizeof(Layer) == 64 && sizeof(Texture) == 32 &&
                  sizeof(Effect) == 1044);
    static_assert(offsetof(Snapshot, camera) == 56 && offsetof(Snapshot, fog) == 124 && offsetof(Snapshot, weapon) == 148);
    static_assert(offsetof(Snapshot, fileCount) == 156 && offsetof(Snapshot, modelLight) == 208 &&
                  offsetof(Snapshot, files) == 232);
    static_assert(offsetof(Snapshot, draws) == 232 + kMaxFiles * kFileNameSize);
    static_assert(offsetof(Snapshot, objects) == offsetof(Snapshot, draws) + kMaxDraws * sizeof(Mesh));
    static_assert(offsetof(Snapshot, parts) == offsetof(Snapshot, objects) + kMaxObjects * sizeof(Object));
    static_assert(offsetof(Snapshot, bones) == offsetof(Snapshot, parts) + kMaxParts * sizeof(Mesh));
    static_assert(offsetof(Snapshot, lights) == offsetof(Snapshot, bones) + kMaxBones * sizeof(Bone));
    static_assert(offsetof(Snapshot, shapes) == offsetof(Snapshot, lights) + kMaxLights * sizeof(Light));
    static_assert(offsetof(Snapshot, layers) == offsetof(Snapshot, shapes) + kMaxShapes * sizeof(Shape));
    static_assert(offsetof(Snapshot, textures) == offsetof(Snapshot, layers) + kMaxLayers * sizeof(Layer));
    static_assert(offsetof(Snapshot, vertices) == offsetof(Snapshot, textures) + kMaxTextures * sizeof(Texture));
    static_assert(offsetof(Snapshot, effects) == offsetof(Snapshot, vertices) + kMaxVertices * sizeof(Vertex));
    static_assert(sizeof(Snapshot) == offsetof(Snapshot, effects) + kMaxEffects * sizeof(Effect));
    static_assert(offsetof(TextureRing, bytes) == 64);
    static_assert(sizeof(InputEvent) == 32 && offsetof(Input, written) == 8 && offsetof(Input, window) == 24 &&
                  offsetof(Input, events) == 64);

    inline constexpr size_t kTexturesOffset = sizeof(Header) + kSlots * sizeof(Snapshot);
    inline constexpr size_t kInputOffset = kTexturesOffset + sizeof(TextureRing);
    inline constexpr size_t kMappingSize = kInputOffset + sizeof(Input);
}
