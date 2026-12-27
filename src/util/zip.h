// [vcs][sa] Reading a .zip through its central directory (header-only, standard C++20):
// end-of-central-directory search, directory record parsing, local header lookup, and entry read with CRC-32 check.
// No zip64 (callers refuse 0xFFFF / 0xFFFFFFFF markers).
#pragma once

#include "util/bytes.h"
#include "util/crc32.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <istream>
#include <string>
#include <vector>

namespace vcs_util::zip
{
    constexpr uint32_t kEndSignature = 0x06054b50u;   // end of central directory
    constexpr uint32_t kDirSignature = 0x02014b50u;   // central directory record
    constexpr uint32_t kLocalSignature = 0x04034b50u; // local file header

    struct End
    {
        uint32_t entries = 0, dirSize = 0, dirOffset = 0;
    };

    // Searches backwards in the last 64 KB + 22 bytes of `in` (`fileSize` bytes long, at least 22).
    inline bool findEnd(std::istream &in, uint64_t fileSize, End &out)
    {
        if (fileSize < 22u)
            return false;
        const uint64_t tailN = std::min<uint64_t>(fileSize, 65557u);
        std::vector<uint8_t> tail(static_cast<size_t>(tailN));
        in.clear();
        in.seekg(static_cast<std::streamoff>(fileSize - tailN));
        in.read(reinterpret_cast<char *>(tail.data()), static_cast<std::streamsize>(tailN));
        if (!in)
            return false;
        for (long long i = static_cast<long long>(tail.size()) - 22; i >= 0; --i)
        {
            if (le32(&tail[static_cast<size_t>(i)]) == kEndSignature)
            {
                const uint8_t *e = &tail[static_cast<size_t>(i)];
                out.entries = le16(e + 10);
                out.dirSize = le32(e + 12);
                out.dirOffset = le32(e + 16);
                return true;
            }
        }
        return false;
    }

    struct DirEntry
    {
        uint16_t flags = 0, method = 0;
        uint32_t crc = 0, compressed = 0, size = 0;
        uint32_t externalAttributes = 0, localOffset = 0;
        std::string name; // as stored (either slash separator)
    };

    enum class DirRead
    {
        Ok,
        BadEntry, // fewer than 46 bytes left or no record signature
        PastEnd,  // name / extra / comment run past the central directory
    };

    inline DirRead readDirEntry(const std::vector<uint8_t> &dir, size_t &pos, DirEntry &e)
    {
        if (pos + 46u > dir.size() || le32(&dir[pos]) != kDirSignature)
            return DirRead::BadEntry;
        const uint8_t *h = &dir[pos];
        e.flags = le16(h + 8);
        e.method = le16(h + 10);
        e.crc = le32(h + 16);
        e.compressed = le32(h + 20);
        e.size = le32(h + 24);
        const uint16_t nameLen = le16(h + 28), extraLen = le16(h + 30), commentLen = le16(h + 32);
        e.externalAttributes = le32(h + 38);
        e.localOffset = le32(h + 42);
        const uint64_t step = 46ull + nameLen + extraLen + commentLen;
        if (pos + step > dir.size())
            return DirRead::PastEnd;
        e.name.assign(reinterpret_cast<const char *>(h + 46), nameLen);
        pos += static_cast<size_t>(step);
        return DirRead::Ok;
    }

    inline const char *dirReadText(DirRead r) noexcept
    {
        return r == DirRead::BadEntry ? "damaged zip (bad central directory entry)"
               : r == DirRead::PastEnd ? "damaged zip (entry runs past the directory)"
                                       : "";
    }

    inline bool readDirectory(std::istream &in, const End &end, std::vector<uint8_t> &dir)
    {
        dir.assign(end.dirSize, 0);
        in.clear();
        in.seekg(static_cast<std::streamoff>(end.dirOffset));
        if (end.dirSize > 0u)
            in.read(reinterpret_cast<char *>(dir.data()), static_cast<std::streamsize>(end.dirSize));
        return static_cast<bool>(in);
    }

    inline bool dataStart(std::istream &in, uint64_t local, uint64_t &start)
    {
        uint8_t h[30]{};
        in.clear();
        in.seekg(static_cast<std::streamoff>(local));
        in.read(reinterpret_cast<char *>(h), 30);
        if (!in || le32(h) != kLocalSignature)
            return false;
        start = local + 30u + le16(h + 26) + le16(h + 28);
        return true;
    }

    inline std::string openArchive(std::istream &in, uint64_t &fileSize, End &end, std::vector<uint8_t> &dir,
                                   uint64_t maxEntries, uint64_t maxDir, const char *zip64Text)
    {
        in.seekg(0, std::ios::end);
        const std::streamoff pos = in.tellg();
        if (pos < 22)
            return "not a zip file (too small)";
        fileSize = static_cast<uint64_t>(pos);
        if (!findEnd(in, fileSize, end))
            return "not a zip file (no central directory)";
        const uint32_t total = end.entries, cdSize = end.dirSize, cdOff = end.dirOffset;
        if (total == 0xFFFFu || cdSize == 0xFFFFFFFFu || cdOff == 0xFFFFFFFFu)
            return zip64Text;
        if (total > maxEntries)
            return "the zip has more than " + std::to_string(maxEntries) + " entries";
        if (cdSize > maxDir || static_cast<uint64_t>(cdOff) + cdSize > fileSize)
            return "damaged zip (central directory outside the file)";
        if (!readDirectory(in, end, dir))
            return "damaged zip (central directory unreadable)";
        return {};
    }

    inline std::string readEntry(std::istream &in, uint64_t fileSize, const std::string &rel, uint32_t local,
                                 uint16_t method, uint32_t csize, uint32_t usize, uint32_t crc,
                                 const std::function<bool(const uint8_t *, size_t, size_t, std::vector<uint8_t> &)> &inflate,
                                 std::vector<uint8_t> &data)
    {
        uint64_t start = 0;
        if (!dataStart(in, local, start))
            return "damaged zip (bad local header of " + rel + ")";
        if (start + csize > fileSize)
            return "damaged zip (" + rel + " runs past the end of the file)";
        std::vector<uint8_t> packed(csize);
        in.seekg(static_cast<std::streamoff>(start));
        if (csize > 0u)
            in.read(reinterpret_cast<char *>(packed.data()), static_cast<std::streamsize>(csize));
        if (!in)
            return "damaged zip (" + rel + " unreadable)";
        if (method == 0u)
            data = std::move(packed);
        else if (!inflate)
            return "this build cannot unpack compressed zip entries";
        else if (!inflate(packed.data(), packed.size(), usize, data))
            return "damaged zip (" + rel + " does not unpack)";
        if (data.size() != usize)
            return "damaged zip (" + rel + " has the wrong size)";
        if (crc32(data.data(), data.size()) != crc)
            return "damaged zip (checksum of " + rel + " differs)";
        return {};
    }
} // namespace vcs_util::zip
