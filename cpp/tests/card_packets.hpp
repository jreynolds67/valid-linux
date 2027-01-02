// ST 2110-20 packets of a picture, for the tests of what a card receives.
#pragma once

#include "valid/gen/frame.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace card_packets {

struct Way {
    int bytes = 1200;          // pixels in a packet, at most
    bool lines = false;        // a packet may go on into the next line
    int field = -1;
    int payload_type = 96;
};

inline void put16(std::vector<std::uint8_t>& p, unsigned v) {
    p.push_back(static_cast<std::uint8_t>(v >> 8));
    p.push_back(static_cast<std::uint8_t>(v));
}

inline void rtp_header(std::vector<std::uint8_t>& p, bool marker, int type, std::uint16_t seq, std::uint32_t rtp) {
    p.push_back(0x80);
    p.push_back(static_cast<std::uint8_t>((marker ? 0x80 : 0) | type));
    put16(p, seq);
    put16(p, rtp >> 16);
    put16(p, rtp & 0xffff);
    put16(p, 0x1234);
    put16(p, 0x5678);
}

// `seq` goes on by the number of packets.
inline std::vector<std::vector<std::uint8_t>> of(const valid::gen::Frame& f, std::uint32_t rtp, std::uint32_t& seq, const Way& w = {}) {
    std::vector<std::vector<std::uint8_t>> out;
    const int step = w.field < 0 ? 1 : 2, first = std::max(w.field, 0), rows = f.height / step;
    int row = 0, x = 0;
    while (row < rows) {
        struct Part { int row, x, pixels; };
        std::vector<Part> parts;
        int room = w.bytes / 5 * 2;
        while (room > 0 && row < rows) {
            const int n = std::min(room, f.width - x);
            parts.push_back({row, x, n});
            room -= n;
            x += n;
            if (x == f.width) { x = 0; ++row; }
            if (!w.lines) break;
        }
        std::vector<std::uint8_t> p;
        rtp_header(p, row == rows, w.payload_type, static_cast<std::uint16_t>(seq), rtp);
        put16(p, seq >> 16);
        ++seq;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            put16(p, static_cast<unsigned>(parts[i].pixels / 2 * 5));
            put16(p, static_cast<unsigned>(parts[i].row) | (w.field == 1 ? 0x8000u : 0u));
            put16(p, static_cast<unsigned>(parts[i].x) | (i + 1 < parts.size() ? 0x8000u : 0u));
        }
        for (const auto& s : parts) {
            const int y = s.row * step + first;
            for (int i = s.x; i < s.x + s.pixels; i += 2) {
                const std::uint64_t v = static_cast<std::uint64_t>(f.Cb(i / 2, y)) << 30 | static_cast<std::uint64_t>(f.Y(i, y)) << 20 |
                                        static_cast<std::uint64_t>(f.Cr(i / 2, y)) << 10 | f.Y(i + 1, y);
                for (int b = 32; b >= 0; b -= 8) p.push_back(static_cast<std::uint8_t>(v >> b));
            }
        }
        out.push_back(std::move(p));
    }
    return out;
}

}  // namespace card_packets
