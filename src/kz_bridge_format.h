#pragma once

// Layout of the shared memory that kz_bridge.cpp writes for an external renderer. Both sides are little-endian and use
// the natural alignment of every field. Any change here needs a new kVersion: a reader refuses versions it does not know,
// and compares the sizes in the header with its own.
//
// The memory holds one Header and kSlots Snapshots. A snapshot describes one frame that the game built. It is written
// when that frame is sent to the GS, into slot (sequence % kSlots), so the reader always has at least one frame's time to
// copy the newest one:
//   writer: lock = 2 * sequence - 1, contents, lock = 2 * sequence, Header::latest = sequence
//   reader: s = latest; the copy of slot (s % kSlots) is valid if lock was 2 * s before and after copying.

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace kz_bridge
{
    inline constexpr uint32_t kMagic = 0x52425A4Bu; // "KZBR"
    inline constexpr uint32_t kVersion = 2;
    inline constexpr uint32_t kSlots = 3;
    inline constexpr uint32_t kMaxFiles = 128;
    inline constexpr uint32_t kFileNameSize = 96;
    inline constexpr uint32_t kMaxDraws = 4096;
    inline constexpr uint32_t kMaxObjects = 4096;
    inline constexpr uint32_t kMaxParts = 8192;
    inline constexpr uint32_t kMaxBones = 16384;
    inline constexpr uint32_t kMaxLights = 256;
    inline constexpr uint32_t kNone = 0xFFFFFFFFu;

    struct Header
    {
        uint32_t magic;
        uint32_t version;
        uint32_t headerSize;
        uint32_t snapshotSize;
        uint32_t slots;
        uint32_t processId;
        std::atomic<uint32_t> running; // 1 until the game process closes the bridge
        uint32_t reserved;
        std::atomic<uint64_t> latest; // sequence of the newest snapshot, 0 before the first one
        uint64_t reserved2[3];
    };

    enum SnapshotFlags : uint32_t
    {
        HasCamera = 1u << 0, // the 3D world was drawn; camera is set
        HasFog = 1u << 1,    // fog is set (it may still say "off")
        SplitScreen = 1u << 2, // the world was drawn from more than one camera; camera, fog and draws are the first one's
        HasWeapon = 1u << 3,   // the first-person weapon was drawn; weapon is set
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

    enum MeshFlags : uint32_t
    {
        WithWeapon = 1u << 0, // of a drawn mesh: it was drawn through the lens of the first-person weapon, such as its muzzle flash
    };

    // A mesh resource in the world: one that was drawn, or a part of an object. (file, offset) is where its packets start
    // in that CoreStream on the disc.
    struct Mesh
    {
        uint32_t kind;
        uint32_t file; // index into Snapshot::files, or kNone if the game has no record of the resource
        uint32_t offset;
        uint32_t resource;  // address of the resource, for diagnostics
        uint32_t firstBone; // range in Snapshot::bones, only for skinned meshes
        uint32_t boneCount;
        uint32_t part;    // of a drawn mesh: the index in Snapshot::parts of what it shows, at any level of detail, or kNone
        uint32_t flags;
        float matrix[16]; // object to world, rows as in the game's memory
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
        OwnBody = 1u << 0, // the player, whose body the game leaves out of the picture in first person
    };

    // Something that the game draws whenever it is in view. Its parts have the highest level of detail.
    struct Object
    {
        uint32_t address; // the same for as long as the object exists; the game may use it for another one later
        uint32_t kind;
        uint32_t flags;
        uint32_t firstPart; // range in Snapshot::parts
        uint32_t partCount;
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
        uint32_t reserved;
        char files[kMaxFiles][kFileNameSize]; // e.g. cache:Lumps/Level.7.1.beachhead.CoreStream, zero-terminated
        // Only as many as counted above are written.
        Mesh draws[kMaxDraws]; // what the game has drawn, in this order
        Object objects[kMaxObjects];
        Mesh parts[kMaxParts];
        Bone bones[kMaxBones];
        Light lights[kMaxLights];
    };

    static_assert(std::atomic<uint32_t>::is_always_lock_free && std::atomic<uint64_t>::is_always_lock_free);
    static_assert(sizeof(Header) == 64 && offsetof(Header, latest) == 32);
    static_assert(sizeof(Camera) == 68 && sizeof(Fog) == 24 && sizeof(Weapon) == 8);
    static_assert(sizeof(Mesh) == 96 && sizeof(Bone) == 48 && sizeof(Object) == 20 && sizeof(Light) == 28);
    static_assert(offsetof(Snapshot, camera) == 56 && offsetof(Snapshot, fog) == 124 && offsetof(Snapshot, weapon) == 148);
    static_assert(offsetof(Snapshot, fileCount) == 156 && offsetof(Snapshot, files) == 184);
    static_assert(offsetof(Snapshot, draws) == 184 + kMaxFiles * kFileNameSize);
    static_assert(offsetof(Snapshot, objects) == offsetof(Snapshot, draws) + kMaxDraws * sizeof(Mesh));
    static_assert(offsetof(Snapshot, parts) == offsetof(Snapshot, objects) + kMaxObjects * sizeof(Object));
    static_assert(offsetof(Snapshot, bones) == offsetof(Snapshot, parts) + kMaxParts * sizeof(Mesh));
    static_assert(offsetof(Snapshot, lights) == offsetof(Snapshot, bones) + kMaxBones * sizeof(Bone));
    static_assert(sizeof(Snapshot) == offsetof(Snapshot, lights) + kMaxLights * sizeof(Light));

    inline constexpr size_t kMappingSize = sizeof(Header) + kSlots * sizeof(Snapshot);
}
