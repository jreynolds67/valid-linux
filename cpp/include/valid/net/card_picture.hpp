// Pictures of ST 2110-20 (RFC 4175, 10-bit 4:2:2) put together from their
// packets, as a network card hands them over.
//
// Nothing is told what is sent: size, scan and packing (GPM or BPM, any number
// of lines in a packet) are read from the packets. A picture is only called
// complete when every packet from its first to the one with the marker came and
// their pixels fill it exactly; anything else, and also a picture that is not
// packed as this reads it (8, 12 bits, 4:4:4), is incomplete, so that no old
// row is ever shown.
//
// Luma is made 8-bit full range as every other source does (playout::
// full8_from_y10). Rows are kept as they came: of a field its own rows only,
// close together; whoever takes it spreads them (FieldPicture).
#pragma once

#include "valid/net/receiver.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace valid::net {

inline constexpr int kMaxCardWidth = 1920, kMaxCardHeight = 1080;

// The fixed part of an RTP packet. nullopt: not one.
struct RtpHeader {
    bool marker = false;
    int payload_type = 0;
    std::uint16_t seq = 0;
    std::uint32_t rtp = 0, ssrc = 0;
    std::span<const std::uint8_t> payload;
};
std::optional<RtpHeader> read_rtp(std::span<const std::uint8_t> packet);

struct CardPicture {
    std::uint32_t rtp = 0;
    std::uint32_t seq = 0;                // of its first packet, with the high half
    std::int64_t first_stamp = 0;         // as given with that packet
    bool complete = false;
    int field = -1;                       // 0 upper, 1 lower
    int width = 0, rows = 0;              // as it came: of a field half the picture's height
    bool color = false;                   // cb and cr are filled
    int packets = 0;
    std::vector<std::uint8_t> luma;       // kMaxCardWidth a row
    std::vector<std::uint16_t> cb, cr;    // 10-bit, half of that a row, one row for each of luma
};

class PictureDecoder {
public:
    using Done = std::shared_ptr<const CardPicture>;
    // Memory for `ahead` pictures is made here and now: made while packets come, it
    // takes so long (some ms, the system clears it) that the next ones are lost.
    explicit PictureDecoder(int ahead = 2);
    void restart();                  // forgets what it has begun
    // A packet from its RTP header on. `stamp`: when it came, by any clock.
    // Gives the picture that is done with it, if one is: whole, or given up.
    Done take(std::span<const std::uint8_t> packet, std::int64_t stamp);
    void want_color(bool on) { color_ = on; }
    // Why nothing whole comes although packets do; empty: it does, or none do.
    const std::string& why() const { return why_; }
    long long packets() const { return packets_; }

private:
    static constexpr int kMostPackets = 16384;   // of a picture
    struct Open {
        std::shared_ptr<CardPicture> p;   // null: not in use
        bool lower = false;
        std::optional<int> last;          // the packet with the marker, counted from the first
        int count = 0;                    // packets that came
        long long pixels = 0;
        int right = 0, bottom = 0;
        bool top = false;                 // its first pixel came
        bool too_large = false;
        std::array<std::uint64_t, kMostPackets / 64> got{};
    };
    // Memory of pictures that nobody holds any more is used again.
    struct Pool {
        std::mutex m;
        std::vector<std::unique_ptr<CardPicture>> free;
    };
    static std::unique_ptr<CardPicture> make();
    std::shared_ptr<CardPicture> fresh();
    Done close(Open& o);

    std::shared_ptr<Pool> pool_;
    std::array<Open, 2> open_;            // [0] is the older one
    bool color_ = false;
    long long packets_ = 0;
    std::optional<std::uint16_t> next_;   // number after the last marker
    std::optional<std::pair<std::uint32_t, bool>> closed_;   // the last picture given away: timestamp, lower
    int fields_ = 0;                      // so many pictures more are fields: a lower one was seen
    int width_ = 0, rows_ = 0;            // of the last whole one
    int broken_ = 0;                      // in a row, without a packet missing
    std::string why_;
};

// A CardPicture as the Receiver takes it: a field becomes a whole picture (the
// lines between its own are made from them), chroma 4:2:0.
class PictureView {
public:
    // Valid until the next call. The times are left to the caller.
    Picture view(const CardPicture& p);

private:
    std::vector<std::uint8_t> luma_, cb_, cr_;
};

}  // namespace valid::net
