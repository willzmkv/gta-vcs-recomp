// Portable disk cache path and header validation helpers for Vulkan VkPipelineCache.
#pragma once

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

namespace rhi::vkcache
{
    inline constexpr size_t kMinCacheBytes = 32u;
    inline constexpr size_t kMaxCacheBytes = 256u << 20;
    inline constexpr uint32_t kHeaderVersionOne = 1u; // VK_PIPELINE_CACHE_HEADER_VERSION_ONE

    inline bool isEnvDisabled(const char *val)
    {
        if (!val || !*val)
            return false;
        std::string lower;
        for (const unsigned char *p = reinterpret_cast<const unsigned char *>(val); *p && lower.size() < 8; ++p)
            lower.push_back(static_cast<char>(std::tolower(*p)));
        return lower == "0" || lower == "false" || lower == "off" || lower == "no";
    }

    inline std::filesystem::path resolveCachePath(const char *overrideEnv,
                                                  const char *dataDirEnv,
                                                  const char *localAppDataEnv,
                                                  const char *xdgDataEnv,
                                                  const char *homeEnv)
    {
        namespace fs = std::filesystem;
        if (overrideEnv && *overrideEnv)
        {
            if (isEnvDisabled(overrideEnv))
                return {};
            return fs::path(overrideEnv);
        }
        fs::path root;
        if (dataDirEnv && *dataDirEnv)
            root = fs::path(dataDirEnv);
#if defined(_WIN32)
        else if (localAppDataEnv && *localAppDataEnv)
            root = fs::path(localAppDataEnv) / "VCSRecomp";
#else
        (void)localAppDataEnv;
#endif
        if (root.empty() && xdgDataEnv && *xdgDataEnv == '/')
            root = fs::path(xdgDataEnv) / "VCSRecomp";
        if (root.empty() && homeEnv && *homeEnv)
            root = fs::path(homeEnv) / ".local" / "share" / "VCSRecomp";
        if (root.empty())
            return {};
        return root / "cache" / "vk_pipelines.bin";
    }

    inline std::filesystem::path cachePathFromEnv()
    {
        return resolveCachePath(std::getenv("VCS_VK_PIPELINE_CACHE"), std::getenv("VCS_DATA_DIR"),
#if defined(_WIN32)
                                std::getenv("LOCALAPPDATA"),
#else
                                nullptr,
#endif
                                std::getenv("XDG_DATA_HOME"), std::getenv("HOME"));
    }

    // Validates VkPipelineCacheHeaderVersionOne (headerSize in [32, size], version == 1, vendorID, deviceID, UUID).
    inline bool isValidHeader(const uint8_t *data,
                              size_t size,
                              uint32_t vendorId,
                              uint32_t deviceId,
                              const uint8_t uuid[16])
    {
        if (!data || !uuid || size <= kMinCacheBytes || size >= kMaxCacheBytes)
            return false;
        uint32_t head[4]{};
        std::memcpy(head, data, sizeof(head));
        return head[0] >= kMinCacheBytes && head[0] <= size && head[1] == kHeaderVersionOne &&
               head[2] == vendorId && head[3] == deviceId && std::memcmp(data + 16, uuid, 16u) == 0;
    }

    inline std::vector<char> loadValidatedBlob(const std::filesystem::path &path,
                                             uint32_t vendorId,
                                             uint32_t deviceId,
                                             const uint8_t uuid[16],
                                             bool &headerMismatch)
    {
        headerMismatch = false;
        if (path.empty())
            return {};
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in.is_open())
            return {};
        const std::streamoff endPos = in.tellg();
        if (endPos <= static_cast<std::streamoff>(kMinCacheBytes) ||
            endPos >= static_cast<std::streamoff>(kMaxCacheBytes))
            return {};
        std::vector<char> data(static_cast<size_t>(endPos));
        in.seekg(0, std::ios::beg);
        if (!in.read(data.data(), static_cast<std::streamsize>(data.size())))
            return {};
        if (!isValidHeader(reinterpret_cast<const uint8_t *>(data.data()), data.size(), vendorId, deviceId, uuid))
        {
            headerMismatch = true;
            data.clear();
        }
        return data;
    }

    inline bool writeBlobAtomic(const std::filesystem::path &path, const std::vector<char> &data)
    {
        if (path.empty() || data.empty())
            return false;
        static std::mutex s_writeMutex;
        static std::atomic<uint64_t> s_tmpSeq{0};
        std::lock_guard<std::mutex> lock(s_writeMutex);
        std::error_code ec;
        if (path.has_parent_path())
        {
            std::filesystem::create_directories(path.parent_path(), ec);
            if (ec)
                return false;
        }
        const uint64_t stamp = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
                               (s_tmpSeq.fetch_add(1u, std::memory_order_relaxed) + 1u);
        std::filesystem::path tmp = path;
        tmp += "." + std::to_string(stamp) + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out.is_open())
                return false;
            out.write(data.data(), static_cast<std::streamsize>(data.size()));
            out.flush();
            if (!out.good())
            {
                out.close();
                std::filesystem::remove(tmp, ec);
                return false;
            }
            out.close();
            if (out.fail())
            {
                std::filesystem::remove(tmp, ec);
                return false;
            }
        }
        std::filesystem::rename(tmp, path, ec);
        if (ec)
        {
            std::filesystem::remove(tmp, ec);
            return false;
        }
        return true;
    }
} // namespace rhi::vkcache
