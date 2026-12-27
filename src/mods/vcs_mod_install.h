// [vcs][sa] Universal C++ mod installer (.zip / .7z / .rar / folder / single mod file) and inbox (`modloader/_install/`).
//
// Plain C++20 and the standard library only (no SDL, no game runtime, no platform layer): shared directly by
// `src/mods/modloader.cpp` (in-game drag-and-drop & inbox) and `launcher/model/mods_native.cpp` (standalone launcher).
//
// Safety guarantees:
//   - Zip entries with absolute paths, `..`, drive letters, control characters, symlinks, zip64 markers or zip-bomb
//     ratios refuse the whole install.
//   - Native executables (.so/.dylib/.dex/.apk/.jar/.elf or ELF/Mach-O/DEX/Java class magic headers) refuse the install.
//   - PC plugins/programs (.asi/.dll/.exe/.bat/.cmd/.ps1/...) are skipped and reported in `Result::notes`.
//   - Everything unpacks into `<modsRoot>/.staging/<id>` first; each mod folder moves into place with an atomic rename
//     (any failure rolls back already-moved folders); existing folders are never overwritten (`foo` -> `foo-2`).
//   - `.7z` and `.rar` fall back to installed external unpackers (`unar`/`7zz`/`7z`/`7za`/`unrar`/`bsdtar`/`tar`)
//     launched via CreateProcessW / posix_spawn (never a shell) into a `.vcs-ext` canary subdir (`VCS_MODS_EXTERNAL=0` disables).
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace vcs::modinstall
{
    constexpr uint64_t kMaxFileBytes = 512ull * 1024 * 1024;       // 512 MB single file
    constexpr uint64_t kMaxTotalBytes = 4ull * 1024 * 1024 * 1024; // 4 GB unpacked archive
    constexpr uint64_t kMaxImgArchived = 2ull * 1024 * 1024 * 1024;
    constexpr uint64_t kMaxImgFolder = 4ull * 1024 * 1024 * 1024;

    struct Limits
    {
        size_t maxEntries = 20000;
        uint64_t maxFileBytes = kMaxFileBytes;
        uint64_t maxTotalBytes = kMaxTotalBytes;
        uint64_t maxImgArchived = kMaxImgArchived;
        uint64_t maxImgFolder = kMaxImgFolder;
    };

    // Raw RFC-1951 deflate (no zlib/gzip header) of `size` bytes into `out` (at most `limit` bytes).
    using Inflater = std::function<bool(const uint8_t *data, size_t size, size_t limit, std::vector<uint8_t> &out)>;

    struct Options
    {
        Limits limits;
        bool onePack = false;   // keep multi-folder packs as a single mod folder
        bool allowBig = false;  // allow copying a folder over maxTotalBytes without asking
        bool fromInbox = false; // `source` lives inside `<modsRoot>/_install`
        std::string sourceName; // display / archive name override (default: source filename)
        Inflater inflate;       // required for deflated .zip entries
    };

    struct Result
    {
        bool ok = false;
        std::string message;
        std::vector<std::string> mods;  // folder names created under modsRoot
        std::vector<std::string> notes; // skipped-file summaries
        bool askBig = false;            // folder exceeded maxTotalBytes and !allowBig
    };

    // Blocking (call off UI thread for large archives). Never throws.
    Result install(const std::filesystem::path &source, const std::filesystem::path &modsRoot, const Options &options);

    struct ModEntry
    {
        std::string name;  // folder name
        std::string title; // mod.ini name=, else folder name
        bool enabled = true;
        size_t files = 0;
        uint64_t bytes = 0;
        std::string kinds;   // e.g. "models, textures, Lua"
        std::string summary; // e.g. "models, Lua - 12 files - 3.4 MB"
    };

    std::vector<ModEntry> list(const std::filesystem::path &modsRoot);
    std::string listText(const std::filesystem::path &modsRoot);
    bool setEnabled(const std::filesystem::path &modsRoot, const std::string &name, bool on, std::string &error);
    bool remove(const std::filesystem::path &modsRoot, const std::string &name, std::string &error);

    // ---- Inbox (`<modsRoot>/_install/` + archives dropped directly in `<modsRoot>`) ----
    struct InboxItem
    {
        std::filesystem::path path;
        std::string name;
        uint64_t bytes = 0;
        bool folder = false;
        bool duplicate = false; // content hash already in `<modsRoot>/.installed/hashes.txt`
    };

    std::filesystem::path inboxFolder(const std::filesystem::path &modsRoot);
    std::vector<InboxItem> inboxScan(const std::filesystem::path &modsRoot, int settleSeconds = 2);
    bool inboxFinish(const std::filesystem::path &modsRoot, const InboxItem &item, bool record, std::string &error);
    void inboxMarkFailed(const std::filesystem::path &modsRoot, const std::filesystem::path &item, const std::string &reason);
    std::string inboxFailure(const std::filesystem::path &modsRoot, const std::filesystem::path &item);
    void inboxForget(const std::filesystem::path &modsRoot, const std::string &name);
    std::string failureToast(const std::string &name, const std::string &message);

    // ---- Multi-drop planning ----
    struct DropPlan
    {
        std::vector<std::filesystem::path> items;
        std::string hint;
        bool askPack() const noexcept { return items.size() >= 2; }
    };
    DropPlan planDrops(const std::vector<std::string> &paths);
    std::string suggestPackName(const std::vector<std::filesystem::path> &items, const std::string &hint);

    // ---- modmanager.ini reader/writer ----
    struct ManagerIni
    {
        std::vector<std::pair<std::string, std::string>> enabled, priority, allow;
    };
    ManagerIni readManagerIni(const std::filesystem::path &path);

    template <class Enabled, class Priority, class Allow>
    std::string managerIniText(const Enabled &enabled, const Priority &priority, const Allow &allow)
    {
        std::ostringstream out;
        out << "; written by VCS mod manager; overrides modloader.ini and mod.ini\n[enabled]\n";
        for (const auto &kv : enabled)
            out << kv.first << "=" << kv.second << "\n";
        out << "\n[priority]\n";
        for (const auto &kv : priority)
            out << kv.first << "=" << kv.second << "\n";
        out << "\n[allow]\n";
        for (const auto &kv : allow)
            if (!kv.second.empty())
                out << kv.first << "=" << kv.second << "\n";
        return out.str();
    }

    // ---- Layout planner & validation primitives (unit-tested in selftest.cpp) ----
    struct LayoutRules
    {
        std::function<bool(const std::filesystem::path &)> useful;
        std::function<bool(const std::filesystem::path &)> image;
        std::function<bool(const std::string &)> gameTree;
    };
    struct LayoutMod
    {
        std::filesystem::path dir;
        std::string name, pack, title;
    };

    std::vector<LayoutMod> planLayout(const std::filesystem::path &staging, const std::string &fallback, bool onePack,
                                      const LayoutRules &rules, std::string &packNote);
    std::vector<std::filesystem::path> children(const std::filesystem::path &dir);
    void appendIni(const std::filesystem::path &modDir, const std::vector<std::pair<std::string, std::string>> &kv);
    std::filesystem::path rootPreview(const std::filesystem::path &staging);

    bool isDisc(const std::string &ext);
    bool isData(const std::string &ext);
    bool isAudio(const std::string &ext);
    std::string withoutSiteId(const std::string &stem);
    std::string skipReason(const std::string &relLowerPath);
    bool safeRelativePath(const std::string &name, std::string &out);
    bool looksNative(const uint8_t *head, size_t n);
} // namespace vcs::modinstall
