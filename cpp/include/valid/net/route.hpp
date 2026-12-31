// Where a stream is sent, or taken from: what a controller (valid/nmos) sets
// and a port follows. Picture, sound and ancillary data are streams of their
// own, each on one network path or, with ST 2022-7, the same on two (red, blue).
#pragma once

#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace valid::net {

enum class Essence { Video = 0, Audio = 1, Ancillary = 2 };
inline constexpr std::size_t kEssences = 3;
inline constexpr std::size_t kPaths = 2;

struct Address {
    std::string group;    // IPv4 multicast
    int port = 5004;
    std::string source;   // the sender's address; of an input, empty: whoever sends
    bool operator==(const Address&) const = default;
};

// By path; nullopt: not sent, or not listened to, on it.
using Stream = std::array<std::optional<Address>, kPaths>;
inline bool on(const Stream& s) { return s[0] || s[1]; }

// How a sender packs its sound (its SDP says so; the packets do not).
struct SoundFormat {
    int channels = 0;
    int bits = 24;        // a sample: 16 or 24
    double ptime_ms = 0;  // of a packet; 0: not known
    bool operator==(const SoundFormat&) const = default;
};

// Shared by whoever sets it and the port, each from its own thread.
class Route {
public:
    using All = std::array<Stream, kEssences>;
    struct Now { All to; std::optional<SoundFormat> sound; };
    // `sound`: with Essence::Audio, how what is sent there is packed; nullopt:
    // not known, and then an input does not guess, it takes no sound.
    void set(Essence e, Stream s, std::optional<SoundFormat> sound = std::nullopt) {
        std::lock_guard<std::mutex> lk(m_);
        all_[static_cast<std::size_t>(e)] = std::move(s);
        if (e == Essence::Audio) sound_ = sound;
        ++version_;
    }
    All get() const {
        std::lock_guard<std::mutex> lk(m_);
        return all_;
    }
    std::optional<SoundFormat> sound() const { return now().sound; }
    // Addresses and format as they belong together.
    Now now() const {
        std::lock_guard<std::mutex> lk(m_);
        return {all_, sound_};
    }
    Stream get(Essence e) const { return get()[static_cast<std::size_t>(e)]; }
    // Changes with every set(): cheap to look at for each packet.
    unsigned version() const { return version_.load(); }

private:
    mutable std::mutex m_;
    All all_;
    std::optional<SoundFormat> sound_;
    std::atomic<unsigned> version_{1};
};

}  // namespace valid::net
