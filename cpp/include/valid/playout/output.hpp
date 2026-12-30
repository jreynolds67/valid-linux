// What sends the generator's pictures and sound (spec 15.3): the seam between
// GeneratorOutput, which makes them, and the sender.
//
// Pictures cross it as v210 (10-bit 4:2:2), sound as 32-bit integer PCM
// (24-bit samples left-justified). Picture k belongs at k frame durations and
// sample s at s / 48000 on one clock, the sender's.
#pragma once

#include "valid/timecode.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace valid::playout {

// The sender refused.
struct OutputError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Display modes the appliance uses. Names match gen::VideoFormat names.
struct Mode {
    std::string name;      // "1080p59.94"
    int width = 0, height = 0;
    int fps_num = 0, fps_den = 1;   // frames, also when interlaced
    bool progressive = true;        // false: two fields a frame, upper first
    double fps() const { return double(fps_num) / fps_den; }
};

const std::vector<Mode>& modes();
// Throws OutputError listing the supported names.
Mode find_mode(const std::string& name);
// Nullptr if no supported mode matches.
const Mode* match_mode(int width, int height, int fps_num, int fps_den, bool progressive);

// v210 row size for a width (48-pixel blocks of 128 bytes).
inline long v210_row_bytes(int width) { return long((width + 47) / 48) * 128; }

enum class Completion { Displayed, Late, Dropped, Flushed };
using CompletionFn = std::function<void(std::int64_t k, Completion c, std::optional<std::uint32_t> rtp90k)>;

class Output {
public:
    virtual ~Output() = default;
    // Fewest frames that must be scheduled ahead, once enabled.
    virtual int min_preroll() const { return 1; }
    // Throws OutputError if refused.
    virtual void enable(const Mode& mode, int audio_channels) = 0;
    // Copies one v210 frame into the schedule, to be displayed at stream time
    // k frame durations, with this timecode if any. Throws OutputError if the
    // sender refuses the frame; one that refuses the timecode sends it without.
    virtual void schedule_frame(const std::uint8_t* v210, long row_bytes, std::int64_t k,
                                const timecode::Timecode* tc = nullptr) = 0;
    // Once enabled: whether timecode is to leave with the pictures (ancillary
    // data, ST 2110-40). Told at every start. False: it cannot be sent.
    virtual bool send_timecode(bool on) { return !on; }
    // Copies `frames` interleaved samples into the schedule at stream sample
    // `first_sample`. The audio and video stream clocks are one clock: sample
    // s plays at s / sample_rate seconds, frame k at k / fps.
    virtual void schedule_audio(const std::int32_t* samples, long frames, std::int64_t first_sample) = 0;
    // Starts scheduled playback at frame `first_frame` (after pre-roll).
    virtual void start(std::int64_t first_frame) = 0;
    virtual void stop() = 0;
    virtual std::uint32_t buffered_frames() = 0;
    // Where playback is now on the stream clock, in seconds (frame k starts
    // at k / fps); nullopt before it starts or when the sender does not say.
    virtual std::optional<double> stream_time_s() { return std::nullopt; }
    // Called on the sender's thread as each scheduled frame leaves the queue.
    // rtp90k: of a network sender, the frame's output RTP timestamp (a
    // rolling 90 kHz count of PTP time at the start of the frame, see
    // utc::rtp90k_to_utc_ns); nullopt when it gives none.
    virtual void on_completion(CompletionFn cb) = 0;
};

}  // namespace valid::playout
