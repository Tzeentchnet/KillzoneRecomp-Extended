#pragma once

// The part of the external renderer's link that lists what the game draws without a mesh: the HUD, menus, text, particles,
// coronas and decals. All of it goes through a few functions that take a handful of vertices at a time, and those are read
// here just before they go to the GS. The textures are copied from the game's memory, because many are made or changed
// while the game runs.

#include "kz_bridge_format.h"
#include "kz_bridge_guest.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace kz_bridge
{
    // Copies textures into the ring once, and again before they get overwritten.
    class TextureWriter
    {
    public:
        // Null: textures are described, but copied nowhere.
        void open(TextureRing *ring) { m_ring = ring; }
        void nextFrame() { ++m_frame; }

        // `texture` is the game's CHwTexture and `palette` the palette to use with it. Returns false if there is nothing that
        // could be shown.
        bool describe(const Guest &guest, uint32_t texture, uint32_t palette, Texture &out);

    private:
        struct Known
        {
            Texture texture{};
            uint64_t contents = 0; // hash of a part of them
            uint64_t checked = 0;  // the frame when they were last looked at
        };

        bool copy(const Guest &guest, uint32_t chunks, uint32_t count, uint32_t palette, Texture &out);
        void write(const uint8_t *bytes, uint32_t size);

        TextureRing *m_ring = nullptr;
        std::unordered_map<uint64_t, Known> m_known; // by the addresses of texture and palette
        std::vector<uint8_t> m_bytes;
        uint64_t m_end = 0;
        uint64_t m_frame = 1;
        uint32_t m_lastId = 0;
    };

    // The camera that the game has set up for drawing. False if it draws flat things.
    bool readCamera(const Guest &guest, Camera &out);

    int shapesSelfTest();

    // Each function is called on entry of the game's own, in the order in which they are here.
    class ShapeReader
    {
    public:
        TextureWriter textures;

        void clear();

        // A material is set up for what comes next: its layers (bits of `mask`) and where the game puts their textures.
        void material(uint32_t address, uint32_t mask, uint32_t references);
        // `type` is what the vertices make up, `contents` what they have (bit 2: they are in pixels). `references` has the
        // textures of the last material, or is 0 if the context's own layer is used.
        void begin(uint32_t type, uint32_t contents, uint32_t references);
        // The game asks for room for this many vertices...
        void reserve(uint32_t count) { m_reserved = count; }
        // ...and has written this many. `hasSpace`: what is not flat is in front of the frame's camera; otherwise it is
        // left out. `isWeapon`: the first-person weapon is being drawn.
        void end(const Guest &guest, Snapshot &frame, uint32_t count, bool hasSpace, bool isWeapon);

        // An effect changes the whole picture. What follows is not a part of the shapes before it.
        void grade(const Guest &guest, Snapshot &frame, uint32_t settings);
        // The glow pass, whose colours are in `palette`. It is also used for heat vision.
        void glow(const Guest &guest, Snapshot &frame, uint32_t palette, bool isHeat);
        void effect(Snapshot &frame, uint32_t kind, float strength) { addEffect(frame, kind, strength); }

        // Text goes to the GS as it is.
        void beginText();
        void textTexture(const Guest &guest, uint32_t references);
        // When the game's function is done.
        void endText(const Guest &guest, Snapshot &frame);
        void cancelText() { m_isText = false; }

    private:
        struct TextPart
        {
            uint32_t packets; // what follows from here in the command buffer uses this texture
            uint32_t texture;
            uint32_t palette;
        };

        Layer readLayer(const Guest &guest, Snapshot &frame, uint32_t state, uint32_t texture, uint32_t palette, bool hasTexture);
        // Null if there is no room.
        static Effect *addEffect(Snapshot &frame, uint32_t kind, float strength);
        // Goes on with the last shape if it looks the same. Null if there is no room.
        Shape *addShape(Snapshot &frame, uint32_t pass, uint32_t flags, const std::vector<Layer> &layers, const float (&scissor)[4],
                        uint32_t vertices);
        void addText(const Guest &guest, Snapshot &frame, uint32_t packet, const Layer &layer, const Texture &texture);

        uint32_t m_material = 0;
        uint32_t m_mask = 0;
        uint32_t m_references = 0;
        uint32_t m_type = 0;
        bool m_isInPixels = false;
        bool m_usesMaterial = false;
        bool m_isNew = false; // nothing was drawn yet since `begin`
        uint32_t m_reserved = 0;
        std::vector<TextPart> m_text;
        bool m_isText = false;
        std::vector<Layer> m_layers;
        std::vector<Vertex> m_vertices;
    };
}
