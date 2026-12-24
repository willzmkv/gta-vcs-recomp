// The global menu's language: the game's (game/vcs_text_language.h), VCS_MENU_LANG=en|pt|fr|de|it|es for a test. The source
// texts are English, wherever they come from (the settings' registry, the trainer's pages, the menu itself), and turned into
// the language when they are drawn; texts.inc holds the translations. A text it lacks stays English.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace vcs::menu
{
    enum class Language
    {
        English,
        Portuguese,
        French,
        German,
        Italian,
        Spanish,
        Count,
    };

    void setLanguage(Language language); // any thread, as all of these
    Language language();
    Language systemLanguage();           // until the game has read its text
    const char *languageName(Language language); // "en", "pt", ...

    // The text in the language, valid for ever (`english` itself when there is no translation).
    const char *tr(const char *english);
    // The same for any text. An entry with "{}" is a pattern: "{} texture files" also takes "12 texture files".
    std::string local(const std::string &english);
    std::string local(const std::string &english, Language language);

    bool translated(const std::string &english); // the table has it
    std::vector<std::string> tableErrors(); // tests: an empty text, a number's place lost, a line twice
}
