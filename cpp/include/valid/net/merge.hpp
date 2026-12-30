// ST 2022-7: one stream that comes on two network paths, made one again before
// the Receiver. Each packet is taken from whichever path has it first, so what
// one path loses, or the loss of a whole path, changes nothing after this.
//
// That holds only if both paths carry the very same packets: the same number and
// the same timestamp. It is checked, not taken for granted: senders locked to PTP
// stamp their pictures alike, so a path connected to another sender would put its
// pictures and sound among ours with nothing to show for it. For each kind one
// path is trusted, path 0 at first. The other joins once a packet of both was
// seen to be the same, and leaves when they no longer are. A path that has not
// joined is left out and said in PathState::foreign. Only when all of a trusted
// path is silent for kSilentNs does one that never joined take over, with picture
// and sound together, and that is another source (Receiver::switched).
//
// A picture that misses packets waits for its copy. Two broken copies are not
// made into a whole one here: a card's driver, which sees the packets, does that.
#pragma once

#include "valid/net/receiver.hpp"
#include "valid/net/route.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <optional>

namespace valid::net {

inline constexpr std::int64_t kSilentNs = 200000000;

class Merge {
public:
    // What is listened to. false: what is heard from now on is not what it was,
    // and the Receiver is to be told.
    bool connect(const Route::All& to);
    void sound(std::size_t path, const SoundPacket& p, Receiver& r);
    void picture(std::size_t path, const Picture& p, Receiver& r);
    Paths state(std::int64_t now_ns) const;

private:
    struct Seen {                                    // of one kind on one path
        std::map<std::int64_t, std::uint32_t> keys;  // sound: number -> stamp; pictures: stamp -> number
        std::optional<std::int64_t> top;
        std::int64_t last_ns = 0;
        long long packets = 0, lost = 0;
    };
    struct Passed { std::uint32_t value = 0; bool shown = true; std::int64_t first_ns = 0; };
    struct Kind {
        std::array<bool, kPaths> wanted{};
        std::array<Seen, kPaths> seen;
        std::size_t lead = 0;                        // the trusted path
        bool joined = false;                         // the other carries the same
        std::int64_t match_ns = 0, apart_ns = 0;     // when that was last seen; since when it was not
        std::optional<std::int64_t> top;             // the last key passed on
        std::map<std::int64_t, Passed> passed;
    };
    // Whether this packet is one to look at: the path is trusted or has joined.
    bool take(Kind& k, std::size_t path, std::int64_t key, std::uint32_t value, std::int64_t now, std::size_t keep, Receiver& r);
    static void forget(Kind& k);

    Route::All to_;
    Kind sound_, picture_;
    std::int64_t start_ns_ = 0;                      // the first packet since connect()
};

}  // namespace valid::net
