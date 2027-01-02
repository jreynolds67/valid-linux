// How the network card is driven: "network": {"card": {...}} in the config. Not on
// the page: what stands here is for whoever sets the card up, and most of it can
// only be decided by what the card itself shows. NONE OF IT IS TRIED ON A CARD YET.
#pragma once

#include "valid/json.hpp"
#include "valid/net/card_master.hpp"

#include <string>
#include <vector>

namespace valid::net {

struct CardOptions {
    std::vector<int> cores;          // processors the packets are handled on, each used whole; the first one hardly. Empty: any
    std::string pacing = "auto";     // who times the packets sent: "auto", "rate", "launch time" (both the card), "processor"
    std::string fec = "none";        // of the link: "none", "rs", "base-r", "driver"
    int receive_ring = 0;            // packets the card may hold for one stream; 0: the library's own choice
    int send_ring = 0;
    double restart_us = 1000;        // the output starts anew, picture and sound together, once its clock is set by more
    double lead_ms = 150;            // between the start of the output and its first picture
    double late_us = 2000;           // a picture that has not left so long after its time is over counts as late
    double outlier_us = 1;           // of a PTP measurement: never left out if it is off by less
    MasterChoice::Settings master;   // "ptp_...": when a grandmaster is left for another one
    std::string log = "warning";     // of the library: "error", "warning", "notice", "info", "debug"

    bool operator==(const CardOptions&) const = default;
};

// `network`: the config's object of that name. Throws std::invalid_argument, naming the setting.
CardOptions parse_card(const json::Value& network);

}  // namespace valid::net
