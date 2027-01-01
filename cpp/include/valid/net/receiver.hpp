// An ST 2110 input on a plain network card.
//
// A Port (a network card, or SimPort) hands over what arrived: sound packets
// with their RTP sequence number and timestamp, and whole pictures with
// theirs. The Receiver puts them on one time line, that of the senders' RTP
// timestamps (TAI), and nothing else decides where a sample or a picture
// goes: not when it arrived, not how many came before it.
//
//   - A lost sound packet is known by its number. It becomes silence of the
//     same length, said in Unit::missing, so that nothing is timed on it and
//     the sound after it stays in its place. Closed up instead, every later
//     reading would be off by its length, and still LOCKED.
//   - Packets that overtook each other are put back in order; the second copy
//     of one is dropped.
//   - A longer loss, or timestamps that jump, is a discontinuity.
//   - A picture with packets missing is left out, never shown with old rows.
//   - A source that changes its format is followed: the pictures say their size
//     and their timestamps the rate. Pictures of another size are left out
//     until kFormatStands in a row agree; then a discontinuity says the new
//     format (Unit::format).
//   - Interlaced: each field is a picture of its own with its own timestamp,
//     half a frame apart, and the format counts fields (InputFormat::by_field).
//
// No reading is looked at here, and no sound is changed.
#pragma once

#include "valid/net/stamp_check.hpp"
#include "valid/ptp.hpp"
#include "valid/source.hpp"
#include "valid/transport.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace valid::net {

struct SoundPacket {
    std::uint16_t seq = 0;
    std::uint32_t rtp = 0;               // media clock: sample count since the PTP epoch, 32 bits
    std::int64_t arrival_tai_ns = 0;     // only picks the wrap of rtp, and is looked at by StampCheck
    std::int64_t handed_tai_ns = 0;      // when the port had it, by the same clock; 0: not known
    std::span<const double> samples;     // interleaved
};

struct Picture {
    std::uint32_t rtp = 0;               // 90 kHz
    std::int64_t first_tai_ns = 0;       // when its first packet came in (the card's clock)
    std::int64_t handed_tai_ns = 0;      // as SoundPacket's
    bool complete = true;                // no packet of it missing
    std::uint32_t seq = 0;               // the number of its first packet; only for Merge
    int field = -1;                      // interlaced: 0 upper, 1 lower; `frame` is then a whole picture made of it
    video::Frame frame;
};

struct Counts {
    long long packets = 0, lost = 0, reordered = 0, late = 0;   // sound packets; late: also second copies
    long long pictures = 0, incomplete = 0;
    long long jumps = 0;                 // discontinuities said here
    long long stamp_moves = 0;           // see StampCheck
};

inline constexpr std::size_t kReorder = 8;        // packets waited for one that is not there (1 ms at 0.125 ms)
// With a second path, whose copy may come up to 10 ms later (ST 2022-7, class A).
inline constexpr double kReorderTwoPathsS = 0.011;
inline constexpr double kLongestFillS = 0.034;    // a longer loss is a discontinuity: two pictures

inline constexpr std::size_t kFormatStands = 8;   // pictures in a row that agree on a new format

struct PathState {                   // see merge.hpp
    bool wanted = false;             // connected to something
    long long packets = 0, lost = 0; // sound packets and pictures; a broken picture is lost
    std::int64_t last_ns = 0;        // when something last came (TAI)
    bool foreign = false;            // carries something else than the other path
};
using Paths = std::array<PathState, 2>;

class Receiver {
public:
    explicit Receiver(const profile::InputFormat& fmt, StampCheck check = StampCheck{});
    void sound(const SoundPacket& p);
    void picture(const Picture& p);
    // A picture came broken on every path.
    void missed_picture() { ++n_.pictures; ++n_.incomplete; }
    // What is missing is waited for longer: a second path may still bring it.
    void two_paths(bool on) { two_paths_ = on; }
    // What comes from now on is from another source (or nothing comes). Said as
    // a lost signal: no reading goes on across it, also where the timestamps
    // of both sources happen to follow each other.
    void switched(const std::string& why);
    // Sound packets have so many channels from now on.
    void channels(int n);
    // Nothing more comes: what was held back is passed on.
    void finish();
    // The next unit, valid until the next call; nullopt: nothing yet.
    std::optional<source::Unit> pop();
    const profile::InputFormat& format() const { return fmt_; }   // as of the last picture taken in
    const Counts& counts() const { return n_; }
    transport::Reading transport() const { return timer_.reading(); }
    // Of the card that the packets come in on.
    void ptp(std::optional<bool> locked, std::optional<long long> margin_ns);
    // What takes arrival times to true TAI, from PTP; nullopt: not known well.
    void true_time(std::optional<std::int64_t> add_ns);
    StampCheck& stamps() { return check_; }

private:
    struct Item {
        source::Unit u;
        std::vector<double> audio;
        std::vector<std::uint8_t> luma, cb, cr;
    };
    struct Held { std::int64_t at = 0; std::vector<double> samples; };

    void origin(std::int64_t tai_ns);
    double sound_time(std::int64_t sample) const;
    void take(std::int64_t at, std::span<const double> samples);
    void drain(bool all);
    void restart_sound(std::int64_t at, const std::string& why);
    void append(std::span<const double> samples);
    void flush();
    void say(const std::string& why, double t);
    void jump(const std::string& why, double t);   // say(), counted
    double picture_time(std::int64_t ticks) const;
    void follow(std::int64_t ticks, const Picture& p);
    bool fits(const Picture& p) const;

    profile::InputFormat fmt_;
    int ch_ = 0;
    std::int64_t rate_ = 48000;
    std::optional<std::int64_t> t0_s_;   // TAI second that is stream time 0
    std::deque<Item> out_;
    Item current_;
    Counts n_;
    transport::Timer timer_;
    StampCheck check_;
    std::int64_t true_add_ns_ = 0;
    std::optional<bool> ptp_locked_;
    std::optional<long long> ptp_margin_ns_;

    // Sound: the next packet's number (unwrapped) and first sample.
    bool heard_ = false;
    std::int64_t next_seq_ = 0, next_at_ = 0;
    std::map<std::int64_t, Held> held_;  // by number
    bool two_paths_ = false;
    int off_ = 0, behind_ = 0;           // packets in a row stamped elsewhere / numbered before the next
    std::vector<double> block_;          // from block_at_, not yet passed on
    std::int64_t block_at_ = 0;
    std::size_t block_missing_ = 0;

    // Pictures: the first one's place in 90 kHz ticks, not rounded.
    std::optional<double> x0_;
    std::int64_t first_tick_ = 0;
    std::int64_t last_n_ = -1;
    double last_picture_s_ = 0;
    std::deque<std::int64_t> stamps_;    // the last ones, all of pictures of this size:
    int width_ = 0, height_ = 0;
    bool fields_ = false;
};

// Arrival times as a port hands them on, out of a card's own stamps. A stamp
// that cannot be, because it lies ahead of now or far back, gives way to now.
class CardStamps {
public:
    explicit CardStamps(const ptp::Follower& card) : card_(card) {}
    std::int64_t arrival_tai_ns(std::int64_t stamp_tai_ns, std::int64_t now_tai_ns);
    long long replaced() const { return replaced_; }

private:
    const ptp::Follower& card_;
    long long replaced_ = 0;
};

class Port {
public:
    virtual ~Port() = default;
    // Who stamps the packets' arrival.
    virtual Stamps stamps() const { return Stamps::Unknown; }
    virtual long long stamps_replaced() const { return 0; }   // see CardStamps
    virtual profile::InputFormat format() const = 0;   // audio_channels: those of sound packets, until Receiver::channels()
    virtual std::string describe() const = 0;
    // Hands on what came next. Blocks until something does; false: the end.
    virtual bool feed(Receiver& r) = 0;
    virtual std::string end_reason() const { return {}; }   // after feed() said false
    virtual void want_color(bool on) { (void)on; }          // before each feed()
    // Of an input that can take a stream on two paths: how each is doing.
    virtual std::optional<Paths> paths() const { return std::nullopt; }
    // Why sound that arrives is not used; empty: it is, or none does.
    virtual std::string sound_refused() const { return {}; }
    // SimPort: the source it sends (its generator can be changed while running).
    virtual source::Source* simulated() { return nullptr; }
};

class NetSource final : public source::Source {
public:
    explicit NetSource(std::unique_ptr<Port> port, const StampSettings& check = {});
    profile::InputFormat format() const override;   // changes with a Unit::format
    std::string describe() const override { return port_->describe(); }
    const char* source_class() const override { return "st2110"; }
    source::Unit next() override;
    // Both from any thread.
    transport::Reading transport() const override;
    // PTP of the card whose clock the process goes by; nullopt: none.
    std::optional<st2110::CardReport> ip_report() const override;
    Counts counts() const;
    std::optional<Paths> paths() const;
    std::string sound_refused() const;
    Stamps stamps() const { return port_->stamps(); }
    long long stamps_replaced() const;
    // For how long no picture came with an arrival time of the card's that can be.
    double stamps_unusable_s() const;
    double stamps_moved_us() const;                 // see StampCheck
    std::vector<std::string> take_events() const;   // of StampCheck
    source::Source* simulated() const { return port_->simulated(); }

private:
    std::unique_ptr<Port> port_;
    Receiver rx_;
    bool ended_ = false;
    std::int64_t asked_ptp_ns_ = 0;
    bool by_ptp_ = false;                // UTC is
    long long card_steps_ = 0;
    std::int64_t unusable_from_ns_ = 0;  // 0: the last picture's arrival time was the card's
    mutable std::mutex m_;               // what is below
    profile::InputFormat fmt_;
    Counts counts_;
    std::optional<Paths> paths_;
    std::string sound_refused_;
    long long stamps_replaced_ = 0;
    double stamps_unusable_s_ = 0, stamps_moved_us_ = 0;
    mutable std::vector<std::string> events_;
    transport::Reading transport_;
};

}  // namespace valid::net
