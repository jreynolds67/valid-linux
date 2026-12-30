// Timecode (valid/timecode.hpp): the labels of ST 12-1, how the count follows
// the clock, and what leaves GeneratorOutput with each picture (simulated network).
#include "sim_loop.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/utc.hpp"
#include "valid/timecode.hpp"

#include <chrono>
#include <cstdio>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <thread>

using namespace valid;
using timecode::Counter;
using timecode::label;

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

static void labels() {
    CHECK(label(1799, 30000, 1001).text() == "00:00:59;29");
    CHECK(label(1800, 30000, 1001).text() == "00:01:00;02");
    CHECK(label(17981, 30000, 1001).text() == "00:09:59;29");
    CHECK(label(17982, 30000, 1001).text() == "00:10:00;00");
    CHECK(label(107892, 30000, 1001).text() == "01:00:00;00");
    CHECK(label(2589407, 30000, 1001).text() == "23:59:59;29");
    CHECK(label(2589408, 30000, 1001).text() == "00:00:00;00");
    CHECK(label(3600, 60000, 1001).text() == "00:01:00;04");
    CHECK(label(5178815, 60000, 1001).text() == "23:59:59;59");
    CHECK(label(86400 * 24 - 1, 24000, 1001).text() == "23:59:59:23");
    CHECK(label(1800, 30, 1).text() == "00:01:00:00");

    // Over a whole day every label is the one before it plus one picture, but
    // for the numbers drop-frame leaves out.
    for (int num : {30000, 60000}) {
        const int f = num / 1000, skip = f / 15;
        long long bad = 0;
        auto prev = label(0, num, 1001);
        const long long day = 144LL * (600 * f - 9 * skip);
        for (long long n = 1; n < day; ++n) {
            const auto t = label(n, num, 1001);
            timecode::Timecode want = prev;
            if (++want.frames == f) {
                want.frames = 0;
                if (++want.seconds == 60) {
                    want.seconds = 0;
                    if (++want.minutes == 60) { want.minutes = 0; ++want.hours; }
                    if (want.minutes % 10) want.frames = skip;
                }
            }
            bad += !(t == want);
            prev = t;
        }
        CHECK(bad == 0);
    }

    const auto a = label(3600 + 7, 60000, 1001);   // ;11, the second of a pair
    CHECK(a.frames == 11 && a.wire_frames() == 5 && a.second_of_pair());
    const auto b = label(1800 + 7, 30000, 1001);
    CHECK(b.frames == 9 && b.wire_frames() == 9 && !b.second_of_pair());
}

static constexpr std::int64_t kNs = 1'000'000'000;
static std::int64_t leaves(std::int64_t t0, std::int64_t k, int num) { return t0 + k * 1001 * kNs / num; }

static void count() {
    const std::int64_t noon = (20000 * 86400LL + 12 * 3600) * kNs;
    // A clock that wanders by 10 ms: no label repeats, none is left out.
    {
        Counter c(60000, 1001);
        timecode::Timecode first = c.at(0, noon, 0);
        CHECK(first.hours == 12 && first.minutes == 0 && first.seconds == 0);
        bool steady = true;
        std::int64_t n0 = -1;
        for (std::int64_t n = 0; n < 5178816 && n0 < 0; ++n)
            if (label(n, 60000, 1001) == first) n0 = n;
        for (std::int64_t k = 1; k < 20000; ++k) {
            const std::int64_t off = (k / 300 % 3 - 1) * 10'000'000;
            steady = steady && c.at(k, leaves(noon, k, 60000) + off, 0) == label(n0 + k, 60000, 1001);
        }
        CHECK(steady && c.times_set() == 1);
        // A step of the clock is followed, and so is summer time.
        const auto t = c.at(20000, leaves(noon, 20000, 60000) + 5 * kNs, 0);
        CHECK(c.times_set() == 2 && t.minutes == 5 && t.seconds == 38);   // 333.67 + 5 s
        CHECK(c.at(20001, leaves(noon, 20001, 60000) + 5 * kNs, 3600).hours == 13);
        CHECK(c.times_set() == 3);
    }
    // Midnight: set again, from zero; back over it by 5 ms changes nothing.
    {
        const std::int64_t day = 20001 * 86400LL * kNs;
        for (int num : {24000, 30000, 60000}) {
            Counter c(num, 1001);
            const std::int64_t t0 = day - 86400 * kNs;
            const std::int64_t last = 86400LL * num / 1001;   // the last picture that starts before midnight
            c.at(0, t0, 0);
            const auto before = c.at(last, leaves(t0, last, num), 0);
            CHECK(c.times_set() == 1);
            CHECK(num == 24000 ? before.hours == 23 && before.minutes == 58 : before.hours == 0 || before.seconds == 59);
            const auto after = c.at(last + 1, leaves(t0, last + 1, num), 0);
            CHECK(c.times_set() == 2 && after.hours == 0 && after.minutes == 0 && after.seconds == 0 && after.frames <= 1);
            c.at(last + 2, leaves(t0, last + 1, num) - 5'000'000 + 1001 * kNs / num, 0);
            CHECK(c.times_set() == 2);
        }
        // Local midnight, not that of UTC.
        Counter c(30000, 1001);
        CHECK(c.at(0, day + 5 * 3600 * kNs, -5 * 3600).text() == "00:00:00;00");
        CHECK(c.at(0, day, -5 * 3600).text() == "19:00:00;02");   // drop-frame gains 2.6 pictures a day
    }
    // The daily jam at another time of the day.
    for (int num : {24000, 30000, 60000})
        for (int m = 0; m < 1440; ++m) {
            const auto t = label(timecode::minute_number(m, num, 1001), num, 1001);
            CHECK(t.hours * 60 + t.minutes == m && t.seconds == 0 && t.frames == (t.drop && m % 10 ? t.nominal / 15 : 0));
        }
    CHECK(timecode::parse_jam_time("04:00") == 240 && timecode::parse_jam_time("23:59") == 1439);
    for (const char* bad : {"", "4:00", "24:00", "04:60", "04-00", "aa:00", "04:000"}) {
        bool threw = false;
        try { timecode::parse_jam_time(bad); } catch (const std::invalid_argument&) { threw = true; }
        CHECK(threw);
    }
    {
        // From one jam to the next: one count, over midnight, set at the jam alone.
        const std::int64_t jam = (20000 * 86400LL + 4 * 3600) * kNs;
        Counter c(30000, 1001, 240);
        CHECK(c.at(0, jam, 0).text() == "04:00:00;00");
        const std::int64_t last = 86400LL * 30000 / 1001;   // 2589410, the last picture before the next jam
        bool steady = true;
        for (std::int64_t k = 1; k <= last; k += 997)
            steady = steady && c.at(k, leaves(jam, k, 30000), 0) == label(4 * 107892 + k, 30000, 1001);
        CHECK(steady && c.times_set() == 1);
        CHECK(c.at(last, leaves(jam, last, 30000), 0).text() == "04:00:00;02");   // gained since the last jam
        CHECK(c.at(last + 1, leaves(jam, last + 1, 30000), 0).text() == "04:00:00;00" && c.times_set() == 2);
        // Started in between, it has the same count as one that ran on.
        for (std::int64_t k : {5000LL, 1300000LL, 2589000LL})
            CHECK(Counter(30000, 1001, 240).at(k, leaves(jam, k, 30000), 0) == label(4 * 107892 + k, 30000, 1001));
    }
    // Summer time begins at 2:00 (22 h after the jam) and ends at 2:00: the hour
    // changes at once and nothing else, and the jam at 4:00 local is kept.
    for (int turn : {1, -1}) {
        const std::int64_t jam = (20000 * 86400LL + 4 * 3600) * kNs;
        const std::int64_t before = 22LL * 107892, after = before + 1;
        Counter c(30000, 1001, 240);
        c.at(0, jam, 0);
        const auto a = c.at(before, leaves(jam, before, 30000), 0), b = c.at(after, leaves(jam, after, 30000), turn * 3600);
        CHECK(a.text() == "02:00:00;00" && b.text() == (turn > 0 ? "03:00:00;01" : "01:00:00;01"));
        CHECK(c.times_set() == 2);
        const std::int64_t next = (24 - turn) * 3600LL * 30000 / 1001 + 1;   // the first after 4:00 by the new time
        CHECK(c.at(next, leaves(jam, next, 30000), turn * 3600).text().substr(0, 9) == "04:00:00;" && c.times_set() == 3);
    }
    {
        // Another jam time while it runs: counted from that one at the next picture.
        const std::int64_t t0 = (20000 * 86400LL + 3 * 3600) * kNs;
        Counter c(30000, 1001);
        c.at(0, t0, 0);
        c.set_jam(0);
        c.at(1, leaves(t0, 1, 30000), 0);
        CHECK(c.times_set() == 1);
        c.set_jam(240);
        const auto moved = c.at(2, leaves(t0, 2, 30000), 0);
        CHECK(c.times_set() == 2 && moved == Counter(30000, 1001, 240).at(2, leaves(t0, 2, 30000), 0));
        CHECK(moved.frames == 4 || moved.frames == 5);   // 23 h after its jam: 2.5 pictures gained
    }
    const auto off = timecode::local_offset_s(noon);
    CHECK(off % 900 == 0 && off >= -12 * 3600 && off <= 14 * 3600);
}

static bool until(const std::function<bool()>& f, double s) {
    for (const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(s); std::chrono::steady_clock::now() < end;) {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return f();
}

// A change is built first and goes on air at one place of the 4 s cycle: on a slow
// machine that builds for over 4 s, the second or third time round.
constexpr double kOnAirS = 20;

// A sender that will not send timecode the first time it is asked to.
class Refusing final : public playout::Output {
public:
    Refusing(std::unique_ptr<playout::Output> to, std::shared_ptr<std::atomic<int>> refuse) : to_(std::move(to)), refuse_(std::move(refuse)) {}
    void enable(const playout::Mode& m, int ch) override { to_->enable(m, ch); }
    void schedule_frame(const std::uint8_t* p, long rb, std::int64_t k, const timecode::Timecode* tc) override { to_->schedule_frame(p, rb, k, tc); }
    void schedule_audio(const std::int32_t* s, long n, std::int64_t at) override { to_->schedule_audio(s, n, at); }
    bool send_timecode(bool on) override {
        if (on && refuse_->load() > 0) { --*refuse_; return false; }
        return to_->send_timecode(on);
    }
    void start(std::int64_t k) override { to_->start(k); }
    void stop() override { to_->stop(); }
    std::uint32_t buffered_frames() override { return to_->buffered_frames(); }
    int min_preroll() const override { return to_->min_preroll(); }
    std::optional<double> stream_time_s() override { return to_->stream_time_s(); }
    void on_completion(playout::CompletionFn cb) override { to_->on_completion(std::move(cb)); }

private:
    std::unique_ptr<playout::Output> to_;
    std::shared_ptr<std::atomic<int>> refuse_;
};

static void output(const char* format) {
    gen::GeneratorConfig g;
    g.format = gen::find_format(format);
    g.show_qr = false;
    const auto refuse = std::make_shared<std::atomic<int>>(0);
    LoopOptions lo;
    lo.out.local_offset_s = [](std::int64_t) { return std::int64_t(-5 * 3600); };
    lo.wrap = [refuse](std::unique_ptr<playout::Output> o) { return std::make_unique<Refusing>(std::move(o), refuse); };
    Loop loop(g, lo);
    auto& out = *loop.out;
    const auto sent = [&] { return loop.wire->timecodes(); };
    const double fps = g.format.fps();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(sent().empty());   // off unless asked for

    *refuse = 1;
    out.set_timecode(true);
    CHECK(until([&] { return out.stats().timecode_refused; }, kOnAirS));
    CHECK(sent().empty());
    CHECK(until([&] { return sent().size() > std::size_t(3 * fps); }, 12));   // tried again after 5 s
    CHECK(!out.stats().timecode_refused);

    // One on every picture, each the next of the last, and the time of day
    // at which that picture leaves.
    const auto tcs = sent();
    const std::int64_t f0 = out.stats().qr_utc_frame0_ns;   // by the RTP timestamps: test_sim_output.cpp
    long long gaps = 0;
    double worst = 0;
    std::int64_t last_k = -1;
    for (const auto& [k, t] : tcs) {
        if (last_k >= 0) gaps += k != last_k + 1;
        last_k = k;
        const std::int64_t local = leaves(f0, k, g.format.fps_num) - 5 * 3600 * kNs;
        const double tod = double(local % (86400 * kNs)) / 1e9;
        const double says = t.hours * 3600 + t.minutes * 60 + t.seconds + double(t.frames) / t.nominal;
        double d = std::abs(says - tod);
        worst = std::max(worst, std::min(d, 86400 - d));
    }
    std::printf("  %s: %zu timecodes, %s, worst %.3f s from the clock\n", format, tcs.size(), tcs.rbegin()->second.text().c_str(), worst);
    CHECK(gaps == 0 && worst < 0.15);   // drop-frame itself is up to 0.1 s off
    CHECK(tcs.begin()->second.drop && tcs.begin()->second.nominal == int(fps + 0.5));

    out.set_timecode(false);
    CHECK(until([&] { return !out.settings().timecode; }, kOnAirS));
    std::this_thread::sleep_for(std::chrono::seconds(1));   // the pictures made before still carry theirs
    const auto n = sent().size();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(sent().size() == n);
    CHECK(out.stats().reopens == 0);
}

// The burned-in one is never where the reader measures, and only moved if it was.
static void places() {
    for (const auto& [W, H] : {std::pair{1280, 720}, std::pair{1920, 1080}}) {
        const auto l = gen::timecode_limits(W, H);
        long long bad = 0, moved = 0, total = 0;
        for (int w : {W / 6 / 6 * 6, 11 * H / 12 / 6 * 6})
            for (int h : {H / 24 / 2 * 2, H * 13 / 100 / 2 * 2})
                for (int x = 0; x < W; x += 10)
                    for (int y = 0; y < H; y += 10) {
                        const auto p = gen::timecode_place(l, x, y, w, h);
                        const auto clear = [&](int px, int py) {
                            const double dx = std::clamp(l.cx, double(px), double(px + w)) - l.cx;
                            const double dy = std::clamp(l.cy, double(py), double(py + h)) - l.cy;
                            return std::hypot(dx, dy) >= 1.8 * 1.05 * 0.1896 * H && px >= l.x0 && py >= l.y0 && px + w <= l.x1 &&
                                   py + h <= l.y1 && (px >= l.qx1 || py >= l.qy1 || py + h <= l.qy0);
                        };
                        ++total;
                        bad += !clear(p.x, p.y) || p.x % 6 || p.y % 2;
                        if (clear(x / 6 * 6, y / 2 * 2)) moved += std::abs(p.x - x) > 8 || std::abs(p.y - y) > 8;
                    }
        std::printf("  %dx%d: %lld places, %lld not clear, %lld moved for nothing\n", W, H, total, bad, moved);
        CHECK(bad == 0);
        CHECK(moved < total / 50);   // the generator keeps 1 % more from the clock than is asked here
    }
}

static std::string font() {
    for (const char* f : {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/System/Library/Fonts/Supplemental/Arial.ttf",
                          "C:/Windows/Fonts/arial.ttf"})
        if (std::filesystem::exists(f)) return f;
    return {};
}

// Reads the digits back from the pictures of `src`, by the generator's own.
static void read_back(source::Source& src, const gen::GeneratorConfig& g, const char* what) {
    const gen::Generator gg(g);
    const auto* b = gg.timecode_burn();
    CHECK(b && b->cells().size() == 8);
    if (!b) return;
    const auto luma = [](std::uint16_t y) { return std::clamp((double(y) - 64) * 255 / 876, 0.0, 255.0); };
    int frames = 0, unread = 0, steps = 0;
    double worst = 0, last = -1;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (frames < 150 && std::chrono::steady_clock::now() < end) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind != source::Unit::Kind::Frame) continue;
        const double now = double(utc::system_ns() / 1000 % (86400LL * 1000000)) / 1e6;
        ++frames;
        int d[8];
        bool ok = true;
        for (std::size_t c = 0; c < 8; ++c) {
            const auto& cell = b->cells()[c];
            double least = 1e9;
            for (int i = 0; i < 10; ++i) {
                const auto& f = b->face(c, i);
                double sum = 0;
                for (int y = 0; y < f.height; ++y)
                    for (int x = 0; x < f.width; ++x)
                        sum += std::abs(luma(f.Y(x, y)) - u.frame.data[std::size_t(b->y() + y) * std::size_t(u.frame.stride) + std::size_t(cell.x + x)]);
                sum /= double(f.width) * f.height;
                if (sum < least) least = sum, d[c] = i;
            }
            ok = ok && least < 1.0;
        }
        unread += !ok;
        if (!ok) continue;
        const double says = d[0] * 36000 + d[1] * 3600 + d[2] * 600 + d[3] * 60 + d[4] * 10 + d[5] + (d[6] * 10 + d[7]) / 30.0;
        const double utc_day = std::fmod(says - double(timecode::local_offset_s(utc::system_ns())) + 2 * 86400, 86400);
        const double off = std::abs(utc_day - now);
        worst = std::max(worst, std::min(off, 86400 - off));
        steps += last >= 0 && says != last;
        last = says;
    }
    std::printf("  %s: %d pictures, %d not read, %d numbers, at most %.3f s from now\n", what, frames, unread, steps, worst);
    CHECK(frames == 150 && unread == 0);
    CHECK(steps >= 70 && steps <= 80);   // two pictures a number, but where the clock is taken again
    CHECK(worst < 1.5);                  // the pictures wait before they leave
}

static void burned_in() {
    const std::string f = font();
    if (f.empty()) { std::printf("  no font: burned-in timecode not tried\n"); return; }
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    g.font_path = f;
    gen::TextLine t;
    t.timecode = true;
    t.x = 0.5;
    t.y = 0.5;   // on the clock: moved
    t.size = 0.08;
    g.text = {t};
    {
        // Without a background nothing round the letters changes; with one it is black.
        const gen::Generator outlined(g);
        t.background = true;
        g.text = {t};
        const gen::Generator boxed(g);
        const auto* b = boxed.timecode_burn();
        CHECK(b && outlined.timecode_burn());
        g.text = {};
        g.default_idents = false;
        const gen::Generator none(g);
        CHECK(!none.timecode_burn());
        if (b) {
            const int x = b->x() + 1, y = b->y() + b->height() - 1;
            CHECK(outlined.base().Y(x, y) == none.base().Y(x, y) && boxed.base().Y(x, y) == 64);
        }
        // The banner that says offsets are set is never covered.
        t.x = 0.1;
        t.y = 0;
        g.text = {t};
        g.audio.global_offset_ms = 5;
        const gen::Generator offs(g);
        CHECK(offs.timecode_burn() && offs.timecode_burn()->y() >= int(0.0392 * 720));
        g.audio.global_offset_ms = 0;
    }
    {
        gen::LoopbackSource src(g, {});
        read_back(src, g, "loopback");
    }
    Loop loop(g);
    read_back(*loop.in, g, "network");
    CHECK(!loop.out->settings().timecode && loop.wire->timecodes().empty());   // only in the picture
}

int main() {
    labels();
    count();
    places();
    burned_in();
    std::thread other([] { output("1080i59.94"); });
    output("720p59.94");
    other.join();
    if (failures) { std::printf("%d check(s) failed\n", failures); return 1; }
    std::printf("all timecode tests passed\n");
    return 0;
}
