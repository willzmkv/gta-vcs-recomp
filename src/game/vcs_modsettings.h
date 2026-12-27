// [vcs][sa] Per-mod settings parser, normalizer, comment-preserving INI updater, and host store.
//
// Declarations come from any combination of:
//   - `<mod>/mod.ini` `[settings]` block (`<key>.label`, `.type`, `.min`, `.max`, `.step`, `.options`, `.default`, `.help`, `.file`, `.ini_key`)
//   - `<mod>/settings.json` (`{"settings": [{...}]}`)
//   - Lua `settings.register{ ... }`
// Values persist in `<mod>/settings.ini`, or in-place in `<mod>/<file>` (`Section:Key` / `Key`) preserving comments & formatting.
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace vcs::modsettings
{
    enum class Type
    {
        Toggle,
        Number,
        Choice,
        Key,
    };

    const char *settingTypeName(Type t) noexcept;

    struct Def
    {
        std::string key, label, help;
        Type type = Type::Toggle;
        std::string def; // normalized default ("1"/"0", "5", "Normal", "F7")
        double min = 0.0, max = 100.0, step = 1.0;
        std::vector<std::string> options;
        std::string file, iniKey; // optional mapping into the mod's own ini ("Section:Key" or "Key")
        bool fromLua = false;
        bool mapped() const noexcept { return !file.empty() && !iniKey.empty(); }
    };

    using KeyCanon = std::string (*)(const std::string &name);

    struct Parsed
    {
        std::vector<Def> defs;
        std::vector<std::string> problems;
    };

    Parsed fromIniText(const std::string &modIni, KeyCanon canon = nullptr);
    Parsed fromJsonText(const std::string &json, KeyCanon canon = nullptr);
    bool makeDef(Def &d, const std::string &type, const std::string &def, const std::string &options, KeyCanon canon,
                 std::string &why);
    void mergeDefs(std::vector<Def> &base, const std::vector<Def> &later);

    std::string normalize(const Def &d, const std::string &raw, KeyCanon canon, bool *ok = nullptr);
    std::string numberText(double v, double step);
    std::string stepped(const Def &d, const std::string &cur, int dir);
    std::string displayText(const Def &d, const std::string &value);

    std::string valueIn(const std::string &settingsIni, const std::string &key, bool *found = nullptr);
    std::string withValue(const std::string &settingsIni, const std::string &key, const std::string &value);

    bool splitIniKey(const std::string &iniKey, std::string &section, std::string &key);
    bool iniRead(const std::string &text, const std::string &iniKey, std::string &out);
    std::string iniWith(const std::string &text, const std::string &iniKey, const std::string &value);
    bool safeRelative(const std::string &rel);

    // ---- Host registry (per-mod disk load/save + change listeners + settings-menu integration) ----
    namespace host
    {
        using ChangeCallback = std::function<void(const std::string &mod, const std::string &key, const std::string &value)>;

        void registerMod(const std::string &modName, const std::filesystem::path &modDir);
        void mergeLuaDefs(const std::string &modName, const std::filesystem::path &modDir, const std::vector<Def> &defs);
        std::string getValue(const std::string &modName, const std::string &key, bool *found = nullptr);
        bool setValue(const std::string &modName, const std::string &key, const std::string &rawValue, std::string *normalizedOut = nullptr);
        std::vector<Def> defsFor(const std::string &modName);
        std::vector<std::string> modsWithSettings();
        void setChangeCallback(ChangeCallback cb);
        // Draws a compact ImGui panel inside F2 > Mods or standalone mod settings window when toggled.
        void drawPanel();
    } // namespace host
} // namespace vcs::modsettings
