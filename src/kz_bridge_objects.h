#pragma once

// The part of the external renderer's link that lists what is in the world, seen or not: objects with their meshes and
// poses, and lights that come and go. It reads the game's own object managers, so that a renderer also knows about
// things outside the picture, which still cast shadows and show up in mirrors.

#include "kz_bridge_format.h"
#include "kz_bridge_guest.h"

#include <cstdint>
#include <vector>

namespace kz_bridge
{
    // Rows as in the game's memory: a point times this.
    struct Matrix
    {
        float rows[4][4];
    };

    class ObjectReader
    {
    public:
        // Fills objects, parts, bones, lights and weapon, and tells the drawn meshes which part they show. The files of
        // the parts are left to the caller.
        // `view` is what draws the first-person weapon (firstPersonView), or 0.
        void read(const Guest &guest, Snapshot &frame, uint32_t view);

    private:
        struct Pose
        {
            uint32_t matrices = 0; // 0x40 bytes each
            uint32_t count = 0;
            uint32_t skeleton = 0;
        };
        // A mesh that shows a part, or some of its neighbours, at a greater distance.
        struct Alternative
        {
            uint32_t resource;
            uint32_t part;
            Matrix matrix;
        };

        void readObject(uint32_t kind, uint32_t object);
        void readActor(uint32_t object, uint32_t kind);
        void readWeapon();
        void readLight(uint32_t light);
        bool begin(ObjectKind kind, uint32_t address, uint32_t flags = 0);
        // The middle of the box around an object. False if the game has none.
        bool findMiddle(uint32_t object, float (&middle)[3]) const;
        void end();
        void addModel(uint32_t resource, const Matrix &matrix, const Pose &pose, uint32_t depth = 0);
        void addLods(uint32_t count, uint32_t list, const Matrix &matrix, const Pose &pose, uint32_t depth);
        void addMesh(MeshKind kind, uint32_t resource, const Matrix &matrix);
        // The main model, and with it what the bones hold.
        void addModelSet(uint32_t controller, const Matrix &matrix, bool withHeld);
        void addWheels(uint32_t object, const Matrix &matrix, const Pose &pose);
        void addBones(const Pose &pose);
        void explainDraws();

        Pose poseOf(uint32_t controller) const;
        Matrix worldMatrix(uint32_t object) const;
        uint32_t findBone(uint32_t skeleton, uint32_t name) const;
        uint32_t classOf(uint32_t object) const;
        bool isA(uint32_t classInfo, uint32_t base) const;
        uint32_t kindOf(uint32_t classInfo) const;

        const Guest *m_guest = nullptr;
        Snapshot *m_frame = nullptr;
        uint32_t m_game = 0;
        uint32_t m_view = 0;
        uint32_t m_firstBone = 0; // of the current object's pose
        uint32_t m_boneCount = 0;
        uint32_t m_shows = kNone;                // the part that the next meshes are alternatives of
        std::vector<Alternative> m_alternatives; // in the order of their parts
        std::vector<uint32_t> m_heads;           // first drawn mesh of each hash
        std::vector<uint32_t> m_next;            // the next one after each
    };

    // The game only knows it while it draws.
    uint32_t firstPersonView(const Guest &guest);

    // Adds the bones of a pose in the game's memory. Returns how many there are: all or none.
    uint32_t copyBones(const Guest &guest, Snapshot &frame, uint32_t matrices, uint32_t count);

    // How many bones a skeleton has.
    uint32_t skeletonSize(const Guest &guest, uint32_t skeleton);
}
