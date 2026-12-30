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

const char* essence_name(net::Essence e) { return e == net::Essence::Video ? "video" : "audio"; }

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
        M x{{"master_enable", flag(e.active.master_enable)}, {"peer", str_or_null(e.active.peer)}, {"params", obj(e.active.params)},
            {"file", str_or_null(e.active.file)}, {"file_type", str_or_null(e.active.file_type)}};
        // Another address in the configuration wins over what was active.
        if (e.sender) x["configured"] = str(opt_.senders[e.index].group_address + ":" + std::to_string(opt_.senders[e.index].port));
        ends[e.key] = obj(std::move(x));
    }
    M all{{"ids", obj(std::move(ids))}, {"connections", obj(std::move(ends))}};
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
    interface_ = interface_of(opt_.interface.empty() ? address_ : opt_.interface);
    if (!opt_.interface_ip.empty()) interface_.ip = opt_.interface_ip;
    if (!opt_.interface_mac.empty()) interface_.mac = opt_.interface_mac;
    if (interface_.ip.empty()) interface_.ip = address_;
    if (interface_.name.empty()) interface_.name = opt_.interface.empty() || ipv4(opt_.interface) >= 0 ? "eth0" : opt_.interface;
    const std::string node = id_of("node"), device = id_of("device");
    if (interface_.mac.empty()) {   // not known: one of our own making, marked as such (02)
        interface_.mac = "02-" + node.substr(0, 2) + "-" + node.substr(2, 2) + "-" + node.substr(4, 2) + "-" + node.substr(6, 2) + "-" + node.substr(9, 2);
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
        return obj({{"urn:x-nmos:tag:grouphint/v1.0", arr({str(group + ":" + (e == net::Essence::Video ? "Video" : "Audio"))})}});
    };

    A versions;
    for (const auto* v : kNodeApis) versions.push_back(str(v));
    M clock{{"name", str("clk0")}, {"ref_type", str("internal")}};
    if (clock_)
        clock = {{"name", str("clk0")}, {"ref_type", str("ptp")}, {"traceable", flag(clock_->traceable)}, {"version", str("IEEE1588-2008")},
                 {"gmid", str(clock_->grandmaster)}, {"locked", flag(clock_->locked)}};
    add("node", node, opt_.label, "VALID lip-sync analyzer",
        {{"href", str(api_base() + "/")}, {"caps", obj({})}, {"services", arr({})}, {"clocks", arr({obj(clock)})},
         {"api", obj({{"versions", arr(versions)}, {"endpoints", arr({obj({{"host", str(address_)}, {"port", num(server_.port())}, {"protocol", str("http")}})})}})},
         {"interfaces", arr({obj({{"name", str(interface_.name)}, {"chassis_id", str(interface_.mac)}, {"port_id", str(interface_.mac)}})})}});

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
            const bool video = s.essence == net::Essence::Video;
            const std::string source = id_of("source/" + s.key), flow = id_of("flow/" + s.key), format = std::string("urn:x-nmos:format:") + essence_name(s.essence);
            const V rate = obj({{"numerator", num(s.fps_num)}, {"denominator", num(s.fps_den)}});
            M d{{"device_id", str(device)}};
            if (type[1] == 'o') {   // source
                d["format"] = str(format);
                d["caps"] = obj({});
                d["parents"] = arr({});
                d["clock_name"] = str("clk0");
                if (video) {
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
                        return obj({{"name", str(name)}, {"width", num(width)}, {"height", num(s.height)}, {"bit_depth", num(10)}});
                    };
                    d["grain_rate"] = rate;
                    d["media_type"] = str("video/raw");
                    d["frame_width"] = num(s.width);
                    d["frame_height"] = num(s.height);
                    d["interlace_mode"] = str(s.interlaced ? "interlaced_tff" : "progressive");
                    d["colorspace"] = str("BT709");
                    d["transfer_characteristic"] = str("SDR");
                    d["components"] = arr({part("Y", s.width), part("Cb", s.width / 2), part("Cr", s.width / 2)});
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
                d["interface_bindings"] = arr({str(interface_.name)});
                d["subscription"] = obj({{"receiver_id", V::null()}, {"active", flag(e.active.master_enable)}});
                d["tags"] = grouped(s.group, s.essence);
                add(type, e.id, s.label, "", std::move(d));
            }
        }
    for (const auto& e : ends_) {
        if (e.sender) continue;
        const auto& r = opt_.receivers[e.index];
        const bool video = r.essence == net::Essence::Video;
        add("receiver", e.id, r.label, "",
            {{"device_id", str(device)}, {"transport", str("urn:x-nmos:transport:rtp.mcast")}, {"format", str(std::string("urn:x-nmos:format:") + essence_name(r.essence))},
             {"caps", obj({{"media_types", video ? arr({str("video/raw")}) : arr({str("audio/L24"), str("audio/L16")})}})},
             {"interface_bindings", arr({str(interface_.name)})}, {"tags", grouped(r.group, r.essence)},
             {"subscription", obj({{"sender_id", e.active.master_enable ? str_or_null(e.active.peer) : V::null()}, {"active", flag(e.active.master_enable)}})}});
    }
    cv_.notify_all();
}

void Node::set_address(const std::string& address) {
    if (address.empty() || address == address_) return;
    address_ = address;
    if (!started_) return;
    build();
    for (auto& e : ends_)   // "auto" and the SDPs follow the interface
        if (e.sender) {
            e.active.params["source_ip"] = str(interface_.ip);
            e.staged.params["source_ip"] = str("auto");
            e.file_version = new_version();
            apply(e);
        } else {
            e.active.params["interface_ip"] = str(interface_.ip);
            e.staged.params["interface_ip"] = str("auto");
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
    M c{{"name", str("clk0")}, {"ref_type", str("internal")}};
    if (clock_)
        c = {{"name", str("clk0")}, {"ref_type", str("ptp")}, {"traceable", flag(clock_->traceable)}, {"version", str("IEEE1588-2008")},
             {"gmid", str(clock_->grandmaster)}, {"locked", flag(clock_->locked)}};
    find(id_of("node"))->data["clocks"] = arr({obj(c)});
    changed(id_of("node"));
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
        server_.start(opt_.host, opt_.port);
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
        build();   // the interface is known from here on
        for (auto& e : ends_) {
            std::string configured;
            if (e.sender) {
                const auto& s = opt_.senders[e.index];
                configured = s.group_address + ":" + std::to_string(s.port);
                e.staged.master_enable = true;
                e.staged.params = {{"source_ip", str("auto")}, {"destination_ip", str("auto")}, {"source_port", str("auto")}, {"destination_port", str("auto")}, {"rtp_enabled", flag(true)}};
            } else {
                e.staged.params = {{"source_ip", V::null()}, {"multicast_ip", V::null()}, {"interface_ip", str("auto")}, {"destination_port", str("auto")}, {"rtp_enabled", flag(true)}};
            }
            const Settings fresh = e.staged;
            const auto* all = saved_.find("connections");
            if (const auto* was = all ? all->find(e.key) : nullptr; was && (!e.sender || was->string("configured") == configured)) try {
                e.staged.master_enable = was->find("master_enable")->as_bool();
                e.staged.peer = was->string("peer");
                for (auto& [k, v] : e.staged.params)
                    if (const auto* x = was->find("params")->find(k)) v = *x;
                e.staged.file = was->string("file");
                e.staged.file_type = was->string("file_type");
                // The machine may have another address by now.
                e.staged.params[e.sender ? "source_ip" : "interface_ip"] = str("auto");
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
    registry_thread_ = std::thread([this] { registry_loop(); });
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
    M m{{"master_enable", flag(s.master_enable)}, {e.sender ? "receiver_id" : "sender_id", str_or_null(s.peer)}, {"transport_params", arr({obj(s.params)})},
        {"activation", obj({{"mode", str_or_null(a.mode)}, {"requested_time", str_or_null(a.requested)}, {"activation_time", str_or_null(a.time)}})}};
    if (!e.sender) m["transport_file"] = obj({{"data", str_or_null(s.file)}, {"type", str_or_null(s.file_type)}});
    return obj(std::move(m));
}

V Node::constraints(const End& e) const {
    M m;
    for (const auto& [k, v] : e.staged.params) m[k] = obj({});
    m[e.sender ? "source_ip" : "interface_ip"] = obj({{"enum", arr({str(interface_.ip)})}});
    return arr({obj(std::move(m))});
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
        if (f.port < 1 || f.port > 65535) throw std::invalid_argument("the SDP has no port");
        if (!multicast(f.address)) throw std::invalid_argument("the SDP has no multicast address");
        s.params["multicast_ip"] = str(f.address);
        s.params["source_ip"] = ipv4(f.source) >= 0 ? str(f.source) : V::null();
        s.params["destination_port"] = num(f.port);
        s.params["interface_ip"] = str("auto");
        s.params["rtp_enabled"] = flag(true);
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
                if (!v.is_array() || v.as_array().size() != 1 || !v.as_array()[0].is_object())
                    throw std::invalid_argument("transport_params must be an array of one object: there is one path");
                params = &v.as_array()[0];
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
        if (params)
            for (const auto& [k, v] : params->as_object()) {
                if (!s.params.count(k)) throw std::invalid_argument("unknown transport parameter " + k);
                const bool text = v.is_string(), automatic = text && v.as_string() == "auto";
                bool good = false;
                if (k == "rtp_enabled") good = v.type() == V::Type::Bool;
                else if (k == "destination_port" || k == "source_port") {
                    const double p = v.is_number() ? v.as_number() : -1;
                    good = automatic || (p == static_cast<int>(p) && p >= (k == "source_port" ? 0 : 1) && p <= 65535);
                } else if (k == (e.sender ? "source_ip" : "interface_ip")) {
                    good = automatic || (text && v.as_string() == interface_.ip);
                } else if (k == "destination_ip") {
                    good = automatic || (text && multicast(v.as_string()));
                } else if (k == "multicast_ip") {
                    good = v.is_null() || (text && multicast(v.as_string()));
                } else {   // a Receiver's source_ip
                    good = v.is_null() || (text && ipv4(v.as_string()) >= 0);
                }
                if (!good) throw std::invalid_argument("transport parameter " + k + " cannot be " + json::dump(v));
                s.params[k] = v;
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
    const auto resolve = [&](const char* k, V to) {
        if (auto& v = s.params.at(k); v.is_string() && v.as_string() == "auto") v = std::move(to);
    };
    if (e.sender) {
        const auto& c = opt_.senders[e.index];
        resolve("source_ip", str(interface_.ip));
        resolve("destination_ip", str(c.group_address));
        resolve("source_port", num(5004));
        resolve("destination_port", num(c.port));
    } else {
        resolve("interface_ip", str(interface_.ip));
        resolve("destination_port", num(5004));
        if (s.master_enable && s.params.at("rtp_enabled").as_bool() && s.params.at("multicast_ip").is_null())
            throw std::invalid_argument("this receiver has no multicast address to listen to");
    }
    const bool other = s.master_enable != e.active.master_enable || (s.master_enable && json::dump(obj(s.params)) != json::dump(obj(e.active.params)));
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
    else what += " to " + e.active.params.at(e.sender ? "destination_ip" : "multicast_ip").as_string() + ":" + json::dump(e.active.params.at("destination_port"));
    note(what + " (by " + peer + ")");
}

// Hands the active settings to the port.
void Node::apply(End& e) {
    if (!e.route) return;
    const auto& p = e.active.params;
    if (!e.active.master_enable || !p.at("rtp_enabled").as_bool()) { e.route->set(e.essence, std::nullopt); return; }
    net::Address a;
    a.group = p.at(e.sender ? "destination_ip" : "multicast_ip").as_string();
    a.port = static_cast<int>(p.at("destination_port").as_number());
    if (p.at("source_ip").is_string()) a.source = p.at("source_ip").as_string();
    e.route->set(e.essence, std::move(a));
}

double Node::tick() {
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
    const auto& p = e.active.params;
    const std::string from = p.at("source_ip").as_string(), to = p.at("destination_ip").as_string();
    const bool video = c.essence == net::Essence::Video;
    std::string session;   // a number of the sender's own
    for (const char d : e.id.substr(0, 8)) session += std::to_string((d <= '9' ? d - '0' : d - 'a' + 10) % 10);
    if (session[0] == '0') session[0] = '1';
    std::string s = "v=0\r\no=- " + session + " " + std::to_string(e.file_version / 1000000) + " IN IP4 " + from + "\r\ns=" + opt_.label + " " + c.label + "\r\nt=0 0\r\n";
    const std::string pt = video ? "96" : "97";
    s += "m=" + std::string(essence_name(c.essence)) + " " + json::dump(p.at("destination_port")) + " RTP/AVP " + pt + "\r\n";
    s += "c=IN IP4 " + to + "/64\r\na=source-filter: incl IN IP4 " + to + " " + from + "\r\n";
    if (video) {
        s += "a=rtpmap:96 raw/90000\r\na=fmtp:96 sampling=YCbCr-4:2:2; width=" + std::to_string(c.width) + "; height=" + std::to_string(c.height) +
             "; exactframerate=" + std::to_string(c.fps_num) + (c.fps_den != 1 ? "/" + std::to_string(c.fps_den) : "") + (c.interlaced ? "; interlace" : "") +
             "; depth=10; TCS=SDR; colorimetry=BT709; PM=" + c.packing + "; SSN=ST2110-20:2017; TP=" + c.sender_type + "\r\n";
    } else {
        char b[96];
        std::snprintf(b, sizeof b, "a=rtpmap:97 L24/48000/%d\r\na=fmtp:97 channel-order=SMPTE2110.(U%02d)\r\na=ptime:%g\r\n", c.channels, c.channels, c.ptime_ms);
        s += b;
    }
    if (clock_) {
        std::string gm = clock_->grandmaster;
        for (auto& ch : gm) ch = static_cast<char>(ch >= 'a' && ch <= 'f' ? ch - 'a' + 'A' : ch);
        s += "a=ts-refclk:ptp=IEEE1588-2008:" + gm + ":" + std::to_string(clock_->domain) + "\r\n";
    } else {
        std::string mac = interface_.mac;
        for (auto& ch : mac) ch = static_cast<char>(ch >= 'a' && ch <= 'f' ? ch - 'a' + 'A' : ch);
        s += "a=ts-refclk:localmac=" + mac + "\r\n";
    }
    return s + "a=mediaclk:direct=0\r\n";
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
            wait(now_s() + 3600, generation);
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
        if (left()) return Outcome::Left;
        Resource r;                 // the next to send
        double next = now_s() + 3600;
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
            beat = now_s() + opt_.heartbeat_s;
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
                beat = now_s() + opt_.heartbeat_s;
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
        const auto& p = e.active.params;
        const bool on = e.active.master_enable && p.at("rtp_enabled").as_bool();
        ends.push_back(obj({{"label", str(e.label)}, {"sender", flag(e.sender)}, {"kind", str(essence_name(e.essence))}, {"active", flag(on)},
                            {"address", on ? str(p.at(e.sender ? "destination_ip" : "multicast_ip").as_string() + ":" + json::dump(p.at("destination_port"))) : V::null()},
                            {"source", on ? p.at("source_ip") : V::null()}, {"scheduled", flag(e.due.has_value())}}));
    }
    for (const auto& u : opt_.registries) configured.push_back(str(u));
    for (const auto& l : log_) log.push_back(str(l));
    return json::dump(obj({{"enabled", flag(true)}, {"state", str(state_)}, {"error", str(error_)}, {"registry", str(url_)}, {"api", str(api_)},
                           {"seconds", since_ns_ ? num(std::floor(static_cast<double>(now() - since_ns_) * 1e-9)) : V::null()}, {"drops", num(static_cast<double>(drops_))},
                           {"set_on_page", flag(page_registry_.has_value())}, {"configured", arr(configured)}, {"address", str(address_)}, {"port", num(server_.port())},
                           {"refused", arr(refused)}, {"connections", arr(ends)}, {"log", arr(log)}}));
}

}  // namespace valid::nmos
