// The generator's output on a simulated network (valid/net/sim_output.hpp),
// received by an input.
//
//   test_sim_output <profiles dir> picture | readings | interlaced | timing
//
//  picture   every picture arrives as it was made, and every sample.
//  readings  the reader reads through output, network and receiver what it
//            reads from the generator directly.
//  interlaced  1080i59.94 reads as 1080p59.94 does; an input opened for another
//            format follows it.
//  timing    in real time: pictures leave on the PTP grid, the QR code's time
//            and the timecode are those of the moment each one leaves, and a
//            sender that runs dry starts picture and sound anew together.
#include "valid/live.hpp"
#include "valid/net/sim_output.hpp"
#include "valid/playout/generator_output.hpp"
#include "valid/playout/v210.hpp"
#include "valid/profile.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/utc.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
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

static profile::InputFormat input_format(const gen::VideoFormat& v, int channels = 16) {
    profile::InputFormat f;
    f.width = v.width;
    f.height = v.height;
    f.fps_num = v.fps_num * v.fields();
    f.fps_den = v.fps_den;
    f.progressive = !v.interlaced;
    f.by_field = v.interlaced;
    f.audio_channels = channels;
    return f;
}

struct Loop {
    std::shared_ptr<net::SimWire> wire = std::make_shared<net::SimWire>();
    std::unique_ptr<net::NetSource> in;                    // listens before anything is sent
    std::unique_ptr<playout::GeneratorOutput> out;
    Loop(const gen::GeneratorConfig& g, bool realtime, int channels = 16, const char* opened_for = nullptr) {
        in = std::make_unique<net::NetSource>(std::make_unique<net::WirePort>(wire, input_format(opened_for ? gen::find_format(opened_for) : g.format, channels)));
        playout::PlayoutOptions o;
        o.name = "simulated";
        o.open = [w = wire, realtime] {
            net::SimSendOptions s;
            s.realtime = realtime;
            return std::make_unique<net::SimOutput>(w, s);
        };
        out = std::make_unique<playout::GeneratorOutput>(g, o);
    }
};

static void picture() {
    for (const char* name : {"720p59.94", "1080p25", "1080i59.94"}) {
        gen::GeneratorConfig g;
        g.format = gen::find_format(name);
        g.show_qr = false;   // its time is not the same twice
        gen::Generator want(g);
        Loop l(g, false, 5);
        const int W = g.format.width, H = g.format.height;
        const long rb = playout::v210_row_bytes(W);
        std::vector<std::uint8_t> v210(static_cast<std::size_t>(rb) * H), luma(static_cast<std::size_t>(W) * H);
        std::vector<std::int32_t> pcm;
        long long pictures = 0, wrong = 0, samples = 0, wrong_sound = 0;
        double worst_t = 0, base = NAN;   // stream time starts at a whole second of TAI
        while (pictures < 130) {
            const auto u = l.in->next();
            if (std::isnan(base)) base = std::round(u.t_s);
            if (u.kind == source::Unit::Kind::Frame) {
                playout::pack_rows(want.video_frame(pictures / g.format.fields()), 0, H, v210.data(), rb);
                playout::unpack_luma8(v210.data(), rb, W, H, luma.data(), g.format.interlaced ? static_cast<int>(pictures % 2) : -1);
                wrong += !std::equal(luma.begin(), luma.end(), u.frame.data);
                worst_t = std::max(worst_t, std::abs(u.t_s - base - static_cast<double>(pictures) * g.format.fps_den / (g.format.fps_num * g.format.fields())));
                ++pictures;
            } else if (u.kind == source::Unit::Kind::Audio) {
                const auto n = static_cast<long long>(u.audio.size()) / u.channels;
                CHECK(u.channels == 5 && u.missing == 0);
                pcm.resize(static_cast<std::size_t>(n) * gen::kChannels);
                want.audio_s32(samples, n, pcm.data());
                worst_t = std::max(worst_t, std::abs(u.t_s - base - static_cast<double>(samples) / 48000));
                for (long long i = 0; i < n; ++i)
                    for (int c = 0; c < 5; ++c)
                        wrong_sound += u.audio[static_cast<std::size_t>(i * 5 + c)] != pcm[static_cast<std::size_t>(i * gen::kChannels + c)] / 2147483648.0;
                samples += n;
            } else {
                CHECK(!"no other unit");
                break;
            }
        }
        std::printf("%s: %lld pictures, %lld wrong; %lld samples, %lld wrong; times within %.6f us\n", name, pictures, wrong, samples, wrong_sound, worst_t * 1e6);
        CHECK(wrong == 0 && wrong_sound == 0 && samples > 48000 * 2 && worst_t < 1e-8);
    }
}

struct Read {
    int locked = 0, resets = 0;
    double lo = 1e9, hi = -1e9;
};
static Read read(const std::string& dir, source::Source& src, double end, const char* name = "/valid8_720p5994.json") {
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + name);
    cfg.audio_tolerance_s = 0.5 / 48000;
    live::Analyzer an(cfg);
    Read r;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End || u.t_s > end) break;
        if (u.kind == source::Unit::Kind::Frame) an.push_frame(u.frame, u.t_s);
        else if (u.kind == source::Unit::Kind::Audio) an.push_audio(u.audio, u.channels, u.t_s);
        else an.discontinuity(u.text, u.t_s);
        for (const auto& e : an.take_events()) r.resets += e.text.starts_with("discontinuity");
        for (const auto& m : an.take_measurements()) {
            if (m.status != analysis::Status::Locked) continue;
            ++r.locked;
            r.lo = std::min(r.lo, m.delta_ms);
            r.hi = std::max(r.hi, m.delta_ms);
        }
    }
    std::printf("%d LOCKED readings, %.4f to %.4f ms, %d resets\n", r.locked, r.lo, r.hi, r.resets);
    return r;
}

static void readings(const std::string& dir) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions lo;
    lo.realtime = false;
    gen::LoopbackSource direct(g, lo);
    const auto a = read(dir, direct, 40);
    Loop l(g, false);
    const auto b = read(dir, *l.in, 40);
    CHECK(a.locked >= 80 && std::abs(b.locked - a.locked) <= 16 && b.resets == 0);
    CHECK(std::abs(a.lo - b.lo) < 0.001 && std::abs(a.hi - b.hi) < 0.001);
}

// The same generator in 1080p59.94 and in 1080i59.94: one reading.
static void interlaced(const std::string& dir) {
    gen::GeneratorConfig p, i;
    p.format = gen::find_format("1080p59.94");
    i.format = gen::find_format("1080i59.94");
    p.audio.global_offset_ms = i.audio.global_offset_ms = 5;
    Read a, b;
    { Loop l(p, false); a = read(dir, *l.in, 40, "/valid8_1080p5994.json"); }
    { Loop l(i, false); b = read(dir, *l.in, 40, "/valid8_1080p5994.json"); }
    CHECK(a.locked >= 80 && std::abs(b.locked - a.locked) <= 16 && b.resets == 0);
    CHECK(std::abs(a.lo - 4.9896) < 0.005 && std::abs(a.lo - b.lo) < 0.005 && std::abs(a.hi - b.hi) < 0.005);
    // An input opened for another format follows it.
    for (const char* opened : {"1080p59.94", "720p59.94", "1080p29.97"}) {
        Loop l(i, false, 16, opened);
        source::Unit u;
        int pictures = 0, before = 0;
        double last = NAN;
        while (pictures < 60) {
            u = l.in->next();
            if (u.format) { CHECK(u.format->video_key() == "1920x1080i59.94" && u.format->by_field); before = 1; pictures = 0; }
            if (u.kind != source::Unit::Kind::Frame) continue;
            if (before && pictures > 1) CHECK(std::abs(u.t_s - last - 1001 / 60000.0) < 1e-6);
            last = u.t_s;
            if (++pictures > 30 && !before) break;
        }
        std::printf("opened for %s: %s\n", opened, l.in->format().video_key().c_str());
        CHECK(before && l.in->format().video_key() == "1920x1080i59.94" && std::abs(l.in->transport().offset_us) < 12);
    }
}

static void timing(const char* format) {
    gen::GeneratorConfig g;
    g.format = gen::find_format(format);
    g.timecode = true;
    {
        Loop l(g, true);
        long long pictures = 0;
        while (pictures < 400) pictures += l.in->next().kind == source::Unit::Kind::Frame;
        const auto grid = l.in->transport();
        const auto n = l.in->counts();
        const auto st = l.out->stats();
        std::printf("grid %+.2f us; %lld packets, %lld lost; %lld pictures late; QR time from PTP: %d\n", grid.offset_us, n.packets, n.lost, st.late, st.qr_time_ptp);
        CHECK(std::abs(grid.offset_us) < 12 && n.lost == 0 && n.jumps == 0);
        CHECK(st.qr_time_ptp && st.error.empty() && st.reopens == 0);
        // Picture 0 left at a common moment of picture and sample on the grid.
        // One every 8008 samples, 500500000 / 3 ns. In whole numbers: a double,
        // which long double is on Windows, holds today's time to 256 ns only.
        const std::int64_t tai = st.qr_utc_frame0_ns + 37000000000LL;
        const std::int64_t thirds = tai * 3 % 500500000;
        const double us = static_cast<double>(std::min<std::int64_t>(thirds, 500500000 - thirds)) / 3000;
        std::printf("picture 0's time is %.4f us from the grid\n", us);
        CHECK(us < 0.01);
        // Each picture carries the time of day of its own moment.
        const auto tcs = l.wire->timecodes();
        int counted = 0, wrong = 0;
        for (std::size_t i = 1; i < tcs.size(); ++i) wrong += tcs[i].first != tcs[i - 1].first + 1;
        for (const auto& [k, tc] : tcs) {
            if (k < 120 / g.format.fields()) continue;   // set by the clock at first, by PTP from then on
            const auto utc = st.qr_utc_frame0_ns + static_cast<std::int64_t>(std::llround(static_cast<long double>(k) * 1e9L * g.format.fps_den / g.format.fps_num));
            const double local = std::fmod(static_cast<double>(utc / 1000000) / 1000 + static_cast<double>(timecode::local_offset_s(utc)), 86400.0);
            const double said = tc.hours * 3600 + tc.minutes * 60 + tc.seconds;
            double d = local - said;
            if (d < -43200) d += 86400;
            if (d > 43200) d -= 86400;
            ++counted;
            wrong += d < -0.2 || d > 1.2;
        }
        std::printf("%zu timecodes, %d compared, %d wrong\n", tcs.size(), counted, wrong);
        CHECK(counted > 200 / g.format.fields() - 20 && wrong == 0);
    }
    {
        // Fed by hand, and no longer after 20 pictures.
        auto wire = std::make_shared<net::SimWire>();
        net::SimOutput out(wire);
        const auto mode = playout::find_mode("720p59.94");
        out.enable(mode, 2);
        const long rb = playout::v210_row_bytes(mode.width);
        const std::vector<std::uint8_t> grey(static_cast<std::size_t>(rb) * mode.height, 0x40);
        const std::vector<std::int32_t> quiet(2 * 801);
        const auto S = [](std::int64_t k) { return k * 48000 * 1001 / 60000; };
        std::atomic<int> displayed{0};
        out.on_completion([&](std::int64_t, playout::Completion c, std::optional<std::uint32_t>) { displayed += c == playout::Completion::Displayed; });
        const auto feed = [&](std::int64_t k) {
            out.schedule_audio(quiet.data(), static_cast<long>(S(k + 1) - S(k)), S(k));
            out.schedule_frame(grey.data(), rb, k, nullptr);
        };
        for (int k = 0; k < 20; ++k) feed(k);
        out.start(0);
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        std::string said;
        try {
            feed(20);
        } catch (const playout::OutputError& e) {
            said = e.what();
        }
        std::printf("%d pictures left, then: %s\n", displayed.load(), said.c_str());
        CHECK(displayed == 20 && said.find("ran out of sound") != std::string::npos);
    }
}

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const std::string what = argv[2];
    if (what == "picture") picture();
    else if (what == "readings") readings(argv[1]);
    else if (what == "interlaced") interlaced(argv[1]);
    else if (what == "timing") { timing("720p59.94"); timing("1080i59.94"); }
    else return 2;
    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
