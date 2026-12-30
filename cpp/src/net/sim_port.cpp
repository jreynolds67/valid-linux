#include "valid/net/sim_port.hpp"

#include "valid/utc.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

namespace valid::net {

namespace {

constexpr std::int64_t kRate = 48000;

std::int64_t tai_now_ns() { return utc::system_ns() + static_cast<std::int64_t>(transport::kTaiMinusUtc) * 1000000000; }

}  // namespace

SimPort::SimPort(std::unique_ptr<source::Source> from, int channels, SimOptions opt)
    : from_(std::move(from)), ch_(channels), opt_(std::move(opt)) {
    if (from_->format().sample_rate != kRate) throw source::SourceError("simulated ST 2110 input: only 48 kHz sound");
}

bool SimPort::feed(Receiver& r) {
    const auto f = from_->format();
    if (start_ < 0) {
        start_ = opt_.start_tai_s * kRate;
        if (opt_.realtime) {
            // The next moment at which a sample, a picture and a whole 90 kHz
            // tick fall together on the PTP grid: six a second.
            const std::int64_t every = f.fps_den == 1001 ? 8008 : 8000;
            const std::int64_t now = tai_now_ns();
            start_ = ((now / 1000000000 * kRate + now % 1000000000 * kRate / 1000000000) / every + 1) * every;
            std::this_thread::sleep_for(std::chrono::nanoseconds(start_ * 62500 / 3 - now));
        }
    }
    const auto u = from_->next();
    if (u.kind == source::Unit::Kind::End) {
        end_ = u.text;
        return false;
    }
    // Whole numbers throughout.
    const std::int64_t start_ns = start_ * 62500 / 3;
    if (u.kind == source::Unit::Kind::Frame) {
        const std::int64_t n = pictures_++;
        Picture p;
        p.rtp = static_cast<std::uint32_t>(start_ * 15 / 8 + n * f.fps_den * transport::kRtpRate / f.fps_num);
        p.first_tai_ns = opt_.realtime ? tai_now_ns() : start_ns + n * f.fps_den * 1000000000 / f.fps_num + opt_.delay_ns;
        p.frame = u.frame;
        if (opt_.on_picture) opt_.on_picture(n, p, r);
        else r.picture(p);
    } else if (u.kind == source::Unit::Kind::Audio) {
        const std::size_t per = static_cast<std::size_t>(kRate / 8000), size = per * static_cast<std::size_t>(ch_);
        // Only the first channels of the source, if the flow has fewer.
        const std::size_t have = static_cast<std::size_t>(u.channels), use = std::min<std::size_t>(have, static_cast<std::size_t>(ch_));
        for (std::size_t i = 0; i + have <= u.audio.size(); i += have) {
            rest_.insert(rest_.end(), u.audio.begin() + static_cast<std::ptrdiff_t>(i), u.audio.begin() + static_cast<std::ptrdiff_t>(i + use));
            rest_.resize(rest_.size() + static_cast<std::size_t>(ch_) - use, 0.0);
        }
        std::size_t at = 0;
        for (; at + size <= rest_.size(); at += size) {
            SoundPacket p;
            p.seq = static_cast<std::uint16_t>(opt_.first_seq + packets_);
            p.rtp = static_cast<std::uint32_t>(start_ + samples_);
            p.arrival_tai_ns = opt_.realtime ? tai_now_ns() : start_ns + samples_ * 62500 / 3 + opt_.delay_ns;
            p.samples = std::span<const double>(rest_).subspan(at, size);
            samples_ += static_cast<std::int64_t>(per);
            const long long index = packets_++;
            if (opt_.on_sound) opt_.on_sound(index, p, r);
            else r.sound(p);
        }
        rest_.erase(rest_.begin(), rest_.begin() + static_cast<std::ptrdiff_t>(at));
    }
    return true;
}

}  // namespace valid::net
