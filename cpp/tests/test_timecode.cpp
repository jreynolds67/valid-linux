// Timecode (valid/timecode.hpp): the labels of ST 12-1, how the count follows
// the clock, and what leaves GeneratorOutput with each picture (mock card).
#include "valid/decklink/mock.hpp"
#include "valid/decklink/playout.hpp"
#include "valid/timecode.hpp"

#include <chrono>
#include <cstdio>
#include <algorithm>
#include <cmath>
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

static void output(const char* format) {
    decklink::MockOptions mo;
    auto card = std::make_shared<decklink::MockCard>(mo);
    card->leave_timecode_on();   // by a VALID that was ended hard
    gen::GeneratorConfig g;
    g.format = gen::find_format(format);
    g.show_qr = false;
    decklink::PlayoutOptions po;
    po.card = card;
    po.local_offset_s = [](std::int64_t) { return std::int64_t(-5 * 3600); };
    decklink::GeneratorOutput out(g, po);
    CHECK(!card->timecode_stream_on());   // off before the first picture leaves
    const double fps = g.format.fps();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(card->timecodes().empty());   // off unless asked for

    card->refuse_timecode(1);
    out.set_timecode(true);
    CHECK(until([&] { return out.stats().timecode_refused; }, 8));
    CHECK(card->timecodes().empty());
    CHECK(until([&] { return card->timecodes().size() > std::size_t(3 * fps); }, 12));   // tried again after 5 s
    CHECK(!out.stats().timecode_refused && card->timecode_stream_on());

    // One on every picture, each the next of the last, and the time of day
    // at which that picture leaves.
    const auto tcs = card->timecodes();
    const std::int64_t f0 = card->out_frame0_utc_ns();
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
    CHECK(until([&] { return !out.settings().timecode; }, 8));
    const auto n = card->timecodes().size();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(card->timecodes().size() == n && !card->timecode_stream_on());
    CHECK(out.stats().reopens == 0);
}

int main() {
    labels();
    count();
    std::thread other([] { output("1080i59.94"); });
    output("720p59.94");
    other.join();
    if (failures) { std::printf("%d check(s) failed\n", failures); return 1; }
    std::printf("all timecode tests passed\n");
    return 0;
}
