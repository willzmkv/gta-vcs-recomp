// See vcs_input.h.
//
// The game reads the pad once per game frame (scePadRead, game thread). The bindings live in the settings registry
// (main thread); every change rebuilds one Map, which the game thread copies under a mutex at each read. The read also
// looks at the game (game-internals.md 12b): whether the player drives (the Driving keys) and which camera is active
// (the mouse turns the on-foot camera itself).
#include "game/vcs_input.h"

#include "game/vcs_aim.h"
#include "game/vcs_carcam.h"
#include "game/vcs_crouch.h"
#include "game/vcs_dualsense.h"
#include "game/vcs_footcam.h"
#include "game/vcs_executions.h"
#include "game/vcs_freecam.h"
#include "game/vcs_frontend.h"
#include "game/vcs_mousecap.h"
#include "platform/platform.h"
#include "util/env.h"
#include "ps2_runtime.h"
#include "runtime/ps2_audio_out.h"
#include "runtime/ps2_control.h"
#include "runtime/ps2_pad.h"
#include "settings/settings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "runtime/ps2_host_std.h"

namespace vcs::input
{
    namespace
    {
        // DualShock 2 buttons in the report's 16-bit word (active low)
        constexpr uint16_t kSelect = 0x0001, kL3 = 0x0002, kR3 = 0x0004, kStart = 0x0008, kUp = 0x0010, kRight = 0x0020,
                           kDown = 0x0040, kLeft = 0x0080, kL2 = 0x0100, kR2 = 0x0200, kL1 = 0x0400, kR1 = 0x0800,
                           kTriangle = 0x1000, kCircle = 0x2000, kCross = 0x4000, kSquare = 0x8000;

        // Gamepad sources for a PS2 button (the Gamepad page's choices): platform::GamepadButton, or a trigger.
        constexpr int kPadNone = -1, kPadLT = 20, kPadRT = 21;

        enum class Target
        {
            Button, // `mask`
            Stick,  // `axis` (0 lx, 1 ly, 2 rx, 3 ry) toward `sign`
            Walk,   // left stick held at walking speed
        };

        struct Control
        {
            const char *id;       // vcs.ini: keys.<id>, keys.<id>2, pad.<id>
            const char *label;
            const char *section;  // on the Keyboard & mouse page
            Target target;
            uint16_t mask;
            int axis, sign;
            int key1, key2;       // default keys
            int pad;              // default gamepad source (buttons only)
            bool driving = false; // only while the player drives; its keys then do nothing else
        };

        using namespace platform;
        const Control kControls[] = {
            {"move_up", "Move forward", "Movement", Target::Stick, 0, 1, -1, KEY_W, 0, kPadNone},
            {"move_down", "Move back", "Movement", Target::Stick, 0, 1, 1, KEY_S, 0, kPadNone},
            {"move_left", "Move left", "Movement", Target::Stick, 0, 0, -1, KEY_A, 0, kPadNone},
            {"move_right", "Move right", "Movement", Target::Stick, 0, 0, 1, KEY_D, 0, kPadNone},
            {"walk", "Walk (hold)", "Movement", Target::Walk, 0, 0, 0, KEY_LEFT_ALT, 0, kPadNone},
            {"cam_up", "Camera up (right stick)", "Camera", Target::Stick, 0, 3, -1, KEY_I, 0, kPadNone},
            {"cam_down", "Camera down", "Camera", Target::Stick, 0, 3, 1, KEY_K, 0, kPadNone},
            {"cam_left", "Camera left", "Camera", Target::Stick, 0, 2, -1, KEY_J, 0, kPadNone},
            {"cam_right", "Camera right", "Camera", Target::Stick, 0, 2, 1, KEY_L, 0, kPadNone},
            {"cross", "Cross (sprint, accelerate)", "Buttons", Target::Button, kCross, 0, 0, KEY_LEFT_SHIFT, 0, GAMEPAD_SOUTH},
            {"square", "Square (jump, brake)", "Buttons", Target::Button, kSquare, 0, 0, KEY_SPACE, 0, GAMEPAD_WEST},
            {"triangle", "Triangle (enter vehicle)", "Buttons", Target::Button, kTriangle, 0, 0, KEY_F, KEY_ENTER, GAMEPAD_NORTH},
            {"circle", "Circle (attack)", "Buttons", Target::Button, kCircle, 0, 0, KEY_LEFT_CONTROL, KEY_MOUSE_LEFT, GAMEPAD_EAST},
            {"l1", "L1", "Buttons", Target::Button, kL1, 0, 0, KEY_TAB, KEY_TWO, GAMEPAD_LEFT_SHOULDER},
            {"r1", "R1 (target)", "Buttons", Target::Button, kR1, 0, 0, KEY_MOUSE_RIGHT, 0, GAMEPAD_RIGHT_SHOULDER},
            {"l2", "L2", "Buttons", Target::Button, kL2, 0, 0, KEY_Q, 0, kPadLT},
            {"r2", "R2", "Buttons", Target::Button, kR2, 0, 0, KEY_E, 0, kPadRT},
            {"l3", "L3 (left stick click)", "Buttons", Target::Button, kL3, 0, 0, KEY_C, 0, GAMEPAD_LEFT_STICK},
            {"r3", "R3 (right stick click)", "Buttons", Target::Button, kR3, 0, 0, KEY_MOUSE_MIDDLE, KEY_B, GAMEPAD_RIGHT_STICK},
            {"start", "Start (pause menu)", "Buttons", Target::Button, kStart, 0, 0, KEY_ESCAPE, 0, GAMEPAD_START},
            {"select", "Select", "Buttons", Target::Button, kSelect, 0, 0, KEY_V, KEY_BACKSPACE, GAMEPAD_BACK},
            {"dpad_up", "D-pad up", "D-pad", Target::Button, kUp, 0, 0, KEY_UP, 0, GAMEPAD_DPAD_UP},
            {"dpad_down", "D-pad down", "D-pad", Target::Button, kDown, 0, 0, KEY_DOWN, 0, GAMEPAD_DPAD_DOWN},
            {"dpad_left", "D-pad left", "D-pad", Target::Button, kLeft, 0, 0, KEY_LEFT, 0, GAMEPAD_DPAD_LEFT},
            {"dpad_right", "D-pad right", "D-pad", Target::Button, kRight, 0, 0, KEY_RIGHT, 0, GAMEPAD_DPAD_RIGHT},
            // the game's driving buttons (Cross accelerates, Square brakes / reverses, R1 is the handbrake; checked in
            // game), on the keys a PC driving game uses
            {"drive_accelerate", "Accelerate (Cross)", "Driving", Target::Button, kCross, 0, 0, KEY_W, 0, kPadNone, true},
            {"drive_brake", "Brake / reverse (Square)", "Driving", Target::Button, kSquare, 0, 0, KEY_S, 0, kPadNone, true},
            {"drive_handbrake", "Handbrake (R1)", "Driving", Target::Button, kR1, 0, 0, KEY_SPACE, 0, kPadNone, true},
            {"drive_lean_forward", "Lean forward / nose down", "Driving", Target::Stick, 0, 1, -1, KEY_UP, KEY_KP_8, kPadNone, true},
            {"drive_lean_back", "Lean back / nose up", "Driving", Target::Stick, 0, 1, 1, KEY_DOWN, KEY_KP_5, kPadNone, true},
            // the buttons that mean something else in a vehicle: with one of these bound, the keys above for L1 - R3 are the
            // on-foot ones only (splitKeys)
            {"drive_look_left", "Look left (L2)", "Driving", Target::Button, kL2, 0, 0, KEY_Q, 0, kPadNone, true},
            {"drive_look_right", "Look right (R2)", "Driving", Target::Button, kR2, 0, 0, KEY_E, 0, kPadNone, true},
            {"drive_look_behind", "Look behind (L2 + R2)", "Driving", Target::Button, kL2 | kR2, 0, 0, KEY_MOUSE_MIDDLE, KEY_B, kPadNone, true},
            {"drive_radio", "Next radio station (L1)", "Driving", Target::Button, kL1, 0, 0, KEY_R, 0, kPadNone, true},
            {"drive_horn", "Horn / siren (L3)", "Driving", Target::Button, kL3, 0, 0, KEY_H, KEY_CAPS_LOCK, kPadNone, true},
            {"drive_submission", "Taxi, vigilante... missions (R3)", "Driving", Target::Button, kR3, 0, 0, KEY_TAB, KEY_TWO, kPadNone, true},
        };
        constexpr size_t kControlCount = sizeof(kControls) / sizeof(kControls[0]);
        constexpr uint16_t kSplitButtons = kL1 | kR1 | kL2 | kR2 | kL3 | kR3;

        // The keys before 2026-12-29, one per PS2 button ("PS2 buttons" on the Keyboard page); the others are the defaults.
        struct ClassicKeys
        {
            const char *id;
            int key1, key2;
        };
        const ClassicKeys kClassicKeys[] = {
            {"walk", 0, 0}, {"triangle", KEY_F, 0}, {"l1", KEY_Q, 0}, {"r1", KEY_E, KEY_MOUSE_RIGHT}, {"l2", KEY_ONE, KEY_Z},
            {"r2", KEY_THREE, KEY_X}, {"r3", KEY_V, 0}, {"select", KEY_BACKSPACE, 0}, {"drive_lean_forward", KEY_KP_8, 0},
            {"drive_lean_back", KEY_KP_5, 0}, {"drive_look_left", 0, 0}, {"drive_look_right", 0, 0}, {"drive_look_behind", 0, 0},
            {"drive_radio", 0, 0}, {"drive_horn", 0, 0}, {"drive_submission", 0, 0}};

        // ---- The game (game-internals.md 12, 12b) --------------------------------------------------------------------
        constexpr uint32_t kRamMask = PS2_RAM_MASK;
        constexpr uint32_t kPlayerPed = 0x004E4910u;   // CWorld::Players[0].m_pPed
        constexpr uint32_t kPlayerRemote = kPlayerPed + 4u; // CWorld::Players[0].m_pRemoteVehicle (FUN_002d5188 / FUN_0024a458)
        constexpr uint32_t kPedVehicle = 0x480u;       // the vehicle it is in (0 on foot)
        constexpr uint32_t kPedState = 0x8C4u;         // 0x37 driving
        constexpr uint32_t kEntityModel = 0x56u;       // an entity's model id (u16)
        constexpr uint16_t kForkliftModel = 251u;      // its D-pad's up / down move the forks (forklift.mdl, GTA3PS2.IMG 251)
        constexpr uint32_t kVehicleRadio = 0x2BAu;     // the vehicle's radio station (u8): 0..8 the stations, 9 off
        constexpr uint32_t kRadioPositions = 10u;      // L1 steps through them and round (game-internals.md 12a)
        constexpr int kRadioRetuneFrames = 40;         // the game adds its L1 presses to the station 30 frames after the
                                                       // last one; by now it has
        constexpr uint32_t kTheCamera = 0x006F44D0u;
        constexpr uint32_t kLooksAtPlayer = kTheCamera + 0x888u; // 0 under a script camera
        constexpr uint32_t kCam = kTheCamera + 0x70u;  // the active CCam: +0 mode, +0x78 alpha (pitch), +0x7C beta (heading),
                                                       // +0x134 FOV
        constexpr uint32_t kCamModeFollowPed = 4;      // on foot (11 locked on, 18 in a vehicle)
        // the first-person weapon cameras (FUN_00297cb8, game-internals.md 12c): sniper 7, rocket launcher 8, M16 34,
        // camera 46, binoculars 47, 45; they turn by +0x78 / +0x7C as the follow camera, and 7 / 46 / 47 zoom (+0x134)
        bool scopeMode(uint32_t mode) { return mode == 7 || mode == 8 || mode == 34 || (mode >= 45 && mode <= 47); }
        bool zoomMode(uint32_t mode) { return mode == 7 || mode == 46 || mode == 47; }
        constexpr uint32_t kScopeZoom = 0x00487E2Cu; // the FOV a zooming scope eases toward
        constexpr uint32_t kPad0 = 0x005147A8u;        // CPad 0: +0x96 DisablePlayerControls (s16)
        constexpr uint32_t kCamStickLocked = 0x00488EB4u; // the follow camera ignores the stick's turn while set
        constexpr uint32_t kCamTable = 0x00487B30u;    // the follow camera's tuning, outdoors (+0x3C indoors): +0x34 / +0x38
                                                       // the pitch limits up / down
        constexpr uint32_t kCamIndoors = 0x00489F7Cu;  // the table indoors when neither 0 nor 4 (FUN_0029dab0)
        constexpr uint32_t kFrameCounter = 0x004CD124u; // CTimer::m_FrameCounter
        constexpr uint32_t kCutsceneMgr = 0x0048F820u; // -> the cutscene manager: +0x1C one runs
        constexpr uint32_t kUserPause = 0x004CD2ACu;   // CTimer::m_UserPause (the pause menu), m_CodePause: bytes
        constexpr uint32_t kCodePause = 0x004CD11Cu;
        uint8_t *g_rdram = nullptr;

        uint32_t rd32(uint32_t a)
        {
            uint32_t v;
            std::memcpy(&v, g_rdram + (a & kRamMask), 4);
            return v;
        }
        float rdf(uint32_t a)
        {
            float v;
            std::memcpy(&v, g_rdram + (a & kRamMask), 4);
            return v;
        }
        void wrf(uint32_t a, float v) { std::memcpy(g_rdram + (a & kRamMask), &v, 4); }
        void wr32(uint32_t a, uint32_t v) { std::memcpy(g_rdram + (a & kRamMask), &v, 4); }
        // Walls (game-internals.md 12b): the on-foot camera's update pulls the camera in toward the player at a wall
        // only for a turned stick, or while this is > 0 (it sets it to 2 after a pull-in and counts it down).
        constexpr uint32_t kCamWallSkip = 0x00487E58u;
        constexpr uint32_t kGameClock = 0x004CD104u; // CTimer::m_snTimeInMilliseconds
        constexpr uint32_t kWallTailMs = 300;        // ... kept so this long after the mouse's last turn

        bool remoteDriveEnabled()
        {
            static const bool enabled = [] {
                const char *v = std::getenv("VCS_REMOTE_DRIVE");
                return !(v && v[0] == '0');
            }();
            return enabled;
        }

        struct GameState
        {
            bool driving = false;
            bool remote = false;     // piloting an RC vehicle (Players[0].m_pRemoteVehicle != 0)
            bool onFoot = false;     // no vehicle at all (getting in or out - states 0x3F / 0x3D - has one already)
            bool footCamera = false; // the on-foot follow camera, turned by the player (no script camera, controls on)
            bool paused = false;     // the pause menu or the game's own pause
            bool forks = false;      // driving the forklift: the D-pad's up / down are its forks in every scheme
        };

        GameState gameState()
        {
            GameState s;
            if (!g_rdram)
                return s;
            const uint32_t ped = rd32(kPlayerPed);
            const uint32_t vehicle = ped ? rd32(ped + kPedVehicle) : 0u;
            const uint32_t remote = ped ? rd32(kPlayerRemote) : 0u;
            const bool drivingSeat = vehicle && rd32(ped + kPedState) == 0x37;
            s.remote = remote != 0u && !drivingSeat && remoteDriveEnabled();
            s.driving = drivingSeat || s.remote;
            s.onFoot = ped && !vehicle && !s.remote;
            if (s.driving)
            {
                const uint32_t activeVehicle = drivingSeat ? vehicle : remote;
                uint16_t model;
                std::memcpy(&model, g_rdram + ((activeVehicle + kEntityModel) & kRamMask), 2);
                s.forks = model == kForkliftModel;
            }
            int16_t disabled;
            std::memcpy(&disabled, g_rdram + kPad0 + 0x96, 2);
            const bool paused = g_rdram[kUserPause] || g_rdram[kCodePause];
            s.paused = paused;
            s.footCamera = ped && !s.driving && !paused && rd32(kCam) == kCamModeFollowPed && rd32(kLooksAtPlayer) == 1 &&
                           disabled == 0 && rd32(kCamStickLocked) == 0;
            return s;
        }

        // Everything a pad read needs, rebuilt from the settings on every change.
        struct Map
        {
            std::array<std::array<int, 2>, kControlCount> keys{};
            std::array<int, kControlCount> pad{};
            bool splitKeys = false;  // L1 - R3 have keys of their own for vehicles
            bool mouseCamera = true;
            float mouseScale = 1.0f; // stick deflection per mouse count per second (the cameras the stick turns)
            float mouseLook = 0.0025f; // radians per mouse count (the on-foot camera, turned directly)
            float carLook = 0.0025f;   // ... the camera behind a vehicle (Car camera sensitivity on top)
            bool mouseInvertY = false;
            bool freeAimMouse = true, freeAimPad = false; // free aim (game/vcs_aim.h) on the keyboard / mouse, the gamepad
            bool aimAssist = true;     // the gamepad's free aim locks on first (pad.aim_assist)
            bool mouseWheel = true;                        // the wheel changes weapons on foot and zooms scopes
            bool swapSticks = false, invertX = false, invertY = false;
            float deadzoneLeft = 0.12f, deadzoneRight = 0.12f, cameraScale = 1.0f, trigger = 0.3f;
            float vibration = 1.0f;
            float walk = 0.45f;
            bool triggerDrive = false; // while driving: R2 accelerates, L2 brakes, the D-pad looks left / right
            bool triggerShoot = false; // on foot: R2 fires, L2 aims, the D-pad changes weapon
            bool vLayout = false;      // GTA V's buttons (pad.v_layout): touchpad camera; driving R3 looks behind, the
                                       // D-pad left / right the radio, down the sub-missions; on foot R2 fires guns only
            bool aimToggle = false;    // controls.aim_mode == 1: toggle free aim on press instead of holding
        };

        std::mutex g_mapMutex;
        Map g_map;
        bool g_enabled = true; // VCS_INPUT_MAP
        bool g_diagWalk = true; // VCS_DIAG_WALK
        bool g_padPressure = true; // VCS_PAD_PRESSURE
        bool g_mouseSmoothOn = true; // VCS_MOUSE_SMOOTH
        float g_mouseSmoothMs = 0.0f; // VCS_MOUSE_SMOOTH_MS (0 = adaptive dtAvg)
        std::atomic<bool> g_backgroundPause{false}; // game.background = Pause and the window is behind others
        std::atomic<uint64_t> g_lastReport{0};       // buttons | rx << 16 | ry << 24 | lx << 32 | ly << 40 ("padstate")
        std::atomic<uint32_t> g_lastPressure{0};     // cross | square << 8 | l2 << 16 | r2 << 24 ("padstate")
        std::atomic<uint32_t> g_reads{0};            // pad reads so far ("padstate")
        std::atomic<int> g_lastDevice{static_cast<int>(Device::Keyboard)}; // lastDevice()
        std::mutex g_mouseCapMutex;
        vcs::mousecap::State g_mouseCap;
        bool g_mouseCapLastMenu = false;
        bool g_mouseCapLastFocused = false;
        bool g_mouseCapLastCaptured = false;

        std::string keyId(const Control &c, int slot) { return std::string("keys.") + c.id + (slot ? "2" : ""); }
        std::string padId(const Control &c) { return std::string("pad.") + c.id; }

        void rebuild()
        {
            Map m;
            for (size_t i = 0; i < kControlCount; ++i)
            {
                m.keys[i][0] = settings::value(keyId(kControls[i], 0));
                m.keys[i][1] = settings::value(keyId(kControls[i], 1));
                m.pad[i] = kControls[i].target == Target::Button && !kControls[i].driving ? settings::value(padId(kControls[i])) : kPadNone;
                m.splitKeys = m.splitKeys || (kControls[i].driving && kControls[i].target == Target::Button && kControls[i].mask != kR1 &&
                                              (kControls[i].mask & kSplitButtons) && (m.keys[i][0] || m.keys[i][1]));
            }
            m.mouseCamera = settings::value("mouse.camera") != 0;
            // 100%: a mouse moving 1,500 counts a second (a steady turn at 800 DPI) is a full stick; on foot 400 counts
            // (half an inch at 800 DPI) turn a radian, as the PC GTAs' default
            m.mouseScale = settings::value("mouse.sensitivity") / 100.0f / 1500.0f;
            m.mouseLook = settings::value("mouse.sensitivity") / 100.0f * 0.0025f;
            m.carLook = m.mouseLook * settings::value("mouse.car_sensitivity") / 100.0f;
            m.mouseInvertY = settings::value("mouse.invert_y") != 0;
            m.freeAimMouse = settings::value("mouse.free_aim") != 0;
            m.freeAimPad = settings::value("pad.free_aim") != 0;
            m.aimAssist = settings::value("pad.aim_assist") != 0;
            m.mouseWheel = settings::value("mouse.wheel") != 0;
            m.swapSticks = settings::value("pad.swap_sticks") != 0;
            m.invertX = settings::value("pad.invert_x") != 0;
            m.invertY = settings::value("pad.invert_y") != 0;
            m.deadzoneLeft = settings::value("pad.deadzone_left") / 100.0f;
            m.deadzoneRight = settings::value("pad.deadzone_right") / 100.0f;
            m.cameraScale = settings::value("pad.camera_speed") / 100.0f;
            m.trigger = settings::value("pad.trigger") / 100.0f;
            m.vibration = settings::value("pad.vibration") / 100.0f;
            m.triggerDrive = settings::value("pad.trigger_drive") != 0;
            m.triggerShoot = settings::value("pad.trigger_shoot") != 0;
            m.vLayout = settings::value("pad.v_layout") != 0;
            m.aimToggle = settings::value("controls.aim_mode") == 1;
            m.walk = settings::value("keys.walk_speed") / 100.0f;
            std::lock_guard<std::mutex> lock(g_mapMutex);
            g_map = m;
        }

        // A bound key is down: the key itself (physical or injected over the control channel), the other side's
        // Shift / Ctrl / Alt, Keypad Enter for Enter. Enter with Alt held is Alt+Enter (full screen), not a binding.
        // The pause menu's own keys (Enter, Escape, the mouse buttons and wheel while it is up: game/vcs_frontend.h)
        // are not bindings then.
        bool bound(int key, bool alt)
        {
            if (key <= 0)
                return false;
            auto down = [](int k) { return ps2control::keyDown(k) && !frontend::ownsKey(k); };
            switch (key)
            {
            case KEY_LEFT_SHIFT: return down(KEY_LEFT_SHIFT) || down(KEY_RIGHT_SHIFT);
            case KEY_LEFT_CONTROL: return down(KEY_LEFT_CONTROL) || down(KEY_RIGHT_CONTROL);
            case KEY_LEFT_ALT: return down(KEY_LEFT_ALT) || down(KEY_RIGHT_ALT);
            case KEY_ENTER: return !alt && (down(KEY_ENTER) || down(KEY_KP_ENTER));
            default: return down(key);
            }
        }

        // "gamepad ..." (tests): a gamepad of buttons and axes set over the control channel, in place of the real one
        // while on, physical input or not
        struct InjectedPad
        {
            bool on = false;
            std::array<bool, GAMEPAD_BUTTON_COUNT> buttons{};
            std::array<float, AXIS_COUNT> axes{};
        };
        std::mutex g_injectedPadMutex;
        InjectedPad g_injectedPad;

        InjectedPad injectedPad()
        {
            std::lock_guard<std::mutex> lock(g_injectedPadMutex);
            return g_injectedPad;
        }
        bool padConnected(bool physical) { return injectedPad().on || (physical && gamepadConnected()); }
        bool padButton(GamepadButton b)
        {
            const InjectedPad p = injectedPad();
            return p.on ? p.buttons[b] : gamepadButton(b);
        }
        float padAxis(GamepadAxis a)
        {
            const InjectedPad p = injectedPad();
            return p.on ? p.axes[a] : gamepadAxis(a);
        }

        bool padSource(int source, float trigger)
        {
            if (source >= 0 && source < GAMEPAD_BUTTON_COUNT)
                return padButton(static_cast<GamepadButton>(source));
            if (source == kPadLT)
                return padAxis(AXIS_LEFT_TRIGGER) > trigger;
            if (source == kPadRT)
                return padAxis(AXIS_RIGHT_TRIGGER) > trigger;
            return false;
        }

        // Radial deadzone, the rest of the range stretched to 0..1 so a small tilt past it still counts.
        void deadzone(float &x, float &y, float dz)
        {
            const float m = std::sqrt(x * x + y * y);
            if (m <= dz || dz >= 0.99f)
            {
                x = y = 0.0f;
                return;
            }
            const float k = std::min(1.0f, (m - dz) / (1.0f - dz)) / m;
            x *= k;
            y *= k;
        }

        uint8_t toByte(float v)
        {
            v = std::clamp(v, -1.0f, 1.0f);
            return static_cast<uint8_t>(v < 0.0f ? 128.0f + v * 128.0f : 128.0f + v * 127.0f);
        }

        // The mouse camera. On foot the mouse turns the follow camera itself: its heading and pitch are written in the
        // game, with the points the camera stands at turned to match. Every other camera (vehicles, aiming) gets the
        // mouse's speed (counts per second) as the right stick, so it turns as far for the same hand movement at any
        // frame rate.
        struct MouseCamera
        {
            std::chrono::steady_clock::time_point last{};
            uint32_t frame = 0;        // the game frame (m_FrameCounter) it was worked out for
            float x = 0.0f, y = 0.0f;  // the right stick's deflection from the mouse
            aim::Output aim;           // free aim's say over R1 / L3 / the right stick, for the frame's reads
            std::chrono::steady_clock::time_point hipUntil{}; // free aim held this long after the last shot from the hip
            bool aimHeld = false;      // the target button was held at the last game frame
            bool aimToggled = false;   // controls.aim_mode == Toggle: current toggled aim state
            bool aimToggleWas = false; // controls.aim_mode == Toggle: previous keyR1 edge
            MouseSmoother smoother{};  // physical mouse exponential smoother (VCS_MOUSE_SMOOTH)
            bool wheelWas[2] = {};     // a wheel notch (up, down) was down at the last game frame
            bool padRadioWas[2] = {};  // GTA V's buttons: the D-pad left / right was down at the last game frame
            int wheelSteps = 0;        // weapon changes still to press (+ next / R2, - previous / L2), one a frame;
                                       // driving: radio stations (+ next, - previous: L1 either way)
            uint16_t wheelButton = 0;  // the button the wheel presses for this frame
            uint32_t radioVehicle = 0; // steps back on the radio the game has not added yet: the vehicle (0: none), ...
            uint8_t radioWas = 0, radioSet = 0; // ... its station before them, and where it was put for the L1s
            int radioFrames = 0;       // ... and the game frames since the last press
            bool footTurn = false;     // the mouse is turning the on-foot camera (walls: the stick's path, below)
            uint32_t footTurned = 0;   // ... last at this game time, ms
            float moved = 0.0f;        // mouse counts seen this frame (switches back from gamepad to mouse)
            std::chrono::steady_clock::time_point footMouseAt{}; // last non-zero mouse motion time
        } g_mouse;
        bool g_footKeyboard = true;
        float g_footMouse = 0.0f;
        std::atomic<float> g_uncapturedMoved{0.0f}; // cursor deltas while uncaptured (pause menu / mouseCamera off)

        std::mutex g_injectedMutex;
        float g_injectedX = 0.0f, g_injectedY = 0.0f; // "mouse <dx> <dy>" (tests): counts, as from the mouse

        // The game's stick curve (FUN_002842e8, game-internals.md 12a): v = byte - 128; |v| <= 42 is 0, past that
        // (|v| - 42) 127 / 85, truncated - the first third of the travel does nothing. The smallest deflection the game
        // reads as `g` (-127..127) or a little more, and that deflection as the float toByte turns back into exactly
        // that byte.
        int rawFor(int g)
        {
            if (g == 0)
                return 0;
            const int a = std::min(42 + (std::abs(g) * 85 + 126) / 127, g < 0 ? 128 : 127);
            return g < 0 ? -a : a;
        }
        float stickFloat(int raw) { return raw == 0 ? 0.0f : (raw + 0.5f) / (raw > 0 ? 127.0f : 128.0f); }
        // Target deflection `t` (-1..1) mapped through the inverse of PS2 FUN_002842e8 so the game reads round(t * 127).
        float stickTarget(float t) { return stickFloat(rawFor(static_cast<int>(std::lround(std::clamp(t, -1.0f, 1.0f) * 127.0f)))); }

        bool readPad(uint8_t *data)
        {
            Map m;
            {
                std::lock_guard<std::mutex> lock(g_mapMutex);
                m = g_map;
            }
            uint16_t buttons = 0;
            float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
            const bool physical = ps2control::physicalInputOn();
            // the free camera has the controls (and the mouse, takeFreeCameraInput): the game gets a pad left alone
            const bool freeCamera = freecam::flying();

            bool padR1 = false, keyR1 = false, keyCircle = false; // the target / fire buttons, by device (free aim)
            uint16_t padBits = 0, keyBits = 0; // the buttons the gamepad / the keyboard and mouse pressed (the triggers'
                                               // schemes take the pad's own Cross / Square / Circle over, below)
            float padRx = 0.0f, padRy = 0.0f;
            bool padUsed = false, keysUsed = false; // the player's device this read (lastDevice)
            if (padConnected(physical) && !freeCamera)
            {
                // Any button, radial stick deflection past deadzone + margin, or trigger past m.trigger: gamepad is in use
                for (int b = 0; b < GAMEPAD_BUTTON_COUNT && !padUsed; ++b)
                    padUsed = padButton(static_cast<GamepadButton>(b));
                if (!padUsed)
                {
                    const float dzL = std::clamp(std::max(0.35f, m.deadzoneLeft + 0.15f), 0.35f, 0.70f);
                    const float dzR = std::clamp(std::max(0.35f, m.deadzoneRight + 0.15f), 0.35f, 0.70f);
                    const float lxRaw = padAxis(AXIS_LEFT_X), lyRaw = padAxis(AXIS_LEFT_Y);
                    const float rxRaw = padAxis(AXIS_RIGHT_X), ryRaw = padAxis(AXIS_RIGHT_Y);
                    const float trig = std::max(0.25f, m.trigger);
                    padUsed = (lxRaw * lxRaw + lyRaw * lyRaw > dzL * dzL) ||
                              (rxRaw * rxRaw + ryRaw * ryRaw > dzR * dzR) ||
                              padAxis(AXIS_LEFT_TRIGGER) > trig ||
                              padAxis(AXIS_RIGHT_TRIGGER) > trig;
                }
                for (size_t i = 0; i < kControlCount; ++i)
                    if (kControls[i].target == Target::Button && padSource(m.pad[i], m.trigger))
                    {
                        buttons |= kControls[i].mask;
                        padBits |= kControls[i].mask;
                        padR1 = padR1 || kControls[i].mask == kR1;
                    }
                lx = padAxis(AXIS_LEFT_X);
                ly = padAxis(AXIS_LEFT_Y);
                rx = padAxis(AXIS_RIGHT_X);
                ry = padAxis(AXIS_RIGHT_Y);
                if (m.swapSticks)
                {
                    std::swap(lx, rx);
                    std::swap(ly, ry);
                }
                deadzone(lx, ly, m.deadzoneLeft);
                deadzone(rx, ry, m.deadzoneRight);
                rx *= (m.invertX ? -1.0f : 1.0f) * m.cameraScale;
                ry *= (m.invertY ? -1.0f : 1.0f) * m.cameraScale;
                padRx = rx;
                padRy = ry;
            }

            // keyboard and mouse buttons (blocked while a menu has the input, injected keys included). While the player
            // drives the Driving keys apply, and other bindings of the same keys do not (W accelerates, not also the
            // stick).
            const GameState game = gameState();
            const bool blocked = ps2control::gameInputBlocked() || freeCamera;
            const bool gameplayPad = !blocked && !game.paused && !frontend::open();
            // "Shoot with the triggers": L2 is the aim button on foot, so free aim must key off it too (it reaches the
            // report as R1 in the trigger-shoot block below). Set before the aim update reads padR1.
            if (m.triggerShoot && game.onFoot && gameplayPad && padAxis(AXIS_LEFT_TRIGGER) > m.trigger)
                padR1 = true;
            const bool alt = !blocked && (ps2control::keyDown(KEY_LEFT_ALT) || ps2control::keyDown(KEY_RIGHT_ALT));
            auto drivingKey = [&](int key) {
                for (size_t i = 0; i < kControlCount; ++i)
                    if (kControls[i].driving && key > 0 && (m.keys[i][0] == key || m.keys[i][1] == key))
                        return true;
                return false;
            };
            std::array<int, 4> neg{}, pos{}; // per axis: a bound key toward each side is down
            bool walk = false;
            for (size_t i = 0; i < kControlCount && !blocked; ++i)
            {
                const Control &c = kControls[i];
                if (c.driving && !game.driving)
                    continue;
                if (m.splitKeys && game.driving && !c.driving && c.target == Target::Button && (c.mask & kSplitButtons))
                    continue;
                auto active = [&](int key) { return bound(key, alt) && !(game.driving && !c.driving && drivingKey(key)); };
                if (!active(m.keys[i][0]) && !active(m.keys[i][1]))
                    continue;
                keysUsed = true;
                if (c.target == Target::Button)
                {
                    buttons |= c.mask;
                    keyBits |= c.mask;
                    keyR1 = keyR1 || (c.mask == kR1 && !c.driving);
                    keyCircle = keyCircle || c.mask == kCircle;
                }
                else if (c.target == Target::Stick)
                    (c.sign < 0 ? neg : pos)[c.axis] = 1;
                else
                    walk = true;
            }
            if (m.splitKeys && gameplayPad)
            {
                // the arrows walk and steer as W A S D do; they stay the D-pad too
                neg[0] |= (keyBits & kLeft) != 0;
                pos[0] |= (keyBits & kRight) != 0;
                if (!game.driving)
                {
                    neg[1] |= (keyBits & kUp) != 0;
                    pos[1] |= (keyBits & kDown) != 0;
                }
                else if (game.forks) // the lean keys are the arrows: a forklift's forks
                    keyBits |= (neg[1] ? kUp : 0) | (pos[1] ? kDown : 0);
                // a cutscene is skipped with Space or Enter too
                if (const uint32_t cutscene = g_rdram ? rd32(kCutsceneMgr) : 0u; cutscene && rd32(cutscene + 0x1Cu) && (bound(KEY_SPACE, alt) || bound(KEY_ENTER, alt)))
                    keyBits |= kCross;
                buttons |= keyBits;
            }
            const bool keyLeftX = neg[0] != pos[0], keyLeftY = neg[1] != pos[1];
            float *axes[4] = {&lx, &ly, &rx, &ry};
            for (int a = 0; a < 4; ++a)
                if (neg[a] != pos[a])
                    *axes[a] = neg[a] ? -1.0f : 1.0f;
            const bool diagWalk = g_diagWalk && walk && lx != 0.0f && ly != 0.0f;
            if (walk && !diagWalk)
            {
                const float mag = std::sqrt(lx * lx + ly * ly);
                if (mag > m.walk)
                {
                    lx *= m.walk / mag;
                    ly *= m.walk / mag;
                }
            }
            if (g_diagWalk)
            {
                if (diagWalk)
                {
                    // PS2 FUN_002842e8 zeroes |v| <= 42 per axis: a radial diagonal Walk split (default 0.45 -> +-40/41)
                    // zeroes both axes. Match cardinal post-curve magnitude radially via stickTarget(), keeping cardinal
                    // Walk bytes untouched for raw pad checks.
                    const float mag = std::sqrt(lx * lx + ly * ly);
                    const float lim = std::max(0.0f, (m.walk * 128.0f - 42.0f) * (127.0f / 85.0f)) / 127.0f;
                    const float r = std::min(mag, lim);
                    if (r > 0.0f)
                    {
                        lx = stickTarget(lx / mag * r);
                        ly = stickTarget(ly / mag * r);
                    }
                    else
                    {
                        lx = 0.0f;
                        ly = 0.0f;
                    }
                }
                else if (!walk)
                {
                    // Compensate PS2's per-axis +-42 square deadzone on analog gamepad left stick so diagonal walks
                    // and shallow angles past m.deadzoneLeft aren't eaten or snapped to cardinals.
                    if (!keyLeftX && lx != 0.0f)
                        lx = stickTarget(lx);
                    if (!keyLeftY && ly != 0.0f)
                        ly = stickTarget(ly);
                }
            }
            // the pause menu: Enter / Escape as Cross / Triangle, the mouse's steps and clicks (game/vcs_frontend.h);
            // what the player presses meanwhile takes over
            buttons = frontend::takeStart(buttons, blocked); // the global menu in its place
            buttons |= frontend::padButtons(buttons, lx != 0.0f || ly != 0.0f || rx != 0.0f || ry != 0.0f, blocked);

            // the mouse camera, on top of the right stick: worked out once per game frame (the game reads the pad three
            // times a frame; the frame's other reads repeat the deflection)
            const auto now = ps2x::hostNow();
            const float dt = g_mouse.last.time_since_epoch().count() ? std::chrono::duration<float>(now - g_mouse.last).count() : 0.0f;
            const uint32_t frame = g_rdram ? rd32(kFrameCounter) : 0;
            if (freeCamera)
                g_mouse = {};
            else if (frame != g_mouse.frame || dt >= 0.25f || dt == 0.0f)
            {
                g_mouse.last = now;
                g_mouse.frame = frame;
                float dx = 0.0f, dy = 0.0f;
                takeMouseMotion(dx, dy);
                if (!physical)
                {
                    dx = dy = 0.0f;
                    g_mouse.smoother.clear();
                }
                else
                {
                    g_mouse.smoother.step(dx, dy, dt > 0.0f ? dt * 1000.0f : 8.33f, g_mouseSmoothOn, g_mouseSmoothMs);
                }
                {
                    std::lock_guard<std::mutex> lock(g_injectedMutex);
                    dx += g_injectedX;
                    dy += g_injectedY;
                    g_injectedX = g_injectedY = 0.0f;
                }
                // A hand on the mouse moves it intentionally (gentle glide or fast flick)
                g_mouse.moved = std::fabs(dx) + std::fabs(dy);
                keysUsed = keysUsed || g_mouse.moved >= 6.0f;
                const bool on = m.mouseCamera && !blocked;
                // up (+) for a mouse moved forward (SDL: y grows downwards); the game looks up for a stick pulled
                // back (y > 0)
                const float up = -dy * (m.mouseInvertY ? -1.0f : 1.0f);
                g_mouse.x = g_mouse.y = 0.0f;
                const uint32_t cam = kTheCamera + 0x70u + g_rdram[kTheCamera + 0x50u] * 0x270u; // the active CCam
                const uint32_t mode = rd32(cam) & 0xFFFFu;
                float fov = rdf(cam + 0x134);
                fov = fov >= 1.0f && fov <= 130.0f ? fov : 70.0f;

                // free aim (game/vcs_aim.h): the target button with a gun - R1 (its keys or mouse button) when Keyboard >
                // Free aim is on, the gamepad's R1 when Gamepad > Free aim is; with the keyboard / mouse also a shot
                // from the hip (Circle), held a moment after it so a burst stays one aim
                g_mouse.aim = {};
                if (m.freeAimMouse || m.freeAimPad || aim::aiming())
                {
                    // controls.aim_mode == Toggle: press target button once to toggle aim on/off (auto-clears off-foot/paused/no-gun).
                    const bool keyR1Edge = keyR1 && !g_mouse.aimToggleWas;
                    g_mouse.aimToggleWas = keyR1;
                    if (!m.aimToggle || !m.freeAimMouse || blocked || game.paused || !game.onFoot || !aim::gunInHand())
                        g_mouse.aimToggled = false;
                    else if (keyR1Edge)
                        g_mouse.aimToggled = !g_mouse.aimToggled;
                    const bool effectiveKeyR1 = m.aimToggle ? g_mouse.aimToggled : keyR1;

                    // the hold is for shots from the hip only: letting go of the target button ends the aim at once
                    if (effectiveKeyR1 || g_mouse.aimHeld)
                        g_mouse.hipUntil = {};
                    else if (m.freeAimMouse && keyCircle && aim::gunInHand())
                        g_mouse.hipUntil = now + std::chrono::milliseconds(600);
                    g_mouse.aimHeld = effectiveKeyR1;
                    const bool mouseWant = m.freeAimMouse && (effectiveKeyR1 || now < g_mouse.hipUntil);
                    const bool padWant = m.freeAimPad && padR1;
                    aim::Input in;
                    in.want = !blocked && (mouseWant || padWant);
                    in.on = m.freeAimMouse || m.freeAimPad;
                    in.assist = m.aimAssist && padWant && !mouseWant;
                    if (!blocked)
                    {
                        // zoomed views turn slower for the same hand movement
                        const float look = m.mouseLook * fov / 70.0f;
                        in.turn = -dx * look;
                        in.tilt = up * look;
                        // the stick on a curve (fine aim near the centre), left / up +
                        in.turnRate = -padRx * std::fabs(padRx);
                        in.tiltRate = -padRy * std::fabs(padRy);
                    }
                    g_mouse.aim = aim::update(in);
                }

                if (g_mouse.aim.camera)
                {
                    // free aim turns the camera itself (aim::update)
                }
                else if (on && scopeMode(mode) && !game.driving)
                {
                    // the scopes and first-person weapon views turn by the mouse itself, as the follow camera's heading:
                    // their update adds the stick's speed to +0x78 / +0x7C and keeps them in its limits
                    // (FUN_00297cb8); zoomed in they turn slower. Attached to a vehicle (+0x858: a gun in a helicopter's
                    // door) the heading is the turn from the side he faces, signed and kept within the attachment's
                    // limit: wrapped into 0..2 pi, a turn right of the middle became the limit on the left
                    const float look = m.mouseLook * fov / 70.0f;
                    const float turn = -dx * look;
                    float beta = std::fmod(rdf(cam + 0x7C) + turn, 6.2831855f);
                    if (rd32(rd32(kPlayerPed) + 0x858))
                        beta = std::clamp(rdf(cam + 0x7C) + turn, -3.1415926f, 3.1415926f);
                    else if (beta < 0.0f)
                        beta += 6.2831855f;
                    wrf(cam + 0x7C, beta);
                    wrf(cam + 0x78, rdf(cam + 0x78) + up * look);
                }
                else if (on && game.footCamera)
                {
                    // heading: right turns clockwise (the angle falls), kept in 0..2 pi as the game keeps it. The camera
                    // eases its heading back toward where it stands (its source points, +0x220 / +0x230, placed around
                    // the player from the heading at the end of each update), so those turn with it.
                    const float turn = -dx * m.mouseLook;
                    if (turn != 0.0f)
                    {
                        float beta = std::fmod(rdf(kCam + 0x7C) + turn, 6.2831855f);
                        wrf(kCam + 0x7C, beta < 0.0f ? beta + 6.2831855f : beta);
                        const uint32_t ped = rd32(kPlayerPed);
                        const float px = rdf(ped + 0x30), py = rdf(ped + 0x34), c = std::cos(turn), s = std::sin(turn);
                        for (uint32_t at : {kCam + 0x220u, kCam + 0x230u})
                        {
                            const float ox = rdf(at) - px, oy = rdf(at + 4) - py;
                            wrf(at, px + ox * c - oy * s);
                            wrf(at + 4, py + ox * s + oy * c);
                        }
                    }
                    // pitch (up +), as the heading: the camera eases it toward the pitch its source points stand at, seen
                    // from the target point (+0x1A0, which it placed them around), so those turn up / down about it by
                    // the same angle. Through the stick it was capped at the stick's top speed (0.03 a step) and then
                    // eased (20% of the gap a step), slower than the heading. Kept in the game's limits.
                    const uint32_t indoors = rd32(kCamIndoors);
                    const uint32_t table = kCamTable + (indoors != 0 && indoors != 4 ? 0x3Cu : 0u);
                    const float alpha = rdf(kCam + 0x78);
                    const float tilt = std::clamp(alpha + up * m.mouseLook, -rdf(table + 0x38), rdf(table + 0x34)) - alpha;
                    if (tilt != 0.0f)
                    {
                        wrf(kCam + 0x78, alpha + tilt);
                        const float tx = rdf(kCam + 0x1A0), ty = rdf(kCam + 0x1A4), tz = rdf(kCam + 0x1A8);
                        for (uint32_t at : {kCam + 0x220u, kCam + 0x230u})
                        {
                            const float ox = rdf(at) - tx, oy = rdf(at + 4) - ty, oz = rdf(at + 8) - tz;
                            const float h = std::sqrt(ox * ox + oy * oy), d = std::sqrt(h * h + oz * oz);
                            if (h < 1e-4f)
                                continue;
                            // looking up is a source point below the target
                            const float e = std::clamp(std::atan2(-oz, h) + tilt, -1.55f, 1.55f);
                            const float k = d * std::cos(e) / h;
                            wrf(at, tx + ox * k);
                            wrf(at + 4, ty + oy * k);
                            wrf(at + 8, tz - d * std::sin(e));
                        }
                    }
                    // Walls. The camera's update pulls the camera in toward the player at a wall only while its stick
                    // turns the camera; with the stick at rest it puts the camera at its full distance, inside the
                    // wall, and then keeps the last place that fitted. So a mouse's turn toward a building left the
                    // camera standing at the wall's edge while its heading turned on behind the wall (the user's
                    // report). While the mouse turns it, and a moment after (so a slow hand's frames without a count
                    // are not the game's own turn away from a wall), the update is told to take the stick's path.
                    // VCS_FOOT_WALL=0: as before.
                    static const bool wallFix = [] {
                        const char *e = std::getenv("VCS_FOOT_WALL");
                        return !(e && e[0] == '0');
                    }();
                    const uint32_t clock = rd32(kGameClock);
                    if (turn != 0.0f || tilt != 0.0f)
                    {
                        g_mouse.footTurn = true;
                        g_mouse.footTurned = clock;
                    }
                    else if (clock - g_mouse.footTurned > kWallTailMs)
                        g_mouse.footTurn = false;
                    if (wallFix && g_mouse.footTurn && rd32(kCamWallSkip) == 0)
                        wr32(kCamWallSkip, 1);
                }
                else if (on && game.driving && carcam::turns(mode))
                {
                    // the camera behind a vehicle turns by the mouse itself and stays where it is put while the mouse
                    // moves, then goes back behind the car (game/vcs_carcam.h)
                    if (!game.paused)
                        carcam::mouse(-dx * m.carLook, up * m.carLook);
                }
                else
                {
                    if (on && dt > 0.0f && dt < 0.25f)
                    {
                        // the mouse's speed as the game's stick value, past its dead third
                        g_mouse.x = stickTarget(dx / dt * m.mouseScale);
                        g_mouse.y = stickTarget(up / dt * m.mouseScale);
                    }
                }

                // the wheel (Keyboard > Mouse wheel): a notch is one weapon change on foot (R2 next, L2 previous: one
                // press a frame, so the game sees each), or a zoom step in a scope that zooms. Not while a binding uses
                // the wheel, nor while aiming (L2 / R2 change the lock-on's target there).
                const uint16_t pressedLast = g_mouse.wheelButton;
                g_mouse.wheelButton = 0;
                bool notch[2] = {};
                for (int w = 0; w < 2; ++w)
                {
                    const int key = w ? KEY_WHEEL_DOWN : KEY_WHEEL_UP;
                    const bool down = !blocked && ps2control::keyDown(key) && !frontend::ownsKey(key);
                    notch[w] = down && !g_mouse.wheelWas[w];
                    g_mouse.wheelWas[w] = down;
                }
                bool wheelBound = false;
                for (size_t i = 0; i < kControlCount; ++i)
                    for (int k : m.keys[i])
                        wheelBound = wheelBound || k == KEY_WHEEL_UP || k == KEY_WHEEL_DOWN;
                // GTA V's buttons (pad.v_layout): while driving the D-pad's left / right is the previous / next station,
                // a press each - the wheel's notch up / down below (the wheel's own notches only when the wheel is on)
                const bool padRadioOn = m.vLayout && game.driving && !game.remote && gameplayPad;
                if (padRadioOn && (!m.mouseWheel || wheelBound))
                    notch[0] = notch[1] = false;
                for (int w = 0; w < 2; ++w)
                {
                    const bool down = padRadioOn && !blocked && padButton(w ? GAMEPAD_DPAD_RIGHT : GAMEPAD_DPAD_LEFT);
                    notch[w] = notch[w] || (down && !g_mouse.padRadioWas[w]);
                    g_mouse.padRadioWas[w] = down;
                }
                // Steps back on the radio waiting for the game (below): it counts the L1 presses and adds them to the
                // vehicle's station 30 frames after the last one. Past that, a station still where it was put means the
                // presses were not taken (an announcement is on, the vehicle has no radio): it goes back to what it
                // was, so a notch then does nothing, as L1 itself.
                if (g_mouse.radioVehicle)
                {
                    const uint32_t ped = rd32(kPlayerPed);
                    const uint32_t at = (g_mouse.radioVehicle + kVehicleRadio) & kRamMask;
                    if (!ped || rd32(ped + kPedVehicle) != g_mouse.radioVehicle)
                        g_mouse.radioVehicle = 0;
                    else if (++g_mouse.radioFrames >= kRadioRetuneFrames)
                    {
                        if (g_rdram[at] == g_mouse.radioSet)
                            g_rdram[at] = g_mouse.radioWas;
                        g_mouse.radioVehicle = 0;
                    }
                }
                if (((!m.mouseWheel || wheelBound) && !padRadioOn) || g_mouse.aim.camera || aim::aiming())
                    g_mouse.wheelSteps = 0;
                else if (game.driving && !game.remote)
                {
                    // the radio (GitHub issue 90): a notch down is the next station - the game's own L1 - and a notch up
                    // the one before. The game only steps forwards: each L1 clicks and counts, and 30 frames after the
                    // last one the count is added to the vehicle's station (+0x2BA: 0..8 the stations, 9 off, then 0
                    // again) and the radio retunes - the name, the stream. So a step back puts the station two back
                    // and presses L1: one forward from there. One press, a frame up, then the next.
                    g_mouse.wheelSteps = game.paused ? 0 : std::clamp(g_mouse.wheelSteps + (notch[1] ? 1 : 0) - (notch[0] ? 1 : 0), -3, 3);
                    if (g_mouse.wheelSteps && !pressedLast)
                    {
                        const uint32_t vehicle = rd32(rd32(kPlayerPed) + kPedVehicle);
                        if (!vehicle)
                        {
                            g_mouse.wheelSteps = 0;
                        }
                        else
                        {
                            const uint32_t at = (vehicle + kVehicleRadio) & kRamMask;
                            // (a vehicle whose station is none of these has no radio to step back: the plain L1)
                            if (g_mouse.wheelSteps < 0 && g_rdram[at] < kRadioPositions)
                            {
                                if (g_mouse.radioVehicle != vehicle || g_rdram[at] != g_mouse.radioSet)
                                    g_mouse.radioWas = g_rdram[at]; // the first step back since the game last retuned
                                g_mouse.radioVehicle = vehicle;
                                g_mouse.radioSet = static_cast<uint8_t>((g_rdram[at] + kRadioPositions - 2u) % kRadioPositions);
                                g_rdram[at] = g_mouse.radioSet;
                            }
                            g_mouse.radioFrames = 0; // any press starts the game's 30 frames again
                            g_mouse.wheelButton = kL1;
                            g_mouse.wheelSteps += g_mouse.wheelSteps > 0 ? -1 : 1;
                        }
                    }
                }
                else if (zoomMode(mode))
                {
                    // the zoom the scope eases its FOV toward (0x487E2C, FUN_00297cb8), in the game's own limits: 70
                    // down to 15 (4.8 for the camera)
                    const float zoomed = rdf(kScopeZoom) * (notch[0] ? 0.8f : 1.0f) * (notch[1] ? 1.25f : 1.0f);
                    wrf(kScopeZoom, std::clamp(zoomed, mode == 46 ? 4.8f : 15.0f, 70.0f));
                    g_mouse.wheelSteps = 0;
                }
                else if (mode == kCamModeFollowPed)
                {
                    g_mouse.wheelSteps = std::clamp(g_mouse.wheelSteps + (notch[1] ? 1 : 0) - (notch[0] ? 1 : 0), -3, 3);
                    // a press, then a frame up before the next one
                    if (g_mouse.wheelSteps && !pressedLast)
                    {
                        g_mouse.wheelButton = g_mouse.wheelSteps > 0 ? kR2 : kL2;
                        g_mouse.wheelSteps += g_mouse.wheelSteps > 0 ? -1 : 1;
                    }
                }
                else
                    g_mouse.wheelSteps = 0;
            }
            // the right stick (the gamepad's, or the camera keys) on the camera behind a vehicle hands it back to the
            // game at once, should the mouse have held it a moment before (game/vcs_carcam.h)
            if (rx != 0.0f || ry != 0.0f)
            {
                if (game.driving)
                    carcam::stickMoved();
                else
                    footcam::stickMoved();
            }
            rx += g_mouse.x;
            ry += g_mouse.y;
            buttons |= g_mouse.wheelButton;
            // crouching (game/vcs_crouch.h); locked on, L3 stays the game's own way into its free aim
            crouch::setHeld(gameplayPad && game.onFoot && (buttons & kL3) && (g_mouse.aim.own || !(buttons & kR1)));
            if (g_mouse.aim.own)
            {
                // free aim has the target button (R1 + L3 to enter the game's free aim, then R1 held; R1 up while the
                // button is held after the gun ran dry) and, aiming, the camera
                buttons = static_cast<uint16_t>((buttons & ~(kR1 | kL3)) | (g_mouse.aim.r1 ? kR1 : 0) | (g_mouse.aim.l3 ? kL3 : 0));
                if (g_mouse.aim.camera)
                    rx = ry = 0.0f;
            }
            else if (g_mouse.aim.camera)
            {
                // the game's own free aim in a car (aim::update): the mouse / right stick turn it, not the left stick
                rx = ry = 0.0f;
                if (g_mouse.aim.leftStick)
                    lx = ly = 0.0f;
                // the right thumb is on the stick: the gamepad's R1 fires there (the user's ask), and is not R1 then
                if (g_mouse.aim.padR1Fires && padR1)
                    buttons = static_cast<uint16_t>((buttons & ~(keyR1 ? 0 : kR1)) | kCircle);
            }

            // "Driving with the triggers" (pad.trigger_drive): while the player drives, R2 accelerates (Cross) and L2
            // brakes / reverses (Square), so the adaptive triggers (game/vcs_dualsense.cpp) have something to resist;
            // look left / right (R2 / L2 on the PS2) move to the D-pad so nothing is lost.
            if (m.triggerDrive && game.driving && gameplayPad)
            {
                // Only clear the gamepad's own bits so keyboard bindings and the mouse wheel keep working.
                buttons &= static_cast<uint16_t>(~(padBits & ~(keyBits | g_mouse.wheelButton) & (kL2 | kR2 | kLeft | kRight)));
                // the triggers instead of the pad's Cross / Square (both accelerated: the player's report, 2026-11-12);
                // the keyboard's keep theirs
                buttons &= static_cast<uint16_t>(~(padBits & ~keyBits & (kCross | kSquare)));
                if (padAxis(AXIS_RIGHT_TRIGGER) > m.trigger)
                    buttons |= kCross;
                if (padAxis(AXIS_LEFT_TRIGGER) > m.trigger)
                    buttons |= kSquare;
                if (padButton(GAMEPAD_DPAD_RIGHT) && !m.vLayout) // (GTA V's buttons: the radio there, below)
                    buttons |= kR2; // look right
                if (padButton(GAMEPAD_DPAD_LEFT) && !m.vLayout)
                    buttons |= kL2; // look left
                // the D-pad's down looks behind (L2 + R2), with its left / right (the player's ask, 2026-11-12; GTA V's
                // buttons: the sub-mission there, below) - not on the forklift, whose forks it lowers (the player's
                // report, 2026-11-13: only up moved them)
                if (padButton(GAMEPAD_DPAD_DOWN) && !m.vLayout && !game.forks)
                    buttons = static_cast<uint16_t>((buttons & ~kDown) | kL2 | kR2);
            }

            // Getting in or out of a vehicle (neither on foot nor driving) with a trigger scheme on: the triggers held
            // (for the throttle to come, or still from a shot) are nothing - not a shot, not a weapon change (the
            // player's report, 2026-11-12: holding them while getting in fired the gun's trigger feel)
            if ((m.triggerShoot || m.triggerDrive) && !game.onFoot && !game.driving && gameplayPad)
                buttons &= static_cast<uint16_t>(~(padBits & ~keyBits & (kL2 | kR2)));

            // "Shoot with the triggers" (pad.trigger_shoot): on foot R2 fires (Circle), L2 aims (R1), and weapon
            // next / previous (R2 / L2 on the PS2) move to the D-pad - the modern GTA IV / V layout. On a vehicle it
            // does nothing (driving has its own trigger scheme).
            if (m.triggerShoot && game.onFoot && gameplayPad)
            {
                // Only clear the gamepad's own bits so keyboard bindings (L2/R2, D-pad) and the mouse wheel keep working.
                buttons &= static_cast<uint16_t>(~(padBits & ~(keyBits | g_mouse.wheelButton) & (kL2 | kR2 | kLeft | kRight)));
                // A gun fires as the trigger pushes through its adaptive wall (dualsense::firePoint: where it gives way,
                // 45-75% of the pull by the gun; it was 82%, past walls near the end: the player found them too late),
                // so the shot breaks on a firm press, not on first touch of the resistance. Fists / melee have no wall,
                // so they keep the light threshold.
                // GTA V's buttons: the pad's Circle is melee only - with a gun in hand R2 alone fires (both fired)
                if (m.vLayout && aim::firearmInHand())
                    buttons &= static_cast<uint16_t>(~(padBits & ~keyBits & kCircle));
                const float firePoint = aim::firearmInHand() ? dualsense::firePoint() : 0.0f;
                const float fireAt = firePoint > 0.0f ? firePoint : m.trigger;
                // (GTA V's buttons: R2 fires guns only - fists and melee weapons on Circle, below)
                if (padAxis(AXIS_RIGHT_TRIGGER) > fireAt && (!m.vLayout || aim::firearmInHand()))
                    buttons |= kCircle; // fire / attack
                if (padAxis(AXIS_LEFT_TRIGGER) > m.trigger)
                    buttons |= kR1; // aim / target
                if (padButton(GAMEPAD_DPAD_RIGHT))
                    buttons |= kR2; // next weapon
                if (padButton(GAMEPAD_DPAD_LEFT))
                    buttons |= kL2; // previous weapon
            }

            // "GTA V buttons" (pad.v_layout, an option, off by default): the touchpad changes the camera (Select); while
            // driving R3 looks behind (L2 + R2 on the PS2), the D-pad's left / right step the radio (the wheel's code
            // above), its down starts a sub-mission (R3 on the PS2: taxi, vigilante...); on foot R2 fires guns only
            // (above). L3 is the horn and R1 the handbrake already, as in GTA V. On the default bindings of those
            // buttons (the physical button is read here).
            if (m.vLayout && gameplayPad)
            {
                if (padButton(GAMEPAD_TOUCHPAD))
                    buttons |= kSelect;
                if (game.driving)
                {
                    buttons &= static_cast<uint16_t>(~(padBits & ~keyBits & (kR3 | kLeft | kRight | (game.forks ? 0 : kDown))));
                    if (padButton(GAMEPAD_RIGHT_STICK))
                        buttons |= kL2 | kR2; // look behind
                    if (padButton(GAMEPAD_DPAD_DOWN) && !game.forks) // (the forklift's: its forks, above)
                        buttons |= kR3; // sub-mission
                    // L1 / R1 look / aim left / right (L2 / R2 on the PS2: the drive-by's side; the right stick only
                    // turned the camera there - no free aim in a vehicle: the player's report, 2026-11-12). With the
                    // triggers driving, the pad's Cross is free and becomes the handbrake (R1 on the PS2); the pad's L1
                    // no longer steps the radio (the D-pad does). Not while the game's own free aim in a car has R1.
                    if (m.triggerDrive && !g_mouse.aim.camera)
                    {
                        buttons &= static_cast<uint16_t>(~(padBits & ~keyBits & (kL1 | kR1)));
                        if (padButton(GAMEPAD_LEFT_SHOULDER))
                            buttons |= kL2; // look left
                        if (padButton(GAMEPAD_RIGHT_SHOULDER))
                            buttons |= kR2; // look right
                        if (padButton(GAMEPAD_SOUTH))
                            buttons |= kR1; // handbrake
                    }
                }
            }

            // the DualSense's trigger recoil on foot (game/vcs_dualsense.cpp): a gun in hand and the attack button down
            dualsense::onShooting(game.onFoot && (buttons & kCircle) != 0 && aim::firearmInHand());

            // the menu's keys and mouse buttons count too (Enter, Escape, clicks)
            if (!blocked)
                for (int k : {KEY_ENTER, KEY_KP_ENTER, KEY_ESCAPE, KEY_MOUSE_LEFT, KEY_MOUSE_RIGHT})
                    keysUsed = keysUsed || ps2control::keyDown(k);
            // Smooth or uncaptured mouse motion (pause menu, mouseCamera off, or gentle panning) switches prompts + camera to K&M
            const float uncapMoved = (!blocked && !mouseCaptured()) ? g_uncapturedMoved.exchange(0.0f, std::memory_order_relaxed) : 0.0f;
            const float frameMouse = g_mouse.moved + uncapMoved;
            if (frameMouse > 0.0f)
            {
                if (g_mouse.footMouseAt.time_since_epoch().count() && now - g_mouse.footMouseAt > std::chrono::milliseconds(400))
                    g_footMouse = 0.0f;
                g_mouse.footMouseAt = now;
                g_footMouse += frameMouse;
                if (frameMouse >= 6.0f || g_footMouse >= 8.0f)
                    keysUsed = true;
            }
            if (padUsed != keysUsed) // both at once: as it was
            {
                g_lastDevice.store(static_cast<int>(padUsed ? Device::Gamepad : Device::Keyboard), std::memory_order_relaxed);
                g_footKeyboard = keysUsed;
                g_footMouse = 0.0f;
            }
            g_mouse.moved = 0.0f;
            footcam::enable(m.mouseCamera && g_footKeyboard);

            // (not in a menu: saving and loading from ours press the game's own buttons through here)
            if (gameplayPad && executions::filterPad(buttons, kCircle, g_mouse.aim.own || (buttons & kR1), kStart))
                lx = ly = rx = ry = 0.0f;
            if (gameplayPad && game.onFoot && crouch::rolling())
                buttons &= static_cast<uint16_t>(~kCircle);
            const uint16_t word = static_cast<uint16_t>(~buttons);
            data[2] = static_cast<uint8_t>(word & 0xFF);
            data[3] = static_cast<uint8_t>(word >> 8);
            data[4] = toByte(rx);
            data[5] = toByte(ry);
            data[6] = toByte(lx);
            data[7] = toByte(ly);
            // [vcs][sa] Analog trigger pressure (0..255) into DualShock 2 pressure bytes data[8..19], signalled via
            // data[20] = 1 (read by Pad.cpp). Digital keys/buttons leave their slot 0 so Pad.cpp emits 0xFF.
            // VCS_PAD_PRESSURE=0 disables.
            if (g_padPressure && !blocked && padConnected(physical))
            {
                auto toPressure = [](float v) -> uint8_t {
                    const long p = std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f);
                    return static_cast<uint8_t>(std::clamp<long>(p, 1L, 255L));
                };
                auto pressIndex = [](uint16_t mask) -> int {
                    switch (mask)
                    {
                    case kRight: return 0;
                    case kLeft: return 1;
                    case kUp: return 2;
                    case kDown: return 3;
                    case kTriangle: return 4;
                    case kCircle: return 5;
                    case kCross: return 6;
                    case kSquare: return 7;
                    case kL1: return 8;
                    case kL2: return 9;
                    case kR1: return 10;
                    case kR2: return 11;
                    default: return -1;
                    }
                };
                const float lt = std::clamp(padAxis(AXIS_LEFT_TRIGGER), 0.0f, 1.0f);
                const float rt = std::clamp(padAxis(AXIS_RIGHT_TRIGGER), 0.0f, 1.0f);
                bool anyAnalog = false;
                auto applyAnalog = [&](uint16_t mask, float axis, float thresh) {
                    if ((buttons & mask) == 0u || (keyBits & mask) != 0u || axis <= thresh)
                        return;
                    const int idx = pressIndex(mask);
                    if (idx >= 0)
                    {
                        data[8 + idx] = std::max(data[8 + idx], toPressure(axis));
                        anyAnalog = true;
                    }
                };
                if (m.triggerDrive && game.driving && gameplayPad)
                {
                    applyAnalog(kCross, rt, m.trigger);
                    applyAnalog(kSquare, lt, m.trigger);
                }
                else if (m.triggerShoot && game.onFoot && gameplayPad)
                {
                    const float firePoint = aim::firearmInHand() ? dualsense::firePoint() : 0.0f;
                    const float fireAt = firePoint > 0.0f ? firePoint : m.trigger;
                    if (!m.vLayout || aim::firearmInHand())
                        applyAnalog(kCircle, rt, fireAt);
                    applyAnalog(kR1, lt, m.trigger);
                }
                else
                {
                    for (size_t i = 0; i < kControlCount; ++i)
                    {
                        if (kControls[i].target != Target::Button || kControls[i].driving)
                            continue;
                        if (m.pad[i] == kPadLT)
                            applyAnalog(kControls[i].mask, lt, m.trigger);
                        else if (m.pad[i] == kPadRT)
                            applyAnalog(kControls[i].mask, rt, m.trigger);
                    }
                }
                if (anyAnalog)
                    data[20] = 1u;
            }
            auto effectivePress = [&](uint16_t mask, int idx) -> uint8_t {
                if ((buttons & mask) == 0u)
                    return 0u;
                return (data[20] != 0u && data[8 + idx] != 0u) ? data[8 + idx] : 0xFFu;
            };
            const uint32_t pressPack = static_cast<uint32_t>(effectivePress(kCross, 6)) |
                                       (static_cast<uint32_t>(effectivePress(kSquare, 7)) << 8) |
                                       (static_cast<uint32_t>(effectivePress(kL2, 9)) << 16) |
                                       (static_cast<uint32_t>(effectivePress(kR2, 11)) << 24);
            g_lastPressure.store(pressPack, std::memory_order_relaxed);
            g_reads.fetch_add(1, std::memory_order_relaxed);
            g_lastReport.store(static_cast<uint64_t>(word) | static_cast<uint64_t>(data[4]) << 16 | static_cast<uint64_t>(data[5]) << 24 |
                                   static_cast<uint64_t>(data[6]) << 32 | static_cast<uint64_t>(data[7]) << 40,
                               std::memory_order_relaxed);
            return true;
        }

        // The game's motors: the small one is on / off (the fast, high-frequency motor of a modern gamepad), the large
        // one 0..255 (the slow one).
        void actuators(uint8_t small, uint8_t large)
        {
            float strength = 1.0f;
            {
                std::lock_guard<std::mutex> lock(g_mapMutex);
                strength = g_map.vibration;
            }
            static bool logged = false;
            if ((small || large) && !logged)
            {
                logged = true;
                std::fprintf(stderr, "[input] the game vibrates the pad (small %u, large %u)\n", small, large);
            }
            if (!ps2control::physicalInputOn())
                strength = 0.0f;
            // The game only ever drives the large (slow) motor (game-internals.md 12a), so a modern pad shaken on its
            // low-frequency actuator alone feels flat. Give the fast actuator a share of the same level too, for a
            // fuller, punchier rumble (crashes, explosions), and the full fast motor on the rare small-motor ask.
            const float lo = std::min(1.0f, large / 255.0f * strength);
            const float hi = small ? std::min(1.0f, strength) : std::min(1.0f, large / 255.0f * strength * 0.5f);
            gamepadRumble(lo, hi);
            // the same rumble intent drives the DualSense's trigger buzz (game/vcs_dualsense.h)
            dualsense::onActuators(small, large);
        }

        // Gamepad sources, labelled for both Xbox and PlayStation pads.
        std::vector<settings::Choice> padChoices()
        {
            return {{"A / Cross", GAMEPAD_SOUTH},
                    {"B / Circle", GAMEPAD_EAST},
                    {"X / Square", GAMEPAD_WEST},
                    {"Y / Triangle", GAMEPAD_NORTH},
                    {"LB / L1", GAMEPAD_LEFT_SHOULDER},
                    {"RB / R1", GAMEPAD_RIGHT_SHOULDER},
                    {"LT / L2", kPadLT},
                    {"RT / R2", kPadRT},
                    {"Left stick click", GAMEPAD_LEFT_STICK},
                    {"Right stick click", GAMEPAD_RIGHT_STICK},
                    {"Start / Options", GAMEPAD_START},
                    {"Back / View / Share", GAMEPAD_BACK},
                    {"D-pad up", GAMEPAD_DPAD_UP},
                    {"D-pad down", GAMEPAD_DPAD_DOWN},
                    {"D-pad left", GAMEPAD_DPAD_LEFT},
                    {"D-pad right", GAMEPAD_DPAD_RIGHT},
                    {"Touchpad", GAMEPAD_TOUCHPAD},
                    {"None", kPadNone}};
        }
    }

    void registerSettings()
    {
        using settings::Type;
        settings::Spec s;
        auto onChange = [](int) { rebuild(); };
        const std::string kKeys = "Keyboard", kPad = "Gamepad";

        auto keyPreset = [](bool classic) {
            for (const Control &c : kControls)
            {
                int key1 = c.key1, key2 = c.key2;
                if (classic)
                    for (const ClassicKeys &k : kClassicKeys)
                        if (std::string(k.id) == c.id)
                            key1 = k.key1, key2 = k.key2;
                settings::set(keyId(c, 0), key1);
                settings::set(keyId(c, 1), key2);
            }
        };
        for (const bool classic : {false, true})
        {
            s = {};
            s.key = classic ? "keys.preset_ps2" : "keys.preset_pc";
            s.page = kKeys;
            s.section = "Presets";
            s.label = classic ? "PS2 buttons" : "PC (GTA III / VC / SA / IV)";
            s.help = classic ? "One key for each PS2 button, the same on foot and in a vehicle: Q L1, E R1, 1 / 3 L2 / R2, C / V L3 / R3."
                             : "The keys of a PC GTA (the default). On foot Q / E change weapon, C crouches, the middle button looks behind. In a "
                               "vehicle Q / E look left / right, R changes the radio, H is the horn, Tab starts taxi and vigilante missions, the "
                               "arrows lean.";
            s.type = Type::Action;
            s.button = "Use this scheme";
            s.onChange = [keyPreset, classic](int) { keyPreset(classic); };
            settings::add(s);
        }

        for (const Control &c : kControls)
        {
            if (std::string(c.section) == "Buttons" && std::string(c.id) == "cross")
            {
                // the mouse settings sit between the camera keys and the buttons
                s = {};
                s.key = "mouse.camera";
                s.page = kKeys;
                s.section = "Mouse";
                s.label = "Mouse camera";
                s.help = "Moving the mouse turns the camera, and the mouse is held in the window while you play (free again "
                         "in the menus and when the window is in the background). On foot it turns the camera itself, as "
                         "in a PC game, and behind a car too (it goes back behind the car after Car camera return); in other "
                         "vehicle cameras and locked on it moves the right stick. Off: the mouse only clicks.";
                s.type = Type::Toggle;
                s.defaultValue = 1;
                s.onChange = onChange;
                settings::add(s);

                s = {};
                s.key = "mouse.sensitivity";
                s.page = kKeys;
                s.section = "Mouse";
                s.label = "Mouse sensitivity";
                s.help = "How far the camera turns for a mouse movement (100%: 400 counts, half an inch at 800 DPI, turn the "
                         "camera on foot a radian). Looking up / down and the cameras the stick turns have a top speed "
                         "(the stick's), so very fast flicks there turn no faster.";
                s.type = Type::Integer;
                s.min = 10;
                s.max = 400;
                s.format = "%d%%";
                s.defaultValue = 100;
                s.onChange = onChange;
                settings::add(s);

                s = {};
                s.key = "mouse.car_sensitivity";
                s.page = kKeys;
                s.section = "Mouse";
                s.label = "Car camera sensitivity";
                s.help = "How far the camera behind a car, bike or boat turns for a mouse movement, on top of Mouse "
                         "sensitivity (100%: as far as on foot).";
                s.type = Type::Integer;
                s.min = 10;
                s.max = 400;
                s.format = "%d%%";
                s.defaultValue = 100;
                s.onChange = onChange;
                settings::add(s);

                s = {};
                s.key = "mouse.car_return";
                s.page = kKeys;
                s.section = "Mouse";
                s.label = "Car camera return";
                s.help = "Behind a car, boat or bike the camera stays where the mouse puts it while the mouse moves; this "
                         "long after the mouse stops it eases back behind the vehicle (not while a fire truck sprays water). "
                         "Never: it stays until the game's own camera turns it (when driving on).";
                s.type = Type::Choice;
                s.choices = {{"0.5 s", 5}, {"1 s", 10}, {"1.5 s", 15}, {"2 s", 20}, {"3 s", 30}, {"5 s", 50}, {"Never", -1}};
                s.defaultValue = 15;
                s.onChange = [](int v) { carcam::setReturnDelay(v < 0 ? -1.0f : v / 10.0f); };
                settings::add(s);

                s = {};
                s.key = "mouse.invert_y";
                s.page = kKeys;
                s.section = "Mouse";
                s.label = "Invert mouse up / down";
                s.help = "Moving the mouse forward looks down instead of up.";
                s.type = Type::Toggle;
                s.defaultValue = 0;
                s.onChange = onChange;
                settings::add(s);

                s = {};
                s.key = "mouse.free_aim";
                s.page = kKeys;
                s.section = "Mouse";
                s.label = "Free aim";
                s.help = "With a gun, the target button (right mouse button) aims where the mouse points, with the "
                         "game's aiming circle, instead of locking on; shots go through the circle. You move while aiming "
                         "as you do locked on with that gun. Fists, melee and scoped weapons lock on as on the PS2.";
                s.type = Type::Toggle;
                s.defaultValue = 1;
                s.onChange = onChange;
                settings::add(s);

                s = {};
                s.key = "mouse.wheel";
                s.page = kKeys;
                s.section = "Mouse";
                s.label = "Mouse wheel";
                s.help = "On foot the wheel changes weapon (down: next, up: previous); in a sniper scope, the camera and "
                         "binoculars it zooms; while you drive it changes the radio station (down: next, up: previous). "
                         "Off, or with the wheel bound to a control, it does only that.";
                s.type = Type::Toggle;
                s.defaultValue = 1;
                s.locked = [] {
                    for (size_t i = 0; i < kControlCount; ++i)
                        for (int slot = 0; slot < 2; ++slot)
                        {
                            const int k = settings::value(keyId(kControls[i], slot));
                            if (k == KEY_WHEEL_UP || k == KEY_WHEEL_DOWN)
                                return true;
                        }
                    return false;
                };
                s.lockedValue = 0;
                s.lockedNote = "Disabled because a keyboard binding uses Wheel up or Wheel down (right-click that binding to clear it).";
                s.onChange = onChange;
                settings::add(s);

                s = {};
                s.key = "mouse.recapture";
                s.page = kKeys;
                s.section = "Mouse";
                s.label = "Recapture mouse automatically";
                s.help = "Takes the mouse back automatically after Alt+Tab or closing a menu (when no mouse button is held). "
                         "Off: requires a left click each time.";
                s.type = Type::Toggle;
                s.defaultValue = 1;
                s.env = "VCS_MOUSE_RECAPTURE";
                settings::add(s);

                s = {};
                s.key = "controls.aim_mode";
                s.page = kKeys;
                s.section = "Mouse";
                s.label = "Aim mode";
                s.help = "Hold: aim while the target button is held (default). Toggle: click once to enter or leave free aim.";
                s.type = Type::Choice;
                s.choices = {{"Hold", 0}, {"Toggle", 1}};
                s.defaultValue = 0;
                s.env = "VCS_AIM_MODE";
                s.onChange = onChange;
                settings::add(s);

                s = {};
                s.key = "controls.steady_camera";
                s.page = kKeys;
                s.section = "Mouse";
                s.label = "Steady camera";
                s.help = "Reduces camera motion sickness by suppressing automatic follow-camera swing on foot and auto-return behind vehicles.";
                s.type = Type::Toggle;
                s.defaultValue = 0;
                s.env = "VCS_STEADY_CAMERA";
                s.onChange = [](int v) {
                    const bool on = v != 0;
                    footcam::setSteady(on);
                    carcam::setSteady(on);
                };
                settings::add(s);
            }

            s = {};
            s.key = keyId(c, 0);
            s.page = kKeys;
            s.section = c.section;
            s.label = c.label;
            for (const auto &[id, label] : {std::pair{"l2", "Previous weapon (L2)"}, {"r2", "Next weapon (R2)"}, {"l3", "Crouch (L3)"},
                                            {"r3", "Look behind (R3)"}, {"select", "Camera (Select)"}})
                if (std::string(id) == c.id)
                    s.label = label; // what it does on foot
            s.help = c.driving ? (c.target == Target::Stick
                                      ? "While you drive: the left stick in this direction (bikes lean, aircraft pitch). "
                                        "While you drive this key does nothing else."
                                      : std::string("While you drive: ") + c.label + ". While you drive this key does nothing "
                                                                                    "else; on foot it does what its on-foot "
                                                                                    "binding says.")
                 : c.target == Target::Walk
                     ? "While held, you walk instead of running (the left stick at a small tilt, as on the PS2)."
                 : c.target == Target::Stick ? "The PS2's analog stick in this direction, all the way."
                                             : std::string("Presses the PS2's ") + c.label + ".";
            s.type = Type::Key;
            s.optional = true;
            // the driving keys are a group of their own: they may share keys with the on-foot bindings
            s.group = c.driving ? "drive" : "keys";
            s.partner = keyId(c, 1);
            s.defaultValue = c.key1;
            s.onChange = onChange;
            settings::add(s);
            s.key = keyId(c, 1);
            s.partner.clear();
            s.hidden = true;
            s.defaultValue = c.key2;
            settings::add(s);

            if (c.target == Target::Walk)
            {
                s = {};
                s.key = "keys.walk_speed";
                s.page = kKeys;
                s.section = c.section;
                s.label = "Walking speed";
                s.help = "How far the left stick is tilted while Walk is held (the game walks below about half).";
                s.type = Type::Integer;
                s.min = 20;
                s.max = 80;
                s.format = "%d%%";
                s.defaultValue = 45;
                s.onChange = onChange;
                settings::add(s);
            }
        }

        // the menu keys, on the same page (their group keeps them apart from the bindings)
        s = {};
        s.key = "controls.menu_key";
        s.page = kKeys;
        s.section = "Menus";
        s.label = "Settings menu";
        s.help = "Opens and closes this menu. On a gamepad: press Back + Start together.";
        s.type = Type::Key;
        s.group = "keys";
        s.defaultValue = KEY_F2;
        settings::add(s);

        s = {};
        s.key = "controls.trainer_key";
        s.page = kKeys;
        s.section = "Menus";
        s.label = "Trainer menu";
        s.help = "Opens and closes the trainer (god mode, weapons, vehicles, teleports...). On a gamepad: press Back + RB "
                 "together.";
        s.type = Type::Key;
        s.group = "keys";
        s.defaultValue = KEY_F5;
        settings::add(s);

        s = {};
        s.key = "controls.global_menu_key";
        s.page = kKeys;
        s.section = "Menus";
        s.label = "Pause menu, second key";
        s.help = "Opens and closes the new pause menu, as Escape does. Its map, stats and save pages still open the game's own.";
        s.type = Type::Key;
        s.group = "keys";
        s.defaultValue = KEY_F1;
        settings::add(s);

        s = {};
        s.key = "controls.map_key";
        s.page = kKeys;
        s.section = "Menus";
        s.label = "Map";
        s.help = "Opens the new pause menu at its map.";
        s.type = Type::Key;
        s.group = "keys";
        s.defaultValue = KEY_M;
        settings::add(s);

        s = {};
        s.key = "controls.new_pause_menu";
        s.page = kKeys;
        s.section = "Menus";
        s.label = "New pause menu";
        s.help = "On: Escape (Start on a gamepad) opens the new pause menu. Off: it opens the game's own, as on the PS2.";
        s.type = Type::Toggle;
        s.defaultValue = 1;
        s.env = "VCS_NEW_PAUSE_MENU";
        s.onChange = [](int v) { frontend::setNewMenu(v != 0); };
        settings::add(s);

        s = {};
        s.key = "controls.freecam_key";
        s.page = kKeys;
        s.section = "Menus";
        s.label = "Free camera";
        s.help = "Turns the trainer's free camera on and off: fly with W / A / S / D, E and Q, the mouse; Shift faster, "
                 "Ctrl slower. On a gamepad: press Back + LB together.";
        s.type = Type::Key;
        s.group = "keys";
        s.defaultValue = KEY_F6;
        settings::add(s);

        s = {};
        s.key = "controls.screenshot_key";
        s.page = kKeys;
        s.section = "Menus";
        s.label = "Screenshot";
        s.help = "Saves what is on screen (menus and overlays included) as a PNG in the screenshots folder next to vcs.exe.";
        s.type = Type::Key;
        s.group = "keys";
        s.defaultValue = KEY_F8;
        settings::add(s);

        // ---- Gamepad ---------------------------------------------------------------------------------------------
        // Control presets: one click sets the driving / shooting scheme (the trigger options and gamepad free aim) to
        // match a GTA game. They only move those few settings; the button map, sticks and the rest stay as they are, so
        // "Custom" is simply whatever you set by hand afterwards.
        auto preset = [](int drive, int shoot, int freeAim, int aimAssist) {
            settings::set("pad.trigger_drive", drive);
            settings::set("pad.trigger_shoot", shoot);
            settings::set("pad.free_aim", freeAim);
            settings::set("pad.aim_assist", aimAssist);
        };
        struct Preset
        {
            const char *key, *label, *help;
            int drive, shoot, freeAim, aimAssist;
        };
        const Preset presets[] = {
            {"pad.preset_vcs", "Original (GTA III / VC / SA / VCS)",
             "The classic PS2 layout, shared by Grand Theft Auto III, Vice City, San Andreas and Vice City Stories: "
             "Cross accelerates and Square brakes, Circle fires and R1 locks on. The triggers look around in a car and "
             "change weapon on foot.",
             0, 0, 0, 1},
            {"pad.preset_modern", "Modern (GTA IV / GTA V)",
             "The modern layout: R2 accelerates / fires and L2 brakes / aims, with free aim on the right stick (with GTA V "
             "aim assist). Look around and change weapon move to the D-pad. Best with a DualSense's adaptive triggers.",
             1, 1, 1, 1},
        };
        for (const Preset &p : presets)
        {
            s = {};
            s.key = p.key;
            s.page = kPad;
            s.section = "Presets";
            s.label = p.label;
            s.help = p.help;
            s.type = Type::Action;
            s.button = "Use this scheme";
            s.onChange = [preset, p](int) { preset(p.drive, p.shoot, p.freeAim, p.aimAssist); };
            settings::add(s);
        }

        // Keeps vcs.ini's pad.preset synchronized with Launcher's preset dropdown without hiding individual toggles.
        s = {};
        s.key = "pad.preset";
        s.page = kPad;
        s.section = "Presets";
        s.label = "Control preset";
        s.type = Type::Integer;
        s.min = 0;
        s.max = 2;
        s.defaultValue = 1;
        s.hidden = true;
        s.read = [] {
            const int td = settings::value("pad.trigger_drive"), ts = settings::value("pad.trigger_shoot"),
                      fa = settings::value("pad.free_aim"), aa = settings::value("pad.aim_assist");
            if (td == 0 && ts == 0 && fa == 0)
                return 1;
            if (td == 1 && ts == 1 && fa == 1 && aa == 1)
                return 2;
            return 0;
        };
        settings::add(s);

        for (const Control &c : kControls)
        {
            if (c.target != Target::Button || c.driving)
                continue;
            s = {};
            s.key = padId(c);
            s.page = kPad;
            s.section = "Buttons";
            s.label = c.label;
            s.help = std::string("The gamepad button for the PS2's ") + c.label + ". Several PS2 buttons can share one.";
            s.type = Type::Choice;
            s.choices = padChoices();
            s.defaultValue = c.pad;
            s.onChange = onChange;
            settings::add(s);
        }

        struct Percent
        {
            const char *key, *label, *help;
            int min, max, def;
        };
        const Percent sticks[] = {
            {"pad.deadzone_left", "Left stick deadzone", "How far the left stick moves before it counts (worn sticks rest a "
                                                          "little off centre). The rest of its range still reaches full tilt.",
             0, 40, 12},
            {"pad.deadzone_right", "Right stick deadzone", "The same for the right stick (the camera).", 0, 40, 12},
            {"pad.camera_speed", "Camera speed", "How fast the right stick turns the camera (above 100% full speed comes before "
                                                 "full tilt).",
             10, 400, 100},
            {"pad.trigger", "Trigger press point", "How far LT / RT go down before they press (L2 / R2 are buttons on the PS2).",
             5, 95, 30},
        };
        for (const Percent &p : sticks)
        {
            s = {};
            s.key = p.key;
            s.page = kPad;
            s.section = "Sticks and triggers";
            s.label = p.label;
            s.help = p.help;
            s.type = Type::Integer;
            s.min = p.min;
            s.max = p.max;
            s.format = "%d%%";
            s.defaultValue = p.def;
            s.onChange = onChange;
            settings::add(s);
        }
        struct Flag
        {
            const char *key, *label, *help;
        };
        const Flag flags[] = {
            {"pad.swap_sticks", "Swap sticks", "Move with the right stick and turn the camera with the left (left-handed)."},
            {"pad.invert_x", "Invert camera left / right", "The right stick turns the camera the other way."},
            {"pad.invert_y", "Invert camera up / down", "Pushing the right stick up looks down."},
        };
        for (const Flag &f : flags)
        {
            s = {};
            s.key = f.key;
            s.page = kPad;
            s.section = "Sticks and triggers";
            s.label = f.label;
            s.help = f.help;
            s.type = Type::Toggle;
            s.onChange = onChange;
            settings::add(s);
        }

        s = {};
        s.key = "pad.trigger_drive";
        s.page = kPad;
        s.section = "Sticks and triggers";
        s.label = "Drive with the triggers";
        s.help = "An alternative driving scheme: while you drive, R2 accelerates and L2 brakes / reverses (instead of "
                 "Cross / Square), and look left / right move to the D-pad. Pairs with the DualSense's adaptive triggers "
                 "(below). Works on any pad with triggers; on foot the buttons are unchanged.";
        s.type = Type::Toggle;
        s.defaultValue = 0;
        s.onChange = [](int) { rebuild(); vcs::dualsense::refresh(); }; // (the trigger feel follows it)
        settings::add(s);

        s = {};
        s.key = "pad.trigger_shoot";
        s.page = kPad;
        s.section = "Sticks and triggers";
        s.label = "Shoot with the triggers";
        s.help = "An alternative on-foot scheme (GTA IV / V): R2 fires and L2 aims (instead of Circle / R1), and change "
                 "weapon moves to the D-pad. Pairs with the DualSense's weapon trigger feel (resistance and a break at "
                 "each shot). Works on any pad with triggers; while driving the buttons are unchanged.";
        s.type = Type::Toggle;
        s.defaultValue = 0;
        s.onChange = [](int) { rebuild(); vcs::dualsense::refresh(); }; // (the trigger feel follows it)
        settings::add(s);

        s = {};
        s.key = "pad.v_layout";
        s.page = kPad;
        s.section = "Sticks and triggers";
        s.label = "GTA V buttons";
        s.help = "More of GTA V's layout on a PlayStation pad: the touchpad changes the camera; while driving R3 looks "
                 "behind, the D-pad's left / right change the radio station (previous / next) and its down starts a "
                 "sub-mission (taxi, vigilante...); with Drive with the triggers, L1 / R1 look / aim left / right and "
                 "Cross is the handbrake; with Shoot with the triggers, R2 fires guns and Circle is melee only. Off: the "
                 "game's own buttons.";
        s.type = Type::Toggle;
        s.defaultValue = 0;
        s.onChange = onChange;
        settings::add(s);

        s = {};
        s.key = "pad.aim_assist";
        s.page = kPad;
        s.section = "Sticks and triggers";
        s.label = "Aim assist";
        s.help = "With Free aim on (below), the aim button first locks on to the nearest target, as the game's own aim "
                 "does; move the right stick and the aim goes free from there (GTA V's assisted aim). With no one to "
                 "lock on to it is free aim at once. Off: free aim only.";
        s.type = Type::Toggle;
        s.defaultValue = 1;
        s.onChange = onChange;
        settings::add(s);

        s = {};
        s.key = "pad.free_aim";
        s.page = kPad;
        s.section = "Sticks and triggers";
        s.label = "Free aim";
        s.help = "With a gun, R1's button (RB unless changed above; give R1 the LT to aim with the trigger) aims where "
                 "the right stick points, with the game's aiming circle, instead of locking on (Aim assist above locks on "
                 "first).";
        s.type = Type::Toggle;
        s.defaultValue = 0;
        s.onChange = onChange;
        settings::add(s);

        s = {};
        s.key = "pad.vibration";
        s.page = kPad;
        s.section = "Vibration";
        s.label = "Vibration";
        s.help = "The DualShock 2's rumble on your gamepad when the game asks for it (crashes, gunfire, rough ground): as "
                 "strong as on the PS2 at 100%, weaker or stronger; 0% is off.";
        s.type = Type::Integer;
        s.min = 0;
        s.max = 200;
        s.format = "%d%%";
        s.defaultValue = 100;
        s.onChange = onChange;
        settings::add(s);
    }

    void install(PS2Runtime &runtime)
    {
        g_rdram = runtime.memory().getRDRAM();
        g_enabled = vcs_env::defaultOn("VCS_INPUT_MAP");
        g_diagWalk = vcs_env::defaultOn("VCS_DIAG_WALK");
        g_padPressure = vcs_env::defaultOn("VCS_PAD_PRESSURE");
        g_mouseSmoothOn = vcs_env::defaultOn("VCS_MOUSE_SMOOTH");
        if (const auto ms = vcs_env::optDouble("VCS_MOUSE_SMOOTH_MS"); ms && std::isfinite(*ms))
            g_mouseSmoothMs = std::clamp(static_cast<float>(*ms), 0.0f, 50.0f);
        if (!g_diagWalk)
            std::fprintf(stderr, "[input] diagonal left-stick compensation off (VCS_DIAG_WALK=0)\n");
        if (!g_padPressure)
            std::fprintf(stderr, "[input] analog trigger pressure off (VCS_PAD_PRESSURE=0)\n");
        if (!g_mouseSmoothOn)
            std::fprintf(stderr, "[input] mouse smoothing off (VCS_MOUSE_SMOOTH=0)\n");
        rebuild();
        if (g_enabled)
            PSPadBackend::setReader(&readPad);
        PSPadBackend::setActuatorSink(&actuators);
        std::fprintf(stderr, "[input] %s\n", g_enabled ? "player bindings" : "built-in mapping (VCS_INPUT_MAP=0)");
        // padstate -> ok buttons=<pressed, hex> rx= ry= lx= ly= reads= (the last report the bindings made, the reads so
        // far; tools/controls_check.py)
        ps2control::addCommand("padstate", [](const std::string &, ps2control::Reply reply) {
            const uint64_t r = g_lastReport.load(std::memory_order_relaxed);
            const uint32_t p = g_lastPressure.load(std::memory_order_relaxed);
            char text[192];
            std::snprintf(text, sizeof(text),
                          "ok buttons=%04x rx=%u ry=%u lx=%u ly=%u reads=%u pcross=%u psquare=%u pl2=%u pr2=%u",
                          static_cast<unsigned>(~r & 0xFFFF), static_cast<unsigned>(r >> 16 & 0xFF),
                          static_cast<unsigned>(r >> 24 & 0xFF), static_cast<unsigned>(r >> 32 & 0xFF),
                          static_cast<unsigned>(r >> 40 & 0xFF), g_reads.load(std::memory_order_relaxed),
                          static_cast<unsigned>(p & 0xFFu), static_cast<unsigned>((p >> 8) & 0xFFu),
                          static_cast<unsigned>((p >> 16) & 0xFFu), static_cast<unsigned>((p >> 24) & 0xFFu));
            reply(text);
        });
        // mouse <dx> <dy> -> ok: mouse motion (counts; y grows downwards) for the next pad read, physical input or not
        // (the mouse camera's checks in tools/controls_check.py)
        ps2control::addCommand("mouse", [](const std::string &args, ps2control::Reply reply) {
            float dx = 0.0f, dy = 0.0f;
            if (std::sscanf(args.c_str(), "%f %f", &dx, &dy) != 2)
                return reply("error usage: mouse <dx> <dy>");
            std::lock_guard<std::mutex> lock(g_injectedMutex);
            g_injectedX += dx;
            g_injectedY += dy;
            reply("ok");
        });
        // gamepad on|off | gamepad <a b x y lb rb back start ls rs up down left right> <0|1> | gamepad <lx ly rx ry lt rt>
        // <value> -> ok: a gamepad set from here in place of the real one while on (free aim's checks in
        // tools/controls_check.py; sticks -1..1, down / right +)
        ps2control::addCommand("gamepad", [](const std::string &args, ps2control::Reply reply) {
            static const char *const kButtons[GAMEPAD_BUTTON_COUNT] = {"a",  "b",  "x",  "y",    "back",  "start",   "ls",
                                                                       "rs", "lb", "rb", "up",   "down",  "left",    "right",
                                                                       "touchpad"};
            static const char *const kAxes[AXIS_COUNT] = {"lx", "ly", "rx", "ry", "lt", "rt"};
            char name[16] = {};
            float value = 0.0f;
            const int n = std::sscanf(args.c_str(), "%15s %f", name, &value);
            std::lock_guard<std::mutex> lock(g_injectedPadMutex);
            if (n == 1 && (std::strcmp(name, "on") == 0 || std::strcmp(name, "off") == 0))
            {
                g_injectedPad = {};
                g_injectedPad.on = name[1] == 'n';
                return reply("ok");
            }
            for (int b = 0; n == 2 && b < GAMEPAD_BUTTON_COUNT; ++b)
                if (std::strcmp(name, kButtons[b]) == 0)
                {
                    g_injectedPad.buttons[b] = value != 0.0f;
                    return reply("ok");
                }
            for (int a = 0; n == 2 && a < AXIS_COUNT; ++a)
                if (std::strcmp(name, kAxes[a]) == 0)
                {
                    g_injectedPad.axes[a] = std::clamp(value, -1.0f, 1.0f);
                    return reply("ok");
                }
            reply("error usage: gamepad on|off | gamepad <button> <0|1> | gamepad <lx|ly|rx|ry|lt|rt> <value>");
        });
        ps2control::addCommand("mousecap", [](const std::string &, ps2control::Reply reply) {
            const int64_t nowMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(ps2x::hostNow().time_since_epoch()).count();
            std::lock_guard<std::mutex> lock(g_mouseCapMutex);
            reply("ok " + vcs::mousecap::captureLine(g_mouseCap, g_mouseCapLastCaptured, g_mouseCapLastFocused,
                                                     g_mouseCapLastMenu, settings::value("mouse.recapture") != 0, nowMs));
        });
    }

    void onHostFrame(bool menuOpen)
    {
        bool camera = false;
        {
            std::lock_guard<std::mutex> lock(g_mapMutex);
            camera = g_map.mouseCamera || g_map.freeAimMouse;
        }
        // the cursor shows over the game's pause menu (game/vcs_frontend.h), as over ours
        static const bool useMouseCapSm = vcs_env::defaultOn("VCS_MOUSE_CAP_SM");
        const bool menuUp = menuOpen || frontend::open();
        const bool allowed = (g_enabled && camera) || freecam::flying();
        bool capture = false;
        if (!useMouseCapSm)
        {
            capture = allowed && !menuUp && ps2control::physicalInputOn();
        }
        else
        {
            vcs::mousecap::In in;
            in.focused = windowFocused();
            in.menu = menuUp;
            in.hidden = ps2control::hiddenMode() || !ps2control::physicalInputOn();
            in.allowed = allowed;
            in.escPressed = keyPressed(KEY_ESCAPE);
            in.leftPressed = keyPressed(KEY_MOUSE_LEFT);
            in.buttonsHeld = mouseDown(MOUSE_LEFT) || mouseDown(MOUSE_RIGHT) || mouseDown(MOUSE_MIDDLE);
            in.recapture = settings::value("mouse.recapture") != 0;
            in.nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(ps2x::hostNow().time_since_epoch()).count();
            std::lock_guard<std::mutex> lock(g_mouseCapMutex);
            g_mouseCapLastMenu = menuUp;
            g_mouseCapLastFocused = in.focused;
            vcs::mousecap::captureStep(g_mouseCap, in);
            if (!g_mouseCap.want && in.focused && !in.menu && !in.hidden && in.allowed &&
                (keyPressed(KEY_WHEEL_UP) || keyPressed(KEY_WHEEL_DOWN)))
                ++g_mouseCap.wheelIgnored;
            capture = g_mouseCap.want;
        }
        setMouseCaptured(capture);
        {
            std::lock_guard<std::mutex> lock(g_mouseCapMutex);
            g_mouseCapLastCaptured = mouseCaptured();
        }
        {
            static int uncapSettle = 0;
            static float prevCurX = 0.0f, prevCurY = 0.0f;
            float curX = 0.0f, curY = 0.0f;
            if (!menuOpen && ps2control::physicalInputOn() && !capture && platform::mousePosition(curX, curY))
            {
                if (uncapSettle >= 2)
                {
                    const float d = std::fabs(curX - prevCurX) + std::fabs(curY - prevCurY);
                    if (d > 0.0f)
                    {
                        float expected = g_uncapturedMoved.load(std::memory_order_relaxed);
                        while (!g_uncapturedMoved.compare_exchange_weak(expected, expected + d, std::memory_order_relaxed))
                        {
                        }
                    }
                }
                else
                    ++uncapSettle;
                prevCurX = curX;
                prevCurY = curY;
            }
            else
                uncapSettle = 0;
        }
        frontend::onHostFrame();

        // the window in the background (Game > In the background): a hidden test run never is
        const bool behind = !ps2control::hiddenMode() && !windowFocused();
        const int mode = settings::value("game.background");
        ps2AudioSetMuted(behind && mode >= 1);
        const bool pause = behind && mode == 2;
        if (pause != g_backgroundPause.exchange(pause))
        {
            if (pause)
                stopVibration();
            std::fprintf(stderr, "[input] window %s\n", pause ? "in the background: game paused" : "in front: game runs");
        }
    }

    void holdInBackground(PS2Runtime *runtime)
    {
        while (g_backgroundPause.load(std::memory_order_relaxed) && !runtime->isStopRequested())
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    bool backgroundPaused() noexcept { return g_backgroundPause.load(std::memory_order_relaxed); }

    void stopVibration() { gamepadRumble(0.0f, 0.0f); }

    Device lastDevice() { return static_cast<Device>(g_lastDevice.load(std::memory_order_relaxed)); }

    FreeCamInput takeFreeCameraInput()
    {
        Map m;
        {
            std::lock_guard<std::mutex> lock(g_mapMutex);
            m = g_map;
        }
        FreeCamInput in;
        const bool physical = ps2control::physicalInputOn();
        float dx = 0.0f, dy = 0.0f;
        takeMouseMotion(dx, dy);
        if (!physical)
            dx = dy = 0.0f;
        {
            std::lock_guard<std::mutex> lock(g_injectedMutex);
            dx += g_injectedX;
            dy += g_injectedY;
            g_injectedX = g_injectedY = 0.0f;
        }
        if (ps2control::gameInputBlocked()) // a menu has the input: the camera holds still
            return in;

        // W / A / S / D move, E / Space up, Q down, Shift fast, Ctrl slow, Z / X zoom out / in, the mouse looks
        auto key = [](int k) { return ps2control::keyDown(k) ? 1.0f : 0.0f; };
        in.forward = key(KEY_W) - key(KEY_S);
        in.strafe = key(KEY_D) - key(KEY_A);
        in.rise = std::max(key(KEY_E), key(KEY_SPACE)) - key(KEY_Q);
        in.zoom = key(KEY_X) - key(KEY_Z);
        in.fast = bound(KEY_LEFT_SHIFT, false);
        in.slow = bound(KEY_LEFT_CONTROL, false);
        in.turn = -dx * m.mouseLook;
        in.tilt = -dy * m.mouseLook * (m.mouseInvertY ? -1.0f : 1.0f);

        // the gamepad: left stick moves, right stick looks, RT up, LT down, A fast, B slow, D-pad up / down zoom
        if (physical && gamepadConnected())
        {
            float lx = gamepadAxis(AXIS_LEFT_X), ly = gamepadAxis(AXIS_LEFT_Y);
            float rx = gamepadAxis(AXIS_RIGHT_X), ry = gamepadAxis(AXIS_RIGHT_Y);
            if (m.swapSticks)
            {
                std::swap(lx, rx);
                std::swap(ly, ry);
            }
            deadzone(lx, ly, m.deadzoneLeft);
            deadzone(rx, ry, m.deadzoneRight);
            in.strafe = std::clamp(in.strafe + lx, -1.0f, 1.0f);
            in.forward = std::clamp(in.forward - ly, -1.0f, 1.0f);
            in.turnRate = -rx * (m.invertX ? -1.0f : 1.0f) * m.cameraScale;
            in.tiltRate = -ry * (m.invertY ? -1.0f : 1.0f) * m.cameraScale;
            in.rise = std::clamp(in.rise + gamepadAxis(AXIS_RIGHT_TRIGGER) - gamepadAxis(AXIS_LEFT_TRIGGER), -1.0f, 1.0f);
            in.zoom = std::clamp(in.zoom + (gamepadButton(GAMEPAD_DPAD_UP) ? 1.0f : 0.0f) - (gamepadButton(GAMEPAD_DPAD_DOWN) ? 1.0f : 0.0f),
                                 -1.0f, 1.0f);
            in.fast = in.fast || gamepadButton(GAMEPAD_SOUTH);
            in.slow = in.slow || gamepadButton(GAMEPAD_EAST);
        }
        return in;
    }
}
