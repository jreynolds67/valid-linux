#include "valid/net/merge.hpp"

#include <algorithm>
#include <iterator>

namespace valid::net {

namespace {

constexpr std::size_t kKeepSound = 512;       // 64 ms at 0.125 ms: well over what two paths may be apart
constexpr std::size_t kKeepPictures = 16;
constexpr std::int64_t kApartNs = 500000000;  // both there, and no packet the same for so long

// Keeps the ones near `key`: a sender that counts anew leaves old ones on either side.
template <class M>
void trim(M& m, std::int64_t key, std::size_t keep) {
    while (m.size() > keep) m.erase(m.begin()->first < key ? m.begin() : std::prev(m.end()));
}

}  // namespace

void Merge::forget(Kind& k) {
    k.joined = false;
    k.match_ns = k.apart_ns = 0;
    k.top.reset();
    k.passed.clear();
}

bool Merge::connect(const Route::All& to) {
    bool same = true;
    for (const auto e : {Essence::Video, Essence::Audio}) {
        Kind& k = e == Essence::Video ? picture_ : sound_;
        const Stream &was = to_[static_cast<std::size_t>(e)], &now = to[static_cast<std::size_t>(e)];
        const bool there = on(was);
        std::array<bool, kPaths> stays{};
        for (std::size_t p = 0; p < kPaths; ++p) {
            stays[p] = was[p] == now[p] && now[p].has_value();
            k.wanted[p] = now[p].has_value();
            if (!stays[p]) k.seen[p] = {};
        }
        const std::size_t other = 1 - k.lead;
        if (there && stays[k.lead]) {
            if (!stays[other]) { k.joined = false; k.match_ns = k.apart_ns = 0; }
        } else if (there && stays[other] && k.joined) {
            k.lead = other;       // the same stream
            k.joined = false;
        } else {
            if (there || on(now)) same = false;
            k.lead = now[0] ? 0 : 1;
            forget(k);
        }
    }
    to_ = to;
    start_ns_ = 0;
    return same;
}

bool Merge::take(Kind& k, std::size_t path, std::int64_t key, std::uint32_t value, std::int64_t now, std::size_t keep, Receiver& r) {
    if (!start_ns_) start_ns_ = now;
    const std::size_t other = 1 - path;
    const auto silent = [&](const Seen& s) { return now - std::max(s.last_ns, start_ns_) >= kSilentNs; };
    Seen& mine = k.seen[path];
    const Seen& theirs = k.seen[other];
    ++mine.packets;
    mine.last_ns = now;
    mine.keys[key] = value;
    trim(mine.keys, key, keep);
    if (!k.wanted[other]) return true;

    if (const auto it = theirs.keys.find(key); it != theirs.keys.end()) {
        k.joined = it->second == value;
        if (k.joined) k.match_ns = now;
    }
    if (k.joined) k.apart_ns = 0;
    if (theirs.last_ns && !silent(theirs)) {
        if (k.joined && now - k.match_ns > kApartNs) k.joined = false;
        if (!k.joined && !k.apart_ns) k.apart_ns = now;
    }
    if (k.lead == path) return true;
    if (k.joined) {
        if (silent(k.seen[k.lead])) k.lead = path;   // nothing to say: it is the same stream
        return true;
    }
    // Not the same as far as is known: only if nothing at all comes on the other path.
    if (!silent(sound_.seen[other]) || !silent(picture_.seen[other])) return false;
    if (sound_.seen[other].last_ns || picture_.seen[other].last_ns) r.switched("the other network path carries another stream");
    for (Kind* x : {&sound_, &picture_}) {
        x->lead = path;
        forget(*x);
    }
    return true;
}

void Merge::sound(std::size_t path, const SoundPacket& p, Receiver& r) {
    Kind& k = sound_;
    if (!k.wanted[path]) return;
    Seen& s = k.seen[path];
    // The number is 16 bits: counted on from the last one passed on.
    const auto from = k.top ? k.top : s.top;
    const std::int64_t key = from ? *from + static_cast<std::int16_t>(p.seq - static_cast<std::uint16_t>(*from)) : p.seq;
    if (s.top && key > *s.top) s.lost += key - *s.top - 1;
    else if (s.top && s.lost > 0 && *s.top - key < static_cast<std::int64_t>(kKeepSound) && !s.keys.count(key)) --s.lost;   // late only
    if (!s.top || key > *s.top || *s.top - key > static_cast<std::int64_t>(kKeepSound)) s.top = key;
    if (!take(k, path, key, p.rtp, p.arrival_tai_ns, kKeepSound, r)) return;
    // The trusted path is heard also when it uses a number again with another
    // stamp: a sender that counts anew is for the Receiver to judge.
    if (const auto it = k.passed.find(key); k.wanted[1 - path] && it != k.passed.end() && (it->second.value == p.rtp || k.lead != path)) return;
    k.passed[key] = {p.rtp, true, 0};
    trim(k.passed, key, kKeepSound);
    k.top = key;
    r.sound(p);
}

void Merge::picture(std::size_t path, const Picture& p, Receiver& r) {
    Kind& k = picture_;
    if (!k.wanted[path]) return;
    if (!p.complete) ++k.seen[path].lost;
    const std::int64_t key = k.top ? *k.top + static_cast<std::int32_t>(p.rtp - static_cast<std::uint32_t>(*k.top)) : p.rtp;
    if (!take(k, path, key, p.seq, p.first_tai_ns, kKeepPictures, r)) return;
    const auto [it, first] = k.passed.try_emplace(key, Passed{p.seq, false, p.first_tai_ns});
    if (it->second.shown) return;   // a copy
    const Seen& theirs = k.seen[1 - path];
    if (!p.complete && first && k.joined && p.first_tai_ns - theirs.last_ns < kSilentNs) return;   // its copy is still to come
    it->second.shown = true;
    Picture q = p;
    q.first_tai_ns = std::min(p.first_tai_ns, it->second.first_ns);   // when the picture came, whichever copy is shown
    for (auto& [at, was] : k.passed)
        if (at < key && !was.shown) {   // no copy came
            was.shown = true;
            r.missed_picture();
        }
    trim(k.passed, key, kKeepPictures);
    if (!k.top || key > *k.top || *k.top - key > transport::kRtpRate) k.top = key;
    r.picture(q);
}

Paths Merge::state(std::int64_t now) const {
    Paths out;
    for (std::size_t p = 0; p < kPaths; ++p)
        for (const Kind* k : {&sound_, &picture_}) {
            const Seen& s = k->seen[p];
            out[p].wanted = out[p].wanted || k->wanted[p];
            out[p].packets += s.packets;
            out[p].lost += s.lost;
            out[p].last_ns = std::max(out[p].last_ns, s.last_ns);
            if (p != k->lead && k->wanted[p] && !k->joined && k->apart_ns && now - s.last_ns < kSilentNs && now - k->apart_ns > kApartNs) out[p].foreign = true;
        }
    return out;
}

}  // namespace valid::net
