// See menu_lists.h.
#include "ui/menu_lists.h"

#include "game/vcs_modsettings.h"
#include "platform/platform.h"
#include "ui/trainer_pages.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace ui
{
    namespace
    {
        using vcs::menu::ListRow;
        namespace tp = trainerpages;
        namespace ms = vcs::modsettings;

        class Trainer final : public vcs::menu::ListSource
        {
        public:
            void opened() override
            {
                m_stack.assign(1, {tp::Main});
                tp::opened();
            }
            std::string title() override { return m_stack.size() > 1 ? tp::title(m_stack.back().page) : ""; }
            std::vector<ListRow> rows() override
            {
                m_rows = tp::build(m_stack.back().page, m_stack);
                std::vector<ListRow> out;
                out.reserve(m_rows.size());
                for (const tp::Row &r : m_rows)
                    out.push_back({"", r.label, kind(r.kind), r.value, r.help, r.enabled});
                return out;
            }
            int row() override { return m_stack.back().selected; }
            bool select(int row) override
            {
                if (!usable(row) || !m_rows[size_t(row)].select)
                    return false;
                m_stack.back().selected = row;
                const tp::Row r = m_rows[size_t(row)]; // (it may open a page)
                r.select();
                return r.leaves;
            }
            void change(int row, int direction) override
            {
                if (usable(row) && m_rows[size_t(row)].change)
                    m_rows[size_t(row)].change(direction);
            }
            bool back() override
            {
                if (m_stack.size() < 2)
                    return false;
                m_stack.pop_back();
                return true;
            }

        private:
            static ListRow::Kind kind(tp::Value v)
            {
                switch (v)
                {
                case tp::Value::On: return ListRow::On;
                case tp::Value::Off: return ListRow::Off;
                case tp::Value::Choice: return ListRow::Choice;
                case tp::Value::Page: return ListRow::Opens;
                default: return ListRow::Action;
                }
            }
            bool usable(int row) const { return row >= 0 && row < int(m_rows.size()) && m_rows[size_t(row)].enabled; }

            std::vector<tp::Level> m_stack{{tp::Main}};
            std::vector<tp::Row> m_rows; // as last shown
        };

        class ModSettings final : public vcs::menu::ListSource
        {
        public:
            std::string title() override { return ""; }
            std::vector<ListRow> rows() override
            {
                m_defs.clear();
                std::vector<ListRow> out;
                for (const std::string &mod : ms::host::modsWithSettings())
                    for (const ms::Def &d : ms::host::defsFor(mod))
                    {
                        const std::string value = ms::host::getValue(mod, d.key);
                        const ListRow::Kind kind = d.type == ms::Type::Toggle ? (value == "1" ? ListRow::On : ListRow::Off)
                                                   : d.type == ms::Type::Key  ? ListRow::Key
                                                                              : ListRow::Choice;
                        out.push_back({mod, d.label.empty() ? d.key : d.label, kind, ms::displayText(d, value), d.help});
                        m_defs.push_back({mod, d});
                    }
                return out;
            }
            bool select(int row) override
            {
                change(row, 1);
                return false;
            }
            void change(int row, int direction) override
            {
                if (row < 0 || row >= int(m_defs.size()) || m_defs[size_t(row)].second.type == ms::Type::Key)
                    return;
                const auto &[mod, d] = m_defs[size_t(row)];
                ms::host::setValue(mod, d.key, ms::stepped(d, ms::host::getValue(mod, d.key), direction));
            }
            void bind(int row, int key) override
            {
                if (row >= 0 && row < int(m_defs.size()) && m_defs[size_t(row)].second.type == ms::Type::Key)
                    ms::host::setValue(m_defs[size_t(row)].first, m_defs[size_t(row)].second.key, platform::keyName(key));
            }

        private:
            std::vector<std::pair<std::string, ms::Def>> m_defs; // as last shown
        };
    }

    vcs::menu::ListSource &trainerList()
    {
        static Trainer list;
        return list;
    }
    vcs::menu::ListSource &modSettingsList()
    {
        static ModSettings list;
        return list;
    }
}
