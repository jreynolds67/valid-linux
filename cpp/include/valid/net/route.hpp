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

// Shared by whoever sets it and the port, each from its own thread.
class Route {
public:
    using All = std::array<Stream, kEssences>;
    void set(Essence e, Stream s) {
        std::lock_guard<std::mutex> lk(m_);
        all_[static_cast<std::size_t>(e)] = std::move(s);
        ++version_;
    }
    All get() const {
        std::lock_guard<std::mutex> lk(m_);
        return all_;
    }
    Stream get(Essence e) const { return get()[static_cast<std::size_t>(e)]; }
    // Changes with every set(): cheap to look at for each packet.
    unsigned version() const { return version_.load(); }

private:
    mutable std::mutex m_;
    All all_;
    std::atomic<unsigned> version_{1};
};

}  // namespace valid::net
