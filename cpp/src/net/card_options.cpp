#include "valid/net/card_options.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace valid::net {

namespace {

using V = json::Value;

[[noreturn]] void bad(const std::string& what) { throw std::invalid_argument("network.card." + what); }

bool whole(double d) { return d == std::floor(d); }

void number(const V& of, const char* key, double& to, double lo, double hi) {
    const auto* v = of.find(key);
    if (!v) return;
    const double d = v->is_number() ? v->as_number() : NAN;
    if (!(d >= lo && d <= hi)) {
        char b[120];
        std::snprintf(b, sizeof b, "%s must be a number from %g to %g", key, lo, hi);
        bad(b);
    }
    to = d;
}

void count(const V& of, const char* key, int& to, int lo, int hi) {
    double d = to;
    number(of, key, d, lo, hi);
    if (!whole(d)) bad(std::string(key) + " must be a whole number");
    to = static_cast<int>(d);
}

void one_of(const V& of, const char* key, std::string& to, std::initializer_list<const char*> known) {
    const auto* v = of.find(key);
    if (!v) return;
    if (v->is_string() && std::find(known.begin(), known.end(), v->as_string()) != known.end()) {
        to = v->as_string();
        return;
    }
    std::string list;
    for (const char* k : known) list += (list.empty() ? "\"" : ", \"") + std::string(k) + "\"";
    bad(std::string(key) + " must be one of " + list);
}

}  // namespace

CardOptions parse_card(const V& network) {
    CardOptions o;
    const auto* c = network.find("card");
    if (!c) return o;
    if (!c->is_object()) throw std::invalid_argument("network.card must be an object");
    static constexpr const char* kKnown[] = {"cores", "pacing", "fec", "receive_ring", "send_ring", "restart_us", "lead_ms", "late_us", "outlier_us", "log",
                                             "ptp_timeout_intervals", "ptp_timeout_least_s", "ptp_proof", "ptp_no_time_s", "ptp_shun_s"};
    // A name with a slip in it would leave the setting as it was without a word.
    for (const auto& [key, v] : c->as_object())
        if (std::find(std::begin(kKnown), std::end(kKnown), key) == std::end(kKnown)) bad(key + " is not a setting");
    if (const auto* v = c->find("cores")) {
        if (!v->is_array()) bad("cores must be a list of processor numbers");
        for (const auto& x : v->as_array()) {
            const double d = x.is_number() ? x.as_number() : -1;
            if (!(d >= 0 && d < 1024 && whole(d)) || std::find(o.cores.begin(), o.cores.end(), static_cast<int>(d)) != o.cores.end())
                bad("cores must be a list of processor numbers, each once");
            o.cores.push_back(static_cast<int>(d));
        }
        if (o.cores.size() == 1) bad("cores must be at least two, or none for any");
    }
    one_of(*c, "pacing", o.pacing, {"auto", "rate", "launch time", "processor"});
    one_of(*c, "fec", o.fec, {"none", "rs", "base-r", "driver"});
    one_of(*c, "log", o.log, {"error", "warning", "notice", "info", "debug"});
    for (const auto& [key, to] : {std::pair{"receive_ring", &o.receive_ring}, std::pair{"send_ring", &o.send_ring}}) {
        count(*c, key, *to, 0, 8160);
        if (*to % 32) bad(std::string(key) + " must be a multiple of 32");   // as the card takes them
    }
    number(*c, "restart_us", o.restart_us, 1, 1e6);
    number(*c, "lead_ms", o.lead_ms, 20, 800);                               // the library waits for up to 1 s
    number(*c, "late_us", o.late_us, 0, 90000);
    number(*c, "outlier_us", o.outlier_us, 0.001, 1e6);
    number(*c, "ptp_timeout_intervals", o.master.timeout_intervals, 1, 100);
    number(*c, "ptp_timeout_least_s", o.master.timeout_least_s, 0.01, 60);
    count(*c, "ptp_proof", o.master.proof, 1, 100);
    number(*c, "ptp_no_time_s", o.master.no_time_s, 0.1, 3600);
    number(*c, "ptp_shun_s", o.master.shun_s, 0, 86400);
    return o;
}

}  // namespace valid::net
