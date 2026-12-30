// The generator's output (valid/playout), sent on a simulated network.
//
//  1. v210 packing and unpacking; the pre-rendered program is byte for byte
//     what packing every picture in full gives, also after a change on air.
//  2. The QR code reaches the wire and counts from the moment picture 0 left:
//     by PTP where the sender stamps its pictures, else by its clock.
//  3. Offsets set in the generator are read back, all at once and one alone.
//  4. A sender that refuses pictures: the output goes on, or starts anew.
//
//   test_playout <profiles dir> <pictures|readings|realtime>
#include "sim_loop.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/playout/v210.hpp"
#include "valid/profile.hpp"
#include "valid/qr.hpp"
#include "valid/utc.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace valid;

static int failures = 0;
#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            ++failures;                                                              \
        }                                                                            \
    } while (0)

static gen::GeneratorConfig config(double global_ms, int ch = 0, double ch_ms = 0) {
    gen::GeneratorConfig c;
    c.format = gen::find_format("720p59.94");
    c.audio.global_offset_ms = global_ms;
    if (ch) c.audio.channel_offset_ms[size_t(ch - 1)] = ch_ms;
    return c;
}

struct Run {
    std::vector<double> headline;
    std::vector<std::string> status;
    long long discontinuities = 0, frames = 0;
    std::vector<std::string> notes;
    bool monotonic = true;
};

// Feed `frames` frames from `src` into a fresh analyzer.
static Run run(source::Source& src, const std::string& profile_path, long long frames) {
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(profile_path);
    live::Analyzer an(cfg);
    Run r;
    double last_v = -1e300, last_a = -1e300;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) { r.notes.push_back("end: " + u.text); break; }
        if (u.kind == source::Unit::Kind::Frame) {
            if (u.t_s <= last_v) r.monotonic = false;
            last_v = u.t_s;
            an.push_frame(u.frame, u.t_s);
            if (++r.frames >= frames) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            if (u.t_s <= last_a) r.monotonic = false;
            last_a = u.t_s;
            an.push_audio(u.audio, u.channels, u.t_s);
        } else if (u.kind == source::Unit::Kind::Discontinuity) {
            r.notes.push_back(u.text);
            an.discontinuity(u.text, u.t_s);
        }
        an.take_events();
        an.take_measurements();
    }
    an.flush();
    const auto s = an.snapshot();
    r.discontinuities = s.discontinuities;
    for (const auto& c : s.channels) {
        r.headline.push_back(c.headline_ms.value_or(NAN));
        r.status.push_back(analysis::status_name(c.status));
    }
    return r;
}

static void test_v210() {
    std::mt19937 rng(7);
    for (int w : {1280, 1920, 718}) {
        const int h = 4;
        gen::Frame f(w, h);
        for (auto& v : f.y) v = uint16_t(4 + rng() % 1016);
        for (auto& v : f.cb) v = uint16_t(4 + rng() % 1016);
        for (auto& v : f.cr) v = uint16_t(4 + rng() % 1016);
        const long rb = playout::v210_row_bytes(w);
        std::vector<uint8_t> buf(size_t(rb) * h);
        playout::pack_rows(f, 0, h, buf.data(), rb);
        const gen::Frame g = playout::unpack(buf.data(), rb, w, h);
        CHECK(g.y == f.y && g.cb == f.cb && g.cr == f.cr);
        std::vector<uint8_t> luma(size_t(w) * h);
        playout::unpack_luma8(buf.data(), rb, w, h, luma.data());
        bool ok = true;
        for (size_t i = 0; i < luma.size(); ++i) {
            const long want = std::clamp<long>(std::lround((double(f.y[i]) - 64.0) * 255.0 / 876.0), 0, 255);
            ok = ok && luma[i] == want;
        }
        CHECK(ok);
    }
    CHECK(playout::v210_row_bytes(1920) == 5120 && playout::v210_row_bytes(1280) == 3456);
}

static void test_program(const std::string& fmt, int step) {
    gen::GeneratorConfig cfg = config(0);
    cfg.format = gen::find_format(fmt);
    auto p = playout::GeneratorOutput::build(cfg);
    gen::Generator g(cfg);
    const int W = cfg.format.width, H = cfg.format.height;
    const long rb = playout::v210_row_bytes(W);
    std::vector<uint8_t> want(size_t(rb) * H), got;
    int bad = 0;
    for (int k = 0; k < cfg.format.frames_per_cycle + cfg.lead_in_frames; k += step) {
        playout::pack_rows(g.video_frame(k), 0, H, want.data(), rb);
        playout::GeneratorOutput::frame_bytes(*p, k, got);
        if (got != want) ++bad;
    }
    if (bad) std::printf("  %s: %d frame(s) differ from a full pack\n", fmt.c_str(), bad);
    CHECK(bad == 0);
}

// A change while on air, built from the program before it, plays the same
// frames as one built from nothing, with the clock's pictures kept (an
// offset) or drawn again (another clock; another picture under it).
static void test_live_build() {
    const gen::GeneratorConfig cfg = config(0);
    const auto before = playout::GeneratorOutput::build(cfg);
    gen::GeneratorConfig offset = cfg, clock = cfg, edges = cfg;
    offset.audio.channel_offset_ms[2] = 4.0;
    clock.clock.circle = gen::CircleMode::Blank;
    edges.edge_markers = !cfg.edge_markers;   // the epoch's line reaches the edges
    for (const auto* c : {&offset, &clock, &edges}) {
        const auto fresh = playout::GeneratorOutput::build(*c), changed = playout::GeneratorOutput::build(*c, before);
        CHECK(playout::GeneratorOutput::share_pictures(*before, *changed) == (c == &offset));
        int differ = 0;
        std::vector<uint8_t> a, b;
        for (int k = 0; k < 3 * cfg.format.frames_per_cycle; k += k % 240 > 50 && k % 240 < 70 ? 1 : 11) {
            playout::GeneratorOutput::frame_bytes(*fresh, k, a);
            playout::GeneratorOutput::frame_bytes(*changed, k, b);
            if (a != b) ++differ;
        }
        CHECK(differ == 0);
    }
}

constexpr std::int64_t kCycleNs = 4004000000;

struct Codes {
    std::vector<qr::Time> times;   // each new one
    int pictures = 0, read = 0;
    bool steps = false;            // of one cycle each
    std::int64_t first_host_ns = 0;
};

static Codes codes(source::Source& src, int pictures) {
    qr::Finder finder;
    Codes c;
    while (c.pictures < pictures) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind != source::Unit::Kind::Frame) continue;
        if (c.pictures++ == 0) c.first_host_ns = u.host_ns;
        for (const auto& f : finder.find(u.frame.data, u.frame.width, u.frame.height, static_cast<int>(u.frame.stride)))
            if (const auto m = qr::parse(f.payload); m && m->magic == "MB") {
                ++c.read;
                if (const auto* t = m->find(qr::field::kTime); t && (c.times.empty() || c.times.back().ns != qr::time_of(*t)->ns))
                    c.times.push_back(*qr::time_of(*t));
            }
    }
    c.steps = c.times.size() >= 3;
    for (std::size_t i = 1; i < c.times.size(); ++i) c.steps = c.steps && c.times[i].ns - c.times[i - 1].ns == static_cast<std::uint64_t>(kCycleNs);
    return c;
}

// Where in the cycle the event is that a code tells the time of.
static double phase_s(std::uint64_t t, std::int64_t frame0) { return double((static_cast<std::int64_t>(t) - frame0) % kCycleNs) / 1e9; }

static double by_the_clock = 0;

static void test_qr_out() {
    constexpr std::int64_t kNow = 1797310000000000000;
    LoopOptions lo;
    lo.realtime = false;
    lo.out.utc_now = [] { return kNow; };
    lo.out.utc_quality = [] { return utc::Quality{utc::Quality::Kind::Ntp, 1e-3}; };
    Loop l(config(0), lo);
    const auto c = codes(*l.in, 60 + 3 * 240);
    by_the_clock = c.times.empty() ? -1 : phase_s(c.times[0].ns, kNow);
    std::printf("  QR out: %d of %d pictures read, %zu event times, %.6f s into the cycle, steps of 4.004 s: %d\n", c.read, c.pictures, c.times.size(), by_the_clock, c.steps);
    CHECK(c.read == c.pictures && c.steps && by_the_clock > 0);
}

// The process clock is 5 s behind PTP: the codes go by the RTP timestamps.
static void test_qr_ptp() {
    LoopOptions lo;
    lo.out.utc_now = [] { return utc::system_ns() - 5000000000; };
    Loop l(config(0), lo);
    auto c = codes(*l.in, 5 * 240);
    const auto f0 = l.out->stats().qr_utc_frame0_ns;
    std::erase_if(c.times, [](const qr::Time& t) { return t.status[1] != 0x01; });   // the first go by the process clock
    const double err_ms = double(c.first_host_ns - f0) / 1e6;
    std::printf("  QR on PTP: %zu event times; picture 0 came in %.3f ms after its time\n", c.times.size(), err_ms);
    CHECK(l.out->stats().qr_time_ptp && c.times.size() >= 3 && err_ms >= 0 && err_ms < 30);
    for (const auto& t : c.times) CHECK(std::abs(phase_s(t.ns, f0) - by_the_clock) < 2e-6);
}

// UTC for the QR tests: the system time at construction, then the steady clock,
// "another clock" is made from. A host whose system clock is being slewed (a macOS CI
// runner gained about 0.6 ms a second) would otherwise add its own drift.
struct SteadyUtc {
    std::int64_t base = utc::system_ns();
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    std::int64_t elapsed_ns() const {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    }
    double host_drift_ms() const { return static_cast<double>(utc::system_ns() - base - elapsed_ns()) / 1e6; }
};

// A sender without RTP timestamps, with or without a clock to read.
class NoStamps final : public Through {
public:
    NoStamps(std::unique_ptr<playout::Output> to, bool clock) : Through(std::move(to)), clock_(clock) {}
    std::optional<double> stream_time_s() override { return clock_ ? to_->stream_time_s() : std::nullopt; }
    void on_completion(playout::CompletionFn cb) override {
        to_->on_completion([cb](std::int64_t k, playout::Completion c, std::optional<std::uint32_t>) { cb(k, c, std::nullopt); });
    }

private:
    bool clock_;
};

// The sender's clock is 500 ppm off UTC: the codes' picture 0 moves by that,
// 7.5 ms in 15 s (without a clock to read: in part, following starts late).
static void test_qr_follows_clock(bool clock) {
    LoopOptions lo;
    const SteadyUtc host;
    lo.out.utc_now = [host] { return host.base + static_cast<std::int64_t>(static_cast<double>(host.elapsed_ns()) * 1.0005); };
    lo.wrap = [clock](std::unique_ptr<playout::Output> o) { return std::make_unique<NoStamps>(std::move(o), clock); };
    Loop l(config(0), lo);
    std::this_thread::sleep_for(std::chrono::seconds(5));
    const std::int64_t start = l.out->stats().qr_utc_frame0_ns;
    std::this_thread::sleep_for(std::chrono::seconds(15));
    const auto st = l.out->stats();
    const double moved_ms = static_cast<double>(st.qr_utc_frame0_ns - start) / 1e6;
    std::printf("  QR picture 0 followed the sender (its clock read: %d): moved %+.3f ms (host clock drift %+.3f ms)\n", clock, moved_ms, host.host_drift_ms());
    CHECK(!st.qr_time_ptp && start != 0);
    if (clock) CHECK(moved_ms > 6.5 && moved_ms < 8.5);
    else CHECK(moved_ms > 1.0 && moved_ms < 12.0);
}

// How far the codes' picture 0 moves at each look at the clock, once a second.
static std::vector<double> frame0_steps(const playout::GeneratorOutput& out) {
    std::this_thread::sleep_for(std::chrono::seconds(2));
    std::int64_t was = out.stats().qr_utc_frame0_ns;
    std::vector<double> steps;
    for (int i = 0; i < 160; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const std::int64_t now = out.stats().qr_utc_frame0_ns;
        if (now != was) steps.push_back(static_cast<double>(now - was) / 1e6);
        was = now;
    }
    std::sort(steps.begin(), steps.end());
    return steps;
}

// The codes' T goes by the clock as it is, not as it was up to 0.2 ms ago: at
// 100 ppm it moves by 0.1 ms at each look.
static void test_qr_time_is_not_held() {
    LoopOptions lo;
    const SteadyUtc host;
    lo.out.utc_now = [host] { return host.base + static_cast<std::int64_t>(static_cast<double>(host.elapsed_ns()) * 1.0001); };
    lo.wrap = [](std::unique_ptr<playout::Output> o) { return std::make_unique<NoStamps>(std::move(o), true); };
    Loop l(config(0), lo);
    const auto steps = frame0_steps(*l.out);
    const double median = steps.empty() ? 0 : steps[steps.size() / 2];
    std::printf("  QR picture 0 at 100 ppm: %zu steps in 8 s, median %.3f ms\n", steps.size(), median);
    CHECK(steps.size() >= 6 && median > 0.05 && median < 0.15);
}

// The same by RTP timestamps that drift away from the pictures' count; and with
// stamps of a clock that lost PTP, T is this machine's.
class DriftingStamps final : public Through {
public:
    using Through::Through;
    void on_completion(playout::CompletionFn cb) override {
        to_->on_completion([cb](std::int64_t k, playout::Completion c, std::optional<std::uint32_t> rtp) {
            if (rtp) *rtp += static_cast<std::uint32_t>(k * 3 / 20);   // 9 ticks, 0.1 ms, a second
            cb(k, c, rtp);
        });
    }
};

static void test_qr_by_drifting_stamps() {
    LoopOptions lo;
    std::atomic<bool> good{true};
    lo.out.ptp_good = [&] { return good.load(); };
    lo.wrap = [](std::unique_ptr<playout::Output> o) { return std::make_unique<DriftingStamps>(std::move(o)); };
    Loop l(config(0), lo);
    const auto steps = frame0_steps(*l.out);
    const double median = steps.empty() ? 0 : steps[steps.size() / 2];
    std::printf("  QR picture 0 by stamps that drift by 100 ppm: %zu steps in 8 s, median %.3f ms\n", steps.size(), median);
    CHECK(l.out->stats().qr_time_ptp && steps.size() >= 6 && median > 0.08 && median < 0.12);
    const auto by_ptp = l.out->stats().qr_utc_frame0_ns;
    good = false;
    std::this_thread::sleep_for(std::chrono::seconds(2));
    CHECK(!l.out->stats().qr_time_ptp && l.out->stats().qr_utc_frame0_ns < by_ptp - 500000);
}

struct Refusals { std::atomic<int> refuse{0}, opened{0}; };

class RefusingPictures final : public Through {
public:
    RefusingPictures(std::unique_ptr<playout::Output> to, std::shared_ptr<Refusals> r) : Through(std::move(to)), r_(std::move(r)) { ++r_->opened; }
    void schedule_frame(const std::uint8_t* p, long rb, std::int64_t k, const timecode::Timecode* tc) override {
        if (r_->refuse > 0) { --r_->refuse; throw playout::OutputError("picture refused"); }
        to_->schedule_frame(p, rb, k, tc);
    }

private:
    std::shared_ptr<Refusals> r_;
};

// A few pictures refused are left out and the output goes on; many in a row,
// and it is started again with the settings it had, until it runs.
static void refused_pictures() {
    const auto card = std::make_shared<Refusals>();
    LoopOptions lo;
    lo.wrap = [card](std::unique_ptr<playout::Output> o) { return std::make_unique<RefusingPictures>(std::move(o), card); };
    lo.out.preroll_frames = 8;
    Loop l(config(0), lo);
    auto& out = l.out;
    const auto wait = [&](auto pred, double s) {
        for (double t = 0; t < s; t += 0.02) {
            if (pred(out->stats())) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    };
    using Stats = playout::GeneratorOutput::Stats;
    const auto plays_on = [&] {
        const long long n = out->stats().displayed;
        return wait([&](const Stats& s) { return s.displayed > n + 60; }, 10);
    };
    CHECK(plays_on());
    card->refuse = 3;
    CHECK(plays_on());
    auto s = out->stats();
    CHECK(s.refused == 3 && s.reopens == 0 && s.error.empty() && card->opened == 1);

    out->set_offsets(12, {});
    CHECK(wait([&](const Stats&) { return out->settings().audio.global_offset_ms == 12; }, 20));
    card->refuse = 11;   // ten stop it, and the first new start fails too
    CHECK(wait([](const Stats& x) { return !x.error.empty(); }, 5));
    CHECK(wait([](const Stats& x) { return x.reopens == 1; }, 15));
    CHECK(plays_on());
    s = out->stats();
    std::printf("  refused pictures: %lld left out, output opened %d times, \"%s\"\n", s.refused, card->opened.load(), s.reopen_reason.c_str());
    CHECK(s.error.empty() && !s.reopen_reason.empty() && card->opened == 3 && out->settings().audio.global_offset_ms == 12);

    // Ends at once while it is waiting to try again.
    card->refuse = 1 << 30;
    CHECK(wait([](const Stats& x) { return !x.error.empty(); }, 5));
    const auto t0 = std::chrono::steady_clock::now();
    out.reset();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
}

static void readings(const std::string& prof) {
    const long long frames = 60 + 7 * 240;
    const auto sent = [&](const gen::GeneratorConfig& c) {
        Loop l(c, {.realtime = false});
        return run(*l.in, prof, frames);
    };
    gen::LoopbackOptions lo;
    lo.realtime = false;
    gen::LoopbackSource la(config(-7.3), lo);
    Run ref, a, b;
    {
        std::thread one([&] { a = sent(config(-7.3)); });
        ref = run(la, prof, frames);
        one.join();
        b = sent(config(12.5, 5, 20.0));
    }
    CHECK(a.monotonic && b.monotonic && a.discontinuities == 0 && b.discontinuities == 0);
    CHECK(a.headline.size() == 16 && b.headline.size() == 16 && ref.headline.size() == 16);
    for (std::size_t i = 0; i < a.headline.size() && i < b.headline.size() && i < ref.headline.size(); ++i) {
        const double want = i == 4 ? 39.8 : 19.8, d = b.headline[i] - a.headline[i];
        std::printf("  ch %2zu  loopback %+8.4f  sent %+8.4f, %+8.4f  apart %+8.4f (want %+5.1f)  %s/%s\n", i + 1, ref.headline[i], a.headline[i],
                    b.headline[i], d, want, a.status[i].c_str(), b.status[i].c_str());
        CHECK(std::abs(a.headline[i] - ref.headline[i]) < 0.001);
        CHECK(std::abs(d - want) < 0.1);
        CHECK(a.status[i] == "LOCKED" && b.status[i] == "LOCKED");
    }
}

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const std::string part = argv[2];
    if (part == "pictures") {
        test_v210();
        test_program("720p59.94", 1);
        test_program("1080p59.94", 7);
        test_live_build();
    } else if (part == "readings") {
        readings(std::string(argv[1]) + "/valid8_720p5994.json");
    } else if (part == "realtime") {
        test_qr_out();
        test_qr_ptp();
        std::thread other([] { test_qr_follows_clock(false); });
        test_qr_follows_clock(true);
        test_qr_time_is_not_held();
        test_qr_by_drifting_stamps();
        other.join();
        refused_pictures();
    } else {
        return 2;
    }
    std::printf(failures ? "%d FAILED\n" : "playout: all passed\n", failures);
    return failures ? 1 : 0;
}
