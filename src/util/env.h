// [gta-recomp][sa] Environment switches: central parser for VCS_* / PS2X_* Rule 1 environment variables.
// Header-only C++20: game, launcher, and tests can include `#include "util/env.h"` without pulling runtime headers.
//
// Uniform boolean rules (never raw `std::getenv` with ad-hoc `"00"`/`"false"` bugs):
//   Boolean parsers (`defaultOn`, `off`, `nonZero`, `flag`, `optBool`, `optSet`) treat leading `'0'` (including `"0"`
//   and `"00"`) AND the case-insensitive words `"false"`, `"off"`, `"no"` as false; any other non-empty text is true.
//   `is1(n)` / `firstIs(n, c)` match only an explicit leading character (`'1'` / `c`).
//   `flagExact` / `optExact` match only literal `"0"` / false words (`"00"` stays true when exact legacy rules require it).
//   Numeric parsers (`optInt`, `intOr`, `intClamped`, `optInt64`, `int64Or`, `ulongOr`, `optDouble`, `doubleOr`) use
//   strict strtoll/strtoull/strtod with full-string, sign, ERANGE, and finite checks so invalid values return def/nullopt
//   with zero undefined behavior.
#pragma once

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>

namespace vcs_env
{
    namespace detail
    {
        inline bool iequals(const char *a, const char *b)
        {
            while (*a && *b)
            {
                if (std::tolower(static_cast<unsigned char>(*a)) != std::tolower(static_cast<unsigned char>(*b)))
                    return false;
                ++a;
                ++b;
            }
            return *a == '\0' && *b == '\0';
        }

        inline bool isFalseWord(const char *v) { return iequals(v, "false") || iequals(v, "off") || iequals(v, "no"); }

        inline bool isFalse(const char *v) { return v[0] == '0' || isFalseWord(v); }

        inline bool isFalseExact(const char *v) { return std::strcmp(v, "0") == 0 || isFalseWord(v); }
    } // namespace detail

    inline const char *rawValue(const char *name) { return name ? std::getenv(name) : nullptr; }

    inline const char *nonEmpty(const char *name)
    {
        const char *v = rawValue(name);
        return v && *v ? v : nullptr;
    }

    inline bool isSet(const char *name) { return rawValue(name) != nullptr; }

    inline bool isNonEmpty(const char *name) { return nonEmpty(name) != nullptr; }

    inline std::string strOr(const char *name, const std::string &def = std::string())
    {
        const char *v = rawValue(name);
        return v ? std::string(v) : def;
    }

    inline std::string firstNonEmpty(std::initializer_list<const char *> names)
    {
        for (const char *n : names)
        {
            if (const char *v = nonEmpty(n))
                return v;
        }
        return {};
    }

    inline std::optional<bool> optBool(const char *name)
    {
        if (const char *v = nonEmpty(name))
            return !detail::isFalse(v);
        return std::nullopt;
    }

    inline std::optional<bool> opt(const char *name) { return optBool(name); }

    inline std::optional<bool> optExact(const char *name)
    {
        if (const char *v = nonEmpty(name))
            return !detail::isFalseExact(v);
        return std::nullopt;
    }

    inline std::optional<bool> optSet(const char *name)
    {
        if (const char *v = rawValue(name))
            return *v ? !detail::isFalse(v) : true;
        return std::nullopt;
    }

    inline bool flag(const char *name, bool def) { return optBool(name).value_or(def); }

    inline bool flagExact(const char *name, bool def) { return optExact(name).value_or(def); }

    inline bool defaultOn(const char *name) { return flag(name, true); }

    inline bool off(const char *name) { return !defaultOn(name); }

    inline bool nonZero(const char *name) { return flag(name, false); }

    inline bool firstIs(const char *name, char c)
    {
        const char *v = rawValue(name);
        return v && v[0] == c;
    }

    inline bool is1(const char *name) { return firstIs(name, '1'); }

    inline std::optional<bool> equalsAny(const char *name, std::initializer_list<const char *> words)
    {
        const char *v = nonEmpty(name);
        if (!v)
            return std::nullopt;
        for (const char *w : words)
        {
            if (w && std::strcmp(v, w) == 0)
                return true;
        }
        return false;
    }

    inline bool inList(const char *name, const char *item)
    {
        const char *v = nonEmpty(name);
        if (!v || !item || !*item)
            return false;
        const std::string s = std::string(",") + v + ",";
        return s.find(std::string(",") + item + ",") != std::string::npos;
    }

    inline std::optional<long long> optInt64(const char *name)
    {
        const char *v = nonEmpty(name);
        if (!v)
            return std::nullopt;
        errno = 0;
        char *end = nullptr;
        const long long val = std::strtoll(v, &end, 10);
        if (errno == ERANGE || end == v || *end != '\0')
            return std::nullopt;
        return val;
    }

    inline std::optional<int> optInt(const char *name)
    {
        const auto v = optInt64(name);
        if (!v || *v < std::numeric_limits<int>::min() || *v > std::numeric_limits<int>::max())
            return std::nullopt;
        return static_cast<int>(*v);
    }

    inline int intOr(const char *name, int def) { return optInt(name).value_or(def); }

    inline int intClamped(const char *name, int def, int lo, int hi)
    {
        if (const auto v = optInt(name))
            return std::clamp(*v, lo, hi);
        return def;
    }

    inline long long int64Or(const char *name, long long def) { return optInt64(name).value_or(def); }

    inline unsigned long ulongOr(const char *name, unsigned long def)
    {
        const char *v = nonEmpty(name);
        if (!v || v[0] == '-')
            return def;
        errno = 0;
        char *end = nullptr;
        const unsigned long val = std::strtoul(v, &end, 10);
        if (errno == ERANGE || end == v || *end != '\0')
            return def;
        return val;
    }

    inline std::optional<double> optDouble(const char *name)
    {
        const char *v = nonEmpty(name);
        if (!v)
            return std::nullopt;
        errno = 0;
        char *end = nullptr;
        const double val = std::strtod(v, &end);
        if (errno == ERANGE || end == v || *end != '\0' || !std::isfinite(val))
            return std::nullopt;
        return val;
    }

    inline double doubleOr(const char *name, double def) { return optDouble(name).value_or(def); }
}
