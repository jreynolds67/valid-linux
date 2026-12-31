// The payload of ST 2110-30 (AES67) sound packets, made into samples.
//
// A packet does not say how many channels it has, nor of how many bits a
// sample is. Read with a wrong count the channels would be mixed into each
// other, and could still read LOCKED. So what the sender's SDP says is checked
// against the packets themselves: the count and the size of a packet give its
// samples, and the RTP timestamps must go on by just as many. Nothing is
// passed on until they do, and what does not fit is refused with the reason.
//
// Not found out this way: 16 bits taken for 24 with 3/2 of the channels, which
// packs the same. That is up to the SDP alone.
#pragma once

#include "valid/net/receiver.hpp"
#include "valid/net/route.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace valid::net {

// `samples` interleaved, as L16 or L24.
std::vector<std::uint8_t> pack_sound(std::span<const std::int32_t> samples, int bits);

// One for each path of a stream.
class SoundDecoder {
public:
    // Packets are looked at over this many before they count. Enough to tell any
    // two channel counts apart that fit in one packet of 1440 bytes.
    static constexpr int kProof = 64;

    // `most`: of the sender's channels, the first so many are passed on.
    explicit SoundDecoder(int most) : most_(most) {}
    // What comes from now on; starts anew. nullopt: not known. `sure`: used from
    // the first packet on (the simulated network, which knows what it carries).
    void expect(std::optional<SoundFormat> f, bool sure = false);
    const std::optional<SoundFormat>& expected() const { return f_; }
    // Channels of what take() returns.
    int channels() const { return f_ ? std::min(f_->channels, most_) : most_; }
    // The samples are valid until the next call. nullopt: not to be used (yet).
    std::optional<SoundPacket> take(std::uint16_t seq, std::uint32_t rtp, std::int64_t arrival_tai_ns, std::span<const std::uint8_t> payload);
    // Why sound that comes is not used; empty: it is, or none came.
    const std::string& why() const { return why_; }

private:
    void again(std::uint16_t seq, std::uint32_t rtp);

    int most_;
    std::optional<SoundFormat> f_;
    std::string why_;
    bool sure_ = false, started_ = false, proven_ = false;
    int bad_ = 0;                  // looks in a row that did not fit
    std::int64_t n_ = 0;           // samples a packet
    std::uint16_t seq0_ = 0;       // where the look now going on began
    std::uint32_t rtp0_ = 0;
    std::vector<double> samples_;
};

}  // namespace valid::net
