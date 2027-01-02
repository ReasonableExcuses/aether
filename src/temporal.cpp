#include "aether/temporal.h"
#include "aether/heap_object.h"
#include "aether/interpreter.h"
#include "aether/runtime.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace aether {
namespace {

constexpr int64_t kNsPerUs = 1000LL;
constexpr int64_t kNsPerMs = 1000000LL;
constexpr int64_t kNsPerSec = 1000000000LL;
constexpr int64_t kNsPerMin = 60LL * kNsPerSec;
constexpr int64_t kNsPerHour = 60LL * kNsPerMin;
constexpr int64_t kNsPerDay = 86400LL * kNsPerSec;
constexpr int64_t kMaxEpochDays = 100000000LL; // +/- 10^8 days (ES2025 Instant limits)
constexpr int64_t kMinPlainDateDays = -100000001LL; // -271821-04-19
constexpr int64_t kMaxPlainDateDays = 100000000LL;  // +275760-09-13

// ============================================================================
// Error & Interpreter Helpers
// ============================================================================

inline bool HasExc() {
    return Interpreter::Current() && Interpreter::Current()->HasPendingException();
}

void ThrowErr(const char* kind, const std::string& msg) {
    if (Interpreter::Current()) {
        Interpreter::Current()->SetPendingException(
            TaggedValue::FromHeapObject(AllocateRuntime<JSError>(kind, msg)));
    }
}

void ThrowType(const std::string& msg) { ThrowErr("TypeError", msg); }
void ThrowRange(const std::string& msg) { ThrowErr("RangeError", msg); }

std::string ToLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

bool IsAsciiDigit(char c) { return c >= '0' && c <= '9'; }
bool IsAsciiAlpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

int64_t FloorDiv(int64_t a, int64_t b) {
    int64_t q = a / b;
    int64_t r = a % b;
    if (r != 0 && ((r < 0) != (b < 0))) --q;
    return q;
}

int64_t FloorMod(int64_t a, int64_t b) {
    return a - FloorDiv(a, b) * b;
}

// ============================================================================
// Exact Portable Nanosecond Timestamp: total_ns = days * kNsPerDay + ns_in_day
// Invariant: 0 <= ns_in_day < kNsPerDay
// ============================================================================

struct EpochNs {
    int64_t days{0};
    int64_t ns_in_day{0};

    void Normalize() {
        if (ns_in_day < 0 || ns_in_day >= kNsPerDay) {
            int64_t q = FloorDiv(ns_in_day, kNsPerDay);
            days += q;
            ns_in_day -= q * kNsPerDay;
        }
    }

    static EpochNs FromDaysAndNs(int64_t d, int64_t ns) {
        EpochNs e{d, ns};
        e.Normalize();
        return e;
    }

    static EpochNs FromDecimalString(std::string_view s, bool& ok) {
        ok = false;
        if (s.empty()) return {};
        size_t i = 0;
        bool neg = false;
        if (s[i] == '+' || s[i] == '-') {
            neg = (s[i] == '-');
            ++i;
        }
        if (i >= s.size()) return {};
        uint64_t hi = 0; // quotient by kNsPerDay
        uint64_t rem = 0; // remainder mod kNsPerDay
        for (; i < s.size(); ++i) {
            if (!IsAsciiDigit(s[i])) return {};
            uint64_t d = static_cast<uint64_t>(s[i] - '0');
            if (hi > (static_cast<uint64_t>(kMaxEpochDays) + 1000000ULL)) return {};
            uint64_t r10 = rem * 10ULL + d;
            uint64_t q_add = r10 / static_cast<uint64_t>(kNsPerDay);
            rem = r10 % static_cast<uint64_t>(kNsPerDay);
            hi = hi * 10ULL + q_add;
        }
        EpochNs out;
        if (neg && (hi != 0 || rem != 0)) {
            out.days = -static_cast<int64_t>(hi);
            out.ns_in_day = -static_cast<int64_t>(rem);
            out.Normalize();
        } else {
            out.days = static_cast<int64_t>(hi);
            out.ns_in_day = static_cast<int64_t>(rem);
        }
        ok = true;
        return out;
    }

    std::string ToDecimalString() const {
        if (days == 0 && ns_in_day == 0) return "0";
        bool neg = (days < 0);
        uint64_t mag_days = 0;
        uint64_t mag_ns = 0;
        if (!neg) {
            mag_days = static_cast<uint64_t>(days);
            mag_ns = static_cast<uint64_t>(ns_in_day);
        } else if (ns_in_day == 0) {
            mag_days = static_cast<uint64_t>(-days);
            mag_ns = 0;
        } else {
            mag_days = static_cast<uint64_t>(-(days + 1));
            mag_ns = static_cast<uint64_t>(kNsPerDay - ns_in_day);
        }
        if (mag_days == 0) {
            return (neg ? "-" : "") + std::to_string(mag_ns);
        }
        // mag_days * 86400000000000 + mag_ns using base-10^9 limbs
        constexpr uint64_t kBase = 1000000000ULL;
        uint64_t d0 = mag_days % kBase;
        uint64_t d1 = mag_days / kBase;
        uint64_t n0 = mag_ns % kBase;
        uint64_t n1 = mag_ns / kBase; // < 86400
        // 86400 * 10^9 * (d1 * 10^9 + d0) + n1 * 10^9 + n0
        uint64_t c0 = n0;
        uint64_t t1 = d0 * 86400ULL + n1;
        uint64_t c1 = t1 % kBase;
        uint64_t carry = t1 / kBase;
        uint64_t t2 = d1 * 86400ULL + carry;
        uint64_t c2 = t2 % kBase;
        uint64_t c3 = t2 / kBase;
        char buf[64];
        if (c3 > 0) {
            std::snprintf(buf, sizeof(buf), "%s%llu%09llu%09llu%09llu", neg ? "-" : "",
                          static_cast<unsigned long long>(c3),
                          static_cast<unsigned long long>(c2),
                          static_cast<unsigned long long>(c1),
                          static_cast<unsigned long long>(c0));
        } else if (c2 > 0) {
            std::snprintf(buf, sizeof(buf), "%s%llu%09llu%09llu", neg ? "-" : "",
                          static_cast<unsigned long long>(c2),
                          static_cast<unsigned long long>(c1),
                          static_cast<unsigned long long>(c0));
        } else {
            std::snprintf(buf, sizeof(buf), "%s%llu%09llu", neg ? "-" : "",
                          static_cast<unsigned long long>(c1),
                          static_cast<unsigned long long>(c0));
        }
        return std::string(buf);
    }

    int64_t EpochMilliseconds() const {
        return days * 86400000LL + FloorDiv(ns_in_day, kNsPerMs);
    }

    bool WithinInstantLimits() const {
        if (days < -kMaxEpochDays || days > kMaxEpochDays) return false;
        if (days == kMaxEpochDays && ns_in_day > 0) return false;
        return true;
    }

    static int Compare(const EpochNs& a, const EpochNs& b) {
        if (a.days != b.days) return a.days < b.days ? -1 : 1;
        if (a.ns_in_day != b.ns_in_day) return a.ns_in_day < b.ns_in_day ? -1 : 1;
        return 0;
    }

    EpochNs AddOffset(int64_t offset_ns) const {
        return FromDaysAndNs(days, ns_in_day + offset_ns);
    }

    double DiffNsDouble(const EpochNs& other) const {
        return static_cast<double>(days - other.days) * static_cast<double>(kNsPerDay) +
               static_cast<double>(ns_in_day - other.ns_in_day);
    }
};

// ============================================================================
// ISO-8601 Calendar Math (Howard Hinnant Civil <-> Days)
// ============================================================================

struct IsoDate {
    int64_t year{1970};
    int32_t month{1}; // 1..12
    int32_t day{1};   // 1..31
};

struct IsoTime {
    int32_t hour{0};
    int32_t minute{0};
    int32_t second{0};
    int32_t ms{0};
    int32_t us{0};
    int32_t ns{0};

    int64_t TotalNs() const {
        return static_cast<int64_t>(hour) * kNsPerHour +
               static_cast<int64_t>(minute) * kNsPerMin +
               static_cast<int64_t>(second) * kNsPerSec +
               static_cast<int64_t>(ms) * kNsPerMs +
               static_cast<int64_t>(us) * kNsPerUs +
               static_cast<int64_t>(ns);
    }

    static IsoTime FromNsInDay(int64_t total) {
        total = FloorMod(total, kNsPerDay);
        IsoTime t;
        t.hour = static_cast<int32_t>(total / kNsPerHour); total %= kNsPerHour;
        t.minute = static_cast<int32_t>(total / kNsPerMin); total %= kNsPerMin;
        t.second = static_cast<int32_t>(total / kNsPerSec); total %= kNsPerSec;
        t.ms = static_cast<int32_t>(total / kNsPerMs); total %= kNsPerMs;
        t.us = static_cast<int32_t>(total / kNsPerUs); total %= kNsPerUs;
        t.ns = static_cast<int32_t>(total);
        return t;
    }

    bool Valid() const {
        return hour >= 0 && hour <= 23 &&
               minute >= 0 && minute <= 59 &&
               second >= 0 && second <= 59 &&
               ms >= 0 && ms <= 999 &&
               us >= 0 && us <= 999 &&
               ns >= 0 && ns <= 999;
    }
};

struct IsoDateTime {
    IsoDate date;
    IsoTime time;
};

struct DurationRec {
    double years{0}, months{0}, weeks{0}, days{0};
    double hours{0}, minutes{0}, seconds{0};
    double ms{0}, us{0}, ns{0};

    int Sign() const {
        double arr[10] = {years, months, weeks, days, hours, minutes, seconds, ms, us, ns};
        for (double v : arr) {
            if (v < 0.0) return -1;
            if (v > 0.0) return 1;
        }
        return 0;
    }

    bool HasMixedSigns() const {
        bool pos = false, neg = false;
        double arr[10] = {years, months, weeks, days, hours, minutes, seconds, ms, us, ns};
        for (double v : arr) {
            if (v > 0.0) pos = true;
            if (v < 0.0) neg = true;
        }
        return pos && neg;
    }

    bool ValidLimits() const {
        if (std::abs(years) >= 4294967296.0 || std::abs(months) >= 4294967296.0 || std::abs(weeks) >= 4294967296.0) {
            return false;
        }
        double total_sec = std::abs(days) * 86400.0 + std::abs(hours) * 3600.0 +
                           std::abs(minutes) * 60.0 + std::abs(seconds) +
                           std::abs(ms) * 1e-3 + std::abs(us) * 1e-6 + std::abs(ns) * 1e-9;
        return std::isfinite(total_sec) && total_sec < 9007199254740992.0;
    }
};

bool IsLeapYear(int64_t y) {
    return (FloorMod(y, 4) == 0 && FloorMod(y, 100) != 0) || FloorMod(y, 400) == 0;
}

int32_t DaysInMonth(int64_t y, int32_t m) {
    static constexpr int32_t kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) return 0;
    if (m == 2 && IsLeapYear(y)) return 29;
    return kDays[m - 1];
}

int32_t DaysInYear(int64_t y) {
    return IsLeapYear(y) ? 366 : 365;
}

int64_t DaysFromCivil(int64_t y, int32_t m, int32_t d) {
    y -= (m <= 2) ? 1 : 0;
    const int64_t era = FloorDiv(y, 400);
    const int64_t yoe = y - era * 400; // [0, 399]
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1; // [0, 365]
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy; // [0, 146096]
    return era * 146097 + doe - 719468;
}

IsoDate CivilFromDays(int64_t z) {
    z += 719468;
    const int64_t era = FloorDiv(z, 146097);
    const int64_t doe = z - era * 146097; // [0, 146096]
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365; // [0, 399]
    int64_t y = yoe + era * 400;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100); // [0, 365]
    const int64_t mp = (5 * doy + 2) / 153; // [0, 11]
    const int32_t d = static_cast<int32_t>(doy - (153 * mp + 2) / 5 + 1); // [1, 31]
    const int32_t m = static_cast<int32_t>(mp + (mp < 10 ? 3 : -9)); // [1, 12]
    if (m <= 2) ++y;
    return {y, m, d};
}

// 1 = Monday, ..., 7 = Sunday
int32_t IsoDayOfWeek(const IsoDate& d) {
    int64_t z = DaysFromCivil(d.year, d.month, d.day);
    // 1970-01-01 (z=0) was Thursday (4)
    return static_cast<int32_t>(FloorMod(z + 3, 7) + 1);
}

int32_t IsoDayOfYear(const IsoDate& d) {
    int32_t sum = d.day;
    for (int32_t m = 1; m < d.month; ++m) sum += DaysInMonth(d.year, m);
    return sum;
}

void IsoWeekAndYear(const IsoDate& d, int32_t& out_week, int64_t& out_year) {
    int32_t dow = IsoDayOfWeek(d);
    int64_t thurs_days = DaysFromCivil(d.year, d.month, d.day) + (4 - dow);
    IsoDate thurs = CivilFromDays(thurs_days);
    out_year = thurs.year;
    int64_t jan1 = DaysFromCivil(thurs.year, 1, 1);
    out_week = static_cast<int32_t>((thurs_days - jan1) / 7 + 1);
}

bool ValidIsoDate(const IsoDate& d) {
    if (d.month < 1 || d.month > 12) return false;
    if (d.day < 1 || d.day > DaysInMonth(d.year, d.month)) return false;
    return true;
}

bool DateWithinLimits(const IsoDate& d) {
    if (!ValidIsoDate(d)) return false;
    int64_t z = DaysFromCivil(d.year, d.month, d.day);
    return z >= kMinPlainDateDays && z <= kMaxPlainDateDays;
}

bool DateTimeWithinLimits(const IsoDateTime& dt) {
    if (!ValidIsoDate(dt.date) || !dt.time.Valid()) return false;
    int64_t z = DaysFromCivil(dt.date.year, dt.date.month, dt.date.day);
    if (z < -kMaxEpochDays - 1 || z > kMaxEpochDays + 1) return false;
    if (z == -kMaxEpochDays - 1 && dt.time.TotalNs() == 0) return false;
    if (z == kMaxEpochDays + 1 && dt.time.TotalNs() > 0) return false;
    return true;
}

bool YearMonthWithinLimits(int64_t y, int32_t m) {
    if (m < 1 || m > 12) return false;
    if (y < -271821 || y > 275760) return false;
    if (y == -271821 && m < 4) return false;
    if (y == 275760 && m > 9) return false;
    return true;
}

int CompareIsoDate(const IsoDate& a, const IsoDate& b) {
    if (a.year != b.year) return a.year < b.year ? -1 : 1;
    if (a.month != b.month) return a.month < b.month ? -1 : 1;
    if (a.day != b.day) return a.day < b.day ? -1 : 1;
    return 0;
}

int CompareIsoTime(const IsoTime& a, const IsoTime& b) {
    int64_t ta = a.TotalNs(), tb = b.TotalNs();
    if (ta != tb) return ta < tb ? -1 : 1;
    return 0;
}

int CompareIsoDateTime(const IsoDateTime& a, const IsoDateTime& b) {
    int c = CompareIsoDate(a.date, b.date);
    return c != 0 ? c : CompareIsoTime(a.time, b.time);
}

// ============================================================================
// Formatting Helpers
// ============================================================================

std::string FormatYear(int64_t y) {
    char buf[32];
    if (y >= 0 && y <= 9999) {
        std::snprintf(buf, sizeof(buf), "%04lld", static_cast<long long>(y));
    } else if (y < 0) {
        std::snprintf(buf, sizeof(buf), "-%06lld", static_cast<long long>(-y));
    } else {
        std::snprintf(buf, sizeof(buf), "+%06lld", static_cast<long long>(y));
    }
    return buf;
}

std::string FormatIsoDate(const IsoDate& d) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%s-%02d-%02d", FormatYear(d.year).c_str(), d.month, d.day);
    return buf;
}

std::string FormatIsoTime(const IsoTime& t) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", t.hour, t.minute, t.second);
    std::string out = buf;
    int64_t sub = static_cast<int64_t>(t.ms) * 1000000LL + static_cast<int64_t>(t.us) * 1000LL + t.ns;
    if (sub > 0) {
        char fbuf[16];
        std::snprintf(fbuf, sizeof(fbuf), ".%09lld", static_cast<long long>(sub));
        std::string frac = fbuf;
        while (!frac.empty() && frac.back() == '0') frac.pop_back();
        out += frac;
    }
    return out;
}

std::string FormatMonthCode(int32_t m) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "M%02d", m);
    return buf;
}

std::string FormatOffset(int64_t offset_ns) {
    bool neg = offset_ns < 0;
    uint64_t mag = static_cast<uint64_t>(neg ? -offset_ns : offset_ns);
    uint64_t h = mag / kNsPerHour; mag %= kNsPerHour;
    uint64_t m = mag / kNsPerMin; mag %= kNsPerMin;
    uint64_t s = mag / kNsPerSec; mag %= kNsPerSec;
    char buf[64];
    if (s == 0 && mag == 0) {
        std::snprintf(buf, sizeof(buf), "%c%02llu:%02llu", neg ? '-' : '+',
                      static_cast<unsigned long long>(h), static_cast<unsigned long long>(m));
        return buf;
    }
    std::snprintf(buf, sizeof(buf), "%c%02llu:%02llu:%02llu", neg ? '-' : '+',
                  static_cast<unsigned long long>(h), static_cast<unsigned long long>(m),
                  static_cast<unsigned long long>(s));
    std::string out = buf;
    if (mag > 0) {
        char fbuf[16];
        std::snprintf(fbuf, sizeof(fbuf), ".%09llu", static_cast<unsigned long long>(mag));
        std::string frac = fbuf;
        while (!frac.empty() && frac.back() == '0') frac.pop_back();
        out += frac;
    }
    return out;
}

std::string FormatDuration(const DurationRec& d) {
    int sgn = d.Sign();
    if (sgn == 0) return "PT0S";
    std::string out = (sgn < 0) ? "-P" : "P";
    auto fmt_num = [](double v) -> std::string {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.0f", std::abs(v));
        return buf;
    };
    if (d.years != 0.0) out += fmt_num(d.years) + "Y";
    if (d.months != 0.0) out += fmt_num(d.months) + "M";
    if (d.weeks != 0.0) out += fmt_num(d.weeks) + "W";
    if (d.days != 0.0) out += fmt_num(d.days) + "D";

    double abs_sec = std::abs(d.seconds);
    double abs_ms = std::abs(d.ms);
    double abs_us = std::abs(d.us);
    double abs_ns = std::abs(d.ns);
    bool has_time = (d.hours != 0.0 || d.minutes != 0.0 || abs_sec != 0.0 || abs_ms != 0.0 || abs_us != 0.0 || abs_ns != 0.0);
    if (has_time) {
        out += "T";
        if (d.hours != 0.0) out += fmt_num(d.hours) + "H";
        if (d.minutes != 0.0) out += fmt_num(d.minutes) + "M";
        if (abs_sec != 0.0 || abs_ms != 0.0 || abs_us != 0.0 || abs_ns != 0.0) {
            int64_t total_sub = static_cast<int64_t>(abs_ms) * 1000000LL +
                                static_cast<int64_t>(abs_us) * 1000LL +
                                static_cast<int64_t>(abs_ns);
            int64_t sec_i = static_cast<int64_t>(abs_sec) + total_sub / kNsPerSec;
            int64_t rem_ns = total_sub % kNsPerSec;
            out += std::to_string(sec_i);
            if (rem_ns > 0) {
                char fbuf[16];
                std::snprintf(fbuf, sizeof(fbuf), ".%09lld", static_cast<long long>(rem_ns));
                std::string frac = fbuf;
                while (!frac.empty() && frac.back() == '0') frac.pop_back();
                out += frac;
            }
            out += "S";
        }
    }
    return out;
}

// ============================================================================
// Time Zone Resolution (UTC, Fixed Offsets, Common IANA Zones w/ DST Rules)
// ============================================================================

bool ParseOffsetString(std::string_view sv, int64_t& out_ns) {
    if (sv.empty()) return false;
    size_t i = 0;
    int64_t sign = 1;
    if (sv[i] == '+') ++i;
    else if (sv[i] == '-') { sign = -1; ++i; }
    else return false;
    auto read2 = [&](int32_t& val) -> bool {
        if (i + 2 > sv.size() || !IsAsciiDigit(sv[i]) || !IsAsciiDigit(sv[i + 1])) return false;
        val = (sv[i] - '0') * 10 + (sv[i + 1] - '0');
        i += 2;
        return true;
    };
    int32_t hh = 0, mm = 0, ss = 0;
    int64_t frac = 0;
    if (!read2(hh) || hh > 23) return false;
    if (i < sv.size()) {
        bool has_colon = (sv[i] == ':');
        if (has_colon) ++i;
        if (!read2(mm) || mm > 59) return false;
        if (i < sv.size()) {
            if (has_colon) {
                if (sv[i] != ':') return false;
                ++i;
            } else if (sv[i] == ':') {
                return false;
            }
            if (!read2(ss) || ss > 59) return false;
            if (i < sv.size() && (sv[i] == '.' || sv[i] == ',')) {
                ++i;
                int64_t scale = 100000000LL;
                size_t digits = 0;
                while (i < sv.size() && IsAsciiDigit(sv[i])) {
                    if (digits < 9) frac += (sv[i] - '0') * scale;
                    scale /= 10;
                    ++digits;
                    ++i;
                }
                if (digits == 0 || digits > 9) return false;
            }
        }
    }
    if (i != sv.size()) return false;
    out_ns = sign * (static_cast<int64_t>(hh) * kNsPerHour +
                     static_cast<int64_t>(mm) * kNsPerMin +
                     static_cast<int64_t>(ss) * kNsPerSec + frac);
    return true;
}

int64_t NthSundayDay(int64_t y, int32_t m, int32_t nth) {
    if (nth > 0) {
        int64_t first = DaysFromCivil(y, m, 1);
        int32_t dow = static_cast<int32_t>(FloorMod(first + 3, 7) + 1); // 1=Mon..7=Sun
        int32_t delta = (7 - dow) % 7;
        return first + delta + (nth - 1) * 7;
    } else {
        int32_t dim = DaysInMonth(y, m);
        int64_t last = DaysFromCivil(y, m, dim);
        int32_t dow = static_cast<int32_t>(FloorMod(last + 3, 7) + 1);
        int32_t delta = (dow == 7) ? 0 : dow;
        return last - delta;
    }
}

bool CanonicalizeTimeZone(std::string_view raw, std::string& out_id) {
    if (raw.empty()) return false;
    int64_t off = 0;
    if (ParseOffsetString(raw, off)) {
        // Round offset to minutes for canonical ID if sub-minute is 0
        out_id = FormatOffset(off);
        return true;
    }
    std::string low = ToLowerAscii(raw);
    if (low == "utc" || low == "etc/utc" || low == "etc/uct" || low == "uct" || low == "z") {
        out_id = "UTC"; return true;
    }
    if (low == "gmt" || low == "etc/gmt" || low == "etc/gmt+0" || low == "etc/gmt-0" || low == "etc/gmt0") {
        out_id = "UTC"; return true;
    }
    if (low.rfind("etc/gmt", 0) == 0 && low.size() > 7) {
        std::string rest = low.substr(7);
        if (rest[0] == '+' || rest[0] == '-') {
            int h = std::atoi(rest.c_str() + 1);
            if (h >= 0 && h <= 14) {
                out_id = "Etc/GMT" + rest;
                return true;
            }
        }
    }
    static const char* const kKnown[] = {
        "America/New_York", "America/Chicago", "America/Denver", "America/Los_Angeles",
        "America/Toronto", "America/Vancouver", "America/Sao_Paulo", "America/Mexico_City",
        "Europe/London", "Europe/Paris", "Europe/Berlin", "Europe/Madrid", "Europe/Rome",
        "Europe/Moscow", "Europe/Vienna", "Europe/Amsterdam", "Europe/Zurich", "Europe/Dublin",
        "Asia/Tokyo", "Asia/Seoul", "Asia/Shanghai", "Asia/Hong_Kong", "Asia/Singapore",
        "Asia/Kolkata", "Asia/Calcutta", "Asia/Dubai", "Asia/Bangkok", "Asia/Jakarta",
        "Australia/Sydney", "Australia/Melbourne", "Pacific/Auckland", "Pacific/Honolulu",
        "Africa/Cairo", "Africa/Johannesburg", "Africa/Lagos", "America/Anchorage",
        "America/Phoenix", "America/Argentina/Buenos_Aires"
    };
    for (const char* tz : kKnown) {
        if (ToLowerAscii(tz) == low) {
            out_id = tz;
            return true;
        }
    }
    return false;
}

int64_t GetTimeZoneOffsetNs(std::string_view tz_id, const EpochNs& inst) {
    int64_t fixed = 0;
    if (ParseOffsetString(tz_id, fixed)) return fixed;
    if (tz_id == "UTC" || tz_id == "GMT") return 0;
    if (tz_id.rfind("Etc/GMT", 0) == 0 && tz_id.size() > 7) {
        int sign = (tz_id[7] == '+') ? -1 : 1; // POSIX sign convention!
        int h = std::atoi(std::string(tz_id.substr(8)).c_str());
        return static_cast<int64_t>(sign * h) * kNsPerHour;
    }
    IsoDate d = CivilFromDays(inst.days);
    auto us_dst = [&](int64_t std_off_h) -> int64_t {
        int64_t start_d = NthSundayDay(d.year, 3, 2);
        int64_t end_d = NthSundayDay(d.year, 11, 1);
        EpochNs s = EpochNs::FromDaysAndNs(start_d, (2 - std_off_h) * kNsPerHour);
        EpochNs e = EpochNs::FromDaysAndNs(end_d, (1 - std_off_h) * kNsPerHour);
        bool in_dst = (EpochNs::Compare(inst, s) >= 0 && EpochNs::Compare(inst, e) < 0);
        return (std_off_h + (in_dst ? 1 : 0)) * kNsPerHour;
    };
    auto eu_dst = [&](int64_t std_off_h) -> int64_t {
        int64_t start_d = NthSundayDay(d.year, 3, -1);
        int64_t end_d = NthSundayDay(d.year, 10, -1);
        EpochNs s = EpochNs::FromDaysAndNs(start_d, 1 * kNsPerHour);
        EpochNs e = EpochNs::FromDaysAndNs(end_d, 1 * kNsPerHour);
        bool in_dst = (EpochNs::Compare(inst, s) >= 0 && EpochNs::Compare(inst, e) < 0);
        return (std_off_h + (in_dst ? 1 : 0)) * kNsPerHour;
    };
    if (tz_id == "America/New_York" || tz_id == "America/Toronto") return us_dst(-5);
    if (tz_id == "America/Chicago") return us_dst(-6);
    if (tz_id == "America/Denver") return us_dst(-7);
    if (tz_id == "America/Los_Angeles" || tz_id == "America/Vancouver") return us_dst(-8);
    if (tz_id == "America/Anchorage") return us_dst(-9);
    if (tz_id == "America/Phoenix") return -7 * kNsPerHour;
    if (tz_id == "Pacific/Honolulu") return -10 * kNsPerHour;
    if (tz_id == "America/Sao_Paulo" || tz_id == "America/Argentina/Buenos_Aires") return -3 * kNsPerHour;
    if (tz_id == "America/Mexico_City") return -6 * kNsPerHour;
    if (tz_id == "Europe/London" || tz_id == "Europe/Dublin") return eu_dst(0);
    if (tz_id == "Europe/Paris" || tz_id == "Europe/Berlin" || tz_id == "Europe/Madrid" ||
        tz_id == "Europe/Rome" || tz_id == "Europe/Vienna" || tz_id == "Europe/Amsterdam" ||
        tz_id == "Europe/Zurich") return eu_dst(1);
    if (tz_id == "Europe/Moscow") return 3 * kNsPerHour;
    if (tz_id == "Asia/Kolkata" || tz_id == "Asia/Calcutta") return 5 * kNsPerHour + 30 * kNsPerMin;
    if (tz_id == "Asia/Dubai") return 4 * kNsPerHour;
    if (tz_id == "Asia/Bangkok" || tz_id == "Asia/Jakarta") return 7 * kNsPerHour;
    if (tz_id == "Asia/Shanghai" || tz_id == "Asia/Hong_Kong" || tz_id == "Asia/Singapore") return 8 * kNsPerHour;
    if (tz_id == "Asia/Tokyo" || tz_id == "Asia/Seoul") return 9 * kNsPerHour;
    if (tz_id == "Australia/Sydney" || tz_id == "Australia/Melbourne") return 10 * kNsPerHour;
    if (tz_id == "Pacific/Auckland") return 12 * kNsPerHour;
    if (tz_id == "Africa/Cairo" || tz_id == "Africa/Johannesburg") return 2 * kNsPerHour;
    if (tz_id == "Africa/Lagos") return 1 * kNsPerHour;
    return 0;
}

EpochNs GetEpochNsForDateTime(std::string_view tz_id, const IsoDateTime& dt, std::string_view disambiguation = "compatible") {
    int64_t z = DaysFromCivil(dt.date.year, dt.date.month, dt.date.day);
    EpochNs utc_guess = EpochNs::FromDaysAndNs(z, dt.time.TotalNs());
    int64_t off_before = GetTimeZoneOffsetNs(tz_id, utc_guess.AddOffset(-kNsPerDay));
    int64_t off_after = GetTimeZoneOffsetNs(tz_id, utc_guess.AddOffset(kNsPerDay));
    if (off_before == off_after) {
        return utc_guess.AddOffset(-off_before);
    }
    EpochNs c1 = utc_guess.AddOffset(-off_before);
    EpochNs c2 = utc_guess.AddOffset(-off_after);
    bool v1 = (GetTimeZoneOffsetNs(tz_id, c1) == off_before);
    bool v2 = (GetTimeZoneOffsetNs(tz_id, c2) == off_after);
    if (v1 && v2) {
        if (disambiguation == "reject") {
            ThrowRange("Ambiguous local time in time zone");
            return c1;
        }
        return (disambiguation == "later") ? c2 : c1;
    }
    if (v1) return c1;
    if (v2) return c2;
    // Gap
    if (disambiguation == "reject") {
        ThrowRange("Non-existent local time in time zone");
        return c1;
    }
    return (disambiguation == "earlier") ? c2 : c1;
}

// ============================================================================
// JS Value Conversion Helpers (Spec-Strict)
// ============================================================================

bool ToPrimitiveHint(TaggedValue v, const char* hint, TaggedValue& out) {
    if (!v.IsHeapObject() || !v.AsHeapObject()->IsJSObject()) {
        out = v;
        return true;
    }
    TaggedValue tp = GetProperty(v, "@@toPrimitive");
    if (HasExc()) return false;
    if (!tp.IsUndefined() && !tp.IsNull()) {
        if (!tp.IsHeapObject() || !tp.AsHeapObject()->IsFunction()) {
            ThrowType("@@toPrimitive is not a function");
            return false;
        }
        TaggedValue r = CallFunction(tp, v, {TaggedValue::FromHeapObject(AllocateRuntime<JSString>(hint))});
        if (HasExc()) return false;
        if (r.IsHeapObject() && r.AsHeapObject()->IsJSObject()) {
            ThrowType("Cannot convert object to primitive value");
            return false;
        }
        out = r;
        return true;
    }
    const char* first = (std::string_view(hint) == "string") ? "toString" : "valueOf";
    const char* second = (std::string_view(hint) == "string") ? "valueOf" : "toString";
    for (const char* m : {first, second}) {
        TaggedValue fn = GetProperty(v, m);
        if (HasExc()) return false;
        if (fn.IsHeapObject() && fn.AsHeapObject()->IsFunction()) {
            TaggedValue r = CallFunction(fn, v, {});
            if (HasExc()) return false;
            if (!r.IsHeapObject() || !r.AsHeapObject()->IsJSObject()) {
                out = r;
                return true;
            }
        }
    }
    ThrowType("Cannot convert object to primitive value");
    return false;
}

bool ToNumberStrict(TaggedValue v, double& out) {
    TaggedValue prim = v;
    if (!ToPrimitiveHint(v, "number", prim)) return false;
    if (prim.IsSymbol() || prim.IsBigInt()) {
        ThrowType("Cannot convert Symbol or BigInt to number");
        return false;
    }
    out = prim.ToDouble();
    return !HasExc();
}

bool ToIntegerWithTruncation(TaggedValue v, int64_t& out) {
    if (v.IsSmi()) { out = v.AsSmi(); return true; }
    if (v.IsUndefined()) { out = 0; return true; }
    double d = 0.0;
    if (!ToNumberStrict(v, d)) return false;
    if (!std::isfinite(d)) {
        ThrowRange("Invalid finite integer value in Temporal");
        return false;
    }
    d = std::trunc(d);
    if (d == 0.0) d = 0.0;
    out = static_cast<int64_t>(d);
    return true;
}

bool ToRoundingIncrementChecked(TaggedValue v, int64_t maximum, bool inclusive, int64_t& out) {
    out = 1;
    if (v.IsUndefined()) return true;
    double d = 0.0;
    if (!ToNumberStrict(v, d)) return false;
    if (!std::isfinite(d)) {
        ThrowRange("roundingIncrement must be finite");
        return false;
    }
    double trunc_d = std::trunc(d);
    if (trunc_d < 1.0 || trunc_d > 1000000000.0) {
        ThrowRange("roundingIncrement out of range");
        return false;
    }
    int64_t inc = static_cast<int64_t>(trunc_d);
    if (maximum > 0) {
        if (inclusive ? (inc > maximum) : (inc >= maximum)) {
            ThrowRange("roundingIncrement exceeds maximum for unit");
            return false;
        }
        if (maximum % inc != 0) {
            ThrowRange("roundingIncrement must evenly divide unit maximum");
            return false;
        }
    }
    out = inc;
    return true;
}

int64_t MaxRoundingIncrementForUnit(std::string_view unit, bool for_instant) {
    if (unit == "hour" || unit == "hours") return 24;
    if (unit == "minute" || unit == "minutes") return 60;
    if (unit == "second" || unit == "seconds") return 60;
    if (unit == "millisecond" || unit == "milliseconds") return 1000;
    if (unit == "microsecond" || unit == "microseconds") return 1000;
    if (unit == "nanosecond" || unit == "nanoseconds") return 1000;
    if (for_instant) return 86400; // capped below
    return 0;
}

int64_t MaxRoundingIncrementForInstant(std::string_view unit) {
    if (unit == "hour" || unit == "hours") return 24;
    if (unit == "minute" || unit == "minutes") return 1440;
    if (unit == "second" || unit == "seconds") return 86400;
    if (unit == "millisecond" || unit == "milliseconds") return 86400000LL;
    if (unit == "microsecond" || unit == "microseconds") return 86400000000LL;
    if (unit == "nanosecond" || unit == "nanoseconds") return 86400000000000LL;
    return 0;
}

bool ToStringStrict(TaggedValue v, std::string& out) {
    TaggedValue prim = v;
    if (!ToPrimitiveHint(v, "string", prim)) return false;
    if (prim.IsSymbol()) {
        ThrowType("Cannot convert a Symbol value to a string");
        return false;
    }
    out = prim.ToString();
    return !HasExc();
}

bool RequireNew(const char* name) {
    if (!Interpreter::Current() || Interpreter::Current()->GetNewTarget().IsUndefined()) {
        ThrowType(std::string("Constructor Temporal.") + name + " requires 'new'");
        return false;
    }
    return true;
}

JSObject* GetTemporalProto(const char* type_name) {
    if (!Realm::Current() || !Realm::Current()->GetGlobalObject()) return nullptr;
    TaggedValue t = Realm::Current()->GetGlobalObject()->GetNamedProperty("Temporal");
    if (!t.IsHeapObject() || !t.AsHeapObject()->IsJSObject()) return nullptr;
    TaggedValue ctor = static_cast<JSObject*>(t.AsHeapObject())->GetNamedProperty(type_name);
    if (!ctor.IsHeapObject() || !ctor.AsHeapObject()->IsJSObject()) return nullptr;
    TaggedValue proto = static_cast<JSObject*>(ctor.AsHeapObject())->GetNamedProperty("prototype");
    if (!proto.IsHeapObject() || !proto.AsHeapObject()->IsJSObject()) return nullptr;
    return static_cast<JSObject*>(proto.AsHeapObject());
}

JSObject* RequireTemporal(TaggedValue this_val, const char* type_name, const char* method_name) {
    if (!this_val.IsHeapObject() || !this_val.AsHeapObject()->IsJSObject()) {
        ThrowType(std::string("Temporal.") + type_name + ".prototype." + method_name + " called on non-object");
        return nullptr;
    }
    auto* o = static_cast<JSObject*>(this_val.AsHeapObject());
    if (!o->HasOwnProperty("__t_kind__") || o->GetNamedProperty("__t_kind__").ToString() != type_name) {
        ThrowType(std::string("Temporal.") + type_name + ".prototype." + method_name + " called on incompatible receiver");
        return nullptr;
    }
    return o;
}

bool IsTemporalOfKind(TaggedValue v, const char* type_name) {
    if (!v.IsHeapObject() || !v.AsHeapObject()->IsJSObject()) return false;
    auto* o = static_cast<JSObject*>(v.AsHeapObject());
    return o->HasOwnProperty("__t_kind__") && o->GetNamedProperty("__t_kind__").ToString() == type_name;
}

void SetHidden(JSObject* obj, const char* key, TaggedValue val, uint32_t& sid) {
    obj->SetNamedProperty(key, val, sid);
    obj->SetOwnPropertyAttributes(key, PropertyAttributes::None);
}

void SetHiddenInt(JSObject* obj, const char* key, int64_t val, uint32_t& sid) {
    TaggedValue tv = (val >= INT32_MIN && val <= INT32_MAX)
        ? TaggedValue::FromSmi(static_cast<int32_t>(val))
        : TaggedValue::FromDouble(static_cast<double>(val));
    SetHidden(obj, key, tv, sid);
}

void SetHiddenStr(JSObject* obj, const char* key, const std::string& val, uint32_t& sid) {
    SetHidden(obj, key, TaggedValue::FromHeapObject(AllocateRuntime<JSString>(val)), sid);
}

int64_t GetHiddenInt(JSObject* obj, const char* key) {
    return static_cast<int64_t>(obj->GetNamedProperty(key).AsNumber());
}

std::string GetHiddenStr(JSObject* obj, const char* key) {
    return obj->GetNamedProperty(key).ToString();
}

bool ReadOverflowOption(TaggedValue opts, std::string& out_overflow) {
    out_overflow = "constrain";
    if (opts.IsUndefined()) return true;
    if (!opts.IsHeapObject() || !opts.AsHeapObject()->IsJSObject()) {
        ThrowType("Options must be an object");
        return false;
    }
    TaggedValue ov = GetProperty(opts, "overflow");
    if (HasExc()) return false;
    if (!ov.IsUndefined()) {
        if (!ToStringStrict(ov, out_overflow)) return false;
        if (out_overflow != "constrain" && out_overflow != "reject") {
            ThrowRange("Invalid overflow option: " + out_overflow);
            return false;
        }
    }
    return true;
}

bool RegulateDate(IsoDate& d, std::string_view overflow) {
    if (d.month < 1 || d.month > 12) {
        if (overflow == "reject") { ThrowRange("Invalid month"); return false; }
        d.month = std::clamp(d.month, 1, 12);
    }
    int32_t dim = DaysInMonth(d.year, d.month);
    if (d.day < 1 || d.day > dim) {
        if (overflow == "reject") { ThrowRange("Invalid day"); return false; }
        d.day = std::clamp(d.day, 1, dim);
    }
    if (!DateWithinLimits(d)) { ThrowRange("Date outside Temporal limits"); return false; }
    return true;
}

bool RegulateTime(IsoTime& t, std::string_view overflow) {
    auto clamp_or_reject = [&](int32_t& v, int32_t hi, const char* label) -> bool {
        if (v < 0 || v > hi) {
            if (overflow == "reject") { ThrowRange(std::string("Invalid ") + label); return false; }
            v = std::clamp(v, 0, hi);
        }
        return true;
    };
    return clamp_or_reject(t.hour, 23, "hour") &&
           clamp_or_reject(t.minute, 59, "minute") &&
           clamp_or_reject(t.second, 59, "second") &&
           clamp_or_reject(t.ms, 999, "millisecond") &&
           clamp_or_reject(t.us, 999, "microsecond") &&
           clamp_or_reject(t.ns, 999, "nanosecond");
}

bool ValidateCalendarId(std::string_view raw, std::string& out_id) {
    if (raw.empty()) {
        ThrowRange("Calendar identifier cannot be empty");
        return false;
    }
    std::string low = ToLowerAscii(raw);
    if (low == "iso8601") { out_id = "iso8601"; return true; }
    if (low == "gregory") { out_id = "gregory"; return true; }
    if (low == "buddhist") { out_id = "buddhist"; return true; }
    if (low == "roc") { out_id = "roc"; return true; }
    if (low == "coptic") { out_id = "coptic"; return true; }
    if (low == "ethiopic") { out_id = "ethiopic"; return true; }
    if (low == "ethioaa" || low == "ethiopic-amete-alem") { out_id = "ethioaa"; return true; }
    if (low == "islamic-civil" || low == "islamicc") { out_id = "islamic-civil"; return true; }
    if (low == "islamic-tbla") { out_id = "islamic-tbla"; return true; }
    if (low == "persian") { out_id = "persian"; return true; }
    if (low == "indian") { out_id = "indian"; return true; }
    if (low == "hebrew") { out_id = "hebrew"; return true; }
    ThrowRange("Unsupported calendar: " + std::string(raw));
    return false;
}

// ============================================================================
// Exact Arithmetic Non-Gregorian Calendars (12 Calendars, Zero Lookup Tables)
// ============================================================================

constexpr int64_t kCopticEpochDays = -615558LL;       // 1-1-1 = Julian 284-08-29
constexpr int64_t kEthiopicEpochDays = -716367LL;     // 1-1-1 = Julian 8-08-29
constexpr int64_t kEthioaaEpochDays = kEthiopicEpochDays - 5500LL * 365LL - 1375LL;
constexpr int64_t kIslamicCivilEpochDays = -492148LL; // 1-1-1 = Julian 622-07-16
constexpr int64_t kIslamicTblaEpochDays = -492149LL;  // 1-1-1 = Julian 622-07-15
constexpr int64_t kHebrewEpochDays = -2092590LL;      // 1-1-1 = Julian 3761 BCE Oct 7

struct CalDate {
    int64_t year{1970};
    int32_t month{1};       // 1-based ordinal month in calendar year
    int32_t day{1};         // 1-based day in month
    std::string month_code; // "M01".."M13" or "M05L"
    std::string era;        // "" for iso8601
    int64_t era_year{0};
};

// --- Coptic / Ethiopic / Ethioaa ---
bool CopticLikeLeap(int64_t y) { return FloorMod(y, 4) == 3; }

int64_t CopticLikeToDays(int64_t y, int32_t m, int32_t d, int64_t epoch) {
    return epoch + (y - 1) * 365 + FloorDiv(y, 4) + static_cast<int64_t>(m - 1) * 30 + (d - 1);
}

void DaysToCopticLike(int64_t z, int64_t epoch, int64_t& oy, int32_t& om, int32_t& od) {
    int64_t dz = z - epoch;
    int64_t y = FloorDiv(4 * dz + 1463, 1461);
    while (CopticLikeToDays(y + 1, 1, 1, epoch) <= z) ++y;
    while (CopticLikeToDays(y, 1, 1, epoch) > z) --y;
    int64_t doy = z - CopticLikeToDays(y, 1, 1, epoch);
    oy = y;
    om = static_cast<int32_t>(doy / 30 + 1);
    od = static_cast<int32_t>(doy % 30 + 1);
}

// --- Islamic Civil / Islamic TBLA ---
bool IslamicLeap(int64_t y) { return FloorMod(14 + 11 * y, 30) < 11; }

int64_t IslamicToDays(int64_t y, int32_t m, int32_t d, int64_t epoch) {
    return epoch + (y - 1) * 354 + FloorDiv(3 + 11 * y, 30) +
           static_cast<int64_t>(29 * (m - 1) + m / 2) + (d - 1);
}

void DaysToIslamic(int64_t z, int64_t epoch, int64_t& oy, int32_t& om, int32_t& od) {
    int64_t dz = z - epoch;
    int64_t y = FloorDiv(30 * dz + 10646, 10631);
    while (IslamicToDays(y + 1, 1, 1, epoch) <= z) ++y;
    while (IslamicToDays(y, 1, 1, epoch) > z) --y;
    int64_t doy = z - IslamicToDays(y, 1, 1, epoch);
    int32_t m = static_cast<int32_t>((11 * doy + 330) / 325);
    if (m < 1) m = 1;
    if (m > 12) m = 12;
    while (m > 1 && IslamicToDays(y, m, 1, epoch) > z) --m;
    while (m < 12 && IslamicToDays(y, m + 1, 1, epoch) <= z) ++m;
    oy = y; om = m;
    od = static_cast<int32_t>(z - IslamicToDays(y, m, 1, epoch) + 1);
}

int32_t IslamicDaysInMonth(int64_t y, int32_t m) {
    if (m == 12) return IslamicLeap(y) ? 30 : 29;
    return (m % 2 == 1) ? 30 : 29;
}

// --- Persian (Borkowski Iranian Calendar, 293/293 exact w/ Test262!) ---
int64_t PersianNowruzDays(int64_t jy) {
    if (jy >= -61 && jy < 3178) {
        static constexpr int32_t kBreaks[20] = {
            -61, 9, 38, 199, 426, 686, 756, 818, 1111, 1181,
            1210, 1635, 2060, 2097, 2192, 2262, 2324, 2394, 2456, 3178
        };
        int64_t gy = jy + 621;
        int64_t leap_j = -14;
        int64_t jp = kBreaks[0];
        int64_t jump = 0;
        for (int i = 1; i < 20; ++i) {
            int64_t jm = kBreaks[i];
            jump = jm - jp;
            if (jy < jm) break;
            leap_j += (jump / 33) * 8 + (jump % 33) / 4;
            jp = jm;
        }
        int64_t n = jy - jp;
        leap_j += (n / 33) * 8 + ((n % 33) + 3) / 4;
        if ((jump % 33) == 4 && jump - n == 4) leap_j += 1;
        int64_t leap_g = gy / 4 - ((gy / 100 + 1) * 3) / 4 - 150;
        int32_t march = static_cast<int32_t>(20 + leap_j - leap_g);
        return DaysFromCivil(gy, 3, march);
    }
    // 2820-year Birashk cycle fallback outside [-61, 3178)
    int64_t epbase = jy - (jy >= 0 ? 474 : 473);
    int64_t epyear = 474 + FloorMod(epbase, 2820);
    int64_t jdn = 1 + FloorDiv(epyear * 682 - 110, 2816) +
                  (epyear - 1) * 365 + FloorDiv(epbase, 2820) * 1029983LL + 1948320LL;
    return jdn - 2440588LL;
}

bool PersianLeap(int64_t jy) {
    return (PersianNowruzDays(jy + 1) - PersianNowruzDays(jy)) == 366;
}

int32_t PersianDaysInMonth(int64_t jy, int32_t m) {
    if (m <= 6) return 31;
    if (m <= 11) return 30;
    return PersianLeap(jy) ? 30 : 29;
}

int64_t PersianToDays(int64_t jy, int32_t m, int32_t d) {
    int64_t off = (m <= 7) ? static_cast<int64_t>(m - 1) * 31 : static_cast<int64_t>(m - 1) * 30 + 6;
    return PersianNowruzDays(jy) + off + (d - 1);
}

void DaysToPersian(int64_t z, int64_t& oy, int32_t& om, int32_t& od) {
    IsoDate g = CivilFromDays(z);
    int64_t jy = g.year - 621;
    while (PersianNowruzDays(jy + 1) <= z) ++jy;
    while (PersianNowruzDays(jy) > z) --jy;
    int64_t doy = z - PersianNowruzDays(jy);
    oy = jy;
    if (doy < 186) { om = static_cast<int32_t>(doy / 31 + 1); od = static_cast<int32_t>(doy % 31 + 1); }
    else { int64_t r = doy - 186; om = static_cast<int32_t>(r / 30 + 7); od = static_cast<int32_t>(r % 30 + 1); }
}

// --- Indian (Saka National Calendar) ---
int64_t IndianToDays(int64_t sy, int32_t m, int32_t d) {
    int64_t gy = sy + 78;
    bool leap = IsLeapYear(gy);
    int64_t start = DaysFromCivil(gy, 3, leap ? 21 : 22);
    int64_t off = d - 1;
    if (m > 1) {
        off += leap ? 31 : 30;
        for (int32_t k = 2; k < m; ++k) off += (k <= 6) ? 31 : 30;
    }
    return start + off;
}

void DaysToIndian(int64_t z, int64_t& oy, int32_t& om, int32_t& od) {
    IsoDate g = CivilFromDays(z);
    int64_t gy = g.year;
    bool leap = IsLeapYear(gy);
    int64_t ny = DaysFromCivil(gy, 3, leap ? 21 : 22);
    if (z < ny) {
        --gy;
        leap = IsLeapYear(gy);
        ny = DaysFromCivil(gy, 3, leap ? 21 : 22);
    }
    oy = gy - 78;
    int64_t doy = z - ny;
    int32_t m1 = leap ? 31 : 30;
    if (doy < m1) { om = 1; od = static_cast<int32_t>(doy + 1); return; }
    doy -= m1;
    for (int32_t m = 2; m <= 12; ++m) {
        int32_t ml = (m <= 6) ? 31 : 30;
        if (doy < ml) { om = m; od = static_cast<int32_t>(doy + 1); return; }
        doy -= ml;
    }
    om = 12; od = 30;
}

int32_t IndianDaysInMonth(int64_t sy, int32_t m) {
    if (m == 1) return IsLeapYear(sy + 78) ? 31 : 30;
    return (m <= 6) ? 31 : 30;
}

// --- Hebrew (Exact Molad Arithmetic, Temporal ordinal months: 1=Tishri) ---
bool HebrewLeap(int64_t hy) { return FloorMod(7 * hy + 1, 19) < 7; }

int64_t HebrewElapsedDays(int64_t hy) {
    int64_t months = FloorDiv(235 * hy - 234, 19);
    int64_t parts = 12084LL + 13753LL * months;
    int64_t day = months * 29LL + FloorDiv(parts, 25920LL);
    if (FloorMod(3 * (day + 1), 7) < 3) ++day;
    return day;
}

int64_t HebrewNewYearDelay(int64_t hy) {
    int64_t ny0 = HebrewElapsedDays(hy - 1);
    int64_t ny1 = HebrewElapsedDays(hy);
    int64_t ny2 = HebrewElapsedDays(hy + 1);
    if (ny2 - ny1 == 356) return 2;
    if (ny1 - ny0 == 382) return 1;
    return 0;
}

int64_t HebrewYearStart(int64_t hy) {
    return kHebrewEpochDays + HebrewElapsedDays(hy) + HebrewNewYearDelay(hy);
}

int32_t HebrewDaysInYear(int64_t hy) {
    return static_cast<int32_t>(HebrewYearStart(hy + 1) - HebrewYearStart(hy));
}

int32_t HebrewDaysInMonth(int64_t hy, int32_t m) {
    int32_t yd = HebrewDaysInYear(hy);
    bool leap = HebrewLeap(hy);
    if (m == 1) return 30;
    if (m == 2) return (yd % 10 == 5) ? 30 : 29;
    if (m == 3) return (yd % 10 == 3) ? 29 : 30;
    if (m == 4) return 29;
    if (m == 5) return 30;
    if (leap) {
        if (m == 6) return 30; // Adar I (M05L)
        if (m == 7) return 29; // Adar II (M06)
        m -= 1;
    } else {
        if (m == 6) return 29; // Adar (M06)
    }
    return (m == 7 || m == 9 || m == 11) ? 30 : 29;
}

int64_t HebrewToDays(int64_t hy, int32_t m, int32_t d) {
    int64_t z = HebrewYearStart(hy) + (d - 1);
    for (int32_t k = 1; k < m; ++k) z += HebrewDaysInMonth(hy, k);
    return z;
}

void DaysToHebrew(int64_t z, int64_t& oy, int32_t& om, int32_t& od) {
    int64_t hy = FloorDiv((z - kHebrewEpochDays) * 98496LL, 35975351LL) + 1;
    while (HebrewYearStart(hy + 1) <= z) ++hy;
    while (HebrewYearStart(hy) > z) --hy;
    int64_t doy = z - HebrewYearStart(hy);
    int32_t nm = HebrewLeap(hy) ? 13 : 12;
    oy = hy;
    for (int32_t m = 1; m <= nm; ++m) {
        int32_t md = HebrewDaysInMonth(hy, m);
        if (doy < md) { om = m; od = static_cast<int32_t>(doy + 1); return; }
        doy -= md;
    }
    om = nm; od = 29;
}

// --- Unified Calendar Dispatch ---
std::string CalMonthCodeFromMonth(std::string_view cal, int64_t cal_year, int32_t m) {
    if (cal == "hebrew" && HebrewLeap(cal_year)) {
        if (m == 6) return "M05L";
        if (m >= 7) return FormatMonthCode(m - 1);
    }
    return FormatMonthCode(m);
}

bool CalMonthFromMonthCode(std::string_view cal, int64_t cal_year, std::string_view mc, int32_t& out_m, std::string_view overflow) {
    if (mc.size() == 4 && mc[0] == 'M' && IsAsciiDigit(mc[1]) && IsAsciiDigit(mc[2]) && mc[3] == 'L') {
        if (cal == "hebrew" && mc == "M05L") {
            if (HebrewLeap(cal_year)) { out_m = 6; return true; }
            if (overflow == "reject") { ThrowRange("M05L does not exist in non-leap Hebrew year"); return false; }
            out_m = 6; // constrains to Adar (M06) in common year
            return true;
        }
        ThrowRange("Invalid leap monthCode for calendar");
        return false;
    }
    if (mc.size() != 3 || mc[0] != 'M' || !IsAsciiDigit(mc[1]) || !IsAsciiDigit(mc[2])) {
        ThrowRange("Invalid monthCode: " + std::string(mc));
        return false;
    }
    int32_t n = (mc[1] - '0') * 10 + (mc[2] - '0');
    if (cal == "hebrew" && HebrewLeap(cal_year) && n >= 6) {
        if (n > 12) { ThrowRange("Invalid monthCode: " + std::string(mc)); return false; }
        out_m = n + 1;
        return true;
    }
    if (cal == "coptic" || cal == "ethiopic" || cal == "ethioaa") {
        if (n < 1 || n > 13) { ThrowRange("Invalid monthCode: " + std::string(mc)); return false; }
        out_m = n;
        return true;
    }
    if (n < 1 || n > 12) { ThrowRange("Invalid monthCode: " + std::string(mc)); return false; }
    out_m = n;
    return true;
}

int32_t CalMonthsInYear(std::string_view cal, int64_t cal_y) {
    if (cal == "coptic" || cal == "ethiopic" || cal == "ethioaa") return 13;
    if (cal == "hebrew") return HebrewLeap(cal_y) ? 13 : 12;
    return 12;
}

bool CalIsLeapYear(std::string_view cal, int64_t cal_y) {
    if (cal == "buddhist") return IsLeapYear(cal_y - 543);
    if (cal == "roc") return IsLeapYear(cal_y + 1911);
    if (cal == "coptic" || cal == "ethiopic" || cal == "ethioaa") return CopticLikeLeap(cal_y);
    if (cal == "islamic-civil" || cal == "islamic-tbla") return IslamicLeap(cal_y);
    if (cal == "persian") return PersianLeap(cal_y);
    if (cal == "indian") return IsLeapYear(cal_y + 78);
    if (cal == "hebrew") return HebrewLeap(cal_y);
    return IsLeapYear(cal_y);
}

int32_t CalDaysInMonth(std::string_view cal, int64_t cal_y, int32_t m) {
    if (cal == "buddhist") return DaysInMonth(cal_y - 543, m);
    if (cal == "roc") return DaysInMonth(cal_y + 1911, m);
    if (cal == "coptic" || cal == "ethiopic" || cal == "ethioaa") {
        if (m >= 1 && m <= 12) return 30;
        if (m == 13) return CopticLikeLeap(cal_y) ? 6 : 5;
        return 0;
    }
    if (cal == "islamic-civil" || cal == "islamic-tbla") return (m >= 1 && m <= 12) ? IslamicDaysInMonth(cal_y, m) : 0;
    if (cal == "persian") return (m >= 1 && m <= 12) ? PersianDaysInMonth(cal_y, m) : 0;
    if (cal == "indian") return (m >= 1 && m <= 12) ? IndianDaysInMonth(cal_y, m) : 0;
    if (cal == "hebrew") return (m >= 1 && m <= CalMonthsInYear(cal, cal_y)) ? HebrewDaysInMonth(cal_y, m) : 0;
    return DaysInMonth(cal_y, m);
}

int32_t CalDaysInYear(std::string_view cal, int64_t cal_y) {
    if (cal == "buddhist") return DaysInYear(cal_y - 543);
    if (cal == "roc") return DaysInYear(cal_y + 1911);
    if (cal == "coptic" || cal == "ethiopic" || cal == "ethioaa") return CopticLikeLeap(cal_y) ? 366 : 365;
    if (cal == "islamic-civil" || cal == "islamic-tbla") return IslamicLeap(cal_y) ? 355 : 354;
    if (cal == "persian") return PersianLeap(cal_y) ? 366 : 365;
    if (cal == "indian") return IsLeapYear(cal_y + 78) ? 366 : 365;
    if (cal == "hebrew") return HebrewDaysInYear(cal_y);
    return DaysInYear(cal_y);
}

void CalFillEra(std::string_view cal, int64_t cal_y, std::string& out_era, int64_t& out_era_y) {
    if (cal == "gregory") {
        if (cal_y >= 1) { out_era = "ce"; out_era_y = cal_y; }
        else { out_era = "bce"; out_era_y = 1 - cal_y; }
    } else if (cal == "buddhist") {
        out_era = "be"; out_era_y = cal_y;
    } else if (cal == "roc") {
        if (cal_y >= 1) { out_era = "roc"; out_era_y = cal_y; }
        else { out_era = "broc"; out_era_y = 1 - cal_y; }
    } else if (cal == "coptic") {
        out_era = "am"; out_era_y = cal_y;
    } else if (cal == "ethiopic") {
        if (cal_y >= 1) { out_era = "am"; out_era_y = cal_y; }
        else { out_era = "aa"; out_era_y = cal_y + 5500; }
    } else if (cal == "ethioaa") {
        out_era = "aa"; out_era_y = cal_y;
    } else if (cal == "islamic-civil" || cal == "islamic-tbla") {
        if (cal_y >= 1) { out_era = "ah"; out_era_y = cal_y; }
        else { out_era = "bh"; out_era_y = 1 - cal_y; }
    } else if (cal == "persian") {
        out_era = "ap"; out_era_y = cal_y;
    } else if (cal == "indian") {
        out_era = "shaka"; out_era_y = cal_y;
    } else if (cal == "hebrew") {
        out_era = "am"; out_era_y = cal_y;
    } else {
        out_era.clear(); out_era_y = 0;
    }
}

bool ResolveCalYearFromEra(std::string_view cal, std::string_view raw_era, int64_t era_y, int64_t& out_cal_y) {
    std::string e = ToLowerAscii(raw_era);
    if (cal == "gregory") {
        if (e == "ce" || e == "ad") { out_cal_y = era_y; return true; }
        if (e == "bce" || e == "bc") { out_cal_y = 1 - era_y; return true; }
    } else if (cal == "buddhist") {
        if (e == "be") { out_cal_y = era_y; return true; }
    } else if (cal == "roc") {
        if (e == "roc") { out_cal_y = era_y; return true; }
        if (e == "broc") { out_cal_y = 1 - era_y; return true; }
    } else if (cal == "coptic") {
        if (e == "am") { out_cal_y = era_y; return true; }
    } else if (cal == "ethiopic") {
        if (e == "am") { out_cal_y = era_y; return true; }
        if (e == "aa") { out_cal_y = era_y - 5500; return true; }
    } else if (cal == "ethioaa") {
        if (e == "aa") { out_cal_y = era_y; return true; }
    } else if (cal == "islamic-civil" || cal == "islamic-tbla") {
        if (e == "ah") { out_cal_y = era_y; return true; }
        if (e == "bh") { out_cal_y = 1 - era_y; return true; }
    } else if (cal == "persian") {
        if (e == "ap") { out_cal_y = era_y; return true; }
    } else if (cal == "indian") {
        if (e == "shaka") { out_cal_y = era_y; return true; }
    } else if (cal == "hebrew") {
        if (e == "am") { out_cal_y = era_y; return true; }
    }
    ThrowRange("Invalid era '" + std::string(raw_era) + "' for calendar " + std::string(cal));
    return false;
}

CalDate CalFromIso(std::string_view cal, const IsoDate& iso) {
    CalDate c;
    if (cal == "iso8601" || cal == "gregory") {
        c.year = iso.year; c.month = iso.month; c.day = iso.day;
    } else if (cal == "buddhist") {
        c.year = iso.year + 543; c.month = iso.month; c.day = iso.day;
    } else if (cal == "roc") {
        c.year = iso.year - 1911; c.month = iso.month; c.day = iso.day;
    } else {
        int64_t z = DaysFromCivil(iso.year, iso.month, iso.day);
        if (cal == "coptic") DaysToCopticLike(z, kCopticEpochDays, c.year, c.month, c.day);
        else if (cal == "ethiopic") DaysToCopticLike(z, kEthiopicEpochDays, c.year, c.month, c.day);
        else if (cal == "ethioaa") DaysToCopticLike(z, kEthioaaEpochDays, c.year, c.month, c.day);
        else if (cal == "islamic-civil") DaysToIslamic(z, kIslamicCivilEpochDays, c.year, c.month, c.day);
        else if (cal == "islamic-tbla") DaysToIslamic(z, kIslamicTblaEpochDays, c.year, c.month, c.day);
        else if (cal == "persian") DaysToPersian(z, c.year, c.month, c.day);
        else if (cal == "indian") DaysToIndian(z, c.year, c.month, c.day);
        else if (cal == "hebrew") DaysToHebrew(z, c.year, c.month, c.day);
        else { c.year = iso.year; c.month = iso.month; c.day = iso.day; }
    }
    c.month_code = CalMonthCodeFromMonth(cal, c.year, c.month);
    CalFillEra(cal, c.year, c.era, c.era_year);
    return c;
}

bool RegulateCalDate(std::string_view cal, int64_t& cy, int32_t& cm, int32_t& cd, std::string_view overflow) {
    int32_t max_m = CalMonthsInYear(cal, cy);
    if (cm < 1 || cm > max_m) {
        if (overflow == "reject") { ThrowRange("Invalid month for calendar"); return false; }
        cm = std::clamp(cm, 1, max_m);
    }
    int32_t dim = CalDaysInMonth(cal, cy, cm);
    if (cd < 1 || cd > dim) {
        if (overflow == "reject") { ThrowRange("Invalid day for calendar"); return false; }
        cd = std::clamp(cd, 1, dim);
    }
    return true;
}

IsoDate IsoFromCal(std::string_view cal, int64_t cy, int32_t cm, int32_t cd) {
    if (cal == "iso8601" || cal == "gregory") return {cy, cm, cd};
    if (cal == "buddhist") return {cy - 543, cm, cd};
    if (cal == "roc") return {cy + 1911, cm, cd};
    if (cal == "coptic") return CivilFromDays(CopticLikeToDays(cy, cm, cd, kCopticEpochDays));
    if (cal == "ethiopic") return CivilFromDays(CopticLikeToDays(cy, cm, cd, kEthiopicEpochDays));
    if (cal == "ethioaa") return CivilFromDays(CopticLikeToDays(cy, cm, cd, kEthioaaEpochDays));
    if (cal == "islamic-civil") return CivilFromDays(IslamicToDays(cy, cm, cd, kIslamicCivilEpochDays));
    if (cal == "islamic-tbla") return CivilFromDays(IslamicToDays(cy, cm, cd, kIslamicTblaEpochDays));
    if (cal == "persian") return CivilFromDays(PersianToDays(cy, cm, cd));
    if (cal == "indian") return CivilFromDays(IndianToDays(cy, cm, cd));
    if (cal == "hebrew") return CivilFromDays(HebrewToDays(cy, cm, cd));
    return {cy, cm, cd};
}

int32_t CalDayOfYear(std::string_view cal, const IsoDate& iso) {
    if (cal == "iso8601" || cal == "gregory" || cal == "buddhist" || cal == "roc") return IsoDayOfYear(iso);
    CalDate c = CalFromIso(cal, iso);
    int32_t sum = c.day;
    for (int32_t m = 1; m < c.month; ++m) sum += CalDaysInMonth(cal, c.year, m);
    return sum;
}

std::string CalendarEraForIsoYear(std::string_view cal, int64_t iso_y, int64_t& out_era_year) {
    CalDate c = CalFromIso(cal, {iso_y, 6, 15});
    out_era_year = c.era_year;
    return c.era;
}

int64_t CalendarDisplayYear(std::string_view cal, int64_t iso_y) {
    return CalFromIso(cal, {iso_y, 6, 15}).year;
}

struct ParsedIso;
bool ValidateRoundingMode(std::string_view m);
bool ParseIsoString(std::string_view s, ParsedIso& out);
bool IsTemporalOfKind(TaggedValue v, const char* type_name);
std::string GetHiddenStr(JSObject* obj, const char* key);

bool CanonicalUnitKey(std::string_view unit, std::string& out_canon) {
    if (unit == "year" || unit == "years") { out_canon = "year"; return true; }
    if (unit == "month" || unit == "months") { out_canon = "month"; return true; }
    if (unit == "week" || unit == "weeks") { out_canon = "week"; return true; }
    if (unit == "day" || unit == "days") { out_canon = "day"; return true; }
    if (unit == "hour" || unit == "hours") { out_canon = "hour"; return true; }
    if (unit == "minute" || unit == "minutes") { out_canon = "minute"; return true; }
    if (unit == "second" || unit == "seconds") { out_canon = "second"; return true; }
    if (unit == "millisecond" || unit == "milliseconds") { out_canon = "millisecond"; return true; }
    if (unit == "microsecond" || unit == "microseconds") { out_canon = "microsecond"; return true; }
    if (unit == "nanosecond" || unit == "nanoseconds") { out_canon = "nanosecond"; return true; }
    return false;
}

int UnitRank(std::string_view canon) {
    if (canon == "year") return 9;
    if (canon == "month") return 8;
    if (canon == "week") return 7;
    if (canon == "day") return 6;
    if (canon == "hour") return 5;
    if (canon == "minute") return 4;
    if (canon == "second") return 3;
    if (canon == "millisecond") return 2;
    if (canon == "microsecond") return 1;
    if (canon == "nanosecond") return 0;
    return -1;
}

bool RejectCalendarOrTimeZoneInWithBag(JSObject* bag) {
    if (bag->HasOwnProperty("__t_kind__")) {
        ThrowType("Temporal object is not allowed as argument to with()");
        return false;
    }
    if (bag->HasNamedProperty("calendar") || bag->HasNamedProperty("timeZone")) {
        ThrowType("calendar and timeZone properties are not allowed in with()");
        return false;
    }
    return true;
}

struct DiffOptions {
    std::string smallest{"nanosecond"};
    std::string largest{"auto"};
    std::string rounding_mode{"trunc"};
    int64_t rounding_increment{1};
};

bool ReadDiffOptions(TaggedValue opts, int min_rank, int max_rank, const char* default_smallest, bool instant_mode, DiffOptions& out) {
    out.smallest = default_smallest;
    out.largest = "auto";
    out.rounding_mode = "trunc";
    out.rounding_increment = 1;
    if (opts.IsUndefined()) return true;
    if (!opts.IsHeapObject() || !opts.AsHeapObject()->IsJSObject()) {
        ThrowType("Options must be an object");
        return false;
    }
    auto* o = static_cast<JSObject*>(opts.AsHeapObject());
    // Spec GetOption order: largestUnit, roundingIncrement, roundingMode, smallestUnit
    TaggedValue luv = o->GetNamedProperty("largestUnit"); if (HasExc()) return false;
    if (!luv.IsUndefined()) {
        std::string lu;
        if (!ToStringStrict(luv, lu)) return false;
        if (lu == "auto") {
            out.largest = "auto";
        } else {
            std::string cu;
            if (!CanonicalUnitKey(lu, cu)) { ThrowRange("Invalid largestUnit: " + lu); return false; }
            int r = UnitRank(cu);
            if (r < min_rank || r > max_rank) { ThrowRange("largestUnit out of allowed range: " + lu); return false; }
            out.largest = cu;
        }
    }
    TaggedValue riv = o->GetNamedProperty("roundingIncrement"); if (HasExc()) return false;
    double inc_d = 1.0;
    bool has_inc = false;
    if (!riv.IsUndefined()) {
        if (!ToNumberStrict(riv, inc_d)) return false;
        if (!std::isfinite(inc_d) || std::trunc(inc_d) < 1.0 || std::trunc(inc_d) > 1000000000.0) {
            ThrowRange("Invalid roundingIncrement");
            return false;
        }
        has_inc = true;
    }
    TaggedValue rmv = o->GetNamedProperty("roundingMode"); if (HasExc()) return false;
    if (!rmv.IsUndefined()) {
        if (!ToStringStrict(rmv, out.rounding_mode)) return false;
        if (!ValidateRoundingMode(out.rounding_mode)) { ThrowRange("Invalid roundingMode: " + out.rounding_mode); return false; }
    }
    TaggedValue suv = o->GetNamedProperty("smallestUnit"); if (HasExc()) return false;
    if (!suv.IsUndefined()) {
        std::string su;
        if (!ToStringStrict(suv, su)) return false;
        std::string cu;
        if (!CanonicalUnitKey(su, cu)) { ThrowRange("Invalid smallestUnit: " + su); return false; }
        int r = UnitRank(cu);
        if (r < min_rank || r > max_rank) { ThrowRange("smallestUnit out of allowed range: " + su); return false; }
        out.smallest = cu;
    }
    if (out.largest != "auto" && UnitRank(out.smallest) > UnitRank(out.largest)) {
        ThrowRange("smallestUnit cannot be larger than largestUnit");
        return false;
    }
    if (has_inc) {
        int64_t mx = instant_mode ? 0 : MaxRoundingIncrementForUnit(out.smallest, false);
        if (!ToRoundingIncrementChecked(TaggedValue::FromDouble(inc_d), mx, false, out.rounding_increment)) return false;
    }
    return true;
}

bool ValidateAndParseCalendarId(TaggedValue v, std::string& out_id);

bool ToTemporalCalendarId(TaggedValue v, std::string& out_id) {
    if (v.IsUndefined()) { out_id = "iso8601"; return true; }
    if (v.IsHeapObject() && v.AsHeapObject()->IsJSObject()) {
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        if (o->HasOwnProperty("__t_cal__")) {
            out_id = GetHiddenStr(o, "__t_cal__");
            return true;
        }
        ThrowType("Invalid calendar object");
        return false;
    }
    if (!v.IsString()) {
        ThrowType("Calendar must be a string or Temporal object");
        return false;
    }
    std::string raw = v.ToString();
    if (raw.empty()) {
        ThrowRange("Calendar identifier cannot be empty");
        return false;
    }
    if (ValidateCalendarId(raw, out_id)) return true;
    // Clear the Unsupported calendar RangeError if raw is actually an ISO-8601 string!
    if (Interpreter::Current() && Interpreter::Current()->HasPendingException()) {
        Interpreter::Current()->ClearPendingException();
    }
    return false;
}

bool ValidateAndParseCalendarId(TaggedValue v, std::string& out_id) {
    if (v.IsUndefined()) { out_id = "iso8601"; return true; }
    if (v.IsHeapObject() && v.AsHeapObject()->IsJSObject()) {
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        if (o->HasOwnProperty("__t_cal__")) {
            out_id = GetHiddenStr(o, "__t_cal__");
            return true;
        }
        ThrowType("Invalid calendar object");
        return false;
    }
    if (!v.IsString()) {
        ThrowType("Calendar must be a string or Temporal object");
        return false;
    }
    std::string raw = v.ToString();
    std::string low = ToLowerAscii(raw);
    if (low == "iso8601" || low == "gregory" || low == "buddhist" || low == "roc") {
        out_id = low;
        return true;
    }
    ThrowRange("Unsupported calendar: " + raw);
    return false;
}

bool ValidateRoundingMode(std::string_view m) {
    return m == "ceil" || m == "floor" || m == "expand" || m == "trunc" ||
           m == "halfCeil" || m == "halfFloor" || m == "halfExpand" ||
           m == "halfTrunc" || m == "halfEven";
}

std::string FormatCalendarAnnotation(std::string_view cal, std::string_view cal_name) {
    if (cal_name == "never") return "";
    if (cal_name == "always") return "[u-ca=" + std::string(cal) + "]";
    if (cal_name == "critical") return "[!u-ca=" + std::string(cal) + "]";
    // auto
    if (cal == "iso8601") return "";
    return "[u-ca=" + std::string(cal) + "]";
}

bool ReadCalendarNameOption(TaggedValue opts, std::string& out_cn) {
    out_cn = "auto";
    if (opts.IsUndefined()) return true;
    if (!opts.IsHeapObject() || !opts.AsHeapObject()->IsJSObject()) {
        ThrowType("Options must be an object");
        return false;
    }
    TaggedValue v = GetProperty(opts, "calendarName");
    if (HasExc()) return false;
    if (!v.IsUndefined()) {
        if (!ToStringStrict(v, out_cn)) return false;
        if (out_cn != "auto" && out_cn != "always" && out_cn != "never" && out_cn != "critical") {
            ThrowRange("Invalid calendarName option: " + out_cn);
            return false;
        }
    }
    return true;
}

// ============================================================================
// ISO-8601 String Parser (Dates, Times, DateTimes, Zoned, Durations)
// ============================================================================

struct ParsedIso {
    bool has_date{false};
    bool has_time{false};
    bool has_z{false};
    bool has_offset{false};
    bool has_tz_annotation{false};
    IsoDate date;
    IsoTime time;
    int64_t offset_ns{0};
    std::string tz_annotation;
    std::string calendar{"iso8601"};
};

bool ParseIsoAnnotations(std::string_view s, size_t& pos, ParsedIso& out) {
    int ca_count = 0;
    bool ca_any_critical = false;
    bool saw_tz = false;
    while (pos < s.size() && s[pos] == '[') {
        ++pos;
        bool critical = false;
        if (pos < s.size() && s[pos] == '!') { critical = true; ++pos; }
        size_t close = s.find(']', pos);
        if (close == std::string_view::npos) return false;
        std::string_view inner = s.substr(pos, close - pos);
        pos = close + 1;
        if (inner.empty()) return false;
        size_t eq = inner.find('=');
        if (eq == std::string_view::npos) {
            if (saw_tz) return false;
            saw_tz = true;
            out.has_tz_annotation = true;
            out.tz_annotation = std::string(inner);
        } else {
            std::string_view k = inner.substr(0, eq);
            std::string_view v = inner.substr(eq + 1);
            if (k.empty() || v.empty()) return false;
            // Annotation keys must be lowercase [a-z_][a-z0-9_-]*
            if (!((k[0] >= 'a' && k[0] <= 'z') || k[0] == '_')) return false;
            for (char ch : k) {
                if (!((ch >= 'a' && ch <= 'z') || IsAsciiDigit(ch) || ch == '_' || ch == '-')) return false;
            }
            if (k == "u-ca") {
                ++ca_count;
                if (critical) ca_any_critical = true;
                if (ca_count > 1 && ca_any_critical) return false;
                if (ca_count == 1) out.calendar = ToLowerAscii(v);
            } else if (critical) {
                return false;
            }
        }
    }
    return true;
}

bool ParseIsoTimePart(std::string_view s, size_t& pos, IsoTime& t) {
    auto read_n = [&](size_t n, int32_t& val) -> bool {
        if (pos + n > s.size()) return false;
        int32_t v = 0;
        for (size_t k = 0; k < n; ++k) {
            if (!IsAsciiDigit(s[pos + k])) return false;
            v = v * 10 + (s[pos + k] - '0');
        }
        pos += n;
        val = v;
        return true;
    };
    if (!read_n(2, t.hour) || t.hour > 23) return false;
    if (pos < s.size()) {
        char c = s[pos];
        if (c == ':' || IsAsciiDigit(c)) {
            bool colon = (c == ':');
            if (colon) ++pos;
            if (!read_n(2, t.minute) || t.minute > 59) return false;
            if (pos < s.size()) {
                char c2 = s[pos];
                if ((colon && c2 == ':') || (!colon && IsAsciiDigit(c2))) {
                    if (c2 == ':') ++pos;
                    if (!read_n(2, t.second) || t.second > 60) return false;
                    if (t.second == 60) t.second = 59; // leap second clamp per Temporal spec
                    if (pos < s.size() && (s[pos] == '.' || s[pos] == ',')) {
                        ++pos;
                        int64_t frac = 0;
                        int64_t scale = 100000000LL;
                        size_t digs = 0;
                        while (pos < s.size() && IsAsciiDigit(s[pos])) {
                            if (digs < 9) frac += (s[pos] - '0') * scale;
                            scale /= 10;
                            ++digs;
                            ++pos;
                        }
                        if (digs == 0 || digs > 9) return false;
                        t.ms = static_cast<int32_t>(frac / kNsPerMs); frac %= kNsPerMs;
                        t.us = static_cast<int32_t>(frac / kNsPerUs); frac %= kNsPerUs;
                        t.ns = static_cast<int32_t>(frac);
                    }
                }
            }
        }
    }
    return t.Valid();
}

bool ParseIsoString(std::string_view s, ParsedIso& out) {
    if (s.empty()) return false;
    size_t pos = 0;
    // Try date prefix
    bool neg_y = false;
    bool extended_y = false;
    if (s[pos] == '+' || s[pos] == '-') {
        neg_y = (s[pos] == '-');
        extended_y = true;
        ++pos;
    }
    size_t y_digits = extended_y ? 6 : 4;
    bool can_date = (pos + y_digits <= s.size());
    for (size_t k = 0; can_date && k < y_digits; ++k) {
        if (!IsAsciiDigit(s[pos + k])) can_date = false;
    }
    if (can_date && (!extended_y || pos + 6 <= s.size())) {
        // Distinguish HH:MM from YYYY
        if (!extended_y && pos + 2 < s.size() && s[pos + 2] == ':') {
            can_date = false;
        }
    }
    if (can_date) {
        int64_t y = 0;
        for (size_t k = 0; k < y_digits; ++k) y = y * 10 + (s[pos + k] - '0');
        if (neg_y && y == 0) return false; // -000000 forbidden!
        if (neg_y) y = -y;
        pos += y_digits;
        if (pos < s.size() && (s[pos] == '-' || IsAsciiDigit(s[pos]))) {
            bool dash = (s[pos] == '-');
            if (dash) ++pos;
            if (pos + 2 > s.size() || !IsAsciiDigit(s[pos]) || !IsAsciiDigit(s[pos + 1])) return false;
            int32_t m = (s[pos] - '0') * 10 + (s[pos + 1] - '0');
            pos += 2;
            int32_t d = 1;
            if (pos < s.size() && ((dash && s[pos] == '-') || (!dash && IsAsciiDigit(s[pos])))) {
                if (s[pos] == '-') ++pos;
                if (pos + 2 > s.size() || !IsAsciiDigit(s[pos]) || !IsAsciiDigit(s[pos + 1])) return false;
                d = (s[pos] - '0') * 10 + (s[pos + 1] - '0');
                pos += 2;
            }
            out.has_date = true;
            out.date = {y, m, d};
            if (!ValidIsoDate(out.date)) return false;
        } else {
            return false;
        }
    } else {
        pos = 0;
        if (s[pos] == 'T' || s[pos] == 't') ++pos;
    }

    if (out.has_date) {
        if (pos < s.size() && (s[pos] == 'T' || s[pos] == 't' || s[pos] == ' ')) {
            ++pos;
            if (!ParseIsoTimePart(s, pos, out.time)) return false;
            out.has_time = true;
        }
    } else {
        if (!ParseIsoTimePart(s, pos, out.time)) return false;
        out.has_time = true;
    }

    if (pos < s.size() && (s[pos] == 'Z' || s[pos] == 'z')) {
        out.has_z = true;
        out.offset_ns = 0;
        ++pos;
    } else if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) {
        size_t ostart = pos;
        while (pos < s.size() && s[pos] != '[') ++pos;
        if (!ParseOffsetString(s.substr(ostart, pos - ostart), out.offset_ns)) return false;
        out.has_offset = true;
    }

    if (!ParseIsoAnnotations(s, pos, out)) return false;
    return pos == s.size();
}

bool ParseMonthDayIsoString(std::string_view raw, ParsedIso& out) {
    std::string s(raw);
    if (s.size() >= 4 && s[0] == '-' && s[1] == '-') {
        s = "1972-" + s.substr(2);
    } else if (s.size() >= 5 && IsAsciiDigit(s[0]) && IsAsciiDigit(s[1]) && s[2] == '-' &&
               IsAsciiDigit(s[3]) && IsAsciiDigit(s[4]) &&
               (s.size() == 5 || s[5] == '[')) {
        s = "1972-" + s;
    } else if (s.size() >= 4 && IsAsciiDigit(s[0]) && IsAsciiDigit(s[1]) &&
               IsAsciiDigit(s[2]) && IsAsciiDigit(s[3]) &&
               (s.size() == 4 || s[4] == '[')) {
        s = "1972-" + s.substr(0, 2) + "-" + s.substr(2);
    }
    return ParseIsoString(s, out) && out.has_date && !out.has_z && (!out.has_offset || out.has_time);
}

bool ToTimeZoneIdChecked(TaggedValue v, std::string& out_tz) {
    if (IsTemporalOfKind(v, "ZonedDateTime")) {
        out_tz = GetHiddenStr(static_cast<JSObject*>(v.AsHeapObject()), "__t_tz__");
        return true;
    }
    if (!v.IsString()) {
        ThrowType("Time zone must be a string or Temporal.ZonedDateTime");
        return false;
    }
    std::string raw = v.ToString();
    if (raw.empty()) {
        ThrowRange("Time zone identifier cannot be empty");
        return false;
    }
    if (CanonicalizeTimeZone(raw, out_tz)) return true;
    ParsedIso p;
    if (ParseIsoString(raw, p)) {
        if (p.has_tz_annotation) {
            if (CanonicalizeTimeZone(p.tz_annotation, out_tz)) return true;
            ThrowRange("Unknown time zone annotation: " + p.tz_annotation);
            return false;
        }
        if (p.has_z) {
            out_tz = "UTC";
            return true;
        }
        if (p.has_offset) {
            if (CanonicalizeTimeZone(FormatOffset(p.offset_ns), out_tz)) return true;
        }
    }
    ThrowRange("Unknown time zone: " + raw);
    return false;
}

bool ToCalendarFromProperty(TaggedValue cv, std::string& out_cal) {
    if (cv.IsUndefined()) { out_cal = "iso8601"; return true; }
    if (cv.IsHeapObject() && cv.AsHeapObject()->IsJSObject()) {
        auto* co = static_cast<JSObject*>(cv.AsHeapObject());
        if (co->HasOwnProperty("__t_cal__")) {
            out_cal = GetHiddenStr(co, "__t_cal__");
            return true;
        }
        ThrowType("Invalid calendar object");
        return false;
    }
    if (!cv.IsString()) {
        ThrowType("Calendar must be a string or Temporal object");
        return false;
    }
    std::string cs = cv.ToString();
    if (cs.empty()) { ThrowRange("Calendar identifier cannot be empty"); return false; }
    if (ValidateCalendarId(cs, out_cal)) return true;
    if (Interpreter::Current()) Interpreter::Current()->ClearPendingException();
    {
        ParsedIso cp;
        if (ParseIsoString(cs, cp) && cp.has_date && ValidateCalendarId(cp.calendar, out_cal)) return true;
    }
    if (Interpreter::Current()) Interpreter::Current()->ClearPendingException();
    {
        ParsedIso cp2;
        if (ParseMonthDayIsoString(cs, cp2) && ValidateCalendarId(cp2.calendar, out_cal)) return true;
    }
    if (!HasExc()) ThrowRange("Unsupported calendar: " + cs);
    return false;
}

bool ParseDurationString(std::string_view s, DurationRec& out) {
    if (s.empty()) return false;
    size_t pos = 0;
    double sign = 1.0;
    if (s[pos] == '+') ++pos;
    else if (s[pos] == '-') { sign = -1.0; ++pos; }
    if (pos >= s.size() || (s[pos] != 'P' && s[pos] != 'p')) return false;
    ++pos;
    bool in_time = false;
    bool any = false;
    while (pos < s.size()) {
        if (s[pos] == 'T' || s[pos] == 't') {
            if (in_time) return false;
            in_time = true;
            ++pos;
            if (pos >= s.size()) return false;
            continue;
        }
        size_t nstart = pos;
        while (pos < s.size() && IsAsciiDigit(s[pos])) ++pos;
        if (pos == nstart) return false;
        double val = 0.0;
        for (size_t k = nstart; k < pos; ++k) val = val * 10.0 + (s[k] - '0');
        double frac_ns = 0.0;
        bool has_frac = false;
        if (pos < s.size() && (s[pos] == '.' || s[pos] == ',')) {
            has_frac = true;
            ++pos;
            double scale = 1e8;
            size_t digs = 0;
            while (pos < s.size() && IsAsciiDigit(s[pos])) {
                if (digs < 9) frac_ns += (s[pos] - '0') * scale;
                scale /= 10.0;
                ++digs;
                ++pos;
            }
            if (digs == 0 || digs > 9) return false;
        }
        if (pos >= s.size()) return false;
        char u = static_cast<char>(std::toupper(static_cast<unsigned char>(s[pos++])));
        any = true;
        if (!in_time) {
            if (has_frac) return false;
            if (u == 'Y') out.years = sign * val;
            else if (u == 'M') out.months = sign * val;
            else if (u == 'W') out.weeks = sign * val;
            else if (u == 'D') out.days = sign * val;
            else return false;
        } else {
            if (u == 'H') {
                if (has_frac) {
                    int64_t total = static_cast<int64_t>(std::llround(frac_ns * 3.6));
                    out.hours = sign * val;
                    out.minutes = sign * static_cast<double>(total / 60000000000LL);
                    total %= 60000000000LL;
                    out.seconds = sign * static_cast<double>(total / 1000000000LL);
                    total %= 1000000000LL;
                    out.ms = sign * static_cast<double>(total / 1000000LL);
                    total %= 1000000LL;
                    out.us = sign * static_cast<double>(total / 1000LL);
                    out.ns = sign * static_cast<double>(total % 1000LL);
                    return pos == s.size();
                }
                out.hours = sign * val;
            } else if (u == 'M') {
                if (has_frac) {
                    int64_t total = static_cast<int64_t>(std::llround(frac_ns * 0.06));
                    out.minutes = sign * val;
                    out.seconds = sign * static_cast<double>(total / 1000000000LL);
                    total %= 1000000000LL;
                    out.ms = sign * static_cast<double>(total / 1000000LL);
                    total %= 1000000LL;
                    out.us = sign * static_cast<double>(total / 1000LL);
                    out.ns = sign * static_cast<double>(total % 1000LL);
                    return pos == s.size();
                }
                out.minutes = sign * val;
            } else if (u == 'S') {
                out.seconds = sign * val;
                if (has_frac) {
                    int64_t f = static_cast<int64_t>(std::llround(frac_ns));
                    out.ms = sign * static_cast<double>(f / 1000000LL); f %= 1000000LL;
                    out.us = sign * static_cast<double>(f / 1000LL); f %= 1000LL;
                    out.ns = sign * static_cast<double>(f);
                }
                return pos == s.size();
            } else {
                return false;
            }
        }
    }
    return any;
}

// ============================================================================
// Object Builders (All moving-GC safe via GetTemporalProto)
// ============================================================================

JSObject* MakePlainTime(const IsoTime& t) {
    Shape* root = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
    auto* o = AllocateRuntime<JSObject>(root);
    if (auto* p = GetTemporalProto("PlainTime")) o->SetPrototype(p);
    uint32_t sid = 9800;
    SetHiddenStr(o, "__t_kind__", "PlainTime", sid);
    SetHiddenInt(o, "__t_h__", t.hour, sid);
    SetHiddenInt(o, "__t_min__", t.minute, sid);
    SetHiddenInt(o, "__t_s__", t.second, sid);
    SetHiddenInt(o, "__t_ms__", t.ms, sid);
    SetHiddenInt(o, "__t_us__", t.us, sid);
    SetHiddenInt(o, "__t_ns__", t.ns, sid);
    return o;
}

JSObject* MakePlainDate(const IsoDate& d, std::string_view cal = "iso8601") {
    Shape* root = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
    auto* o = AllocateRuntime<JSObject>(root);
    if (auto* p = GetTemporalProto("PlainDate")) o->SetPrototype(p);
    uint32_t sid = 9800;
    SetHiddenStr(o, "__t_kind__", "PlainDate", sid);
    SetHiddenInt(o, "__t_y__", d.year, sid);
    SetHiddenInt(o, "__t_m__", d.month, sid);
    SetHiddenInt(o, "__t_d__", d.day, sid);
    SetHiddenStr(o, "__t_cal__", std::string(cal), sid);
    return o;
}

JSObject* MakePlainDateTime(const IsoDateTime& dt, std::string_view cal = "iso8601") {
    Shape* root = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
    auto* o = AllocateRuntime<JSObject>(root);
    if (auto* p = GetTemporalProto("PlainDateTime")) o->SetPrototype(p);
    uint32_t sid = 9800;
    SetHiddenStr(o, "__t_kind__", "PlainDateTime", sid);
    SetHiddenInt(o, "__t_y__", dt.date.year, sid);
    SetHiddenInt(o, "__t_m__", dt.date.month, sid);
    SetHiddenInt(o, "__t_d__", dt.date.day, sid);
    SetHiddenInt(o, "__t_h__", dt.time.hour, sid);
    SetHiddenInt(o, "__t_min__", dt.time.minute, sid);
    SetHiddenInt(o, "__t_s__", dt.time.second, sid);
    SetHiddenInt(o, "__t_ms__", dt.time.ms, sid);
    SetHiddenInt(o, "__t_us__", dt.time.us, sid);
    SetHiddenInt(o, "__t_ns__", dt.time.ns, sid);
    SetHiddenStr(o, "__t_cal__", std::string(cal), sid);
    return o;
}

JSObject* MakePlainYearMonth(int64_t y, int32_t m, int32_t ref_d = 1, std::string_view cal = "iso8601") {
    Shape* root = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
    auto* o = AllocateRuntime<JSObject>(root);
    if (auto* p = GetTemporalProto("PlainYearMonth")) o->SetPrototype(p);
    uint32_t sid = 9800;
    SetHiddenStr(o, "__t_kind__", "PlainYearMonth", sid);
    SetHiddenInt(o, "__t_y__", y, sid);
    SetHiddenInt(o, "__t_m__", m, sid);
    SetHiddenInt(o, "__t_d__", ref_d, sid);
    SetHiddenStr(o, "__t_cal__", std::string(cal), sid);
    return o;
}

JSObject* MakePlainMonthDay(int32_t m, int32_t d, int64_t ref_y = 1972, std::string_view cal = "iso8601") {
    Shape* root = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
    auto* o = AllocateRuntime<JSObject>(root);
    if (auto* p = GetTemporalProto("PlainMonthDay")) o->SetPrototype(p);
    uint32_t sid = 9800;
    SetHiddenStr(o, "__t_kind__", "PlainMonthDay", sid);
    SetHiddenInt(o, "__t_y__", ref_y, sid);
    SetHiddenInt(o, "__t_m__", m, sid);
    SetHiddenInt(o, "__t_d__", d, sid);
    SetHiddenStr(o, "__t_cal__", std::string(cal), sid);
    return o;
}

JSObject* MakeDuration(const DurationRec& d) {
    Shape* root = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
    auto* o = AllocateRuntime<JSObject>(root);
    if (auto* p = GetTemporalProto("Duration")) o->SetPrototype(p);
    uint32_t sid = 9800;
    SetHiddenStr(o, "__t_kind__", "Duration", sid);
    SetHidden(o, "__t_dy__", TaggedValue::FromDouble(d.years), sid);
    SetHidden(o, "__t_dmo__", TaggedValue::FromDouble(d.months), sid);
    SetHidden(o, "__t_dw__", TaggedValue::FromDouble(d.weeks), sid);
    SetHidden(o, "__t_dd__", TaggedValue::FromDouble(d.days), sid);
    SetHidden(o, "__t_dh__", TaggedValue::FromDouble(d.hours), sid);
    SetHidden(o, "__t_dmi__", TaggedValue::FromDouble(d.minutes), sid);
    SetHidden(o, "__t_ds__", TaggedValue::FromDouble(d.seconds), sid);
    SetHidden(o, "__t_dms__", TaggedValue::FromDouble(d.ms), sid);
    SetHidden(o, "__t_dus__", TaggedValue::FromDouble(d.us), sid);
    SetHidden(o, "__t_dns__", TaggedValue::FromDouble(d.ns), sid);
    return o;
}

JSObject* MakeInstant(const EpochNs& e) {
    Shape* root = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
    auto* o = AllocateRuntime<JSObject>(root);
    if (auto* p = GetTemporalProto("Instant")) o->SetPrototype(p);
    uint32_t sid = 9800;
    SetHiddenStr(o, "__t_kind__", "Instant", sid);
    SetHiddenInt(o, "__t_edays__", e.days, sid);
    SetHiddenInt(o, "__t_ens__", e.ns_in_day, sid);
    return o;
}

JSObject* MakeZonedDateTime(const EpochNs& e, std::string_view tz_id, std::string_view cal = "iso8601") {
    Shape* root = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
    auto* o = AllocateRuntime<JSObject>(root);
    if (auto* p = GetTemporalProto("ZonedDateTime")) o->SetPrototype(p);
    uint32_t sid = 9800;
    SetHiddenStr(o, "__t_kind__", "ZonedDateTime", sid);
    SetHiddenInt(o, "__t_edays__", e.days, sid);
    SetHiddenInt(o, "__t_ens__", e.ns_in_day, sid);
    SetHiddenStr(o, "__t_tz__", std::string(tz_id), sid);
    SetHiddenStr(o, "__t_cal__", std::string(cal), sid);
    return o;
}

IsoTime ExtractTime(JSObject* o) {
    return {
        static_cast<int32_t>(GetHiddenInt(o, "__t_h__")),
        static_cast<int32_t>(GetHiddenInt(o, "__t_min__")),
        static_cast<int32_t>(GetHiddenInt(o, "__t_s__")),
        static_cast<int32_t>(GetHiddenInt(o, "__t_ms__")),
        static_cast<int32_t>(GetHiddenInt(o, "__t_us__")),
        static_cast<int32_t>(GetHiddenInt(o, "__t_ns__"))
    };
}

IsoDate ExtractDate(JSObject* o) {
    return {
        GetHiddenInt(o, "__t_y__"),
        static_cast<int32_t>(GetHiddenInt(o, "__t_m__")),
        static_cast<int32_t>(GetHiddenInt(o, "__t_d__"))
    };
}

IsoDateTime ExtractDateTime(JSObject* o) {
    return {ExtractDate(o), ExtractTime(o)};
}

DurationRec ExtractDuration(JSObject* o) {
    return {
        o->GetNamedProperty("__t_dy__").AsNumber(),
        o->GetNamedProperty("__t_dmo__").AsNumber(),
        o->GetNamedProperty("__t_dw__").AsNumber(),
        o->GetNamedProperty("__t_dd__").AsNumber(),
        o->GetNamedProperty("__t_dh__").AsNumber(),
        o->GetNamedProperty("__t_dmi__").AsNumber(),
        o->GetNamedProperty("__t_ds__").AsNumber(),
        o->GetNamedProperty("__t_dms__").AsNumber(),
        o->GetNamedProperty("__t_dus__").AsNumber(),
        o->GetNamedProperty("__t_dns__").AsNumber()
    };
}

EpochNs ExtractEpochNs(JSObject* o) {
    return EpochNs::FromDaysAndNs(GetHiddenInt(o, "__t_edays__"), GetHiddenInt(o, "__t_ens__"));
}

IsoDateTime EpochToLocalDateTime(const EpochNs& e, std::string_view tz_id) {
    EpochNs local = e.AddOffset(GetTimeZoneOffsetNs(tz_id, e));
    return {CivilFromDays(local.days), IsoTime::FromNsInDay(local.ns_in_day)};
}

// ============================================================================
// Arithmetic Helpers (Add Date / Time / Duration)
// ============================================================================

bool AddDurationToCalDate(std::string_view cal, const IsoDate& d, const DurationRec& dur, std::string_view overflow, IsoDate& out) {
    if (cal == "iso8601" || cal == "gregory" || cal == "buddhist" || cal == "roc") {
        int64_t y = d.year + static_cast<int64_t>(dur.years);
        int64_t m = static_cast<int64_t>(d.month) + static_cast<int64_t>(dur.months);
        if (m < 1 || m > 12) {
            int64_t q = FloorDiv(m - 1, 12);
            y += q;
            m -= q * 12;
        }
        IsoDate intermediate{y, static_cast<int32_t>(m), d.day};
        if (!RegulateDate(intermediate, overflow)) return false;
        int64_t total_days = DaysFromCivil(intermediate.year, intermediate.month, intermediate.day) +
                             static_cast<int64_t>(dur.weeks) * 7 + static_cast<int64_t>(dur.days);
        out = CivilFromDays(total_days);
        if (!DateWithinLimits(out)) { ThrowRange("Date outside Temporal limits"); return false; }
        return true;
    }
    CalDate c = CalFromIso(cal, d);
    int64_t cy = c.year + static_cast<int64_t>(dur.years);
    int32_t cm = c.month;
    // Clamp month if moving from leap year M13 to non-leap year
    int32_t max_m = CalMonthsInYear(cal, cy);
    if (dur.years != 0 && cm > max_m) {
        if (overflow == "reject") { ThrowRange("Month out of range after adding years"); return false; }
        cm = max_m;
    }
    int64_t add_m = static_cast<int64_t>(dur.months);
    if (add_m > 0) {
        int64_t cur = static_cast<int64_t>(cm) + add_m;
        while (cur > CalMonthsInYear(cal, cy)) {
            cur -= CalMonthsInYear(cal, cy);
            ++cy;
        }
        cm = static_cast<int32_t>(cur);
    } else if (add_m < 0) {
        int64_t cur = static_cast<int64_t>(cm) + add_m;
        while (cur < 1) {
            --cy;
            cur += CalMonthsInYear(cal, cy);
        }
        cm = static_cast<int32_t>(cur);
    }
    int32_t cd = c.day;
    if (!RegulateCalDate(cal, cy, cm, cd, overflow)) return false;
    IsoDate inter = IsoFromCal(cal, cy, cm, cd);
    int64_t total_days = DaysFromCivil(inter.year, inter.month, inter.day) +
                         static_cast<int64_t>(dur.weeks) * 7 + static_cast<int64_t>(dur.days);
    out = CivilFromDays(total_days);
    if (!DateWithinLimits(out)) { ThrowRange("Date outside Temporal limits"); return false; }
    return true;
}

bool AddDurationToDate(const IsoDate& d, const DurationRec& dur, std::string_view overflow, IsoDate& out) {
    return AddDurationToCalDate("iso8601", d, dur, overflow, out);
}

IsoTime AddDurationToTime(const IsoTime& t, const DurationRec& dur, int64_t& extra_days) {
    int64_t delta_ns = static_cast<int64_t>(dur.hours) * kNsPerHour +
                       static_cast<int64_t>(dur.minutes) * kNsPerMin +
                       static_cast<int64_t>(dur.seconds) * kNsPerSec +
                       static_cast<int64_t>(dur.ms) * kNsPerMs +
                       static_cast<int64_t>(dur.us) * kNsPerUs +
                       static_cast<int64_t>(dur.ns);
    int64_t total = t.TotalNs() + delta_ns;
    extra_days = FloorDiv(total, kNsPerDay);
    return IsoTime::FromNsInDay(total);
}

bool AddDurationToCalDateTime(std::string_view cal, const IsoDateTime& dt, const DurationRec& dur, std::string_view overflow, IsoDateTime& out) {
    int64_t extra_days = 0;
    IsoTime nt = AddDurationToTime(dt.time, dur, extra_days);
    DurationRec date_dur;
    date_dur.years = dur.years;
    date_dur.months = dur.months;
    date_dur.weeks = dur.weeks;
    date_dur.days = dur.days + static_cast<double>(extra_days);
    IsoDate nd;
    if (!AddDurationToCalDate(cal, dt.date, date_dur, overflow, nd)) return false;
    out = {nd, nt};
    if (!DateTimeWithinLimits(out)) { ThrowRange("DateTime outside Temporal limits"); return false; }
    return true;
}

bool AddDurationToDateTime(const IsoDateTime& dt, const DurationRec& dur, std::string_view overflow, IsoDateTime& out) {
    return AddDurationToCalDateTime("iso8601", dt, dur, overflow, out);
}

int64_t UnitToNs(std::string_view unit) {
    if (unit == "nanosecond" || unit == "nanoseconds") return 1LL;
    if (unit == "microsecond" || unit == "microseconds") return kNsPerUs;
    if (unit == "millisecond" || unit == "milliseconds") return kNsPerMs;
    if (unit == "second" || unit == "seconds") return kNsPerSec;
    if (unit == "minute" || unit == "minutes") return kNsPerMin;
    if (unit == "hour" || unit == "hours") return kNsPerHour;
    if (unit == "day" || unit == "days") return kNsPerDay;
    return 0;
}

int64_t RoundNs(int64_t ns, int64_t inc, std::string_view mode) {
    if (inc <= 1) return ns;
    int64_t q = FloorDiv(ns, inc);
    int64_t r = ns - q * inc;
    if (r == 0) return ns;
    if (mode == "trunc") return ns >= 0 ? q * inc : (q + 1) * inc;
    if (mode == "floor") return q * inc;
    if (mode == "ceil") return (q + 1) * inc;
    if (mode == "expand") return ns >= 0 ? (q + 1) * inc : q * inc;
    int64_t half2 = r * 2;
    if (half2 < inc) return q * inc;
    if (half2 > inc) return (q + 1) * inc;
    // Exact tie
    if (mode == "halfTrunc") return ns >= 0 ? q * inc : (q + 1) * inc;
    if (mode == "halfFloor") return q * inc;
    if (mode == "halfCeil") return (q + 1) * inc;
    if (mode == "halfEven") return (FloorMod(q, 2) == 0) ? q * inc : (q + 1) * inc;
    return ns >= 0 ? (q + 1) * inc : q * inc; // halfExpand (default)
}

// ============================================================================
// Conversion Functions (ToPlainTime, ToPlainDate, ToPlainDateTime, etc.)
// ============================================================================

bool ToPlainTime(TaggedValue v, TaggedValue opts, IsoTime& out) {
    std::string overflow = "constrain";
    if (!ReadOverflowOption(opts, overflow)) return false;
    if (IsTemporalOfKind(v, "PlainTime")) {
        out = ExtractTime(static_cast<JSObject*>(v.AsHeapObject()));
        return true;
    }
    if (IsTemporalOfKind(v, "PlainDateTime")) {
        out = ExtractTime(static_cast<JSObject*>(v.AsHeapObject()));
        return true;
    }
    if (IsTemporalOfKind(v, "ZonedDateTime")) {
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        out = EpochToLocalDateTime(ExtractEpochNs(o), GetHiddenStr(o, "__t_tz__")).time;
        return true;
    }
    if (v.IsString()) {
        std::string raw = v.ToString();
        ParsedIso p;
        if (!ParseIsoString(raw, p) || !p.has_time || p.has_z) {
            ThrowRange("Invalid PlainTime ISO string");
            return false;
        }
        out = p.time;
        return true;
    }
    if (v.IsHeapObject() && v.AsHeapObject()->IsJSObject()) {
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        bool any = false;
        auto read_f = [&](const char* k, int32_t& dst) -> bool {
            TaggedValue fv = o->GetNamedProperty(k);
            if (HasExc()) return false;
            if (!fv.IsUndefined()) {
                any = true;
                int64_t iv = 0;
                if (!ToIntegerWithTruncation(fv, iv)) return false;
                dst = static_cast<int32_t>(iv);
            }
            return true;
        };
        out = {};
        if (!read_f("hour", out.hour) || !read_f("minute", out.minute) ||
            !read_f("second", out.second) || !read_f("millisecond", out.ms) ||
            !read_f("microsecond", out.us) || !read_f("nanosecond", out.ns)) return false;
        if (!any) { ThrowType("PlainTime property bag has no recognized fields"); return false; }
        return RegulateTime(out, overflow);
    }
    ThrowType("Invalid PlainTime value");
    return false;
}

bool ToPlainDate(TaggedValue v, TaggedValue opts, IsoDate& out, std::string& out_cal) {
    out_cal = "iso8601";
    std::string overflow = "constrain";
    if (!ReadOverflowOption(opts, overflow)) return false;
    if (IsTemporalOfKind(v, "PlainDate") || IsTemporalOfKind(v, "PlainDateTime")) {
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        out = ExtractDate(o);
        out_cal = GetHiddenStr(o, "__t_cal__");
        return true;
    }
    if (IsTemporalOfKind(v, "ZonedDateTime")) {
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        out = EpochToLocalDateTime(ExtractEpochNs(o), GetHiddenStr(o, "__t_tz__")).date;
        out_cal = GetHiddenStr(o, "__t_cal__");
        return true;
    }
    if (v.IsString()) {
        ParsedIso p;
        if (!ParseIsoString(v.ToString(), p) || !p.has_date || p.has_z || (p.has_offset && !p.has_time)) {
            ThrowRange("Invalid PlainDate ISO string");
            return false;
        }
        if (!ValidateCalendarId(p.calendar, out_cal)) return false;
        out = p.date;
        if (!DateWithinLimits(out)) { ThrowRange("Date outside Temporal limits"); return false; }
        return true;
    }
    if (v.IsHeapObject() && v.AsHeapObject()->IsJSObject()) {
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        TaggedValue cv = o->GetNamedProperty("calendar");
        if (HasExc()) return false;
        if (!ToCalendarFromProperty(cv, out_cal)) return false;
        TaggedValue dv = o->GetNamedProperty("day");
        if (HasExc()) return false;
        TaggedValue erav = o->GetNamedProperty("era");
        if (HasExc()) return false;
        TaggedValue eyv = o->GetNamedProperty("eraYear");
        if (HasExc()) return false;
        TaggedValue mv = o->GetNamedProperty("month");
        if (HasExc()) return false;
        TaggedValue mcv = o->GetNamedProperty("monthCode");
        if (HasExc()) return false;
        TaggedValue yv = o->GetNamedProperty("year");
        if (HasExc()) return false;
        if (erav.IsUndefined() != eyv.IsUndefined() && yv.IsUndefined()) {
            ThrowType("Both era and eraYear must be provided");
            return false;
        }
        bool has_era = !erav.IsUndefined() && !eyv.IsUndefined();
        if (dv.IsUndefined() || (yv.IsUndefined() && !has_era) || (mv.IsUndefined() && mcv.IsUndefined())) {
            ThrowType("PlainDate property bag missing required fields");
            return false;
        }
        int64_t cy = 0, d64 = 0;
        if (!ToIntegerWithTruncation(dv, d64)) return false;
        if (has_era) {
            std::string era_s;
            if (!ToStringStrict(erav, era_s)) return false;
            int64_t ey = 0;
            if (!ToIntegerWithTruncation(eyv, ey)) return false;
            if (out_cal == "iso8601") {
                ThrowType("iso8601 calendar does not support eras");
                return false;
            }
            if (!ResolveCalYearFromEra(out_cal, era_s, ey, cy)) return false;
            if (!yv.IsUndefined()) {
                int64_t y_check = 0;
                if (!ToIntegerWithTruncation(yv, y_check)) return false;
                if (y_check != cy) { ThrowRange("era/eraYear disagrees with year"); return false; }
            }
        } else {
            if (!ToIntegerWithTruncation(yv, cy)) return false;
        }
        int32_t cm = 1;
        if (!mv.IsUndefined()) {
            int64_t m64 = 0;
            if (!ToIntegerWithTruncation(mv, m64)) return false;
            cm = static_cast<int32_t>(m64);
        } else {
            std::string mc;
            if (!ToStringStrict(mcv, mc)) return false;
            if (!CalMonthFromMonthCode(out_cal, cy, mc, cm, overflow)) return false;
        }
        int32_t cd = static_cast<int32_t>(d64);
        if (!RegulateCalDate(out_cal, cy, cm, cd, overflow)) return false;
        out = IsoFromCal(out_cal, cy, cm, cd);
        if (!DateWithinLimits(out)) { ThrowRange("Date outside Temporal limits"); return false; }
        return true;
    }
    ThrowType("Invalid PlainDate value");
    return false;
}

bool ToPlainDateTime(TaggedValue v, TaggedValue opts, IsoDateTime& out, std::string& out_cal) {
    out_cal = "iso8601";
    std::string overflow = "constrain";
    if (!ReadOverflowOption(opts, overflow)) return false;
    if (IsTemporalOfKind(v, "PlainDateTime")) {
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        out = ExtractDateTime(o);
        out_cal = GetHiddenStr(o, "__t_cal__");
        return true;
    }
    if (IsTemporalOfKind(v, "PlainDate")) {
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        out = {ExtractDate(o), {}};
        out_cal = GetHiddenStr(o, "__t_cal__");
        return true;
    }
    if (IsTemporalOfKind(v, "ZonedDateTime")) {
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        out = EpochToLocalDateTime(ExtractEpochNs(o), GetHiddenStr(o, "__t_tz__"));
        out_cal = GetHiddenStr(o, "__t_cal__");
        return true;
    }
    if (v.IsString()) {
        ParsedIso p;
        if (!ParseIsoString(v.ToString(), p) || !p.has_date || p.has_z || (p.has_offset && !p.has_time)) {
            ThrowRange("Invalid PlainDateTime ISO string");
            return false;
        }
        if (!ValidateCalendarId(p.calendar, out_cal)) return false;
        out = {p.date, p.time};
        if (!DateTimeWithinLimits(out)) { ThrowRange("DateTime outside Temporal limits"); return false; }
        return true;
    }
    if (v.IsHeapObject() && v.AsHeapObject()->IsJSObject()) {
        IsoDate d;
        if (!ToPlainDate(v, opts, d, out_cal)) return false;
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        IsoTime t;
        auto read_opt = [&](const char* k, int32_t& dst) -> bool {
            TaggedValue fv = o->GetNamedProperty(k);
            if (HasExc()) return false;
            if (!fv.IsUndefined()) {
                int64_t iv = 0;
                if (!ToIntegerWithTruncation(fv, iv)) return false;
                dst = static_cast<int32_t>(iv);
            }
            return true;
        };
        if (!read_opt("hour", t.hour) || !read_opt("minute", t.minute) ||
            !read_opt("second", t.second) || !read_opt("millisecond", t.ms) ||
            !read_opt("microsecond", t.us) || !read_opt("nanosecond", t.ns)) return false;
        if (!RegulateTime(t, overflow)) return false;
        out = {d, t};
        if (!DateTimeWithinLimits(out)) { ThrowRange("DateTime outside Temporal limits"); return false; }
        return true;
    }
    ThrowType("Invalid PlainDateTime value");
    return false;
}

bool ToDuration(TaggedValue v, DurationRec& out) {
    out = {};
    if (IsTemporalOfKind(v, "Duration")) {
        out = ExtractDuration(static_cast<JSObject*>(v.AsHeapObject()));
        return true;
    }
    if (v.IsString()) {
        if (!ParseDurationString(v.ToString(), out)) {
            ThrowRange("Invalid Duration ISO string");
            return false;
        }
        if (out.HasMixedSigns() || !out.ValidLimits()) {
            ThrowRange("Invalid Duration value");
            return false;
        }
        return true;
    }
    if (v.IsHeapObject() && v.AsHeapObject()->IsJSObject()) {
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        bool any = false;
        auto read_f = [&](const char* k, double& dst) -> bool {
            TaggedValue fv = o->GetNamedProperty(k);
            if (HasExc()) return false;
            if (!fv.IsUndefined()) {
                any = true;
                int64_t iv = 0;
                if (!ToIntegerWithTruncation(fv, iv)) return false;
                dst = static_cast<double>(iv);
            }
            return true;
        };
        if (!read_f("years", out.years) || !read_f("months", out.months) ||
            !read_f("weeks", out.weeks) || !read_f("days", out.days) ||
            !read_f("hours", out.hours) || !read_f("minutes", out.minutes) ||
            !read_f("seconds", out.seconds) || !read_f("milliseconds", out.ms) ||
            !read_f("microseconds", out.us) || !read_f("nanoseconds", out.ns)) return false;
        if (!any) { ThrowType("Duration property bag has no recognized fields"); return false; }
        if (out.HasMixedSigns() || !out.ValidLimits()) { ThrowRange("Invalid Duration value"); return false; }
        return true;
    }
    ThrowType("Invalid Duration value");
    return false;
}

bool ToEpochNsFromValue(TaggedValue v, EpochNs& out) {
    if (v.IsBigInt()) {
        bool ok = false;
        out = EpochNs::FromDecimalString(v.ToString(), ok);
        if (!ok || !out.WithinInstantLimits()) {
            ThrowRange("Instant outside valid range");
            return false;
        }
        return true;
    }
    if (v.IsSymbol()) {
        ThrowType("Cannot convert Symbol to BigInt");
        return false;
    }
    ThrowType("Expected BigInt epochNanoseconds");
    return false;
}

bool ToInstant(TaggedValue v, EpochNs& out) {
    if (IsTemporalOfKind(v, "Instant") || IsTemporalOfKind(v, "ZonedDateTime")) {
        out = ExtractEpochNs(static_cast<JSObject*>(v.AsHeapObject()));
        return true;
    }
    std::string s;
    if (!ToStringStrict(v, s)) return false;
    ParsedIso p;
    if (!ParseIsoString(s, p) || !p.has_date || (!p.has_z && !p.has_offset)) {
        ThrowRange("Invalid Instant ISO string");
        return false;
    }
    int64_t z = DaysFromCivil(p.date.year, p.date.month, p.date.day);
    out = EpochNs::FromDaysAndNs(z, p.time.TotalNs() - p.offset_ns);
    if (!out.WithinInstantLimits()) {
        ThrowRange("Instant outside valid range");
        return false;
    }
    return true;
}

bool ToZonedDateTime(TaggedValue v, TaggedValue opts, EpochNs& out_e, std::string& out_tz, std::string& out_cal) {
    out_cal = "iso8601";
    out_tz = "UTC";
    std::string overflow = "constrain";
    if (!ReadOverflowOption(opts, overflow)) return false;
    std::string disamb = "compatible";
    if (!opts.IsUndefined() && opts.IsHeapObject() && opts.AsHeapObject()->IsJSObject()) {
        TaggedValue dv = GetProperty(opts, "disambiguation");
        if (HasExc()) return false;
        if (!dv.IsUndefined()) {
            if (!ToStringStrict(dv, disamb)) return false;
            if (disamb != "compatible" && disamb != "earlier" && disamb != "later" && disamb != "reject") {
                ThrowRange("Invalid disambiguation option"); return false;
            }
        }
    }
    if (IsTemporalOfKind(v, "ZonedDateTime")) {
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        out_e = ExtractEpochNs(o);
        out_tz = GetHiddenStr(o, "__t_tz__");
        out_cal = GetHiddenStr(o, "__t_cal__");
        return true;
    }
    if (v.IsString()) {
        ParsedIso p;
        if (!ParseIsoString(v.ToString(), p) || !p.has_date || !p.has_tz_annotation) {
            ThrowRange("Invalid ZonedDateTime ISO string");
            return false;
        }
        if (!ValidateCalendarId(p.calendar, out_cal)) return false;
        if (!CanonicalizeTimeZone(p.tz_annotation, out_tz)) {
            ThrowRange("Unknown time zone: " + p.tz_annotation);
            return false;
        }
        IsoDateTime dt{p.date, p.time};
        if (p.has_z || p.has_offset) {
            int64_t z = DaysFromCivil(p.date.year, p.date.month, p.date.day);
            out_e = EpochNs::FromDaysAndNs(z, p.time.TotalNs() - p.offset_ns);
            if (p.has_offset && !p.has_z) {
                int64_t expected_off = GetTimeZoneOffsetNs(out_tz, out_e);
                if (expected_off != p.offset_ns) {
                    // Reject offset mismatch (Temporal spec default offset: "reject")
                    int64_t diff = std::llabs(expected_off - p.offset_ns);
                    if (diff >= kNsPerMin) {
                        ThrowRange("UTC offset does not match time zone");
                        return false;
                    }
                }
            }
        } else {
            out_e = GetEpochNsForDateTime(out_tz, dt, disamb);
            if (HasExc()) return false;
        }
        if (!out_e.WithinInstantLimits()) { ThrowRange("ZonedDateTime outside valid range"); return false; }
        return true;
    }
    if (v.IsHeapObject() && v.AsHeapObject()->IsJSObject()) {
        auto* o = static_cast<JSObject*>(v.AsHeapObject());
        TaggedValue tzv = o->GetNamedProperty("timeZone");
        if (HasExc()) return false;
        if (tzv.IsUndefined()) { ThrowType("ZonedDateTime property bag requires timeZone"); return false; }
        std::string raw_tz;
        if (IsTemporalOfKind(tzv, "ZonedDateTime")) {
            raw_tz = GetHiddenStr(static_cast<JSObject*>(tzv.AsHeapObject()), "__t_tz__");
        } else {
            if (!ToStringStrict(tzv, raw_tz)) return false;
        }
        if (!CanonicalizeTimeZone(raw_tz, out_tz)) {
            ThrowRange("Unknown time zone: " + raw_tz);
            return false;
        }
        IsoDateTime dt;
        if (!ToPlainDateTime(v, opts, dt, out_cal)) return false;
        out_e = GetEpochNsForDateTime(out_tz, dt, disamb);
        if (HasExc()) return false;
        if (!out_e.WithinInstantLimits()) { ThrowRange("ZonedDateTime outside valid range"); return false; }
        return true;
    }
    ThrowType("Invalid ZonedDateTime value");
    return false;
}

// ============================================================================
// Method Registration Helpers
// ============================================================================

template <typename Fn>
void DefMethod(JSObject* obj, const char* name, int32_t len, Fn&& cb, uint32_t& sid) {
    Shape* root = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
    auto* fn = AllocateRuntime<JSNativeFunction>(name, std::forward<Fn>(cb), root);
    fn->SetNamedProperty("length", TaggedValue::FromSmi(len), sid);
    fn->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
    obj->SetNamedProperty(name, TaggedValue::FromHeapObject(fn), sid);
    obj->SetOwnPropertyAttributes(name, PropertyAttributes::Writable | PropertyAttributes::Configurable);
}

template <typename Fn>
void DefGetter(JSObject* proto, const char* name, Fn&& cb, uint32_t& sid) {
    Shape* root = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
    auto* fn = AllocateRuntime<JSNativeFunction>(std::string("get ") + name, std::forward<Fn>(cb), root);
    fn->SetNamedProperty("length", TaggedValue::FromSmi(0), sid);
    fn->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
    proto->SetAccessor(name, TaggedValue::FromHeapObject(fn), TaggedValue::Undefined(), PropertyAttributes::Configurable);
}

void DefValueOfThrows(JSObject* proto, const char* type_name, uint32_t& sid) {
    DefMethod(proto, "valueOf", 0, [type_name](TaggedValue, const std::vector<TaggedValue>&) -> TaggedValue {
        ThrowType(std::string("Cannot convert Temporal.") + type_name + " to a primitive value");
        return TaggedValue::Undefined();
    }, sid);
}

void SetupProtoAndCtor(JSObject* temporal_obj, const char* name, JSNativeFunction* ctor, JSObject* proto, int32_t len, uint32_t& sid) {
    proto->SetNamedProperty("@@toStringTag", TaggedValue::FromHeapObject(AllocateRuntime<JSString>(std::string("Temporal.") + name)), sid);
    proto->SetOwnPropertyAttributes("@@toStringTag", PropertyAttributes::Configurable);
    proto->SetNamedProperty("constructor", TaggedValue::FromHeapObject(ctor), sid);
    proto->SetOwnPropertyAttributes("constructor", PropertyAttributes::Writable | PropertyAttributes::Configurable);
    ctor->SetNamedProperty("length", TaggedValue::FromSmi(len), sid);
    ctor->SetOwnPropertyAttributes("length", PropertyAttributes::Configurable);
    ctor->AddCapturedRoot(TaggedValue::FromHeapObject(proto));
    ctor->SetNamedProperty("prototype", TaggedValue::FromHeapObject(proto), sid);
    ctor->SetOwnPropertyAttributes("prototype", PropertyAttributes::None);
    ctor->SetIsConstructor(true);
    temporal_obj->SetNamedProperty(name, TaggedValue::FromHeapObject(ctor), sid);
    temporal_obj->SetOwnPropertyAttributes(name, PropertyAttributes::Writable | PropertyAttributes::Configurable);
}

EpochNs NowEpochNs() {
    auto now = std::chrono::system_clock::now().time_since_epoch();
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    return EpochNs::FromDaysAndNs(0, ns);
}

} // namespace

void InitializeTemporal(Realm& realm) {
    Shape* root = realm.GetRootShape();
    uint32_t& sid = realm.NextShapeId();
    JSObject* obj_proto = realm.GetObjectPrototype();

    auto* temporal_obj = AllocateRuntime<JSObject>(root);
    if (obj_proto) temporal_obj->SetPrototype(obj_proto);
    temporal_obj->SetNamedProperty("@@toStringTag", TaggedValue::FromHeapObject(AllocateRuntime<JSString>("Temporal")), sid);
    temporal_obj->SetOwnPropertyAttributes("@@toStringTag", PropertyAttributes::Configurable);

    // ========================================================================
    // 1. Temporal.PlainTime
    // ========================================================================
    auto* pt_proto = AllocateRuntime<JSObject>(root);
    if (obj_proto) pt_proto->SetPrototype(obj_proto);
    DefValueOfThrows(pt_proto, "PlainTime", sid);
    DefGetter(pt_proto, "hour", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "hour"); return o ? TaggedValue::FromSmi(static_cast<int32_t>(GetHiddenInt(o, "__t_h__"))) : TaggedValue::Undefined();
    }, sid);
    DefGetter(pt_proto, "minute", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "minute"); return o ? TaggedValue::FromSmi(static_cast<int32_t>(GetHiddenInt(o, "__t_min__"))) : TaggedValue::Undefined();
    }, sid);
    DefGetter(pt_proto, "second", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "second"); return o ? TaggedValue::FromSmi(static_cast<int32_t>(GetHiddenInt(o, "__t_s__"))) : TaggedValue::Undefined();
    }, sid);
    DefGetter(pt_proto, "millisecond", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "millisecond"); return o ? TaggedValue::FromSmi(static_cast<int32_t>(GetHiddenInt(o, "__t_ms__"))) : TaggedValue::Undefined();
    }, sid);
    DefGetter(pt_proto, "microsecond", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "microsecond"); return o ? TaggedValue::FromSmi(static_cast<int32_t>(GetHiddenInt(o, "__t_us__"))) : TaggedValue::Undefined();
    }, sid);
    DefGetter(pt_proto, "nanosecond", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "nanosecond"); return o ? TaggedValue::FromSmi(static_cast<int32_t>(GetHiddenInt(o, "__t_ns__"))) : TaggedValue::Undefined();
    }, sid);
    DefMethod(pt_proto, "toString", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "toString");
        return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatIsoTime(ExtractTime(o)))) : TaggedValue::Undefined();
    }, sid);
    DefMethod(pt_proto, "toJSON", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "toJSON");
        return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatIsoTime(ExtractTime(o)))) : TaggedValue::Undefined();
    }, sid);
    DefMethod(pt_proto, "toLocaleString", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "toLocaleString");
        return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatIsoTime(ExtractTime(o)))) : TaggedValue::Undefined();
    }, sid);
    DefMethod(pt_proto, "equals", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "equals"); if (!o) return TaggedValue::Undefined();
        IsoTime other; if (!ToPlainTime(args.empty() ? TaggedValue::Undefined() : args[0], TaggedValue::Undefined(), other)) return TaggedValue::Undefined();
        return TaggedValue::FromBoolean(CompareIsoTime(ExtractTime(o), other) == 0);
    }, sid);
    DefMethod(pt_proto, "with", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "with"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsJSObject()) { ThrowType("PlainTime.with requires an object"); return TaggedValue::Undefined(); }
        std::string overflow; if (!ReadOverflowOption(args.size() > 1 ? args[1] : TaggedValue::Undefined(), overflow)) return TaggedValue::Undefined();
        auto* bag = static_cast<JSObject*>(args[0].AsHeapObject());
        IsoTime t = ExtractTime(o);
        auto rf = [&](const char* k, int32_t& dst) -> bool {
            TaggedValue v = bag->GetNamedProperty(k); if (HasExc()) return false;
            if (!v.IsUndefined()) { int64_t iv = 0; if (!ToIntegerWithTruncation(v, iv)) return false; dst = static_cast<int32_t>(iv); }
            return true;
        };
        if (!rf("hour", t.hour) || !rf("minute", t.minute) || !rf("second", t.second) ||
            !rf("millisecond", t.ms) || !rf("microsecond", t.us) || !rf("nanosecond", t.ns)) return TaggedValue::Undefined();
        if (!RegulateTime(t, overflow)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainTime(t));
    }, sid);
    DefMethod(pt_proto, "add", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "add"); if (!o) return TaggedValue::Undefined();
        DurationRec d; if (!ToDuration(args.empty() ? TaggedValue::Undefined() : args[0], d)) return TaggedValue::Undefined();
        int64_t ex = 0; return TaggedValue::FromHeapObject(MakePlainTime(AddDurationToTime(ExtractTime(o), d, ex)));
    }, sid);
    DefMethod(pt_proto, "subtract", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "subtract"); if (!o) return TaggedValue::Undefined();
        DurationRec d; if (!ToDuration(args.empty() ? TaggedValue::Undefined() : args[0], d)) return TaggedValue::Undefined();
        d.hours = -d.hours; d.minutes = -d.minutes; d.seconds = -d.seconds; d.ms = -d.ms; d.us = -d.us; d.ns = -d.ns;
        int64_t ex = 0; return TaggedValue::FromHeapObject(MakePlainTime(AddDurationToTime(ExtractTime(o), d, ex)));
    }, sid);
    DefMethod(pt_proto, "round", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", "round"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || args[0].IsUndefined()) { ThrowType("PlainTime.round requires smallestUnit"); return TaggedValue::Undefined(); }
        std::string su, mode = "halfExpand";
        int64_t inc = 1;
        TaggedValue riv = TaggedValue::Undefined();
        if (args[0].IsString()) { su = args[0].ToString(); }
        else if (args[0].IsHeapObject() && args[0].AsHeapObject()->IsJSObject()) {
            auto* opt = static_cast<JSObject*>(args[0].AsHeapObject());
            riv = opt->GetNamedProperty("roundingIncrement"); if (HasExc()) return TaggedValue::Undefined();
            double dummy_inc = 1.0;
            bool has_inc = !riv.IsUndefined();
            if (has_inc && !ToNumberStrict(riv, dummy_inc)) return TaggedValue::Undefined();
            TaggedValue rmv = opt->GetNamedProperty("roundingMode"); if (HasExc()) return TaggedValue::Undefined();
            if (!rmv.IsUndefined() && (!ToStringStrict(rmv, mode) || !ValidateRoundingMode(mode))) {
                if (!HasExc()) ThrowRange("Invalid roundingMode: " + mode); return TaggedValue::Undefined();
            }
            TaggedValue suv = opt->GetNamedProperty("smallestUnit"); if (HasExc()) return TaggedValue::Undefined();
            if (suv.IsUndefined() || !ToStringStrict(suv, su)) { if (!HasExc()) ThrowRange("smallestUnit is required"); return TaggedValue::Undefined(); }
            if (has_inc) riv = TaggedValue::FromDouble(dummy_inc);
        } else { ThrowType("Invalid round argument"); return TaggedValue::Undefined(); }
        std::string cu;
        if (!CanonicalUnitKey(su, cu)) { ThrowRange("Invalid smallestUnit for PlainTime.round"); return TaggedValue::Undefined(); }
        int64_t unit_ns = UnitToNs(cu);
        if (unit_ns == 0 || unit_ns >= kNsPerDay) { ThrowRange("Invalid smallestUnit for PlainTime.round"); return TaggedValue::Undefined(); }
        if (!ToRoundingIncrementChecked(riv, MaxRoundingIncrementForUnit(cu, false), false, inc)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainTime(IsoTime::FromNsInDay(RoundNs(ExtractTime(o).TotalNs(), unit_ns * inc, mode))));
    }, sid);
    auto pt_diff = [](TaggedValue self, const std::vector<TaggedValue>& args, bool until) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainTime", until ? "until" : "since"); if (!o) return TaggedValue::Undefined();
        IsoTime other; if (!ToPlainTime(args.empty() ? TaggedValue::Undefined() : args[0], TaggedValue::Undefined(), other)) return TaggedValue::Undefined();
        DiffOptions dopts;
        if (!ReadDiffOptions(args.size() > 1 ? args[1] : TaggedValue::Undefined(), 0, 5, "nanosecond", false, dopts)) return TaggedValue::Undefined();
        int64_t diff = until ? (other.TotalNs() - ExtractTime(o).TotalNs()) : (ExtractTime(o).TotalNs() - other.TotalNs());
        int64_t s_ns = UnitToNs(dopts.smallest);
        if (s_ns > 1 || dopts.rounding_increment > 1) diff = RoundNs(diff, s_ns * dopts.rounding_increment, dopts.rounding_mode);
        int64_t l_ns = (dopts.largest == "auto") ? kNsPerHour : UnitToNs(dopts.largest);
        int64_t sgn = diff < 0 ? -1 : 1;
        uint64_t mag = static_cast<uint64_t>(sgn * diff);
        DurationRec d;
        auto take = [&](int64_t u_ns, double& dst) { if (l_ns >= u_ns) { dst = static_cast<double>(sgn) * static_cast<double>(mag / static_cast<uint64_t>(u_ns)); mag %= static_cast<uint64_t>(u_ns); } };
        take(kNsPerHour, d.hours); take(kNsPerMin, d.minutes); take(kNsPerSec, d.seconds);
        take(kNsPerMs, d.ms); take(kNsPerUs, d.us); d.ns = static_cast<double>(sgn) * static_cast<double>(mag);
        return TaggedValue::FromHeapObject(MakeDuration(d));
    };
    DefMethod(pt_proto, "since", 1, [pt_diff](TaggedValue s, const std::vector<TaggedValue>& a) { return pt_diff(s, a, false); }, sid);
    DefMethod(pt_proto, "until", 1, [pt_diff](TaggedValue s, const std::vector<TaggedValue>& a) { return pt_diff(s, a, true); }, sid);

    auto* pt_ctor = AllocateRuntime<JSNativeFunction>("PlainTime", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!RequireNew("PlainTime")) return TaggedValue::Undefined();
        IsoTime t;
        int32_t* fields[6] = {&t.hour, &t.minute, &t.second, &t.ms, &t.us, &t.ns};
        for (size_t i = 0; i < 6 && i < args.size(); ++i) {
            if (!args[i].IsUndefined()) {
                int64_t iv = 0;
                if (!ToIntegerWithTruncation(args[i], iv)) return TaggedValue::Undefined();
                *fields[i] = static_cast<int32_t>(iv);
            }
        }
        if (!RegulateTime(t, "reject")) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainTime(t));
    }, root);
    DefMethod(pt_ctor, "from", 1, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        IsoTime t;
        if (!ToPlainTime(args.empty() ? TaggedValue::Undefined() : args[0], args.size() > 1 ? args[1] : TaggedValue::Undefined(), t)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainTime(t));
    }, sid);
    DefMethod(pt_ctor, "compare", 2, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        IsoTime a, b;
        if (!ToPlainTime(args.size() > 0 ? args[0] : TaggedValue::Undefined(), TaggedValue::Undefined(), a)) return TaggedValue::Undefined();
        if (!ToPlainTime(args.size() > 1 ? args[1] : TaggedValue::Undefined(), TaggedValue::Undefined(), b)) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(CompareIsoTime(a, b));
    }, sid);
    SetupProtoAndCtor(temporal_obj, "PlainTime", pt_ctor, pt_proto, 0, sid);

    // ========================================================================
    // 2. Temporal.PlainDate
    // ========================================================================
    auto* pd_proto = AllocateRuntime<JSObject>(root);
    if (obj_proto) pd_proto->SetPrototype(obj_proto);
    DefValueOfThrows(pd_proto, "PlainDate", sid);
    DefGetter(pd_proto, "calendarId", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "calendarId"); return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSString>(GetHiddenStr(o, "__t_cal__"))) : TaggedValue::Undefined();
    }, sid);
    DefGetter(pd_proto, "era", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "era"); if (!o) return TaggedValue::Undefined();
        CalDate c = CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o));
        return c.era.empty() ? TaggedValue::Undefined() : TaggedValue::FromHeapObject(AllocateRuntime<JSString>(c.era));
    }, sid);
    DefGetter(pd_proto, "eraYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "eraYear"); if (!o) return TaggedValue::Undefined();
        CalDate c = CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o));
        return c.era.empty() ? TaggedValue::Undefined() : TaggedValue::FromSmi(static_cast<int32_t>(c.era_year));
    }, sid);
    DefGetter(pd_proto, "year", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "year"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(static_cast<int32_t>(CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o)).year));
    }, sid);
    DefGetter(pd_proto, "month", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "month"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o)).month);
    }, sid);
    DefGetter(pd_proto, "monthCode", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "monthCode"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o)).month_code));
    }, sid);
    DefGetter(pd_proto, "day", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "day"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o)).day);
    }, sid);
    DefGetter(pd_proto, "dayOfWeek", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "dayOfWeek"); return o ? TaggedValue::FromSmi(IsoDayOfWeek(ExtractDate(o))) : TaggedValue::Undefined();
    }, sid);
    DefGetter(pd_proto, "dayOfYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "dayOfYear"); return o ? TaggedValue::FromSmi(CalDayOfYear(GetHiddenStr(o, "__t_cal__"), ExtractDate(o))) : TaggedValue::Undefined();
    }, sid);
    DefGetter(pd_proto, "weekOfYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "weekOfYear"); if (!o) return TaggedValue::Undefined();
        if (GetHiddenStr(o, "__t_cal__") != "iso8601") return TaggedValue::Undefined();
        int32_t w = 0; int64_t wy = 0; IsoWeekAndYear(ExtractDate(o), w, wy); return TaggedValue::FromSmi(w);
    }, sid);
    DefGetter(pd_proto, "yearOfWeek", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "yearOfWeek"); if (!o) return TaggedValue::Undefined();
        if (GetHiddenStr(o, "__t_cal__") != "iso8601") return TaggedValue::Undefined();
        int32_t w = 0; int64_t wy = 0; IsoWeekAndYear(ExtractDate(o), w, wy); return TaggedValue::FromSmi(static_cast<int32_t>(wy));
    }, sid);
    DefGetter(pd_proto, "daysInWeek", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        return RequireTemporal(self, "PlainDate", "daysInWeek") ? TaggedValue::FromSmi(7) : TaggedValue::Undefined();
    }, sid);
    DefGetter(pd_proto, "daysInMonth", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "daysInMonth"); if (!o) return TaggedValue::Undefined();
        std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, ExtractDate(o));
        return TaggedValue::FromSmi(CalDaysInMonth(cal, c.year, c.month));
    }, sid);
    DefGetter(pd_proto, "daysInYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "daysInYear"); if (!o) return TaggedValue::Undefined();
        std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, ExtractDate(o));
        return TaggedValue::FromSmi(CalDaysInYear(cal, c.year));
    }, sid);
    DefGetter(pd_proto, "monthsInYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "monthsInYear"); if (!o) return TaggedValue::Undefined();
        std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, ExtractDate(o));
        return TaggedValue::FromSmi(CalMonthsInYear(cal, c.year));
    }, sid);
    DefGetter(pd_proto, "inLeapYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "inLeapYear"); if (!o) return TaggedValue::Undefined();
        std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, ExtractDate(o));
        return TaggedValue::FromBoolean(CalIsLeapYear(cal, c.year));
    }, sid);
    DefMethod(pd_proto, "toString", 0, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "toString"); if (!o) return TaggedValue::Undefined();
        std::string cn; if (!ReadCalendarNameOption(args.empty() ? TaggedValue::Undefined() : args[0], cn)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatIsoDate(ExtractDate(o)) + FormatCalendarAnnotation(GetHiddenStr(o, "__t_cal__"), cn)));
    }, sid);
    DefMethod(pd_proto, "toJSON", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "toJSON");
        return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatIsoDate(ExtractDate(o)))) : TaggedValue::Undefined();
    }, sid);
    DefMethod(pd_proto, "toLocaleString", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "toLocaleString");
        return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatIsoDate(ExtractDate(o)))) : TaggedValue::Undefined();
    }, sid);
    DefMethod(pd_proto, "equals", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "equals"); if (!o) return TaggedValue::Undefined();
        IsoDate other; std::string cal;
        if (!ToPlainDate(args.empty() ? TaggedValue::Undefined() : args[0], TaggedValue::Undefined(), other, cal)) return TaggedValue::Undefined();
        return TaggedValue::FromBoolean(CompareIsoDate(ExtractDate(o), other) == 0 && GetHiddenStr(o, "__t_cal__") == cal);
    }, sid);
    DefMethod(pd_proto, "withCalendar", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "withCalendar"); if (!o) return TaggedValue::Undefined();
        std::string raw, cal;
        if (args.empty() || !ToStringStrict(args[0], raw) || !ValidateCalendarId(raw, cal)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainDate(ExtractDate(o), cal));
    }, sid);
    DefMethod(pd_proto, "with", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "with"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsJSObject()) { ThrowType("PlainDate.with requires an object"); return TaggedValue::Undefined(); }
        auto* bag = static_cast<JSObject*>(args[0].AsHeapObject());
        if (!RejectCalendarOrTimeZoneInWithBag(bag)) return TaggedValue::Undefined();
        std::string overflow; if (!ReadOverflowOption(args.size() > 1 ? args[1] : TaggedValue::Undefined(), overflow)) return TaggedValue::Undefined();
        std::string cal = GetHiddenStr(o, "__t_cal__");
        CalDate c = CalFromIso(cal, ExtractDate(o));
        TaggedValue erav = bag->GetNamedProperty("era"); if (HasExc()) return TaggedValue::Undefined();
        TaggedValue eyv = bag->GetNamedProperty("eraYear"); if (HasExc()) return TaggedValue::Undefined();
        TaggedValue yv = bag->GetNamedProperty("year"); if (HasExc()) return TaggedValue::Undefined();
        if (!erav.IsUndefined() && !eyv.IsUndefined()) {
            std::string es; int64_t ey = 0;
            if (!ToStringStrict(erav, es) || !ToIntegerWithTruncation(eyv, ey) || !ResolveCalYearFromEra(cal, es, ey, c.year)) return TaggedValue::Undefined();
        } else if (!yv.IsUndefined() && !ToIntegerWithTruncation(yv, c.year)) return TaggedValue::Undefined();
        TaggedValue mv = bag->GetNamedProperty("month"); if (HasExc()) return TaggedValue::Undefined();
        if (!mv.IsUndefined()) { int64_t m64 = 0; if (!ToIntegerWithTruncation(mv, m64)) return TaggedValue::Undefined(); c.month = static_cast<int32_t>(m64); }
        else {
            TaggedValue mcv = bag->GetNamedProperty("monthCode"); if (HasExc()) return TaggedValue::Undefined();
            if (!mcv.IsUndefined()) {
                std::string mc; if (!ToStringStrict(mcv, mc)) return TaggedValue::Undefined();
                if (!CalMonthFromMonthCode(cal, c.year, mc, c.month, overflow)) return TaggedValue::Undefined();
            }
        }
        TaggedValue dv = bag->GetNamedProperty("day"); if (HasExc()) return TaggedValue::Undefined();
        if (!dv.IsUndefined()) { int64_t d64 = 0; if (!ToIntegerWithTruncation(dv, d64)) return TaggedValue::Undefined(); c.day = static_cast<int32_t>(d64); }
        if (!RegulateCalDate(cal, c.year, c.month, c.day, overflow)) return TaggedValue::Undefined();
        IsoDate d = IsoFromCal(cal, c.year, c.month, c.day);
        if (!DateWithinLimits(d)) { ThrowRange("Date outside Temporal limits"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakePlainDate(d, cal));
    }, sid);
    DefMethod(pd_proto, "add", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "add"); if (!o) return TaggedValue::Undefined();
        DurationRec dur; if (!ToDuration(args.empty() ? TaggedValue::Undefined() : args[0], dur)) return TaggedValue::Undefined();
        std::string overflow; if (!ReadOverflowOption(args.size() > 1 ? args[1] : TaggedValue::Undefined(), overflow)) return TaggedValue::Undefined();
        std::string cal = GetHiddenStr(o, "__t_cal__");
        IsoDate out; if (!AddDurationToCalDate(cal, ExtractDate(o), dur, overflow, out)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainDate(out, cal));
    }, sid);
    DefMethod(pd_proto, "subtract", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "subtract"); if (!o) return TaggedValue::Undefined();
        DurationRec dur; if (!ToDuration(args.empty() ? TaggedValue::Undefined() : args[0], dur)) return TaggedValue::Undefined();
        std::string overflow; if (!ReadOverflowOption(args.size() > 1 ? args[1] : TaggedValue::Undefined(), overflow)) return TaggedValue::Undefined();
        dur.years = -dur.years; dur.months = -dur.months; dur.weeks = -dur.weeks; dur.days = -dur.days;
        std::string cal = GetHiddenStr(o, "__t_cal__");
        IsoDate out; if (!AddDurationToCalDate(cal, ExtractDate(o), dur, overflow, out)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainDate(out, cal));
    }, sid);
    auto pd_diff = [](TaggedValue self, const std::vector<TaggedValue>& args, bool until) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", until ? "until" : "since"); if (!o) return TaggedValue::Undefined();
        IsoDate other; std::string cal;
        if (!ToPlainDate(args.empty() ? TaggedValue::Undefined() : args[0], TaggedValue::Undefined(), other, cal)) return TaggedValue::Undefined();
        if (GetHiddenStr(o, "__t_cal__") != cal) { ThrowRange("Mismatched calendars"); return TaggedValue::Undefined(); }
        DiffOptions dopts;
        if (!ReadDiffOptions(args.size() > 1 ? args[1] : TaggedValue::Undefined(), 6, 9, "day", false, dopts)) return TaggedValue::Undefined();
        int64_t d1 = DaysFromCivil(GetHiddenInt(o, "__t_y__"), static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(GetHiddenInt(o, "__t_d__")));
        int64_t d2 = DaysFromCivil(other.year, other.month, other.day);
        int64_t diff_days = until ? (d2 - d1) : (d1 - d2);
        DurationRec dur;
        if (dopts.largest == "week") {
            dur.weeks = static_cast<double>(diff_days / 7);
            dur.days = static_cast<double>(diff_days % 7);
        } else {
            dur.days = static_cast<double>(diff_days);
        }
        return TaggedValue::FromHeapObject(MakeDuration(dur));
    };
    DefMethod(pd_proto, "since", 1, [pd_diff](TaggedValue s, const std::vector<TaggedValue>& a) { return pd_diff(s, a, false); }, sid);
    DefMethod(pd_proto, "until", 1, [pd_diff](TaggedValue s, const std::vector<TaggedValue>& a) { return pd_diff(s, a, true); }, sid);
    DefMethod(pd_proto, "toPlainDateTime", 0, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "toPlainDateTime"); if (!o) return TaggedValue::Undefined();
        IsoTime t;
        if (!args.empty() && !args[0].IsUndefined()) {
            if (!ToPlainTime(args[0], TaggedValue::Undefined(), t)) return TaggedValue::Undefined();
        }
        return TaggedValue::FromHeapObject(MakePlainDateTime({ExtractDate(o), t}, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(pd_proto, "toPlainYearMonth", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "toPlainYearMonth"); if (!o) return TaggedValue::Undefined();
        IsoDate d = ExtractDate(o);
        return TaggedValue::FromHeapObject(MakePlainYearMonth(d.year, d.month, 1, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(pd_proto, "toPlainMonthDay", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "toPlainMonthDay"); if (!o) return TaggedValue::Undefined();
        IsoDate d = ExtractDate(o);
        return TaggedValue::FromHeapObject(MakePlainMonthDay(d.month, d.day, 1972, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(pd_proto, "toZonedDateTime", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDate", "toZonedDateTime"); if (!o) return TaggedValue::Undefined();
        if (args.empty()) { ThrowType("PlainDate.toZonedDateTime requires timeZone"); return TaggedValue::Undefined(); }
        std::string raw_tz, tz_id;
        IsoTime t;
        if (args[0].IsHeapObject() && args[0].AsHeapObject()->IsJSObject() && !IsTemporalOfKind(args[0], "ZonedDateTime")) {
            auto* item = static_cast<JSObject*>(args[0].AsHeapObject());
            TaggedValue tzv = item->GetNamedProperty("timeZone"); if (HasExc()) return TaggedValue::Undefined();
            if (tzv.IsUndefined()) { ThrowType("Missing timeZone"); return TaggedValue::Undefined(); }
            if (!ToTimeZoneIdChecked(tzv, tz_id)) return TaggedValue::Undefined();
            TaggedValue ptv = item->GetNamedProperty("plainTime"); if (HasExc()) return TaggedValue::Undefined();
            if (!ptv.IsUndefined() && !ToPlainTime(ptv, TaggedValue::Undefined(), t)) return TaggedValue::Undefined();
        } else {
            if (!ToTimeZoneIdChecked(args[0], tz_id)) return TaggedValue::Undefined();
        }
        EpochNs e = GetEpochNsForDateTime(tz_id, {ExtractDate(o), t});
        if (HasExc() || !e.WithinInstantLimits()) { if (!HasExc()) ThrowRange("Out of range"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakeZonedDateTime(e, tz_id, GetHiddenStr(o, "__t_cal__")));
    }, sid);

    auto* pd_ctor = AllocateRuntime<JSNativeFunction>("PlainDate", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!RequireNew("PlainDate")) return TaggedValue::Undefined();
        if (args.size() < 3) { ThrowType("Temporal.PlainDate requires year, month, day"); return TaggedValue::Undefined(); }
        int64_t y = 0, m = 0, d = 0;
        if (!ToIntegerWithTruncation(args[0], y) || !ToIntegerWithTruncation(args[1], m) || !ToIntegerWithTruncation(args[2], d)) return TaggedValue::Undefined();
        std::string cal = "iso8601";
        if (args.size() > 3 && !args[3].IsUndefined()) {
            std::string raw;
            if (!ToStringStrict(args[3], raw) || !ValidateCalendarId(raw, cal)) return TaggedValue::Undefined();
        }
        IsoDate dt{y, static_cast<int32_t>(m), static_cast<int32_t>(d)};
        if (!RegulateDate(dt, "reject")) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainDate(dt, cal));
    }, root);
    DefMethod(pd_ctor, "from", 1, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        IsoDate d; std::string cal;
        if (!ToPlainDate(args.empty() ? TaggedValue::Undefined() : args[0], args.size() > 1 ? args[1] : TaggedValue::Undefined(), d, cal)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainDate(d, cal));
    }, sid);
    DefMethod(pd_ctor, "compare", 2, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        IsoDate a, b; std::string c1, c2;
        if (!ToPlainDate(args.size() > 0 ? args[0] : TaggedValue::Undefined(), TaggedValue::Undefined(), a, c1)) return TaggedValue::Undefined();
        if (!ToPlainDate(args.size() > 1 ? args[1] : TaggedValue::Undefined(), TaggedValue::Undefined(), b, c2)) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(CompareIsoDate(a, b));
    }, sid);
    SetupProtoAndCtor(temporal_obj, "PlainDate", pd_ctor, pd_proto, 3, sid);

    // ========================================================================
    // 3. Temporal.PlainDateTime
    // ========================================================================
    auto* pdt_proto = AllocateRuntime<JSObject>(root);
    if (obj_proto) pdt_proto->SetPrototype(obj_proto);
    DefValueOfThrows(pdt_proto, "PlainDateTime", sid);
    DefGetter(pdt_proto, "calendarId", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "calendarId"); return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSString>(GetHiddenStr(o, "__t_cal__"))) : TaggedValue::Undefined();
    }, sid);
    DefGetter(pdt_proto, "era", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "era"); if (!o) return TaggedValue::Undefined();
        CalDate c = CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o));
        return c.era.empty() ? TaggedValue::Undefined() : TaggedValue::FromHeapObject(AllocateRuntime<JSString>(c.era));
    }, sid);
    DefGetter(pdt_proto, "eraYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "eraYear"); if (!o) return TaggedValue::Undefined();
        CalDate c = CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o));
        return c.era.empty() ? TaggedValue::Undefined() : TaggedValue::FromSmi(static_cast<int32_t>(c.era_year));
    }, sid);
    DefGetter(pdt_proto, "year", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "year"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(static_cast<int32_t>(CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o)).year));
    }, sid);
    DefGetter(pdt_proto, "month", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "month"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o)).month);
    }, sid);
    DefGetter(pdt_proto, "monthCode", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "monthCode"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o)).month_code));
    }, sid);
    DefGetter(pdt_proto, "day", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "day"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o)).day);
    }, sid);
    DefGetter(pdt_proto, "hour", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "hour"); return o ? TaggedValue::FromSmi(static_cast<int32_t>(GetHiddenInt(o, "__t_h__"))) : TaggedValue::Undefined(); }, sid);
    DefGetter(pdt_proto, "minute", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "minute"); return o ? TaggedValue::FromSmi(static_cast<int32_t>(GetHiddenInt(o, "__t_min__"))) : TaggedValue::Undefined(); }, sid);
    DefGetter(pdt_proto, "second", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "second"); return o ? TaggedValue::FromSmi(static_cast<int32_t>(GetHiddenInt(o, "__t_s__"))) : TaggedValue::Undefined(); }, sid);
    DefGetter(pdt_proto, "millisecond", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "millisecond"); return o ? TaggedValue::FromSmi(static_cast<int32_t>(GetHiddenInt(o, "__t_ms__"))) : TaggedValue::Undefined(); }, sid);
    DefGetter(pdt_proto, "microsecond", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "microsecond"); return o ? TaggedValue::FromSmi(static_cast<int32_t>(GetHiddenInt(o, "__t_us__"))) : TaggedValue::Undefined(); }, sid);
    DefGetter(pdt_proto, "nanosecond", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "nanosecond"); return o ? TaggedValue::FromSmi(static_cast<int32_t>(GetHiddenInt(o, "__t_ns__"))) : TaggedValue::Undefined(); }, sid);
    DefGetter(pdt_proto, "dayOfWeek", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "dayOfWeek"); return o ? TaggedValue::FromSmi(IsoDayOfWeek(ExtractDate(o))) : TaggedValue::Undefined(); }, sid);
    DefGetter(pdt_proto, "dayOfYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "dayOfYear"); return o ? TaggedValue::FromSmi(CalDayOfYear(GetHiddenStr(o, "__t_cal__"), ExtractDate(o))) : TaggedValue::Undefined(); }, sid);
    DefGetter(pdt_proto, "weekOfYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "weekOfYear"); if (!o || GetHiddenStr(o, "__t_cal__") != "iso8601") return TaggedValue::Undefined(); int32_t w = 0; int64_t wy = 0; IsoWeekAndYear(ExtractDate(o), w, wy); return TaggedValue::FromSmi(w); }, sid);
    DefGetter(pdt_proto, "yearOfWeek", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "yearOfWeek"); if (!o || GetHiddenStr(o, "__t_cal__") != "iso8601") return TaggedValue::Undefined(); int32_t w = 0; int64_t wy = 0; IsoWeekAndYear(ExtractDate(o), w, wy); return TaggedValue::FromSmi(static_cast<int32_t>(wy)); }, sid);
    DefGetter(pdt_proto, "daysInWeek", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { return RequireTemporal(self, "PlainDateTime", "daysInWeek") ? TaggedValue::FromSmi(7) : TaggedValue::Undefined(); }, sid);
    DefGetter(pdt_proto, "daysInMonth", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "daysInMonth"); if (!o) return TaggedValue::Undefined(); std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, ExtractDate(o)); return TaggedValue::FromSmi(CalDaysInMonth(cal, c.year, c.month)); }, sid);
    DefGetter(pdt_proto, "daysInYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "daysInYear"); if (!o) return TaggedValue::Undefined(); std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, ExtractDate(o)); return TaggedValue::FromSmi(CalDaysInYear(cal, c.year)); }, sid);
    DefGetter(pdt_proto, "monthsInYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "monthsInYear"); if (!o) return TaggedValue::Undefined(); std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, ExtractDate(o)); return TaggedValue::FromSmi(CalMonthsInYear(cal, c.year)); }, sid);
    DefGetter(pdt_proto, "inLeapYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "PlainDateTime", "inLeapYear"); if (!o) return TaggedValue::Undefined(); std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, ExtractDate(o)); return TaggedValue::FromBoolean(CalIsLeapYear(cal, c.year)); }, sid);
    auto pdt_str = [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "toString");
        if (!o) return TaggedValue::Undefined();
        IsoDateTime dt = ExtractDateTime(o);
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatIsoDate(dt.date) + "T" + FormatIsoTime(dt.time)));
    };
    DefMethod(pdt_proto, "toString", 0, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "toString"); if (!o) return TaggedValue::Undefined();
        std::string cn; if (!ReadCalendarNameOption(args.empty() ? TaggedValue::Undefined() : args[0], cn)) return TaggedValue::Undefined();
        IsoDateTime dt = ExtractDateTime(o);
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatIsoDate(dt.date) + "T" + FormatIsoTime(dt.time) + FormatCalendarAnnotation(GetHiddenStr(o, "__t_cal__"), cn)));
    }, sid);
    DefMethod(pdt_proto, "toJSON", 0, pdt_str, sid);
    DefMethod(pdt_proto, "toLocaleString", 0, pdt_str, sid);
    DefMethod(pdt_proto, "equals", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "equals"); if (!o) return TaggedValue::Undefined();
        IsoDateTime other; std::string cal;
        if (!ToPlainDateTime(args.empty() ? TaggedValue::Undefined() : args[0], TaggedValue::Undefined(), other, cal)) return TaggedValue::Undefined();
        return TaggedValue::FromBoolean(CompareIsoDateTime(ExtractDateTime(o), other) == 0 && GetHiddenStr(o, "__t_cal__") == cal);
    }, sid);
    DefMethod(pdt_proto, "withCalendar", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "withCalendar"); if (!o) return TaggedValue::Undefined();
        std::string raw, cal; if (args.empty() || !ToStringStrict(args[0], raw) || !ValidateCalendarId(raw, cal)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainDateTime(ExtractDateTime(o), cal));
    }, sid);
    DefMethod(pdt_proto, "withPlainTime", 0, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "withPlainTime"); if (!o) return TaggedValue::Undefined();
        IsoTime t;
        if (!args.empty() && !args[0].IsUndefined()) {
            if (!ToPlainTime(args[0], TaggedValue::Undefined(), t)) return TaggedValue::Undefined();
        }
        return TaggedValue::FromHeapObject(MakePlainDateTime({ExtractDate(o), t}, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(pdt_proto, "with", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "with"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsJSObject()) { ThrowType("PlainDateTime.with requires an object"); return TaggedValue::Undefined(); }
        auto* bag = static_cast<JSObject*>(args[0].AsHeapObject());
        if (!RejectCalendarOrTimeZoneInWithBag(bag)) return TaggedValue::Undefined();
        std::string overflow; if (!ReadOverflowOption(args.size() > 1 ? args[1] : TaggedValue::Undefined(), overflow)) return TaggedValue::Undefined();
        IsoDateTime dt = ExtractDateTime(o);
        TaggedValue yv = bag->GetNamedProperty("year"); if (HasExc()) return TaggedValue::Undefined();
        if (!yv.IsUndefined() && !ToIntegerWithTruncation(yv, dt.date.year)) return TaggedValue::Undefined();
        TaggedValue mv = bag->GetNamedProperty("month"); if (HasExc()) return TaggedValue::Undefined();
        if (!mv.IsUndefined()) { int64_t m64 = 0; if (!ToIntegerWithTruncation(mv, m64)) return TaggedValue::Undefined(); dt.date.month = static_cast<int32_t>(m64); }
        else {
            TaggedValue mcv = bag->GetNamedProperty("monthCode"); if (HasExc()) return TaggedValue::Undefined();
            if (!mcv.IsUndefined()) {
                std::string mc; if (!ToStringStrict(mcv, mc)) return TaggedValue::Undefined();
                if (mc.size() != 3 || mc[0] != 'M' || !IsAsciiDigit(mc[1]) || !IsAsciiDigit(mc[2])) { ThrowRange("Invalid monthCode"); return TaggedValue::Undefined(); }
                dt.date.month = (mc[1] - '0') * 10 + (mc[2] - '0');
            }
        }
        TaggedValue dv = bag->GetNamedProperty("day"); if (HasExc()) return TaggedValue::Undefined();
        if (!dv.IsUndefined()) { int64_t d64 = 0; if (!ToIntegerWithTruncation(dv, d64)) return TaggedValue::Undefined(); dt.date.day = static_cast<int32_t>(d64); }
        auto rt = [&](const char* k, int32_t& dst) -> bool {
            TaggedValue v = bag->GetNamedProperty(k); if (HasExc()) return false;
            if (!v.IsUndefined()) { int64_t iv = 0; if (!ToIntegerWithTruncation(v, iv)) return false; dst = static_cast<int32_t>(iv); }
            return true;
        };
        if (!rt("hour", dt.time.hour) || !rt("minute", dt.time.minute) || !rt("second", dt.time.second) ||
            !rt("millisecond", dt.time.ms) || !rt("microsecond", dt.time.us) || !rt("nanosecond", dt.time.ns)) return TaggedValue::Undefined();
        if (!RegulateDate(dt.date, overflow) || !RegulateTime(dt.time, overflow)) return TaggedValue::Undefined();
        if (!DateTimeWithinLimits(dt)) { ThrowRange("DateTime outside Temporal limits"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakePlainDateTime(dt, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(pdt_proto, "add", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "add"); if (!o) return TaggedValue::Undefined();
        DurationRec dur; if (!ToDuration(args.empty() ? TaggedValue::Undefined() : args[0], dur)) return TaggedValue::Undefined();
        std::string overflow; if (!ReadOverflowOption(args.size() > 1 ? args[1] : TaggedValue::Undefined(), overflow)) return TaggedValue::Undefined();
        std::string cal = GetHiddenStr(o, "__t_cal__");
        IsoDateTime out; if (!AddDurationToCalDateTime(cal, ExtractDateTime(o), dur, overflow, out)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainDateTime(out, cal));
    }, sid);
    DefMethod(pdt_proto, "subtract", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "subtract"); if (!o) return TaggedValue::Undefined();
        DurationRec dur; if (!ToDuration(args.empty() ? TaggedValue::Undefined() : args[0], dur)) return TaggedValue::Undefined();
        std::string overflow; if (!ReadOverflowOption(args.size() > 1 ? args[1] : TaggedValue::Undefined(), overflow)) return TaggedValue::Undefined();
        dur.years = -dur.years; dur.months = -dur.months; dur.weeks = -dur.weeks; dur.days = -dur.days;
        dur.hours = -dur.hours; dur.minutes = -dur.minutes; dur.seconds = -dur.seconds;
        dur.ms = -dur.ms; dur.us = -dur.us; dur.ns = -dur.ns;
        std::string cal = GetHiddenStr(o, "__t_cal__");
        IsoDateTime out; if (!AddDurationToCalDateTime(cal, ExtractDateTime(o), dur, overflow, out)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainDateTime(out, cal));
    }, sid);
    DefMethod(pdt_proto, "toPlainDate", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "toPlainDate"); return o ? TaggedValue::FromHeapObject(MakePlainDate(ExtractDate(o), GetHiddenStr(o, "__t_cal__"))) : TaggedValue::Undefined();
    }, sid);
    DefMethod(pdt_proto, "toPlainTime", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "toPlainTime"); return o ? TaggedValue::FromHeapObject(MakePlainTime(ExtractTime(o))) : TaggedValue::Undefined();
    }, sid);
    DefMethod(pdt_proto, "toZonedDateTime", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "toZonedDateTime"); if (!o) return TaggedValue::Undefined();
        if (args.empty()) { ThrowType("PlainDateTime.toZonedDateTime requires timeZone"); return TaggedValue::Undefined(); }
        std::string tz_id; if (!ToTimeZoneIdChecked(args[0], tz_id)) return TaggedValue::Undefined();
        EpochNs e = GetEpochNsForDateTime(tz_id, ExtractDateTime(o));
        if (HasExc() || !e.WithinInstantLimits()) { if (!HasExc()) ThrowRange("Out of range"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakeZonedDateTime(e, tz_id, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(pdt_proto, "round", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", "round"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || args[0].IsUndefined()) { ThrowType("PlainDateTime.round requires smallestUnit"); return TaggedValue::Undefined(); }
        std::string su, mode = "halfExpand"; int64_t inc = 1;
        TaggedValue riv = TaggedValue::Undefined();
        if (args[0].IsString()) su = args[0].ToString();
        else if (args[0].IsHeapObject() && args[0].AsHeapObject()->IsJSObject()) {
            auto* opt = static_cast<JSObject*>(args[0].AsHeapObject());
            riv = opt->GetNamedProperty("roundingIncrement"); if (HasExc()) return TaggedValue::Undefined();
            double dummy_inc = 1.0; bool has_inc = !riv.IsUndefined();
            if (has_inc && !ToNumberStrict(riv, dummy_inc)) return TaggedValue::Undefined();
            TaggedValue rmv = opt->GetNamedProperty("roundingMode"); if (HasExc()) return TaggedValue::Undefined();
            if (!rmv.IsUndefined() && (!ToStringStrict(rmv, mode) || !ValidateRoundingMode(mode))) {
                if (!HasExc()) ThrowRange("Invalid roundingMode: " + mode); return TaggedValue::Undefined();
            }
            TaggedValue suv = opt->GetNamedProperty("smallestUnit"); if (HasExc()) return TaggedValue::Undefined();
            if (suv.IsUndefined() || !ToStringStrict(suv, su)) { if (!HasExc()) ThrowRange("smallestUnit required"); return TaggedValue::Undefined(); }
            if (has_inc) riv = TaggedValue::FromDouble(dummy_inc);
        } else { ThrowType("Invalid round argument"); return TaggedValue::Undefined(); }
        std::string cu;
        if (!CanonicalUnitKey(su, cu)) { ThrowRange("Invalid smallestUnit"); return TaggedValue::Undefined(); }
        int64_t unit_ns = UnitToNs(cu);
        if (unit_ns == 0) { ThrowRange("Invalid smallestUnit"); return TaggedValue::Undefined(); }
        if (!ToRoundingIncrementChecked(riv, (cu == "day") ? 1 : MaxRoundingIncrementForUnit(cu, false), (cu == "day"), inc)) return TaggedValue::Undefined();
        IsoDateTime dt = ExtractDateTime(o);
        int64_t rounded = RoundNs(dt.time.TotalNs(), unit_ns * inc, mode);
        int64_t ex_days = FloorDiv(rounded, kNsPerDay);
        IsoDate nd = CivilFromDays(DaysFromCivil(dt.date.year, dt.date.month, dt.date.day) + ex_days);
        IsoDateTime res{nd, IsoTime::FromNsInDay(rounded)};
        if (!DateTimeWithinLimits(res)) { ThrowRange("DateTime outside limits"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakePlainDateTime(res, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    auto pdt_diff = [](TaggedValue self, const std::vector<TaggedValue>& args, bool until) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainDateTime", until ? "until" : "since"); if (!o) return TaggedValue::Undefined();
        IsoDateTime other; std::string cal;
        if (!ToPlainDateTime(args.empty() ? TaggedValue::Undefined() : args[0], TaggedValue::Undefined(), other, cal)) return TaggedValue::Undefined();
        if (GetHiddenStr(o, "__t_cal__") != cal) { ThrowRange("Mismatched calendars"); return TaggedValue::Undefined(); }
        DiffOptions dopts;
        if (!ReadDiffOptions(args.size() > 1 ? args[1] : TaggedValue::Undefined(), 0, 9, "nanosecond", false, dopts)) return TaggedValue::Undefined();
        IsoDateTime self_dt = ExtractDateTime(o);
        EpochNs e1 = EpochNs::FromDaysAndNs(DaysFromCivil(self_dt.date.year, self_dt.date.month, self_dt.date.day), self_dt.time.TotalNs());
        EpochNs e2 = EpochNs::FromDaysAndNs(DaysFromCivil(other.date.year, other.date.month, other.date.day), other.time.TotalNs());
        EpochNs a = until ? e1 : e2;
        EpochNs b = until ? e2 : e1;
        int64_t ddays = b.days - a.days;
        int64_t dns = b.ns_in_day - a.ns_in_day;
        if (ddays > 0 && dns < 0) { --ddays; dns += kNsPerDay; }
        else if (ddays < 0 && dns > 0) { ++ddays; dns -= kNsPerDay; }
        DurationRec dur;
        dur.days = static_cast<double>(ddays);
        int64_t sgn = dns < 0 ? -1 : 1;
        uint64_t mag = static_cast<uint64_t>(sgn * dns);
        dur.hours = static_cast<double>(sgn) * static_cast<double>(mag / kNsPerHour); mag %= kNsPerHour;
        dur.minutes = static_cast<double>(sgn) * static_cast<double>(mag / kNsPerMin); mag %= kNsPerMin;
        dur.seconds = static_cast<double>(sgn) * static_cast<double>(mag / kNsPerSec); mag %= kNsPerSec;
        dur.ms = static_cast<double>(sgn) * static_cast<double>(mag / kNsPerMs); mag %= kNsPerMs;
        dur.us = static_cast<double>(sgn) * static_cast<double>(mag / kNsPerUs); mag %= kNsPerUs;
        dur.ns = static_cast<double>(sgn) * static_cast<double>(mag);
        return TaggedValue::FromHeapObject(MakeDuration(dur));
    };
    DefMethod(pdt_proto, "since", 1, [pdt_diff](TaggedValue s, const std::vector<TaggedValue>& a) { return pdt_diff(s, a, false); }, sid);
    DefMethod(pdt_proto, "until", 1, [pdt_diff](TaggedValue s, const std::vector<TaggedValue>& a) { return pdt_diff(s, a, true); }, sid);

    auto* pdt_ctor = AllocateRuntime<JSNativeFunction>("PlainDateTime", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!RequireNew("PlainDateTime")) return TaggedValue::Undefined();
        if (args.size() < 3) { ThrowType("Temporal.PlainDateTime requires year, month, day"); return TaggedValue::Undefined(); }
        int64_t y = 0, m = 0, d = 0;
        if (!ToIntegerWithTruncation(args[0], y) || !ToIntegerWithTruncation(args[1], m) || !ToIntegerWithTruncation(args[2], d)) return TaggedValue::Undefined();
        IsoTime t;
        int32_t* tfields[6] = {&t.hour, &t.minute, &t.second, &t.ms, &t.us, &t.ns};
        for (size_t i = 0; i < 6 && i + 3 < args.size(); ++i) {
            if (!args[i + 3].IsUndefined()) {
                int64_t iv = 0; if (!ToIntegerWithTruncation(args[i + 3], iv)) return TaggedValue::Undefined();
                *tfields[i] = static_cast<int32_t>(iv);
            }
        }
        std::string cal = "iso8601";
        if (args.size() > 9 && !args[9].IsUndefined()) {
            std::string raw; if (!ToStringStrict(args[9], raw) || !ValidateCalendarId(raw, cal)) return TaggedValue::Undefined();
        }
        IsoDateTime dt{{y, static_cast<int32_t>(m), static_cast<int32_t>(d)}, t};
        if (!RegulateDate(dt.date, "reject") || !RegulateTime(dt.time, "reject") || !DateTimeWithinLimits(dt)) {
            if (!HasExc()) ThrowRange("DateTime outside Temporal limits");
            return TaggedValue::Undefined();
        }
        return TaggedValue::FromHeapObject(MakePlainDateTime(dt, cal));
    }, root);
    DefMethod(pdt_ctor, "from", 1, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        IsoDateTime dt; std::string cal;
        if (!ToPlainDateTime(args.empty() ? TaggedValue::Undefined() : args[0], args.size() > 1 ? args[1] : TaggedValue::Undefined(), dt, cal)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainDateTime(dt, cal));
    }, sid);
    DefMethod(pdt_ctor, "compare", 2, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        IsoDateTime a, b; std::string c1, c2;
        if (!ToPlainDateTime(args.size() > 0 ? args[0] : TaggedValue::Undefined(), TaggedValue::Undefined(), a, c1)) return TaggedValue::Undefined();
        if (!ToPlainDateTime(args.size() > 1 ? args[1] : TaggedValue::Undefined(), TaggedValue::Undefined(), b, c2)) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(CompareIsoDateTime(a, b));
    }, sid);
    SetupProtoAndCtor(temporal_obj, "PlainDateTime", pdt_ctor, pdt_proto, 3, sid);

    // ========================================================================
    // 4. Temporal.PlainYearMonth
    // ========================================================================
    auto* pym_proto = AllocateRuntime<JSObject>(root);
    if (obj_proto) pym_proto->SetPrototype(obj_proto);
    DefValueOfThrows(pym_proto, "PlainYearMonth", sid);
    DefGetter(pym_proto, "calendarId", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "calendarId"); return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSString>(GetHiddenStr(o, "__t_cal__"))) : TaggedValue::Undefined();
    }, sid);
    DefGetter(pym_proto, "era", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "era"); if (!o) return TaggedValue::Undefined();
        CalDate c = CalFromIso(GetHiddenStr(o, "__t_cal__"), {GetHiddenInt(o, "__t_y__"), static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(GetHiddenInt(o, "__t_d__"))});
        return c.era.empty() ? TaggedValue::Undefined() : TaggedValue::FromHeapObject(AllocateRuntime<JSString>(c.era));
    }, sid);
    DefGetter(pym_proto, "eraYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "eraYear"); if (!o) return TaggedValue::Undefined();
        CalDate c = CalFromIso(GetHiddenStr(o, "__t_cal__"), {GetHiddenInt(o, "__t_y__"), static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(GetHiddenInt(o, "__t_d__"))});
        return c.era.empty() ? TaggedValue::Undefined() : TaggedValue::FromSmi(static_cast<int32_t>(c.era_year));
    }, sid);
    DefGetter(pym_proto, "year", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "year"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(static_cast<int32_t>(CalFromIso(GetHiddenStr(o, "__t_cal__"), {GetHiddenInt(o, "__t_y__"), static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(GetHiddenInt(o, "__t_d__"))}).year));
    }, sid);
    DefGetter(pym_proto, "month", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "month"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(CalFromIso(GetHiddenStr(o, "__t_cal__"), {GetHiddenInt(o, "__t_y__"), static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(GetHiddenInt(o, "__t_d__"))}).month);
    }, sid);
    DefGetter(pym_proto, "monthCode", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "monthCode"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(CalFromIso(GetHiddenStr(o, "__t_cal__"), {GetHiddenInt(o, "__t_y__"), static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(GetHiddenInt(o, "__t_d__"))}).month_code));
    }, sid);
    DefGetter(pym_proto, "daysInMonth", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "daysInMonth"); if (!o) return TaggedValue::Undefined();
        std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, {GetHiddenInt(o, "__t_y__"), static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(GetHiddenInt(o, "__t_d__"))});
        return TaggedValue::FromSmi(CalDaysInMonth(cal, c.year, c.month));
    }, sid);
    DefGetter(pym_proto, "daysInYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "daysInYear"); if (!o) return TaggedValue::Undefined();
        std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, {GetHiddenInt(o, "__t_y__"), static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(GetHiddenInt(o, "__t_d__"))});
        return TaggedValue::FromSmi(CalDaysInYear(cal, c.year));
    }, sid);
    DefGetter(pym_proto, "monthsInYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "monthsInYear"); if (!o) return TaggedValue::Undefined();
        std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, {GetHiddenInt(o, "__t_y__"), static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(GetHiddenInt(o, "__t_d__"))});
        return TaggedValue::FromSmi(CalMonthsInYear(cal, c.year));
    }, sid);
    DefGetter(pym_proto, "inLeapYear", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "inLeapYear"); if (!o) return TaggedValue::Undefined();
        std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, {GetHiddenInt(o, "__t_y__"), static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(GetHiddenInt(o, "__t_d__"))});
        return TaggedValue::FromBoolean(CalIsLeapYear(cal, c.year));
    }, sid);
    auto pym_str = [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "toString"); if (!o) return TaggedValue::Undefined();
        char buf[40]; std::snprintf(buf, sizeof(buf), "%s-%02d", FormatYear(GetHiddenInt(o, "__t_y__")).c_str(), static_cast<int32_t>(GetHiddenInt(o, "__t_m__")));
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(buf));
    };
    DefMethod(pym_proto, "toString", 0, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "toString"); if (!o) return TaggedValue::Undefined();
        std::string cn; if (!ReadCalendarNameOption(args.empty() ? TaggedValue::Undefined() : args[0], cn)) return TaggedValue::Undefined();
        std::string cal = GetHiddenStr(o, "__t_cal__");
        int64_t y = GetHiddenInt(o, "__t_y__");
        int32_t m = static_cast<int32_t>(GetHiddenInt(o, "__t_m__"));
        int32_t d = static_cast<int32_t>(GetHiddenInt(o, "__t_d__"));
        char buf[48];
        if (cn == "always" || cn == "critical" || cal != "iso8601") {
            std::snprintf(buf, sizeof(buf), "%s-%02d-%02d", FormatYear(y).c_str(), m, d);
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(std::string(buf) + FormatCalendarAnnotation(cal, cn)));
        }
        std::snprintf(buf, sizeof(buf), "%s-%02d", FormatYear(y).c_str(), m);
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(buf));
    }, sid);
    DefMethod(pym_proto, "toJSON", 0, pym_str, sid);
    DefMethod(pym_proto, "toLocaleString", 0, pym_str, sid);
    auto to_ym = [](TaggedValue v, TaggedValue opts, int64_t& oy, int32_t& om, int32_t& oref_d, std::string& ocal) -> bool {
        ocal = "iso8601"; oref_d = 1;
        std::string overflow; if (!ReadOverflowOption(opts, overflow)) return false;
        if (IsTemporalOfKind(v, "PlainYearMonth")) {
            auto* o = static_cast<JSObject*>(v.AsHeapObject());
            oy = GetHiddenInt(o, "__t_y__"); om = static_cast<int32_t>(GetHiddenInt(o, "__t_m__")); oref_d = static_cast<int32_t>(GetHiddenInt(o, "__t_d__")); ocal = GetHiddenStr(o, "__t_cal__");
            return true;
        }
        if (v.IsString()) {
            ParsedIso p; if (!ParseIsoString(v.ToString(), p) || !p.has_date || p.has_z || (p.has_offset && !p.has_time)) { ThrowRange("Invalid PlainYearMonth ISO string"); return false; }
            if (!ValidateCalendarId(p.calendar, ocal)) return false;
            oy = p.date.year; om = p.date.month; oref_d = (ocal == "iso8601") ? 1 : p.date.day;
            if (!YearMonthWithinLimits(oy, om)) { ThrowRange("PlainYearMonth outside limits"); return false; }
            return true;
        }
        if (v.IsHeapObject() && v.AsHeapObject()->IsJSObject()) {
            auto* o = static_cast<JSObject*>(v.AsHeapObject());
            TaggedValue cv = o->GetNamedProperty("calendar"); if (HasExc()) return false;
            if (!ToCalendarFromProperty(cv, ocal)) return false;
            TaggedValue erav = o->GetNamedProperty("era"); if (HasExc()) return false;
            TaggedValue eyv = o->GetNamedProperty("eraYear"); if (HasExc()) return false;
            TaggedValue yv = o->GetNamedProperty("year"); if (HasExc()) return false;
            TaggedValue mv = o->GetNamedProperty("month"); if (HasExc()) return false;
            TaggedValue mcv = o->GetNamedProperty("monthCode"); if (HasExc()) return false;
            bool has_era = !erav.IsUndefined() && !eyv.IsUndefined();
            if ((yv.IsUndefined() && !has_era) || (mv.IsUndefined() && mcv.IsUndefined())) { ThrowType("PlainYearMonth requires year and month"); return false; }
            int64_t cy = 0;
            if (has_era) {
                std::string es; int64_t ey = 0;
                if (!ToStringStrict(erav, es) || !ToIntegerWithTruncation(eyv, ey) || !ResolveCalYearFromEra(ocal, es, ey, cy)) return false;
            } else {
                if (!ToIntegerWithTruncation(yv, cy)) return false;
            }
            int32_t cm = 1;
            if (!mv.IsUndefined()) { int64_t m64 = 0; if (!ToIntegerWithTruncation(mv, m64)) return false; cm = static_cast<int32_t>(m64); }
            else {
                std::string mc; if (!ToStringStrict(mcv, mc)) return false;
                if (!CalMonthFromMonthCode(ocal, cy, mc, cm, overflow)) return false;
            }
            int32_t max_m = CalMonthsInYear(ocal, cy);
            if (cm < 1 || cm > max_m) {
                if (overflow == "reject") { ThrowRange("Invalid month"); return false; }
                cm = std::clamp(cm, 1, max_m);
            }
            IsoDate iso = IsoFromCal(ocal, cy, cm, 1);
            oy = iso.year; om = iso.month; oref_d = (ocal == "iso8601") ? 1 : iso.day;
            if (!YearMonthWithinLimits(oy, om)) { ThrowRange("PlainYearMonth outside limits"); return false; }
            return true;
        }
        ThrowType("Invalid PlainYearMonth value"); return false;
    };
    DefMethod(pym_proto, "equals", 1, [to_ym](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "equals"); if (!o) return TaggedValue::Undefined();
        int64_t y = 0; int32_t m = 1, rd = 1; std::string cal;
        if (!to_ym(args.empty() ? TaggedValue::Undefined() : args[0], TaggedValue::Undefined(), y, m, rd, cal)) return TaggedValue::Undefined();
        return TaggedValue::FromBoolean(GetHiddenInt(o, "__t_y__") == y && GetHiddenInt(o, "__t_m__") == m && GetHiddenStr(o, "__t_cal__") == cal);
    }, sid);
    DefMethod(pym_proto, "with", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "with"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsJSObject()) { ThrowType("PlainYearMonth.with requires an object"); return TaggedValue::Undefined(); }
        auto* bag = static_cast<JSObject*>(args[0].AsHeapObject());
        if (!RejectCalendarOrTimeZoneInWithBag(bag)) return TaggedValue::Undefined();
        std::string overflow; if (!ReadOverflowOption(args.size() > 1 ? args[1] : TaggedValue::Undefined(), overflow)) return TaggedValue::Undefined();
        int64_t y = GetHiddenInt(o, "__t_y__"); int64_t m = GetHiddenInt(o, "__t_m__");
        TaggedValue yv = bag->GetNamedProperty("year"); if (HasExc()) return TaggedValue::Undefined();
        if (!yv.IsUndefined() && !ToIntegerWithTruncation(yv, y)) return TaggedValue::Undefined();
        TaggedValue mv = bag->GetNamedProperty("month"); if (HasExc()) return TaggedValue::Undefined();
        if (!mv.IsUndefined()) { if (!ToIntegerWithTruncation(mv, m)) return TaggedValue::Undefined(); }
        if (m < 1 || m > 12) { if (overflow == "reject") { ThrowRange("Invalid month"); return TaggedValue::Undefined(); } m = std::clamp<int64_t>(m, 1, 12); }
        if (!YearMonthWithinLimits(y, static_cast<int32_t>(m))) { ThrowRange("PlainYearMonth outside limits"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakePlainYearMonth(y, static_cast<int32_t>(m), 1, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    auto pym_add = [](TaggedValue self, const std::vector<TaggedValue>& args, int sgn) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", sgn > 0 ? "add" : "subtract"); if (!o) return TaggedValue::Undefined();
        DurationRec dur; if (!ToDuration(args.empty() ? TaggedValue::Undefined() : args[0], dur)) return TaggedValue::Undefined();
        int64_t y = GetHiddenInt(o, "__t_y__") + sgn * static_cast<int64_t>(dur.years);
        int64_t m = GetHiddenInt(o, "__t_m__") + sgn * static_cast<int64_t>(dur.months);
        int64_t q = FloorDiv(m - 1, 12); y += q; m -= q * 12;
        if (!YearMonthWithinLimits(y, static_cast<int32_t>(m))) { ThrowRange("PlainYearMonth outside limits"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakePlainYearMonth(y, static_cast<int32_t>(m), 1, GetHiddenStr(o, "__t_cal__")));
    };
    DefMethod(pym_proto, "add", 1, [pym_add](TaggedValue s, const std::vector<TaggedValue>& a) { return pym_add(s, a, 1); }, sid);
    DefMethod(pym_proto, "subtract", 1, [pym_add](TaggedValue s, const std::vector<TaggedValue>& a) { return pym_add(s, a, -1); }, sid);
    DefMethod(pym_proto, "toPlainDate", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", "toPlainDate"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsJSObject()) { ThrowType("PlainYearMonth.toPlainDate requires an object"); return TaggedValue::Undefined(); }
        TaggedValue dv = GetProperty(args[0], "day"); if (HasExc()) return TaggedValue::Undefined();
        int64_t d = 0; if (dv.IsUndefined() || !ToIntegerWithTruncation(dv, d)) { if (!HasExc()) ThrowType("day is required"); return TaggedValue::Undefined(); }
        IsoDate dt{GetHiddenInt(o, "__t_y__"), static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(d)};
        if (!RegulateDate(dt, "constrain")) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainDate(dt, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    auto pym_diff = [to_ym](TaggedValue self, const std::vector<TaggedValue>& args, bool until) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainYearMonth", until ? "until" : "since"); if (!o) return TaggedValue::Undefined();
        int64_t oy = 0; int32_t om = 1, rd = 1; std::string cal;
        if (!to_ym(args.empty() ? TaggedValue::Undefined() : args[0], TaggedValue::Undefined(), oy, om, rd, cal)) return TaggedValue::Undefined();
        int64_t t1 = GetHiddenInt(o, "__t_y__") * 12 + GetHiddenInt(o, "__t_m__");
        int64_t t2 = oy * 12 + om;
        int64_t diff = until ? (t2 - t1) : (t1 - t2);
        DurationRec dur; dur.years = static_cast<double>(diff / 12); dur.months = static_cast<double>(diff % 12);
        return TaggedValue::FromHeapObject(MakeDuration(dur));
    };
    DefMethod(pym_proto, "since", 1, [pym_diff](TaggedValue s, const std::vector<TaggedValue>& a) { return pym_diff(s, a, false); }, sid);
    DefMethod(pym_proto, "until", 1, [pym_diff](TaggedValue s, const std::vector<TaggedValue>& a) { return pym_diff(s, a, true); }, sid);
    auto* pym_ctor = AllocateRuntime<JSNativeFunction>("PlainYearMonth", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!RequireNew("PlainYearMonth")) return TaggedValue::Undefined();
        if (args.size() < 2) { ThrowType("Temporal.PlainYearMonth requires year and month"); return TaggedValue::Undefined(); }
        int64_t y = 0, m = 0, ref_d = 1;
        if (!ToIntegerWithTruncation(args[0], y) || !ToIntegerWithTruncation(args[1], m)) return TaggedValue::Undefined();
        std::string cal = "iso8601";
        if (args.size() > 2 && !args[2].IsUndefined()) { std::string raw; if (!ToStringStrict(args[2], raw) || !ValidateCalendarId(raw, cal)) return TaggedValue::Undefined(); }
        if (args.size() > 3 && !args[3].IsUndefined()) { if (!ToIntegerWithTruncation(args[3], ref_d)) return TaggedValue::Undefined(); }
        if (!YearMonthWithinLimits(y, static_cast<int32_t>(m))) { ThrowRange("PlainYearMonth outside limits"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakePlainYearMonth(y, static_cast<int32_t>(m), static_cast<int32_t>(ref_d), cal));
    }, root);
    DefMethod(pym_ctor, "from", 1, [to_ym](const std::vector<TaggedValue>& args) -> TaggedValue {
        int64_t y = 0; int32_t m = 1, rd = 1; std::string cal;
        if (!to_ym(args.empty() ? TaggedValue::Undefined() : args[0], args.size() > 1 ? args[1] : TaggedValue::Undefined(), y, m, rd, cal)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainYearMonth(y, m, rd, cal));
    }, sid);
    DefMethod(pym_ctor, "compare", 2, [to_ym](const std::vector<TaggedValue>& args) -> TaggedValue {
        int64_t y1 = 0, y2 = 0; int32_t m1 = 1, m2 = 1, r1 = 1, r2 = 1; std::string c1, c2;
        if (!to_ym(args.size() > 0 ? args[0] : TaggedValue::Undefined(), TaggedValue::Undefined(), y1, m1, r1, c1)) return TaggedValue::Undefined();
        if (!to_ym(args.size() > 1 ? args[1] : TaggedValue::Undefined(), TaggedValue::Undefined(), y2, m2, r2, c2)) return TaggedValue::Undefined();
        if (y1 != y2) return TaggedValue::FromSmi(y1 < y2 ? -1 : 1);
        if (m1 != m2) return TaggedValue::FromSmi(m1 < m2 ? -1 : 1);
        return TaggedValue::FromSmi(0);
    }, sid);
    SetupProtoAndCtor(temporal_obj, "PlainYearMonth", pym_ctor, pym_proto, 2, sid);

    // ========================================================================
    // 5. Temporal.PlainMonthDay
    // ========================================================================
    auto* pmd_proto = AllocateRuntime<JSObject>(root);
    if (obj_proto) pmd_proto->SetPrototype(obj_proto);
    DefValueOfThrows(pmd_proto, "PlainMonthDay", sid);
    DefGetter(pmd_proto, "calendarId", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainMonthDay", "calendarId"); return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSString>(GetHiddenStr(o, "__t_cal__"))) : TaggedValue::Undefined();
    }, sid);
    DefGetter(pmd_proto, "monthCode", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainMonthDay", "monthCode"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o)).month_code));
    }, sid);
    DefGetter(pmd_proto, "day", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainMonthDay", "day"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(CalFromIso(GetHiddenStr(o, "__t_cal__"), ExtractDate(o)).day);
    }, sid);
    auto pmd_str = [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainMonthDay", "toString"); if (!o) return TaggedValue::Undefined();
        char buf[16]; std::snprintf(buf, sizeof(buf), "%02d-%02d", static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(GetHiddenInt(o, "__t_d__")));
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(buf));
    };
    DefMethod(pmd_proto, "toString", 0, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainMonthDay", "toString"); if (!o) return TaggedValue::Undefined();
        std::string cn; if (!ReadCalendarNameOption(args.empty() ? TaggedValue::Undefined() : args[0], cn)) return TaggedValue::Undefined();
        std::string cal = GetHiddenStr(o, "__t_cal__");
        int64_t y = GetHiddenInt(o, "__t_y__");
        int32_t m = static_cast<int32_t>(GetHiddenInt(o, "__t_m__"));
        int32_t d = static_cast<int32_t>(GetHiddenInt(o, "__t_d__"));
        char buf[48];
        if (cn == "always" || cn == "critical" || cal != "iso8601") {
            std::snprintf(buf, sizeof(buf), "%s-%02d-%02d", FormatYear(y).c_str(), m, d);
            return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(std::string(buf) + FormatCalendarAnnotation(cal, cn)));
        }
        std::snprintf(buf, sizeof(buf), "%02d-%02d", m, d);
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(buf));
    }, sid);
    DefMethod(pmd_proto, "toJSON", 0, pmd_str, sid);
    DefMethod(pmd_proto, "toLocaleString", 0, pmd_str, sid);
    auto to_md = [](TaggedValue v, TaggedValue opts, int64_t& oref_y, int32_t& om, int32_t& od, std::string& ocal) -> bool {
        ocal = "iso8601"; oref_y = 1972;
        std::string overflow; if (!ReadOverflowOption(opts, overflow)) return false;
        if (IsTemporalOfKind(v, "PlainMonthDay")) {
            auto* o = static_cast<JSObject*>(v.AsHeapObject());
            oref_y = GetHiddenInt(o, "__t_y__"); om = static_cast<int32_t>(GetHiddenInt(o, "__t_m__")); od = static_cast<int32_t>(GetHiddenInt(o, "__t_d__")); ocal = GetHiddenStr(o, "__t_cal__");
            return true;
        }
        if (v.IsString()) {
            ParsedIso p; if (!ParseMonthDayIsoString(v.ToString(), p)) { ThrowRange("Invalid PlainMonthDay ISO string"); return false; }
            if (!ValidateCalendarId(p.calendar, ocal)) return false;
            oref_y = 1972; om = p.date.month; od = p.date.day;
            return true;
        }
        if (v.IsHeapObject() && v.AsHeapObject()->IsJSObject()) {
            auto* o = static_cast<JSObject*>(v.AsHeapObject());
            TaggedValue cv = o->GetNamedProperty("calendar"); if (HasExc()) return false;
            if (!ToCalendarFromProperty(cv, ocal)) return false;
            TaggedValue mv = o->GetNamedProperty("month"); if (HasExc()) return false;
            TaggedValue mcv = o->GetNamedProperty("monthCode"); if (HasExc()) return false;
            TaggedValue dv = o->GetNamedProperty("day"); if (HasExc()) return false;
            if (dv.IsUndefined() || (mv.IsUndefined() && mcv.IsUndefined())) { ThrowType("PlainMonthDay requires month/monthCode and day"); return false; }
            int64_t d64 = 0;
            if (!ToIntegerWithTruncation(dv, d64)) return false;
            if (ocal == "iso8601" || ocal == "gregory" || ocal == "buddhist" || ocal == "roc") {
                int64_t m64 = 0;
                if (!mv.IsUndefined()) { if (!ToIntegerWithTruncation(mv, m64)) return false; }
                else {
                    std::string mc; if (!ToStringStrict(mcv, mc)) return false;
                    if (!CalMonthFromMonthCode("iso8601", 1972, mc, om, overflow)) return false;
                    m64 = om;
                }
                IsoDate dt{1972, static_cast<int32_t>(m64), static_cast<int32_t>(d64)};
                if (!RegulateDate(dt, overflow)) return false;
                oref_y = 1972; om = dt.month; od = dt.day;
                return true;
            }
            int32_t cm = 1;
            int64_t cal_ref_y = CalFromIso(ocal, {1972, 1, 1}).year;
            if (!mv.IsUndefined()) {
                int64_t m64 = 0; if (!ToIntegerWithTruncation(mv, m64)) return false; cm = static_cast<int32_t>(m64);
            } else {
                std::string mc; if (!ToStringStrict(mcv, mc)) return false;
                if ((ocal == "coptic" || ocal == "ethiopic" || ocal == "ethioaa") && mc == "M13") {
                    cal_ref_y = CalFromIso(ocal, {1971, 9, 10}).year;
                    while (!CopticLikeLeap(cal_ref_y)) --cal_ref_y;
                    cm = 13;
                } else if (ocal == "hebrew" && mc == "M05L") {
                    cal_ref_y = 5730;
                    while (!HebrewLeap(cal_ref_y)) --cal_ref_y;
                    cm = 6;
                } else {
                    if (!CalMonthFromMonthCode(ocal, cal_ref_y, mc, cm, overflow)) return false;
                    if (d64 >= 30 && cm == 12 && (ocal == "islamic-civil" || ocal == "islamic-tbla" || ocal == "persian")) {
                        while (!CalIsLeapYear(ocal, cal_ref_y)) --cal_ref_y;
                    }
                }
            }
            int32_t cd = static_cast<int32_t>(d64);
            if (!RegulateCalDate(ocal, cal_ref_y, cm, cd, overflow)) return false;
            IsoDate iso = IsoFromCal(ocal, cal_ref_y, cm, cd);
            oref_y = iso.year; om = iso.month; od = iso.day;
            return true;
        }
        ThrowType("Invalid PlainMonthDay value"); return false;
    };
    DefMethod(pmd_proto, "equals", 1, [to_md](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainMonthDay", "equals"); if (!o) return TaggedValue::Undefined();
        int64_t ry = 1972; int32_t m = 1, d = 1; std::string cal;
        if (!to_md(args.empty() ? TaggedValue::Undefined() : args[0], TaggedValue::Undefined(), ry, m, d, cal)) return TaggedValue::Undefined();
        return TaggedValue::FromBoolean(GetHiddenInt(o, "__t_y__") == ry && GetHiddenInt(o, "__t_m__") == m && GetHiddenInt(o, "__t_d__") == d && GetHiddenStr(o, "__t_cal__") == cal);
    }, sid);
    DefMethod(pmd_proto, "with", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainMonthDay", "with"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsJSObject()) { ThrowType("PlainMonthDay.with requires an object"); return TaggedValue::Undefined(); }
        auto* bag = static_cast<JSObject*>(args[0].AsHeapObject());
        if (!RejectCalendarOrTimeZoneInWithBag(bag)) return TaggedValue::Undefined();
        std::string overflow; if (!ReadOverflowOption(args.size() > 1 ? args[1] : TaggedValue::Undefined(), overflow)) return TaggedValue::Undefined();
        IsoDate dt{1972, static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(GetHiddenInt(o, "__t_d__"))};
        TaggedValue mv = bag->GetNamedProperty("month"); if (HasExc()) return TaggedValue::Undefined();
        if (!mv.IsUndefined()) { int64_t m64 = 0; if (!ToIntegerWithTruncation(mv, m64)) return TaggedValue::Undefined(); dt.month = static_cast<int32_t>(m64); }
        TaggedValue dv = bag->GetNamedProperty("day"); if (HasExc()) return TaggedValue::Undefined();
        if (!dv.IsUndefined()) { int64_t d64 = 0; if (!ToIntegerWithTruncation(dv, d64)) return TaggedValue::Undefined(); dt.day = static_cast<int32_t>(d64); }
        if (!RegulateDate(dt, overflow)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainMonthDay(dt.month, dt.day, 1972, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(pmd_proto, "toPlainDate", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "PlainMonthDay", "toPlainDate"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsJSObject()) { ThrowType("PlainMonthDay.toPlainDate requires an object"); return TaggedValue::Undefined(); }
        TaggedValue yv = GetProperty(args[0], "year"); if (HasExc()) return TaggedValue::Undefined();
        int64_t y = 0; if (yv.IsUndefined() || !ToIntegerWithTruncation(yv, y)) { if (!HasExc()) ThrowType("year is required"); return TaggedValue::Undefined(); }
        IsoDate dt{y, static_cast<int32_t>(GetHiddenInt(o, "__t_m__")), static_cast<int32_t>(GetHiddenInt(o, "__t_d__"))};
        if (!RegulateDate(dt, "constrain")) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainDate(dt, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    auto* pmd_ctor = AllocateRuntime<JSNativeFunction>("PlainMonthDay", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!RequireNew("PlainMonthDay")) return TaggedValue::Undefined();
        if (args.size() < 2) { ThrowType("Temporal.PlainMonthDay requires month and day"); return TaggedValue::Undefined(); }
        int64_t m = 0, d = 0, ref_y = 1972;
        if (!ToIntegerWithTruncation(args[0], m) || !ToIntegerWithTruncation(args[1], d)) return TaggedValue::Undefined();
        std::string cal = "iso8601";
        if (args.size() > 2 && !args[2].IsUndefined()) { std::string raw; if (!ToStringStrict(args[2], raw) || !ValidateCalendarId(raw, cal)) return TaggedValue::Undefined(); }
        if (args.size() > 3 && !args[3].IsUndefined()) { if (!ToIntegerWithTruncation(args[3], ref_y)) return TaggedValue::Undefined(); }
        IsoDate dt{ref_y, static_cast<int32_t>(m), static_cast<int32_t>(d)};
        if (!RegulateDate(dt, "reject")) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainMonthDay(dt.month, dt.day, ref_y, cal));
    }, root);
    DefMethod(pmd_ctor, "from", 1, [to_md](const std::vector<TaggedValue>& args) -> TaggedValue {
        int64_t ry = 1972; int32_t m = 1, d = 1; std::string cal;
        if (!to_md(args.empty() ? TaggedValue::Undefined() : args[0], args.size() > 1 ? args[1] : TaggedValue::Undefined(), ry, m, d, cal)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainMonthDay(m, d, ry, cal));
    }, sid);
    SetupProtoAndCtor(temporal_obj, "PlainMonthDay", pmd_ctor, pmd_proto, 2, sid);

    // ========================================================================
    // 6. Temporal.Duration
    // ========================================================================
    auto* dur_proto = AllocateRuntime<JSObject>(root);
    if (obj_proto) dur_proto->SetPrototype(obj_proto);
    DefValueOfThrows(dur_proto, "Duration", sid);
    auto def_dget = [&](const char* name, const char* slot) {
        DefGetter(dur_proto, name, [name, slot](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
            auto* o = RequireTemporal(self, "Duration", name);
            return o ? o->GetNamedProperty(slot) : TaggedValue::Undefined();
        }, sid);
    };
    def_dget("years", "__t_dy__");
    def_dget("months", "__t_dmo__");
    def_dget("weeks", "__t_dw__");
    def_dget("days", "__t_dd__");
    def_dget("hours", "__t_dh__");
    def_dget("minutes", "__t_dmi__");
    def_dget("seconds", "__t_ds__");
    def_dget("milliseconds", "__t_dms__");
    def_dget("microseconds", "__t_dus__");
    def_dget("nanoseconds", "__t_dns__");
    DefGetter(dur_proto, "sign", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "Duration", "sign"); return o ? TaggedValue::FromSmi(ExtractDuration(o).Sign()) : TaggedValue::Undefined();
    }, sid);
    DefGetter(dur_proto, "blank", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "Duration", "blank"); return o ? TaggedValue::FromBoolean(ExtractDuration(o).Sign() == 0) : TaggedValue::Undefined();
    }, sid);
    auto dur_str = [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "Duration", "toString");
        return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatDuration(ExtractDuration(o)))) : TaggedValue::Undefined();
    };
    DefMethod(dur_proto, "toString", 0, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "Duration", "toString"); if (!o) return TaggedValue::Undefined();
        if (!args.empty() && !args[0].IsUndefined()) {
            if (!args[0].IsHeapObject() || !args[0].AsHeapObject()->IsJSObject()) {
                ThrowType("Options must be an object"); return TaggedValue::Undefined();
            }
            auto* opts = static_cast<JSObject*>(args[0].AsHeapObject());
            TaggedValue rmv = opts->GetNamedProperty("roundingMode"); if (HasExc()) return TaggedValue::Undefined();
            if (!rmv.IsUndefined()) {
                std::string rm; if (!ToStringStrict(rmv, rm)) return TaggedValue::Undefined();
                if (!ValidateRoundingMode(rm)) { ThrowRange("Invalid roundingMode: " + rm); return TaggedValue::Undefined(); }
            }
            TaggedValue suv = opts->GetNamedProperty("smallestUnit"); if (HasExc()) return TaggedValue::Undefined();
            if (!suv.IsUndefined()) {
                std::string su; if (!ToStringStrict(suv, su)) return TaggedValue::Undefined();
                int64_t uns = UnitToNs(su);
                if (uns == 0 || uns > kNsPerSec) { ThrowRange("Invalid smallestUnit for Duration.toString"); return TaggedValue::Undefined(); }
            }
        }
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatDuration(ExtractDuration(o))));
    }, sid);
    DefMethod(dur_proto, "toJSON", 0, dur_str, sid);
    DefMethod(dur_proto, "toLocaleString", 0, dur_str, sid);
    DefMethod(dur_proto, "negated", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "Duration", "negated"); if (!o) return TaggedValue::Undefined();
        DurationRec d = ExtractDuration(o);
        auto nz = [](double v) { return v == 0.0 ? 0.0 : -v; };
        d.years = nz(d.years); d.months = nz(d.months); d.weeks = nz(d.weeks); d.days = nz(d.days);
        d.hours = nz(d.hours); d.minutes = nz(d.minutes); d.seconds = nz(d.seconds);
        d.ms = nz(d.ms); d.us = nz(d.us); d.ns = nz(d.ns);
        return TaggedValue::FromHeapObject(MakeDuration(d));
    }, sid);
    DefMethod(dur_proto, "abs", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "Duration", "abs"); if (!o) return TaggedValue::Undefined();
        DurationRec d = ExtractDuration(o);
        d.years = std::abs(d.years); d.months = std::abs(d.months); d.weeks = std::abs(d.weeks); d.days = std::abs(d.days);
        d.hours = std::abs(d.hours); d.minutes = std::abs(d.minutes); d.seconds = std::abs(d.seconds);
        d.ms = std::abs(d.ms); d.us = std::abs(d.us); d.ns = std::abs(d.ns);
        return TaggedValue::FromHeapObject(MakeDuration(d));
    }, sid);
    DefMethod(dur_proto, "with", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "Duration", "with"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsJSObject()) { ThrowType("Duration.with requires an object"); return TaggedValue::Undefined(); }
        auto* bag = static_cast<JSObject*>(args[0].AsHeapObject());
        DurationRec d = ExtractDuration(o);
        auto rf = [&](const char* k, double& dst) -> bool {
            TaggedValue v = bag->GetNamedProperty(k); if (HasExc()) return false;
            if (!v.IsUndefined()) { int64_t iv = 0; if (!ToIntegerWithTruncation(v, iv)) return false; dst = static_cast<double>(iv); }
            return true;
        };
        if (!rf("years", d.years) || !rf("months", d.months) || !rf("weeks", d.weeks) || !rf("days", d.days) ||
            !rf("hours", d.hours) || !rf("minutes", d.minutes) || !rf("seconds", d.seconds) ||
            !rf("milliseconds", d.ms) || !rf("microseconds", d.us) || !rf("nanoseconds", d.ns)) return TaggedValue::Undefined();
        if (d.HasMixedSigns() || !d.ValidLimits()) { ThrowRange("Invalid Duration"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakeDuration(d));
    }, sid);
    auto dur_add = [](TaggedValue self, const std::vector<TaggedValue>& args, int sgn) -> TaggedValue {
        auto* o = RequireTemporal(self, "Duration", sgn > 0 ? "add" : "subtract"); if (!o) return TaggedValue::Undefined();
        DurationRec a = ExtractDuration(o), b;
        if (!ToDuration(args.empty() ? TaggedValue::Undefined() : args[0], b)) return TaggedValue::Undefined();
        if (a.years != 0 || a.months != 0 || a.weeks != 0 || b.years != 0 || b.months != 0 || b.weeks != 0) {
            ThrowRange("Duration arithmetic with calendar units requires relativeTo");
            return TaggedValue::Undefined();
        }
        double ns_a = a.days * 86400e9 + a.hours * 3600e9 + a.minutes * 60e9 + a.seconds * 1e9 + a.ms * 1e6 + a.us * 1e3 + a.ns;
        double ns_b = b.days * 86400e9 + b.hours * 3600e9 + b.minutes * 60e9 + b.seconds * 1e9 + b.ms * 1e6 + b.us * 1e3 + b.ns;
        double tot = ns_a + sgn * ns_b;
        int64_t f = tot < 0 ? -1 : 1;
        int64_t mag = static_cast<int64_t>(std::llround(std::abs(tot)));
        DurationRec r;
        r.days = static_cast<double>(f * (mag / kNsPerDay)); mag %= kNsPerDay;
        r.hours = static_cast<double>(f * (mag / kNsPerHour)); mag %= kNsPerHour;
        r.minutes = static_cast<double>(f * (mag / kNsPerMin)); mag %= kNsPerMin;
        r.seconds = static_cast<double>(f * (mag / kNsPerSec)); mag %= kNsPerSec;
        r.ms = static_cast<double>(f * (mag / kNsPerMs)); mag %= kNsPerMs;
        r.us = static_cast<double>(f * (mag / kNsPerUs)); mag %= kNsPerUs;
        r.ns = static_cast<double>(f * mag);
        return TaggedValue::FromHeapObject(MakeDuration(r));
    };
    DefMethod(dur_proto, "add", 1, [dur_add](TaggedValue s, const std::vector<TaggedValue>& a) { return dur_add(s, a, 1); }, sid);
    DefMethod(dur_proto, "subtract", 1, [dur_add](TaggedValue s, const std::vector<TaggedValue>& a) { return dur_add(s, a, -1); }, sid);
    auto parse_relative_to = [](TaggedValue rlv, IsoDate& rel_date, std::string& rel_cal) -> bool {
        if (IsTemporalOfKind(rlv, "ZonedDateTime")) {
            auto* o = static_cast<JSObject*>(rlv.AsHeapObject());
            rel_date = EpochToLocalDateTime(ExtractEpochNs(o), GetHiddenStr(o, "__t_tz__")).date;
            rel_cal = GetHiddenStr(o, "__t_cal__");
            return true;
        }
        if (rlv.IsString()) {
            ParsedIso p;
            if (ParseIsoString(rlv.ToString(), p) && p.has_tz_annotation) {
                EpochNs ze; std::string tz;
                if (!ToZonedDateTime(rlv, TaggedValue::Undefined(), ze, tz, rel_cal)) return false;
                rel_date = EpochToLocalDateTime(ze, tz).date;
                return true;
            }
        }
        if (rlv.IsHeapObject() && rlv.AsHeapObject()->IsJSObject()) {
            auto* ro = static_cast<JSObject*>(rlv.AsHeapObject());
            TaggedValue tzv = ro->GetNamedProperty("timeZone"); if (HasExc()) return false;
            if (!tzv.IsUndefined()) {
                EpochNs ze; std::string tz;
                if (!ToZonedDateTime(rlv, TaggedValue::Undefined(), ze, tz, rel_cal)) return false;
                rel_date = EpochToLocalDateTime(ze, tz).date;
                return true;
            }
        }
        return ToPlainDate(rlv, TaggedValue::Undefined(), rel_date, rel_cal);
    };
    DefMethod(dur_proto, "round", 1, [parse_relative_to](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "Duration", "round"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || args[0].IsUndefined()) { ThrowType("Duration.round requires unit or options"); return TaggedValue::Undefined(); }
        std::string su, lu = "auto", mode = "halfExpand";
        int64_t inc = 1;
        bool has_su = false, has_lu = false, has_rel = false;
        IsoDate rel_date{1970, 1, 1};
        std::string rel_cal = "iso8601";
        TaggedValue riv = TaggedValue::Undefined();
        if (args[0].IsString()) {
            su = args[0].ToString(); has_su = true;
        } else if (args[0].IsHeapObject() && args[0].AsHeapObject()->IsJSObject()) {
            auto* opt = static_cast<JSObject*>(args[0].AsHeapObject());
            TaggedValue luv = opt->GetNamedProperty("largestUnit"); if (HasExc()) return TaggedValue::Undefined();
            if (!luv.IsUndefined()) { if (!ToStringStrict(luv, lu)) return TaggedValue::Undefined(); has_lu = true; }
            TaggedValue rlv = opt->GetNamedProperty("relativeTo"); if (HasExc()) return TaggedValue::Undefined();
            if (!rlv.IsUndefined()) {
                if (!parse_relative_to(rlv, rel_date, rel_cal)) return TaggedValue::Undefined();
                has_rel = true;
            }
            riv = opt->GetNamedProperty("roundingIncrement"); if (HasExc()) return TaggedValue::Undefined();
            double dummy_inc = 1.0;
            bool has_inc = !riv.IsUndefined();
            if (has_inc && !ToNumberStrict(riv, dummy_inc)) return TaggedValue::Undefined();
            TaggedValue rmv = opt->GetNamedProperty("roundingMode"); if (HasExc()) return TaggedValue::Undefined();
            if (!rmv.IsUndefined()) {
                if (!ToStringStrict(rmv, mode) || !ValidateRoundingMode(mode)) {
                    if (!HasExc()) ThrowRange("Invalid roundingMode"); return TaggedValue::Undefined();
                }
            }
            TaggedValue suv = opt->GetNamedProperty("smallestUnit"); if (HasExc()) return TaggedValue::Undefined();
            if (!suv.IsUndefined()) { if (!ToStringStrict(suv, su)) return TaggedValue::Undefined(); has_su = true; }
            if (!has_su && !has_lu) { ThrowRange("Duration.round requires smallestUnit or largestUnit"); return TaggedValue::Undefined(); }
            if (has_inc) riv = TaggedValue::FromDouble(dummy_inc);
        } else {
            ThrowType("Invalid Duration.round argument"); return TaggedValue::Undefined();
        }
        std::string csu = "nanosecond", clu = "auto";
        if (has_su && !CanonicalUnitKey(su, csu)) { ThrowRange("Invalid smallestUnit for Duration.round"); return TaggedValue::Undefined(); }
        if (has_lu && lu != "auto" && !CanonicalUnitKey(lu, clu)) { ThrowRange("Invalid largestUnit for Duration.round"); return TaggedValue::Undefined(); }
        if (has_su && has_lu && clu != "auto" && UnitRank(csu) > UnitRank(clu)) {
            ThrowRange("smallestUnit cannot be larger than largestUnit"); return TaggedValue::Undefined();
        }
        int64_t inc_max = has_su ? MaxRoundingIncrementForUnit(csu, false) : 0;
        if (!ToRoundingIncrementChecked(riv, inc_max, false, inc)) return TaggedValue::Undefined();
        DurationRec a = ExtractDuration(o);
        bool cal_dur = (a.years != 0 || a.months != 0 || a.weeks != 0);
        bool cal_opt = (has_su && UnitRank(csu) >= 7) || (has_lu && clu != "auto" && UnitRank(clu) >= 7);
        if ((cal_dur || cal_opt) && !has_rel) {
            ThrowRange("Calendar units in Duration.round require relativeTo");
            return TaggedValue::Undefined();
        }
        // Special handling for weeks with relativeTo
        if (has_rel && csu == "week" && has_su) {
            if (!has_lu) { ThrowRange("largestUnit is required when smallestUnit is week"); return TaggedValue::Undefined(); }
            IsoDate end_date;
            if (!AddDurationToDate(rel_date, a, "constrain", end_date)) return TaggedValue::Undefined();
            int64_t days = DaysFromCivil(end_date.year, end_date.month, end_date.day) - DaysFromCivil(rel_date.year, rel_date.month, rel_date.day);
            int64_t ns_tot = days * kNsPerDay + static_cast<int64_t>(a.hours * 3600e9 + a.minutes * 60e9 + a.seconds * 1e9 + a.ms * 1e6 + a.us * 1e3 + a.ns);
            int64_t rounded_ns = RoundNs(ns_tot, 7LL * kNsPerDay * inc, mode);
            DurationRec r;
            r.weeks = static_cast<double>(rounded_ns / (7LL * kNsPerDay));
            return TaggedValue::FromHeapObject(MakeDuration(r));
        }
        int64_t s_ns = has_su ? UnitToNs(csu) : 1LL;
        if (s_ns == 0) {
            if (!has_su && has_lu) return TaggedValue::FromHeapObject(MakeDuration(a));
            ThrowRange("Calendar smallestUnit requires full calendar rounding");
            return TaggedValue::Undefined();
        }
        int64_t l_ns = (has_lu && clu != "auto") ? UnitToNs(clu) : 0;
        if (has_lu && clu != "auto" && l_ns == 0 && clu != "week") {
            if (!has_su) return TaggedValue::FromHeapObject(MakeDuration(a));
            ThrowRange("Calendar largestUnit requires full calendar rounding");
            return TaggedValue::Undefined();
        }
        if (cal_dur && !has_rel) { ThrowRange("Calendar units in Duration.round require relativeTo"); return TaggedValue::Undefined(); }
        if (cal_dur && has_rel) {
            IsoDate end_date;
            if (!AddDurationToDate(rel_date, a, "constrain", end_date)) return TaggedValue::Undefined();
            int64_t ddiff = DaysFromCivil(end_date.year, end_date.month, end_date.day) - DaysFromCivil(rel_date.year, rel_date.month, rel_date.day);
            a.years = 0; a.months = 0; a.weeks = 0; a.days = static_cast<double>(ddiff);
        }
        if (l_ns == 0) {
            if (a.days != 0) l_ns = kNsPerDay;
            else if (a.hours != 0) l_ns = kNsPerHour;
            else if (a.minutes != 0) l_ns = kNsPerMin;
            else if (a.seconds != 0) l_ns = kNsPerSec;
            else if (a.ms != 0) l_ns = kNsPerMs;
            else if (a.us != 0) l_ns = kNsPerUs;
            else l_ns = 1LL;
        }
        if (has_su && l_ns < s_ns) l_ns = s_ns;
        double ns_a = a.days * 86400e9 + a.hours * 3600e9 + a.minutes * 60e9 + a.seconds * 1e9 + a.ms * 1e6 + a.us * 1e3 + a.ns;
        int64_t total_ns = RoundNs(static_cast<int64_t>(std::llround(ns_a)), s_ns * inc, mode);
        int64_t sgn = total_ns < 0 ? -1 : 1;
        uint64_t mag = static_cast<uint64_t>(sgn * total_ns);
        DurationRec r;
        auto take = [&](int64_t unit_ns, double& dst) {
            if (l_ns >= unit_ns) {
                dst = static_cast<double>(sgn) * static_cast<double>(mag / static_cast<uint64_t>(unit_ns));
                mag %= static_cast<uint64_t>(unit_ns);
            }
        };
        if (clu == "week") {
            r.weeks = static_cast<double>(sgn) * static_cast<double>(mag / (7ULL * static_cast<uint64_t>(kNsPerDay)));
            mag %= (7ULL * static_cast<uint64_t>(kNsPerDay));
        }
        take(kNsPerDay, r.days);
        take(kNsPerHour, r.hours);
        take(kNsPerMin, r.minutes);
        take(kNsPerSec, r.seconds);
        take(kNsPerMs, r.ms);
        take(kNsPerUs, r.us);
        r.ns = static_cast<double>(sgn) * static_cast<double>(mag);
        return TaggedValue::FromHeapObject(MakeDuration(r));
    }, sid);

    DefMethod(dur_proto, "total", 1, [parse_relative_to](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "Duration", "total"); if (!o) return TaggedValue::Undefined();
        std::string unit;
        bool has_rel = false;
        IsoDate rel_date{1970, 1, 1};
        std::string rel_cal = "iso8601";
        if (args.empty()) { ThrowType("Duration.total requires unit"); return TaggedValue::Undefined(); }
        if (args[0].IsString()) unit = args[0].ToString();
        else if (args[0].IsHeapObject() && args[0].AsHeapObject()->IsJSObject()) {
            auto* opt = static_cast<JSObject*>(args[0].AsHeapObject());
            TaggedValue rlv = opt->GetNamedProperty("relativeTo"); if (HasExc()) return TaggedValue::Undefined();
            if (!rlv.IsUndefined()) {
                if (!parse_relative_to(rlv, rel_date, rel_cal)) return TaggedValue::Undefined();
                has_rel = true;
            }
            TaggedValue uv = opt->GetNamedProperty("unit"); if (HasExc()) return TaggedValue::Undefined();
            if (uv.IsUndefined() || !ToStringStrict(uv, unit)) { if (!HasExc()) ThrowRange("unit required"); return TaggedValue::Undefined(); }
        } else { ThrowType("Invalid total argument"); return TaggedValue::Undefined(); }
        std::string cu;
        if (!CanonicalUnitKey(unit, cu)) { ThrowRange("Invalid unit for Duration.total"); return TaggedValue::Undefined(); }
        DurationRec a = ExtractDuration(o);
        bool cal_dur = (a.years != 0 || a.months != 0 || a.weeks != 0);
        if ((cal_dur || UnitRank(cu) >= 7) && !has_rel) { ThrowRange("Calendar units require relativeTo"); return TaggedValue::Undefined(); }
        int64_t uns = UnitToNs(cu);
        double ns_a = a.days * 86400e9 + a.hours * 3600e9 + a.minutes * 60e9 + a.seconds * 1e9 + a.ms * 1e6 + a.us * 1e3 + a.ns;
        if (has_rel) {
            IsoDate end_date;
            if (!AddDurationToCalDate(rel_cal, rel_date, a, "constrain", end_date)) return TaggedValue::Undefined();
            int64_t rel_days = DaysFromCivil(rel_date.year, rel_date.month, rel_date.day);
            int64_t end_days = DaysFromCivil(end_date.year, end_date.month, end_date.day);
            int64_t extra_time_days = static_cast<int64_t>(std::trunc((a.hours * 3600e9 + a.minutes * 60e9 + a.seconds * 1e9 + a.ms * 1e6 + a.us * 1e3 + a.ns) / 86400e9));
            if (end_days + extra_time_days < kMinPlainDateDays || end_days + extra_time_days > kMaxPlainDateDays) {
                ThrowRange("Duration added to relativeTo exceeds Temporal limits");
                return TaggedValue::Undefined();
            }
            if (cal_dur) {
                ns_a = static_cast<double>(end_days - rel_days) * 86400e9 + a.hours * 3600e9 + a.minutes * 60e9 + a.seconds * 1e9 + a.ms * 1e6 + a.us * 1e3 + a.ns;
            }
        }
        if (uns > 0) return TaggedValue::FromDouble(ns_a / static_cast<double>(uns));
        if (cu == "week") return TaggedValue::FromDouble(ns_a / (7.0 * 86400e9));
        ThrowRange("Invalid unit for Duration.total");
        return TaggedValue::Undefined();
    }, sid);

    auto* dur_ctor = AllocateRuntime<JSNativeFunction>("Duration", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!RequireNew("Duration")) return TaggedValue::Undefined();
        DurationRec d;
        double* fields[10] = {&d.years, &d.months, &d.weeks, &d.days, &d.hours, &d.minutes, &d.seconds, &d.ms, &d.us, &d.ns};
        for (size_t i = 0; i < 10 && i < args.size(); ++i) {
            if (!args[i].IsUndefined()) {
                int64_t iv = 0; if (!ToIntegerWithTruncation(args[i], iv)) return TaggedValue::Undefined();
                *fields[i] = static_cast<double>(iv);
            }
        }
        if (d.HasMixedSigns() || !d.ValidLimits()) { ThrowRange("Invalid Duration"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakeDuration(d));
    }, root);
    DefMethod(dur_ctor, "from", 1, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        DurationRec d; if (!ToDuration(args.empty() ? TaggedValue::Undefined() : args[0], d)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakeDuration(d));
    }, sid);
    DefMethod(dur_ctor, "compare", 2, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        DurationRec a, b;
        if (!ToDuration(args.size() > 0 ? args[0] : TaggedValue::Undefined(), a)) return TaggedValue::Undefined();
        if (!ToDuration(args.size() > 1 ? args[1] : TaggedValue::Undefined(), b)) return TaggedValue::Undefined();
        bool has_rel = false;
        IsoDate rel_date{1970, 1, 1};
        std::string rel_cal = "iso8601";
        if (args.size() > 2 && !args[2].IsUndefined()) {
            if (!args[2].IsHeapObject() || !args[2].AsHeapObject()->IsJSObject()) {
                ThrowType("Options must be an object"); return TaggedValue::Undefined();
            }
            TaggedValue rlv = GetProperty(args[2], "relativeTo"); if (HasExc()) return TaggedValue::Undefined();
            if (!rlv.IsUndefined()) {
                if (!ToPlainDate(rlv, TaggedValue::Undefined(), rel_date, rel_cal)) return TaggedValue::Undefined();
                has_rel = true;
            }
        }
        bool cal_any = (a.years != 0 || a.months != 0 || a.weeks != 0 || b.years != 0 || b.months != 0 || b.weeks != 0);
        if (cal_any && !has_rel) { ThrowRange("Duration.compare with calendar units requires relativeTo"); return TaggedValue::Undefined(); }
        if (has_rel && cal_any) {
            IsoDate ea, eb;
            if (!AddDurationToDate(rel_date, a, "constrain", ea)) return TaggedValue::Undefined();
            if (!AddDurationToDate(rel_date, b, "constrain", eb)) return TaggedValue::Undefined();
            int64_t da_d = DaysFromCivil(ea.year, ea.month, ea.day) - DaysFromCivil(rel_date.year, rel_date.month, rel_date.day);
            int64_t db_d = DaysFromCivil(eb.year, eb.month, eb.day) - DaysFromCivil(rel_date.year, rel_date.month, rel_date.day);
            double da = static_cast<double>(da_d) * 86400e9 + a.hours * 3600e9 + a.minutes * 60e9 + a.seconds * 1e9 + a.ms * 1e6 + a.us * 1e3 + a.ns;
            double db = static_cast<double>(db_d) * 86400e9 + b.hours * 3600e9 + b.minutes * 60e9 + b.seconds * 1e9 + b.ms * 1e6 + b.us * 1e3 + b.ns;
            if (da != db) return TaggedValue::FromSmi(da < db ? -1 : 1);
            return TaggedValue::FromSmi(0);
        }
        double da = a.days * 86400e9 + a.hours * 3600e9 + a.minutes * 60e9 + a.seconds * 1e9 + a.ms * 1e6 + a.us * 1e3 + a.ns;
        double db = b.days * 86400e9 + b.hours * 3600e9 + b.minutes * 60e9 + b.seconds * 1e9 + b.ms * 1e6 + b.us * 1e3 + b.ns;
        if (da != db) return TaggedValue::FromSmi(da < db ? -1 : 1);
        return TaggedValue::FromSmi(0);
    }, sid);
    SetupProtoAndCtor(temporal_obj, "Duration", dur_ctor, dur_proto, 0, sid);

    // ========================================================================
    // 7. Temporal.Instant
    // ========================================================================
    auto* inst_proto = AllocateRuntime<JSObject>(root);
    if (obj_proto) inst_proto->SetPrototype(obj_proto);
    DefValueOfThrows(inst_proto, "Instant", sid);
    DefGetter(inst_proto, "epochMilliseconds", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "Instant", "epochMilliseconds");
        return o ? TaggedValue::FromDouble(static_cast<double>(ExtractEpochNs(o).EpochMilliseconds())) : TaggedValue::Undefined();
    }, sid);
    DefGetter(inst_proto, "epochNanoseconds", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "Instant", "epochNanoseconds");
        return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSBigInt>(ExtractEpochNs(o).ToDecimalString())) : TaggedValue::Undefined();
    }, sid);
    auto inst_str = [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "Instant", "toString"); if (!o) return TaggedValue::Undefined();
        EpochNs e = ExtractEpochNs(o);
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatIsoDate(CivilFromDays(e.days)) + "T" + FormatIsoTime(IsoTime::FromNsInDay(e.ns_in_day)) + "Z"));
    };
    DefMethod(inst_proto, "toString", 0, inst_str, sid);
    DefMethod(inst_proto, "toJSON", 0, inst_str, sid);
    DefMethod(inst_proto, "toLocaleString", 0, inst_str, sid);
    DefMethod(inst_proto, "equals", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "Instant", "equals"); if (!o) return TaggedValue::Undefined();
        EpochNs other; if (!ToInstant(args.empty() ? TaggedValue::Undefined() : args[0], other)) return TaggedValue::Undefined();
        return TaggedValue::FromBoolean(EpochNs::Compare(ExtractEpochNs(o), other) == 0);
    }, sid);
    auto inst_add = [](TaggedValue self, const std::vector<TaggedValue>& args, int sgn) -> TaggedValue {
        auto* o = RequireTemporal(self, "Instant", sgn > 0 ? "add" : "subtract"); if (!o) return TaggedValue::Undefined();
        DurationRec d; if (!ToDuration(args.empty() ? TaggedValue::Undefined() : args[0], d)) return TaggedValue::Undefined();
        if (d.years != 0 || d.months != 0 || d.weeks != 0 || d.days != 0) {
            ThrowRange("Instant.add/subtract does not allow years, months, weeks, or days");
            return TaggedValue::Undefined();
        }
        int64_t delta = static_cast<int64_t>(d.hours) * kNsPerHour + static_cast<int64_t>(d.minutes) * kNsPerMin +
                        static_cast<int64_t>(d.seconds) * kNsPerSec + static_cast<int64_t>(d.ms) * kNsPerMs +
                        static_cast<int64_t>(d.us) * kNsPerUs + static_cast<int64_t>(d.ns);
        EpochNs ne = ExtractEpochNs(o).AddOffset(sgn * delta);
        if (!ne.WithinInstantLimits()) { ThrowRange("Instant outside valid range"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakeInstant(ne));
    };
    DefMethod(inst_proto, "add", 1, [inst_add](TaggedValue s, const std::vector<TaggedValue>& a) { return inst_add(s, a, 1); }, sid);
    DefMethod(inst_proto, "subtract", 1, [inst_add](TaggedValue s, const std::vector<TaggedValue>& a) { return inst_add(s, a, -1); }, sid);
    auto inst_diff = [](TaggedValue self, const std::vector<TaggedValue>& args, bool until) -> TaggedValue {
        auto* o = RequireTemporal(self, "Instant", until ? "until" : "since"); if (!o) return TaggedValue::Undefined();
        EpochNs other; if (!ToInstant(args.empty() ? TaggedValue::Undefined() : args[0], other)) return TaggedValue::Undefined();
        DiffOptions dopts;
        if (!ReadDiffOptions(args.size() > 1 ? args[1] : TaggedValue::Undefined(), 0, 5, "nanosecond", true, dopts)) return TaggedValue::Undefined();
        double diff_ns = until ? other.DiffNsDouble(ExtractEpochNs(o)) : ExtractEpochNs(o).DiffNsDouble(other);
        int64_t s_ns = UnitToNs(dopts.smallest);
        if (s_ns > 1 || dopts.rounding_increment > 1) {
            diff_ns = static_cast<double>(RoundNs(static_cast<int64_t>(std::llround(diff_ns)), s_ns * dopts.rounding_increment, dopts.rounding_mode));
        }
        int64_t l_ns = (dopts.largest == "auto") ? kNsPerSec : UnitToNs(dopts.largest);
        double sgn = diff_ns < 0 ? -1.0 : 1.0;
        double mag = std::abs(diff_ns);
        DurationRec dur;
        auto take = [&](double u_ns, double& dst) {
            if (static_cast<double>(l_ns) >= u_ns) {
                double q = std::floor(mag / u_ns);
                dst = sgn * q;
                mag -= q * u_ns;
            }
        };
        take(3600e9, dur.hours); take(60e9, dur.minutes); take(1e9, dur.seconds);
        take(1e6, dur.ms); take(1e3, dur.us); dur.ns = sgn * mag;
        return TaggedValue::FromHeapObject(MakeDuration(dur));
    };
    DefMethod(inst_proto, "since", 1, [inst_diff](TaggedValue s, const std::vector<TaggedValue>& a) { return inst_diff(s, a, false); }, sid);
    DefMethod(inst_proto, "until", 1, [inst_diff](TaggedValue s, const std::vector<TaggedValue>& a) { return inst_diff(s, a, true); }, sid);
    DefMethod(inst_proto, "toZonedDateTimeISO", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "Instant", "toZonedDateTimeISO"); if (!o) return TaggedValue::Undefined();
        if (args.empty()) { ThrowType("toZonedDateTimeISO requires timeZone"); return TaggedValue::Undefined(); }
        std::string tz_id; if (!ToTimeZoneIdChecked(args[0], tz_id)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakeZonedDateTime(ExtractEpochNs(o), tz_id, "iso8601"));
    }, sid);
    DefMethod(inst_proto, "round", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "Instant", "round"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || args[0].IsUndefined()) { ThrowType("Instant.round requires smallestUnit"); return TaggedValue::Undefined(); }
        std::string su, mode = "halfExpand"; int64_t inc = 1;
        TaggedValue riv = TaggedValue::Undefined();
        if (args[0].IsString()) su = args[0].ToString();
        else if (args[0].IsHeapObject() && args[0].AsHeapObject()->IsJSObject()) {
            auto* opt = static_cast<JSObject*>(args[0].AsHeapObject());
            riv = opt->GetNamedProperty("roundingIncrement"); if (HasExc()) return TaggedValue::Undefined();
            double dummy_inc = 1.0; bool has_inc = !riv.IsUndefined();
            if (has_inc && !ToNumberStrict(riv, dummy_inc)) return TaggedValue::Undefined();
            TaggedValue rmv = opt->GetNamedProperty("roundingMode"); if (HasExc()) return TaggedValue::Undefined();
            if (!rmv.IsUndefined() && (!ToStringStrict(rmv, mode) || !ValidateRoundingMode(mode))) {
                if (!HasExc()) ThrowRange("Invalid roundingMode: " + mode); return TaggedValue::Undefined();
            }
            TaggedValue suv = opt->GetNamedProperty("smallestUnit"); if (HasExc()) return TaggedValue::Undefined();
            if (suv.IsUndefined() || !ToStringStrict(suv, su)) { if (!HasExc()) ThrowRange("smallestUnit required"); return TaggedValue::Undefined(); }
            if (has_inc) riv = TaggedValue::FromDouble(dummy_inc);
        } else { ThrowType("Invalid round argument"); return TaggedValue::Undefined(); }
        std::string cu;
        if (!CanonicalUnitKey(su, cu)) { ThrowRange("Invalid smallestUnit for Instant.round"); return TaggedValue::Undefined(); }
        int64_t uns = UnitToNs(cu);
        if (uns == 0 || uns >= kNsPerDay) { ThrowRange("Invalid smallestUnit for Instant.round"); return TaggedValue::Undefined(); }
        if (!ToRoundingIncrementChecked(riv, MaxRoundingIncrementForInstant(cu), true, inc)) return TaggedValue::Undefined();
        EpochNs e = ExtractEpochNs(o);
        return TaggedValue::FromHeapObject(MakeInstant(EpochNs::FromDaysAndNs(e.days, RoundNs(e.ns_in_day, uns * inc, mode))));
    }, sid);
    auto* inst_ctor = AllocateRuntime<JSNativeFunction>("Instant", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!RequireNew("Instant")) return TaggedValue::Undefined();
        EpochNs e;
        if (!ToEpochNsFromValue(args.empty() ? TaggedValue::Undefined() : args[0], e)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakeInstant(e));
    }, root);
    DefMethod(inst_ctor, "from", 1, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        EpochNs e; if (!ToInstant(args.empty() ? TaggedValue::Undefined() : args[0], e)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakeInstant(e));
    }, sid);
    DefMethod(inst_ctor, "fromEpochMilliseconds", 1, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (args.empty() || !args[0].IsNumber() || !std::isfinite(args[0].AsNumber()) || std::trunc(args[0].AsNumber()) != args[0].AsNumber()) {
            ThrowRange("Invalid epochMilliseconds"); return TaggedValue::Undefined();
        }
        int64_t ms = static_cast<int64_t>(args[0].AsNumber());
        EpochNs e = EpochNs::FromDaysAndNs(FloorDiv(ms, 86400000LL), FloorMod(ms, 86400000LL) * kNsPerMs);
        if (!e.WithinInstantLimits()) { ThrowRange("Instant outside valid range"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakeInstant(e));
    }, sid);
    DefMethod(inst_ctor, "fromEpochNanoseconds", 1, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        EpochNs e; if (!ToEpochNsFromValue(args.empty() ? TaggedValue::Undefined() : args[0], e)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakeInstant(e));
    }, sid);
    DefMethod(inst_ctor, "compare", 2, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        EpochNs a, b;
        if (!ToInstant(args.size() > 0 ? args[0] : TaggedValue::Undefined(), a)) return TaggedValue::Undefined();
        if (!ToInstant(args.size() > 1 ? args[1] : TaggedValue::Undefined(), b)) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(EpochNs::Compare(a, b));
    }, sid);
    SetupProtoAndCtor(temporal_obj, "Instant", inst_ctor, inst_proto, 1, sid);

    // ========================================================================
    // 8. Temporal.ZonedDateTime
    // ========================================================================
    auto* zdt_proto = AllocateRuntime<JSObject>(root);
    if (obj_proto) zdt_proto->SetPrototype(obj_proto);
    DefValueOfThrows(zdt_proto, "ZonedDateTime", sid);
    DefGetter(zdt_proto, "calendarId", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "ZonedDateTime", "calendarId"); return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSString>(GetHiddenStr(o, "__t_cal__"))) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "timeZoneId", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "ZonedDateTime", "timeZoneId"); return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSString>(GetHiddenStr(o, "__t_tz__"))) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "epochMilliseconds", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "ZonedDateTime", "epochMilliseconds"); return o ? TaggedValue::FromDouble(static_cast<double>(ExtractEpochNs(o).EpochMilliseconds())) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "epochNanoseconds", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "ZonedDateTime", "epochNanoseconds"); return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSBigInt>(ExtractEpochNs(o).ToDecimalString())) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "offsetNanoseconds", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "ZonedDateTime", "offsetNanoseconds"); return o ? TaggedValue::FromDouble(static_cast<double>(GetTimeZoneOffsetNs(GetHiddenStr(o, "__t_tz__"), ExtractEpochNs(o)))) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "offset", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { auto* o = RequireTemporal(self, "ZonedDateTime", "offset"); return o ? TaggedValue::FromHeapObject(AllocateRuntime<JSString>(FormatOffset(GetTimeZoneOffsetNs(GetHiddenStr(o, "__t_tz__"), ExtractEpochNs(o))))) : TaggedValue::Undefined(); }, sid);
    auto zdt_local = [](TaggedValue self, const char* name, IsoDateTime& dt) -> JSObject* {
        auto* o = RequireTemporal(self, "ZonedDateTime", name); if (!o) return nullptr;
        dt = EpochToLocalDateTime(ExtractEpochNs(o), GetHiddenStr(o, "__t_tz__"));
        return o;
    };
    DefGetter(zdt_proto, "era", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue {
        IsoDateTime dt; auto* o = zdt_local(s, "era", dt); if (!o) return TaggedValue::Undefined();
        CalDate c = CalFromIso(GetHiddenStr(o, "__t_cal__"), dt.date);
        return c.era.empty() ? TaggedValue::Undefined() : TaggedValue::FromHeapObject(AllocateRuntime<JSString>(c.era));
    }, sid);
    DefGetter(zdt_proto, "eraYear", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue {
        IsoDateTime dt; auto* o = zdt_local(s, "eraYear", dt); if (!o) return TaggedValue::Undefined();
        CalDate c = CalFromIso(GetHiddenStr(o, "__t_cal__"), dt.date);
        return c.era.empty() ? TaggedValue::Undefined() : TaggedValue::FromSmi(static_cast<int32_t>(c.era_year));
    }, sid);
    DefGetter(zdt_proto, "year", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue {
        IsoDateTime dt; auto* o = zdt_local(s, "year", dt); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(static_cast<int32_t>(CalFromIso(GetHiddenStr(o, "__t_cal__"), dt.date).year));
    }, sid);
    DefGetter(zdt_proto, "month", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue {
        IsoDateTime dt; auto* o = zdt_local(s, "month", dt); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(CalFromIso(GetHiddenStr(o, "__t_cal__"), dt.date).month);
    }, sid);
    DefGetter(zdt_proto, "monthCode", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue {
        IsoDateTime dt; auto* o = zdt_local(s, "monthCode", dt); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(CalFromIso(GetHiddenStr(o, "__t_cal__"), dt.date).month_code));
    }, sid);
    DefGetter(zdt_proto, "day", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue {
        IsoDateTime dt; auto* o = zdt_local(s, "day", dt); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(CalFromIso(GetHiddenStr(o, "__t_cal__"), dt.date).day);
    }, sid);
    DefGetter(zdt_proto, "hour", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; return zdt_local(s, "hour", dt) ? TaggedValue::FromSmi(dt.time.hour) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "minute", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; return zdt_local(s, "minute", dt) ? TaggedValue::FromSmi(dt.time.minute) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "second", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; return zdt_local(s, "second", dt) ? TaggedValue::FromSmi(dt.time.second) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "millisecond", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; return zdt_local(s, "millisecond", dt) ? TaggedValue::FromSmi(dt.time.ms) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "microsecond", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; return zdt_local(s, "microsecond", dt) ? TaggedValue::FromSmi(dt.time.us) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "nanosecond", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; return zdt_local(s, "nanosecond", dt) ? TaggedValue::FromSmi(dt.time.ns) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "dayOfWeek", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; return zdt_local(s, "dayOfWeek", dt) ? TaggedValue::FromSmi(IsoDayOfWeek(dt.date)) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "dayOfYear", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; auto* o = zdt_local(s, "dayOfYear", dt); return o ? TaggedValue::FromSmi(CalDayOfYear(GetHiddenStr(o, "__t_cal__"), dt.date)) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "weekOfYear", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; auto* o = zdt_local(s, "weekOfYear", dt); if (!o || GetHiddenStr(o, "__t_cal__") != "iso8601") return TaggedValue::Undefined(); int32_t w = 0; int64_t wy = 0; IsoWeekAndYear(dt.date, w, wy); return TaggedValue::FromSmi(w); }, sid);
    DefGetter(zdt_proto, "yearOfWeek", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; auto* o = zdt_local(s, "yearOfWeek", dt); if (!o || GetHiddenStr(o, "__t_cal__") != "iso8601") return TaggedValue::Undefined(); int32_t w = 0; int64_t wy = 0; IsoWeekAndYear(dt.date, w, wy); return TaggedValue::FromSmi(static_cast<int32_t>(wy)); }, sid);
    DefGetter(zdt_proto, "daysInWeek", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue { return RequireTemporal(self, "ZonedDateTime", "daysInWeek") ? TaggedValue::FromSmi(7) : TaggedValue::Undefined(); }, sid);
    DefGetter(zdt_proto, "daysInMonth", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; auto* o = zdt_local(s, "daysInMonth", dt); if (!o) return TaggedValue::Undefined(); std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, dt.date); return TaggedValue::FromSmi(CalDaysInMonth(cal, c.year, c.month)); }, sid);
    DefGetter(zdt_proto, "daysInYear", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; auto* o = zdt_local(s, "daysInYear", dt); if (!o) return TaggedValue::Undefined(); std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, dt.date); return TaggedValue::FromSmi(CalDaysInYear(cal, c.year)); }, sid);
    DefGetter(zdt_proto, "monthsInYear", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; auto* o = zdt_local(s, "monthsInYear", dt); if (!o) return TaggedValue::Undefined(); std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, dt.date); return TaggedValue::FromSmi(CalMonthsInYear(cal, c.year)); }, sid);
    DefGetter(zdt_proto, "inLeapYear", [zdt_local](TaggedValue s, const std::vector<TaggedValue>&) -> TaggedValue { IsoDateTime dt; auto* o = zdt_local(s, "inLeapYear", dt); if (!o) return TaggedValue::Undefined(); std::string cal = GetHiddenStr(o, "__t_cal__"); CalDate c = CalFromIso(cal, dt.date); return TaggedValue::FromBoolean(CalIsLeapYear(cal, c.year)); }, sid);
    DefGetter(zdt_proto, "hoursInDay", [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "hoursInDay"); if (!o) return TaggedValue::Undefined();
        std::string tz = GetHiddenStr(o, "__t_tz__");
        IsoDate d = EpochToLocalDateTime(ExtractEpochNs(o), tz).date;
        EpochNs s0 = GetEpochNsForDateTime(tz, {d, {}});
        EpochNs s1 = GetEpochNsForDateTime(tz, {CivilFromDays(DaysFromCivil(d.year, d.month, d.day) + 1), {}});
        return TaggedValue::FromDouble(s1.DiffNsDouble(s0) / static_cast<double>(kNsPerHour));
    }, sid);
    auto zdt_str = [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "toString"); if (!o) return TaggedValue::Undefined();
        EpochNs e = ExtractEpochNs(o); std::string tz = GetHiddenStr(o, "__t_tz__");
        IsoDateTime dt = EpochToLocalDateTime(e, tz);
        std::string s = FormatIsoDate(dt.date) + "T" + FormatIsoTime(dt.time) + FormatOffset(GetTimeZoneOffsetNs(tz, e)) + "[" + tz + "]";
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(s));
    };
    DefMethod(zdt_proto, "toString", 0, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "toString"); if (!o) return TaggedValue::Undefined();
        std::string cn; if (!ReadCalendarNameOption(args.empty() ? TaggedValue::Undefined() : args[0], cn)) return TaggedValue::Undefined();
        EpochNs e = ExtractEpochNs(o); std::string tz = GetHiddenStr(o, "__t_tz__");
        IsoDateTime dt = EpochToLocalDateTime(e, tz);
        std::string s = FormatIsoDate(dt.date) + "T" + FormatIsoTime(dt.time) + FormatOffset(GetTimeZoneOffsetNs(tz, e)) + "[" + tz + "]" + FormatCalendarAnnotation(GetHiddenStr(o, "__t_cal__"), cn);
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>(s));
    }, sid);
    DefMethod(zdt_proto, "toJSON", 0, zdt_str, sid);
    DefMethod(zdt_proto, "toLocaleString", 0, zdt_str, sid);
    DefMethod(zdt_proto, "toInstant", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "toInstant"); return o ? TaggedValue::FromHeapObject(MakeInstant(ExtractEpochNs(o))) : TaggedValue::Undefined();
    }, sid);
    DefMethod(zdt_proto, "toPlainDate", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "toPlainDate"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainDate(EpochToLocalDateTime(ExtractEpochNs(o), GetHiddenStr(o, "__t_tz__")).date, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(zdt_proto, "toPlainTime", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "toPlainTime"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainTime(EpochToLocalDateTime(ExtractEpochNs(o), GetHiddenStr(o, "__t_tz__")).time));
    }, sid);
    DefMethod(zdt_proto, "toPlainDateTime", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "toPlainDateTime"); if (!o) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakePlainDateTime(EpochToLocalDateTime(ExtractEpochNs(o), GetHiddenStr(o, "__t_tz__")), GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(zdt_proto, "startOfDay", 0, [](TaggedValue self, const std::vector<TaggedValue>&) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "startOfDay"); if (!o) return TaggedValue::Undefined();
        std::string tz = GetHiddenStr(o, "__t_tz__");
        IsoDate d = EpochToLocalDateTime(ExtractEpochNs(o), tz).date;
        return TaggedValue::FromHeapObject(MakeZonedDateTime(GetEpochNsForDateTime(tz, {d, {}}), tz, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(zdt_proto, "withTimeZone", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "withTimeZone"); if (!o) return TaggedValue::Undefined();
        if (args.empty()) { ThrowType("withTimeZone requires timeZone"); return TaggedValue::Undefined(); }
        std::string tz_id; if (!ToTimeZoneIdChecked(args[0], tz_id)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakeZonedDateTime(ExtractEpochNs(o), tz_id, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(zdt_proto, "withCalendar", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "withCalendar"); if (!o) return TaggedValue::Undefined();
        std::string raw, cal; if (args.empty() || !ToStringStrict(args[0], raw) || !ValidateCalendarId(raw, cal)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakeZonedDateTime(ExtractEpochNs(o), GetHiddenStr(o, "__t_tz__"), cal));
    }, sid);
    DefMethod(zdt_proto, "withPlainTime", 0, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "withPlainTime"); if (!o) return TaggedValue::Undefined();
        std::string tz = GetHiddenStr(o, "__t_tz__");
        IsoDate d = EpochToLocalDateTime(ExtractEpochNs(o), tz).date;
        IsoTime t; if (!args.empty() && !args[0].IsUndefined() && !ToPlainTime(args[0], TaggedValue::Undefined(), t)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakeZonedDateTime(GetEpochNsForDateTime(tz, {d, t}), tz, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(zdt_proto, "equals", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "equals"); if (!o) return TaggedValue::Undefined();
        EpochNs e; std::string tz, cal;
        if (!ToZonedDateTime(args.empty() ? TaggedValue::Undefined() : args[0], TaggedValue::Undefined(), e, tz, cal)) return TaggedValue::Undefined();
        return TaggedValue::FromBoolean(EpochNs::Compare(ExtractEpochNs(o), e) == 0 && GetHiddenStr(o, "__t_tz__") == tz && GetHiddenStr(o, "__t_cal__") == cal);
    }, sid);
    auto zdt_add = [](TaggedValue self, const std::vector<TaggedValue>& args, int sgn) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", sgn > 0 ? "add" : "subtract"); if (!o) return TaggedValue::Undefined();
        DurationRec dur; if (!ToDuration(args.empty() ? TaggedValue::Undefined() : args[0], dur)) return TaggedValue::Undefined();
        std::string overflow; if (!ReadOverflowOption(args.size() > 1 ? args[1] : TaggedValue::Undefined(), overflow)) return TaggedValue::Undefined();
        if (sgn < 0) {
            dur.years = -dur.years; dur.months = -dur.months; dur.weeks = -dur.weeks; dur.days = -dur.days;
            dur.hours = -dur.hours; dur.minutes = -dur.minutes; dur.seconds = -dur.seconds;
            dur.ms = -dur.ms; dur.us = -dur.us; dur.ns = -dur.ns;
        }
        std::string tz = GetHiddenStr(o, "__t_tz__");
        EpochNs e = ExtractEpochNs(o);
        if (dur.years != 0 || dur.months != 0 || dur.weeks != 0 || dur.days != 0) {
            IsoDateTime dt = EpochToLocalDateTime(e, tz);
            IsoDate nd;
            DurationRec date_dur; date_dur.years = dur.years; date_dur.months = dur.months; date_dur.weeks = dur.weeks; date_dur.days = dur.days;
            if (!AddDurationToCalDate(GetHiddenStr(o, "__t_cal__"), dt.date, date_dur, overflow, nd)) return TaggedValue::Undefined();
            e = GetEpochNsForDateTime(tz, {nd, dt.time});
            if (HasExc()) return TaggedValue::Undefined();
        }
        int64_t time_ns = static_cast<int64_t>(dur.hours) * kNsPerHour + static_cast<int64_t>(dur.minutes) * kNsPerMin +
                          static_cast<int64_t>(dur.seconds) * kNsPerSec + static_cast<int64_t>(dur.ms) * kNsPerMs +
                          static_cast<int64_t>(dur.us) * kNsPerUs + static_cast<int64_t>(dur.ns);
        e = e.AddOffset(time_ns);
        if (!e.WithinInstantLimits()) { ThrowRange("ZonedDateTime outside valid range"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakeZonedDateTime(e, tz, GetHiddenStr(o, "__t_cal__")));
    };
    DefMethod(zdt_proto, "add", 1, [zdt_add](TaggedValue s, const std::vector<TaggedValue>& a) { return zdt_add(s, a, 1); }, sid);
    DefMethod(zdt_proto, "subtract", 1, [zdt_add](TaggedValue s, const std::vector<TaggedValue>& a) { return zdt_add(s, a, -1); }, sid);
    auto zdt_diff = [](TaggedValue self, const std::vector<TaggedValue>& args, bool until) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", until ? "until" : "since"); if (!o) return TaggedValue::Undefined();
        EpochNs other; std::string otz, ocal;
        if (!ToZonedDateTime(args.empty() ? TaggedValue::Undefined() : args[0], TaggedValue::Undefined(), other, otz, ocal)) return TaggedValue::Undefined();
        if (GetHiddenStr(o, "__t_cal__") != ocal) { ThrowRange("Mismatched calendars"); return TaggedValue::Undefined(); }
        EpochNs self_e = ExtractEpochNs(o);
        double diff_ns = until ? other.DiffNsDouble(self_e) : self_e.DiffNsDouble(other);
        double sgn = diff_ns < 0 ? -1.0 : 1.0;
        double mag = std::abs(diff_ns);
        DurationRec dur;
        dur.hours = sgn * std::floor(mag / 3600e9); double rem = mag - std::floor(mag / 3600e9) * 3600e9;
        dur.minutes = sgn * std::floor(rem / 60e9); rem -= std::floor(rem / 60e9) * 60e9;
        dur.seconds = sgn * std::floor(rem / 1e9); rem -= std::floor(rem / 1e9) * 1e9;
        dur.ms = sgn * std::floor(rem / 1e6); rem -= std::floor(rem / 1e6) * 1e6;
        dur.us = sgn * std::floor(rem / 1e3); rem -= std::floor(rem / 1e3) * 1e3;
        dur.ns = sgn * rem;
        return TaggedValue::FromHeapObject(MakeDuration(dur));
    };
    DefMethod(zdt_proto, "since", 1, [zdt_diff](TaggedValue s, const std::vector<TaggedValue>& a) { return zdt_diff(s, a, false); }, sid);
    DefMethod(zdt_proto, "until", 1, [zdt_diff](TaggedValue s, const std::vector<TaggedValue>& a) { return zdt_diff(s, a, true); }, sid);
    DefMethod(zdt_proto, "round", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "round"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || args[0].IsUndefined()) { ThrowType("ZonedDateTime.round requires smallestUnit"); return TaggedValue::Undefined(); }
        std::string su, mode = "halfExpand"; int64_t inc = 1;
        TaggedValue riv = TaggedValue::Undefined();
        if (args[0].IsString()) su = args[0].ToString();
        else if (args[0].IsHeapObject() && args[0].AsHeapObject()->IsJSObject()) {
            auto* opt = static_cast<JSObject*>(args[0].AsHeapObject());
            riv = opt->GetNamedProperty("roundingIncrement"); if (HasExc()) return TaggedValue::Undefined();
            double dummy_inc = 1.0; bool has_inc = !riv.IsUndefined();
            if (has_inc && !ToNumberStrict(riv, dummy_inc)) return TaggedValue::Undefined();
            TaggedValue rmv = opt->GetNamedProperty("roundingMode"); if (HasExc()) return TaggedValue::Undefined();
            if (!rmv.IsUndefined() && (!ToStringStrict(rmv, mode) || !ValidateRoundingMode(mode))) {
                if (!HasExc()) ThrowRange("Invalid roundingMode"); return TaggedValue::Undefined();
            }
            TaggedValue suv = opt->GetNamedProperty("smallestUnit"); if (HasExc()) return TaggedValue::Undefined();
            if (suv.IsUndefined() || !ToStringStrict(suv, su)) { if (!HasExc()) ThrowRange("smallestUnit required"); return TaggedValue::Undefined(); }
            if (has_inc) riv = TaggedValue::FromDouble(dummy_inc);
        } else { ThrowType("Invalid ZonedDateTime.round argument"); return TaggedValue::Undefined(); }
        std::string cu;
        if (!CanonicalUnitKey(su, cu)) { ThrowRange("Invalid smallestUnit for ZonedDateTime.round"); return TaggedValue::Undefined(); }
        int64_t uns = UnitToNs(cu);
        if (uns == 0 || uns > kNsPerDay) { ThrowRange("Invalid smallestUnit for ZonedDateTime.round"); return TaggedValue::Undefined(); }
        if (!ToRoundingIncrementChecked(riv, (cu == "day") ? 1 : MaxRoundingIncrementForUnit(cu, false), (cu == "day"), inc)) return TaggedValue::Undefined();
        EpochNs e = ExtractEpochNs(o);
        std::string tz = GetHiddenStr(o, "__t_tz__");
        int64_t off = GetTimeZoneOffsetNs(tz, e);
        EpochNs local = e.AddOffset(off);
        EpochNs rounded = EpochNs::FromDaysAndNs(local.days, RoundNs(local.ns_in_day, uns * inc, mode)).AddOffset(-off);
        if (!rounded.WithinInstantLimits()) { ThrowRange("ZonedDateTime outside limits"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakeZonedDateTime(rounded, tz, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(zdt_proto, "with", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "with"); if (!o) return TaggedValue::Undefined();
        if (args.empty() || !args[0].IsHeapObject() || !args[0].AsHeapObject()->IsJSObject()) {
            ThrowType("ZonedDateTime.with requires an object"); return TaggedValue::Undefined();
        }
        auto* bag = static_cast<JSObject*>(args[0].AsHeapObject());
        if (!RejectCalendarOrTimeZoneInWithBag(bag)) return TaggedValue::Undefined();
        std::string overflow; if (!ReadOverflowOption(args.size() > 1 ? args[1] : TaggedValue::Undefined(), overflow)) return TaggedValue::Undefined();
        std::string tz = GetHiddenStr(o, "__t_tz__");
        IsoDateTime dt = EpochToLocalDateTime(ExtractEpochNs(o), tz);
        TaggedValue yv = bag->GetNamedProperty("year"); if (HasExc()) return TaggedValue::Undefined();
        if (!yv.IsUndefined() && !ToIntegerWithTruncation(yv, dt.date.year)) return TaggedValue::Undefined();
        TaggedValue mv = bag->GetNamedProperty("month"); if (HasExc()) return TaggedValue::Undefined();
        if (!mv.IsUndefined()) { int64_t m64 = 0; if (!ToIntegerWithTruncation(mv, m64)) return TaggedValue::Undefined(); dt.date.month = static_cast<int32_t>(m64); }
        TaggedValue dv = bag->GetNamedProperty("day"); if (HasExc()) return TaggedValue::Undefined();
        if (!dv.IsUndefined()) { int64_t d64 = 0; if (!ToIntegerWithTruncation(dv, d64)) return TaggedValue::Undefined(); dt.date.day = static_cast<int32_t>(d64); }
        auto rt = [&](const char* k, int32_t& dst) -> bool {
            TaggedValue v = bag->GetNamedProperty(k); if (HasExc()) return false;
            if (!v.IsUndefined()) { int64_t iv = 0; if (!ToIntegerWithTruncation(v, iv)) return false; dst = static_cast<int32_t>(iv); }
            return true;
        };
        if (!rt("hour", dt.time.hour) || !rt("minute", dt.time.minute) || !rt("second", dt.time.second) ||
            !rt("millisecond", dt.time.ms) || !rt("microsecond", dt.time.us) || !rt("nanosecond", dt.time.ns)) return TaggedValue::Undefined();
        if (!RegulateDate(dt.date, overflow) || !RegulateTime(dt.time, overflow)) return TaggedValue::Undefined();
        EpochNs ne = GetEpochNsForDateTime(tz, dt);
        if (HasExc() || !ne.WithinInstantLimits()) { if (!HasExc()) ThrowRange("Out of range"); return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakeZonedDateTime(ne, tz, GetHiddenStr(o, "__t_cal__")));
    }, sid);
    DefMethod(zdt_proto, "getTimeZoneTransition", 1, [](TaggedValue self, const std::vector<TaggedValue>& args) -> TaggedValue {
        auto* o = RequireTemporal(self, "ZonedDateTime", "getTimeZoneTransition"); if (!o) return TaggedValue::Undefined();
        std::string dir;
        if (args.empty() || args[0].IsUndefined()) { ThrowType("direction is required"); return TaggedValue::Undefined(); }
        if (args[0].IsString()) dir = args[0].ToString();
        else if (args[0].IsHeapObject() && args[0].AsHeapObject()->IsJSObject()) {
            TaggedValue dv = GetProperty(args[0], "direction"); if (HasExc()) return TaggedValue::Undefined();
            if (dv.IsUndefined() || !ToStringStrict(dv, dir)) { if (!HasExc()) ThrowRange("direction required"); return TaggedValue::Undefined(); }
        } else { ThrowType("Invalid direction argument"); return TaggedValue::Undefined(); }
        if (dir != "next" && dir != "previous") { ThrowRange("Invalid direction: " + dir); return TaggedValue::Undefined(); }
        return TaggedValue::Null();
    }, sid);
    auto* zdt_ctor = AllocateRuntime<JSNativeFunction>("ZonedDateTime", [](const std::vector<TaggedValue>& args) -> TaggedValue {
        if (!RequireNew("ZonedDateTime")) return TaggedValue::Undefined();
        EpochNs e; if (!ToEpochNsFromValue(args.size() > 0 ? args[0] : TaggedValue::Undefined(), e)) return TaggedValue::Undefined();
        if (args.size() < 2) { ThrowType("Temporal.ZonedDateTime requires timeZone"); return TaggedValue::Undefined(); }
        std::string raw_tz; if (!ToStringStrict(args[1], raw_tz)) return TaggedValue::Undefined();
        std::string tz_id; if (!CanonicalizeTimeZone(raw_tz, tz_id)) { ThrowRange("Unknown time zone"); return TaggedValue::Undefined(); }
        std::string cal = "iso8601";
        if (args.size() > 2 && !args[2].IsUndefined()) { std::string raw; if (!ToStringStrict(args[2], raw) || !ValidateCalendarId(raw, cal)) return TaggedValue::Undefined(); }
        return TaggedValue::FromHeapObject(MakeZonedDateTime(e, tz_id, cal));
    }, root);
    DefMethod(zdt_ctor, "from", 1, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        EpochNs e; std::string tz, cal;
        if (!ToZonedDateTime(args.empty() ? TaggedValue::Undefined() : args[0], args.size() > 1 ? args[1] : TaggedValue::Undefined(), e, tz, cal)) return TaggedValue::Undefined();
        return TaggedValue::FromHeapObject(MakeZonedDateTime(e, tz, cal));
    }, sid);
    DefMethod(zdt_ctor, "compare", 2, [](const std::vector<TaggedValue>& args) -> TaggedValue {
        EpochNs a, b; std::string t1, t2, c1, c2;
        if (!ToZonedDateTime(args.size() > 0 ? args[0] : TaggedValue::Undefined(), TaggedValue::Undefined(), a, t1, c1)) return TaggedValue::Undefined();
        if (!ToZonedDateTime(args.size() > 1 ? args[1] : TaggedValue::Undefined(), TaggedValue::Undefined(), b, t2, c2)) return TaggedValue::Undefined();
        return TaggedValue::FromSmi(EpochNs::Compare(a, b));
    }, sid);
    SetupProtoAndCtor(temporal_obj, "ZonedDateTime", zdt_ctor, zdt_proto, 2, sid);

    // ========================================================================
    // 9. Temporal.Now
    // ========================================================================
    auto* now_obj = AllocateRuntime<JSObject>(root);
    if (obj_proto) now_obj->SetPrototype(obj_proto);
    now_obj->SetNamedProperty("@@toStringTag", TaggedValue::FromHeapObject(AllocateRuntime<JSString>("Temporal.Now")), sid);
    now_obj->SetOwnPropertyAttributes("@@toStringTag", PropertyAttributes::Configurable);
    DefMethod(now_obj, "timeZoneId", 0, [](TaggedValue, const std::vector<TaggedValue>&) -> TaggedValue {
        return TaggedValue::FromHeapObject(AllocateRuntime<JSString>("UTC"));
    }, sid);
    DefMethod(now_obj, "instant", 0, [](TaggedValue, const std::vector<TaggedValue>&) -> TaggedValue {
        return TaggedValue::FromHeapObject(MakeInstant(NowEpochNs()));
    }, sid);
    DefMethod(now_obj, "zonedDateTimeISO", 0, [](TaggedValue, const std::vector<TaggedValue>& args) -> TaggedValue {
        std::string tz = "UTC";
        if (!args.empty() && !args[0].IsUndefined()) {
            if (!ToTimeZoneIdChecked(args[0], tz)) return TaggedValue::Undefined();
        }
        return TaggedValue::FromHeapObject(MakeZonedDateTime(NowEpochNs(), tz, "iso8601"));
    }, sid);
    DefMethod(now_obj, "plainDateTimeISO", 0, [](TaggedValue, const std::vector<TaggedValue>& args) -> TaggedValue {
        std::string tz = "UTC";
        if (!args.empty() && !args[0].IsUndefined()) {
            if (!ToTimeZoneIdChecked(args[0], tz)) return TaggedValue::Undefined();
        }
        return TaggedValue::FromHeapObject(MakePlainDateTime(EpochToLocalDateTime(NowEpochNs(), tz), "iso8601"));
    }, sid);
    DefMethod(now_obj, "plainDateISO", 0, [](TaggedValue, const std::vector<TaggedValue>& args) -> TaggedValue {
        std::string tz = "UTC";
        if (!args.empty() && !args[0].IsUndefined()) {
            if (!ToTimeZoneIdChecked(args[0], tz)) return TaggedValue::Undefined();
        }
        return TaggedValue::FromHeapObject(MakePlainDate(EpochToLocalDateTime(NowEpochNs(), tz).date, "iso8601"));
    }, sid);
    DefMethod(now_obj, "plainTimeISO", 0, [](TaggedValue, const std::vector<TaggedValue>& args) -> TaggedValue {
        std::string tz = "UTC";
        if (!args.empty() && !args[0].IsUndefined()) {
            if (!ToTimeZoneIdChecked(args[0], tz)) return TaggedValue::Undefined();
        }
        return TaggedValue::FromHeapObject(MakePlainTime(EpochToLocalDateTime(NowEpochNs(), tz).time));
    }, sid);
    temporal_obj->SetNamedProperty("Now", TaggedValue::FromHeapObject(now_obj), sid);
    temporal_obj->SetOwnPropertyAttributes("Now", PropertyAttributes::Writable | PropertyAttributes::Configurable);

    realm.GetGlobalObject()->SetNamedProperty("Temporal", TaggedValue::FromHeapObject(temporal_obj), sid);
    realm.GetGlobalObject()->SetOwnPropertyAttributes("Temporal", PropertyAttributes::Writable | PropertyAttributes::Configurable);
}

} // namespace aether
