#include "aether/intl.h"
#include "aether/runtime.h"
#include "aether/interpreter.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <vector>

namespace aether {

// ============================================================================
// BCP 47 Language Tag Parsing and Canonicalization (RFC 5646 & ECMA-402 §6.2.2)
// ============================================================================

static bool IsAsciiAlpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool IsAsciiDigit(char c) {
    return c >= '0' && c <= '9';
}

static bool IsAsciiAlphanum(char c) {
    return IsAsciiAlpha(c) || IsAsciiDigit(c);
}

static std::string ToLowerAscii(std::string_view s) {
    std::string res;
    res.reserve(s.size());
    for (char c : s) res.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return res;
}

static std::string ToUpperAscii(std::string_view s) {
    std::string res;
    res.reserve(s.size());
    for (char c : s) res.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    return res;
}

static std::string ToTitleAscii(std::string_view s) {
    if (s.empty()) return "";
    std::string res = ToLowerAscii(s);
    res[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(res[0])));
    return res;
}

BCP47Locale BCP47Locale::Parse(std::string_view tag) {
    BCP47Locale result;
    if (tag.empty()) {
        result.is_valid = false;
        return result;
    }

    // Split by '-'
    std::vector<std::string> subtags;
    size_t start = 0;
    while (start < tag.size()) {
        size_t next = tag.find('-', start);
        if (next == std::string::npos) next = tag.size();
        if (next == start) {
            // Leading, trailing, or double hyphen -> invalid!
            result.is_valid = false;
            return result;
        }
        std::string sub(tag.substr(start, next - start));
        // Check alphanumeric only
        for (char c : sub) {
            if (!IsAsciiAlphanum(c)) {
                result.is_valid = false;
                return result;
            }
        }
        subtags.push_back(std::move(sub));
        start = next + 1;
    }

    if (subtags.empty()) {
        result.is_valid = false;
        return result;
    }

    // 1. Language subtag: 2-3 letters (or 4 for reserved, or 5-8)
    std::string first = subtags[0];
    if (first.size() < 2 || first.size() > 8) {
        result.is_valid = false;
        return result;
    }
    for (char c : first) {
        if (!IsAsciiAlpha(c)) {
            result.is_valid = false;
            return result;
        }
    }
    result.language = ToLowerAscii(first);

    size_t idx = 1;

    // 2. Script subtag: 4 letters
    if (idx < subtags.size() && subtags[idx].size() == 4) {
        bool all_alpha = true;
        for (char c : subtags[idx]) {
            if (!IsAsciiAlpha(c)) { all_alpha = false; break; }
        }
        if (all_alpha) {
            result.script = ToTitleAscii(subtags[idx]);
            idx++;
        }
    }

    // 3. Region subtag: 2 letters or 3 digits
    if (idx < subtags.size()) {
        if (subtags[idx].size() == 2) {
            bool all_alpha = true;
            for (char c : subtags[idx]) {
                if (!IsAsciiAlpha(c)) { all_alpha = false; break; }
            }
            if (all_alpha) {
                result.region = ToUpperAscii(subtags[idx]);
                idx++;
            }
        } else if (subtags[idx].size() == 3) {
            bool all_digits = true;
            for (char c : subtags[idx]) {
                if (!IsAsciiDigit(c)) { all_digits = false; break; }
            }
            if (all_digits) {
                result.region = subtags[idx];
                idx++;
            }
        }
    }

    // 4. Variants: 5-8 chars or 4 chars starting with digit
    while (idx < subtags.size()) {
        const auto& s = subtags[idx];
        if (s.size() == 1) break; // Start of extension or privateuse
        if ((s.size() >= 5 && s.size() <= 8) || (s.size() == 4 && IsAsciiDigit(s[0]))) {
            result.variants.push_back(ToLowerAscii(s));
            idx++;
        } else {
            break;
        }
    }

    // 5. Extensions and Private Use
    while (idx < subtags.size()) {
        const auto& s = subtags[idx];
        if (s.size() != 1) {
            result.is_valid = false;
            return result;
        }
        char singleton = static_cast<char>(std::tolower(static_cast<unsigned char>(s[0])));
        idx++;
        if (singleton == 'x') {
            // Private use
            std::string priv;
            while (idx < subtags.size() && subtags[idx].size() >= 1 && subtags[idx].size() <= 8) {
                if (!priv.empty()) priv += "-";
                priv += ToLowerAscii(subtags[idx]);
                idx++;
            }
            result.privateuse = priv;
            break;
        } else if (singleton == 'u') {
            // Unicode locale extension
            while (idx < subtags.size() && subtags[idx].size() >= 2) {
                std::string key = ToLowerAscii(subtags[idx++]);
                std::string val = "";
                if (idx < subtags.size() && subtags[idx].size() >= 3) {
                    val = ToLowerAscii(subtags[idx++]);
                }
                result.extensions[key] = val;
            }
        } else {
            // Other extension
            while (idx < subtags.size() && subtags[idx].size() >= 2) {
                idx++;
            }
        }
    }

    // Build canonical tag
    std::string canon = result.language;
    if (!result.script.empty()) {
        canon += "-" + result.script;
    }
    if (!result.region.empty()) {
        canon += "-" + result.region;
    }
    for (const auto& v : result.variants) {
        canon += "-" + v;
    }
    if (!result.extensions.empty()) {
        canon += "-u";
        for (const auto& [k, v] : result.extensions) {
            canon += "-" + k;
            if (!v.empty()) canon += "-" + v;
        }
    }
    if (!result.privateuse.empty()) {
        canon += "-x-" + result.privateuse;
    }

    result.canonical_tag = canon;
    result.is_valid = true;
    return result;
}

std::string BCP47Locale::Canonicalize(std::string_view tag) {
    auto parsed = Parse(tag);
    if (!parsed.is_valid) return "";
    return parsed.canonical_tag;
}

bool BCP47Locale::IsValid(std::string_view tag) {
    return Parse(tag).is_valid;
}

// ============================================================================
// Supported Values of Key (ECMA-402 §19.2.2)
// ============================================================================

static const std::vector<std::string>& GetSupportedCalendars() {
    static const std::vector<std::string> list = {
        "buddhist", "chinese", "coptic", "dangi", "ethioaa", "ethiopic", "gregory",
        "hebrew", "indian", "islamic", "islamic-civil", "islamic-rgsa", "islamic-tbla",
        "islamic-umalqura", "iso8601", "japanese", "persian", "roc"
    };
    return list;
}

static const std::vector<std::string>& GetSupportedCollations() {
    static const std::vector<std::string> list = {
        "compat", "dict", "ducet", "emoji", "eor", "phonebk", "phonetic",
        "pinyin", "reformed", "search", "searchjl", "stroke", "trad", "unihan", "zhuyin"
    };
    return list;
}

static const std::vector<std::string>& GetSupportedCurrencies() {
    static const std::vector<std::string> list = {
        "AED", "AFN", "ALL", "AMD", "ANG", "AOA", "ARS", "AUD", "AWG", "AZN",
        "BAM", "BBD", "BDT", "BGN", "BHD", "BIF", "BMD", "BND", "BOB", "BRL",
        "BSD", "BTN", "BWP", "BYN", "BZD", "CAD", "CDF", "CHF", "CLP", "CNY",
        "COP", "CRC", "CUC", "CUP", "CVE", "CZK", "DJF", "DKK", "DOP", "DZD",
        "EGP", "ERN", "ETB", "EUR", "FJD", "FKP", "GBP", "GEL", "GHS", "GIP",
        "GMD", "GNF", "GTQ", "GYD", "HKD", "HNL", "HRK", "HTG", "HUF", "IDR",
        "ILS", "INR", "IQD", "IRR", "ISK", "JMD", "JOD", "JPY", "KES", "KGS",
        "KHR", "KMF", "KPW", "KRW", "KWD", "KYD", "KZT", "LAK", "LBP", "LKR",
        "LRD", "LSL", "LYD", "MAD", "MDL", "MGA", "MKD", "MMK", "MNT", "MOP",
        "MRU", "MUR", "MVR", "MWK", "MXN", "MYR", "MZN", "NAD", "NGN", "NIO",
        "NOK", "NPR", "NZD", "OMR", "PAB", "PEN", "PGK", "PHP", "PKR", "PLN",
        "PYG", "QAR", "RON", "RSD", "RUB", "RWF", "SAR", "SBD", "SCR", "SDG",
        "SEK", "SGD", "SHP", "SLL", "SOS", "SRD", "SSP", "STN", "SVC", "SYP",
        "SZL", "THB", "TJX", "TJS", "TMT", "TND", "TOP", "TRY", "TTD", "TWD",
        "TZS", "UAH", "UGX", "USD", "UYU", "UZS", "VES", "VND", "VUV", "WST",
        "XAF", "XCD", "XOF", "XPF", "YER", "ZAR", "ZMW", "ZWL"
    };
    return list;
}

static const std::vector<std::string>& GetSupportedNumberingSystems() {
    static const std::vector<std::string> list = {
        "arab", "arabext", "bali", "beng", "deva", "fullwide", "gujr", "guru",
        "hanidec", "khmr", "knda", "laoo", "latn", "limb", "mlym", "mong",
        "mymr", "orya", "tamldec", "telu", "thai", "tibt"
    };
    return list;
}

static const std::vector<std::string>& GetSupportedTimeZones() {
    static const std::vector<std::string> list = {
        "Africa/Cairo", "Africa/Johannesburg", "Africa/Lagos", "America/Anchorage",
        "America/Argentina/Buenos_Aires", "America/Chicago", "America/Denver",
        "America/Los_Angeles", "America/New_York", "America/Sao_Paulo", "America/Toronto",
        "America/Vancouver", "Asia/Bangkok", "Asia/Dubai", "Asia/Hong_Kong",
        "Asia/Kolkata", "Asia/Seoul", "Asia/Shanghai", "Asia/Singapore", "Asia/Tokyo",
        "Australia/Sydney", "Europe/Berlin", "Europe/London", "Europe/Madrid",
        "Europe/Paris", "Europe/Rome", "Pacific/Auckland", "Pacific/Honolulu", "UTC"
    };
    return list;
}

static const std::vector<std::string>& GetSupportedUnits() {
    static const std::vector<std::string> list = {
        "acre", "bit", "byte", "celsius", "centimeter", "day", "degree",
        "fahrenheit", "foot", "gallon", "gigabit", "gigabyte", "gram", "hectare",
        "hour", "inch", "kilobit", "kilobyte", "kilogram", "kilometer", "liter",
        "megabit", "megabyte", "meter", "mile", "mile-scandinavian", "milliliter",
        "millimeter", "millisecond", "minute", "month", "ounce", "percent",
        "petabyte", "pound", "second", "stone", "terabit", "terabyte", "week",
        "yard", "year"
    };
    return list;
}

// Helper to make a JSArray from std::vector<std::string>
static JSArray* MakeStringArray(const std::vector<std::string>& strings, Realm& realm) {
    Shape* root = realm.GetRootShape();
    auto* arr = AllocateRuntime<JSArray>(root, strings.size());
    if (realm.GetArrayPrototype()) {
        arr->SetPrototype(realm.GetArrayPrototype());
    }
    for (size_t i = 0; i < strings.size(); ++i) {
        arr->SetElement(i, TaggedValue::FromHeapObject(AllocateRuntime<JSString>(strings[i])));
    }
    return arr;
}

// Canonicalize and deduplicate input locales
static std::vector<std::string> CanonicalizeLocaleList(TaggedValue locales_val) {
    std::vector<std::string> result;
    std::unordered_set<std::string> seen;

    if (locales_val.IsUndefined()) {
        return result;
    }

    auto process_tag = [&](std::string_view tag) {
        auto bcp = BCP47Locale::Parse(tag);
        if (!bcp.is_valid) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(
                    TaggedValue::FromHeapObject(AllocateRuntime<JSError>("RangeError", "Invalid language tag: " + std::string(tag))));
            }
            return false;
        }
        if (seen.find(bcp.canonical_tag) == seen.end()) {
            seen.insert(bcp.canonical_tag);
            result.push_back(bcp.canonical_tag);
        }
        return true;
    };

    if (locales_val.IsHeapObject()) {
        auto* ho = locales_val.AsHeapObject();
        if (ho->IsString()) {
            process_tag(static_cast<JSString*>(ho)->View());
        } else if (ho->IsArray()) {
            auto* arr = static_cast<JSArray*>(ho);
            for (size_t i = 0; i < arr->Length(); ++i) {
                TaggedValue el = arr->GetElement(i);
                std::string s = el.ToString();
                if (!process_tag(s)) return {};
            }
        } else {
            std::string s = locales_val.ToString();
            process_tag(s);
        }
    } else if (locales_val.IsString()) {
        process_tag(locales_val.ToString());
    }

    return result;
}

// ============================================================================
// Number Formatting Implementation
// ============================================================================

struct LocaleNumberSymbols {
    std::string decimal_sep{"."};
    std::string group_sep{","};
    std::string currency_symbol{"$"};
    bool currency_prefix{true};
    bool indian_grouping{false};
};

static LocaleNumberSymbols GetLocaleSymbols(std::string_view locale, std::string_view currency = "USD") {
    LocaleNumberSymbols s;
    std::string lang = "en";
    if (locale.size() >= 2) lang = ToLowerAscii(locale.substr(0, 2));

    if (lang == "de") {
        s.decimal_sep = ",";
        s.group_sep = ".";
        s.currency_prefix = false;
    } else if (lang == "fr") {
        s.decimal_sep = ",";
        s.group_sep = " ";
        s.currency_prefix = false;
    } else if (lang == "es" || lang == "it") {
        s.decimal_sep = ",";
        s.group_sep = ".";
        s.currency_prefix = false;
    } else if (lang == "hi" || (lang == "en" && locale.find("IN") != std::string::npos)) {
        s.decimal_sep = ".";
        s.group_sep = ",";
        s.indian_grouping = true;
    } else {
        s.decimal_sep = ".";
        s.group_sep = ",";
        s.currency_prefix = true;
    }

    if (currency == "EUR") {
        s.currency_symbol = "\xE2\x82\xAC"; // €
    } else if (currency == "GBP") {
        s.currency_symbol = "\xC2\xA3"; // £
    } else if (currency == "JPY" || currency == "CNY") {
        s.currency_symbol = "\xC2\xA5"; // ¥
    } else if (currency == "INR") {
        s.currency_symbol = "\xE2\x82\xB9"; // ₹
    } else if (currency == "USD") {
        s.currency_symbol = "$";
    } else if (!currency.empty()) {
        s.currency_symbol = std::string(currency);
    }
    return s;
}

static std::string FormatDoubleWithDigits(double val, int min_frac, int max_frac, int min_int) {
    if (std::isnan(val)) return "NaN";
    if (std::isinf(val)) return val < 0 ? "-Infinity" : "Infinity";

    bool is_neg = std::signbit(val);
    double abs_val = std::abs(val);

    // Round according to max_frac
    double factor = std::pow(10.0, max_frac);
    double rounded = std::round(abs_val * factor) / factor;

    std::ostringstream ss;
    ss << std::fixed << std::setprecision(max_frac) << rounded;
    std::string s = ss.str();

    // Trim unnecessary trailing zeros down to min_frac
    size_t dot = s.find('.');
    if (dot != std::string::npos) {
        size_t end = s.size();
        while (end > dot + 1 + static_cast<size_t>(min_frac) && s[end - 1] == '0') {
            end--;
        }
        if (end == dot + 1 && min_frac == 0) {
            end = dot;
        }
        s = s.substr(0, end);
    }

    // Pad integer part with leading zeros if needed
    size_t int_len = (dot == std::string::npos) ? s.size() : dot;
    if (int_len < static_cast<size_t>(min_int)) {
        std::string pad(static_cast<size_t>(min_int) - int_len, '0');
        s = pad + s;
    }

    return (is_neg ? "-" : "") + s;
}

static std::string ApplyGrouping(std::string_view int_str, std::string_view group_sep, bool indian_grouping) {
    if (int_str.empty()) return "";
    bool is_neg = (int_str[0] == '-');
    std::string digits = is_neg ? std::string(int_str.substr(1)) : std::string(int_str);

    if (digits.size() <= 3) {
        return (is_neg ? "-" : "") + digits;
    }

    std::string res;
    if (indian_grouping) {
        // Last 3 digits, then groups of 2
        size_t n = digits.size();
        res = digits.substr(n - 3);
        size_t pos = n - 3;
        while (pos > 0) {
            size_t take = (pos >= 2) ? 2 : pos;
            res = digits.substr(pos - take, take) + std::string(group_sep) + res;
            pos -= take;
        }
    } else {
        // Standard groups of 3 from right to left
        int count = 0;
        for (int i = static_cast<int>(digits.size()) - 1; i >= 0; --i) {
            if (count == 3) {
                res = std::string(group_sep) + res;
                count = 0;
            }
            res = digits[static_cast<size_t>(i)] + res;
            count++;
        }
    }

    return (is_neg ? "-" : "") + res;
}

static std::string FormatNumberInternal(double val, const NumberFormatOptions& opts) {
    if (std::isnan(val)) return "NaN";
    if (std::isinf(val)) return val < 0 ? "-Infinity" : "Infinity";

    LocaleNumberSymbols sym = GetLocaleSymbols(opts.locale, opts.currency);

    double target_val = val;
    if (opts.style == "percent") {
        target_val = val * 100.0;
    }

    bool is_neg = std::signbit(target_val);
    double abs_val = std::abs(target_val);

    std::string formatted_num = FormatDoubleWithDigits(abs_val, opts.minimum_fraction_digits, opts.maximum_fraction_digits, opts.minimum_integer_digits);

    std::string int_part = formatted_num;
    std::string frac_part = "";
    size_t dot_pos = formatted_num.find('.');
    if (dot_pos != std::string::npos) {
        int_part = formatted_num.substr(0, dot_pos);
        frac_part = formatted_num.substr(dot_pos + 1);
    }

    if (opts.use_grouping) {
        int_part = ApplyGrouping(int_part, sym.group_sep, sym.indian_grouping);
    }

    std::string number_str = int_part;
    if (!frac_part.empty()) {
        number_str += sym.decimal_sep + frac_part;
    }

    std::string sign_str = "";
    if (is_neg) {
        sign_str = "-";
    } else if (opts.sign_display == "always") {
        sign_str = "+";
    }

    if (opts.style == "currency") {
        std::string curr = sym.currency_symbol;
        if (opts.currency_display == "code") curr = opts.currency;
        if (sym.currency_prefix) {
            return sign_str + curr + (opts.currency_display == "code" ? " " : "") + number_str;
        } else {
            return sign_str + number_str + " " + curr;
        }
    } else if (opts.style == "percent") {
        if (!sym.currency_prefix) {
            return sign_str + number_str + " %";
        }
        return sign_str + number_str + "%";
    } else if (opts.style == "unit" && !opts.unit.empty()) {
        return sign_str + number_str + " " + opts.unit;
    }

    return sign_str + number_str;
}

// ============================================================================
// Date Formatting Helpers
// ============================================================================

struct BrokenDownDate {
    int year{1970};
    int month{1}; // 1..12
    int day{1};   // 1..31
    int hour{0};  // 0..23
    int minute{0};// 0..59
    int second{0};// 0..59
    int weekday{4}; // 0 = Sun, 1 = Mon, ..., 6 = Sat
    int ms{0};
};

static BrokenDownDate EpochMsToUTC(double epoch_ms) {
    BrokenDownDate d;
    if (std::isnan(epoch_ms) || std::isinf(epoch_ms)) return d;

    int64_t total_ms = static_cast<int64_t>(std::floor(epoch_ms));
    int64_t total_sec = total_ms / 1000;
    int ms = static_cast<int>(total_ms % 1000);
    if (ms < 0) { ms += 1000; total_sec--; }
    d.ms = ms;

    // Day calculations per Gregorian calendar
    int64_t days = total_sec / 86400;
    int64_t day_sec = total_sec % 86400;
    if (day_sec < 0) { day_sec += 86400; days--; }

    d.hour = static_cast<int>(day_sec / 3600);
    d.minute = static_cast<int>((day_sec % 3600) / 60);
    d.second = static_cast<int>(day_sec % 60);

    // 1970-01-01 was Thursday (4)
    int wd = static_cast<int>((days + 4) % 7);
    if (wd < 0) wd += 7;
    d.weekday = wd;

    // Gregorian year calculation
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = static_cast<unsigned>(z - era * 146097);
    unsigned yoe = (doe - doe / 1024 + doe / 1460 - doe / 36524) / 365;
    int64_t y = static_cast<int64_t>(yoe) + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned day = doy - (153 * mp + 2) / 5 + 1;
    unsigned month = mp < 10 ? mp + 3 : mp - 9;
    if (month <= 2) y++;

    d.year = static_cast<int>(y);
    d.month = static_cast<int>(month);
    d.day = static_cast<int>(day);
    return d;
}

static const char* kEnglishMonthsLong[] = {
    "January", "February", "March", "April", "May", "June",
    "July", "August", "September", "October", "November", "December"
};
static const char* kEnglishMonthsShort[] = {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};
static const char* kGermanMonthsLong[] = {
    "Januar", "Februar", "M\xC3\xA4rz", "April", "Mai", "Juni",
    "Juli", "August", "September", "Oktober", "November", "Dezember"
};
static const char* kGermanMonthsShort[] = {
    "Jan.", "Feb.", "M\xC3\xA4rz", "Apr.", "Mai", "Juni",
    "Juli", "Aug.", "Sept.", "Okt.", "Nov.", "Dez."
};

static std::string FormatDateTimeInternal(double epoch_ms, const DateTimeFormatOptions& opts) {
    if (std::isnan(epoch_ms)) return "Invalid Date";
    BrokenDownDate d = EpochMsToUTC(epoch_ms);

    std::string lang = "en";
    if (opts.locale.size() >= 2) lang = ToLowerAscii(opts.locale.substr(0, 2));

    std::string year_str = std::to_string(d.year);
    std::string month_num = std::to_string(d.month);
    std::string month_2d = (d.month < 10 ? "0" : "") + month_num;
    std::string day_num = std::to_string(d.day);
    std::string day_2d = (d.day < 10 ? "0" : "") + day_num;

    std::string month_name = kEnglishMonthsLong[d.month - 1];
    std::string month_short = kEnglishMonthsShort[d.month - 1];
    if (lang == "de") {
        month_name = kGermanMonthsLong[d.month - 1];
        month_short = kGermanMonthsShort[d.month - 1];
    }

    std::string date_part = "";
    if (opts.date_style == "full" || opts.date_style == "long") {
        if (lang == "de") {
            date_part = day_num + ". " + month_name + " " + year_str;
        } else {
            date_part = month_name + " " + day_num + ", " + year_str;
        }
    } else if (opts.date_style == "medium") {
        if (lang == "de") {
            date_part = day_num + ". " + month_short + " " + year_str;
        } else {
            date_part = month_short + " " + day_num + ", " + year_str;
        }
    } else if (opts.date_style == "short" || (opts.date_style.empty() && opts.time_style.empty())) {
        if (lang == "de") {
            date_part = day_num + "." + month_num + "." + year_str;
        } else if (lang == "fr" || (opts.locale.find("GB") != std::string::npos)) {
            date_part = day_2d + "/" + month_2d + "/" + year_str;
        } else if (lang == "ja" || lang == "zh") {
            date_part = year_str + "/" + month_2d + "/" + day_2d;
        } else {
            date_part = month_num + "/" + day_num + "/" + year_str;
        }
    }

    std::string time_part = "";
    if (!opts.time_style.empty()) {
        int h = d.hour;
        bool pm = (h >= 12);
        std::string am_pm = pm ? " PM" : " AM";
        if (opts.hour12) {
            h = h % 12;
            if (h == 0) h = 12;
        }
        std::string h_str = std::to_string(h);
        std::string m_str = (d.minute < 10 ? "0" : "") + std::to_string(d.minute);
        std::string s_str = (d.second < 10 ? "0" : "") + std::to_string(d.second);

        time_part = h_str + ":" + m_str + ":" + s_str;
        if (opts.hour12) {
            time_part += am_pm;
        }
    }

    if (!date_part.empty() && !time_part.empty()) {
        return date_part + ", " + time_part;
    }
    if (!date_part.empty()) return date_part;
    if (!time_part.empty()) return time_part;
    return date_part;
}

// ============================================================================
// Collator Implementation
// ============================================================================

static int NaturalCompare(std::string_view a, std::string_view b, bool numeric, bool case_sensitive) {
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (numeric && IsAsciiDigit(a[i]) && IsAsciiDigit(b[j])) {
            // Extract integer sequences
            size_t start_a = i;
            while (i < a.size() && IsAsciiDigit(a[i])) i++;
            size_t start_b = j;
            while (j < b.size() && IsAsciiDigit(b[j])) j++;

            std::string_view num_a = a.substr(start_a, i - start_a);
            std::string_view num_b = b.substr(start_b, j - start_b);

            // Strip leading zeros
            while (num_a.size() > 1 && num_a[0] == '0') num_a.remove_prefix(1);
            while (num_b.size() > 1 && num_b[0] == '0') num_b.remove_prefix(1);

            if (num_a.size() != num_b.size()) {
                return num_a.size() < num_b.size() ? -1 : 1;
            }
            if (num_a != num_b) {
                return num_a < num_b ? -1 : 1;
            }
            continue;
        }

        char ca = a[i];
        char cb = b[j];
        if (!case_sensitive) {
            ca = static_cast<char>(std::tolower(static_cast<unsigned char>(ca)));
            cb = static_cast<char>(std::tolower(static_cast<unsigned char>(cb)));
        }
        if (ca != cb) {
            return ca < cb ? -1 : 1;
        }
        i++;
        j++;
    }

    if (i < a.size()) return 1;
    if (j < b.size()) return -1;
    return 0;
}

// ============================================================================
// PluralRules Implementation
// ============================================================================

static std::string SelectPlural(double val, const PluralRulesOptions& opts) {
    double abs_val = std::abs(val);
    int64_t n = static_cast<int64_t>(abs_val);
    std::string lang = "en";
    if (opts.locale.size() >= 2) lang = ToLowerAscii(opts.locale.substr(0, 2));

    if (opts.type == "ordinal") {
        if (lang == "en") {
            int64_t mod10 = n % 10;
            int64_t mod100 = n % 100;
            if (mod10 == 1 && mod100 != 11) return "one";
            if (mod10 == 2 && mod100 != 12) return "two";
            if (mod10 == 3 && mod100 != 13) return "few";
            return "other";
        }
        return "other";
    }

    // Cardinal
    if (lang == "fr") {
        return (n == 0 || n == 1) ? "one" : "other";
    }
    if (lang == "ru") {
        int64_t mod10 = n % 10;
        int64_t mod100 = n % 100;
        if (mod10 == 1 && mod100 != 11) return "one";
        if (mod10 >= 2 && mod10 <= 4 && !(mod100 >= 12 && mod100 <= 14)) return "few";
        if (mod10 == 0 || (mod10 >= 5 && mod10 <= 9) || (mod100 >= 11 && mod100 <= 14)) return "many";
        return "other";
    }
    if (lang == "ar") {
        if (n == 0) return "zero";
        if (n == 1) return "one";
        if (n == 2) return "two";
        int64_t mod100 = n % 100;
        if (mod100 >= 3 && mod100 <= 10) return "few";
        if (mod100 >= 11 && mod100 <= 99) return "many";
        return "other";
    }

    // Default English / German
    return (n == 1) ? "one" : "other";
}

// ============================================================================
// RelativeTimeFormat Implementation
// ============================================================================

static std::string FormatRelativeTime(double val, std::string_view unit_in, const RelativeTimeFormatOptions& opts) {
    std::string unit = ToLowerAscii(unit_in);
    if (!unit.empty() && unit.back() == 's') unit.pop_back(); // "days" -> "day"

    int64_t v = static_cast<int64_t>(val);
    if (opts.numeric == "auto") {
        if (unit == "day") {
            if (v == 0) return "today";
            if (v == -1) return "yesterday";
            if (v == 1) return "tomorrow";
        } else if (unit == "year") {
            if (v == 0) return "this year";
            if (v == -1) return "last year";
            if (v == 1) return "next year";
        } else if (unit == "second" && v == 0) {
            return "now";
        }
    }

    std::string u_display = unit + (std::abs(v) == 1 ? "" : "s");
    if (val < 0) {
        return std::to_string(-v) + " " + u_display + " ago";
    } else {
        return "in " + std::to_string(v) + " " + u_display;
    }
}

// ============================================================================
// ListFormat Implementation
// ============================================================================

static std::string FormatListInternal(const std::vector<std::string>& list, const ListFormatOptions& opts) {
    if (list.empty()) return "";
    if (list.size() == 1) return list[0];

    std::string conj = " and ";
    if (opts.type == "disjunction") {
        conj = " or ";
    } else if (opts.type == "unit") {
        conj = ", ";
    }

    std::string lang = "en";
    if (opts.locale.size() >= 2) lang = ToLowerAscii(opts.locale.substr(0, 2));
    if (lang == "de") {
        conj = (opts.type == "disjunction") ? " oder " : " und ";
    } else if (lang == "fr") {
        conj = (opts.type == "disjunction") ? " ou " : " et ";
    } else if (lang == "es") {
        conj = (opts.type == "disjunction") ? " o " : " y ";
    }

    if (list.size() == 2) {
        return list[0] + conj + list[1];
    }

    std::string res;
    for (size_t i = 0; i < list.size(); ++i) {
        if (i > 0) {
            if (i == list.size() - 1) {
                if (opts.type == "unit" || lang == "de" || lang == "fr") {
                    res += conj;
                } else {
                    res += "," + conj;
                }
            } else {
                res += ", ";
            }
        }
        res += list[i];
    }
    return res;
}

// ============================================================================
// Realm Intrinsics Initialization: Intl, Date, Number
// ============================================================================

void InitializeIntl(Realm& realm) {
    Shape* root = realm.GetRootShape();
    uint32_t& next_sid = realm.NextShapeId();

    auto make_native = [&realm, root](std::string_view name, auto cb) -> JSNativeFunction* {
        return AllocateRuntime<JSNativeFunction>(name, cb, root);
    };

    auto make_obj = [&realm, root]() -> JSObject* {
        return AllocateRuntime<JSObject>(root);
    };

    auto* intl_obj = make_obj();

    // 1. Intl.getCanonicalLocales
    intl_obj->SetNamedProperty("getCanonicalLocales", TaggedValue::FromHeapObject(
        make_native("getCanonicalLocales", [&realm](const std::vector<TaggedValue>& args) -> TaggedValue {
            TaggedValue val = args.empty() ? TaggedValue::Undefined() : args[0];
            auto canon = CanonicalizeLocaleList(val);
            if (Interpreter::Current() && Interpreter::Current()->HasPendingException()) {
                return TaggedValue::Undefined();
            }
            return TaggedValue::FromHeapObject(MakeStringArray(canon, realm));
        })), next_sid);

    // 2. Intl.supportedValuesOf
    intl_obj->SetNamedProperty("supportedValuesOf", TaggedValue::FromHeapObject(
        make_native("supportedValuesOf", [&realm](const std::vector<TaggedValue>& args) -> TaggedValue {
            if (args.empty()) {
                if (Interpreter::Current()) {
                    Interpreter::Current()->SetPendingException(
                        TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "missing key argument to Intl.supportedValuesOf")));
                }
                return TaggedValue::Undefined();
            }
            std::string key = args[0].ToString();
            if (key == "calendar") {
                return TaggedValue::FromHeapObject(MakeStringArray(GetSupportedCalendars(), realm));
            } else if (key == "collation") {
                return TaggedValue::FromHeapObject(MakeStringArray(GetSupportedCollations(), realm));
            } else if (key == "currency") {
                return TaggedValue::FromHeapObject(MakeStringArray(GetSupportedCurrencies(), realm));
            } else if (key == "numberingSystem") {
                return TaggedValue::FromHeapObject(MakeStringArray(GetSupportedNumberingSystems(), realm));
            } else if (key == "timeZone") {
                return TaggedValue::FromHeapObject(MakeStringArray(GetSupportedTimeZones(), realm));
            } else if (key == "unit") {
                return TaggedValue::FromHeapObject(MakeStringArray(GetSupportedUnits(), realm));
            }

            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(
                    TaggedValue::FromHeapObject(AllocateRuntime<JSError>("RangeError", "Invalid key: " + key)));
            }
            return TaggedValue::Undefined();
        })), next_sid);

    // 3. Intl.NumberFormat
    auto* num_fmt_proto = make_obj();
    auto* num_fmt_ctor = make_native("NumberFormat", [&realm, num_fmt_proto, root, &next_sid](const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* instance = AllocateRuntime<JSObject>(root);
        instance->SetPrototype(num_fmt_proto);

        NumberFormatOptions opts;
        if (!args.empty() && !args[0].IsUndefined()) {
            auto canon = CanonicalizeLocaleList(args[0]);
            if (!canon.empty()) opts.locale = canon[0];
        }

        if (args.size() > 1 && args[1].IsHeapObject() && args[1].AsHeapObject()->IsJSObject()) {
            auto* o = static_cast<JSObject*>(args[1].AsHeapObject());
            if (o->HasNamedProperty("style")) opts.style = o->GetNamedProperty("style").ToString();
            if (o->HasNamedProperty("currency")) opts.currency = ToUpperAscii(o->GetNamedProperty("currency").ToString());
            if (o->HasNamedProperty("currencyDisplay")) opts.currency_display = o->GetNamedProperty("currencyDisplay").ToString();
            if (o->HasNamedProperty("useGrouping")) opts.use_grouping = o->GetNamedProperty("useGrouping").ToBoolean();
            if (o->HasNamedProperty("minimumFractionDigits")) {
                opts.minimum_fraction_digits = static_cast<int>(o->GetNamedProperty("minimumFractionDigits").AsNumber());
            }
            if (o->HasNamedProperty("maximumFractionDigits")) {
                opts.maximum_fraction_digits = static_cast<int>(o->GetNamedProperty("maximumFractionDigits").AsNumber());
            }
            if (o->HasNamedProperty("notation")) opts.notation = o->GetNamedProperty("notation").ToString();
            if (o->HasNamedProperty("signDisplay")) opts.sign_display = o->GetNamedProperty("signDisplay").ToString();
            if (o->HasNamedProperty("unit")) opts.unit = o->GetNamedProperty("unit").ToString();
        }

        if (opts.style == "currency" && opts.currency.empty()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(
                    TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "currency option is required when style is currency")));
            }
            return TaggedValue::Undefined();
        }

        if (opts.style == "currency" && opts.minimum_fraction_digits == 0 && opts.maximum_fraction_digits == 3) {
            opts.minimum_fraction_digits = 2;
            opts.maximum_fraction_digits = 2;
        }

        // Store options in properties
        instance->SetNamedProperty("__locale__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.locale)), next_sid);
        instance->SetNamedProperty("__style__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.style)), next_sid);
        instance->SetNamedProperty("__currency__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.currency)), next_sid);
        instance->SetNamedProperty("__currencyDisplay__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.currency_display)), next_sid);
        instance->SetNamedProperty("__useGrouping__", TaggedValue::FromBoolean(opts.use_grouping), next_sid);
        instance->SetNamedProperty("__minFrac__", TaggedValue::FromSmi(opts.minimum_fraction_digits), next_sid);
        instance->SetNamedProperty("__maxFrac__", TaggedValue::FromSmi(opts.maximum_fraction_digits), next_sid);
        instance->SetNamedProperty("__notation__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.notation)), next_sid);
        instance->SetNamedProperty("__signDisplay__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.sign_display)), next_sid);
        instance->SetNamedProperty("__unit__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.unit)), next_sid);

        return TaggedValue::FromHeapObject(instance);
    });

    auto extract_num_opts = [](JSObject* inst) -> NumberFormatOptions {
        NumberFormatOptions opts;
        if (inst->HasNamedProperty("__locale__")) opts.locale = inst->GetNamedProperty("__locale__").ToString();
        if (inst->HasNamedProperty("__style__")) opts.style = inst->GetNamedProperty("__style__").ToString();
        if (inst->HasNamedProperty("__currency__")) opts.currency = inst->GetNamedProperty("__currency__").ToString();
        if (inst->HasNamedProperty("__currencyDisplay__")) opts.currency_display = inst->GetNamedProperty("__currencyDisplay__").ToString();
        if (inst->HasNamedProperty("__useGrouping__")) opts.use_grouping = inst->GetNamedProperty("__useGrouping__").ToBoolean();
        if (inst->HasNamedProperty("__minFrac__")) opts.minimum_fraction_digits = static_cast<int>(inst->GetNamedProperty("__minFrac__").AsNumber());
        if (inst->HasNamedProperty("__maxFrac__")) opts.maximum_fraction_digits = static_cast<int>(inst->GetNamedProperty("__maxFrac__").AsNumber());
        if (inst->HasNamedProperty("__notation__")) opts.notation = inst->GetNamedProperty("__notation__").ToString();
        if (inst->HasNamedProperty("__signDisplay__")) opts.sign_display = inst->GetNamedProperty("__signDisplay__").ToString();
        if (inst->HasNamedProperty("__unit__")) opts.unit = inst->GetNamedProperty("__unit__").ToString();
        return opts;
    };

    num_fmt_proto->SetNamedProperty("format", TaggedValue::FromHeapObject(
        make_native("format", [extract_num_opts](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            NumberFormatOptions opts = extract_num_opts(inst);
            double val = args.empty() ? 0.0 : args[0].AsNumber();
            std::string res = FormatNumberInternal(val, opts);
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(res));
        })), next_sid);

    num_fmt_proto->SetNamedProperty("formatToParts", TaggedValue::FromHeapObject(
        make_native("formatToParts", [&realm, root, extract_num_opts, &next_sid](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            NumberFormatOptions opts = extract_num_opts(inst);
            double val = args.empty() ? 0.0 : args[0].AsNumber();
            std::string formatted = FormatNumberInternal(val, opts);

            auto* arr = AllocateRuntime<JSArray>(root);
            if (realm.GetArrayPrototype()) arr->SetPrototype(realm.GetArrayPrototype());

            auto add_part = [root, arr, &next_sid](std::string_view type, std::string_view v) {
                auto* p = AllocateRuntime<JSObject>(root);
                p->SetNamedProperty("type", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(type)), next_sid);
                p->SetNamedProperty("value", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(v)), next_sid);
                arr->Push(TaggedValue::FromHeapObject(p));
            };

            LocaleNumberSymbols sym = GetLocaleSymbols(opts.locale, opts.currency);
            // Parse formatted string into parts
            size_t i = 0;
            while (i < formatted.size()) {
                if (!sym.currency_symbol.empty() && formatted.compare(i, sym.currency_symbol.size(), sym.currency_symbol) == 0) {
                    add_part("currency", sym.currency_symbol);
                    i += sym.currency_symbol.size();
                } else if (!sym.group_sep.empty() && formatted.compare(i, sym.group_sep.size(), sym.group_sep) == 0) {
                    add_part("group", sym.group_sep);
                    i += sym.group_sep.size();
                } else if (!sym.decimal_sep.empty() && formatted.compare(i, sym.decimal_sep.size(), sym.decimal_sep) == 0) {
                    add_part("decimal", sym.decimal_sep);
                    i += sym.decimal_sep.size();
                } else if (formatted[i] == '-' || formatted[i] == '+') {
                    add_part(formatted[i] == '-' ? "minusSign" : "plusSign", std::string(1, formatted[i]));
                    i++;
                } else if (formatted[i] == '%') {
                    add_part("percentSign", "%");
                    i++;
                } else if (formatted[i] == ' ') {
                    add_part("literal", " ");
                    i++;
                } else if (IsAsciiDigit(formatted[i])) {
                    size_t start = i;
                    while (i < formatted.size() && IsAsciiDigit(formatted[i])) i++;
                    add_part("integer", formatted.substr(start, i - start));
                } else {
                    add_part("literal", formatted.substr(i, 1));
                    i++;
                }
            }
            return TaggedValue::FromHeapObject(arr);
        })), next_sid);

    num_fmt_proto->SetNamedProperty("resolvedOptions", TaggedValue::FromHeapObject(
        make_native("resolvedOptions", [root, extract_num_opts, &next_sid](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            NumberFormatOptions opts = extract_num_opts(inst);

            auto* res = AllocateRuntime<JSObject>(root);
            res->SetNamedProperty("locale", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.locale)), next_sid);
            res->SetNamedProperty("numberingSystem", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.numbering_system)), next_sid);
            res->SetNamedProperty("style", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.style)), next_sid);
            if (!opts.currency.empty()) {
                res->SetNamedProperty("currency", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.currency)), next_sid);
                res->SetNamedProperty("currencyDisplay", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.currency_display)), next_sid);
            }
            res->SetNamedProperty("minimumIntegerDigits", TaggedValue::FromSmi(opts.minimum_integer_digits), next_sid);
            res->SetNamedProperty("minimumFractionDigits", TaggedValue::FromSmi(opts.minimum_fraction_digits), next_sid);
            res->SetNamedProperty("maximumFractionDigits", TaggedValue::FromSmi(opts.maximum_fraction_digits), next_sid);
            res->SetNamedProperty("useGrouping", TaggedValue::FromBoolean(opts.use_grouping), next_sid);
            res->SetNamedProperty("notation", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.notation)), next_sid);
            res->SetNamedProperty("signDisplay", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.sign_display)), next_sid);
            return TaggedValue::FromHeapObject(res);
        })), next_sid);

    num_fmt_ctor->SetNamedProperty("supportedLocalesOf", TaggedValue::FromHeapObject(
        make_native("supportedLocalesOf", [&realm](const std::vector<TaggedValue>& args) -> TaggedValue {
            TaggedValue val = args.empty() ? TaggedValue::Undefined() : args[0];
            auto canon = CanonicalizeLocaleList(val);
            return TaggedValue::FromHeapObject(MakeStringArray(canon, realm));
        })), next_sid);
    num_fmt_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(num_fmt_proto));
    num_fmt_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(num_fmt_proto), next_sid);
    num_fmt_ctor->SetIsConstructor(true);
    intl_obj->SetNamedProperty("NumberFormat", TaggedValue::FromHeapObject(num_fmt_ctor), next_sid);

    // 4. Intl.DateTimeFormat
    auto* dt_fmt_proto = make_obj();
    auto* dt_fmt_ctor = make_native("DateTimeFormat", [&realm, dt_fmt_proto, root, &next_sid](const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* instance = AllocateRuntime<JSObject>(root);
        instance->SetPrototype(dt_fmt_proto);

        DateTimeFormatOptions opts;
        if (!args.empty() && !args[0].IsUndefined()) {
            auto canon = CanonicalizeLocaleList(args[0]);
            if (!canon.empty()) opts.locale = canon[0];
        }

        if (args.size() > 1 && args[1].IsHeapObject() && args[1].AsHeapObject()->IsJSObject()) {
            auto* o = static_cast<JSObject*>(args[1].AsHeapObject());
            if (o->HasNamedProperty("dateStyle")) opts.date_style = o->GetNamedProperty("dateStyle").ToString();
            if (o->HasNamedProperty("timeStyle")) opts.time_style = o->GetNamedProperty("timeStyle").ToString();
            if (o->HasNamedProperty("timeZone")) opts.time_zone = o->GetNamedProperty("timeZone").ToString();
            if (o->HasNamedProperty("hour12")) {
                opts.hour12 = o->GetNamedProperty("hour12").ToBoolean();
                opts.hour12_specified = true;
            }
            if (o->HasNamedProperty("year")) opts.year = o->GetNamedProperty("year").ToString();
            if (o->HasNamedProperty("month")) opts.month = o->GetNamedProperty("month").ToString();
            if (o->HasNamedProperty("day")) opts.day = o->GetNamedProperty("day").ToString();
        }

        instance->SetNamedProperty("__locale__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.locale)), next_sid);
        instance->SetNamedProperty("__calendar__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.calendar)), next_sid);
        instance->SetNamedProperty("__timeZone__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.time_zone)), next_sid);
        instance->SetNamedProperty("__dateStyle__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.date_style)), next_sid);
        instance->SetNamedProperty("__timeStyle__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.time_style)), next_sid);
        instance->SetNamedProperty("__hour12__", TaggedValue::FromBoolean(opts.hour12), next_sid);

        return TaggedValue::FromHeapObject(instance);
    });

    auto extract_dt_opts = [](JSObject* inst) -> DateTimeFormatOptions {
        DateTimeFormatOptions opts;
        if (inst->HasNamedProperty("__locale__")) opts.locale = inst->GetNamedProperty("__locale__").ToString();
        if (inst->HasNamedProperty("__calendar__")) opts.calendar = inst->GetNamedProperty("__calendar__").ToString();
        if (inst->HasNamedProperty("__timeZone__")) opts.time_zone = inst->GetNamedProperty("__timeZone__").ToString();
        if (inst->HasNamedProperty("__dateStyle__")) opts.date_style = inst->GetNamedProperty("__dateStyle__").ToString();
        if (inst->HasNamedProperty("__timeStyle__")) opts.time_style = inst->GetNamedProperty("__timeStyle__").ToString();
        if (inst->HasNamedProperty("__hour12__")) opts.hour12 = inst->GetNamedProperty("__hour12__").ToBoolean();
        return opts;
    };

    dt_fmt_proto->SetNamedProperty("format", TaggedValue::FromHeapObject(
        make_native("format", [extract_dt_opts](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            DateTimeFormatOptions opts = extract_dt_opts(inst);

            double epoch_ms = 0.0;
            if (args.empty() || args[0].IsUndefined()) {
                epoch_ms = static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count());
            } else if (args[0].IsHeapObject() && args[0].AsHeapObject()->IsJSObject()) {
                auto* obj = static_cast<JSObject*>(args[0].AsHeapObject());
                if (obj->HasNamedProperty("__time__")) {
                    epoch_ms = obj->GetNamedProperty("__time__").AsNumber();
                } else {
                    epoch_ms = args[0].AsNumber();
                }
            } else {
                epoch_ms = args[0].AsNumber();
            }

            std::string res = FormatDateTimeInternal(epoch_ms, opts);
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(res));
        })), next_sid);

    dt_fmt_proto->SetNamedProperty("formatToParts", TaggedValue::FromHeapObject(
        make_native("formatToParts", [&realm, root, extract_dt_opts, &next_sid](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            DateTimeFormatOptions opts = extract_dt_opts(inst);

            double epoch_ms = args.empty() ? 0.0 : args[0].AsNumber();
            BrokenDownDate d = EpochMsToUTC(epoch_ms);

            auto* arr = AllocateRuntime<JSArray>(root);
            if (realm.GetArrayPrototype()) arr->SetPrototype(realm.GetArrayPrototype());

            auto add_part = [root, arr, &next_sid](std::string_view type, std::string_view v) {
                auto* p = AllocateRuntime<JSObject>(root);
                p->SetNamedProperty("type", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(type)), next_sid);
                p->SetNamedProperty("value", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(v)), next_sid);
                arr->Push(TaggedValue::FromHeapObject(p));
            };

            add_part("month", std::to_string(d.month));
            add_part("literal", "/");
            add_part("day", std::to_string(d.day));
            add_part("literal", "/");
            add_part("year", std::to_string(d.year));

            return TaggedValue::FromHeapObject(arr);
        })), next_sid);

    dt_fmt_proto->SetNamedProperty("resolvedOptions", TaggedValue::FromHeapObject(
        make_native("resolvedOptions", [root, extract_dt_opts, &next_sid](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            DateTimeFormatOptions opts = extract_dt_opts(inst);

            auto* res = AllocateRuntime<JSObject>(root);
            res->SetNamedProperty("locale", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.locale)), next_sid);
            res->SetNamedProperty("calendar", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.calendar)), next_sid);
            res->SetNamedProperty("numberingSystem", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.numbering_system)), next_sid);
            res->SetNamedProperty("timeZone", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.time_zone)), next_sid);
            if (!opts.date_style.empty()) {
                res->SetNamedProperty("dateStyle", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.date_style)), next_sid);
            }
            if (!opts.time_style.empty()) {
                res->SetNamedProperty("timeStyle", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.time_style)), next_sid);
            }
            return TaggedValue::FromHeapObject(res);
        })), next_sid);

    dt_fmt_ctor->SetNamedProperty("supportedLocalesOf", TaggedValue::FromHeapObject(
        make_native("supportedLocalesOf", [&realm](const std::vector<TaggedValue>& args) -> TaggedValue {
            TaggedValue val = args.empty() ? TaggedValue::Undefined() : args[0];
            auto canon = CanonicalizeLocaleList(val);
            return TaggedValue::FromHeapObject(MakeStringArray(canon, realm));
        })), next_sid);
    dt_fmt_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(dt_fmt_proto));
    dt_fmt_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(dt_fmt_proto), next_sid);
    dt_fmt_ctor->SetIsConstructor(true);
    intl_obj->SetNamedProperty("DateTimeFormat", TaggedValue::FromHeapObject(dt_fmt_ctor), next_sid);

    // 5. Intl.Collator
    auto* collator_proto = make_obj();
    auto* collator_ctor = make_native("Collator", [&realm, collator_proto, root, &next_sid](const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* instance = AllocateRuntime<JSObject>(root);
        instance->SetPrototype(collator_proto);

        CollatorOptions opts;
        if (!args.empty() && !args[0].IsUndefined()) {
            auto canon = CanonicalizeLocaleList(args[0]);
            if (!canon.empty()) opts.locale = canon[0];
        }

        if (args.size() > 1 && args[1].IsHeapObject() && args[1].AsHeapObject()->IsJSObject()) {
            auto* o = static_cast<JSObject*>(args[1].AsHeapObject());
            if (o->HasNamedProperty("usage")) opts.usage = o->GetNamedProperty("usage").ToString();
            if (o->HasNamedProperty("sensitivity")) opts.sensitivity = o->GetNamedProperty("sensitivity").ToString();
            if (o->HasNamedProperty("numeric")) opts.numeric = o->GetNamedProperty("numeric").ToBoolean();
            if (o->HasNamedProperty("caseFirst")) opts.case_first = o->GetNamedProperty("caseFirst").ToString();
        }

        instance->SetNamedProperty("__locale__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.locale)), next_sid);
        instance->SetNamedProperty("__usage__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.usage)), next_sid);
        instance->SetNamedProperty("__sensitivity__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.sensitivity)), next_sid);
        instance->SetNamedProperty("__numeric__", TaggedValue::FromBoolean(opts.numeric), next_sid);
        instance->SetNamedProperty("__caseFirst__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.case_first)), next_sid);

        return TaggedValue::FromHeapObject(instance);
    });

    auto extract_col_opts = [](JSObject* inst) -> CollatorOptions {
        CollatorOptions opts;
        if (inst->HasNamedProperty("__locale__")) opts.locale = inst->GetNamedProperty("__locale__").ToString();
        if (inst->HasNamedProperty("__usage__")) opts.usage = inst->GetNamedProperty("__usage__").ToString();
        if (inst->HasNamedProperty("__sensitivity__")) opts.sensitivity = inst->GetNamedProperty("__sensitivity__").ToString();
        if (inst->HasNamedProperty("__numeric__")) opts.numeric = inst->GetNamedProperty("__numeric__").ToBoolean();
        if (inst->HasNamedProperty("__caseFirst__")) opts.case_first = inst->GetNamedProperty("__caseFirst__").ToString();
        return opts;
    };

    collator_proto->SetNamedProperty("compare", TaggedValue::FromHeapObject(
        make_native("compare", [extract_col_opts](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::FromSmi(0);
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            CollatorOptions opts = extract_col_opts(inst);

            std::string a = args.empty() ? "" : args[0].ToString();
            std::string b = args.size() > 1 ? args[1].ToString() : "";

            bool case_sensitive = (opts.sensitivity == "case" || opts.sensitivity == "variant");
            int cmp = NaturalCompare(a, b, opts.numeric, case_sensitive);
            return TaggedValue::FromSmi(cmp);
        })), next_sid);

    collator_proto->SetNamedProperty("resolvedOptions", TaggedValue::FromHeapObject(
        make_native("resolvedOptions", [root, extract_col_opts, &next_sid](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            CollatorOptions opts = extract_col_opts(inst);

            auto* res = AllocateRuntime<JSObject>(root);
            res->SetNamedProperty("locale", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.locale)), next_sid);
            res->SetNamedProperty("usage", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.usage)), next_sid);
            res->SetNamedProperty("sensitivity", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.sensitivity)), next_sid);
            res->SetNamedProperty("numeric", TaggedValue::FromBoolean(opts.numeric), next_sid);
            res->SetNamedProperty("caseFirst", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.case_first)), next_sid);
            return TaggedValue::FromHeapObject(res);
        })), next_sid);

    collator_ctor->SetNamedProperty("supportedLocalesOf", TaggedValue::FromHeapObject(
        make_native("supportedLocalesOf", [&realm](const std::vector<TaggedValue>& args) -> TaggedValue {
            TaggedValue val = args.empty() ? TaggedValue::Undefined() : args[0];
            auto canon = CanonicalizeLocaleList(val);
            return TaggedValue::FromHeapObject(MakeStringArray(canon, realm));
        })), next_sid);
    collator_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(collator_proto));
    collator_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(collator_proto), next_sid);
    collator_ctor->SetIsConstructor(true);
    intl_obj->SetNamedProperty("Collator", TaggedValue::FromHeapObject(collator_ctor), next_sid);

    // 6. Intl.PluralRules
    auto* plural_proto = make_obj();
    auto* plural_ctor = make_native("PluralRules", [&realm, plural_proto, root, &next_sid](const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* instance = AllocateRuntime<JSObject>(root);
        instance->SetPrototype(plural_proto);

        PluralRulesOptions opts;
        if (!args.empty() && !args[0].IsUndefined()) {
            auto canon = CanonicalizeLocaleList(args[0]);
            if (!canon.empty()) opts.locale = canon[0];
        }

        if (args.size() > 1 && args[1].IsHeapObject() && args[1].AsHeapObject()->IsJSObject()) {
            auto* o = static_cast<JSObject*>(args[1].AsHeapObject());
            if (o->HasNamedProperty("type")) opts.type = o->GetNamedProperty("type").ToString();
        }

        instance->SetNamedProperty("__locale__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.locale)), next_sid);
        instance->SetNamedProperty("__type__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.type)), next_sid);
        return TaggedValue::FromHeapObject(instance);
    });

    plural_proto->SetNamedProperty("select", TaggedValue::FromHeapObject(
        make_native("select", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            PluralRulesOptions opts;
            if (inst->HasNamedProperty("__locale__")) opts.locale = inst->GetNamedProperty("__locale__").ToString();
            if (inst->HasNamedProperty("__type__")) opts.type = inst->GetNamedProperty("__type__").ToString();

            double n = args.empty() ? 0.0 : args[0].AsNumber();
            std::string sel = SelectPlural(n, opts);
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(sel));
        })), next_sid);

    plural_proto->SetNamedProperty("resolvedOptions", TaggedValue::FromHeapObject(
        make_native("resolvedOptions", [root, &next_sid](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            auto* res = AllocateRuntime<JSObject>(root);
            std::string loc = inst->HasNamedProperty("__locale__") ? inst->GetNamedProperty("__locale__").ToString() : "en-US";
            std::string typ = inst->HasNamedProperty("__type__") ? inst->GetNamedProperty("__type__").ToString() : "cardinal";
            res->SetNamedProperty("locale", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(loc)), next_sid);
            res->SetNamedProperty("type", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(typ)), next_sid);
            return TaggedValue::FromHeapObject(res);
        })), next_sid);

    plural_ctor->SetNamedProperty("supportedLocalesOf", TaggedValue::FromHeapObject(
        make_native("supportedLocalesOf", [&realm](const std::vector<TaggedValue>& args) -> TaggedValue {
            TaggedValue val = args.empty() ? TaggedValue::Undefined() : args[0];
            auto canon = CanonicalizeLocaleList(val);
            return TaggedValue::FromHeapObject(MakeStringArray(canon, realm));
        })), next_sid);
    plural_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(plural_proto));
    plural_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(plural_proto), next_sid);
    plural_ctor->SetIsConstructor(true);
    intl_obj->SetNamedProperty("PluralRules", TaggedValue::FromHeapObject(plural_ctor), next_sid);

    // 7. Intl.ListFormat
    auto* list_proto = make_obj();
    auto* list_ctor = make_native("ListFormat", [&realm, list_proto, root, &next_sid](const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* instance = AllocateRuntime<JSObject>(root);
        instance->SetPrototype(list_proto);

        ListFormatOptions opts;
        if (!args.empty() && !args[0].IsUndefined()) {
            auto canon = CanonicalizeLocaleList(args[0]);
            if (!canon.empty()) opts.locale = canon[0];
        }

        if (args.size() > 1 && args[1].IsHeapObject() && args[1].AsHeapObject()->IsJSObject()) {
            auto* o = static_cast<JSObject*>(args[1].AsHeapObject());
            if (o->HasNamedProperty("type")) opts.type = o->GetNamedProperty("type").ToString();
            if (o->HasNamedProperty("style")) opts.style = o->GetNamedProperty("style").ToString();
        }

        instance->SetNamedProperty("__locale__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.locale)), next_sid);
        instance->SetNamedProperty("__type__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.type)), next_sid);
        instance->SetNamedProperty("__style__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.style)), next_sid);
        return TaggedValue::FromHeapObject(instance);
    });

    list_proto->SetNamedProperty("format", TaggedValue::FromHeapObject(
        make_native("format", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            ListFormatOptions opts;
            if (inst->HasNamedProperty("__locale__")) opts.locale = inst->GetNamedProperty("__locale__").ToString();
            if (inst->HasNamedProperty("__type__")) opts.type = inst->GetNamedProperty("__type__").ToString();
            if (inst->HasNamedProperty("__style__")) opts.style = inst->GetNamedProperty("__style__").ToString();

            std::vector<std::string> items;
            if (!args.empty() && args[0].IsHeapObject() && args[0].AsHeapObject()->IsArray()) {
                auto* arr = static_cast<JSArray*>(args[0].AsHeapObject());
                for (size_t i = 0; i < arr->Length(); ++i) items.push_back(arr->GetElement(i).ToString());
            }

            std::string res = FormatListInternal(items, opts);
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(res));
        })), next_sid);

    list_proto->SetNamedProperty("resolvedOptions", TaggedValue::FromHeapObject(
        make_native("resolvedOptions", [root, &next_sid](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            auto* res = AllocateRuntime<JSObject>(root);
            std::string loc = inst->HasNamedProperty("__locale__") ? inst->GetNamedProperty("__locale__").ToString() : "en-US";
            std::string typ = inst->HasNamedProperty("__type__") ? inst->GetNamedProperty("__type__").ToString() : "conjunction";
            std::string sty = inst->HasNamedProperty("__style__") ? inst->GetNamedProperty("__style__").ToString() : "long";
            res->SetNamedProperty("locale", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(loc)), next_sid);
            res->SetNamedProperty("type", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(typ)), next_sid);
            res->SetNamedProperty("style", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(sty)), next_sid);
            return TaggedValue::FromHeapObject(res);
        })), next_sid);

    list_ctor->SetNamedProperty("supportedLocalesOf", TaggedValue::FromHeapObject(
        make_native("supportedLocalesOf", [&realm](const std::vector<TaggedValue>& args) -> TaggedValue {
            TaggedValue val = args.empty() ? TaggedValue::Undefined() : args[0];
            auto canon = CanonicalizeLocaleList(val);
            return TaggedValue::FromHeapObject(MakeStringArray(canon, realm));
        })), next_sid);
    list_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(list_proto));
    list_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(list_proto), next_sid);
    list_ctor->SetIsConstructor(true);
    intl_obj->SetNamedProperty("ListFormat", TaggedValue::FromHeapObject(list_ctor), next_sid);

    // 8. Intl.RelativeTimeFormat
    auto* rel_proto = make_obj();
    auto* rel_ctor = make_native("RelativeTimeFormat", [&realm, rel_proto, root, &next_sid](const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* instance = AllocateRuntime<JSObject>(root);
        instance->SetPrototype(rel_proto);

        RelativeTimeFormatOptions opts;
        if (!args.empty() && !args[0].IsUndefined()) {
            auto canon = CanonicalizeLocaleList(args[0]);
            if (!canon.empty()) opts.locale = canon[0];
        }

        if (args.size() > 1 && args[1].IsHeapObject() && args[1].AsHeapObject()->IsJSObject()) {
            auto* o = static_cast<JSObject*>(args[1].AsHeapObject());
            if (o->HasNamedProperty("numeric")) opts.numeric = o->GetNamedProperty("numeric").ToString();
            if (o->HasNamedProperty("style")) opts.style = o->GetNamedProperty("style").ToString();
        }

        instance->SetNamedProperty("__locale__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.locale)), next_sid);
        instance->SetNamedProperty("__numeric__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.numeric)), next_sid);
        instance->SetNamedProperty("__style__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.style)), next_sid);
        return TaggedValue::FromHeapObject(instance);
    });

    rel_proto->SetNamedProperty("format", TaggedValue::FromHeapObject(
        make_native("format", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            RelativeTimeFormatOptions opts;
            if (inst->HasNamedProperty("__locale__")) opts.locale = inst->GetNamedProperty("__locale__").ToString();
            if (inst->HasNamedProperty("__numeric__")) opts.numeric = inst->GetNamedProperty("__numeric__").ToString();
            if (inst->HasNamedProperty("__style__")) opts.style = inst->GetNamedProperty("__style__").ToString();

            double val = args.empty() ? 0.0 : args[0].AsNumber();
            std::string unit = args.size() > 1 ? args[1].ToString() : "day";
            std::string res = FormatRelativeTime(val, unit, opts);
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(res));
        })), next_sid);

    rel_proto->SetNamedProperty("resolvedOptions", TaggedValue::FromHeapObject(
        make_native("resolvedOptions", [root, &next_sid](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            auto* res = AllocateRuntime<JSObject>(root);
            std::string loc = inst->HasNamedProperty("__locale__") ? inst->GetNamedProperty("__locale__").ToString() : "en-US";
            std::string num = inst->HasNamedProperty("__numeric__") ? inst->GetNamedProperty("__numeric__").ToString() : "always";
            std::string sty = inst->HasNamedProperty("__style__") ? inst->GetNamedProperty("__style__").ToString() : "long";
            res->SetNamedProperty("locale", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(loc)), next_sid);
            res->SetNamedProperty("numeric", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(num)), next_sid);
            res->SetNamedProperty("style", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(sty)), next_sid);
            return TaggedValue::FromHeapObject(res);
        })), next_sid);

    rel_ctor->SetNamedProperty("supportedLocalesOf", TaggedValue::FromHeapObject(
        make_native("supportedLocalesOf", [&realm](const std::vector<TaggedValue>& args) -> TaggedValue {
            TaggedValue val = args.empty() ? TaggedValue::Undefined() : args[0];
            auto canon = CanonicalizeLocaleList(val);
            return TaggedValue::FromHeapObject(MakeStringArray(canon, realm));
        })), next_sid);
    rel_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(rel_proto));
    rel_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(rel_proto), next_sid);
    rel_ctor->SetIsConstructor(true);
    intl_obj->SetNamedProperty("RelativeTimeFormat", TaggedValue::FromHeapObject(rel_ctor), next_sid);

    // 9. Intl.Segmenter
    auto* seg_proto = make_obj();
    auto* seg_ctor = make_native("Segmenter", [&realm, seg_proto, root, &next_sid](const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* instance = AllocateRuntime<JSObject>(root);
        instance->SetPrototype(seg_proto);

        SegmenterOptions opts;
        if (!args.empty() && !args[0].IsUndefined()) {
            auto canon = CanonicalizeLocaleList(args[0]);
            if (!canon.empty()) opts.locale = canon[0];
        }

        if (args.size() > 1 && args[1].IsHeapObject() && args[1].AsHeapObject()->IsJSObject()) {
            auto* o = static_cast<JSObject*>(args[1].AsHeapObject());
            if (o->HasNamedProperty("granularity")) opts.granularity = o->GetNamedProperty("granularity").ToString();
        }

        instance->SetNamedProperty("__locale__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.locale)), next_sid);
        instance->SetNamedProperty("__granularity__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(opts.granularity)), next_sid);
        return TaggedValue::FromHeapObject(instance);
    });

    seg_proto->SetNamedProperty("segment", TaggedValue::FromHeapObject(
        make_native("segment", [&realm, root, &next_sid](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            std::string gran = inst->HasNamedProperty("__granularity__") ? inst->GetNamedProperty("__granularity__").ToString() : "grapheme";
            std::string text = args.empty() ? "" : args[0].ToString();

            // Create segments object
            auto* segments_obj = AllocateRuntime<JSObject>(root);
            auto* segments_arr = AllocateRuntime<JSArray>(root);
            if (realm.GetArrayPrototype()) segments_arr->SetPrototype(realm.GetArrayPrototype());

            if (gran == "word") {
                size_t pos = 0;
                while (pos < text.size()) {
                    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
                        auto* p = AllocateRuntime<JSObject>(root);
                        p->SetNamedProperty("segment", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(text.substr(pos, 1))), next_sid);
                        p->SetNamedProperty("index", TaggedValue::FromSmi(static_cast<int32_t>(pos)), next_sid);
                        p->SetNamedProperty("isWordLike", TaggedValue::FromBoolean(false), next_sid);
                        segments_arr->Push(TaggedValue::FromHeapObject(p));
                        pos++;
                    }
                    if (pos >= text.size()) break;
                    size_t start = pos;
                    while (pos < text.size() && !std::isspace(static_cast<unsigned char>(text[pos]))) pos++;
                    auto* p = AllocateRuntime<JSObject>(root);
                    p->SetNamedProperty("segment", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(text.substr(start, pos - start))), next_sid);
                    p->SetNamedProperty("index", TaggedValue::FromSmi(static_cast<int32_t>(start)), next_sid);
                    p->SetNamedProperty("isWordLike", TaggedValue::FromBoolean(true), next_sid);
                    segments_arr->Push(TaggedValue::FromHeapObject(p));
                }
            } else {
                for (size_t i = 0; i < text.size(); ++i) {
                    auto* p = AllocateRuntime<JSObject>(root);
                    p->SetNamedProperty("segment", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(text.substr(i, 1))), next_sid);
                    p->SetNamedProperty("index", TaggedValue::FromSmi(static_cast<int32_t>(i)), next_sid);
                    p->SetNamedProperty("isWordLike", TaggedValue::FromBoolean(IsAsciiAlphanum(text[i])), next_sid);
                    segments_arr->Push(TaggedValue::FromHeapObject(p));
                }
            }

            segments_obj->SetNamedProperty("__array__", TaggedValue::FromHeapObject(segments_arr), next_sid);

            // [Symbol.iterator]
            auto* iter_fn = AllocateRuntime<JSNativeFunction>("[Symbol.iterator]", [segments_arr](TaggedValue, const std::vector<TaggedValue>&) -> TaggedValue {
                return TaggedValue::FromHeapObject(segments_arr);
            }, root);
            iter_fn->AddCapturedRoot(TaggedValue::FromHeapObject(segments_arr));
            segments_obj->SetNamedProperty("@@iterator", TaggedValue::FromHeapObject(iter_fn), next_sid);

            return TaggedValue::FromHeapObject(segments_obj);
        })), next_sid);

    seg_proto->SetNamedProperty("resolvedOptions", TaggedValue::FromHeapObject(
        make_native("resolvedOptions", [root, &next_sid](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            auto* res = AllocateRuntime<JSObject>(root);
            std::string loc = inst->HasNamedProperty("__locale__") ? inst->GetNamedProperty("__locale__").ToString() : "en-US";
            std::string grn = inst->HasNamedProperty("__granularity__") ? inst->GetNamedProperty("__granularity__").ToString() : "grapheme";
            res->SetNamedProperty("locale", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(loc)), next_sid);
            res->SetNamedProperty("granularity", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(grn)), next_sid);
            return TaggedValue::FromHeapObject(res);
        })), next_sid);

    seg_ctor->SetNamedProperty("supportedLocalesOf", TaggedValue::FromHeapObject(
        make_native("supportedLocalesOf", [&realm](const std::vector<TaggedValue>& args) -> TaggedValue {
            TaggedValue val = args.empty() ? TaggedValue::Undefined() : args[0];
            auto canon = CanonicalizeLocaleList(val);
            return TaggedValue::FromHeapObject(MakeStringArray(canon, realm));
        })), next_sid);
    seg_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(seg_proto));
    seg_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(seg_proto), next_sid);
    seg_ctor->SetIsConstructor(true);
    intl_obj->SetNamedProperty("Segmenter", TaggedValue::FromHeapObject(seg_ctor), next_sid);

    // Intl.Locale (ECMA-402 §14)
    auto* locale_proto = AllocateRuntime<JSObject>(root);
    if (realm.GetObjectPrototype()) locale_proto->SetPrototype(realm.GetObjectPrototype());
    locale_proto->SetNamedProperty("@@toStringTag", TaggedValue::FromHeapObject(AllocateRuntime<JSString>("Intl.Locale")), next_sid);
    locale_proto->SetOwnPropertyAttributes("@@toStringTag", PropertyAttributes::Configurable);

    auto require_locale = [](TaggedValue this_val, const char* name) -> JSObject* {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject() ||
            !static_cast<JSObject*>(this_val.AsHeapObject())->HasOwnProperty("__locale_tag__")) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", std::string("Intl.Locale.prototype.") + name + " called on incompatible receiver")));
            }
            return nullptr;
        }
        return static_cast<JSObject*>(this_val.AsHeapObject());
    };

    auto build_locale_obj = [root, &next_sid, locale_proto](const BCP47Locale& loc) -> JSObject* {
        auto* inst = AllocateRuntime<JSObject>(root);
        inst->SetPrototype(locale_proto);
        std::string base = loc.language;
        if (!loc.script.empty()) base += "-" + loc.script;
        if (!loc.region.empty()) base += "-" + loc.region;
        for (const auto& v : loc.variants) base += "-" + v;
        std::string full = base;
        if (!loc.extensions.empty()) {
            std::vector<std::string> keys;
            keys.reserve(loc.extensions.size());
            for (const auto& kv : loc.extensions) keys.push_back(kv.first);
            std::sort(keys.begin(), keys.end());
            full += "-u";
            for (const auto& k : keys) {
                full += "-" + k;
                const auto& val = loc.extensions.at(k);
                if (!val.empty() && val != "true") full += "-" + val;
            }
        }
        inst->SetNamedProperty("__locale_tag__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(full)), next_sid);
        inst->SetNamedProperty("__locale_base__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(base)), next_sid);
        inst->SetNamedProperty("__locale_lang__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(loc.language)), next_sid);
        if (!loc.script.empty()) inst->SetNamedProperty("__locale_script__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(loc.script)), next_sid);
        if (!loc.region.empty()) inst->SetNamedProperty("__locale_region__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(loc.region)), next_sid);
        auto it = loc.extensions.find("ca");
        if (it != loc.extensions.end()) inst->SetNamedProperty("__locale_ca__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(it->second)), next_sid);
        it = loc.extensions.find("co");
        if (it != loc.extensions.end()) inst->SetNamedProperty("__locale_co__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(it->second)), next_sid);
        it = loc.extensions.find("nu");
        if (it != loc.extensions.end()) inst->SetNamedProperty("__locale_nu__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(it->second)), next_sid);
        it = loc.extensions.find("hc");
        if (it != loc.extensions.end()) inst->SetNamedProperty("__locale_hc__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(it->second)), next_sid);
        it = loc.extensions.find("kf");
        if (it != loc.extensions.end()) inst->SetNamedProperty("__locale_kf__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(it->second)), next_sid);
        it = loc.extensions.find("kn");
        if (it != loc.extensions.end()) {
            bool kn = (it->second == "true" || it->second.empty());
            inst->SetNamedProperty("__locale_kn__", TaggedValue::FromBoolean(kn), next_sid);
        } else {
            inst->SetNamedProperty("__locale_kn__", TaggedValue::FromBoolean(false), next_sid);
        }
        return inst;
    };

    auto def_loc_getter = [&](const char* name, const char* slot) {
        std::string gname = std::string("get ") + name;
        auto* fn = make_native(gname, [require_locale, name, slot](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            auto* inst = require_locale(this_val, name);
            if (!inst) return TaggedValue::Undefined();
            return inst->HasOwnProperty(slot) ? inst->GetNamedProperty(slot) : TaggedValue::Undefined();
        });
        fn->SetNamedProperty("length", TaggedValue::FromSmi(0), next_sid);
        fn->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
        locale_proto->SetAccessor(name, TaggedValue::FromHeapObject(fn), TaggedValue::Undefined(), PropertyAttributes::Configurable);
    };
    def_loc_getter("baseName", "__locale_base__");
    def_loc_getter("language", "__locale_lang__");
    def_loc_getter("script", "__locale_script__");
    def_loc_getter("region", "__locale_region__");
    def_loc_getter("calendar", "__locale_ca__");
    def_loc_getter("collation", "__locale_co__");
    def_loc_getter("numberingSystem", "__locale_nu__");
    def_loc_getter("hourCycle", "__locale_hc__");
    def_loc_getter("caseFirst", "__locale_kf__");
    def_loc_getter("numeric", "__locale_kn__");

    auto* loc_to_str = make_native("toString", [require_locale](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* inst = require_locale(this_val, "toString");
        if (!inst) return TaggedValue::Undefined();
        return inst->GetNamedProperty("__locale_tag__");
    });
    loc_to_str->SetNamedProperty("length", TaggedValue::FromSmi(0), next_sid);
    loc_to_str->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
    locale_proto->SetNamedProperty("toString", TaggedValue::FromHeapObject(loc_to_str), next_sid);
    locale_proto->SetOwnPropertyAttributes("toString", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    auto* loc_max = make_native("maximize", [require_locale, build_locale_obj](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* inst = require_locale(this_val, "maximize");
        if (!inst) return TaggedValue::Undefined();
        BCP47Locale loc = BCP47Locale::Parse(inst->GetNamedProperty("__locale_tag__").ToString());
        if (loc.script.empty()) {
            if (loc.language == "en" || loc.language == "fr" || loc.language == "de" || loc.language == "es") loc.script = "Latn";
            else if (loc.language == "zh") loc.script = (loc.region == "TW" || loc.region == "HK") ? "Hant" : "Hans";
            else if (loc.language == "ja") loc.script = "Jpan";
            else if (loc.language == "ko") loc.script = "Kore";
            else if (loc.language == "ar") loc.script = "Arab";
            else if (loc.language == "ru") loc.script = "Cyrl";
        }
        if (loc.region.empty()) {
            if (loc.language == "en") loc.region = "US";
            else if (loc.language == "fr") loc.region = "FR";
            else if (loc.language == "de") loc.region = "DE";
            else if (loc.language == "es") loc.region = "ES";
            else if (loc.language == "zh") loc.region = "CN";
            else if (loc.language == "ja") loc.region = "JP";
            else if (loc.language == "ko") loc.region = "KR";
            else if (loc.language == "ru") loc.region = "RU";
            else if (loc.language == "ar") loc.region = "EG";
        }
        return TaggedValue::FromHeapObject(build_locale_obj(loc));
    });
    loc_max->SetNamedProperty("length", TaggedValue::FromSmi(0), next_sid);
    loc_max->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
    locale_proto->SetNamedProperty("maximize", TaggedValue::FromHeapObject(loc_max), next_sid);
    locale_proto->SetOwnPropertyAttributes("maximize", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    auto* loc_min = make_native("minimize", [require_locale, build_locale_obj](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* inst = require_locale(this_val, "minimize");
        if (!inst) return TaggedValue::Undefined();
        BCP47Locale loc = BCP47Locale::Parse(inst->GetNamedProperty("__locale_tag__").ToString());
        if (loc.language == "en" && loc.script == "Latn" && loc.region == "US") { loc.script.clear(); loc.region.clear(); }
        else if (loc.language == "fr" && loc.script == "Latn" && loc.region == "FR") { loc.script.clear(); loc.region.clear(); }
        else if (loc.language == "de" && loc.script == "Latn" && loc.region == "DE") { loc.script.clear(); loc.region.clear(); }
        else if (loc.language == "zh" && loc.script == "Hans" && loc.region == "CN") { loc.script.clear(); loc.region.clear(); }
        else if (loc.language == "ja" && loc.script == "Jpan" && loc.region == "JP") { loc.script.clear(); loc.region.clear(); }
        return TaggedValue::FromHeapObject(build_locale_obj(loc));
    });
    loc_min->SetNamedProperty("length", TaggedValue::FromSmi(0), next_sid);
    loc_min->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
    locale_proto->SetNamedProperty("minimize", TaggedValue::FromHeapObject(loc_min), next_sid);
    locale_proto->SetOwnPropertyAttributes("minimize", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    auto* locale_ctor = make_native("Locale", [build_locale_obj](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!Interpreter::Current() || Interpreter::Current()->GetNewTarget().IsUndefined()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Constructor Intl.Locale requires 'new'")));
            }
            return TaggedValue::Undefined();
        }
        if (args.empty() || (!args[0].IsString() && (!args[0].IsHeapObject() || !args[0].AsHeapObject()->IsJSObject()))) {
            Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                AllocateRuntime<JSError>("TypeError", "First argument to Intl.Locale constructor can't be empty or missing")));
            return TaggedValue::Undefined();
        }
        std::string tag;
        if (args[0].IsString()) {
            tag = args[0].ToString();
        } else {
            auto* o = static_cast<JSObject*>(args[0].AsHeapObject());
            tag = o->HasOwnProperty("__locale_tag__") ? o->GetNamedProperty("__locale_tag__").ToString() : args[0].ToString();
            if (Interpreter::Current()->HasPendingException()) return TaggedValue::Undefined();
        }
        BCP47Locale loc = BCP47Locale::Parse(tag);
        if (!loc.is_valid) {
            Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                AllocateRuntime<JSError>("RangeError", "Incorrect locale information provided")));
            return TaggedValue::Undefined();
        }
        if (args.size() > 1 && !args[1].IsUndefined()) {
            if (!args[1].IsHeapObject() || !args[1].AsHeapObject()->IsJSObject()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Options argument to Intl.Locale must be an object")));
                return TaggedValue::Undefined();
            }
            auto* opts = static_cast<JSObject*>(args[1].AsHeapObject());
            auto get_opt = [&](const char* k, std::string& out) -> bool {
                TaggedValue v = opts->GetNamedProperty(k);
                if (Interpreter::Current()->HasPendingException()) return false;
                if (!v.IsUndefined()) {
                    out = v.ToString();
                    if (Interpreter::Current()->HasPendingException()) return false;
                }
                return true;
            };
            std::string lang, scr, reg, ca, co, nu, hc, kf;
            if (!get_opt("language", lang) || !get_opt("script", scr) || !get_opt("region", reg) ||
                !get_opt("calendar", ca) || !get_opt("collation", co) || !get_opt("numberingSystem", nu) ||
                !get_opt("hourCycle", hc) || !get_opt("caseFirst", kf)) return TaggedValue::Undefined();
            if (!lang.empty()) loc.language = ToLowerAscii(lang);
            if (!scr.empty()) loc.script = ToTitleAscii(scr);
            if (!reg.empty()) loc.region = ToUpperAscii(reg);
            auto valid_type = [](const std::string& s) {
                if (s.size() < 3 || s.size() > 8) return false;
                for (char c : s) if (!IsAsciiAlphanum(c)) return false;
                return true;
            };
            if (!ca.empty()) {
                if (!valid_type(ca)) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("RangeError", "Invalid calendar option")));
                    return TaggedValue::Undefined();
                }
                loc.extensions["ca"] = ToLowerAscii(ca);
            }
            if (!co.empty()) {
                if (!valid_type(co)) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("RangeError", "Invalid collation option")));
                    return TaggedValue::Undefined();
                }
                loc.extensions["co"] = ToLowerAscii(co);
            }
            if (!nu.empty()) {
                if (!valid_type(nu)) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("RangeError", "Invalid numberingSystem option")));
                    return TaggedValue::Undefined();
                }
                loc.extensions["nu"] = ToLowerAscii(nu);
            }
            if (!hc.empty()) {
                if (hc != "h11" && hc != "h12" && hc != "h23" && hc != "h24") {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("RangeError", "Invalid hourCycle option")));
                    return TaggedValue::Undefined();
                }
                loc.extensions["hc"] = hc;
            }
            if (!kf.empty()) {
                if (kf != "upper" && kf != "lower" && kf != "false") {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("RangeError", "Invalid caseFirst option")));
                    return TaggedValue::Undefined();
                }
                loc.extensions["kf"] = kf;
            }
            TaggedValue kn_v = opts->GetNamedProperty("numeric");
            if (Interpreter::Current()->HasPendingException()) return TaggedValue::Undefined();
            if (!kn_v.IsUndefined()) {
                loc.extensions["kn"] = kn_v.ToBoolean() ? "true" : "false";
            }
        }
        return TaggedValue::FromHeapObject(build_locale_obj(loc));
    });
    locale_ctor->SetNamedProperty("length", TaggedValue::FromSmi(1), next_sid);
    locale_ctor->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
    locale_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(locale_proto));
    locale_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(locale_proto), next_sid);
    locale_ctor->SetOwnPropertyAttributes("prototype", PropertyAttributes::None);
    locale_ctor->SetIsConstructor(true);
    locale_proto->SetNamedProperty("constructor", TaggedValue::FromHeapObject(locale_ctor), next_sid);
    locale_proto->SetOwnPropertyAttributes("constructor", PropertyAttributes::Writable | PropertyAttributes::Configurable);
    intl_obj->SetNamedProperty("Locale", TaggedValue::FromHeapObject(locale_ctor), next_sid);
    intl_obj->SetOwnPropertyAttributes("Locale", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    // Register Intl on Global Object
    realm.GetGlobalObject()->SetNamedProperty("Intl", TaggedValue::FromHeapObject(intl_obj), next_sid);
}

void InitializeDate(Realm& realm) {
    Shape* root = realm.GetRootShape();
    uint32_t& next_sid = realm.NextShapeId();

    auto make_native = [&realm, root](std::string_view name, auto cb) -> JSNativeFunction* {
        return AllocateRuntime<JSNativeFunction>(name, cb, root);
    };

    auto* date_proto = AllocateRuntime<JSObject>(root);
    realm.SetDatePrototype(date_proto);

    auto* date_ctor = make_native("Date", [&realm, date_proto, root, &next_sid](const std::vector<TaggedValue>& args) -> TaggedValue {
        bool is_construct = Interpreter::Current() && !Interpreter::Current()->GetNewTarget().IsUndefined();
        if (!is_construct) {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            DateTimeFormatOptions opts;
            opts.locale = "en-US";
            opts.date_style = "full";
            opts.time_style = "medium";
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatDateTimeInternal(static_cast<double>(ms), opts)));
        }

        auto* instance = AllocateRuntime<JSObject>(root);
        instance->SetPrototype(date_proto);

        double epoch_ms = 0.0;
        if (args.empty()) {
            epoch_ms = static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
        } else if (args.size() == 1) {
            if (args[0].IsNumber()) {
                epoch_ms = args[0].AsNumber();
            } else if (args[0].IsHeapObject() && args[0].AsHeapObject()->IsString()) {
                // Parse simple ISO date string YYYY-MM-DD or YYYY-MM-DDTHH:mm:ss
                std::string s = static_cast<JSString*>(args[0].AsHeapObject())->Value();
                int y = 1970, m = 1, d = 1, h = 0, min = 0, sec = 0;
                char dash1, dash2, t, colon1, colon2;
                std::istringstream ss(s);
                if (ss >> y >> dash1 >> m >> dash2 >> d) {
                    if (ss >> t >> h >> colon1 >> min) {
                        ss >> colon2 >> sec;
                    }
                    // Calculate epoch ms
                    std::tm tm_struct{};
                    tm_struct.tm_year = y - 1900;
                    tm_struct.tm_mon = m - 1;
                    tm_struct.tm_mday = d;
                    tm_struct.tm_hour = h;
                    tm_struct.tm_min = min;
                    tm_struct.tm_sec = sec;
#ifdef _WIN32
                    std::time_t t_val = _mkgmtime(&tm_struct);
#else
                    std::time_t t_val = timegm(&tm_struct);
#endif
                    epoch_ms = static_cast<double>(t_val) * 1000.0;
                } else {
                    epoch_ms = std::numeric_limits<double>::quiet_NaN();
                }
            } else if (args[0].IsHeapObject() && args[0].AsHeapObject()->IsJSObject()) {
                auto* src_obj = static_cast<JSObject*>(args[0].AsHeapObject());
                if (src_obj->HasNamedProperty("__time__")) {
                    epoch_ms = src_obj->GetNamedProperty("__time__").AsNumber();
                }
            }
        } else {
            // (year, month, [date, hours, minutes, seconds, ms])
            int y = static_cast<int>(args[0].AsNumber());
            int m = (args.size() > 1) ? static_cast<int>(args[1].AsNumber()) : 0;
            int d = (args.size() > 2) ? static_cast<int>(args[2].AsNumber()) : 1;
            int h = (args.size() > 3) ? static_cast<int>(args[3].AsNumber()) : 0;
            int min = (args.size() > 4) ? static_cast<int>(args[4].AsNumber()) : 0;
            int sec = (args.size() > 5) ? static_cast<int>(args[5].AsNumber()) : 0;
            int ms = (args.size() > 6) ? static_cast<int>(args[6].AsNumber()) : 0;

            if (y < 100 && y >= 0) y += 1900;

            std::tm tm_struct{};
            tm_struct.tm_year = y - 1900;
            tm_struct.tm_mon = m;
            tm_struct.tm_mday = d;
            tm_struct.tm_hour = h;
            tm_struct.tm_min = min;
            tm_struct.tm_sec = sec;
#ifdef _WIN32
            std::time_t t_val = _mkgmtime(&tm_struct);
#else
            std::time_t t_val = timegm(&tm_struct);
#endif
            epoch_ms = static_cast<double>(t_val) * 1000.0 + ms;
        }

        instance->SetNamedProperty("__time__", TaggedValue::FromDouble(epoch_ms), next_sid);
        return TaggedValue::FromHeapObject(instance);
    });

    auto require_date_time = [](TaggedValue this_val, std::string_view name, double& out_t) -> bool {
        if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject() ||
            !static_cast<JSObject*>(this_val.AsHeapObject())->HasNamedProperty("__time__")) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Date.prototype." + std::string(name) + " called on incompatible receiver")));
            }
            return false;
        }
        out_t = static_cast<JSObject*>(this_val.AsHeapObject())->GetNamedProperty("__time__").AsNumber();
        return true;
    };

    date_proto->SetNamedProperty("getTime", TaggedValue::FromHeapObject(
        make_native("getTime", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "getTime", t)) return TaggedValue::Undefined();
            return TaggedValue::FromDouble(t);
        })), next_sid);

    date_proto->SetNamedProperty("valueOf", TaggedValue::FromHeapObject(
        make_native("valueOf", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "valueOf", t)) return TaggedValue::Undefined();
            return TaggedValue::FromDouble(t);
        })), next_sid);

    date_proto->SetNamedProperty("toISOString", TaggedValue::FromHeapObject(
        make_native("toISOString", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "toISOString", t)) return TaggedValue::Undefined();
            if (!std::isfinite(t) || std::abs(t) > 8.64e15) {
                if (Interpreter::Current()) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("RangeError", "Invalid time value")));
                }
                return TaggedValue::Undefined();
            }
            BrokenDownDate d = EpochMsToUTC(t);

            std::ostringstream ss;
            if (d.year < 0 || d.year > 9999) {
                ss << (d.year < 0 ? "-" : "+") << std::setfill('0') << std::setw(6) << std::abs(d.year);
            } else {
                ss << std::setfill('0') << std::setw(4) << d.year;
            }
            ss << "-"
               << std::setw(2) << d.month << "-"
               << std::setw(2) << d.day << "T"
               << std::setw(2) << d.hour << ":"
               << std::setw(2) << d.minute << ":"
               << std::setw(2) << d.second << "."
               << std::setw(3) << d.ms << "Z";
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(ss.str()));
        })), next_sid);

    date_proto->SetNamedProperty("getFullYear", TaggedValue::FromHeapObject(
        make_native("getFullYear", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "getFullYear", t)) return TaggedValue::Undefined();
            if (std::isnan(t)) return TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
            return TaggedValue::FromSmi(EpochMsToUTC(t).year);
        })), next_sid);

    date_proto->SetNamedProperty("getMonth", TaggedValue::FromHeapObject(
        make_native("getMonth", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "getMonth", t)) return TaggedValue::Undefined();
            if (std::isnan(t)) return TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
            return TaggedValue::FromSmi(EpochMsToUTC(t).month - 1); // 0-indexed
        })), next_sid);

    date_proto->SetNamedProperty("getDate", TaggedValue::FromHeapObject(
        make_native("getDate", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "getDate", t)) return TaggedValue::Undefined();
            if (std::isnan(t)) return TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
            return TaggedValue::FromSmi(EpochMsToUTC(t).day);
        })), next_sid);

    date_proto->SetNamedProperty("getDay", TaggedValue::FromHeapObject(
        make_native("getDay", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "getDay", t)) return TaggedValue::Undefined();
            if (std::isnan(t)) return TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
            return TaggedValue::FromSmi(EpochMsToUTC(t).weekday);
        })), next_sid);

    date_proto->SetNamedProperty("getHours", TaggedValue::FromHeapObject(
        make_native("getHours", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "getHours", t)) return TaggedValue::Undefined();
            if (std::isnan(t)) return TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
            return TaggedValue::FromSmi(EpochMsToUTC(t).hour);
        })), next_sid);

    date_proto->SetNamedProperty("getMinutes", TaggedValue::FromHeapObject(
        make_native("getMinutes", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "getMinutes", t)) return TaggedValue::Undefined();
            if (std::isnan(t)) return TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
            return TaggedValue::FromSmi(EpochMsToUTC(t).minute);
        })), next_sid);

    date_proto->SetNamedProperty("getSeconds", TaggedValue::FromHeapObject(
        make_native("getSeconds", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "getSeconds", t)) return TaggedValue::Undefined();
            if (std::isnan(t)) return TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
            return TaggedValue::FromSmi(EpochMsToUTC(t).second);
        })), next_sid);

    auto make_date_getter = [date_proto, root, &next_sid, &make_native, require_date_time](std::string_view name, auto fn) {
        date_proto->SetNamedProperty(name, TaggedValue::FromHeapObject(
            make_native(name, [fn, name, require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
                double t = 0.0;
                if (!require_date_time(this_val, name, t)) return TaggedValue::Undefined();
                if (std::isnan(t)) return TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
                return TaggedValue::FromSmi(fn(EpochMsToUTC(t)));
            })), next_sid);
    };

    make_date_getter("getUTCFullYear", [](const BrokenDownDate& d) { return d.year; });
    make_date_getter("getUTCMonth", [](const BrokenDownDate& d) { return d.month - 1; });
    make_date_getter("getUTCDate", [](const BrokenDownDate& d) { return d.day; });
    make_date_getter("getUTCDay", [](const BrokenDownDate& d) { return d.weekday; });
    make_date_getter("getUTCHours", [](const BrokenDownDate& d) { return d.hour; });
    make_date_getter("getUTCMinutes", [](const BrokenDownDate& d) { return d.minute; });
    make_date_getter("getUTCSeconds", [](const BrokenDownDate& d) { return d.second; });
    make_date_getter("getUTCMilliseconds", [](const BrokenDownDate& d) { return d.ms; });
    make_date_getter("getMilliseconds", [](const BrokenDownDate& d) { return d.ms; });

    auto make_date_setter = [date_proto, root, &next_sid, &make_native, require_date_time](std::string_view name, auto fn) {
        date_proto->SetNamedProperty(name, TaggedValue::FromHeapObject(
            make_native(name, [fn, name, &next_sid, require_date_time](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
                double t = 0.0;
                if (!require_date_time(this_val, name, t)) return TaggedValue::Undefined();
                auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
                if (!std::isnan(t) && !args.empty()) {
                    BrokenDownDate bd = EpochMsToUTC(t);
                    fn(bd, args);
                    std::tm tm_struct{};
                    tm_struct.tm_year = bd.year - 1900;
                    tm_struct.tm_mon = bd.month - 1;
                    tm_struct.tm_mday = bd.day;
                    tm_struct.tm_hour = bd.hour;
                    tm_struct.tm_min = bd.minute;
                    tm_struct.tm_sec = bd.second;
#ifdef _WIN32
                    t = static_cast<double>(_mkgmtime(&tm_struct)) * 1000.0 + bd.ms;
#else
                    t = static_cast<double>(timegm(&tm_struct)) * 1000.0 + bd.ms;
#endif
                    inst->SetNamedProperty("__time__", TaggedValue::FromDouble(t), next_sid);
                }
                return TaggedValue::FromDouble(t);
            })), next_sid);
    };

    make_date_setter("setFullYear", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.year = static_cast<int>(a[0].ToDouble());
        if (a.size() > 1) bd.month = static_cast<int>(a[1].ToDouble()) + 1;
        if (a.size() > 2) bd.day = static_cast<int>(a[2].ToDouble());
    });
    make_date_setter("setUTCFullYear", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.year = static_cast<int>(a[0].ToDouble());
        if (a.size() > 1) bd.month = static_cast<int>(a[1].ToDouble()) + 1;
        if (a.size() > 2) bd.day = static_cast<int>(a[2].ToDouble());
    });
    make_date_setter("setMonth", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.month = static_cast<int>(a[0].ToDouble()) + 1;
        if (a.size() > 1) bd.day = static_cast<int>(a[1].ToDouble());
    });
    make_date_setter("setUTCMonth", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.month = static_cast<int>(a[0].ToDouble()) + 1;
        if (a.size() > 1) bd.day = static_cast<int>(a[1].ToDouble());
    });
    make_date_setter("setDate", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.day = static_cast<int>(a[0].ToDouble());
    });
    make_date_setter("setUTCDate", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.day = static_cast<int>(a[0].ToDouble());
    });
    make_date_setter("setHours", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.hour = static_cast<int>(a[0].ToDouble());
        if (a.size() > 1) bd.minute = static_cast<int>(a[1].ToDouble());
        if (a.size() > 2) bd.second = static_cast<int>(a[2].ToDouble());
        if (a.size() > 3) bd.ms = static_cast<int>(a[3].ToDouble());
    });
    make_date_setter("setUTCHours", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.hour = static_cast<int>(a[0].ToDouble());
        if (a.size() > 1) bd.minute = static_cast<int>(a[1].ToDouble());
        if (a.size() > 2) bd.second = static_cast<int>(a[2].ToDouble());
        if (a.size() > 3) bd.ms = static_cast<int>(a[3].ToDouble());
    });
    make_date_setter("setMinutes", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.minute = static_cast<int>(a[0].ToDouble());
        if (a.size() > 1) bd.second = static_cast<int>(a[1].ToDouble());
        if (a.size() > 2) bd.ms = static_cast<int>(a[2].ToDouble());
    });
    make_date_setter("setUTCMinutes", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.minute = static_cast<int>(a[0].ToDouble());
        if (a.size() > 1) bd.second = static_cast<int>(a[1].ToDouble());
        if (a.size() > 2) bd.ms = static_cast<int>(a[2].ToDouble());
    });
    make_date_setter("setSeconds", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.second = static_cast<int>(a[0].ToDouble());
        if (a.size() > 1) bd.ms = static_cast<int>(a[1].ToDouble());
    });
    make_date_setter("setUTCSeconds", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.second = static_cast<int>(a[0].ToDouble());
        if (a.size() > 1) bd.ms = static_cast<int>(a[1].ToDouble());
    });
    make_date_setter("setMilliseconds", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.ms = static_cast<int>(a[0].ToDouble());
    });
    make_date_setter("setUTCMilliseconds", [](BrokenDownDate& bd, const std::vector<TaggedValue>& a) {
        bd.ms = static_cast<int>(a[0].ToDouble());
    });
    date_proto->SetNamedProperty("setTime", TaggedValue::FromHeapObject(
        make_native("setTime", [&next_sid, require_date_time](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            double old_t = 0.0;
            if (!require_date_time(this_val, "setTime", old_t)) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            double t = args.empty() ? std::numeric_limits<double>::quiet_NaN() : args[0].ToDouble();
            if (Interpreter::Current() && Interpreter::Current()->HasPendingException()) return TaggedValue::Undefined();
            if (!std::isfinite(t) || std::abs(t) > 8.64e15) t = std::numeric_limits<double>::quiet_NaN();
            else t = std::trunc(t);
            inst->SetNamedProperty("__time__", TaggedValue::FromDouble(t), next_sid);
            return TaggedValue::FromDouble(t);
        })), next_sid);
    auto* get_year_fn = make_native("getYear", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "getYear", t)) return TaggedValue::Undefined();
            if (std::isnan(t)) return TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
            return TaggedValue::FromSmi(EpochMsToUTC(t).year - 1900);
        });
    get_year_fn->SetNamedProperty("length", TaggedValue::FromSmi(0), next_sid);
    get_year_fn->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
    date_proto->SetNamedProperty("getYear", TaggedValue::FromHeapObject(get_year_fn), next_sid);
    date_proto->SetOwnPropertyAttributes("getYear", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    auto* set_year_fn = make_native("setYear", [&next_sid, require_date_time](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "setYear", t)) return TaggedValue::Undefined();
            auto* inst = static_cast<JSObject*>(this_val.AsHeapObject());
            double y = args.empty() ? std::numeric_limits<double>::quiet_NaN() : args[0].ToDouble();
            if (Interpreter::Current() && Interpreter::Current()->HasPendingException()) return TaggedValue::Undefined();
            if (std::isnan(y)) {
                inst->SetNamedProperty("__time__", TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN()), next_sid);
                return TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
            }
            int32_t yi = static_cast<int32_t>(std::trunc(y));
            int32_t full_year = (yi >= 0 && yi <= 99) ? (1900 + yi) : yi;
            BrokenDownDate d = std::isnan(t) ? BrokenDownDate{1970, 1, 1, 4, 0, 0, 0, 0} : EpochMsToUTC(t);
            std::tm tm_struct{};
            tm_struct.tm_year = full_year - 1900;
            tm_struct.tm_mon = d.month - 1;
            tm_struct.tm_mday = d.day;
            tm_struct.tm_hour = d.hour;
            tm_struct.tm_min = d.minute;
            tm_struct.tm_sec = d.second;
#ifdef _WIN32
            std::time_t tv = _mkgmtime(&tm_struct);
#else
            std::time_t tv = timegm(&tm_struct);
#endif
            double new_t = static_cast<double>(tv) * 1000.0 + d.ms;
            inst->SetNamedProperty("__time__", TaggedValue::FromDouble(new_t), next_sid);
            return TaggedValue::FromDouble(new_t);
        });
    set_year_fn->SetNamedProperty("length", TaggedValue::FromSmi(1), next_sid);
    set_year_fn->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
    date_proto->SetNamedProperty("setYear", TaggedValue::FromHeapObject(set_year_fn), next_sid);
    date_proto->SetOwnPropertyAttributes("setYear", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    auto* to_utc_str_fn = make_native("toUTCString", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "toUTCString", t)) return TaggedValue::Undefined();
            if (std::isnan(t)) return TaggedValue::FromHeapObject(AllocateRuntime<JSString>("Invalid Date"));
            BrokenDownDate d = EpochMsToUTC(t);
            static const char* const kWeekdays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
            static const char* const kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%s, %02d %s %04d %02d:%02d:%02d GMT",
                          kWeekdays[std::clamp(d.weekday, 0, 6)],
                          d.day,
                          kMonths[std::clamp(d.month - 1, 0, 11)],
                          d.year, d.hour, d.minute, d.second);
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(std::string(buf)));
        });
    date_proto->SetNamedProperty("toUTCString", TaggedValue::FromHeapObject(to_utc_str_fn), next_sid);
    date_proto->SetNamedProperty("toGMTString", TaggedValue::FromHeapObject(to_utc_str_fn), next_sid);
    date_proto->SetOwnPropertyAttributes("toGMTString", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    // Localized Date prototype methods per ECMA-402
    date_proto->SetNamedProperty("toLocaleString", TaggedValue::FromHeapObject(
        make_native("toLocaleString", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "toLocaleString", t)) return TaggedValue::Undefined();
            if (std::isnan(t)) return TaggedValue::FromHeapObject(AllocateRuntime<JSString>("Invalid Date"));
            DateTimeFormatOptions opts;
            if (!args.empty() && !args[0].IsUndefined()) {
                auto canon = CanonicalizeLocaleList(args[0]);
                if (!canon.empty()) opts.locale = canon[0];
            }
            opts.date_style = "short";
            opts.time_style = "medium";
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatDateTimeInternal(t, opts)));
        })), next_sid);

    date_proto->SetNamedProperty("toLocaleDateString", TaggedValue::FromHeapObject(
        make_native("toLocaleDateString", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "toLocaleDateString", t)) return TaggedValue::Undefined();
            if (std::isnan(t)) return TaggedValue::FromHeapObject(AllocateRuntime<JSString>("Invalid Date"));
            DateTimeFormatOptions opts;
            if (!args.empty() && !args[0].IsUndefined()) {
                auto canon = CanonicalizeLocaleList(args[0]);
                if (!canon.empty()) opts.locale = canon[0];
            }
            if (args.size() > 1 && args[1].IsHeapObject() && args[1].AsHeapObject()->IsJSObject()) {
                auto* o = static_cast<JSObject*>(args[1].AsHeapObject());
                if (o->HasNamedProperty("dateStyle")) opts.date_style = o->GetNamedProperty("dateStyle").ToString();
            } else {
                opts.date_style = "short";
            }
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatDateTimeInternal(t, opts)));
        })), next_sid);

    date_proto->SetNamedProperty("toLocaleTimeString", TaggedValue::FromHeapObject(
        make_native("toLocaleTimeString", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "toLocaleTimeString", t)) return TaggedValue::Undefined();
            if (std::isnan(t)) return TaggedValue::FromHeapObject(AllocateRuntime<JSString>("Invalid Date"));
            DateTimeFormatOptions opts;
            if (!args.empty() && !args[0].IsUndefined()) {
                auto canon = CanonicalizeLocaleList(args[0]);
                if (!canon.empty()) opts.locale = canon[0];
            }
            opts.time_style = "medium";
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatDateTimeInternal(t, opts)));
        })), next_sid);

    date_proto->SetNamedProperty("toString", TaggedValue::FromHeapObject(
        make_native("toString", [require_date_time](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double t = 0.0;
            if (!require_date_time(this_val, "toString", t)) return TaggedValue::Undefined();
            if (std::isnan(t)) return TaggedValue::FromHeapObject(AllocateRuntime<JSString>("Invalid Date"));
            DateTimeFormatOptions opts;
            opts.locale = "en-US";
            opts.date_style = "full";
            opts.time_style = "medium";
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatDateTimeInternal(t, opts)));
        })), next_sid);

    // Static Date methods
    date_ctor->SetNamedProperty("now", TaggedValue::FromHeapObject(
        make_native("now", [](const std::vector<TaggedValue>&) -> TaggedValue {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            return TaggedValue::FromDouble(static_cast<double>(ms));
        })), next_sid);

    date_ctor->SetNamedProperty("parse", TaggedValue::FromHeapObject(
        make_native("parse", [](const std::vector<TaggedValue>& args) -> TaggedValue {
            if (args.empty()) return TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
            std::string s = args[0].ToString();
            int y = 1970, m = 1, d = 1, h = 0, min = 0, sec = 0;
            char dash1, dash2, t, colon1, colon2;
            std::istringstream ss(s);
            if (ss >> y >> dash1 >> m >> dash2 >> d) {
                if (ss >> t >> h >> colon1 >> min) {
                    ss >> colon2 >> sec;
                }
                std::tm tm_struct{};
                tm_struct.tm_year = y - 1900;
                tm_struct.tm_mon = m - 1;
                tm_struct.tm_mday = d;
                tm_struct.tm_hour = h;
                tm_struct.tm_min = min;
                tm_struct.tm_sec = sec;
#ifdef _WIN32
                std::time_t t_val = _mkgmtime(&tm_struct);
#else
                std::time_t t_val = timegm(&tm_struct);
#endif
                return TaggedValue::FromDouble(static_cast<double>(t_val) * 1000.0);
            }
            return TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN());
        })), next_sid);

    date_ctor->SetNamedProperty("UTC", TaggedValue::FromHeapObject(
        make_native("UTC", [](const std::vector<TaggedValue>& args) -> TaggedValue {
            int y = args.empty() ? 1970 : static_cast<int>(args[0].AsNumber());
            int m = (args.size() > 1) ? static_cast<int>(args[1].AsNumber()) : 0;
            int d = (args.size() > 2) ? static_cast<int>(args[2].AsNumber()) : 1;
            int h = (args.size() > 3) ? static_cast<int>(args[3].AsNumber()) : 0;
            int min = (args.size() > 4) ? static_cast<int>(args[4].AsNumber()) : 0;
            int sec = (args.size() > 5) ? static_cast<int>(args[5].AsNumber()) : 0;
            int ms = (args.size() > 6) ? static_cast<int>(args[6].AsNumber()) : 0;

            if (y < 100 && y >= 0) y += 1900;

            std::tm tm_struct{};
            tm_struct.tm_year = y - 1900;
            tm_struct.tm_mon = m;
            tm_struct.tm_mday = d;
            tm_struct.tm_hour = h;
            tm_struct.tm_min = min;
            tm_struct.tm_sec = sec;
#ifdef _WIN32
            std::time_t t_val = _mkgmtime(&tm_struct);
#else
            std::time_t t_val = timegm(&tm_struct);
#endif
            return TaggedValue::FromDouble(static_cast<double>(t_val) * 1000.0 + ms);
        })), next_sid);

    date_proto->SetNamedProperty("@@toPrimitive", TaggedValue::FromHeapObject(
        make_native("[Symbol.toPrimitive]", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) {
                if (Interpreter::Current()) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("TypeError", "Date.prototype[@@toPrimitive] called on non-object")));
                }
                return TaggedValue::Undefined();
            }
            auto* this_obj = static_cast<JSObject*>(this_val.AsHeapObject());
            std::string hint = "default";
            if (!args.empty() && args[0].IsHeapObject() && args[0].AsHeapObject()->IsString()) {
                hint = static_cast<JSString*>(args[0].AsHeapObject())->Value();
            }
            const char* first_method = nullptr;
            const char* second_method = nullptr;
            if (hint == "string" || hint == "default") {
                first_method = "toString";
                second_method = "valueOf";
            } else if (hint == "number") {
                first_method = "valueOf";
                second_method = "toString";
            } else {
                if (Interpreter::Current()) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("TypeError", "Invalid hint in Date.prototype[@@toPrimitive]")));
                }
                return TaggedValue::Undefined();
            }

            for (const char* m_name : {first_method, second_method}) {
                TaggedValue method = this_obj->GetNamedProperty(m_name);
                if (Interpreter::Current() && Interpreter::Current()->HasPendingException()) {
                    return TaggedValue::Undefined();
                }
                if (method.IsHeapObject() && method.AsHeapObject()->IsFunction()) {
                    TaggedValue res = CallFunction(method, this_val, {});
                    if (Interpreter::Current() && Interpreter::Current()->HasPendingException()) {
                        return TaggedValue::Undefined();
                    }
                    if (!res.IsHeapObject() || (!res.AsHeapObject()->IsJSObject() && !res.AsHeapObject()->IsProxy())) {
                        return res;
                    }
                }
            }
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Cannot convert object to primitive value")));
            }
            return TaggedValue::Undefined();
        })), next_sid);

    date_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(date_proto));
    date_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(date_proto), next_sid);
    date_ctor->SetOwnPropertyAttributes("prototype", PropertyAttributes::None);
    date_ctor->SetNamedProperty("length", TaggedValue::FromSmi(7), next_sid);
    date_ctor->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
    for (const char* dp_static : {"now", "parse", "UTC"}) {
        date_ctor->SetOwnPropertyAttributes(dp_static, PropertyAttributes::Writable | PropertyAttributes::Configurable);
    }
    date_ctor->SetIsConstructor(true);
    date_proto->SetNamedProperty("constructor", TaggedValue::FromHeapObject(date_ctor), next_sid);
    for (const auto& k : date_proto->GetOwnPropertyNames()) {
        date_proto->SetOwnPropertyAttributes(k, PropertyAttributes::Writable | PropertyAttributes::Configurable);
    }
    realm.GetGlobalObject()->SetNamedProperty("Date", TaggedValue::FromHeapObject(date_ctor), next_sid);
}

void InitializeNumber(Realm& realm) {
    Shape* root = realm.GetRootShape();
    uint32_t& next_sid = realm.NextShapeId();

    auto make_native = [&realm, root](std::string_view name, auto cb) -> JSNativeFunction* {
        return AllocateRuntime<JSNativeFunction>(name, cb, root);
    };

    auto* number_proto = AllocateRuntime<JSObject>(root);
    if (realm.GetObjectPrototype()) {
        number_proto->SetPrototype(realm.GetObjectPrototype());
    }
    number_proto->SetNamedProperty("__number_data__", TaggedValue::FromDouble(0.0), next_sid);
    realm.SetNumberPrototype(number_proto);

    auto* number_ctor = make_native("Number", [number_proto, root, &next_sid](const std::vector<TaggedValue>& args) -> TaggedValue {
        double d = 0.0;
        if (!args.empty()) {
            if (args[0].IsBigInt()) {
                d = std::stod(args[0].ToString());
            } else if (args[0].IsSymbol()) {
                if (Interpreter::Current()) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("TypeError", "Cannot convert a Symbol value to a number")));
                }
                return TaggedValue::Undefined();
            } else {
                d = args[0].ToDouble();
            }
        }
        bool is_construct = Interpreter::Current() && !Interpreter::Current()->GetNewTarget().IsUndefined();
        if (is_construct) {
            auto* obj = AllocateRuntime<JSObject>(root);
            obj->SetPrototype(number_proto);
            obj->SetNamedProperty("__number_data__", TaggedValue::FromDouble(d), next_sid);
            return TaggedValue::FromHeapObject(obj);
        }
        if (std::isnan(d)) return TaggedValue::FromDouble(d);
        if (std::floor(d) == d && d >= -1073741824.0 && d <= 1073741823.0 && (d != 0.0 || !std::signbit(d))) {
            return TaggedValue::FromSmi(static_cast<int32_t>(d));
        }
        return TaggedValue::FromDouble(d);
    });

    // Number.prototype.toLocaleString
    number_proto->SetNamedProperty("toLocaleString", TaggedValue::FromHeapObject(
        make_native("toLocaleString", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            double val = this_val.AsNumber();
            NumberFormatOptions opts;
            if (!args.empty() && !args[0].IsUndefined()) {
                auto canon = CanonicalizeLocaleList(args[0]);
                if (!canon.empty()) opts.locale = canon[0];
            }
            if (args.size() > 1 && args[1].IsHeapObject() && args[1].AsHeapObject()->IsJSObject()) {
                auto* o = static_cast<JSObject*>(args[1].AsHeapObject());
                if (o->HasNamedProperty("style")) opts.style = o->GetNamedProperty("style").ToString();
                if (o->HasNamedProperty("currency")) opts.currency = ToUpperAscii(o->GetNamedProperty("currency").ToString());
                if (o->HasNamedProperty("currencyDisplay")) opts.currency_display = o->GetNamedProperty("currencyDisplay").ToString();
                if (o->HasNamedProperty("useGrouping")) opts.use_grouping = o->GetNamedProperty("useGrouping").ToBoolean();
                if (o->HasNamedProperty("minimumFractionDigits")) {
                    opts.minimum_fraction_digits = static_cast<int>(o->GetNamedProperty("minimumFractionDigits").AsNumber());
                }
                if (o->HasNamedProperty("maximumFractionDigits")) {
                    opts.maximum_fraction_digits = static_cast<int>(o->GetNamedProperty("maximumFractionDigits").AsNumber());
                }
            }
            std::string res = FormatNumberInternal(val, opts);
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(res));
        })), next_sid);

    auto require_number_val = [](TaggedValue this_val, const char* name, double& out_val) -> bool {
        if (this_val.IsNumber()) {
            out_val = this_val.AsNumber();
            return true;
        }
        if (this_val.IsHeapObject() && this_val.AsHeapObject()->IsJSObject()) {
            auto* o = static_cast<JSObject*>(this_val.AsHeapObject());
            if (o->HasNamedProperty("__number_data__")) {
                out_val = o->GetNamedProperty("__number_data__").AsNumber();
                return true;
            }
        }
        if (Interpreter::Current()) {
            Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                AllocateRuntime<JSError>("TypeError", std::string("Number.prototype.") + name + " requires that 'this' be a Number")));
        }
        return false;
    };

    number_proto->SetNamedProperty("toFixed", TaggedValue::FromHeapObject(
        make_native("toFixed", [require_number_val](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            double val = 0.0;
            if (!require_number_val(this_val, "toFixed", val)) return TaggedValue::Undefined();
            double d_digits = args.empty() ? 0.0 : args[0].ToDouble();
            if (std::isnan(d_digits)) d_digits = 0.0;
            d_digits = std::trunc(d_digits);
            if (d_digits < 0.0 || d_digits > 100.0) {
                if (Interpreter::Current()) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("RangeError", "toFixed() digits argument must be between 0 and 100")));
                }
                return TaggedValue::Undefined();
            }
            if (std::isnan(val)) return TaggedValue::FromHeapObject(AllocateRuntime<JSString>("NaN"));
            if (std::isinf(val)) return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(val < 0 ? "-Infinity" : "Infinity"));
            int digits = static_cast<int>(d_digits);
            std::ostringstream ss;
            ss << std::fixed << std::setprecision(digits) << val;
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(ss.str()));
        })), next_sid);

    number_proto->SetNamedProperty("valueOf", TaggedValue::FromHeapObject(
        make_native("valueOf", [require_number_val](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            double val = 0.0;
            if (!require_number_val(this_val, "valueOf", val)) return TaggedValue::Undefined();
            return this_val.IsNumber() ? this_val : TaggedValue::FromDouble(val);
        })), next_sid);

    number_proto->SetNamedProperty("toString", TaggedValue::FromHeapObject(
        make_native("toString", [require_number_val](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
            double val = 0.0;
            if (!require_number_val(this_val, "toString", val)) return TaggedValue::Undefined();
            int radix = 10;
            if (!args.empty() && !args[0].IsUndefined()) {
                double rd = args[0].ToDouble();
                if (std::isnan(rd)) rd = 0.0;
                rd = std::trunc(rd);
                if (rd < 2.0 || rd > 36.0) {
                    if (Interpreter::Current()) {
                        Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                            AllocateRuntime<JSError>("RangeError", "toString() radix argument must be between 2 and 36")));
                    }
                    return TaggedValue::Undefined();
                }
                radix = static_cast<int>(rd);
            }
            if (std::isnan(val)) return TaggedValue::FromHeapObject(AllocateRuntime<JSString>("NaN"));
            if (std::isinf(val)) return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(val < 0 ? "-Infinity" : "Infinity"));
            if (val == 0.0) return TaggedValue::FromHeapObject(AllocateRuntime<JSString>("0"));

            if (radix == 10) {
                if (this_val.IsSmi()) return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(std::to_string(this_val.AsSmi())));
                std::ostringstream ss;
                ss << val;
                return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(ss.str()));
            }
            if (radix == 16) {
                std::ostringstream ss;
                ss << std::hex << static_cast<int64_t>(val);
                return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(ss.str()));
            }
            std::ostringstream ss;
            ss << val;
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(ss.str()));
        })), next_sid);

    // Number constants and static methods
    number_ctor->SetNamedProperty("MAX_VALUE", TaggedValue::FromDouble(1.7976931348623157e+308), next_sid);
    number_ctor->SetNamedProperty("MIN_VALUE", TaggedValue::FromDouble(5e-324), next_sid);
    number_ctor->SetNamedProperty("NaN", TaggedValue::FromDouble(std::numeric_limits<double>::quiet_NaN()), next_sid);
    number_ctor->SetNamedProperty("POSITIVE_INFINITY", TaggedValue::FromDouble(std::numeric_limits<double>::infinity()), next_sid);
    number_ctor->SetNamedProperty("NEGATIVE_INFINITY", TaggedValue::FromDouble(-std::numeric_limits<double>::infinity()), next_sid);
    number_ctor->SetNamedProperty("EPSILON", TaggedValue::FromDouble(2.220446049250313e-16), next_sid);
    number_ctor->SetNamedProperty("MAX_SAFE_INTEGER", TaggedValue::FromDouble(9007199254740991.0), next_sid);
    number_ctor->SetNamedProperty("MIN_SAFE_INTEGER", TaggedValue::FromDouble(-9007199254740991.0), next_sid);

    auto set_num_len = [&next_sid](JSNativeFunction* fn, int32_t len) {
        fn->SetNamedProperty("length", TaggedValue::FromSmi(len), next_sid);
        fn->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
    };

    auto* is_nan_fn = make_native("isNaN", [](const std::vector<TaggedValue>& args) -> TaggedValue {
            if (args.empty()) return TaggedValue::FromBoolean(false);
            if (!args[0].IsNumber()) return TaggedValue::FromBoolean(false);
            return TaggedValue::FromBoolean(std::isnan(args[0].AsNumber()));
        });
    set_num_len(is_nan_fn, 1);
    number_ctor->SetNamedProperty("isNaN", TaggedValue::FromHeapObject(is_nan_fn), next_sid);
    number_ctor->SetOwnPropertyAttributes("isNaN", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    auto* is_fin_fn = make_native("isFinite", [](const std::vector<TaggedValue>& args) -> TaggedValue {
            if (args.empty()) return TaggedValue::FromBoolean(false);
            if (!args[0].IsNumber()) return TaggedValue::FromBoolean(false);
            return TaggedValue::FromBoolean(std::isfinite(args[0].AsNumber()));
        });
    set_num_len(is_fin_fn, 1);
    number_ctor->SetNamedProperty("isFinite", TaggedValue::FromHeapObject(is_fin_fn), next_sid);
    number_ctor->SetOwnPropertyAttributes("isFinite", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    auto* is_int_fn = make_native("isInteger", [](const std::vector<TaggedValue>& args) -> TaggedValue {
            if (args.empty() || !args[0].IsNumber()) return TaggedValue::FromBoolean(false);
            double d = args[0].AsNumber();
            return TaggedValue::FromBoolean(std::isfinite(d) && std::floor(d) == d);
        });
    set_num_len(is_int_fn, 1);
    number_ctor->SetNamedProperty("isInteger", TaggedValue::FromHeapObject(is_int_fn), next_sid);
    number_ctor->SetOwnPropertyAttributes("isInteger", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    auto* is_safe_fn = make_native("isSafeInteger", [](const std::vector<TaggedValue>& args) -> TaggedValue {
            if (args.empty() || !args[0].IsNumber()) return TaggedValue::FromBoolean(false);
            double d = args[0].AsNumber();
            return TaggedValue::FromBoolean(std::isfinite(d) && std::floor(d) == d && d >= -9007199254740991.0 && d <= 9007199254740991.0);
        });
    set_num_len(is_safe_fn, 1);
    number_ctor->SetNamedProperty("isSafeInteger", TaggedValue::FromHeapObject(is_safe_fn), next_sid);
    number_ctor->SetOwnPropertyAttributes("isSafeInteger", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    if (realm.GetGlobalObject()->HasNamedProperty("parseFloat")) {
        number_ctor->SetNamedProperty("parseFloat", realm.GetGlobalObject()->GetNamedProperty("parseFloat"), next_sid);
        number_ctor->SetOwnPropertyAttributes("parseFloat", PropertyAttributes::Writable | PropertyAttributes::Configurable);
    }
    if (realm.GetGlobalObject()->HasNamedProperty("parseInt")) {
        number_ctor->SetNamedProperty("parseInt", realm.GetGlobalObject()->GetNamedProperty("parseInt"), next_sid);
        number_ctor->SetOwnPropertyAttributes("parseInt", PropertyAttributes::Writable | PropertyAttributes::Configurable);
    }

    number_ctor->SetNamedProperty("length", TaggedValue::FromSmi(1), next_sid);
    number_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(number_proto));
    number_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(number_proto), next_sid);
    number_ctor->SetIsConstructor(true);
    number_proto->SetNamedProperty("constructor", TaggedValue::FromHeapObject(number_ctor), next_sid);
    realm.GetGlobalObject()->SetNamedProperty("Number", TaggedValue::FromHeapObject(number_ctor), next_sid);

    // String.prototype.localeCompare
    if (realm.GetStringPrototype()) {
        realm.GetStringPrototype()->SetNamedProperty("localeCompare", TaggedValue::FromHeapObject(
            make_native("localeCompare", [](TaggedValue this_val, const std::vector<TaggedValue>& args) -> TaggedValue {
                std::string a = this_val.ToString();
                std::string b = args.empty() ? "undefined" : args[0].ToString();

                CollatorOptions opts;
                if (args.size() > 1 && !args[1].IsUndefined()) {
                    auto canon = CanonicalizeLocaleList(args[1]);
                    if (!canon.empty()) opts.locale = canon[0];
                }
                if (args.size() > 2 && args[2].IsHeapObject() && args[2].AsHeapObject()->IsJSObject()) {
                    auto* o = static_cast<JSObject*>(args[2].AsHeapObject());
                    if (o->HasNamedProperty("sensitivity")) opts.sensitivity = o->GetNamedProperty("sensitivity").ToString();
                    if (o->HasNamedProperty("numeric")) opts.numeric = o->GetNamedProperty("numeric").ToBoolean();
                }

                bool case_sensitive = (opts.sensitivity == "case" || opts.sensitivity == "variant");
                int cmp = NaturalCompare(a, b, opts.numeric, case_sensitive);
                return TaggedValue::FromSmi(cmp);
            })), next_sid);
    }

    if (realm.GetStringPrototype()) {
        realm.GetStringPrototype()->SetNamedProperty("valueOf", TaggedValue::FromHeapObject(
            make_native("valueOf", [](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
                if (this_val.IsString()) return this_val;
                if (this_val.IsHeapObject() && this_val.AsHeapObject()->IsJSObject()) {
                    auto* o = static_cast<JSObject*>(this_val.AsHeapObject());
                    if (o->HasNamedProperty("__string_data__")) return o->GetNamedProperty("__string_data__");
                }
                return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(this_val.ToString()));
            })), next_sid);
        realm.GetStringPrototype()->SetNamedProperty("toString", TaggedValue::FromHeapObject(
            make_native("toString", [](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
                if (this_val.IsString()) return this_val;
                if (this_val.IsHeapObject() && this_val.AsHeapObject()->IsJSObject()) {
                    auto* o = static_cast<JSObject*>(this_val.AsHeapObject());
                    if (o->HasNamedProperty("__string_data__")) return o->GetNamedProperty("__string_data__");
                }
                return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(this_val.ToString()));
            })), next_sid);
    }

    // String Constructor on global if not already present
    auto* string_ctor = make_native("String", [&realm, root, &next_sid](const std::vector<TaggedValue>& args) -> TaggedValue {
        bool is_construct = Interpreter::Current() && !Interpreter::Current()->GetNewTarget().IsUndefined();
        if (args.empty()) {
            if (is_construct) {
                auto* obj = AllocateRuntime<JSObject>(root);
                if (realm.GetStringPrototype()) obj->SetPrototype(realm.GetStringPrototype());
                obj->SetNamedProperty("__string_data__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>("")), next_sid);
                obj->SetNamedProperty("length", TaggedValue::FromSmi(0), next_sid);
                return TaggedValue::FromHeapObject(obj);
            }
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(""));
        }
        TaggedValue arg = args[0];
        if (is_construct && arg.IsSymbol()) {
            if (Interpreter::Current()) Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                AllocateRuntime<JSError>("TypeError", "Cannot convert a Symbol value to a string")));
            return TaggedValue::Undefined();
        }
        std::string s;
        if (arg.IsSymbol()) {
            s = arg.ToString();
        } else if (arg.IsHeapObject() && (arg.AsHeapObject()->IsJSObject() || arg.AsHeapObject()->IsProxy())) {
            if (Interpreter::Current()) {
                TaggedValue prim = Interpreter::Current()->ToPrimitive(arg, "string");
                if (Interpreter::Current()->HasPendingException()) return TaggedValue::Undefined();
                s = prim.ToString();
            } else {
                s = arg.ToString();
            }
        } else {
            s = arg.ToString();
        }
        if (is_construct) {
            auto* obj = AllocateRuntime<JSObject>(root);
            if (realm.GetStringPrototype()) {
                obj->SetPrototype(realm.GetStringPrototype());
            }
            obj->SetNamedProperty("__string_data__", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(s)), next_sid);
            obj->SetNamedProperty("length", TaggedValue::FromSmi(static_cast<int32_t>(s.length())), next_sid);
            return TaggedValue::FromHeapObject(obj);
        }
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(s));
    });
    auto* str_from_char_code = make_native("fromCharCode", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        std::string result;
        result.reserve(args.size());
        for (const auto& arg : args) {
            uint32_t cu = static_cast<uint32_t>(arg.ToDouble()) & 0xFFFF;
            if (cu < 128) {
                result.push_back(static_cast<char>(cu));
            } else if (cu < 2048) {
                result.push_back(static_cast<char>(0xC0 | (cu >> 6)));
                result.push_back(static_cast<char>(0x80 | (cu & 0x3F)));
            } else {
                result.push_back(static_cast<char>(0xE0 | (cu >> 12)));
                result.push_back(static_cast<char>(0x80 | ((cu >> 6) & 0x3F)));
                result.push_back(static_cast<char>(0x80 | (cu & 0x3F)));
            }
        }
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(result));
    });
    string_ctor->SetNamedProperty("fromCharCode", TaggedValue::FromHeapObject(str_from_char_code), next_sid);
    string_ctor->SetOwnPropertyAttributes("fromCharCode", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    auto* str_from_code_point = make_native("fromCodePoint", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        std::string result;
        for (const auto& arg : args) {
            double d = arg.ToDouble();
            if (Interpreter::Current() && Interpreter::Current()->HasPendingException()) return TaggedValue::Undefined();
            if (std::isnan(d) || std::isinf(d) || std::floor(d) != d || d < 0.0 || d > 0x10FFFF) {
                if (Interpreter::Current()) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("RangeError", "Invalid code point")));
                }
                return TaggedValue::Undefined();
            }
            uint32_t cp = static_cast<uint32_t>(d);
            if (cp < 0x80) {
                result.push_back(static_cast<char>(cp));
            } else if (cp < 0x800) {
                result.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                result.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                result.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                result.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                result.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else {
                result.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                result.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                result.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                result.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        }
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(result));
    });
    str_from_code_point->SetNamedProperty("length", TaggedValue::FromSmi(1), next_sid);
    string_ctor->SetNamedProperty("fromCodePoint", TaggedValue::FromHeapObject(str_from_code_point), next_sid);
    string_ctor->SetOwnPropertyAttributes("fromCodePoint", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    auto* str_raw = make_native("raw", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (args.empty() || args[0].IsUndefined() || args[0].IsNull()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Cannot convert undefined or null to object")));
            }
            return TaggedValue::Undefined();
        }
        TaggedValue cooked = args[0];
        if (!cooked.IsHeapObject() || !cooked.AsHeapObject()->IsJSObject()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Template object must be an object")));
            }
            return TaggedValue::Undefined();
        }
        TaggedValue raw = static_cast<JSObject*>(cooked.AsHeapObject())->GetNamedProperty("raw");
        if (!raw.IsHeapObject() || !raw.AsHeapObject()->IsJSObject()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Template raw must be an object")));
            }
            return TaggedValue::Undefined();
        }
        auto* raw_obj = static_cast<JSObject*>(raw.AsHeapObject());
        TaggedValue len_val = raw_obj->GetNamedProperty("length");
        int64_t len = len_val.IsNumber() ? static_cast<int64_t>(len_val.AsNumber()) : 0;
        if (len <= 0) return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(""));

        std::string result;
        for (int64_t i = 0; i < len; ++i) {
            TaggedValue next_str = raw_obj->GetNamedProperty(std::to_string(i));
            result += next_str.ToString();
            if (i + 1 < len && static_cast<size_t>(i + 1) < args.size()) {
                result += args[i + 1].ToString();
            }
        }
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(result));
    });
    str_raw->SetNamedProperty("length", TaggedValue::FromSmi(1), next_sid);
    string_ctor->SetNamedProperty("raw", TaggedValue::FromHeapObject(str_raw), next_sid);
    string_ctor->SetOwnPropertyAttributes("raw", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    string_ctor->SetNamedProperty("length", TaggedValue::FromSmi(1), next_sid);
    if (realm.GetStringPrototype()) {
        string_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(realm.GetStringPrototype()), next_sid);
        string_ctor->SetIsConstructor(true);
        realm.GetStringPrototype()->SetNamedProperty("constructor", TaggedValue::FromHeapObject(string_ctor), next_sid);
    }
    realm.GetGlobalObject()->SetNamedProperty("String", TaggedValue::FromHeapObject(string_ctor), next_sid);
}

void InitializeBoolean(Realm& realm) {
    Shape* root = realm.GetRootShape();
    uint32_t& next_sid = realm.NextShapeId();

    auto make_native = [&realm, root](std::string_view name, auto cb) -> JSNativeFunction* {
        return AllocateRuntime<JSNativeFunction>(name, cb, root);
    };

    auto* boolean_proto = AllocateRuntime<JSObject>(root);
    if (realm.GetObjectPrototype()) {
        boolean_proto->SetPrototype(realm.GetObjectPrototype());
    }
    realm.SetBooleanPrototype(boolean_proto);
    boolean_proto->SetNamedProperty("__boolean_data__", TaggedValue::FromBoolean(false), next_sid);

    boolean_proto->SetNamedProperty("valueOf", TaggedValue::FromHeapObject(
        make_native("valueOf", [](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            if (this_val.IsBoolean()) return this_val;
            if (this_val.IsHeapObject() && this_val.AsHeapObject()->IsJSObject()) {
                auto* o = static_cast<JSObject*>(this_val.AsHeapObject());
                if (o->HasNamedProperty("__boolean_data__")) return o->GetNamedProperty("__boolean_data__");
            }
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Method Boolean.prototype.valueOf called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        })), next_sid);

    boolean_proto->SetNamedProperty("toString", TaggedValue::FromHeapObject(
        make_native("toString", [](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            bool b = false;
            if (this_val.IsBoolean()) {
                b = this_val.AsBoolean();
            } else if (this_val.IsHeapObject() && this_val.AsHeapObject()->IsJSObject()) {
                auto* o = static_cast<JSObject*>(this_val.AsHeapObject());
                if (o->HasNamedProperty("__boolean_data__")) {
                    b = o->GetNamedProperty("__boolean_data__").AsBoolean();
                } else {
                    if (Interpreter::Current()) {
                        Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Method Boolean.prototype.toString called on incompatible receiver")));
                    }
                    return TaggedValue::Undefined();
                }
            } else {
                if (Interpreter::Current()) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Method Boolean.prototype.toString called on incompatible receiver")));
                }
                return TaggedValue::Undefined();
            }
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(b ? "true" : "false"));
        })), next_sid);

    auto* boolean_ctor = make_native("Boolean", [boolean_proto, root, &next_sid](const std::vector<TaggedValue>& args) -> TaggedValue {
        bool b = args.empty() ? false : args[0].ToBoolean();
        bool is_construct = Interpreter::Current() && !Interpreter::Current()->GetNewTarget().IsUndefined();
        if (is_construct) {
            auto* obj = AllocateRuntime<JSObject>(root);
            obj->SetPrototype(boolean_proto);
            obj->SetNamedProperty("__boolean_data__", TaggedValue::FromBoolean(b), next_sid);
            return TaggedValue::FromHeapObject(obj);
        }
        return TaggedValue::FromBoolean(b);
    });

    boolean_ctor->SetNamedProperty("length", TaggedValue::FromSmi(1), next_sid);
    boolean_ctor->AddCapturedRoot(TaggedValue::FromHeapObject(boolean_proto));
    boolean_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(boolean_proto), next_sid);
    boolean_ctor->SetIsConstructor(true);
    boolean_proto->SetNamedProperty("constructor", TaggedValue::FromHeapObject(boolean_ctor), next_sid);
    realm.GetGlobalObject()->SetNamedProperty("Boolean", TaggedValue::FromHeapObject(boolean_ctor), next_sid);
}

void InitializeBigInt(Realm& realm) {
    Shape* root = realm.GetRootShape();
    uint32_t& next_sid = realm.NextShapeId();

    auto make_native = [&realm, root](std::string_view name, auto cb) -> JSNativeFunction* {
        return AllocateRuntime<JSNativeFunction>(name, cb, root);
    };

    auto* bigint_proto = AllocateRuntime<JSObject>(root);
    if (realm.GetObjectPrototype()) {
        bigint_proto->SetPrototype(realm.GetObjectPrototype());
    }
    bigint_proto->SetNamedProperty("__bigint_data__", TaggedValue::FromHeapObject(AllocateRuntime<JSBigInt>(0)), next_sid);

    bigint_proto->SetNamedProperty("valueOf", TaggedValue::FromHeapObject(
        make_native("valueOf", [](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            if (this_val.IsHeapObject() && this_val.AsHeapObject()->IsBigInt()) return this_val;
            if (this_val.IsHeapObject() && this_val.AsHeapObject()->IsJSObject()) {
                auto* o = static_cast<JSObject*>(this_val.AsHeapObject());
                if (o->HasNamedProperty("__bigint_data__")) return o->GetNamedProperty("__bigint_data__");
            }
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Method BigInt.prototype.valueOf called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        })), next_sid);

    bigint_proto->SetNamedProperty("toString", TaggedValue::FromHeapObject(
        make_native("toString", [](TaggedValue this_val, const std::vector<TaggedValue>&) -> TaggedValue {
            if (this_val.IsHeapObject() && this_val.AsHeapObject()->IsBigInt()) {
                return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(static_cast<JSBigInt*>(this_val.AsHeapObject())->StringValue()));
            }
            if (this_val.IsHeapObject() && this_val.AsHeapObject()->IsJSObject()) {
                auto* o = static_cast<JSObject*>(this_val.AsHeapObject());
                if (o->HasNamedProperty("__bigint_data__")) {
                    TaggedValue val = o->GetNamedProperty("__bigint_data__");
                    if (val.IsHeapObject() && val.AsHeapObject()->IsBigInt()) {
                        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(static_cast<JSBigInt*>(val.AsHeapObject())->StringValue()));
                    }
                }
            }
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Method BigInt.prototype.toString called on incompatible receiver")));
            }
            return TaggedValue::Undefined();
        })), next_sid);

    auto to_index_checked = [](TaggedValue v, int64_t& out) -> bool {
        if (v.IsUndefined()) { out = 0; return true; }
        if (v.IsSymbol() || v.IsBigInt()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("TypeError", "Cannot convert a Symbol or BigInt value to a number")));
            }
            return false;
        }
        double d = v.ToDouble();
        if (std::isnan(d) || d == 0.0) { out = 0; return true; }
        d = std::trunc(d);
        if (d < 0.0 || d > 9007199254740991.0) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                    AllocateRuntime<JSError>("RangeError", "Invalid index")));
            }
            return false;
        }
        out = static_cast<int64_t>(d);
        return true;
    };

    auto to_bigint_checked = [](TaggedValue v, std::string& out_dec) -> bool {
        if (v.IsHeapObject() && v.AsHeapObject()->IsBigInt()) {
            out_dec = static_cast<JSBigInt*>(v.AsHeapObject())->StringValue();
            return true;
        }
        if (v.IsBoolean()) {
            out_dec = v.AsBoolean() ? "1" : "0";
            return true;
        }
        if (v.IsHeapObject() && v.AsHeapObject()->IsString()) {
            std::string s = static_cast<JSString*>(v.AsHeapObject())->Value();
            size_t a = s.find_first_not_of(" \t\n\r\v\f");
            if (a == std::string::npos) { out_dec = "0"; return true; }
            size_t b = s.find_last_not_of(" \t\n\r\v\f");
            s = s.substr(a, b - a + 1);
            if (s.size() >= 3 && s[0] == '0' && (s[1] == 'b' || s[1] == 'B' || s[1] == 'o' || s[1] == 'O' || s[1] == 'x' || s[1] == 'X')) {
                int base = (s[1] == 'b' || s[1] == 'B') ? 2 : ((s[1] == 'o' || s[1] == 'O') ? 8 : 16);
                std::string digits = s.substr(2);
                std::string dec = "0";
                for (char c : digits) {
                    int d = -1;
                    if (c >= '0' && c <= '9') d = c - '0';
                    else if (c >= 'a' && c <= 'f') d = 10 + (c - 'a');
                    else if (c >= 'A' && c <= 'F') d = 10 + (c - 'A');
                    if (d < 0 || d >= base) {
                        if (Interpreter::Current()) {
                            Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                                AllocateRuntime<JSError>("SyntaxError", "Cannot convert " + s + " to a BigInt")));
                        }
                        return false;
                    }
                    int carry = d;
                    for (int i = static_cast<int>(dec.size()) - 1; i >= 0; --i) {
                        int cur = (dec[i] - '0') * base + carry;
                        dec[i] = static_cast<char>('0' + (cur % 10));
                        carry = cur / 10;
                    }
                    while (carry > 0) {
                        dec.insert(dec.begin(), static_cast<char>('0' + (carry % 10)));
                        carry /= 10;
                    }
                }
                size_t nz = dec.find_first_not_of('0');
                out_dec = (nz == std::string::npos) ? "0" : dec.substr(nz);
                return true;
            }
            size_t idx = 0;
            bool neg = false;
            if (s[0] == '+' || s[0] == '-') { neg = (s[0] == '-'); idx = 1; }
            if (idx >= s.size() || s.find_first_not_of("0123456789", idx) != std::string::npos) {
                if (Interpreter::Current()) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                        AllocateRuntime<JSError>("SyntaxError", "Cannot convert " + s + " to a BigInt")));
                }
                return false;
            }
            size_t nz = s.find_first_not_of('0', idx);
            if (nz == std::string::npos) { out_dec = "0"; return true; }
            out_dec = (neg ? "-" : "") + s.substr(nz);
            return true;
        }
        if (Interpreter::Current()) {
            Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(
                AllocateRuntime<JSError>("TypeError", "Cannot convert value to a BigInt")));
        }
        return false;
    };

    auto* bigint_ctor = make_native("BigInt", [to_bigint_checked](const std::vector<TaggedValue>& args) -> TaggedValue {
        bool is_construct = Interpreter::Current() && !Interpreter::Current()->GetNewTarget().IsUndefined();
        if (is_construct) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "BigInt is not a constructor")));
            }
            return TaggedValue::Undefined();
        }
        if (args.empty() || args[0].IsUndefined() || args[0].IsNull() || args[0].IsSymbol()) {
            if (Interpreter::Current()) {
                Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", "Cannot convert value to a BigInt")));
            }
            return TaggedValue::Undefined();
        }
        TaggedValue v = args[0];
        if (v.IsHeapObject() && v.AsHeapObject()->IsBigInt()) {
            return v;
        }
        if (v.IsSmi()) {
            return TaggedValue::FromHeapObject(AllocateRuntime<JSBigInt>(static_cast<int64_t>(v.AsSmi())));
        }
        if (v.IsDouble()) {
            double d = v.AsDouble();
            if (std::isnan(d) || std::isinf(d) || std::trunc(d) != d) {
                if (Interpreter::Current()) {
                    Interpreter::Current()->SetPendingException(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("RangeError", "The number cannot be converted to a BigInt because it is not an integer")));
                }
                return TaggedValue::Undefined();
            }
            return TaggedValue::FromHeapObject(AllocateRuntime<JSBigInt>(static_cast<int64_t>(d)));
        }
        std::string dec;
        if (!to_bigint_checked(v, dec)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(AllocateRuntime<JSBigInt>(dec));
    });

    auto make_as_n = [&](const char* name, bool is_signed) {
        auto* fn = make_native(name, [to_index_checked, to_bigint_checked, is_signed](const std::vector<TaggedValue>& args) -> TaggedValue {
            int64_t bits = 0;
            if (!to_index_checked(args.empty() ? TaggedValue::Undefined() : args[0], bits)) return TaggedValue::Undefined();
            std::string dec;
            if (!to_bigint_checked(args.size() > 1 ? args[1] : TaggedValue::Undefined(), dec)) return TaggedValue::Undefined();
            if (bits == 0) return TaggedValue::FromHeapObject(AllocateRuntime<JSBigInt>(0));
            if (bits <= 64) {
                const uint64_t mask = (bits == 64) ? ~uint64_t{0} : ((uint64_t{1} << bits) - 1);
                const bool neg = (!dec.empty() && dec[0] == '-');
                uint64_t mod = 0;
                for (size_t i = neg ? 1 : 0; i < dec.size(); ++i) {
                    mod = (mod * 10ULL + static_cast<uint64_t>(dec[i] - '0')) & mask;
                }
                if (neg) {
                    mod = (0ULL - mod) & mask;
                }
                if (is_signed) {
                    if (bits < 64 && (mod & (uint64_t{1} << (bits - 1)))) {
                        int64_t sv = static_cast<int64_t>(mod) - static_cast<int64_t>(uint64_t{1} << bits);
                        return TaggedValue::FromHeapObject(AllocateRuntime<JSBigInt>(sv));
                    }
                    if (bits == 64) {
                        return TaggedValue::FromHeapObject(AllocateRuntime<JSBigInt>(static_cast<int64_t>(mod)));
                    }
                    return TaggedValue::FromHeapObject(AllocateRuntime<JSBigInt>(static_cast<int64_t>(mod)));
                }
                return TaggedValue::FromHeapObject(AllocateRuntime<JSBigInt>(std::to_string(mod)));
            }
            return TaggedValue::FromHeapObject(AllocateRuntime<JSBigInt>(dec));
        });
        fn->SetNamedProperty("length", TaggedValue::FromSmi(2), next_sid);
        fn->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
        bigint_ctor->SetNamedProperty(name, TaggedValue::FromHeapObject(fn), next_sid);
        bigint_ctor->SetOwnPropertyAttributes(name, PropertyAttributes::Writable | PropertyAttributes::Configurable);
    };
    make_as_n("asIntN", true);
    make_as_n("asUintN", false);

    bigint_ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(bigint_proto), next_sid);
    bigint_proto->SetNamedProperty("constructor", TaggedValue::FromHeapObject(bigint_ctor), next_sid);
    realm.SetBigIntPrototype(bigint_proto);
    realm.GetGlobalObject()->SetNamedProperty("BigInt", TaggedValue::FromHeapObject(bigint_ctor), next_sid);
}

} // namespace aether
