// The ST 2110 receiver behind the simulated network input.
//
// "clean": the generator through the network reads what it reads directly,
// also where the 32-bit RTP counters wrap. "faults": packets lost, doubled
// and overtaken never move a reading, and losing sound is never silent.
// "stamps": senders whose timestamps jitter or jump; pictures incomplete.
// "formats": a source that changes its picture size or rate is followed;
// "service": the same through the whole program, read in each format.
//
//   test_net_receiver <docs/profiles dir> <clean|faults|stamps|formats|service>
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/net/sim_port.hpp"
#include "valid/json.hpp"
#include "valid/profile.hpp"
#include "valid/service.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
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

// ---- the time line alone, without the reader ------------------------------

// A silent source with pictures of 16 x 16, so a minute takes no time.
class Plain final : public source::Source {
public:
    Plain(int num, int den, double seconds, int size = 16) : seconds_(seconds), pic_(static_cast<std::size_t>(size) * static_cast<std::size_t>(size), 16) {
        f_.width = f_.height = size;
        f_.fps_num = num;
        f_.fps_den = den;
        f_.audio_channels = 2;
    }
    profile::InputFormat format() const override { return f_; }
    std::string describe() const override { return "plain"; }
    const char* source_class() const override { return "generator"; }
    source::Unit next() override {
        source::Unit u;
        if (static_cast<double>(s_) / 48000 > seconds_) return u;
        if (static_cast<double>(k_) * f_.fps_den / f_.fps_num <= static_cast<double>(s_) / 48000) {
            u.kind = source::Unit::Kind::Frame;
            u.frame = video::Frame{pic_.data(), f_.width, f_.height, f_.width};
            ++k_;
            return u;
        }
        // Each sample says its own number.
        a_.clear();
        for (int i = 0; i < 48; ++i, ++s_) a_.insert(a_.end(), 2, static_cast<double>(s_ + 1));
        u.kind = source::Unit::Kind::Audio;
        u.audio = a_;
        u.channels = 2;
        return u;
    }

private:
    profile::InputFormat f_;
    double seconds_;
    long long k_ = 0, s_ = 0;
    std::vector<double> a_;
    std::vector<std::uint8_t> pic_;
};

struct Line {
    long long samples = 0, silent = 0, missing = 0, wrong = 0, pictures = 0;
    double worst_us = 0;      // a picture against its true time
    std::vector<std::string> jumps;
    net::Counts n;
    transport::Reading grid;
};

// Every sample that comes out is where its number says, or is silence that was
// said to be missing.
static Line line(int num, int den, net::SimOptions o, double seconds = 5) {
    Line l;
    net::SimPort port(std::make_unique<Plain>(num, den, seconds), 2, std::move(o));
    net::Receiver r(port.format());
    double t0 = NAN;
    for (bool more = true; more;) {
        more = port.feed(r);
        if (!more) r.finish();
        while (const auto u = r.pop()) {
            if (u->kind == source::Unit::Kind::Discontinuity) { l.jumps.push_back(u->text); continue; }
            if (std::isnan(t0)) t0 = std::floor(u->t_s + 1e-3);   // both start at a whole second
            if (u->kind == source::Unit::Kind::Audio) {
                l.missing += static_cast<long long>(u->missing);
                for (std::size_t i = 0; i < u->audio.size(); i += 2) {
                    const double want = (u->t_s - t0) * 48000 + static_cast<double>(i / 2) + 1;
                    ++l.samples;
                    if (i / 2 < u->missing) l.silent += u->audio[i] == 0;
                    else l.wrong += std::abs(u->audio[i] - want) > 1e-3;
                }
            } else {
                const double k = (u->t_s - t0) * num / den;
                l.worst_us = std::max(l.worst_us, 1e6 * std::abs(k - std::round(k)) * den / num);
                ++l.pictures;
            }
        }
    }
    l.n = r.counts();
    l.grid = r.transport();
    return l;
}

static void lines() {
    for (const auto& [num, den] : {std::pair{60000, 1001}, std::pair{30000, 1001}, std::pair{24000, 1001}, std::pair{60, 1}}) {
        const auto l = line(num, den, {});
        std::printf("%d/%d: %lld samples, %lld wrong, pictures at most %.4f us off, grid %s %+.1f us\n", num, den, l.samples, l.wrong,
                    l.worst_us, transport::state_name(l.grid.state), l.grid.offset_us);
        CHECK(l.samples > 5 * 48000 - 100 && l.wrong == 0 && l.missing == 0 && l.jumps.empty());
        // The first picture alone cannot say its fraction; on the grid it has none.
        CHECK(l.pictures > 100 && l.worst_us < 0.01);
        CHECK(l.grid.state == transport::State::Measuring && std::abs(l.grid.offset_us) < 12);
    }
    // The numbers wrap (16 bits), and so do both timestamps.
    for (const std::int64_t rate : {48000, 90000}) {
        net::SimOptions o;
        for (std::int64_t k = 1790000;; ++k) {
            const double left = static_cast<double>((1LL << 32) - k * 1001 * rate % (1LL << 32)) / static_cast<double>(rate);
            if (left < 10) { o.start_tai_s = k * 1001; std::printf("%lld Hz counter wraps after %.1f s\n", static_cast<long long>(rate), left); break; }
        }
        o.first_seq = 65000;
        const auto l = line(60000, 1001, o, 12);
        CHECK(l.wrong == 0 && l.missing == 0 && l.jumps.empty() && l.worst_us < 0.01);
    }
}

static void line_faults() {
    using Sound = std::function<void(long long, net::SoundPacket&, net::Receiver&)>;
    const auto run = [](const char* name, Sound s) {
        net::SimOptions o;
        o.on_sound = std::move(s);
        auto l = line(60000, 1001, std::move(o));
        std::printf("%-34s wrong %lld, missing %lld, lost %lld, reordered %lld, late %lld%s%s\n", name, l.wrong, l.missing, l.n.lost,
                    l.n.reordered, l.n.late, l.jumps.empty() ? "" : ", ", l.jumps.empty() ? "" : l.jumps[0].c_str());
        return l;
    };
    for (const int k : {1, 4, 9, 200}) {
        const auto l = run((std::to_string(k) + " packets lost").c_str(), [k](long long i, net::SoundPacket& p, net::Receiver& r) {
            if (i < 8000 || i >= 8000 + k) r.sound(p);
        });
        CHECK(l.wrong == 0 && l.missing == 6 * k && l.silent == 6 * k && l.n.lost == k && l.jumps.empty());
    }
    auto l = run("one in a hundred lost", [](long long i, net::SoundPacket& p, net::Receiver& r) { if (i % 100 != 50) r.sound(p); });
    CHECK(l.wrong == 0 && l.missing == l.silent && l.missing == 6 * l.n.lost && l.jumps.empty());
    l = run("half a second lost", [](long long i, net::SoundPacket& p, net::Receiver& r) { if (i < 8000 || i >= 12000) r.sound(p); });
    CHECK(l.wrong == 0 && l.missing == 0 && l.jumps.size() == 1);
    l = run("every packet twice", [](long long, net::SoundPacket& p, net::Receiver& r) { r.sound(p); r.sound(p); });
    CHECK(l.wrong == 0 && l.missing == 0 && l.jumps.empty() && l.n.late > 1000);
    std::vector<double> kept;
    net::SoundPacket late;
    l = run("every tenth overtaken by three", [&](long long i, net::SoundPacket& p, net::Receiver& r) {
        if (i % 10 == 5 && i < 39000) { kept.assign(p.samples.begin(), p.samples.end()); late = p; late.samples = kept; return; }
        r.sound(p);
        if (i % 10 == 8 && i < 39000) r.sound(late);
    });
    CHECK(l.wrong == 0 && l.missing == 0 && l.jumps.empty() && l.n.reordered > 1000);
}

static void line_stamps() {
    // Two stamps alike, then one skipped, as some senders do: nothing is lost.
    net::SimOptions o;
    o.on_sound = [](long long i, net::SoundPacket& p, net::Receiver& r) { if (i % 9 == 4) p.rtp -= 6; r.sound(p); };
    auto l = line(60000, 1001, std::move(o));
    CHECK(l.wrong == 0 && l.missing == 0 && l.jumps.empty());
    // The stamps move for good, by a little and by a lot: said, not hidden.
    for (const int by : {6, -6, 480, -48000}) {
        o = {};
        o.on_sound = [by](long long i, net::SoundPacket& p, net::Receiver& r) { if (i >= 16000) p.rtp += static_cast<std::uint32_t>(by); r.sound(p); };
        l = line(60000, 1001, std::move(o));
        std::printf("sound stamps moved by %d samples: %s\n", by, l.jumps.empty() ? "NOT SAID" : l.jumps[0].c_str());
        CHECK(l.jumps.size() == 1);
    }
    // The sender starts again with other numbers.
    o = {};
    o.on_sound = [](long long i, net::SoundPacket& p, net::Receiver& r) { if (i >= 16000) p.seq = static_cast<std::uint16_t>(p.seq + 40000); r.sound(p); };
    l = line(60000, 1001, std::move(o));
    CHECK(l.jumps.size() == 1 && l.wrong == 0);
    // A sender off house timing by half a tick or any other fraction: within
    // one tick, and steady once the first pictures have come.
    for (const int by : {1, 400}) {
        o = {};
        o.on_picture = [by](long long n, net::Picture& p, net::Receiver& r) { if (n >= 200) p.rtp += static_cast<std::uint32_t>(by); r.picture(p); };
        l = line(60000, 1001, std::move(o));
        std::printf("picture stamps moved by %d ticks: %zu jump(s), grid %+.1f us\n", by, l.jumps.size(), l.grid.offset_us);
        CHECK(l.jumps.size() == (by > 2 ? 1u : 0u));
    }
    // Pictures with packets missing are left out.
    o = {};
    o.on_picture = [](long long n, net::Picture& p, net::Receiver& r) { p.complete = n % 50 != 20; r.picture(p); };
    l = line(60000, 1001, std::move(o));
    CHECK(l.n.incomplete == 6 && l.pictures + l.n.incomplete == l.n.pictures && l.jumps.empty() && l.worst_us < 0.01);
}

// ---- a source that changes its format --------------------------------------

// One sender after another on the same flow, as after a take in a router.
class Takes final : public net::Port {
public:
    explicit Takes(std::vector<std::unique_ptr<net::Port>> all) : all_(std::move(all)) {}
    profile::InputFormat format() const override { return all_[0]->format(); }
    std::string describe() const override { return "takes"; }
    bool feed(net::Receiver& r) override {
        if (!all_[now_]->feed(r)) ++now_;
        return now_ < all_.size();
    }

private:
    std::vector<std::unique_ptr<net::Port>> all_;
    std::size_t now_ = 0;
};

struct Sent { int num, den, size; double seconds; };

static void formats() {
    const auto run = [](const char* name, const std::vector<Sent>& sent, std::function<void(long long, net::Picture&, net::Receiver&)> on_picture = {}) {
        std::vector<std::unique_ptr<net::Port>> ports;
        net::SimOptions o;
        o.on_picture = std::move(on_picture);
        for (const auto& s : sent) {
            ports.push_back(std::make_unique<net::SimPort>(std::make_unique<Plain>(s.num, s.den, s.seconds, s.size), 2, o));
            o.start_tai_s += 1001;   // the next grid point; the test's time does not matter
        }
        net::NetSource src(std::make_unique<Takes>(std::move(ports)));
        std::vector<std::string> said;
        auto f = src.format();
        long long wrong = 0, pictures = 0;
        double before = NAN;
        for (;;) {
            const auto u = src.next();
            if (u.kind == source::Unit::Kind::End) break;
            if (u.kind == source::Unit::Kind::Discontinuity) {
                before = NAN;
                if (u.format) { f = *u.format; said.push_back(f.video_key()); CHECK(src.format().video_key() == f.video_key()); }
            } else if (u.kind == source::Unit::Kind::Frame) {
                ++pictures;
                wrong += u.frame.width != f.width || u.frame.height != f.height;
                // After the first: a picture alone can't say its fraction.
                if (!std::isnan(before) && !said.empty()) {
                    const double d = (u.t_s - before) * f.fps();
                    wrong += std::abs(d - std::round(d)) > 0.002;
                }
                before = u.t_s;
            }
        }
        std::printf("%-34s %lld pictures, %lld wrong;", name, pictures, wrong);
        for (const auto& s : said) std::printf(" %s", s.c_str());
        std::printf("\n");
        CHECK(wrong == 0);
        return said;
    };
    using S = std::vector<std::string>;
    const Sent a{60000, 1001, 16, 2}, b{60000, 1001, 32, 2};
    CHECK(run("no change", {a, a}).empty());
    CHECK((run("another size and back", {a, b, a}) == S{"32x32p59.94", "16x16p59.94"}));
    CHECK((run("half the rate and back", {a, {30000, 1001, 16, 2}, a}) == S{"16x16p29.97", "16x16p59.94"}));
    CHECK((run("59.94 to 60", {a, {60, 1, 16, 2}}) == S{"16x16p60.00"}));
    CHECK((run("29.97, 23.98, 24, 25, 50", {a, {30000, 1001, 16, 2}, {24000, 1001, 16, 2}, {24, 1, 16, 2}, {25, 1, 16, 2}, {50, 1, 16, 2}}) ==
           S{"16x16p29.97", "16x16p23.98", "16x16p24.00", "16x16p25.00", "16x16p50.00"}));
    // Too short to be a change; and what is only lost or jittering is none.
    CHECK(run("seven pictures of another", {a, {60000, 1001, 32, 0.11}, a}).empty());
    CHECK(run("one in five lost", {a, a}, [](long long n, net::Picture& p, net::Receiver& r) { if (n % 5) r.picture(p); }).empty());
    CHECK(run("one tick of jitter", {a, a}, [](long long n, net::Picture& p, net::Receiver& r) { p.rtp += n % 3 == 1; r.picture(p); }).empty());
    CHECK((run("a change with pictures missing", {a, b}, [](long long n, net::Picture& p, net::Receiver& r) { if (n % 20 != 3) r.picture(p); }) == S{"32x32p59.94"}));
}

// 1080p59.94, then 720p59.94, then 1080p59.94 again; the sound 7 ms late.
static void whole_service(const std::string& profiles) {
    std::vector<std::unique_ptr<net::Port>> ports;
    net::SimOptions o;
    for (const char* name : {"1080p59.94", "720p59.94", "1080p59.94"}) {
        gen::GeneratorConfig g;
        g.format = gen::find_format(name);
        g.audio.global_offset_ms = 7;
        gen::LoopbackOptions lo;
        lo.realtime = false;
        lo.max_frames = 60 * 45;
        ports.push_back(std::make_unique<net::SimPort>(std::make_unique<gen::LoopbackSource>(g, lo), 16, o));
        o.start_tai_s += 1001;
    }
    net::NetSource src(std::make_unique<Takes>(std::move(ports)));
    service::Config cfg;
    cfg.profile_dir = profiles;
    std::atomic<bool> stop{false};
    std::ostringstream out;
    CHECK(service::run(cfg, std::vector<source::Source*>{&src}, {&out}, stop).exit_code == 0);
    std::map<std::string, int> locked;
    std::vector<std::string> said;
    double worst = 0;
    std::istringstream is(out.str());
    for (std::string l; std::getline(is, l);) {
        const auto v = json::parse(l);
        const auto type = v.string("type").value_or(""), text = v.string("text").value_or("");
        if (type == "event" && text.find("input format changed to") != std::string::npos) said.push_back(text);
        if (type != "measurement" || v.string("status") != "LOCKED") continue;
        ++locked[v.string("format").value_or("") + (said.size() == 2 ? " again" : "")];
        worst = std::max(worst, std::abs(v.number("raw_ms").value_or(1e9) - 6.9896));
    }
    for (const auto& s : said) std::printf("  %s\n", s.c_str());
    for (const auto& [f, n] : locked) { std::printf("  %s: %d LOCKED readings\n", f.c_str(), n); CHECK(n >= 32); }
    std::printf("  furthest from the direct reading: %.4f ms\n", worst);
    CHECK(said.size() == 2 && locked.size() == 3 && worst < 0.005);
}

// ---- readings -------------------------------------------------------------

struct Read {
    double worst = 0, lo = 1e9, hi = -1e9;
    int n = 0, resets = 0;
};

static Read read(const std::string& dir, bool network, net::SimOptions o = {}, double end = 45) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions lo;
    lo.realtime = false;
    std::unique_ptr<source::Source> src = std::make_unique<gen::LoopbackSource>(g, lo);
    if (network) src = std::make_unique<net::NetSource>(std::make_unique<net::SimPort>(std::move(src), 16, std::move(o)));
    live::Config cfg;
    cfg.format = src->format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    cfg.audio_tolerance_s = 0.5 / 48000;   // as the service reads a network input
    live::Analyzer an(cfg);
    Read out;
    for (;;) {
        const auto u = src->next();
        if (u.kind == source::Unit::Kind::End || u.t_s > end) break;
        if (u.kind == source::Unit::Kind::Frame) {
            an.push_frame(u.frame, u.t_s);
        } else if (u.kind == source::Unit::Kind::Audio) {
            if (u.missing) an.sound_missing(u.t_s, u.t_s + static_cast<double>(u.missing) / 48000);
            an.push_audio(u.audio, u.channels, u.t_s);
        } else {
            an.discontinuity(u.text, u.t_s);
        }
        for (const auto& e : an.take_events())
            if (e.text.find("reset") != std::string::npos) { ++out.resets; std::printf("   %.2f s: %s\n", e.t_s, e.text.c_str()); }
        for (const auto& m : an.take_measurements())
            if (m.status == analysis::Status::Locked) {
                out.lo = std::min(out.lo, m.delta_ms);
                out.hi = std::max(out.hi, m.delta_ms);
                ++out.n;
            }
    }
    std::printf("%d LOCKED readings, %.4f to %.4f ms, %d resets\n", out.n, out.lo, out.hi, out.resets);
    return out;
}

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const std::string dir = argv[1], what = argv[2];
    if (what == "clean") {
        lines();
        const auto direct = read(dir, false), net = read(dir, true);
        CHECK(net.n >= 100 && net.resets == 0);
        CHECK(std::abs(net.lo - direct.lo) < 0.001 && std::abs(net.hi - direct.hi) < 0.001);
    } else if (what == "faults") {
        line_faults();
        // 1, 4, 7 and 9 packets in turn, once every 5.3 s: closed up they
        // would move the readings by 0.125 to 1.125 ms.
        net::SimOptions o;
        int lost = 0;
        o.on_sound = [&lost](long long i, net::SoundPacket& p, net::Receiver& r) {
            static constexpr int kLost[] = {1, 4, 7, 9};
            if (i < 80000 || i % 42400 >= kLost[i / 42400 % 4]) r.sound(p);
            else ++lost;
        };
        const auto r = read(dir, true, std::move(o));
        std::printf("%d packets lost\n", lost);
        CHECK(lost > 30 && r.n >= 60 && r.resets == 0);
        CHECK(r.lo > -0.0154 && r.hi < -0.0054);   // -0.0104 without a loss
    } else if (what == "stamps") {
        line_stamps();
    } else if (what == "formats") {
        formats();
    } else if (what == "service") {
        whole_service(dir);
    } else {
        return 2;
    }
    std::printf(failures ? "%d failure(s)\n" : "net receiver: all checks passed\n", failures);
    return failures ? 1 : 0;
}
