// VCSLauncher: from "downloaded the release" to playing, without a terminal (docs/LAUNCHER.md).
//
//   VCSLauncher.exe                     the window
//   VCSLauncher.exe --check             tools/doctor.py's report in the terminal
//   VCSLauncher.exe --build [--iso X]   tools/build.py --recompile-if-needed, output in the terminal
//   VCSLauncher.exe --play [--iso X]    start the game and wait for it; its exit code
//   VCSLauncher.exe --self-test [--iso X]   the launcher's own checks (CI): repository, Python, doctor, disc check
//   VCSLauncher.exe --hardware          what the PC has and the graphics preset a first install gets (hardware.h)
//   ... --out FILE                      the output to a file instead (scripts, CI)
//   VCSLauncher.exe --screenshot F.png  the window rendered offscreen and saved (tests, docs; never a window):
//       [--screen S] [--demo D]         what is shown (screens/screens.h: setup:disc, home, task, sheet:saves,
//                                       dialog:quit, gallery...; demo: running, count (1% every 0.8 s), link, firstlink, error, done,
//                                       playing, update, updated (Restart after an update), stale (the build out of date))
//       [--then S --at T]               switch to S after T seconds (transitions)
//       [--frames N]                    N consecutive frames from the start (or from --then): F-000.png...
//       [--size WxH] [--scale K]        logical size (1100x700) and pixels per unit (1)
//       [--theme light|dark]            the palette (dark when not given, whatever launcher.ini or Windows say)
//       [--clock S]                     Home's moving scene S seconds in (its jets, clouds, windows...), plus the run's time
//       [--step N]                      the old page numbers: 0-3 the setup steps, 4 Saves, 5 Settings, 6 Help
//       [--action build|executions --every S] [--iso X] [--wait S] [--pick-build-dir PATH]
//   VCSLauncher.exe --stats             the window with a frame-time overlay (also Ctrl+Shift+F11)
//   VCSLauncher.exe --after-update PID  (the Restart button after an update) wait for the old launcher to end, then
//                                       the window
//   VCSLauncher.exe --hidden --quit-after S [--out F]   the real window and frame loop, never shown, for S seconds;
//                                       then the frames drawn and the CPU time used (the idle cost; tests)
//
// The command-line forms print into the terminal that started them (a GUI exe: in PowerShell use
// `Start-Process -Wait -NoNewWindow`, in cmd `start /wait`).
//
// The frame loop (uppies'): sleep in the OS until input, a wake from a tool's output, a timer or an animation wants
// a frame; then wait until the display can take one, read input, build the UI, one draw, present. An idle window
// uses no CPU or GPU.
#include "core/i18n.h"
#include "core/png.h"
#include "model/disc_check.h"
#include "model/hardware.h"
#include "model/saves_formats.h"
#include "model/saves_native.h"
#include "model/tasklog.h"
#include "model/scskiller.h"
#include "model/sound.h"
#include "model/system.h"
#include "model/tasks.h"
#include "platform/platform.h"
#include "render/draw.h"
#include "render/font.h"
#include "render/renderer.h"
#include "screens/screens.h"
#include "ui/theme.h"
#include "ui/ui.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace launcher;

namespace
{
    std::string argValue(const std::vector<std::string> &args, const char *name)
    {
        for (size_t i = 0; i + 1 < args.size(); ++i)
            if (args[i] == name)
                return args[i + 1];
        return {};
    }

    bool hasArg(const std::vector<std::string> &args, const char *name)
    {
        for (const auto &a : args)
            if (a == name)
                return true;
        return false;
    }

    int runInConsole(const std::vector<std::string> &argv, const fs::path &cwd)
    {
        Process p;
        Process::Options options;
        options.cwd = cwd;
        options.inheritConsole = true;
        options.env = {{"PYTHONUTF8", "1"}};
        std::string error;
        if (!p.start(argv, options, error))
        {
            std::fprintf(stderr, "error: %s\n", error.c_str());
            return 1;
        }
        return p.wait();
    }

    int commandLine(const std::vector<std::string> &args)
    {
        if (const std::string out = argValue(args, "--out"); !out.empty())
            redirectOutput(pathFrom(out));
        else
            attachParentConsole();
        App app;
        std::string error;
        // init() runs the doctor in the background and scans for a disc; the command-line forms do their own
        if (!app.init(error))
        {
            std::fprintf(stderr, "error: %s\n", error.c_str());
            return 1;
        }
        // a Linux AppImage puts its files in place first (tools/update.py install): the forms below run them
        if (app.installing())
        {
            std::printf("putting the game's files in place: %s\n", pathText(app.root).c_str());
            while (app.installing())
            {
                app.update(platform::now());
                platform::sleepFor(0.02);
            }
            if (app.task) // still there: it failed (a finished install goes, the folder opens)
            {
                for (const auto &line : app.task->log)
                    std::printf("%s\n", line.c_str());
                std::fprintf(stderr, "error: %s\n", app.task->errorMessage.c_str());
                return 1;
            }
        }
        const std::string iso = argValue(args, "--iso");
        if (!iso.empty())
            app.chooseDisc(pathFrom(iso));
        auto tool = [&](const char *name) {
            std::vector<std::string> argv = app.python;
            argv.insert(argv.end(), {"-I", pathText(app.root / "tools" / name)});
            return argv;
        };
        if (hasArg(args, "--check"))
            return runInConsole(tool("doctor.py"), app.root);
        if (hasArg(args, "--hardware"))
        {
            const HardwareInfo hw = probeHardware();
            std::string why;
            static const char *const kNames[] = {"Custom", "Original (PS2)", "Low", "Medium", "High", "Vice Ultra"};
            const GraphicsPreset preset = recommendPreset(hw, why);
            std::printf("gpu=%s vram_mb=%llu integrated=%d threads=%d avx2=%d ram_mb=%llu\npreset=%s (%s)\n",
                        hw.gpuName.c_str(), static_cast<unsigned long long>(hw.vramMb), hw.integrated ? 1 : 0, hw.threads,
                        hw.avx2 ? 1 : 0, static_cast<unsigned long long>(hw.ramMb), kNames[static_cast<int>(preset)],
                        why.c_str());
            return 0;
        }
        if (hasArg(args, "--build"))
        {
            auto argv = tool("build.py");
            argv.push_back("--recompile-if-needed");
            if (app.disc.ok)
                argv.push_back(pathText(app.iso));
            return runInConsole(argv, app.root);
        }
        if (hasArg(args, "--play"))
        {
            if (!app.disc.ok)
            {
                std::fprintf(stderr, "error: no disc: %s\n", app.disc.message.c_str());
                return 2;
            }
            if (!app.play(error))
            {
                std::fprintf(stderr, "error: %s\n", error.c_str());
                return 1;
            }
            std::printf("playing; the game's output: %s\n", pathText(app.gameLog).c_str());
            return app.game->wait();
        }
        if (hasArg(args, "--self-test"))
        {
            int failed = 0;
            auto check = [&](bool ok, const std::string &what) {
                std::printf("[%s] %s\n", ok ? "ok" : "FAIL", what.c_str());
                failed += ok ? 0 : 1;
            };
            // the first install's preset (hardware.h): the lowest part decides, never Vice Ultra
            {
                struct Case
                {
                    const char *what;
                    HardwareInfo hw;
                    GraphicsPreset want;
                };
                const Case cases[] = {
                    {"12 GB card, 16 threads, 32 GB", {"card", 12288, false, 16, true, 32768}, GraphicsPreset::High},
                    {"24 GB card, 32 threads, 64 GB", {"card", 24576, false, 32, true, 65536}, GraphicsPreset::High},
                    {"8 GB card, 8 threads, 16 GB", {"card", 8192, false, 8, true, 16384}, GraphicsPreset::Medium},
                    {"4 GB card, 12 threads, 16 GB", {"card", 4096, false, 12, true, 16384}, GraphicsPreset::Medium},
                    {"8 GB card, 16 threads, 8 GB", {"card", 8192, false, 16, true, 8000}, GraphicsPreset::Medium},
                    {"2 GB card, 8 threads, 16 GB", {"card", 2048, false, 8, true, 16384}, GraphicsPreset::Low},
                    {"integrated, 8 threads, 16 GB", {"igpu", 128, true, 8, true, 16384}, GraphicsPreset::Low},
                    {"8 GB card, 4 threads, 16 GB", {"card", 8192, false, 4, false, 16384}, GraphicsPreset::Low},
                    {"integrated, 2 threads, 4 GB", {"igpu", 0, true, 2, false, 4096}, GraphicsPreset::OriginalPS2},
                    {"no card read (Linux), 16 threads, 32 GB", {"", 0, false, 16, true, 32768}, GraphicsPreset::Medium},
                };
                for (const Case &c : cases)
                {
                    std::string why;
                    check(recommendPreset(c.hw, why) == c.want, std::string("first-install preset: ") + c.what);
                }
            }
            check(fs::is_regular_file(app.root / "tools" / "build.py"), "repository: " + pathText(app.root));
            check(!app.python.empty(), "python: " + app.pythonText);
            check(app.toolsProblem.empty(), app.toolsProblem.empty() ? "scripts: all in tools" : app.toolsProblem);
            for (int i = 0; i < 6000 && (app.doctorRunning || !app.doctorDone || app.doctorCached); ++i)
            {
                app.update(i * 0.01);
                platform::sleepFor(0.01);
            }
            check(app.doctor.isObject(), "doctor.py --json" + (app.doctorError.empty() ? "" : ": " + app.doctorError));
            check(!app.doctor["next"].str().empty(), "doctor's next step: " + app.doctor["next"].str());
            if (!iso.empty())
                check(app.disc.ok, "disc: " + app.disc.message);
            const DiscResult missing = checkDisc(app.root / "no-such-disc.iso");
            check(!missing.ok && missing.code == "not_found", "disc check refuses a missing file");
            const DiscResult text = checkDisc(app.root / "README.md");
            check(!text.ok && text.code == "not_iso", "disc check refuses a text file: " + text.message);
            // the renderer and the fonts, offscreen (a GPU, or WARP without one)
            std::string renderError;
            const bool rendered = render::rendererInit(nullptr, 64, 64, renderError) && render::fontsInit(renderError);
            check(rendered, rendered ? "renderer: " + render::rendererStats.api + " (" + render::rendererStats.adapter +
                                           "), " + render::fontRasterizer()
                                     : "renderer: " + renderError);
            const bool imgsLoaded = render::imagesInit(app.assetsFolder());
            check(imgsLoaded && render::imageInfo(render::ImageId::Background).valid &&
                      render::imageInfo(render::ImageId::GameLogo).valid &&
                      render::imageInfo(render::ImageId::BrandLogo).valid &&
                      render::imageInfo(render::ImageId::GameIcon).valid &&
                      render::imageInfo(render::ImageId::SteamLogo).valid,
                  "image atlas: loaded fundo.png, logo.png, minha_logo.png, icone.png, steam.png");

            // GameConfig vcs.ini roundtrip, mod classifier, and Steam VDF generator tests
            {
                const fs::path tmpDir = app.build / "self_test_tmp";
                std::error_code ec;
                fs::create_directories(tmpDir, ec);
                const fs::path tmpIni = tmpDir / "test_vcs.ini";
                {
                    std::ofstream out(tmpIni, std::ios::binary);
                    out << "iso=D:\\Games\\VCS.iso\n"
                        << "display.scale=2\n"
                        << "custom.keep_me=42\n";
                }
                GameConfig cfg;
                check(cfg.displayRenderer ==
#ifdef _WIN32
                          1
#else
                          2
#endif
                      && cfg.enhanceButtonPrompts == 1 && cfg.mouseFreeAim == 1 &&
                          cfg.mouseCarSensitivity == 100 && cfg.mouseCarReturn == 15,
                      "GameConfig: D3D12 (Windows) / Vulkan (Linux), Auto prompts, and PC mouse defaults");
                const bool loaded = cfg.loadIni(tmpIni);
                cfg.displayScale = 4;
                cfg.worldHdRadius = 2;
                cfg.displayWindow = 0; // Borderless Fullscreen -> writes display.window=1
                cfg.mouseCarSensitivity = 150;
                cfg.mouseCarReturn = -1;
                const bool violenceOn = cfg.enhanceExecutions == 1 && cfg.enhanceDismemberment == 1;
                cfg.enhanceExecutions = cfg.enhanceDismemberment = 0;
                const bool saved = cfg.saveIni(tmpIni);
                GameConfig cfg2;
                cfg2.loadIni(tmpIni);
                std::ifstream checkIn(tmpIni);
                const std::string iniContent((std::istreambuf_iterator<char>(checkIn)), {});
                check(loaded && saved && cfg2.displayScale == 4 && cfg2.worldHdRadius == 2 &&
                          cfg2.displayWindow == 0 && cfg2.mouseCarSensitivity == 150 && cfg2.mouseCarReturn == -1 &&
                          cfg2.displayRenderer == cfg.displayRenderer &&
                          iniContent.find("display.window=1") != std::string::npos &&
                          iniContent.find("iso=D:\\Games\\VCS.iso") != std::string::npos &&
                          iniContent.find("custom.keep_me=42") != std::string::npos,
                      "GameConfig: vcs.ini load/save roundtrip preserves unknown keys");
                check(violenceOn && cfg2.enhanceExecutions == 0 && cfg2.enhanceDismemberment == 0 &&
                          iniContent.find("enhance.executions=0") != std::string::npos &&
                          iniContent.find("enhance.dismemberment=0") != std::string::npos,
                      "GameConfig: executions and dismemberment are on until switched off, and the game's ini says so");
                GameConfig winDef;
                check(winDef.displayWindow == 1, "GameConfig: default displayWindow is Windowed (1)");
                check(winDef.displayAspect == 0, "GameConfig: the default aspect ratio follows the window");
#ifdef _WIN32
                check(iniContent.find("display.renderer=3") != std::string::npos,
                      "GameConfig: Windows D3D12 writes rhi::Backend::D3D12 (3) to vcs.ini");
#else
                check(iniContent.find("display.renderer=1") != std::string::npos,
                      "GameConfig: Linux Vulkan writes rhi::Backend::Vulkan (1) to vcs.ini");
#endif

                // the launcher's old key names (before 2026-11-17) come in, the game's go out
                {
                    std::ofstream out(tmpIni, std::ios::binary | std::ios::trunc);
                    out << "dualsense.triggers=0\ndualsense.lightbar=1\ndualsense.police_flash=0\ndualsense.speaker=1\n"
                        << "enhance.button_prompts=4\npad.deadzone=20\n";
                }
                GameConfig old;
                old.loadIni(tmpIni);
                old.saveIni(tmpIni);
                std::ifstream migratedIn(tmpIni);
                const std::string migrated((std::istreambuf_iterator<char>(migratedIn)), {});
                auto has = [&](const char *line) { return migrated.find(line) != std::string::npos; };
                check(has("pad.ds_triggers=0") && has("pad.ds_lightbar=1") && has("pad.ds_police=0") && has("pad.ds_speaker=1") &&
                          has("enhance.prompts=5") && has("pad.deadzone_left=20") && has("pad.deadzone_right=20"),
                      "GameConfig: the DualSense, prompt and deadzone settings under the game's own keys");

                // the subtitle and prompt style rows: the game's keys, read and written back as they are, defaults as the game's
                {
                    std::ofstream out(tmpIni, std::ios::binary | std::ios::trunc);
                    out << "enhance.prompt_style=1\nenhance.subtitle_font=1\nenhance.subtitle_outline=40\nenhance.subtitle_size=130\n"
                        << "enhance.subtitle_shadow=0\nenhance.subtitle_background=50\nenhance.subtitle_names=1\n";
                }
                GameConfig subs;
                subs.loadIni(tmpIni);
                subs.saveIni(tmpIni);
                std::ifstream subsIn(tmpIni);
                const std::string subsText((std::istreambuf_iterator<char>(subsIn)), {});
                auto hasSub = [&](const char *line) { return subsText.find(line) != std::string::npos; };
                check(hasSub("enhance.prompt_style=1") && hasSub("enhance.subtitle_font=1") && hasSub("enhance.subtitle_outline=40") &&
                          hasSub("enhance.subtitle_size=130") && hasSub("enhance.subtitle_shadow=0") &&
                          hasSub("enhance.subtitle_background=50") && hasSub("enhance.subtitle_colour=0") &&
                          hasSub("enhance.subtitle_names=1"),
                      "GameConfig: the subtitle options and the prompt icon style round trip, the colour at the game's default");

                {
                    std::ofstream out(tmpIni, std::ios::binary | std::ios::trunc);
                    out << "graphics.rain_droplets=1\ngraphics.stochastic=1\n";
                }
                GameConfig fx;
                fx.loadIni(tmpIni);
                fx.saveIni(tmpIni);
                std::ifstream fxIn(tmpIni);
                const std::string fxText((std::istreambuf_iterator<char>(fxIn)), {});
                check(fx.graphicsRainDroplets == 1 && fxText.find("graphics.rain_droplets=1") != std::string::npos &&
                          fx.graphicsStochastic == 1 && fxText.find("graphics.stochastic=1") != std::string::npos,
                      "GameConfig: Rain droplets and Stochastic texturing round trip cleanly");
                fx.applyPreset(GraphicsPreset::OriginalPS2);
                check(fx.graphicsRainDroplets == 0 && fx.graphicsStochastic == 0,
                      "GameConfig: OriginalPS2 preset disables rain droplets and stochastic texturing");

                const fs::path modGood = tmpDir / "mod_good";
                const fs::path modPsp = tmpDir / "mod_psp";
                const fs::path modPt = tmpDir / "PT-BR (VCS.rec)";
                const fs::path modBad = tmpDir / "mod_bad";
                fs::create_directories(modGood, ec);
                fs::create_directories(modPsp, ec);
                fs::create_directories(modPt, ec);
                fs::create_directories(modBad, ec);
                std::ofstream(modGood / "vice_radar.png", std::ios::binary) << "png";
                std::ofstream(modPsp / "MASTER.PSP", std::ios::binary) << "psp";
                std::ofstream(modPt / "ENGLISH.GXT", std::ios::binary) << "gxt";
                std::ofstream(modBad / "sa_hook.asi", std::ios::binary) << "asi";
                const ModEntry eGood = GameConfig::classifyModFolder(modGood);
                const ModEntry ePsp = GameConfig::classifyModFolder(modPsp);
                const ModEntry eBad = GameConfig::classifyModFolder(modBad);
                check(eGood.compat == ModCompat::Compatible && ePsp.compat == ModCompat::Compatible &&
                          eBad.compat == ModCompat::Incompatible,
                      "GameConfig: mod compatibility classifier (.png/.psp compatible, .asi incompatible)");
                GameConfig scanCfg;
                fs::create_directories(tmpDir / "modloader", ec);
                fs::rename(modPt, tmpDir / "modloader" / "PT-BR (VCS.rec)", ec);
                const fs::path customBuild = tmpDir / "custom-build";
                fs::create_directories(customBuild / "modloader", ec);
                std::error_code eqEc;
                check(fs::equivalent(GameConfig::modloaderDir(tmpDir, customBuild), tmpDir / "modloader", eqEc),
                      "GameConfig: modloaderDir prefers root/modloader over custom build/modloader");
                scanCfg.scanMods(tmpDir, customBuild);
                check(!scanCfg.modEnabledByKey(App::kPtBrModKey, true),
                      "GameConfig: PT-BR (VCS.rec) defaults off until chosen by user/launcher");
                const size_t modsBefore = scanCfg.mods.size();
                const fs::path sets = tmpDir / "modloader" / "Ultra Violence" / "manhunt";
                fs::create_directories(sets, ec);
                scanCfg.scanMods(tmpDir, customBuild);
                const bool emptyFolder = scanCfg.executionsMod;
                std::ofstream(sets / "executions.ini", std::ios::binary) << "[general]";
                scanCfg.scanMods(tmpDir, customBuild);
                check(!emptyFolder && scanCfg.executionsMod && scanCfg.mods.size() == modsBefore,
                      "GameConfig: the executions' mod is found, outside the list of mods");
                scanCfg.gameLanguage = 1;
                scanCfg.modStates[App::kPtBrModKey] = 1;
                scanCfg.scanMods(tmpDir, customBuild);
                check(!scanCfg.modEnabledByKey(App::kPtBrModKey, true),
                      "GameConfig: scanMods follows game.language=1 over stale PT-BR mod switch");
                scanCfg.setModEnabledByKey(App::kPtBrModKey, true);
                check(scanCfg.gameLanguage == 2 && scanCfg.modEnabledByKey(App::kPtBrModKey, false),
                      "GameConfig: toggling PT-BR mod on sets game.language=2");
                scanCfg.modStates[App::kPtBrModKey] = 0;
                scanCfg.scanMods(tmpDir, customBuild);
                check(scanCfg.modEnabledByKey(App::kPtBrModKey, false),
                      "GameConfig: scanMods follows game.language=2 over stale PT-BR mod switch");
                scanCfg.setModEnabledByKey(App::kPtBrModKey, false);
                check(scanCfg.gameLanguage == 1 && !scanCfg.modEnabledByKey(App::kPtBrModKey, true),
                      "GameConfig: toggling PT-BR mod off sets game.language=1");

                const uint32_t appId = GameConfig::steamAppId("\"D:\\VCSLauncher.exe\"", "Grand Theft Auto: Vice City Stories");
                const std::vector<uint8_t> vdf1 = GameConfig::upsertShortcutsVdf(
                    {}, appId, "Grand Theft Auto: Vice City Stories", "\"D:\\VCSLauncher.exe\"", "\"D:\\\"", "D:\\icone.png");
                const std::vector<uint8_t> vdf2 = GameConfig::upsertShortcutsVdf(
                    vdf1, appId, "Grand Theft Auto: Vice City Stories", "\"D:\\VCSLauncher.exe\"", "\"D:\\\"", "D:\\icone.png");
                check((appId & 0x80000000u) != 0 && vdf1.size() > 40 && vdf1 == vdf2,
                      "GameConfig: Steam AppID CRC32 and shortcuts.vdf idempotent upsert");

                // Task 5.6: PS2 save formats (.psu & 8 MB .ps2) + VCS BASLUS-21590GTA40001 .ps2x-order check.
                {
                    using namespace launcher::savesnative;
                    std::vector<uint8_t> slotData(kVcsSlotSize, 0);
                    std::memcpy(slotData.data(), "SIMP", 4);
                    const std::vector<formats::Item> items = {
                        {"icon.sys", std::vector<uint8_t>(kVcsIconSysSize, 0x11)},
                        {"vcsicon.ico", std::vector<uint8_t>(512, 0x22)},
                        {kSaveFolder, std::vector<uint8_t>(256, 0x33)},
                        {"1 Soldier", slotData},
                    };
                    std::vector<uint8_t> psuBytes, ps2Bytes;
                    std::string why, parsedFolder;
                    std::vector<formats::Item> parsedItems;
                    const bool psuOk = formats::buildPsu(kSaveFolder, items, "20261215120000", psuBytes, why) &&
                                       formats::parsePsu(psuBytes, parsedFolder, parsedItems, why) &&
                                       parsedFolder == kSaveFolder && parsedItems.size() == 4u &&
                                       isValidVcsSlotData(parsedItems[3].data);
                    check(psuOk, "saves_formats: .psu build/parse round-trip (VCS BASLUS-21590GTA40001)");

                    parsedFolder.clear();
                    parsedItems.clear();
                    const bool ps2Ok = formats::buildCardImage(kSaveFolder, items, "20261215120000", ps2Bytes, why) &&
                                       ps2Bytes.size() == formats::kCardBytes &&
                                       formats::parseCardImage(ps2Bytes, kSaveFolder, parsedFolder, parsedItems, why) &&
                                       parsedFolder == kSaveFolder && parsedItems.size() == 4u &&
                                       isValidVcsSlotData(parsedItems[3].data);
                    check(ps2Ok, "saves_formats: 8 MB .ps2 memory card image build/parse round-trip");

                    const fs::path testData = tmpDir / "saves_test";
                    const fs::path psuFile = tmpDir / "test_vcs.psu";
                    {
                        std::ofstream out(psuFile, std::ios::binary | std::ios::trunc);
                        out.write(reinterpret_cast<const char *>(psuBytes.data()), static_cast<std::streamsize>(psuBytes.size()));
                    }
                    const auto imp = launcher::savesnative::run(testData, {"import", psuFile.string()});
                    std::ifstream ordIn(testData / "mc0" / kSaveFolder / ".ps2x-order");
                    std::vector<std::string> ordLines;
                    for (std::string l; std::getline(ordIn, l);)
                        ordLines.push_back(l);
                    const bool orderOk = imp.code == 0 && ordLines.size() == 4u && ordLines[0] == "icon.sys" &&
                                         ordLines[1] == "vcsicon.ico" && ordLines[2] == kSaveFolder &&
                                         ordLines[3] == "1 Soldier";
                    check(orderOk, "saves_native: VCS import preserves strict .ps2x-order header sequence");
                }

                // Task 6.3: i18n, tasklog, and OS language checks.
                {
                    i18n::init("pt-BR", "", "en-US");
                    const bool ptOk = i18n::current() == "pt-BR" && tr("Play") == "Jogar" &&
                                      trn("{0} file", "{0} files", 2) == "2 arquivos";
                    i18n::select("en", "en-US");
                    const bool enOk = i18n::current() == "en" && tr("Play") == "Play";
                    check(ptOk && enOk, "i18n: built-in EN & PT-BR translation + plural formatting");

                    const fs::path logDir = tmpDir / "tasklogs";
                    launcher::tasklog::Log tl;
                    const bool opened = tl.open(logDir, "build", "Build", "python tools/build.py", {}, "VCS test");
                    tl.line("step 1 ok");
                    tl.end(0, 1.25, "ok");
                    const auto listed = launcher::tasklog::list(logDir);
                    const bool tlOk = opened && listed.size() == 1u && listed[0].kind == "build" && listed[0].result == "ok";
                    check(tlOk, "tasklog: open/write/end/list round-trip");
                    check(!launcher::systemLanguage().empty(), "system: systemLanguage() returns non-empty locale");
                }

                fs::remove_all(tmpDir, ec);
            }

            render::fontsShutdown();
            render::rendererShutdown();
            std::printf("%s\n", failed ? "self-test FAILED" : "self-test ok");
            return failed ? 1 : 0;
        }
        std::fprintf(stderr, "usage: VCSLauncher [--check | --build | --play | --self-test] [--iso PATH] [--out FILE]\n");
        return 1;
    }

    // ---- the window ------------------------------------------------------------------------------------------------

    struct Shots
    {
        std::string path, screen, demo, then, action, iso, pickBuildDir, theme;
        double wait = 3.0, every = 0, at = 1.0, clock = 0;
        int frames = 0;
        int width = 1100, height = 700;
        float scale = 1;
        bool hits = false; // [vcs][sa] --hits: dump interactive hit-boxes for UI audits
    };

    constexpr int kWidth = 1100, kHeight = 700, kMinWidth = 920, kMinHeight = 600;
    constexpr float kMaxFrameDt = 0.1f; // a hitch or a breakpoint doesn't jump animations

    struct Loop
    {
        App *app = nullptr;
        const Shots *shots = nullptr;
        double lastTime = 0;
        bool resumed = true;     // woke from sleeping: assume one refresh for dt
        bool timedWake = false;  // the sleep ended on its timeout: one frame (no settle frame, unlike input)
        int settleFrames = 0;
        bool stats = false;
        double fixedTime = 0;    // screenshots: a fixed 60 Hz clock
        float cpuMs = 0, intervalMs = 0, renderMs = 0; // the frame, and the renderer's part of it (upload + submit)
        long long frames = 0;
        double cpuTotalMs = 0, cpuMaxMs = 0, renderTotalMs = 0;
    };
    Loop g_loop;

    void drawStats()
    {
        using namespace render;
        const Layer previous = setLayer(Layer::Overlay);
        const float s = ui::state.scale;
        const core::Rect box{draw.width - 236 * s, 52 * s, 220 * s, 92 * s};
        rect(box, core::rgb(0x000000, 190), 8 * s);
        char lines[4][96];
        std::snprintf(lines[0], sizeof(lines[0]), "frame %.2f ms (%.2f render), %.1f apart", g_loop.cpuMs, g_loop.renderMs,
                      g_loop.intervalMs);
        std::snprintf(lines[1], sizeof(lines[1]), "%d instances, %d draw, %zu B up", rendererStats.instances,
                      rendererStats.drawCalls, rendererStats.uploadBytes);
        std::snprintf(lines[2], sizeof(lines[2]), "atlas %d, %s", atlas.size, rendererStats.warp ? "WARP" : "GPU");
        std::snprintf(lines[3], sizeof(lines[3]), "%.0f Hz, scale %.2f%s", platform::window.refreshHz, s,
                      platform::window.reducedMotion ? ", reduced motion" : "");
        for (int i = 0; i < 4; ++i)
            drawText(kFontMono, 11.5f * s, box.x + 10 * s, box.y + (20 + 19 * i) * s, core::rgb(0xD8F5EE), lines[i]);
        setLayer(previous);
    }

    void runFrame()
    {
        Loop &L = g_loop;
        const double start = platform::now();
        double dt;
        if (L.shots)
        {
            // a fixed 60 Hz clock (the same picture every run); a real build runs on real time
            dt = 1.0 / 60.0;
            L.fixedTime = L.shots->action.empty() ? L.fixedTime + dt : std::max(L.fixedTime + dt, start);
        }
        else
        {
            dt = start - L.lastTime;
            L.intervalMs = float(dt * 1000.0);
            // after sleeping, the gap says nothing about how long this frame will be on screen: one refresh
            if (L.resumed)
                dt = 1.0 / platform::window.refreshHz;
        }
        L.lastTime = start;
        L.resumed = false;
        L.timedWake = false;
        // an immediate-mode UI settles a frame after input (a click can change what is drawn above it)
        if (platform::window.needsRedraw)
            L.settleFrames = 1;
        else if (L.settleFrames > 0)
            --L.settleFrames;
        platform::window.needsRedraw = false;

        const double wall = L.shots ? L.fixedTime : start;
        L.app->update(wall);
        if (platform::input.key(platform::kKeyF12 - 1) && platform::input.ctrl && platform::input.shift)
            L.stats = !L.stats;
        if (platform::input.key(platform::kKeyF12 - 2) && platform::input.ctrl && platform::input.shift)
            render::rendererSimulateDeviceLoss(); // Ctrl+Shift+F10: as after a driver reset
        render::fontsBeginFrame();
        render::beginFrame(float(platform::window.width), float(platform::window.height));
        ui::beginFrame(std::min(float(dt), kMaxFrameDt), wall);
        screens::frame(*L.app);
        if (ui::state.relayout)
        {
            ui::state.relayout = false;
            render::beginFrame(float(platform::window.width), float(platform::window.height));
            ui::beginFrame(0.0f, wall);
            screens::frame(*L.app);
        }
        if (L.stats)
            drawStats();
        ui::endFrame();
        platform::endFrame();
        render::endFrame();
        const double renderStart = platform::now();
        render::rendererRender(screens::clearColor(), platform::window.width, platform::window.height);
        const double end = platform::now();
        L.renderMs = float((end - renderStart) * 1000.0);
        L.renderTotalMs += L.renderMs;
        L.cpuMs = float((end - start) * 1000.0);
        L.frames++;
        L.cpuTotalMs += L.cpuMs;
        L.cpuMaxMs = std::max(L.cpuMaxMs, double(L.cpuMs));
    }

    bool wantsFrame()
    {
        const double now = g_loop.shots ? g_loop.fixedTime : platform::now();
        return platform::window.needsRedraw || g_loop.settleFrames > 0 || ui::state.animating || g_loop.timedWake ||
               (ui::state.wakeAt > 0 && now >= ui::state.wakeAt);
    }

    // frames Win32's modal loops ask for (the window dragged or resized, a file dialog up)
    void modalFrame()
    {
        render::rendererWaitForFrame();
        runFrame();
        render::rendererPresent(true);
    }

    std::string numbered(const std::string &path, int index)
    {
        char suffix[16];
        std::snprintf(suffix, sizeof(suffix), "-%03d", index);
        const size_t dot = path.rfind('.');
        return path.substr(0, dot) + suffix + (dot == std::string::npos ? "" : path.substr(dot));
    }

    bool saveShot(const std::string &path)
    {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        if (!render::rendererReadback(rgba, w, h) || !core::writePng(pathFrom(path), w, h, rgba.data()))
        {
            std::fprintf(stderr, "error: could not save %s\n", path.c_str());
            return false;
        }
        std::printf("screenshot: %s (%.1f s)\n", path.c_str(), g_loop.fixedTime);
        return true;
    }

    int gui(const Shots *shots, bool stats, bool hidden = false, double quitAfter = -1)
    {
        App app;
        std::string error;
        if (!app.init(error))
        {
            if (shots)
                std::fprintf(stderr, "error: %s\n", error.c_str());
            else
                platform::errorBox(error);
            return 1;
        }
        if (!shots && !hidden)
            app.applyFirstInstallPreset(); // a player's window only: tests and screenshots leave vcs.ini alone
        g_loop.app = &app;
        g_loop.shots = shots;
        g_loop.stats = stats;
        if (shots)
        {
            // no window: a fixed size and scale, drawn into a texture
            platform::window.width = int(float(shots->width) * shots->scale);
            platform::window.height = int(float(shots->height) * shots->scale);
            platform::window.dpiScale = shots->scale;
            platform::window.refreshHz = 60;
            platform::window.reducedMotion = false;
            app.settings.theme = shots->theme == "light" ? "light" : "dark";
            if (!shots->iso.empty())
                app.chooseDisc(pathFrom(shots->iso));
        }
        else if (!platform::init("VCS.rec Launcher - Grand Theft Auto: Vice City Stories", kWidth, kHeight, kMinWidth, kMinHeight, error))
        {
            platform::errorBox(error);
            return 1;
        }
        // Linux: a hidden run draws offscreen - presenting to a window that is never shown can block forever (Wayland's
        // FIFO waits for a frame callback that never comes); Windows presents to its hidden window as before
#ifdef _WIN32
        void *target = shots ? nullptr : platform::nativeHandle();
#else
        void *target = shots || hidden ? nullptr : platform::nativeHandle();
#endif
        if (!render::rendererInit(target, platform::window.width,
                                  platform::window.height, error) ||
            !render::fontsInit(error))
        {
            if (shots)
                std::fprintf(stderr, "error: %s\n", error.c_str());
            else
                platform::errorBox(error);
            return 1;
        }
        render::imagesInit(app.assetsFolder());
        sound::init(app.assetsFolder());
        Process::setWakeHook(platform::wake);
        platform::setModalFrame(modalFrame);
        ui::state.scale = platform::window.dpiScale;

        screens::Options options;
        options.screenshot = shots != nullptr;
        if (shots)
        {
            options.screen = shots->screen;
            options.demo = shots->demo;
            options.clock = shots->clock;
            ui::state.recordHits = shots->hits;
        }
        ui::state.wall = shots ? 0 : platform::now();
        screens::init(app, options);

        // the first frame is drawn before the window appears: it never flashes empty
        g_loop.lastTime = platform::now();
        render::rendererWaitForFrame();
        runFrame();
        render::rendererPresent(true);
        if (!shots && !hidden)
            platform::show();
        const double cpuAtStart = processCpuSeconds(), timeAtStart = platform::now();
        const long long framesAtStart = g_loop.frames;

        float lastScale = platform::window.dpiScale;
        bool startedAction = false, switched = false;
        int shotIndex = 0, framesSaved = 0;
        double lastShot = -1e9, framesFrom = 0;
        while (!screens::closing())
        {
            if (shots)
            {
                const double t = g_loop.fixedTime;
                if (!shots->pickBuildDir.empty() && !startedAction && app.doctorDone && !app.doctorCached)
                {
                    startedAction = true; // as if the folder dialog had answered
                    app.startBuildDirCheck(pathFrom(shots->pickBuildDir));
                }
                if (shots->action == "executions" && !startedAction && app.doctorDone && !app.doctorCached)
                {
                    startedAction = true;
                    app.enableExecutions(); // what Mods > Executions > Download does; the picture waits for the mod
                }
                if (shots->action == "build" && !startedAction && app.doctorDone && !app.doctorCached)
                {
                    startedAction = true;
                    app.startBuild();
                }
                if (!shots->then.empty() && !switched && t >= shots->at)
                {
                    switched = true;
                    screens::show(app, shots->then);
                    framesFrom = t;
                }
                runFrame();
                const double now = g_loop.fixedTime;
                // frames of an animation: from the start, or from the switch
                if (shots->frames > 0 && (shots->then.empty() || switched) && framesSaved < shots->frames && now >= framesFrom)
                {
                    saveShot(numbered(shots->path, framesSaved++));
                    if (framesSaved == shots->frames)
                        break;
                    continue;
                }
                const bool settled = app.doctorDone && !app.doctorRunning && now >= shots->wait && (shots->then.empty() || switched);
                const bool actionDone = shots->action.empty() ? settled : startedAction && !app.busy() && !app.settings.awaitExecutions && settled;
                const bool periodic = shots->every > 0 && now - lastShot >= shots->every;
                if (shots->frames == 0 && (periodic || actionDone))
                {
                    saveShot(shots->every > 0 && !actionDone ? numbered(shots->path, shotIndex++) : shots->path);
                    if (shots->hits)
                    {
                        for (const auto &hb : ui::state.hits)
                            std::printf("hit: id=%llu x=%.1f y=%.1f w=%.1f h=%.1f layer=%d enabled=%d focusable=%d\n",
                                        static_cast<unsigned long long>(hb.id), hb.rect.x, hb.rect.y, hb.rect.w, hb.rect.h,
                                        hb.layer, hb.enabled ? 1 : 0, hb.focusable ? 1 : 0);
                    }
                    lastShot = now;
                    if (actionDone)
                        break;
                }
                // the model runs on real time (the tools take theirs); keep a modest pace while waiting on them
                if (!actionDone && app.doctorRunning)
                    platform::sleepFor(0.005);
                if (shots->action == "build" && app.busy())
                    platform::sleepFor(0.05);
                if (now > 3600 * 3)
                    break;
                continue;
            }

            if (quitAfter > 0 && platform::now() - timeAtStart >= quitAfter)
                break;
            platform::pumpEvents();
            if (platform::window.quitRequested)
            {
                platform::window.quitRequested = false;
                screens::requestQuit(app);
                if (screens::closing())
                    break;
            }
            if (platform::window.dpiScale != lastScale)
            {
                // moved to a monitor with another scale: glyphs rasterise again at the new sizes
                lastScale = platform::window.dpiScale;
                ui::state.scale = lastScale;
                render::fontsClearCache();
            }
            if (platform::window.minimized || !wantsFrame())
            {
                // sleep until input, a tool's output, or a frame asked for at a time
                double timeout = -1;
                // (minimized, a frame asked for is drawn on restore: a time already past would wake this at once,
                // again and again - the playing clock while the game runs)
                if (ui::state.wakeAt > 0 && !platform::window.minimized)
                    timeout = std::max(ui::state.wakeAt - platform::now(), 0.0);
                if (app.doctorRunning || app.busy() || app.gameRunning)
                    timeout = timeout < 0 ? 1.0 : std::min(timeout, 1.0); // clocks on screen; a tool's grace after exit
                if (quitAfter > 0)
                {
                    const double left = std::max(0.0, quitAfter - (platform::now() - timeAtStart));
                    timeout = timeout < 0 ? left : std::min(timeout, left);
                }
                platform::waitForEvents(timeout);
                g_loop.resumed = true;
                if (timeout >= 0 && !platform::window.minimized)
                    g_loop.timedWake = true;
                continue;
            }
#ifndef _WIN32
            // a hidden run draws offscreen, where nothing paces frames: the display's rate, as a window would have
            if (hidden)
            {
                static double nextFrame = 0;
                const double t = platform::now();
                platform::sleepFor(nextFrame - t);
                nextFrame = std::max(nextFrame, t) + 1.0 / platform::window.refreshHz;
            }
#endif
            // every wait is paired with a present, or the swap chain's latency budget drifts
            render::rendererWaitForFrame();
            platform::pumpEvents(); // input that arrived while waiting makes this frame
            render::rendererWaitForFrame(); // a modal loop entered during the pump may have presented meanwhile
            runFrame();
            render::rendererPresent(true);
            screens::runPending(); // file dialogs: between frames, never inside one
        }

        if (quitAfter > 0)
        {
            const long long frames = g_loop.frames - framesAtStart;
            std::printf("frames drawn: %lld in %.1f s; frame %.3f ms average (renderer %.3f), %.3f ms worst; process CPU %.0f ms "
                        "(doctor.py ran %s)\n",
                        frames, platform::now() - timeAtStart, g_loop.cpuTotalMs / double(std::max(g_loop.frames, 1LL)),
                        g_loop.renderTotalMs / double(std::max(g_loop.frames, 1LL)), g_loop.cpuMaxMs,
                        (processCpuSeconds() - cpuAtStart) * 1000.0, app.doctorCached ? "on" : "to the end");
        }
        const int code = shots && app.task && app.task->finished && !app.task->ok() ? 1 : 0;
        app.task.reset(); // a task cancelled on the way out: its job ends the tree
        Process::setWakeHook(nullptr);
        sound::shutdown();
        render::fontsShutdown();
        render::rendererShutdown();
        if (!shots)
            platform::shutdown();
        return code;
    }
}

int launcherMain(const std::vector<std::string> &argsIn)
{
    std::vector<std::string> args = argsIn;
    if (hasArg(args, "--scskiller"))
    {
        const std::string dirStr = argValue(args, "--scskiller");
        const std::string msaaStr = argValue(args, "--msaa");
        const std::string langStr = argValue(args, "--lang");
        const int msaa = msaaStr.empty() ? 4 : std::atoi(msaaStr.c_str());
        const bool isPt = langStr != "en";
        return runScsKillerCli(dirStr.empty() ? fs::current_path() : pathFrom(dirStr), msaa, isPt);
    }
    // started by the Restart button after an update (App::restart): the old launcher first ends, so its renamed exe
    // (VCSLauncher.exe.old) can go and an AppImage's old mount is gone; then the window as usual
    for (size_t i = 0; i + 1 < args.size(); ++i)
        if (args[i] == "--after-update")
        {
            waitForProcessExit(std::strtoul(args[i + 1].c_str(), nullptr, 10), 15.0);
            args.erase(args.begin() + long(i), args.begin() + long(i) + 2);
            break;
        }
    if (hasArg(args, "--screenshot"))
    {
        if (const std::string out = argValue(args, "--out"); !out.empty())
            redirectOutput(pathFrom(out));
        else
            attachParentConsole();
        Shots shots;
        shots.path = argValue(args, "--screenshot");
        shots.screen = argValue(args, "--screen");
        if (const std::string step = argValue(args, "--step"); !step.empty())
        {
            static const char *pages[] = {"setup:folder", "setup:disc", "setup:tools", "setup:game", "sheet:saves", "sheet:settings", "sheet:help"};
            const int n = std::atoi(step.c_str());
            if (n >= 0 && n < 7)
                shots.screen = pages[n];
        }
        shots.demo = argValue(args, "--demo");
        shots.theme = argValue(args, "--theme");
        shots.then = argValue(args, "--then");
        shots.action = argValue(args, "--action");
        shots.iso = argValue(args, "--iso");
        shots.pickBuildDir = argValue(args, "--pick-build-dir");
        if (const std::string v = argValue(args, "--wait"); !v.empty())
            shots.wait = std::atof(v.c_str());
        if (const std::string v = argValue(args, "--every"); !v.empty())
            shots.every = std::atof(v.c_str());
        if (const std::string v = argValue(args, "--clock"); !v.empty())
            shots.clock = std::atof(v.c_str());
        if (const std::string v = argValue(args, "--at"); !v.empty())
            shots.at = std::atof(v.c_str());
        if (const std::string v = argValue(args, "--frames"); !v.empty())
            shots.frames = std::atoi(v.c_str());
        if (const std::string v = argValue(args, "--scale"); !v.empty())
            shots.scale = std::max(0.5f, float(std::atof(v.c_str())));
        if (const std::string v = argValue(args, "--size"); !v.empty())
            std::sscanf(v.c_str(), "%dx%d", &shots.width, &shots.height);
        shots.hits = hasArg(args, "--hits");
        return gui(&shots, false);
    }
    if (hasArg(args, "--hidden"))
    {
        if (const std::string out = argValue(args, "--out"); !out.empty())
            redirectOutput(pathFrom(out));
        else
            attachParentConsole();
        const std::string after = argValue(args, "--quit-after");
        return gui(nullptr, false, true, after.empty() ? 10.0 : std::atof(after.c_str()));
    }
    if (!args.empty() && !hasArg(args, "--stats"))
        return commandLine(args);
    return gui(nullptr, hasArg(args, "--stats"));
}
