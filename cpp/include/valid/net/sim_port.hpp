// SimPort: a simulated ST 2110 network input. It sends another source (the
// built-in generator) as a sender locked to PTP would: 0.125 ms sound packets
// and whole pictures, each with the RTP timestamp of its own time, cut off
// to a whole tick.
//
// It copies no card's faults. What a test wants to go wrong on the network
// (a packet lost, doubled, overtaken) it does itself in on_sound/on_picture.
#pragma once

#include "valid/net/receiver.hpp"

#include <functional>

namespace valid::net {

struct SimOptions {
    // TAI second of the source's time 0. A multiple of 1001: there a picture
    // of every format and a sound sample both lie on the PTP grid.
    std::int64_t start_tai_s = 1001LL * 1790000;
    std::int64_t delay_ns = 600000;      // from the timestamp to the first packet's arrival
    std::uint16_t first_seq = 0;
    // Called with each packet before it is sent, numbered from 0; hands it to
    // the receiver itself, as often and as it likes. Empty: sent as it is.
    std::function<void(long long index, SoundPacket& p, Receiver& r)> on_sound;
    std::function<void(long long index, Picture& p, Receiver& r)> on_picture;
};

class SimPort final : public Port {
public:
    SimPort(std::unique_ptr<source::Source> from, int channels, SimOptions opt = {});
    profile::InputFormat format() const override { return from_->format(); }
    int channels() const override { return ch_; }
    std::string describe() const override { return "simulated ST 2110 input: " + from_->describe(); }
    bool feed(Receiver& r) override;

private:
    std::unique_ptr<source::Source> from_;
    int ch_;
    SimOptions opt_;
    std::int64_t samples_ = 0, pictures_ = 0;
    long long packets_ = 0;
    std::vector<double> rest_;           // less than a packet
};

}  // namespace valid::net
