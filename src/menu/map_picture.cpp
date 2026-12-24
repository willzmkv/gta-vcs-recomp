// See map_picture.h.
#include "menu/map_picture.h"

#include "core/png.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <system_error>
#include <thread>
#include <vector>

namespace mappicture
{
    namespace
    {
        std::thread g_thread;
        std::atomic<bool> g_read{false}, g_exists{false};
        std::vector<std::vector<uint8_t>> g_levels;
        std::vector<const void *> g_pointers;
        int g_size = 0;

        void read(const std::filesystem::path &path)
        {
            int w = 0, h = 0;
            std::vector<uint8_t> p;
            if (!core::readPng(path, w, h, p) || w != h || (w & (w - 1)) != 0)
            {
                std::fprintf(stderr, "[gmenu] the map's picture could not be read\n");
                g_exists = false;
                return;
            }
            for (size_t i = 0; i < p.size(); i += 4) // the PS2's alpha (128: opaque) to ours, premultiplied
            {
                const uint32_t a = std::min(255u, p[i + 3] * 2u);
                for (int c = 0; c < 3; ++c)
                    p[i + c] = static_cast<uint8_t>((p[i + c] * a + 127) / 255);
                p[i + 3] = static_cast<uint8_t>(a);
            }
            g_levels.push_back(std::move(p));
            for (int size = w / 2; size >= 1; size /= 2)
            {
                const std::vector<uint8_t> &from = g_levels.back();
                std::vector<uint8_t> to(static_cast<size_t>(size) * static_cast<size_t>(size) * 4);
                const size_t row = static_cast<size_t>(size) * 8;
                for (int y = 0; y < size; ++y)
                {
                    const uint8_t *a = &from[static_cast<size_t>(y) * 2 * row];
                    uint8_t *out = &to[static_cast<size_t>(y) * row / 2];
                    for (int x = 0; x < size; ++x, a += 8, out += 4)
                        for (int c = 0; c < 4; ++c)
                            out[c] = static_cast<uint8_t>((a[c] + a[c + 4] + a[c + row] + a[c + row + 4] + 2) / 4);
                }
                g_levels.push_back(std::move(to));
            }
            for (const std::vector<uint8_t> &l : g_levels)
                g_pointers.push_back(l.data());
            g_size = w;
            g_read.store(true, std::memory_order_release);
        }
    }

    void start(const std::filesystem::path &path)
    {
        std::error_code ec;
        if (g_thread.joinable() || !std::filesystem::is_regular_file(path, ec))
            return;
        g_exists = true;
        g_thread = std::thread(read, path);
    }

    void stop()
    {
        if (g_thread.joinable())
            g_thread.join();
        g_read = g_exists = false;
        g_levels.clear();
        g_pointers.clear();
        g_size = 0;
    }

    bool exists() { return g_exists; }
    int size() { return g_read.load(std::memory_order_acquire) ? g_size : 0; }

    void give(vcs::menu::KitFrame &frame)
    {
        const int s = size();
        frame.mapSize = s;
        frame.mapLevels = s ? g_pointers.data() : nullptr;
        frame.mapLevelCount = s ? static_cast<int>(g_pointers.size()) : 0;
    }
}
