// GTA: Vice City Stories (PS2) native launcher.
//
// Finds the user's disc image, checks it holds the supported executable,
// maps it as cdrom0: and boots the recompiled game.
//
//   vcs.exe [path\to\Grand Theft Auto - Vice City Stories (USA).iso]
//
// Without an argument it uses "iso=" from vcs.ini next to the exe, then the
// first *.iso in the exe's folder or the current folder.
#include "ps2_runtime.h"
#include "runtime/gs/gs_hw.h"
#include "runtime/ps2_disc_image.h"
#include "runtime/ps2_perf.h"

#include "debug/crash.h"
#include "debug/game_info.h"
#include "debug/profiler.h"
#include "debug/rig.h"
#include "game/vcs_saves.h"
#include "game/vcs_trainer.h"
#include "debug/selftest.h"
#include "debug/watchdog.h"
#include "disc/iso_image.h"
#include "disc/vcs_disc_id.h"
#include "game/vcs_aim.h"
#include "game/vcs_bugshot.h"
#include "game/vcs_diag.h"
#include "game/vcs_display.h"
#include "game/vcs_droplets.h"
#include "game/vcs_driveby.h"
#include "game/vcs_crouch.h"
#include "game/vcs_executions.h"
#include "game/vcs_gore.h"
#include "game/vcs_gps.h"
#include "game/vcs_framerate.h"
#include "game/vcs_movie.h"
#include "game/vcs_hud.h"
#include "game/vcs_input.h"
#include "game/vcs_keymap_view.h"
#include "game/vcs_lua.h"
#include "game/vcs_photo.h"
#include "game/vcs_record.h"
#include "game/vcs_records.h"
#include "game/vcs_subtitle_names.h"
#include "game/vcs_sfxmod.h"
#include "game/vcs_text_language.h"
#include "game/vcs_toolkeys.h"
#include "game/vcs_dualsense.h"
#include "game/vcs_prompts.h"
#include "game/vcs_volume.h"
#include "game/vcs_fog.h"
#include "game/vcs_distance.h"
#include "game/vcs_sim_lod.h"
#include "game/vcs_distant.h"
#include "game/vcs_memory.h"
#include "game/vcs_world.h"
#include "game/vcs_world_hd.h"
#include "game/vcs_world_hd_coronas.h"
#include "game/vcs_streaming_trace.h"
#include "mods/modloader.h"
#include "mods/rwconv.h"
#include "mods/vcs_imgmove.h"
#include "mods/vcs_moddraw.h"
#include "mods/vcs_texmod.h"
#include "mods/vcs_textmod.h"
#include "game/vcs_world_detail.h"
#include "platform/env_file.h"
#include "platform/large_code.h"
#include "platform/malloc_limits.h"
#include "platform/platform.h"
#include "render/presenter.h"
#include "render/upscaler.h"
#include "rhi/rhi.h"
#include "settings/profiles.h"
#include "settings/settings.h"
#include "ui/settings_menu.h"
#include "ui/global_menu.h"
#include "ui/trainer_menu.h"
#include "ui/ui_theme.h"
#include "runtime/ps2_audio_out.h"
#include "runtime/ps2_control.h"
#include "util/sha1.h"

#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#if defined(PS2X_PGO_GEN)
extern "C" int __llvm_profile_write_file(void); // clang's profile runtime (instrumented build, tools/build.py --opt pgo)
#endif

namespace fs = std::filesystem;

namespace vcs
{
    void configureWatch(uint8_t *rdram); // debug/watch.cpp
}

namespace
{
    using vcs::disc::kElfName;
    using vcs::disc::kElfSha1;

    class MappedDisc final : public IPS2DiscImage
    {
    public:
        explicit MappedDisc(const vcs::IsoImage &iso) : m_iso(iso) {}

        bool findFile(std::string_view ps2Path, uint32_t &lsn, uint32_t &sizeBytes, bool &isDirectory) const override
        {
            vcs::IsoEntry entry;
            if (!m_iso.find(ps2Path, entry))
                return false;
            lsn = entry.lba;
            sizeBytes = entry.size;
            isDirectory = entry.isDirectory;
            return true;
        }

        bool readBytes(uint64_t offset, size_t byteCount, void *destination) const override
        {
            return m_iso.readBytes(offset, byteCount, destination);
        }

        uint32_t totalSectors() const override { return m_iso.totalSectors(); }

        bool listDirectory(std::string_view ps2Path, std::vector<DirEntry> &out) const override
        {
            const vcs::IsoImage::Children *kids = m_iso.children(ps2Path);
            if (!kids)
                return false;
            out.clear();
            out.reserve(kids->size());
            for (const auto &[name, entry] : *kids)
                out.push_back(DirEntry{name, entry.lba, entry.size, entry.isDirectory});
            return true;
        }

    private:
        const vcs::IsoImage &m_iso;
    };

    fs::path exeDirectory()
    {
#if defined(_WIN32)
        wchar_t buffer[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
        if (n > 0 && n < MAX_PATH)
            return fs::path(buffer).parent_path();
#elif defined(__linux__)
        std::error_code ec;
        const fs::path self = fs::read_symlink("/proc/self/exe", ec);
        if (!ec && !self.empty())
            return self.parent_path();
#endif
        return fs::current_path();
    }

    fs::path dataDirectory()
    {
        // VCS_DATA_DIR: another save / cache folder (scripted test runs start from an empty memory card)
        if (const char *dir = std::getenv("VCS_DATA_DIR"); dir && *dir)
            return fs::path(dir);
#if defined(_WIN32)
        if (const char *local = std::getenv("LOCALAPPDATA"))
            return fs::path(local) / "VCSRecomp";
#endif
        if (const char *xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg == '/') // absolute only (the XDG spec)
            return fs::path(xdg) / "VCSRecomp";
        if (const char *home = std::getenv("HOME"))
            return fs::path(home) / ".local/share/VCSRecomp";
        return exeDirectory() / "userdata";
    }

    fs::path isoFromIni(const fs::path &ini)
    {
        std::ifstream in(ini);
        std::string line;
        while (std::getline(in, line))
        {
            if (line.rfind("iso=", 0) == 0)
            {
                std::string value = line.substr(4);
                while (!value.empty() && (value.back() == '\r' || value.back() == ' ' || value.back() == '"'))
                    value.pop_back();
                if (!value.empty() && value.front() == '"')
                    value.erase(0, 1);
                return fs::u8path(value);
            }
        }
        return {};
    }

    void setEnv(const char *name, const std::string &value)
    {
#if defined(_WIN32)
        _putenv_s(name, value.c_str());
#else
        setenv(name, value.c_str(), 1);
#endif
    }

    // Display aspect limits: narrower than 4:3 would cut the original view (Hor+ only widens), wider than 32:9 is not
    // checked (the horizontal view reaches 124 degrees at 32:9 with the game's 70-degree FOV).
    constexpr float kNarrowestAspect = 4.0f / 3.0f, kWidestAspect = 32.0f / 9.0f;
    float g_appliedAspect = 0.0f;
    fs::path g_dataDir;

    // The window's shape for "Match window", false while there is no window (or it is minimised).
    bool windowAspect(float &aspect)
    {
        int w = 0, h = 0;
        platform::windowSize(w, h);
        if (w <= 0 || h <= 0)
            return false;
        aspect = std::clamp(static_cast<float>(w) / static_cast<float>(h), kNarrowestAspect, kWidestAspect);
        return true;
    }

    // display.aspect: 43, 1610, 169, 219, 329, or 0 = the window's shape
    float aspectFor(int code)
    {
        switch (code)
        {
        case 1610:
            return 16.0f / 10.0f;
        case 169:
            return 16.0f / 9.0f;
        case 219:
            return 21.0f / 9.0f;
        case 329:
            return 32.0f / 9.0f;
        case 0:
        {
            float a = g_appliedAspect > 0.0f ? g_appliedAspect : 4.0f / 3.0f; // no window yet: followWindowAspect
            windowAspect(a);
            return a;
        }
        default:
            return 4.0f / 3.0f;
        }
    }

    // Display > Cutscene black bars: always on at 4:3 (the PS2's picture; the menu greys the setting out), the player's
    // choice in widescreen. "Match window" with a 4:3 window counts as 4:3.
    bool cutsceneBarsLocked() { return g_appliedAspect < 4.0f / 3.0f + 0.01f; }
    void applyCutsceneBars()
    {
        vcs::setCutsceneBars(cutsceneBarsLocked() || settings::value("display.cutscene_bars") != 0);
    }

    // Display aspect: the presenter's ratio, the game camera's Hor+ widening and the HUD squeeze (game/vcs_display.h).
    void applyAspect()
    {
        const float aspect = aspectFor(settings::value("display.aspect"));
        g_appliedAspect = aspect;
        present::setDisplayAspect(aspect);
        vcs::setAspectWidening(aspect / (4.0f / 3.0f));
        gsHwSetAspectWidening(aspect / (4.0f / 3.0f)); // post effects keep their 4:3 proportions
        const int hud = settings::value("display.hud");
        gsHwSetHudSqueeze(hud != 1 ? (4.0f / 3.0f) / aspect : 1.0f);
        vcs::setHudSqueeze(hud != 1 ? (4.0f / 3.0f) / aspect : 1.0f); // the scope mask's bars (game/vcs_hud.h)
        vcs::setHudAnchoring(hud == 2); // per-element placement (game/vcs_hud.h)
        applyCutsceneBars();
        std::fprintf(stderr, "[settings] display aspect %.3f, HUD %s\n", aspect, hud == 0 ? "4:3" : hud == 2 ? "screen edges" : "stretched");
    }

    // Each host frame: Alt+Enter switches between full screen and the window (the game's pad leaves Enter alone while
    // Alt is held, so it does not also press Start). An environment override (VCS_FULLSCREEN) switches for this run only.
    void altEnter()
    {
        auto down = [](int k) { return platform::keyDown(k) || ps2control::keyDown(k); };
        auto pressed = [](int k) { return platform::keyPressed(k) || ps2control::keyPressed(k); };
        if (!(down(platform::KEY_LEFT_ALT) || down(platform::KEY_RIGHT_ALT)) ||
            !(pressed(platform::KEY_ENTER) || pressed(platform::KEY_KP_ENTER)))
            return;
        const int next = platform::fullscreen() ? 0 : 1;
        if (!settings::set("display.window", next))
            platform::setFullscreen(next != 0);
        std::fprintf(stderr, "[settings] Alt+Enter: %s\n", next ? "full screen" : "windowed");
    }

    // Each host frame, before the menus draw: the screenshot key (Keyboard > Menus, F8) saves this frame's picture as
    // shown - menus and overlays included, at the window's size - as screenshots/vcs_<date>_<time>.png next to vcs.exe
    // (VCS_SCREENSHOT_DIR: another folder). The notices of earlier shots are left out of it; nothing while the settings
    // menu waits for a key to bind.
    void screenshotKey()
    {
        if (!vcs::toolkeys::pressed(vcs::toolkeys::Tool::Screenshot))
            return;
        ui::hideScreenshotNotices();
        const char *env = std::getenv("VCS_SCREENSHOT_DIR");
        const fs::path dir = env && *env ? fs::path(env) : exeDirectory() / "screenshots";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const std::time_t t = std::time(nullptr);
        std::tm local{};
#if defined(_WIN32)
        localtime_s(&local, &t);
#else
        localtime_r(&t, &local);
#endif
        char stamp[32];
        std::strftime(stamp, sizeof(stamp), "vcs_%Y-%m-%d_%H-%M-%S", &local);
        fs::path path = dir / (std::string(stamp) + ".png");
        for (int n = 2; fs::exists(path, ec); ++n) // several in one second
            path = dir / (std::string(stamp) + "_" + std::to_string(n) + ".png");
        const auto asked = std::chrono::steady_clock::now();
        ps2control::requestScreenshot(path.string(), [path, asked](const std::string &size) {
            if (size.empty())
            {
                std::fprintf(stderr, "[screenshot] could not write %s\n", path.string().c_str());
                vcs::trainer::notifyScreenshot("Screenshot failed: cannot write " + path.parent_path().string());
                return;
            }
            std::fprintf(stderr, "[screenshot] %s (%s, %.0f ms)\n", path.string().c_str(), size.c_str(),
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - asked).count());
            vcs::trainer::notifyScreenshot("Screenshot saved: " + path.filename().string());
        });
    }

    // Each host frame: "Match window" follows the window as it is resized, moved to another monitor or made full screen.
    void followWindowAspect()
    {
        float aspect = 0.0f;
        if (settings::value("display.aspect") == 0 && windowAspect(aspect) && std::fabs(aspect - g_appliedAspect) > 1e-3f)
            applyAspect();
    }

    // Display / Graphics presets: the settings each one sets (the rest stay as they are). Authentic is their defaults,
    // except the frame rate: the default is 60 fps with frame-rate independent timing (DECISIONS.md 2026-10-30), the
    // PS2's is 30 with its own timing.
    struct Preset
    {
        const char *key;
        int value;
    };
    const Preset kEnhanced[] = {{"display.aspect", 0},   {"display.hud", 2},    {"display.scale", 0},
                                {"display.msaa", 4},     {"display.aniso", 16}, {"display.timing", 1},
                                {"display.fps", vcs::kCapRefresh}, {"display.vsync", 0},
                                {"graphics.rain_droplets", 1}, {"graphics.stochastic", 1}};
    const Preset kLight[] = {{"display.aspect", 0}, {"display.hud", 2},    {"display.scale", 1},  {"display.msaa", 1},
                             {"display.aniso", 4},  {"display.timing", 1}, {"display.fps", 60}, {"display.vsync", 0},
                             {"graphics.rain_droplets", 1}, {"graphics.stochastic", 1}};
    const char *const kPresetKeys[] = {"display.aspect", "display.hud", "display.cutscene_bars", "display.scale",
                                       "display.upscaler", "display.upscale_quality", "display.upscale_sharpness",
                                       "display.render_pct",
                                       "display.msaa", "display.aniso",  "display.timing", "display.fps", "display.vsync",
                                       "graphics.rain_droplets", "graphics.stochastic"};

    template <size_t N> void applyPreset(const char *name, const Preset (&values)[N])
    {
        for (const Preset &p : values)
            settings::set(p.key, p.value);
        std::fprintf(stderr, "[settings] preset %s\n", name);
    }

    const Preset kAuthenticValues[] = {{"display.aspect", 43}, {"display.timing", 0}, {"display.fps", 30}};

    void applyAuthentic()
    {
        for (const char *key : kPresetKeys)
            for (const settings::Spec &s : settings::all())
                if (s.key == key)
                    settings::set(s.key, s.defaultValue);
        for (const Preset &p : kAuthenticValues)
            settings::set(p.key, p.value);
        std::fprintf(stderr, "[settings] preset Authentic\n");
    }

    // Graphics > Upscaler: FSR 1 is the presenter's (render/upscaler.h), FSR 3.1 / 4.1 the renderer's (gsHwSetTemporalUpscaler)
    void applyUpscaler(int v)
    {
        gsHwSetTemporalUpscaler(v);
        // one the card does not have: FSR 1 in its place (checkUpscaler)
        const bool fsr1 = v == 1 || (v >= 3 && gsHwTemporalAvailable(v) == 0);
        render::upscale::setMode(fsr1 ? render::upscale::Mode::Fsr1 : render::upscale::Mode::Off);
        gsHwSetDisplayAtFrameSize(fsr1);
    }

    // Each host frame: whether the card has the chosen upscaler is known once the renderer ran a frame with it
    void checkUpscaler()
    {
        static int told = 0;
        const int v = gsHwTemporalUpscaler();
        if (v == told || (v && gsHwTemporalAvailable(v) < 0))
            return;
        told = v;
        if (!v || gsHwTemporalAvailable(v))
            return;
        applyUpscaler(v);
        std::fprintf(stderr, "[settings] FSR %s is not available here (Vulkan or Direct3D 12, AMD's DLL beside the game%s): "
                             "FSR 1 instead\n", v == 4 ? "4.1" : "3.1", v == 4 ? ", a card it supports" : "");
        vcs::trainer::notify(v == 4 ? "FSR 4.1 is not available on this PC: using FSR 1" : "FSR 3.1 is not available on this PC: using FSR 1");
    }

    // Each host frame: the frame-rate counter (Display > Show frame rate) - game frames per second, measured over half
    // a second, in the corner the setting names.
    void drawFrameRateCounter()
    {
        const int corner = settings::value("display.fps_counter");
        if (corner == 0 || ps2control::hiddenMode())
            return;
        static auto since = std::chrono::steady_clock::now();
        static uint64_t framesThen = vcs::rig::gameFrames();
        static float fps = 0.0f;
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - since).count();
        if (seconds >= 0.5)
        {
            const uint64_t frames = vcs::rig::gameFrames();
            fps = static_cast<float>((frames - framesThen) / seconds);
            framesThen = frames;
            since = now;
        }
        char text[32];
        std::snprintf(text, sizeof(text), "%.0f fps", fps);
        const ImGuiViewport *vp = ImGui::GetMainViewport();
        const float size = std::max(16.0f, vp->Size.y / 40.0f);
        ImFont *font = ImGui::GetFont();
        const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
        const float margin = size * 0.6f;
        const float x = corner == 1 || corner == 3 ? vp->Pos.x + margin : vp->Pos.x + vp->Size.x - margin - extent.x;
        const float y = corner == 1 || corner == 2 ? vp->Pos.y + margin : vp->Pos.y + vp->Size.y - margin - extent.y;
        ImDrawList *draw = ImGui::GetForegroundDrawList();
        draw->AddText(font, size, ImVec2(x + 1.5f, y + 1.5f), IM_COL32(0, 0, 0, 200), text);
        draw->AddText(font, size, ImVec2(x, y), IM_COL32(255, 255, 160, 255), text);
    }

    // The player settings (settings/settings.h). The menu shows pages (tabs) in the order they first appear here, each
    // page's sections likewise, and the rows of a section in this order. vcs.ini next to vcs.exe holds them along
    // with iso=; a setting's vcs.ini key stays the same when it moves to another page.
    void registerSettings()
    {
        using settings::Apply;
        using settings::Type;
        settings::Spec s;

        vcs::textlanguage::registerSettings(&vcs::mods::changed); // Display > Language, first of all (game/vcs_text_language.h)

        s = {};
        s.key = "presets.authentic";
        s.page = "Display";
        s.section = "Presets";
        s.label = "Authentic (PS2)";
        s.help = "The PS2's picture and timing: 4:3, original resolution, no anti-aliasing, 30 fps. Sets the Display and "
                 "Graphics pages; controls, sound and the window mode stay as they are.";
        s.type = Type::Action;
        s.button = "Apply";
        s.onChange = [](int) { applyAuthentic(); };
        settings::add(s);

        s = {};
        s.key = "presets.enhanced";
        s.page = "Display";
        s.section = "Presets";
        s.label = "Enhanced";
        s.help = "Widescreen in the window's shape with the HUD at the screen edges, rendered at the window's resolution, "
                 "4x anti-aliasing, 16x texture filtering and frame-rate independent timing at the display's refresh rate. "
                 "Needs a reasonably modern graphics card; resolution, anti-aliasing and timing apply after a restart.";
        s.type = Type::Action;
        s.button = "Apply";
        s.onChange = [](int) { applyPreset("Enhanced", kEnhanced); };
        settings::add(s);

        s = {};
        s.key = "presets.light";
        s.page = "Display";
        s.section = "Presets";
        s.label = "Widescreen, light";
        s.help = "Widescreen and 60 fps for older PCs and integrated graphics: the original resolution, no anti-aliasing, "
                 "4x texture filtering. Resolution and timing apply after a restart.";
        s.type = Type::Action;
        s.button = "Apply";
        s.onChange = [](int) { applyPreset("Widescreen, light", kLight); };
        settings::add(s);

        s = {};
        s.key = "display.window";
        s.page = "Display";
        s.section = "Screen";
        s.label = "Window mode";
        s.help = "Full screen covers the monitor the window is on, at the desktop's resolution (borderless: switching "
                 "and Alt+Tab are instant). Alt+Enter switches too.";
        s.type = Type::Choice;
        s.choices = {{"Windowed", 0}, {"Full screen", 1}};
        s.defaultValue = 0;
        s.env = "VCS_FULLSCREEN";
        s.onChange = [](int v) { platform::setFullscreen(v != 0); };
        s.read = [] { return platform::fullscreen() ? 1 : 0; };
        settings::add(s);

        s = {};
        s.key = "display.aspect";
        s.page = "Display";
        s.section = "Screen";
        s.label = "Aspect ratio";
        s.help = "Widescreen and ultrawide show more to the sides (Hor+); 4:3 is the original picture. Match window "
                 "follows the window's shape (between 4:3 and 32:9), for monitors such as 3440x1440 that are not "
                 "exactly 21:9.";
        s.type = Type::Choice;
        s.choices = {{"4:3 (original)", 43}, {"16:10", 1610}, {"16:9", 169}, {"21:9", 219}, {"32:9", 329}, {"Match window", 0}};
        s.defaultValue = 0;
        s.env = "VCS_ASPECT";
        s.onChange = [](int) { applyAspect(); };
        settings::add(s);

        s = {};
        s.key = "display.hud";
        s.page = "Display";
        s.section = "Screen";
        s.label = "HUD";
        s.help = "In widescreen: keep the HUD, text and menus at 4:3 in the middle, move each HUD element to the screen "
                 "edge it is near (keeping its 4:3 shape), or stretch them to the screen.";
        s.type = Type::Choice;
        s.choices = {{"Keep 4:3", 0}, {"Screen edges", 2}, {"Stretch", 1}};
        s.env = "VCS_HUD";
        s.defaultValue = 0;
        s.onChange = [](int) { applyAspect(); };
        settings::add(s);

        s = {};
        s.key = "display.cutscene_bars";
        s.page = "Display";
        s.section = "Screen";
        s.label = "Cutscene black bars";
        s.help = "The black bars above and below cutscenes, as on the PS2. Off shows the whole picture in widescreen "
                 "(the PS2's own widescreen mode had none).";
        s.type = Type::Toggle;
        s.defaultValue = 1;
        s.env = "VCS_CUTSCENE_BARS";
        s.onChange = [](int) { applyCutsceneBars(); };
        s.locked = [] { return cutsceneBarsLocked(); };
        s.lockedValue = 1;
        s.lockedNote = "Always on at 4:3, as on the PS2: choose a widescreen aspect ratio to change it.";
        settings::add(s);

        s = {};
        s.key = "display.cutscene_framing";
        s.page = "Display";
        s.section = "Screen";
        s.label = "Cutscene framing";
        s.help = "PS2: cutscenes show the width the PS2 showed and fill the widescreen screen by cutting the top and bottom, "
                 "as its black bars did - people a scene keeps just off screen stay off screen until they walk in (the "
                 "black bars are not drawn over it). Wide: the extra width of gameplay in cutscenes too; people waiting "
                 "at the edges can be seen. No difference at 4:3.";
        s.type = Type::Choice;
        s.choices = {{"PS2", 1}, {"Wide", 0}};
        s.defaultValue = 1;
        s.env = "VCS_CUTSCENE_FRAMING";
        s.onChange = [](int v) { vcs::setCutsceneFraming(v != 0); };
        settings::add(s);

        // Graphics quality presets matching Launcher (launcher/model/game_config.cpp).
        struct GfxPreset
        {
            const char *key, *label, *help;
            int scale, msaa, aniso, hdRadius, view, detail, fogDist, fogStart, streaming, popDist, veh, ped, bands, distTraffic,
                distCrowds, droplets, stochastic;
        };
        const GfxPreset gfxPresets[] = {
            {"presets.gfx_original", "Original (PS2)",
             "Original PlayStation 2 / PSP fidelity: 1x resolution, no MSAA/anisotropy, 5.4 MB streaming pool, and stock "
             "~260 m draw/population limits.",
             1, 1, 0, 0, 0, 0, 20, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
            {"presets.gfx_low", "Low",
             "1x resolution with 2x MSAA, 4x anisotropy, ~450 m detailed city, 12 MB streaming pool, and a modest boost to "
             "draw distance and population.",
             1, 2, 4, 1, 25, 20, 35, 30, 12, 20, 15, 15, 0, 20, 15, 1, 1},
            {"presets.gfx_medium", "Medium",
             "Match window resolution, 4x MSAA, 8x anisotropy, ~450 m detailed city, 20 MB streaming pool, and Crowd bands.",
             0, 4, 8, 1, 45, 40, 50, 60, 20, 40, 30, 30, 1, 40, 35, 1, 1},
            {"presets.gfx_high", "High",
             "2x supersampling, 4x MSAA, 16x anisotropy, ~580 m detailed city, 30 MB streaming pool, and high draw/population "
             "distance.",
             2, 4, 16, 2, 75, 70, 75, 120, 30, 65, 55, 55, 1, 65, 60, 1, 1},
            {"presets.gfx_ultra", "Vice Ultra",
             "4x supersampling, 8x MSAA, 16x anisotropy, full ~720 m HD world, 30 MB streaming pool, and maximum view/detail "
             "reach.",
             4, 8, 16, 3, 100, 100, 100, 180, 30, 85, 75, 75, 1, 80, 80, 1, 1},
        };
        for (const GfxPreset &gp : gfxPresets)
        {
            s = {};
            s.key = gp.key;
            s.page = "Graphics";
            s.section = "Presets";
            s.label = gp.label;
            s.help = gp.help;
            s.type = Type::Action;
            s.button = "Apply";
            s.onChange = [gp](int) {
                settings::set("display.scale", gp.scale);
                settings::set("display.msaa", gp.msaa);
                settings::set("display.aniso", gp.aniso);
                settings::set("graphics.post_process", 1);
                settings::set("graphics.rain_droplets", gp.droplets);
                settings::set("graphics.stochastic", gp.stochastic);
                settings::set("world.hd_radius", gp.hdRadius);
                settings::set("world.view_distance", gp.view);
                settings::set("world.detail_distance", gp.detail);
                settings::set("fog.distance", gp.fogDist);
                settings::set("fog.start", gp.fogStart);
                settings::set("memory.streaming", gp.streaming);
                settings::set("world.population_distance", gp.popDist);
                settings::set("world.vehicle_density", gp.veh);
                settings::set("world.pedestrian_density", gp.ped);
                settings::set("world.crowd_bands", gp.bands);
                settings::set("world.distant_traffic", gp.distTraffic);
                settings::set("world.distant_crowds", gp.distCrowds);
                if (std::string_view(gp.key) == "presets.gfx_original")
                {
                    settings::set("display.upscaler", 0);
                    settings::set("display.render_pct", 100);
                }
                std::fprintf(stderr, "[settings] graphics preset %s\n", gp.label);
            };
            settings::add(s);
        }

        // The graphics API, when the build has more than one (Windows: D3D11, D3D12, Vulkan; Linux: Vulkan);
        // VCS_RHI=d3d11|d3d12|vulkan|null chooses for one run (render/presenter.h).
        s = {};
        s.key = "display.renderer";
        s.page = "Graphics";
        s.section = "Renderer";
        s.label = "Graphics API";
        s.help = "The graphics API the game draws with. D3D12 (the default on Windows) costs the CPU least per draw - dense "
                 "streets, many cars; D3D11 is the reference it is checked against; Vulkan is supported on Windows and Linux.";
        s.type = Type::Choice;
        for (rhi::Backend b : {rhi::Backend::D3D11, rhi::Backend::D3D12, rhi::Backend::Vulkan})
            if (rhi::backendBuilt(b))
                s.choices.push_back({rhi::backendName(b), static_cast<int>(b)});
        s.defaultValue = static_cast<int>(rhi::defaultBackend());
        s.apply = Apply::Restart;
        s.onChange = [](int v) { present::setBackend(v); };
        if (s.choices.size() > 1)
            settings::add(s);

        // The graphics card, on a PC with more than one (GitHub issue 112: a laptop started the game on its integrated
        // chip): the cards this PC has, by name, the fastest first and the default. vcs.ini keeps the card's id (rhi::Gpu);
        // a card no longer there falls back to the fastest. The log's "[rhi] graphics cards" line names them with their
        // ids (VCS_GPU=<id> for one run), "[present] ... on ..." the one in use.
        if (const std::vector<rhi::Gpu> gpus = rhi::listGpus(); !gpus.empty())
        {
            s = {};
            s.key = "display.gpu";
            s.page = "Graphics";
            s.section = "Renderer";
            s.label = "Graphics card";
            s.help = "The graphics card the game draws with, on a PC with more than one (most gaming laptops). The first "
                     "is the fastest, and the default.";
            s.type = Type::Choice;
            // Mesa adds its driver and the chip ("... (RADV NAVI32)"), too long for the menu's row: left out there, unless
            // two cards would then read the same
            auto shortName = [](const std::string &name) {
                for (const char *driver : {" (RADV ", " (NVK "})
                    if (const size_t at = name.find(driver); at != std::string::npos)
                        if (const size_t end = name.find(')', at); end != std::string::npos)
                            return name.substr(0, at) + name.substr(end + 1);
                return name;
            };
            for (const rhi::Gpu &g : gpus)
            {
                const std::string label = shortName(g.name);
                const bool twice = std::count_if(gpus.begin(), gpus.end(), [&](const rhi::Gpu &o) { return shortName(o.name) == label; }) > 1;
                s.choices.push_back({(twice ? g.name : label) + (g.integrated ? " (integrated)" : ""), g.id});
            }
            s.defaultValue = gpus[0].id;
            s.apply = Apply::Restart;
            s.env = "VCS_GPU";
            s.onChange = [](int v) { present::setGpu(v); };
            settings::add(s);
        }

        auto syncRenderPercent = [] {
            const int pct = settings::value("display.scale") == 0 ? settings::value("display.render_pct") : 100;
            gsHwSetRenderPercent(pct);
        };

        s = {};
        s.key = "display.scale";
        s.alias = "scale";
        s.page = "Graphics";
        s.section = "Image quality";
        s.label = "Internal resolution";
        s.help = "Renders the game at a multiple of 640x448 (in widescreen as many times wider as the view: 1x at 16:9 "
                 "is 853x448), or at the window's own resolution (sharpest; the effects keep the original's look). "
                 "Costs GPU time.";
        s.locked = [] { return gsHwTemporalUpscaler() != 0; };
        s.lockedValue = 0;
        s.lockedNote = "Greyed because Upscaler quality decides it with FSR 3.1 and FSR 4.1.";
        s.type = Type::Choice;
        s.choices = {{"1x (original)", 1}, {"2x", 2}, {"3x", 3}, {"4x", 4}, {"6x", 6}, {"8x", 8}, {"Match window", 0}};
        s.defaultValue = 1;
        s.apply = Apply::Restart;
        s.env = "PS2X_HW_SCALE";
        s.onChange = [syncRenderPercent](int v) {
            setEnv("PS2X_HW_SCALE", std::to_string(v)); // read when the renderer starts
            syncRenderPercent();
        };
        settings::add(s);

        // [gta-recomp][sa] Spatial upscaler (FSR 1 EASU + RCAS) and Match-window render resolution percentage
        s = {};
        s.key = "display.upscaler";
        s.page = "Graphics";
        s.section = "Image quality";
        s.label = "Upscaler";
        s.help = "Draws the game smaller and enlarges it to the window with AMD FSR: more frames per second when the "
                 "graphics card is the limit. FSR 3.1 and FSR 4.1 rebuild the detail from the frames before (Upscaler "
                 "quality says how much smaller they draw) and replace MSAA; FSR 4.1 looks best and costs the most: on RX 6000 "
                 "and RX 7000 cards it can be slower than Off. FSR 1 "
                 "only sharpens, and uses Render resolution. 3.1 and 4.1 need Vulkan or Direct3D 12 on Windows; 4.1 a "
                 "Radeon RX 6000 or newer (AMD's library picks the model for the card: INT8 up to RX 7000, FP8 on RX 9000).";
        s.type = Type::Choice;
        s.choices = {{"Off (original bilinear)", 0}, {"FSR 1", 1}, {"FSR 3.1", 3}, {"FSR 4.1", 4}};
        s.defaultValue = 0;
        s.env = "VCS_UPSCALE";
        s.onChange = [](int v) {
            applyUpscaler(v);
        };
        settings::add(s);

        // AMD's quality modes, their names and ratios (FfxApiUpscaleQualityMode; "Ultra Quality" is not one of them)
        s = {};
        s.key = "display.upscale_quality";
        s.page = "Graphics";
        s.section = "Image quality";
        s.label = "Upscaler quality";
        s.help = "How much smaller than the window FSR 3.1 and FSR 4.1 draw the game (Render resolution shows the size). "
                 "Quality is the closest to the full picture; Performance and Ultra Performance give the most frames, "
                 "with less fine detail. Native AA draws at full size and only smooths it: slower than no upscaler.";
        s.type = Type::Choice;
        s.choices = {{"Native AA (1.0x)", 0}, {"Quality (1.5x)", 1}, {"Balanced (1.7x)", 2}, {"Performance (2.0x)", 3},
                     {"Ultra Performance (3.0x)", 4}};
        s.defaultValue = 1;
        s.env = "VCS_UPSCALE_QUALITY";
        s.locked = [] { return gsHwTemporalUpscaler() == 0; };
        s.lockedValue = 1;
        s.lockedText = [] { return std::string("-"); };
        s.lockedNote = "Greyed: only for FSR 3.1 and FSR 4.1.";
        s.onChange = [](int v) {
            static constexpr float kRatio[] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f};
            gsHwSetTemporalRatio(kRatio[std::clamp(v, 0, 4)]);
        };
        settings::add(s);

        s = {};
        s.key = "display.upscale_sharpness";
        s.page = "Graphics";
        s.section = "Image quality";
        s.label = "Upscaler sharpness";
        s.help = "Sharpening after the upscaling (0% = none, 80% default). Only active with an Upscaler.";
        s.type = Type::Integer;
        s.min = 0;
        s.max = 100;
        s.defaultValue = 80;
        s.format = "%d%%";
        s.env = "VCS_UPSCALE_SHARP";
        s.locked = [] { return settings::value("display.upscaler") == 0; };
        s.lockedValue = 80;
        s.lockedNote = "Greyed while Upscaler is Off.";
        s.onChange = [](int v) {
            render::upscale::setSharpness(v / 100.0f);
            gsHwSetTemporalSharpness(v / 100.0f);
        };
        settings::add(s);

        s = {};
        s.key = "display.render_pct";
        s.page = "Graphics";
        s.section = "Image quality";
        s.label = "Render resolution";
        s.help = "Renders below the window size when Internal resolution is \"Match window\". Lower is faster and pairs with an Upscaler.";
        s.type = Type::Choice;
        s.choices = {{"100 %", 100}, {"85 %", 85}, {"77 % (ultra quality)", 77}, {"67 % (quality)", 67},
                     {"59 % (balanced)", 59}, {"50 % (performance)", 50}};
        s.defaultValue = 100;
        s.env = "VCS_RENDER_PCT";
        s.locked = [] { return gsHwTemporalUpscaler() != 0 || settings::value("display.scale") != 0; };
        s.lockedValue = 100;
        s.lockedText = [] {
            uint32_t w = 0, h = 0;
            if (gsHwTemporalUpscaler())
                gsHwFrameSize(w, h);
            return w && h ? std::to_string(w) + " x " + std::to_string(h) : std::string();
        };
        s.lockedNote = "Greyed because something else decides it: Upscaler quality with FSR 3.1 and FSR 4.1, or an Internal "
                       "resolution that is not \"Match window\" (a multiple of 640x448).";
        s.onChange = [syncRenderPercent](int) { syncRenderPercent(); };
        settings::add(s);

        auto applyVolume = [](int) {
            auto gain = [](int percent) { return (percent / 100.0f) * (percent / 100.0f); }; // even steps to the ear
            ps2AudioSetVolume(gain(settings::value("audio.volume")), gain(settings::value("audio.movie_volume")));
        };
        s = {};
        s.key = "audio.volume";
        s.page = "Audio";
        s.section = "Volume";
        s.label = "Master volume";
        s.help = "Everything the game plays, movies included.";
        s.type = Type::Integer;
        s.min = 0;
        s.max = 100;
        s.format = "%d%%";
        s.defaultValue = 100;
        s.onChange = applyVolume;
        settings::add(s);

        vcs::volume::registerSettings(); // music / sound effects: the game's own levels (game/vcs_volume.h)

        s = {};
        s.key = "audio.movie_volume";
        s.page = "Audio";
        s.section = "Volume";
        s.label = "Movie volume";
        s.help = "The intro movie and the other full-motion videos, relative to the master volume.";
        s.type = Type::Integer;
        s.min = 0;
        s.max = 100;
        s.format = "%d%%";
        s.defaultValue = 100;
        s.onChange = applyVolume;
        settings::add(s);

        s = {};
        s.key = "audio.output";
        s.page = "Audio";
        s.section = "Output";
        s.label = "Speakers";
        s.help = "Mono mixes left and right together (one speaker or ear); Swapped exchanges them (headphones worn the other "
                 "way round).";
        s.type = Type::Choice;
        s.choices = {{"Stereo", 0}, {"Mono", 1}, {"Stereo, swapped", 2}};
        s.defaultValue = 0;
        s.onChange = [](int v) { ps2AudioSetOutputMode(v); };
        settings::add(s);

        s = {};
        s.key = "display.timing";
        s.page = "Display";
        s.section = "Frame rate";
        s.label = "Game timing";
        s.help = "Frame-rate independent (the default): paced by the PC's clock to the frame rate cap, game time follows "
                 "real time. Original: the game paces itself on the PS2's 60 Hz VBlank (30 fps, or 60 with a cap of 60 or "
                 "more) and slows down when the PC can't keep up. Behaviour at high frame rates is still being fixed.";
        s.type = Type::Choice;
        s.choices = {{"Original (PS2)", 0}, {"Frame-rate independent", 1}};
        s.defaultValue = 1;
        s.apply = Apply::Restart;
        s.env = "VCS_TIMING";
        s.onChange = [](int v) { vcs::setTiming(v == 1 ? vcs::Timing::Independent : vcs::Timing::Original); };
        settings::add(s);

        s = {};
        s.key = "display.fps";
        s.page = "Display";
        s.section = "Frame rate";
        s.label = "Frame rate cap";
        s.help = "60 is the default, 30 the original. With original timing anything above 30 runs at 60 (the VBlank "
                 "allows no more); "
                 "with frame-rate independent timing the game runs up to the cap - at most 240 (above that the game's "
                 "shortest time step makes it run slightly fast).";
        s.type = Type::Choice;
        s.choices = {{"30 (original)", 30},
                     {"60", 60},
                     {"100", 100},
                     {"120", 120},
                     {"144", 144},
                     {"165", 165},
                     {"240", 240},
                     {"Display refresh (up to 240)", vcs::kCapRefresh},
                     {"Unlimited (up to 240)", vcs::kCapUnlimited}};
        s.defaultValue = 60;
        s.env = "VCS_FPS";
        s.onChange = [](int v) { vcs::setFrameCap(v); };
        settings::add(s);

        s = {};
        s.key = "display.vsync";
        s.page = "Display";
        s.section = "Frame rate";
        s.label = "Vertical sync";
        s.help = "Off: each frame is shown as soon as it is ready, never torn. On: frames wait for the monitor's refresh "
                 "(smoothest with a cap of Display refresh, at a little more input delay). Off, allow tearing: the lowest "
                 "delay, and for G-Sync / FreeSync monitors (with a cap a few fps below the refresh rate).";
        s.type = Type::Choice;
        s.choices = {{"Off", 0}, {"On", 1}, {"Off, allow tearing (VRR)", 2}};
        s.defaultValue = 0;
        s.env = "VCS_VSYNC";
        s.onChange = [](int v) { present::setPresentMode(v); };
        settings::add(s);

        s = {};
        s.key = "display.follow";
        s.page = "Display";
        s.section = "Frame rate";
        s.label = "Follow the display";
        s.help = "Times frames by when the monitor really shows them, so that with a cap of Display refresh none is shown "
                 "twice or skipped as the two clocks drift apart; adds about 2 ms of input delay. Needs Vulkan and a driver "
                 "and desktop that tell when frames are shown (Mesa's drivers on Linux); no effect elsewhere, nor with "
                 "G-Sync / FreeSync active.";
        s.type = Type::Toggle;
        s.defaultValue = 1;
        s.env = "VCS_FOLLOW_DISPLAY";
        s.onChange = [](int v) { platform::setFollowDisplay(v != 0); };
        settings::add(s);

        s = {};
        s.key = "display.anti_lag";
        s.page = "Display";
        s.section = "Frame rate";
        s.label = "AMD Anti-Lag 2";
        s.help = "Reads the controls as late as the graphics card allows, for less input delay when the card is the limit "
                 "(a high resolution, no frame rate cap); the frame rate can drop a little. Needs an AMD Radeon card, "
                 "Vulkan and a driver that offers it; no effect elsewhere.";
        s.type = Type::Toggle;
        s.defaultValue = 0;
        s.env = "VCS_ANTI_LAG";
        s.onChange = [](int v) { present::setAntiLag(v != 0); };
        settings::add(s);

        s = {};
        s.key = "display.fps_counter";
        s.page = "Display";
        s.section = "Frame rate";
        s.label = "Show frame rate";
        s.help = "The game's frames per second in a corner of the screen (F3 shows the full performance overlay).";
        s.type = Type::Choice;
        s.choices = {{"Off", 0}, {"Top left", 1}, {"Top right", 2}, {"Bottom left", 3}, {"Bottom right", 4}};
        s.defaultValue = 0;
        settings::add(s);

        s = {};
        s.key = "display.skip_intro";
        s.page = "Game";
        s.section = "Start-up";
        s.label = "Skip intro movies";
        s.help = "The Rockstar logos and the intro movie at start-up. Off plays them as on the PS2 (Start or Cross skips the "
                 "intro, not the logos); on goes straight to the game.";
        s.type = Type::Toggle;
        s.defaultValue = 0;
        s.env = "VCS_SKIP_MOVIES";
        s.onChange = [](int v) { vcs::setSkipIntroMovies(v != 0); };
        settings::add(s);

        s = {};
        s.key = "game.background";
        s.page = "Game";
        s.section = "Window";
        s.label = "In the background";
        s.help = "When another window is in front (Alt+Tab): the game keeps running and playing sound as on a console, runs "
                 "silently, or pauses until you come back.";
        s.type = Type::Choice;
        s.choices = {{"Keep running", 0}, {"Mute", 1}, {"Pause", 2}};
        s.defaultValue = 0;
        settings::add(s);

        s = {};
        s.key = "display.msaa";
        s.page = "Graphics";
        s.section = "Image quality";
        s.label = "Anti-aliasing (MSAA)";
        s.help = "Smooths the edges of the 3D picture. Off is the original. Costs GPU time.";
        s.type = Type::Choice;
        s.choices = {{"Off (original)", 1}, {"2x", 2}, {"4x", 4}, {"8x", 8}};
        s.defaultValue = 1;
        s.locked = [] { return gsHwTemporalUpscaler() != 0; };
        s.lockedValue = 1;
        s.lockedNote = "Greyed because FSR 3.1 and FSR 4.1 smooth the edges themselves.";
        s.apply = Apply::Restart;
        s.env = "PS2X_HW_MSAA";
        s.onChange = [](int v) { setEnv("PS2X_HW_MSAA", std::to_string(v)); };
        settings::add(s);

        s = {};
        s.key = "display.aniso";
        s.page = "Graphics";
        s.section = "Image quality";
        s.label = "Texture filtering";
        s.help = "Anisotropic filtering keeps textures sharp at a slant (roads, walls into the distance). Off is the "
                 "original bilinear filtering.";
        s.type = Type::Choice;
        s.choices = {{"Bilinear (original)", 0}, {"Anisotropic 2x", 2}, {"Anisotropic 4x", 4}, {"Anisotropic 8x", 8},
                     {"Anisotropic 16x", 16}};
        s.defaultValue = 0;
        s.apply = Apply::Restart;
        s.env = "PS2X_HW_ANISO";
        s.onChange = [](int v) { setEnv("PS2X_HW_ANISO", std::to_string(v)); };
        settings::add(s);

        // Post-processing (native equivalent of shader/enhancement mods such as ProperShaders):
        // opt-in, authentic default (off). Applied by the presenter as a full-screen pass.
        s = {};
        s.key = "graphics.post_process";
        s.page = "Graphics";
        s.section = "Image quality";
        s.label = "Post-processing";
        s.help = "Exposure / colour tweaks applied to the final picture (native enhancement, not the PS2 look). Off is authentic.";
        s.type = Type::Toggle;
        s.defaultValue = 0;
        s.env = "VCS_POST_PROCESS";
        // the exposure stays as set (100, the original's, by default): switching this on used to push it to 120, and
        // since the launcher's presets switch it on, players ended up with a brighter picture than the PS2's (the
        // player's request, 2026-11-17)
        s.onChange = [](int v) { present::setPostProcessEnabled(v != 0); };
        settings::add(s);

        s = {};
        s.key = "graphics.exposure";
        s.page = "Graphics";
        s.section = "Image quality";
        s.label = "Exposure";
        s.help = "Brightness of the final picture, percent (100 = original). Needs Post-processing on.";
        s.type = Type::Integer;
        s.min = 0;
        s.max = 200;
        s.defaultValue = 100;
        s.format = "%d%%";
        s.env = "VCS_EXPOSURE";
        s.onChange = [](int v) { present::setExposurePercent(v); };
        settings::add(s);

        vcs::droplets::registerSettings();        // Graphics > Effects: pre-HUD rain droplets (game/vcs_droplets.h)

        s = {};
        s.key = "graphics.stochastic";
        s.page = "Graphics";
        s.section = "Effects";
        s.label = "Stochastic texturing";
        s.help = "Removes visible tiling seams on repeating ground surfaces such as grass, sand, dirt, concrete and asphalt "
                 "(as SkyGfx Extended). Off matches the PS2.";
        s.type = Type::Choice;
        s.choices = {{"Off", 0}, {"On", 1}};
        s.defaultValue = 0;
        s.env = "VCS_STOCHASTIC";
        s.onChange = [](int v) { gsHwSetStochastic(v != 0); };
        settings::add(s);
        vcs::fog::registerSettings();             // the game's own distance fog: distance / start (game/vcs_fog.h)
        vcs::distance::registerSettings();        // the objects' draw distance (game/vcs_distance.h)
        vcs::sim_lod::registerSettings();         // ambient simulation LOD above 50 fps (game/vcs_sim_lod.h)
        vcs::distant::registerSettings();         // decorative distant traffic (game/vcs_distant.h)
        vcs::memory::registerSettings();          // the streaming heap's size (game/vcs_memory.h)
        vcs::world_hd::registerSettings();        // HD world distance (experimental, game/vcs_world_hd.h)

        // The reflection on car paint (docs/game-internals.md 6g): the PS2 samples the frame once per spot, so a panel
        // flickers as the camera moves - the same at every resolution, but plainer to see when the rest of the picture is
        // sharp. Always Auto: the original at 1x, Smooth above it - no setting (the user's choice, DECISIONS.md
        // 2026-11-06). VCS_REFLECTIONS=0|1|2 (Original / Smooth / Auto) picks for one run, for comparisons.
        {
            int mode = 2;
            if (const char *e = std::getenv("VCS_REFLECTIONS"); e && *e >= '0' && *e <= '2' && !e[1])
                mode = *e - '0';
            vcs::setReflectionFilter(mode);
        }

        vcs::input::registerSettings(); // the Keyboard & mouse and Gamepad pages (game/vcs_input.h)
        vcs::toolkeys::registerSettings(); // Tool keys mode / chord / F3 / F4 bindings (game/vcs_toolkeys.h)
        vcs::record::registerSettings(); // Game > Recording & F12 record key (game/vcs_record.h)
        vcs::dualsense::registerSettings(); // the Gamepad page's DualSense section (game/vcs_dualsense.h)
        vcs::mods::registerSettings(exeDirectory()); // the Mods page: modloader/ and texture packs (mods/modloader.h)
        vcs::prompts::registerSettings(); // the Enhancements page: button prompts by device (game/vcs_prompts.h)
        vcs::world::registerSettings();   // Enhancements > World: density, draw distance (game/vcs_world_detail.h)
        vcs::gps::registerSettings();     // Enhancements > Radar: GPS route (game/vcs_gps.h)
        vcs::driveby::registerSettings(); // Enhancements > Combat: drive-by fire rate (game/vcs_driveby.h)
        vcs::gore::registerSettings();    // Enhancements > Combat: dismemberment (game/vcs_gore.h)
        vcs::crouch::registerSettings();     // Enhancements > Combat: crouch (game/vcs_crouch.h)
        vcs::executions::registerSettings(); // Enhancements > Combat: executions (game/vcs_executions.h)
        vcs::aim::registerSettings();     // Enhancements > Combat: the free-aim reticle (game/vcs_aim.h)

        s = {};
        s.key = "graphics.perf_overlay";
        s.page = "Advanced";
        s.section = "Diagnostics";
        s.label = "Performance overlay";
        s.help = "Frame times and counters in the corner (F3 toggles it too; F4 records a CSV).";
        s.type = Type::Toggle;
        s.env = "VCS_PERF_OVERLAY";
        s.onChange = [](int v) { ps2perf::setOverlay(v != 0); };
        s.read = [] { return ps2perf::overlayOn() ? 1 : 0; };
        settings::add(s);

        s = {};
        s.key = "advanced.reset_all";
        s.page = "Advanced";
        s.section = "Reset";
        s.label = "Reset all settings";
        s.help = "Every setting on every page back to its default (the PS2's picture at 60 fps with frame-rate independent "
                 "timing, the default controls). "
                 "The disc path and the window's place are kept.";
        s.type = Type::Action;
        s.button = "Reset everything";
        s.confirm = true;
        s.onChange = [](int) {
            for (const settings::Spec &each : settings::all())
                if (each.type != Type::Action)
                    settings::set(each.key, each.defaultValue);
            std::fprintf(stderr, "[settings] all reset to defaults\n");
        };
        settings::add(s);

        vcs::streaming_trace::registerSettings(); // Debug tab last, after Advanced (game/vcs_streaming_trace.h)
    }

    // The window opens where it was last closed (monitor, position, size, maximized): window.* in vcs.ini, written
    // by the platform layer's callback whenever the window settles somewhere new. Deleting those lines resets it.
    void restoreWindowPlacement()
    {
        platform::WindowPlacement p;
        p.display = settings::state("window.display");
        p.displayX = std::atoi(settings::state("window.display_x").c_str());
        p.displayY = std::atoi(settings::state("window.display_y").c_str());
        p.x = std::atoi(settings::state("window.x").c_str());
        p.y = std::atoi(settings::state("window.y").c_str());
        p.width = std::atoi(settings::state("window.width").c_str());
        p.height = std::atoi(settings::state("window.height").c_str());
        p.maximized = settings::state("window.maximized") == "1";
        if (!p.display.empty() && p.width > 0 && p.height > 0)
            platform::setStartPlacement(p);
        platform::onPlacementChanged([](const platform::WindowPlacement &now) {
            settings::setState({
                {"window.display", now.display},
                {"window.display_x", std::to_string(now.displayX)},
                {"window.display_y", std::to_string(now.displayY)},
                {"window.x", std::to_string(now.x)},
                {"window.y", std::to_string(now.y)},
                {"window.width", std::to_string(now.width)},
                {"window.height", std::to_string(now.height)},
                {"window.maximized", now.maximized ? "1" : "0"},
            });
        });
    }

    fs::path firstIsoIn(const fs::path &dir)
    {
        std::error_code ec;
        for (const auto &entry : fs::directory_iterator(dir, ec))
        {
            std::string ext = entry.path().extension().string();
            for (char &c : ext)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (entry.is_regular_file() && ext == ".iso")
                return entry.path();
        }
        return {};
    }

    fs::path locateIso(int argc, char *argv[])
    {
        if (argc >= 2 && argv[1] && argv[1][0])
            return fs::u8path(argv[1]);
        if (fs::path p = isoFromIni(exeDirectory() / "vcs.ini"); !p.empty())
            return p;
        if (fs::path p = firstIsoIn(exeDirectory()); !p.empty())
            return p;
        return firstIsoIn(fs::current_path());
    }

    // Writes the guest ELF from the disc into the cache folder (runtime loads it from a file). 0, or vcs.exe's exit
    // code for the failure (vcs_disc_id.h) with `error` set.
    int stageElf(const vcs::IsoImage &iso, const fs::path &out, std::string &error)
    {
        vcs::IsoEntry entry;
        if (!iso.find(kElfName, entry))
        {
            error = std::string(kElfName) + " not found: this is not GTA: Vice City Stories (USA)";
            return vcs::disc::kExitWrongDisc;
        }
        std::vector<uint8_t> elf(entry.size);
        iso.readBytes(uint64_t(entry.lba) * vcs::IsoImage::kSectorSize, elf.size(), elf.data());
        const std::string sha1 = vcs::sha1Hex(elf.data(), elf.size());
        if (sha1 != kElfSha1)
        {
            error = "unsupported game build (executable sha1 " + sha1 + ")";
            return vcs::disc::kExitWrongDisc;
        }
        std::error_code ec;
        if (fs::exists(out, ec) && fs::file_size(out, ec) == elf.size())
            return 0;
        fs::create_directories(out.parent_path(), ec);
        std::ofstream file(out, std::ios::binary);
        file.write(reinterpret_cast<const char *>(elf.data()), static_cast<std::streamsize>(elf.size()));
        if (!file.good())
        {
            error = "cannot write " + out.string();
            return vcs::disc::kExitError;
        }
        return 0;
    }
}

int main(int argc, char *argv[])
{
    if (const int code = vcs::rwconv::commandLine(argc, argv); code >= 0) // --rwconv-dff / --rwconv-txd: no game
        return code;
    vcs::installCrashHandlers();
    try
    {
        // Load player env.txt overrides before the first getenv() (real environment variables always win).
        {
            const fs::path envPath = exeDirectory() / "env.txt";
            const auto rep = platform::applyEnvFile(envPath);
            for (const std::string &l : rep.logLines(envPath))
                std::fprintf(stderr, "%s\n", l.c_str());
        }
        platform::limitMallocRetention(); // before the big allocations start
        vcs::diag::applySafeMode(exeDirectory());
        platform::useLargeCodePages(); // (before the threads)
        // the hardware (D3D11) renderer unless PS2X_GS says otherwise: the runtime's own default is the software GS
        // (~5 fps), which only tools/run.py and the test tools used to override - vcs.exe started on its own got it
        if (const char *gs = std::getenv("PS2X_GS"); !gs || !*gs)
            setEnv("PS2X_GS", "hw");
        registerSettings();
        settings::load(exeDirectory() / "vcs.ini");
        // a test run never changes the player's settings: hidden, or shown (VCS_KEEP_SETTINGS=1 from
        // toolchain.test_window when VCS_TEST_VISIBLE=1)
        if (const char *keep = std::getenv("VCS_KEEP_SETTINGS"); ps2control::hiddenMode() || (keep && keep[0] == '1'))
            settings::keepFile();
        settings::applyAll();
        restoreWindowPlacement();
        const fs::path isoPath = locateIso(argc, argv);
        if (isoPath.empty())
        {
            std::cerr << "No disc image found. Pass your Vice City Stories (USA) .iso as the first argument,\n"
                         "put iso=<path> in vcs.ini next to vcs.exe, or place the .iso next to vcs.exe."
                      << std::endl;
            return vcs::disc::kExitNoDisc;
        }

        vcs::IsoImage iso;
        if (!iso.open(isoPath))
        {
            std::cerr << "Cannot read disc image " << isoPath.string() << ": " << iso.error() << std::endl;
            return vcs::disc::kExitDiscUnreadable;
        }

        const fs::path data = dataDirectory();
        g_dataDir = data;
        vcs::diag::startRunLog(data);
        const fs::path elfPath = data / "cache" / kElfName;
        std::string error;
        if (const int code = stageElf(iso, elfPath, error))
        {
            std::cerr << error << std::endl;
            return code;
        }

        MappedDisc disc(iso);
        ps2_disc::setImage(&disc);

        // the trainer's mission list names each mission from MAIN.SCM (game/vcs_trainer.h)
        if (vcs::IsoEntry scm; iso.find("MAIN.SCM", scm) && !scm.isDirectory)
        {
            std::vector<uint8_t> bytes((scm.size + vcs::IsoImage::kSectorSize - 1) / vcs::IsoImage::kSectorSize *
                                       vcs::IsoImage::kSectorSize);
            if (iso.readSectors(scm.lba, static_cast<uint32_t>(bytes.size() / vcs::IsoImage::kSectorSize), bytes.data()))
            {
                bytes.resize(scm.size);
                vcs::trainer::setMissionScript(bytes);
            }
        }

        // the card in our data folder from the start: the runtime's default (the working directory) left empty mc0 / mc1
        // folders next to vcs.exe, made before loadELF below set the paths
        {
            PS2Runtime::IoPaths early = PS2Runtime::getIoPaths();
            early.mcRoot = data / "mc0";
            PS2Runtime::setIoPaths(early);
        }

        PS2Runtime runtime;
        // the settings menu draws in the runtime's UI hook (registered before initialize(), which runs the init hook)
        runtime.setDebugUiCallbacks([](PS2Runtime &, void *) { ui::initTheme(); },
                                    [](PS2Runtime &, void *) {
                                        altEnter();
                                        screenshotKey();
                                        followWindowAspect();
                                        ui::drawSettingsMenu();
                                        ui::drawTrainerMenu();
                                        ui::drawGlobalMenu();
                                        const bool menuUp = ui::settingsMenuOpen() || ui::trainerMenuBlocksInput() || ui::globalMenuOpen();
                                        ps2control::setGameInputBlocked(ui::settingsMenuBlocksInput() || ui::trainerMenuBlocksInput() ||
                                                                        ui::globalMenuBlocksInput());
                                        vcs::input::onHostFrame(menuUp);
                                        vcs::dualsense::onHostFrame(menuUp);
                                        vcs::volume::onHostFrame();
                                        vcs::mods::onHostFrame(); // mod / texture switches, live (mods/modloader.h)
                                        vcs::prompts::onHostFrame();
                                        vcs::lua::drawScriptHud();
                                        vcs::photo::frame(g_dataDir);
                                        vcs::record::frame();
                                        vcs::bugshot::frame();
                                        vcs::diag::frame();
                                        checkUpscaler();
                                        drawFrameRateCounter();
                                    },
                                    nullptr, nullptr);
        if (!runtime.initialize("GTA: Vice City Stories"))
        {
            std::cerr << "Failed to initialize runtime" << std::endl;
            return vcs::disc::kExitInitFailed;
        }
        if (!runtime.loadELF(elfPath.string()))
        {
            std::cerr << "Failed to load " << elfPath.string() << std::endl;
            return 1;
        }

        // loadELF points every root at the cache folder; keep saves in our data folder
        // and route cdrom0: through the mapped disc (cdImage is used by the IOP fallback).
        PS2Runtime::IoPaths paths = PS2Runtime::getIoPaths();
        paths.cdImage = isoPath;
        paths.mcRoot = data / "mc0";
        PS2Runtime::setIoPaths(paths);
        vcs::saves::setCard(paths.mcRoot);

        vcs::rig::install(runtime); // control-channel automation commands (debug/rig.h)
        vcs::trainer::install(runtime); // the trainer's control-channel command (game/vcs_trainer.h)
        vcs::input::install(runtime);   // the player's bindings feed the pad (game/vcs_input.h)
        vcs::subnames::install(runtime); // the speaker's name in the subtitles (game/vcs_subtitle_names.h)
        vcs::records::install(runtime); // the kinds of the messages Brief lists (game/vcs_records.h)
        vcs::textlanguage::install(runtime); // Display > Language, changed while the game runs (game/vcs_text_language.h)
        vcs::toolkeys::install();       // unified tool-key dispatcher (F8 / F3 / F4 / F12, game/vcs_toolkeys.h)
        vcs::photo::install(runtime);   // camera photo PNG saver (game/vcs_photo.h)
        vcs::record::install(data);     // native MP4 recorder (game/vcs_record.h)
        vcs::bugshot::install(data);    // F9 Bugshot capture (game/vcs_bugshot.h)
        vcs::diag::ready(runtime);      // 8s freeze watchdog + health table + `report` command (game/vcs_diag.h)
        vcs::lua::install(runtime);     // sandboxed Lua 5.4 mod script runtime (game/vcs_lua.h)
        vcs::moddraw::installControlCommand(); // host hybrid PC model renderer (mods/vcs_moddraw.h)
        vcs::texmod::installControlCommand();  // name-based texture replacements (mods/vcs_texmod.h)
        vcs::textmod::install(runtime);        // .fxt / PC .gxt text mods over CText::Get (mods/vcs_textmod.h)
        vcs::sfxmod::installControlCommand();  // .wav / .ogg / .mp3 SFX mods over native sound (game/vcs_sfxmod.h)
        vcs::imgmove::installControlCommand(); // dynamic post-boot streaming relocation (mods/vcs_imgmove.h)
        ps2control::addCommand("profiles", [](const std::string &args, ps2control::Reply reply) {
            const settings::profiles::Roots roots{exeDirectory(), g_dataDir};
            if (args.empty() || args == "summary")
                return reply("ok " + settings::profiles::summary(roots));
            if (args == "list")
            {
                const auto list = settings::profiles::list(roots);
                std::string out = "ok count=" + std::to_string(list.size());
                for (const auto &p : list)
                    out += " " + p.name;
                return reply(out);
            }
            std::string err;
            if (args.rfind("save ", 0) == 0)
            {
                const bool ok = settings::profiles::save(roots, args.substr(5), "0.2.3", err);
                return reply(ok ? "ok" : "error " + err);
            }
            if (args.rfind("load ", 0) == 0)
            {
                const bool ok = settings::profiles::load(roots, args.substr(5), err);
                return reply(ok ? "ok" : "error " + err);
            }
            reply("error usage: profiles [summary|list|save <name>|load <name>]");
        });
        ps2control::addCommand("keymap", [](const std::string &, ps2control::Reply reply) {
            const auto snap = vcs::keymap::MapSnapshot::fromSettings();
            char buf[128];
            std::snprintf(buf, sizeof(buf), "ok keys=%zu conflicts=%zu", snap.byKeyCode.size(), snap.conflicts.size());
            reply(buf);
        });
        vcs::dualsense::install(runtime); // the DualSense light bar / adaptive triggers (game/vcs_dualsense.h)
        vcs::volume::install(runtime);  // the game's music / effects levels follow the settings (game/vcs_volume.h)
        vcs::fog::install(runtime);     // the fog settings scale the game's fog range (game/vcs_fog.h)
        vcs::memory::install(runtime);  // the streaming heap in the upper 32 MB when asked (game/vcs_memory.h)
        vcs::world_areas::install(runtime); // the world's area streaming (game/vcs_world.h; VCS_TRACE_AREAS=1)
        vcs::world_hd::install(runtime); // HD world further (experimental, game/vcs_world_hd.h)
        vcs::world_hd_coronas::install(runtime); // the lamps' coronas as far (game/vcs_world_hd_coronas.h)
        vcs::droplets::install(runtime); // Xbox Rain Droplets control commands (game/vcs_droplets.h)
        // stochastic [on|off|stats] -> toggle live or read Shader Stochastic draw/surface counts for automated verification
        ps2control::addCommand("stochastic", [](const std::string &args, ps2control::Reply reply) {
            if (args == "on")
                settings::set("graphics.stochastic", 1);
            else if (args == "off")
                settings::set("graphics.stochastic", 0);
            char buf[160];
            std::snprintf(buf, sizeof(buf), "ok enabled=%d draws=%llu textures=%llu",
                          settings::value("graphics.stochastic") ? 1 : 0,
                          static_cast<unsigned long long>(gsHwStochasticDraws()),
                          static_cast<unsigned long long>(gsHwStochasticTextures()));
            reply(buf);
        });
        ps2control::addCommand("upscale", [](const std::string &args, ps2control::Reply reply) {
            auto syncSetting = [](const char *key, int val) {
                if (!settings::overridden(key))
                    settings::set(key, val);
            };
            if (args.empty() || args == "status")
            {
            }
            else if (args == "off" || args == "0")
            {
                syncSetting("display.upscaler", 0);
                applyUpscaler(0);
            }
            else if (args == "fsr1" || args == "1")
            {
                syncSetting("display.upscaler", 1);
                applyUpscaler(1);
            }
            else if (args == "fsr3" || args == "fsr4")
            {
                const int v = args[3] - '0';
                syncSetting("display.upscaler", v);
                applyUpscaler(v);
            }
            else if (args.rfind("sharp ", 0) == 0)
            {
                const int sharp = std::clamp(std::atoi(args.c_str() + 6), 0, 100);
                syncSetting("display.upscale_sharpness", sharp);
                render::upscale::setSharpness(sharp / 100.0f);
                gsHwSetTemporalSharpness(sharp / 100.0f);
            }
            else if (args.rfind("quality ", 0) == 0) // 0 Native AA .. 4 Ultra Performance
            {
                const int q = std::clamp(std::atoi(args.c_str() + 8), 0, 4);
                if (settings::overridden("display.upscale_quality"))
                    return reply("error VCS_UPSCALE_QUALITY decides it");
                settings::set("display.upscale_quality", q);
            }
            else if (args.rfind("pct ", 0) == 0)
            {
                if (settings::value("display.scale") != 0)
                    return reply("error display.render_pct requires display.scale=0");
                const int pct = std::atoi(args.c_str() + 4);
                syncSetting("display.render_pct", pct);
                gsHwSetRenderPercent(pct);
            }
            else
            {
                return reply("error usage: upscale [status|off|fsr1|fsr3|fsr4|quality <0..4>|sharp <0..100>|pct <100|85|77|67|59|50>]");
            }
            std::string extra = gsHwTemporalUpscaler() ? " quality=" + std::to_string(settings::value("display.upscale_quality"))
                                                       : " render_pct=" + std::to_string(gsHwRenderPercent());
            if (gsHwTemporalUpscaler())
                extra += " | " + gsHwTemporalReport();
            reply(render::upscale::report(extra));
        });
        vcs::streaming_trace::install(runtime); // streaming pipeline trace (experimental, game/vcs_streaming_trace.h)
        vcs::gameinfo::install(runtime); // the F3 overlay's game-state panel, the `gameinfo` command (debug/game_info.h)
        // setting <key> [value] -> ok <value>: a setting read or changed (a hidden run never writes vcs.ini)
        ps2control::addCommand("setting", [](const std::string &args, ps2control::Reply reply) {
            const size_t space = args.find(' ');
            const std::string key = args.substr(0, space);
            const auto spec = std::find_if(settings::all().begin(), settings::all().end(), [&](const settings::Spec &s) { return s.key == key; });
            if (spec == settings::all().end())
                return reply("error unknown setting " + key);
            if (spec->type == settings::Type::Action) // a button: pressed (presets, reset)
            {
                spec->onChange(0);
                return reply("ok pressed");
            }
            if (space != std::string::npos && !settings::set(key, std::atoi(args.c_str() + space + 1)))
                return reply("error refused");
            reply("ok " + std::to_string(settings::value(key)));
        });
        ui::installGlobalMenu(exeDirectory()); // gmenu [page[:tab]]|close|state (ui/global_menu.h)
        // menu <page>|close|scroll <0..1> -> ok: the settings menu opened on a page (screenshots of it in hidden runs)
        ps2control::addCommand("menu", [](const std::string &args, ps2control::Reply reply) {
            if (args == "close")
                ui::closeSettingsMenu();
            else if (args.rfind("scroll ", 0) == 0)
                ui::scrollSettingsMenu(static_cast<float>(std::atof(args.c_str() + 7)));
            else
                ui::openSettingsMenu(args);
            reply("ok");
        });
        // hiz [freeze|unfreeze|toggle] -> ok freeze=<0|1>: inspect GPU-driven Hi-Z culling while moving camera
        ps2control::addCommand("hiz", [](const std::string &args, ps2control::Reply reply) {
            if (args == "freeze")
                gsHwSetHiZFreeze(true);
            else if (args == "unfreeze")
                gsHwSetHiZFreeze(false);
            else if (args == "toggle")
                gsHwSetHiZFreeze(!gsHwHiZFreeze());
            reply(std::string("ok freeze=") + (gsHwHiZFreeze() ? "1" : "0"));
        });
        vcs::configureWatch(runtime.memory().getRDRAM());
        const bool selfTestOk = vcs::runSelfTest(runtime);
        if (const char *st = std::getenv("VCS_SELFTEST"); st && std::strcmp(st, "exit") == 0)
        {
            std::cout.flush();
            std::cerr.flush();
            std::_Exit(selfTestOk ? 0 : 1);
        }
        vcs::startWatchdog(runtime);
        vcs::startProfiler(runtime);
        runtime.run();
        vcs::lua::shutdown();    // unload Lua mod VMs cleanly before exit (game/vcs_lua.h)
        vcs::record::shutdown(); // finish muxing any active MP4 before exit (game/vcs_record.h)
        vcs::diag::shutdown();   // drain run log, stop freeze watchdog, remove .running sentinel (game/vcs_diag.h)
        vcs::dualsense::reset(); // dark light bar, triggers released (game/vcs_dualsense.h)
        platform::startQuitWatchdog(3000u); // force clean exit in 3 s if OS/audio/driver teardown stalls after shutdowns
#if defined(PS2X_PGO_GEN)
        __llvm_profile_write_file(); // instrumented build: _Exit skips the atexit handler that writes the profile
#endif
        std::cout.flush();
        std::cerr.flush();
        std::_Exit(0);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
    }
    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}
