// The card's ports and clock. See card.hpp.
#include "card_mtl.hpp"

#include "valid/utc.hpp"

#include <arpa/inet.h>
#include <rte_ethdev.h>
#include <rte_ether.h>
#include <sched.h>
#include <sys/resource.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace valid::net {

namespace card {

namespace {

// The library has one log for the whole process.
std::mutex log_m;
std::function<void(const std::string&)> log_to;
std::string first_error;                        // while the card is opened

void log_line(enum mtl_log_level, const char* format, ...) {
    char b[1000];
    va_list args;
    va_start(args, format);
    std::vsnprintf(b, sizeof b, format, args);
    va_end(args);
    std::string s(b);
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    std::lock_guard<std::mutex> lk(log_m);
    if (const auto at = s.find("Error: "); at != std::string::npos && first_error.empty()) first_error = s.substr(at + 7);
    if (log_to && !s.empty()) log_to("card: " + s);
}

mtl_log_level level(const std::string& name) {
    if (name == "error") return MTL_LOG_LEVEL_ERR;
    if (name == "notice") return MTL_LOG_LEVEL_NOTICE;
    if (name == "info") return MTL_LOG_LEVEL_INFO;
    if (name == "debug") return MTL_LOG_LEVEL_DEBUG;
    return MTL_LOG_LEVEL_WARNING;
}

class Clock final : public ptp::CardClock {
public:
    explicit Clock(std::shared_ptr<MtlCard> card) : card_(std::move(card)) {}
    std::string describe() const override { return "PTP clock of the network card"; }
    std::optional<std::int64_t> now_ns() override { return card_->now_ns(); }
    ptp::Facts facts() override { return card_->facts(); }
    void set_domain(int domain) override { card_->set_domain(domain); }

private:
    std::shared_ptr<MtlCard> card_;
};

// The packets' processors are for them alone: what this thread starts from now on, the
// analysis with it, runs elsewhere. Held up by it for a millisecond, the output would
// be late and an input lose packets. The first one the library hardly uses.
void keep_off(const std::vector<int>& cores) {
    cpu_set_t set;
    if (cores.empty() || sched_getaffinity(0, sizeof set, &set) != 0) return;
    for (std::size_t i = 1; i < cores.size(); ++i) CPU_CLR(cores[i], &set);
    if (CPU_COUNT(&set) > 0) sched_setaffinity(0, sizeof set, &set);
}

// PTP's requests, and the clock while the grandmaster is silent, are the work of DPDK's
// own thread, which shares the other processors with everything else. It has next to
// nothing to do, but not later.
void let_timers_first() {
    std::error_code ec;
    for (const auto& t : std::filesystem::directory_iterator("/proc/self/task", ec)) {
        std::string name;
        std::ifstream(t.path() / "comm") >> name;
        if (name == "dpdk-intr") setpriority(PRIO_PROCESS, static_cast<id_t>(std::stoi(t.path().filename().string())), -15);   // refused without the right: as before then
    }
}

}  // namespace

void put_ip(const std::string& ip, std::uint8_t (&to)[MTL_IP_ADDR_LEN], const std::string& what) {
    if (inet_pton(AF_INET, ip.c_str(), to) != 1) throw std::runtime_error(what + " must be an address like 192.0.2.10, not \"" + ip + "\"");
}

MtlCard::MtlCard(const Settings& s, const CardOptions& o, int inputs, std::function<void(const std::string&)> log)
    : o_(o), log_(std::move(log)), choice_([&] { auto m = o.master; m.domain = s.ptp_domain; return m; }()) {
    if (s.interfaces.empty()) throw std::runtime_error("the network card needs its ports: \"network\": {\"interfaces\": [...]}, or Settings > 2110 / NMOS");
    mtl_init_params p{};
    p.num_ports = static_cast<std::uint8_t>(s.interfaces.size());
    for (std::size_t i = 0; i < s.interfaces.size(); ++i) {
        const auto& in = s.interfaces[i];
        const std::string which = i ? "Blue" : "Red";
        ports_.push_back(card_port(in.name));
        if (ports_[i].size() >= sizeof p.port[i]) throw std::runtime_error(which + ": the name is too long");
        std::copy(ports_[i].begin(), ports_[i].end(), p.port[i]);
        p.pmd[i] = mtl_pmd_by_port_name(p.port[i]);
        const bool ours = p.pmd[i] == MTL_PMD_DPDK_USER;   // else Linux keeps the port, and says its address
        ours_.push_back(ours);
        if (ours && (in.ip.empty() || in.mask.empty())) throw std::runtime_error(which + " needs its IP address and subnet mask: Linux no longer has them once the port is VALID's");
        if (!in.ip.empty()) put_ip(in.ip, p.sip_addr[i], which + ": the IP address");
        if (!in.mask.empty()) put_ip(in.mask, p.netmask[i], which + ": the subnet mask");
        if (!in.gateway.empty()) put_ip(in.gateway, p.gateway[i], which + ": the gateway");
        p.tx_queues_cnt[i] = 3;   // picture, sound, timecode
        p.rx_queues_cnt[i] = static_cast<std::uint16_t>(2 * inputs);   // picture and sound
        if (ours) {
            if (o.fec == "none") p.port_params[i].fec_capa = RTE_ETH_FEC_MODE_CAPA_MASK(NOFEC);
            if (o.fec == "rs") p.port_params[i].fec_capa = RTE_ETH_FEC_MODE_CAPA_MASK(RS);
            if (o.fec == "base-r") p.port_params[i].fec_capa = RTE_ETH_FEC_MODE_CAPA_MASK(BASER);
        }
    }
    // One port without a link must not keep VALID from starting, and no input
    // may share a thread with what is sent.
    p.flags = MTL_FLAG_PTP_ENABLE | MTL_FLAG_ENABLE_HW_TIMESTAMP | MTL_FLAG_RX_SEPARATE_VIDEO_LCORE | MTL_FLAG_ALLOW_DOWN_PORTS | MTL_FLAG_DEV_AUTO_START_STOP;
    std::string cores;
    for (const int c : o.cores) cores += (cores.empty() ? "" : ",") + std::to_string(c);
    if (!cores.empty()) {
        p.lcores = cores.data();
        p.main_lcore = static_cast<std::uint32_t>(o.cores.front());
    }
    p.pacing = o.pacing == "rate" ? ST21_TX_PACING_WAY_RL : o.pacing == "launch time" ? ST21_TX_PACING_WAY_TSN : o.pacing == "processor" ? ST21_TX_PACING_WAY_TSC : ST21_TX_PACING_WAY_AUTO;
    p.nb_rx_desc = static_cast<std::uint16_t>(o.receive_ring);
    p.nb_tx_desc = static_cast<std::uint16_t>(o.send_ring);
    p.log_level = level(o.log);
    p.priv = this;
    p.ptp_announce_notify = announced;
    p.ptp_sync_notify = measured;
    p.ptp_outlier_ns = static_cast<std::uint32_t>(std::lround(o.outlier_us * 1000));
    {
        std::lock_guard<std::mutex> lk(log_m);
        log_to = log_;
        first_error.clear();
    }
    mtl_set_log_printer(log_line);
    mt_ = mtl_init(&p);
    if (!mt_) {
        std::lock_guard<std::mutex> lk(log_m);
        throw std::runtime_error("the port could not be opened: " + first_error + ". Is it bound to vfio-pci, and are there huge pages (deploy/linux/card)?");
    }
    keep_off(o.cores);
    let_timers_first();
}

MtlCard::~MtlCard() {
    mtl_uninit(mt_);
    std::lock_guard<std::mutex> lk(log_m);
    log_to = nullptr;
}

std::string MtlCard::describe() const {
    std::string s = "network card, " + ports_[0];
    if (ports_.size() > 1) s += " and " + ports_[1];
    return s;
}

int MtlCard::cores() const {
    mtl_var_info v{};
    return mtl_get_var_info(mt_, &v) == 0 ? v.lcore_cnt : 0;
}

std::string MtlCard::mac(std::size_t path) const {
    // The library's names for Linux's own ports are "driver:name"; DPDK knows those by a number.
    std::uint16_t id = 0;
    rte_ether_addr a{};
    if (path >= ports_.size() || !ours_[path] || rte_eth_dev_get_port_by_name(ports_[path].c_str(), &id) != 0 || rte_eth_macaddr_get(id, &a) != 0) return {};
    char s[18];
    std::snprintf(s, sizeof s, "%02x-%02x-%02x-%02x-%02x-%02x", a.addr_bytes[0], a.addr_bytes[1], a.addr_bytes[2], a.addr_bytes[3], a.addr_bytes[4], a.addr_bytes[5]);
    return s;
}

std::unique_ptr<ptp::CardClock> MtlCard::clock() { return std::make_unique<Clock>(shared_from_this()); }

// --- PTP

int MtlCard::announced(void* self, const mtl_ptp_announce_meta* m) {
    auto& c = *static_cast<MtlCard*>(self);
    Announce a;
    std::copy(std::begin(m->source_port_identity), std::end(m->source_port_identity), a.sender.begin());
    a.domain = m->domain_number;
    a.priority1 = m->grandmaster_priority1;
    a.clock_class = m->grandmaster_clock_class;
    a.accuracy = m->grandmaster_clock_accuracy;
    a.variance = m->grandmaster_offset_scaled_log_variance;
    a.priority2 = m->grandmaster_priority2;
    std::copy(std::begin(m->grandmaster_identity), std::end(m->grandmaster_identity), a.grandmaster.begin());
    a.steps_removed = m->steps_removed;
    // 13.3.2.6: bit 2 the offset is right, bit 4 the time is traceable, in the second byte.
    a.traceable = (m->flags & 0x10) != 0;
    if (m->flags & 0x04) a.tai_minus_utc_s = m->current_utc_offset;
    // -7 to 4 is what the profiles allow (ST 2059-2: -3 to 1); 0x7f says "not known".
    a.interval_s = m->log_message_interval >= -7 && m->log_message_interval <= 4 ? std::ldexp(1.0, m->log_message_interval) : 1.0;
    MasterChoice::Do what;
    std::string why;
    {
        std::lock_guard<std::mutex> lk(c.ptp_m_);
        what = c.choice_.heard(a, utc::system_ns());
        if (what != MasterChoice::Do::Nothing) {
            c.offset_ns_.reset();
            c.measured_ns_.reset();
            why = c.choice_.why();
        }
    }
    if (what == MasterChoice::Do::Nothing) return 0;
    c.log(why);
    return what == MasterChoice::Do::Follow ? 1 : -1;
}

void MtlCard::measured(void* self, mtl_ptp_sync_notify_meta* m) {
    auto& c = *static_cast<MtlCard*>(self);
    {
        std::lock_guard<std::mutex> lk(c.ptp_m_);
        const auto now = utc::system_ns();
        c.offset_ns_ = static_cast<double>(m->correct_delta);
        c.measured_ns_ = now;
        c.choice_.measured(now);
    }
    if (!c.timed_.exchange(true)) return;
    if (std::fabs(static_cast<double>(m->correct_delta)) > c.o_.restart_us * 1000) {
        ++c.sets_;
        char b[100];
        std::snprintf(b, sizeof b, "PTP: the card's clock was set by %+.3f us", static_cast<double>(m->correct_delta) * 1e-3);
        c.log(b);
    }
}

ptp::Facts MtlCard::facts() const {
    std::lock_guard<std::mutex> lk(ptp_m_);
    ptp::Facts f;
    f.domain = choice_.domain();
    f.offset_ns = offset_ns_;
    f.synced_ns = measured_ns_;
    const auto who = choice_.current();
    // Without a grandmaster the clock runs on, which is not locked.
    if (!who || !measured_ns_) f.locked = false;
    if (who) {
        f.grandmaster = clock_id(who->grandmaster);
        f.traceable = who->traceable;
        f.tai_minus_utc_s = who->tai_minus_utc_s;
    }
    return f;
}

void MtlCard::set_domain(int domain) {
    std::lock_guard<std::mutex> lk(ptp_m_);
    choice_.set_domain(domain);
}

std::shared_ptr<Stream> MtlCard::stream(Essence kind, std::size_t path, const Address& from) {
    std::lock_guard<std::mutex> lk(streams_m_);
    std::erase_if(streams_, [](const auto& s) { return s.second.expired(); });
    auto& there = streams_[{kind, path, from.group, from.port, from.source}];
    auto s = there.lock();
    if (!s) there = s = std::make_shared<Stream>(*this, kind, path, from);
    return s;
}

}  // namespace card

bool Card::built() { return true; }

std::shared_ptr<Card> Card::open(const Settings& s, const CardOptions& o, int inputs, std::function<void(const std::string&)> log) {
    static std::atomic<bool> opened{false};
    if (opened.exchange(true)) throw std::runtime_error("the network card was opened already; VALID has to be started anew for that");
    return std::make_shared<card::MtlCard>(s, o, inputs, std::move(log));
}

}  // namespace valid::net
