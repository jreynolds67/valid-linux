#include "valid/network.hpp"

#include "valid/nmos/http.hpp"
#include "valid/write_file.hpp"

#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <utility>

namespace valid::service {

namespace { constexpr std::chrono::seconds kAgain{3}; }

nmos::Options node_options(const Config& c, const net::Settings& s) {
    nmos::Options o = c.nmos;   // host, registries, state file, and the output's addresses
    o.receivers.clear();
    o.senders.clear();
    o.serve = s.nmos;
    o.label = s.label;
    o.port = s.port;
    o.address = s.address;
    o.systems.clear();
    for (const auto& u : s.systems) o.systems.push_back(nmos::base_url(u));
    o.paths.clear();
    for (const auto& i : s.interfaces) o.paths.push_back({i.name, i.ip, i.mac.empty() && c.card ? c.card->mac(o.paths.size()) : i.mac});
    if (o.paths.empty()) o.paths.emplace_back();
    for (const auto& in : c.inputs) {
        if (!in.route) continue;
        for (const auto e : {net::Essence::Video, net::Essence::Audio}) {
            nmos::ReceiverConfig r;
            const bool video = e == net::Essence::Video;
            r.input = in.index + 1;
            r.group = "Input " + std::to_string(r.input);
            r.key = "input" + std::to_string(r.input) + (video ? "/video" : "/audio");
            r.label = o.label + " " + r.group + (video ? " video" : " audio");
            r.essence = e;
            r.route = in.route;
            if (video)
                for (const auto& f : gen::all_formats())
                    if (f.offered()) r.formats.push_back({f.name, f.width, f.height, f.fps_num, f.fps_den, f.interlaced});
            o.receivers.push_back(std::move(r));
        }
    }
    if (!c.output_route) return o;
    const auto& f = c.output_generator.format;
    for (const auto e : {net::Essence::Video, net::Essence::Audio, net::Essence::Ancillary}) {
        const auto n = static_cast<std::size_t>(e);
        nmos::SenderConfig x;
        const std::string kind = e == net::Essence::Video ? "video" : e == net::Essence::Audio ? "audio" : "ancillary";
        x.to = c.output_to[n];
        x.to.resize(o.paths.size());   // "": none given for this path
        x.key = "output/" + kind;
        x.label = o.label + " Output " + kind;
        x.group = "Output";
        x.essence = e;
        x.route = c.output_route;
        x.format = {f.name, f.width, f.height, f.fps_num, f.fps_den, f.interlaced};
        x.channels = gen::kChannels;
        x.packing = "2110" + s.packing;
        x.payload_type = s.payload_types[n];
        o.senders.push_back(std::move(x));
    }
    return o;
}

Network::Network(const Config& c, std::function<void(const std::string&)> note) : cfg_(c), note_(std::move(note)), now_(c.network), later_(c.network.interfaces) { cfg_.nmos.note = note_; }

void Network::run(const net::Settings& s) {
    node_.reset();   // first: the new one listens on the same port
    auto n = std::make_unique<nmos::Node>(node_options(cfg_, s));
    n->start();
    node_ = std::move(n);
    error_.clear();
    if (cfg_.send_format) cfg_.send_format->set(s);
}

Network::~Network() {
    {
        std::lock_guard<std::mutex> lk(m_);
        quit_ = true;
    }
    cv_.notify_all();
    if (again_.joinable()) again_.join();
}

void Network::start() {
    std::lock_guard<std::mutex> lk(m_);
    if (ptp_domain_) ptp_domain_(now_.ptp_domain);
    const auto attempt = [this] {
        try {
            run(now_);
        } catch (const std::exception& e) {
            if (error_ != e.what()) note_(std::string("the network settings are not in use yet: ") + e.what());
            error_ = e.what();
        }
    };
    attempt();
    again_ = std::thread([this, attempt] {
        std::unique_lock<std::mutex> l(m_);
        while (!cv_.wait_for(l, kAgain, [this] { return quit_; })) {
            if (node_) continue;
            attempt();
            if (node_) note_("the network settings are in use now");
        }
    });
}

net::Settings Network::saved() const {
    auto s = now_;
    s.interfaces = later_;
    return s;
}

net::Settings Network::settings() const {
    std::lock_guard<std::mutex> lk(m_);
    return now_;
}

void Network::on_ptp_domain(std::function<void(int)> f) {
    std::lock_guard<std::mutex> lk(m_);
    ptp_domain_ = std::move(f);
}

std::string Network::page_json() const {
    std::lock_guard<std::mutex> lk(m_);
    std::string found = "[";
    for (const auto& i : nmos::interfaces())
        found += (found.size() > 1 ? "," : "") + json::Object().add("name", i.name).add("ip", i.ip).add("mask", i.mask).add("mac", i.mac).str();
    return json::Object().add_raw("settings", net::settings_json(saved())).add_raw("config", net::settings_json(cfg_.network_config)).add_raw("found", found + "]")
        .add("error", error_).add("restart", later_ != now_.interfaces).add("can_save", !cfg_.network_file.empty()).str();
}

void Network::set(const json::Value* doc) {
    std::lock_guard<std::mutex> lk(m_);
    auto to = doc ? net::parse_settings(*doc, saved())  : cfg_.network_config;
    const auto was = now_;
    // The network card's ports are taken once, at the start.
    auto next = to;
    if (cfg_.card) to.interfaces = was.interfaces;
    auto apart = to;
    apart.ptp_domain = was.ptp_domain;
    if (!(apart == was) || !node_) {   // the PTP domain is not the Node's business
        try {
            run(to);
        } catch (const std::exception& e) {
            const std::string why = e.what();
            try { run(was); } catch (const std::exception& x) { error_ = x.what(); }   // tried again
            throw std::invalid_argument(why);
        }
    }
    now_ = to;
    later_ = next.interfaces;
    if (to.ptp_domain != was.ptp_domain && ptp_domain_) ptp_domain_(to.ptp_domain);
    if (cfg_.network_file.empty()) return;
    std::error_code ec;
    if (!doc) std::filesystem::remove(cfg_.network_file, ec);
    else if (!write_file(cfg_.network_file, net::settings_json(next))) throw std::invalid_argument("the settings are in use, but " + cfg_.network_file + " can't be written: they are gone after a restart");
}

namespace {
nmos::Node& there(const std::unique_ptr<nmos::Node>& n) {
    if (!n) throw std::invalid_argument("the network settings are not in use yet; see Network interfaces");
    return *n;
}
}  // namespace

std::string Network::status_json() const {
    std::lock_guard<std::mutex> lk(m_);
    return node_ ? node_->status_json() : json::Object().add("enabled", false).add_raw("connections", "[]").add("paths", static_cast<int>(now_.paths())).add("error", error_).str();
}

void Network::set_registry(const std::optional<std::string>& r) {
    std::lock_guard<std::mutex> lk(m_);
    there(node_).set_registry(r);
}

void Network::set_output(const json::Value* list, const std::string& peer) {
    std::lock_guard<std::mutex> lk(m_);
    there(node_).set_output(list, peer);
}

void Network::set_input(const json::Value& list, const std::string& peer) {
    std::lock_guard<std::mutex> lk(m_);
    there(node_).set_input(list, peer);
}

int Network::port() const {
    std::lock_guard<std::mutex> lk(m_);
    return node_ && now_.nmos ? node_->port() : 0;
}

}  // namespace valid::service
