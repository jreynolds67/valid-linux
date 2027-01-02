#include "valid/latency_alert.hpp"

#include <cmath>
#include <cstdio>

namespace valid::latency {

namespace {

constexpr double kUnusableS = 1;   // a stamp now and then does no harm: the best of 10 s counts

}  // namespace

std::string arrival_fault(const Arrivals& a, double limit_ms) {
    char b[96];
    if (a.by == net::Stamps::Software) return "The network card gives no arrival times.";
    if (a.by != net::Stamps::Card) return {};
    if (a.unusable_s >= kUnusableS) return "The network card's arrival times are wrong.";
    if (std::fabs(a.moved_ms) > limit_ms) {
        std::snprintf(b, sizeof b, "The network card's arrival times shifted by %+.1f ms.", a.moved_ms);
        return b;
    }
    return {};
}

std::string clock_fault(const utc::Status& c, const ptp::State* card, double limit_ms) {
    if (!card || (c.from != utc::From::Ptp && c.from != utc::From::PtpHeld)) return {};
    char b[96];
    if (c.ptp_minus_ntp_ms) {
        const double apart = std::fabs(*c.ptp_minus_ntp_ms), ntp = 0.5 * c.delay_ms + c.age_error_ms;
        if (apart - ntp - c.ptp_error_ms > limit_ms) {
            std::snprintf(b, sizeof b, "PTP and the time server are %.1f ms apart.", apart);
            return b;
        }
    }
    constexpr int ours = static_cast<int>(utc::kTaiMinusUtcNs / 1000000000);
    if (card->locked && card->facts.tai_minus_utc_s && *card->facts.tai_minus_utc_s != ours) {
        std::snprintf(b, sizeof b, "PTP gives a UTC offset of %d s instead of %d s.", *card->facts.tai_minus_utc_s, ours);
        return b;
    }
    return {};
}

bool Alert::update(const std::string& kind, const std::string& text, double now_s) {
    if (kind != next_) {
        next_ = kind;
        since_s_ = now_s;
    }
    if (!kind.empty() && kind == kind_) {
        text_ = text;          // its numbers move
        seen_s_ = now_s;
        return false;
    }
    if (kind.empty()) {
        if (kind_.empty() || now_s - seen_s_ < kOffS) return false;
    } else if (now_s - since_s_ < kOnS) {
        return false;
    }
    kind_ = kind;
    text_ = text;
    seen_s_ = now_s;
    return true;
}

}  // namespace valid::latency
