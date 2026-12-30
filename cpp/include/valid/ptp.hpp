// A network card's PTP clock, followed by this machine's steady counter.
//
//   CardClock   what a card's driver can say: its clock's time now, and what it
//               knows of its grandmaster. One for each kind of card.
//   Follower    reads it a few times a second between two looks at the counter
//               (utc::system_ns()), which bounds the error of each reading, and
//               keeps the line that takes one to the other. So a time stamped by
//               the card (a packet's arrival) can be put on the counter whether
//               PTP is locked or not, and utc::Clock can put the counter on UTC
//               while it is.
//
// The card's word is checked, not taken for granted: its clock is only trusted
// for UTC once it has been locked, near the grandmaster and free of steps for a
// while (Settings::steady_s), and no longer from the first reading that says
// otherwise.
//
// NOT TRIED ON A CARD YET. Every limit in Settings is provisional, to be set
// ("network.ptp" in the config) from what the card itself shows.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace valid::ptp {

// What the driver does not know stays empty.
struct Facts {
    std::optional<bool> locked;              // its own verdict
    std::optional<double> offset_ns;         // the card's clock less the grandmaster's, last measured
    std::optional<std::int64_t> synced_ns;   // when the grandmaster was last heard, by utc::system_ns()
    std::string grandmaster;                 // clock identity, "08-00-11-ff-fe-21-e4-74"
    int domain = 0;
    bool traceable = false;
    std::optional<int> tai_minus_utc_s;      // as the grandmaster announces it
};

// Asked from the Follower's thread only.
class CardClock {
public:
    virtual ~CardClock() = default;
    virtual std::string describe() const = 0;
    // The clock now: TAI, ns since 1970. nullopt: it cannot be read.
    virtual std::optional<std::int64_t> now_ns() = 0;
    virtual Facts facts() = 0;
    // The PTP domain to follow; told before the first reading, and when it is changed.
    virtual void set_domain(int domain) = 0;
};

struct Settings {
    int domain = 0;             // the plant's PTP domain; the card is told, and what it follows is checked against it
    double poll_s = 0.25;       // between two readings
    double window_s = 30;       // of readings the line is laid through
    double lock_ns = 1000;      // the most that offset_ns may be
    double silent_s = 5;        // the longest that the grandmaster may be silent
    double steady_s = 2;        // for so long before the clock is trusted
    double hold_ppm = 1;        // how much the counter's rate may be off once PTP is lost; it was measured while locked
};

// The card's time at a moment of the counter, and how the two run.
struct Fix {
    std::int64_t system_ns = 0, tai_ns = 0;
    double rate = 0;            // the card's seconds per second of the counter, less 1
    double error_ns = 0;        // of tai_ns against the grandmaster, as far as it is known
};

struct State {
    bool readable = false, locked = false;
    std::string why;            // not locked: why not
    Facts facts;
    double read_error_ns = 0;   // half the time a reading took, the best of late
    double counter_ppm = 0;     // how fast the counter runs against the card's clock
    long long steps = 0;        // jumps of the card's clock seen
    long long losses = 0;       // of the lock
};

class Follower {
public:
    // on_fix: at every reading that can be trusted for UTC. on_lost: when one
    // no longer can. Both from the thread that calls poll().
    Follower(std::unique_ptr<CardClock> card, Settings settings, std::function<void(const Fix&)> on_fix = {}, std::function<void()> on_lost = {});
    ~Follower();
    Follower(const Follower&) = delete;
    Follower& operator=(const Follower&) = delete;

    void start();                // polls on a thread of its own from now on
    void poll();                 // one reading (tests, instead of start())
    void set_domain(int domain); // from any thread; holds from the next reading on

    // The moment of the counter at which the card's clock said tai_ns; for times
    // not older than a few seconds. nullopt: never read. Right only for a stamp
    // from after the last step: see steps().
    std::optional<std::int64_t> to_system(std::int64_t tai_ns) const;
    // Changes when the card's clock has jumped. Stamps from around then are not to be used.
    long long steps() const { return steps_.load(); }
    State state() const;
    std::string describe() const { return card_->describe(); }

private:
    struct Reading { std::int64_t system_ns = 0, tai_ns = 0; double error_ns = 0; };
    std::optional<Reading> read();
    void judge(const Reading& r, bool stepped);
    void lose(const std::string& why);

    std::unique_ptr<CardClock> card_;
    const Settings settings_;
    std::atomic<int> domain_;
    std::function<void(const Fix&)> on_fix_;
    std::function<void()> on_lost_;

    // The polling thread's.
    std::optional<int> told_domain_;
    std::deque<Reading> readings_;
    std::optional<std::int64_t> good_since_;
    std::string master_;

    mutable std::mutex m_;
    std::optional<Fix> fix_;
    State state_;
    std::atomic<long long> steps_{0};
    bool quit_ = false;
    std::condition_variable cv_;
    std::thread thread_;
};

// A card's clock made up from the counter, for the simulated network and the
// tests. It is locked and right unless told otherwise.
class SimCardClock final : public CardClock {
public:
    struct Fault {               // set from any thread
        std::atomic<std::int64_t> ahead_ns{0};   // its error against true TAI
        std::atomic<bool> unreadable{false}, unlocked{false}, silent{false};
        std::atomic<int> master{0};              // which grandmaster it follows
        std::atomic<int> tai_minus_utc_s{37};
    };
    // ppm: how fast it runs against the counter.
    explicit SimCardClock(std::shared_ptr<Fault> fault = std::make_shared<Fault>(), double ppm = 0);
    std::string describe() const override { return "simulated PTP clock"; }
    std::optional<std::int64_t> now_ns() override;
    Facts facts() override;
    void set_domain(int domain) override { domain_ = domain; }
    std::int64_t at(std::int64_t system_ns) const;

private:
    std::shared_ptr<Fault> fault_;
    const double ppm_;
    int domain_ = 0;
    const std::int64_t from_;
    std::int64_t heard_ = 0;
};

}  // namespace valid::ptp
