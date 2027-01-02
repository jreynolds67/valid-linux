// A PTP grandmaster in software (IEEE 1588-2008 over UDP, multicast, two-step or
// one-step), for the tests of the card's clock. It sends on an interface of this
// machine and keeps time by the steady counter, as far off as it is told.
#pragma once

#include <arpa/inet.h>
#include <net/if.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

class SimGrandmaster {
public:
    struct Options {
        std::string interface, ip;                       // where it sends from
        std::array<std::uint8_t, 8> id{0, 0x11, 0x22, 0xff, 0xfe, 0, 0, 1};
        int domain = 0, priority1 = 128, clock_class = 6, accuracy = 0x21, variance = 0x4e5d, priority2 = 128;
        bool two_step = true;
        double sync_s = 0.125, announce_s = 0.25;
        double ppm = 0;                                  // its clock against this machine's counter
        std::int64_t ahead_ns = 0;
        std::int64_t epoch_tai_ns = 1798700000000000000; // its time when the counter's was `from_ns`
        std::int64_t from_ns = 0;
    };
    explicit SimGrandmaster(Options o) : o_(o) {
        if (o_.from_ns == 0) o_.from_ns = mono();
        event_ = open(319);
        general_ = open(320);
        thread_ = std::thread([this] { run(); });
    }
    ~SimGrandmaster() {
        quit_ = true;
        thread_.join();
        close(event_);
        close(general_);
    }
    std::int64_t time(std::int64_t mono_ns) const {
        const double d = static_cast<double>(mono_ns - o_.from_ns);
        return o_.epoch_tai_ns + (mono_ns - o_.from_ns) + static_cast<std::int64_t>(d * o_.ppm * 1e-6) + o_.ahead_ns;
    }
    std::int64_t now() const { return time(mono()); }
    static std::int64_t mono() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    std::atomic<bool> silent{false};        // nothing at all
    std::atomic<bool> no_sync{false};       // announces, but no time
    std::atomic<int> clock_class{-1};       // from now on, in place of the option's
    int requests() const { return requests_; }

private:
    int open(int port) {
        const int s = socket(AF_INET, SOCK_DGRAM, 0);
        const int one = 1, zero = 0;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, o_.interface.c_str(), static_cast<socklen_t>(o_.interface.size()));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<std::uint16_t>(port));
        if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) throw std::runtime_error("the simulated grandmaster cannot bind");
        ip_mreqn m{};
        inet_pton(AF_INET, "224.0.1.129", &m.imr_multiaddr);
        inet_pton(AF_INET, o_.ip.c_str(), &m.imr_address);
        m.imr_ifindex = static_cast<int>(if_nametoindex(o_.interface.c_str()));
        setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m);
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, &m, sizeof m);
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP, &zero, sizeof zero);
        return s;
    }
    static void put(std::uint8_t* p, std::uint64_t v, int n) { for (int i = n; i-- > 0; v >>= 8) p[i] = static_cast<std::uint8_t>(v); }
    static void put_time(std::uint8_t* p, std::int64_t t) {
        put(p, static_cast<std::uint64_t>(t / 1000000000), 6);
        put(p + 6, static_cast<std::uint64_t>(t % 1000000000), 4);
    }
    std::vector<std::uint8_t> message(int type, std::size_t size, std::uint16_t seq, int flags) const {
        std::vector<std::uint8_t> m(size);
        m[0] = static_cast<std::uint8_t>(type);
        m[1] = 2;
        put(&m[2], size, 2);
        m[4] = static_cast<std::uint8_t>(o_.domain);
        put(&m[6], static_cast<std::uint64_t>(flags), 2);
        std::memcpy(&m[20], o_.id.data(), 8);
        put(&m[28], 1, 2);
        put(&m[30], seq, 2);
        m[33] = static_cast<std::uint8_t>(static_cast<std::int8_t>(std::lround(std::log2(type == 11 ? o_.announce_s : o_.sync_s))));
        return m;
    }
    void send(int s, int port, const std::vector<std::uint8_t>& m) const {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<std::uint16_t>(port));
        inet_pton(AF_INET, "224.0.1.129", &a.sin_addr);
        (void)!sendto(s, m.data(), m.size(), 0, reinterpret_cast<sockaddr*>(&a), sizeof a);
    }
    void run() {
        setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), -15);   // it answers at once also when the machine is busy
        std::int64_t next_sync = mono(), next_announce = mono();
        std::uint16_t sync = 0, announce = 0;
        while (!quit_) {
            const std::int64_t t = mono();
            if (t >= next_announce) {
                next_announce = t + static_cast<std::int64_t>(o_.announce_s * 1e9);
                auto m = message(11, 64, announce++, 0x003c);   // PTP time, traceable, UTC offset valid
                put(&m[44], 37, 2);
                m[47] = static_cast<std::uint8_t>(o_.priority1);
                m[48] = static_cast<std::uint8_t>(clock_class >= 0 ? clock_class.load() : o_.clock_class);
                m[49] = static_cast<std::uint8_t>(o_.accuracy);
                put(&m[50], static_cast<std::uint64_t>(o_.variance), 2);
                m[52] = static_cast<std::uint8_t>(o_.priority2);
                std::memcpy(&m[53], o_.id.data(), 8);
                m[63] = 0x20;                                     // GPS
                if (!silent) send(general_, 320, m);
            }
            if (t >= next_sync) {
                next_sync = t + static_cast<std::int64_t>(o_.sync_s * 1e9);
                auto m = message(0, 44, sync, o_.two_step ? 0x0200 : 0);
                const auto at = now();
                if (!o_.two_step) put_time(&m[34], at);
                if (!silent && !no_sync) {
                    send(event_, 319, m);
                    if (o_.two_step) {
                        auto f = message(8, 44, sync, 0);
                        put_time(&f[34], at);
                        send(general_, 320, f);
                    }
                }
                ++sync;
            }
            pollfd p{event_, POLLIN, 0};
            const auto wait = std::min(next_sync, next_announce) - mono();
            if (poll(&p, 1, wait > 0 ? static_cast<int>(wait / 1000000 + 1) : 0) <= 0) continue;
            std::array<std::uint8_t, 256> in{};
            const auto n = recv(event_, in.data(), in.size(), 0);
            const auto at = now();
            if (n < 44 || (in[0] & 15) != 1 || in[4] != o_.domain || silent || no_sync) continue;
            ++requests_;
            auto r = message(9, 54, static_cast<std::uint16_t>(in[30] << 8 | in[31]), 0);
            put_time(&r[34], at);
            std::memcpy(&r[44], &in[20], 10);
            send(general_, 320, r);
        }
    }

    Options o_;
    int event_ = -1, general_ = -1;
    std::atomic<int> requests_{0};
    std::atomic<bool> quit_{false};
    std::thread thread_;
};
