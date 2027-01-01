// Something changes in the picture round the clock: text that comes, goes,
// blinks or counts, or the brightness. The flash is measured against that part
// of the picture, so each of these was read as a flash, and readings were up to
// 1.5 s wrong, LOCKED (FINDINGS 6.27). Also a picture that loses its clock hand
// and keeps its flash (read from the flash), and one whose hand turns slower
// than its flashes repeat (shown, not LOCKED).
//
//   test_text_near_clock <docs/profiles dir> [case]
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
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

constexpr int W = 1280, H = 720;
using Picture = std::vector<std::uint8_t>;

struct Result {
    int readings = 0, locked = 0, late_locked = 0;   // late: in the last 12 s
    double worst = 0, worst_any = 0;                 // ms, of the LOCKED ones and of all
    std::string method;
};

// Runs the built-in signal, `edit` changing each picture before it is read.
static Result run(const std::string& dir, double end, const std::function<void(Picture&, double)>& edit) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    gen::LoopbackSource src(g, o);
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    live::Analyzer an(cfg);
    Picture pic(std::size_t(W) * H);
    Result r;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            if (u.t_s >= end) break;
            for (int y = 0; y < H; ++y) std::copy_n(u.frame.data + y * u.frame.stride, W, &pic[std::size_t(y) * W]);
            edit(pic, u.t_s);
            an.push_frame(video::Frame{pic.data(), W, H, W}, u.t_s);
        } else if (u.kind == source::Unit::Kind::Audio) {
            an.push_audio(u.audio, u.channels, u.t_s);
        }
        for (const auto& m : an.take_measurements()) {
            ++r.readings;
            r.worst_any = std::max(r.worst_any, std::abs(m.delta_ms));
            if (m.status != analysis::Status::Locked) continue;
            ++r.locked;
            r.late_locked += m.audio_epoch_s > end - 12;
            r.worst = std::max(r.worst, std::abs(m.delta_ms));
        }
        an.take_events();
    }
    r.method = an.snapshot().video_method;
    std::printf("  %d readings, %d LOCKED (%d in the last 12 s), worst LOCKED %.4f ms, worst of all %.4f ms, read from: %s\n",
                r.readings, r.locked, r.late_locked, r.worst, r.worst_any, r.method.c_str());
    return r;
}

// Letters, near enough: white bars with black between them.
static void text(Picture& p, int x0, int y0, int w, int h) {
    for (int y = y0; y < y0 + h; ++y)
        for (int x = x0; x < x0 + w; ++x) p[std::size_t(y) * W + x] = (x - x0) / 8 % 2 ? 16 : 235;
}
// Between 1.2 and 1.8 ring radii (136 px) below the clock, and a smaller one.
static void line(Picture& p) { text(p, 440, 530, 400, 50); }
static void small_line(Picture& p) { text(p, 540, 540, 160, 28); }

static void steady(const Result& r) {
    CHECK(r.worst < 0.1);
    CHECK(r.late_locked > 0);
}

// Comes once and stays, at several moments before, in and after a flash (13.013 s).
static void appears(const std::string& dir) {
    for (const double at : {12.1, 12.76, 13.0, 13.1}) {
        std::printf("text from %.2f s on\n", at);
        steady(run(dir, 34, [&](Picture& p, double t) { if (t >= at) line(p); }));
    }
}
static void repeating(const std::string& dir, double every, double on, void (*draw)(Picture&)) {
    std::printf("text for %.2f s, every %.3f s\n", on, every);
    steady(run(dir, 44, [&](Picture& p, double t) { if (t >= 11 && std::fmod(t - 11, every) < on) draw(p); }));
}
static void captions(const std::string& dir) {
    repeating(dir, 5, 2, line);
    repeating(dir, 7, 3, line);
    repeating(dir, 2.002, 1, line);
}
// Twice in a flash's width or so. LOCKED may go when no flash is clean for long.
static void blinks(const std::string& dir) {
    std::printf("text blinking 3 times a second\n");
    const auto r = run(dir, 44, [&](Picture& p, double t) { if (t >= 11 && std::fmod(t - 11, 0.3) < 0.15) small_line(p); });
    CHECK(r.locked > 0);
    CHECK(r.worst_any < 0.1);
}
// Once a second: four of them are a cycle, to 4 ms.
static void seconds(const std::string& dir) {
    std::printf("text blinking once a second\n");
    const auto r = run(dir, 44, [&](Picture& p, double t) { if (t >= 11 && std::fmod(t - 11, 1.0) < 0.5) line(p); });
    CHECK(r.locked > 0);
    CHECK(r.worst_any < 0.1);
}
static void on_disc(const std::string& dir) {
    std::printf("text on the clock's disc for 2 s, every 5 s\n");
    steady(run(dir, 44, [&](Picture& p, double t) { if (t >= 11 && std::fmod(t - 11, 5) < 2) text(p, 610, 350, 60, 24); }));
}
static void bright(Picture& p, double m) {
    for (auto& v : p) v = std::uint8_t(std::clamp(16 + (v - 16) * m + 0.5, 0.0, 255.0));
}
static void fade(const std::string& dir) {
    std::printf("30 %% darker for 1 s\n");
    steady(run(dir, 36, [&](Picture& p, double t) { if (t > 20 && t < 21) bright(p, 0.7); }));
}
static void gain_step(const std::string& dir) {
    std::printf("20 %% darker from 12.76 s on\n");
    steady(run(dir, 34, [&](Picture& p, double t) { if (t > 12.76) bright(p, 0.8); }));
}

// The ring and its hand covered from 30 s on, the flash left: an older signal.
static void hide_hand(Picture& p) {
    for (int y = 180; y < 540; ++y)
        for (int x = 460; x < 820; ++x) {
            const double d = std::hypot(x - 639.5, y - 359.5);
            if (d > 90 && d < 170) p[std::size_t(y) * W + x] = 60;
        }
}
static void flash_only(const std::string& dir, const std::function<void(Picture&)>& edit) {
    const auto r = run(dir, 70, [&](Picture& p, double t) {
        if (t >= 30) hide_hand(p);
        edit(p);
    });
    CHECK(r.method == "flash");
    CHECK(r.late_locked > 0);
    CHECK(r.worst < 2.0);   // the flash alone, without the hand's averaging
}
static void no_hand(const std::string& dir) {
    std::printf("no hand from 30 s on\n");
    flash_only(dir, [](Picture&) {});
}

// As an older card's recording (Old Valid.mov): no hand, a shallow flash, and a
// brightness that is another on every other picture. Nothing changes beside a
// flash there: it was left out for that, and the recording no longer read.
static void flicker(const std::string& dir) {
    for (const bool hand : {true, false}) {
        std::printf("every other picture brighter, a shallow flash, %s hand from 30 s on\n", hand ? "a" : "no");
        long long n = 0;
        const auto r = run(dir, 70, [&](Picture& p, double t) {
            ++n;
            if (t < 30) return;
            for (int y = 180; y < 540; ++y)
                for (int x = 460; x < 820; ++x) {
                    const double d = std::hypot(x - 639.5, y - 359.5);
                    auto& v = p[std::size_t(y) * W + x];
                    if (!hand && d > 90 && d < 170) v = 60;
                    if (d < 68) v = std::uint8_t(std::min(255, 50 + v * 2 / 3 + (n % 2 && (x + 2 * y) % 5 < 2)));
                }
        });
        CHECK(r.method == (hand ? "hand" : "flash"));
        CHECK(r.late_locked > 0);
        CHECK(r.worst < 0.1);
    }
}

// From 30 s on the hand turns 1 % slower than the flashes repeat.
static void disagree(const std::string& dir) {
    std::printf("a hand that turns 1 %% slower than the flash repeats, from 30 s on\n");
    const auto r = run(dir, 70, [](Picture& p, double t) {
        if (t < 30) return;
        // The ring turned back about its centre by what it lags.
        const double lag = (t - 30) * 0.01 * 360.0 / 4.004 * 3.14159265358979 / 180.0, c = std::cos(lag), s = std::sin(lag);
        const Picture was = p;
        for (int y = 180; y < 540; ++y)
            for (int x = 460; x < 820; ++x) {
                const double dx = x - 639.5, dy = y - 359.5, d = std::hypot(dx, dy);
                if (d < 90 || d > 170) continue;
                const int fx = int(std::lround(639.5 + c * dx - s * dy)), fy = int(std::lround(359.5 + s * dx + c * dy));
                p[std::size_t(y) * W + x] = was[std::size_t(fy) * W + fx];
            }
    });
    CHECK(r.locked > 0);         // before it
    CHECK(r.late_locked == 0);
}

// What a processor in the chain may do to the picture, from the start on and
// put on air at 20 s. The clock stays where it is.
static void curve(Picture& p, const std::function<double(double)>& f) {
    std::uint8_t lut[256];
    for (int i = 0; i < 256; ++i) lut[i] = std::uint8_t(std::clamp(f((i - 16) / 219.0) * 219 + 16.5, 0.0, 255.0));
    for (auto& v : p) v = lut[v];
}
// Each pixel moved away from the mean of the 5 x 5 round it (amount > 0:
// sharper, with the edges overshooting; -1: that mean).
static void sharpen(Picture& p, double amount) {
    const Picture was = p;
    for (int y = 170; y < 550; ++y)
        for (int x = 450; x < 830; ++x) {
            int sum = 0;
            for (int j = -2; j <= 2; ++j)
                for (int i = -2; i <= 2; ++i) sum += was[std::size_t(y + j) * W + x + i];
            const double v = was[std::size_t(y) * W + x];
            p[std::size_t(y) * W + x] = std::uint8_t(std::clamp(v + amount * (v - sum / 25.0) + 0.5, 0.0, 255.0));
        }
}
static std::function<void(Picture&)> with_gamma(double g) {
    return [g](Picture& p) { curve(p, [g](double v) { return v <= 0 ? v : std::pow(v, g); }); };
}
static void processed(const std::string& dir) {
    const struct { const char* name; double at; std::function<void(Picture&)> edit; } all[] = {
        {"gamma 0.5", 20, with_gamma(0.5)}, {"gamma 2", 20, with_gamma(2.0)}, {"gamma 2", 0, with_gamma(2.0)},
        {"sharper", 20, [](Picture& p) { sharpen(p, 3); }}, {"softer", 20, [](Picture& p) { sharpen(p, -1); }},
        {"half the contrast, black raised", 20, [](Picture& p) { curve(p, [](double v) { return 0.2 + 0.5 * v; }); }},
        {"black crushed, white clipped", 20, [](Picture& p) { curve(p, [](double v) { return std::clamp(1.4 * v - 0.2, 0.0, 1.0); }); }},
    };
    for (const auto& c : all) {
        std::printf("%s from %.0f s on\n", c.name, c.at);
        steady(run(dir, 36, [&](Picture& p, double t) { if (t >= c.at) c.edit(p); }));
    }
}
// The same with the flash alone.
static void processed_flash(const std::string& dir) {
    std::printf("no hand from 30 s on, gamma 0.5\n");
    flash_only(dir, with_gamma(0.5));
    std::printf("no hand from 30 s on, gamma 2\n");
    flash_only(dir, with_gamma(2.0));
    std::printf("no hand from 30 s on, sharper\n");
    flash_only(dir, [](Picture& p) { sharpen(p, 3); });
    std::printf("no hand from 30 s on, softer\n");
    flash_only(dir, [](Picture& p) { sharpen(p, -1); });
}

// A timecode that runs all the time, below the clock: white digits of seven
// bars, 8 % of the picture high. It was up to 4.6 ms wrong, LOCKED, and 11 ms on
// a black box (FINDINGS 6.28).
static void digits(Picture& p, double t, int top, int h, bool box) {
    static const int bars[10] = {0x77, 0x24, 0x5d, 0x6d, 0x2e, 0x6b, 0x7b, 0x25, 0x7f, 0x6f};   // top, upper left, upper right, middle, lower left, lower right, bottom
    const int w = h * 55 / 100, thick = std::max(2, h / 7), step = h * 3 / 4, gap = h * 3 / 10;
    const auto fill = [&](int x0, int y0, int x1, int y1, int v) {
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) p[std::size_t(y) * W + x] = std::uint8_t(v);
    };
    const long long f = std::llround(t * 60000 / 1001) / 2, s = f / 30;
    const int d[8] = {1, 0, 4, 7, int(s % 60 / 10), int(s % 10), int(f % 30 / 10), int(f % 30 % 10)};
    const int wide = 8 * step + 3 * gap;
    int x = W / 2 - wide / 2;
    if (box) fill(x - h / 6, top - h / 6, x + wide + h / 6, top + h + h / 6, 0);
    for (int i = 0; i < 8; ++i) {
        const int b = bars[d[i]], mid = top + h / 2;
        if (b & 1) fill(x, top, x + w, top + thick, 255);
        if (b & 2) fill(x, top, x + thick, mid, 255);
        if (b & 4) fill(x + w - thick, top, x + w, mid, 255);
        if (b & 8) fill(x, mid - thick / 2, x + w, mid + thick - thick / 2, 255);
        if (b & 16) fill(x, mid, x + thick, top + h, 255);
        if (b & 32) fill(x + w - thick, mid, x + w, top + h, 255);
        if (b & 64) fill(x, top + h - thick, x + w, top + h, 255);
        x += step + (i % 2 ? gap : 0);
    }
}
static void running_timecode(const std::string& dir) {
    for (const bool box : {false, true}) {
        std::printf("timecode running below the clock%s\n", box ? ", on a black box" : "");
        steady(run(dir, 30, [&](Picture& p, double t) { digits(p, t, 530, 57, box); }));
    }
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const std::string only = argc > 2 ? argv[2] : "";
    const struct { const char* name; void (*run)(const std::string&); } cases[] = {
        {"appears", appears}, {"captions", captions}, {"blinks", blinks}, {"seconds", seconds}, {"on_disc", on_disc},
        {"fade", fade}, {"gain_step", gain_step}, {"no_hand", no_hand}, {"flicker", flicker}, {"disagree", disagree},
        {"processed", processed}, {"processed_flash", processed_flash}, {"timecode", running_timecode},
    };
    int ran = 0;
    for (const auto& c : cases)
        if (only.empty() || only == c.name) c.run(argv[1]), ++ran;
    if (!ran) return 2;
    std::printf(failures ? "%d FAILED\n" : "all ok\n", failures);
    return failures ? 1 : 0;
}
