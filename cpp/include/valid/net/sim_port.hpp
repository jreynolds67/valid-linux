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
    // The source runs in real time: its time 0 is a moment just after the
    // first feed(), and packets arrive when they are made. Otherwise time 0 is
    // start_tai_s and packets arrive delay_ns after their timestamp.
    bool realtime = false;
    // A multiple of 1001: there a picture of every format and a sound sample
    // both lie on the PTP grid.
    std::int64_t start_tai_s = 1001LL * 1790000;
    std::int64_t delay_ns = 600000;      // from the timestamp to the first packet's arrival
    std::uint16_t first_seq = 0;
    // Called with each packet before it is sent, numbered from 0; hands it to
    // the receiver itself, as often and as it likes. Empty: sent as it is.
    std::function<void(long long index, SoundPacket& p, Receiver& r)> on_sound;
    std::function<void(long long index, Picture& p, Receiver& r)> on_picture;
    // In real time: packets are stamped by this card's clock, as a real port has
    // it, and `follower`, which reads the same clock, takes the stamps to ours.
    std::function<std::int64_t(std::int64_t system_ns)> card_stamp;
    const ptp::Follower* follower = nullptr;
};

class SimPort final : public Port {
public:
    SimPort(std::unique_ptr<source::Source> from, int channels, SimOptions opt = {});
    profile::InputFormat format() const override {
        auto f = from_->format();
        f.audio_channels = ch_;
        return f;
    }
    std::string describe() const override { return "simulated ST 2110 input: " + from_->describe(); }
    bool feed(Receiver& r) override;
    Stamps stamps() const override { return card_ ? Stamps::Card : Stamps::Simulated; }
    long long stamps_replaced() const override { return card_ ? card_->replaced() : 0; }
    std::string end_reason() const override { return end_; }
    void want_color(bool on) override { from_->set_want_color(on); }
    source::Source* simulated() override { return from_.get(); }

private:
    std::unique_ptr<source::Source> from_;
    int ch_;
    SimOptions opt_;
    std::optional<CardStamps> card_;
    std::int64_t arrival(std::int64_t now_tai_ns);
    std::string end_;
    std::int64_t start_ = -1;            // time 0 as a 48 kHz sample count since the PTP epoch
    std::int64_t samples_ = 0, pictures_ = 0;
    long long packets_ = 0;
    std::vector<double> rest_;           // less than a packet
};

}  // namespace valid::net
