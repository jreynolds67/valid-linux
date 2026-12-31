// The network card's PTP clock (valid/ptp.hpp) and UTC taken from it
// (utc::Clock::use_card), with a made-up card. Real time, about 15 s.
#include "valid/ptp.hpp"
#include "valid/utc.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace valid;
using namespace std::chrono_literals;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { ++failures; std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

// A busy machine can hold a test up between two looks at a clock.
constexpr double kNearNs = 20000;

ptp::Settings quick() {
    ptp::Settings l;
    l.poll_s = 0.01;
    l.window_s = 5;
    l.steady_s = 0.1;
    l.silent_s = 0.3;
    return l;
}

template <class F>
bool soon(F f, double s = 5) {
    for (double t = 0; t < s; t += 0.005) {
        if (f()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

struct Rig {
    std::shared_ptr<ptp::SimCardClock::Fault> fault = std::make_shared<ptp::SimCardClock::Fault>();
    std::shared_ptr<ptp::SimCardClock> truth;    // the same clock, for the test to ask
    utc::Clock clock{{}};
    explicit Rig(double ppm = 0, ptp::Settings limits = quick()) {
        struct Shared final : ptp::CardClock {
            std::shared_ptr<ptp::SimCardClock> to;
            std::string describe() const override { return to->describe(); }
            std::optional<std::int64_t> now_ns() override { return to->now_ns(); }
            ptp::Facts facts() override { return to->facts(); }
            void set_domain(int d) override { to->set_domain(d); }
        };
        truth = std::make_shared<ptp::SimCardClock>(fault, ppm);
        auto s = std::make_unique<Shared>();
        s->to = truth;
        clock.use_card(std::move(s), limits);
    }
    double utc_error_ns() const {   // against the card
        const std::int64_t at = utc::system_ns();
        return static_cast<double>(clock.to_utc(at) - (truth->at(at) - utc::kTaiMinusUtcNs));
    }
    double stamp_error_ns() const { // a stamp of the card put on the counter
        const std::int64_t at = utc::system_ns();
        const auto s = clock.card()->to_system(truth->at(at));
        return s ? static_cast<double>(*s - at) : 1e18;
    }
    bool from(utc::From f) const { return clock.status().from == f; }
};

utc::Sample reply(double offset_ms, double delay_ms) {
    utc::Sample s;
    s.ok = true;
    s.offset_s = offset_ms * 1e-3;
    s.delay_s = delay_ms * 1e-3;
    s.at_ns = utc::system_ns();
    return s;
}

void follows() {
    // 80 ppm against the counter and 7 ms from the operating system's time.
    Rig r(80);
    r.fault->ahead_ns = 7000000;
    CHECK(soon([&] { return r.from(utc::From::Ptp); }));
    std::this_thread::sleep_for(3s);   // the rate is known by now
    double worst = 0, stamps = 0;
    std::vector<double> all;
    std::int64_t paced = r.clock.paced_ns(utc::system_ns());
    for (int i = 0; i < 200; ++i) {
        std::this_thread::sleep_for(5ms);
        all.push_back(std::fabs(r.utc_error_ns()));
        worst = std::max(worst, all.back());
        stamps = std::max(stamps, std::fabs(r.stamp_error_ns()));
        const std::int64_t p = r.clock.paced_ns(utc::system_ns());
        CHECK(p > paced);
        paced = p;
    }
    std::nth_element(all.begin(), all.begin() + 100, all.end());
    const auto s = r.clock.status();
    std::printf("  followed: UTC within %.2f us (median %.3f), stamps within %.2f us, counter %.2f ppm, score %d\n", worst * 1e-3, all[100] * 1e-3, stamps * 1e-3,
                s.counter_ppm.value_or(0), utc::score(utc::quality(s)));
    CHECK(worst < kNearNs && all[100] < 2000 && stamps < kNearNs);
    CHECK(std::fabs(s.counter_ppm.value_or(0) + 80) < 2);
    CHECK(utc::score(utc::quality(s)) == 5 && r.clock.card()->state().steps == 0);
}

// PTP is lost while the time server says something else: held, then the time
// server once it is the better one, and PTP again when it is back.
void loses() {
    auto l = quick();
    l.hold_ppm = 1000;             // 1 ms a second: grows old while the test waits
    Rig r(0, l);
    CHECK(soon([&] { return r.from(utc::From::Ptp); }));
    r.clock.feed(reply(5, 0.8));   // 5 ms ahead of the card
    CHECK(r.from(utc::From::Ptp) && std::fabs(r.utc_error_ns()) < kNearNs);
    CHECK(std::fabs(r.clock.status().ptp_minus_ntp_ms.value_or(0) + 5) < 0.1);
    r.fault->unlocked = true;
    CHECK(soon([&] { return !r.from(utc::From::Ptp); }));
    CHECK(r.from(utc::From::PtpHeld) && std::fabs(r.utc_error_ns()) < kNearNs && utc::score(utc::quality(r.clock.status())) <= 4);
    r.fault->ahead_ns = 30000000;  // where the card's clock goes now is nothing to us
    std::this_thread::sleep_for(100ms);
    CHECK(std::fabs(r.utc_error_ns() + 30e6) < kNearNs);
    std::this_thread::sleep_for(700ms);
    r.clock.feed(reply(5, 0.8));
    CHECK(r.from(utc::From::Ntp) && std::fabs(r.utc_error_ns() - 5e6 + 30e6) < kNearNs);
    // Its packets are still put on the counter by the card's clock as it is.
    CHECK(std::fabs(r.stamp_error_ns()) < kNearNs);
    r.fault->unlocked = false;
    CHECK(soon([&] { return r.from(utc::From::Ptp); }) && std::fabs(r.utc_error_ns()) < kNearNs);
    CHECK(r.clock.card()->state().losses == 1);
}

// A clock that jumps is not trusted until it was steady for a while, whatever
// the card says of itself; nor is one whose grandmaster went silent or changed.
void doubts() {
    auto l = quick();
    l.steady_s = 0.3;
    Rig r(0, l);
    CHECK(!r.from(utc::From::Ptp) && !r.clock.card()->state().locked);
    CHECK(soon([&] { return r.from(utc::From::Ptp); }));
    const auto* card = r.clock.card();
    const auto doubted = [&](const char* why) {
        const bool lost = soon([&] { return r.from(utc::From::PtpHeld); }, 1);
        const auto said = card->state().why;
        std::printf("  %s: \"%s\"\n", why, said.c_str());
        return lost && said.find(why) != std::string::npos;
    };
    r.fault->ahead_ns = 64000000;
    CHECK(doubted("set anew") && card->steps() == 1);
    CHECK(std::fabs(r.utc_error_ns() + 64e6) < kNearNs);   // still the old time
    CHECK(soon([&] { return r.from(utc::From::Ptp); }) && std::fabs(r.utc_error_ns()) < kNearNs);
    r.fault->silent = true;
    CHECK(doubted("not been heard"));
    r.fault->silent = false;
    CHECK(soon([&] { return r.from(utc::From::Ptp); }));
    r.fault->master = 1;
    CHECK(doubted("grandmaster changed"));
    CHECK(soon([&] { return r.from(utc::From::Ptp); }));
    r.clock.card()->set_domain(100);
    CHECK(doubted("domain was changed"));
    CHECK(soon([&] { return r.from(utc::From::Ptp); }) && card->state().facts.domain == 100);
    r.fault->unreadable = true;
    CHECK(doubted("cannot be read"));
    CHECK(card->state().losses == 5 && card->steps() == 1);
}

// A card that says nothing of its lock is not believed, and one that says how
// far it is from the grandmaster is judged by that.
void judges() {
    struct Card final : ptp::CardClock {
        std::atomic<double>* offset;
        explicit Card(std::atomic<double>* o) : offset(o) {}
        std::string describe() const override { return "x"; }
        std::optional<std::int64_t> now_ns() override { return utc::system_ns() + utc::kTaiMinusUtcNs; }
        ptp::Facts facts() override {
            ptp::Facts f;
            if (*offset < 1e9) f.offset_ns = *offset;
            return f;            // always in domain 0
        }
        void set_domain(int) override {}
    };
    std::atomic<double> offset{1e12};
    utc::Clock c({});
    c.use_card(std::make_unique<Card>(&offset), quick());
    std::this_thread::sleep_for(300ms);
    CHECK(c.status().from == utc::From::Os && c.card()->state().why.find("does not say") != std::string::npos);
    offset = -400;
    CHECK(soon([&] { return c.status().from == utc::From::Ptp; }) && c.status().ptp_error_ms >= 0.0004);
    offset = 2500;
    CHECK(soon([&] { return c.status().from == utc::From::PtpHeld; }) && c.card()->state().why.find("2.5 us off") != std::string::npos);
    offset = 0;
    CHECK(soon([&] { return c.status().from == utc::From::Ptp; }));
    c.card()->set_domain(127);
    CHECK(soon([&] { return c.card()->state().why == "the card follows PTP domain 0, not 127 as set"; }) && c.status().from == utc::From::PtpHeld);
}

}  // namespace

int main() {
    follows();
    loses();
    doubts();
    judges();
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
