#include "valid/net/sound.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace valid::net {

std::vector<std::uint8_t> pack_sound(std::span<const std::int32_t> samples, int bits) {
    const int drop = 32 - bits;
    const std::int64_t top = (std::int64_t{1} << (bits - 1)) - 1;
    std::vector<std::uint8_t> out;
    out.reserve(samples.size() * static_cast<std::size_t>(bits / 8));
    for (const std::int32_t s : samples) {
        const std::int64_t v = std::min((static_cast<std::int64_t>(s) + (std::int64_t{1} << (drop - 1))) >> drop, top);
        for (int b = bits - 8; b >= 0; b -= 8) out.push_back(static_cast<std::uint8_t>(v >> b));
    }
    return out;
}

void SoundDecoder::again(std::uint16_t seq, std::uint32_t rtp) {
    seq0_ = seq;
    rtp0_ = rtp;
}

void SoundDecoder::expect(std::optional<SoundFormat> f, bool sure) {
    f_ = f;
    sure_ = sure;
    why_.clear();
    started_ = proven_ = false;
    bad_ = 0;
    n_ = 0;
}

std::optional<SoundPacket> SoundDecoder::take(std::uint16_t seq, std::uint32_t rtp, std::int64_t arrival_tai_ns, std::span<const std::uint8_t> payload) {
    char b[240];
    if (!f_ || f_->channels < 1 || (f_->bits != 16 && f_->bits != 24)) {
        why_ = "the sender's channel count is not known: its SDP is missing";
        return std::nullopt;
    }
    const std::size_t bytes = static_cast<std::size_t>(f_->bits / 8), frame = bytes * static_cast<std::size_t>(f_->channels);
    if (payload.empty() || payload.size() % frame) {
        std::snprintf(b, sizeof b, "its packets of %zu bytes do not hold whole samples of the %d channels at %d bits that the sender's SDP says", payload.size(), f_->channels, f_->bits);
        why_ = b;
        started_ = proven_ = false;
        return std::nullopt;
    }
    const auto n = static_cast<std::int64_t>(payload.size() / frame);
    if (!started_ || n != n_) {
        started_ = true;
        proven_ = sure_;
        bad_ = 0;
        n_ = n;
        again(seq, rtp);
    }
    const int gone = static_cast<std::int16_t>(seq - seq0_);   // by the numbers: lost packets do no harm
    if (gone >= kProof) {
        const std::int64_t by = static_cast<std::int32_t>(rtp - rtp0_), want = gone * n;
        // Some senders stamp two packets alike: up to two packets of play.
        if (std::llabs(by - want) <= 2 * n) {
            proven_ = true;
            bad_ = 0;
            why_.clear();
        } else if (++bad_ >= 2) {   // once is a jump of the timestamps
            proven_ = false;
            std::snprintf(b, sizeof b, "its timestamps go on by %.1f samples a packet, but a packet would hold %lld if it had the %d channels at %d bits that the sender's SDP says",
                          static_cast<double>(by) / gone, static_cast<long long>(n), f_->channels, f_->bits);
            why_ = b;
        }
        again(seq, rtp);
    } else if (gone < -kProof) {    // numbered anew
        again(seq, rtp);
    }
    if (!proven_) return std::nullopt;

    const auto have = static_cast<std::size_t>(f_->channels), use = static_cast<std::size_t>(channels());
    samples_.resize(static_cast<std::size_t>(n) * use);
    auto* to = samples_.data();
    for (std::size_t i = 0; i < static_cast<std::size_t>(n); ++i) {
        const std::uint8_t* p = payload.data() + i * have * bytes;
        for (std::size_t c = 0; c < use; ++c, p += bytes) {
            // At the top of a word, for the sign.
            const std::uint32_t v = std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | (bytes == 3 ? std::uint32_t{p[2]} << 8 : 0u);
            *to++ = static_cast<double>(static_cast<std::int32_t>(v)) / 2147483648.0;
        }
    }
    SoundPacket out;
    out.seq = seq;
    out.rtp = rtp;
    out.arrival_tai_ns = arrival_tai_ns;
    out.samples = samples_;
    return out;
}

}  // namespace valid::net
