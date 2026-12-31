// Several inputs at once, each hearing the same output over a path of its own
// length: every reading must be that input's own, whichever input is the
// reference.
//
//   test_four_inputs <profiles dir> readings | timing [inputs [format [seconds]]]
//
// readings: lip sync, from generators that wait for the analysis, so that the
// machine's speed does not matter.
// timing: Content and Latency, which need real time. Where the machine is too
// small to send in time beside four inputs (GitHub's Windows machines, 4
// cores: "ran out of sound"), readings may be few, but none may be wrong.
#include "sim_loop.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/json.hpp"
#include "valid/service.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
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

namespace {

struct Path {
    std::size_t pictures, samples;   // how much later each comes out
};
constexpr Path kPaths[] = {{0, 0}, {1, 0}, {2, 1842}, {3, 480}};
constexpr double kReader = -0.0104;   // the generator read back with nothing in between

// Frame synchronizers for the picture and the sound.
class Delayed final : public source::Source {
public:
    Delayed(std::unique_ptr<source::Source> in, Path p) : in_(std::move(in)), path_(p) {}
    profile::InputFormat format() const override { return in_->format(); }
    std::string describe() const override { return "delayed input"; }
    const char* source_class() const override { return in_->source_class(); }
    source::Unit next() override {
        for (;;) {
            source::Unit u = in_->next();
            if (u.kind == source::Unit::Kind::Frame && path_.pictures) {
                std::vector<std::uint8_t> p;
                if (pictures_.size() > path_.pictures) {
                    p = std::move(pictures_.front());
                    pictures_.pop_front();
                }
                p.resize(static_cast<std::size_t>(u.frame.width) * static_cast<std::size_t>(u.frame.height));
                for (int y = 0; y < u.frame.height; ++y)
                    std::copy_n(u.frame.data + y * u.frame.stride, u.frame.width, p.data() + static_cast<std::ptrdiff_t>(y) * u.frame.width);
                pictures_.push_back(std::move(p));
                if (pictures_.size() <= path_.pictures) continue;
                const int w = u.frame.width, h = u.frame.height;
                u.frame = {};
                u.frame.data = pictures_.front().data();
                u.frame.width = w;
                u.frame.height = h;
                u.frame.stride = w;
            } else if (u.kind == source::Unit::Kind::Audio && path_.samples) {
                if (sound_.empty()) sound_.assign(path_.samples * static_cast<std::size_t>(u.channels), 0.0);
                sound_.insert(sound_.end(), u.audio.begin(), u.audio.end());
                block_.assign(sound_.begin(), sound_.begin() + static_cast<std::ptrdiff_t>(u.audio.size()));
                sound_.erase(sound_.begin(), sound_.begin() + static_cast<std::ptrdiff_t>(u.audio.size()));
                u.audio = block_;
            }
            return u;
        }
    }

private:
    std::unique_ptr<source::Source> in_;
    const Path path_;
    std::deque<std::vector<std::uint8_t>> pictures_;
    std::deque<double> sound_;
    std::vector<double> block_;
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const bool timing = std::string(argv[2]) == "timing";
    const std::size_t count = argc > 3 ? static_cast<std::size_t>(std::atoi(argv[3])) : service::kMaxInputs;
    if (count < 1 || count > std::size(kPaths)) return 2;
    gen::GeneratorConfig g;
    g.format = gen::find_format(argc > 4 ? argv[4] : "720p59.94");
    const double seconds = argc > 5 ? std::atof(argv[5]) : timing ? 35 : 28;
    const double picture_ms = 1000.0 * g.format.fps_den / g.format.fps_num;

    std::atomic<bool> stop{false};
    std::optional<Loop> loop;
    if (timing) loop.emplace(g);   // its own input is not read
    std::vector<std::unique_ptr<Delayed>> in;
    std::vector<source::Source*> srcs;
    for (std::size_t i = 0; i < count; ++i) {
        std::unique_ptr<source::Source> from;
        if (timing) {
            from = loop->listen(g.format, 16, &stop);
        } else {
            gen::LoopbackOptions o;
            o.realtime = false;
            o.max_frames = std::llround(seconds * 1000 / picture_ms);
            from = std::make_unique<gen::LoopbackSource>(g, o);
        }
        in.push_back(std::make_unique<Delayed>(std::move(from), kPaths[i]));
        srcs.push_back(in.back().get());
    }
    service::Config cfg;
    cfg.mode = "VALID";   // one reader each: a small machine has to keep up
    cfg.profile_dir = argv[1];
    cfg.status_interval_s = 1;
    std::ostringstream log;
    std::thread end([&] {
        if (!timing) return;
        std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
        stop = true;
        for (auto& s : in) s->interrupt();
    });
    const auto sum = service::run(cfg, srcs, {&log}, stop, nullptr, timing ? loop->out.get() : nullptr);
    end.join();
    CHECK(sum.exit_code == 0);

    std::map<std::size_t, json::Value> last;
    std::vector<int> readings(count), wrong(count), lost(count);
    bool sender_failed = false;   // it said so itself; an input that loses something is a fault
    std::istringstream is(log.str());
    for (std::string text; std::getline(is, text);) {
        auto l = json::parse(text);
        const auto type = l.string("type").value_or("");
        const auto n = static_cast<std::size_t>(l.number("input").value_or(1)) - 1;
        if (type == "event") {
            const auto what = l.string("text").value_or("");
            if (what.find("measurement state reset") != std::string::npos || what.find("generator out") != std::string::npos || what.find("did not arrive") != std::string::npos)
                std::printf("  %s\n", what.c_str());
            sender_failed = sender_failed || what.rfind("generator out", 0) == 0;
            for (std::size_t i = 0; i < count; ++i)
                lost[i] += what.find("measurement state reset") != std::string::npos && (count == 1 || what.rfind("input " + std::to_string(i + 1) + ":", 0) == 0);
        }
        if (type == "measurement" && l.string("status") == "LOCKED") {
            const double want = kReader + 1000.0 * static_cast<double>(kPaths[n].samples) / 48000 - picture_ms * static_cast<double>(kPaths[n].pictures);
            ++readings[n];
            if (!(std::abs(l.number("raw_ms").value_or(NAN) - want) < 0.005)) {
                if (++wrong[n] < 5) std::printf("  input %zu channel %.0f LOCKED at %.4f ms, not %.4f\n", n + 1, l.number("channel").value_or(0), l.number("raw_ms").value_or(NAN), want);
            }
        }
        if (type == "status") last[n] = std::move(l);
    }
    CHECK(last.size() == count);
    for (auto& [n, s] : last) {
        int locked = 0;
        for (const auto& c : s.find("channels")->as_array()) locked += c.string("status") == "LOCKED";
        std::printf("input %zu: %d channels LOCKED at the end, %d LOCKED readings, %d wrong, %d resets\n", n + 1, locked, readings[n], wrong[n], lost[n]);
        CHECK(wrong[n] == 0);
        CHECK(sender_failed || (readings[n] >= 32 && locked == 16 && lost[n] == 0));
        if (!timing) continue;
        const auto& rows = s.find("video_timing")->find("inputs")->as_array();
        CHECK(rows.size() == count && s.find("video_timing")->number("ref") == static_cast<double>(n + 1));
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const double apart = static_cast<double>(kPaths[i].pictures) - static_cast<double>(kPaths[n].pictures);
            const auto content = rows[i].number("content_ms"), latency = rows[i].number("latency_ms");
            std::printf("   input %zu: content %.1f ms, latency %.2f ms\n", i + 1, content.value_or(NAN), latency.value_or(NAN));
            CHECK(content && std::abs(*content - picture_ms * apart) < 0.1);
            CHECK(latency && std::abs(*latency - picture_ms * static_cast<double>(kPaths[i].pictures)) < 3);
        }
    }
    std::printf(failures ? "%d FAILED\n" : "%d failures: all passed\n", failures);
    return failures ? 1 : 0;
}
