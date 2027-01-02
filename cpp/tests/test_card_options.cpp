// The network card's settings, its ports' names, and the grid of what is sent.
#include "valid/net/card.hpp"
#include "valid/net/card_grid.hpp"
#include "valid/net/sim_output.hpp"

#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>

using namespace valid;

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

static std::string refused(const std::string& card) {
    try {
        net::parse_card(json::parse("{\"card\": " + card + "}"));
    } catch (const std::invalid_argument& e) { return e.what(); }
    return "";
}

int main() {
    CHECK(net::parse_card(json::parse("{}")) == net::CardOptions{});
    const auto o = net::parse_card(json::parse(R"({"card": {"cores": [2, 3, 4], "pacing": "launch time", "fec": "rs", "receive_ring": 4096, "restart_us": 50, "ptp_shun_s": 5}})"));
    CHECK(o.cores == (std::vector<int>{2, 3, 4}) && o.pacing == "launch time" && o.fec == "rs" && o.receive_ring == 4096 && o.restart_us == 50 && o.master.shun_s == 5);
    for (const char* bad : {"3", R"({"pace": "rate"})", R"({"cores": [1]})", R"({"cores": [1, 1]})", R"({"cores": [1.5, 2]})", R"({"fec": "off"})", R"({"receive_ring": 1000})", R"({"lead_ms": 2000})", R"({"late_us": 100000})", R"({"ptp_proof": 1.5})"}) {
        const auto why = refused(bad);
        std::printf("%-26s %s\n", bad, why.c_str());
        CHECK(why.starts_with("network.card"));
    }

    CHECK(net::card_port("0000:3B:00.1") == "0000:3b:00.1" && net::card_port("3b:00.0") == "0000:3b:00.0" && net::card_port("kernel:eth0") == "kernel:eth0");
    try {
        net::card_port("no-such-port");
        CHECK(!"refused");
    } catch (const std::runtime_error& e) { std::printf("%s\n", e.what()); }

    // Every timestamp is right, made of the time that is given with it, on and on.
    for (const auto& m : playout::modes()) {
        const std::int64_t now = 1798700000123456789;
        const auto start = net::next_grid_start(now, m.fps_num, m.fps_den);
        long long wrong = 0;
        for (const std::int64_t first : {std::int64_t{0}, std::int64_t{100}}) {
            const net::Grid g(start, first, m);
            for (std::int64_t k = first; k < first + 200000; ++k) {
                for (int f = 0; f < (m.progressive ? 1 : 2); ++f) {
                    const auto ns = g.picture_tai_ns(k, f == 1);
                    const auto tick = g.tick(k, f == 1);
                    const auto of = [](std::int64_t t) { return t / 1000000000 * 90000 + t % 1000000000 * 90000 / 1000000000; };
                    wrong += of(ns) != tick || of(ns - 1) != tick - 1;
                    // The picture's number since the epoch, by the frame rate: a whole one.
                    const double n = static_cast<double>(tick - g.tick(first, false)) / 90000 * m.fps_num / m.fps_den - static_cast<double>(k - first) - 0.5 * f;
                    wrong += n > 1e-6 || n < -static_cast<double>(m.fps_num) / m.fps_den / 90000 * 1.01;
                }
            }
            // Sound and picture fall together at the start; the picture counts even from the epoch.
            wrong += g.sample_tai_ns(g.samples_before(first)) - g.picture_tai_ns(first, false) > 1 || g.sample(g.samples_before(first)) != start;
            wrong += start % 8 != 0 || start * m.fps_num % (std::int64_t{48000} * m.fps_den) != 0;
            for (std::int64_t s = 0; s < 1000; ++s) {
                const auto t = g.sample_tai_ns(s);
                wrong += t / 1000000000 * 48000 + t % 1000000000 * 48000 / 1000000000 != g.sample(s);
            }
        }
        std::printf("%-11s %lld wrong\n", m.name.c_str(), wrong);
        CHECK(wrong == 0);
    }
    std::printf("built with the card's library: %s\n", net::Card::built() ? "yes" : "no");
    std::printf(failures ? "%d FAILED\n" : "all good\n", failures);
    return failures ? 1 : 0;
}
