#include "valid/net/card_master.hpp"

#include <algorithm>
#include <cstdio>
#include <tuple>

namespace valid::net {

namespace {

constexpr int kMostSteps = 255;            // 9.3.2.5
constexpr std::int64_t kForgetNs = 600'000'000'000;
constexpr std::size_t kMostSenders = 64;   // somebody could make them up

auto rank(const Announce& a) {
    return std::tie(a.priority1, a.clock_class, a.accuracy, a.variance, a.priority2, a.grandmaster);
}

std::string named(const Announce& a) {
    std::array<std::uint8_t, 8> sender{};
    std::copy_n(a.sender.begin(), 8, sender.begin());
    std::string s = clock_id(a.grandmaster);
    if (sender != a.grandmaster) s += " (through " + clock_id(sender) + ")";
    return s;
}

}  // namespace

std::string clock_id(const std::array<std::uint8_t, 8>& id) {
    std::string s;
    for (const auto b : id) {
        std::array<char, 4> t{};
        std::snprintf(t.data(), t.size(), s.empty() ? "%02x" : "-%02x", static_cast<unsigned>(b));
        s += t.data();
    }
    return s;
}

bool MasterChoice::better(const Announce& a, const Announce& b) {
    if (a.grandmaster != b.grandmaster) return rank(a) < rank(b);
    // The same one on two ways: the shorter.
    return std::tie(a.steps_removed, a.sender) < std::tie(b.steps_removed, b.sender);
}

bool MasterChoice::there(const Seen& s, std::int64_t now) const {
    const double most = std::max(s_.timeout_least_s, s_.timeout_intervals * s.last.interval_s);
    return s.last.domain == s_.domain && s.last.steps_removed < kMostSteps && static_cast<double>(now - s.at_ns) < most * 1e9;
}

std::optional<Announce> MasterChoice::current() const {
    if (!current_) return std::nullopt;
    return seen_.at(*current_).last;
}

int MasterChoice::present(std::int64_t now) const {
    return static_cast<int>(std::count_if(seen_.begin(), seen_.end(), [&](const auto& s) { return there(s.second, now); }));
}

MasterChoice::Do MasterChoice::heard(const Announce& a, std::int64_t now) {
    std::erase_if(seen_, [&](const auto& s) { return s.first != current_ && now - s.second.at_ns > kForgetNs; });
    if (!seen_.contains(a.sender) && seen_.size() >= kMostSenders) return Do::Nothing;
    auto& s = seen_[a.sender];
    // Of a sender that was told of in another domain nothing counts here.
    const bool goes_on = s.in_time > 0 && s.last.domain == a.domain && static_cast<double>(now - s.at_ns) < 4e9 * a.interval_s;
    s.in_time = goes_on ? std::min(s.in_time + 1, s_.proof) : 1;
    s.last = a;
    s.at_ns = now;

    const bool ours = current_ == a.sender;
    if (current_ && seen_.at(*current_).last.domain != s_.domain) {
        why_ = "PTP: grandmaster " + named(seen_.at(*current_).last) + " left, it is not in domain " + std::to_string(s_.domain);
        current_.reset();
        if (ours || a.domain != s_.domain) return Do::Leave;
    }
    if (a.domain != s_.domain) return Do::Nothing;
    if (!there(s, now) || s.in_time < s_.proof || now < s.shunned_until_ns) return Do::Nothing;
    if (ours) return Do::Nothing;

    std::string because;
    if (current_) {
        auto& c = seen_.at(*current_);
        const bool no_time = static_cast<double>(now - measured_ns_) > s_.no_time_s * 1e9;
        if (!there(c, now)) {
            because = " in place of " + named(c.last) + ", which is silent";
        } else if (no_time) {
            because = " in place of " + named(c.last) + ", which gives no time";
            // Each time for twice as long: what is tried again costs no_time_s without a grandmaster.
            c.shunned_until_ns = now + static_cast<std::int64_t>(s_.shun_s * 1e9) * (std::int64_t{1} << std::min(c.shuns++, 6));
        } else if (better(a, c.last)) {
            because = " in place of " + named(c.last) + ", it is the better one";
        } else {
            return Do::Nothing;
        }
        // Not the first that speaks: the best of those that are there. It will.
        for (const auto& [key, o] : seen_)
            if (key != a.sender && key != current_ && there(o, now) && o.in_time >= s_.proof && now >= o.shunned_until_ns && better(o.last, a)) return Do::Nothing;
    }
    current_ = a.sender;
    measured_ns_ = now;
    why_ = "PTP: following grandmaster " + named(a) + because;
    return Do::Follow;
}

}  // namespace valid::net
