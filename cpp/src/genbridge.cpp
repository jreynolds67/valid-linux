#include "valid/genbridge.hpp"

#include "valid/gen/qr_beacon.hpp"
#include "valid/gen/text.hpp"
#include "valid/json.hpp"
#include "valid/png.hpp"

#include <map>
#include <memory>
#include <mutex>

#include <cmath>
#include <cstdio>
#include <filesystem>

namespace valid::genbridge {

namespace fs = std::filesystem;

namespace {

double channel(const std::string& hex, std::size_t at) {
    return std::stoi(hex.substr(at, 2), nullptr, 16) / 255.0;
}

std::string hex_of(double r, double g, double b) {
    auto c = [](double v) { return static_cast<int>(std::lround(std::fmin(1.0, std::fmax(0.0, v)) * 255.0)); };
    char s[8];
    std::snprintf(s, sizeof s, "#%02X%02X%02X", c(r), c(g), c(b));
    return s;
}

}  // namespace

static gen::TextLine to_gen(const idents::TimecodeLine& t) {
    gen::TextLine g;
    g.timecode = true;
    g.background = t.background;
    g.x = t.x;
    g.y = t.y;
    g.size = t.size;
    g.r = channel(t.color, 1);
    g.g = channel(t.color, 3);
    g.b = channel(t.color, 5);
    return g;
}

std::vector<gen::TextLine> to_gen(const idents::Text& t) {
    std::vector<gen::TextLine> out;
    for (const auto& l : t.lines) {
        gen::TextLine g;
        g.text = l.text;
        g.x = l.x;
        g.y = l.y;
        g.size = l.size;
        g.r = channel(l.color, 1);
        g.g = channel(l.color, 3);
        g.b = channel(l.color, 5);
        out.push_back(std::move(g));
    }
    if (t.timecode.show) out.push_back(to_gen(t.timecode));
    return out;
}

idents::Offsets offsets_of(const gen::AudioConfig& a) {
    idents::Offsets o;
    o.global_ms = a.global_offset_ms;
    for (int i = 0; i < idents::kChannels; ++i) o.channel_ms[static_cast<std::size_t>(i)] = a.channel_offset_ms[static_cast<std::size_t>(i)];
    for (int i = 0; i < idents::kChannels; ++i) o.invert[static_cast<std::size_t>(i)] = a.invert[static_cast<std::size_t>(i)];
    for (int i = 0; i < idents::kChannels; ++i)
        o.phase_samples[static_cast<std::size_t>(i)] = a.carrier_shift_samples[static_cast<std::size_t>(i)];
    return o;
}

std::array<gen::ToneRole, gen::kChannels> to_gen(const idents::Tones& t) {
    std::array<gen::ToneRole, gen::kChannels> out{};
    for (int i = 0; i < gen::kChannels; ++i) out[static_cast<std::size_t>(i)] = gen::parse_tone_role(t[static_cast<std::size_t>(i)]);
    return out;
}

idents::Tones tones_of(const gen::AudioConfig& a) {
    idents::Tones t;
    for (int i = 0; i < gen::kChannels; ++i) t[static_cast<std::size_t>(i)] = gen::tone_role_name(a.tone[static_cast<std::size_t>(i)]);
    return t;
}

idents::Text text_of(const gen::GeneratorConfig& cfg, const std::string& fonts_dir) {
    idents::Text t;
    if (!cfg.font_path.empty() && !fonts_dir.empty()) {
        std::error_code ec;
        const fs::path font = fs::weakly_canonical(cfg.font_path, ec);
        const fs::path dir = fs::weakly_canonical(fonts_dir, ec);
        const std::string name = font.filename().string();
        if (!ec && font.parent_path() == dir && idents::safe_font_name(name)) t.font = name;
    }
    for (const auto& g : cfg.text) {
        if (g.timecode) {
            t.timecode = {true, g.background, g.x, g.y, g.size, hex_of(g.r, g.g, g.b)};
            continue;
        }
        idents::Line l;
        l.text = g.text;
        l.x = g.x;
        l.y = g.y;
        l.size = g.size;
        l.color = hex_of(g.r, g.g, g.b);
        t.lines.push_back(std::move(l));
    }
    return t;
}

void start_with_saved_text(gen::GeneratorConfig& cfg, const genpanel::Options& panel) {
    std::error_code ec;
    if (panel.text_file.empty() || !fs::exists(panel.text_file, ec)) return;
    try {
        const auto text = idents::load(panel.text_file, idents::font_list(panel.fonts_dir));
        auto with = cfg;
        with.font_path = text.font.empty() ? std::string() : (fs::path(panel.fonts_dir) / text.font).string();
        with.text = to_gen(text);
        with.default_idents = false;
        const gen::Generator drawable(with);   // throws here, not when the output starts
        cfg = std::move(with);
    } catch (const std::exception&) {
    }
}

genpanel::Hooks hooks(const gen::GeneratorConfig& base, gen::LiveGenerator* live, const std::string& fonts_dir) {
    genpanel::Hooks h;
    h.initial_voice = (live ? live->settings() : base).audio.voice;
    h.live_voice = [live](const gen::VoiceConfig& v) {
        gen::validate(v);
        if (live) live->set_voice(v);
    };
    // Placement preview: the same TextRenderer the generator composites
    // with, at the output raster, so box and glyphs match pixel for pixel.
    // One renderer per font file, kept (a font is a few MB at most).
    auto cache = std::make_shared<std::pair<std::mutex, std::map<std::string, std::shared_ptr<gen::TextRenderer>>>>();
    h.layout = [base, live, cache](const idents::Text& text, const std::string& font_path) -> std::string {
        const gen::GeneratorConfig cfg = live ? live->settings() : base;
        const gen::VideoFormat fmt = cfg.format;
        const auto coverage = [](const std::vector<float>& alpha, int w, int h) {
            std::vector<std::uint8_t> a(alpha.size());
            for (std::size_t i = 0; i < a.size(); ++i)
                a[i] = static_cast<std::uint8_t>(std::lround(std::fmin(1.0f, std::fmax(0.0f, alpha[i])) * 255.0f));
            return png::base64(png::encode_gray(a.data(), w, h, w));
        };
        std::string lines = "[";
        std::shared_ptr<gen::TextRenderer> tr;
        if (!font_path.empty()) {
            std::lock_guard<std::mutex> lk(cache->first);
            auto& slot = cache->second[font_path];
            if (!slot) slot = std::make_shared<gen::TextRenderer>(font_path);
            tr = slot;
        }
        for (const auto& g : to_gen(text)) {
            if (g.timecode) continue;
            if (lines.size() > 1) lines += ',';
            if (!tr) { lines += "null"; continue; }
            const gen::Overlay ov = tr->render(g, fmt.width, fmt.height);
            json::Object o;
            o.add("x0", ov.x0).add("y0", ov.y0).add("w", ov.width).add("h", ov.height);
            if (ov.width > 0 && ov.height > 0) o.add("png", coverage(ov.alpha, ov.width, ov.height));
            lines += o.str();
        }
        lines += "]";
        // The generator's own format and level labels, which it draws
        // whatever the text is: shown so the operator can keep clear of them.
        std::string fixed = "[";
        if (tr)
            for (const auto& label : gen::centre_labels(*tr, cfg)) {
                const auto b = gen::centre_label_box(label);
                if (b.width <= 0) continue;
                if (fixed.size() > 1) fixed += ',';
                fixed += json::Object().add("what", label.what).add("text", label.text).add("x0", b.x0).add("y0", b.y0)
                             .add("w", b.width).add("h", b.height).add("png", coverage(b.alpha, b.width, b.height)).str();
            }
        fixed += "]";
        // The QR code where the output engine draws it, with a sample code
        // in it (the real one changes with the clock). Sent also while it is
        // hidden; the page shows it when the QR code is on.
        gen::QrBeacon beacon(fmt, cfg.lead_in_frames);
        const gen::QrBox qb = beacon.box();
        std::vector<std::uint8_t> luma(static_cast<std::size_t>(fmt.width) * static_cast<std::size_t>(fmt.height));
        beacon.draw_luma8(luma.data(), fmt.width, beacon.symbol(0, 0, {0x00, 0x80}));
        const std::string qr =
            json::Object().add("x0", qb.x0).add("y0", qb.y0).add("w", qb.size).add("h", qb.size)
                .add("png", png::base64(png::encode_gray(
                                luma.data() + static_cast<std::size_t>(qb.y0) * static_cast<std::size_t>(fmt.width) + qb.x0,
                                qb.size, qb.size, fmt.width))).str();
        // The timecode's box with a time in it, shown or not, and where it may
        // not be: the page finds the nearest place as the generator does.
        const auto lim = gen::timecode_limits(cfg);
        json::Object tc;
        tc.add("cx", lim.cx).add("cy", lim.cy).add("r", lim.r).add("qx0", lim.qx0).add("qy0", lim.qy0)
            .add("qx1", lim.qx1).add("qy1", lim.qy1).add("x0", lim.x0).add("y0", lim.y0).add("x1", lim.x1).add("y1", lim.y1);
        if (tr) {
            const gen::TimecodeBurn burn(*tr, to_gen(text.timecode), fmt, lim);
            tc.add("w", burn.width()).add("h", burn.height()).add("png", coverage(burn.sample(), burn.width(), burn.height()));
        }
        return json::Object().add("width", fmt.width).add("height", fmt.height).add_raw("lines", lines)
            .add_raw("fixed", fixed).add_raw("qr", qr).add_raw("timecode", tc.str()).str();
    };
    h.check_font = [](const std::string& path) { gen::TextRenderer{path}; };
    if (live) {
        h.live_error = [live] { return live->last_error(); };
        h.live_text = [live](const idents::Text& text, const std::string& font_path) {
            live->set_text(font_path, to_gen(text), false);
        };
        h.live_offsets = [live](const idents::Offsets& o) {
            std::array<double, gen::kChannels> ch{};
            for (int i = 0; i < gen::kChannels; ++i) ch[static_cast<std::size_t>(i)] = o.channel_ms[static_cast<std::size_t>(i)];
            std::array<bool, gen::kChannels> inv{};
            for (int i = 0; i < gen::kChannels; ++i) inv[static_cast<std::size_t>(i)] = o.invert[static_cast<std::size_t>(i)];
            std::array<double, gen::kChannels> ph{};
            for (int i = 0; i < gen::kChannels; ++i) ph[static_cast<std::size_t>(i)] = o.phase_samples[static_cast<std::size_t>(i)];
            live->set_offsets(o.global_ms, ch, inv, ph);
        };
        h.live_tones = [live](const idents::Tones& t) { live->set_tones(to_gen(t)); };
        h.live_qr = [live](bool show) { live->set_show_qr(show); };
        if (live->can_timecode()) h.live_timecode = [live](bool on) { live->set_timecode(on); };
        h.live_picture = [live](const std::string& circle, bool edges) {
            live->set_picture(gen::parse_circle_mode(circle), edges);
        };
        const gen::GeneratorConfig on_air = live->settings();
        h.initial_tones = tones_of(on_air.audio);
        h.initial_show_qr = on_air.show_qr;
        h.initial_timecode = on_air.timecode;
        h.initial_circle = gen::circle_mode_name(on_air.clock.circle);
        h.initial_edge_markers = on_air.edge_markers;
        h.initial_offsets = offsets_of(on_air.audio);
        h.initial_text = text_of(on_air, fonts_dir);
        h.live_name = live->live_name();
    }
    return h;
}

}  // namespace valid::genbridge
