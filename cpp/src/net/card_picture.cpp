#include "valid/net/card_picture.hpp"

#include "valid/gen/frame.hpp"
#include "valid/playout/v210.hpp"

#include <algorithm>
#include <utility>

namespace valid::net {

namespace {

constexpr int kLate = 64;          // packets of the next picture that may overtake one of this
constexpr int kFieldMemory = 4;    // pictures
constexpr int kBrokenSaid = 8;     // pictures in a row
constexpr std::size_t kLines = 8;  // parts of lines in one packet, at most

unsigned be16(const std::uint8_t* p) { return static_cast<unsigned>(p[0]) << 8 | p[1]; }
std::uint32_t be32(const std::uint8_t* p) { return static_cast<std::uint32_t>(be16(p)) << 16 | be16(p + 2); }

const std::array<std::uint8_t, 1024>& luma_table() {
    static const auto t = [] {
        std::array<std::uint8_t, 1024> v{};
        for (std::size_t i = 0; i < v.size(); ++i) v[i] = playout::full8_from_y10(static_cast<std::uint16_t>(i));
        return v;
    }();
    return t;
}

}  // namespace

std::optional<RtpHeader> read_rtp(std::span<const std::uint8_t> p) {
    if (p.size() < 12 || p[0] >> 6 != 2) return std::nullopt;
    RtpHeader h;
    h.marker = (p[1] & 0x80) != 0;
    h.payload_type = p[1] & 0x7f;
    h.seq = static_cast<std::uint16_t>(be16(&p[2]));
    h.rtp = be32(&p[4]);
    h.ssrc = be32(&p[8]);
    std::size_t at = 12 + 4u * (p[0] & 15u);
    if (p[0] & 0x10) {
        if (p.size() < at + 4) return std::nullopt;
        at += 4 + 4u * be16(&p[at + 2]);
    }
    std::size_t end = p.size();
    if (p[0] & 0x20) end -= std::min<std::size_t>(p.back(), end);
    if (at > end) return std::nullopt;
    h.payload = p.subspan(at, end - at);
    return h;
}

std::unique_ptr<CardPicture> PictureDecoder::make() {
    auto p = std::make_unique<CardPicture>();
    p->luma.resize(static_cast<std::size_t>(kMaxCardWidth) * kMaxCardHeight);
    p->cb.resize(p->luma.size() / 2);
    p->cr.resize(p->luma.size() / 2);
    return p;
}

PictureDecoder::PictureDecoder(int ahead) : pool_(std::make_shared<Pool>()) {
    for (int i = 0; i < ahead; ++i) pool_->free.push_back(make());
}

void PictureDecoder::restart() {
    PictureDecoder anew(0);
    anew.pool_ = pool_;
    anew.color_ = color_;
    *this = std::move(anew);
}

std::shared_ptr<CardPicture> PictureDecoder::fresh() {
    std::unique_ptr<CardPicture> p;
    {
        std::lock_guard<std::mutex> lk(pool_->m);
        if (!pool_->free.empty()) {
            p = std::move(pool_->free.back());
            pool_->free.pop_back();
        }
    }
    if (!p) p = make();
    return {p.release(), [pool = pool_](CardPicture* q) {
                std::unique_ptr<CardPicture> back(q);
                std::lock_guard<std::mutex> lk(pool->m);
                pool->free.push_back(std::move(back));
            }};
}

PictureDecoder::Done PictureDecoder::close(Open& o) {
    auto p = std::move(o.p);
    closed_ = {p->rtp, o.lower};
    const bool all = o.last && o.count == *o.last + 1;
    p->complete = all && o.top && !o.too_large && o.pixels > 0 && o.pixels == static_cast<long long>(o.right) * o.bottom;
    p->packets = o.count;
    if (o.lower) fields_ = kFieldMemory;
    else if (fields_ > 0) --fields_;
    // 540 rows of 1920: no picture is that flat, so the first field is known as one, too.
    if (p->complete) {
        width_ = o.right;
        rows_ = o.bottom;
        broken_ = 0;
        why_.clear();
    } else if ((o.too_large || (all && o.top)) && ++broken_ >= kBrokenSaid) {
        why_ = o.too_large ? "the picture is larger than " + std::to_string(kMaxCardWidth) + "x" + std::to_string(kMaxCardHeight)
                           : "the picture's packets do not add up to one of 10-bit 4:2:2";
    }
    p->width = width_;
    p->rows = rows_;
    p->field = o.lower ? 1 : fields_ > 0 || (rows_ > 0 && rows_ * 3 < width_) ? 0 : -1;
    o = Open{};
    return p;
}

PictureDecoder::Done PictureDecoder::take(std::span<const std::uint8_t> packet, std::int64_t stamp) {
    const auto h = read_rtp(packet);
    if (!h || h->payload.size() < 8) return nullptr;
    ++packets_;
    struct Part { std::size_t length; int row, offset; };
    std::array<Part, kLines> parts{};
    std::size_t n = 0, at = 2;
    const auto& in = h->payload;
    const std::uint32_t number = static_cast<std::uint32_t>(be16(in.data())) << 16 | h->seq;
    bool lower = false;
    for (bool more = true; more;) {
        if (n == kLines || at + 6 > in.size()) return nullptr;
        parts[n] = {be16(&in[at]), static_cast<int>(be16(&in[at + 2]) & 0x7fff), static_cast<int>(be16(&in[at + 4]) & 0x7fff)};
        if (n == 0) lower = (in[at + 2] & 0x80) != 0;
        more = (in[at + 4] & 0x80) != 0;
        at += 6;
        ++n;
    }
    if (closed_ == std::pair{h->rtp, lower}) return nullptr;   // too late

    Done done;
    const auto is = [&](const Open& o) { return o.p && o.p->rtp == h->rtp && o.lower == lower; };
    const bool first = parts[0].row == 0 && parts[0].offset == 0;
    if (!is(open_[0]) && !is(open_[1])) {
        if (open_[1].p) {
            done = close(open_[0]);
            std::swap(open_[0], open_[1]);
        }
        auto& o = open_[0].p ? open_[1] : open_[0];
        o.p = fresh();
        o.lower = lower;
        o.p->rtp = h->rtp;
        o.p->first_stamp = stamp;
        o.p->color = color_;
        // Its first packet can be missing, or have been overtaken: it is the one after the last marker.
        const int ahead = next_ && !first ? static_cast<std::int16_t>(h->seq - *next_) : 0;
        o.p->seq = number - static_cast<std::uint32_t>(ahead > 0 && ahead < kMostPackets ? ahead : 0);
    }
    const std::size_t which = is(open_[0]) ? 0 : 1;
    auto& o = open_[which];
    const int index = static_cast<std::int16_t>(h->seq - static_cast<std::uint16_t>(o.p->seq));
    if (index < 0 || index >= kMostPackets) return done;
    auto& word = o.got[static_cast<std::size_t>(index) / 64];
    const std::uint64_t bit = std::uint64_t{1} << (index % 64);
    if (word & bit) return done;
    word |= bit;
    ++o.count;
    if (h->marker) {
        o.last = index;
        next_ = static_cast<std::uint16_t>(h->seq + 1);
    }
    if (first) o.top = true;

    const auto& table = luma_table();
    for (std::size_t i = 0; i < n; ++i) {
        const auto& s = parts[i];
        const int pixels = static_cast<int>(s.length / 5 * 2);
        if (at + s.length > in.size() || s.length % 5 != 0) break;   // the pixels will not add up
        if (s.row >= kMaxCardHeight || s.offset + pixels > kMaxCardWidth) o.too_large = true;
        else {
            const std::uint8_t* from = &in[at];
            const std::size_t row = static_cast<std::size_t>(s.row) * kMaxCardWidth + static_cast<std::size_t>(s.offset);
            std::uint8_t* y = o.p->luma.data() + row;
            for (int k = 0; k < pixels; k += 2, from += 5) {
                y[k] = table[(from[1] & 0x3fu) << 4 | from[2] >> 4];
                y[k + 1] = table[(from[3] & 3u) << 8 | from[4]];
            }
            if (o.p->color) {
                from = &in[at];
                std::uint16_t* cb = o.p->cb.data() + row / 2;
                std::uint16_t* cr = o.p->cr.data() + row / 2;
                for (int k = 0; k < pixels / 2; ++k, from += 5) {
                    cb[k] = static_cast<std::uint16_t>(from[0] << 2 | from[1] >> 6);
                    cr[k] = static_cast<std::uint16_t>((from[2] & 15) << 6 | from[3] >> 2);
                }
            }
        }
        o.pixels += pixels;
        o.right = std::max(o.right, s.offset + pixels);
        o.bottom = std::max(o.bottom, s.row + 1);
        at += s.length;
    }

    if (done) return done;
    // The older one is not waited for for long.
    if (which == 1 && o.count > kLate) {
        done = close(open_[0]);
        std::swap(open_[0], open_[1]);
        return done;
    }
    if (which == 0 && o.last && o.count == *o.last + 1) {
        done = close(o);
        std::swap(open_[0], open_[1]);
    }
    return done;
}

Picture PictureView::view(const CardPicture& p) {
    static const auto pair = [] {
        std::array<std::uint8_t, 2048> v{};
        for (unsigned i = 0; i < v.size(); ++i) v[i] = gen::full8_from_c10_pair(i);
        return v;
    }();
    const auto w = static_cast<std::size_t>(p.width), rows = static_cast<std::size_t>(p.rows);
    const std::size_t half = w / 2, fields = p.field < 0 ? 1 : 2, height = rows * fields;
    Picture out;
    out.rtp = p.rtp;
    out.seq = p.seq;
    out.complete = p.complete;
    out.field = p.field;
    out.frame.width = p.width;
    out.frame.height = static_cast<int>(height);
    if (p.field < 0) {
        out.frame.data = p.luma.data();
        out.frame.stride = kMaxCardWidth;
    } else {
        luma_.resize(w * height);
        for (std::size_t y = 0; y < rows; ++y)
            std::copy_n(p.luma.data() + y * kMaxCardWidth, w, luma_.data() + (2 * y + static_cast<std::size_t>(p.field)) * w);
        video::fill_other_field(luma_.data(), p.width, static_cast<int>(height), p.field);
        out.frame.data = luma_.data();
        out.frame.stride = p.width;
    }
    if (!p.color || !p.complete) return out;
    const std::size_t chroma_rows = (height + 1) / 2;
    cb_.resize(half * chroma_rows);
    cr_.resize(cb_.size());
    for (std::size_t y = 0; y < chroma_rows; ++y) {
        const std::size_t upper = p.field < 0 ? 2 * y : y, lower = p.field < 0 ? std::min(2 * y + 1, rows - 1) : y;
        const std::size_t a = upper * (kMaxCardWidth / 2), b = lower * (kMaxCardWidth / 2);
        for (std::size_t x = 0; x < half; ++x) {
            cb_[y * half + x] = pair[(p.cb[a + x] + p.cb[b + x]) & 2047];
            cr_[y * half + x] = pair[(p.cr[a + x] + p.cr[b + x]) & 2047];
        }
    }
    out.frame.cb = cb_.data();
    out.frame.cr = cr_.data();
    out.frame.chroma_width = static_cast<int>(half);
    out.frame.chroma_height = static_cast<int>(chroma_rows);
    out.frame.chroma_stride = static_cast<std::ptrdiff_t>(half);
    return out;
}

}  // namespace valid::net
