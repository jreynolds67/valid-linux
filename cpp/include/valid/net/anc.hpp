// Ancillary data on the network (ST 2110-40, RFC 8331): so far the timecode of
// the output, as an ST 12-2 packet, one a picture (interlaced: one a field).
#pragma once

#include "valid/timecode.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace valid::net {

// The payload of the one RTP packet of a picture, after the RTP header, which has
// the marker set. field: -1 progressive, 0 upper, 1 lower. No timecode: a packet
// that says there is nothing, which ST 2110-40 (5.5) asks for with every picture.
// Up to 30 pictures a second the packet is VITC1 (the lower field's: VITC2);
// above, two pictures share a number and the second one's packet is VITC2.
std::vector<std::uint8_t> anc_payload(const timecode::Timecode* tc, int field, std::uint16_t seq_high = 0);

// The same packet not packed yet, for a card's driver that packs it itself: eight
// bits a word, without parity.
struct AncWords {
    int did = 0x60, sdid = 0x60, line = 0;
    std::array<std::uint8_t, 16> udw{};
};
AncWords anc_words(const timecode::Timecode& tc, int field);

struct AncTimecode {
    timecode::Timecode tc;    // frames: as sent, 0-29; nominal is not in it
    int vitc = 0;             // 1 or 2
    int line = 0;
    int field = -1;
};
// Reads it back. nullopt: none in it, or a parity, checksum or length that is wrong.
std::optional<AncTimecode> read_anc_timecode(std::span<const std::uint8_t> payload);

}  // namespace valid::net
