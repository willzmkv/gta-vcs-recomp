// [vcs][sa] Little-endian byte-buffer readers (header-only, standard C++20).
#pragma once

#include <cstdint>
#include <cstring>

namespace vcs_util
{
    inline uint16_t le16(const uint8_t *p) noexcept
    {
        return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
    }

    inline uint32_t le32(const uint8_t *p) noexcept
    {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }

    inline uint64_t le64(const uint8_t *p) noexcept
    {
        return static_cast<uint64_t>(le32(p)) | (static_cast<uint64_t>(le32(p + 4)) << 32);
    }
} // namespace vcs_util
