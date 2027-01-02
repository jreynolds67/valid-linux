#pragma once
// What the page's booting screen shows: how far the start is, and the last
// things that happened.
//
// The bar moves only when a part of the start is really done; nothing in it
// runs on a timer. Each step has a weight, its share of the bar: roughly the
// seconds it took on a 4-core machine, so that the bar moves evenly. A wrong
// weight makes the bar uneven, never untrue.
//
// For display only, and never asked by the measuring. The log's lines are
// written for this screen, from fixed text and measured values: nothing from
// the config (addresses, passwords) goes in. One thread at a time.
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace valid::boot {

class Progress {
public:
    // The steps, in the order they happen; all of them before the first at().
    void plan(std::string key, double weight);
    // `part` (0 to 1) of this step is done, and every step before it is. Never
    // goes back. An unknown step is ignored. True: the bar moved.
    bool at(std::string_view key, double part = 1);
    // A line for the log. The same line twice in a row is kept once.
    void say(std::string text);

    double fraction() const;   // 0 to 1, by weight
    std::string json() const;  // {"fraction":..,"log":[{"t":..,"text":..},..]}

    static constexpr std::size_t kLines = 20;  // kept; the page shows the last few

private:
    struct Step {
        std::string key;
        double weight = 0, part = 0;
    };
    std::vector<Step> steps_;
    std::deque<std::pair<std::string, std::string>> log_;  // (t, text)
};

// The built-in generator's self-calibration, as the reader gets there. Planned
// by main, moved on by service::run.
inline constexpr std::string_view kPicture = "picture", kClock = "clock", kHand = "hand", kTones = "tones",
                                  kReadings = "readings", kCalibration = "calibration";
void plan_calibration(Progress& p);

struct Reader {
    bool picture = false;       // a picture has arrived
    bool clock = false;         // the clock is found in it
    bool hand = false;          // and the hand's band: readings can start
    int channels = 0;
    int tones = 0;              // channels whose tone is identified
    long long least_read = 0;   // the fewest readings any channel has
    double read = 0;            // readings per channel, a locked channel counted as kToLock
    int locked = 0;             // channels LOCKED
    int cycles = 0, cycles_needed = 1;  // of the calibration itself
};
inline constexpr int kToLock = 3;  // readings until a channel is LOCKED, for the bar only
void follow(Progress& p, const Reader& r);

}  // namespace valid::boot
