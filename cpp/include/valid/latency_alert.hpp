// Whether what VALID knows speaks against an input's Latency.
//
// The (n/5) beside a Latency says how good the two clocks are by their own word
// (utc::score). It says nothing of a grandmaster whose time is wrong, or of a card
// whose arrival times are: both leave it at 5/5. This is said beside it, as an
// alert on the page and in the log. It changes neither the score nor a reading.
//
// What cannot be known here: a source whose own clock is wrong, as long as its
// pictures do not seem to arrive before they were sent; and PTP that is wrong
// together with the time server, as when one device gives both.
#pragma once

#include "valid/net/stamp_check.hpp"
#include "valid/ptp.hpp"
#include "valid/utc.hpp"

#include <optional>
#include <string>

namespace valid::latency {

// Errors up to this are not worth an alert ("network.latency_alert_ms"). Provisional.
inline constexpr double kAlertMs = 2.0;

// How an input's packets were stamped of late.
struct Arrivals {
    net::Stamps by = net::Stamps::Unknown;
    double unusable_s = 0;      // for so long no picture had an arrival time of the card's that can be
    double moved_ms = 0;        // what the card's stamps have moved by since the input was first heard; > 0: later
};

// Why Latency is wrong, or can be; empty: nothing known. One sentence or two.
std::string arrival_fault(const Arrivals& a, double limit_ms);
// Our clock. Counts only what the time server proves: its own possible error is
// taken off, so that a far one raises no false alarm. card: null without one.
std::string clock_fault(const utc::Status& c, const ptp::State* card, double limit_ms);

// An alert that does not flicker: shown once it has stood for kOnS, and until it has
// been gone for kOffS. Times are seconds of any steady clock.
class Alert {
public:
    static constexpr double kOnS = 3, kOffS = 5;
    // true: it came or went, or has another reason.
    bool update(const std::string& kind, const std::string& text, double now_s);
    const std::string& text() const { return text_; }   // empty: none

private:
    std::string kind_, text_, next_;
    double since_s_ = 0, seen_s_ = 0;
};

}  // namespace valid::latency
