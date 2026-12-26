#include "kz_bridge.h"
#include "kz_addrs.h"
#include "kz_bridge_format.h"
#include "kz_bridge_guest.h"
#include "kz_bridge_input.h"
#include "kz_bridge_objects.h"
#include "kz_bridge_shapes.h"
#include "kz_bridge_window.h"
#include "kz_gs.h"
#include "kz_guest_call.h"
#include "kz_hook_addresses.h"
#include "kz_input.h"
#include "kz_region.h"
#include "ps2_runtime.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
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
//   First-person weapon 0x220018: it and its effects are drawn after the world, with another field of view.
//   Mesh draws, all with a0 = resource and a render entry (0x80 bytes, object-to-world matrix at +0x10):
//     0x3F3438 a batch of one static mesh (a2 entries, a3 their indices, t0 count); a single one goes to 0x3F4228
//     0x3F4228 one static mesh (a2 entry)
//     0x400D18 one skinned mesh (a2 entry, bone matrices at +0x74, skeleton at +0x20 of the resource); faded ones go on to
//     0x4018A0, which can also be called on its own
//   A render entry's light is at the address in +0x68: the colours from -X, +X, -Y, +Y, -Z and +Z.
//   0x4787D0 draws the scope of a rifle as such a mesh, but first sets a projection without perspective in the render context
//   (kz_bridge_shapes.cpp).
//   Resource manager *0x559170: which file every loaded resource came from (findMesh). It only knows the streams.
//   The menus' own models are in a Core file without a stream. 0x184D60 loads such a file, and for each mesh in it calls
//   0x4002F8 (skinned) or 0x3F2398 (static): a0 resource, a1 archive, object ID at +0x98 of the caller's stack. Bit 2 of
//   archive +0x3C is set while an object comes from the stream. *(*(archive +0x18) +0x10) is the name of the Core file.
//   Objects, seen or not: kz_bridge_objects.cpp.
//   Everything without a mesh, such as particles, the HUD, menus and text (kz_bridge_shapes.cpp):
//     0x3416D0 a material is set up (a0 material, a1 its layers in use, a2 where their textures go)
//     0x163BF8 vertices follow (a1 what they make up, t2 the textures of a material, or 0)
//     0x163F60 room for vertices (a2 how many)
//     0x164C90 they are complete (a1 how many)
//     0x167718 text, which goes to the GS as it is; it calls 0x15A5E8 for each of its textures (a0 texture, palette)
//   Pictures: 0x16A0A8 copies one (a0 how), 0x15F4D8 blurs one.
//   Movie player 0x2DF080 (a0 the player), which decodes the next picture and adds it to the frame.
//   While a level loads, 0x1B4768 is called in each vertical blank. It draws the progress bar into the last frame.
//   Poses: 0x250E28 updates all entities. 0x2414D8 stores in +0x68 of the animation controller (entity +0x104) whether the
//   entity is in view. 0x1FF3A0 (a0 controller) then finishes the pose. Entities that are not close by only get a new pose every
//   few frames, and in between the game blends the last two (at +0x150 and +0x1C0), but only while they are in view.
//   A frame, also one of a menu or a movie, ends with 0x150190. *0x55A6B0 is the command buffer it was built in. The kick
//   sends the one that *0x55A6B4 does not say.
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
    constexpr uint32_t kMaterial = 0x003416D0u;
    constexpr uint32_t kBeginVertices = 0x00163BF8u;
    constexpr uint32_t kReserveVertices = 0x00163F60u;
    constexpr uint32_t kEndVertices = 0x00164C90u;
    constexpr uint32_t kUseTextures = 0x0015A5E8u;
    constexpr uint32_t kEndScene = 0x00150190u;
    constexpr uint32_t kGrade = 0x00167050u;
    constexpr uint32_t kGlow = 0x0015E028u; // the part that heat vision uses too
    constexpr uint32_t kCapture = 0x001AB328u;
    constexpr uint32_t kMovie = 0x002DF080u;
    constexpr uint32_t kCopyPicture = 0x0016A0A8u;
    constexpr uint32_t kBlurPicture = 0x0015F4D8u;
    constexpr uint32_t kLoading = 0x001B4768u;
    constexpr uint32_t kBuiltBufferIndex = 0x0055A6B0u;
    constexpr uint32_t kReadStatic = 0x003F2398u;
    constexpr uint32_t kReadSkinned = 0x004002F8u;
    constexpr uint32_t kFinishPose = 0x001FF3A0u;
    constexpr uint32_t kIsInView = 0x68u; // a byte of the animation controller
    constexpr uint32_t kReadFromArchive = 0x001853CCu; // return address of the call that loads an object of a file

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
        uint32_t file = kNone;
        uint32_t offset = 0;
    };

    // Looks a resource up in the resource manager's map (+0x30 table, +0x38 mask): open addressing, entries of 0x1C bytes
    // {bit 31 = used, key, hash, vector of (file, offset) pairs: size, count, capacity, data}. A resource that several
    // files contain has several pairs; the level's own file is preferred, then the first pair.
    Place findMesh(const Guest &guest, uint32_t manager, uint32_t levelFile, uint32_t resource)
    {
        Place place;
        const uint32_t table = guest.word(manager + 0x30u);
        const uint32_t mask = guest.word(manager + 0x38u);
        const uint32_t hash = hashPointer(resource);
        if (!table || mask > 0xFFFFu)
            return place;
        for (uint32_t step = 0; step <= mask; ++step)
        {
            uint32_t entry[7];
            if (!guest.copy(table + ((hash + step) & mask) * sizeof(entry), entry, sizeof(entry)) ||
                !(entry[0] & 0x80000000u))
                return place;
            if (entry[1] != resource)
                continue;
            for (uint32_t i = 0; i < std::min(entry[4], 64u); ++i)
            {
                uint32_t pair[2];
                if (!guest.copy(entry[6] + i * sizeof(pair), pair, sizeof(pair)) || pair[0] >= kMaxFiles)
                    continue;
                if (place.file == kNone || pair[0] == levelFile)
                    place = {pair[0], pair[1]};
            }
            return place;
        }
        return place;
    }

    // The meshes that the game has loaded from a Core file itself, not from its stream.
    class CoreMeshes
    {
    public:
        void loaded(const Guest &guest, uint32_t resource, uint32_t archive, uint32_t id)
        {
            m_places.erase(resource); // what was at this address before
            if (guest.word(archive + 0x3Cu) & 4u)
                return;
            std::array<char, kFileNameSize> name;
            const uint32_t text = guest.word(guest.word(archive + 0x18u) + 0x10u);
            if (!text || !guest.copy(text + 0x10u, name.data(), kFileNameSize))
                return;
            name.back() = '\0';
            const auto same = [&](const auto &other) { return std::strcmp(other.data(), name.data()) == 0; };
            const auto known = std::find_if(m_names.begin(), m_names.end(), same);
            m_places[resource] = {static_cast<uint32_t>(known - m_names.begin()), id};
            if (known == m_names.end())
                m_names.push_back(name);
        }

        // Adds the files to those of the frame. Returns the index of the first one.
        uint32_t addFiles(Snapshot &frame) const
        {
            const uint32_t first = frame.fileCount;
            for (const auto &name : m_names)
                if (frame.fileCount < kMaxFiles)
                    std::copy(name.begin(), name.end(), frame.files[frame.fileCount++]);
            return first;
        }

        // `offset` is the mesh's object ID.
        Place find(uint32_t resource) const
        {
            const auto place = m_places.find(resource);
            return place == m_places.end() ? Place{} : place->second;
        }

    private:
        std::vector<std::array<char, kFileNameSize>> m_names;
        std::unordered_map<uint32_t, Place> m_places; // by resource
    };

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
            // After loading and after a menu, the game sets the camera once more before it draws anything. It always sets the fog
            // when it draws.
            if (m_views == 1 && !(m_building->flags & HasFog))
                m_views = 0;
            if (++m_views == 1)
                m_camera = camera;
        }

        void viewBuilt(const Guest &guest)
        {
            if (m_views != 1)
                return;
            Camera &out = m_building->camera;
            float axes[16]; // right, forward, up and position, each with a fourth value
            float lens[4];  // near, far, field of view, aspect
            if (!guest.copy(m_camera + 0x20u, axes, sizeof(axes)) || !guest.copy(m_camera + 0x68u, lens, sizeof(lens)))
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
            if (m_building->flags & HasModels)
                m_building->drawCount = m_building->boneCount = 0;
            m_building->flags = (m_building->flags & ~HasModels) | HasCamera;
            m_weaponView = firstPersonView(guest);
        }

        // Everything that is drawn after the world belongs to the first-person weapon.
        void weapon() { m_isWeapon = true; }

        void fog(const Fog &fog)
        {
            if (m_views > 1)
                return;
            m_building->fog = fog;
            m_building->flags |= HasFog;
        }

        void draw(const Guest &guest, MeshKind kind, uint32_t resource, uint32_t entry)
        {
            finishText(guest);
            Snapshot &frame = *m_building;
            if (m_views != 1 && !hasModels(guest))
                return;
            if (frame.drawCount == kMaxDraws)
            {
                ++frame.dropped;
                return;
            }
            if ((frame.flags & HasModels) && frame.drawCount == 0)
                guest.copy(guest.word(entry + 0x68u), frame.modelLight, sizeof(frame.modelLight));
            Mesh &out = frame.draws[frame.drawCount++];
            out = {};
            out.kind = kind;
            out.resource = resource;
            out.sortKey = guest.half(resource + kSortKey);
            out.file = out.part = kNone;
            guest.copy(entry + 0x10u, out.matrix, sizeof(out.matrix));
            out.flags = projectToScreen(guest, out.matrix) ? OnScreen : m_isWeapon ? WithWeapon : MeshFlags{};
            if (kind == SkinnedMesh)
            {
                out.firstBone = frame.boneCount;
                const uint32_t bones = skeletonSize(guest, guest.word(resource + 0x20u));
                out.boneCount = copyBones(guest, frame, guest.word(entry + 0x74u), bones);
            }
        }

        ShapeReader &shapes() { return m_shapes; }
        CoreMeshes &coreMeshes() { return m_coreMeshes; }

        void shape(const Guest &guest, uint32_t vertices)
        {
            m_shapes.end(guest, *m_building, vertices, m_views == 1 || hasModels(guest), m_isWeapon);
        }

        // The game can do something else in the middle of a text, and then nobody notices its end. So whatever comes next also
        // ends a text.
        void finishText(const Guest &guest) { m_shapes.endText(guest, *m_building); }

        void beginText(const Guest &guest)
        {
            finishText(guest);
            m_shapes.beginText();
        }

        void textTexture(const Guest &guest, uint32_t references) { m_shapes.textTexture(guest, *m_building, references); }

        void beginVertices(const Guest &guest, uint32_t type, uint32_t contents, uint32_t references)
        {
            finishText(guest);
            m_shapes.begin(type, contents, references);
        }

        void grade(const Guest &guest, uint32_t settings)
        {
            finishText(guest);
            if (m_views <= 1)
                m_shapes.grade(guest, *m_building, settings);
        }

        void glow(const Guest &guest, uint32_t palette, bool isHeat)
        {
            finishText(guest);
            if (m_views <= 1)
                m_shapes.glow(guest, *m_building, palette, isHeat);
        }

        void effect(const Guest &guest, EffectKind kind, float strength)
        {
            finishText(guest);
            if (m_views <= 1 && strength > 0.0f)
                m_shapes.effect(*m_building, kind, strength);
        }

        void copyPicture(const Guest &guest, uint32_t copy)
        {
            finishText(guest);
            if (m_views <= 1)
                m_shapes.copyPicture(guest, *m_building, copy);
        }

        // The game builds a frame in which it only keeps the picture of the last one.
        void capture()
        {
            ++m_captures;
            m_isCapture = true;
        }

        // The game has built the frame into command buffer `buffer`.
        void complete(const Guest &guest, uint32_t buffer, uint64_t now)
        {
            Snapshot &frame = *m_building;
            if (m_isCapture)
            {
                m_valid[buffer & 1u] = false;
                clear();
                return;
            }
            finishText(guest);
            frame.captures = m_captures;
            if (m_views > 1)
                frame.flags |= SplitScreen;
            if (frame.flags & HasCamera)
                m_objects.read(guest, frame, m_weaponView);
            const uint32_t manager = guest.word(kResourceManagerPtr);
            const uint32_t levelFile = readFiles(guest, manager, frame);
            // A menu over a level that is paused has no models.
            const bool isMenu = (frame.flags & HasModels) || (!(frame.flags & HasCamera) && frame.fileCount == 0);
            const uint32_t coreFile = isMenu ? m_coreMeshes.addFiles(frame) : 0u;
            const auto locate = [&](Mesh &mesh)
            {
                Place place = findMesh(guest, manager, levelFile, mesh.resource);
                if (isMenu && place.file == kNone && (place = m_coreMeshes.find(mesh.resource)).file != kNone)
                    place.file += coreFile;
                mesh.file = place.file < frame.fileCount ? place.file : kNone;
                mesh.offset = place.offset;
            };
            std::for_each_n(frame.draws, frame.drawCount, locate);
            std::for_each_n(frame.parts, frame.partCount, locate);
            frame.vsync = guest.word(kzAddrs().vsyncCounter);
            frame.gameSeconds = guest.read<float>(kzAddrs().nowSeconds);
            frame.builtAt = now;
            std::swap(m_building, m_complete[buffer & 1u]);
            m_valid[buffer & 1u] = true;
            if (m_sent == m_building.get())
                m_sent = nullptr;
            clear();
        }

        // The frame that is being sent with command buffer `buffer`, or null if it was sent before.
        Snapshot *take(uint32_t buffer)
        {
            if (!std::exchange(m_valid[buffer & 1u], false))
                return nullptr;
            m_sent = m_complete[buffer & 1u].get();
            m_sentShapes = m_sent->shapeCount;
            m_sentLayers = m_sent->layerCount;
            m_sentVertices = m_sent->vertexCount;
            return m_sent;
        }

        // The last frame again, with the progress bar of a level that loads. Null if the game already uses its memory again.
        Snapshot *loading(const Guest &guest, uint64_t now)
        {
            if (!m_sent)
                return nullptr;
            // Without the bar of the last time.
            m_sent->shapeCount = m_sentShapes;
            m_sent->layerCount = m_sentLayers;
            m_sent->vertexCount = m_sentVertices;
            m_shapes.progressBar(guest, *m_sent);
            m_sent->vsync = guest.word(kzAddrs().vsyncCounter);
            m_sent->builtAt = now;
            return m_sent;
        }

    private:
        // Models in menus have no camera object. The world of another player in split screen does not count.
        bool hasModels(const Guest &guest)
        {
            Snapshot &frame = *m_building;
            if (m_views == 0 && !(frame.flags & HasModels) && readCamera(guest, frame.camera))
                frame.flags |= HasModels;
            return (frame.flags & HasModels) != 0u;
        }

        // The rest is always written before it counts.
        void clear()
        {
            Snapshot &frame = *m_building;
            frame.flags = frame.dropped = 0;
            frame.fileCount = frame.drawCount = frame.objectCount = frame.partCount = frame.boneCount = frame.lightCount = 0;
            frame.shapeCount = frame.layerCount = frame.textureCount = frame.vertexCount = frame.effectCount = 0;
            frame.camera = {};
            frame.fog = {};
            frame.weapon = {};
            std::memset(frame.modelLight, 0, sizeof(frame.modelLight));
            m_views = 0;
            m_weaponView = 0;
            m_isWeapon = m_isCapture = false;
            m_shapes.clear();
        }

        // The open stream files (+0x20 count, +0x28 entries {string, size}; the text starts at string +0x10). Returns the
        // index of the level's file.
        static uint32_t readFiles(const Guest &guest, uint32_t manager, Snapshot &frame)
        {
            uint32_t levelFile = kNone;
            const uint32_t entries = guest.word(manager + 0x28u);
            frame.fileCount = entries ? std::min(guest.word(manager + 0x20u), kMaxFiles) : 0;
            for (uint32_t i = 0; i < frame.fileCount; ++i)
            {
                char *name = frame.files[i];
                const uint32_t text = guest.word(entries + i * 8u);
                if (!text || !guest.copy(text + 0x10u, name, kFileNameSize))
                    name[0] = '\0';
                name[kFileNameSize - 1] = '\0';
                if (levelFile == kNone && std::strstr(name, "/Level."))
                    levelFile = i;
            }
            return levelFile;
        }

        ObjectReader m_objects;
        ShapeReader m_shapes;
        CoreMeshes m_coreMeshes;
        std::unique_ptr<Snapshot> m_building;
        std::unique_ptr<Snapshot> m_complete[2]; // by command buffer
        bool m_valid[2] = {false, false};
        Snapshot *m_sent = nullptr; // the last one, and what was in it
        uint32_t m_sentShapes = 0;
        uint32_t m_sentLayers = 0;
        uint32_t m_sentVertices = 0;
        uint32_t m_views = 0;
        uint32_t m_camera = 0;
        uint32_t m_weaponView = 0;
        bool m_isWeapon = false;
        bool m_isCapture = false;
        uint32_t m_captures = 0;
    };

    TextureRing &texturesIn(void *memory)
    {
        return *reinterpret_cast<TextureRing *>(static_cast<uint8_t *>(memory) + kTexturesOffset);
    }

    Input &inputIn(void *memory)
    {
        return *reinterpret_cast<Input *>(static_cast<uint8_t *>(memory) + kInputOffset);
    }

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
        header.textureBytes = kTextureBytes;
#ifdef _WIN32
        header.processId = GetCurrentProcessId();
#endif
        header.window.store(0, std::memory_order_relaxed);
        header.view.store(BothWindows, std::memory_order_relaxed);
        auto *slots = reinterpret_cast<Snapshot *>(static_cast<uint8_t *>(memory) + sizeof(Header));
        for (uint32_t i = 0; i < kSlots; ++i)
            slots[i].lock.store(0, std::memory_order_relaxed);
        texturesIn(memory).end.store(0, std::memory_order_relaxed);
        Input &input = inputIn(memory);
        input.owner.store(0, std::memory_order_seq_cst);
        input.window.store(0, std::memory_order_relaxed);
        input.read.store(input.written.load(std::memory_order_acquire), std::memory_order_relaxed);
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
        const auto copy = [&](size_t offset, size_t size)
        { std::memcpy(reinterpret_cast<uint8_t *>(&slot) + offset, reinterpret_cast<const uint8_t *>(&frame) + offset, size); };
        copy(offsetof(Snapshot, sequence), offsetof(Snapshot, draws) - offsetof(Snapshot, sequence));
        copy(offsetof(Snapshot, draws), frame.drawCount * sizeof(Mesh));
        copy(offsetof(Snapshot, objects), frame.objectCount * sizeof(Object));
        copy(offsetof(Snapshot, parts), frame.partCount * sizeof(Mesh));
        copy(offsetof(Snapshot, bones), frame.boneCount * sizeof(Bone));
        copy(offsetof(Snapshot, lights), frame.lightCount * sizeof(Light));
        copy(offsetof(Snapshot, shapes), frame.shapeCount * sizeof(Shape));
        copy(offsetof(Snapshot, layers), frame.layerCount * sizeof(Layer));
        copy(offsetof(Snapshot, textures), frame.textureCount * sizeof(Texture));
        copy(offsetof(Snapshot, vertices), frame.vertexCount * sizeof(Vertex));
        copy(offsetof(Snapshot, effects), frame.effectCount * sizeof(Effect));
        slot.lock.store(2 * sequence, std::memory_order_release);
        header.latest.store(sequence, std::memory_order_release);
    }

    uint64_t nowNs()
    {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    WindowSwitch g_windows;

    void captureInput(bool isCaptured)
    {
        // SDL ignores controllers while none of the game's own windows has the focus.
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, isCaptured ? "1" : "0");
        kzInputSetCaptured(isCaptured, KzInputWindow::Renderer);
    }

    constexpr InputReader::Target kInputTarget{&captureInput, [](const SDL_Event &event) { kzInputOnEvent(event); },
                                               [](View view) { g_windows.change(view); }};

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
        std::string open(const std::string &name, SDL_Window *window)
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
            m_input.open(&inputIn(m_memory));
            g_windows.open(static_cast<Header *>(m_memory), &inputIn(m_memory), window);
            return {};
#else
            (void)name;
            (void)window;
            return "only available on Windows";
#endif
        }

        void send(Snapshot &frame)
        {
            publish(m_memory, frame, ++m_sequence, nowNs(), kzGsFrameCount());
        }

        TextureRing &textures() { return texturesIn(m_memory); }
        InputReader &input() { return m_input; }

    private:
        void *m_memory = nullptr;
        uint64_t m_sequence = 0;
        InputReader m_input{kInputTarget};
#ifdef _WIN32
        HANDLE m_mutex = nullptr;
        HANDLE m_mapping = nullptr;
#endif
    };

    Channel g_channel;
    std::unique_ptr<Recorder> g_recorder; // null while the bridge is off

    PS2Runtime::RecompiledFunction g_origWorld = nullptr, g_origViewBuild = nullptr, g_origFog = nullptr,
                                   g_origWeapon = nullptr, g_origStaticBatch = nullptr, g_origStaticSingle = nullptr, g_origSkinned = nullptr,
                                   g_origSkinnedFaded = nullptr, g_origMaterial = nullptr, g_origBegin = nullptr, g_origReserve = nullptr,
                                   g_origEnd = nullptr, g_origUseTextures = nullptr, g_origText = nullptr, g_origEndScene = nullptr,
                                   g_origKick = nullptr, g_origGrade = nullptr, g_origGlow = nullptr, g_origFrameBlend = nullptr,
                                   g_origLensBlur = nullptr, g_origCapture = nullptr, g_origMovie = nullptr, g_origCopyPicture = nullptr,
                                   g_origBlurPicture = nullptr, g_origLoading = nullptr, g_origReadStatic = nullptr,
                                   g_origReadSkinned = nullptr, g_origFinishPose = nullptr;

    // Almost every hook reads on entry only: the guest can yield inside the originals (kz_guest_call.h).
    void world(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().world)
            g_recorder->world(getRegU32(ctx, 6));
        g_origWorld(rdram, ctx, rt);
    }

    void viewBuild(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().viewBuild && getRegU32(ctx, 31) == kzAddrs().viewBuildFromWorld)
            g_recorder->viewBuilt(Guest(rdram));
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

    void weapon(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().viewmodel)
            g_recorder->weapon();
        g_origWeapon(rdram, ctx, rt);
    }

    void staticBatch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kStaticBatch)
        {
            const uint32_t resource = getRegU32(ctx, 4), entries = getRegU32(ctx, 6), indices = getRegU32(ctx, 7);
            const uint32_t count = getRegU32(ctx, 8);
            const Guest guest(rdram);
            for (uint32_t i = 0; count > 1u && i < std::min(count, kMaxDraws); ++i) // 1: counted by staticSingle
                g_recorder->draw(guest, StaticMesh, resource, entries + guest.word(indices + i * 4u) * kRenderEntrySize);
        }
        g_origStaticBatch(rdram, ctx, rt);
    }

    void staticSingle(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kStaticSingle)
            g_recorder->draw(Guest(rdram), StaticMesh, getRegU32(ctx, 4), getRegU32(ctx, 6));
        g_origStaticSingle(rdram, ctx, rt);
    }

    void skinned(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kSkinned)
            g_recorder->draw(Guest(rdram), SkinnedMesh, getRegU32(ctx, 4), getRegU32(ctx, 6));
        g_origSkinned(rdram, ctx, rt);
    }

    void skinnedFaded(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kSkinnedFaded && getRegU32(ctx, 31) != kSkinnedFadedFromSkinned)
            g_recorder->draw(Guest(rdram), SkinnedMesh, getRegU32(ctx, 4), getRegU32(ctx, 6));
        g_origSkinnedFaded(rdram, ctx, rt);
    }

    void material(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kMaterial)
            g_recorder->shapes().material(getRegU32(ctx, 4), getRegU32(ctx, 5), getRegU32(ctx, 6));
        g_origMaterial(rdram, ctx, rt);
    }

    void beginVertices(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kBeginVertices)
            g_recorder->beginVertices(Guest(rdram), getRegU32(ctx, 5), getRegU32(ctx, 6), getRegU32(ctx, 10));
        g_origBegin(rdram, ctx, rt);
    }

    void reserveVertices(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kReserveVertices)
            g_recorder->shapes().reserve(getRegU32(ctx, 6));
        g_origReserve(rdram, ctx, rt);
    }

    void endVertices(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kEndVertices)
            g_recorder->shape(Guest(rdram), getRegU32(ctx, 5));
        g_origEnd(rdram, ctx, rt);
    }

    void useTextures(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kUseTextures)
            g_recorder->textTexture(Guest(rdram), getRegU32(ctx, 4));
        g_origUseTextures(rdram, ctx, rt);
    }

    void text(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const bool isStart = ctx->pc == kzAddrs().text;
        const uint32_t ra = getRegU32(ctx, 31);
        if (isStart)
            g_recorder->beginText(Guest(rdram));
        g_origText(rdram, ctx, rt);
        if (isStart && kzFinishGuestCall(rdram, ctx, rt, kzAddrs().text, ra))
            g_recorder->finishText(Guest(rdram));
    }

    void grade(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kGrade)
            g_recorder->grade(Guest(rdram), getRegU32(ctx, 5));
        g_origGrade(rdram, ctx, rt);
    }

    // The brightness for heat vision is in the buffer that the glow is made in.
    void glow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kGlow)
            g_recorder->glow(Guest(rdram), getRegU32(ctx, 8), getRegU32(ctx, 5) == getRegU32(ctx, 6));
        g_origGlow(rdram, ctx, rt);
    }

    void frameBlend(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().frameBlend)
            g_recorder->effect(Guest(rdram), FrameBlendEffect, ctx->f[12]);
        g_origFrameBlend(rdram, ctx, rt);
    }

    void lensBlur(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().lensBlur && Guest(rdram).word(getRegU32(ctx, 4) + 0x140u))
            g_recorder->effect(Guest(rdram), LensBlurEffect, 1.0f);
        g_origLensBlur(rdram, ctx, rt);
    }

    void capture(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kCapture)
            g_recorder->capture();
        g_origCapture(rdram, ctx, rt);
    }

    void copyPicture(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kCopyPicture)
            g_recorder->copyPicture(Guest(rdram), getRegU32(ctx, 4));
        g_origCopyPicture(rdram, ctx, rt);
    }

    void blurPicture(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kBlurPicture)
            g_recorder->shapes().blurPicture();
        g_origBlurPicture(rdram, ctx, rt);
    }

    void movie(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kMovie)
            g_recorder->shapes().movie(Guest(rdram), getRegU32(ctx, 4));
        g_origMovie(rdram, ctx, rt);
    }

    // The game builds one frame while the previous one is sent, so a frame is kept under its command buffer until the kick.
    void endScene(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kEndScene)
            g_recorder->complete(Guest(rdram), Guest(rdram).word(kBuiltBufferIndex), nowNs());
        g_origEndScene(rdram, ctx, rt);
    }

    void kick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kzAddrs().kick)
            if (Snapshot *frame = g_recorder->take(Guest(rdram).word(kzAddrs().bufferIndex) ^ 1u))
                g_channel.send(*frame);
        g_origKick(rdram, ctx, rt);
    }

    void loading(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kLoading)
            if (Snapshot *frame = g_recorder->loading(Guest(rdram), nowNs()))
                g_channel.send(*frame);
        g_origLoading(rdram, ctx, rt);
    }

    void meshLoaded(uint8_t *rdram, R5900Context *ctx)
    {
        const Guest guest(rdram);
        if (getRegU32(ctx, 31) == kReadFromArchive)
            g_recorder->coreMeshes().loaded(guest, getRegU32(ctx, 4), getRegU32(ctx, 5), guest.word(getRegU32(ctx, 29) + 0x98u));
    }

    void readStatic(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kReadStatic)
            meshLoaded(rdram, ctx);
        g_origReadStatic(rdram, ctx, rt);
    }

    void readSkinned(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kReadSkinned)
            meshLoaded(rdram, ctx);
        g_origReadSkinned(rdram, ctx, rt);
    }

    // Another renderer can show what is out of view, in shadows and reflections. This is all that the bridge changes in the game,
    // which works out the byte again before it reads it anywhere else.
    void finishPose(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (ctx->pc == kFinishPose)
        {
            const uint32_t isInView = (getRegU32(ctx, 4) + kIsInView) & 0x1FFFFFFFu;
            if (isInView >= Guest::kRamStart && isInView < Guest::kRamSize)
                rdram[isInView] = 1u;
        }
        g_origFinishPose(rdram, ctx, rt);
    }

    bool hook(PS2Runtime &rt, uint32_t address, PS2Runtime::RecompiledFunction fn, PS2Runtime::RecompiledFunction &orig)
    {
        orig = rt.hasFunction(address) ? rt.lookupFunction(address) : nullptr;
        return orig && rt.replaceFunction(address, fn);
    }
}

void kzBridgeInstall(PS2Runtime &runtime, SDL_Window *window)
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
    if (const std::string error = g_channel.open(name, window); !error.empty())
    {
        std::printf("[kz] bridge: OFF, %s\n", error.c_str());
        return;
    }
    g_recorder = std::make_unique<Recorder>();
    g_recorder->shapes().textures.open(&g_channel.textures());
    const KzAddrs &a = kzAddrs();
    const bool ok = hook(runtime, a.world, &world, g_origWorld) && hook(runtime, a.viewBuild, &viewBuild, g_origViewBuild) &&
                    hook(runtime, kz_hook::FogParams, &fog, g_origFog) && hook(runtime, a.viewmodel, &weapon, g_origWeapon) &&
                    hook(runtime, kStaticBatch, &staticBatch, g_origStaticBatch) &&
                    hook(runtime, kStaticSingle, &staticSingle, g_origStaticSingle) &&
                    hook(runtime, kSkinned, &skinned, g_origSkinned) &&
                    hook(runtime, kSkinnedFaded, &skinnedFaded, g_origSkinnedFaded) &&
                    hook(runtime, kMaterial, &material, g_origMaterial) && hook(runtime, kBeginVertices, &beginVertices, g_origBegin) &&
                    hook(runtime, kReserveVertices, &reserveVertices, g_origReserve) &&
                    hook(runtime, kEndVertices, &endVertices, g_origEnd) &&
                    hook(runtime, kUseTextures, &useTextures, g_origUseTextures) && hook(runtime, a.text, &text, g_origText) &&
                    hook(runtime, kGrade, &grade, g_origGrade) && hook(runtime, kGlow, &glow, g_origGlow) &&
                    hook(runtime, a.frameBlend, &frameBlend, g_origFrameBlend) &&
                    hook(runtime, a.lensBlur, &lensBlur, g_origLensBlur) && hook(runtime, kCapture, &capture, g_origCapture) &&
                    hook(runtime, kMovie, &movie, g_origMovie) &&
                    hook(runtime, kCopyPicture, &copyPicture, g_origCopyPicture) &&
                    hook(runtime, kBlurPicture, &blurPicture, g_origBlurPicture) && hook(runtime, kLoading, &loading, g_origLoading) &&
                    hook(runtime, kReadStatic, &readStatic, g_origReadStatic) &&
                    hook(runtime, kReadSkinned, &readSkinned, g_origReadSkinned) &&
                    hook(runtime, kFinishPose, &finishPose, g_origFinishPose) &&
                    hook(runtime, kEndScene, &endScene, g_origEndScene) && hook(runtime, a.kick, &kick, g_origKick);
    std::printf("[kz] bridge: %s \"%s\"\n", ok ? "publishing as" : "FAILED to install the hooks for", name.c_str());
}

bool kzBridgeTakeEvent(const SDL_Event &event)
{
    return g_windows.take(event);
}

void kzBridgePollInput()
{
    g_channel.input().poll();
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
    std::vector<uint8_t> ram(Guest::kRamSize);
    const Guest guest(ram.data());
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
        while (guest.word(table + slot * 0x1Cu))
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
    recorder.world(camera);
    recorder.viewBuilt(guest);
    recorder.fog({1u, 10.0f, 200.0f, 0.0f, 0.5f, 0x80112233u});
    recorder.draw(guest, StaticMesh, rock, entry);
    recorder.draw(guest, SkinnedMesh, rifle, entry);
    recorder.draw(guest, StaticMesh, shared, entry);
    recorder.draw(guest, StaticMesh, unknown, 0u); // neither the resource nor the matrix can be found
    recorder.world(camera + 0x100u); // a second player
    recorder.viewBuilt(guest);
    recorder.draw(guest, StaticMesh, rock, entry);
    recorder.complete(guest, 0u, 5u);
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
    { return frame->draws[i].file == file && frame->draws[i].offset == offset; };
    check(frame->drawCount == 4u && at(0, 1u, 0x1000u) && at(1, 0u, 0x2000u), "meshes are found in their files");
    check(at(2, 1u, 0x4000u), "the level's file is preferred");
    check(at(3, kNone, 0u) && frame->draws[3].matrix[0] == 0.0f, "unknown mesh");
    check(frame->draws[1].kind == SkinnedMesh && frame->draws[1].matrix[15] == 115.0f, "mesh kind and matrix");

    check(frame->objectCount == 0u && frame->draws[0].part == kNone, "no world, no objects");

    // The world: a crate on a moving platform, and a soldier with a gun, both drawn at a lower level of detail. Close up, the
    // soldier's body is a group.
    constexpr uint32_t world = 0x00500000u, bins = 0x00501000u, code = 0x00502000u, vtables = 0x00503000u;
    put(0x0055F0F8u, world);
    put(world + 0x20u, 3u);
    put(world + 0x28u, world + 0x100u);
    uint32_t classes = 0;
    // Makes a vtable whose class function returns this class.
    const auto addClass = [&](uint32_t classInfo)
    {
        const uint32_t function = code + classes * 0x10u, vtable = vtables + classes * 0x100u;
        ++classes;
        const uint32_t high = (classInfo + 0x8000u) >> 16;
        const uint32_t instructions[] = {0x3C020000u | high, 0x03E00008u, 0x24420000u | (classInfo & 0xFFFFu)};
        put(function, instructions);
        put(vtable + 0x14u, function);
        return vtable;
    };
    const auto addManager = [&](uint32_t index, uint32_t vtable, uint32_t object)
    {
        const uint32_t manager = world + 0x200u + index * 0x100u, bin = bins + index * 0x100u;
        put(world + 0x100u + index * 4u, manager);
        put(manager, vtable);
        put(manager + 0x10u, 1u);
        put(manager + 0x18u, bin);
        const uint32_t entry[] = {0u, 1u, 1u, bin + 0x10u};
        put(bin, entry);
        put(bin + 0x10u, object);
    };
    const auto matrix = [](float x, float y, float z)
    { return Matrix{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {x, y, z, 1}}}; };

    constexpr uint32_t crate = 0x00510000u, platform = 0x00511000u, crateModel = 0x00512000u, crateFar = 0x00512100u;
    addManager(0u, 0x00520B08u, crate);
    put(crate, addClass(0x00583020u));
    put(crate + 0x08u, platform);
    put(crate + 0x14u, 1u);
    put(crate + 0x20u, matrix(1, 2, 3));
    put(platform + 0x20u, matrix(10, 20, 30));
    put(crate + 0xC4u, crateModel);
    const auto addLods = [&](uint32_t model, uint32_t vtable, uint32_t list, uint32_t highest, uint32_t lowest)
    {
        put(model, vtable);
        put(model + list, 2u);
        put(model + list + 8u, model + 0x80u);
        put(model + 0x80u, highest);
        put(model + 0x84u, lowest);
    };
    addLods(crateModel, 0x0053ABB0u, 0x20u, rock, crateFar);

    constexpr uint32_t soldier = 0x00520000u, controller = 0x00521000u, body = 0x00522000u, bodyFar = 0x00522100u;
    constexpr uint32_t gun = 0x00523000u, pose = 0x00524000u, skeleton = 0x00525000u, letters = 0x00526000u;
    addManager(1u, 0x00528068u, soldier);
    put(soldier, addClass(0x00562080u));
    put(0x00562080u + 0x10u, 0x00562500u); // its base class
    put(soldier + 0x14u, 1u);
    put(soldier + 0x20u, matrix(100, 0, 0));
    put(soldier + 0x104u, controller);
    put(soldier + 0x4F4u, 1u);
    constexpr uint32_t bodyNear = 0x00522200u;
    addLods(body, 0x0053B8E8u, 0x24u, bodyNear, bodyFar);
    put(bodyNear, 0x00538210u);
    put(bodyNear + 0x3Cu, 1u);
    put(bodyNear + 0x44u, bodyNear + 0x80u);
    put(bodyNear + 0x80u, shared);
    for (const uint32_t mesh : {shared, bodyFar})
    {
        put(mesh, 0x0053BAC8u);
        put(mesh + 0x20u, skeleton);
    }
    put(controller + 0x24u, body);
    put(controller + 0x28u, 1u);
    put(controller + 0x30u, controller + 0x800u);
    put(controller + 0x800u, gun);
    put(controller + 0x3Cu, 1u);
    put(controller + 0x74u, pose);
    put(controller + 0x78u, 2u);
    put(controller + 0x7Cu, skeleton);
    put(pose, matrix(0, 0, 1));
    put(pose + 0x40u, matrix(0, 5, 1));
    put(skeleton + 0x3Cu, skeleton + 0x100u);
    put(skeleton + 0x107u, uint8_t{2});
    put(skeleton + 0x120u, skeleton + 0x200u);
    const char *boneNames[] = {"root", "gun_bone"};
    for (uint32_t i = 0; i < 2; ++i)
    {
        put(skeleton + 0x200u + i * 0x20u + 0x0Cu, letters + i * 0x40u);
        std::strcpy(reinterpret_cast<char *>(ram.data() + letters + i * 0x40u), boneNames[i]);
    }
    put(gun, 0x00539338u);
    put(gun + 0x24u, rifle);
    put(gun + 0x30u, matrix(0, 0, 0.5f));
    put(gun + 0x70u, letters + 0x100u);
    std::strcpy(reinterpret_cast<char *>(ram.data() + letters + 0x110u), "Gun_Bone");
    for (const uint32_t mesh : {rock, crateFar, rifle})
        put(mesh, 0x0053AEE0u);

    constexpr uint32_t flash = 0x00530000u;
    addManager(2u, 0x00530CB0u, flash);
    put(flash, addClass(0x00583710u));
    put(flash + 0x14u, 1u);
    put(flash + 0x20u, matrix(7, 8, 9));
    put(flash + 0xA0u, 4.0f);
    put(flash + 0xA4u, 0xFF102030u);
    put(flash + 0xA8u, 2.0f);

    put(rock + 0x10u, 0x39140002u);
    constexpr uint32_t crateEntry = 0x00540000u, soldierEntry = 0x00540080u;
    put(crateEntry + 0x10u, matrix(11, 22, 33));
    put(soldierEntry + 0x10u, matrix(100, 0, 0));
    put(soldierEntry + 0x74u, pose);
    recorder.world(camera);
    recorder.viewBuilt(guest);
    recorder.draw(guest, StaticMesh, crateFar, crateEntry);
    recorder.draw(guest, SkinnedMesh, bodyFar, soldierEntry);
    recorder.weapon();
    recorder.draw(guest, StaticMesh, rock, soldierEntry); // the crate's mesh, but somewhere else
    recorder.complete(guest, 1u, 6u);
    frame = recorder.take(1u);
    check(frame && frame->objectCount == 2u && frame->partCount == 3u && frame->lightCount == 1u, "objects and lights");
    if (!frame)
        return failures;
    check(frame->objects[0].address == crate && frame->objects[0].kind == StaticObject && frame->objects[0].partCount == 1u &&
              frame->objects[1].address == soldier && frame->objects[1].kind == ActorObject &&
              frame->objects[1].firstPart == 1u && frame->objects[1].partCount == 2u,
          "what the objects are");
    const auto isAt = [&](uint32_t part, uint32_t resource, float x, float y, float z)
    {
        const Mesh &mesh = frame->parts[part];
        return mesh.resource == resource && mesh.matrix[12] == x && mesh.matrix[13] == y && mesh.matrix[14] == z;
    };
    check(isAt(0, rock, 11, 22, 33) && frame->parts[0].file == 1u && frame->parts[0].offset == 0x1000u, "things on things");
    check(isAt(1, shared, 100, 0, 0) && isAt(2, rifle, 100, 5, 1.5f), "what a bone holds");
    const Mesh &skin = frame->parts[1];
    check(skin.boneCount == 2u && frame->bones[skin.firstBone + 1u].rows[3][1] == 5.0f &&
              frame->bones[skin.firstBone].rows[0][0] == 1.0f && frame->parts[2].boneCount == 0u,
          "pose");
    check(frame->draws[0].part == 0u && frame->draws[1].part == 1u && frame->draws[2].part == kNone && frame->draws[1].boneCount == 2u,
          "drawn meshes know their part");
    check(!frame->draws[1].flags && frame->draws[2].flags == WithWeapon, "what is drawn with the weapon");
    check(frame->draws[2].sortKey == 0x3914u && frame->parts[0].sortKey == 0x3914u && !frame->draws[0].sortKey, "the order of meshes");
    const Light &light = frame->lights[0];
    check(light.position[1] == 8.0f && light.range == 4.0f && light.intensity == 2.0f && light.colour == 0xFF102030u, "light");

    recorder.complete(guest, 0u, 6u);
    const Snapshot *empty = recorder.take(0u);
    check(empty && empty->flags == 0u && empty->drawCount == 0u && empty->objectCount == 0u && empty->boneCount == 0u &&
              empty->camera.object == 0u,
          "frames start empty");

    // The soldier has a head, and another one for talking.
    constexpr uint32_t person = 0x00560000u, face = 0x00561000u, talkingFace = 0x00562000u;
    put(soldier + 0x160u, person);
    put(person, addClass(0x00562480u));
    put(person + 0x34u, face);
    put(person + 0x38u, talkingFace);
    for (const uint32_t mesh : {face, talkingFace})
        put(mesh, 0x0053BAC8u);
    put(soldier + 0x110u, 4.0f); // its distance
    const auto hasHead = [&](uint32_t head)
    {
        recorder.world(camera);
        recorder.viewBuilt(guest);
        recorder.complete(guest, 0u, 7u);
        const Snapshot *now = recorder.take(0u);
        return now && now->partCount == 4u && now->parts[3].resource == head;
    };
    const bool isSilent = hasHead(face);
    put(soldier + 0x2A4u, 1u); // what it says
    const bool talks = hasHead(talkingFace);
    put(soldier + 0x110u, 5.0f);
    check(isSilent && talks && hasHead(face), "heads");

    // The soldier dies, and the crate is there twice.
    put(soldier + 0x484u, 0x00550000u); // its body
    const uint32_t crates[] = {0u, 2u, 2u, bins + 0x10u, crate, crate};
    put(bins, crates);
    recorder.world(camera);
    recorder.viewBuilt(guest);
    for (int i = 0; i < 3; ++i)
        recorder.draw(guest, StaticMesh, crateFar, crateEntry);
    recorder.complete(guest, 0u, 7u);
    const Snapshot *later = recorder.take(0u);
    check(later && later->objectCount == 2u && later->objects[1].address == crate, "the dead are left out");
    check(later && later->drawCount == 3u && later->draws[1].part != later->draws[2].part && later->draws[0].part != kNone &&
              later->draws[1].part != kNone && later->draws[2].part != kNone,
          "two things in the same place");

    std::vector<uint64_t> shared64(kMappingSize / sizeof(uint64_t) + 1u);
    initialise(shared64.data());
    const auto &header = *reinterpret_cast<const Header *>(shared64.data());
    check(header.magic == kMagic && header.running.load() == 1u && header.latest.load() == 0u, "header");
    for (uint64_t sequence = 1; sequence <= 4; ++sequence)
        publish(shared64.data(), *frame, sequence, 7u, 9u);
    const auto *slots = reinterpret_cast<const Snapshot *>(reinterpret_cast<const uint8_t *>(shared64.data()) + sizeof(Header));
    check(header.latest.load() == 4u && slots[1].lock.load() == 8u && slots[1].sequence == 4u && slots[2].sequence == 2u,
          "the newest frame replaces the oldest");
    check(slots[1].sentAt == 7u && slots[1].gsFrame == 9u && slots[1].draws[2].part == kNone && slots[1].partCount == 3u &&
              slots[1].parts[2].resource == rifle && slots[1].bones[skin.firstBone + 1u].rows[3][1] == 5.0f &&
              slots[1].lights[0].range == 4.0f,
          "published contents");

    // The frame in which the game keeps a picture shows nothing.
    recorder.capture();
    recorder.complete(guest, 0u, 5u);
    check(!recorder.take(0u), "a frame that keeps a picture is left out");
    recorder.complete(guest, 0u, 5u);
    frame = recorder.take(0u);
    check(frame && frame->captures == 1u, "kept pictures are counted");

    // A menu loads its models from a Core file. One of them is at the address of a mesh that a level streams in later.
    constexpr uint32_t archive = 0x00570000u, coreName = 0x00571000u, colours = 0x00573000u;
    const char *core = "cache:Lumps/MenuScript.FrontEnd.core";
    put(archive + 0x18u, archive + 0x100u);
    put(archive + 0x110u, coreName);
    std::strcpy(reinterpret_cast<char *>(ram.data() + coreName + 0x10u), core);
    recorder.coreMeshes().loaded(guest, unknown, archive, 0x00542264u);
    recorder.coreMeshes().loaded(guest, crateFar, archive, 0x005427EAu);
    put(manager + 0x28u, 0u);
    recorder.complete(guest, 0u, 5u);
    frame = recorder.take(0u);
    check(frame && frame->flags == 0u && frame->fileCount == 1u && std::strcmp(frame->files[0], core) == 0, "Core files are listed in advance");
    put(manager + 0x28u, files);
    recorder.complete(guest, 0u, 5u);
    frame = recorder.take(0u);
    check(frame && frame->flags == 0u && frame->fileCount == 2u, "a menu over a level needs no Core files");

    std::vector<uint8_t> scratchpad(PS2_SCRATCHPAD_SIZE);
    const Guest menu(ram.data(), scratchpad.data());
    const uint32_t is3D = 1u;
    const Matrix projection = {{{1, 0, 0, 0}, {0, 1.25f, 0, 1}, {0, 0, 2, 0}, {0, -0.5f, 0, 0}}};
    std::memcpy(scratchpad.data() + 0x3A8Cu, &is3D, sizeof(is3D));
    std::memcpy(scratchpad.data() + 0x3A90u, &projection, sizeof(projection));
    put(crateEntry + 0x68u, colours);
    put(entry + 0x68u, colours + 24u); // black
    for (uint32_t i = 0; i < 24u; ++i)
        put(colours + i, static_cast<uint8_t>(i));
    recorder.draw(menu, StaticMesh, unknown, crateEntry);
    recorder.draw(menu, StaticMesh, rock, entry); // the light of the first one counts
    recorder.complete(menu, 0u, 5u);
    frame = recorder.take(0u);
    check(frame && frame->flags == HasModels && frame->drawCount == 2u && at(0, 2u, 0x00542264u) && at(1, 1u, 0x1000u), "models of a menu");
    check(frame && frame->modelLight[0][1] == 1u && frame->modelLight[5][3] == 23u, "light of a menu's models");

    put(archive + 0x3Cu, 4u);
    recorder.coreMeshes().loaded(guest, unknown, archive, 0x00542264u);
    recorder.draw(menu, StaticMesh, unknown, crateEntry);
    recorder.complete(menu, 0u, 5u);
    frame = recorder.take(0u);
    check(frame && at(0, kNone, 0u), "a streamed mesh takes the place of a menu's");
    recorder.world(camera);
    recorder.viewBuilt(guest);
    recorder.complete(guest, 0u, 5u);
    frame = recorder.take(0u);
    check(frame && frame->fileCount == 2u && frame->modelLight[5][3] == 0u, "a world has only its streams");

    // The first frame of a level: the game sets a camera without drawing, and then draws from another one.
    recorder.world(camera + 0x100u);
    recorder.viewBuilt(guest);
    recorder.world(camera);
    recorder.viewBuilt(guest);
    recorder.fog({});
    recorder.draw(guest, StaticMesh, rock, entry);
    recorder.complete(guest, 0u, 5u);
    frame = recorder.take(0u);
    check(frame && frame->flags == (HasCamera | HasFog) && frame->camera.object == camera && frame->drawCount == 1u,
          "a camera without a picture does not count");
    return failures + shapesSelfTest() + inputSelfTest() + windowSelfTest();
}
