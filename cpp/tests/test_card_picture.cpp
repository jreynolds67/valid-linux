// Pictures put together from ST 2110-20 packets (net/card_picture.hpp).
//
// "made": pictures packed here, every way that the plant's senders and others
// pack, are bit for bit what the simulated network hands on; what is lost,
// late, doubled or packed another way never gives a picture called whole.
// "recorded <folder>": the plant's own recordings (*.pcap). Skipped without them.
#include "card_packets.hpp"

#include "valid/net/card_picture.hpp"
#include "valid/playout/output.hpp"
#include "valid/playout/v210.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <tuple>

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

using Packets = std::vector<std::vector<std::uint8_t>>;

gen::Frame noise(int w, int h, unsigned seed) {
    gen::Frame f(w, h);
    std::minstd_rand r(seed);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            f.Y(x, y) = static_cast<std::uint16_t>(r() % 1024);
            if (x % 2 == 0) f.Cb(x / 2, y) = static_cast<std::uint16_t>(r() % 1024), f.Cr(x / 2, y) = static_cast<std::uint16_t>(r() % 1024);
        }
    return f;
}

// What the simulated network would hand on of this picture.
bool same(const net::Picture& p, const gen::Frame& f, int field) {
    const long rb = playout::v210_row_bytes(f.width);
    std::vector<std::uint8_t> v(static_cast<std::size_t>(rb) * static_cast<std::size_t>(f.height)), luma(static_cast<std::size_t>(f.width) * static_cast<std::size_t>(f.height));
    std::vector<std::uint8_t> cb(luma.size() / 4), cr(luma.size() / 4);
    playout::pack_rows(f, 0, f.height, v.data(), rb);
    playout::unpack_luma8(v.data(), rb, f.width, f.height, luma.data(), field);
    playout::unpack_chroma420_8(v.data(), rb, f.width, f.height, cb.data(), cr.data(), field);
    if (p.frame.width != f.width || p.frame.height != f.height || p.field != field || !p.complete) return false;
    for (int y = 0; y < f.height; ++y)
        if (std::memcmp(p.frame.data + y * p.frame.stride, luma.data() + static_cast<std::ptrdiff_t>(y) * f.width, static_cast<std::size_t>(f.width)) != 0) return false;
    return p.frame.has_color() && std::memcmp(p.frame.cb, cb.data(), cb.size()) == 0 && std::memcmp(p.frame.cr, cr.data(), cr.size()) == 0;
}

std::vector<net::PictureDecoder::Done> feed(net::PictureDecoder& d, const Packets& p, std::int64_t at = 0) {
    std::vector<net::PictureDecoder::Done> out;
    for (const auto& x : p)
        if (auto q = d.take(x, at++)) out.push_back(std::move(q));
    return out;
}

void ways() {
    for (const auto& [w, h] : {std::pair{1920, 1080}, {1280, 720}})
        for (const int bytes : {1200, 1260, 1320, 1350})
            for (const bool lines : {false, true})
                for (const bool fields : {false, true}) {
                    if (fields && h != 1080) continue;
                    net::PictureDecoder d;
                    net::PictureView v;
                    d.want_color(true);
                    std::uint32_t seq = 0x1fff0;   // the number's low half wraps in the first picture
                    int good = 0;
                    for (unsigned n = 0; n < 3; ++n) {
                        const auto f = noise(w, h, n + 1);
                        for (int field = fields ? 0 : -1; field < (fields ? 2 : 0); ++field) {
                            const std::uint32_t first = seq, rtp = 0xfffff000u + n * 1502 + static_cast<unsigned>(std::max(field, 0)) * 751;
                            const auto got = feed(d, card_packets::of(f, rtp, seq, {bytes, lines, field}), 1000 * n);
                            CHECK(got.size() == 1);
                            if (got.size() != 1) continue;
                            CHECK(got[0]->rtp == rtp && got[0]->seq == first && got[0]->first_stamp == 1000 * n);
                            good += same(v.view(*got[0]), f, field);
                        }
                    }
                    if (good != (fields ? 6 : 3)) std::printf("%dx%d, %d bytes, lines %d, fields %d: %d good, %s\n", w, h, bytes, lines, fields, good, d.why().c_str());
                    CHECK(good == (fields ? 6 : 3));
                    CHECK(d.why().empty());
                }
}

void faults() {
    const auto f = noise(1920, 1080, 7);
    net::PictureView v;
    const auto pictures = [&](int n) {
        std::vector<Packets> out;
        std::uint32_t seq = 65000;
        for (int i = 0; i < n; ++i) out.push_back(card_packets::of(f, 1000 + static_cast<unsigned>(i) * 1502, seq));
        return out;
    };
    // Joined in the middle of a picture: that one is not whole, the next is.
    {
        net::PictureDecoder d;
        auto p = pictures(3);
        p[0].erase(p[0].begin(), p[0].begin() + 100);
        CHECK(!feed(d, p[0]).at(0)->complete);
        CHECK(feed(d, p[1]).at(0)->complete);
        // A packet lost: at the start, inside, and the one with the marker.
        for (const std::size_t gone : {std::size_t{0}, std::size_t{1}, std::size_t{2000}, p[0].size() + 99}) {
            net::PictureDecoder e;
            auto q = pictures(3);
            const auto first = q[1][0];
            q[1].erase(q[1].begin() + static_cast<std::ptrdiff_t>(gone));
            CHECK(feed(e, q[0]).at(0)->complete);
            auto got = feed(e, q[1]);
            for (auto& x : feed(e, q[2])) got.push_back(std::move(x));
            CHECK(got.size() == 2);
            if (got.size() != 2) continue;
            CHECK(!got[0]->complete && got[0]->rtp == 2502 && got[0]->width == 1920 && got[0]->rows == 1080);
            CHECK(got[0]->seq == 65000 + 4320u);
            CHECK(got[1]->complete && got[1]->rtp == 4004);
        }
    }
    // A whole picture lost.
    {
        net::PictureDecoder d;
        const auto p = pictures(3);
        CHECK(feed(d, p[0]).at(0)->complete);
        const auto got = feed(d, p[2]);
        CHECK(got.size() == 1 && got[0]->complete && got[0]->rtp == 4004);
    }
    // Overtaken packets, also across the end of a picture, and second copies.
    {
        net::PictureDecoder d;
        const auto p = pictures(4);
        Packets all;
        for (const auto& x : p) all.insert(all.end(), x.begin(), x.end());
        std::minstd_rand r(3);
        Packets mixed;
        for (std::size_t i = 0; i < all.size(); i += 16) {
            Packets block(all.begin() + static_cast<std::ptrdiff_t>(i), all.begin() + static_cast<std::ptrdiff_t>(std::min(i + 16, all.size())));
            if (i > 0) std::shuffle(block.begin(), block.end(), r);   // the very first picture's start has nothing to go by
            for (auto& b : block) {
                mixed.push_back(b);
                if (r() % 10 == 0) mixed.push_back(b);
            }
        }
        d.want_color(true);
        const auto got = feed(d, mixed);
        CHECK(got.size() == 4);
        for (std::size_t i = 0; i < got.size(); ++i) {
            CHECK(got[i]->complete && got[i]->rtp == 1000 + i * 1502);
            CHECK(same(v.view(*got[i]), f, -1));
        }
    }
    // Not 10-bit 4:2:2: never whole, and said so.
    {
        net::PictureDecoder d;
        for (int i = 0; i < 12; ++i) {
            auto p = pictures(1)[0];
            for (auto& x : p) {
                for (std::size_t b = 4; b < 8; ++b) x[b] = static_cast<std::uint8_t>(static_cast<unsigned>(1000 + i * 1502) >> (8 * (7 - b)));
                x[14] = 3;   // 800 of the 1200 bytes are told of: 320 pixels every 480
                x[15] = 32;
            }
            for (const auto& g : feed(d, p)) CHECK(!g->complete);
        }
        CHECK(!d.why().empty());
    }
    // Larger than what is taken.
    {
        net::PictureDecoder d;
        const gen::Frame big(3840, 2160);
        std::uint32_t seq = 5;
        for (unsigned i = 0; i < 9; ++i)
            for (const auto& g : feed(d, card_packets::of(big, i * 1502, seq))) CHECK(!g->complete);
        CHECK(d.why().find("larger") != std::string::npos);
    }
    // Rubbish.
    {
        net::PictureDecoder d;
        std::minstd_rand r(9);
        auto p = pictures(2);
        for (int i = 0; i < 200000; ++i) {
            auto x = p[0][r() % p[0].size()];
            for (int k = 0; k < 4; ++k) x[r() % 40] = static_cast<std::uint8_t>(r());
            x.resize(r() % 3 == 0 ? r() % 60 : x.size());
            (void)d.take(x, i);
        }
        CHECK(feed(d, p[1]).back()->complete);
    }
}

// One recording: what each stream in it gives.
void recorded(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::vector<std::uint8_t> all((std::istreambuf_iterator<char>(in)), {});
    if (all.size() < 24) return;
    std::uint32_t magic = 0;
    std::memcpy(&magic, all.data(), 4);
    if (magic != 0xa1b2c3d4 && magic != 0xa1b23c4d) { std::printf("%s: not read\n", file.filename().string().c_str()); return; }
    struct Stream { net::PictureDecoder d; std::size_t largest = 0; int whole = 0, broken = 0, w = 0, h = 0, packets = 0; int fields[3] = {}; std::uint32_t last = 0; std::map<std::uint32_t, int> steps; };
    std::map<std::tuple<std::uint32_t, std::uint32_t, unsigned>, Stream> streams;
    for (std::size_t at = 24; at + 16 <= all.size();) {
        std::uint32_t head[4];
        std::memcpy(head, &all[at], 16);
        at += 16;
        if (at + head[2] > all.size()) break;
        const std::uint8_t* e = &all[at];
        const std::size_t n = head[2];
        at += n;
        std::size_t ip = 14;
        if (n > 18 && e[12] == 0x81 && e[13] == 0) ip = 18;
        if (n < ip + 28 || e[ip - 2] != 8 || e[ip - 1] != 0 || e[ip + 9] != 17) continue;
        const std::size_t udp = ip + 4u * (e[ip] & 15u);
        if (n < udp + 8) continue;
        std::uint32_t to = 0;
        std::memcpy(&to, &e[ip + 16], 4);
        const auto packet = std::span(e + udp + 8, n - udp - 8);
        const auto h = net::read_rtp(packet);
        if (!h) continue;
        auto& s = streams[{to, h->ssrc, e[udp + 2] * 256u + e[udp + 3]}];
        ++s.packets;
        s.largest = std::max(s.largest, packet.size());
        if (const auto p = s.d.take(packet, head[0] * 1000000000LL + head[1])) {
            ++(p->complete ? s.whole : s.broken);
            if (!p->complete) continue;
            s.w = p->width;
            s.h = p->rows;
            ++s.fields[p->field + 1];
            if (s.whole > 1) ++s.steps[p->rtp - s.last];
            s.last = p->rtp;
        }
    }
    int whole = 0;
    for (auto& [key, s] : streams) {
        if (s.largest < 1000) continue;    // sound and ancillary data are smaller
        std::printf("%-22s %dx%d: %d whole (progressive %d, upper %d, lower %d), %d broken, steps", file.filename().string().c_str(), s.w, s.h, s.whole, s.fields[0], s.fields[1], s.fields[2], s.broken);
        for (const auto& [step, times] : s.steps) std::printf(" %u x%d", step, times);
        std::printf("%s%s\n", s.d.why().empty() ? "" : "; ", s.d.why().c_str());
        whole += s.whole;
        // Cut off at its start; that the end is, is not told of.
        CHECK(s.broken <= 1);
        CHECK(s.d.why().empty());
        CHECK(s.fields[0] == 0 || s.fields[1] + s.fields[2] == 0);
    }
    CHECK(whole > 0);
}

}  // namespace

int main(int argc, char** argv) {
    const std::string which = argc > 1 ? argv[1] : "made";
    if (which == "recorded") {
        int files = 0;
        if (argc > 2 && std::filesystem::is_directory(argv[2]))
            for (const auto& e : std::filesystem::directory_iterator(argv[2]))
                if (e.path().extension() == ".pcap" && e.file_size() > 10000000) { recorded(e.path()); ++files; }
        if (files == 0) { std::printf("skipped: no recordings\n"); return 77; }
    } else {
        ways();
        faults();
    }
    if (failures == 0) std::printf("all good\n");
    return failures != 0;
}
