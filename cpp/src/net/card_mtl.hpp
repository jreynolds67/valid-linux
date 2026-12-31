// What the parts of the card's code share. Only for card_mtl*.cpp: nothing else
// sees the library.
#pragma once

#include "valid/net/card.hpp"
#include "valid/net/card_picture.hpp"

#include <mtl/mtl_api.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace valid::net::card {

// What a stream on the card brought, for one input.
struct Heard {
    Essence kind = Essence::Audio;
    std::size_t path = 0;
    bool card_stamp = false;                      // `stamp` is by the card's clock; else as got_tai_ns
    std::int64_t stamp = 0;                       // when the packet, or a picture's first one, came
    std::int64_t got_tai_ns = 0;                  // when it, or the last one, was handed over here, by utc::system_ns()
    std::shared_ptr<const CardPicture> picture;
    std::uint16_t seq = 0;                        // sound
    std::uint32_t rtp = 0;
    std::vector<std::uint8_t> payload;
};

// One input's. Filled by the library's threads.
class Queue {
public:
    void put(Heard h);
    // nullopt: nothing came for a while.
    std::optional<Heard> take();
    void drop(Essence kind, std::size_t path);    // what is there of a stream that is no longer listened to
    std::atomic<bool> color{false};
    long long dropped() const { return dropped_; }

private:
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<Heard> q_;
    std::size_t pictures_ = 0;
    std::atomic<long long> dropped_{0};
};

class MtlCard;

// One stream taken from the network, for all inputs that want it: the card gives
// each of its packets away once.
class Stream {
public:
    Stream(MtlCard& card, Essence kind, std::size_t path, const Address& from);
    ~Stream();
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;
    void join(const std::shared_ptr<Queue>& q);
    void leave(const Queue* q);

private:
    static int ready(void* self);
    void packet(void* mbuf, const std::uint8_t* data, std::size_t size);
    void give(Heard h);

    MtlCard& card_;
    const Essence kind_;
    const std::size_t path_;
    std::atomic<void*> handle_{nullptr};
    std::mutex m_;                                // held for a moment only: the library's thread waits for it
    std::vector<std::shared_ptr<Queue>> to_;
    // The library's thread alone:
    std::unique_ptr<PictureDecoder> decoder_;
    std::optional<bool> card_stamps_;
};

class MtlCard final : public Card, public std::enable_shared_from_this<MtlCard> {
public:
    MtlCard(const Settings& s, const CardOptions& o, int inputs, std::function<void(const std::string&)> log);
    ~MtlCard() override;
    std::string describe() const override;
    std::unique_ptr<ptp::CardClock> clock() override;
    void follower(const ptp::Follower* f) override { follower_ = f; }
    std::unique_ptr<Port> input(const profile::InputFormat& fmt, const std::atomic<bool>* stop, std::shared_ptr<const Route> route) override;
    std::unique_ptr<playout::Output> output(std::shared_ptr<const Route> route, std::shared_ptr<const SendFormat> f) override;
    std::string mac(std::size_t path) const override;
    int cores() const override;

    mtl_handle handle() const { return mt_; }
    const CardOptions& options() const { return o_; }
    const std::string& port(std::size_t path) const { return ports_.at(path); }
    std::size_t paths() const { return ports_.size(); }
    // A real card's. Linux's own ports stamp too, but by Linux's clock, which is not the one read here.
    bool can_stamp(std::size_t path) const { return ours_.at(path) && follower_ != nullptr; }
    const ptp::Follower* follower() const { return follower_; }
    // Said once a port, not for each of its streams.
    bool first_without_stamps(std::size_t path) { return !told_.at(path).exchange(true); }
    void log(const std::string& line) const { if (log_) log_(line); }

    std::int64_t now_ns() const { return static_cast<std::int64_t>(mtl_ptp_read_time_raw(mt_)); }
    // Whether it was measured against a grandmaster at least once, and how
    // often it was set by more than CardOptions::restart_us since.
    bool timed() const { return timed_; }
    long long sets() const { return sets_; }
    ptp::Facts facts() const;
    void set_domain(int domain);

    // Shares a stream that is there already.
    std::shared_ptr<Stream> stream(Essence kind, std::size_t path, const Address& from);

private:
    static int announced(void* self, const mtl_ptp_announce_meta* m);
    static void measured(void* self, mtl_ptp_sync_notify_meta* m);

    const CardOptions o_;
    std::vector<std::string> ports_;
    std::vector<bool> ours_;
    std::function<void(const std::string&)> log_;
    mtl_handle mt_ = nullptr;
    std::atomic<const ptp::Follower*> follower_{nullptr};
    std::array<std::atomic<bool>, kPaths> told_{};
    std::atomic<bool> timed_{false};
    std::atomic<long long> sets_{0};

    mutable std::mutex ptp_m_;
    MasterChoice choice_;
    std::optional<double> offset_ns_;             // from the last measurement
    std::optional<std::int64_t> measured_ns_;

    std::mutex streams_m_;
    using Key = std::tuple<Essence, std::size_t, std::string, int, std::string>;
    std::map<Key, std::weak_ptr<Stream>> streams_;
};

// "192.0.2.1" as four bytes; throws std::runtime_error.
void put_ip(const std::string& ip, std::uint8_t (&to)[MTL_IP_ADDR_LEN], const std::string& what);

}  // namespace valid::net::card
