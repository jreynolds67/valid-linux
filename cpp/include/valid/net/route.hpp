// Where a stream is sent, or taken from: what a controller (valid/nmos) sets
// and a port follows. Picture and sound are streams of their own.
#pragma once

#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace valid::net {

enum class Essence { Video = 0, Audio = 1 };

struct Address {
    std::string group;    // IPv4 multicast
    int port = 5004;
    std::string source;   // the sender's address; of an input, empty: whoever sends
    bool operator==(const Address&) const = default;
};

// Shared by whoever sets it and the port, each from its own thread.
class Route {
public:
    using Both = std::array<std::optional<Address>, 2>;   // by Essence; nullopt: not sent, or not listened to
    void set(Essence e, std::optional<Address> a) {
        std::lock_guard<std::mutex> lk(m_);
        both_[static_cast<std::size_t>(e)] = std::move(a);
        ++version_;
    }
    Both get() const {
        std::lock_guard<std::mutex> lk(m_);
        return both_;
    }
    // Changes with every set(): cheap to look at for each packet.
    unsigned version() const { return version_.load(); }

private:
    mutable std::mutex m_;
    Both both_;
    std::atomic<unsigned> version_{1};
};

}  // namespace valid::net
