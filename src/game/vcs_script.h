// [vcs][sa] SCM native bridge for Lua mod scripts (docs/game-internals.md 11).
//
// Encodes VCS SCM commands using VCS's verified argument type tags (0x01/0x06/0x07/0x08/0x09/0x0A/0x0D+n) and
// runs a single command synchronously on the game thread through CRunningScript::ProcessOneCommand (0x002560D8)
// using a scratch CRunningScript on the EE stack (Rule 2 compliant: CheckpointDefer + unwind/ra check).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

class PS2Runtime;
struct R5900Context;

namespace vcs::script
{
    // Verified VCS SLUS-21590 SCM opcodes (docs/game-internals.md 11, vcs_trainer.cpp).
    namespace op
    {
        constexpr uint16_t kTerminate = 0x0023u;
        constexpr uint16_t kSetCharCoordinates = 0x0044u;
        constexpr uint16_t kCreateCar = 0x0048u;
        constexpr uint16_t kGetCarCoordinates = 0x004Du;
        constexpr uint16_t kSetCarCoordinates = 0x004Eu;
        constexpr uint16_t kSetTimeOfDay = 0x005Bu;
        constexpr uint16_t kAddScore = 0x0094u;
        constexpr uint16_t kAlterWantedLevelNoDrop = 0x0099u;
        constexpr uint16_t kClearWantedLevel = 0x009Bu;
        constexpr uint16_t kSetTimeScale = 0x00B8u;
        constexpr uint16_t kGetCharHeading = 0x00CEu;
        constexpr uint16_t kGetCarHeading = 0x00D0u;
        constexpr uint16_t kSetCarHeading = 0x00D1u;
        constexpr uint16_t kGiveWeaponToChar = 0x0106u;
        constexpr uint16_t kForceWeatherNow = 0x0109u;
        constexpr uint16_t kReleaseWeather = 0x010Au;
        constexpr uint16_t kSetCurrentCharWeapon = 0x010Bu;
        constexpr uint16_t kMarkCarAsNoLongerNeeded = 0x0113u;
        constexpr uint16_t kDeleteCar = 0x0056u; // DELETE_CAR (if needed; MarkNoLongerNeeded is safe)
        constexpr uint16_t kSetCharHealth = 0x014Bu;
        constexpr uint16_t kSetCarHealth = 0x014Cu;
        constexpr uint16_t kRequestModel = 0x0160u;
        constexpr uint16_t kMarkModelAsNoLongerNeeded = 0x0162u;
        constexpr uint16_t kAddArmourToChar = 0x0213u;
        constexpr uint16_t kStoreCarCharIsInNoSave = 0x024Bu;
        constexpr uint16_t kLoadScene = 0x0253u;
    } // namespace op

    struct Arg
    {
        enum class Kind : uint8_t
        {
            Int,
            Float,
            String,
            Player, // global 0x2A5
            OutInt,
            OutFloat,
        };
        Kind kind = Kind::Int;
        int32_t i = 0;
        float f = 0.0f;
        std::string s;

        static Arg makeInt(int32_t v) { return {Kind::Int, v, 0.0f, {}}; }
        static Arg makeFloat(float v) { return {Kind::Float, 0, v, {}}; }
        static Arg makeString(std::string v) { return {Kind::String, 0, 0.0f, std::move(v)}; }
        static Arg makePlayer() { return {Kind::Player, 0, 0.0f, {}}; }
        static Arg makeOutInt() { return {Kind::OutInt, 0, 0.0f, {}}; }
        static Arg makeOutFloat() { return {Kind::OutFloat, 0, 0.0f, {}}; }
    };

    struct OutSlot
    {
        int localIndex = 0;
        bool isFloat = false;
    };

    struct OutValue
    {
        bool isFloat = false;
        int32_t i = 0;
        float f = 0.0f;
    };

    struct Result
    {
        bool ok = false;
        bool cond = false;
        std::vector<OutValue> outs;
        std::string error;
    };

    // Pure SCM command encoder (unit-tested in selftest.cpp). Returns false if args exceed scratch bytecode capacity.
    bool encodeCommand(uint16_t opcode, const std::vector<Arg> &args, std::vector<uint8_t> &outCode,
                       std::vector<OutSlot> &outSlots);

    // Executes one VCS SCM opcode synchronously on the game thread via CRunningScript::ProcessOneCommand (0x002560D8).
    bool execOnGameThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint16_t opcode,
                          const std::vector<Arg> &args, Result &res);
} // namespace vcs::script
