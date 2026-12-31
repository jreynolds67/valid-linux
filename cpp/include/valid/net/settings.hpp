// The settings of the network streams that a person enters: the interfaces of
// the network card, PTP, the format of what is sent, and NMOS. From the config's
// "network" and "nmos" objects; what the page saves (network_settings.json, the
// same two objects) wins over them.
#pragma once

#include "valid/json.hpp"
#include "valid/net/route.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace valid::net {

// A port of the network card. A driver of ours takes it from the system, so
// what the system would know of it is given here.
struct Interface {
    std::string name, ip, mask, gateway;   // name: "ens1f0", or a PCI address; gateway: "" none
    std::string mac;                       // only when it can't be asked for
    bool operator==(const Interface&) const = default;
};

struct Settings {
    std::vector<Interface> interfaces;     // red, blue; empty: the system's own
    int ptp_domain = 0;
    // The output.
    std::string packing = "BPM";           // of the picture's packets: "BPM" or "GPM"
    std::array<int, kEssences> payload_types{96, 97, 100};
    // NMOS.
    bool nmos = false;
    std::string label = "VALID", address;  // address: where controllers reach VALID; "": found
    int port = 3212;
    std::vector<std::string> systems;      // IS-09 servers, "host:port"

    bool operator==(const Settings&) const = default;
    std::size_t paths() const { return interfaces.size() > 1 ? 2 : 1; }
};

// Of these, what an output sends by. The page can change it while the output runs,
// which then starts anew: what is sent stays what the addresses' SDP says.
class SendFormat {
public:
    struct Now {
        bool gpm = false;
        std::array<int, kEssences> payload_types{};
        bool operator==(const Now&) const = default;
    };
    explicit SendFormat(const Settings& s = {}) { set(s); }
    void set(const Settings& s);
    Now now() const;

private:
    std::atomic<std::uint32_t> all_{0};
};

// `doc` has "network" and "nmos"; what they leave out stays as in `base`. Throws
// std::invalid_argument, naming the setting.
Settings parse_settings(const json::Value& doc, const Settings& base);
// The two objects, whole.
std::string settings_json(const Settings& s);

}  // namespace valid::net
