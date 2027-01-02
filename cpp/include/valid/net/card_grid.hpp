// When each picture and sample of the output leaves, and with which RTP timestamp,
// as a sender locked to PTP has it (ST 2110-10, 7.6): picture n, sample s and the
// timestamps' zero all count from the PTP epoch. In whole numbers throughout, so that
// nothing builds up.
#pragma once

#include "valid/playout/output.hpp"

#include <cstdint>

namespace valid::net {

class Grid {
public:
    // Stream time 0, where picture `first` is: samples of 48 kHz since the PTP
    // epoch, from next_grid_start(), so that sample, picture and tick fall together.
    Grid() = default;
    Grid(std::int64_t start_samples, std::int64_t first, const playout::Mode& m) : start_(start_samples), first_(first), num_(m.fps_num), den_(m.fps_den) {}

    // 90 kHz ticks since the epoch, of a picture or its lower field.
    std::int64_t tick(std::int64_t k, bool lower) const { return start_ * 15 / 8 + (2 * (k - first_) + lower) * den_ * 90000 / (2 * num_); }
    // The first whole ns of that tick: whoever makes a timestamp of it again gets the same one.
    std::int64_t picture_tai_ns(std::int64_t k, bool lower) const {
        const std::int64_t t = tick(k, lower);
        return t / 9 * 100000 + (t % 9 * 100000 + 8) / 9;
    }
    // Of the stream's sample s, by its own count.
    std::int64_t sample(std::int64_t s) const { return start_ + s - samples_before(first_); }
    std::int64_t sample_tai_ns(std::int64_t s) const {
        const std::int64_t a = sample(s);
        return a / 48000 * 1000000000 + (a % 48000 * 62500 + 2) / 3;
    }
    std::int64_t samples_before(std::int64_t k) const { return k * 48000 * den_ / num_; }

private:
    std::int64_t start_ = 0, first_ = 0, num_ = 1, den_ = 1;
};

}  // namespace valid::net
