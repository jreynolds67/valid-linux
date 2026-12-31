// ST 2022-7 (net/merge.hpp): a stream that comes on two network paths, and the
// ancillary data of the output (net/anc.hpp).
//
// "merge": whatever one path loses, or both at different moments, what comes out
// is sample for sample what one whole path gives, and another sender's stream on
// the second path never gets in. "service": the output to an input over both
// paths, through the whole program, with either of them cut: no reading moves.
#include "valid/json.hpp"
#include "valid/net/anc.hpp"
#include "valid/net/merge.hpp"
#include "valid/net/sim_output.hpp"
#include "valid/service.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using namespace valid;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

namespace {

constexpr std::int64_t kStart = 1800000000LL * 1000000000;   // TAI, ns
constexpr double kSeconds = 8;
std::int64_t per_packet = 6;     // samples: 0.125 ms, or 48 for 1 ms

struct Event {
    std::int64_t at = 0;
    std::size_t path = 0;
    bool picture = false;
    std::int64_t n = 0;           // of the packet, or the picture
    int sender = 0;               // whose
    bool complete = true;
};

struct Out {
    std::map<std::int64_t, double> samples;   // by time, in samples from the start; not those said to be missing
    std::vector<std::int64_t> pictures;       // us from the start
    std::vector<std::string> breaks;
    long long missing = 0;
    net::Counts n;
    net::Paths paths;
    bool operator==(const Out& o) const { return samples == o.samples && pictures == o.pictures && breaks == o.breaks && missing == o.missing; }
};

net::Route::All to(bool red, bool blue, const char* second = "233.252.1.") {
    net::Route::All a;
    for (std::size_t e = 0; e < 2; ++e) {
        if (red) a[e][0] = net::Address{"233.252.0." + std::to_string(e + 1), 5004, ""};
        if (blue) a[e][1] = net::Address{second + std::to_string(e + 1), 5004, ""};
    }
    return a;
}

using Fate = std::function<bool(Event&)>;   // false: lost

// Two paths, the second `skew_ms` later, from the same sender or from two.
Out play(const Fate& fate, double skew_ms = 0, bool two_senders = false, net::Route::All routes = to(true, true),
         const std::function<void(double, net::Merge&, net::Receiver&)>& meanwhile = {}) {
    std::vector<Event> all;
    for (std::size_t p = 0; p < net::kPaths; ++p) {
        const int sender = p && two_senders ? 1 : 0;
        const auto skew = static_cast<std::int64_t>((p ? skew_ms : 0) * 1e6);
        for (std::int64_t n = 0; n < static_cast<std::int64_t>(kSeconds * 48000) / per_packet; ++n) all.push_back({kStart + n * per_packet * 1000000 / 48 + skew, p, false, n, sender, true});
        for (std::int64_t n = 0; n < static_cast<std::int64_t>(kSeconds * 60000 / 1001); ++n) all.push_back({kStart + n * 1001 * 1000000 / 60 + 50000 + skew, p, true, n, sender, true});
    }
    std::stable_sort(all.begin(), all.end(), [](const Event& a, const Event& b) { return a.at < b.at; });

    profile::InputFormat f;
    f.width = f.height = 16;
    f.fps_num = 60000;
    f.fps_den = 1001;
    f.audio_channels = 1;
    net::Receiver r(f);
    net::Merge m;
    CHECK(!m.connect(routes));
    r.two_paths(net::on(routes[0]) && routes[0][0] && routes[0][1]);
    const std::vector<std::uint8_t> grey(256, 16);
    Out o;
    const auto pop = [&] {
        while (const auto u = r.pop()) {
            if (u->kind == source::Unit::Kind::Discontinuity) { o.breaks.push_back(u->text); continue; }
            const double t = u->t_s - std::floor(u->t_s / 1000) * 1000;
            if (u->kind == source::Unit::Kind::Frame) { o.pictures.push_back(std::llround(t * 1e6)); continue; }
            o.missing += static_cast<long long>(u->missing);
            for (std::size_t i = u->missing; i < u->audio.size(); ++i) o.samples[std::llround(t * 48000) + static_cast<std::int64_t>(i)] = u->audio[i];
        }
    };
    for (auto& e : all) {
        if (meanwhile) meanwhile(static_cast<double>(e.at - kStart) * 1e-9, m, r);
        if (!fate(e)) continue;
        if (e.picture) {
            net::Picture p;
            const std::int64_t s = kStart / 1000000000;
            p.rtp = static_cast<std::uint32_t>(s * 90000 + e.n * 90000 * 1001 / 60000);
            p.first_tai_ns = e.at;
            p.complete = e.complete;
            p.seq = static_cast<std::uint32_t>(0xffffff00u + e.n * 4320 + e.sender * 777);   // wraps
            p.frame = {grey.data(), 16, 16, 16};
            m.picture(e.path, p, r);
        } else {
            net::SoundPacket p;
            p.seq = static_cast<std::uint16_t>(65000 + e.n + e.sender * 12345);             // wraps
            p.rtp = static_cast<std::uint32_t>(kStart / 1000000000 * 48000 + e.n * per_packet);
            p.arrival_tai_ns = e.at;
            std::vector<double> s(static_cast<std::size_t>(per_packet));
            for (std::size_t i = 0; i < s.size(); ++i) s[i] = (e.sender ? -1 : 1) * static_cast<double>(e.n * per_packet + static_cast<std::int64_t>(i) + 1);
            p.samples = s;
            m.sound(e.path, p, r);
        }
        pop();
        o.paths = m.state(e.at);
    }
    r.finish();
    pop();
    o.n = r.counts();
    return o;
}

// Until a packet of both was seen, only the first path is heard.
bool starts(const Event& e) { return e.at - kStart < 100000000; }
double t_of(const Event& e) { return static_cast<double>(e.at - kStart) * 1e-9; }

}  // namespace

static void merge() {
    const Fate none = [](Event&) { return true; };
    const auto one = play(none, 0, false, to(true, false));
    const auto expect = [&](const char* what, const Out& o) {
        std::printf("%-58s %zu samples, %zu pictures, %lld missing, %zu breaks; lost %lld/%lld\n", what, o.samples.size(), o.pictures.size(), o.missing, o.breaks.size(),
                    o.paths[0].lost, o.paths[1].lost);
        CHECK(o == one);
        CHECK(o.n.lost == 0 && o.n.incomplete == 0);
    };
    CHECK(one.samples.size() == static_cast<std::size_t>(kSeconds * 48000) && one.pictures.size() == 479 && one.breaks.empty());
    // Apart by as much as ST 2022-7's class A allows, either way.
    for (const double skew : {0.0, 0.05, 3.0, 10.0, -0.05, -10.0}) {
        expect(("both whole, the second " + std::to_string(skew).substr(0, 5) + " ms later").c_str(), play(none, skew));
        expect("  the first dies, comes back, then the second dies", play([](Event& e) {
            const double t = t_of(e);
            return e.path ? t < 5.5 || t > 7 : t < 2 || t > 4;
        }, skew));
        // Lost here and there on both, never the same one; pictures that miss packets.
        expect("  each loses 2 % of its packets, a third of its pictures", play([](Event& e) {
            if (e.picture) { e.complete = starts(e) || e.n % 3 != static_cast<std::int64_t>(e.path); return true; }
            return starts(e) || e.n % 50 != (e.path ? 25 : 0);
        }, skew));
        // Bursts: 5 ms at a time.
        expect("  bursts", play([](Event& e) { return e.picture || starts(e) || (e.n / 40) % 9 != (e.path ? 5 : 0); }, skew));
    }
    {
        // What both lose is lost, said, and nothing else moves.
        std::mt19937 rng(7);
        std::map<std::pair<bool, std::int64_t>, int> gone;
        const auto o = play([&](Event& e) {
            const bool lost = e.n > 100 && rng() % 100 < 5;
            if (lost) ++gone[{e.picture, e.n}];
            if (e.picture) { e.complete = !lost; return true; }
            return !lost;
        }, 4);
        long long packets = 0, pictures = 0;
        for (const auto& [k, n] : gone) if (n == 2) ++(k.first ? pictures : packets);
        std::printf("5 %% lost on each at random: both lost %lld packets and %lld pictures; %lld samples missing, %lld incomplete\n", packets, pictures, o.missing, o.n.incomplete);
        CHECK(packets > 50 && pictures > 0 && o.breaks.empty());
        CHECK(o.missing == packets * per_packet && o.n.lost == packets && o.n.incomplete == pictures && o.pictures.size() == one.pictures.size() - static_cast<std::size_t>(pictures));
        bool same = true;
        for (const auto& [t, v] : o.samples) same = same && one.samples.at(t) == v;
        CHECK(same);
    }
    {
        // The second path is connected to another sender, stamped alike.
        const auto o = play(none, 0.2, true);
        CHECK(o == one && o.paths[1].foreign && !o.paths[0].foreign);
        const auto r = play(none, -0.2, true);
        CHECK(r == one && r.paths[1].foreign);
        // Only when nothing at all comes on the first is it heard, and that is a break.
        const auto cut = play([](Event& e) { return e.path || t_of(e) < 4; }, 0.2, true);
        std::printf("another sender on the second path, the first dies: %zu breaks (%s)\n", cut.breaks.size(), cut.breaks.empty() ? "" : cut.breaks[0].c_str());
        CHECK(cut.breaks.size() == 1);
        const auto from = one.samples.begin()->first;
        bool mixed = false;
        for (const auto& [t, v] : cut.samples) mixed = mixed || (v > 0) != (t - from < 4 * 48000);
        CHECK(!mixed && cut.samples.rbegin()->second < 0);
        // The sound alone of the first dies: the other sender's sound is not put under this picture.
        const auto sound = play([](Event& e) { return e.path || e.picture || t_of(e) < 4; }, 0.2, true);
        CHECK(std::all_of(sound.samples.begin(), sound.samples.end(), [](const auto& s) { return s.second > 0; }));
    }
    {
        // A path is added and the other taken away: the same stream all the while.
        int step = 0;
        const auto o = play([](Event& e) { return e.path ? t_of(e) > 2 : t_of(e) < 5; }, 1, false, to(true, false), [&](double t, net::Merge& m, net::Receiver& r) {
            if (step == 0 && t > 2) { ++step; CHECK(m.connect(to(true, true))); r.two_paths(true); }
            if (step == 1 && t > 4) { ++step; CHECK(m.connect(to(false, true))); r.two_paths(false); }
            if (step == 2 && t > 6) { ++step; CHECK(!m.connect(to(true, true, "233.252.2."))); CHECK(!m.connect(to(false, false))); CHECK(!m.connect(to(false, true))); }
        });
        CHECK(step == 3);
        expect("connected to one, to both, to the other", o);
    }
}

// The inputs say they take 1 ms packets too (BCP-004-01).
static void long_packets() {
    const auto usual = play([](Event&) { return true; }, 0, false, to(true, false));
    per_packet = 48;
    CHECK(play([](Event&) { return true; }, 0, false, to(true, false)) == usual);
    CHECK(play([](Event& e) { return e.picture || starts(e) || e.n % 10 != (e.path ? 5 : 0); }, 7) == usual);
    per_packet = 6;
}

static void anc() {
    using timecode::Timecode;
    timecode::Timecode tc;
    tc.hours = 23; tc.minutes = 59; tc.seconds = 58; tc.frames = 57; tc.nominal = 60; tc.drop = true;
    for (const int field : {-1, 0, 1}) {
        const auto b = net::anc_payload(&tc, field, 3);
        const auto back = net::read_anc_timecode(b);
        CHECK(back && back->tc.hours == 23 && back->tc.minutes == 59 && back->tc.seconds == 58 && back->tc.frames == 28 && back->tc.drop && back->field == field);
        CHECK(back && back->vitc == (field == 0 ? 1 : 2) && back->line == (field == 1 ? 571 : 9));
        CHECK(b[0] == 0 && b[1] == 3 && b[4] == 1 && b.size() % 4 == 0 && b.size() == 8u + (static_cast<unsigned>(b[2]) << 8 | b[3]));
        for (std::size_t i = 8; i < b.size() - 4; ++i) {   // one bit wrong is seen
            auto bad = b;
            bad[i] = static_cast<std::uint8_t>(bad[i] ^ 0x10);
            if (i >= 12) CHECK(!net::read_anc_timecode(bad));
        }
    }
    const auto empty = net::anc_payload(nullptr, -1);
    CHECK(empty.size() == 8 && empty[4] == 0 && !net::read_anc_timecode(empty));
}

static void whole_program(const fs::path& root) {
    const auto d = fs::temp_directory_path() / ("valid_two_paths_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(d);
    std::ofstream(d / "c.json") << R"({"input":{"type":"st2110","device":"sim-output"},
        "output":{"type":"st2110","device":"sim","format":"720p59.94","offset_ms":3,"timecode":true},"mode":"VALID","status_interval_s":1,"clock":{"ntp_server":""},
        "nmos":{"port":0,"output_video":"233.252.0.1","output_audio":"233.252.0.2"},
        "profile_dir":")" << (root / "docs" / "profiles").generic_string() << "\"}";
    auto cfg = service::load_config((d / "c.json").string());
    const auto address = [](int path, int last) { return net::Address{"233.252." + std::to_string(path) + "." + std::to_string(last), 5004, ""}; };
    for (const auto e : {net::Essence::Video, net::Essence::Audio, net::Essence::Ancillary}) {
        const int last = static_cast<int>(e) + 1;
        cfg.output_route->set(e, {address(0, last), address(1, last)});
        if (e != net::Essence::Ancillary) cfg.inputs[0].route->set(e, {address(0, last), address(1, last)}, net::SoundFormat{16, 24, 0.125});
    }

    // Both paths lose 2 % each from the fourth second on; 20-28 s only blue is there, 36-44 s only red.
    const auto t0 = std::chrono::steady_clock::now();
    const auto now = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    std::mutex m;
    std::map<std::tuple<net::Essence, int, std::string>, long long> sent;
    std::map<std::uint32_t, net::AncTimecode> codes;
    std::vector<std::uint32_t> pictures;
    long long cut = 0;
    net::shared_wire()->weather([&](net::SimWire::Item& i) {
        const double t = now();
        std::lock_guard<std::mutex> lk(m);
        ++sent[{i.kind, i.path, i.to ? i.to->group : ""}];
        if (i.path == 0 && i.kind == net::Essence::Video) pictures.push_back(i.rtp);
        if (i.path == 0 && i.kind == net::Essence::Ancillary)
            if (const auto tc = net::read_anc_timecode(i.anc)) codes.emplace(i.rtp, *tc);
        if ((i.path == 0 && t > 20 && t < 28) || (i.path == 1 && t > 36)) { ++cut; return false; }
        if (t < 4 || (t > 20 && t < 29) || t > 36) return true;   // a new path, or one that is back, is heard once a packet of both was seen
        if (i.kind == net::Essence::Video) { i.complete = i.seq / 2880 % 4 != static_cast<unsigned>(i.path); return true; }
        return i.seq % 50 != (i.path ? 25u : 0u);
    });
    std::atomic<bool> stop{false};
    const auto out = service::open_output(cfg);
    const auto in = service::open_source(cfg.inputs[0], &stop);
    std::ostringstream log;
    std::thread timer([&] { std::this_thread::sleep_for(44s); stop = true; });
    const auto sum = service::run(cfg, std::vector<source::Source*>{in.get()}, {&log}, stop, nullptr, out.get());
    timer.join();
    net::shared_wire()->weather({});
    CHECK(sum.exit_code == 0);
    if (sum.exit_code) { std::printf("%s\n", log.str().c_str()); return; }

    std::istringstream is(log.str());
    int right = 0, wrong = 0;
    double worst = 0;
    std::vector<int> locked;
    json::Value last;
    for (std::string l; std::getline(is, l);) {
        const auto v = json::parse(l);
        if (v.string("type") == "event") std::printf("  %s\n", v.string("text").value_or("").c_str());
        if (v.string("type") == "measurement" && v.string("status") == "LOCKED") {
            const double off = std::abs(v.number("raw_ms").value_or(NAN) - 2.9896);
            worst = std::max(worst, off);
            ++(off < 0.005 ? right : wrong);
        }
        if (v.string("type") != "status") continue;
        int n = 0;
        for (const auto& ch : v.find("channels")->as_array()) n += ch.string("status") == "LOCKED";
        locked.push_back(n);
        last = v;
    }
    std::printf("%d LOCKED readings right, %d wrong, furthest off %.4f ms; %lld packets and pictures cut; LOCKED each second:", right, wrong, worst, cut);
    for (const int n : locked) std::printf(" %d", n);
    std::printf("\n%s\n", json::dump(*last.find("network")).c_str());
    CHECK(right > 100 && wrong == 0 && cut > 100000);
    bool was = false;
    for (const int n : locked) { was = was || n == 16; CHECK(!was || n == 16); }   // once LOCKED, always
    CHECK(was && last.number("discontinuities") == 0.0 && last.number("audio_filled") == 0.0);
    const auto* net = last.find("network");
    CHECK(net->number("sound_lost") == 0.0 && net->number("pictures_incomplete") == 0.0);
    const auto& paths = net->find("paths")->as_array();
    CHECK(paths.size() == 2 && paths[0].find("up")->as_bool() && !paths[1].find("up")->as_bool() && !paths[0].find("foreign")->as_bool() && !paths[1].find("foreign")->as_bool());

    // Every stream on both paths, and the timecode with each picture, one on from the last.
    for (const auto& [k, count] : sent) std::printf("  %d on path %d to %s: %lld\n", static_cast<int>(std::get<0>(k)), std::get<1>(k), std::get<2>(k).c_str(), count);
    CHECK(sent.size() == 6);
    long long steps = 0, odd = 0;
    std::optional<long long> before;
    for (std::size_t n = 2 * static_cast<std::size_t>(cfg.output_preroll_frames); n < pictures.size(); ++n) {   // the ones made before the start do not know their time exactly
        const auto& rtp = pictures[n];
        const auto it = codes.find(rtp);
        if (it == codes.end()) { ++odd; std::printf("  no timecode with picture %u of %zu\n", static_cast<unsigned>(n), pictures.size()); before.reset(); continue; }
        const auto& c = it->second;
        const long long of_day = ((c.tc.hours * 60LL + c.tc.minutes) * 60 + c.tc.seconds) * 60 + c.tc.frames * 2 + (c.vitc == 2);
        if (before) {
            ++steps;
            const long long by = of_day - *before;
            if (by != 1 && !(by == 5 && c.tc.seconds == 0) && of_day != 0) { ++odd; std::printf("  timecode %s with picture %u after %lld numbers\n", c.tc.text().c_str(), static_cast<unsigned>(n), by); }   // drop frame leaves four numbers out
        }
        before = of_day;
    }
    std::printf("timecode with %zu pictures: %lld steps, %lld odd\n", pictures.size(), steps, odd);
    CHECK(steps > 2000 && odd == 0);
    fs::remove_all(d);
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 2 && std::string(argv[1]) == "service") whole_program(argv[2]);
    else { merge(); long_packets(); anc(); }
    std::printf("two paths: %s\n", failures ? "FAIL" : "all checks passed");
    return failures ? 1 : 0;
}
