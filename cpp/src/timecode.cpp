#include "valid/timecode.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <stdexcept>

namespace valid::timecode {

namespace {
constexpr std::int64_t kDayS = 86400, kNs = 1'000'000'000;
std::int64_t floor_div(std::int64_t a, std::int64_t b) { return a / b - (a % b != 0 && (a < 0) != (b < 0)); }
}  // namespace

std::int64_t local_offset_s(std::int64_t utc_ns) {
    const std::time_t t = static_cast<std::time_t>(floor_div(utc_ns, kNs));
    std::tm l{};
#ifdef _WIN32
    if (localtime_s(&l, &t) != 0) return 0;
    const std::time_t as_utc = _mkgmtime(&l);
#else
    if (!localtime_r(&t, &l)) return 0;
    const std::time_t as_utc = timegm(&l);
#endif
    return static_cast<std::int64_t>(as_utc) - static_cast<std::int64_t>(t);
}

std::string Timecode::text() const {
    char b[64];
    std::snprintf(b, sizeof b, "%02d:%02d:%02d%c%02d", hours, minutes, seconds, drop ? ';' : ':', frames);
    return b;
}

Timecode label(std::int64_t n, int fps_num, int fps_den) {
    Timecode t;
    t.nominal = (fps_num + fps_den / 2) / fps_den;
    t.drop = fps_den == 1001 && t.nominal % 30 == 0;
    const std::int64_t f = t.nominal;
    const std::int64_t skip = t.drop ? f / 15 : 0;   // numbers left out each minute but every tenth
    const std::int64_t minute = 60 * f - skip, ten = 10 * minute + skip;
    n = std::max<std::int64_t>(n, 0) % (144 * ten);
    if (skip) {
        const std::int64_t in_ten = n % ten;
        n += 9 * skip * (n / ten);
        if (in_ten >= 60 * f) n += skip * (1 + (in_ten - 60 * f) / minute);
    }
    t.frames = static_cast<int>(n % f);
    n /= f;
    t.seconds = static_cast<int>(n % 60);
    t.minutes = static_cast<int>(n / 60 % 60);
    t.hours = static_cast<int>(n / 3600);
    return t;
}

std::int64_t minute_number(int minute, int fps_num, int fps_den) {
    const std::int64_t f = (fps_num + fps_den / 2) / fps_den;
    const std::int64_t skip = fps_den == 1001 && f % 30 == 0 ? f / 15 : 0;
    const std::int64_t before = std::max(minute - 1, 0);   // those after the first and before this one
    return minute * 60 * f - skip * (before - before / 10);
}

int parse_jam_time(const std::string& s) {
    const auto digit = [&](std::size_t i) { return s[i] >= '0' && s[i] <= '9' ? s[i] - '0' : 99; };
    if (s.size() == 5 && s[2] == ':') {
        const int h = digit(0) * 10 + digit(1), m = digit(3) * 10 + digit(4);
        if (h < 24 && m < 60) return h * 60 + m;
    }
    throw std::invalid_argument("the timecode's jam time must be \"HH:MM\", 00:00 to 23:59: " + s);
}

std::string jam_time_text(int minute) {
    char b[32];
    std::snprintf(b, sizeof b, "%02d:%02d", minute / 60, minute % 60);
    return b;
}

static std::atomic<int> g_process_jam{0};
int process_jam() { return g_process_jam; }
void set_process_jam(int minute) { g_process_jam = minute; }

Timecode Counter::at(std::int64_t k, std::int64_t utc_ns, std::int64_t offset_s) {
    const std::int64_t local = utc_ns + offset_s * kNs;
    const std::int64_t jam = jam_min_ * 60 * kNs;
    const std::int64_t day = floor_div(local - jam, kDayS * kNs);
    const double jammed = static_cast<double>(minute_number(jam_min_, num_, den_));
    const auto number = [&](std::int64_t of_day) {   // counted from the jam of that day
        return jammed + static_cast<double>(local - jam - of_day * kDayS * kNs) / 1e9 * num_ / den_;
    };
    // A clock that is moved back over the jam by some ms does not bring the old day back.
    const double most = 0.5 + kSlackS * num_ / den_;
    if (!set_ || day > day_ || std::fabs(number(day_) - static_cast<double>(base_ + k)) > most) {
        day_ = day;
        base_ = std::llround(number(day)) - k;
        set_ = true;
        ++times_set_;
    }
    return label(base_ + k, num_, den_);
}

}  // namespace valid::timecode
