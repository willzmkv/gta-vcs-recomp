// [vcs][sa] Photo mode PNG saver (see game/vcs_photo.h).
#include "game/vcs_photo.h"

#include "game/vcs_guest.h"
#include "game/vcs_rwcheck.h"
#include "game/vcs_trainer.h"
#include "ps2_runtime.h"
#include "runtime/ps2_control.h"
#include "runtime/ps2_host_std.h"
#include "util/env.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>

namespace vcs::photo
{
    namespace
    {
        // Verified VCS SLUS-21590 CPed offsets (game_info.cpp, vcs_aim.cpp).
        constexpr uint32_t kPlayerPed = 0x004E4910u;
        constexpr uint32_t kPedStride = 0xD20u;
        constexpr uint32_t kPedWeapons = 0x578u;
        constexpr uint32_t kWeaponStride = 0x1Cu;
        constexpr uint32_t kPedActiveSlot = 0x789u;
        constexpr uint32_t kCameraWeaponType = 38u;

        const uint8_t *g_rdram = nullptr;
        int g_lastAmmo = -1;
        std::chrono::steady_clock::time_point g_lastShot{};
        int g_photos = 0;

        bool enabled()
        {
            static const bool on = vcs_env::defaultOn("VCS_PHOTO_SAVE");
            return on;
        }

        std::string localStamp()
        {
            const std::time_t t = std::time(nullptr);
            std::tm local{};
#if defined(_WIN32)
            localtime_s(&local, &t);
#else
            localtime_r(&t, &local);
#endif
            char buf[40];
            std::strftime(buf, sizeof(buf), "camera_%Y-%m-%d_%H-%M-%S", &local);
            return buf;
        }
    } // namespace

    void install(PS2Runtime &runtime)
    {
        g_rdram = runtime.memory().getRDRAM();
        g_lastAmmo = -1;
        g_lastShot = {};
        g_photos = 0;
    }

    void frame(const std::filesystem::path &dataDir)
    {
        if (!enabled() || !g_rdram)
            return;
        const vcs_guest::ExtendedLayout layout = vcs::rwcheck::activeGuestLayout();
        uint32_t ped = 0;
        if (!vcs_guest::readIn(g_rdram, kPlayerPed, ped, layout))
            return;
        int ammo = -1;
        if (vcs_guest::inRam(ped, kPedStride, layout))
        {
            uint8_t slotByte = 0;
            if (vcs_guest::readIn(g_rdram, ped + kPedActiveSlot, slotByte, layout))
            {
                const int8_t slot = static_cast<int8_t>(slotByte);
                if (slot >= 0 && slot < 10)
                {
                    const uint32_t w = ped + kPedWeapons + static_cast<uint32_t>(slot) * kWeaponStride;
                    uint32_t type = 0, totalAmmo = 0;
                    if (vcs_guest::readIn(g_rdram, w, type, layout) && type == kCameraWeaponType &&
                        vcs_guest::readIn(g_rdram, w + 0x0Cu, totalAmmo, layout))
                    {
                        ammo = static_cast<int>(totalAmmo);
                    }
                }
            }
        }
        const int before = g_lastAmmo;
        g_lastAmmo = ammo;
        if (!shutterDetected(before, ammo))
            return;
        const auto now = ps2x::hostNow();
        if (g_lastShot.time_since_epoch().count() != 0 && now - g_lastShot < std::chrono::milliseconds(300))
            return;
        g_lastShot = now;

        const char *envDir = vcs_env::nonEmpty("VCS_PHOTO_DIR");
        const std::filesystem::path dir =
            envDir ? std::filesystem::path(reinterpret_cast<const char8_t *>(envDir)) : dataDir / "photos";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const std::string stamp = localStamp();
        std::filesystem::path path = dir / (stamp + ".png");
        for (int n = 2; std::filesystem::exists(path, ec); ++n)
            path = dir / (stamp + "_" + std::to_string(n) + ".png");
        ++g_photos;
        std::fprintf(stderr, "[photo] shutter (film %d -> %d): %s\n", before, ammo, path.string().c_str());
        ps2control::requestScreenshot(path.string(), [path](const std::string &size) {
            if (size.empty())
            {
                std::fprintf(stderr, "[photo] could not write %s\n", path.string().c_str());
                return;
            }
            std::fprintf(stderr, "[photo] saved %s (%s)\n", path.string().c_str(), size.c_str());
            vcs::trainer::notifyScreenshot("Photo saved: " + path.filename().string());
        });
    }
} // namespace vcs::photo
