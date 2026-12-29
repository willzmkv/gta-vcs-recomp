// [vcs][sa] Lua HUD drawing model: thread-safe store filled by game thread (`vcs_lua.cpp`) and rendered by
// Dear ImGui (`vcs_lua_hud.cpp`), plus 640x448 -> screen coordinate mapping. Header-only standard C++20 (unit-tested in selftest.cpp).
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace vcs::luahud
{
    constexpr float kW = 640.0f, kH = 448.0f;
    constexpr uint32_t kStaleFrames = 3u;
    constexpr size_t kMaxItems = 256u;
    constexpr size_t kMaxText = 240u;
    constexpr size_t kMaxMods = 16u;
    constexpr size_t kMaxPoints = 128u;

    // The game's own HUD pieces a mod can put away (hud.hide), one bit each; vcs_hud_parts.cpp skips them.
    enum Part : uint32_t { PartHealth = 1, PartArmour = 2, PartWanted = 4, PartMoney = 8, PartWeapon = 16, PartClock = 32 };

    enum Anchor : uint8_t { AnchorCentre = 0, AnchorLeft = 1, AnchorRight = 2 };
    enum Align : uint8_t { AlignLeft = 0, AlignCentre = 1, AlignRight = 2 };
    enum Layout : int { KeepPicture = 0, Stretch = 1, ScreenEdges = 2 };

    struct Item
    {
        enum Kind : uint8_t { Text, Rect, Circle, Poly, Image } kind = Text;
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        float size = 18.0f;
        float round = 0.0f;
        uint8_t r = 255, g = 255, b = 255, a = 255;
        uint8_t align = AlignLeft, anchor = AnchorCentre;
        bool shadow = true;
        std::string text;
        std::string file;          // Image: the picture; Text: the font ("" the default one). Whole paths
        std::vector<float> points; // Poly: x, y, x, y ...
    };

    struct Message
    {
        enum Kind : uint8_t { Print, Big, Help } kind = Print;
        std::string text;
        uint64_t bornMs = 0, ms = 3000;
    };

    struct MenuEntry
    {
        std::string label;
        std::string value;
        bool selected = false;
    };

    struct MenuOverlay
    {
        std::string mod;
        std::string title;
        std::vector<MenuEntry> entries;
        uint32_t tag = 0;
    };

    struct Box
    {
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
    };

    inline Box boxFor(float sx0, float sy0, float sx1, float sy1, int layout, int anchor) noexcept
    {
        const float W = std::max(1.0f, sx1 - sx0), H = std::max(1.0f, sy1 - sy0);
        if (layout == Stretch)
            return {sx0, sy0, W, H};
        float bw = H * 4.0f / 3.0f, bh = H;
        if (bw > W)
        {
            bw = W;
            bh = W * 3.0f / 4.0f;
        }
        float x = sx0 + (W - bw) * 0.5f;
        if (layout == ScreenEdges)
            x = anchor == AnchorLeft ? sx0 : anchor == AnchorRight ? sx1 - bw : x;
        return {x, sy0 + (H - bh) * 0.5f, bw, bh};
    }

    inline float mapX(const Box &b, float vx) noexcept { return b.x + vx * b.w / kW; }
    inline float mapY(const Box &b, float vy) noexcept { return b.y + vy * b.h / kH; }
    inline float mapSize(const Box &b, float v) noexcept { return v * b.h / kH; }

    class Model
    {
    public:
        bool submit(const std::string &mod, uint32_t frame, Item &&item)
        {
            if (item.text.size() > kMaxText)
                item.text.resize(kMaxText);
            std::lock_guard<std::mutex> lock(m_);
            Bucket *b = bucket(mod);
            if (!b)
                return false;
            if (frame != b->nextTag)
            {
                b->nextTag = frame;
                b->next.clear();
            }
            if (b->next.size() >= kMaxItems)
                return false;
            b->next.push_back(std::move(item));
            return true;
        }

        // The mod's step is over: what it submitted is shown, all at once (the drawing thread never sees half a frame).
        void commit(const std::string &mod)
        {
            std::lock_guard<std::mutex> lock(m_);
            Bucket *b = find(mod);
            if (!b || b->next.empty())
                return;
            b->items.swap(b->next);
            b->tag = b->nextTag;
            b->next.clear();
        }

        bool hide(const std::string &mod, uint32_t part, bool on)
        {
            std::lock_guard<std::mutex> lock(m_);
            Bucket *b = bucket(mod);
            if (!b)
                return false;
            b->hidden = on ? b->hidden | part : b->hidden & ~part;
            updateHidden();
            return true;
        }

        // The mod's items show only while the game draws its own HUD (not in menus, cutscenes, with the HUD off).
        bool withGame(const std::string &mod, bool on)
        {
            std::lock_guard<std::mutex> lock(m_);
            Bucket *b = bucket(mod);
            if (b)
                b->withGame = on;
            return b != nullptr;
        }

        uint32_t hiddenParts() const { return hidden_.load(std::memory_order_relaxed); } // any thread

        void say(const std::string &mod, Message::Kind kind, std::string text, uint64_t nowMs, uint64_t ms)
        {
            if (text.size() > kMaxText)
                text.resize(kMaxText);
            std::lock_guard<std::mutex> lock(m_);
            Bucket *b = bucket(mod);
            if (!b)
                return;
            auto it = std::find_if(b->msgs.begin(), b->msgs.end(), [&](const Message &m) { return m.kind == kind; });
            Message msg{kind, std::move(text), nowMs, ms};
            if (it != b->msgs.end())
                *it = std::move(msg);
            else
                b->msgs.push_back(std::move(msg));
        }

        void submitMenu(const std::string &mod, uint32_t frame, std::string title, std::vector<MenuEntry> entries)
        {
            std::lock_guard<std::mutex> lock(m_);
            Bucket *b = bucket(mod);
            if (!b)
                return;
            b->menu = {mod, std::move(title), std::move(entries), frame};
            b->hasMenu = true;
        }

        void clearMessages(const std::string &mod)
        {
            std::lock_guard<std::mutex> lock(m_);
            if (Bucket *b = find(mod))
                b->msgs.clear();
        }

        void drop(const std::string &mod)
        {
            std::lock_guard<std::mutex> lock(m_);
            buckets_.erase(std::remove_if(buckets_.begin(), buckets_.end(), [&](const Bucket &b) { return b.mod == mod; }),
                           buckets_.end());
            updateHidden();
        }

        template <class FI, class FM, class FMenu>
        void forEach(uint32_t now, uint64_t nowMs, FI &&fi, FM &&fm, FMenu &&fmenu, bool gameHud = true)
        {
            std::lock_guard<std::mutex> lock(m_);
            for (Bucket &b : buckets_)
            {
                if (now - b.tag <= kStaleFrames && (gameHud || !b.withGame))
                    for (const Item &it : b.items)
                        fi(it);
                b.msgs.erase(std::remove_if(b.msgs.begin(), b.msgs.end(),
                                            [&](const Message &m) { return nowMs - m.bornMs > m.ms; }),
                             b.msgs.end());
                for (const Message &m : b.msgs)
                    fm(m, nowMs - m.bornMs);
                if (b.hasMenu && (now - b.menu.tag <= kStaleFrames))
                    fmenu(b.menu);
            }
        }

        size_t itemCount(const std::string &mod)
        {
            std::lock_guard<std::mutex> lock(m_);
            const Bucket *b = find(mod);
            return b ? b->items.size() : 0;
        }

        size_t messageCount(const std::string &mod)
        {
            std::lock_guard<std::mutex> lock(m_);
            const Bucket *b = find(mod);
            return b ? b->msgs.size() : 0;
        }

    private:
        struct Bucket
        {
            std::string mod;
            uint32_t tag = 0, nextTag = 0;
            std::vector<Item> items, next; // shown; being submitted
            std::vector<Message> msgs;
            bool hasMenu = false;
            MenuOverlay menu;
            uint32_t hidden = 0;
            bool withGame = false;
        };
        void updateHidden()
        {
            uint32_t all = 0;
            for (const Bucket &b : buckets_)
                all |= b.hidden;
            hidden_.store(all, std::memory_order_relaxed);
        }
        Bucket *find(const std::string &mod)
        {
            for (Bucket &b : buckets_)
                if (b.mod == mod)
                    return &b;
            return nullptr;
        }
        Bucket *bucket(const std::string &mod)
        {
            if (Bucket *b = find(mod))
                return b;
            if (buckets_.size() >= kMaxMods)
                return nullptr;
            buckets_.emplace_back();
            buckets_.back().mod = mod;
            return &buckets_.back();
        }
        std::mutex m_;
        std::vector<Bucket> buckets_;
        std::atomic<uint32_t> hidden_{0};
    };
} // namespace vcs::luahud
