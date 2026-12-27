// [vcs][sa] External unpackers for .7z / .rar mod archives (header-only, standard C++20 + OS spawn).
//
// Searches PATH + standard install folders for unar, 7zz, 7z, 7za, unrar, bsdtar, tar and launches them via
// CreateProcessW / posix_spawn with an explicit argv vector (never through a shell). Extracts into a `.vcs-ext`
// canary subdirectory inside staging so any `../` escape is detected and refused. Enforces entry/size caps while
// running and strips symlinks / unsafe paths / native binaries / PC plugins afterward.
// Env switch: VCS_MODS_EXTERNAL=0 disables external unpackers (Rule 1).
#pragma once

#include "util/env.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace vcs::modext
{
    namespace fs = std::filesystem;

    struct Limits
    {
        size_t maxEntries = 20000;
        uint64_t maxFileBytes = 512ull * 1024 * 1024;
        uint64_t maxTotalBytes = 4ull * 1024 * 1024 * 1024;
    };

    struct Tool
    {
        std::string name;
        fs::path path;
    };

    inline const char *allFailedText() noexcept { return "no unpacker on this computer could open it"; }
    inline bool isAllFailedError(const std::string &err) { return err.find(allFailedText()) != std::string::npos; }

    inline const char *fixForThisOs() noexcept
    {
#if defined(_WIN32)
        return "install 7-Zip: winget install 7zip.7zip";
#elif defined(__APPLE__)
        return "install The Unarchiver: brew install unar";
#else
        return "install unar or 7z: sudo apt install unar p7zip-full";
#endif
    }

    inline std::string noToolMessage(const std::string &what)
    {
        return what + ", and no external unpacker was found on this computer (looked for unar, 7zz, 7z, 7za, unrar, bsdtar). "
               "To fix: " + std::string(fixForThisOs()) + ", then install the file again. Or repack it as a .zip";
    }

    namespace detail
    {
        inline std::string utf8(const fs::path &p)
        {
            const std::u8string u = p.u8string();
            return std::string(reinterpret_cast<const char *>(u.data()), u.size());
        }

        inline std::string genericUtf8(const fs::path &p)
        {
            const std::u8string u = p.generic_u8string();
            return std::string(reinterpret_cast<const char *>(u.data()), u.size());
        }

        inline fs::path fromUtf8(const std::string &s)
        {
            return fs::path(reinterpret_cast<const char8_t *>(s.c_str()));
        }

        inline bool isExecutableFile(const fs::path &p)
        {
            std::error_code ec;
            if (!fs::is_regular_file(p, ec))
                return false;
#if !defined(_WIN32)
            return access(p.c_str(), X_OK) == 0;
#else
            return true;
#endif
        }

        inline std::vector<fs::path> searchDirs()
        {
            std::vector<fs::path> dirs;
#if defined(_WIN32)
            const char sep = ';';
#else
            const char sep = ':';
#endif
            if (const char *path = vcs_env::rawValue("PATH"))
            {
                const std::string s = path;
                size_t a = 0;
                while (a <= s.size())
                {
                    size_t b = s.find(sep, a);
                    if (b == std::string::npos)
                        b = s.size();
                    if (b > a)
                        dirs.emplace_back(fromUtf8(s.substr(a, b - a)));
                    a = b + 1;
                }
            }
#if defined(_WIN32)
            for (const char *v : {"ProgramFiles", "ProgramFiles(x86)", "ProgramW6432"})
                if (const char *pf = vcs_env::rawValue(v))
                {
                    dirs.emplace_back(fromUtf8(pf) / "7-Zip");
                    dirs.emplace_back(fromUtf8(pf) / "WinRAR");
                }
#else
            for (const char *d : {"/opt/homebrew/bin", "/usr/local/bin", "/usr/bin", "/bin", "/snap/bin"})
                dirs.emplace_back(d);
#endif
            return dirs;
        }

        inline std::vector<std::string> toolNames()
        {
            std::vector<std::string> n = {"unar", "7zz", "7z", "7za", "unrar", "bsdtar"};
#if defined(_WIN32) || defined(__APPLE__)
            n.push_back("tar");
#endif
            return n;
        }

        inline std::string tailOfLog(const fs::path &log)
        {
            std::ifstream in(log, std::ios::binary);
            std::string line, last;
            while (std::getline(in, line))
            {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' '))
                    line.pop_back();
                std::string clean;
                for (unsigned char c : line)
                    if (c >= 0x20 && c < 0x7F)
                        clean += static_cast<char>(c);
                if (clean.size() > 3)
                    last = clean;
            }
            if (last.size() > 160)
                last.resize(160);
            return last;
        }
    } // namespace detail

    inline std::vector<Tool> findTools()
    {
        std::vector<Tool> found;
        if (vcs_env::off("VCS_MODS_EXTERNAL"))
            return found;
        const std::vector<fs::path> dirs = detail::searchDirs();
        for (const std::string &name : detail::toolNames())
        {
            for (const fs::path &d : dirs)
            {
#if defined(_WIN32)
                const fs::path p = d / (name + ".exe");
#else
                const fs::path p = d / name;
#endif
                if (detail::isExecutableFile(p))
                {
                    found.push_back({name, p});
                    break;
                }
            }
        }
        return found;
    }

    inline std::vector<std::string> argvFor(const Tool &t, const fs::path &archive, const fs::path &out)
    {
        const std::string a = detail::utf8(archive), o = detail::utf8(out);
        std::vector<std::string> v = {detail::utf8(t.path)};
        if (t.name == "unar")
            v.insert(v.end(), {"-q", "-D", "-f", "-o", o, a});
        else if (t.name == "unrar")
            v.insert(v.end(), {"x", "-y", "-o+", "-idq", "-p-", a, o + "/"});
        else if (t.name == "bsdtar" || t.name == "tar")
            v.insert(v.end(), {"-x", "-f", a, "-C", o});
        else // 7zz / 7z / 7za
            v.insert(v.end(), {"x", "-y", "-bso0", "-bsp0", "-aoa", "-o" + o, "--", a});
        return v;
    }

    inline bool measure(const fs::path &dir, const Limits &lim, size_t &entries, uint64_t &bytes)
    {
        entries = 0;
        bytes = 0;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
        {
            ++entries;
            std::error_code e2;
            const fs::file_status st = it->symlink_status(e2);
            if (!e2 && st.type() == fs::file_type::regular)
                bytes += static_cast<uint64_t>(it->file_size(e2));
            if (entries > lim.maxEntries || bytes > lim.maxTotalBytes)
                return false;
        }
        return true;
    }

    struct Decision
    {
        std::string reason;
        bool refuse = false;
    };
    using Judge = std::function<Decision(const std::string &rel, const fs::path &fullPath)>;
    using PathCheck = std::function<bool(const std::string &name, std::string &out)>;

    inline std::string validateAndMove(const fs::path &root, const fs::path &dest, const Limits &lim,
                                       const PathCheck &safe, const Judge &judge,
                                       const std::function<void(const std::string &)> &dropped, int *linksDropped = nullptr)
    {
        std::error_code ec;
        size_t entries = 0;
        uint64_t total = 0;
        int links = 0;
        std::vector<fs::path> remove;
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
        {
            std::error_code e2;
            const fs::file_status st = it->symlink_status(e2);
            if (++entries > lim.maxEntries)
                return "the archive has more than " + std::to_string(lim.maxEntries) + " entries";
            const std::string rel = detail::genericUtf8(fs::relative(it->path(), root, e2));
            std::string clean;
            if (e2 || !safe(rel, clean) || clean != rel)
                return "unsafe path in the archive (" + rel.substr(0, 60) + "): refused";
            if (st.type() == fs::file_type::directory)
                continue;
            if (st.type() != fs::file_type::regular)
            {
                ++links;
                remove.push_back(it->path());
                continue;
            }
            const uint64_t size = static_cast<uint64_t>(it->file_size(e2));
            if (size > lim.maxFileBytes)
                return rel + " is larger than " + std::to_string(lim.maxFileBytes >> 20) + " MB";
            total += size;
            if (total > lim.maxTotalBytes)
                return "the archive unpacks to more than " + std::to_string(lim.maxTotalBytes >> 20) + " MB: refused";
            const Decision d = judge(rel, it->path());
            if (d.refuse)
                return d.reason;
            if (!d.reason.empty())
            {
                dropped(d.reason);
                remove.push_back(it->path());
            }
        }
        if (ec)
            return "cannot read the unpacked files: " + ec.message();
        for (const fs::path &p : remove)
            fs::remove(p, ec);
        if (linksDropped)
            *linksDropped = links;
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
        {
            std::error_code e3;
            fs::rename(it->path(), dest / it->path().filename(), e3);
            if (e3)
                return "cannot move the unpacked files: " + e3.message();
        }
        return {};
    }

    struct Outcome
    {
        bool noTool = false;
        std::string tool;
        std::string error;
        std::vector<std::string> tried;
    };

    // 0 = finished OK, 1 = failed, 2 = killed (limit or cancelled).
    inline int run(const std::vector<std::string> &argv, const fs::path &log, const fs::path &watch, const Limits &lim,
                   const std::function<bool()> &cancelled, std::string &why)
    {
        if (argv.empty())
            return 1;
#if defined(_WIN32)
        auto quoteArg = [](const std::string &s) {
            std::string out = "\"";
            size_t bs = 0;
            for (char c : s)
            {
                if (c == '\\')
                    ++bs;
                else if (c == '"')
                {
                    out.append(bs * 2 + 1, '\\');
                    out += '"';
                    bs = 0;
                }
                else
                {
                    out.append(bs, '\\');
                    bs = 0;
                    out += c;
                }
            }
            out.append(bs * 2, '\\');
            return out + "\"";
        };
        auto wide = [](const std::string &s) {
            const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
            std::wstring w(static_cast<size_t>(n > 0 ? n : 1), L'\0');
            if (n > 0)
                MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
            if (!w.empty() && w.back() == L'\0')
                w.pop_back();
            return w;
        };
        std::string cmd;
        for (const std::string &a : argv)
            cmd += (cmd.empty() ? "" : " ") + quoteArg(a);
        std::wstring wcmd = wide(cmd);
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE hlog = CreateFileW(log.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        HANDLE hnul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = hnul;
        si.hStdOutput = hlog;
        si.hStdError = hlog;
        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessW(detail::fromUtf8(argv[0]).wstring().c_str(), wcmd.data(), nullptr, nullptr, TRUE,
                                       CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        if (hlog != INVALID_HANDLE_VALUE)
            CloseHandle(hlog);
        if (hnul != INVALID_HANDLE_VALUE)
            CloseHandle(hnul);
        if (!ok)
            return 1;
        int result = -1;
        auto last = std::chrono::steady_clock::now();
        while (result < 0)
        {
            if (WaitForSingleObject(pi.hProcess, 200) == WAIT_OBJECT_0)
            {
                DWORD code = 1;
                GetExitCodeProcess(pi.hProcess, &code);
                result = code == 0 ? 0 : 1;
                break;
            }
            if (cancelled && cancelled())
                why = "cancelled";
            else if (std::chrono::steady_clock::now() - last > std::chrono::seconds(1))
            {
                last = std::chrono::steady_clock::now();
                size_t e = 0;
                uint64_t b = 0;
                if (!measure(watch, lim, e, b))
                    why = "the archive unpacks to more than " + std::to_string(lim.maxTotalBytes >> 20) + " MB or " +
                          std::to_string(lim.maxEntries) + " entries: refused";
            }
            if (!why.empty())
            {
                TerminateProcess(pi.hProcess, 1);
                WaitForSingleObject(pi.hProcess, 5000);
                result = 2;
            }
        }
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        return result;
#else
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
        std::vector<std::string> copy = argv;
        std::vector<char *> args;
        args.reserve(copy.size() + 1);
        for (std::string &s : copy)
            args.push_back(s.data());
        args.push_back(nullptr);
        pid_t pid = 0;
        const int rc = posix_spawn(&pid, argv[0].c_str(), &fa, nullptr, args.data(), environ);
        posix_spawn_file_actions_destroy(&fa);
        if (rc != 0)
            return 1;
        int result = -1;
        auto last = std::chrono::steady_clock::now();
        while (result < 0)
        {
            int status = 0;
            const pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid)
            {
                result = (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
                break;
            }
            if (w < 0)
            {
                result = 1;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (cancelled && cancelled())
                why = "cancelled";
            else if (std::chrono::steady_clock::now() - last > std::chrono::seconds(1))
            {
                last = std::chrono::steady_clock::now();
                size_t e = 0;
                uint64_t b = 0;
                if (!measure(watch, lim, e, b))
                    why = "the archive unpacks to more than " + std::to_string(lim.maxTotalBytes >> 20) + " MB or " +
                          std::to_string(lim.maxEntries) + " entries: refused";
            }
            if (!why.empty())
            {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                result = 2;
            }
        }
        return result;
#endif
    }

    inline Outcome extract(const fs::path &archive, const fs::path &dest, const Limits &lim, const PathCheck &safe,
                           const Judge &judge, const std::function<void(const std::string &)> &dropped,
                           const std::function<bool()> &cancelled = {},
                           const std::function<void(const std::string &)> &phase = {})
    {
        Outcome out;
        const std::vector<Tool> tools = findTools();
        if (tools.empty())
        {
            out.noTool = true;
            return out;
        }
        std::error_code ec;
        const fs::space_info sp = fs::space(dest, ec);
        if (!ec && sp.available < (2ull << 30))
        {
            out.error = "the disk is nearly full (under 2 GB free)";
            return out;
        }
        const fs::path work = dest / ".vcs-ext";
        const fs::path log = dest.parent_path() / (detail::utf8(dest.filename()) + ".extract.log");
        for (const Tool &t : tools)
        {
            fs::remove_all(work, ec);
            fs::create_directories(work, ec);
            if (ec)
            {
                out.error = "cannot write to the staging folder: " + ec.message();
                break;
            }
            if (phase)
                phase(t.name);
            std::string why;
            const int rc = run(argvFor(t, archive, work), log, work, lim, cancelled, why);
            if (rc == 2)
            {
                out.tool = t.name;
                out.error = why;
                break;
            }
            bool escaped = false;
            for (fs::directory_iterator it(dest, ec), end; !ec && it != end; it.increment(ec))
                if (it->path().filename() != ".vcs-ext")
                    escaped = true;
            if (escaped)
            {
                out.tool = t.name;
                out.error = "unsafe path in the archive (a file outside the unpacking folder): refused";
                break;
            }
            std::error_code e2;
            const bool empty = fs::is_empty(work, e2);
            if (rc != 0 || empty)
            {
                std::string say = detail::tailOfLog(log);
                if (rc == 0 && empty)
                    say = "it unpacked nothing";
                out.tried.push_back(t.name + ": " + (say.empty() ? "failed" : say));
                continue;
            }
            const std::string bad = validateAndMove(work, dest, lim, safe, judge, dropped);
            out.tool = t.name;
            out.error = bad;
            fs::remove_all(work, ec);
            fs::remove(log, ec);
            return out;
        }
        fs::remove_all(work, ec);
        fs::remove(log, ec);
        if (out.error.empty() && !out.tried.empty())
        {
            std::string all;
            for (const std::string &s : out.tried)
                all += (all.empty() ? "" : "; ") + s;
            out.error = std::string(allFailedText()) + " (" + all + "). It may be damaged or password protected";
        }
        return out;
    }
} // namespace vcs::modext
