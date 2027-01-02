// The constant check of the packets' timestamps (valid/net/stamp_check.hpp):
// each fault is said once, by its name and size, and nothing else is.
#include "valid/net/sim_port.hpp"
#include "valid/net/stamp_check.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/utc.hpp"

#include <cmath>
#include <cstdio>
#include <functional>
#include <random>
#include <string>
#include <vector>

using namespace valid;

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

namespace {

constexpr std::int64_t kStart = 1001LL * 1790000 * 1000000000;

struct Fault {                // us, by the time in s
    std::function<double(double)> card = {}, sound = {}, picture = {}, network = {};
};
struct Conditions {
    net::Stamps by = net::Stamps::Card;
    bool absolute = true;
    double stamp_us = 0.5;    // noise of an arrival stamp
    double busy_us = 50;      // how late the program has a packet, on average
    double way_us = 5;        // how much later than the quickest a packet comes, on average
    net::StampSettings settings = {};
};

std::vector<std::string> run(const char* what, double seconds, const Fault& f, const Conditions& c = {}) {
    net::StampCheck check(c.settings, c.by);
    check.absolute(c.absolute);
    std::mt19937 rng(7);
    std::exponential_distribution<double> late(1 / c.busy_us), way(1 / c.way_us);
    std::uniform_real_distribution<double> noise(-c.stamp_us, c.stamp_us), tick(0, 11.1);
    const auto at = [](const std::function<double(double)>& g, double t) { return g ? g(t) : 0.0; };
    std::vector<std::string> said;
    double next_picture = 0;
    for (double t = 0; t < seconds; t += 0.001) {
        const auto one = [&](bool picture) {
            const double arrives = 600 + way(rng) + at(f.network, t);               // us after its time
            const double stamp = arrives + noise(rng) + at(f.card, t);
            const double handed = arrives + 20 + late(rng) + (picture ? 14000 : 0);
            const double rtp = picture ? -tick(rng) + at(f.picture, t) : at(f.sound, t);
            const auto ns = [&](double us) { return kStart + std::llround(t * 1e9 + us * 1e3); };
            const auto transit = std::llround((stamp - rtp) * 1e3);
            if (picture) check.picture(ns(handed), ns(stamp), transit);
            else check.sound(ns(handed), ns(stamp), transit);
        };
        one(false);
        if (t >= next_picture) { one(true); next_picture += 1001.0 / 60000; }
        for (auto& e : check.take_events()) {
            std::printf("  %-34s %7.1f s: %s\n", what, t, e.c_str());
            said.push_back(std::move(e));
        }
    }
    if (said.empty()) std::printf("  %-34s nothing said\n", what);
    return said;
}

auto after(double from, double us) { return [=](double t) { return t < from ? 0.0 : us; }; }
auto has(const std::vector<std::string>& v, const char* a, const char* b = "") { return v.size() == 1 && v[0].find(a) != std::string::npos && v[0].find(b) != std::string::npos; }

void faults() {
    CHECK(run("nothing wrong", 600, {}).empty());
    CHECK(run("nothing wrong, not in true time", 300, {}, {.absolute = false}).empty());
    CHECK(run("nothing wrong, a busy PC", 300, {}, {.by = net::Stamps::Software, .stamp_us = 200, .busy_us = 1000, .way_us = 100}).empty());

    CHECK(has(run("the card's stamps, 0.1 ms", 120, {.card = after(40, 100)}), "arrival stamps", "0.100 ms against this computer's clock and are later"));
    CHECK(has(run("the card's stamps, -4 ms", 120, {.card = after(40, -4000)}), "arrival stamps", "4.000 ms against this computer's clock and are earlier"));
    CHECK(has(run("the sender's sound, 0.3 ms", 120, {.sound = after(40, 300)}), "the sender's sound timestamps moved by 0.300 ms"));
    CHECK(has(run("the sender's pictures, -1 ms", 120, {.picture = after(40, -1000)}), "the sender's picture timestamps moved by"));
    CHECK(has(run("the sender's clock, 0.5 ms", 120, {.sound = after(40, 500), .picture = after(40, 500)}), "sound and picture alike"));
    CHECK(has(run("the network, 0.2 ms longer", 120, {.network = after(40, 200)}), "sound and picture alike", "moved by 0.200 ms"));
    CHECK(has(run("the sound, not in true time", 120, {.sound = after(40, 300)}, {.absolute = false}), "against each other", "moved by 0.30"));
    // Alike, without PTP: cannot be told from our clock, so it is not said.
    CHECK(run("the sender's clock, no true time", 120, {.sound = after(40, 500), .picture = after(40, 500)}, {.absolute = false}).empty());

    const auto runs = [](double ppm) { return [=](double t) { return t < 40 ? 0.0 : (t - 40) * ppm; }; };
    CHECK(has(run("a sender off PTP, 10 ppm", 600, {.sound = runs(10), .picture = runs(10)}), "drift by", "sound and picture alike"));
    CHECK(has(run("sound that runs away, 3 ppm", 600, {.sound = runs(3)}), "sound timestamps drift by"));

    // There and back: twice.
    CHECK(run("0.5 ms and back", 200, {.sound = [](double t) { return t > 50 && t < 100 ? 500.0 : 0.0; }}).size() == 2);
    // For one window only: a moment's trouble is not a wrong clock.
    CHECK(run("late for 0.8 s", 100, {.network = [](double t) { return t > 50.1 && t < 50.9 ? 500.0 : 0.0; }}).empty());
    // A limit set by hand.
    CHECK(run("0.3 ms, limit 1 ms", 120, {.sound = after(40, 300)}, {.settings = {.limit_us = 1000}}).empty());
    CHECK(run("0.03 ms, limit 0.02 ms", 120, {.sound = after(40, 30)}, {.settings = {.limit_us = 20}}).size() == 1);
}

// The whole way in real time: a simulated card's stamps, read by a Follower.
void card() {
    auto fault = std::make_shared<ptp::SimCardClock::Fault>();
    const ptp::SimCardClock same(fault);   // the clock that stamps
    utc::process_clock().use_card(std::make_unique<ptp::SimCardClock>(fault), {.steady_s = 1});
    std::atomic<std::int64_t> wrong{0};
    net::SimOptions o;
    o.realtime = true;
    o.card_stamp = [&](std::int64_t now) { return same.at(now) + wrong; };
    o.follower = utc::process_clock().card();
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    g.show_qr = false;
    gen::LoopbackOptions lo;
    lo.realtime = true;
    net::StampSettings s;
    s.window_s = 0.5;
    net::NetSource in(std::make_unique<net::SimPort>(std::make_unique<gen::LoopbackSource>(g, lo), 16, std::move(o)), s);
    CHECK(in.stamps() == net::Stamps::Card);
    std::vector<std::string> said;
    long long replaced_before = 0;
    double worst = 0;
    const std::int64_t from = utc::system_ns();
    for (int phase = 0; phase < 4;) {
        const auto u = in.next();
        const std::int64_t now = utc::system_ns();
        const double t = static_cast<double>(now - from) * 1e-9;
        if (u.kind == source::Unit::Kind::Frame && t > 2 && phase != 1) worst = std::max(worst, std::fabs(static_cast<double>(now - u.host_ns)) * 1e-6);
        for (auto& e : in.take_events()) {
            std::printf("  card, %.1f s: %s\n", t, e.c_str());
            said.push_back(std::move(e));
        }
        if (phase == 0 && t > 9) { CHECK(said.empty()); fault->ahead_ns = 3000000; phase = 1; }            // the card is set anew, and its reading says so
        if (phase == 1 && t > 11) { CHECK(said.empty() && utc::process_clock().card()->steps() == 1); phase = 2; }
        if (phase == 2 && t > 20) { CHECK(said.empty()); replaced_before = in.stamps_replaced(); wrong = -20000000; phase = 3; }   // only its stamps go wrong
        if (phase == 2 || phase == 3) CHECK(in.stamps_unusable_s() == 0);
        if (phase == 3 && t > 24) { CHECK(std::fabs(in.stamps_moved_us() + 20000) < 2000); wrong = 40000000; phase = 4; }                                        // ahead of now
    }
    CHECK(said.size() == 1 && said[0].find("arrival stamps") != std::string::npos && said[0].find("earlier") != std::string::npos);
    for (const auto until = utc::system_ns() + 2000000000; utc::system_ns() < until;) in.next();
    CHECK(in.stamps_unusable_s() > 1.5 && in.stamps_unusable_s() < 3);
    std::printf("  card: pictures within %.3f ms of when they came, before the stamps went wrong or with them 20 ms back; %lld stamps replaced\n", worst, in.stamps_replaced() - replaced_before);
    CHECK(in.stamps_replaced() - replaced_before > 50 && worst < 60);
}

}  // namespace

int main() {
    faults();
    card();
    std::printf("stamp check: %s\n", failures ? "FAIL" : "all checks passed");
    return failures ? 1 : 0;
}
