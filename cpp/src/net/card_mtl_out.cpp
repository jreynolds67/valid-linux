// The card's output. A thread here (the loader) fills the library's buffers a tenth
// of a second ahead and says of each when it is to leave, to the timestamp's tick;
// the library and the card time the packets.
//
// Picture, sound and timecode are three streams of the library's, each with its own
// pacing. What keeps them together is Grid alone: every timestamp and every moment
// comes from it, so none can slip against another. When the card's clock is set
// anew, all three start anew (OutputError, and the generator opens the output again).
//
// A stream without an address is not sent; its pictures are counted as if they were,
// so that the generator goes on.
#include "card_mtl.hpp"

#include "valid/net/anc.hpp"
#include "valid/net/card_grid.hpp"
#include "valid/net/sim_output.hpp"   // next_grid_start
#include "valid/playout/v210.hpp"

#include <mtl/st20_api.h>
#include <mtl/st30_api.h>
#include <mtl/st40_api.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <future>
#include <stdexcept>
#include <utility>

namespace valid::net::card {

namespace {

constexpr int kSoundFrame = 48;                 // samples handed over together: 1 ms, eight packets
constexpr int kSoundFrames = 100, kPictures = 8, kTimecodes = 16;
constexpr auto kLoadEvery = std::chrono::milliseconds(2);
constexpr std::int64_t kFurthestNs = 900000000;     // ahead: more than 1 s the library does not wait
constexpr std::int64_t kSoundAtLeastNs = 4000000;   // sound that is not there so long before it leaves is late

// A picture handed over: what is still to leave of it.
struct Leaving {
    std::int64_t k = 0, end_ns = 0;
    std::uint32_t rtp = 0;
    bool sent = false;                          // the stream is on
    std::atomic<int> left{0};                   // fields
    std::atomic<bool> late{false};
};

// One stream of the output, with the library's buffers in a ring. The loader fills a
// free one; the library's thread takes the next that is ready and frees it.
class Sender {
public:
    virtual ~Sender() = default;
    Sender(const Sender&) = delete;
    Sender& operator=(const Sender&) = delete;
    // The buffer to fill; -1: none is free.
    int free() const { return slots_[fill_].state == kFree ? static_cast<int>(fill_) : -1; }
    void ready(std::int64_t tai_ns, bool lower, std::shared_ptr<Leaving> of) {
        auto& s = slots_[fill_];
        s.tai_ns = tai_ns;
        s.lower = lower;
        s.of = std::move(of);
        s.state = kReady;
        fill_ = (fill_ + 1) % slots_.size();
    }
    virtual bool move(const st_tx_dest_info& to) = 0;   // to other addresses on the same ports

protected:
    enum : int { kFree, kReady, kTaken };
    struct Slot {
        std::atomic<int> state{kFree};
        std::int64_t tai_ns = 0;
        bool lower = false;
        std::shared_ptr<Leaving> of;
    };
    Sender(MtlCard& card, std::size_t n) : card_(card), late_ns_(std::llround(card.options().late_us * 1000)), slots_(n) {}

    template <class Meta>
    static int next(void* self, std::uint16_t* i, Meta* m) {
        auto& me = *static_cast<Sender*>(self);
        auto& s = me.slots_[me.next_];
        if (s.state != kReady) return -1;
        s.state = kTaken;
        *i = static_cast<std::uint16_t>(me.next_);
        me.next_ = (me.next_ + 1) % me.slots_.size();
        m->tfmt = ST10_TIMESTAMP_FMT_TAI;
        m->timestamp = static_cast<std::uint64_t>(s.tai_ns);
        if constexpr (requires { m->second_field; }) m->second_field = s.lower;
        if (s.of && me.card_.now_ns() > s.tai_ns) s.of->late = true;
        return 0;
    }
    template <class Meta>
    static int done(void* self, std::uint16_t i, Meta*) {
        auto& me = *static_cast<Sender*>(self);
        auto& s = me.slots_[i];
        if (s.of) {
            // It can start in time and still leave too slowly.
            if (me.card_.now_ns() > s.of->end_ns + me.late_ns_) s.of->late = true;
            --s.of->left;
        }
        s.state = kFree;
        return 0;
    }
    template <class Ops>
    void fill(Ops& ops, const net::Stream& to, int payload_type) const {
        const auto dest = where(to);
        std::size_t n = 0;
        for (std::size_t p = 0; p < kPaths; ++p) {
            if (!to[p]) continue;
            const auto& port = card_.port(p);
            std::copy(port.begin(), port.end(), ops.port[n]);
            std::copy(std::begin(dest.dip_addr[n]), std::end(dest.dip_addr[n]), ops.dip_addr[n]);
            ops.udp_port[n] = dest.udp_port[n];
            ++n;
        }
        ops.num_port = static_cast<std::uint8_t>(n);
        ops.name = "valid";
        ops.priv = const_cast<Sender*>(this);
        ops.payload_type = static_cast<std::uint8_t>(payload_type);
        ops.framebuff_cnt = static_cast<std::uint16_t>(slots_.size());
    }

public:
    static st_tx_dest_info where(const net::Stream& to) {
        st_tx_dest_info d{};
        std::size_t n = 0;
        for (const auto& a : to) {
            if (!a) continue;
            put_ip(a->group, d.dip_addr[n], "the output's address");
            d.udp_port[n++] = static_cast<std::uint16_t>(a->port);
        }
        return d;
    }

protected:
    MtlCard& card_;

private:
    const std::int64_t late_ns_;
    std::vector<Slot> slots_;
    std::size_t fill_ = 0;                      // the loader's
    std::size_t next_ = 0;                      // the library's
};

st_fps rate(int num, int den) {
    switch (den == 1001 ? num / 1000 : 1000 + num) {
        case 60: return ST_FPS_P59_94;
        case 30: return ST_FPS_P29_97;
        case 24: return ST_FPS_P23_98;
        case 1060: return ST_FPS_P60;
        case 1050: return ST_FPS_P50;
        case 1030: return ST_FPS_P30;
        case 1025: return ST_FPS_P25;
        case 1024: return ST_FPS_P24;
        default: throw playout::OutputError("the network card does not send this picture rate");
    }
}

class PictureSender final : public Sender {
public:
    PictureSender(MtlCard& card, const net::Stream& to, const playout::Mode& m, const SendFormat::Now& s) : Sender(card, kPictures) {
        st20_tx_ops ops{};
        fill(ops, to, s.payload_types[0]);
        ops.pacing = ST21_PACING_NARROW;
        ops.type = ST20_TYPE_FRAME_LEVEL;
        ops.packing = s.gpm ? ST20_PACKING_GPM_SL : ST20_PACKING_BPM;
        ops.width = static_cast<std::uint32_t>(m.width);
        ops.height = static_cast<std::uint32_t>(m.height);
        ops.interlaced = !m.progressive;
        ops.fps = rate(m.fps_num * (m.progressive ? 1 : 2), m.fps_den);   // of fields
        ops.fmt = ST20_FMT_YUV_422_10BIT;
        ops.flags = ST20_TX_FLAG_USER_PACING | ST20_TX_FLAG_USER_TIMESTAMP;
        ops.get_next_frame = next<st20_tx_frame_meta>;
        ops.notify_frame_done = done<st20_tx_frame_meta>;
        h_ = st20_tx_create(card.handle(), &ops);
        if (!h_) throw playout::OutputError("the network card did not take the picture's stream");
    }
    ~PictureSender() override { st20_tx_free(h_); }
    void* buffer(int i) const { return st20_tx_get_framebuffer(h_, static_cast<std::uint16_t>(i)); }
    bool move(const st_tx_dest_info& to) override { auto d = to; return st20_tx_update_destination(h_, &d) == 0; }

private:
    st20_tx_handle h_ = nullptr;
};

class SoundSender final : public Sender {
public:
    SoundSender(MtlCard& card, const net::Stream& to, int channels, const SendFormat::Now& s) : Sender(card, kSoundFrames) {
        st30_tx_ops ops{};
        fill(ops, to, s.payload_types[1]);
        ops.type = ST30_TYPE_FRAME_LEVEL;
        ops.fmt = ST30_FMT_PCM24;
        ops.channel = static_cast<std::uint16_t>(channels);
        ops.sampling = ST30_SAMPLING_48K;
        ops.ptime = ST30_PTIME_125US;
        ops.framebuff_size = static_cast<std::uint32_t>(kSoundFrame * channels * 3);
        ops.flags = ST30_TX_FLAG_USER_PACING | ST30_TX_FLAG_USER_TIMESTAMP;
        ops.get_next_frame = next<st30_tx_frame_meta>;
        ops.notify_frame_done = done<st30_tx_frame_meta>;
        h_ = st30_tx_create(card.handle(), &ops);
        if (!h_) throw playout::OutputError("the network card did not take the sound's stream");
    }
    ~SoundSender() override { st30_tx_free(h_); }
    void* buffer(int i) const { return st30_tx_get_framebuffer(h_, static_cast<std::uint16_t>(i)); }
    bool move(const st_tx_dest_info& to) override { auto d = to; return st30_tx_update_destination(h_, &d) == 0; }

private:
    st30_tx_handle h_ = nullptr;
};

class TimecodeSender final : public Sender {
public:
    TimecodeSender(MtlCard& card, const net::Stream& to, const playout::Mode& m, const SendFormat::Now& s) : Sender(card, kTimecodes) {
        st40_tx_ops ops{};
        fill(ops, to, s.payload_types[2]);
        ops.type = ST40_TYPE_FRAME_LEVEL;
        ops.interlaced = !m.progressive;
        ops.fps = rate(m.fps_num * (m.progressive ? 1 : 2), m.fps_den);
        ops.flags = ST40_TX_FLAG_USER_PACING | ST40_TX_FLAG_USER_TIMESTAMP;
        ops.get_next_frame = next<st40_tx_frame_meta>;
        ops.notify_frame_done = done<st40_tx_frame_meta>;
        h_ = st40_tx_create(card.handle(), &ops);
        if (!h_) throw playout::OutputError("the network card did not take the timecode's stream");
    }
    ~TimecodeSender() override { st40_tx_free(h_); }
    void put(int i, const timecode::Timecode* tc, int field) {
        auto& f = *static_cast<st40_frame*>(st40_tx_get_framebuffer(h_, static_cast<std::uint16_t>(i)));
        auto& words = words_[static_cast<std::size_t>(i)];
        f.meta_num = tc ? 1 : 0;
        f.data = words.udw.data();
        f.data_size = static_cast<std::uint32_t>(words.udw.size());
        if (!tc) return;   // a packet that says there is nothing
        words = anc_words(*tc, field);
        auto& m = f.meta[0];
        m = {};
        m.line_number = static_cast<std::uint16_t>(words.line);
        m.did = static_cast<std::uint16_t>(words.did);
        m.sdid = static_cast<std::uint16_t>(words.sdid);
        m.udw_size = static_cast<std::uint16_t>(words.udw.size());
    }
    bool move(const st_tx_dest_info& to) override { auto d = to; return st40_tx_update_destination(h_, &d) == 0; }

private:
    st40_tx_handle h_ = nullptr;
    std::array<AncWords, kTimecodes> words_;
};

// A sender that is made, moved and taken down beside the loader: that takes the
// library a while, and the other streams must not wait for it.
template <class S>
class Line {
public:
    S* now() { return busy() ? nullptr : sender_.get(); }
    template <class Make>
    void follow(const net::Stream& to, const Make& make) {
        if (to == to_) return;
        const bool same_ports = sender_ && !busy() && to[0].has_value() == to_[0].has_value() && to[1].has_value() == to_[1].has_value();
        to_ = to;
        if (same_ports && sender_->move(Sender::where(to))) return;
        wait();
        work_ = std::async(std::launch::async, [this, to, make] {
            sender_.reset();   // first: the card has room for one
            if (to[0] || to[1]) sender_ = make(to);
        });
    }
    // Until it is done; throws what making it threw.
    void wait() { if (work_.valid()) work_.get(); }

private:
    bool busy() {
        if (!work_.valid()) return false;
        if (work_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return true;
        work_.get();
        return false;
    }
    net::Stream to_;
    std::unique_ptr<S> sender_;
    std::future<void> work_;
};

class CardOutput final : public playout::Output {
public:
    CardOutput(std::shared_ptr<MtlCard> card, std::shared_ptr<const Route> route, std::shared_ptr<const SendFormat> f)
        : card_(std::move(card)), route_(std::move(route)), format_(f ? std::move(f) : std::make_shared<const SendFormat>()), sent_(format_->now()) {
        if (!route_) throw playout::OutputError("the output on the network card needs a route");
    }
    ~CardOutput() override { stop(); }
    int min_preroll() const override { return kPictures; }
    void enable(const playout::Mode& mode, int audio_channels) override;
    void schedule_frame(const std::uint8_t* v210, long row_bytes, std::int64_t k, const timecode::Timecode* tc) override;
    void schedule_audio(const std::int32_t* samples, long frames, std::int64_t first_sample) override;
    bool send_timecode(bool on) override {
        std::lock_guard<std::mutex> lk(m_);
        timecode_on_ = on;
        return true;
    }
    void start(std::int64_t first_frame) override;
    void stop() override;
    std::uint32_t buffered_frames() override {
        std::lock_guard<std::mutex> lk(m_);
        return static_cast<std::uint32_t>(frames_.size());
    }
    std::optional<double> stream_time_s() override;
    void on_completion(playout::CompletionFn cb) override {
        std::lock_guard<std::mutex> lk(done_m_);
        completion_ = std::move(cb);
    }

private:
    struct Ready {
        std::int64_t k = 0;
        std::vector<std::uint8_t> v210;
        std::optional<timecode::Timecode> tc;
    };
    void run();
    void follow();
    void load_sound(std::int64_t now);
    void load_pictures(std::int64_t now);
    bool load_picture(const Ready& r, std::int64_t now);
    void complete(std::int64_t now);
    void say(std::int64_t k, playout::Completion c, std::optional<std::uint32_t> rtp);

    std::shared_ptr<MtlCard> card_;
    std::shared_ptr<const Route> route_;
    std::shared_ptr<const SendFormat> format_;
    const SendFormat::Now sent_;
    playout::Mode mode_;
    int ch_ = 0;
    long long sets_ = 0;                        // of the card's clock, when this started
    Grid grid_;
    std::int64_t first_ = 0;

    // The loader's, and before it runs, enable()'s.
    unsigned version_ = 0;
    Line<PictureSender> picture_;
    Line<SoundSender> sound_line_;
    Line<TimecodeSender> timecode_;
    std::deque<std::shared_ptr<Leaving>> leaving_;
    struct { std::int64_t k = -1; int fields = 0; std::shared_ptr<Leaving> of; } part_;   // a picture of which only one field is loaded

    std::mutex m_;
    std::condition_variable cv_;
    bool quit_ = false, started_ = false, timecode_on_ = false;
    std::string failed_;
    std::deque<Ready> frames_;
    std::vector<std::vector<std::uint8_t>> spare_;   // the memory of pictures that have left
    std::deque<std::int32_t> sound_;            // from sample sound_at_
    std::int64_t sound_at_ = 0;

    std::mutex done_m_;                         // held while completion_ runs
    playout::CompletionFn completion_;
    std::thread thread_;
};

void CardOutput::enable(const playout::Mode& mode, int audio_channels) {
    if (audio_channels < 1 || audio_channels > 64) throw playout::OutputError("the network card sends 1-64 channels");
    // The library would wait for minutes for it, and a grid laid by a clock that is
    // about to be set is worth nothing.
    if (!card_->timed()) throw playout::OutputError("the network card has no PTP time yet");
    mode_ = mode;
    ch_ = audio_channels;
    sets_ = card_->sets();
    follow();
    try {
        picture_.wait();
        sound_line_.wait();
        timecode_.wait();
    } catch (const std::exception& e) {
        throw playout::OutputError(e.what());
    }
}

void CardOutput::follow() {
    if (version_ == route_->version()) return;
    version_ = route_->version();
    auto to = route_->get();
    for (auto& s : to)
        for (std::size_t p = card_->paths(); p < kPaths; ++p) s[p].reset();   // no such port
    auto& card = *card_;
    const auto& s = sent_;
    picture_.follow(to[0], [&card, m = mode_, s](const net::Stream& t) { return std::make_unique<PictureSender>(card, t, m, s); });
    sound_line_.follow(to[1], [&card, ch = ch_, s](const net::Stream& t) { return std::make_unique<SoundSender>(card, t, ch, s); });
    timecode_.follow(to[2], [&card, m = mode_, s](const net::Stream& t) { return std::make_unique<TimecodeSender>(card, t, m, s); });
}

void CardOutput::schedule_frame(const std::uint8_t* v210, long row_bytes, std::int64_t k, const timecode::Timecode* tc) {
    if (ch_ == 0) throw playout::OutputError("not enabled");
    if (row_bytes != playout::v210_row_bytes(mode_.width)) throw playout::OutputError("wrong row size");
    Ready r;
    r.k = k;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (!failed_.empty()) throw playout::OutputError(failed_);
        if (tc && timecode_on_) r.tc = *tc;
        if (!spare_.empty()) {
            r.v210 = std::move(spare_.back());
            spare_.pop_back();
        }
    }
    r.v210.assign(v210, v210 + static_cast<std::ptrdiff_t>(row_bytes) * mode_.height);
    std::lock_guard<std::mutex> lk(m_);
    frames_.push_back(std::move(r));
}

void CardOutput::schedule_audio(const std::int32_t* samples, long frames, std::int64_t first_sample) {
    if (ch_ == 0) throw playout::OutputError("not enabled");
    std::lock_guard<std::mutex> lk(m_);
    if (!failed_.empty()) throw playout::OutputError(failed_);
    if (sound_.empty() && !started_) sound_at_ = first_sample;
    if (first_sample != sound_at_ + static_cast<std::int64_t>(sound_.size()) / ch_) throw playout::OutputError("sound is not in one piece");
    sound_.insert(sound_.end(), samples, samples + frames * ch_);
}

void CardOutput::start(std::int64_t first_frame) {
    {
        std::lock_guard<std::mutex> lk(m_);
        if (ch_ == 0) throw playout::OutputError("not enabled");
        first_ = first_frame;
        grid_ = Grid(next_grid_start(card_->now_ns() + static_cast<std::int64_t>(card_->options().lead_ms * 1e6), mode_.fps_num, mode_.fps_den), first_frame, mode_);
        started_ = true;
    }
    thread_ = std::thread([this] { run(); });
}

void CardOutput::stop() {
    {
        std::lock_guard<std::mutex> lk(m_);
        quit_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

std::optional<double> CardOutput::stream_time_s() {
    std::lock_guard<std::mutex> lk(m_);
    if (!started_) return std::nullopt;
    const double t = static_cast<double>(card_->now_ns() - grid_.picture_tai_ns(first_, false)) / 1e9 + static_cast<double>(first_) * mode_.fps_den / mode_.fps_num;
    if (t <= 0) return std::nullopt;
    return t;
}

void CardOutput::say(std::int64_t k, playout::Completion c, std::optional<std::uint32_t> rtp) {
    std::lock_guard<std::mutex> lk(done_m_);
    if (completion_) completion_(k, c, rtp);
}

void CardOutput::run() {
    std::string why;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(m_);
            if (cv_.wait_for(lk, kLoadEvery, [&] { return quit_; })) return;
        }
        try {
            if (card_->sets() != sets_) throw playout::OutputError("the network card's clock was set anew");
            if (format_->now() != sent_) throw playout::OutputError("the packing or the payload types were changed");
            const auto now = card_->now_ns();
            follow();
            load_sound(now);
            load_pictures(now);
            complete(now);
        } catch (const std::exception& e) {
            why = e.what();
            break;
        }
    }
    card_->log("the output stops: " + why);
    std::vector<std::int64_t> lost;
    {
        std::lock_guard<std::mutex> lk(m_);
        failed_ = why;
        for (const auto& l : leaving_) lost.push_back(l->k);
        for (const auto& f : frames_)
            if (lost.empty() || f.k > lost.back()) lost.push_back(f.k);
        frames_.clear();
    }
    // Whoever waits for a picture to leave before it hands over the next one is to
    // try again, and is then told why.
    for (const auto k : lost) say(k, playout::Completion::Dropped, std::nullopt);
}

void CardOutput::load_sound(std::int64_t now) {
    auto* line = sound_line_.now();
    std::vector<std::int32_t> block(static_cast<std::size_t>(kSoundFrame * ch_));
    for (;;) {
        const std::int64_t at = grid_.sample_tai_ns(sound_at_);
        const int i = line ? line->free() : 0;
        if (line ? i < 0 || at > now + kFurthestNs : at > now) return;
        {
            std::lock_guard<std::mutex> lk(m_);
            if (sound_.size() < block.size()) {
                if (at < now + kSoundAtLeastNs) throw playout::OutputError("the output ran out of sound");
                return;
            }
            std::copy_n(sound_.begin(), block.size(), block.begin());
            sound_.erase(sound_.begin(), sound_.begin() + static_cast<std::ptrdiff_t>(block.size()));
            sound_at_ += kSoundFrame;
        }
        // The stream was switched on just now: what should have left is over.
        if (!line || at < now) continue;
        auto* to = static_cast<std::uint8_t*>(line->buffer(i));
        for (const auto v : block) {   // L24
            const auto u = static_cast<std::uint32_t>(v);
            *to++ = static_cast<std::uint8_t>(u >> 24);
            *to++ = static_cast<std::uint8_t>(u >> 16);
            *to++ = static_cast<std::uint8_t>(u >> 8);
        }
        line->ready(at, false, nullptr);
    }
}

void CardOutput::load_pictures(std::int64_t now) {
    for (;;) {
        Ready r;
        {
            std::lock_guard<std::mutex> lk(m_);
            if (frames_.empty()) return;
            r = std::move(frames_.front());
            frames_.pop_front();
        }
        const bool gone = load_picture(r, now);
        std::lock_guard<std::mutex> lk(m_);
        if (!gone) {
            frames_.push_front(std::move(r));
            return;
        }
        spare_.push_back(std::move(r.v210));
    }
}

// false: it has to wait.
bool CardOutput::load_picture(const Ready& r, std::int64_t now) {
    const int fields = mode_.progressive ? 1 : 2;
    auto* line = picture_.now();
    auto* tc_line = timecode_.now();
    if (part_.k != r.k) {
        if (now > grid_.picture_tai_ns(r.k, false)) {
            say(r.k, playout::Completion::Late, std::nullopt);
            return true;
        }
        if (line && (line->free() < 0 || grid_.picture_tai_ns(r.k, false) > now + kFurthestNs)) return false;
        // Nothing to load it into: it is held until it would leave, so that a
        // stream that is switched on begins with the next picture.
        if (!line && now + 40000000 < grid_.picture_tai_ns(r.k, false)) return false;
        part_ = {r.k, 0, std::make_shared<Leaving>()};
        auto& l = *part_.of;
        l.k = r.k;
        l.end_ns = grid_.picture_tai_ns(r.k + 1, false);
        l.rtp = static_cast<std::uint32_t>(grid_.tick(r.k, false));
        l.sent = line != nullptr;
        l.left = fields;
        leaving_.push_back(part_.of);
    }
    for (; part_.fields < fields; ++part_.fields) {
        const bool lower = part_.fields == 1;
        const std::int64_t at = grid_.picture_tai_ns(r.k, lower);
        const int field = mode_.progressive ? -1 : part_.fields;
        const int i = line ? line->free() : -1;
        if (line && i < 0) return false;
        if (line) {
            const long rb = playout::v210_row_bytes(mode_.width);
            auto* to = static_cast<std::uint8_t*>(line->buffer(i));
            for (int y = lower ? 1 : 0; y < mode_.height; y += fields, to += playout::rfc4175_row_bytes(mode_.width))
                playout::v210_to_rfc4175(r.v210.data() + static_cast<std::ptrdiff_t>(rb) * y, mode_.width, to);
            line->ready(at, lower, part_.of);
        }
        if (const int t = tc_line ? tc_line->free() : -1; t >= 0) {
            tc_line->put(t, r.tc ? &*r.tc : nullptr, field);
            tc_line->ready(at, lower, nullptr);
        }
    }
    return true;
}

void CardOutput::complete(std::int64_t now) {
    while (!leaving_.empty()) {
        const auto& l = *leaving_.front();
        if (now < l.end_ns) return;
        if (l.sent && l.left > 0) {
            // It is still leaving, or its stream was taken down before it could.
            if (now < l.end_ns + 100000000) return;
            say(l.k, playout::Completion::Dropped, std::nullopt);
        } else {
            say(l.k, l.late ? playout::Completion::Late : playout::Completion::Displayed, l.rtp);
        }
        leaving_.pop_front();
    }
}

}  // namespace

std::unique_ptr<playout::Output> MtlCard::output(std::shared_ptr<const Route> route, std::shared_ptr<const SendFormat> f) {
    return std::make_unique<CardOutput>(shared_from_this(), std::move(route), std::move(f));
}

}  // namespace valid::net::card
