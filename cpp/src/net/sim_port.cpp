#include "valid/net/sim_port.hpp"

namespace valid::net {

SimPort::SimPort(std::unique_ptr<source::Source> from, int channels, SimOptions opt)
    : from_(std::move(from)), ch_(channels), opt_(std::move(opt)) {}

bool SimPort::feed(Receiver& r) {
    const auto u = from_->next();
    const auto f = from_->format();
    if (u.kind == source::Unit::Kind::End) return false;
    if (u.kind == source::Unit::Kind::Frame) {
        const std::int64_t n = pictures_++;
        Picture p;
        // Whole numbers throughout: n pictures are n * den * 90000 / num ticks.
        p.rtp = static_cast<std::uint32_t>(opt_.start_tai_s * transport::kRtpRate + n * f.fps_den * transport::kRtpRate / f.fps_num);
        p.first_tai_ns = opt_.start_tai_s * 1000000000 + n * f.fps_den * 1000000000 / f.fps_num + opt_.delay_ns;
        p.frame = u.frame;
        if (opt_.on_picture) opt_.on_picture(n, p, r);
        else r.picture(p);
    } else if (u.kind == source::Unit::Kind::Audio) {
        const auto rate = static_cast<std::int64_t>(f.sample_rate);
        const std::size_t per = static_cast<std::size_t>(rate / 8000), size = per * static_cast<std::size_t>(ch_);
        rest_.insert(rest_.end(), u.audio.begin(), u.audio.end());
        std::size_t at = 0;
        for (; at + size <= rest_.size(); at += size) {
            SoundPacket p;
            p.seq = static_cast<std::uint16_t>(opt_.first_seq + packets_);
            p.rtp = static_cast<std::uint32_t>(opt_.start_tai_s * rate + samples_);
            p.arrival_tai_ns = opt_.start_tai_s * 1000000000 + samples_ * 1000000000 / rate + opt_.delay_ns;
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
