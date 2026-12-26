// Time-of-day timecode for the generator's output (SMPTE ST 12-1), sent by the
// card as ancillary data: ST 291 packets on SDI, an ST 2110-40 stream on IP.
//
// The label of a picture is the number of pictures since local midnight:
// drop-frame at 29.97 and 59.94, so it stays within 0.1 s of the clock over a
// day; there is no drop-frame at 23.98, where it falls behind by 3.6 s an hour.
//
// It is counted, not read from the clock for each picture: the clock moves by
// some ms with every correction, and a label must never repeat or be left out
// for that. It is set from the clock at the start, at every local midnight and
// when it is out by more than kSlackS and half a picture (the clock was
// stepped, summer time began).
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

class Counter {
public:
    static constexpr double kSlackS = 0.020;

    Counter(int fps_num, int fps_den) : num_(fps_num), den_(fps_den) {}
    // Picture k, which leaves at `utc_ns`; `offset_s` is local_offset_s() then.
    Timecode at(std::int64_t k, std::int64_t utc_ns, std::int64_t offset_s);
    // The next picture is set from the clock.
    void restart() { set_ = false; }
    long long times_set() const { return times_set_; }

private:
    int num_, den_;
    bool set_ = false;
    std::int64_t day_ = 0;      // local day the count belongs to
    std::int64_t base_ = 0;     // picture k is number base_ + k of it
    long long times_set_ = 0;
};

}  // namespace valid::timecode
