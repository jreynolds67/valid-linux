// Input 2 is routed from our output to a source without a QR code and back,
// with two seconds without a signal at each switch. Nothing read from one
// source may be shown for the next.
//
//   test_source_switch <profiles dir>
#include "sim_loop.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/json.hpp"
#include "valid/service.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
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

constexpr double kFirstS = 26, kOtherS = 24, kGapS = 2, kLastS = 26;

// An input that is routed to another generator for a while.
class Routed final : public source::Source {
public:
    Routed(std::unique_ptr<net::NetSource> in, const gen::GeneratorConfig& other) : in_(std::move(in)), other_(other, {}) {}
    profile::InputFormat format() const override { return in_->format(); }
    std::string describe() const override { return "routed input"; }
    const char* source_class() const override { return "st2110"; }
    source::Unit next() override {
        for (;;) {
            if (due_)
                if (auto o = other_due()) return *o;
            source::Unit u = in_->next();   // read all the time, so that it does not fall behind
            if (u.kind == source::Unit::Kind::End) return u;
            if (first_s_ < 0) first_s_ = u.t_s;
            const double t = u.t_s - first_s_;
            const int part = t < kFirstS ? 0 : t < kFirstS + kGapS ? 1 : t < kFirstS + kGapS + kOtherS ? 2
                           : t < kFirstS + 2 * kGapS + kOtherS ? 3 : 4;
            if (part != part_) {
                part_ = part;
                held_.reset();
                due_ = false;
                source::Unit d;
                d.kind = source::Unit::Kind::Discontinuity;
                d.t_s = u.t_s;
                d.signal_lost = part % 2 != 0;
                d.clock_restarted = !d.signal_lost;
                d.text = d.signal_lost ? "no input signal" : "input reopened after the signal came back";
                return d;
            }
            if (part % 2 != 0) continue;
            if (part != 2) return u;
            // The other one's units, up to the time ours has come to. Not one
            // for one: the network hands over sound in shorter blocks than a
            // generator does, and the two would drift apart.
            now_ = u.t_s;
            due_ = true;
            if (auto o = other_due()) return *o;
        }
    }

private:
    std::optional<source::Unit> other_due() {
        if (!held_) held_ = other_.next();
        while (!shift_ && held_->kind != source::Unit::Kind::End) {
            if (held_->kind == source::Unit::Kind::Frame) shift_ = now_ - held_->t_s;
            else held_ = other_.next();
        }
        if (held_->kind == source::Unit::Kind::End) return held_;
        if (held_->t_s + *shift_ > now_) { due_ = false; return std::nullopt; }
        source::Unit o = *held_;   // its data stays until other_.next()
        held_.reset();
        o.t_s += *shift_;
        return o;
    }
    std::unique_ptr<net::NetSource> in_;
    gen::LoopbackSource other_;
    double first_s_ = -1;
    std::optional<double> shift_;
    std::optional<source::Unit> held_;   // the other one's next, not due yet
    bool due_ = false;                   // more of the other one may be due
    double now_ = 0;
    int part_ = 0;
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    std::atomic<bool> stop{false};
    Loop loop(g);
    const auto one = loop.listen(g.format, 16, &stop);
    auto heard = loop.listen(g.format, 16, &stop);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));   // so that the other one is out of step
    g.show_qr = false;

    Routed two(std::move(heard), g);

    service::Config cfg;
    cfg.mode = "VALID";
    cfg.profile_dir = argv[1];
    cfg.status_interval_s = 0.25;
    std::ostringstream log;
    std::thread end([&] {
        std::this_thread::sleep_for(std::chrono::duration<double>(kFirstS + kOtherS + 2 * kGapS + kLastS));
        stop = true;
        one->interrupt();
        two.interrupt();
    });
    const auto sum = service::run(cfg, {one.get(), &two}, {&log}, stop);
    end.join();
    CHECK(sum.exit_code == 0);

    // What input 2's row said, by the source it was on.
    struct Said { int named = 0, unnamed = 0, latency = 0, content = 0; double worst_latency = 0, worst_content = 0; } said[3];
    int part = 0;
    std::istringstream is(log.str());
    for (std::string text; std::getline(is, text);) {
        const auto l = json::parse(text);
        const auto type = l.string("type").value_or("");
        if (type == "event" && l.string("text").value_or("").find("input 2: discontinuity: no input signal") == 0) ++part;
        const auto* vt = l.find("video_timing");
        // As the page on input 1 shows it: that input is the reference.
        if (type != "status" || !vt || part > 2 || l.number("input") != 1.0) continue;
        const auto& row = vt->find("inputs")->as_array().at(1);
        if (part > 0 && row.string("state") == "NO_INPUT") continue;
        Said& s = said[part];
        ++(row.string("source") ? s.named : s.unnamed);
        if (const auto v = row.number("latency_ms")) { ++s.latency; s.worst_latency = std::max(s.worst_latency, std::fabs(*v)); }
        if (const auto v = row.number("content_ms")) { ++s.content; s.worst_content = std::max(s.worst_content, std::fabs(*v)); }
    }
    for (const auto& s : said)
        std::printf("  source named %d times, not %d; Latency %d times, worst %.1f ms; Content %d times, worst %.1f ms\n",
                    s.named, s.unnamed, s.latency, s.worst_latency, s.content, s.worst_content);
    CHECK(part == 2);
    CHECK(said[0].named > 0 && said[0].latency > 0 && said[0].content > 0);
    CHECK(said[1].unnamed > 0 && said[1].named == 0 && said[1].latency == 0 && said[1].content == 0);
    CHECK(said[2].named > 0 && said[2].latency > 0 && said[2].content > 0);
    for (const auto& s : said) CHECK(s.worst_latency < 25 && s.worst_content < 1);
    std::printf(failures ? "%d FAILED\n" : "source switch: all passed\n", failures);
    return failures ? 1 : 0;
}
