#include "kz_bridge.h"
#include "kz_addrs.h"
#include "kz_bridge_format.h"
#include "kz_gs.h"
#include "kz_hook_addresses.h"
#include "kz_region.h"
#include "ps2_runtime.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

// What is read, and where (SCUS-97402; found with Ghidra and checked against a memory dump of chapter 10):
//   World view 0x1C1960 (a2 camera object: right +0x20, forward +0x30, up +0x40, position +0x50, near +0x68, far +0x6C,
//   vertical field of view in degrees +0x70, aspect +0x74). It sets the far plane of the camera's render zone and then
//   calls 0x3C8E70 to build the matrices, so that call is where the camera is read.
//   Fog 0x151180 (a1 0x101 = on, a2 colour, f12 start, f13 end, f14/f15 densities at both), called for the world pass
//   from the two return addresses below.
//   Mesh draws, all with a0 = resource and a render entry (0x80 bytes, object-to-world matrix at +0x10):
//     0x3F3438 a batch of one static mesh (a2 entries, a3 their indices, t0 count); a single one goes to 0x3F4228
//     0x3F4228 one static mesh (a2 entry)
//     0x400D18 one skinned mesh (a2 entry); faded ones go on to 0x4018A0, which can also be called on its own
//   Resource manager *0x559170: which file every loaded resource came from (findMesh).
namespace
{
    using namespace kz_bridge;

    constexpr uint32_t kResourceManagerPtr = 0x00559170u;
    constexpr uint32_t kStaticBatch = 0x003F3438u;
    constexpr uint32_t kStaticSingle = 0x003F4228u;
    constexpr uint32_t kSkinned = 0x00400D18u;
    constexpr uint32_t kSkinnedFaded = 0x004018A0u;
    constexpr uint32_t kSkinnedFadedFromSkinned = 0x00400D80u; // return address of the call in kSkinned
    constexpr uint32_t kFogOnReturn = 0x001C1C30u;
    constexpr uint32_t kFogOffReturn = 0x001C1C0Cu;
    constexpr uint32_t kRenderEntrySize = 0x80u;
    constexpr uint32_t kRamSize = 0x02000000u;

    // Copies guest memory. False (and nothing copied) outside the RAM the game uses and the scratchpad.
    bool readGuest(const uint8_t *rdram, uint32_t address, void *out, uint32_t size)
    {
        if ((address & 0xF0000000u) == 0x70000000u)
        {
            const uint8_t *scratchpad = ps2GetScratchpadHostPtr();
            const uint32_t offset = address & 0x0FFFFFFFu;
            if (!scratchpad || offset > PS2_SCRATCHPAD_SIZE - size)
                return false;
            std::memcpy(out, scratchpad + offset, size);
            return true;
        }
        const uint32_t physical = address & 0x1FFFFFFFu;
        if (physical < 0x00100000u || physical > kRamSize - size)
            return false;
        std::memcpy(out, rdram + physical, size);
        return true;
    }
    uint32_t readWord(const uint8_t *rdram, uint32_t address)
    {
        uint32_t value = 0;
        readGuest(rdram, address, &value, sizeof(value));
        return value;
    }

    // The game's hash of a pointer.
    uint32_t hashPointer(uint32_t p)
    {
        uint32_t x = p + ~(p << 16);
        x = (x ^ (x >> 5)) * 9u;
        x ^= x >> 13;
        x += ~(x << 9);
        return x ^ (x >> 17);
    }

    struct Place
    {
        uint32_t file = kNoFile;
        uint32_t offset = 0;
    };

    // Looks a resource up in the resource manager's map (+0x30 table, +0x38 mask): open addressing, entries of 0x1C bytes
    // {bit 31 = used, key, hash, vector of (file, offset) pairs: size, count, capacity, data}. A resource that several
    // files contain has several pairs; the level's own file is preferred, then the first pair.
    Place findMesh(const uint8_t *rdram, uint32_t manager, uint32_t levelFile, uint32_t resource)
    {
        Place place;
        const uint32_t table = readWord(rdram, manager + 0x30u);
        const uint32_t mask = readWord(rdram, manager + 0x38u);
        const uint32_t hash = hashPointer(resource);
        if (!table || mask > 0xFFFFu)
            return place;
        for (uint32_t step = 0; step <= mask; ++step)
        {
            uint32_t entry[7];
            if (!readGuest(rdram, table + ((hash + step) & mask) * sizeof(entry), entry, sizeof(entry)) ||
                !(entry[0] & 0x80000000u))
                return place;
            if (entry[1] != resource)
                continue;
            for (uint32_t i = 0; i < std::min(entry[4], 64u); ++i)
            {
                uint32_t pair[2];
                if (!readGuest(rdram, entry[6] + i * sizeof(pair), pair, sizeof(pair)) || pair[0] >= kMaxFiles)
                    continue;
                if (place.file == kNoFile || pair[0] == levelFile)
                    place = {pair[0], pair[1]};
            }
            return place;
        }
        return place;
    }

    // Collects one frame. Everything runs on the game thread.
    class Recorder
    {
    public:
        Recorder()
            : m_building(std::make_unique<Snapshot>())
        {
            for (auto &frame : m_complete)
                frame = std::make_unique<Snapshot>();
        }

        // The game starts to draw the world from this camera. It does not in menus, and once for each player in split screen.
        void world(uint32_t camera)
        {
            // While a level loads, frames can be built without the frame limiter in between. Only the last one counts.
            if (m_views == 1 && camera == m_camera)
                clear();
            if (++m_views == 1)
                m_camera = camera;
        }

        void viewBuilt(const uint8_t *rdram)
        {
            if (m_views != 1)
                return;
            Camera &out = m_building->camera;
            float axes[16]; // right, forward, up and position, each with a fourth value
            float lens[4];  // near, far, field of view, aspect
            if (!readGuest(rdram, m_camera + 0x20u, axes, sizeof(axes)) || !readGuest(rdram, m_camera + 0x68u, lens, sizeof(lens)))
                return;
            out.object = m_camera;
            std::copy_n(axes + 0, 3, out.right);
            std::copy_n(axes + 4, 3, out.forward);
            std::copy_n(axes + 8, 3, out.up);
            std::copy_n(axes + 12, 3, out.position);
            out.nearPlane = lens[0];
            out.farPlane = lens[1];
            out.verticalFov = lens[2];
            out.aspect = lens[3];
            m_building->flags |= HasCamera;
        }

        void fog(const Fog &fog)
        {
            if (m_views > 1)
                return;
            m_building->fog = fog;
            m_building->flags |= HasFog;
        }

        void mesh(const uint8_t *rdram, MeshKind kind, uint32_t resource, uint32_t entry)
        {
            if (m_views > 1)
                return;
            if (m_building->meshCount == kMaxMeshes)
            {
                ++m_building->droppedMeshes;
                return;
            }
            Mesh &out = m_building->meshes[m_building->meshCount++];
            out.kind = kind;
            out.resource = resource;
            out.file = kNoFile;
            out.offset = 0;
            if (!readGuest(rdram, entry + 0x10u, out.matrix, sizeof(out.matrix)))
                std::fill(std::begin(out.matrix), std::end(out.matrix), 0.0f);
        }

        // The game has built the frame into command buffer `buffer`.
        void complete(const uint8_t *rdram, uint32_t buffer, uint64_t now)
        {
            Snapshot &frame = *m_building;
            if (m_views > 1)
                frame.flags |= SplitScreen;
            const uint32_t manager = readWord(rdram, kResourceManagerPtr);
            const uint32_t levelFile = readFiles(rdram, manager, frame);
            for (uint32_t i = 0; i < frame.meshCount; ++i)
            {
                const Place place = findMesh(rdram, manager, levelFile, frame.meshes[i].resource);
                frame.meshes[i].file = place.file < frame.fileCount ? place.file : kNoFile;
                frame.meshes[i].offset = place.offset;
            }
            frame.vsync = readWord(rdram, kzAddrs().vsyncCounter);
            readGuest(rdram, kzAddrs().nowSeconds, &frame.gameSeconds, sizeof(frame.gameSeconds));
            frame.builtAt = now;
            std::swap(m_building, m_complete[buffer & 1u]);
            m_valid[buffer & 1u] = true;
            clear();
        }

        // The frame that is being sent with command buffer `buffer`, or null if it was sent before.
        Snapshot *take(uint32_t buffer)
        {
            return std::exchange(m_valid[buffer & 1u], false) ? m_complete[buffer & 1u].get() : nullptr;
        }

    private:
        // The rest is always written before it counts.
        void clear()
        {
            m_building->flags = m_building->meshCount = m_building->droppedMeshes = m_building->fileCount = 0;
            m_building->camera = {};
            m_building->fog = {};
            m_views = 0;
        }

        // The open stream files (+0x20 count, +0x28 entries {string, size}; the text starts at string +0x10). Returns the
        // index of the level's file.
        static uint32_t readFiles(const uint8_t *rdram, uint32_t manager, Snapshot &frame)
        {
            uint32_t levelFile = kNoFile;
            const uint32_t entries = readWord(rdram, manager + 0x28u);
            frame.fileCount = entries ? std::min(readWord(rdram, manager + 0x20u), kMaxFiles) : 0;
            for (uint32_t i = 0; i < frame.fileCount; ++i)
            {
                char *name = frame.files[i];
                const uint32_t text = readWord(rdram, entries + i * 8u);
                if (!text || !readGuest(rdram, text + 0x10u, name, kFileNameSize))
                    name[0] = '\0';
                name[kFileNameSize - 1] = '\0';
                if (levelFile == kNoFile && std::strstr(name, "/Level."))
                    levelFile = i;
            }
            return levelFile;
        }

        std::unique_ptr<Snapshot> m_building;
        std::unique_ptr<Snapshot> m_complete[2]; // by command buffer
        bool m_valid[2] = {false, false};
        uint32_t m_views = 0;
        uint32_t m_camera = 0;
    };

    void initialise(void *memory)
    {
        Header &header = *static_cast<Header *>(memory);
        // A reader of the previous game may still be looking at the memory.
        header.running.store(0, std::memory_order_relaxed);
        header.latest.store(0, std::memory_order_seq_cst);
        header.magic = kMagic;
        header.version = kVersion;
        header.headerSize = sizeof(Header);
        header.snapshotSize = sizeof(Snapshot);
        header.slots = kSlots;
#ifdef _WIN32
        header.processId = GetCurrentProcessId();
#endif
        auto *slots = reinterpret_cast<Snapshot *>(static_cast<uint8_t *>(memory) + sizeof(Header));
        for (uint32_t i = 0; i < kSlots; ++i)
            slots[i].lock.store(0, std::memory_order_relaxed);
        header.running.store(1, std::memory_order_release);
    }

    void publish(void *memory, Snapshot &frame, uint64_t sequence, uint64_t now, uint64_t gsFrame)
    {
        Header &header = *static_cast<Header *>(memory);
        auto *slots = reinterpret_cast<Snapshot *>(static_cast<uint8_t *>(memory) + sizeof(Header));
        Snapshot &slot = slots[sequence % kSlots];
        frame.sequence = sequence;
        frame.sentAt = now;
        frame.gsFrame = gsFrame;
        slot.lock.store(2 * sequence - 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        constexpr size_t first = offsetof(Snapshot, sequence);
        std::memcpy(reinterpret_cast<uint8_t *>(&slot) + first, reinterpret_cast<const uint8_t *>(&frame) + first,
                    offsetof(Snapshot, meshes) + frame.meshCount * sizeof(Mesh) - first);
        slot.lock.store(2 * sequence, std::memory_order_release);
        header.latest.store(sequence, std::memory_order_release);
    }

    uint64_t nowNs()
    {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    // The shared memory. It disappears when neither the game nor a reader uses it any more.
    class Channel
    {
    public:
        ~Channel()
        {
            if (m_memory)
                static_cast<Header *>(m_memory)->running.store(0, std::memory_order_release);
        }

        // Returns an empty string, or what went wrong.
        std::string open(const std::string &name)
        {
#ifdef _WIN32
            const std::string path = "Local\\" + name;
            // Only games create the mutex, so it tells a second game from a reader that kept the memory of the previous one.
            m_mutex = CreateMutexA(nullptr, FALSE, (path + ".writer").c_str());
            if (!m_mutex || GetLastError() == ERROR_ALREADY_EXISTS)
                return "another game already uses \"" + name + "\"";
            m_mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                           static_cast<DWORD>(kMappingSize), path.c_str());
            if (m_mapping)
                m_memory = MapViewOfFile(m_mapping, FILE_MAP_ALL_ACCESS, 0, 0, kMappingSize);
            if (!m_memory)
                return "Windows error " + std::to_string(GetLastError());
            initialise(m_memory);
            return {};
#else
            (void)name;
            return "only available on Windows";
#endif
        }

        void send(Snapshot &frame)
        {
            publish(m_memory, frame, ++m_sequence, nowNs(), kzGsFrameCount());
        }

    private:
        void *m_memory = nullptr;
        uint64_t m_sequence = 0;
#ifdef _WIN32
        HANDLE m_mutex = nullptr;
        HANDLE m_mapping = nullptr;
#endif
    };

    Channel g_channel;
    std::unique_ptr<Recorder> g_recorder; // null while the bridge is off

    PS2Runtime::RecompiledFunction g_origWorld = nullptr, g_origViewBuild = nullptr, g_origFog = nullptr,
                                   g_origStaticBatch = nullptr, g_origStaticSingle = nullptr, g_origSkinned = nullptr,
                                   g_origSkinnedFaded = nullptr, g_origLimiter = nullptr, g_origKick = nullptr;

    // Every hook reads on entry only: the guest can yield inside the originals (kz_guest_call.h).
    void world(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().world)
            g_recorder->world(getRegU32(ctx, 6));
        g_origWorld(rdram, ctx, rt);
    }

    void viewBuild(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().viewBuild && getRegU32(ctx, 31) == kzAddrs().viewBuildFromWorld)
            g_recorder->viewBuilt(rdram);
        g_origViewBuild(rdram, ctx, rt);
    }

    void fog(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kz_hook::FogParams)
        {
            const uint32_t ra = getRegU32(ctx, 31);
            if (ra == kFogOnReturn)
                g_recorder->fog({1u, ctx->f[12], ctx->f[13], ctx->f[14], ctx->f[15], getRegU32(ctx, 6)});
            else if (ra == kFogOffReturn)
                g_recorder->fog({});
        }
        g_origFog(rdram, ctx, rt);
    }

    void staticBatch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kStaticBatch)
        {
            const uint32_t resource = getRegU32(ctx, 4), entries = getRegU32(ctx, 6), indices = getRegU32(ctx, 7);
            const uint32_t count = getRegU32(ctx, 8);
            for (uint32_t i = 0; count > 1u && i < std::min(count, kMaxMeshes); ++i) // 1: counted by staticSingle
                g_recorder->mesh(rdram, StaticMesh, resource, entries + readWord(rdram, indices + i * 4u) * kRenderEntrySize);
        }
        g_origStaticBatch(rdram, ctx, rt);
    }

    void staticSingle(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kStaticSingle)
            g_recorder->mesh(rdram, StaticMesh, getRegU32(ctx, 4), getRegU32(ctx, 6));
        g_origStaticSingle(rdram, ctx, rt);
    }

    void skinned(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kSkinned)
            g_recorder->mesh(rdram, SkinnedMesh, getRegU32(ctx, 4), getRegU32(ctx, 6));
        g_origSkinned(rdram, ctx, rt);
    }

    void skinnedFaded(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kSkinnedFaded && getRegU32(ctx, 31) != kSkinnedFadedFromSkinned)
            g_recorder->mesh(rdram, SkinnedMesh, getRegU32(ctx, 4), getRegU32(ctx, 6));
        g_origSkinnedFaded(rdram, ctx, rt);
    }

    // The game builds one frame while the previous one is sent, so a frame is kept under its command buffer until the kick
    // (see g_bufValid in kz_widescreen.cpp).
    void limiter(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().frameLimiter)
            g_recorder->complete(rdram, readWord(rdram, kzAddrs().bufferIndex), nowNs());
        g_origLimiter(rdram, ctx, rt);
    }

    void kick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().kick)
            if (Snapshot *frame = g_recorder->take(readWord(rdram, kzAddrs().bufferIndex)))
                g_channel.send(*frame);
        g_origKick(rdram, ctx, rt);
    }

    bool hook(PS2Runtime &rt, uint32_t address, PS2Runtime::RecompiledFunction fn, PS2Runtime::RecompiledFunction &orig)
    {
        orig = rt.hasFunction(address) ? rt.lookupFunction(address) : nullptr;
        return orig && rt.replaceFunction(address, fn);
    }
}

void kzBridgeInstall(PS2Runtime &runtime)
{
    const char *value = std::getenv("KZ_BRIDGE");
    if (!value || !*value || std::strcmp(value, "0") == 0)
        return;
    if (kzIsPal())
    {
        std::printf("[kz] bridge: OFF, it only knows the US disc\n");
        return;
    }
    const std::string name = std::strcmp(value, "1") == 0 ? "KillzoneBridge" : value;
    if (const std::string error = g_channel.open(name); !error.empty())
    {
        std::printf("[kz] bridge: OFF, %s\n", error.c_str());
        return;
    }
    g_recorder = std::make_unique<Recorder>();
    const KzAddrs &a = kzAddrs();
    const bool ok = hook(runtime, a.world, &world, g_origWorld) && hook(runtime, a.viewBuild, &viewBuild, g_origViewBuild) &&
                    hook(runtime, kz_hook::FogParams, &fog, g_origFog) &&
                    hook(runtime, kStaticBatch, &staticBatch, g_origStaticBatch) &&
                    hook(runtime, kStaticSingle, &staticSingle, g_origStaticSingle) &&
                    hook(runtime, kSkinned, &skinned, g_origSkinned) &&
                    hook(runtime, kSkinnedFaded, &skinnedFaded, g_origSkinnedFaded) &&
                    hook(runtime, a.frameLimiter, &limiter, g_origLimiter) && hook(runtime, a.kick, &kick, g_origKick);
    std::printf("[kz] bridge: %s \"%s\"\n", ok ? "publishing as" : "FAILED to install the hooks for", name.c_str());
}

int kzBridgeSelfTest()
{
    int failures = 0;
    const auto check = [&](bool condition, const char *label)
    {
        if (!condition)
        {
            std::fprintf(stderr, "[selftest] FAIL: bridge: %s\n", label);
            ++failures;
        }
    };

    // Values from the game's own map.
    check(hashPointer(0x00AED1E0u) == 0xBC644007u && hashPointer(0x01057020u) == 0x4E6E200Au, "pointer hash");

    // A small guest memory with two files and three meshes.
    std::vector<uint8_t> ram(kRamSize);
    const auto put = [&](uint32_t address, const auto &data) { std::memcpy(ram.data() + address, &data, sizeof(data)); };
    constexpr uint32_t manager = 0x00200000u, table = 0x00210000u, mask = 7u, files = 0x00220000u, pairs = 0x00230000u;
    put(kResourceManagerPtr, manager);
    put(manager + 0x20u, 2u);
    put(manager + 0x28u, files);
    put(manager + 0x30u, table);
    put(manager + 0x38u, mask);
    const char *names[] = {"cache:Lumps/AllWeapons.default.CoreStream", "cache:Lumps/Level.7.1.beachhead.CoreStream"};
    for (uint32_t i = 0; i < 2; ++i)
    {
        const uint32_t string = files + 0x100u * (i + 1u);
        put(files + i * 8u, string);
        std::strcpy(reinterpret_cast<char *>(ram.data() + string + 0x10u), names[i]);
    }
    const auto addMesh = [&](uint32_t resource, std::initializer_list<std::pair<uint32_t, uint32_t>> places)
    {
        static uint32_t next = pairs;
        const uint32_t count = static_cast<uint32_t>(places.size());
        uint32_t slot = hashPointer(resource) & mask;
        while (readWord(ram.data(), table + slot * 0x1Cu))
            slot = (slot + 1u) & mask;
        const uint32_t entry[7] = {0x80000000u, resource, hashPointer(resource), 8u, count, count, next};
        put(table + slot * 0x1Cu, entry);
        for (const auto &[file, offset] : places)
        {
            const uint32_t pair[2] = {file, offset};
            put(next, pair);
            next += sizeof(pair);
        }
    };
    constexpr uint32_t rock = 0x00300000u, rifle = 0x00300100u, shared = 0x00300200u, unknown = 0x00300300u;
    addMesh(rock, {{1u, 0x1000u}});
    addMesh(rifle, {{0u, 0x2000u}});
    addMesh(shared, {{0u, 0x3000u}, {1u, 0x4000u}});

    constexpr uint32_t camera = 0x00400000u, entry = 0x00410000u;
    for (uint32_t i = 0; i < 22; ++i)
        put(camera + 0x20u + i * 4u, static_cast<float>(i));
    for (uint32_t i = 0; i < 16; ++i)
        put(entry + 0x10u + i * 4u, static_cast<float>(100u + i));

    Recorder recorder;
    recorder.world(camera); // a frame that the frame limiter never saw
    recorder.mesh(ram.data(), StaticMesh, rock, entry);
    recorder.world(camera);
    recorder.viewBuilt(ram.data());
    recorder.fog({1u, 10.0f, 200.0f, 0.0f, 0.5f, 0x80112233u});
    recorder.mesh(ram.data(), StaticMesh, rock, entry);
    recorder.mesh(ram.data(), SkinnedMesh, rifle, entry);
    recorder.mesh(ram.data(), StaticMesh, shared, entry);
    recorder.mesh(ram.data(), StaticMesh, unknown, 0u); // neither the resource nor the matrix can be found
    recorder.world(camera + 0x100u); // a second player
    recorder.viewBuilt(ram.data());
    recorder.mesh(ram.data(), StaticMesh, rock, entry);
    recorder.complete(ram.data(), 0u, 5u);
    check(!recorder.take(1u), "a frame belongs to its command buffer");
    Snapshot *frame = recorder.take(0u);
    check(frame && !recorder.take(0u), "a frame is taken once");
    if (!frame)
        return failures;

    check(frame->flags == (HasCamera | HasFog | SplitScreen) && frame->camera.object == camera, "first camera");
    check(frame->camera.right[1] == 1.0f && frame->camera.forward[0] == 4.0f && frame->camera.up[2] == 10.0f &&
              frame->camera.position[0] == 12.0f && frame->camera.nearPlane == 18.0f && frame->camera.farPlane == 19.0f &&
              frame->camera.verticalFov == 20.0f && frame->camera.aspect == 21.0f,
          "camera values");
    check(frame->fog.on && frame->fog.end == 200.0f && frame->fog.colour == 0x80112233u, "fog");
    check(frame->fileCount == 2u && std::strcmp(frame->files[1], names[1]) == 0, "file names");
    const auto at = [&](uint32_t i, uint32_t file, uint32_t offset)
    { return frame->meshes[i].file == file && frame->meshes[i].offset == offset; };
    check(frame->meshCount == 4u && at(0, 1u, 0x1000u) && at(1, 0u, 0x2000u), "meshes are found in their files");
    check(at(2, 1u, 0x4000u), "the level's file is preferred");
    check(at(3, kNoFile, 0u) && frame->meshes[3].matrix[0] == 0.0f, "unknown mesh");
    check(frame->meshes[1].kind == SkinnedMesh && frame->meshes[1].matrix[15] == 115.0f, "mesh kind and matrix");

    recorder.complete(ram.data(), 1u, 6u);
    const Snapshot *empty = recorder.take(1u);
    check(empty && empty->flags == 0u && empty->meshCount == 0u && empty->camera.object == 0u, "frames start empty");

    std::vector<uint64_t> shared64(kMappingSize / sizeof(uint64_t) + 1u);
    initialise(shared64.data());
    const auto &header = *reinterpret_cast<const Header *>(shared64.data());
    check(header.magic == kMagic && header.running.load() == 1u && header.latest.load() == 0u, "header");
    for (uint64_t sequence = 1; sequence <= 4; ++sequence)
        publish(shared64.data(), *frame, sequence, 7u, 9u);
    const auto *slots = reinterpret_cast<const Snapshot *>(reinterpret_cast<const uint8_t *>(shared64.data()) + sizeof(Header));
    check(header.latest.load() == 4u && slots[1].lock.load() == 8u && slots[1].sequence == 4u && slots[2].sequence == 2u,
          "the newest frame replaces the oldest");
    check(slots[1].sentAt == 7u && slots[1].gsFrame == 9u && slots[1].meshCount == 4u && slots[1].meshes[3].file == kNoFile,
          "published contents");
    return failures;
}
