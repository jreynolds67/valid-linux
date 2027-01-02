// Which PTP grandmaster the card's clock follows (IEEE 1588-2008, 9.3): the best
// of those that announce themselves in our domain, and the next best once it is
// silent. The card's driver hands over every announce message and does what it
// is told; what follows here has no driver in it.
//
// Beyond the standard: a grandmaster that announces itself and yet gives no time
// (nothing was measured against it for Settings::no_time_s) is left for another
// one that is there, and not taken again for Settings::shun_s, twice as long each time.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>

namespace valid::net {

struct Announce {
    std::array<std::uint8_t, 10> sender{};          // clock identity and port number; of a boundary clock: the switch's
    int domain = 0;
    int priority1 = 0, clock_class = 0, accuracy = 0, variance = 0, priority2 = 0;
    std::array<std::uint8_t, 8> grandmaster{};
    int steps_removed = 0;
    bool traceable = false;                         // its time is
    std::optional<int> tai_minus_utc_s;             // if it says that this is right
    double interval_s = 1;                          // between two of its messages
};

std::string clock_id(const std::array<std::uint8_t, 8>& id);   // "08-00-11-ff-fe-21-e4-74"

class MasterChoice {
public:
    struct Settings {
        int domain = 0;
        double timeout_intervals = 3;   // so many announce intervals without a message: gone
        double timeout_least_s = 0.5;
        int proof = 2;                  // messages before one is taken (within four intervals)
        double no_time_s = 5;
        double shun_s = 60;
        bool operator==(const Settings&) const = default;
    };
    enum class Do { Nothing, Follow, Leave };

    explicit MasterChoice(const Settings& s) : s_(s) {}
    // What to do now that `a` came. Follow: the sender of `a`. Leave: nobody, for now.
    Do heard(const Announce& a, std::int64_t now_ns);
    // The card's clock was measured against the one that is followed.
    void measured(std::int64_t now_ns) { measured_ns_ = now_ns; }
    void set_domain(int domain) { s_.domain = domain; }
    int domain() const { return s_.domain; }

    // Last announced; nullopt: nobody is followed.
    std::optional<Announce> current() const;
    // Those there now in our domain, with the current one.
    int present(std::int64_t now_ns) const;
    // Why the last change was; one line for the log.
    const std::string& why() const { return why_; }

    // Whether a is the better one (9.3.4, figures 27 and 28).
    static bool better(const Announce& a, const Announce& b);

private:
    using Key = std::array<std::uint8_t, 10>;
    struct Seen {
        Announce last;
        std::int64_t at_ns = 0;
        int in_time = 0;                // messages in a row
        std::int64_t shunned_until_ns = 0;
        int shuns = 0;
    };
    bool there(const Seen& s, std::int64_t now_ns) const;

    Settings s_;
    std::map<Key, Seen> seen_;
    std::optional<Key> current_;
    std::int64_t measured_ns_ = 0;      // or when it was taken
    std::string why_;
};

}  // namespace valid::net
