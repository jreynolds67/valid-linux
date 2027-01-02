// VALID's output, inputs and clock through the network card's code and library
// (net/card.hpp), between two network ports of Linux that are joined by a cable
// of software (tests/card_cable.sh makes them, and the huge pages).
//
//   test_card <profiles dir> loop FORMAT [GPM] | timecode FORMAT | connect FORMAT | readings FORMAT | master |
//             program <valid>
//
//  loop      every picture and sample that is sent comes in as it was made, at
//            its own time, over both paths at once (one each way).
//  timecode  what is on the wire, read by plain sockets: addresses, payload types,
//            timestamps, and the timecode's packets to the byte.
//  connect   streams are switched on, moved and off while the output runs: the others
//            do not notice, and what an input is connected to is whole.
//  readings  the reader reads through output, card and input what was generated.
//  master    the grandmaster falls silent: the clock goes to the next best, the
//            output starts anew when that one's time is another, and readings are
//            right before and after.
//  program   `valid run` with all of it, set up by its configuration and its page.
//
// What this cannot show: such ports have no clock and time nothing. Arrival times,
// PTP to the nanosecond and the spacing of packets are the card's own.
#include "sim_grandmaster.hpp"
#include "sim_loop.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/ingest.hpp"
#include "valid/live.hpp"
#include "valid/net/anc.hpp"
#include "valid/net/card.hpp"
#include "valid/net/card_picture.hpp"
#include "valid/playout/v210.hpp"
#include "valid/nmos/http.hpp"
#include "valid/profile.hpp"
#include "valid/utc.hpp"

#include <sys/wait.h>

#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace valid;
using namespace std::chrono_literals;

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

namespace {

constexpr const char* kA = "valid0", *kB = "valid1", *kIpA = "10.77.0.1", *kIpB = "10.77.0.2";
const double t0 = static_cast<double>(utc::system_ns());
// Whether pictures leave in time is for a card to show: a virtual machine that stands still
// for some ms makes a few late. They are counted, and what arrives has to be right all the same.
// Standing still also loses packets here: such a port holds 512 of them, 5 ms of 720p59.94.
constexpr int kStalls = 3;   // pictures that may be lost so
bool in_time(long long late, long long displayed) { return late * 5 <= displayed; }
double since() { return (static_cast<double>(utc::system_ns()) - t0) * 1e-9; }

double l24(std::int32_t s) { return static_cast<double>(std::min((static_cast<std::int64_t>(s) + 128) >> 8, std::int64_t{8388607})) / 8388608.0; }

struct Rig {
    std::unique_ptr<SimGrandmaster> master, spare;
    std::shared_ptr<net::Card> card;
    std::unique_ptr<ptp::Follower> clock;
    net::Settings settings;

    explicit Rig(const char* packing = "BPM", std::int64_t spare_ahead_ns = -1, double lock_ns = 1e6) {
        SimGrandmaster::Options m;
        m.interface = kB;
        m.ip = kIpB;
        m.from_ns = SimGrandmaster::mono();
        m.epoch_tai_ns = utc::system_ns() + utc::kTaiMinusUtcNs;
        master = std::make_unique<SimGrandmaster>(m);
        if (spare_ahead_ns >= 0) {
            m.id.back() = 2;
            m.priority2 = 200;
            m.ahead_ns = spare_ahead_ns;
            spare = std::make_unique<SimGrandmaster>(m);
        }
        settings.packing = packing;
        settings.interfaces = {{std::string("dpdk_af_packet:") + kA, kIpA, "255.255.255.0", "", ""}, {std::string("dpdk_af_packet:") + kB, kIpB, "255.255.255.0", "", ""}};
        net::CardOptions o;
        if (const char* l = std::getenv("VALID_CARD_LOG")) o.log = l;
        if (std::thread::hardware_concurrency() >= 4) o.cores = {0, 1, 2};
        o.outlier_us = 1000;   // the stamps are Linux's, some of them late by a ms
        o.restart_us = 3000;
        card = net::Card::open(settings, o, 2, [](const std::string& s) { std::printf("%7.3f  %s\n", since(), s.c_str()); std::fflush(stdout); });
        ptp::Settings ps;
        ps.lock_ns = lock_ns;
        clock = std::make_unique<ptp::Follower>(card->clock(), ps);
        clock->start();
        card->follower(clock.get());
        for (int i = 0; i < 200 && !clock->state().locked; ++i) std::this_thread::sleep_for(50ms);
        const auto s = clock->state();
        std::printf("%7.3f  %s; clock %s %s\n", since(), card->describe().c_str(), s.locked ? "locked to" : "NOT LOCKED:", s.locked ? s.facts.grandmaster.c_str() : s.why.c_str());
        CHECK(s.locked);
        CHECK(card->cores() > 0);
    }
};

std::shared_ptr<net::Route> route(bool red, bool blue, int channels = 16) {
    auto r = std::make_shared<net::Route>();
    for (std::size_t e = 0; e < net::kEssences; ++e) {
        net::Stream s;
        const auto last = std::to_string(e + 1);
        if (red) s[0] = net::Address{"239.77.0." + last, 5004, ""};
        if (blue) s[1] = net::Address{"239.77.1." + last, 5004, ""};
        r->set(static_cast<net::Essence>(e), s, e == 1 ? std::optional(net::SoundFormat{channels, 24, 0.125}) : std::nullopt);
    }
    return r;
}

// What is sent on red leaves by the first port and comes in by the second, blue the other way.
std::shared_ptr<net::Route> across(bool red, bool blue) {
    auto r = std::make_shared<net::Route>();
    for (std::size_t e = 0; e < 2; ++e) {
        net::Stream s;
        const auto last = std::to_string(e + 1);
        if (red) s[1] = net::Address{"239.77.0." + last, 5004, kIpA};
        if (blue) s[0] = net::Address{"239.77.1." + last, 5004, ""};
        r->set(static_cast<net::Essence>(e), s, e == 1 ? std::optional(net::SoundFormat{16, 24, 0.125}) : std::nullopt);
    }
    return r;
}

// Feeds an output by hand, half a second ahead.
struct Feeder {
    // A few pictures again and again: making each takes too long here.
    static constexpr std::size_t kPictures = 31;
    gen::Generator gen;
    std::vector<gen::Frame> frames;
    std::unique_ptr<playout::Output> out;
    std::mutex m;
    std::map<std::int64_t, std::uint32_t> rtp;
    std::map<std::int64_t, timecode::Timecode> tcs;
    int displayed = 0, late = 0, dropped = 0;
    std::atomic<bool> quit{false};
    std::string error;
    std::thread thread;

    Feeder(const gen::GeneratorConfig& g, std::unique_ptr<playout::Output> o, bool timecode = false) : gen(g), out(std::move(o)) {
        for (std::size_t i = 0; i < kPictures; ++i) frames.push_back(gen.video_frame(static_cast<std::int64_t>(i) * 5));
        const auto mode = playout::find_mode(g.format.name);
        out->on_completion([this](std::int64_t k, playout::Completion c, std::optional<std::uint32_t> r) {
            std::lock_guard<std::mutex> lk(m);
            if (r) rtp[k] = *r;
            displayed += c == playout::Completion::Displayed;
            late += c == playout::Completion::Late;
            dropped += c == playout::Completion::Dropped;
        });
        out->enable(mode, gen::kChannels);
        out->send_timecode(timecode);
        with_timecode = timecode;
    }
    bool with_timecode = false;
    void go() {
        const auto mode = playout::find_mode(gen.config().format.name);
        const bool timecode = with_timecode;
        thread = std::thread([this, mode, timecode] {
            const long rb = playout::v210_row_bytes(mode.width);
            std::vector<std::uint8_t> v210(static_cast<std::size_t>(rb) * mode.height);
            std::vector<std::int32_t> pcm;
            const int ahead = static_cast<int>(mode.fps() / 2);
            timecode::Timecode tc{};
            try {
                for (std::int64_t k = 0; !quit; ++k) {
                    if (k == ahead) out->start(0);
                    while (!quit && k >= ahead) {
                        {
                            std::lock_guard<std::mutex> lk(m);
                            if (displayed + late + dropped > k - ahead) break;
                        }
                        std::this_thread::sleep_for(1ms);
                    }
                    const auto s0 = gen.samples_before_frame(k), s1 = gen.samples_before_frame(k + 1);
                    pcm.resize(static_cast<std::size_t>(s1 - s0) * gen::kChannels);
                    gen.audio_s32(s0, s1 - s0, pcm.data());
                    out->schedule_audio(pcm.data(), static_cast<long>(s1 - s0), s0);
                    playout::pack_rows(picture(k), 0, mode.height, v210.data(), rb);
                    tc.hours = 1; tc.minutes = 2; tc.seconds = static_cast<int>(k / 30 % 60); tc.frames = static_cast<int>(k % 30); tc.nominal = 30;
                    if (timecode && k % 7) {
                        std::lock_guard<std::mutex> lk(m);
                        tcs[k] = tc;
                    }
                    out->schedule_frame(v210.data(), rb, k, timecode && k % 7 ? &tc : nullptr);
                }
            } catch (const std::exception& e) { error = e.what(); }
        });
    }
    ~Feeder() { stop(); }
    void stop() {
        quit = true;
        if (thread.joinable()) thread.join();
        out->stop();
        out->on_completion(nullptr);
    }
    // Where picture 0 is on the time line of an input that has just given t_s: whole
    // seconds of TAI are its zero, and what it gives is less than one old.
    double zero(double t_s) {
        const double tai = static_cast<double>((utc::system_ns() + utc::kTaiMinusUtcNs) / 1000) * 1e-6;
        const auto from = static_cast<std::int64_t>(std::floor(tai - t_s));
        for (int i = 0; i < 100; ++i, std::this_thread::sleep_for(10ms)) {
            std::lock_guard<std::mutex> lk(m);
            if (!rtp.count(0)) continue;
            return static_cast<double>(static_cast<std::int32_t>(rtp[0] - static_cast<std::uint32_t>(from * 90000))) / 90000;
        }
        return NAN;
    }
    const gen::Frame& picture(std::int64_t k) const { return frames[static_cast<std::size_t>(k) % kPictures]; }
};

std::unique_ptr<net::NetSource> listen(Rig& rig, const gen::VideoFormat& f, std::shared_ptr<const net::Route> r, const std::atomic<bool>* stop = nullptr) {
    return std::make_unique<net::NetSource>(rig.card->input(input_format(f), stop, std::move(r)));
}

void loop(const char* format, const char* packing) {
    Rig rig(packing);
    gen::GeneratorConfig g;
    g.format = gen::find_format(format);
    g.show_qr = false;
    auto in = listen(rig, g.format, across(true, true));
    std::atomic<bool> stop{false};
    auto second = listen(rig, g.format, across(true, false), &stop);   // shares red's streams with the first
    long long second_pictures = 0;
    std::thread other([&] {
        for (;;) {
            const auto u = second->next();
            if (u.kind == source::Unit::Kind::End) return;
            second_pictures += u.kind == source::Unit::Kind::Frame;
        }
    });
    Feeder feed(g, rig.card->output(route(true, true), std::make_shared<net::SendFormat>(rig.settings)));
    const int W = g.format.width, H = g.format.height, fields = g.format.fields();
    const long rb = playout::v210_row_bytes(W);
    std::vector<std::uint8_t> v210(static_cast<std::size_t>(rb) * H), luma(static_cast<std::size_t>(W) * H);
    std::vector<std::int32_t> pcm;
    gen::Generator ears(g);
    const double T = static_cast<double>(g.format.fps_den) / (g.format.fps_num * fields);
    long long pictures = 0, wrong = 0, samples = 0, wrong_sound = 0, breaks = 0;
    double base = NAN, worst_t = 0;
    const long long wanted = std::llround(8 / T);
    // What each should look like. Made now: later the input would have to wait for it.
    std::vector<std::vector<std::uint8_t>> made;
    for (std::size_t i = 0; i < Feeder::kPictures; ++i)
        for (int f = 0; f < fields; ++f) {
            playout::pack_rows(feed.picture(static_cast<std::int64_t>(i)), 0, H, v210.data(), rb);
            playout::unpack_luma8(v210.data(), rb, W, H, luma.data(), g.format.interlaced ? f : -1);
            made.push_back(luma);
        }
    feed.go();
    while (pictures < wanted && since() < 60) {
        const auto u = in->next();
        if (u.kind == source::Unit::Kind::Frame) {
            if (std::isnan(base)) base = feed.zero(u.t_s);
            const auto n = std::llround((u.t_s - base) / T);
            // The stamps are whole ticks, a picture of 59.94 Hz is half of one more. If picture 0
            // missed packets (below), the first that comes can be half a tick early: the
            // receiver knows its true place from the next one on.
            const double off = std::abs(u.t_s - base - static_cast<double>(n) * T);
            if (pictures == 0 && n > 0) CHECK(off < 0.5 / 90000 + 1e-8);
            else worst_t = std::max(worst_t, off);
            const auto k = n / fields;
            const int lower = static_cast<int>(n % fields);
            const auto& want = made[static_cast<std::size_t>(k) % Feeder::kPictures * static_cast<std::size_t>(fields) + static_cast<std::size_t>(lower)];
            bool same = u.frame.width == W && u.frame.height == H;
            for (int y = 0; same && y < H; ++y) same = std::equal(u.frame.data + y * u.frame.stride, u.frame.data + y * u.frame.stride + W, want.data() + static_cast<std::ptrdiff_t>(y) * W);
            wrong += !same;
            ++pictures;
        } else if (u.kind == source::Unit::Kind::Audio) {
            if (std::isnan(base)) continue;
            const auto n = static_cast<long long>(u.audio.size()) / u.channels;
            const double at = (u.t_s - base) * 48000;
            const auto s = std::llround(at);
            worst_t = std::max(worst_t, std::abs(at - static_cast<double>(s)) / 48000);
            CHECK(u.channels == 16);
            if (s < 0) continue;
            pcm.resize(static_cast<std::size_t>(n) * gen::kChannels);
            ears.audio_s32(s, n, pcm.data());
            for (std::size_t i = 0; i < pcm.size(); ++i) wrong_sound += u.audio[i] != l24(pcm[i]);
            samples += n;
        } else {
            ++breaks;
            std::printf("%7.3f  input: %s\n", since(), u.text.c_str());
            if (u.kind == source::Unit::Kind::End) break;
        }
    }
    const auto c = in->counts();
    const auto paths = in->paths().value();
    const auto grid = in->transport();
    stop = true;
    other.join();
    feed.stop();
    std::printf("%s %s: %lld pictures, %lld wrong, %lld incomplete; %lld samples, %lld wrong; %lld of %lld packets lost; %lld breaks; times within %.6f us\n", format, packing, pictures, wrong,
                c.incomplete, samples, wrong_sound, c.lost, c.packets, breaks, worst_t * 1e6);
    for (std::size_t p = 0; p < 2; ++p) std::printf("  path %zu: %lld came, %lld lost%s\n", p, paths[p].packets, paths[p].lost, paths[p].foreign ? ", ANOTHER SENDER" : "");
    std::printf("  sent: %d displayed, %d late, %d dropped, \"%s\"; second input: %lld pictures; stamps by %s; pictures against the grid %+.1f us (%s)\n", feed.displayed, feed.late, feed.dropped,
                feed.error.c_str(), second_pictures, in->stamps() == net::Stamps::Software ? "software" : "?", grid.offset_us, grid.why.c_str());
    CHECK(pictures == wanted && wrong == 0 && wrong_sound == 0 && c.incomplete <= 2 * fields + kStalls && c.lost == 0 && breaks <= 1 && worst_t < 1e-8);
    CHECK(samples > 48000 * 7);
    // The first picture may miss packets here: Linux gives such a port's packets to one
    // of several queues, by their address, and to the next one, which the library reads,
    // only once that is full (PACKET_FANOUT). A card's rules put them there from the start.
    CHECK(!paths[0].foreign && !paths[1].foreign && paths[0].packets > 1000 && paths[1].packets > 1000);
    CHECK(feed.dropped == 0 && in_time(feed.late, feed.displayed) && feed.error.empty());
    CHECK(second_pictures > wanted * 9 / 10);
    CHECK(in->stamps() == net::Stamps::Software);   // such a port has no others, and that is said
}

// The RTP packets sent to an address, as any program on the network sees them.
class Tap {
public:
    Tap(const std::string& group, int port) : s_(socket(AF_INET, SOCK_DGRAM, 0)) {
        const int one = 1, size = 32 << 20;
        setsockopt(s_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        setsockopt(s_, SOL_SOCKET, SO_RCVBUFFORCE, &size, sizeof size);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<std::uint16_t>(port));
        inet_pton(AF_INET, group.c_str(), &a.sin_addr);
        CHECK(bind(s_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
        ip_mreqn m{};
        m.imr_multiaddr = a.sin_addr;
        m.imr_ifindex = static_cast<int>(if_nametoindex(kB));
        CHECK(setsockopt(s_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) == 0);
        timeval t{0, 200000};
        setsockopt(s_, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
        thread_ = std::thread([this] {
            std::array<std::uint8_t, 2000> b;
            while (!quit_) {
                const auto n = recv(s_, b.data(), b.size(), 0);
                if (n > 0) got.emplace_back(b.begin(), b.begin() + n);
            }
        });
    }
    void stop() {
        quit_ = true;
        thread_.join();
        close(s_);
    }
    std::vector<std::vector<std::uint8_t>> got;

private:
    int s_;
    std::atomic<bool> quit_{false};
    std::thread thread_;
};

void timecode_(const char* format) {
    Rig rig;
    rig.settings.payload_types = {101, 102, 103};
    gen::GeneratorConfig g;
    g.format = gen::find_format(format);
    Tap pictures("239.77.0.1", 5004), sound("239.77.0.2", 5004), anc("239.77.0.3", 5004);
    Feeder feed(g, rig.card->output(route(true, false), std::make_shared<net::SendFormat>(rig.settings)), true);
    feed.go();
    std::this_thread::sleep_for(4s);
    feed.stop();
    for (auto* t : {&pictures, &sound, &anc}) t->stop();
    const int fields = g.format.fields();
    // Pictures: each one's timestamp once, as the output said it. Number after number.
    std::map<std::uint32_t, int> stamps;
    long long gaps = 0, other = 0, sizes = 0;
    std::optional<std::uint16_t> last;
    for (const auto& p : pictures.got) {
        const auto r = net::read_rtp(p);
        other += !r || r->payload_type != 101;
        if (!r) continue;
        gaps += last && r->seq != static_cast<std::uint16_t>(*last + 1);
        last = r->seq;
        ++stamps[r->rtp];
        sizes = std::max(sizes, static_cast<long long>(r->payload.size()));
    }
    long long unknown = 0;
    std::map<std::uint32_t, std::pair<std::int64_t, int>> field_of;
    for (const auto& [k, rtp] : feed.rtp) {
        field_of[rtp] = {k, fields == 1 ? -1 : 0};
        if (fields == 2) field_of[rtp + 1501] = {k, 1}, field_of[rtp + 1502] = {k, 1};
    }
    for (const auto& s : stamps) unknown += !field_of.count(s.first);
    std::printf("%s: %zu picture packets, %zu timestamps, %lld not of a picture sent, %lld gaps, %lld of another type, largest %lld\n", format, pictures.got.size(), stamps.size(), unknown, gaps, other, sizes);
    CHECK(stamps.size() > 100 && unknown <= 4 * fields && gaps == 0 && other == 0);   // the last ones may still have been leaving
    // Sound: 6 samples a packet, on from the picture's own moment.
    long long bad = 0;
    std::optional<net::RtpHeader> before;
    for (const auto& p : sound.got) {
        const auto r = net::read_rtp(p);
        bad += !r || r->payload_type != 102 || r->payload.size() != 6 * 16 * 3;
        if (before && r) bad += r->rtp != before->rtp + 6 || r->seq != static_cast<std::uint16_t>(before->seq + 1);
        before = r;
    }
    std::printf("  %zu sound packets, %lld wrong", sound.got.size(), bad);
    CHECK(sound.got.size() > 20000 && bad == 0);
    if (!sound.got.empty() && feed.rtp.count(0)) {
        // Sample 0 and picture 0 are the same moment: 48 kHz * 15 = 90 kHz * 8, modulo what 32 bits hold.
        const auto s0 = net::read_rtp(sound.got.front())->rtp;
        const auto now = (utc::system_ns() + utc::kTaiMinusUtcNs) / 1000000000 * 48000;
        const auto whole = now + static_cast<std::int32_t>(s0 - static_cast<std::uint32_t>(now));
        std::printf("; sample 0 and picture 0 %s", static_cast<std::uint32_t>(whole * 15 / 8) == feed.rtp[0] && whole % 8 == 0 ? "together" : "APART");
        CHECK(static_cast<std::uint32_t>(whole * 15 / 8) == feed.rtp[0] && whole % 8 == 0);
    }
    // Timecode: a packet a field, to the byte what the simulated network carries.
    long long same = 0, differ = 0, empty = 0;
    for (const auto& p : anc.got) {
        const auto r = net::read_rtp(p);
        const auto at = r ? field_of.find(r->rtp) : field_of.end();
        if (!r || at == field_of.end()) continue;
        const auto [k, field] = at->second;
        const auto tc = feed.tcs.find(k);
        const auto want = net::anc_payload(tc == feed.tcs.end() ? nullptr : &tc->second, field, 0);
        const bool good = r->marker && r->payload_type == 103 && r->payload.size() == want.size() && std::equal(want.begin() + 2, want.end(), r->payload.begin() + 2);
        if (!good && !differ) {
            std::printf("\n  picture %lld field %d is sent as", static_cast<long long>(k), field);
            for (const auto b : r->payload) std::printf(" %02x", b);
            std::printf("\n  and should be        ");
            for (const auto b : want) std::printf(" %02x", b);
        }
        ++(good ? same : differ);
        empty += tc == feed.tcs.end();
    }
    std::printf("\n  %lld timecode packets as they should be (%lld with none), %lld not\n", same, empty, differ);
    CHECK(same > 90 && differ == 0 && empty > 5);
    std::printf("  sent: %d displayed, %d late, %d dropped\n", feed.displayed, feed.late, feed.dropped);
    CHECK(feed.error.empty() && feed.dropped == 0);
}

struct Read {
    int locked = 0;
    double lo = 1e9, hi = -1e9;
    std::vector<std::string> events;
};
// As the program does it: the analysis works in bursts, longer than an input can
// wait, so what comes in is queued on a thread of its own.
class Reader {
public:
    Reader(const std::string& dir, source::Source& src) : an_(config(dir, src)), capture_(src, std::size_t{2} << 30, {}, true) {}
    Read read(double seconds) {
        Read r;
        for (const double until = since() + seconds; since() < until;) {
            if (!capture_.pop_for(0.1, o_)) continue;
            const auto u = o_.view();
            if (u.kind == source::Unit::Kind::End) break;
            if (u.kind == source::Unit::Kind::Frame) an_.push_frame(u.frame, u.t_s);
            else if (u.kind == source::Unit::Kind::Audio) an_.push_audio(u.audio, u.channels, u.t_s);
            else {
                an_.discontinuity(u.text, u.t_s);
                r.events.push_back(u.text);
                std::printf("%7.3f  input: %s\n", since(), u.text.c_str());
            }
            an_.take_events();
            for (const auto& m : an_.take_measurements()) {
                if (m.status != analysis::Status::Locked) continue;
                ++r.locked;
                r.lo = std::min(r.lo, m.delta_ms);
                r.hi = std::max(r.hi, m.delta_ms);
            }
            capture_.recycle(std::move(o_));
        }
        return r;
    }

private:
    static live::Config config(const std::string& dir, source::Source& src) {
        live::Config c;
        c.format = src.format();
        c.profile = profile::load(dir + "/valid8_720p5994.json");
        c.audio_tolerance_s = 0.5 / 48000;
        return c;
    }
    live::Analyzer an_;
    ingest::Ingest capture_;
    ingest::OwnedUnit o_;
};

std::unique_ptr<playout::GeneratorOutput> generator(Rig& rig, const gen::GeneratorConfig& g, std::shared_ptr<net::Route> to) {
    playout::PlayoutOptions o;
    o.name = "network card";
    o.open = [&rig, to] { return rig.card->output(to, std::make_shared<net::SendFormat>(rig.settings)); };
    return std::make_unique<playout::GeneratorOutput>(g, o);
}

// What the reader makes of the same signal without a network.
Read direct(const std::string& dir, const gen::GeneratorConfig& g) {
    gen::LoopbackOptions o;
    o.realtime = false;
    o.max_frames = 2000;
    gen::LoopbackSource src(g, o);
    const Read r = Reader(dir, src).read(60);
    std::printf("directly: %d LOCKED readings, %.4f to %.4f ms\n", r.locked, r.lo, r.hi);
    CHECK(r.locked > 3 && std::abs(r.lo - g.audio.global_offset_ms) < 0.011);
    return r;
}

void readings(const std::string& dir, const char* format) {
    gen::GeneratorConfig g;
    g.format = gen::find_format(format);
    g.audio.global_offset_ms = 3.25;
    const Read want = direct(dir, g);
    Rig rig;
    auto in = listen(rig, g.format, across(true, false));
    auto out = generator(rig, g, route(true, false));
    const Read r = Reader(dir, *in).read(20);
    const auto st = out->stats();
    const auto n = in->counts();
    std::printf("%s: %d LOCKED readings, %.4f to %.4f ms; %lld packets lost, %lld pictures incomplete; sent %lld, %lld late, %lld dropped, opened anew %lld times %s\n", format, r.locked, r.lo, r.hi,
                n.lost, n.incomplete, static_cast<long long>(st.displayed), static_cast<long long>(st.late), static_cast<long long>(st.dropped), static_cast<long long>(st.reopens), st.error.c_str());
    CHECK(r.locked > 5 && r.lo > want.lo - 1e-4 && r.hi < want.hi + 1e-4 && n.lost == 0 && n.incomplete <= 2 + kStalls && st.reopens == 0 && in_time(st.late, st.displayed));
}

void connect(const char* format) {
    Rig rig;
    gen::GeneratorConfig g;
    g.format = gen::find_format(format);
    auto to = std::make_shared<net::Route>(), from = std::make_shared<net::Route>();   // nowhere yet
    auto in = listen(rig, g.format, from);
    auto out = generator(rig, g, to);
    std::atomic<bool> quit{false};
    std::atomic<long long> pictures{0}, samples{0}, silent{0};
    std::thread ears([&] {
        while (!quit) {
            const auto u = in->next();
            pictures += u.kind == source::Unit::Kind::Frame;
            if (u.kind == source::Unit::Kind::Audio) samples += static_cast<long long>(u.audio.size()) / u.channels, silent += static_cast<long long>(u.missing);
            if (u.kind == source::Unit::Kind::Discontinuity) std::printf("%7.3f  input: %s\n", since(), u.text.c_str());
        }
    });
    const net::SoundFormat f{16, 24, 0.125};
    const auto set = [&](net::Essence e, const std::string& group) {
        const auto i = static_cast<std::size_t>(e);
        net::Stream s, r;
        if (!group.empty()) {
            s[0] = net::Address{group + std::to_string(i + 1), 5004, ""};
            r[1] = s[0];
        }
        from->set(e, r, e == net::Essence::Audio ? std::optional(f) : std::nullopt);
        to->set(e, s, e == net::Essence::Audio ? std::optional(f) : std::nullopt);
    };
    // What comes in the second after the next one.
    struct Came { long long pictures, samples, silent; };
    const auto second = [&](const char* what) {
        std::this_thread::sleep_for(1500ms);
        const Came a{pictures, samples, silent};
        std::this_thread::sleep_for(1s);
        const Came d{pictures - a.pictures, samples - a.samples, silent - a.silent};
        const auto st = out->stats();
        std::printf("%7.3f  %-26s %3lld pictures and %5lld samples a second, %lld missing; output: %lld displayed, %lld late, %lld dropped, opened anew %lld times %s\n", since(), what, d.pictures, d.samples, d.silent,
                    static_cast<long long>(st.displayed), static_cast<long long>(st.late), static_cast<long long>(st.dropped), static_cast<long long>(st.reopens), st.error.c_str());
        CHECK(st.error.empty() && st.reopens == 0 && in_time(st.late, st.displayed) && st.dropped <= 8);   // those on their way when the picture was disconnected
        return d;
    };
    const auto near = [](double v, double want) { return v > want * 0.9 && v < want * 1.1; };
    const double fps = static_cast<double>(g.format.fps_num) / g.format.fps_den * g.format.fields();
    auto d = second("not connected");
    CHECK(d.pictures == 0 && d.samples == 0 && out->stats().displayed > 60);   // the generator goes on
    set(net::Essence::Audio, "239.77.2.");
    d = second("sound connected");
    CHECK(d.pictures == 0);
    set(net::Essence::Video, "239.77.2.");
    set(net::Essence::Ancillary, "239.77.2.");
    d = second("picture too");
    CHECK(near(static_cast<double>(d.pictures), fps) && near(static_cast<double>(d.samples), 48000) && d.silent == 0);
    set(net::Essence::Video, "239.77.3.");
    d = second("picture moved");
    CHECK(near(static_cast<double>(d.pictures), fps) && near(static_cast<double>(d.samples), 48000) && d.silent == 0);
    set(net::Essence::Audio, "239.77.3.");
    d = second("sound moved");
    CHECK(near(static_cast<double>(d.pictures), fps) && near(static_cast<double>(d.samples), 48000) && d.silent == 0);
    set(net::Essence::Video, "");
    d = second("picture disconnected");
    CHECK(d.pictures == 0);
    set(net::Essence::Video, "239.77.3.");
    d = second("and connected again");
    CHECK(near(static_cast<double>(d.pictures), fps) && near(static_cast<double>(d.samples), 48000) && d.silent == 0);
    quit = true;
    ears.join();
}

void master(const std::string& dir) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    const Read want = direct(dir, g);
    Rig rig("BPM", 5000000);   // the spare one's time is 5 ms later
    auto in = listen(rig, g.format, across(true, false));
    auto out = generator(rig, g, route(true, false));
    const auto at = [&](const char* when) {
        const auto s = rig.clock->state();
        const auto o = out->stats();
        std::printf("%7.3f  %s: %s %s; clock stepped %lld times; output opened anew %lld times %s\n", since(), when, s.locked ? "locked to" : "not locked,", s.locked ? s.facts.grandmaster.c_str() : s.why.c_str(), s.steps,
                    static_cast<long long>(o.reopens), o.error.c_str());
        return s;
    };
    Reader reader(dir, *in);
    const Read before = reader.read(24);
    CHECK(at("before").facts.grandmaster == "00-11-22-ff-fe-00-00-01");
    rig.master->silent = true;
    std::printf("%7.3f  the grandmaster falls silent\n", since());
    const Read between = reader.read(8);
    const auto s = at("after");
    CHECK(s.locked && s.facts.grandmaster == "00-11-22-ff-fe-00-00-02" && s.steps >= 1);
    CHECK(out->stats().reopens == 1 && out->stats().error.empty());
    CHECK(!between.events.empty());
    const Read after = reader.read(15);
    for (const auto* r : {&before, &between, &after}) std::printf("%d LOCKED readings, %.4f to %.4f ms\n", r->locked, r->lo, r->hi);
    for (const auto* r : {&before, &after}) CHECK(r->locked > 5 && r->lo > want.lo - 1e-4 && r->hi < want.hi + 1e-4);
    CHECK(between.locked == 0 || (between.lo > want.lo - 1e-4 && between.hi < want.hi + 1e-4));   // none wrong on the way
}

// `valid run` itself: its configuration, its page, its end.
void program(const std::string& dir, const std::string& binary) {
    SimGrandmaster::Options m;
    m.interface = kB;
    m.ip = kIpB;
    m.epoch_tai_ns = utc::system_ns() + utc::kTaiMinusUtcNs;
    m.from_ns = SimGrandmaster::mono();
    const SimGrandmaster master(m);
    char at[] = "/tmp/valid_card_XXXXXX";
    if (!mkdtemp(at)) throw std::runtime_error("no folder");
    const std::string folder = at, log = folder + "/readings.jsonl", page = "http://127.0.0.1:18099";
    const bool cores = std::thread::hardware_concurrency() >= 4;
    std::ofstream(folder + "/valid.json") << R"({"input": {"type": "st2110", "device": "card", "format": "1080p59.94"},
        "output": {"type": "st2110", "device": "card", "format": "720p59.94", "offset_ms": 3.25},
        "network": {"interfaces": [{"name": "dpdk_af_packet:)" << kA << R"(", "ip": ")" << kIpA << R"(", "mask": "255.255.255.0"}, {"name": "dpdk_af_packet:)" << kB << R"(", "ip": ")" << kIpB << R"(", "mask": "255.255.255.0"}],
            "output": {"video": ["239.77.0.1:5004"], "audio": ["239.77.0.2:5004"], "ancillary": ["239.77.0.3:5004"]},
            "ptp": {"lock_ns": 1000000}, "card": {)" << (cores ? R"("cores": [0, 1, 2], )" : "") << R"("outlier_us": 1000, "restart_us": 3000}},
        "clock": {"ntp_server": "", "fallback_server": ""}, "generator": {"password_file": ""}, "profile_dir": ")" << dir << R"(", "log": {"stdout": false, "file": ")" << log << R"("},
        "web": {"enabled": true, "host": "127.0.0.1", "port": 18099, "preview": {"enabled": false}}})";
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
        execl(binary.c_str(), binary.c_str(), "run", "--config", (folder + "/valid.json").c_str(), static_cast<char*>(nullptr));
        _exit(99);
    }
    const auto put = [&](const std::string& body) -> std::optional<json::Value> {
        const auto r = nmos::request("PUT", page, "/api/nmos", &body, 5);
        if (r.code == 200) return json::parse(r.body);
        std::printf("  %s: %d %s %s\n", body.c_str(), r.code, r.body.c_str(), r.error.c_str());
        return std::nullopt;
    };
    const std::string in = R"({"input": [{"input": 1, "kind": "video", "to": ["", "239.77.0.1:5004"]}, {"input": 1, "kind": "audio", "to": ["", "239.77.0.2:5004"], "channels": 16, "bits": 24}]})";
    bool connected = false;
    for (int i = 0; i < 60 && !connected; ++i) {
        std::this_thread::sleep_for(500ms);
        connected = nmos::request("GET", page, "/api/nmos", nullptr, 2).code == 200 && put(in);
    }
    CHECK(connected);
    // The readings from line `from` on: how many are locked, and the furthest from what was made.
    std::size_t from = 0;
    const auto more = [&](const char* what, double seconds) {
        std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
        std::ifstream f(log);
        std::size_t n = 0;
        int locked = 0;
        double lo = 1e9, hi = -1e9;
        for (std::string line; std::getline(f, line); ++n) {
            if (n < from) continue;
            const auto v = json::parse(line);
            const auto type = v.string("type").value_or("");
            if (type == "event" || type == "error") std::printf("  %s\n", line.c_str());
            if (type != "measurement" || v.string("status") != "LOCKED" || !v.number("raw_ms")) continue;
            ++locked;
            lo = std::min(lo, *v.number("raw_ms"));
            hi = std::max(hi, *v.number("raw_ms"));
        }
        from = n;
        std::printf("%7.3f  %s: %d LOCKED readings, %.4f to %.4f ms\n", since(), what, locked, lo, hi);
        CHECK(locked > 3 && std::abs(lo - 3.25) < 0.0125 && std::abs(hi - 3.25) < 0.0125);
    };
    more("output to input", 30);
    CHECK(put(R"({"settings": {"network": {"output": {"packing": "GPM", "payload_types": {"video": 110}}}}})"));
    more("after another packing", 25);
    const auto r = put(R"({"settings": {"network": {"interfaces": [{"name": "0000:3b:00.0", "ip": "192.0.2.1", "mask": "255.255.255.0"}]}}})");
    const auto* net = r ? r->find("network") : nullptr;
    CHECK(net && net->find("restart") && net->find("restart")->as_bool());
    more("other ports for the next start", 8);
    kill(pid, SIGTERM);
    int status = -1;
    for (int i = 0; i < 100 && waitpid(pid, &status, WNOHANG) == 0; ++i) std::this_thread::sleep_for(100ms);
    if (status == -1) kill(pid, SIGKILL);
    std::printf("%7.3f  ended: %s %d\n", since(), WIFEXITED(status) ? "by itself, exit code" : "killed by signal", WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
    CHECK(status == 0);
    std::filesystem::remove_all(folder);
}

}  // namespace

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : "", what = argc > 2 ? argv[2] : "";
    const char* format = argc > 3 ? argv[3] : "720p59.94";
    if (!if_nametoindex(kA)) {
        std::printf("skipped: no cable (tests/card_cable.sh up)\n");
        return 77;
    }
    if (what == "loop") loop(format, argc > 4 ? argv[4] : "BPM");
    else if (what == "timecode") timecode_(format);
    else if (what == "connect") connect(format);
    else if (what == "readings") readings(dir, format);
    else if (what == "master") master(dir);
    else if (what == "program" && argc > 3) program(std::filesystem::absolute(dir).string(), argv[3]);
    else return 2;
    std::printf(failures ? "%d FAILED\n" : "all good\n", failures);
    std::fflush(stdout);
    return failures ? 1 : 0;
}
