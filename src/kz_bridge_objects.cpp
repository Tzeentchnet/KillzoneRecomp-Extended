#include "kz_bridge_objects.h"
#include "kz_addrs.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <string_view>
#include <utility>

// What is read, and where (SCUS-97402; found with Ghidra and checked against the meshes that the game draws):
//   World *0x55F0F8: +0x20 number of managers, +0x28 their addresses. A manager has +0x10 bins at +0x18, one for each class
//   of objects: {hash, count, capacity, addresses of the objects}. The objects are never moved.
//   Object: vtable, whose function at +0x14 returns the class; class +0x10 is the base class.
//   Node (everything with a place): +0x08 parent, +0x14 bit 0 visible, +0x20 matrix, relative to the parent.
//   Mesh resources: see addModel. The game hands the skeleton of the whole object down to each part before it draws it, so
//   parts that a bone holds look their bone up by its name.
//   Pose: +0x04 matrices, +0x08 count, +0x0C skeleton, +0x5C state (3 = the matrices are up to date).
//   Skeleton: +0x3C block {+0x06 number of attachments, +0x07 number of bones, +0x20 bones: records of 0x20 bytes with the
//   address of the name at +0x0C, +0x24 attachments: see addWheels}.
namespace kz_bridge
{
    namespace
    {
        constexpr uint32_t kWorldPtr = 0x0055F0F8u;
        constexpr uint32_t kObjectManager = 0x00520B08u; // vtables
        constexpr uint32_t kEntityManager = 0x00528068u;
        constexpr uint32_t kLightingManager = 0x00530CB0u;

        // Classes
        constexpr uint32_t kStaticMeshInstance = 0x00583020u;
        constexpr uint32_t kCollisionMeshInstance = 0x0058FA40u;
        constexpr uint32_t kPhysicsMeshInstance = 0x005904E8u;
        constexpr uint32_t kPhysicsObjectInstance = 0x00560FD0u;
        constexpr uint32_t kSkinnedMeshInstance = 0x0058BA90u;
        constexpr uint32_t kDeadHumanoidRagdoll = 0x005616E0u;
        constexpr uint32_t kAnimatedEntity = 0x00563010u;
        constexpr uint32_t kWheeledVehicle = 0x00562A80u;
        constexpr uint32_t kHumanoidActor = 0x00562500u;
        constexpr uint32_t kHumanoidActorResource = 0x00562480u;
        constexpr uint32_t kDestructibleObject = 0x00560C30u;
        constexpr uint32_t kBreakableObject = 0x00563A80u;
        constexpr uint32_t kPickup = 0x005644B0u;
        constexpr uint32_t kWeaponPickup = 0x00567128u;
        constexpr uint32_t kProjectile = 0x00566528u;
        constexpr uint32_t kSensor = 0x00566928u;
        constexpr uint32_t kDynamicOmniLight = 0x00583710u;
        constexpr uint32_t kKnownClasses[] = {
            kStaticMeshInstance, kCollisionMeshInstance, kPhysicsMeshInstance, kPhysicsObjectInstance, kSkinnedMeshInstance,
            kDeadHumanoidRagdoll, kHumanoidActor, kWheeledVehicle, kAnimatedEntity, kDestructibleObject, kBreakableObject,
            kPickup, kWeaponPickup, kProjectile, kSensor, kDynamicOmniLight,
        };

        // What returns the box around an object in the world, by its place in the vtable. Both functions keep the box in the
        // object: six floats, first the lower corner.
        constexpr uint32_t kGeometryBox = 0x003107A8u; // at +0x68, box at +0xA0
        constexpr uint32_t kEntityBox = 0x00243A20u;   // at +0x78, box at +0xB0

        // Vtables of the mesh resources
        constexpr uint32_t kRegularStatic = 0x0053AEE0u;
        constexpr uint32_t kRegularSkinned = 0x0053BAC8u;
        constexpr uint32_t kLodStatic = 0x0053ABB0u;
        constexpr uint32_t kLodSkinned = 0x0053B8E8u;
        constexpr uint32_t kMultiStatic = 0x0053AD88u;
        constexpr uint32_t kMultiSkinned = 0x00538210u;
        constexpr uint32_t kLinkedStatic = 0x00539338u;
        constexpr uint32_t kBlendShape = 0x00538A70u;

        constexpr uint32_t kPoseReady = 3u;
        constexpr uint32_t kMaxPoseBones = 255u; // the count is a byte
        constexpr uint32_t kBlack = 0xFF000000u;
        constexpr uint32_t kHashSize = 2048u;

        uint32_t hashResource(uint32_t resource) { return (resource >> 4) * 0x9E3779B1u >> 21; }

        Matrix operator*(const Matrix &a, const Matrix &b)
        {
            Matrix out{};
            for (int row = 0; row < 4; ++row)
                for (int column = 0; column < 4; ++column)
                    for (int i = 0; i < 4; ++i)
                        out.rows[row][column] += a.rows[row][i] * b.rows[i][column];
            return out;
        }

        bool isClose(const float (&a)[16], const float (&b)[16])
        {
            for (int i = 0; i < 16; ++i)
                if (!(std::fabs(a[i] - b[i]) <= 0.001f))
                    return false;
            return true;
        }
    }

    uint32_t skeletonSize(const Guest &guest, uint32_t skeleton)
    {
        const uint32_t block = skeleton ? guest.word(skeleton + 0x3Cu) : 0u;
        return block ? guest.read<uint8_t>(block + 7u) : 0u;
    }

    uint32_t copyBones(const Guest &guest, Snapshot &frame, uint32_t matrices, uint32_t count)
    {
        if (!matrices || count == 0u || count > kMaxPoseBones)
            return 0;
        if (count > kMaxBones - frame.boneCount)
        {
            ++frame.dropped;
            return 0;
        }
        float source[kMaxPoseBones][4][4];
        if (!guest.copy(matrices, source, count * sizeof(source[0])))
            return 0;
        for (uint32_t i = 0; i < count; ++i)
            for (int row = 0; row < 4; ++row)
                std::copy_n(source[i][row], 3, frame.bones[frame.boneCount + i].rows[row]);
        frame.boneCount += count;
        return count;
    }

    uint32_t firstPersonView(const Guest &guest)
    {
        const uint32_t game = guest.word(kzAddrs().gameObjectPtr);
        return game ? guest.word(game + 0x164u) : 0u;
    }

    void ObjectReader::read(const Guest &guest, Snapshot &frame, uint32_t view)
    {
        m_guest = &guest;
        m_frame = &frame;
        m_alternatives.clear();
        m_game = guest.word(kzAddrs().gameObjectPtr);
        m_view = view;

        const uint32_t world = guest.word(kWorldPtr);
        const uint32_t managers = guest.word(world + 0x28u);
        const uint32_t managerCount = world && managers ? std::min(guest.word(world + 0x20u), 64u) : 0u;
        for (uint32_t i = 0; i < managerCount; ++i)
        {
            const uint32_t manager = guest.word(managers + i * 4u);
            const uint32_t vtable = guest.word(manager);
            if (vtable != kObjectManager && vtable != kEntityManager && vtable != kLightingManager)
                continue;
            const uint32_t binCount = std::min(guest.word(manager + 0x10u), 1024u);
            for (uint32_t bin = 0; bin < binCount; ++bin)
            {
                struct
                {
                    uint32_t hash, count, capacity, objects;
                } entry{};
                if (!guest.copy(guest.word(manager + 0x18u) + bin * sizeof(entry), &entry, sizeof(entry)) || !entry.count)
                    continue;
                const uint32_t kind = kindOf(classOf(guest.word(entry.objects)));
                for (uint32_t k = 0; kind && k < std::min(entry.count, 0x10000u); ++k)
                    readObject(kind, guest.word(entry.objects + k * 4u));
            }
        }
        readWeapon();
        explainDraws();
    }

    void ObjectReader::readObject(uint32_t kind, uint32_t object)
    {
        const Guest &guest = *m_guest;
        if (!(guest.word(object + 0x14u) & 1u))
            return;
        // Objects with one model and no bones
        ObjectKind shownAs = StaticObject;
        uint32_t model = 0;
        switch (kind)
        {
        case kDynamicOmniLight:
            readLight(object);
            return;
        case kAnimatedEntity:
        case kHumanoidActor:
        case kWheeledVehicle:
            readActor(object, kind);
            return;
        case kSkinnedMeshInstance:
            if (guest.word(object + 0x12Cu) == kPoseReady && begin(AnimatedObject, object))
            {
                const Pose pose{guest.word(object + 0xD4u), guest.word(object + 0xD8u), guest.word(object + 0xDCu)};
                addBones(pose);
                addModel(guest.word(object + 0xC4u), worldMatrix(object), pose);
                end();
            }
            return;
        case kDeadHumanoidRagdoll:
            if (begin(BodyObject, object))
            {
                const uint32_t skeleton = guest.word(guest.word(object + 0x1F0u) + 0x20u);
                const Pose pose{guest.word(object + 0x1E8u), guest.word(object + 0x1E0u), skeleton};
                const uint32_t models = guest.word(object + 0x1FCu);
                addBones(pose);
                for (uint32_t i = 0; i < std::min(guest.word(object + 0x1F4u), 64u); ++i)
                    addModel(guest.word(models + i * 4u), worldMatrix(object), pose);
                end();
            }
            return;
        case kStaticMeshInstance:
            model = guest.word(object + 0xC4u);
            break;
        case kCollisionMeshInstance:
            model = guest.word(object + 0x138u);
            break;
        case kPhysicsMeshInstance:
            if (begin(PhysicsObject, object))
            {
                addModel(guest.word(object + 0x15Cu), guest.read<Matrix>(object + 0x160u) * worldMatrix(object), {});
                end();
            }
            return;
        case kPhysicsObjectInstance:
            shownAs = PhysicsObject;
            model = guest.word(guest.word(object + 0x144u) + 0x10u);
            break;
        case kDestructibleObject:
        {
            // 0 whole, 1 breaking (its effect is drawn instead), 2 destroyed
            const uint32_t resource = guest.word(object + 0x188u), state = guest.word(object + 0x194u);
            shownAs = DestructibleObject;
            model = !resource || state == 1u ? 0u : guest.word(resource + (state == 0u ? 0x10u : 0x14u));
            break;
        }
        case kBreakableObject:
            shownAs = DestructibleObject;
            model = guest.word(object + (guest.read<float>(object + 0x1D8u) > 0.0f ? 0x110u : 0x114u));
            break;
        case kPickup:
            shownAs = PickupObject;
            model = guest.read<uint8_t>(object + 0x74u) ? guest.word(object + 0x114u) : 0u;
            break;
        case kWeaponPickup:
            shownAs = PickupObject;
            model = guest.word(guest.word(object + 0x110u) + 0x10u);
            break;
        case kProjectile:
            shownAs = ProjectileObject;
            model = guest.word(guest.word(object + 0x100u) + 0x54u);
            break;
        case kSensor:
            shownAs = SensorObject;
            if (guest.word(object + 0x12Cu) != 4u && !guest.word(object + 0x158u))
                model = guest.word(guest.word(object + 0x100u) + 0x10u);
            break;
        default:
            return;
        }
        if (model && begin(shownAs, object))
        {
            addModel(model, worldMatrix(object), {});
            end();
        }
    }

    void ObjectReader::readActor(uint32_t object, uint32_t kind)
    {
        const bool isHumanoid = kind == kHumanoidActor;
        const Guest &guest = *m_guest;
        const uint32_t controller = guest.word(object + 0x104u);
        const bool isOwn = m_view && guest.word(m_view + 0x31Cu) == object && !(guest.word(m_view + 0x18u) & 2u);
        // The dead stay in the list, but as soon as they have a body, only that is drawn.
        const bool hasBody = isHumanoid && guest.word(object + 0x484u);
        if (hasBody || !controller || !begin(ActorObject, object, isOwn ? OwnBody : 0u))
            return;
        const Matrix matrix = worldMatrix(object);
        addModelSet(controller, matrix, !isHumanoid || guest.read<uint8_t>(object + 0x4F4u));
        if (isHumanoid)
        {
            // The head is a model of its own that moves with the same bones. While the character talks close to the camera,
            // it is another one, which has expressions (0x225EA8).
            const uint32_t resource = guest.word(object + 0x160u);
            if (resource && isA(classOf(resource), kHumanoidActorResource))
            {
                const uint32_t talking = guest.word(resource + 0x38u);
                const bool talks = talking && guest.word(object + 0x2A4u) && guest.read<float>(object + 0x110u) < 4.5f;
                addModel(talks ? talking : guest.word(resource + 0x34u), matrix, poseOf(controller));
            }
        }
        if (kind == kWheeledVehicle && !guest.word(object + 0x290u))
            addWheels(object, matrix, poseOf(controller));
        end();
    }

    // As in 0x238758.
    void ObjectReader::addWheels(uint32_t object, const Matrix &matrix, const Pose &pose)
    {
        const Guest &guest = *m_guest;
        struct Wheel
        {
            uint32_t attachment;
            float angle, height;
        };
        struct Attachment
        {
            Matrix matrix; // relative to the bone
            uint32_t name, bone, unknown[2];
        };
        const uint32_t block = guest.word(pose.skeleton + 0x3Cu), wheels = guest.word(object + 0x32Cu);
        const uint32_t attachments = guest.word(block + 0x24u), attachmentCount = guest.read<uint8_t>(block + 6u);
        for (uint32_t i = 0; i < std::min(guest.word(object + 0x324u), 32u); ++i)
        {
            Wheel wheel = guest.read<Wheel>(wheels + i * sizeof(Wheel));
            if (wheel.attachment >= attachmentCount)
                continue;
            const Attachment attachment = guest.read<Attachment>(attachments + wheel.attachment * sizeof(Attachment));
            if (attachment.bone >= pose.count)
                continue;
            Matrix place = attachment.matrix * guest.read<Matrix>(pose.matrices + attachment.bone * sizeof(Matrix));
            for (int row = 0; row < 3; ++row)
            {
                float(&axis)[4] = place.rows[row];
                const float length = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
                for (int column = 0; length > 0.0f && column < 3; ++column)
                    axis[column] /= length;
            }
            if (place.rows[2][2] < 0.0f) // on the other side it is upside down
                wheel = {wheel.attachment, -wheel.angle, -wheel.height};
            const float cosine = std::cos(wheel.angle), sine = std::sin(wheel.angle);
            const Matrix turn{{{1, 0, 0, 0}, {0, cosine, sine, 0}, {0, -sine, cosine, 0}, {0, 0, wheel.height, 1}}};
            addModel(guest.word(object + 0x320u), turn * place * matrix, {});
        }
    }

    void ObjectReader::readWeapon()
    {
        const Guest &guest = *m_guest;
        const uint32_t controller = m_view ? guest.word(m_view + 0x0Cu) : 0u;
        const uint32_t actor = m_view ? guest.word(m_view + 0x31Cu) : 0u;
        if (!(m_frame->flags & HasCamera) || !controller || !actor || (guest.word(m_view + 0x18u) & 2u) ||
            guest.word(actor + 0x454u) == 2u || !begin(WeaponObject, m_view))
            return;
        addModelSet(controller, guest.read<Matrix>(m_view + 0xA0u), guest.read<uint8_t>(actor + 0x4F4u) != 0);
        end();
        // As in 0x220018. The zoom of the weapon is not the zoom of the camera.
        const float aspect = guest.read<float>(guest.word(m_view + 0x3Cu) + 0x74u), zoom = guest.read<float>(actor + 0x44Cu);
        const float widescreen = guest.word(m_game + 0x34u) ? 4.0f / 3.0f : 1.0f;
        if (aspect > 0.0f && zoom > 0.0f)
        {
            m_frame->weapon = {0.01f, widescreen * 60.0f / aspect / zoom};
            m_frame->flags |= HasWeapon;
        }
    }

    void ObjectReader::readLight(uint32_t light)
    {
        const Matrix matrix = worldMatrix(light);
        Light out{};
        out.address = light;
        std::copy_n(matrix.rows[3], 3, out.position);
        out.range = m_guest->read<float>(light + 0xA0u);
        out.colour = m_guest->word(light + 0xA4u);
        out.intensity = m_guest->read<float>(light + 0xA8u);
        if (!(out.range >= 0.01f) || out.colour == kBlack)
            return;
        if (m_frame->lightCount == kMaxLights)
            ++m_frame->dropped;
        else
            m_frame->lights[m_frame->lightCount++] = out;
    }

    bool ObjectReader::begin(ObjectKind kind, uint32_t address, uint32_t flags)
    {
        if (m_frame->objectCount == kMaxObjects)
        {
            ++m_frame->dropped;
            return false;
        }
        Object &object = m_frame->objects[m_frame->objectCount];
        object = {address, kind, flags, m_frame->partCount, 0u, {}};
        if (findMiddle(address, object.middle))
            object.flags |= HasMiddle;
        m_firstBone = m_frame->boneCount;
        m_boneCount = 0;
        return true;
    }

    bool ObjectReader::findMiddle(uint32_t object, float (&middle)[3]) const
    {
        const uint32_t vtable = m_guest->word(object);
        const uint32_t place = m_guest->word(vtable + 0x68u) == kGeometryBox ? 0xA0u
                               : m_guest->word(vtable + 0x78u) == kEntityBox ? 0xB0u
                                                                             : 0u;
        float box[2][3];
        if (!place || !m_guest->copy(object + place, box, sizeof(box)))
            return false;
        float size = 0.0f;
        for (int axis = 0; axis < 3; ++axis)
        {
            const float length = box[1][axis] - box[0][axis];
            if (!(length >= 0.0f && length < 1e6f)) // also if it is not a number
                return false;
            size += length;
            middle[axis] = (box[0][axis] + box[1][axis]) / 2.0f;
        }
        return size > 0.0f; // otherwise the game has not needed it yet
    }

    // Objects without meshes do not count.
    void ObjectReader::end()
    {
        Object &object = m_frame->objects[m_frame->objectCount];
        object.partCount = m_frame->partCount - object.firstPart;
        if (object.partCount)
            ++m_frame->objectCount;
        else
            m_frame->boneCount = m_firstBone;
    }

    void ObjectReader::addBones(const Pose &pose)
    {
        m_boneCount = copyBones(*m_guest, *m_frame, pose.matrices, pose.count);
    }

    ObjectReader::Pose ObjectReader::poseOf(uint32_t controller) const
    {
        const Guest &guest = *m_guest;
        return {guest.word(controller + 0x74u), guest.word(controller + 0x78u), guest.word(controller + 0x7Cu)};
    }

    void ObjectReader::addModelSet(uint32_t controller, const Matrix &matrix, bool withHeld)
    {
        const Guest &guest = *m_guest;
        const uint32_t model = guest.word(controller + 0x24u);
        const Pose pose = poseOf(controller);
        if (!model || !guest.word(controller + 0x3Cu))
            return;
        addBones(pose);
        if (!m_boneCount)
            return;
        addModel(model, matrix, pose);
        const uint32_t held = guest.word(controller + 0x30u);
        for (uint32_t i = 0; withHeld && i < std::min(guest.word(controller + 0x28u), 64u); ++i)
            addModel(guest.word(held + i * 4u), matrix, pose);
    }

    void ObjectReader::addModel(uint32_t resource, const Matrix &matrix, const Pose &pose, uint32_t depth)
    {
        const Guest &guest = *m_guest;
        if (!resource || depth > 4u)
            return;
        const auto addList = [&](uint32_t count, uint32_t list)
        {
            for (uint32_t i = 0; i < std::min(count, 256u); ++i)
                addModel(guest.word(list + i * 4u), matrix, pose, depth + 1u);
        };
        switch (guest.word(resource))
        {
        case kRegularStatic:
            addMesh(StaticMesh, resource, matrix);
            break;
        case kRegularSkinned:
            addMesh(SkinnedMesh, resource, matrix);
            break;
        case kLodStatic:
            addLods(guest.word(resource + 0x20u), guest.word(resource + 0x28u), matrix, pose, depth + 1u);
            break;
        case kLodSkinned:
            addLods(guest.word(resource + 0x24u), guest.word(resource + 0x2Cu), matrix, pose, depth + 1u);
            break;
        case kMultiStatic:
            addList(guest.word(resource + 0x38u), guest.word(resource + 0x40u));
            break;
        case kMultiSkinned:
            addList(guest.word(resource + 0x3Cu), guest.word(resource + 0x44u));
            break;
        case kLinkedStatic: // a bone holds it
        {
            const uint32_t bone = findBone(pose.skeleton, guest.word(resource + 0x70u));
            if (bone < pose.count)
            {
                const Matrix local = guest.read<Matrix>(resource + 0x30u);
                const Matrix held = guest.read<Matrix>(pose.matrices + bone * sizeof(Matrix));
                addModel(guest.word(resource + 0x24u), local * held * matrix, {}, depth + 1u);
            }
            break;
        }
        case kBlendShape: // a face; this is the one without an expression
        {
            const uint32_t first = m_frame->partCount;
            addModel(guest.word(resource + 0x70u), matrix, pose, depth + 1u);
            for (uint32_t i = first; i < m_frame->partCount; ++i)
                m_frame->parts[i].flags |= BlankFace;
            break;
        }
        default:
            break;
        }
    }

    // The first model is the one for the shortest distance. Its meshes are the parts. The others are only needed to
    // recognise what the game draws.
    void ObjectReader::addLods(uint32_t count, uint32_t list, const Matrix &matrix, const Pose &pose, uint32_t depth)
    {
        const uint32_t part = m_frame->partCount, shows = m_shows;
        for (uint32_t i = 0; i < std::min(count, 16u); ++i)
        {
            addModel(m_guest->word(list + i * 4u), matrix, pose, depth);
            if (m_shows == kNone && m_frame->partCount == part)
                return;
            m_shows = shows == kNone ? part : shows;
        }
        m_shows = shows;
    }

    void ObjectReader::addMesh(MeshKind kind, uint32_t resource, const Matrix &matrix)
    {
        if (!resource || (kind == SkinnedMesh && !m_boneCount))
            return;
        if (m_shows != kNone)
        {
            m_alternatives.push_back({resource, m_shows, matrix});
            return;
        }
        if (m_frame->partCount == kMaxParts)
        {
            ++m_frame->dropped;
            return;
        }
        Mesh &out = m_frame->parts[m_frame->partCount];
        out = {};
        out.kind = kind;
        out.file = kNone;
        out.resource = resource;
        out.sortKey = m_guest->half(resource + kSortKey);
        out.part = m_frame->partCount++;
        if (kind == SkinnedMesh)
        {
            out.firstBone = m_firstBone;
            out.boneCount = m_boneCount;
        }
        std::copy_n(matrix.rows[0], 16, out.matrix);
    }

    // Finds the part that each drawn mesh shows. There are fewer drawn meshes than parts, so they go into the table.
    void ObjectReader::explainDraws()
    {
        Snapshot &frame = *m_frame;
        m_heads.assign(kHashSize, kNone);
        m_next.resize(frame.drawCount);
        for (uint32_t i = 0; i < frame.drawCount; ++i)
        {
            uint32_t &head = m_heads[hashResource(frame.draws[i].resource)];
            m_next[i] = std::exchange(head, i);
            frame.draws[i].part = kNone;
        }
        const auto isSamePose = [&](const Mesh &a, const Mesh &b)
        {
            const Bone *bones = frame.bones;
            return a.boneCount == b.boneCount &&
                   std::memcmp(bones + a.firstBone, bones + b.firstBone, a.boneCount * sizeof(Bone)) == 0;
        };
        // The same model can be in the same place several times, as with mines and with soldiers in a vehicle. So each first
        // gets one draw with its own pose.
        for (const bool isFirst : {true, false})
        {
            const auto explain = [&](uint32_t part, uint32_t resource, const float(&matrix)[16])
            {
                for (uint32_t i = m_heads[hashResource(resource)]; i != kNone; i = m_next[i])
                {
                    Mesh &draw = frame.draws[i];
                    if (draw.resource != resource || draw.part != kNone || !isClose(draw.matrix, matrix) ||
                        (isFirst && !isSamePose(draw, frame.parts[part])))
                        continue;
                    draw.part = part;
                    if (isFirst)
                        break;
                }
            };
            for (uint32_t part = 0; part < frame.partCount; ++part)
                explain(part, frame.parts[part].resource, frame.parts[part].matrix);
            for (const Alternative &other : m_alternatives)
            {
                float matrix[16];
                std::copy_n(other.matrix.rows[0], 16, matrix);
                explain(other.part, other.resource, matrix);
            }
        }
    }

    // As in 0x3C9CB8.
    Matrix ObjectReader::worldMatrix(uint32_t object) const
    {
        Matrix out = m_guest->read<Matrix>(object + 0x20u);
        uint32_t parent = m_guest->word(object + 0x08u);
        for (int depth = 0; parent && depth < 8; ++depth)
        {
            out = out * m_guest->read<Matrix>(parent + 0x20u);
            parent = m_guest->word(parent + 0x08u);
        }
        return out;
    }

    // Capital letters do not matter. Returns kNone if there is no such bone. `name` is a string object of the game.
    uint32_t ObjectReader::findBone(uint32_t skeleton, uint32_t name) const
    {
        struct Text
        {
            char letters[64];
            std::string_view lower()
            {
                const std::string_view text(letters, strnlen(letters, sizeof(letters)));
                std::transform(text.begin(), text.end(), letters, [](char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; });
                return text;
            }
        };
        if (!skeleton || !name)
            return kNone;
        Text wanted = m_guest->read<Text>(name + 0x10u);
        const std::string_view wantedName = wanted.lower();
        const uint32_t records = m_guest->word(m_guest->word(skeleton + 0x3Cu) + 0x20u);
        const uint32_t count = skeletonSize(*m_guest, skeleton);
        for (uint32_t i = 0; i < count; ++i)
        {
            Text found = m_guest->read<Text>(m_guest->word(records + i * 0x20u + 0x0Cu));
            if (found.lower() == wantedName)
                return i;
        }
        return kNone;
    }

    // The function that returns the class only loads a constant: lui, and addiu in one of the next instructions.
    uint32_t ObjectReader::classOf(uint32_t object) const
    {
        uint32_t code[4]{};
        const uint32_t vtable = object ? m_guest->word(object) : 0u;
        if (!vtable || !m_guest->copy(m_guest->word(vtable + 0x14u), code, sizeof(code)))
            return 0;
        uint32_t high = 0;
        for (const uint32_t instruction : code)
        {
            if (instruction >> 16 == 0x3C02u) // lui $v0
                high = instruction << 16;
            else if (instruction >> 16 == 0x2442u && high) // addiu $v0, $v0
                return high + static_cast<uint32_t>(static_cast<int16_t>(instruction));
        }
        return 0;
    }

    bool ObjectReader::isA(uint32_t classInfo, uint32_t base) const
    {
        for (int depth = 0; classInfo && depth < 16; ++depth)
        {
            if (classInfo == base)
                return true;
            classInfo = m_guest->word(classInfo + 0x10u);
        }
        return false;
    }

    // The closest base class that readObject knows, or 0.
    uint32_t ObjectReader::kindOf(uint32_t classInfo) const
    {
        for (int depth = 0; classInfo && depth < 16; ++depth)
        {
            if (std::find(std::begin(kKnownClasses), std::end(kKnownClasses), classInfo) != std::end(kKnownClasses))
                return classInfo;
            classInfo = m_guest->word(classInfo + 0x10u);
        }
        return 0;
    }
}
