// What sends the generator's pictures and sound (spec 15.3): the seam between
// GeneratorOutput, which makes them, and a card or a network sender.
//
// Pictures cross it as v210 (10-bit 4:2:2), sound as 32-bit integer PCM
// (24-bit samples left-justified). Picture k belongs at k frame durations and
// sample s at s / 48000 on one clock, the sender's.
#pragma once

#include "valid/timecode.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace valid::playout {

// The card, or whatever sends, refused.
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

// Counts since the output started.
struct SendStats {
    bool timed = false;            // false: scheduled playback, the rest is 0
    double at_ms = 0;              // the chosen moment
    long long sent = 0;
    long long missed_slots = 0;    // the sender woke too late
    long long starved = 0;         // no picture was ready for its slot
    long long restarts = 0;        // sound and picture started again together
    std::string restart_reason;    // the last one's
    long long slow_copies = 0;     // the card took over kSlowCopyMs
    double worst_copy_ms = 0;
    double worst_late_ms = 0;      // furthest past the chosen moment, of those sent
    void add(const SendStats& o) {   // the counts of an output before this one
        sent += o.sent;
        missed_slots += o.missed_slots;
        starved += o.starved;
        restarts += o.restarts;
        if (restart_reason.empty()) restart_reason = o.restart_reason;
        slow_copies += o.slow_copies;
        worst_copy_ms = std::max(worst_copy_ms, o.worst_copy_ms);
        worst_late_ms = std::max(worst_late_ms, o.worst_late_ms);
    }
    // The first picture may have left a frame before its time, and all after
    // it with it: its copy ended before the card had taken up the frame
    // ahead. Only where pictures leave at the second boundary (SendTiming).
    bool early_start = false;
    double first_copy_ms = 0;
    double start_us = 0;           // the frame boundary of the first picture, on the card's clock
};

// v210 row size for a width (48-pixel blocks of 128 bytes).
inline long v210_row_bytes(int width) { return long((width + 47) / 48) * 128; }

// How pictures reach the card. Auto: at a chosen moment of the frame
// (timed_send.hpp) on an ST 2110 card, else by the driver's scheduled
// playback. Timed: OutputError in a format whose moment is not known.
enum class SendMode { Auto, Scheduled, Timed };

enum class Completion { Displayed, Late, Dropped, Flushed };
using CompletionFn = std::function<void(std::int64_t k, Completion c, std::optional<std::uint32_t> rtp90k)>;

class Output {
public:
    virtual ~Output() = default;
    // Before enable(). A card without a choice ignores it.
    virtual void set_send_mode(SendMode m) { (void)m; }
    // Fewest frames that must be scheduled ahead, once enabled.
    virtual int min_preroll() const { return 1; }
    virtual SendStats send_stats() { return {}; }
    // Throws OutputError if refused.
    virtual void enable(const Mode& mode, int audio_channels) = 0;
    // Once enabled: switches on this output's picture and sound streams, which
    // an ST 2110 card has off after a restart of Windows, taking pictures and
    // saying nothing (docs/FINDINGS.md 6.23). False: the card refused.
    virtual bool switch_on() { return true; }
    // Copies one v210 frame into the schedule, to be displayed at stream time
    // k frame durations, with this timecode if any. Throws OutputError if the
    // card refuses the frame; one that refuses the timecode sends it without.
    virtual void schedule_frame(const std::uint8_t* v210, long row_bytes, std::int64_t k,
                                const timecode::Timecode* tc = nullptr) = 0;
    // Once enabled: whether timecode is to leave the card. An ST 2110 card has
    // a stream of its own for it (ancillary data, ST 2110-40), which is only
    // touched here. The card keeps it as it was over a restart of VALID, and
    // cannot be asked, so it is told at every start. False: the card cannot send it, or refused.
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
    // at k / fps); nullopt before it starts or when the card does not say.
    virtual std::optional<double> stream_time_s() { return std::nullopt; }
    // Called on the card's thread as each scheduled frame leaves the queue.
    // rtp90k: on an ST 2110 card, the frame's output RTP timestamp (a
    // rolling 90 kHz count of PTP time at the start of the frame, see
    // utc::rtp90k_to_utc_ns); nullopt on SDI or when the card gives none, as
    // the DeckLink IP HD Optical does.
    virtual void on_completion(CompletionFn cb) = 0;
};

}  // namespace valid::playout
