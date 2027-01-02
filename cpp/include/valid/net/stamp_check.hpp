// Looks all the time whether packets are still stamped right.
//
// Every reading rests on the senders' RTP timestamps, and Latency on the
// stamps of arrival too. A stamp that goes wrong and stays wrong shows in no
// single packet, but the shortest way from one stamp to the next is steady:
//
//   - from a packet's arrival stamp to when the program had it: moves when the
//     card's stamps move against this computer's clock;
//   - from a packet's RTP time to its arrival: moves when the sender's stamps
//     or the network do. Sound and picture each, if arrival is known in true
//     time (PTP); otherwise only how far they are apart.
//
// The shortest of each window is compared with what it was in the first
// ones. How much is a lot is learned from how much it moved in those. It only
// says what it sees: no reading is changed or stopped.
//
// PROVISIONAL: nothing here was measured on a card. Every number is a setting
// ("network.stamp_check").
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <vector>

namespace valid::net {

// Who says when a packet arrived.
enum class Stamps { Unknown, Card, Software, Simulated };
const char* stamps_name(Stamps s);   // "unknown", "card", "software", "simulated"

struct StampSettings {
    double window_s = 1;
    int learn = 10;               // windows until it is known what is normal
    double limit_us = 0;          // a move by more is said; 0: learned, as below
    double times = 4;             // so many times what it moved by while learning,
    double least_card_us = 25;    // and at least this: with the card's stamps,
    double least_us = 500;        // or with this computer's, which come late when it is busy
};

class StampCheck {
public:
    explicit StampCheck(StampSettings s = {}, Stamps by = Stamps::Unknown) : s_(s), by_(by) {}
    // A packet. handed_ns: when the program had it (0: not known), arrival_ns:
    // its stamp, both by the same clock. transit_ns: arrival less RTP time.
    void sound(std::int64_t handed_ns, std::int64_t arrival_ns, std::int64_t transit_ns) { packet(0, handed_ns, arrival_ns, transit_ns); }
    void picture(std::int64_t handed_ns, std::int64_t arrival_ns, std::int64_t transit_ns) { packet(1, handed_ns, arrival_ns, transit_ns); }
    // Whether transit is in true time. A change starts anew.
    void absolute(bool on);
    void reset();                              // another source, or the card's clock was set
    std::vector<std::string> take_events();
    long long moves() const { return moves_; }
    // By how much the pictures' arrival stamps, which Latency rests on, have moved
    // against this computer's clock, all said moves together; > 0: later than they were.
    double stamps_moved_us() const { return stamps_moved_us_; }

private:
    enum Series { HandSound, HandPicture, Sound, Picture, Apart, kSeries };
    struct Track {
        std::deque<double> seen;               // us, the shortest of the last windows
        std::optional<double> base;
        double limit = 0;
        int over = 0;                          // windows in a row
        bool drifts = false;
        int calm = 0;
    };
    void packet(std::size_t kind, std::int64_t handed_ns, std::int64_t arrival_ns, std::int64_t transit_ns);
    void close();
    void say(const std::vector<int>& who);

    StampSettings s_;
    Stamps by_;
    bool absolute_ = false;
    std::int64_t from_ns_ = 0;                 // the window's start
    std::array<std::optional<std::int64_t>, 4> least_;
    std::array<Track, kSeries> tracks_;
    std::vector<std::string> events_;
    long long moves_ = 0;
    double stamps_moved_us_ = 0;
};

}  // namespace valid::net
