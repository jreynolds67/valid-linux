// VALID with simulated ST 2110 network inputs: configuration, and two of them
// read in real time, each with a generator and an offset of its own.
//
//   test_net_service <repo root> [output | ptp]
//
// output: instead, both hear what VALID's own output sends.
// ptp: the same, with UTC from the (simulated) network card's PTP clock.
#include "valid/gen/loopback.hpp"
#include "valid/json.hpp"
#include "valid/net/receiver.hpp"
#include "valid/service.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace valid;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const fs::path root = argv[1];
    const auto d = fs::temp_directory_path() / ("valid_net_service_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(d);
    std::string network;
    const auto config = [&](const std::string& inputs, const std::string& output = {}) {
        std::ofstream(d / "c.json") << R"({"inputs":[)" + inputs + "]," + (output.empty() ? "" : "\"output\":" + output + ",") + R"("mode":"VALID","status_interval_s":5,"clock":{"ntp_server":""},)" + network + R"("profile_dir":")" +
                                           (root / "docs" / "profiles").generic_string() + "\"}";
        return service::load_config((d / "c.json").string());
    };
    const auto refused = [&](const std::string& inputs, const std::string& output = {}) {
        try {
            config(inputs, output);
            return false;
        } catch (const std::exception& e) {
            std::printf("refused: %s\n", e.what());
            return true;
        }
    };
    CHECK(refused(R"({"type":"st2110","format":"720p59.94"})"));
    CHECK(refused(R"({"type":"st2110","device":"0","format":"720p59.94"})"));
    CHECK(refused(R"({"type":"st2110","device":"sim","format":"1080i59.94"})"));
    CHECK(refused(R"({"type":"st2110","device":"sim","format":"720p59.94","channels":0})"));

    const char* const listens = R"({"type":"st2110","device":"sim-output"})";
    CHECK(refused(listens));   // to nothing
    CHECK(refused(listens, R"({"type":"decklink","device":"mock","format":"720p59.94"})"));
    CHECK(refused(listens, R"({"type":"st2110","device":"0","format":"720p59.94"})"));

    const char* const sim = R"({"type":"st2110","device":"sim","format":"720p59.94"})";
    for (const char* bad : {R"({"domain":128})", R"({"domain":-1})", R"({"domain":1.5})", R"({"device":"eth0"})", R"({"lock_ns":0})", "7"}) {
        network = std::string("\"network\":{\"ptp\":") + bad + "},";
        CHECK(refused(sim));
    }
    for (const char* bad : {"0", "-1"}) {
        network = std::string("\"network\":{\"latency_alert_ms\":") + bad + "},";
        CHECK(refused(sim));
    }
    network = R"("network":{"latency_alert_ms":0.5},)";
    CHECK(config(sim).latency_alert_ms == 0.5);
    for (const char* bad : {R"({"limit_us":-1})", R"({"learn":1})", R"({"window_s":0})", "7"}) {
        network = std::string("\"network\":{\"stamp_check\":") + bad + "},";
        CHECK(refused(sim));
    }
    network = R"("network":{"stamp_check":{"limit_us":40,"learn":5}},)";
    {
        const auto c = config(sim);
        CHECK(c.inputs[0].stamp_check.limit_us == 40 && c.inputs[0].stamp_check.learn == 5 && c.inputs[0].stamp_check.times == 4);
    }
    network = R"("network":{"ptp":{"device":"sim","domain":5,"lock_ns":250}},)";
    {
        const auto c = config(sim);
        CHECK(c.ptp_device == "sim" && c.ptp.domain == 5 && c.ptp.lock_ns == 250);
    }
    network.clear();
    CHECK(config(sim).ptp_device.empty() && config(sim).ptp.domain == 0);

    const bool ptp = argc > 2 && std::string(argv[2]) == "ptp";
    if (ptp || (argc > 2 && std::string(argv[2]) == "output")) {
        auto fault = std::make_shared<valid::ptp::SimCardClock::Fault>();
        if (ptp) {
            network = R"("network":{"ptp":{"device":"sim","domain":5}},)";
        }
        // The generator's output, heard by both inputs, one of 8 channels.
        auto cfg = config(std::string(listens) + R"(,{"type":"st2110","device":"sim-output","channels":8})",
                                R"({"type":"st2110","device":"sim","format":"720p59.94","offset_ms":3})");
        // At the counter's own rate: the simulated network stamps by the counter, so a
        // card clock that runs away from it would not be the clock of these streams.
        for (auto& in : cfg.inputs) in.route = nullptr;   // all hear all: nobody connects them here
        cfg.output_route = nullptr;
        if (ptp) utc::process_clock().use_card(std::make_unique<valid::ptp::SimCardClock>(fault), cfg.ptp);
        std::atomic<bool> stop{false};
        const auto sent = service::open_output(cfg);
        const auto a = service::open_source(cfg.inputs[0], &stop), b = service::open_source(cfg.inputs[1], &stop);
        std::printf("%s\n%s\n", sent->describe().c_str(), a->describe().c_str());
        std::ostringstream out;
        std::thread timer([&] {
            std::this_thread::sleep_for(std::chrono::seconds(35));
            if (ptp) {
                fault->unlocked = true;   // lost: UTC goes on from it
                std::this_thread::sleep_for(std::chrono::seconds(12));
            }
            stop = true;
        });
        const auto sum = service::run(cfg, std::vector<source::Source*>{a.get(), b.get()}, {&out}, stop, nullptr, sent.get());
        timer.join();
        CHECK(sum.exit_code == 0);
        std::map<int, json::Value> last, by_ptp;   // by_ptp: before PTP was lost
        std::istringstream is(out.str());
        int taken = 0, given_up = 0;
        for (std::string l; std::getline(is, l);) {
            auto v = json::parse(l);
            const int n = static_cast<int>(v.number("input").value_or(0));
            if (v.string("type") == "status") {
                last[n] = v;
                if (v.find("clock")->string("from") == "ptp") by_ptp[n] = v;
            }
            if (v.string("type") != "event") continue;
            const auto text = v.string("text").value_or("");
            std::printf("  %s\n", text.c_str());
            taken += text.find("UTC is taken from PTP") != std::string::npos;
            given_up += text.find("PTP cannot be trusted") != std::string::npos;
        }
        CHECK(last.size() == 2 && by_ptp.size() == (ptp ? 2u : 0u));
        CHECK(taken == (ptp ? 1 : 0) && given_up == taken);
        for (const bool held : {false, true}) {
            for (auto& [n, s] : held ? last : by_ptp) {
                if (!ptp) break;
                const auto* c = s.find("clock");
                const auto* card = c->find("ptp");
                const auto* tr = s.find("transport");
                const auto& row = s.find("video_timing")->find("inputs")->as_array()[static_cast<std::size_t>(n - 1)];
                std::printf("input %d: UTC from %s, counter %.2f ppm, error %.3f us, score %.0f, latency %.3f ms, transport %s %+.1f us, %s\n", n,
                            c->string("from").value_or("?").c_str(), c->number("counter_ppm").value_or(NAN), card->number("error_us").value_or(NAN),
                            row.number("our_score").value_or(-1), row.number("latency_ms").value_or(NAN), tr->string("state").value_or("?").c_str(),
                            tr->number("offset_us").value_or(NAN), json::dump(*tr).c_str());
                CHECK(c->string("from") == (held ? "ptp_held" : "ptp") && card->find("locked")->as_bool() == !held && card->number("domain") == 5.0);
                CHECK(std::abs(c->number("counter_ppm").value_or(1e9)) < 1);
                CHECK(held || row.number("our_score") == 5.0);
                CHECK(std::abs(row.number("latency_ms").value_or(1e9)) < 1);
                CHECK(tr->find("ptp_locked")->as_bool() == !held);
                CHECK(tr->string("state") == (held ? "UNLOCKED" : "MEASURING") && (held || std::abs(tr->number("offset_us").value_or(1e9)) < 12));
            }
        }
        for (auto& [n, s] : last) {
            int locked = 0, right = 0;
            for (const auto& c : s.find("channels")->as_array()) {
                if (c.string("status") != "LOCKED") continue;
                ++locked;
                right += std::abs(c.number("raw_ms").value_or(NAN) - 2.9896) < 0.005;
            }
            const auto& row = s.find("video_timing")->find("inputs")->as_array()[static_cast<std::size_t>(n - 1)];
            const auto* o = s.find("output");
            std::printf("input %d: %d LOCKED, %d right; latency %.3f ms, content %.3f ms; output late %.0f, reopens %.0f\n", n, locked, right,
                        row.number("latency_ms").value_or(NAN), row.number("content_ms").value_or(NAN), o->number("late").value_or(-1), o->number("reopens").value_or(-1));
            CHECK(locked == (n == 1 ? 16 : 8) && right == locked);
            CHECK(std::abs(row.number("latency_ms").value_or(1e9)) < 3.0 && std::abs(row.number("content_ms").value_or(1e9)) < 0.01);
            CHECK(row.find("latency_alert")->is_null());
            CHECK(o->number("late") == 0.0 && o->number("reopens") == 0.0 && o->find("error")->is_null());
            CHECK(s.find("network")->number("sound_lost") == 0.0);
            CHECK(s.find("network")->find("sound_refused")->is_null() && s.find("network")->number("stamp_moves") == 0.0 && s.find("network")->string("stamped_by") == "simulated");
            CHECK(ptp || std::abs(s.find("transport")->number("offset_us").value_or(1e9)) < 12);
        }
        std::printf("net service, output: %s\n", failures ? "FAIL" : "all checks passed");
        return failures ? 1 : 0;
    }

    // Input 2 is 5 ms late in the sound and has fewer channels.
    const auto cfg = config(R"({"type":"st2110","device":"sim","format":"720p59.94"},
                               {"type":"st2110","device":"sim","format":"720p59.94","channels":8,"offset_ms":5})");
    CHECK(cfg.inputs.size() == 2 && cfg.inputs[1].net_channels == 8);
    std::atomic<bool> stop{false};
    const auto a = service::open_source(cfg.inputs[0], &stop), b = service::open_source(cfg.inputs[1], &stop);
    CHECK(std::string(a->source_class()) == "st2110");
    std::ostringstream out;
    std::thread timer([&] {
        std::this_thread::sleep_for(std::chrono::seconds(25));
        // Input 1's sender moves its sound by 10 ms: a real change, on every channel at once.
        dynamic_cast<gen::LiveGenerator&>(*dynamic_cast<net::NetSource&>(*a).simulated()).set_offsets(10, {});
        std::this_thread::sleep_for(std::chrono::seconds(25));
        stop = true;
    });
    const auto sum = service::run(cfg, std::vector<source::Source*>{a.get(), b.get()}, {&out}, stop, nullptr);
    timer.join();
    CHECK(sum.exit_code == 0);

    std::map<int, json::Value> last;
    std::istringstream is(out.str());
    int resets = 0, before = 0, after = 0, other = 0;   // input 1's LOCKED readings
    for (std::string l; std::getline(is, l);) {
        auto v = json::parse(l);
        const auto type = v.string("type").value_or("");
        if (type == "status") last[static_cast<int>(v.number("input").value_or(0))] = v;
        if (type == "measurement" && v.number("input") == 1.0 && v.string("status") == "LOCKED") {
            const double ms = v.number("raw_ms").value_or(NAN);
            if (std::abs(ms + 0.0104) < 0.005) ++before;
            else if (std::abs(ms - 9.9896) < 0.005) ++after;
            else ++other, std::printf("  LOCKED at %.4f ms\n", ms);
        }
        if (type != "event") continue;
        const auto text = v.string("text").value_or("");
        std::printf("  %s\n", text.c_str());
        resets += text.find("measurement state reset") != std::string::npos;
    }
    // It is shown as it is, and nothing in between is LOCKED.
    std::printf("input 1 LOCKED: %d before the change, %d after, %d at another value\n", before, after, other);
    CHECK(before >= 16 && after >= 16 && other == 0);
    CHECK(resets == 0 && last.count(1) && last.count(2));
    for (auto& [n, s] : last) {
        double lo = 1e9, hi = -1e9;
        int locked = 0;
        for (const auto& c : s.find("channels")->as_array()) {
            if (c.string("status") != "LOCKED") continue;
            ++locked;
            lo = std::min(lo, c.number("raw_ms").value_or(1e9));
            hi = std::max(hi, c.number("raw_ms").value_or(-1e9));
        }
        const auto* net = s.find("network");
        const auto* tr = s.find("transport");
        std::printf("input %d: %d LOCKED, %.4f to %.4f ms; network %.0f packets, %.0f lost; transport %s %+.1f us\n", n, locked, lo, hi,
                    net->number("sound_packets").value_or(-1), net->number("sound_lost").value_or(-1), tr->string("state").value_or("?").c_str(),
                    tr->number("offset_us").value_or(NAN));
        const double want = (n == 2 ? 5.0 : 10.0) - 0.0104;
        CHECK(locked == (n == 2 ? 8 : 16));
        CHECK(std::abs(lo - want) < 0.005 && std::abs(hi - want) < 0.005);
        CHECK(net->number("sound_packets").value_or(0) > 300000 && net->number("sound_lost") == 0.0 && net->number("timestamp_jumps") == 0.0);
        CHECK(tr->string("state") == "MEASURING" && std::abs(tr->number("offset_us").value_or(1e9)) < 12);
        // Pictures are taken for what they are: no frame is taken off.
        const auto& row = s.find("video_timing")->find("inputs")->as_array()[static_cast<std::size_t>(n - 1)];
        std::printf("   latency %.3f ms, content %.3f ms\n", row.number("latency_ms").value_or(NAN), row.number("content_ms").value_or(NAN));
        CHECK(std::abs(row.number("latency_ms").value_or(1e9)) < 3.0);
    }
    fs::remove_all(d);
    std::printf(failures ? "%d failure(s)\n" : "net service: all checks passed\n", failures);
    return failures ? 1 : 0;
}
