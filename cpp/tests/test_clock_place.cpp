// Where the clock is, and a signal without one (FINDINGS 6.28). A picture up
// to 20 % of the ring radius off the centre is read, also one that moves
// there while it is read; farther out nothing is read, until it is back. A
// signal with its flash but without a circle is found and read at a start.
//
//   test_clock_place <docs/profiles dir> [case]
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
constexpr double R = 136.5;   // the ring's radius

struct Reading { double t, ms; bool locked; };
struct Result {
    std::vector<Reading> all;
    int off_center = 0;   // times it was said
    std::string method;
    int locked(double from, double to) const {
        return int(std::count_if(all.begin(), all.end(), [&](const Reading& r) { return r.locked && r.t >= from && r.t < to; }));
    }
    double worst() const {
        double w = 0;
        for (const auto& r : all) w = std::max(w, std::abs(r.ms));
        return w;
    }
};

// shift: how far right and down the picture is, in ring radii, at a time.
static Result run(const std::string& dir, double end, gen::CircleMode circle, const std::function<std::pair<double, double>(double)>& shift) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    g.clock.circle = circle;
    gen::LoopbackOptions o;
    o.realtime = false;
    gen::LoopbackSource src(g, o);
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    live::Analyzer an(cfg);
    std::vector<std::uint8_t> pic(std::size_t(W) * H);
    Result r;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            if (u.t_s >= end) break;
            const auto [sx, sy] = shift(u.t_s);
            const int dx = int(std::lround(sx * R)), dy = int(std::lround(sy * R));
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    const int fx = x - dx, fy = y - dy;
                    pic[std::size_t(y) * W + x] = fx < 0 || fy < 0 || fx >= W || fy >= H ? 0 : u.frame.at(fx, fy);
                }
            an.push_frame(video::Frame{pic.data(), W, H, W}, u.t_s);
        } else if (u.kind == source::Unit::Kind::Audio) {
            an.push_audio(u.audio, u.channels, u.t_s);
        }
        for (const auto& m : an.take_measurements()) r.all.push_back({m.audio_epoch_s, m.delta_ms, m.status == analysis::Status::Locked});
        for (const auto& e : an.take_events()) r.off_center += e.text.find("off centre") != std::string::npos;
    }
    r.method = an.snapshot().video_method;
    std::printf("  %zu readings, worst %.4f ms, read from: %s, off centre said %d times\n", r.all.size(), r.worst(), r.method.c_str(), r.off_center);
    return r;
}
static Result from(const std::string& dir, double end, double at, double x, double y) {
    std::printf("%.2f, %.2f ring radii off the centre from %.0f s on\n", x, y, at);
    return run(dir, end, gen::CircleMode::Blits, [=](double t) { return t >= at ? std::pair{x, y} : std::pair{0.0, 0.0}; });
}

static void read(const Result& r, double end) {
    CHECK(r.worst() < 0.1);
    CHECK(r.locked(end - 8, end) > 0);
    CHECK(r.off_center == 0);
}
static void small_move(const std::string& dir) {
    read(from(dir, 46, 14, 0.1, 0), 46);
    read(from(dir, 46, 14, 0, 0.2), 46);
}
static void small_start(const std::string& dir) {
    read(from(dir, 30, 0, 0.2, 0), 30);
    read(from(dir, 30, 0, -0.14, -0.14), 30);
}
static void far_start(const std::string& dir) {
    for (const auto& [x, y] : {std::pair{0.3, 0.0}, std::pair{0.0, 0.6}}) {
        const auto r = from(dir, 60, 0, x, y);
        CHECK(r.all.empty());
        CHECK(r.off_center == 1);
    }
}
// Away for a minute, then back.
static void far_move(const std::string& dir) {
    for (const double x : {0.3, 0.5}) {
        std::printf("%.1f ring radii off from 14 to 74 s\n", x);
        const auto r = run(dir, 108, gen::CircleMode::Blits, [=](double t) { return std::pair{t >= 14 && t < 74 ? x : 0.0, 0.0}; });
        CHECK(r.worst() < 0.1);
        CHECK(r.locked(18, 74) == 0);
        CHECK(r.locked(100, 108) > 0);
    }
}
static void no_circle(const std::string& dir) {
    for (const auto mode : {gen::CircleMode::Off, gen::CircleMode::Bounce}) {
        std::printf("circle: %s\n", gen::circle_mode_name(mode));
        const auto r = run(dir, 40, mode, [](double) { return std::pair{0.0, 0.0}; });
        CHECK(r.method == "flash");
        CHECK(r.worst() < 0.1);
        CHECK(r.locked(32, 40) > 0);
    }
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const std::string only = argc > 2 ? argv[2] : "";
    const struct { const char* name; void (*run)(const std::string&); } cases[] = {
        {"small_move", small_move}, {"small_start", small_start}, {"far_start", far_start}, {"far_move", far_move}, {"no_circle", no_circle},
    };
    int ran = 0;
    for (const auto& c : cases)
        if (only.empty() || only == c.name) c.run(argv[1]), ++ran;
    if (!ran) return 2;
    std::printf(failures ? "%d FAILED\n" : "all ok\n", failures);
    return failures ? 1 : 0;
}
