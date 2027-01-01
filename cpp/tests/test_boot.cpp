// The booting screen's progress (boot.hpp): it only goes forward, and only
// with what the reader has found.
#include "valid/boot.hpp"
#include "valid/json.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace valid;

static int failures = 0;
static void expect(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}
static std::vector<std::string> lines(const boot::Progress& p) {
    std::vector<std::string> out;
    const auto d = json::parse(p.json());
    for (const auto& l : d.find("log")->as_array()) out.push_back(*l.string("text"));
    return out;
}

int main() {
    {
        boot::Progress p;
        expect(p.fraction() == 0 && lines(p).empty(), "nothing planned: an empty bar, no lines");
        p.plan("a", 1), p.plan("b", 3);
        expect(!p.at("c") && p.fraction() == 0, "an unknown step is ignored");
        expect(p.at("b", 0.5) && p.fraction() == 0.625, "a step completes those before it");
        expect(!p.at("b", 0.2) && !p.at("a", 0) && p.fraction() == 0.625, "never goes back");
        expect(p.at("b", 7) && p.fraction() == 1, "never past the end");
        p.say("x"), p.say("x"), p.say("say \"y\"");
        expect(lines(p) == std::vector<std::string>{"x", "say \"y\""}, "a repeated line is kept once; quotes survive");
        for (int i = 0; i < 100; ++i) p.say(std::to_string(i));
        expect(lines(p).size() == boot::Progress::kLines && lines(p).back() == "99", "the newest lines are kept");
    }
    {
        boot::Progress p;
        boot::plan_calibration(p);
        boot::Reader r;
        r.channels = 16, r.cycles_needed = 3;
        boot::follow(p, r);
        expect(p.fraction() == 0 && lines(p).empty(), "no picture yet: the bar stands still");
        double last = 0;
        bool forward = true;
        const auto next = [&] {
            boot::follow(p, r);
            forward = forward && p.fraction() > last;
            last = p.fraction();
            boot::follow(p, r);   // the same again: nothing moves, nothing is said
            forward = forward && p.fraction() == last;
        };
        r.picture = true, next();
        r.clock = true, next();
        r.hand = true, next();
        r.tones = 8, next();
        r.tones = 16, r.read = 8, next();
        r.read = 16, r.least_read = 1, next();
        r.read = 32, r.least_read = 2, next();
        r.read = 40, r.locked = 8, r.cycles = 1, next();
        r.read = 48, r.locked = 16, r.cycles = 2, next();
        expect(forward, "every find moves the bar on, and only a find does");
        expect(last < 1, "not full before the calibration is done");
        expect(lines(p) == std::vector<std::string>{
                               "Picture and sound arriving, looking for the clock", "Clock found, looking for its hand",
                               "Hand found, listening for the tones", "Tones found on 8 of 16 channels", "Tones found on 16 of 16 channels",
                               "Reading 1 taken on all channels", "Reading 2 taken on all channels",
                               "Readings locked on 8 of 16 channels", "Calibrating, cycle 1 of 3", "Calibrating, cycle 2 of 3"},
               "each find is said once, in order");
    }
    {   // channels without a tone are never read: the calibration goes on without them
        boot::Progress p;
        boot::plan_calibration(p);
        boot::Reader r;
        r.picture = r.clock = r.hand = true;
        r.channels = 16, r.tones = 2, r.read = 6, r.locked = 2, r.cycles = 3, r.cycles_needed = 3;
        boot::follow(p, r);
        expect(p.fraction() == 1, "a bar with silent channels still fills");
    }
    std::printf("%d failures\n", failures);
    return failures ? 1 : 0;
}
