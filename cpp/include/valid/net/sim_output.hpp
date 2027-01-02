// A simulated ST 2110 sender for the generator's output, and what hears it.
//
// SimOutput sends what playout::GeneratorOutput hands it as a sender locked to
// PTP would: picture k and sample S(k) on one PTP grid, sound in 0.125 ms
// packets. Of an interlaced frame each field leaves at its own moment. SimWire carries it to any number of WirePorts, each an input
// (NetSource) of its own. No card's faults are copied.
#pragma once

#include "valid/net/anc.hpp"
#include "valid/net/merge.hpp"
#include "valid/net/receiver.hpp"
#include "valid/net/route.hpp"
#include "valid/net/sound.hpp"
#include "valid/playout/output.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace valid::net {

// The next moment (as a count of 48 kHz samples since the PTP epoch) after
// now_tai_ns at which a sample, a picture of this rate and a whole 90 kHz tick
// fall together on the PTP grid: six a second, of 25 and 50 pictures a second one.
std::int64_t next_grid_start(std::int64_t now_tai_ns, int fps_num, int fps_den);

class SimWire {
public:
    struct Item {
        Essence kind = Essence::Audio;
        std::uint32_t seq = 0;                      // of the packet, or of a picture's first one
        std::uint32_t rtp = 0;
        int field = -1;                             // picture: as Picture::field; v210 is the whole frame
        std::int64_t arrival_tai_ns = 0;
        int width = 0, height = 0, channels = 0;
        std::shared_ptr<const std::vector<std::uint8_t>> v210;
        std::vector<std::uint8_t> sound;            // the payload: L24, `channels` of it
        std::vector<std::uint8_t> anc;              // the payload: anc.hpp
        bool complete = true;                       // picture: no packet lost on the way
        int path = 0;                               // the network it is on: 0 red, 1 blue
        std::shared_ptr<const Address> to;          // null: the sender has no route
    };
    // One listener's queue. What it does not take in time is lost for it, as
    // on a network, unless the sender waits (SimSendOptions::realtime off).
    class Tap;
    std::shared_ptr<Tap> listen();
    void send(Item item, bool wait, const std::atomic<bool>& quit);
    // What the network does to each item, for tests: false loses it. Called by
    // the senders' threads; empty: nothing.
    void weather(std::function<bool(Item&)> f);
    // The timecodes sent, with their picture's number: the last ones.
    void timecode(std::int64_t k, const timecode::Timecode& tc);
    std::vector<std::pair<std::int64_t, timecode::Timecode>> timecodes() const;

private:
    mutable std::mutex m_;
    std::function<bool(Item&)> weather_;
    std::vector<std::weak_ptr<Tap>> taps_;
    std::deque<std::pair<std::int64_t, timecode::Timecode>> timecodes_;
};

// The one that the program's output sends on and its inputs listen to.
std::shared_ptr<SimWire> shared_wire();

struct SimSendOptions {
    // Pictures leave at their moment on this machine's clock, taken for PTP.
    // Otherwise as soon as they are there and every listener has room, from
    // the moment start_tai_s on (see SimOptions).
    bool realtime = true;
    std::int64_t start_tai_s = 1001LL * 1790000;
};

class SimOutput final : public playout::Output {
public:
    // `route`: where it sends, followed while it runs; a stream that has none
    // is not sent, and the clock runs on. Null: sent without an address.
    explicit SimOutput(std::shared_ptr<SimWire> wire, SimSendOptions opt = {}, std::shared_ptr<const Route> route = nullptr);
    ~SimOutput() override;
    void enable(const playout::Mode& mode, int audio_channels) override;
    // Both throw OutputError once the sender has run out of sound: the output
    // is then to be started anew, picture and sound together.
    void schedule_frame(const std::uint8_t* v210, long row_bytes, std::int64_t k, const timecode::Timecode* tc) override;
    void schedule_audio(const std::int32_t* samples, long frames, std::int64_t first_sample) override;
    bool send_timecode(bool on) override;
    void start(std::int64_t first_frame) override;
    void stop() override;
    std::uint32_t buffered_frames() override;
    int min_preroll() const override { return 2; }   // a picture is done when the next one leaves
    std::optional<double> stream_time_s() override;
    void on_completion(playout::CompletionFn cb) override;

private:
    struct Ready {
        std::int64_t k = 0;
        std::shared_ptr<const std::vector<std::uint8_t>> v210;
        std::optional<timecode::Timecode> tc;
    };
    void run();
    // Once to each path of its stream.
    void send(const SimWire::Item& item, const std::array<std::shared_ptr<const Address>, kPaths>& to);
    std::int64_t samples_before(std::int64_t k) const { return k * 48000 * mode_.fps_den / mode_.fps_num; }

    std::shared_ptr<SimWire> wire_;
    SimSendOptions opt_;
    std::shared_ptr<const Route> route_;
    playout::Mode mode_;
    int ch_ = 0;

    std::mutex m_;
    std::condition_variable cv_;
    std::atomic<bool> quit_{false};
    std::string failed_;
    std::deque<Ready> frames_;
    std::vector<std::int32_t> sound_;    // from sample sound_at_
    std::int64_t sound_at_ = 0;
    std::int64_t first_ = 0;
    std::int64_t start_ = -1;            // of stream time 0, samples since the PTP epoch; -1: not started
    bool timecode_on_ = false;
    std::mutex done_m_;                  // held while completion_ runs
    playout::CompletionFn completion_;
    std::thread thread_;
};

// An input that hears a SimWire.
class WirePort final : public Port {
public:
    // `fmt`: what is sent; its audio_channels are the channels taken.
    // `route`: the streams it takes, followed while it runs. Null: all.
    WirePort(std::shared_ptr<SimWire> wire, profile::InputFormat fmt, const std::atomic<bool>* stop = nullptr,
             std::shared_ptr<const Route> route = nullptr);
    profile::InputFormat format() const override { return fmt_; }
    std::string describe() const override { return "simulated ST 2110 input from the generator output"; }
    bool feed(Receiver& r) override;
    std::string end_reason() const override { return "stopped"; }
    void want_color(bool on) override { color_ = on; }
    std::optional<Paths> paths() const override;
    std::string sound_refused() const override;
    Stamps stamps() const override { return Stamps::Simulated; }

private:
    std::shared_ptr<SimWire::Tap> tap_;
    profile::InputFormat fmt_;
    std::array<SoundDecoder, kPaths> sound_;
    const std::atomic<bool>* stop_;
    std::shared_ptr<const Route> route_;
    unsigned version_ = 0;
    Route::All taken_;
    Merge merge_;
    bool color_ = false;
    std::vector<std::uint8_t> luma_, cb_, cr_;
};

}  // namespace valid::net
