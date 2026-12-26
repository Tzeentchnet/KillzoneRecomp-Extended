#pragma once

// Reading guest memory for the bridge (kz_bridge.cpp, kz_bridge_objects.cpp). Nothing here ever writes to it, and an address
// outside the memory that the game uses reads as zero.

#include "ps2_runtime.h"

#include <cstdint>
#include <cstring>

namespace kz_bridge
{
    inline constexpr uint32_t kSortKey = 0x12u; // in every mesh resource; see Mesh::sortKey

    // The RAM without the part that belongs to the PS2's kernel, and the scratchpad.
    class Guest
    {
    public:
        static constexpr uint32_t kRamStart = 0x00100000u;
        static constexpr uint32_t kRamSize = 0x02000000u;

        explicit Guest(const uint8_t *rdram, const uint8_t *scratchpad = ps2GetScratchpadHostPtr())
            : m_rdram(rdram), m_scratchpad(scratchpad)
        {
        }

        // False (and nothing copied) if any of it is outside.
        bool copy(uint32_t address, void *out, uint32_t size) const
        {
            if ((address & 0xF0000000u) == 0x70000000u)
            {
                const uint32_t offset = address & 0x0FFFFFFFu;
                if (!m_scratchpad || offset > PS2_SCRATCHPAD_SIZE - size)
                    return false;
                std::memcpy(out, m_scratchpad + offset, size);
                return true;
            }
            // 0x3...: RAM without the cache, which is where command buffers are written. Only RAM is visible there.
            const uint32_t physical = address & ((address & 0xF0000000u) == 0x30000000u ? 0x0FFFFFFFu : 0x1FFFFFFFu);
            if (physical < kRamStart || physical > kRamSize - size)
                return false;
            std::memcpy(out, m_rdram + physical, size);
            return true;
        }

        template <class T>
        T read(uint32_t address) const
        {
            T value{};
            copy(address, &value, sizeof(value));
            return value;
        }
        uint32_t word(uint32_t address) const { return read<uint32_t>(address); }
        uint16_t half(uint32_t address) const { return read<uint16_t>(address); }

    private:
        const uint8_t *m_rdram;
        const uint8_t *m_scratchpad;
    };
}
