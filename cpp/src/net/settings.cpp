#include "valid/net/settings.hpp"

#include "valid/nmos/http.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <stdexcept>

namespace valid::net {

namespace {

using V = json::Value;

[[noreturn]] void bad(const std::string& what) { throw std::invalid_argument(what); }

std::optional<std::uint32_t> ipv4(const std::string& s) {
    std::uint32_t v = 0;
    int parts = 0;
    for (std::size_t i = 0; i <= s.size(); ++i) {
        std::size_t j = i;
        while (j < s.size() && s[j] >= '0' && s[j] <= '9') ++j;
        if (j == i || j - i > 3 || (j < s.size() && s[j] != '.')) return std::nullopt;
        const int n = std::stoi(s.substr(i, j - i));
        if (n > 255 || ++parts > 4) return std::nullopt;
        v = v << 8 | static_cast<std::uint32_t>(n);
        i = j;
    }
    return parts == 4 ? std::optional(v) : std::nullopt;
}

std::string text(const V& of, const char* key, const std::string& was, const std::string& name) {
    const auto* v = of.find(key);
    if (!v) return was;
    if (!v->is_string()) bad(name + " must be text");
    const auto& s = v->as_string();
    const auto a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
    const auto t = a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    if (t.size() > 200 || std::any_of(t.begin(), t.end(), [](unsigned char c) { return c < 32 || c == 127; })) bad(name + " is too long or has control characters");
    return t;
}

int whole(const V& of, const char* key, int was, int lo, int hi, const std::string& name) {
    const auto* v = of.find(key);
    if (!v) return was;
    const double d = v->is_number() ? v->as_number() : NAN;
    if (!(d >= lo && d <= hi && d == std::floor(d))) bad(name + " must be a whole number from " + std::to_string(lo) + " to " + std::to_string(hi));
    return static_cast<int>(d);
}

const V* object(const V& of, const char* key, const std::string& name) {
    const auto* v = of.find(key);
    if (v && !v->is_object()) bad(name + " must be an object");
    return v;
}

Interface interface_from(const V& v, const std::string& name) {
    if (!v.is_object()) bad(name + " must be an object with \"name\", \"ip\", \"mask\" and \"gateway\"");
    Interface i;
    i.name = text(v, "name", "", name + ": the name");
    i.ip = text(v, "ip", "", name + ": the IP address");
    i.mask = text(v, "mask", "", name + ": the subnet mask");
    i.gateway = text(v, "gateway", "", name + ": the gateway");
    i.mac = text(v, "mac", "", name + ": the MAC address");
    if (i.name.empty() && i.ip.empty()) bad(name + " needs a name or an IP address");
    const auto host = [&](const std::string& s, const char* what) -> std::optional<std::uint32_t> {
        if (s.empty()) return std::nullopt;
        const auto a = ipv4(s);
        if (!a || *a >> 28 >= 14 || *a >> 24 == 0) bad(name + ": the " + what + " must be an address like 192.0.2.10");
        return a;
    };
    const auto ip = host(i.ip, "IP address"), gateway = host(i.gateway, "gateway");
    std::optional<std::uint32_t> mask;
    if (!i.mask.empty()) {
        mask = ipv4(i.mask);
        // Ones, then zeros.
        if (!mask || *mask == 0 || (~*mask & (~*mask + 1)) != 0) bad(name + ": the subnet mask must be one like 255.255.255.0");
        if (!ip) bad(name + ": the subnet mask needs an IP address");
    }
    if (gateway && !(ip && mask)) bad(name + ": the gateway needs an IP address and a subnet mask");
    if (gateway && (*gateway & *mask) != (*ip & *mask)) bad(name + ": the gateway is not in the interface's own network");
    return i;
}

}  // namespace

Settings parse_settings(const V& doc, const Settings& base) {
    Settings s = base;
    if (!doc.is_object()) bad("the settings must be an object");
    if (const auto* n = object(doc, "network", "network")) {
        if (const auto* list = n->find("interfaces")) {
            if (!list->is_array() || list->as_array().size() > kPaths) bad("network.interfaces must be a list of one or two, red and blue");
            s.interfaces.clear();
            static constexpr const char* kNames[] = {"Red", "Blue"};
            for (const auto& v : list->as_array()) s.interfaces.push_back(interface_from(v, kNames[s.interfaces.size()]));
            if (s.interfaces.size() == 2) {
                const auto &a = s.interfaces[0], &b = s.interfaces[1];
                if ((!a.name.empty() && a.name == b.name) || (!a.ip.empty() && a.ip == b.ip)) bad("Red and Blue must be different interfaces with addresses of their own");
            }
        }
        if (const auto* p = object(*n, "ptp", "network.ptp")) s.ptp_domain = whole(*p, "domain", s.ptp_domain, 0, 127, "The PTP domain");
        if (const auto* o = object(*n, "output", "network.output")) {
            s.packing = text(*o, "packing", s.packing, "The packing");
            if (s.packing != "BPM" && s.packing != "GPM") bad("The packing must be BPM or GPM");
            if (const auto* t = object(*o, "payload_types", "network.output.payload_types")) {
                s.payload_types[0] = whole(*t, "video", s.payload_types[0], 96, 127, "The video payload type");
                s.payload_types[1] = whole(*t, "audio", s.payload_types[1], 96, 127, "The audio payload type");
                s.payload_types[2] = whole(*t, "ancillary", s.payload_types[2], 96, 127, "The timecode payload type");
            }
        }
    }
    if (const auto* n = object(doc, "nmos", "nmos")) {
        const auto* on = n->find("enabled");
        if (on && on->type() != V::Type::Bool) bad("nmos.enabled must be true or false");
        s.nmos = on ? on->as_bool() : s.nmos;
        s.label = text(*n, "label", s.label, "The NMOS name");
        if (s.label.empty()) bad("The NMOS name can't be blank");
        s.address = text(*n, "address", s.address, "This device's address");
        if (!s.address.empty() && !ipv4(s.address)) bad("This device's address must be one like 192.0.2.10");
        s.port = whole(*n, "port", s.port, 0, 65535, "The NMOS port");
        if (const auto* v = n->find("system")) {
            s.systems.clear();
            const auto add = [&](const V& x) {
                if (!x.is_string()) bad("The system server must be an address with a port, or a list of them");
                if (x.as_string().find_first_not_of(' ') == std::string::npos) return;
                try {
                    s.systems.push_back(nmos::base_url(x.as_string()).substr(7));   // without http://
                } catch (const std::invalid_argument&) { bad("The system server must be a host name or an address, with a port: 192.0.2.10:80"); }
            };
            if (v->is_array()) for (const auto& x : v->as_array()) add(x);
            else add(*v);
        }
    }
    return s;
}

std::string settings_json(const Settings& s) {
    std::string interfaces = "[", systems = "[";
    for (const auto& i : s.interfaces) {
        json::Object o;
        o.add("name", i.name).add("ip", i.ip).add("mask", i.mask).add("gateway", i.gateway);
        if (!i.mac.empty()) o.add("mac", i.mac);
        interfaces += (interfaces.size() > 1 ? "," : "") + o.str();
    }
    for (const auto& u : s.systems) systems += (systems.size() > 1 ? "," : "") + json::quote(u);
    const auto types = json::Object().add("video", s.payload_types[0]).add("audio", s.payload_types[1]).add("ancillary", s.payload_types[2]).str();
    return json::Object()
        .add_raw("network", json::Object().add_raw("interfaces", interfaces + "]").add_raw("ptp", json::Object().add("domain", s.ptp_domain).str())
                                .add_raw("output", json::Object().add("packing", s.packing).add_raw("payload_types", types).str()).str())
        .add_raw("nmos", json::Object().add("enabled", s.nmos).add("label", s.label).add("address", s.address).add("port", s.port).add_raw("system", systems + "]").str())
        .str();
}

void SendFormat::set(const Settings& s) {
    std::uint32_t all = s.packing == "GPM";
    for (std::size_t e = 0; e < kEssences; ++e) all |= static_cast<std::uint32_t>(s.payload_types[e] & 0x7f) << (1 + 7 * e);
    all_ = all;
}

SendFormat::Now SendFormat::now() const {
    const std::uint32_t all = all_;
    Now n{(all & 1) != 0, {}};
    for (std::size_t e = 0; e < kEssences; ++e) n.payload_types[e] = static_cast<int>(all >> (1 + 7 * e) & 0x7f);
    return n;
}

}  // namespace valid::net
