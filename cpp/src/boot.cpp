#include "valid/boot.hpp"

#include "valid/json.hpp"
#include "valid/service.hpp"

#include <algorithm>

namespace valid::boot {

void Progress::plan(std::string key, double weight) { steps_.push_back({std::move(key), weight, 0}); }

bool Progress::at(std::string_view key, double part) {
    const auto it = std::find_if(steps_.begin(), steps_.end(), [&](const Step& s) { return s.key == key; });
    if (it == steps_.end()) return false;
    const double was = fraction();
    for (auto before = steps_.begin(); before != it; ++before) before->part = 1;
    it->part = std::max(it->part, std::clamp(part, 0.0, 1.0));
    return fraction() > was;
}

void Progress::say(std::string text) {
    if (!log_.empty() && log_.back().second == text) return;
    log_.emplace_back(service::utc_now(), std::move(text));
    while (log_.size() > kLines) log_.pop_front();
}

double Progress::fraction() const {
    double all = 0, done = 0;
    for (const auto& s : steps_) all += s.weight, done += s.weight * s.part;
    return all > 0 ? done / all : 0;
}

std::string Progress::json() const {
    std::string lines = "[";
    for (const auto& [t, text] : log_) {
        if (lines.size() > 1) lines += ',';
        lines += json::Object().add("t", t).add("text", text).str();
    }
    return json::Object().add("fraction", fraction(), 4).add_raw("log", lines + "]").str();
}

void plan_calibration(Progress& p) {
    p.plan(std::string(kPicture), 0.5);
    p.plan(std::string(kClock), 4);
    p.plan(std::string(kHand), 2);
    p.plan(std::string(kTones), 4);
    p.plan(std::string(kReadings), 8);
    p.plan(std::string(kCalibration), 8);
}

void follow(Progress& p, const Reader& r) {
    const auto of = [](int n, int all) { return std::to_string(n) + " of " + std::to_string(all); };
    if (r.picture && p.at(kPicture)) p.say("Picture and sound arriving, looking for the clock");
    if (r.clock && p.at(kClock)) p.say("Clock found, looking for its hand");
    if (r.hand && p.at(kHand)) p.say("Hand found, listening for the tones");
    if (r.channels <= 0) return;
    if (r.tones > 0 && p.at(kTones, double(r.tones) / r.channels)) p.say("Tones found on " + of(r.tones, r.channels) + " channels");
    // The first channels are read while the last tones are still being found;
    // a channel without a tone is never read.
    if ((r.tones == r.channels || r.locked > 0) && r.read > 0 && p.at(kReadings, r.read / (double(r.channels) * kToLock))) {
        if (r.locked > 0) p.say("Readings locked on " + of(r.locked, r.channels) + " channels");
        else if (r.least_read > 0) p.say("Reading " + std::to_string(r.least_read) + " taken on all channels");
    }
    if (r.cycles > 0 && p.at(kCalibration, double(r.cycles) / r.cycles_needed))
        p.say("Calibrating, cycle " + of(r.cycles, r.cycles_needed));
}

}  // namespace valid::boot
