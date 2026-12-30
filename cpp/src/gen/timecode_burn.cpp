#include "valid/gen/timecode_burn.hpp"

#include "valid/gen/clock.hpp"
#include "valid/gen/qr_beacon.hpp"

#include <algorithm>
#include <cmath>
#include <optional>

namespace valid::gen {

namespace {
int up_to_six(int v) { return (v + 5) / 6 * 6; }

bool clear(const TimecodeLimits& l, int x, int y, int w, int h) {
    if (x < l.x0 || y < l.y0 || x + w > l.x1 || y + h > l.y1) return false;
    if (x < l.qx1 && l.qx0 < x + w && y < l.qy1 && l.qy0 < y + h) return false;
    const double nx = std::clamp(l.cx, double(x), double(x + w)), ny = std::clamp(l.cy, double(y), double(y + h));
    return std::hypot(nx - l.cx, ny - l.cy) >= l.r;
}
}  // namespace

TimecodeLimits timecode_limits(int width, int height) {
    TimecodeLimits l;
    l.cx = 0.5 * width;
    l.cy = 0.5 * height;
    // The reader measures each flash against the picture from 1.2 to 1.8 ring
    // radii round the clock: digits in there moved readings by up to 2 ms.
    l.r = 1.9 * ClockConfig{}.ring_radius_fraction * height;
    const QrBox q = qr_box(width, height);
    const int gap = int(std::lround(12.0 * height / 1080.0));
    l.qx0 = q.x0 - gap;
    l.qy0 = q.y0 - gap;
    l.qx1 = q.x0 + q.size + gap;
    l.qy1 = q.y0 + q.size + gap;
    l.x0 = 6;
    l.y0 = 2;
    l.x1 = (width - 2) / 6 * 6;
    l.y1 = height - 2;
    return l;
}

TimecodePlace timecode_place(const TimecodeLimits& l, int x, int y, int w, int h) {
    const int xmax = std::max(l.x0, (l.x1 - w) / 6 * 6), ymax = std::max(l.y0, (l.y1 - h) / 2 * 2);
    x = std::clamp(x / 6 * 6, l.x0, xmax);
    y = std::clamp(y / 2 * 2, l.y0, ymax);
    if (clear(l, x, y, w, h)) return {x, y};
    // Straight up, down, left and right to where it is clear, and of those the
    // shortest way. In rows and columns from the wanted place outwards.
    std::optional<TimecodePlace> best;
    double best_d = 0;
    const auto consider = [&](int px, int py) {
        if (!clear(l, px, py, w, h)) return false;
        const double d = std::hypot(px - x, py - y);
        if (!best || d < best_d) { best = TimecodePlace{px, py}; best_d = d; }
        return true;
    };
    for (int dir : {-1, 1}) {
        for (int py = y + 2 * dir; py >= l.y0 && py <= ymax; py += 2 * dir)
            if (consider(x, py)) break;
        for (int px = x + 6 * dir; px >= l.x0 && px <= xmax; px += 6 * dir)
            if (consider(px, y)) break;
    }
    // A corner between the clock and the edge can have no way out.
    return best.value_or(TimecodePlace{std::clamp((l.x0 + l.x1 - w) / 2 / 6 * 6, l.x0, xmax), ymax});
}

const TimecodeBurn::Glyph& TimecodeBurn::glyph(char c) const {
    return glyphs_[std::size_t(c == ':' ? 10 : c == ';' ? 11 : c - '0')];
}

TimecodeBurn::TimecodeBurn(const TextRenderer& tr, const TextLine& line, const VideoFormat& fmt,
                           const TimecodeLimits& lim) {
    outline_ = outline_px(line.size, fmt.height);
    background_ = line.background;
    const std::string all = "0123456789:;";
    int top = 1 << 30, bottom = -1, digit = 0, mark = 0;
    for (std::size_t i = 0; i < all.size(); ++i) {
        auto& g = glyphs_[i];
        TextLine one = line;
        one.text = std::string(1, all[i]);
        one.x = one.y = 0;
        g.ink = tr.render(one, fmt.width, fmt.height);
        g.advance = g.ink.width - 4;   // render() leaves 4 pixels after the last letter
        int left = g.ink.width, right = -1;
        for (int r = 0; r < g.ink.height; ++r)
            for (int c = 0; c < g.ink.width; ++c)
                if (g.ink.alpha[g.ink.at(c, r)] > 0.f) {
                    top = std::min(top, r);
                    bottom = std::max(bottom, r);
                    left = std::min(left, c);
                    right = std::max(right, c);
                }
        const int need = std::max(g.advance, right - left + 1 + 2 * outline_);
        int& most = i < 10 ? digit : mark;
        most = std::max(most, need);
    }
    if (bottom < top) top = 0, bottom = glyphs_[0].ink.height - 1;   // a font without digits
    digit = up_to_six(digit);
    mark = up_to_six(mark);
    const int pad = up_to_six(outline_ + 2);
    top_ = top - outline_ - 2;
    height_ = (bottom - top + 1 + 2 * (outline_ + 2) + 1) / 2 * 2;

    const timecode::Timecode t = timecode::label(0, fmt.fps_num, fmt.fps_den);
    const std::string text = std::string("10:23:45") + (t.drop ? ";" : ":") + "12";
    int x = pad;
    for (char c : text) {
        const int w = c >= '0' && c <= '9' ? digit : mark;
        places_.push_back({c, x, w});
        x += w;
    }
    width_ = x + pad;
    fits_ = width_ <= lim.x1 - lim.x0;
    const auto p = timecode_place(lim, int(std::lround(line.x * fmt.width)), int(std::lround(line.y * fmt.height)), width_, height_);
    x0_ = p.x;
    y0_ = p.y;
    for (const auto& pl : places_)
        if (pl.c != ':' && pl.c != ';') cells_.push_back({x0_ + pl.x, pl.width});
}

// Character c into frame `f`, whose first column is column frame_x of the
// picture and whose first row is the box's.
void TimecodeBurn::put(Frame& f, char c, int cell_x, int cell_w, int frame_x) const {
    const Glyph& g = glyph(c);
    Overlay ov = g.ink;
    ov.x0 = (cell_x - frame_x + (cell_w - g.advance) / 2) & ~1;
    ov.y0 = -top_;
    composite(f, outline_of(ov, outline_));
    composite(f, ov);
}

void TimecodeBurn::draw_on(Frame& f) {
    faces_.assign(cells_.size(), {});
    if (!fits_) return;
    const auto part = [&](int x, int w) {
        Frame o(w, height_);
        for (int r = 0; r < height_; ++r) {
            std::copy_n(&f.y[std::size_t(y0_ + r) * f.width + x], w, &o.y[std::size_t(r) * w]);
            std::copy_n(&f.cb[std::size_t(y0_ + r) * (f.width / 2) + x / 2], w / 2, &o.cb[std::size_t(r) * (w / 2)]);
            std::copy_n(&f.cr[std::size_t(y0_ + r) * (f.width / 2) + x / 2], w / 2, &o.cr[std::size_t(r) * (w / 2)]);
        }
        return o;
    };
    const auto back = [&](const Frame& o, int x) {
        for (int r = 0; r < height_; ++r) {
            std::copy_n(&o.y[std::size_t(r) * o.width], o.width, &f.y[std::size_t(y0_ + r) * f.width + x]);
            std::copy_n(&o.cb[std::size_t(r) * (o.width / 2)], o.width / 2, &f.cb[std::size_t(y0_ + r) * (f.width / 2) + x / 2]);
            std::copy_n(&o.cr[std::size_t(r) * (o.width / 2)], o.width / 2, &f.cr[std::size_t(y0_ + r) * (f.width / 2) + x / 2]);
        }
    };
    if (background_) {
        Frame box(width_, height_);
        std::fill(box.y.begin(), box.y.end(), std::uint16_t(64));
        std::fill(box.cb.begin(), box.cb.end(), std::uint16_t(512));
        std::fill(box.cr.begin(), box.cr.end(), std::uint16_t(512));
        back(box, x0_);
    }
    std::size_t cell = 0;
    for (const auto& p : places_) {
        const int x = x0_ + p.x;
        const Frame under = part(x, p.width);
        if (p.c == ':' || p.c == ';') {
            Frame o = under;
            put(o, p.c, x, p.width, x);
            back(o, x);
            continue;
        }
        auto& faces = faces_[cell++];
        for (char c = '0'; c <= '9'; ++c) {
            faces.push_back(under);
            put(faces.back(), c, x, p.width, x);
        }
    }
}

std::vector<float> TimecodeBurn::sample() const {
    std::vector<float> a(std::size_t(width_) * std::size_t(height_), 0.f);
    for (const auto& p : places_) {
        const Glyph& g = glyph(p.c);
        const int x = (p.x + (p.width - g.advance) / 2) & ~1;
        for (int r = 0; r < g.ink.height; ++r)
            for (int c = 0; c < g.ink.width; ++c) {
                const int px = x + c, py = r - top_;
                if (px < p.x || py < 0 || px >= p.x + p.width || py >= height_) continue;
                float& d = a[std::size_t(py) * std::size_t(width_) + std::size_t(px)];
                d = std::max(d, g.ink.alpha[g.ink.at(c, r)]);
            }
    }
    return a;
}

int TimecodeBurn::digit_of(const timecode::Timecode& t, std::size_t cell) {
    const int f = t.wire_frames();
    switch (cell) {
        case 0: return t.hours / 10;
        case 1: return t.hours % 10;
        case 2: return t.minutes / 10;
        case 3: return t.minutes % 10;
        case 4: return t.seconds / 10;
        case 5: return t.seconds % 10;
        case 6: return f / 10;
        default: return f % 10;
    }
}

}  // namespace valid::gen
