#include "valid/nmos/node.hpp"

#include "valid/st2110.hpp"
#include "valid/transport.hpp"
#include "valid/utc.hpp"
#include "valid/write_file.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <random>
#include <set>
#include <stdexcept>

namespace valid::nmos {

namespace {

using V = json::Value;
using M = std::map<std::string, V>;
using A = std::vector<V>;

V str(std::string s) { return V(std::move(s)); }
V num(double d) { return V(d); }
V flag(bool b) { return V(b); }
V obj(M m) { return V::object(std::move(m)); }
V arr(A a) { return V::array(std::move(a)); }
V str_or_null(const std::optional<std::string>& s) { return s ? str(*s) : V::null(); }

double now_s() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

std::string stamp(std::int64_t ns) { return std::to_string(ns / 1000000000) + ":" + std::to_string(ns % 1000000000); }

// "<seconds>:<nanoseconds>"
std::optional<std::int64_t> parse_stamp(const std::string& s) {
    const auto colon = s.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 == s.size() || colon > 10 || s.size() - colon > 10) return std::nullopt;
    for (std::size_t i = 0; i < s.size(); ++i)
        if (i != colon && (s[i] < '0' || s[i] > '9')) return std::nullopt;
    return std::stoll(s.substr(0, colon)) * 1000000000 + std::stoll(s.substr(colon + 1));
}

std::string new_uuid() {
    std::random_device rd;
    std::string s;
    for (int i = 0; i < 4; ++i) {
        char b[9];
        std::snprintf(b, sizeof b, "%08x", static_cast<unsigned>(rd() & 0xffffffffu));
        s += b;
    }
    s[12] = '4';
    s[16] = "89ab"[(s[16] <= '9' ? s[16] - '0' : s[16] - 'a' + 10) & 3];
    return s.substr(0, 8) + "-" + s.substr(8, 4) + "-" + s.substr(12, 4) + "-" + s.substr(16, 4) + "-" + s.substr(20);
}

bool is_uuid(const std::string& s) {
    if (s.size() != 36) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return false;
        } else if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) {
            return false;
        }
    }
    return s[14] >= '1' && s[14] <= '5' && (s[19] == '8' || s[19] == '9' || s[19] == 'a' || s[19] == 'b');
}

// The first number of a dotted IPv4 address; -1: it is none.
int ipv4(const std::string& s) {
    int a[4], n = 0;
    if (s.empty() || s.find_first_not_of("0123456789.") != std::string::npos || s.size() > 15) return -1;
    if (std::sscanf(s.c_str(), "%d.%d.%d.%d%n", &a[0], &a[1], &a[2], &a[3], &n) != 4 || static_cast<std::size_t>(n) != s.size()) return -1;
    for (const int x : a)
        if (x < 0 || x > 255) return -1;
    return a[0];
}
bool multicast(const std::string& s) { const int a = ipv4(s); return a >= 224 && a <= 239; }

Response ok(const V& v, int code = 200) { return {code, json::dump(v)}; }
Response error(int code, const std::string& what) {
    return {code, json::Object().add("code", code).add("error", what).add_null("debug").str()};
}

const char* essence_name(net::Essence e) { return e == net::Essence::Video ? "video" : e == net::Essence::Audio ? "audio" : "data"; }
const char* group_role(net::Essence e) { return e == net::Essence::Video ? "Video" : e == net::Essence::Audio ? "Audio" : "Ancillary"; }

const std::string kNowhere = "0.0.0.0";   // the destination of a sender without an address

V rational(int n, int d) { return obj({{"numerator", num(n)}, {"denominator", num(d)}}); }
V only(A values) { return obj({{"enum", arr(std::move(values))}}); }

// VPID_Code (ST 352): the SDI interface whose line numbers the ancillary packets use.
int vpid_code(const Format& f) {
    if (f.height == 720) return 132;
    return !f.interlaced && f.fps_num > 30 * f.fps_den ? 137 : 133;
}

// Of the registry's answer, what a person can use.
std::string words(const Reply& r) {
    if (!r.code) return r.error;
    std::string t = r.body;
    try {
        const auto v = json::parse(r.body);
        t = v.string("error").value_or("");
        if (const auto d = v.string("debug"); d && !d->empty()) t += (t.empty() ? "" : " / ") + *d;
    } catch (const std::exception&) { /* as it is */ }
    if (t.starts_with("<")) t.clear();   // a web server's own page
    if (t.size() > 300) t = t.substr(0, 300) + "...";
    return "HTTP " + std::to_string(r.code) + (t.empty() ? "" : ": " + t);
}

std::string addresses(const SenderConfig& s) {
    std::string t;
    for (const auto& [group, port] : s.to) t += (t.empty() ? "" : " ") + (group.empty() ? "-" : group + ":" + std::to_string(port));
    return t;
}

// Whether what the config said then and says now agree, as far as both have paths:
// adding blue does not put red back.
bool same_addresses(const std::string& a, const std::string& b) {
    const auto& [less, more] = std::minmax(a, b, [](const auto& x, const auto& y) { return x.size() < y.size(); });
    return more.starts_with(less) && (more.size() == less.size() || more[less.size()] == ' ');
}

constexpr const char* kNodeApis[] = {"v1.2", "v1.3"};
constexpr const char* kConnectionApis[] = {"v1.0", "v1.1"};

}  // namespace

std::pair<std::string, int> multicast_address(const std::string& text, const std::string& setting) {
    const auto colon = text.find(':');
    const std::string group = text.substr(0, colon), port = colon == std::string::npos ? "5004" : text.substr(colon + 1);
    const bool digits = !port.empty() && port.size() < 6 && port.find_first_not_of("0123456789") == std::string::npos;
    if (!multicast(group) || !digits || std::stoi(port) < 1 || std::stoi(port) > 65535)
        throw std::invalid_argument(setting + " must be a multicast address with an optional port, like \"239.0.0.1:5004\"");
    return {group, std::stoi(port)};
}

Node::Node(Options opt)
    : opt_(std::move(opt)), server_([this](const Request& q) { return handle(q); }, [this] { return tick(); }) {}

Node::~Node() { stop(); }

std::int64_t Node::now() const {
    return opt_.now_tai_ns ? opt_.now_tai_ns() : utc::system_ns() + static_cast<std::int64_t>(transport::kTaiMinusUtc) * 1000000000;
}

// Later than every one before, also when the clock is set back.
std::int64_t Node::new_version() { return last_version_ = std::max(now(), last_version_ + 1); }

void Node::note(const std::string& text) {
    if (opt_.note) opt_.note("NMOS: " + text);
}

// --- what is kept

void Node::load_state() {
    std::error_code ec;
    if (opt_.state_file.empty() || !std::filesystem::exists(opt_.state_file, ec)) return;
    try {
        saved_ = json::parse_file(opt_.state_file);
        if (const auto* ids = saved_.find("ids"); ids && ids->is_object())
            for (const auto& [k, v] : ids->as_object())
                if (v.is_string() && is_uuid(v.as_string())) ids_[k] = v.as_string();
        page_registry_ = saved_.string("registry");
        system_seen_ = saved_.string("system").value_or("");
        if (page_registry_ && !page_registry_->empty()) page_registry_ = base_url(*page_registry_);
    } catch (const std::exception& e) {
        saved_ = V();
        page_registry_.reset();
        std::filesystem::rename(opt_.state_file, opt_.state_file + ".bad", ec);
        note(opt_.state_file + " could not be read (" + e.what() + ") and was set aside: controllers see a new device");
    }
}

void Node::save_state() {
    if (opt_.state_file.empty()) return;
    M ids, ends;
    for (const auto& [k, v] : ids_) ids[k] = str(v);
    for (const auto& e : ends_) {
        A legs;
        for (const auto& p : e.active.params) legs.push_back(obj(p));
        M x{{"master_enable", flag(e.active.master_enable)}, {"peer", str_or_null(e.active.peer)}, {"params", arr(std::move(legs))},
            {"file", str_or_null(e.active.file)}, {"file_type", str_or_null(e.active.file_type)}};
        // Another address in the configuration wins over what was active.
        if (e.sender) x["configured"] = str(addresses(opt_.senders[e.index]));
        ends[e.key] = obj(std::move(x));
    }
    M all{{"ids", obj(std::move(ids))}, {"connections", obj(std::move(ends))}};
    if (!system_seen_.empty()) all["system"] = str(system_seen_);
    if (page_registry_) all["registry"] = str(*page_registry_);
    if (!write_file(opt_.state_file, json::dump(obj(std::move(all))))) note("cannot write " + opt_.state_file);
}

std::string Node::id_of(const std::string& key) {
    auto& id = ids_[key];
    if (id.empty()) id = new_uuid();
    return id;
}

// --- IS-04: the resources

std::string Node::api_base() const { return "http://" + address_ + ":" + std::to_string(server_.port()); }

Node::Resource* Node::find(const std::string& id) {
    for (auto& r : resources_)
        if (r.id == id) return &r;
    return nullptr;
}

void Node::changed(const std::string& id) {
    if (auto* r = find(id)) {
        r->version = new_version();
        r->data["version"] = str(stamp(r->version));
    }
    cv_.notify_all();
}

void Node::build() {
    const std::string node = id_of("node"), device = id_of("device");
    interfaces_.clear();
    for (std::size_t p = 0; p < opt_.paths.size(); ++p) {
        const auto& c = opt_.paths[p];
        auto i = interface_of(c.interface.empty() ? address_ : c.interface);
        if (!c.ip.empty()) i.ip = c.ip;
        if (!c.mac.empty()) i.mac = c.mac;
        if (i.ip.empty()) i.ip = address_;
        if (i.name.empty()) i.name = c.interface.empty() || ipv4(c.interface) >= 0 ? "eth" + std::to_string(p) : c.interface;
        if (i.mac.empty()) {   // not known: one of our own making, marked as such (02)
            i.mac = (p ? "06-" : "02-") + node.substr(0, 2) + "-" + node.substr(2, 2) + "-" + node.substr(4, 2) + "-" + node.substr(6, 2) + "-" + node.substr(9, 2);
        }
        interfaces_.push_back(std::move(i));
    }
    A bindings, interfaces;
    for (const auto& i : interfaces_) {
        bindings.push_back(str(i.name));
        interfaces.push_back(obj({{"name", str(i.name)}, {"chassis_id", str(interfaces_[0].mac)}, {"port_id", str(i.mac)}}));
    }

    resources_.clear();
    const auto add = [&](const char* type, const std::string& id, const std::string& label, const std::string& description, M data) {
        Resource r;
        r.type = type;
        r.id = id;
        r.version = new_version();
        r.data = std::move(data);
        r.data["id"] = str(id);
        r.data["version"] = str(stamp(r.version));
        r.data["label"] = str(label);
        r.data["description"] = str(description);
        if (!r.data.count("tags")) r.data["tags"] = obj({});
        resources_.push_back(std::move(r));
    };
    const auto grouped = [](const std::string& group, net::Essence e) {
        return obj({{"urn:x-nmos:tag:grouphint/v1.0", arr({str(group + ":" + group_role(e))})}});
    };

    A versions;
    for (const auto* v : kNodeApis) versions.push_back(str(v));
    add("node", node, opt_.label, "VALID lip-sync analyzer",
        {{"href", str(api_base() + "/")}, {"caps", obj({})}, {"services", arr({})}, {"clocks", arr({clock_json()})},
         {"api", obj({{"versions", arr(versions)}, {"endpoints", arr({obj({{"host", str(address_)}, {"port", num(server_.port())}, {"protocol", str("http")}})})}})},
         {"interfaces", arr(interfaces)}});

    A controls, senders, receivers;
    for (const auto* v : kConnectionApis)
        controls.push_back(obj({{"type", str(std::string("urn:x-nmos:control:sr-ctrl/") + v)}, {"href", str(api_base() + "/x-nmos/connection/" + v + "/")}}));
    for (const auto& e : ends_) (e.sender ? senders : receivers).push_back(str(e.id));
    add("device", device, opt_.label, "VALID lip-sync analyzer",
        {{"type", str("urn:x-nmos:device:generic")}, {"node_id", str(node)}, {"controls", arr(controls)}, {"senders", arr(senders)}, {"receivers", arr(receivers)}});

    // Sources, then flows, then senders: each is known before it is referred to.
    for (const char* type : {"source", "flow", "sender"})
        for (const auto& e : ends_) {
            if (!e.sender) continue;
            const auto& s = opt_.senders[e.index];
            const bool video = s.essence == net::Essence::Video, data = s.essence == net::Essence::Ancillary;
            const auto& f = s.format;
            const std::string source = id_of("source/" + s.key), flow = id_of("flow/" + s.key), format = std::string("urn:x-nmos:format:") + essence_name(s.essence);
            const V rate = rational(f.fps_num, f.fps_den);
            M d{{"device_id", str(device)}};
            if (type[1] == 'o') {   // source
                d["format"] = str(format);
                d["caps"] = obj({});
                d["parents"] = arr({});
                d["clock_name"] = str("clk0");
                if (video || data) {
                    d["grain_rate"] = rate;
                } else {
                    A channels;
                    for (int c = 1; c <= s.channels; ++c) {
                        char symbol[8];
                        std::snprintf(symbol, sizeof symbol, "U%02d", c % 100);
                        channels.push_back(obj({{"label", str("Channel " + std::to_string(c))}, {"symbol", str(symbol)}}));
                    }
                    d["channels"] = arr(channels);
                }
                add(type, source, s.label, "", std::move(d));
            } else if (type[0] == 'f') {
                d["format"] = str(format);
                d["source_id"] = str(source);
                d["parents"] = arr({});
                if (video) {
                    const auto part = [&](const char* name, int width) {
                        return obj({{"name", str(name)}, {"width", num(width)}, {"height", num(f.height)}, {"bit_depth", num(10)}});
                    };
                    d["grain_rate"] = rate;
                    d["media_type"] = str("video/raw");
                    d["frame_width"] = num(f.width);
                    d["frame_height"] = num(f.height);
                    d["interlace_mode"] = str(f.interlaced ? "interlaced_tff" : "progressive");
                    d["colorspace"] = str("BT709");
                    d["transfer_characteristic"] = str("SDR");
                    d["components"] = arr({part("Y", f.width), part("Cb", f.width / 2), part("Cr", f.width / 2)});
                } else if (data) {
                    d["grain_rate"] = rate;
                    d["media_type"] = str("video/smpte291");
                    d["DID_SDID"] = arr({obj({{"DID", str("0x60")}, {"SDID", str("0x60")}})});   // timecode, ST 12-2
                } else {
                    d["media_type"] = str("audio/L24");
                    d["bit_depth"] = num(24);
                    d["sample_rate"] = obj({{"numerator", num(48000)}, {"denominator", num(1)}});
                }
                add(type, flow, s.label, "", std::move(d));
            } else {
                d["flow_id"] = str(flow);
                d["transport"] = str("urn:x-nmos:transport:rtp.mcast");
                d["manifest_href"] = str(api_base() + "/x-nmos/connection/v1.1/single/senders/" + e.id + "/transportfile");
                d["interface_bindings"] = arr(bindings);
                d["subscription"] = obj({{"receiver_id", V::null()}, {"active", flag(e.active.master_enable)}});
                d["tags"] = grouped(s.group, s.essence);
                add(type, e.id, s.label, "", std::move(d));
            }
        }
    for (const auto& e : ends_) {
        if (e.sender) continue;
        const auto& r = opt_.receivers[e.index];
        add("receiver", e.id, r.label, "",
            {{"device_id", str(device)}, {"transport", str("urn:x-nmos:transport:rtp.mcast")}, {"format", str(std::string("urn:x-nmos:format:") + essence_name(r.essence))},
             {"caps", caps(e)},
             {"interface_bindings", arr(bindings)}, {"tags", grouped(r.group, r.essence)},
             {"subscription", obj({{"sender_id", e.active.master_enable ? str_or_null(e.active.peer) : V::null()}, {"active", flag(e.active.master_enable)}})}});
    }
    cv_.notify_all();
}

V Node::clock_json() const {
    if (!clock_) return obj({{"name", str("clk0")}, {"ref_type", str("internal")}});
    return obj({{"name", str("clk0")}, {"ref_type", str("ptp")}, {"traceable", flag(clock_->traceable)}, {"version", str("IEEE1588-2008")},
                {"gmid", str(clock_->grandmaster)}, {"locked", flag(clock_->locked)}});
}

// BCP-004-01: what a Receiver can take, for controllers to compare with the senders.
V Node::caps(const End& e) const {
    const auto& r = opt_.receivers[e.index];
    A sets;
    if (r.essence == net::Essence::Audio) {
        const auto set = [&](const char* label, double ptime) {
            sets.push_back(obj({{"urn:x-nmos:cap:meta:label", str(label)},
                                {"urn:x-nmos:cap:format:media_type", only({str("audio/L24"), str("audio/L16")})},
                                {"urn:x-nmos:cap:format:channel_count", obj({{"minimum", num(1)}, {"maximum", num(64)}})},
                                {"urn:x-nmos:cap:format:sample_rate", only({rational(48000, 1)})},
                                {"urn:x-nmos:cap:format:sample_depth", only({num(24), num(16)})},
                                {"urn:x-nmos:cap:transport:packet_time", only({num(ptime)})}}));
        };
        set("PCM 48 kHz, 0.125 ms packets", 0.125);
        set("PCM 48 kHz, 1 ms packets", 1);
        return obj({{"media_types", arr({str("audio/L24"), str("audio/L16")})}, {"constraint_sets", arr(sets)}, {"version", str(caps_version_)}});
    }
    if (r.formats.empty()) return obj({{"media_types", arr({str("video/raw")})}});
    for (const auto& f : r.formats)
        sets.push_back(obj({{"urn:x-nmos:cap:meta:label", str(f.name)},
                            {"urn:x-nmos:cap:format:media_type", only({str("video/raw")})},
                            {"urn:x-nmos:cap:format:frame_width", only({num(f.width)})},
                            {"urn:x-nmos:cap:format:frame_height", only({num(f.height)})},
                            {"urn:x-nmos:cap:format:interlace_mode", only({str(f.interlaced ? "interlaced_tff" : "progressive")})},
                            {"urn:x-nmos:cap:format:grain_rate", only({rational(f.fps_num, f.fps_den)})},
                            {"urn:x-nmos:cap:format:color_sampling", only({str("YCbCr-4:2:2")})},
                            {"urn:x-nmos:cap:format:component_depth", only({num(10)})},
                            {"urn:x-nmos:cap:format:colorspace", only({str("BT709")})},
                            {"urn:x-nmos:cap:format:transfer_characteristic", only({str("SDR")})}}));
    return obj({{"media_types", arr({str("video/raw")})}, {"constraint_sets", arr(sets)}, {"version", str(caps_version_)}});
}

void Node::set_address(const std::string& address) {
    if (address.empty() || address == address_) return;
    address_ = address;
    if (!started_) return;
    build();
    for (auto& e : ends_) {   // "auto" and the SDPs follow the interfaces
        const char* const own = e.sender ? "source_ip" : "interface_ip";
        for (std::size_t p = 0; p < interfaces_.size(); ++p) {
            e.active.params[p][own] = str(interfaces_[p].ip);
            e.staged.params[p][own] = str("auto");
        }
        if (!e.sender) continue;
        e.file_version = new_version();
        apply(e);
    }
}

void Node::set_clock(std::optional<PtpClock> clock) {
    if (clock)
        for (auto& c : clock->grandmaster) c = static_cast<char>(c >= 'A' && c <= 'F' ? c - 'A' + 'a' : c);
    std::lock_guard<std::mutex> lk(m_);
    if (clock == clock_) return;
    const bool sdps = clock.has_value() != clock_.has_value() || (clock && (clock->grandmaster != clock_->grandmaster || clock->domain != clock_->domain));
    clock_ = std::move(clock);
    if (!started_) return;
    find(id_of("node"))->data["clocks"] = arr({clock_json()});
    changed(id_of("node"));
    if (clock_ && system_ && clock_->domain != system_->ptp_domain)
        note("PTP runs in domain " + std::to_string(clock_->domain) + ", but the plant's system server says " + std::to_string(system_->ptp_domain));
    if (sdps)
        for (auto& e : ends_)
            if (e.sender) {
                e.file_version = new_version();
                changed(e.id);
            }
}

// --- start and stop

void Node::start() {
    {
        std::lock_guard<std::mutex> lk(m_);   // the first request waits until all is there
        if (opt_.serve) server_.start(opt_.host, opt_.port);
        load_state();
        registries_ = page_registry_ ? (page_registry_->empty() ? std::vector<std::string>{} : std::vector{*page_registry_}) : opt_.registries;
        address_ = opt_.address;
        if (address_.empty() && !registries_.empty()) address_ = local_address_towards(registries_.front());
        if (address_.empty()) address_ = ipv4(opt_.host) > 0 ? opt_.host : "127.0.0.1";

        for (const bool sender : {true, false})
            for (std::size_t i = 0; i < (sender ? opt_.senders.size() : opt_.receivers.size()); ++i) {
                End e;
                e.sender = sender;
                e.index = i;
                e.key = sender ? opt_.senders[i].key : opt_.receivers[i].key;
                e.label = sender ? opt_.senders[i].label : opt_.receivers[i].label;
                e.essence = sender ? opt_.senders[i].essence : opt_.receivers[i].essence;
                e.route = sender ? opt_.senders[i].route : opt_.receivers[i].route;
                e.id = id_of((sender ? "sender/" : "receiver/") + e.key);
                ends_.push_back(std::move(e));
            }
        started_ = true;
        caps_version_ = stamp(new_version());
        build();   // the interfaces are known from here on
        for (std::size_t p = 0; p < interfaces_.size(); ++p) {
            const auto& c = opt_.paths[p];
            const std::string which = c.interface.empty() ? "interface " + std::to_string(p + 1) : "\"" + c.interface + "\"";
            if (c.ip.empty() && !c.interface.empty() && interface_of(c.interface).ip.empty())
                throw std::runtime_error(which + " is not an interface of this machine with an address; give its \"ip\"");
            if (p && interfaces_[p].ip == interfaces_[0].ip) throw std::runtime_error("both interfaces have the address " + interfaces_[0].ip);
        }
        for (auto& e : ends_) {
            std::string configured;
            if (e.sender) {
                configured = addresses(opt_.senders[e.index]);
                const auto& to = opt_.senders[e.index].to;
                e.staged.master_enable = std::any_of(to.begin(), to.end(), [](const auto& a) { return !a.first.empty(); });
                e.staged.params.assign(interfaces_.size(), {{"source_ip", str("auto")}, {"destination_ip", str("auto")}, {"source_port", str("auto")}, {"destination_port", str("auto")}, {"rtp_enabled", flag(true)}});
            } else {
                e.staged.params.assign(interfaces_.size(), {{"source_ip", V::null()}, {"multicast_ip", V::null()}, {"interface_ip", str("auto")}, {"destination_port", str("auto")}, {"rtp_enabled", flag(true)}});
            }
            const Settings fresh = e.staged;
            const auto* all = saved_.find("connections");
            if (const auto* was = all ? all->find(e.key) : nullptr; was && (!e.sender || same_addresses(was->string("configured").value_or(""), configured))) try {
                e.staged.master_enable = was->find("master_enable")->as_bool();
                e.staged.peer = was->string("peer");
                // A path that is new since then has nothing to listen to yet.
                const auto& legs = was->find("params")->as_array();
                for (std::size_t p = 0; p < e.staged.params.size(); ++p) {
                    if (e.sender && p < legs.size() && legs[p].string("destination_ip") == kNowhere) continue;
                    for (auto& [k, v] : e.staged.params[p]) {
                        if (p >= legs.size()) { if (!e.sender && k == "rtp_enabled") v = flag(false); }
                        else if (const auto* x = legs[p].find(k)) v = *x;
                    }
                }
                e.staged.file = was->string("file");
                e.staged.file_type = was->string("file_type");
                // The machine may have another address by now.
                for (auto& leg : e.staged.params) leg[e.sender ? "source_ip" : "interface_ip"] = str("auto");
            } catch (const std::exception&) { e.staged = fresh; }
            try {
                activate(e, "activate_immediate", std::nullopt, "");
            } catch (const std::exception&) {
                e.staged = fresh;
                activate(e, "activate_immediate", std::nullopt, "");
            }
            e.active_when = {};
        }
        save_state();
    }
    if (opt_.serve) registry_thread_ = std::thread([this] { registry_loop(); });
}

void Node::stop() {
    if (stop_.exchange(true)) return;
    cv_.notify_all();
    if (registry_thread_.joinable()) registry_thread_.join();
    server_.stop();
}

// --- the HTTP side

Response Node::handle(const Request& q) {
    std::vector<std::string> at;
    for (std::size_t i = 0; i < q.path.size();) {
        const auto end = std::min(q.path.find('/', i), q.path.size());
        if (end > i) at.push_back(q.path.substr(i, end - i));
        i = end + 1;
    }
    std::lock_guard<std::mutex> lk(m_);
    if (!at.empty() && at[0] != "x-nmos") return error(404, "not an NMOS resource");
    if (q.method == "OPTIONS") return {200, ""};
    if (at.size() < 2) {
        if (q.method != "GET" && q.method != "HEAD") return error(405, "read only");
        return ok(at.empty() ? arr({str("x-nmos/")}) : arr({str("connection/"), str("node/")}));
    }
    const bool node = at[1] == "node";
    if (!node && at[1] != "connection") return error(404, "no such API");
    const auto* const apis = node ? kNodeApis : kConnectionApis;
    if (at.size() == 2) {
        if (q.method != "GET" && q.method != "HEAD") return error(405, "read only");
        return ok(arr({str(std::string(apis[0]) + "/"), str(std::string(apis[1]) + "/")}));
    }
    if (at[2] != apis[0] && at[2] != apis[1]) return error(404, "no such version of this API");
    return node ? node_api(q, at) : connection_api(q, at);
}

Response Node::node_api(const Request& q, const std::vector<std::string>& at) {
    if (at.size() == 6 && at[3] == "receivers" && at[5] == "target" && find(at[4]))
        return q.method == "PUT" ? error(501, "connect with the Connection API (IS-05)") : error(405, "PUT only");
    if (at.size() > 5) return error(404, "no such resource");
    if (q.method != "GET" && q.method != "HEAD") return error(405, "read only");
    if (at.size() == 3)
        return ok(arr({str("self/"), str("sources/"), str("flows/"), str("devices/"), str("senders/"), str("receivers/")}));
    if (at[3] == "self" && at.size() == 4) return ok(obj(resources_.front().data));
    static const std::set<std::string> kinds{"sources", "flows", "devices", "senders", "receivers"};
    if (!kinds.count(at[3])) return error(404, "no such resource");
    A all;
    for (const auto& r : resources_) {
        if (r.type + "s" != at[3]) continue;
        if (at.size() == 4) all.push_back(obj(r.data));
        else if (r.id == at[4]) return ok(obj(r.data));
    }
    return at.size() == 4 ? ok(arr(all)) : error(404, "no such resource");
}

Response Node::connection_api(const Request& q, const std::vector<std::string>& at) {
    const bool get = q.method == "GET" || q.method == "HEAD";
    const auto read_only = [&](const V& v) { return get ? ok(v) : error(405, "read only"); };
    if (at.size() == 3) return read_only(arr({str("bulk/"), str("single/")}));
    if ((at[3] != "bulk" && at[3] != "single") || (at.size() > 4 && at[4] != "senders" && at[4] != "receivers")) return error(404, "no such resource");
    if (at.size() == 4) return read_only(arr({str("senders/"), str("receivers/")}));
    const bool senders = at[4] == "senders";
    if (at[3] == "bulk") {
        if (at.size() > 5) return error(404, "no such resource");
        if (q.method != "POST") return error(405, "POST only");
        return bulk(senders, q);
    }
    if (at.size() == 5) {
        A ids;
        for (const auto& e : ends_)
            if (e.sender == senders) ids.push_back(str(e.id + "/"));
        return read_only(arr(ids));
    }
    const auto e = std::find_if(ends_.begin(), ends_.end(), [&](const End& x) { return x.sender == senders && x.id == at[5]; });
    if (e == ends_.end() || at.size() > 7) return error(404, "no such resource");
    const bool typed = at[2] != "v1.0";   // transporttype came with v1.1
    if (at.size() == 6) {
        A parts{str("constraints/"), str("staged/"), str("active/")};
        if (senders) parts.push_back(str("transportfile/"));
        if (typed) parts.push_back(str("transporttype/"));
        return read_only(arr(parts));
    }
    const auto& what = at[6];
    if (what == "constraints") return read_only(constraints(*e));
    if (what == "active") return read_only(settings_json(*e, e->active, e->active_when));
    if (what == "transporttype" && typed) return read_only(str("urn:x-nmos:transport:rtp"));
    if (what == "transportfile" && senders) {
        if (!get) return error(405, "read only");
        if (std::all_of(e->active.params.begin(), e->active.params.end(), [](const Params& p) { return target(p).empty(); })) return error(404, "this sender has no address yet");
        return {200, sdp(*e), "application/sdp"};
    }
    if (what != "staged") return error(404, "no such resource");
    if (get) return ok(settings_json(*e, e->staged, e->staged_when));
    if (q.method != "PATCH") return error(405, "GET or PATCH");
    V body;
    try {
        body = json::parse(q.body);
    } catch (const std::exception& x) {
        return error(400, x.what());
    }
    return patch(*e, body, q.peer);
}

Response Node::bulk(bool senders, const Request& q) {
    V body;
    try {
        body = json::parse(q.body);
        if (!body.is_array()) throw std::invalid_argument("the body must be an array");
        for (const auto& x : body.as_array()) {
            const auto id = x.string("id");
            if (!x.is_object() || !id || !is_uuid(*id) || !x.find("params") || !x.find("params")->is_object() || x.as_object().size() != 2)
                throw std::invalid_argument("each entry must be {\"id\", \"params\"}");
        }
    } catch (const std::exception& x) {
        return error(400, x.what());
    }
    A out;
    for (const auto& x : body.as_array()) {
        const auto id = *x.string("id");
        const auto e = std::find_if(ends_.begin(), ends_.end(), [&](const End& y) { return y.sender == senders && y.id == id; });
        const auto r = e == ends_.end() ? error(404, "no such resource") : patch(*e, *x.find("params"), q.peer);
        M one{{"id", str(id)}, {"code", num(r.code)}};
        if (r.code >= 400) {
            one["error"] = str(json::parse(r.body).string("error").value_or(""));
            one["debug"] = V::null();
        }
        out.push_back(obj(std::move(one)));
    }
    return ok(arr(out));
}

// --- IS-05: staging and activation

V Node::settings_json(const End& e, const Settings& s, const Activation& a) const {
    A legs;
    for (const auto& p : s.params) legs.push_back(obj(p));
    M m{{"master_enable", flag(s.master_enable)}, {e.sender ? "receiver_id" : "sender_id", str_or_null(s.peer)}, {"transport_params", arr(std::move(legs))},
        {"activation", obj({{"mode", str_or_null(a.mode)}, {"requested_time", str_or_null(a.requested)}, {"activation_time", str_or_null(a.time)}})}};
    if (!e.sender) m["transport_file"] = obj({{"data", str_or_null(s.file)}, {"type", str_or_null(s.file_type)}});
    return obj(std::move(m));
}

V Node::constraints(const End& e) const {
    A legs;
    for (std::size_t p = 0; p < interfaces_.size(); ++p) {
        M m;
        for (const auto& [k, v] : e.staged.params[p]) m[k] = obj({});
        m[e.sender ? "source_ip" : "interface_ip"] = only({str(interfaces_[p].ip)});
        legs.push_back(obj(std::move(m)));
    }
    return arr(std::move(legs));
}

// A Receiver's transport file: checked, and its addresses taken into the parameters.
void Node::take_file(End& e, Settings& s) const {
    if (!s.file) return;
    if (s.file_type != "application/sdp") throw std::invalid_argument("transport_file.type must be application/sdp");
    const auto want = e.essence == net::Essence::Video ? st2110::FlowType::Video : st2110::FlowType::Audio;
    for (const auto& f : st2110::parse_sdp(*s.file)) {
        if (f.type != want) continue;
        if (want == st2110::FlowType::Video && f.encoding != "raw") throw std::invalid_argument("the SDP's video is " + f.encoding + "; this receiver takes uncompressed video (raw)");
        if (want == st2110::FlowType::Audio && f.encoding != "L24" && f.encoding != "L16") throw std::invalid_argument("the SDP's audio is " + f.encoding + "; this receiver takes L24 or L16");
        if (want == st2110::FlowType::Audio && f.clock_rate != 48000) throw std::invalid_argument("the SDP's audio is not at 48 kHz");
        if (want == st2110::FlowType::Audio && (f.channels < 1 || f.channels > 64)) throw std::invalid_argument("the SDP's audio has " + std::to_string(f.channels) + " channels; this receiver takes 1 to 64");
        if (want == st2110::FlowType::Video) {
            const auto is = [&](const std::string& key, const std::string& value) {
                const auto at = s.file->find(key + "=");
                if (at == std::string::npos) return;
                const auto from = at + key.size() + 1;
                const auto got = s.file->substr(from, s.file->find_first_of("; \r\n", from) - from);
                if (got != value) throw std::invalid_argument("the SDP's video has " + key + " " + got + "; this receiver takes " + value);
            };
            is("sampling", "YCbCr-4:2:2");
            is(" depth", "10");
        }
        // A file with one path is for the first of two; of a file with two, one that has one takes the first.
        for (std::size_t p = 0; p < s.params.size(); ++p) {
            auto& leg = s.params[p];
            if (p >= f.paths.size()) { leg["rtp_enabled"] = flag(false); continue; }
            const auto& from = f.paths[p];
            if (from.port < 1 || from.port > 65535) throw std::invalid_argument("the SDP has no port");
            if (!multicast(from.address)) throw std::invalid_argument("the SDP has no multicast address");
            leg["multicast_ip"] = str(from.address);
            leg["source_ip"] = ipv4(from.source) >= 0 ? str(from.source) : V::null();
            leg["destination_port"] = num(from.port);
            leg["interface_ip"] = str("auto");
            leg["rtp_enabled"] = flag(true);
        }
        return;
    }
    throw std::invalid_argument(std::string("the SDP has no ") + essence_name(e.essence) + " stream");
}

Response Node::patch(End& e, const V& body, const std::string& peer) {
    Settings s = e.staged;
    std::optional<std::string> mode, requested;
    std::optional<std::int64_t> when;
    bool activation = false;
    try {
        if (!body.is_object()) throw std::invalid_argument("the body must be an object");
        const std::string peer_key = e.sender ? "receiver_id" : "sender_id";
        const V* params = nullptr;
        for (const auto& [k, v] : body.as_object()) {
            if (k == "master_enable") {
                if (v.type() != V::Type::Bool) throw std::invalid_argument("master_enable must be true or false");
                s.master_enable = v.as_bool();
            } else if (k == peer_key) {
                if (!v.is_null() && !(v.is_string() && is_uuid(v.as_string()))) throw std::invalid_argument(k + " must be an id or null");
                s.peer = v.is_null() ? std::nullopt : std::optional(v.as_string());
            } else if (k == "transport_file" && !e.sender) {
                const auto* data = v.find("data");
                const auto* type = v.find("type");
                if (!v.is_object() || !data || !type || v.as_object().size() != 2 || data->is_null() != type->is_null() ||
                    (!data->is_null() && (!data->is_string() || !type->is_string())))
                    throw std::invalid_argument("transport_file must have \"data\" and \"type\", both strings or both null");
                s.file = data->is_null() ? std::nullopt : std::optional(data->as_string());
                s.file_type = type->is_null() ? std::nullopt : std::optional(type->as_string());
                take_file(e, s);
            } else if (k == "transport_params") {
                if (!v.is_array() || v.as_array().size() != s.params.size() || !std::all_of(v.as_array().begin(), v.as_array().end(), [](const V& x) { return x.is_object(); }))
                    throw std::invalid_argument("transport_params must be an array of as many objects as there are paths: " + std::to_string(s.params.size()));
                params = &v;
            } else if (k == "activation") {
                const auto* m = v.find("mode");
                const auto* t = v.find("requested_time");
                if (!m || v.as_object().size() != (t ? 2u : 1u)) throw std::invalid_argument("activation must have \"mode\" and may have \"requested_time\"");
                activation = true;
                if (t && !t->is_null()) {
                    if (!t->is_string() || !(when = parse_stamp(t->as_string()))) throw std::invalid_argument("requested_time must be \"<seconds>:<nanoseconds>\"");
                    requested = t->as_string();
                }
                if (!m->is_null()) {
                    if (!m->is_string()) throw std::invalid_argument("unknown activation mode");
                    mode = m->as_string();
                    if (*mode != "activate_immediate" && *mode != "activate_scheduled_absolute" && *mode != "activate_scheduled_relative")
                        throw std::invalid_argument("unknown activation mode");
                    if (*mode != "activate_immediate" && !when) throw std::invalid_argument("a scheduled activation needs a requested_time");
                }
            } else {
                throw std::invalid_argument("unknown parameter " + k);
            }
        }
        if (e.due && !(activation && !mode)) return error(423, "an activation is scheduled; set activation.mode to null to cancel it");
        // After the transport file, over which they win.
        for (std::size_t p = 0; params && p < s.params.size(); ++p)
            for (const auto& [k, v] : params->as_array()[p].as_object()) {
                if (!s.params[p].count(k)) throw std::invalid_argument("unknown transport parameter " + k);
                const bool text = v.is_string(), automatic = text && v.as_string() == "auto";
                bool good = false;
                if (k == "rtp_enabled") good = v.type() == V::Type::Bool;
                else if (k == "destination_port" || k == "source_port") {
                    const double p = v.is_number() ? v.as_number() : -1;
                    good = automatic || (p == static_cast<int>(p) && p >= (k == "source_port" ? 0 : 1) && p <= 65535);
                } else if (k == (e.sender ? "source_ip" : "interface_ip")) {
                    good = automatic || (text && v.as_string() == interfaces_[p].ip);
                } else if (k == "destination_ip") {
                    good = automatic || (text && multicast(v.as_string()));
                } else if (k == "multicast_ip") {
                    good = v.is_null() || (text && multicast(v.as_string()));
                } else {   // a Receiver's source_ip
                    good = v.is_null() || (text && ipv4(v.as_string()) >= 0);
                }
                if (!good) throw std::invalid_argument("transport parameter " + k + " cannot be " + json::dump(v));
                s.params[p][k] = v;
            }
    } catch (const std::exception& x) {
        return error(400, x.what());
    }

    const Settings before = e.staged;
    e.staged = std::move(s);
    e.staged_when = {};
    e.due.reset();
    if (!mode) return ok(settings_json(e, e.staged, e.staged_when));
    if (*mode == "activate_immediate") {
        try {
            activate(e, *mode, std::nullopt, peer);
        } catch (const std::exception& x) {
            e.staged = before;
            return error(400, x.what());
        }
        save_state();
        return ok(settings_json(e, e.staged, e.active_when));
    }
    e.due = *mode == "activate_scheduled_relative" ? now() + *when : *when;
    e.staged_when = {mode, requested, stamp(*e.due)};
    return ok(settings_json(e, e.staged, e.staged_when), 202);
}

void Node::activate(End& e, const std::string& mode, const std::optional<std::string>& requested, const std::string& peer) {
    Settings s = e.staged;
    bool listens = false, sends = false;
    for (std::size_t p = 0; p < s.params.size(); ++p) {
        auto& leg = s.params[p];
        const auto resolve = [&](const char* k, V to) {
            if (auto& v = leg.at(k); v.is_string() && v.as_string() == "auto") v = std::move(to);
        };
        if (e.sender) {
            const auto& [group, port] = opt_.senders[e.index].to[p];
            resolve("source_ip", str(interfaces_[p].ip));
            resolve("destination_ip", str(group.empty() ? kNowhere : group));
            resolve("source_port", num(5004));
            resolve("destination_port", num(port ? port : 5004));
            if (target(leg).empty()) leg["rtp_enabled"] = flag(false);   // a path without an address is one that is not there
            sends = sends || leg.at("rtp_enabled").as_bool();
        } else {
            resolve("interface_ip", str(interfaces_[p].ip));
            resolve("destination_port", num(5004));
            // A second path without an address is one that is not there.
            listens = listens || (leg.at("rtp_enabled").as_bool() && !leg.at("multicast_ip").is_null());
        }
    }
    if (!e.sender && s.master_enable && !listens && std::any_of(s.params.begin(), s.params.end(), [](const Params& p) { return p.at("rtp_enabled").as_bool(); }))
        throw std::invalid_argument("this receiver has no multicast address to listen to");
    if (e.sender && s.master_enable && !sends && std::all_of(s.params.begin(), s.params.end(), [](const Params& p) { return target(p).empty(); }))
        throw std::invalid_argument("this sender has no multicast address to send to");
    const auto text = [](const std::vector<Params>& all) {
        std::string t;
        for (const auto& p : all) t += json::dump(obj(p));
        return t;
    };
    const bool other = s.master_enable != e.active.master_enable || (s.master_enable && text(s.params) != text(e.active.params));
    e.active = std::move(s);
    e.active_when = {mode, requested, stamp(now())};
    e.staged_when = {};
    e.due.reset();
    e.file_version = new_version();
    apply(e);
    if (auto* r = find(e.id)) {
        const bool on = e.active.master_enable;
        // A Sender's receiver is only named when it sends to it alone, never in multicast.
        r->data["subscription"] = e.sender ? obj({{"receiver_id", V::null()}, {"active", flag(on)}})
                                           : obj({{"sender_id", on ? str_or_null(e.active.peer) : V::null()}, {"active", flag(on)}});
        changed(e.id);
    }
    if (!other || peer.empty()) return;
    std::string what = e.label + (e.sender ? " sends" : " connected");
    if (!e.active.master_enable) what = e.label + (e.sender ? " stopped" : " disconnected");
    else what += " to " + where(e);
    note(what + " (by " + peer + ")");
}

std::string Node::target(const Params& p) {
    const auto& ip = p.at("destination_ip").as_string();
    return ip == kNowhere ? "" : ip + ":" + json::dump(p.at("destination_port"));
}

void Node::set_output(const V* list, const std::string& peer) {
    std::lock_guard<std::mutex> lk(m_);
    struct Change { End* e; std::string body; };
    std::vector<Change> todo;
    std::vector<std::string> used;
    if (list && !list->is_array()) throw std::invalid_argument("\"output\" must be a list");
    std::size_t known = 0;
    for (auto& e : ends_) {
        if (!e.sender) continue;
        const auto& c = opt_.senders[e.index];
        const V* want = nullptr;
        if (list)
            for (const auto& x : list->as_array())
                if (x.string("kind") == essence_name(e.essence)) want = &x;
        if (want) ++known;
        bool on = list ? e.active.master_enable : std::any_of(c.to.begin(), c.to.end(), [](const auto& a) { return !a.first.empty(); });
        std::vector<std::string> to;
        for (std::size_t p = 0; p < interfaces_.size(); ++p)
            to.push_back(list ? (e.active.params[p].at("rtp_enabled").as_bool() ? target(e.active.params[p]) : "") : c.to[p].first.empty() ? "" : c.to[p].first + ":" + std::to_string(c.to[p].second));
        if (want) {
            const auto *flag_on = want->find("on"), *t = want->find("to");
            if (!flag_on || flag_on->type() != V::Type::Bool || !t || !t->is_array() || t->as_array().size() != to.size() ||
                !std::all_of(t->as_array().begin(), t->as_array().end(), [](const V& v) { return v.is_string(); }))
                throw std::invalid_argument("each stream needs \"on\" and \"to\", an address for each path");
            on = flag_on->as_bool();
            for (std::size_t p = 0; p < to.size(); ++p) to[p] = t->as_array()[p].as_string();
        }
        A legs;
        bool any = false;
        for (std::size_t p = 0; p < to.size(); ++p) {
            if (to[p].empty() && !list) { legs.push_back(obj({{"rtp_enabled", flag(true)}, {"destination_ip", str("auto")}, {"destination_port", str("auto")}})); continue; }
            if (to[p].empty()) { legs.push_back(obj({{"rtp_enabled", flag(false)}})); continue; }
            const auto a = multicast_address(to[p], c.label + ": the address");
            const std::string full = a.first + ":" + std::to_string(a.second);
            if (on && std::find(used.begin(), used.end(), full) != used.end()) throw std::invalid_argument(full + " is given twice");
            if (on) used.push_back(full);
            any = true;
            // The config's own stays "auto", so that it follows the config.
            const bool same = a == c.to[p];
            legs.push_back(obj({{"rtp_enabled", flag(true)}, {"destination_ip", str(same ? "auto" : a.first)}, {"destination_port", same ? str("auto") : num(a.second)}}));
        }
        if (on && !any) throw std::invalid_argument(c.label + " needs an address to be sent to");
        if (list && !want) continue;
        if (e.due) throw std::invalid_argument("a controller has a change of " + c.label + " scheduled");
        todo.push_back({&e, json::dump(obj({{"master_enable", flag(on)}, {"transport_params", arr(std::move(legs))}, {"activation", obj({{"mode", str("activate_immediate")}})}}))});
    }
    if (list && known != list->as_array().size()) throw std::invalid_argument("\"output\" names a stream that is not there, or one twice");
    for (auto& x : todo)
        if (const auto r = patch(*x.e, json::parse(x.body), peer); r.code != 200)
            throw std::invalid_argument(json::parse(r.body).string("error").value_or("refused"));
}

void Node::set_input(const V& list, const std::string& peer) {
    std::lock_guard<std::mutex> lk(m_);
    if (!list.is_array()) throw std::invalid_argument("\"input\" must be a list");
    std::vector<std::pair<End*, V>> todo;
    for (const auto& x : list.as_array()) {
        End* e = nullptr;
        for (auto& k : ends_)
            if (!k.sender && x.number("input") == opt_.receivers[k.index].input && x.string("kind") == essence_name(k.essence)) e = &k;
        if (!e) throw std::invalid_argument("\"input\" names one that is not there");
        const auto* to = x.find("to");
        if (!to || !to->is_array() || to->as_array().size() != interfaces_.size() || !std::all_of(to->as_array().begin(), to->as_array().end(), [](const V& v) { return v.is_string(); }))
            throw std::invalid_argument("each stream needs \"to\", an address for each path");
        if (e->due) throw std::invalid_argument("a controller has a change of " + e->label + " scheduled");
        A legs;
        bool any = false;
        for (const auto& v : to->as_array()) {
            const auto& t = v.as_string();
            if (t.empty()) { legs.push_back(obj({{"rtp_enabled", flag(false)}, {"multicast_ip", V::null()}, {"source_ip", V::null()}})); continue; }
            const auto from = t.find(" from ");
            const auto a = multicast_address(t.substr(0, from), e->label + ": the address");
            const std::string source = from == std::string::npos ? "" : t.substr(from + 6);
            if (from != std::string::npos && (ipv4(source) <= 0 || multicast(source))) throw std::invalid_argument(e->label + ": after \"from\" comes the sender's own address, like 192.0.2.10");
            any = true;
            legs.push_back(obj({{"rtp_enabled", flag(true)}, {"multicast_ip", str(a.first)}, {"destination_port", num(a.second)}, {"source_ip", source.empty() ? V::null() : str(source)}}));
        }
        // What only an SDP says of sound, in one.
        V file = V::null(), type = V::null();
        if (any && e->essence == net::Essence::Audio) {
            const double channels = x.number("channels").value_or(16), bits = x.number("bits").value_or(24);
            if (!(channels >= 1 && channels <= 64 && channels == std::floor(channels))) throw std::invalid_argument(e->label + ": the channels must be a whole number from 1 to 64");
            if (bits != 16 && bits != 24) throw std::invalid_argument(e->label + ": the sound must be 16 or 24 bit");
            std::string s = "v=0\r\no=- 1 1 IN IP4 " + address_ + "\r\ns=Entered in VALID\r\nt=0 0\r\n";
            for (const auto& leg : legs)
                if (const auto& ip = *leg.find("multicast_ip"); ip.is_string()) {
                    s += "m=audio " + json::dump(*leg.find("destination_port")) + " RTP/AVP 97\r\nc=IN IP4 " + ip.as_string() + "/64\r\na=rtpmap:97 L" + json::dump(num(bits)) + "/48000/" + json::dump(num(channels)) + "\r\n";
                    break;
                }
            file = str(s);
            type = str("application/sdp");
        }
        todo.emplace_back(e, obj({{"master_enable", flag(any)}, {"sender_id", V::null()}, {"transport_file", obj({{"data", file}, {"type", type}})},
                                  {"transport_params", arr(std::move(legs))}, {"activation", obj({{"mode", str("activate_immediate")}})}}));
    }
    for (auto& [e, body] : todo)
        if (const auto r = patch(*e, body, peer); r.code != 200)
            throw std::invalid_argument(json::parse(r.body).string("error").value_or("refused"));
}

// "233.252.0.1:5004 and 233.252.1.1:5004"; empty: nowhere.
std::string Node::where(const End& e) {
    std::string t;
    if (!e.active.master_enable) return t;
    for (const auto& p : e.active.params) {
        const auto& group = p.at(e.sender ? "destination_ip" : "multicast_ip");
        if (!p.at("rtp_enabled").as_bool() || !group.is_string()) continue;
        t += (t.empty() ? "" : " and ") + group.as_string() + ":" + json::dump(p.at("destination_port"));
    }
    return t;
}

// Hands the active settings to the port.
void Node::apply(End& e) {
    if (!e.route) return;
    net::Stream to;
    for (std::size_t i = 0; e.active.master_enable && i < e.active.params.size(); ++i) {
        const auto& p = e.active.params[i];
        const auto& group = p.at(e.sender ? "destination_ip" : "multicast_ip");
        if (!p.at("rtp_enabled").as_bool() || !group.is_string()) continue;
        net::Address a;
        a.group = group.as_string();
        a.port = static_cast<int>(p.at("destination_port").as_number());
        if (p.at("source_ip").is_string()) a.source = p.at("source_ip").as_string();
        to[i] = std::move(a);
    }
    // What the SDP says of the sound holds for the sender it is of: not once
    // the addresses were set to another one.
    std::optional<net::SoundFormat> sound;
    if (!e.sender && e.essence == net::Essence::Audio && e.active.file)
        for (const auto& f : st2110::parse_sdp(*e.active.file)) {
            if (f.type != st2110::FlowType::Audio) continue;
            const bool its = std::any_of(to.begin(), to.end(), [&](const auto& a) {
                return a && std::any_of(f.paths.begin(), f.paths.end(), [&](const auto& p) { return p.address == a->group && p.port == a->port; });
            });
            if (its) sound = net::SoundFormat{f.channels, f.encoding == "L16" ? 16 : 24, f.ptime_ms.value_or(0)};
            break;
        }
    e.route->set(e.essence, std::move(to), sound);
}

double Node::tick() {
    if (opt_.clock) set_clock(opt_.clock());
    std::lock_guard<std::mutex> lk(m_);
    double next = 0.1;
    for (auto& e : ends_) {
        if (!e.due) continue;
        const double left = static_cast<double>(*e.due - now()) * 1e-9;
        if (left > 0) { next = std::min(next, left); continue; }
        const auto when = e.staged_when;
        try {
            activate(e, *when.mode, when.requested, "a scheduled activation");
            save_state();
        } catch (const std::exception& x) {
            e.due.reset();
            e.staged_when = {};
            note(e.label + ": the scheduled activation failed: " + x.what());
        }
    }
    return next;
}

std::string Node::sdp(const End& e) const {
    const auto& c = opt_.senders[e.index];
    const auto& f = c.format;
    const auto& legs = e.active.params;
    const bool two = std::count_if(legs.begin(), legs.end(), [](const Params& p) { return !target(p).empty(); }) > 1;
    std::string session;   // a number of the sender's own
    for (const char d : e.id.substr(0, 8)) session += std::to_string((d <= '9' ? d - '0' : d - 'a' + 10) % 10);
    if (session[0] == '0') session[0] = '1';
    std::string s = "v=0\r\no=- " + session + " " + std::to_string(e.file_version / 1000000) + " IN IP4 " + legs[0].at("source_ip").as_string() + "\r\ns=" + c.label + "\r\nt=0 0\r\n";
    if (two) s += "a=group:DUP primary secondary\r\n";
    const std::string rate = std::to_string(f.fps_num) + (f.fps_den != 1 ? "/" + std::to_string(f.fps_den) : "");
    const auto upper = [](std::string t) {
        for (auto& ch : t) ch = static_cast<char>(ch >= 'a' && ch <= 'f' ? ch - 'a' + 'A' : ch);
        return t;
    };
    for (std::size_t i = 0; i < legs.size(); ++i) {
        const auto& p = legs[i];
        if (target(p).empty()) continue;
        const std::string from = p.at("source_ip").as_string(), to = p.at("destination_ip").as_string();
        const std::string pt = std::to_string(c.payload_type);
        s += std::string("m=") + (c.essence == net::Essence::Audio ? "audio" : "video") + " " + json::dump(p.at("destination_port")) + " RTP/AVP " + pt + "\r\n";
        s += "c=IN IP4 " + to + "/64\r\na=source-filter: incl IN IP4 " + to + " " + from + "\r\n";
        if (c.essence == net::Essence::Video) {
            s += "a=rtpmap:" + pt + " raw/90000\r\na=fmtp:" + pt + " sampling=YCbCr-4:2:2; width=" + std::to_string(f.width) + "; height=" + std::to_string(f.height) +
                 "; exactframerate=" + rate + (f.interlaced ? "; interlace" : "") +
                 "; depth=10; TCS=SDR; colorimetry=BT709; PM=" + c.packing + "; SSN=ST2110-20:2017; TP=" + c.sender_type + "\r\n";
        } else if (c.essence == net::Essence::Audio) {
            char b[120];
            std::snprintf(b, sizeof b, "a=rtpmap:%s L24/48000/%d\r\na=fmtp:%s channel-order=SMPTE2110.(U%02d)\r\na=ptime:%g\r\n", pt.c_str(), c.channels, pt.c_str(), c.channels, c.ptime_ms);
            s += b;
        } else {
            s += "a=rtpmap:" + pt + " smpte291/90000\r\na=fmtp:" + pt + " DID_SDID={0x60,0x60}; VPID_Code=" + std::to_string(vpid_code(f)) + "; SSN=ST2110-40:2018; exactframerate=" + rate + "\r\n";
        }
        if (clock_) s += "a=ts-refclk:ptp=IEEE1588-2008:" + upper(clock_->grandmaster) + ":" + std::to_string(clock_->domain) + "\r\n";
        else s += "a=ts-refclk:localmac=" + upper(interfaces_[i].mac) + "\r\n";
        s += "a=mediaclk:direct=0\r\n";
        if (two) s += i ? "a=mid:secondary\r\n" : "a=mid:primary\r\n";
    }
    return s;
}

// --- the registry

void Node::set_registry(const std::optional<std::string>& text) {
    const auto url = text && !text->empty() ? std::optional(base_url(*text)) : text;
    std::lock_guard<std::mutex> lk(m_);
    page_registry_ = url;
    auto list = url ? (url->empty() ? std::vector<std::string>{} : std::vector{*url}) : opt_.registries;
    save_state();
    if (list == registries_) return;
    registries_ = std::move(list);
    ++generation_;
    cv_.notify_all();
}

void Node::set_state(const std::string& state, const std::string& error) {
    std::string say;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (state == state_ && error == error_) return;
        if (state != state_) since_ns_ = now();
        if (state == "registered") say = "registered with " + url_ + " (" + api_ + ")";
        else if (!error.empty() && error != error_) say = "registry " + url_ + ": " + error;
        state_ = state;
        error_ = error;
    }
    if (!say.empty()) note(say);
}

bool Node::wait(double until, unsigned generation, std::optional<std::int64_t> seen) {
    std::unique_lock<std::mutex> lk(m_);
    while (!stop_ && generation == generation_ && (!seen || *seen == last_version_)) {
        const double left = until - now_s();
        if (left <= 0) return true;
        cv_.wait_for(lk, std::chrono::duration<double>(std::min(left, 0.5)));
    }
    return false;
}

std::optional<System> Node::system() const {
    std::lock_guard<std::mutex> lk(m_);
    return system_;
}

// IS-09: asked of each server in turn, once; again later, less and less often, until one answers.
void Node::ask_system() {
    if (opt_.systems.empty() || now_s() < system_at_) return;
    std::string why;
    for (const auto& base : opt_.systems) {
        const auto a = request("GET", base, "/x-nmos/system/v1.0/global", nullptr, opt_.timeout_s, &stop_);
        if (stop_) return;
        if (a.code != 200) { why = base + ": " + words(a); continue; }
        try {
            const auto v = json::parse(a.body);
            const auto number = [&](const char* group, const char* key, int lo, int hi) {
                const auto* g = v.find(group);
                const auto x = g ? g->number(key) : std::nullopt;
                if (!x || *x != std::floor(*x) || *x < lo || *x > hi) throw std::invalid_argument(std::string(group) + "." + key + " is missing or out of range");
                return static_cast<int>(*x);
            };
            System s;
            s.id = v.string("id").value_or("");
            s.version = v.string("version").value_or("");
            s.label = v.string("label").value_or("");
            s.heartbeat_s = number("is04", "heartbeat_interval", 1, 1000);
            s.ptp_domain = number("ptp", "domain_number", 0, 127);
            s.announce_receipt_timeout = number("ptp", "announce_receipt_timeout", 2, 10);
            std::string say = "the plant's system server " + base + (s.label.empty() ? "" : " (" + s.label + ")") + ": heartbeats every " + std::to_string(s.heartbeat_s) + " s, PTP domain " + std::to_string(s.ptp_domain);
            std::lock_guard<std::mutex> lk(m_);
            const std::string seen = s.id + " " + s.version;
            if (!system_seen_.empty() && system_seen_ != seen) say += "; its settings changed since VALID last asked";
            system_seen_ = seen;
            system_ = std::move(s);
            system_error_.clear();
            system_at_ = now_s() + 1e12;   // until the next start
            save_state();
            note(say);
            if (clock_ && clock_->domain != system_->ptp_domain) note("PTP runs in domain " + std::to_string(clock_->domain) + ", not in that one");
            return;
        } catch (const std::exception& x) { why = base + ": " + x.what(); }
    }
    std::lock_guard<std::mutex> lk(m_);
    if (system_error_ != why) note("the plant's system server does not answer: " + why);
    system_error_ = why;
    system_at_ = now_s() + system_backoff_;
    system_backoff_ = std::min(2 * system_backoff_, 60.0);
}

void Node::unregister() {
    if (registered_.empty() || registered_at_.empty()) return;
    std::vector<std::pair<std::string, std::string>> all;
    std::string api;
    {
        std::lock_guard<std::mutex> lk(m_);
        for (auto r = resources_.rbegin(); r != resources_.rend(); ++r)
            if (registered_.count(r->id)) all.emplace_back(r->type, r->id);
        api = api_;
    }
    for (const auto& [type, id] : all)   // children first
        if (!request("DELETE", registered_at_, "/x-nmos/registration/" + api + "/resource/" + type + "s/" + id, nullptr, 1.0).code) break;
    registered_.clear();
    registered_at_.clear();
}

void Node::registry_loop() {
    std::size_t at = 0, failed = 0;
    unsigned seen = 0;
    while (!stop_) {
        ask_system();
        std::vector<std::string> list;
        unsigned generation;
        {
            std::lock_guard<std::mutex> lk(m_);
            list = registries_;
            generation = generation_;
        }
        if (generation != seen) {
            unregister();
            seen = generation;
            at = failed = 0;
            backoff_ = 1;
            quick_drops_ = 0;
            not_before_ = 0;
            std::lock_guard<std::mutex> lk(m_);
            refused_.clear();
            drops_ = 0;
            url_.clear();
            error_.clear();
            state_ = "connecting";
        }
        if (list.empty()) {
            set_state("off");
            wait(std::min(now_s() + 3600, opt_.systems.empty() ? 1e18 : system_at_), generation);
            continue;
        }
        const auto how = session(list[at], generation);
        if (how != Outcome::Trouble) { failed = 0; continue; }
        at = (at + 1) % list.size();
        if (++failed >= list.size()) {   // none of them
            failed = 0;
            wait(now_s() + backoff_, generation);
            backoff_ = std::min(2 * backoff_, 15.0);
        }
    }
    unregister();
}

// With one registry, until it fails.
Node::Outcome Node::session(const std::string& base, unsigned generation) {
    const auto left = [&] {
        std::lock_guard<std::mutex> lk(m_);
        return stop_ || generation != generation_;
    };
    bool failed;
    {
        std::lock_guard<std::mutex> lk(m_);
        url_ = base;
        failed = state_ == "failed";
    }
    if (registered_.empty() && !failed) set_state("connecting");
    const auto trouble = [&](const std::string& why) {
        if (left()) return Outcome::Left;
        set_state("failed", why);
        return Outcome::Trouble;
    };

    const auto apis = request("GET", base, "/x-nmos/registration/", nullptr, opt_.timeout_s, &stop_);
    if (!apis.code || apis.code >= 500) return trouble(words(apis));
    std::string api = "v1.3";   // where the registry does not say
    if (apis.code == 200) try {
        const auto v = json::parse(apis.body);
        std::string offered;
        bool two = false, three = false;
        for (const auto& x : v.as_array()) {
            std::string n = x.as_string();
            if (!n.empty() && n.back() == '/') n.pop_back();
            offered += (offered.empty() ? "" : ", ") + n;
            two = two || n == "v1.2";
            three = three || n == "v1.3";
        }
        if (!two && !three) return trouble("it offers " + (offered.empty() ? "no version" : offered) + " of the registration API; VALID needs v1.2 or v1.3");
        if (!three) api = "v1.2";
    } catch (const std::exception&) { return trouble("it does not answer as a registry"); }
    {
        const auto address = opt_.address.empty() ? local_address_towards(base) : std::string();
        std::lock_guard<std::mutex> lk(m_);
        if (api_ != api) registered_.clear();
        api_ = api;
        set_address(address);
    }

    const std::string root = "/x-nmos/registration/" + api;
    const auto send = [&](const std::string& method, const std::string& path, const std::string* body, const std::string& what) {
        auto r = request(method, base, path, body, opt_.timeout_s, &stop_);
        if (what.empty() && r.code == 200) return r;   // a heartbeat like the others
        std::lock_guard<std::mutex> lk(m_);
        log_.push_back(stamp(now()) + " " + method + " " + (what.empty() ? "heartbeat" : what) + ": " + (r.code && r.code < 300 ? "HTTP " + std::to_string(r.code) : words(r)));
        if (log_.size() > 100) log_.pop_front();
        return r;
    };
    const auto dropped = [&](const std::string& why) {
        const double t = now_s();
        quick_drops_ = full_since_ > 0 && t - full_since_ > 30 ? 0 : std::min(quick_drops_ + 1, 5);
        not_before_ = quick_drops_ ? t + std::min(30.0, std::pow(2.0, quick_drops_)) : 0;
        full_since_ = 0;
        registered_.clear();
        {
            std::lock_guard<std::mutex> lk(m_);
            ++drops_;
            refused_.clear();
        }
        set_state("dropped", why);
    };

    double beat = 0;                // when the next heartbeat is due: at once after a change of registry
    bool cleared = false;           // an old registration of ours was removed
    for (;;) {
        ask_system();
        if (left()) return Outcome::Left;
        const double heartbeat_s = [&] { std::lock_guard<std::mutex> lk(m_); return system_ ? system_->heartbeat_s : opt_.heartbeat_s; }();
        Resource r;                 // the next to send
        double next = std::min(now_s() + 3600, opt_.systems.empty() ? 1e18 : system_at_);
        std::int64_t seen;
        std::string node, check;    // check: a refused resource to look into
        std::vector<std::pair<std::string, std::string>> refers;
        {
            std::lock_guard<std::mutex> lk(m_);
            seen = last_version_;
            node = resources_.front().id;
            for (const auto& x : resources_) {
                const auto has = registered_.find(x.id);
                if (has != registered_.end() && has->second == x.version) continue;
                if (const auto no = refused_.find(x.id); no != refused_.end() && no->second.version == x.version && !no->second.ready) {
                    if (no->second.tries >= kTries) continue;
                    if (no->second.again_at > now_s()) { next = std::min(next, no->second.again_at); continue; }
                    check = x.id;
                    for (const auto& [key, type] : {std::pair("node_id", "node"), std::pair("device_id", "device"), std::pair("source_id", "source"), std::pair("flow_id", "flow")})
                        if (const auto id = x.data.find(key); id != x.data.end() && id->second.is_string()) refers.emplace_back(type, id->second.as_string());
                    break;
                }
                r = x;
                break;
            }
        }
        const bool known = registered_.count(node) != 0;

        if (known && now_s() >= beat) {
            const auto a = send("POST", root + "/health/nodes/" + node, nullptr, "");
            if (a.code == 404) { dropped("it no longer knows this device"); continue; }
            if (a.code != 200) return trouble(words(a));
            beat = now_s() + heartbeat_s;
            registered_at_ = base;
            continue;
        }
        if (known) next = std::min(next, beat);

        if (!check.empty()) {
            // Does the registry have what this one refers to?
            bool gone = false;
            for (const auto& [type, id] : refers) {
                const auto a = send("GET", root + "/resource/" + type + "s/" + id, nullptr, type + " " + id);
                if (!a.code || a.code >= 500) return trouble(words(a));
                if (a.code != 404) continue;
                if (type == "node") { gone = true; break; }
                registered_.erase(id);
                std::lock_guard<std::mutex> lk(m_);
                if (const auto no = refused_.find(id); no != refused_.end() && no->second.tries < kTries) no->second.ready = true;
            }
            if (gone) { dropped("it no longer knows this device"); continue; }
            std::lock_guard<std::mutex> lk(m_);
            if (const auto no = refused_.find(check); no != refused_.end()) no->second.ready = true;
            continue;
        }

        if (r.id.empty()) {         // nothing to send
            if (full_since_ <= 0) full_since_ = now_s();
            backoff_ = 1;
            set_state("registered");
            wait(next, generation, seen);
            continue;
        }
        if (!known && now_s() < not_before_) {
            wait(not_before_, generation);
            continue;
        }
        const std::string body = json::dump(obj({{"type", str(r.type)}, {"data", obj(r.data)}}));
        const auto a = send("POST", root + "/resource", &body, r.type + " " + r.id);
        if (!a.code || a.code >= 500) return trouble(words(a));
        if (a.code == 200 || a.code == 201) {
            if (r.type == "node" && !known) {
                registered_at_ = base;
                if (a.code == 200 && !cleared) {
                    // It still had us from before, perhaps with things we no longer have.
                    cleared = true;
                    const auto d = send("DELETE", root + "/resource/nodes/" + r.id, nullptr, "node " + r.id);
                    if (!d.code || d.code >= 500) return trouble(words(d));
                    continue;
                }
                beat = now_s() + heartbeat_s;
            }
            registered_[r.id] = r.version;
            std::lock_guard<std::mutex> lk(m_);
            refused_.erase(r.id);
            continue;
        }
        if (a.code == 409 && !cleared) {   // registered in another version of the API
            cleared = true;
            std::string where = a.headers.count("location") ? a.headers.at("location") : "";
            if (const auto scheme = where.find("://"); scheme != std::string::npos) {
                const auto path = where.find('/', scheme + 3);
                where = path == std::string::npos ? "" : where.substr(path);
            }
            if (where.starts_with("/x-nmos/registration/") && where.find(r.id) != std::string::npos) {
                const auto d = send("DELETE", where, nullptr, r.type + " " + r.id);
                if (!d.code || d.code >= 500) return trouble(words(d));
                continue;
            }
        }
        if (r.type == "node") return trouble("it refuses this device: " + words(a));
        std::string say;
        {
            std::lock_guard<std::mutex> lk(m_);
            auto& no = refused_[r.id];
            if (no.version != r.version) no = {};
            no.version = r.version;
            no.ready = false;
            ++no.tries;
            no.again_at = now_s() + opt_.retry_s;
            no.why = words(a);
            if (no.tries == 1 || no.tries == kTries)
                say = "registry " + url_ + " refuses the " + r.type + " \"" + r.data.at("label").as_string() + "\"" + (no.tries == 1 ? ": " + no.why : " for good: " + no.why);
        }
        if (!say.empty()) note(say);
    }
}

std::string Node::status_json() const {
    std::lock_guard<std::mutex> lk(m_);
    A refused, ends, configured, log;
    for (const auto& r : resources_)
        if (const auto no = refused_.find(r.id); no != refused_.end())
            refused.push_back(obj({{"type", str(r.type)}, {"label", r.data.at("label")}, {"why", str(no->second.why)}, {"final", flag(no->second.tries >= kTries)}}));
    for (const auto& e : ends_) {
        const auto to = where(e);
        M x{{"label", str(e.label)}, {"sender", flag(e.sender)}, {"kind", str(essence_name(e.essence))}, {"active", flag(!to.empty())},
            {"address", to.empty() ? V::null() : str(to)}, {"scheduled", flag(e.due.has_value())}};
        if (e.sender) {   // by path; "": not sent on it
            A now, first;
            for (const auto& p : e.active.params) now.push_back(str(p.at("rtp_enabled").as_bool() ? target(p) : ""));
            for (const auto& [group, port] : opt_.senders[e.index].to) first.push_back(str(group.empty() ? "" : group + ":" + std::to_string(port)));
            x["on"] = flag(e.active.master_enable);
            x["to"] = arr(std::move(now));
            x["configured_to"] = arr(std::move(first));
        }
        else {
            A now;
            for (const auto& p : e.active.params) {
                const auto &ip = p.at("multicast_ip"), &from = p.at("source_ip");
                const bool on = e.active.master_enable && p.at("rtp_enabled").as_bool() && ip.is_string();
                now.push_back(str(!on ? "" : ip.as_string() + ":" + json::dump(p.at("destination_port")) + (from.is_string() ? " from " + from.as_string() : "")));
            }
            x["input"] = num(opt_.receivers[e.index].input);
            if (e.essence == net::Essence::Audio && e.active.file) try {   // null: not known
                const auto flows = st2110::parse_sdp(*e.active.file);
                for (const auto& f : flows)
                    if (f.channels) { x["channels"] = num(f.channels); x["bits"] = num(f.encoding == "L16" ? 16 : 24); break; }
            } catch (const std::exception&) {}
            x["to"] = arr(std::move(now));
        }
        ends.push_back(obj(std::move(x)));
    }
    V system = V::null();
    if (!opt_.systems.empty())
        system = system_ ? obj({{"label", str(system_->label)}, {"heartbeat_s", num(system_->heartbeat_s)}, {"ptp_domain", num(system_->ptp_domain)}, {"announce_receipt_timeout", num(system_->announce_receipt_timeout)}})
                         : obj({{"error", str(system_error_)}});
    for (const auto& u : opt_.registries) configured.push_back(str(u));
    for (const auto& l : log_) log.push_back(str(l));
    return json::dump(obj({{"enabled", flag(opt_.serve)}, {"state", str(state_)}, {"error", str(error_)}, {"registry", str(url_)}, {"api", str(api_)},
                           {"seconds", since_ns_ ? num(std::floor(static_cast<double>(now() - since_ns_) * 1e-9)) : V::null()}, {"drops", num(static_cast<double>(drops_))},
                           {"system", system}, {"paths", num(static_cast<double>(interfaces_.size()))}, {"set_on_page", flag(page_registry_.has_value())}, {"configured", arr(configured)}, {"address", str(address_)}, {"port", num(server_.port())},
                           {"refused", arr(refused)}, {"connections", arr(ends)}, {"log", arr(log)}}));
}

}  // namespace valid::nmos
