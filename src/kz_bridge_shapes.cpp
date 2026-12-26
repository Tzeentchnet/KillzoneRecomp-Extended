#include "kz_bridge_shapes.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <utility>

// What is read, and where (SCUS-97402):
//   The render context is in the scratchpad: +0x10 the viewport in pixels (left, top, right, bottom), +0x8C what it is for
//   (0: things on the screen), +0x90 the projection (right, forward, up and the divisor), +0xD0 the matrix from the world to
//   the camera, +0x110 the one from the object to the world, +0x20C the layer that is drawn next if no material is, +0x2C0
//   the part of the screen that can be drawn to, in pixels.
//   A batch of vertices: *0x55DD08 says which attributes there are (+0 how many, then a byte for each), and the attributes
//   follow each other in the command buffer from *0x55DD28 on, each behind a header and aligned to 16 bytes.
//   A layer has 0x74 bytes; kz_bridge_format.h has the same fields. A material has 0x90 bytes for each (+0x24 where,
//   +0x1C how many), with the layer at +0xC.
//   A texture: +0x10 its palette, +0x20 how many pieces the pixels are in (0: they are only in the GS), +0x28 where they are (address, count of 16
//   bytes), +0x80 width, +0x84 height, +0x88 format. A palette has its colours at +0x10.
//   A movie's player: +0x28 what it knows about the movie, there +0x54 the number of the picture; +0x194 the display list that
//   sends the picture to the GS. The part of a frame that shows a movie calls that list.
//   A copy of a picture: +0x4 the texture to read, +0x8 the one to write, +0x10 the part to read as four floats, +0x40 how the
//   two are mixed (5: by alpha), +0x48 the colour that everything is multiplied by.
//   The colour grade: +0xC contrast, +0x10 brightness, +0x14 how much of it, +0x20, +0x30 and +0x40 the colours for shadows,
//   middle tones and highlights as four floats, +0x50 a palette to use instead of all that.
//   The bar of the loading screen: 0x55A9D4 how far the game is and 0x55A9D8 how far the bar is, 0x55A978 its colour,
//   0x514018 where it is and 0x559298 how high, for four kinds of pictures. *0x559178 has the settings: +0x30 is 1 for more
//   lines, +0x34 is 1 for a wide picture.
namespace kz_bridge
{
    namespace
    {
        constexpr uint32_t kContext = 0x70003A00u;
        constexpr uint32_t kCommandBuffer = 0x70003D3Cu;
        constexpr uint32_t kBatchAttributes = 0x0055DD08u;
        constexpr uint32_t kBatchStart = 0x0055DD28u;
        constexpr uint32_t kThirdBuffer = 0x0055DA60u; // the texture for the buffer of the GS that movies are sent to
        constexpr uint32_t kDefaultMaterial = 0x0055DF38u;
        constexpr uint32_t kSettingsPtr = 0x00559178u;
        constexpr uint32_t kDecalDepth = 0x00559005u; // a byte: 1 while the projection is the one for decals (0x1510B0)
        constexpr uint32_t kProgress = 0x0055A9D4u;
        constexpr uint32_t kProgressColour = 0x0055A978u;
        constexpr uint32_t kProgressTops = 0x00514018u;
        constexpr uint32_t kProgressHeights = 0x00559298u;
        constexpr uint32_t kMaxBatch = 256u;
        constexpr uint32_t kMaxTextureSide = 1024u;
        constexpr uint32_t kMaxLayersOfShape = 8u;
        constexpr float kAnywhere[4] = {-1.0f, -1.0f, 1.0f, 1.0f};

        struct Attribute
        {
            uint32_t address = 0; // 0: there is none
            uint32_t stride = 0;
        };

        // Where the attributes of a batch are.
        struct Batch
        {
            Attribute position, normal, colour, uv[2];

            Batch(const Guest &guest, uint32_t reserved)
            {
                uint8_t kinds[16] = {};
                guest.copy(guest.word(kBatchAttributes), kinds, sizeof(kinds));
                uint32_t next = guest.word(kBatchStart) + 0x20u;
                for (uint32_t i = 1; i <= std::min<uint32_t>(kinds[0], sizeof(kinds) - 1u); ++i)
                {
                    const uint32_t kind = kinds[i];
                    const uint32_t size = kind == 1u || kind == 2u ? 12u : kind == 8u || kind == 9u ? 8u : kind == 3u || kind == 4u || kind == 6u ? 4u : 0u;
                    if (!size)
                        continue;
                    const uint32_t start = (next + 0x10u) & ~0xFu;
                    next = start + reserved * size;
                    if (kind == 1u)
                        position = {start, size};
                    else if (kind == 2u)
                        normal = {start, size};
                    else if (kind == 3u)
                        colour = {start, size};
                    else if (kind == 4u || kind == 8u) // 8 has the second set right after the first one of each vertex
                        uv[0] = {start, size};
                    else if (kind == 6u)
                        uv[1] = {start, size};
                    if (kind == 8u)
                        uv[1] = {start + 4u, size};
                }
            }
        };

        using Point = std::array<float, 4>;

        // A point times a matrix as the game has them.
        Point transform(const float (&matrix)[16], const Point &point)
        {
            Point out{};
            for (uint32_t column = 0; column < 4; ++column)
                for (uint32_t row = 0; row < 4; ++row)
                    out[column] += point[row] * matrix[row * 4u + column];
            return out;
        }

        // From pixels to clip space.
        struct Screen
        {
            float left = 0, top = 0, width = 1, height = 1;

            explicit Screen(const Guest &guest)
            {
                int32_t sides[4] = {};
                guest.copy(kContext + 0x10u, sides, sizeof(sides));
                if (sides[2] <= sides[0] || sides[3] <= sides[1])
                    return;
                left = static_cast<float>(sides[0]);
                top = static_cast<float>(sides[1]);
                width = static_cast<float>(sides[2] - sides[0]);
                height = static_cast<float>(sides[3] - sides[1]);
            }

            float x(float pixels) const { return (pixels - left) / width * 2.0f - 1.0f; }
            float y(float pixels) const { return 1.0f - (pixels - top) / height * 2.0f; }
            // From where the GS draws: the middle of the picture is at 2048, and there are 16 steps to a pixel.
            float gsX(int32_t steps) const { return (steps / 16.0f - 2048.0f) / width * 2.0f; }
            float gsY(int32_t steps) const { return (2048.0f - steps / 16.0f) / height * 2.0f; }
        };

        void readScissor(const Guest &guest, float (&out)[4])
        {
            const Screen screen(guest);
            int32_t sides[4] = {};
            guest.copy(kContext + 0x2C0u, sides, sizeof(sides));
            out[0] = screen.x(static_cast<float>(sides[0]));
            out[1] = screen.y(static_cast<float>(sides[3]));
            out[2] = screen.x(static_cast<float>(sides[2]));
            out[3] = screen.y(static_cast<float>(sides[1]));
        }

        uint64_t mix(uint64_t hash, uint64_t value) { return (hash ^ value) * 0x100000001B3ull ^ (hash >> 29); }

        // A picture that only the GS has: one of a movie, or the one behind a dialog.
        bool isOnlyInGs(const Guest &guest, uint32_t texture)
        {
            const uint32_t pieces = texture ? guest.word(texture + 0x28u) : 0u;
            return pieces && guest.word(texture + 0x20u) && !guest.word(pieces) && guest.read<uint16_t>(texture + 0x80u);
        }

        // A part of a picture with 32 bits per pixel, in rows.
        struct Tile
        {
            uint32_t address, x, y, width, height;
        };

        // What a display list sends to the GS. Empty if it is something else than such pictures.
        std::vector<Tile> readUpload(const Guest &guest, uint32_t list)
        {
            constexpr uint32_t kNext = 1u, kElsewhere = 3u, kPosition = 0x51u, kSize = 0x52u;
            std::vector<Tile> tiles;
            Tile tile{};
            for (uint32_t i = 0; i < 1024u; ++i)
            {
                const uint32_t tag = guest.word(list), kind = tag >> 28 & 7u, size = (tag & 0xFFFFu) * 16u;
                if (kind == kNext)
                {
                    for (uint32_t offset = 16u; offset <= size; offset += 16u)
                    {
                        const auto value = guest.read<std::array<uint32_t, 4>>(list + offset); // for the register in the third one
                        if (value[2] == kPosition && !value[3])
                            tile.x = value[1] & 0x7FFu, tile.y = value[1] >> 16 & 0x7FFu;
                        else if (value[2] == kSize && !value[3])
                            tile.width = value[0] & 0xFFFu, tile.height = value[1] & 0xFFFu;
                    }
                    list += 16u + size;
                }
                else if (kind == kElsewhere)
                {
                    if (!size || tile.width * tile.height * 4u != size)
                        return {};
                    tile.address = guest.word(list + 4u);
                    tiles.push_back(tile);
                    list += 16u;
                }
                else
                    return tiles;
            }
            return {};
        }
    }

    namespace
    {
        // A palette of 256 colours that is ready for the GS, which has entries 8-15 and 16-23 of every 32 swapped.
        bool copyPalette(const Guest &guest, uint32_t address, uint8_t (&out)[256][4])
        {
            uint8_t colours[256][4];
            if (!address || !guest.copy(address + 0x10u, colours, sizeof(colours)))
                return false;
            for (uint32_t i = 0; i < 256u; ++i)
                std::memcpy(out[i], colours[(i & 0xE7u) | ((i & 8u) << 1) | ((i & 16u) >> 1)], 4u);
            return true;
        }

        // The same steps as in the game, which works with whole numbers and never rounds up. `colours` are blue, green, red and alpha.
        void makeGrade(const float (&settings)[3], const float (&colours)[3][4], uint8_t (&out)[256][4])
        {
            const auto byte = [](float value) { return static_cast<uint8_t>(std::clamp(static_cast<int>(value), 0, 255)); };
            const float middle = std::trunc((settings[1] - 1.0f) * 256.0f + 128.0f);
            for (int i = 0; i < 256; ++i)
            {
                const float *from = colours[i / 128], *to = colours[i / 128 + 1];
                for (uint32_t channel = 0; channel < 3u; ++channel)
                {
                    const int start = byte(from[2u - channel] * 255.0f), end = byte(to[2u - channel] * 255.0f);
                    const int colour = start + (((i % 128) * 2 * (end - start)) >> 8);
                    out[i][channel] = byte(static_cast<float>(colour - 128) * settings[0] + middle);
                }
                out[i][3] = byte(settings[2] * 128.0f);
            }
        }
    }

    bool readCamera(const Guest &guest, Camera &out)
    {
        float projection[16], view[16];
        if (guest.word(kContext + 0x8Cu) == 0u || !guest.copy(kContext + 0x90u, projection, sizeof(projection)) ||
            !guest.copy(kContext + 0xD0u, view, sizeof(view)))
            return false;
        const float xScale = projection[0], depthScale = projection[5], yScale = projection[10];
        if (projection[7] != 1.0f || !(xScale > 0.0f) || !(yScale > 0.0f) || !(depthScale > 1.0f))
            return false;
        out = {};
        float *axes[3] = {out.right, out.forward, out.up};
        for (uint32_t axis = 0; axis < 3; ++axis)
            for (uint32_t i = 0; i < 3; ++i)
            {
                axes[axis][i] = view[i * 4u + axis];
                out.position[i] -= view[12u + axis] * axes[axis][i];
            }
        out.nearPlane = -projection[13] / depthScale;
        out.farPlane = out.nearPlane * depthScale / (depthScale - 1.0f);
        out.verticalFov = 2.0f * std::atan(1.0f / yScale) * 180.0f / 3.14159265f;
        out.aspect = yScale / xScale;
        return true;
    }

    bool projectToScreen(const Guest &guest, float (&matrix)[16])
    {
        float projection[16], view[16];
        if (guest.word(kContext + 0x8Cu) == 0u || !guest.copy(kContext + 0x90u, projection, sizeof(projection)) ||
            !guest.copy(kContext + 0xD0u, view, sizeof(view)))
            return false;
        // The divisor is the same everywhere, so nothing gets smaller with its distance.
        if (projection[3] != 0.0f || projection[7] != 0.0f || projection[11] != 0.0f || projection[15] != 1.0f)
            return false;
        for (uint32_t row = 0; row < 4u; ++row)
        {
            Point point;
            std::copy_n(matrix + row * 4u, 4, point.begin());
            point = transform(projection, transform(view, point));
            std::copy_n(point.begin(), 4, matrix + row * 4u);
        }
        return true;
    }

    bool TextureWriter::describe(const Guest &guest, uint32_t texture, uint32_t palette, Texture &out)
    {
        if (!texture)
            return false;
        Known &known = m_known[(static_cast<uint64_t>(texture) << 32) | palette];
        // It cannot change while a frame is built that uses it.
        if (known.checked != m_frame)
        {
            known.checked = m_frame;
            Texture now{};
            now.width = guest.read<uint16_t>(texture + 0x80u);
            now.height = guest.read<uint16_t>(texture + 0x84u);
            const uint32_t format = guest.read<uint8_t>(texture + 0x88u);
            now.bits = format == 0u || format == 2u ? 4u : format == 1u || format == 3u || format == 4u ? 8u : format == 5u ? 32u : format == 13u ? 24u : 0u;
            now.colours = now.bits == 4u ? 16u : now.bits == 8u ? 256u : 0u;
            const uint32_t count = guest.word(texture + 0x20u), chunks = guest.word(texture + 0x28u);
            const bool isUsable = now.bits && now.width && now.height && now.width <= kMaxTextureSide && now.height <= kMaxTextureSide &&
                                  count && count <= 256u && (!now.colours || palette);
            if (!isUsable)
            {
                known.texture = {};
                return false;
            }
            now.size = (now.width * now.height * now.bits + 7u) / 8u;

            // Parts of the pixels are enough to notice another picture.
            uint64_t contents = mix(mix(now.width, now.height), now.bits);
            uint32_t left = now.size;
            for (uint32_t i = 0; i < count && left; ++i)
            {
                const uint32_t address = guest.word(chunks + i * 8u), size = std::min(left, guest.word(chunks + i * 8u + 4u) * 16u);
                contents = mix(contents, address);
                for (uint32_t offset = 0; offset + 8u <= size; offset += 56u)
                    contents = mix(contents, guest.read<uint64_t>(address + offset));
                left -= size;
            }
            for (uint32_t i = 0; i < now.colours; i += 2u)
                contents = mix(contents, guest.read<uint64_t>(palette + 0x10u + i * 4u));
            const bool isSame = known.texture.id && known.contents == contents;
            if (!isSame || isOld(known.texture))
            {
                now.id = isSame ? known.texture.id : m_lastId + 1u;
                if (!copy(guest, chunks, count, palette, now))
                {
                    known.texture = {};
                    return false;
                }
                m_lastId = std::max(m_lastId, now.id);
                known.contents = contents;
                known.texture = now;
            }
        }
        out = known.texture;
        return out.id != 0u;
    }

    void TextureWriter::readMovie(const Guest &guest, uint32_t upload, uint32_t number)
    {
        const std::vector<Tile> tiles = readUpload(guest, upload);
        Texture now{};
        now.bits = 32u;
        uint64_t contents = mix(upload, number);
        for (const Tile &tile : tiles)
        {
            now.width = std::max(now.width, tile.x + tile.width);
            now.height = std::max(now.height, tile.y + tile.height);
            for (uint32_t offset = 0; offset + 8u <= tile.width * tile.height * 4u; offset += 56u)
                contents = mix(contents, guest.read<uint64_t>(tile.address + offset));
        }
        now.size = now.width * now.height * 4u;
        if (m_movie.texture.size && m_movie.contents == contents)
            return;
        m_movie = {};
        if (tiles.empty() || now.width > kMaxTextureSide || now.height > kMaxTextureSide)
            return;
        m_movieBytes.assign(now.size, 0u);
        for (const Tile &tile : tiles)
            for (uint32_t row = 0; row < tile.height; ++row)
                if (!guest.copy(tile.address + row * tile.width * 4u, m_movieBytes.data() + ((tile.y + row) * now.width + tile.x) * 4u,
                                tile.width * 4u))
                    return;
        // The picture has 128, but that never counts: the selection screen, the only one that mixes a movie into what is behind it,
        // lets the GS read the buffer as if it had no alpha, and use 255 instead (0x193604).
        for (size_t alpha = 3u; alpha < m_movieBytes.size(); alpha += 4u)
            m_movieBytes[alpha] = 0xFFu;
        m_movie.texture = now;
        m_movie.contents = contents;
    }

    bool TextureWriter::describeMovie(Texture &out)
    {
        Texture &movie = m_movie.texture;
        if (movie.size && (!movie.id || isOld(movie)))
        {
            if (!movie.id)
                movie.id = ++m_lastId;
            movie.start = m_end;
            write(m_movieBytes.data(), movie.size);
        }
        out = movie;
        return out.id != 0u;
    }

    bool TextureWriter::copy(const Guest &guest, uint32_t chunks, uint32_t count, uint32_t palette, Texture &out)
    {
        const uint32_t size = out.size + out.colours * 4u;
        m_bytes.resize(size);
        uint32_t filled = 0;
        for (uint32_t i = 0; i < count && filled < out.size; ++i)
        {
            const uint32_t piece = std::min(out.size - filled, guest.word(chunks + i * 8u + 4u) * 16u);
            if (!guest.copy(guest.word(chunks + i * 8u), m_bytes.data() + filled, piece))
                return false;
            filled += piece;
        }
        if (filled < out.size || (out.colours && !guest.copy(palette + 0x10u, m_bytes.data() + out.size, out.colours * 4u)))
            return false;
        out.start = m_end;
        write(m_bytes.data(), size);
        return true;
    }

    void TextureWriter::write(const uint8_t *bytes, uint32_t size)
    {
        const uint32_t offset = static_cast<uint32_t>(m_end % kTextureBytes);
        m_end += size;
        if (!m_ring)
            return;
        m_ring->end.store(m_end, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        const uint32_t first = std::min(size, kTextureBytes - offset);
        std::memcpy(m_ring->bytes + offset, bytes, first);
        std::memcpy(m_ring->bytes, bytes + first, size - first);
    }

    void ShapeReader::clear()
    {
        textures.nextFrame();
        m_isNew = true;
        m_isText = false;
        m_player = 0;
    }

    void ShapeReader::material(uint32_t address, uint32_t mask, uint32_t references)
    {
        m_material = address;
        m_mask = mask;
        m_references = references;
    }

    void ShapeReader::begin(uint32_t type, uint32_t contents, uint32_t references)
    {
        m_type = type;
        m_isInPixels = (contents & 4u) != 0u;
        m_usesMaterial = references != 0u && references == m_references;
        m_isNew = true;
        // Another material that was not seen would leave these from the last one.
        if (!m_usesMaterial)
            m_references = references;
    }

    Layer ShapeReader::readLayer(const Guest &guest, Snapshot &frame, uint32_t state, uint32_t texture, uint32_t palette, bool hasTexture)
    {
        const auto byte = [&](uint32_t offset) { return guest.read<uint8_t>(state + offset); };
        Layer layer{};
        layer.texture = kNone;
        layer.operation = byte(0x00u);
        layer.culling = byte(0x04u);
        layer.writesDepth = byte(0x08u);
        layer.framebuffer = byte(0x09u);
        layer.depthTest = byte(0x0Cu);
        layer.alphaTest = byte(0x10u);
        layer.alphaReference = byte(0x14u);
        layer.clampU = byte(0x1Cu);
        layer.clampV = byte(0x20u);
        layer.filter = byte(0x24u);
        layer.lighting = byte(0x2Cu);
        layer.alphaSource = byte(0x30u);
        layer.alpha = byte(0x34u);
        layer.fade = byte(0x38u);
        layer.coordinates = byte(0x54u);
        layer.ignoresFog = byte(0x70u);
        layer.litFromBothSides = byte(0x71u);
        // With fog or transparency, the game uses another palette of the texture.
        layer.invertedAlpha = hasTexture && (layer.operation == 6u || layer.operation == 17u) && palette != guest.word(texture + 0x10u);
        guest.copy(state + 0x3Cu, layer.fadeDistances, sizeof(layer.fadeDistances));
        const uint32_t transform = guest.word(state + 0x5Cu);
        layer.hasTransform = transform && guest.copy(transform, layer.transform, sizeof(layer.transform));
        Texture picture;
        if (hasTexture && isOnlyInGs(guest, texture))
        {
            if (texture != kThirdBuffer || !textures.describeMovie(picture))
            {
                layer.texture = kCaptured;
                return layer;
            }
        }
        else if (!hasTexture || !textures.describe(guest, texture, palette, picture))
            return layer;
        // The last ones are the likeliest.
        for (uint32_t i = frame.textureCount; i-- > 0u;)
            if (frame.textures[i].id == picture.id)
            {
                layer.texture = i;
                return layer;
            }
        if (frame.textureCount == kMaxTextures)
        {
            ++frame.dropped;
            return layer;
        }
        frame.textures[frame.textureCount] = picture;
        layer.texture = frame.textureCount++;
        return layer;
    }

    Effect *ShapeReader::addEffect(Snapshot &frame, uint32_t kind, float strength)
    {
        if (frame.effectCount == kMaxEffects)
        {
            ++frame.dropped;
            return nullptr;
        }
        Effect &effect = frame.effects[frame.effectCount++];
        effect = {kind, frame.shapeCount, frame.drawCount, strength, 0u, {}};
        return &effect;
    }

    void ShapeReader::grade(const Guest &guest, Snapshot &frame, uint32_t settings)
    {
        float values[3], colours[3][4];
        if (!guest.copy(settings + 0xCu, values, sizeof(values)) || !guest.copy(settings + 0x20u, colours, sizeof(colours)))
            return;
        Effect *effect = addEffect(frame, GradeEffect, 1.0f);
        if (effect && !copyPalette(guest, guest.word(settings + 0x50u), effect->palette))
            makeGrade(values, colours, effect->palette);
    }

    // The dialogs of the menus and the credits have a blurred picture behind them: it is made smaller and blurred in the
    // third buffer, and then mixed into the sharp one.
    void ShapeReader::copyPicture(const Guest &guest, Snapshot &frame, uint32_t copy)
    {
        const bool fromThird = guest.word(copy + 0x4u) == kThirdBuffer, toThird = guest.word(copy + 0x8u) == kThirdBuffer;
        if (!fromThird)
            m_blurs = 0;
        else if (!toThird && m_blurs && guest.word(copy + 0x40u) == 5u)
        {
            const float strength = guest.read<uint8_t>(copy + 0x4Bu) / 255.0f;
            Effect *effect = strength > 0.0f ? addEffect(frame, BlurEffect, strength) : nullptr;
            if (effect)
                effect->steps = m_blurs;
        }
    }

    void ShapeReader::glow(const Guest &guest, Snapshot &frame, uint32_t palette, bool isHeat)
    {
        Effect *effect = addEffect(frame, isHeat ? HeatEffect : GlowEffect, 1.0f);
        if (effect && !copyPalette(guest, palette, effect->palette))
            --frame.effectCount;
    }

    Shape *ShapeReader::addShape(Snapshot &frame, uint32_t pass, uint32_t flags, const std::vector<Layer> &layers, const float (&scissor)[4],
                                 uint32_t vertices)
    {
        if (frame.vertexCount + vertices > kMaxVertices)
        {
            ++frame.dropped;
            return nullptr;
        }
        // In the world, things that the game draws one by one also have to be put in order one by one.
        const bool isAfterEffect = frame.effectCount && frame.effects[frame.effectCount - 1u].shapesBefore == frame.shapeCount;
        if (frame.shapeCount && !isAfterEffect && (pass == ScreenShape || !m_isNew))
        {
            Shape &last = frame.shapes[frame.shapeCount - 1u];
            if (last.pass == pass && last.flags == flags && last.drawsBefore == frame.drawCount && last.layerCount == layers.size() &&
                std::memcmp(last.scissor, scissor, sizeof(scissor)) == 0 &&
                std::memcmp(frame.layers + last.firstLayer, layers.data(), layers.size() * sizeof(Layer)) == 0)
                return &last;
        }
        if (frame.shapeCount == kMaxShapes || frame.layerCount + layers.size() > kMaxLayers)
        {
            ++frame.dropped;
            return nullptr;
        }
        Shape &shape = frame.shapes[frame.shapeCount++];
        shape = {pass, flags, frame.vertexCount, 0u, frame.layerCount, static_cast<uint32_t>(layers.size()), frame.drawCount, {}};
        std::copy_n(scissor, 4, shape.scissor);
        std::copy(layers.begin(), layers.end(), frame.layers + frame.layerCount);
        frame.layerCount += shape.layerCount;
        return &shape;
    }

    void ShapeReader::end(const Guest &guest, Snapshot &frame, uint32_t count, bool hasSpace, bool isWeapon)
    {
        if (!count || count > m_reserved || count > kMaxBatch)
            return;
        const Batch batch(guest, m_reserved);
        // Attributes that the GS gets in pixels, and the mode for the HUD.
        const bool isFlat = m_isInPixels || guest.word(kContext + 0x8Cu) == 0u;
        if (!batch.position.address || (!isFlat && !hasSpace))
            return;

        float toCamera[16], toWorld[16];
        guest.copy(kContext + 0xD0u, toCamera, sizeof(toCamera));
        guest.copy(kContext + 0x110u, toWorld, sizeof(toWorld));
        const Screen screen(guest);
        // From the game's camera to the world. Not every shape is in the world to begin with: the game moves particles in
        // front of the camera itself.
        const Camera &camera = frame.camera;
        const auto fromCamera = [&](const Point &point)
        {
            Point out = {0, 0, 0, 1};
            for (uint32_t axis = 0; axis < 3; ++axis)
                out[axis] = camera.position[axis] * point[3] + camera.right[axis] * point[0] + camera.forward[axis] * point[1] +
                            camera.up[axis] * point[2];
            return out;
        };
        const uint32_t pass = isFlat ? ScreenShape : isWeapon ? WeaponShape : WorldShape;
        float scissor[4];
        std::copy_n(kAnywhere, 4, scissor);
        if (isFlat)
            readScissor(guest, scissor);

        m_vertices.assign(count, {});
        for (uint32_t i = 0; i < count; ++i)
        {
            Vertex &vertex = m_vertices[i];
            Point position = {0, 0, 0, 1};
            if (!guest.copy(batch.position.address + i * batch.position.stride, position.data(), 12u))
            {
                ++frame.dropped;
                return;
            }
            // For flat things, the game does not use its matrices, which are still those of the last mesh.
            if (isFlat)
                position = {screen.x(position[0]), screen.y(position[1]), 0.0f, 1.0f};
            else
                position = fromCamera(transform(toCamera, transform(toWorld, position)));
            std::copy_n(position.begin(), 3, vertex.position);
            if (batch.normal.address && !isFlat)
            {
                Point normal{};
                guest.copy(batch.normal.address + i * batch.normal.stride, normal.data(), 12u);
                normal = fromCamera(transform(toCamera, transform(toWorld, normal)));
                const float length = std::hypot(normal[0], normal[1], normal[2]);
                for (uint32_t axis = 0; axis < 3 && length > 0.0f; ++axis)
                    vertex.normal[axis] = static_cast<int16_t>(std::lround(normal[axis] / length * 32767.0f));
            }
            for (uint32_t set = 0; set < 2; ++set)
                if (batch.uv[set].address)
                {
                    int16_t uv[2] = {};
                    guest.copy(batch.uv[set].address + i * batch.uv[set].stride, uv, sizeof(uv));
                    vertex.uv[set * 2u] = static_cast<float>(uv[0]) / 4096.0f;
                    vertex.uv[set * 2u + 1u] = static_cast<float>(uv[1]) / 4096.0f;
                }
            if (batch.colour.address)
                guest.copy(batch.colour.address + i * batch.colour.stride, vertex.colour, sizeof(vertex.colour));
            else
                std::fill_n(vertex.colour, 4, uint8_t{128});
        }

        m_layers.clear();
        if (m_usesMaterial)
        {
            const uint32_t layers = guest.word(m_material + 0x24u);
            const uint32_t layerCount = std::min(guest.word(m_material + 0x1Cu), 32u);
            for (uint32_t i = 0; i < layerCount && m_layers.size() < kMaxLayersOfShape; ++i)
            {
                if (!(m_mask >> i & 1u))
                    continue;
                const uint32_t layer = layers + i * 0x90u, reference = m_references + i * 8u;
                m_layers.push_back(readLayer(guest, frame, layer + 0xCu, guest.word(reference), guest.word(reference + 4u), true));
            }
        }
        else
        {
            const uint32_t state = kContext + 0x20Cu, texture = guest.word(state + 0x18u);
            const bool hasTexture = guest.read<uint8_t>(state + 0x28u) != 0u;
            if (hasTexture && texture == kThirdBuffer && !readMovie(guest))
                return;
            m_layers.push_back(readLayer(guest, frame, state, texture, texture ? guest.word(texture + 0x10u) : 0u, hasTexture));
            if (hasTexture && isOnlyInGs(guest, texture))
            {
                // The picture does not fill its texture. Here, it goes from 0 to 1.
                const float width = static_cast<float>(guest.word(texture + 0xA0u)), height = static_cast<float>(guest.word(texture + 0xA4u));
                for (Vertex &vertex : m_vertices)
                {
                    vertex.uv[0] *= width > 0.0f ? static_cast<float>(guest.read<uint16_t>(texture + 0x80u)) / width : 1.0f;
                    vertex.uv[1] *= height > 0.0f ? static_cast<float>(guest.read<uint16_t>(texture + 0x84u)) / height : 1.0f;
                }
            }
        }

        // The corners of the triangles or lines, all turning the same way.
        const bool isLine = m_type == 1u || m_type == 2u;
        std::vector<uint32_t> corners;
        const auto add = [&](std::initializer_list<uint32_t> list) { corners.insert(corners.end(), list); };
        const auto addStrip = [&](uint32_t first, uint32_t length)
        {
            for (uint32_t i = 0; i + 2u < length; ++i)
                i % 2u ? add({first + i + 1u, first + i, first + i + 2u}) : add({first + i, first + i + 1u, first + i + 2u});
        };
        switch (m_type)
        {
        case 1u:
            for (uint32_t i = 0; i + 1u < count; i += 2u)
                add({i, i + 1u});
            break;
        case 2u:
            for (uint32_t i = 0; i + 1u < count; ++i)
                add({i, i + 1u});
            break;
        case 3u:
            for (uint32_t i = 0; i + 2u < count; i += 3u)
                add({i, i + 1u, i + 2u});
            break;
        case 4u:
            addStrip(0u, count);
            break;
        default: // 6 and 7: four corners each, which are strips by now
            for (uint32_t i = 0; i + 3u < count; i += 4u)
                addStrip(i, 4u);
            break;
        }
        const uint32_t flags = (isLine ? LineShape : 0u) | (batch.colour.address ? ColouredShape : 0u) |
                               (batch.normal.address && !isFlat ? NormalShape : 0u) |
                               (!isFlat && guest.read<uint8_t>(kDecalDepth) == 1u ? DecalShape : 0u);
        Shape *shape = addShape(frame, pass, flags, m_layers, scissor, static_cast<uint32_t>(corners.size()));
        if (!shape)
            return;
        m_isNew = false;
        for (const uint32_t corner : corners)
            frame.vertices[frame.vertexCount++] = m_vertices[corner];
        shape->vertexCount = frame.vertexCount - shape->firstVertex;
    }

    void ShapeReader::movie(const Guest &guest, uint32_t player)
    {
        m_player = player;
        m_playerStart = guest.word(kCommandBuffer);
    }

    bool ShapeReader::readMovie(const Guest &guest)
    {
        if (const uint32_t player = std::exchange(m_player, 0u))
        {
            const uint32_t end = guest.word(kCommandBuffer), upload = guest.word(player + 0x194u), number = guest.word(player + 0x28u + 0x54u);
            uint32_t call = (m_playerStart + 0xFu) & ~0xFu;
            const auto isCall = [&] { return guest.word(call) == 0x50000000u && guest.word(call + 4u) == upload; };
            while (call < end && end - call < 0x10000u && !isCall())
                call += 0x10u;
            if (upload && call < end && isCall())
                textures.readMovie(guest, upload, number);
            else if (!number)
                textures.forgetMovie();
        }
        return textures.hasMovie();
    }

    void ShapeReader::beginText()
    {
        m_text.clear();
        m_isText = true;
    }

    void ShapeReader::textTexture(const Guest &guest, Snapshot &frame, uint32_t references)
    {
        if (!m_isText)
            return;
        Layer layer = readLayer(guest, frame, kContext + 0x20Cu, guest.word(references), guest.word(references + 4u), true);
        // The colours come with the text, and nothing else has a say in them.
        layer.lighting = layer.alphaSource = 1u;
        layer.alpha = 255u;
        layer.fade = layer.coordinates = layer.hasTransform = 0u;
        layer.ignoresFog = 1u;
        m_text.push_back({guest.word(kCommandBuffer), layer});
    }

    void ShapeReader::endText(const Guest &guest, Snapshot &frame)
    {
        if (!std::exchange(m_isText, false))
            return;
        const uint32_t end = guest.word(kCommandBuffer);
        for (size_t i = 0; i < m_text.size(); ++i)
        {
            const TextPart &part = m_text[i];
            const uint32_t stop = i + 1u < m_text.size() ? m_text[i + 1u].packets : end;
            if (part.layer.texture >= frame.textureCount || stop < part.packets || stop - part.packets > 0x40000u)
                continue;
            const Texture &texture = frame.textures[part.layer.texture];
            for (uint32_t packet = (part.packets + 0xFu) & ~0xFu; packet + 0x50u <= stop; packet += 0x10u)
            {
                // Three registers (PRIM: textured sprites; the colour; the scissor), then pairs of UV and position.
                uint64_t head[4], tag[2];
                guest.copy(packet, head, sizeof(head));
                guest.copy(packet + 0x40u, tag, sizeof(tag));
                if (head[0] == 0x1000000000000003ull && head[1] == 0xEull && head[2] == 0x15Eull && tag[1] == 0x43ull)
                    addText(guest, frame, packet, part.layer, texture);
            }
        }
        m_text.clear();
    }

    void ShapeReader::addText(const Guest &guest, Snapshot &frame, uint32_t packet, const Layer &layer, const Texture &texture)
    {
        const Screen screen(guest);
        auto colour = guest.read<std::array<uint8_t, 4>>(packet + 0x20u);
        // Here, 128 times 128 is opaque. In layers, the texture's part of it goes up to 256.
        colour[3] = static_cast<uint8_t>(std::min(colour[3] * 2, 255));
        const auto clip = guest.read<std::array<uint16_t, 4>>(packet + 0x30u); // left, right, top, bottom; the last ones count too
        const float scissor[4] = {screen.x(clip[0]), screen.y(clip[3] + 1.0f), screen.x(clip[1] + 1.0f), screen.y(clip[2])};
        const uint32_t sprites = (guest.word(packet + 0x40u) & 0x7FFFu) / 2u;
        m_layers.assign(1u, layer);
        Shape *shape = addShape(frame, ScreenShape, ColouredShape, m_layers, scissor, sprites * 6u);
        if (!shape)
            return;
        for (uint32_t i = 0; i < sprites; ++i)
        {
            const auto corners = guest.read<std::array<std::array<uint16_t, 4>, 4>>(packet + 0x50u + i * 0x20u); // UV, position, twice
            const auto vertex = [&](uint32_t right, uint32_t bottom)
            {
                Vertex out{};
                out.position[0] = screen.gsX(corners[right * 2u + 1u][0]);
                out.position[1] = screen.gsY(corners[bottom * 2u + 1u][1]);
                out.uv[0] = corners[right * 2u][0] / 16.0f / static_cast<float>(texture.width);
                out.uv[1] = corners[bottom * 2u][1] / 16.0f / static_cast<float>(texture.height);
                std::copy(colour.begin(), colour.end(), out.colour);
                return out;
            };
            for (const Vertex &corner : {vertex(0, 0), vertex(0, 1), vertex(1, 0), vertex(1, 0), vertex(0, 1), vertex(1, 1)})
                frame.vertices[frame.vertexCount++] = corner;
        }
        shape->vertexCount = frame.vertexCount - shape->firstVertex;
    }

    void ShapeReader::progressBar(const Guest &guest, Snapshot &frame)
    {
        // Of 298 pixels, in steps of 1/256.
        const int64_t target = guest.read<int32_t>(kProgress), shown = guest.read<int32_t>(kProgress + 4u);
        const auto length = static_cast<int32_t>(std::clamp<int64_t>((shown * 63 + target) / 64, 0, 298 * 256));
        // Its place depends on the shape of the picture and on the video mode.
        const uint32_t settings = guest.word(kSettingsPtr);
        const uint32_t kind = (guest.word(settings + 0x30u) == 1u ? 2u : 0u) + (guest.word(settings + 0x34u) == 1u ? 1u : 0u);
        const float top = guest.read<int16_t>(kProgressTops + kind * 2u), height = guest.read<int8_t>(kProgressHeights + kind);
        const auto colour = guest.read<std::array<uint8_t, 4>>(kProgressColour); // blue, green, red

        m_layers.assign(1u, readLayer(guest, frame, kDefaultMaterial, 0u, 0u, false));
        m_layers[0].operation = 0;
        Shape *shape = addShape(frame, ScreenShape, ColouredShape, m_layers, kAnywhere, 12u);
        if (!shape)
            return;
        const Screen screen(guest);
        const auto addPart = [&](float left, float right, int32_t brightness)
        {
            const auto vertex = [&](float x, float y)
            {
                Vertex out{};
                out.position[0] = screen.x(x);
                out.position[1] = screen.y(y);
                for (uint32_t i = 0; i < 3; ++i)
                    out.colour[i] = static_cast<uint8_t>(colour[2u - i] * brightness >> 8);
                out.colour[3] = 128;
                return out;
            };
            const Vertex corners[4] = {vertex(left, top), vertex(left, top + height), vertex(right, top), vertex(right, top + height)};
            for (const uint32_t corner : {0u, 1u, 2u, 2u, 1u, 3u})
                frame.vertices[frame.vertexCount++] = corners[corner];
        };
        // The last pixel is as bright as the part of it that is covered.
        const float left = 107.0f, right = left + static_cast<float>(length >> 8);
        addPart(left, right, 256);
        addPart(right, right + 1.0f, length & 0xFF);
        shape->vertexCount = frame.vertexCount - shape->firstVertex;
    }

    int shapesSelfTest()
    {
        int failures = 0;
        const auto check = [&](bool condition, const char *label)
        {
            if (!condition)
            {
                std::fprintf(stderr, "[selftest] FAIL: bridge shapes: %s\n", label);
                ++failures;
            }
        };
        const auto isNear = [](float a, float b) { return std::abs(a - b) < 1e-3f; };

        std::vector<uint8_t> ram(Guest::kRamSize), scratchpad(PS2_SCRATCHPAD_SIZE);
        const Guest guest(ram.data(), scratchpad.data());
        const auto put = [&](uint32_t address, const auto &data)
        {
            uint8_t *memory = address >> 28 == 7u ? scratchpad.data() + (address & 0xFFFFu) : ram.data() + (address & 0x0FFFFFFFu);
            std::memcpy(memory, &data, sizeof(data));
        };
        using Matrix = std::array<float, 16>;
        constexpr Matrix identity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        constexpr uint32_t kLayerState = kContext + 0x20Cu;
        put(kContext + 0x10u, std::array<int32_t, 4>{0, 0, 512, 448});
        put(kContext + 0x2C0u, std::array<int32_t, 4>{0, 112, 256, 448});
        put(kContext + 0x90u, Matrix{1.5f, 0, 0, 0, 0, 1.25f, 0, 1, 0, 0, 2.0f, 0, 0, -0.5f, 0, 0});
        put(kContext + 0x110u, identity);
        put(kLayerState + 0x00u, 5u);
        put(kLayerState + 0x34u, 200u);

        // Two textures in the ring, one with colours of its own and one with a palette, in two pieces.
        constexpr uint32_t texture = 0x00200000u, small = 0x00201000u, palette = 0x00202000u, pieces = 0x00203000u, pixels = 0x00210000u;
        put(texture + 0x20u, 1u);
        put(texture + 0x28u, pieces);
        put(texture + 0x80u, std::array<uint32_t, 2>{16, 8});
        put(texture + 0x88u, uint8_t{5});
        put(pieces, std::array<uint32_t, 2>{pixels, 32u});
        put(small + 0x10u, palette);
        put(small + 0x20u, 2u);
        put(small + 0x28u, pieces + 0x10u);
        put(small + 0x80u, std::array<uint32_t, 2>{16, 8});
        put(small + 0x88u, uint8_t{0});
        put(pieces + 0x10u, std::array<uint32_t, 4>{pixels + 0x1000u, 2u, pixels + 0x2000u, 2u});
        put(pixels, uint32_t{0x11223344u});
        put(pixels + 0x1000u, uint8_t{0xA1});
        put(pixels + 0x2000u, uint8_t{0xB2});
        put(palette + 0x10u, uint32_t{0x55667788u});

        // Makes room for the vertices of a batch where the game would and fills in positions, normals, colours and UVs.
        constexpr uint32_t kinds = 0x00220000u, commands = 0x00230000u;
        const auto batch = [&](std::vector<std::array<float, 3>> positions, bool isColoured)
        {
            put(kBatchAttributes, kinds);
            put(kinds, isColoured ? std::array<uint8_t, 4>{3, 1, 3, 4} : std::array<uint8_t, 4>{3, 1, 2, 8});
            put(kBatchStart, commands | 0x30000000u); // past the cache
            const uint32_t room = 8u, start = commands + 0x30u, second = start + room * 12u, third = second + 0x10u + (isColoured ? room * 4u : room * 12u);
            for (uint32_t i = 0; i < positions.size(); ++i)
            {
                put(start + i * 12u, positions[i]);
                if (isColoured)
                {
                    put(((second + 0x10u) & ~0xFu) + i * 4u, std::array<uint8_t, 4>{1, 2, 3, static_cast<uint8_t>(i)});
                    put(((third + 0x10u) & ~0xFu) + i * 4u, std::array<int16_t, 2>{4096, static_cast<int16_t>(i * 1024u)});
                }
                else
                {
                    put(((second + 0x10u) & ~0xFu) + i * 12u, std::array<float, 3>{2, 0, 0});
                    put(((third + 0x10u) & ~0xFu) + i * 8u, std::array<int16_t, 4>{0, 0, 2048, -4096});
                }
            }
        };

        const auto frame = std::make_unique<Snapshot>();
        const auto ring = std::make_unique<TextureRing>();
        ShapeReader reader;
        reader.textures.open(ring.get());
        reader.clear();
        const auto draw = [&](uint32_t type, uint32_t contents, uint32_t references, uint32_t count, bool hasSpace = true)
        {
            reader.begin(type, contents, references);
            reader.reserve(8u);
            reader.end(guest, *frame, count, hasSpace, false);
        };

        // A picture on the screen, then another part of it.
        put(kLayerState + 0x18u, texture);
        put(kLayerState + 0x28u, 1u);
        batch({{0, 0, 0.5f}, {0, 448, 0.5f}, {512, 0, 0.5f}, {512, 448, 0.5f}}, true);
        put(kContext + 0x8Cu, 1u); // something else was 3D before
        draw(4u, 0xE4u, 0u, 4u);
        draw(4u, 0xE4u, 0u, 4u, false);
        check(frame->shapeCount == 1u && frame->vertexCount == 12u && frame->layerCount == 1u && frame->dropped == 0u, "merged shapes");
        const Shape &flat = frame->shapes[0];
        check(flat.pass == ScreenShape && flat.flags == ColouredShape && flat.scissor[0] == -1.0f && flat.scissor[1] == -1.0f &&
                  flat.scissor[2] == 0.0f && flat.scissor[3] == 0.5f,
              "part of the screen");
        const Vertex *vertices = frame->vertices;
        check(vertices[0].position[0] == -1.0f && vertices[0].position[1] == 1.0f && vertices[1].position[1] == -1.0f &&
                  vertices[5].position[0] == 1.0f && vertices[5].position[1] == -1.0f,
              "pixels to clip space");
        check(vertices[3].colour[3] == 2u && vertices[4].colour[3] == 1u && vertices[5].colour[3] == 3u, "the second triangle turns the same way");
        check(vertices[2].uv[0] == 1.0f && vertices[2].uv[1] == 0.5f && vertices[2].colour[2] == 3u, "colours and coordinates");
        check(frame->layers[0].operation == 5u && frame->layers[0].alpha == 200u && frame->layers[0].texture == 0u, "layer");
        const Texture first = frame->textures[0];
        check(first.bits == 32u && first.width == 16u && first.height == 8u && first.size == 512u && first.colours == 0u && first.start == 0u &&
                  ring->end.load() == 512u && std::memcmp(ring->bytes, ram.data() + pixels, 512u) == 0,
              "texture without a palette");

        // The same through a material with two layers, of which only the second one is drawn: a triangle in the world.
        constexpr uint32_t material = 0x00240000u, references = 0x00250000u;
        put(material + 0x1Cu, 2u);
        put(material + 0x24u, material + 0x100u);
        put(material + 0x190u + 0xCu, 6u);
        put(references + 8u, std::array<uint32_t, 2>{small, palette});
        // The camera is at (10, 20, 30) and looks along -X.
        frame->camera.position[0] = 10.0f, frame->camera.position[1] = 20.0f, frame->camera.position[2] = 30.0f;
        frame->camera.right[1] = 1.0f, frame->camera.forward[0] = -1.0f, frame->camera.up[2] = 1.0f;
        const Matrix view = {0, -1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, -20, 10, -30, 1};
        put(kContext + 0xD0u, view);
        put(kContext + 0x110u, Matrix{0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1, 0, 5, 6, 7, 1}); // a quarter turn
        batch({{1, 2, 3}, {0, 0, 0}, {0, 1, 0}}, false);
        reader.material(material, 2u, references);
        put(kDecalDepth, uint8_t{1});
        draw(3u, 0xC1u, references, 3u);
        put(kDecalDepth, uint8_t{0});
        check(frame->shapeCount == 2u && frame->layerCount == 2u && frame->shapes[1].pass == WorldShape &&
                  frame->shapes[1].flags == (NormalShape | DecalShape) &&
                  frame->shapes[1].firstVertex == 12u && frame->shapes[1].vertexCount == 3u,
              "shape in the world");
        const Vertex &corner = frame->vertices[12];
        check(isNear(corner.position[0], 3) && isNear(corner.position[1], 7) && isNear(corner.position[2], 10), "object to world");
        check(std::abs(corner.normal[1] - 32767) < 3 && std::abs(corner.normal[0]) < 3 && corner.colour[0] == 128u, "normal");
        check(corner.uv[2] == 0.5f && corner.uv[3] == -1.0f, "two sets of coordinates");
        const Texture &second = frame->textures[1];
        check(frame->layers[1].operation == 6u && !frame->layers[1].invertedAlpha && frame->layers[1].texture == 1u && second.bits == 4u && second.colours == 16u &&
                  second.start == 512u && second.size == 64u && ring->bytes[512] == 0xA1u && ring->bytes[512 + 32] == 0xB2u &&
                  ring->bytes[512 + 64] == 0x88u && ring->end.load() == 640u,
              "texture in pieces");

        // With the palette where alpha is the other way round.
        put(references + 12u, palette + 0x50u);
        // Particles are in front of the camera already.
        put(kContext + 0xD0u, identity);
        put(kContext + 0x110u, identity);
        batch({{1, 4, 2}, {0, 0, 0}, {0, 1, 0}}, true);
        draw(3u, 0xE1u, references, 3u);
        check(isNear(frame->vertices[15].position[0], 6) && isNear(frame->vertices[15].position[1], 21) && isNear(frame->vertices[15].position[2], 32),
              "camera to world");
        check(frame->layers[2].invertedAlpha == 1u && frame->layers[2].texture == 2u, "inverted texture");
        draw(3u, 0xE1u, references, 3u, false);
        check(frame->shapeCount == 3u, "nothing without a camera");
        put(kContext + 0xD0u, view);
        Camera camera;
        check(readCamera(guest, camera) && isNear(camera.position[0], 10) && isNear(camera.position[1], 20) && isNear(camera.position[2], 30) &&
                  camera.forward[0] == -1.0f && camera.right[1] == 1.0f && isNear(camera.nearPlane, 0.4f) && isNear(camera.farPlane, 2.0f) &&
                  isNear(camera.verticalFov, 53.13f) && isNear(camera.aspect, 4.0f / 3.0f),
              "camera of a menu");
        float matrix[16] = {2, 0, 0, 0, 0, 1, 0, 0, 0, 0, -3, 0, 0, 0, 0, 1};
        check(!projectToScreen(guest, matrix) && matrix[0] == 2.0f, "a camera shows the world");
        // 640x448 pixels with the origin in the middle, and a mesh that is upside down.
        const float parallel[16] = {2.0f / 640, 0, 0, 0, 0, 1, 0, 0, 0, 0, -2.0f / 448, 0, 0.25f, 0, -0.5f, 1};
        const float upright[16] = {1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        put(kContext + 0x90u, parallel);
        put(kContext + 0xD0u, upright);
        check(!readCamera(guest, camera), "no camera for flat meshes");
        check(projectToScreen(guest, matrix) && isNear(matrix[0], 4.0f / 640) && matrix[5] == -1.0f && isNear(matrix[10], 6.0f / 448) &&
                  matrix[12] == 0.25f && matrix[13] == 0.0f && matrix[14] == -0.5f && matrix[15] == 1.0f,
              "from a mesh to the screen");
        put(kContext + 0x8Cu, 0u);
        check(!readCamera(guest, camera) && !projectToScreen(guest, matrix), "no camera in 2D");
        put(kContext + 0x110u, Matrix{8, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1});
        batch({{0, 0, 0.5f}, {0, 448, 0.5f}, {512, 0, 0.5f}}, true);
        const Vertex *afterMesh = frame->vertices + frame->vertexCount;
        draw(3u, 0xE1u, references, 3u, false);
        check(frame->shapeCount == 4u && frame->shapes[3].pass == ScreenShape && afterMesh[0].position[0] == -1.0f &&
                  afterMesh[0].position[1] == 1.0f && afterMesh[1].position[1] == -1.0f && afterMesh[2].position[0] == 1.0f,
              "2D after a mesh");

        // Text: one letter behind another texture's packets.
        constexpr uint32_t text = 0x00260000u;
        put(kCommandBuffer, text);
        reader.beginText();
        put(references, std::array<uint32_t, 2>{small, palette});
        reader.textTexture(guest, *frame, references);
        put(text + 0x10u, std::array<uint64_t, 4>{0x1000000000000003ull, 0xEull, 0x15Eull, 0ull});
        put(text + 0x30u, std::array<uint8_t, 4>{10, 20, 30, 63});
        put(text + 0x40u, std::array<uint16_t, 4>{0, 255, 0, 111});
        put(text + 0x50u, std::array<uint64_t, 2>{0x2000000000008002ull, 0x43ull});
        put(text + 0x60u, std::array<uint16_t, 8>{0, 0, 0, 0, 2048 * 16, 2048 * 16, 0, 0});
        put(text + 0x70u, std::array<uint16_t, 8>{8 * 16, 8 * 16, 0, 0, 2304 * 16, 1824 * 16, 0, 0});
        put(kCommandBuffer, text + 0x80u);
        const uint32_t before = frame->vertexCount;
        reader.endText(guest, *frame);
        const Shape &letter = frame->shapes[frame->shapeCount - 1u];
        const Vertex &end = frame->vertices[before + 5u];
        check(frame->vertexCount == before + 6u && letter.pass == ScreenShape && letter.scissor[2] == 0.0f && letter.scissor[1] == 0.5f, "text");
        check(frame->vertices[before].position[0] == 0.0f && end.position[0] == 1.0f && end.position[1] == 1.0f && end.uv[0] == 0.5f &&
                  end.uv[1] == 1.0f && end.colour[1] == 20u && end.colour[3] == 126u && frame->layers[letter.firstLayer].texture == 1u,
              "letters");
        reader.endText(guest, *frame);
        check(frame->vertexCount == before + 6u, "text is read once");

        // Effects: the brightest colour of the grade is nearly the highlights' one, with more contrast.
        constexpr uint32_t grade = 0x00270000u;
        put(grade + 0xCu, std::array<float, 3>{2.0f, 1.25f, 0.5f});
        put(grade + 0x20u, std::array<float, 12>{0, 0, 32 / 255.0f, 1, 128 / 255.0f, 100 / 255.0f, 128 / 255.0f, 1, 1, 200 / 255.0f, 1, 1});
        const uint32_t shapesBefore = frame->shapeCount;
        reader.grade(guest, *frame, grade);
        const auto isColour = [&](uint32_t index, std::array<uint8_t, 4> colour)
        { return std::memcmp(frame->effects[frame->effectCount - 1u].palette[index], colour.data(), 4u) == 0; };
        check(frame->effectCount == 1u && frame->effects[0].kind == GradeEffect && frame->effects[0].shapesBefore == shapesBefore, "grade");
        check(isColour(0, {0, 0, 0, 64}) && isColour(128, {192, 136, 192, 64}) && isColour(255, {255, 255, 255, 64}) && isColour(64, {96, 36, 64, 64}),
              "colours of the grade");
        for (uint32_t i = 0; i < 256u; ++i)
            put(grade + 0x100u + 0x10u + i * 4u, i);
        put(grade + 0x50u, grade + 0x100u);
        reader.grade(guest, *frame, grade);
        check(isColour(7, {7, 0, 0, 0}) && isColour(8, {16, 0, 0, 0}) && isColour(23, {15, 0, 0, 0}) && isColour(24, {24, 0, 0, 0}), "a palette of its own");
        reader.glow(guest, *frame, grade + 0x100u, true);
        reader.glow(guest, *frame, 0u, false);
        check(frame->effectCount == 3u && frame->effects[2].kind == HeatEffect && isColour(16, {8, 0, 0, 0}), "heat");
        // The same shape as before does not go on after an effect, and its texture is only in the GS now.
        put(kContext + 0x8Cu, 0u);
        batch({{0, 0, 0.5f}, {0, 448, 0.5f}, {512, 0, 0.5f}}, true);
        const uint32_t data = guest.word(pieces);
        put(pieces, 0u);
        put(texture + 0xA0u, std::array<uint32_t, 2>{16, 4});
        draw(3u, 0xE4u, 0u, 3u);
        reader.effect(*frame, FrameBlendEffect, 0.25f);
        draw(3u, 0xE4u, 0u, 3u);
        check(frame->shapeCount == shapesBefore + 2u && frame->effects[3].shapesBefore == shapesBefore + 1u && frame->effects[3].strength == 0.25f,
              "effects are between shapes");
        const Shape &background = frame->shapes[shapesBefore];
        const Vertex &lowest = frame->vertices[background.firstVertex + 1u];
        check(frame->layers[background.firstLayer].texture == kCaptured && lowest.uv[0] == 1.0f && lowest.uv[1] == 0.5f, "captured picture");
        put(pieces, data);

        // A movie of 32x4 pixels, which are sent in two columns.
        constexpr uint32_t player = 0x00280000u, upload = 0x00281000u, columns = 0x00290000u, buffer = 0x00282000u;
        constexpr uint32_t movieState = player + 0x28u;
        put(kThirdBuffer + 0x20u, 1u);
        put(kThirdBuffer + 0x28u, pieces + 0x20u); // which has no address
        put(kThirdBuffer + 0x80u, std::array<uint32_t, 2>{64, 8});
        put(kThirdBuffer + 0xA0u, std::array<uint32_t, 2>{32, 4});
        put(player + 0x194u, upload);
        uint32_t list = upload;
        const auto send = [&](std::array<uint32_t, 4> words)
        {
            put(list, words);
            list += 0x10u;
        };
        send({0x10000001u, 0u, 0u, 0u});
        send({16u, 4u, 0x52u, 0u}); // the size of a column
        for (uint32_t column = 0; column < 2u; ++column)
        {
            send({0x10000001u, 0u, 0u, 0u});
            send({0u, column * 16u, 0x51u, 0u}); // its place
            send({0x30000010u, columns + column * 0x100u, 0u, 0u});
            for (uint32_t i = 0; i < 64u; ++i)
                put(columns + column * 0x100u + i * 4u, column * 1000u + i);
        }
        send({0x60000000u, 0u, 0u, 0u});
        put(kLayerState + 0x18u, kThirdBuffer);
        // A frame with the movie. The player adds the call of the list to it, or nothing if there is no new picture.
        const auto play = [&](uint32_t number, bool isNew)
        {
            reader.clear();
            frame->shapeCount = frame->layerCount = frame->textureCount = frame->vertexCount = frame->effectCount = 0u;
            put(movieState + 0x54u, number);
            put(kCommandBuffer, buffer + 4u);
            put(buffer + 0x20u, std::array<uint32_t, 2>{isNew ? 0x50000000u : 0u, upload});
            reader.movie(guest, player);
            put(kCommandBuffer, buffer + 0x40u);
            draw(4u, 0xE4u, 0u, 3u);
        };
        play(0u, false);
        check(frame->shapeCount == 0u, "a movie without a picture");
        const uint64_t movieStart = ring->end.load();
        play(1u, true);
        const Texture movie = frame->textures[0];
        check(frame->shapeCount == 1u && frame->layers[0].texture == 0u && movie.start == movieStart && movie.width == 32u && movie.height == 4u &&
                  movie.bits == 32u && movie.size == 512u && ring->end.load() == movieStart + 512u,
              "picture of a movie");
        const auto pixel = [&](uint32_t x, uint32_t y)
        {
            uint32_t value;
            std::memcpy(&value, ring->bytes + movieStart + (y * 32u + x) * 4u, 4u);
            return value;
        };
        constexpr uint32_t opaque = 0xFF000000u;
        check(pixel(15, 0) == (opaque | 15u) && pixel(16, 0) == (opaque | 1000u) && pixel(1, 1) == (opaque | 17u) && pixel(31, 3) == (opaque | 1063u),
              "its columns are put together");
        check(frame->vertices[1].uv[0] == 2.0f && frame->vertices[1].uv[1] == 0.5f, "it fills its texture");
        put(columns, 77u);
        play(1u, false);
        check(frame->shapeCount == 1u && frame->textures[0].id == movie.id && ring->end.load() == movieStart + 512u, "the last picture stays");
        play(2u, true);
        check(frame->textures[0].id != movie.id && ring->end.load() == movieStart + 1024u, "the next picture");
        play(0u, false);
        check(frame->shapeCount == 0u, "the next movie does not begin with the last one's picture");
        put(kLayerState + 0x18u, texture);

        // What is behind a dialog: the picture is made smaller, blurred twice, and mixed in.
        constexpr uint32_t copy = 0x00283000u, screen = 0x00284000u;
        const auto copyTo = [&](uint32_t from, uint32_t to, uint32_t kind, uint32_t colour)
        {
            put(copy + 0x4u, std::array<uint32_t, 2>{from, to});
            put(copy + 0x40u, std::array<uint32_t, 3>{kind, 0u, colour});
            reader.copyPicture(guest, *frame, copy);
        };
        reader.blurPicture();
        copyTo(screen, kThirdBuffer, 0u, 0xFFFFFFFFu);
        copyTo(kThirdBuffer, kThirdBuffer, 0u, 0xFFFFFFFFu);
        reader.blurPicture();
        reader.blurPicture();
        copyTo(kThirdBuffer, screen, 5u, 0x00FFFFFFu);
        check(frame->effectCount == 0u, "a blur that cannot be seen");
        copyTo(kThirdBuffer, screen, 5u, 0x33FFFFFFu);
        check(frame->effectCount == 1u && frame->effects[0].kind == BlurEffect && frame->effects[0].steps == 2u && isNear(frame->effects[0].strength, 0.2f),
              "blurred picture");
        copyTo(screen, kThirdBuffer, 0u, 0xFFFFFFFFu);
        copyTo(kThirdBuffer, screen, 5u, 0xFFFFFFFFu);
        check(frame->effectCount == 1u, "a copy that is not blurred");

        // The bar of the loading screen shows 10 pixels, and 64 times half a pixel are missing. Now it shows half a pixel more.
        constexpr uint32_t settings = 0x00285000u;
        put(kSettingsPtr, settings);
        put(settings + 0x30u, std::array<uint32_t, 2>{0u, 1u});
        put(kProgressTops + 2u, int16_t{224});
        put(kProgressHeights + 1u, int8_t{112});
        put(kProgress, std::array<int32_t, 2>{10 * 256 + 64 * 128, 10 * 256});
        put(kProgressColour, std::array<uint8_t, 4>{10, 100, 200, 255});
        const uint32_t shapesOfScreen = frame->shapeCount, verticesOfScreen = frame->vertexCount;
        reader.progressBar(guest, *frame);
        const Shape &bar = frame->shapes[shapesOfScreen];
        const Vertex *ends = frame->vertices + bar.firstVertex;
        check(frame->shapeCount == shapesOfScreen + 1u && bar.vertexCount == 12u && frame->vertexCount == verticesOfScreen + 12u && bar.pass == ScreenShape &&
                  frame->layers[bar.firstLayer].texture == kNone,
              "progress bar");
        check(isNear(ends[0].position[0], 107 / 256.0f - 1.0f) && ends[0].position[1] == 0.0f && isNear(ends[5].position[0], 117 / 256.0f - 1.0f) &&
                  ends[5].position[1] == -0.5f && ends[0].colour[0] == 200u && ends[0].colour[2] == 10u,
              "length of the progress bar");
        check(isNear(ends[11].position[0] - ends[6].position[0], 1 / 256.0f) && ends[6].colour[1] == 50u, "its last pixel");

        // The same textures in the next frame are not written again, unless they change or are about to be overwritten.
        const uint64_t written = ring->end.load();
        Texture again;
        reader.clear();
        check(reader.textures.describe(guest, texture, 0u, again) && again.id == first.id && ring->end.load() == written, "a texture is written once");
        put(pixels, uint32_t{0x99u});
        reader.clear();
        check(reader.textures.describe(guest, texture, 0u, again) && again.id != first.id && again.start == written, "a changed texture");
        const uint32_t id = again.id;
        put(small + 0x80u, std::array<uint32_t, 2>{1024, 1024});
        put(pieces + 0x10u, std::array<uint32_t, 2>{0x00800000u, 0x8000u});
        for (uint32_t i = 0; i < 17u; ++i)
        {
            put(0x00800000u, i);
            reader.clear();
            reader.textures.describe(guest, small, palette, again);
        }
        const bool isRenewed = reader.textures.describe(guest, texture, 0u, again);
        check(isRenewed && again.id == id && again.start > written + kTextureBytes / 2u && ring->end.load() == again.start + 512u, "an old texture is renewed");

        // What cannot be read is counted.
        put(kBatchStart, 0x40000000u);
        const uint32_t shapes = frame->shapeCount;
        draw(3u, 0xE1u, 0u, 3u);
        check(frame->shapeCount == shapes && frame->dropped == 1u, "unreadable vertices");
        return failures;
    }
}
