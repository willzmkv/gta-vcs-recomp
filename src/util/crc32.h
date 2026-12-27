// [vcs][sa] Standard IEEE 802.3 CRC-32 (header-only, standard C++20).
#pragma once

#include <cstddef>
#include <cstdint>

namespace vcs_util
{
    inline uint32_t crc32(const uint8_t *data, size_t size, uint32_t seed = 0u) noexcept
    {
        static const struct Table
        {
            uint32_t v[256]{};
            Table() noexcept
            {
                for (uint32_t i = 0; i < 256u; ++i)
                {
                    uint32_t c = i;
                    for (int b = 0; b < 8; ++b)
                        c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                    v[i] = c;
                }
            }
        } kTable;

        uint32_t crc = ~seed;
        for (size_t i = 0; i < size; ++i)
            crc = kTable.v[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
        return ~crc;
    }
} // namespace vcs_util
