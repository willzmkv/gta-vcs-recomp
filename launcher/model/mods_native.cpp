// [vcs][sa] Native C++ mod management for VCSLauncher (see launcher/model/mods_native.h).
#include "model/mods_native.h"

#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "../../third_party/stb/stb_image.h"

#include <limits>
#include <vector>

namespace model::mods
{
    namespace
    {
        bool stbRawInflate(const uint8_t *data, size_t size, size_t limit, std::vector<uint8_t> &out)
        {
            out.clear();
            constexpr size_t kMaxSingleInflate = 128u * 1024u * 1024u;
            if ((!data && size > 0) || size > static_cast<size_t>(std::numeric_limits<int>::max()))
                return false;
            if (limit == 0u)
                return size == 0u;
            const size_t cap = std::min(limit, kMaxSingleInflate);
            // Grow incrementally from a modest estimate instead of blindly pre-allocating `limit` bytes.
            size_t alloc = std::min(cap, std::max<size_t>(size * 4u + 1024u, 4096u));
            for (;;)
            {
                out.resize(alloc);
                const int got = stbi_zlib_decode_noheader_buffer(reinterpret_cast<char *>(out.data()),
                                                                 static_cast<int>(alloc),
                                                                 reinterpret_cast<const char *>(data),
                                                                 static_cast<int>(size));
                if (got >= 0)
                {
                    out.resize(static_cast<size_t>(got));
                    return true;
                }
                if (alloc >= cap)
                {
                    out.clear();
                    return false;
                }
                alloc = std::min(cap, alloc * 2u);
            }
        }
    } // namespace

    std::vector<vcs::modinstall::ModEntry> list(const std::filesystem::path &modsRoot)
    {
        return vcs::modinstall::list(modsRoot);
    }

    vcs::modinstall::Result install(const std::filesystem::path &source, const std::filesystem::path &modsRoot,
                                    bool onePack, bool allowBig)
    {
        vcs::modinstall::Options opt;
        opt.onePack = onePack;
        opt.allowBig = allowBig;
        opt.inflate = &stbRawInflate;
        return vcs::modinstall::install(source, modsRoot, opt);
    }

    bool setEnabled(const std::filesystem::path &modsRoot, const std::string &name, bool on, std::string &error)
    {
        return vcs::modinstall::setEnabled(modsRoot, name, on, error);
    }

    bool remove(const std::filesystem::path &modsRoot, const std::string &name, std::string &error)
    {
        return vcs::modinstall::remove(modsRoot, name, error);
    }

    std::vector<vcs::modinstall::InboxItem> scanInbox(const std::filesystem::path &modsRoot, int settleSeconds)
    {
        return vcs::modinstall::inboxScan(modsRoot, settleSeconds);
    }

    int installInbox(const std::filesystem::path &modsRoot, std::vector<std::string> &messages)
    {
        int installed = 0;
        const auto items = vcs::modinstall::inboxScan(modsRoot, 0);
        for (const auto &it : items)
        {
            std::string err;
            if (it.duplicate)
            {
                vcs::modinstall::inboxFinish(modsRoot, it, false, err);
                continue;
            }
            vcs::modinstall::Options opt;
            opt.fromInbox = true;
            opt.inflate = &stbRawInflate;
            const auto res = vcs::modinstall::install(it.path, modsRoot, opt);
            messages.push_back(res.message);
            if (res.ok)
            {
                vcs::modinstall::inboxFinish(modsRoot, it, true, err);
                ++installed;
            }
            else
            {
                vcs::modinstall::inboxMarkFailed(modsRoot, it.path, res.message);
            }
        }
        return installed;
    }
} // namespace model::mods
