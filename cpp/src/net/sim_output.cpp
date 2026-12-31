#include "valid/net/sim_output.hpp"

#include "valid/playout/v210.hpp"
#include "valid/utc.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>

namespace valid::net {

namespace {

constexpr std::int64_t kRate = 48000;
constexpr std::int64_t kPacket = kRate / 8000;     // samples
constexpr std::int64_t kTaiNs = static_cast<std::int64_t>(transport::kTaiMinusUtc) * 1000000000;
constexpr std::size_t kTapItems = 40000;           // about 5 s of one path
constexpr std::size_t kTapItemsWaited = 1000;
constexpr std::size_t kTimecodes = 4000;
constexpr auto kLookAgain = std::chrono::milliseconds(50);

std::int64_t tai_now_ns() { return utc::system_ns() + kTaiNs; }

}  // namespace

std::int64_t next_grid_start(std::int64_t now, int fps_num, int fps_den) {
    const std::int64_t every = fps_den == 1001 ? 8008 : fps_num % 25 ? 8000 : kRate;
    return ((now / 1000000000 * kRate + now % 1000000000 * kRate / 1000000000) / every + 1) * every;
}

class SimWire::Tap {
public:
    std::mutex m;
    std::condition_variable cv;
    std::deque<Item> q;
};

std::shared_ptr<SimWire::Tap> SimWire::listen() {
    auto t = std::make_shared<Tap>();
    std::lock_guard<std::mutex> lk(m_);
    taps_.push_back(t);
    return t;
}

void SimWire::send(Item item, bool wait, const std::atomic<bool>& quit) {
    std::vector<std::shared_ptr<Tap>> to;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (weather_ && !weather_(item)) return;
        std::erase_if(taps_, [](const auto& t) { return t.expired(); });
        for (const auto& t : taps_)
            if (auto s = t.lock()) to.push_back(std::move(s));
    }
    for (auto& t : to) {
        std::unique_lock<std::mutex> lk(t->m);
        // A listener that is gone (only `to` holds it) is not waited for.
        while (wait && t->q.size() >= kTapItemsWaited && !quit && t.use_count() > 1) t->cv.wait_for(lk, kLookAgain);
        if (t->q.size() >= kTapItems) continue;
        t->q.push_back(item);
        t->cv.notify_all();
    }
}

void SimWire::weather(std::function<bool(Item&)> f) {
    std::lock_guard<std::mutex> lk(m_);
    weather_ = std::move(f);
}

void SimWire::timecode(std::int64_t k, const timecode::Timecode& tc) {
    std::lock_guard<std::mutex> lk(m_);
    timecodes_.emplace_back(k, tc);
    if (timecodes_.size() > kTimecodes) timecodes_.pop_front();
}

std::vector<std::pair<std::int64_t, timecode::Timecode>> SimWire::timecodes() const {
    std::lock_guard<std::mutex> lk(m_);
    return {timecodes_.begin(), timecodes_.end()};
}

std::shared_ptr<SimWire> shared_wire() {
    static const auto wire = std::make_shared<SimWire>();
    return wire;
}

// --- SimOutput

SimOutput::SimOutput(std::shared_ptr<SimWire> wire, SimSendOptions opt, std::shared_ptr<const Route> route)
    : wire_(std::move(wire)), opt_(opt), route_(std::move(route)) {}

SimOutput::~SimOutput() { stop(); }

void SimOutput::enable(const playout::Mode& mode, int audio_channels) {
    if (audio_channels < 1 || audio_channels > 64) throw playout::OutputError("the simulated ST 2110 output sends 1-64 channels");
    mode_ = mode;
    ch_ = audio_channels;
}

void SimOutput::schedule_frame(const std::uint8_t* v210, long row_bytes, std::int64_t k, const timecode::Timecode* tc) {
    if (ch_ == 0) throw playout::OutputError("not enabled");
    if (row_bytes != playout::v210_row_bytes(mode_.width)) throw playout::OutputError("wrong row size");
    Ready r;
    r.k = k;
    r.v210 = std::make_shared<const std::vector<std::uint8_t>>(v210, v210 + static_cast<std::ptrdiff_t>(row_bytes) * mode_.height);
    std::lock_guard<std::mutex> lk(m_);
    if (!failed_.empty()) throw playout::OutputError(failed_);
    if (tc && timecode_on_) r.tc = *tc;
    frames_.push_back(std::move(r));
    cv_.notify_all();
}

void SimOutput::schedule_audio(const std::int32_t* samples, long frames, std::int64_t first_sample) {
    if (ch_ == 0) throw playout::OutputError("not enabled");
    std::lock_guard<std::mutex> lk(m_);
    if (!failed_.empty()) throw playout::OutputError(failed_);
    if (sound_.empty() && start_ < 0) sound_at_ = first_sample;
    if (first_sample != sound_at_ + static_cast<std::int64_t>(sound_.size()) / ch_)
        throw playout::OutputError("sound is not in one piece");
    sound_.insert(sound_.end(), samples, samples + frames * ch_);
    cv_.notify_all();
}

bool SimOutput::send_timecode(bool on) {
    std::lock_guard<std::mutex> lk(m_);
    timecode_on_ = on;
    return true;
}

void SimOutput::start(std::int64_t first_frame) {
    {
        std::lock_guard<std::mutex> lk(m_);
        if (ch_ == 0) throw playout::OutputError("not enabled");
        first_ = first_frame;
        // Stream time 0 is on the grid also when the first picture is not 0.
        start_ = opt_.realtime ? next_grid_start(tai_now_ns(), mode_.fps_num, mode_.fps_den) : opt_.start_tai_s * kRate;
    }
    thread_ = std::thread([this] { run(); });
}

void SimOutput::stop() {
    {
        std::lock_guard<std::mutex> lk(m_);
        quit_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

std::uint32_t SimOutput::buffered_frames() {
    std::lock_guard<std::mutex> lk(m_);
    return static_cast<std::uint32_t>(frames_.size());
}

std::optional<double> SimOutput::stream_time_s() {
    std::lock_guard<std::mutex> lk(m_);
    if (start_ < 0 || !opt_.realtime) return std::nullopt;
    const double t = static_cast<double>(tai_now_ns() - start_ * 62500 / 3) / 1e9 + static_cast<double>(first_) * mode_.fps_den / mode_.fps_num;
    if (t <= 0) return std::nullopt;
    return t;
}

void SimOutput::on_completion(playout::CompletionFn cb) {
    std::lock_guard<std::mutex> lk(done_m_);
    completion_ = std::move(cb);
}

void SimOutput::send(const SimWire::Item& item, const std::array<std::shared_ptr<const Address>, kPaths>& to) {
    if (!route_) { wire_->send(item, !opt_.realtime, quit_); return; }
    for (std::size_t p = 0; p < kPaths; ++p) {
        if (!to[p]) continue;
        auto copy = item;
        copy.path = static_cast<int>(p);
        copy.to = to[p];
        wire_->send(std::move(copy), !opt_.realtime, quit_);
    }
}

void SimOutput::run() {
    const std::int64_t start_ns = start_ * 62500 / 3;   // whole: start_ is a multiple of 8
    const std::int64_t s_first = samples_before(first_);
    std::uint16_t seq = 0, anc_seq = 0;
    std::uint32_t picture_seq = 0;
    const std::uint32_t picture_packets = static_cast<std::uint32_t>(mode_.height) * 4 / static_cast<std::uint32_t>(mode_.progressive ? 1 : 2);   // about as many as on a wire
    std::optional<std::pair<std::int64_t, std::uint32_t>> leaving;   // the picture on its way: done at the next one's moment
    std::int64_t sent = s_first;                                     // samples
    const auto done = [&](std::int64_t k, playout::Completion c, std::optional<std::uint32_t> rtp) {
        std::lock_guard<std::mutex> lk(done_m_);
        if (completion_) completion_(k, c, rtp);
    };
    unsigned version = 0;
    std::array<std::array<std::shared_ptr<const Address>, kPaths>, kEssences> to;
    const auto& audio_to = to[static_cast<std::size_t>(Essence::Audio)];
    const auto& video_to = to[static_cast<std::size_t>(Essence::Video)];
    for (std::int64_t k = first_;; ++k) {
        if (route_ && version != route_->version()) {
            version = route_->version();
            const auto now = route_->get();
            for (std::size_t e = 0; e < kEssences; ++e)
                for (std::size_t p = 0; p < kPaths; ++p) to[e][p] = now[e][p] ? std::make_shared<const Address>(*now[e][p]) : nullptr;
        }
        const std::int64_t n = k - first_;
        const std::int64_t whole = n * mode_.fps_den / mode_.fps_num, part = n * mode_.fps_den % mode_.fps_num;
        const std::int64_t at_ns = start_ns + whole * 1000000000 + part * 1000000000 / mode_.fps_num;
        // Sound leaves when it is complete: before picture k, what is played before it.
        const std::int64_t until = samples_before(k);
        std::vector<std::int32_t> sound;
        std::optional<Ready> pic;
        std::vector<std::int64_t> late;
        {
            std::unique_lock<std::mutex> lk(m_);
            if (opt_.realtime) {
                const auto wait = std::chrono::nanoseconds(at_ns - tai_now_ns());
                cv_.wait_for(lk, wait, [&] { return quit_.load(); });
            } else {
                cv_.wait(lk, [&] { return quit_ || (!frames_.empty() && frames_.back().k >= k); });
            }
            if (quit_) return;
            const std::int64_t have = sound_at_ + static_cast<std::int64_t>(sound_.size()) / ch_;
            if (have < until) {
                failed_ = "the simulated output ran out of sound";
                return;
            }
            while (!frames_.empty() && frames_.front().k <= k) {
                if (frames_.front().k == k) pic = std::move(frames_.front());
                else late.push_back(frames_.front().k);
                frames_.pop_front();
            }
            const auto packets = (until - sent) / kPacket;
            const auto from = sound_.begin() + static_cast<std::ptrdiff_t>((sent - sound_at_) * ch_);
            sound.assign(from, from + static_cast<std::ptrdiff_t>(packets * kPacket * ch_));
            sent += packets * kPacket;
            sound_.erase(sound_.begin(), sound_.begin() + static_cast<std::ptrdiff_t>((sent - sound_at_) * ch_));
            sound_at_ = sent;
        }
        const std::int64_t now = opt_.realtime ? tai_now_ns() : at_ns + 600000;
        const std::size_t size = static_cast<std::size_t>(kPacket * ch_);
        for (std::size_t i = 0; i < sound.size(); i += size) {
            SimWire::Item p;
            p.seq = seq++;
            const std::int64_t first = sent - static_cast<std::int64_t>((sound.size() - i) / static_cast<std::size_t>(ch_)) - s_first;
            p.rtp = static_cast<std::uint32_t>(start_ + first);
            p.arrival_tai_ns = now;
            p.channels = ch_;
            p.sound = pack_sound(std::span(sound).subspan(i, size), 24);
            send(p, audio_to);
        }
        // Frame k-1 has left by now.
        if (leaving) done(leaving->first, playout::Completion::Displayed, opt_.realtime ? std::optional(leaving->second) : std::nullopt);
        leaving.reset();
        for (const auto l : late) done(l, playout::Completion::Late, std::nullopt);
        // Ancillary data leaves with the picture, field by field; with nothing in it, that is said.
        const auto anc = [&](int field, std::uint32_t rtp, std::int64_t at) {
            if (!route_) return;   // there it is known by timecodes() alone
            SimWire::Item a;
            a.kind = Essence::Ancillary;
            a.seq = anc_seq++;
            a.rtp = rtp;
            a.field = field;
            a.arrival_tai_ns = at;
            a.anc = anc_payload(pic && pic->tc ? &*pic->tc : nullptr, field);
            send(a, to[static_cast<std::size_t>(Essence::Ancillary)]);
        };
        if (!pic) continue;   // nothing leaves in its place
        SimWire::Item p;
        p.kind = Essence::Video;
        p.seq = picture_seq;
        picture_seq += picture_packets;
        p.rtp = static_cast<std::uint32_t>(start_ * 15 / 8 + n * mode_.fps_den * transport::kRtpRate / mode_.fps_num);
        p.arrival_tai_ns = now;
        p.width = mode_.width;
        p.height = mode_.height;
        p.v210 = pic->v210;
        if (pic->tc) wire_->timecode(k, *pic->tc);
        leaving = {k, p.rtp};
        anc(mode_.progressive ? -1 : 0, p.rtp, now);
        if (mode_.progressive) {
            send(p, video_to);
            continue;
        }
        p.field = 0;
        auto lower = p;
        send(p, video_to);
        const std::int64_t half_ns = static_cast<std::int64_t>(mode_.fps_den) * 500000000 / mode_.fps_num;
        if (opt_.realtime) {
            std::unique_lock<std::mutex> lk(m_);
            cv_.wait_for(lk, std::chrono::nanoseconds(at_ns + half_ns - tai_now_ns()), [&] { return quit_.load(); });
            if (quit_) return;
        }
        lower.field = 1;
        lower.rtp = static_cast<std::uint32_t>(start_ * 15 / 8 + (2 * n + 1) * mode_.fps_den * transport::kRtpRate / (2 * mode_.fps_num));
        lower.arrival_tai_ns = opt_.realtime ? tai_now_ns() : now + half_ns;
        lower.seq = picture_seq;
        picture_seq += picture_packets;
        anc(1, lower.rtp, lower.arrival_tai_ns);
        send(lower, video_to);
    }
}

// --- WirePort

WirePort::WirePort(std::shared_ptr<SimWire> wire, profile::InputFormat fmt, const std::atomic<bool>* stop, std::shared_ptr<const Route> route)
    : tap_(wire->listen()), fmt_(std::move(fmt)), sound_{SoundDecoder(fmt_.audio_channels), SoundDecoder(fmt_.audio_channels)}, stop_(stop), route_(std::move(route)) {}

bool WirePort::feed(Receiver& r) {
    if (stop_ && *stop_) return false;
    if (route_ && version_ != route_->version()) {
        version_ = route_->version();
        const auto [now, format] = route_->now();
        const bool other_format = format != sound_[0].expected();
        // The same streams taken again: nothing changes, and no reading is lost.
        if (now != taken_ || other_format) {
            taken_ = now;
            // Nor when one path is added, or taken away while the other brings the same.
            const auto& v = now[static_cast<std::size_t>(Essence::Video)];
            const auto& a = now[static_cast<std::size_t>(Essence::Audio)];
            if (!merge_.connect(now) || (other_format && on(a))) r.switched(on(v) || on(a) ? "the input was connected to another source" : "the input was disconnected");
            r.two_paths((v[0] && v[1]) || (a[0] && a[1]));
            if (other_format) {
                for (auto& s : sound_) s.expect(format);
                if (format) r.channels(sound_[0].channels());
            }
        }
    }
    SimWire::Item i;
    {
        std::unique_lock<std::mutex> lk(tap_->m);
        if (!tap_->cv.wait_for(lk, kLookAgain, [&] { return !tap_->q.empty(); })) return true;   // so that it can be stopped
        i = std::move(tap_->q.front());
        tap_->q.pop_front();
        tap_->cv.notify_all();
    }
    if (route_) {
        const auto& want = taken_[static_cast<std::size_t>(i.kind)][static_cast<std::size_t>(i.path)];
        if (!want || !i.to || want->group != i.to->group || want->port != i.to->port ||
            (!want->source.empty() && want->source != i.to->source))
            return true;
    }
    // Not for a wire that does not run in real time.
    const std::int64_t now = tai_now_ns(), handed = std::llabs(now - i.arrival_tai_ns) < 10000000000 ? now : 0;
    if (i.kind == Essence::Ancillary) return true;   // nothing here reads it
    if (i.kind == Essence::Audio) {
        auto& in = sound_[static_cast<std::size_t>(i.path)];
        if (!route_) {   // nobody says what is sent: the wire itself does
            const SoundFormat f{i.channels, 24, 0};
            if (in.expected() != f) {
                in.expect(f, true);
                r.channels(in.channels());
            }
        }
        auto p = in.take(static_cast<std::uint16_t>(i.seq), i.rtp, i.arrival_tai_ns, i.sound);
        if (!p) return true;
        p->handed_tai_ns = handed;
        if (route_) merge_.sound(static_cast<std::size_t>(i.path), *p, r);
        else r.sound(*p);
        return true;
    }
    const auto w = static_cast<std::size_t>(i.width), h = static_cast<std::size_t>(i.height);
    const long rb = playout::v210_row_bytes(i.width);
    luma_.resize(w * h);
    playout::unpack_luma8(i.v210->data(), rb, i.width, i.height, luma_.data(), i.field);
    Picture p;
    p.rtp = i.rtp;
    p.seq = i.seq;
    p.complete = i.complete;
    p.field = i.field;
    p.first_tai_ns = i.arrival_tai_ns;
    p.handed_tai_ns = handed;
    p.frame.data = luma_.data();
    p.frame.width = i.width;
    p.frame.height = i.height;
    p.frame.stride = i.width;
    if (color_) {
        cb_.resize(w / 2 * ((h + 1) / 2));
        cr_.resize(cb_.size());
        playout::unpack_chroma420_8(i.v210->data(), rb, i.width, i.height, cb_.data(), cr_.data(), i.field);
        p.frame.cb = cb_.data();
        p.frame.cr = cr_.data();
        p.frame.chroma_width = i.width / 2;
        p.frame.chroma_height = (i.height + 1) / 2;
        p.frame.chroma_stride = i.width / 2;
    }
    if (route_) merge_.picture(static_cast<std::size_t>(i.path), p, r);
    else r.picture(p);
    return true;
}

std::string WirePort::sound_refused() const {
    for (const auto& s : sound_)
        if (!s.why().empty()) return s.why();
    return {};
}

std::optional<Paths> WirePort::paths() const {
    if (!route_) return std::nullopt;
    return merge_.state(tai_now_ns());
}

}  // namespace valid::net
