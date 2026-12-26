#include "valid/timecode.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>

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

Timecode Counter::at(std::int64_t k, std::int64_t utc_ns, std::int64_t offset_s) {
    const std::int64_t local = utc_ns + offset_s * kNs;
    const std::int64_t day = floor_div(local, kDayS * kNs);
    const auto number = [&](std::int64_t of_day) {   // pictures since that day began
        return static_cast<double>(local - of_day * kDayS * kNs) / 1e9 * num_ / den_;
    };
    // A clock that is moved back over midnight by some ms does not bring the old day back.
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
