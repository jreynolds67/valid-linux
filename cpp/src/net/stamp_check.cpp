#include "valid/net/stamp_check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace valid::net {

namespace {

constexpr int kSure = 2;            // windows in a row beyond the limit
constexpr std::size_t kLook = 12;   // windows back, to tell a jump from a drift
constexpr int kCalm = 30;           // windows without a move: a drift is over

}  // namespace

const char* stamps_name(Stamps s) {
    switch (s) {
        case Stamps::Card: return "card";
        case Stamps::Software: return "software";
        case Stamps::Simulated: return "simulated";
        case Stamps::Unknown: break;
    }
    return "unknown";
}

void StampCheck::reset() {
    from_ns_ = 0;
    least_ = {};
    tracks_ = {};
    stamps_moved_us_ = 0;
}

void StampCheck::absolute(bool on) {
    if (on == absolute_) return;
    absolute_ = on;
    for (const auto k : {Sound, Picture, Apart}) tracks_[k] = {};
    least_[Sound].reset();
    least_[Picture].reset();
}

void StampCheck::packet(std::size_t kind, std::int64_t handed_ns, std::int64_t arrival_ns, std::int64_t transit_ns) {
    // The program's own time says when a window is over: a stamp may be wrong.
    const std::int64_t now = handed_ns ? handed_ns : arrival_ns;
    const auto window = static_cast<std::int64_t>(s_.window_s * 1e9);
    if (from_ns_ == 0 || std::llabs(now - from_ns_) > 10 * window) {
        from_ns_ = now;
        least_ = {};
    } else if (now - from_ns_ >= window) {
        close();
        from_ns_ = now;
        least_ = {};
    }
    const auto take = [&](std::size_t s, std::int64_t v) {
        if (!least_[s] || v < *least_[s]) least_[s] = v;
    };
    if (handed_ns) take(HandSound + kind, handed_ns - arrival_ns);
    take(Sound + kind, transit_ns);
}

void StampCheck::close() {
    std::array<std::optional<double>, kSeries> now;
    for (const auto k : {HandSound, HandPicture})
        if (least_[k]) now[k] = 1e-3 * static_cast<double>(*least_[k]);
    if (absolute_) {
        for (const auto k : {Sound, Picture})
            if (least_[k]) now[k] = 1e-3 * static_cast<double>(*least_[k]);
    } else if (least_[Sound] && least_[Picture]) {
        now[Apart] = 1e-3 * static_cast<double>(*least_[Sound] - *least_[Picture]);
    }
    bool sure = false;
    std::vector<int> who;
    for (int k = 0; k < kSeries; ++k) {
        Track& t = tracks_[static_cast<std::size_t>(k)];
        if (!now[static_cast<std::size_t>(k)]) continue;   // nothing came: what was normal still is
        t.seen.push_back(*now[static_cast<std::size_t>(k)]);
        if (!t.base) {
            if (static_cast<int>(t.seen.size()) < s_.learn) continue;
            std::vector<double> v(t.seen.begin(), t.seen.end());
            std::sort(v.begin(), v.end());
            t.base = v[v.size() / 2];
            t.limit = s_.limit_us > 0 ? s_.limit_us : std::max(by_ == Stamps::Card ? s_.least_card_us : s_.least_us, s_.times * (v.back() - v.front()));
            continue;
        }
        while (t.seen.size() > kLook) t.seen.pop_front();
        if (std::fabs(t.seen.back() - *t.base) > t.limit) {
            ++t.over;
            t.calm = 0;
            who.push_back(k);
            sure = sure || t.over >= kSure;
        } else {
            t.over = 0;
            if (++t.calm >= kCalm) t.drifts = false;
        }
    }
    if (sure) say(who);
}

void StampCheck::say(const std::vector<int>& who) {
    const auto moved = [&](int k) {
        const Track& t = tracks_[static_cast<std::size_t>(k)];
        return std::find(who.begin(), who.end(), k) != who.end() ? t.seen.back() - *t.base : 0.0;
    };
    // A jump is there from one window to the next; a drift came bit by bit.
    bool drift = false, known = true;
    double rate = 0;
    for (const int k : who) {
        Track& t = tracks_[static_cast<std::size_t>(k)];
        double most = 0;
        for (std::size_t i = 1; i < t.seen.size(); ++i) most = std::max(most, std::fabs(t.seen[i] - t.seen[i - 1]));
        const bool d = most < 0.6 * std::fabs(t.seen.back() - *t.base);
        if (d) {
            drift = true;
            const std::size_t back = std::min<std::size_t>(3, t.seen.size() - 1);   // before, it may have been steady
            rate = (t.seen.back() - t.seen[t.seen.size() - 1 - back]) / (static_cast<double>(back) * s_.window_s);   // us per s: ppm
        }
        known = known && d && t.drifts;
        t.drifts = d;
    }
    const double hand = moved(HandSound) != 0 ? moved(HandSound) : moved(HandPicture), sound = moved(Sound), picture = moved(Picture), apart = moved(Apart);
    stamps_moved_us_ -= moved(HandPicture);
    char b[320];
    char by[80];
    const auto amount = [&](double us) {
        if (drift) std::snprintf(by, sizeof by, "drift by %.1f us a second", std::fabs(rate));
        else std::snprintf(by, sizeof by, "moved by %.3f ms", std::fabs(us) * 1e-3);
        return by;
    };
    if (hand != 0) {
        std::snprintf(b, sizeof b, "the arrival stamps of the packets %s against this computer's clock and are %s than before: Latency is not to be trusted", amount(hand), hand > 0 ? "earlier" : "later");
    } else if (sound != 0 && picture != 0 && std::fabs(sound - picture) <= std::max(tracks_[Sound].limit, tracks_[Picture].limit)) {
        std::snprintf(b, sizeof b, "the sender's timestamps %s against PTP, sound and picture alike: its clock, or the way through the network, has changed", amount(sound));
    } else if (sound != 0 || picture != 0) {
        std::snprintf(b, sizeof b, "the sender's %s timestamps %s against their arrival, and the other's do not: readings may be off by as much",
                      sound != 0 ? "sound" : "picture", amount(sound != 0 ? sound : picture));
    } else {
        std::snprintf(b, sizeof b, "the sender's sound and picture timestamps %s against each other, as measured by their arrival: readings may be off by as much", amount(apart));
    }
    if (!known) {   // a drift is said once
        events_.push_back(b);
        ++moves_;
    }
    // From here on this is what it is compared with.
    for (const int k : who) {
        Track& t = tracks_[static_cast<std::size_t>(k)];
        t.base = t.seen.back();
        t.over = 0;
        const double last = t.seen.back();
        if (!t.drifts) t.seen = {last};
    }
}

std::vector<std::string> StampCheck::take_events() { return std::exchange(events_, {}); }

}  // namespace valid::net
