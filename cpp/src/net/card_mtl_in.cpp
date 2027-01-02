// The card's inputs. The library's thread hands over each packet as it comes; a
// picture is put together there and then (nothing is copied twice, and the card's
// packet memory is free again at once), sound packets are passed on whole. Each
// input takes both from its queue on its own thread.
#include "card_mtl.hpp"

#include "valid/net/merge.hpp"
#include "valid/net/sound.hpp"
#include "valid/utc.hpp"

#include <mtl/st20_api.h>
#include <mtl/st30_api.h>

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <utility>

namespace valid::net::card {

namespace {

std::int64_t tai_now_ns() { return utc::system_ns() + utc::kTaiMinusUtcNs; }

// What an input may be behind by before it loses something: half a second.
constexpr std::size_t kMostPictures = 30, kMostItems = 6000;
constexpr int kReadyPictures = 8;            // 6 MB each; more are made when an input falls behind
constexpr auto kLookAgain = std::chrono::milliseconds(50);
constexpr std::uint32_t kPacketRing = 512;   // emptied at every packet

class CardPort final : public Port {
public:
    CardPort(std::shared_ptr<MtlCard> card, const profile::InputFormat& fmt, const std::atomic<bool>* stop, std::shared_ptr<const Route> route)
        : card_(std::move(card)), fmt_(fmt), sound_{SoundDecoder(fmt.audio_channels), SoundDecoder(fmt.audio_channels)}, stop_(stop), route_(std::move(route)) {
        if (!route_) throw std::runtime_error("an input on the network card needs a route");
        if (const auto* f = card_->follower()) stamper_.emplace(*f);
    }
    ~CardPort() override {
        for (auto& kind : streams_)
            for (auto& s : kind)
                if (s) s->leave(queue_.get());
    }
    Stamps stamps() const override { return stamps_; }
    long long stamps_replaced() const override { return stamper_ ? stamper_->replaced() : 0; }
    profile::InputFormat format() const override { return fmt_; }
    std::string describe() const override { return card_->describe(); }
    std::string end_reason() const override { return "stopped"; }
    void want_color(bool on) override { queue_->color = on; }
    std::optional<Paths> paths() const override { return merge_.state(tai_now_ns()); }
    std::string sound_refused() const override {
        for (const auto& s : sound_)
            if (!s.why().empty()) return s.why();
        return {};
    }
    bool feed(Receiver& r) override;

private:
    void follow(Receiver& r);
    std::int64_t arrival(const Heard& h);

    std::shared_ptr<MtlCard> card_;
    profile::InputFormat fmt_;
    std::array<SoundDecoder, kPaths> sound_;
    const std::atomic<bool>* stop_;
    std::shared_ptr<const Route> route_;
    unsigned version_ = 0;
    Route::All taken_;
    Merge merge_;
    std::shared_ptr<Queue> queue_ = std::make_shared<Queue>();
    std::array<std::array<std::shared_ptr<Stream>, kPaths>, kEssences> streams_;
    std::optional<CardStamps> stamper_;
    std::atomic<Stamps> stamps_{Stamps::Unknown};
    PictureView view_;
    long long dropped_said_ = 0;
    std::chrono::steady_clock::time_point say_again_{};
};

// As WirePort's.
void CardPort::follow(Receiver& r) {
    version_ = route_->version();
    const auto [now, format] = route_->now();
    const bool other_format = format != sound_[0].expected();
    if (now == taken_ && !other_format) return;
    const auto was = std::exchange(taken_, now);
    const auto& v = now[static_cast<std::size_t>(Essence::Video)];
    const auto& a = now[static_cast<std::size_t>(Essence::Audio)];
    // What is left goes first: the card has room for so many streams only.
    for (const auto e : {Essence::Video, Essence::Audio})
        for (std::size_t p = 0; p < kPaths; ++p) {
            const auto i = static_cast<std::size_t>(e);
            auto& s = streams_[i][p];
            if (!s || was[i][p] == now[i][p]) continue;
            s->leave(queue_.get());
            s.reset();
            queue_->drop(e, p);
        }
    if (!merge_.connect(now) || (other_format && on(a))) r.switched(on(v) || on(a) ? "the input was connected to another source" : "the input was disconnected");
    r.two_paths((v[0] && v[1]) || (a[0] && a[1]));
    if (other_format) {
        for (auto& s : sound_) s.expect(format);
        if (format) r.channels(sound_[0].channels());
    }
    for (const auto e : {Essence::Video, Essence::Audio})
        for (std::size_t p = 0; p < kPaths; ++p) {
            const auto i = static_cast<std::size_t>(e);
            auto& s = streams_[i][p];
            if (s || !now[i][p]) continue;
            const std::string what = std::string(e == Essence::Video ? "picture" : "sound") + " from " + now[i][p]->group + ":" + std::to_string(now[i][p]->port);
            if (p >= card_->paths()) {
                card_->log("no " + what + ": the card has no second port set up");
                continue;
            }
            try {
                s = card_->stream(e, p, *now[i][p]);
                s->join(queue_);
            } catch (const std::exception& err) {
                card_->log("no " + what + ": " + err.what());
            }
        }
}

std::int64_t CardPort::arrival(const Heard& h) {
    if (!h.card_stamp || !stamper_) {
        stamps_ = Stamps::Software;
        return h.stamp;
    }
    if (stamps_ != Stamps::Card) stamps_ = Stamps::Card;
    return stamper_->arrival_tai_ns(h.stamp, h.got_tai_ns);
}

bool CardPort::feed(Receiver& r) {
    if (stop_ && *stop_) return false;
    if (version_ != route_->version()) follow(r);
    if (const auto n = queue_->dropped(); n != dropped_said_ && std::chrono::steady_clock::now() >= say_again_) {
        card_->log("an input fell behind: " + std::to_string(n - dropped_said_) + " packets and pictures were left out");
        dropped_said_ = n;
        say_again_ = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    }
    const auto h = queue_->take();
    if (!h) return true;
    const std::int64_t at = arrival(*h);
    if (h->kind == Essence::Audio) {
        auto p = sound_[h->path].take(h->seq, h->rtp, at, h->payload);
        if (!p) return true;
        p->handed_tai_ns = h->got_tai_ns;
        merge_.sound(h->path, *p, r);
        return true;
    }
    if (h->picture->width == 0) {   // nothing of it can be said, and no whole one came before
        r.missed_picture();
        return true;
    }
    auto p = view_.view(*h->picture);
    p.first_tai_ns = at;
    p.handed_tai_ns = h->got_tai_ns;
    merge_.picture(h->path, p, r);
    return true;
}

}  // namespace

// --- Queue

void Queue::put(Heard h) {
    {
        std::lock_guard<std::mutex> lk(m_);
        const bool picture = h.kind == Essence::Video;
        if (q_.size() >= kMostItems || (picture && pictures_ >= kMostPictures)) {
            ++dropped_;
            return;
        }
        pictures_ += picture;
        q_.push_back(std::move(h));
    }
    cv_.notify_one();
}

std::optional<Heard> Queue::take() {
    std::unique_lock<std::mutex> lk(m_);
    if (!cv_.wait_for(lk, kLookAgain, [&] { return !q_.empty(); })) return std::nullopt;
    auto h = std::move(q_.front());
    q_.pop_front();
    pictures_ -= h.kind == Essence::Video;
    return h;
}

void Queue::drop(Essence kind, std::size_t path) {
    std::lock_guard<std::mutex> lk(m_);
    const auto n = std::erase_if(q_, [&](const Heard& h) { return h.kind == kind && h.path == path; });
    if (kind == Essence::Video) pictures_ -= n;
}

// --- Stream

Stream::Stream(MtlCard& card, Essence kind, std::size_t path, const Address& from) : card_(card), kind_(kind), path_(path) {
    const auto fill = [&](auto& ops) {
        put_ip(from.group, ops.ip_addr[0], "the address");
        if (!from.source.empty()) put_ip(from.source, ops.mcast_sip_addr[0], "the sender's address");
        ops.num_port = 1;   // each path by itself: net::Merge makes one of them, and knows two senders apart
        const auto& port = card.port(path);
        std::copy(port.begin(), port.end(), ops.port[0]);
        ops.udp_port[0] = static_cast<std::uint16_t>(from.port);
        ops.name = "valid";
        ops.priv = this;
        ops.rtp_ring_size = kPacketRing;
        ops.notify_rtp_ready = ready;
    };
    if (kind == Essence::Video) {
        decoder_ = std::make_unique<PictureDecoder>(kReadyPictures);
        // At this level the format only tells the library how much to make room for:
        // the largest there is here.
        st20_rx_ops ops{};
        fill(ops);
        ops.type = ST20_TYPE_RTP_LEVEL;
        ops.width = 1920;
        ops.height = 1080;
        ops.fps = ST_FPS_P60;
        ops.fmt = ST20_FMT_YUV_422_10BIT;
        handle_ = st20_rx_create(card.handle(), &ops);
    } else {
        st30_rx_ops ops{};
        fill(ops);
        ops.type = ST30_TYPE_RTP_LEVEL;
        ops.fmt = ST30_FMT_PCM24;
        ops.channel = 8;
        ops.sampling = ST30_SAMPLING_48K;
        ops.ptime = ST30_PTIME_125US;
        handle_ = st30_rx_create(card.handle(), &ops);
    }
    if (!handle_) throw std::runtime_error("the card did not take the stream");
}

Stream::~Stream() {
    void* h = handle_.exchange(nullptr);
    if (!h) return;
    if (kind_ == Essence::Video) st20_rx_free(static_cast<st20_rx_handle>(h));
    else st30_rx_free(static_cast<st30_rx_handle>(h));
}

void Stream::join(const std::shared_ptr<Queue>& q) {
    std::lock_guard<std::mutex> lk(m_);
    to_.push_back(q);
}

void Stream::leave(const Queue* q) {
    std::lock_guard<std::mutex> lk(m_);
    std::erase_if(to_, [&](const auto& t) { return t.get() == q; });
}

int Stream::ready(void* self) {
    auto& s = *static_cast<Stream*>(self);
    void* const h = s.handle_;
    if (!h) return 0;   // not known here yet, or no longer; what waits is taken with the next one
    void* data = nullptr;
    std::uint16_t size = 0;
    if (s.kind_ == Essence::Video) {
        const auto v = static_cast<st20_rx_handle>(h);
        while (void* m = st20_rx_get_mbuf(v, &data, &size)) {
            s.packet(m, static_cast<const std::uint8_t*>(data), size);
            st20_rx_put_mbuf(v, m);
        }
    } else {
        const auto a = static_cast<st30_rx_handle>(h);
        while (void* m = st30_rx_get_mbuf(a, &data, &size)) {
            s.packet(m, static_cast<const std::uint8_t*>(data), size);
            st30_rx_put_mbuf(a, m);
        }
    }
    return 0;
}

void Stream::packet(void* mbuf, const std::uint8_t* data, std::size_t size) {
    bool card = false;
    Heard h;
    h.stamp = static_cast<std::int64_t>(mtl_mbuf_time_stamp(card_.handle(), mbuf, static_cast<mtl_port>(path_), &card));
    card = card && card_.can_stamp(path_);
    h.got_tai_ns = tai_now_ns();
    h.kind = kind_;
    h.path = path_;
    if (card_stamps_ != card) {
        // One clock for all of a picture. The library drops the card's stamps
        // without a word where a port has none.
        card_stamps_ = card;
        if (decoder_) decoder_->restart();
        if (!card && card_.first_without_stamps(path_)) card_.log("the packets on " + card_.port(path_) + " have no arrival time of the card's own; the time at which they were handed over is used, which is less exact");
    }
    // Without one the arrival is when the packet was handed over.
    h.card_stamp = card;
    if (!h.card_stamp) h.stamp = h.got_tai_ns;
    if (kind_ == Essence::Audio) {
        const auto rtp = read_rtp({data, size});
        if (!rtp) return;
        h.seq = rtp->seq;
        h.rtp = rtp->rtp;
        h.payload.assign(rtp->payload.begin(), rtp->payload.end());
        give(std::move(h));
        return;
    }
    auto done = decoder_->take({data, size}, h.stamp);
    if (!done) return;
    h.stamp = done->first_stamp;
    h.picture = std::move(done);
    give(std::move(h));
}

void Stream::give(Heard h) {
    std::lock_guard<std::mutex> lk(m_);
    bool color = false;
    for (std::size_t i = 0; i < to_.size(); ++i) {
        color = color || to_[i]->color;
        if (i + 1 < to_.size()) to_[i]->put(h);
        else to_[i]->put(std::move(h));
    }
    if (decoder_) decoder_->want_color(color);
}

std::unique_ptr<Port> MtlCard::input(const profile::InputFormat& fmt, const std::atomic<bool>* stop, std::shared_ptr<const Route> route) {
    return std::make_unique<CardPort>(shared_from_this(), fmt, stop, std::move(route));
}

}  // namespace valid::net::card
