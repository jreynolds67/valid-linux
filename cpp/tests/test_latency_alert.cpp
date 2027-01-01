// The alert that Latency is wrong although the clocks' score is high
// (valid/latency_alert.hpp).
//
//   test_latency_alert                  each reason by itself
//   test_latency_alert <profiles dir>   in the running service, about 70 s: another
//                                       machine's generator on a simulated card whose
//                                       PTP is wrong for a while, then its stamps
#include "valid/gen/loopback.hpp"
#include "valid/json.hpp"
#include "valid/latency_alert.hpp"
#include "valid/net/sim_port.hpp"
#include "valid/service.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

using namespace valid;
using namespace std::chrono_literals;

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

namespace {

bool has(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }

// PTP locked and `apart_ms` from a time server whose round trip is `trip_ms`.
std::string clocks(double apart_ms, double trip_ms, utc::From from = utc::From::Ptp, std::optional<int> tai = 37, bool server = true) {
    utc::Status c;
    c.from = from;
    c.server = "time.example";
    c.synced = server;
    c.delay_ms = trip_ms;
    c.ptp_error_ms = 0.001;
    if (server) c.ptp_minus_ntp_ms = apart_ms;
    ptp::State p;
    p.locked = from == utc::From::Ptp;
    p.facts.tai_minus_utc_s = tai;
    CHECK(from != utc::From::Ptp || utc::score(utc::quality(c)) == 5);   // what the score says meanwhile
    return latency::clock_fault(c, &p, latency::kAlertMs);
}

void reasons() {
    CHECK(clocks(0.1, 0.6).empty());
    CHECK(has(clocks(3, 0.6), "time server are 3.0 ms apart"));
    CHECK(has(clocks(-3, 0.6), "3.0 ms apart") && has(clocks(1000, 20), "1000.0 ms apart"));
    CHECK(clocks(2.2, 0.6).empty());                 // 0.3 of it can be the server's own error
    CHECK(clocks(11, 20).empty() && !clocks(13, 20).empty());
    CHECK(clocks(50, 0.6, utc::From::Ntp).empty());  // PTP is not in use
    CHECK(!clocks(50, 0.6, utc::From::PtpHeld).empty());
    CHECK(clocks(50, 0.6, utc::From::Ptp, 37, false).empty());   // no time server: nothing to compare with
    CHECK(has(clocks(0, 0.6, utc::From::Ptp, 36), "36 s instead of 37 s") && clocks(0, 0.6, utc::From::Ptp, std::nullopt).empty());
    CHECK(latency::clock_fault({}, nullptr, 2).empty());

    using net::Stamps;
    CHECK(latency::arrival_fault({Stamps::Card, 0, 0}, 2).empty() && latency::arrival_fault({Stamps::Card, 0.5, 1.9}, 2).empty());
    CHECK(has(latency::arrival_fault({Stamps::Card, 1.5, 0}, 2), "times are wrong"));
    CHECK(has(latency::arrival_fault({Stamps::Card, 0, -20}, 2), "by -20.0 ms"));
    CHECK(has(latency::arrival_fault({Stamps::Card, 0, 20}, 2), "by +20.0 ms"));
    CHECK(has(latency::arrival_fault({Stamps::Software, 0, 0}, 2), "no arrival times"));
    CHECK(latency::arrival_fault({Stamps::Simulated, 9, 9}, 2).empty() && latency::arrival_fault({Stamps::Unknown, 9, 9}, 2).empty());
}

void steadiness() {
    latency::Alert a;
    CHECK(!a.update("x", "1", 0) && !a.update("x", "1", 2.9) && a.text().empty());
    CHECK(a.update("x", "2", 3) && a.text() == "2");
    CHECK(!a.update("x", "3", 4) && a.text() == "3");           // its numbers follow
    CHECK(!a.update("", "", 5) && !a.update("x", "3", 6));      // a moment without: stays
    CHECK(!a.update("", "", 10.9) && a.text() == "3");
    CHECK(a.update("", "", 11) && a.text().empty());
    CHECK(!a.update("x", "1", 20) && !a.update("", "", 21) && !a.update("x", "1", 22) && !a.update("x", "1", 24.9));   // never for 3 s
    CHECK(a.update("x", "1", 25) && !a.update("y", "2", 26) && a.text() == "1" && a.update("y", "2", 29) && a.text() == "2");
}

void in_service(const char* profiles) {
    auto fault = std::make_shared<ptp::SimCardClock::Fault>();
    const ptp::SimCardClock same(fault);              // the clock that stamps
    auto& clock = utc::process_clock();
    clock.use_card(std::make_unique<ptp::SimCardClock>(fault), {.steady_s = 0.5});
    std::atomic<std::int64_t> wrong{0};
    net::SimOptions o;
    o.realtime = true;
    o.card_stamp = [&](std::int64_t now) { return same.at(now) + wrong; };
    o.follower = clock.card();
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    std::atomic<bool> stop{false};
    gen::LoopbackOptions lo;
    lo.stop = &stop;
    lo.utc_now = [] { return utc::system_ns(); };     // the truth, in this test
    lo.utc_quality = [] { return utc::Quality{utc::Quality::Kind::Ptp, {}}; };
    lo.qr_device_id = {0x02, 1, 2, 3, 4, 5};
    net::NetSource in(std::make_unique<net::SimPort>(std::make_unique<gen::LoopbackSource>(g, lo), 16, std::move(o)));

    service::Config cfg;
    cfg.mode = "VALID";
    cfg.profile_dir = profiles;
    cfg.status_interval_s = 0.5;
    std::ostringstream log;
    std::atomic<int> phase{0};
    std::thread end([&] {
        // So long for each: right, PTP 5 ms off, right, stamps that lie ahead, and a few more with those.
        for (const int s : {20, 22, 16, 12}) {
            for (int i = 0; i < s; ++i) {
                utc::Sample r;                        // the time server's: right, as it can be told over 0.6 ms
                r.ok = true;
                r.delay_s = 0.0006;
                r.at_ns = utc::system_ns();
                clock.feed(r);
                std::this_thread::sleep_for(1s);
            }
            ++phase;
            fault->ahead_ns = phase == 1 ? 5000000 : 0;
            wrong = phase == 3 ? 40000000 : 0;
        }
        stop = true;
        in.interrupt();
    });
    const auto sum = service::run(cfg, {&in}, {&log}, stop);
    end.join();
    CHECK(sum.exit_code == 0);

    std::istringstream is(log.str());
    std::vector<std::string> said;
    std::optional<double> latency_wrong;
    int alerts = 0, quiet = 0;
    for (std::string text; std::getline(is, text);) {
        const auto l = json::parse(text);
        if (l.string("type") == "event") {
            const auto e = l.string("text").value_or("");
            std::printf("  %s\n", e.c_str());
            if (has(e, "Latency unreliable") || has(e, "alert is over")) said.push_back(e);
        }
        if (l.string("type") != "status") continue;
        const auto& row = l.find("video_timing")->find("inputs")->as_array().at(0);
        const auto alert = row.string("latency_alert");
        ++(alert ? alerts : quiet);
        if (alert && has(*alert, "apart")) {
            if (row.number("quality") == 5.0 && row.number("latency_ms")) latency_wrong = row.number("latency_ms");
            CHECK(has(*alert, "5.0 ms apart"));
        }
    }
    std::printf("  %d statuses with the alert, %d without; with PTP 5 ms off Latency read %.2f ms at 5/5\n", alerts, quiet, latency_wrong.value_or(NAN));
    // When the card's clock steps back, pictures stamped just before VALID notices
    // can make Latency read low by the step for over 10 s. Known, not in every
    // run, and the alert is right to say so: it may come between.
    CHECK(said.size() >= 3 && has(said.front(), "apart") && has(said.back(), "times are wrong"));
    for (std::size_t i = 1; i + 1 < said.size(); ++i) CHECK(has(said[i], "over") || has(said[i], "before it was sent"));
    CHECK(latency_wrong && std::fabs(*latency_wrong - 5) < 1);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) in_service(argv[1]);
    else { reasons(); steadiness(); }
    std::printf("latency alert: %s\n", failures ? "FAIL" : "all checks passed");
    return failures ? 1 : 0;
}
