#include "valid/net/receiver.hpp"

#include "valid/utc.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace valid::net {

namespace {

constexpr std::size_t kBlock = 8;          // packets handed on together
constexpr int kStampedElsewhere = 64;      // packets in a row: the stamps have moved, it is not jitter
constexpr int kBehind = 64;                // the same for numbers: the sender started again
constexpr double kPictureJumpTicks = 2.0;  // 22 us; rounding explains up to one tick

std::string fmt(const char* f, double a) {
    char b[160];
    std::snprintf(b, sizeof b, f, a);
    return b;
}

// The full count of a clock of `rate` Hz whose low 32 bits are rtp.
std::int64_t unwrap(std::uint32_t rtp, std::int64_t tai_ns, std::int64_t rate) {
    const std::int64_t s = tai_ns / 1000000000, ns = tai_ns % 1000000000;
    const std::int64_t about = s * rate + ns * rate / 1000000000;
    return about + static_cast<std::int32_t>(rtp - static_cast<std::uint32_t>(about));
}

// The rate that these stamps, one a picture, are of; each may be off by what
// picture() allows. Told apart safely: the closest two, 59.94 and 60, drift 10
// ticks apart over kFormatStands pictures.
std::optional<std::pair<int, int>> rate_of(const std::deque<std::int64_t>& stamps) {
    static constexpr std::pair<int, int> kRates[] = {{60000, 1001}, {60, 1}, {50, 1}, {30000, 1001}, {30, 1}, {25, 1}, {24000, 1001}, {24, 1}};
    for (const auto& [num, den] : kRates) {
        double lo = 0, hi = 0;
        for (std::size_t i = 1; i < stamps.size(); ++i) {
            const double e = static_cast<double>(stamps[i] - stamps[0]) - static_cast<double>(i) * transport::kRtpRate * den / num;
            lo = std::min(lo, e);
            hi = std::max(hi, e);
        }
        if (hi - lo <= kPictureJumpTicks + 1) return std::pair{num, den};
    }
    return std::nullopt;
}

constexpr std::int64_t kAskPtpNs = 100000000;
constexpr std::int64_t kOldestStampNs = 1000000000;
constexpr std::int64_t kStampAheadNs = 1000;   // two clocks were compared to get it

// A count of a media clock since the PTP epoch, without its rounding: in two parts, to fit.
std::int64_t ns_of(std::int64_t ticks, std::int64_t rate) {
    return ticks / rate * 1000000000 + ticks % rate * 1000000000 / rate;
}

std::optional<long long> margin(const ptp::State& s) {
    if (!s.facts.offset_ns) return std::nullopt;
    return std::llround(*s.facts.offset_ns);
}

// The grid is that of whole frames: of an interlaced format, twice as long.
transport::Timer timer_for(const profile::InputFormat& f) {
    const bool half = f.by_field && f.fps_num % 2 == 0;
    return {f.width, f.height, half ? f.fps_num / 2 : f.fps_num, f.by_field && !half ? f.fps_den * 2 : f.fps_den};
}

}  // namespace

Receiver::Receiver(const profile::InputFormat& fmt, StampCheck check)
    : fmt_(fmt), ch_(fmt.audio_channels), rate_(static_cast<std::int64_t>(std::llround(fmt.sample_rate))),
      timer_(timer_for(fmt)), check_(std::move(check)) {}

void Receiver::origin(std::int64_t tai_ns) {
    // A second early, so that what arrived just after it can lie before it.
    if (!t0_s_) t0_s_ = tai_ns / 1000000000 - 1;
}

double Receiver::sound_time(std::int64_t sample) const {
    return static_cast<double>(sample - *t0_s_ * rate_) / static_cast<double>(rate_);
}

double Receiver::picture_time(std::int64_t ticks) const {
    return static_cast<double>(ticks - *t0_s_ * transport::kRtpRate) / static_cast<double>(transport::kRtpRate);
}

bool Receiver::fits(const Picture& p) const {
    return p.frame.width == fmt_.width && p.frame.height == fmt_.height && (p.field >= 0) == fmt_.by_field;
}

// Looks at the picture stamped `ticks`, before it is passed on.
void Receiver::follow(std::int64_t ticks, const Picture& p) {
    const int width = p.frame.width, height = p.frame.height;
    const bool fields = p.field >= 0;
    if (width != width_ || height != height_ || fields != fields_) {
        fields_ = fields;
        width_ = width;
        height_ = height;
        stamps_.clear();
    }
    stamps_.push_back(ticks);
    if (stamps_.size() > kFormatStands) stamps_.pop_front();
    if (stamps_.size() < kFormatStands) return;
    const auto rate = rate_of(stamps_);
    if (!rate) return;
    const auto [num, den] = *rate;
    if (fits(p) && static_cast<std::int64_t>(num) * fmt_.fps_den == static_cast<std::int64_t>(fmt_.fps_num) * den) return;
    fmt_.width = width;
    fmt_.height = height;
    fmt_.progressive = !fields;
    fmt_.by_field = fields;
    fmt_.fps_num = num;
    fmt_.fps_den = den;
    flush();
    jump("input format changed to " + fmt_.video_key(), picture_time(ticks));
    out_.back().u.format = fmt_;
    timer_ = timer_for(fmt_);
    timer_.set_ptp(ptp_locked_, ptp_margin_ns_);
    x0_.reset();
    last_n_ = -1;
    check_.reset();
}

void Receiver::jump(const std::string& why, double t) {
    ++n_.jumps;
    say(why, t);
}

void Receiver::say(const std::string& why, double t) {
    Item i;
    i.u.kind = source::Unit::Kind::Discontinuity;
    i.u.text = why;
    i.u.t_s = t;
    out_.push_back(std::move(i));
}

void Receiver::flush() {
    if (block_.empty()) return;
    Item i;
    i.u.kind = source::Unit::Kind::Audio;
    i.u.t_s = sound_time(block_at_);
    i.u.channels = ch_;
    i.u.missing = block_missing_;
    i.audio.swap(block_);
    out_.push_back(std::move(i));
    block_missing_ = 0;
}

void Receiver::append(std::span<const double> samples) {
    if (block_.empty()) block_at_ = next_at_;
    block_.insert(block_.end(), samples.begin(), samples.end());
    next_at_ += static_cast<std::int64_t>(samples.size() / static_cast<std::size_t>(ch_));
}

void Receiver::restart_sound(std::int64_t at, const std::string& why) {
    flush();
    jump(why, sound_time(at));
    next_at_ = at;
    off_ = 0;
}

// The packet that is next by its number.
void Receiver::take(std::int64_t at, std::span<const double> samples) {
    const std::int64_t n = static_cast<std::int64_t>(samples.size()) / ch_;
    const std::int64_t off = at - next_at_;
    // Some senders stamp two packets alike and skip the next stamp. Nothing is
    // lost then, as the numbers say, and the samples follow each other.
    off_ = off ? off_ + 1 : 0;
    if (std::abs(off) > 2 * n || off_ >= kStampedElsewhere)
        restart_sound(at, fmt("the sender's sound timestamps jumped by %+.3f ms", 1e3 * static_cast<double>(off) / static_cast<double>(rate_)));
    append(samples);
    ++next_seq_;
    if (block_.size() >= kBlock * samples.size()) flush();
}

void Receiver::drain(bool all) {
    while (!held_.empty()) {
        const auto it = held_.begin();
        if (it->first > next_seq_) {
            const std::int64_t n = static_cast<std::int64_t>(it->second.samples.size()) / ch_;
            const auto wait = std::max(kReorder, two_paths_ ? static_cast<std::size_t>(kReorderTwoPathsS * static_cast<double>(rate_) / static_cast<double>(n)) : 0);
            if (held_.size() <= wait && !all) return;
            const std::int64_t lost = it->first - next_seq_;
            const std::int64_t gap = lost * n;
            n_.lost += lost;
            next_seq_ = it->first;
            flush();
            if (static_cast<double>(gap) > kLongestFillS * static_cast<double>(rate_)) {
                restart_sound(it->second.at, fmt("%.1f ms of sound lost", 1e3 * static_cast<double>(gap) / static_cast<double>(rate_)));
            } else {
                append(std::vector<double>(static_cast<std::size_t>(gap * ch_), 0.0));
                block_missing_ = static_cast<std::size_t>(gap);
            }
        }
        take(it->second.at, it->second.samples);
        held_.erase(it);
    }
}

void Receiver::sound(const SoundPacket& p) {
    if (p.samples.empty() || p.samples.size() % static_cast<std::size_t>(ch_)) return;
    origin(p.arrival_tai_ns);
    ++n_.packets;
    const std::int64_t at = unwrap(p.rtp, p.arrival_tai_ns, rate_);
    check_.sound(p.handed_tai_ns, p.arrival_tai_ns, p.arrival_tai_ns + true_add_ns_ - ns_of(at, rate_));
    if (!heard_) {
        heard_ = true;
        next_seq_ = p.seq;
        next_at_ = at;
    }
    const std::int64_t seq = next_seq_ + static_cast<std::int16_t>(p.seq - static_cast<std::uint16_t>(next_seq_));
    if (seq < next_seq_ || held_.count(seq)) {
        ++n_.late;
        if (++behind_ < kBehind) return;
        // Not stragglers: the sender counts anew.
        drain(true);
        next_seq_ = p.seq;
        restart_sound(at, "the sender's sound started again");
        behind_ = 0;
        take(at, p.samples);
        return;
    }
    behind_ = 0;
    if (seq == next_seq_) {
        if (!held_.empty()) ++n_.reordered;
        take(at, p.samples);
        drain(false);
        return;
    }
    held_[seq] = {at, {p.samples.begin(), p.samples.end()}};
    drain(false);
}

void Receiver::picture(const Picture& p) {
    origin(p.first_tai_ns);
    ++n_.pictures;
    const std::int64_t v = unwrap(p.rtp, p.first_tai_ns, transport::kRtpRate);
    check_.picture(p.handed_tai_ns, p.first_tai_ns, p.first_tai_ns + true_add_ns_ - ns_of(v, transport::kRtpRate));
    follow(v, p);
    if (!fits(p)) return;   // perhaps a new format: see follow()
    if (p.field <= 0) timer_.on_frame(p.rtp, static_cast<double>(p.first_tai_ns) * 1e-9);
    // Its packets are missing: the pictures around it are then two apart, and
    // the reader sees that for itself.
    if (!p.complete) { ++n_.incomplete; return; }

    // A stamp is the picture's time in 90 kHz ticks without the fraction. At
    // 59.94 a picture is 1501.5 of them, so times taken straight from the
    // stamps would jitter by half a tick (5.6 us). The first picture's true
    // place x0 is kept instead, as what all stamps since allow: a stamp is
    // never more than one tick before the time it stands for, and never after
    // it. For a sender on the PTP grid that is exact.
    const double period = static_cast<double>(transport::kRtpRate) * fmt_.fps_den / fmt_.fps_num;
    std::int64_t n = 0;
    if (x0_) {
        const double r = static_cast<double>(v - first_tick_) - *x0_;
        n = std::llround(r / period);
        const double e = r - static_cast<double>(n) * period;
        if (n <= last_n_ && last_n_ - n < 8 && std::abs(e) <= kPictureJumpTicks) return;   // a second copy, or too late
        if (n <= last_n_ || e > kPictureJumpTicks || e < -1 - kPictureJumpTicks) {
            flush();
            jump("the sender's picture timestamps jumped", picture_time(v));
            timer_.reset();
            x0_.reset();
        } else if (e > 0) {
            *x0_ += e;
        } else if (e < -1) {
            *x0_ += e + 1;
        }
    }
    if (!x0_) {
        first_tick_ = v;
        x0_ = 0;
        n = 0;
    }
    last_n_ = n;

    Item i;
    i.u.kind = source::Unit::Kind::Frame;
    i.u.t_s = (static_cast<double>(first_tick_ - *t0_s_ * transport::kRtpRate) + *x0_ + static_cast<double>(n) * period) /
              static_cast<double>(transport::kRtpRate);
    i.u.host_ns = p.first_tai_ns - static_cast<std::int64_t>(transport::kTaiMinusUtc) * 1000000000;
    last_picture_s_ = i.u.t_s;
    const video::Frame& f = p.frame;
    const auto copy = [](std::vector<std::uint8_t>& to, const std::uint8_t* from, std::ptrdiff_t stride, int w, int h) {
        to.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
        for (int y = 0; y < h; ++y) std::copy_n(from + y * stride, w, to.data() + static_cast<std::ptrdiff_t>(y) * w);
    };
    copy(i.luma, f.data, f.stride, f.width, f.height);
    i.u.frame = video::Frame{i.luma.data(), f.width, f.height, f.width};
    if (f.has_color()) {
        copy(i.cb, f.cb, f.chroma_stride, f.chroma_width, f.chroma_height);
        copy(i.cr, f.cr, f.chroma_stride, f.chroma_width, f.chroma_height);
        i.u.frame.cb = i.cb.data();
        i.u.frame.cr = i.cr.data();
        i.u.frame.chroma_width = f.chroma_width;
        i.u.frame.chroma_height = f.chroma_height;
        i.u.frame.chroma_stride = f.chroma_width;
    }
    out_.push_back(std::move(i));   // a vector keeps its storage when moved: the frame's pointers hold
}

void Receiver::ptp(std::optional<bool> locked, std::optional<long long> margin_ns) {
    ptp_locked_ = locked;
    ptp_margin_ns_ = margin_ns;
    timer_.set_ptp(locked, margin_ns);
}

void Receiver::true_time(std::optional<std::int64_t> add_ns) {
    check_.absolute(add_ns.has_value());
    true_add_ns_ = add_ns.value_or(0);
}

void Receiver::switched(const std::string& why) {
    check_.reset();
    held_.clear();   // of the old source
    flush();
    if (!t0_s_) return;   // nothing came yet: nothing to end
    say(why, std::max(heard_ ? sound_time(next_at_) : 0.0, last_picture_s_));
    out_.back().u.signal_lost = true;
    heard_ = false;
    off_ = behind_ = 0;
    x0_.reset();
    last_n_ = -1;
    stamps_.clear();
    timer_.reset();
}

void Receiver::channels(int n) {
    if (n == ch_) return;
    held_.clear();
    flush();
    ch_ = n;
    fmt_.audio_channels = n;
    heard_ = false;
    off_ = behind_ = 0;
    say("the source sends " + std::to_string(n) + (n == 1 ? " sound channel" : " sound channels"), t0_s_ ? last_picture_s_ : 0.0);
    out_.back().u.format = fmt_;
}

void Receiver::finish() {
    drain(true);
    flush();
}

std::optional<source::Unit> Receiver::pop() {
    if (out_.empty()) return std::nullopt;
    current_ = std::move(out_.front());
    out_.pop_front();
    current_.u.audio = current_.audio;
    return current_.u;
}

std::int64_t CardStamps::arrival_tai_ns(std::int64_t stamp_tai_ns, std::int64_t now_tai_ns) {
    if (const auto s = card_.to_system(stamp_tai_ns)) {
        const std::int64_t at = *s + utc::kTaiMinusUtcNs;
        if (at <= now_tai_ns + kStampAheadNs && at > now_tai_ns - kOldestStampNs) return std::min(at, now_tai_ns);
    }
    ++replaced_;
    return now_tai_ns;
}

NetSource::NetSource(std::unique_ptr<Port> port, const StampSettings& check)
    : port_(std::move(port)), rx_(port_->format(), StampCheck(check, port_->stamps())), fmt_(port_->format()) {}

profile::InputFormat NetSource::format() const {
    std::lock_guard<std::mutex> lk(m_);
    return fmt_;
}

source::Unit NetSource::next() {
    for (;;) {
        if (interrupted()) return {};
        if (const auto u = rx_.pop()) {
            if (u->format) {
                std::lock_guard<std::mutex> lk(m_);
                fmt_ = *u->format;
            }
            return *u;
        }
        if (ended_) {
            source::Unit end;
            end.text = port_->end_reason();
            return end;
        }
        port_->want_color(want_color());
        auto& clock = utc::process_clock();
        if (const auto* card = clock.card()) {
            const std::int64_t now = utc::system_ns();
            if (now - asked_ptp_ns_ > kAskPtpNs) {
                asked_ptp_ns_ = now;
                const auto s = card->state();
                rx_.ptp(s.locked, margin(s));
                by_ptp_ = clock.status().from == utc::From::Ptp;
                if (s.steps != card_steps_) rx_.stamps().reset();   // said already, and stamps from around then mean nothing
                card_steps_ = s.steps;
            }
            rx_.true_time(by_ptp_ ? std::optional(clock.to_utc(now) - now) : std::nullopt);
        }
        const long long pictures = rx_.counts().pictures, replaced = port_->stamps_replaced();
        if (!port_->feed(rx_)) {
            ended_ = true;
            rx_.finish();
        }
        // One thing at a time is fed: what was replaced then is the picture's, if one came.
        double unusable_s = 0;
        const bool picture = rx_.counts().pictures != pictures;
        if (picture && port_->stamps_replaced() != replaced) {
            const std::int64_t now = utc::system_ns();
            if (!unusable_from_ns_) unusable_from_ns_ = now;
            unusable_s = static_cast<double>(now - unusable_from_ns_) * 1e-9;
        } else if (picture) {
            unusable_from_ns_ = 0;
        }
        std::lock_guard<std::mutex> lk(m_);
        if (picture) stamps_unusable_s_ = unusable_s;
        stamps_moved_us_ = rx_.stamps().stamps_moved_us();
        counts_ = rx_.counts();
        transport_ = rx_.transport();
        paths_ = port_->paths();
        sound_refused_ = port_->sound_refused();
        stamps_replaced_ = port_->stamps_replaced();
        counts_.stamp_moves = rx_.stamps().moves();
        for (auto& e : rx_.stamps().take_events())
            if (events_.size() < 100) events_.push_back(std::move(e));   // nobody may be asking
    }
}

std::optional<st2110::CardReport> NetSource::ip_report() const {
    const auto* card = utc::process_clock().card();
    if (!card) return std::nullopt;
    const auto s = card->state();
    st2110::CardReport r;
    r.ip = true;
    r.ptp.available = true;
    r.ptp.locked = s.locked;
    r.ptp.margin_ns = margin(s);
    r.ptp.loss_of_lock = s.losses;
    r.ptp.grandmaster = s.facts.grandmaster;
    return r;
}

std::optional<Paths> NetSource::paths() const {
    std::lock_guard<std::mutex> lk(m_);
    return paths_;
}

long long NetSource::stamps_replaced() const {
    std::lock_guard<std::mutex> lk(m_);
    return stamps_replaced_;
}

double NetSource::stamps_unusable_s() const {
    std::lock_guard<std::mutex> lk(m_);
    return stamps_unusable_s_;
}

double NetSource::stamps_moved_us() const {
    std::lock_guard<std::mutex> lk(m_);
    return stamps_moved_us_;
}

std::vector<std::string> NetSource::take_events() const {
    std::lock_guard<std::mutex> lk(m_);
    return std::exchange(events_, {});
}

std::string NetSource::sound_refused() const {
    std::lock_guard<std::mutex> lk(m_);
    return sound_refused_;
}

transport::Reading NetSource::transport() const {
    std::lock_guard<std::mutex> lk(m_);
    return transport_;
}

Counts NetSource::counts() const {
    std::lock_guard<std::mutex> lk(m_);
    return counts_;
}

}  // namespace valid::net
