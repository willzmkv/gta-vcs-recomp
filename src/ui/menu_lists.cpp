// See menu_lists.h.
#include "ui/menu_lists.h"

#include "game/vcs_frontend.h"
#include "game/vcs_modsettings.h"
#include "game/vcs_records.h"
#include "game/vcs_saves.h"
#include "game/vcs_trainer.h"
#include "menu/menu.h"
#include "platform/platform.h"
#include "ui/trainer_pages.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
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

        const char *text(const char *pt, const char *en) { return vcs::menu::portuguese() ? pt : en; }

        // Save, load and delete show the card's slots as they are on the host; the game itself does the work
        // (vcs::frontend::startErrand), and what it did is read back from the card.
        class GameFiles final : public vcs::menu::ListSource
        {
            using Errand = vcs::frontend::Errand;
            using State = vcs::frontend::ErrandState;
            enum Page { Main, Slots, Confirm, Working, Result };

        public:
            void opened() override
            {
                m_page = Main;
                m_mainRow = 0;
                m_finished = false;
                m_slots = vcs::saves::slots();
            }

            std::string title() override
            {
                if (m_page == Main)
                    return "";
                switch (m_what)
                {
                case Errand::Save: return text("SALVAR JOGO", "SAVE GAME");
                case Errand::Load: return text("CARREGAR JOGO", "LOAD GAME");
                case Errand::Delete: return text("APAGAR JOGO", "DELETE GAME");
                default: return text("NOVO JOGO", "NEW GAME");
                }
            }

            std::vector<ListRow> rows() override
            {
                poll();
                std::vector<ListRow> out;
                switch (m_page)
                {
                case Main:
                {
                    const char *why = cannotSave();
                    const bool any = std::any_of(m_slots.begin(), m_slots.end(), [](const vcs::saves::Slot &s) { return s.used; });
                    const char *none = text("O cartão de memória não tem jogos salvos.", "There are no saved games on the memory card.");
                    out.push_back({"", text("Salvar jogo", "Save game"), ListRow::Opens, "",
                                   why ? why : text("Salva e segue de onde você está, algumas horas depois. O jogo salvo começa no seu último esconderijo.",
                                                    "Saves, and goes on where you are, some hours later. The saved game starts at your last safehouse."), !why});
                    out.push_back({"", text("Carregar jogo", "Load game"), ListRow::Opens, "",
                                   any ? text("Continua um jogo salvo.", "Goes on with a saved game.") : none, any});
                    out.push_back({"", text("Apagar jogo", "Delete game"), ListRow::Opens, "",
                                   any ? text("Apaga um jogo salvo do cartão de memória.", "Deletes a saved game from the memory card.") : none, any});
                    out.push_back({"", text("Novo jogo", "New game"), ListRow::Opens, "", text("Começa a história do início.", "Starts the story from the beginning.")});
                    break;
                }
                case Slots:
                    for (size_t i = 0; i < m_slots.size(); ++i)
                    {
                        const vcs::saves::Slot &s = m_slots[i];
                        const std::string help = !s.used ? text("Este espaço está livre.", "This slot is free.")
                                                 : m_what == Errand::Save ? text("O jogo salvo aqui será substituído.", "The game saved here will be replaced.")
                                                                          : text("Salvo depois desta missão.", "Saved after this mission.");
                        out.push_back({"", std::to_string(i + 1) + "   " + (s.used ? s.name : text("Livre", "Free")), ListRow::Action, s.date, help,
                                       s.used || m_what == Errand::Save});
                    }
                    break;
                case Confirm:
                {
                    const vcs::saves::Slot &s = m_slots[size_t(m_slot)];
                    const std::string which = m_what == Errand::NewGame ? "" : std::to_string(m_slot + 1) + "   " + s.name + "\n" + s.date + "\n\n";
                    const char *lost = text("O que não foi salvo no jogo atual se perde.", "Whatever is not saved in the current game is lost.");
                    const char *help = m_what == Errand::Save     ? text("Este jogo salvo será substituído pelo atual.", "This saved game will be replaced by the current one.")
                                       : m_what == Errand::Delete ? text("Este jogo salvo será apagado.", "This saved game will be deleted.")
                                                                  : lost;
                    out.push_back({"", text("Cancelar", "Cancel"), ListRow::Action, "", which + help});
                    out.push_back({"", m_what == Errand::Save     ? text("Substituir", "Replace it")
                                       : m_what == Errand::Load   ? text("Carregar", "Load it")
                                       : m_what == Errand::Delete ? text("Apagar", "Delete it")
                                                                  : text("Começar um novo jogo", "Start a new game"),
                                   ListRow::Action, "", which + help});
                    break;
                }
                case Working:
                    out.push_back({"", m_what == Errand::Save     ? text("Salvando...", "Saving...")
                                       : m_what == Errand::Delete ? text("Apagando...", "Deleting...")
                                                                  : text("Carregando...", "Loading..."),
                                   ListRow::Action, "", text("Não feche o jogo agora.", "Do not close the game now."), true});
                    break;
                case Result: out.push_back({"", "OK", ListRow::Action, "", m_result}); break;
                }
                return out;
            }

            int row() override { return m_page == Main ? m_mainRow : m_page == Slots ? std::max(m_slot, 0) : 0; }

            bool select(int row) override
            {
                switch (m_page)
                {
                case Main:
                    m_mainRow = row;
                    m_what = row == 0 ? Errand::Save : row == 1 ? Errand::Load : row == 2 ? Errand::Delete : Errand::NewGame;
                    m_slot = 0;
                    if (m_what != Errand::Save && m_what != Errand::NewGame)
                        while (m_slot < 7 && !m_slots[size_t(m_slot)].used)
                            ++m_slot;
                    turn(m_what == Errand::NewGame ? Confirm : Slots);
                    break;
                case Slots:
                    m_slot = std::clamp(row, 0, 7);
                    m_slots[size_t(m_slot)].used ? turn(Confirm) : start();
                    break;
                case Confirm: row == 1 ? start() : turn(m_what == Errand::NewGame ? Main : Slots); break;
                case Result: turn(Main); break;
                case Working: break;
                }
                return false;
            }
            void change(int, int) override {}
            bool back() override
            {
                if (m_page == Main)
                    return false;
                turn(m_page == Confirm && m_what != Errand::NewGame ? Slots : Main);
                return true;
            }
            bool busy() override { return m_page == Working; }
            bool finished() override { return m_finished; }
            int step() override { return m_step; }

        private:
            void turn(Page page)
            {
                m_page = page;
                ++m_step;
            }

            // the reason the game cannot be saved now; null: it can
            static const char *cannotSave()
            {
                namespace tr = vcs::trainer;
                return !tr::ready()          ? text("Disponível dentro do jogo.", "Available once you are in the game.")
                       : tr::missionRunning() ? text("Termine ou abandone a missão antes de salvar.", "Finish or fail the mission before saving.")
                       : tr::inVehicle()      ? text("Saia do veículo para salvar.", "Get out of the vehicle to save.")
                                              : nullptr;
            }

            void start()
            {
                if (m_what == Errand::Save && cannotSave())
                    return turn(Main);
                m_before = m_slots[size_t(m_slot)].written;
                m_what == Errand::Save ? vcs::trainer::keepPlace() : vcs::trainer::dropPlace();
                vcs::frontend::startErrand(m_what, m_slot);
                turn(Working);
            }

            void poll()
            {
                const State state = vcs::frontend::errandState();
                if (m_page != Working || state == State::Running)
                    return;
                vcs::frontend::endErrand();
                m_slots = vcs::saves::slots();
                const vcs::saves::Slot &s = m_slots[size_t(m_slot)];
                const bool done = state == State::Done && (m_what == Errand::Save ? s.used && s.written != m_before : m_what != Errand::Delete || !s.used);
                // a load under way, or the game's own menu waiting for the player: to the game
                if ((done && (m_what == Errand::Load || m_what == Errand::NewGame)) || vcs::frontend::open())
                {
                    m_finished = true;
                    return;
                }
                m_result = done ? (m_what == Errand::Save ? text("Jogo salvo.", "The game is saved.") : text("Jogo apagado.", "The saved game is deleted."))
                                : text("Não deu certo. O cartão de memória está como o jogo o deixou; as cópias de segurança estão no launcher, em Saves.",
                                       "It did not work. The memory card is as the game left it; its backups are in the launcher, under Saves.");
                turn(Result);
            }

            Page m_page = Main;
            Errand m_what = Errand::Save;
            int m_slot = 0, m_mainRow = 0, m_step = 0;
            bool m_finished = false;
            int64_t m_before = 0;
            std::string m_result;
            std::array<vcs::saves::Slot, 8> m_slots;
        };

        class Records : public vcs::menu::ListSource // read by the game when the page opens; it stands still meanwhile
        {
        public:
            void opened() override
            {
                m_shown.reset();
                vcs::records::ask(vcs::menu::portuguese());
            }
            std::string title() override { return ""; }
            bool waiting() override
            {
                if (!m_shown)
                    m_shown = vcs::records::snapshot();
                return !m_shown;
            }
            bool select(int) override { return false; }
            void change(int, int) override {}

        protected:
            std::shared_ptr<const vcs::records::Snapshot> m_shown;
        };

        class Brief final : public Records
        {
        public:
            std::vector<ListRow> rows() override
            {
                std::vector<ListRow> out;
                if (!waiting())
                    for (std::string s : m_shown->messages)
                    {
                        std::replace(s.begin(), s.end(), '\n', ' ');
                        out.push_back({"", s, ListRow::Info});
                    }
                return out;
            }
            std::string nothing() override
            {
                return text("Nenhuma mensagem ainda. O que os personagens dizem nas missões aparece aqui.",
                            "No messages yet. What is said in the missions shows up here.");
            }
            std::vector<vcs::menu::ListFact> facts(int row) override
            {
                if (waiting() || row >= int(m_shown->messages.size()))
                    return {};
                return {{row ? text("MENSAGEM ANTERIOR", "EARLIER MESSAGE") : text("ÚLTIMA MENSAGEM", "LAST MESSAGE"), m_shown->messages[size_t(row)]}};
            }
        };

        class Stats final : public Records
        {
        public:
            std::vector<ListRow> rows() override
            {
                std::vector<ListRow> out;
                if (!waiting())
                    for (const vcs::records::Stat &s : m_shown->stats)
                        out.push_back({"", (s.under ? "     " : "") + s.name, s.value.empty() ? ListRow::Heading : ListRow::Info, s.value});
                return out;
            }
            std::vector<vcs::menu::ListFact> facts(int) override
            {
                if (waiting())
                    return {};
                char percent[16];
                std::snprintf(percent, sizeof percent, "%.1f%%", m_shown->complete);
                return {{text("JOGO COMPLETO", "GAME COMPLETED"), percent, true, m_shown->complete / 100},
                        {text("CLASSIFICAÇÃO CRIMINAL", "CRIMINAL RATING"), m_shown->rating, true}};
            }
        };

        class Quit final : public vcs::menu::ListSource
        {
        public:
            std::string title() override { return ""; }
            std::vector<ListRow> rows() override
            {
                const char *help = text("O que não foi salvo se perde.", "Whatever is not saved is lost.");
                return {{"", text("Voltar ao jogo", "Back to the game"), ListRow::Action, "", help},
                        {"", text("Sair para a área de trabalho", "Quit to the desktop"), ListRow::Action, "", help}};
            }
            bool select(int row) override
            {
                if (row == 1)
                    platform::requestQuit();
                return true;
            }
            void change(int, int) override {}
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
    vcs::menu::ListSource &gameList()
    {
        static GameFiles list;
        return list;
    }
    vcs::menu::ListSource &briefList()
    {
        static Brief list;
        return list;
    }
    vcs::menu::ListSource &statsList()
    {
        static Stats list;
        return list;
    }
    vcs::menu::ListSource &quitList()
    {
        static Quit list;
        return list;
    }
}
