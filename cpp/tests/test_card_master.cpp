// Which grandmaster the card's clock follows (net/card_master.hpp).
#include "valid/net/card_master.hpp"

#include <cstdio>
#include <functional>
#include <vector>

using namespace valid::net;
using Do = MasterChoice::Do;

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

namespace {

constexpr std::int64_t kS = 1000000000;

Announce master(int id, int priority1 = 128, int clock_class = 6) {
    Announce a;
    a.sender = {0, 0x11, 0x22, 0xff, 0xfe, 0, 0, static_cast<std::uint8_t>(id), 0, 1};
    a.grandmaster = {0, 0x11, 0x22, 0xff, 0xfe, 0, 0, static_cast<std::uint8_t>(id)};
    a.priority1 = priority1;
    a.clock_class = clock_class;
    a.accuracy = 0x21;
    a.variance = 0x4e5d;
    a.priority2 = 128;
    a.interval_s = 0.25;
    return a;
}

// Several masters that announce themselves four times a second.
struct Net {
    MasterChoice c{MasterChoice::Settings{}};
    std::int64_t now = 1000 * kS;
    std::vector<Announce> on;
    std::vector<int> followed;          // 0: left
    bool measure = true;
    void run(double s) {
        for (const auto end = now + static_cast<std::int64_t>(s * 1e9); now < end; now += kS / 4)
            for (std::size_t i = 0; i < on.size(); ++i) {
                const auto d = c.heard(on[i], now + static_cast<std::int64_t>(i) * 1000000);
                if (d == Do::Follow) followed.push_back(on[i].sender[7]);
                if (d == Do::Leave) followed.push_back(0);
                if (measure) c.measured(now);
            }
    }
};

void order() {
    // 9.3.4: each field counts only when all before it are the same.
    const auto better = [](const std::function<void(Announce&)>& worse) {
        const auto a = master(5);
        auto b = master(1);             // by its number alone the better one
        worse(b);
        return MasterChoice::better(a, b) && !MasterChoice::better(b, a);
    };
    CHECK(better([](Announce& a) { a.priority1 = 129; a.clock_class = 1; }));
    CHECK(better([](Announce& a) { a.clock_class = 7; a.accuracy = 1; }));
    CHECK(better([](Announce& a) { a.accuracy = 0x22; a.variance = 1; }));
    CHECK(better([](Announce& a) { a.variance = 0x4e5e; a.priority2 = 1; }));
    CHECK(better([](Announce& a) { a.priority2 = 129; }));
    CHECK(!better([](Announce& a) { a.steps_removed = 9; }));
    auto a = master(1), b = a;
    b.sender[7] = 0;                    // the same one, further away
    b.steps_removed = 1;
    CHECK(MasterChoice::better(a, b));
}

void changes() {
    {
        Net n;                          // the best of three, and not before it said so twice
        n.on = {master(3), master(1), master(2)};
        n.run(0.25);
        CHECK(n.followed.empty() && !n.c.current());
        n.run(5);
        CHECK(!n.followed.empty() && n.followed.back() == 1 && n.c.current()->sender[7] == 1);
        CHECK(n.c.present(n.now - kS / 4) == 3);
        const auto before = n.followed.size();
        n.run(60);
        CHECK(n.followed.size() == before);
        n.on = {master(3), master(2)};  // it dies: the next best, once, soon
        const auto lost = n.now;
        while (n.followed.size() == before && n.now < lost + 10 * kS) n.run(0.25);
        CHECK(n.followed.back() == 2);
        std::printf("silent grandmaster left after %.2f s: %s\n", static_cast<double>(n.now - lost) / 1e9, n.c.why().c_str());
        CHECK(n.now - lost <= 5 * kS / 4);
        n.run(10);
        CHECK(n.followed.size() == before + 1);
        n.on.push_back(master(1));      // and back, as the standard has it
        n.run(5);
        CHECK(n.followed.size() == before + 2 && n.followed.back() == 1);
    }
    {
        Net n;                          // it loses its own reference: its class says so
        n.on = {master(1), master(2)};
        n.run(5);
        CHECK(n.followed.back() == 1);
        n.on[0].clock_class = 52;
        n.run(1);
        CHECK(n.followed.back() == 2);
    }
    {
        Net n;                          // one that announces itself, but gives no time
        n.on = {master(1), master(2)};
        n.run(5);
        const auto before = n.followed.size();
        n.measure = false;
        n.run(5.5);
        CHECK(n.followed.size() == before + 1 && n.followed.back() == 2);
        n.measure = true;
        n.run(50);
        CHECK(n.followed.size() == before + 1);
        n.run(15);                      // tried again after a minute
        CHECK(n.followed.size() == before + 2 && n.followed.back() == 1);
        Net alone;                      // with nobody else there it is kept
        alone.on = {master(1)};
        alone.measure = false;
        alone.run(60);
        CHECK(alone.followed == std::vector<int>{1});
    }
    {
        Net n;                          // another domain
        n.on = {master(1)};
        n.on[0].domain = 127;
        n.run(5);
        CHECK(n.followed.empty() && n.c.present(n.now) == 0);
        n.on.push_back(master(2));
        n.run(5);
        CHECK(n.followed == std::vector<int>{2});
        n.c.set_domain(127);
        n.run(5);
        CHECK((n.followed == std::vector<int>{2, 0, 1} || n.followed == std::vector<int>{2, 1}));
    }
    {
        Net n;                          // too far away
        n.on = {master(1)};
        n.on[0].steps_removed = 255;
        n.run(5);
        CHECK(n.followed.empty());
    }
    {
        Net n;                          // somebody makes them up: no end of memory, and ours stays
        n.on = {master(1)};
        n.run(5);
        for (int i = 0; i < 100000; ++i) {
            auto a = master(9, 200);
            a.sender[0] = static_cast<std::uint8_t>(i), a.sender[1] = static_cast<std::uint8_t>(i >> 8);
            CHECK(n.c.heard(a, n.now) == Do::Nothing);
        }
        n.run(5);
        CHECK(n.followed == std::vector<int>{1});
    }
}

}  // namespace

int main() {
    order();
    changes();
    CHECK(clock_id({8, 0, 0x11, 0xff, 0xfe, 0x21, 0xe4, 0x74}) == "08-00-11-ff-fe-21-e4-74");
    if (failures == 0) std::printf("all good\n");
    return failures != 0;
}
