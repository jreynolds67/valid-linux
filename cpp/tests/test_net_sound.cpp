// Sound packets into samples (valid/net/sound.hpp): what is packed comes out,
// and what the sender's SDP says wrongly is never passed on.
#include "valid/net/sim_output.hpp"
#include "valid/net/sound.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using namespace valid;

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

namespace {

constexpr std::int32_t kStep = 65536;   // one step of 16 bits, so that both sizes hold it exactly

// Sample i of channel c: says which it is.
std::int32_t value(std::int64_t i, int c) { return static_cast<std::int32_t>((i % 200) * 100 + c - 10000) * kStep; }

struct Sender {
    net::SoundFormat is;
    int per_packet = 6;
    std::int64_t n = 0;   // packets
    std::vector<std::uint8_t> payload(std::int64_t k) const {
        std::vector<std::int32_t> s;
        for (std::int64_t i = k * per_packet; i < (k + 1) * per_packet; ++i)
            for (int c = 0; c < is.channels; ++c) s.push_back(value(i, c));
        return net::pack_sound(s, is.bits);
    }
    std::uint16_t seq(std::int64_t k) const { return static_cast<std::uint16_t>(65500 + k); }                       // wraps
    std::uint32_t rtp(std::int64_t k) const { return static_cast<std::uint32_t>(0xffffff00u + k * per_packet); }    // wraps
};

struct Got { long long packets = 0, wrong = 0; std::int64_t first = -1; };

// Packets [from, to) of `s`; lost says which do not arrive.
template <class Lost>
Got hear(net::SoundDecoder& d, const Sender& s, std::int64_t from, std::int64_t to, Lost lost, std::uint32_t ahead = 0) {
    Got g;
    for (std::int64_t k = from; k < to; ++k) {
        if (lost(k)) continue;
        const auto pay = s.payload(k);
        const auto p = d.take(s.seq(k), s.rtp(k) + ahead, 0, pay);
        if (!p) continue;
        if (g.first < 0) g.first = k;
        ++g.packets;
        const auto ch = static_cast<std::size_t>(d.channels());
        bool ok = p->samples.size() == ch * static_cast<std::size_t>(s.per_packet) && p->seq == s.seq(k);
        for (std::size_t i = 0; ok && i < p->samples.size(); ++i)
            ok = p->samples[i] == value(k * s.per_packet + static_cast<std::int64_t>(i / ch), static_cast<int>(i % ch)) / 2147483648.0;
        g.wrong += !ok;
    }
    return g;
}
const auto none = [](std::int64_t) { return false; };

}  // namespace

int main() {
    // Every packing that fits a packet comes out as it went in.
    for (const int bits : {16, 24})
        for (const int per : {6, 12, 16, 48})
            for (int ch = 1; ch <= 64 && ch * per * bits / 8 <= 1440; ++ch) {
                net::SoundDecoder d(16);
                const Sender s{{ch, bits, 0}, per};
                d.expect(s.is);
                const auto g = hear(d, s, 0, 200, none);
                CHECK(g.first == net::SoundDecoder::kProof && g.packets == 200 - g.first && g.wrong == 0 && d.why().empty());
                CHECK(d.channels() == std::min(ch, 16));
            }

    // Every wrong channel count is refused, whatever the packet's size.
    long long tried = 0, passed = 0;
    for (const int bits : {16, 24})
        for (const int per : {6, 12, 16, 48})
            for (int ch = 1; ch <= 64 && ch * per * bits / 8 <= 1440; ++ch)
                for (int said = 1; said <= 64; ++said) {
                    if (said == ch) continue;
                    net::SoundDecoder d(64);
                    const Sender s{{ch, bits, 0}, per};
                    d.expect(net::SoundFormat{said, bits, 0});
                    ++tried;
                    const auto pay = s.payload(0);
                    bool any = false;
                    for (std::int64_t k = 0; k < 200; ++k) any = any || d.take(s.seq(k), s.rtp(k), 0, pay);
                    passed += any || d.why().empty();
                }
    std::printf("%lld wrong channel counts, %lld passed on\n", tried, passed);
    CHECK(passed == 0);

    {   // 24 bits taken for 16, with the right count.
        net::SoundDecoder d(16);
        const Sender s{{16, 24, 0}, 6};
        d.expect(net::SoundFormat{16, 16, 0});
        CHECK(hear(d, s, 0, 400, none).packets == 0);
        std::printf("%s\n", d.why().c_str());
    }
    {   // Nothing known.
        net::SoundDecoder d(16);
        const Sender s{{16, 24, 0}, 6};
        CHECK(hear(d, s, 0, 400, none).packets == 0 && !d.why().empty());
        d.expect(std::nullopt);
        CHECK(d.why().empty() && hear(d, s, 0, 400, none).packets == 0);
        std::printf("%s\n", d.why().c_str());
    }
    {   // Lost packets, one in three and long runs, change nothing.
        net::SoundDecoder d(16);
        const Sender s{{16, 24, 0.125}, 6};
        d.expect(s.is);
        const auto g = hear(d, s, 0, 3000, [](std::int64_t k) { return k % 3 == 1 || (k > 1000 && k < 1400); });
        std::printf("with losses: %lld packets from packet %lld on, %lld wrong\n", g.packets, static_cast<long long>(g.first), g.wrong);
        CHECK(g.wrong == 0 && g.packets > 1650 && g.first <= net::SoundDecoder::kProof + 1 && d.why().empty());
        // The sender's timestamps jump: the packing is still the same.
        const auto j = hear(d, s, 3000, 4000, none, 480000);
        CHECK(j.packets == 1000 && j.wrong == 0 && d.why().empty());
    }
    {   // The sender changes to 8 channels in packets of the same size, and says nothing.
        net::SoundDecoder d(16);
        d.expect(net::SoundFormat{16, 24, 0.125});
        const Sender a{{16, 24, 0}, 6}, b{{8, 24, 0}, 12};
        CHECK(hear(d, a, 0, 500, none).packets > 400);
        const auto g = hear(d, b, 500, 2000, none, static_cast<std::uint32_t>(500 * (6 - 12)));
        std::printf("%lld packets before it was noticed; %s\n", g.packets, d.why().c_str());
        CHECK(g.packets <= 3 * net::SoundDecoder::kProof && !d.why().empty());
        // Connected again with what it sends now.
        d.expect(b.is);
        const auto h = hear(d, b, 2000, 2500, none);
        CHECK(h.packets == 500 - net::SoundDecoder::kProof && h.wrong == 0 && d.channels() == 8 && d.why().empty());
    }
    {   // Full scale does not turn over when it is rounded.
        net::SoundDecoder d(1);
        d.expect(net::SoundFormat{1, 24, 0}, true);
        const std::vector<std::int32_t> s{2147483647, -2147483647 - 1, -1, 0};
        for (const int bits : {24, 16}) {
            d.expect(net::SoundFormat{1, bits, 0}, true);
            const auto p = d.take(0, 0, 0, net::pack_sound(s, bits));
            CHECK(p && p->samples[0] > 0.9999 && p->samples[1] == -1 && p->samples[2] == 0 && p->samples[3] == 0);
        }
    }
    {   // An input for 16 channels on a sender of 8, then of 16: it follows, with a break.
        auto wire = std::make_shared<net::SimWire>();
        auto route = std::make_shared<net::Route>();
        profile::InputFormat f;
        f.width = f.height = 16;
        f.fps_num = 60000;
        f.fps_den = 1001;
        f.audio_channels = 16;
        net::NetSource in(std::make_unique<net::WirePort>(wire, f, nullptr, route));
        const std::atomic<bool> quit{false};
        const auto send = [&](const Sender& s, const net::Address& to) {
            for (std::int64_t k = 0; k < 400; ++k) {
                net::SimWire::Item i;
                i.seq = s.seq(k);
                i.rtp = s.rtp(k);
                i.arrival_tai_ns = 1001LL * 1790000 * 1000000000 + k * s.per_packet * 1000000 / 48;
                i.channels = s.is.channels;
                i.sound = s.payload(k);
                i.to = std::make_shared<const net::Address>(to);
                wire->send(std::move(i), false, quit);
            }
        };
        std::vector<int> channels;
        const auto drain = [&](long long want) {
            while (want > 0) {
                const auto u = in.next();
                if (u.format) channels.push_back(u.format->audio_channels);
                if (u.kind != source::Unit::Kind::Audio) continue;
                CHECK(u.channels == channels.back());
                want -= static_cast<long long>(u.audio.size()) / u.channels / 6;
            }
        };
        const net::Address one{"233.252.0.2", 5004, ""}, two{"233.252.0.3", 5004, ""};
        const Sender eight{{8, 24, 0.125}, 6}, sixteen{{16, 24, 0.125}, 6};
        route->set(net::Essence::Audio, {one, std::nullopt}, eight.is);
        send(eight, one);
        drain(300);
        CHECK(in.format().audio_channels == 8);
        route->set(net::Essence::Audio, {two, std::nullopt}, sixteen.is);
        send(sixteen, two);
        drain(300);
        CHECK(in.format().audio_channels == 16 && channels == (std::vector<int>{8, 16}) && in.sound_refused().empty());
    }
    std::printf("net sound: %s\n", failures ? "FAIL" : "all checks passed");
    return failures ? 1 : 0;
}
