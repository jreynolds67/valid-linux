#include "valid/net/anc.hpp"

#include <array>
#include <bit>

namespace valid::net {

namespace {

constexpr int kDid = 0x60, kSdid = 0x60, kWords = 16;
constexpr int kLine = 9, kLineLower = 571;

class Bits {
public:
    explicit Bits(std::vector<std::uint8_t>& to) : to_(to) {}
    void put(std::uint32_t v, int n) {
        for (int i = n; i-- > 0;) {
            if (at_ % 8 == 0) to_.push_back(0);
            to_.back() = static_cast<std::uint8_t>(to_.back() | ((v >> i & 1u) << (7 - at_ % 8)));
            ++at_;
        }
    }
    void align() { while (at_ % 32) put(0, 1); }

private:
    std::vector<std::uint8_t>& to_;
    std::size_t at_ = 0;
};

// Eight bits with their parity: bit 8 even, bit 9 its opposite.
std::uint32_t word(int v) {
    const std::uint32_t p = static_cast<std::uint32_t>(std::popcount(static_cast<unsigned>(v)) & 1);
    return static_cast<std::uint32_t>(v) | p << 8 | (p ^ 1u) << 9;
}

std::uint32_t checksum(std::uint32_t sum) {
    sum &= 0x1ff;
    return sum | (~sum >> 8 & 1u) << 9;
}

}  // namespace

AncWords anc_words(const timecode::Timecode& tc, int field) {
    AncWords w;
    w.did = kDid;
    w.sdid = kSdid;
    w.line = field == 1 ? kLineLower : kLine;
    const bool second = field == 1 || (field < 0 && tc.second_of_pair());
    const int frames = tc.wire_frames();
    // ST 12-2: the nibbles of the time in words 1, 3, 5 ...; the user bits between them are 0.
    std::array<int, kWords> udw{};
    udw[0] = frames % 10;
    udw[2] = frames / 10 | (tc.drop ? 4 : 0);
    udw[4] = tc.seconds % 10;
    udw[6] = tc.seconds / 10 | (second ? 8 : 0);   // the field mark of 30-frame systems
    udw[8] = tc.minutes % 10;
    udw[10] = tc.minutes / 10;
    udw[12] = tc.hours % 10;
    udw[14] = tc.hours / 10;
    const int type = second ? 2 : 1;                // VITC1 or VITC2, bit by bit in bit 3 of words 1-8
    for (std::size_t i = 0; i < udw.size(); ++i) w.udw[i] = static_cast<std::uint8_t>(udw[i] << 4 | (i < 8 && (type >> i & 1) ? 8 : 0));
    return w;
}

std::vector<std::uint8_t> anc_payload(const timecode::Timecode* tc, int field, std::uint16_t seq_high) {
    std::vector<std::uint8_t> data;
    if (tc) {
        const auto w = anc_words(*tc, field);
        Bits b(data);
        b.put(0, 1);                                    // C: luma
        b.put(static_cast<std::uint32_t>(w.line), 11);
        b.put(0, 12);                                   // offset in the line
        b.put(0, 8);                                    // S, StreamNum
        std::uint32_t sum = 0;
        const auto put = [&](int v) { const auto w = word(v); sum += w & 0x1ff; b.put(w, 10); };
        put(kDid);
        put(kSdid);
        put(kWords);
        for (const int v : w.udw) put(v);
        b.put(checksum(sum), 10);
        b.align();
    }
    std::vector<std::uint8_t> out;
    Bits h(out);
    h.put(seq_high, 16);
    h.put(static_cast<std::uint32_t>(data.size()), 16);
    h.put(tc ? 1 : 0, 8);
    h.put(field < 0 ? 0u : field == 0 ? 2u : 3u, 2);
    h.put(0, 22);
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

std::optional<AncTimecode> read_anc_timecode(std::span<const std::uint8_t> p) {
    std::size_t at = 0;
    const auto get = [&](int n) {
        std::uint32_t v = 0;
        for (int i = 0; i < n; ++i, ++at) v = v << 1 | (at / 8 < p.size() ? p[at / 8] >> (7 - at % 8) & 1u : 0u);
        return v;
    };
    if (p.size() < 8) return std::nullopt;
    get(16);
    const auto length = get(16), count = get(8), f = get(2);
    get(22);
    if (count != 1 || length + 8 != p.size() || length % 4) return std::nullopt;
    AncTimecode out;
    out.field = f == 0 ? -1 : static_cast<int>(f) - 2;
    get(1);
    out.line = static_cast<int>(get(11));
    get(20);
    std::uint32_t sum = 0;
    bool good = true;
    const auto next = [&] {
        const auto w = get(10);
        sum += w & 0x1ff;
        good = good && w == word(static_cast<int>(w & 0xff));
        return static_cast<int>(w & 0xff);
    };
    if (next() != kDid || next() != kSdid || next() != kWords) return std::nullopt;
    std::array<int, kWords> u{};
    for (auto& v : u) v = next();
    if (!good || get(10) != checksum(sum) || at > p.size() * 8) return std::nullopt;
    for (std::size_t i = 0; i < 8; ++i) out.vitc |= (u[i] >> 3 & 1) << i;
    for (auto& v : u) v >>= 4;
    out.tc.frames = u[0] + 10 * (u[2] & 3);
    out.tc.drop = (u[2] & 4) != 0;
    out.tc.seconds = u[4] + 10 * (u[6] & 7);
    out.tc.minutes = u[8] + 10 * (u[10] & 7);
    out.tc.hours = u[12] + 10 * (u[14] & 3);
    return out;
}

}  // namespace valid::net
