#include "valid/ptp.hpp"

#include "valid/utc.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace valid::ptp {

namespace {

constexpr int kReads = 5;              // of which the quickest counts
// What two clocks can come apart by between two readings: more is a step.
constexpr double kRateLimit = 200e-6;  // before their rates are known: no working oscillator is further off
constexpr double kWander = 5e-6;       // after; also while a card is steered towards its grandmaster
constexpr double kRateKnownS = 2;      // readings over so long give a rate

std::int64_t round_ns(double v) { return static_cast<std::int64_t>(std::llround(v)); }

}  // namespace

Follower::Follower(std::unique_ptr<CardClock> card, Settings settings, std::function<void(const Fix&)> on_fix, std::function<void()> on_lost)
    : card_(std::move(card)), settings_(settings), domain_(settings.domain), on_fix_(std::move(on_fix)), on_lost_(std::move(on_lost)) {
    state_.why = "the card's clock has not been read yet";
}

Follower::~Follower() {
    {
        std::lock_guard<std::mutex> lk(m_);
        quit_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void Follower::start() {
    thread_ = std::thread([this] {
        std::unique_lock<std::mutex> lk(m_);
        while (!quit_) {
            lk.unlock();
            poll();
            lk.lock();
            cv_.wait_for(lk, std::chrono::duration<double>(settings_.poll_s), [&] { return quit_; });
        }
    });
}

// The card's time lies between two looks at the counter: whatever held the
// thread up in between only makes the bound wider, and that reading loses.
std::optional<Follower::Reading> Follower::read() {
    std::optional<Reading> best;
    for (int i = 0; i < kReads; ++i) {
        const std::int64_t before = utc::system_ns();
        const auto t = card_->now_ns();
        const std::int64_t after = utc::system_ns();
        if (!t) return std::nullopt;
        const double error = static_cast<double>(after - before) / 2;
        if (!best || error < best->error_ns) best = Reading{before + (after - before) / 2, *t, error};
    }
    return best;
}

void Follower::lose(const std::string& why) {
    good_since_.reset();
    bool was = false;
    {
        std::lock_guard<std::mutex> lk(m_);
        was = state_.locked;
        state_.locked = false;
        state_.why = why;
        if (was) ++state_.losses;
    }
    if (was && on_lost_) on_lost_();
}

void Follower::set_domain(int domain) { domain_ = domain; }

void Follower::poll() {
    const int domain = domain_;
    if (told_domain_ != domain) {
        card_->set_domain(domain);
        if (told_domain_) lose("the PTP domain was changed");
        told_domain_ = domain;
    }
    const auto r = read();
    if (!r) {
        {
            std::lock_guard<std::mutex> lk(m_);
            state_.readable = false;
        }
        lose("the card's clock cannot be read");
        return;
    }
    // Where the line so far expects it.
    bool stepped = false;
    if (!readings_.empty()) {
        const Reading& last = readings_.back();
        const bool known = static_cast<double>(last.system_ns - readings_.front().system_ns) * 1e-9 >= kRateKnownS;
        const double dt = static_cast<double>(r->system_ns - last.system_ns);
        double rate = 0;
        {
            std::lock_guard<std::mutex> lk(m_);
            if (known && fix_) rate = fix_->rate;
        }
        const double off = static_cast<double>(r->tai_ns - last.tai_ns) - dt * (1 + rate);
        stepped = std::fabs(off) > r->error_ns + last.error_ns + (known ? kWander : kRateLimit) * dt + settings_.lock_ns;
        if (stepped) readings_.clear();
    }
    readings_.push_back(*r);
    while (static_cast<double>(r->system_ns - readings_.front().system_ns) * 1e-9 > settings_.window_s) readings_.pop_front();

    // A straight line through the readings, the better ones counting for more.
    // Differences to the last one, so that nothing is lost in the big numbers.
    double sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
    double best = r->error_ns;
    for (const Reading& p : readings_) {
        const double x = static_cast<double>(p.system_ns - r->system_ns), y = static_cast<double>(p.tai_ns - r->tai_ns) - x;
        const double w = 1 / ((p.error_ns + 20) * (p.error_ns + 20));
        best = std::min(best, p.error_ns);
        sw += w; sx += w * x; sy += w * y; sxx += w * x * x; sxy += w * x * y;
    }
    Fix f;
    f.system_ns = r->system_ns;
    f.tai_ns = r->tai_ns;
    if (static_cast<double>(r->system_ns - readings_.front().system_ns) * 1e-9 >= kRateKnownS) {
        f.rate = (sw * sxy - sx * sy) / (sw * sxx - sx * sx);
        f.tai_ns += round_ns((sy - f.rate * sx) / sw);
    }
    f.error_ns = best;
    {
        std::lock_guard<std::mutex> lk(m_);
        fix_ = f;
        state_.readable = true;
        state_.read_error_ns = best;
        state_.counter_ppm = -1e6 * f.rate;
        if (stepped) ++state_.steps;
    }
    if (stepped) ++steps_;
    judge(*r, stepped);
}

void Follower::judge(const Reading& r, bool stepped) {
    const Facts facts = card_->facts();
    std::string why;
    char b[200];
    if (facts.locked == false) {
        why = "the card says that its PTP is not locked";
    } else if (facts.domain != *told_domain_) {
        std::snprintf(b, sizeof b, "the card follows PTP domain %d, not %d as set", facts.domain, *told_domain_);
        why = b;
    } else if (!facts.locked && !facts.offset_ns && !facts.synced_ns) {
        why = "the card does not say whether its PTP is locked";
    } else if (facts.synced_ns && static_cast<double>(r.system_ns - *facts.synced_ns) * 1e-9 > settings_.silent_s) {
        std::snprintf(b, sizeof b, "the grandmaster has not been heard for more than %g s", settings_.silent_s);
        why = b;
    } else if (facts.offset_ns && std::fabs(*facts.offset_ns) > settings_.lock_ns) {
        std::snprintf(b, sizeof b, "the card's clock is %.1f us off the grandmaster's", *facts.offset_ns * 1e-3);
        why = b;
    } else if (stepped) {
        why = "the card's clock was set anew";
    } else if (facts.grandmaster != master_ && good_since_) {
        why = "the grandmaster changed";
    }
    master_ = facts.grandmaster;
    {
        std::lock_guard<std::mutex> lk(m_);
        state_.facts = facts;
    }
    if (!why.empty()) {
        lose(why);
        return;
    }
    if (!good_since_) good_since_ = r.system_ns;
    if (static_cast<double>(r.system_ns - *good_since_) * 1e-9 < settings_.steady_s) {
        std::lock_guard<std::mutex> lk(m_);
        // The reason it was lost for stays on show meanwhile.
        if (state_.losses == 0) state_.why = "the card's PTP has just locked";
        return;
    }
    Fix f;
    {
        std::lock_guard<std::mutex> lk(m_);
        state_.locked = true;
        state_.why.clear();
        f = *fix_;
    }
    f.error_ns += std::fabs(facts.offset_ns.value_or(0));
    if (on_fix_) on_fix_(f);
}

std::optional<std::int64_t> Follower::to_system(std::int64_t tai_ns) const {
    std::lock_guard<std::mutex> lk(m_);
    if (!fix_) return std::nullopt;
    const std::int64_t d = tai_ns - fix_->tai_ns;
    return fix_->system_ns + d - round_ns(static_cast<double>(d) * fix_->rate / (1 + fix_->rate));
}

State Follower::state() const {
    std::lock_guard<std::mutex> lk(m_);
    return state_;
}

// --- SimCardClock

SimCardClock::SimCardClock(std::shared_ptr<Fault> fault, double ppm)
    : fault_(std::move(fault)), ppm_(ppm), from_(utc::system_ns()) {}

std::int64_t SimCardClock::at(std::int64_t system_ns) const {
    return system_ns + utc::kTaiMinusUtcNs + fault_->ahead_ns + round_ns(static_cast<double>(system_ns - from_) * ppm_ * 1e-6);
}

std::optional<std::int64_t> SimCardClock::now_ns() {
    if (fault_->unreadable) return std::nullopt;
    return at(utc::system_ns());
}

Facts SimCardClock::facts() {
    Facts f;
    f.locked = !fault_->unlocked;
    f.domain = domain_;
    if (!fault_->silent) heard_ = utc::system_ns();
    f.synced_ns = heard_;
    char b[32];
    std::snprintf(b, sizeof b, "00-00-5e-ff-fe-00-53-%02x", static_cast<unsigned>(fault_->master.load()) & 0xffu);
    f.grandmaster = b;
    f.tai_minus_utc_s = fault_->tai_minus_utc_s;
    return f;
}

}  // namespace valid::ptp
