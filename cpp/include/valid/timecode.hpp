// Time-of-day timecode for the generator's output (SMPTE ST 12-1), sent by the
// card as ancillary data: ST 291 packets on SDI, an ST 2110-40 stream on IP.
//
// The label of a picture is counted from the last daily jam: at that time of the
// local day it is set to the exact time, and it runs on from there until the
// next one, over midnight too. It is drop-frame at 29.97 and 59.94, which gains
// 2.6 pictures of 29.97 a day; there is no drop-frame at 23.98, where it falls
// behind by 3.6 s an hour. House timecode is jammed once a day as well, so with
// the same jam time the two agree all day.
//
// It is counted, not read from the clock for each picture: the clock moves by
// some ms with every correction, and a label must never repeat or be left out
// for that. It is set again only at the start, at the jam and when it is out by
// more than kSlackS and half a picture: the clock was stepped, or summer time
// began or ended. Then it is what it would be had it run since the last jam, so
// the hour changes and the pictures gained since stay.
#pragma once

#include <cstdint>
#include <string>

namespace valid::timecode {

// Seconds that local time is ahead of UTC at this moment, by the PC's time zone.
std::int64_t local_offset_s(std::int64_t utc_ns);

struct Timecode {
    int hours = 0, minutes = 0, seconds = 0;
    int frames = 0;       // 0 to nominal - 1, so up to 59 at 59.94
    int nominal = 30;     // pictures a second in the label
    bool drop = false;

    // Above 30 pictures a second the packet has no room for the frame number:
    // two pictures share one, and the second is marked (ST 12-2).
    bool pairs() const { return nominal > 30; }
    int wire_frames() const { return pairs() ? frames / 2 : frames; }
    bool second_of_pair() const { return pairs() && frames % 2 != 0; }

    std::string text() const;   // "10:23:45;12"
    bool operator==(const Timecode&) const = default;
};

// The label of the n-th picture since midnight (n >= 0; wraps after 24 h of labels).
Timecode label(std::int64_t n, int fps_num, int fps_den);
// The number of the first picture of a minute of the day, 0 to 1439.
std::int64_t minute_number(int minute, int fps_num, int fps_den);

// Minutes since midnight of "HH:MM" and back; the first throws std::invalid_argument.
int parse_jam_time(const std::string& s);
std::string jam_time_text(int minute);

// The jam time of every timecode this process makes: from the config, or the
// page's Settings > Clock. Read for each picture, so a change is taken at once.
int process_jam();
void set_process_jam(int minute);

class Counter {
public:
    static constexpr double kSlackS = 0.020;

    // jam_min: when in the local day it is set to the exact time, in minutes.
    Counter(int fps_num, int fps_den, int jam_min = 0) : num_(fps_num), den_(fps_den), jam_min_(jam_min) {}
    // Picture k, which leaves at `utc_ns`; `offset_s` is local_offset_s() then.
    Timecode at(std::int64_t k, std::int64_t utc_ns, std::int64_t offset_s);
    // Another jam time: the next picture is counted from it.
    void set_jam(int jam_min) {
        if (jam_min != jam_min_) set_ = false;
        jam_min_ = jam_min;
    }
    // The next picture is set from the clock.
    void restart() { set_ = false; }
    long long times_set() const { return times_set_; }

private:
    int num_, den_, jam_min_;
    bool set_ = false;
    std::int64_t day_ = 0;      // local day of the jam it is counted from
    std::int64_t base_ = 0;     // picture k is number base_ + k of it
    long long times_set_ = 0;
};

}  // namespace valid::timecode
