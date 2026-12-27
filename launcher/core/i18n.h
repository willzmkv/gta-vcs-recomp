// [vcs][sa] Launcher i18n translation registry (`launcher/lang/*.lang`, Master Plan Task 6.3).
// Supports built-in English & Portuguese (Brazil) plus drop-in external `.lang` files in `<exeDir>/lang/`.
#pragma once

#include <initializer_list>
#include <string>
#include <vector>

namespace i18n
{
    struct Language
    {
        std::string code; // "en", "pt-BR", "es", ...
        std::string name; // native display name ("English", "Português (Brasil)")
    };

    void init(const std::string &wanted, const std::string &extraFolder, const std::string &systemLanguage);
    void select(const std::string &wanted, const std::string &systemLanguage);
    const std::vector<Language> &languages();
    const std::string &current();

    const std::string &tr(const char *english);
    const std::string &tr(const std::string &english);
    std::string fmt(const std::string &pattern, std::initializer_list<std::string> values);
    inline std::string trf(const char *english, std::initializer_list<std::string> values)
    {
        return fmt(tr(english), values);
    }
    std::string trn(const char *one, const char *other, long n);
} // namespace i18n

using i18n::tr;
using i18n::trf;
using i18n::trn;

#define TR_NOOP(text) text
