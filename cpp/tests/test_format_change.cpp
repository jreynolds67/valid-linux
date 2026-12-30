// A source that changes its format while VALID runs.
//
//   test_format_change <docs/profiles dir> picture
//     Whether a picture is of the format it arrives in, by its flash alone.
//     (An input that follows its source: test_net_receiver, formats.)
//   test_format_change <docs/profiles dir> service [two]
//     The whole service on one input (or beside a second one): 1080p59.94,
//     then 720p59.94 said by the input, each read with its own
//     profile; then 1080p59.94 without it, which arrives cropped: the page is
//     told, nothing is timed, and it ends when the picture fits again.
#include "valid/playout/v210.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/json.hpp"
#include "valid/raster_check.hpp"
#include "valid/service.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <streambuf>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace valid;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

namespace {

// ---- the picture check alone ----

// A flash every 240 pictures: a line `row` high across columns [0, wide).
std::string judge(int w, int h, double row, int wide, bool other_edge_moves = false) {
    raster::Check c;
    std::vector<std::uint8_t> luma(std::size_t(w) * h);
    for (int k = 0; k < 900; ++k) {
        std::fill(luma.begin(), luma.end(), std::uint8_t(60));
        const int phase = k % 240;
        if (row > 0 && phase >= 100 && phase < 108)
            for (int y = int(row) - 3; y <= int(row) + 3; ++y)
                std::fill_n(luma.begin() + std::ptrdiff_t(y) * w, wide, std::uint8_t(60 - 10 * (4 - std::abs(phase - 104))));
        if (other_edge_moves)   // old pictures of several buffers, in turn
            for (int y = 0; y < h; ++y) luma[std::size_t(y) * w + std::size_t(w - 4)] = std::uint8_t(60 + 20 * (k % 3));
        c.push({luma.data(), w, h, w}, k * 1001 / 60000.0);
    }
    return c.other();
}

void picture_check() {
    CHECK(judge(1920, 1080, 540, 1920).empty());
    CHECK(judge(1920, 1080, 0, 1920).empty());         // no flash: not judged
    CHECK(judge(1920, 1080, 700, 1920).empty());       // a line, but of no format
    CHECK(judge(1920, 1080, 360, 1920).empty());       // 720p ends at column 1280
    CHECK(judge(1920, 1080, 360, 1280) == "720p");
    CHECK(judge(1920, 1080, 360, 1280, true) == "720p");
    CHECK(judge(1920, 1080, 270, 1920) == "1080i");
    CHECK(judge(1280, 720, 360, 1280).empty());
    CHECK(judge(1280, 720, 540, 1280) == "1080p");
    CHECK(judge(1280, 720, 270, 1280) == "1080i");
}


// ---- the service ----

// An input on one generator after another, as a network card could give it.
class Changing final : public source::Source {
public:
    struct Part {
        const char* sent;
        bool told;          // the input knows, and follows
        int cycles;         // at least
        std::function<bool()> done = {};   // goes on by whole cycles until then, to kMaxCycles
    };
    static constexpr int kMaxCycles = 60;
    explicit Changing(std::vector<Part> parts) : parts_(std::move(parts)) { fmt_ = open(parts_.front()); }
    profile::InputFormat format() const override { return fmt_; }
    std::string describe() const override { return "changing input"; }
    const char* source_class() const override { return "st2110"; }
    source::Unit next() override {
        for (;;) {
            source::Unit u = interrupted() || over() ? source::Unit{} : gen_->next();
            if (u.kind == source::Unit::Kind::End) {
                if (interrupted() || ++at_ == parts_.size()) return {};
                base_ = end_ + 1.001;
                const auto sent = open(parts_[at_]);
                if (!parts_[at_].told) continue;
                fmt_ = sent;
                u = {};
                u.kind = source::Unit::Kind::Discontinuity;
                u.t_s = base_;
                u.text = "input format is now " + fmt_.describe();
                u.clock_restarted = true;
                u.format = fmt_;
                return u;
            }
            u.t_s += base_;
            end_ = std::max(end_, u.t_s);
            frames_ += u.kind == source::Unit::Kind::Frame;
            if (u.kind == source::Unit::Kind::Frame && (u.frame.width != fmt_.width || u.frame.height != fmt_.height)) {
                // Line by line into the frame there is; the rest stays.
                frame_.resize(std::size_t(fmt_.width) * fmt_.height, 90);
                for (int y = 0; y < std::min(fmt_.height, u.frame.height); ++y)
                    std::copy_n(u.frame.data + y * u.frame.stride, std::min(fmt_.width, u.frame.width),
                                frame_.begin() + std::ptrdiff_t(y) * fmt_.width);
                u.frame = {frame_.data(), fmt_.width, fmt_.height, fmt_.width};
            }
            return u;
        }
    }

private:
    bool over() const {
        const auto& p = parts_[at_];
        const long long n = frames_ - 60;
        return p.done && n >= 240LL * p.cycles && n % 240 == 0 && p.done();
    }
    profile::InputFormat open(const Part& p) {
        gen::GeneratorConfig g;
        g.format = gen::find_format(p.sent);
        g.audio.global_offset_ms = 7.0;
        gen::LoopbackOptions o;
        o.realtime = false;
        o.max_frames = 60 + 240LL * (p.done ? kMaxCycles : p.cycles);
        frames_ = 0;
        gen_ = std::make_unique<gen::LoopbackSource>(g, o);
        return gen_->format();
    }
    std::vector<Part> parts_;
    std::size_t at_ = 0;
    std::unique_ptr<gen::LoopbackSource> gen_;
    profile::InputFormat fmt_;
    std::vector<std::uint8_t> frame_;
    double base_ = 0, end_ = 0;
    long long frames_ = 0;
};

// The service's lines, and how many LOCKED readings input 1 has by format.
class Lines final : public std::streambuf {
public:
    std::string text() const { return all_; }          // once the service has ended
    int locked(const std::string& format) {
        std::lock_guard lk(m_);
        return locked_[format];
    }

private:
    int overflow(int c) override {
        all_ += char(c);
        if (c != '\n') { line_ += char(c); return c; }
        const auto l = json::parse(line_);
        line_.clear();
        if (l.string("type") == "measurement" && l.string("status") == "LOCKED" && l.number("input").value_or(1) == 1) {
            std::lock_guard lk(m_);
            ++locked_[l.string("format").value_or("")];
        }
        return c;
    }
    std::mutex m_;
    std::string all_, line_;
    std::map<std::string, int> locked_;
};

void whole_service(const std::string& profiles, bool two) {
    // Read faster than real time, while the tones are searched for in the
    // background: on a busy machine that alone can take most of a part, so a
    // part goes on until every channel has been LOCKED for two cycles.
    Lines lines;
    const auto read = [&](const char* format) { return [&lines, format] { return lines.locked(format) >= 32; }; };
    Changing src({{"1080p59.94", true, 9, read("1920x1080p59.94")}, {"720p59.94", true, 8, read("1280x720p59.94")}, {"1080p59.94", false, 5}, {"720p59.94", false, 5}});
    Changing other({{"720p59.94", true, 4}});
    service::Config cfg;
    cfg.profile_dir = profiles;
    cfg.status_interval_s = 0.5;
    std::atomic<bool> stop{false};
    std::ostream out(&lines);
    std::vector<source::Source*> in{&src};
    if (two) in.push_back(&other);
    const auto sum = service::run(cfg, in, {&out}, stop);
    CHECK(sum.exit_code == 0);

    std::map<std::string, int> locked;                    // by format
    double off_by = 0, cropped_from = -1, cropped_to = -1;
    int mismatched = 0, locked_while_cropped = 0;
    std::istringstream is(lines.text());
    for (std::string text; std::getline(is, text);) {
        const auto l = json::parse(text);
        const auto type = l.string("type").value_or(""), what = l.string("text").value_or("");
        if (const auto* n = l.find("input"); type == "measurement" && n && n->is_number() && n->as_number() != 1) continue;
        const double t = l.number("stream_t").value_or(0);
        if (type == "event" && what.find("the picture is 1080p, but the input takes it for 720p59.94") != std::string::npos) cropped_from = t;
        if (type == "event" && what.find("the picture fits the input's format") != std::string::npos) cropped_to = t;
        if (type == "measurement" && l.string("status") == "LOCKED") {
            ++locked[l.string("format").value_or("")];
            off_by = std::max(off_by, std::abs(l.number("raw_ms").value_or(1e9) - 7.0));
            if (cropped_from > 0 && cropped_to < 0) ++locked_while_cropped;
        }
        if (type == "status" && l.string("state") == "FORMAT_MISMATCH") {
            ++mismatched;
            CHECK(l.string("picture_format") == "1080p");
            for (const auto& c : l.find("channels")->as_array()) CHECK(c.string("status") != "LOCKED");
        }
    }
    for (const auto& [f, n] : locked) std::printf("  %s: %d LOCKED readings\n", f.c_str(), n);
    std::printf("  furthest from 7 ms: %.3f ms; cropped from %.1f to %.1f s, %d status lines\n", off_by, cropped_from, cropped_to, mismatched);
    CHECK(locked.size() == 2);
    for (const auto& [f, n] : locked) CHECK(n >= 16);
    CHECK(off_by < 0.05);
    CHECK(cropped_from > 0 && cropped_to > cropped_from + 8 && mismatched > 10);
    CHECK(locked_while_cropped == 0);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const std::string part = argv[2];
    if (part == "picture") {
        picture_check();
    } else {
        whole_service(argv[1], argc > 3);
    }
    std::printf(failures ? "%d FAILED\n" : "ok\n", failures);
    return failures ? 1 : 0;
}
