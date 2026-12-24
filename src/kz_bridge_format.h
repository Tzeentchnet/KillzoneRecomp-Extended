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
    inline constexpr uint32_t kVersion = 1;
    inline constexpr uint32_t kSlots = 3;
    inline constexpr uint32_t kMaxFiles = 128;
    inline constexpr uint32_t kFileNameSize = 96;
    inline constexpr uint32_t kMaxMeshes = 4096;
    inline constexpr uint32_t kNoFile = 0xFFFFFFFFu;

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
        SplitScreen = 1u << 2, // the world was drawn from more than one camera; camera, fog and meshes are the first one's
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

    enum MeshKind : uint32_t
    {
        StaticMesh = 0,
        SkinnedMesh = 1,
    };

    // One drawn mesh resource. (file, offset) is where its packets start in that CoreStream on the disc.
    struct Mesh
    {
        uint32_t kind;
        uint32_t file; // index into Snapshot::files, or kNoFile if the game has no record of the resource
        uint32_t offset;
        uint32_t resource; // address of the resource, for diagnostics
        float matrix[16];  // object to world, rows as in the game's memory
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
        uint32_t droppedMeshes; // drawn beyond kMaxMeshes
        Camera camera;
        Fog fog;
        uint32_t fileCount;
        uint32_t meshCount;
        uint32_t reserved;
        char files[kMaxFiles][kFileNameSize]; // e.g. cache:Lumps/Level.7.1.beachhead.CoreStream, zero-terminated
        Mesh meshes[kMaxMeshes];              // only the first meshCount are written
    };

    static_assert(std::atomic<uint32_t>::is_always_lock_free && std::atomic<uint64_t>::is_always_lock_free);
    static_assert(sizeof(Header) == 64 && offsetof(Header, latest) == 32);
    static_assert(sizeof(Camera) == 68 && sizeof(Fog) == 24 && sizeof(Mesh) == 80);
    static_assert(offsetof(Snapshot, camera) == 56 && offsetof(Snapshot, fog) == 124);
    static_assert(offsetof(Snapshot, fileCount) == 148 && offsetof(Snapshot, files) == 160);
    static_assert(offsetof(Snapshot, meshes) == 160 + kMaxFiles * kFileNameSize);
    static_assert(sizeof(Snapshot) == offsetof(Snapshot, meshes) + kMaxMeshes * sizeof(Mesh));

    inline constexpr size_t kMappingSize = sizeof(Header) + kSlots * sizeof(Snapshot);
}
