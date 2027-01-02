#include "valid/service.hpp"

#include "valid/cores.hpp"
#include "valid/network.hpp"
#include "valid/idents.hpp"

#include "valid/net/sim_output.hpp"
#include "valid/net/sim_port.hpp"
#include "valid/blits.hpp"
#include "valid/auto_reader.hpp"
#include "valid/glass.hpp"
#include "valid/qrmon.hpp"
#include "valid/meter.hpp"

#include "valid/gen/loopback.hpp"

#include "valid/ingest.hpp"
#include "valid/json.hpp"
#include "valid/boot.hpp"
#include "valid/log_writer.hpp"
#include "valid/profile.hpp"
#include "valid/raster_check.hpp"
#include "valid/st2110.hpp"
#include "valid/timecode.hpp"
#include "valid/dsp.hpp"
#include <set>
#include "valid/live.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>

namespace fs = std::filesystem;

namespace valid::service {

namespace {

// Channel rows the status always lists: the generator's 16, whatever the
// input delivers (missing ones are NOT_DELIVERED).
constexpr int kShownChannels = 16;

constexpr double kWebStatusIntervalS = 0.5;  // display model refresh to the web UI
// Built-in generator self-calibration: cycles of the zero-offset live
// stream read before its K_cal is set (every channel reads each cycle).
constexpr int kSelfCalCycles = 3;
constexpr const char* kSelfCalLock =
    "the built-in generator is measuring its path bias (all offsets at 0); offsets can be changed once it is done";
constexpr double kMeterIntervalS = 1.0 / 15;  // audio meters to the web UI (wall clock: display only)
// Capture queue between the source and the analyzer, for sources that can
// wait (files, the in-app loopback): about 1 s of 1080p. A capture card
// cannot wait, and gets ingest::live_buffer_bytes: acquiring 16 tones took
// four 1.2-1.4 s bursts back to back on a Xeon E5-1650 v3, 3-4 s behind.
constexpr std::size_t kIngestBufferBytes = ingest::kMinBufferBytes;
constexpr std::size_t kMaxAnalysisErrors = 5;  // within 60 s of stream time
// Input watchdog (wall clock): no unit at all from the source for this long
// (a card or flow that stopped calling back, a stalled decoder) resets the
// measurement and shows NO_INPUT, so nothing old is shown as current.
constexpr double kInputStallS = 2.0;

std::string resolve(const fs::path& base, const std::string& p) {
    if (p.empty()) return p;
    const fs::path x(p);
    return (x.is_absolute() ? x : base / x).lexically_normal().string();
}

bool get_bool(const json::Value& v, std::string_view key, bool dflt, const std::string& where) {
    const auto* x = v.find(key);
    if (!x) return dflt;
    if (x->type() != json::Value::Type::Bool) throw std::runtime_error(where + ": \"" + std::string(key) + "\" must be true or false");
    return x->as_bool();
}

// Generator settings shared by input.type "generator" (the in-app loopback)
// and "output".
gen::GeneratorConfig parse_generator(const json::Value& in, const fs::path& base, const std::string& where) {
    gen::GeneratorConfig g;
    try {
        g.format = gen::find_offered_format(in.string("format").value_or("1080p59.94"));
        g.background = gen::parse_background(in.string("background").value_or("pathological"));
        g.audio.tone_dbfs = in.number("level_dbfs").value_or(g.audio.tone_dbfs);
        // As valid generate --level-dbfs: this level goes on the wire.
        if (!(g.audio.tone_dbfs >= gen::kMinToneDbfs && g.audio.tone_dbfs <= gen::kMaxToneDbfs))
            throw std::runtime_error("level_dbfs must be -30 to -12 dBFS");
        g.audio.global_offset_ms = in.number("offset_ms").value_or(0.0);
        if (const auto* co = in.find("channel_offsets_ms")) {
            if (!co->is_object()) throw std::runtime_error("channel_offsets_ms must be an object");
            for (const auto& [k, v] : co->as_object()) {
                char* end = nullptr;
                const long ch = std::strtol(k.c_str(), &end, 10);
                if (*end || ch < 1 || ch > gen::kChannels || !v.is_number())
                    throw std::runtime_error("channel_offsets_ms keys are channels 1-16, values ms");
                g.audio.channel_offset_ms[static_cast<std::size_t>(ch - 1)] = v.as_number();
            }
        }
        if (const auto* inv = in.find("invert_channels")) {
            if (!inv->is_array()) throw std::runtime_error("invert_channels must be an array of channels 1-16");
            for (const auto& v : inv->as_array()) {
                const double ch = v.is_number() ? v.as_number() : 0;
                if (ch < 1 || ch > gen::kChannels || ch != std::floor(ch))
                    throw std::runtime_error("invert_channels must be an array of channels 1-16");
                g.audio.invert[static_cast<std::size_t>(ch - 1)] = true;
            }
        }
        g.audio.tone = gen::tone_preset(in.string("tones").value_or("valid"));
        if (const auto bv = in.string("blits_variant")) g.audio.blits = gen::parse_blits_variant(*bv);
        if (const auto* br = in.find("blits_ring")) {  // older key: false = a plain (Blank) circle
            if (br->type() != json::Value::Type::Bool) throw std::runtime_error("blits_ring must be true or false");
            g.clock.circle = br->as_bool() ? gen::CircleMode::Blits : gen::CircleMode::Blank;
        }
        if (const auto c = in.string("circle")) g.clock.circle = gen::parse_circle_mode(*c);
        if (const auto* ct = in.find("channel_tones")) {
            if (!ct->is_object()) throw std::runtime_error("channel_tones must be an object");
            for (const auto& [k, v] : ct->as_object()) {
                char* end = nullptr;
                const long ch = std::strtol(k.c_str(), &end, 10);
                if (*end || ch < 1 || ch > gen::kChannels || !v.is_string())
                    throw std::runtime_error("channel_tones keys are channels 1-16, values valid/L/R/C/LFE/Ls/Rs or L2..Rs2");
                g.audio.tone[static_cast<std::size_t>(ch - 1)] = gen::parse_tone_role(v.as_string());
            }
        }
        for (double v : g.audio.channel_offset_ms)
            if (!(std::abs(v + g.audio.global_offset_ms) <= 6000.0))
                throw std::runtime_error("total channel offset must be within +/-6000 ms");
        g.font_path = resolve(base, in.string("font").value_or(""));
        if (const auto* t = in.find("text")) {
            if (!t->is_array()) throw std::runtime_error("text must be an array of \"x,y,size,#RRGGBB,TEXT\"");
            for (const auto& line : t->as_array()) {
                if (!line.is_string()) throw std::runtime_error("text entries must be strings");
                g.text.push_back(gen::parse_text_line(line.as_string()));
            }
        }
        g.default_idents = get_bool(in, "default_idents", true, where);
        // "edge_dashes" is the older name of the edge markers switch.
        g.edge_markers = get_bool(in, "edge_markers", get_bool(in, "edge_dashes", true, where), where);
        g.show_qr = get_bool(in, "show_qr", true, where);
        g.timecode = get_bool(in, "timecode", false, where);
        if (const auto* vo = in.find("voice")) g.audio.voice = idents::parse_voice(*vo);
    } catch (const std::exception& e) {
        throw std::runtime_error(where + ": " + e.what());
    }
    return g;
}

// The network's settings, and the routes that the inputs which listen to the
// network and the output follow from then on (network.hpp).
void load_network(Config& c, const json::Value& doc, const fs::path& base) {
    static const json::Value none = json::parse("{}");
    const auto* net = doc.find("network");
    const auto* n = doc.find("nmos");
    net::Settings usual;
    usual.nmos = n && n->is_object() && !n->find("enabled");   // the object alone turns it on
    c.network = c.network_config = net::parse_settings(doc, usual);
    if (!net) net = &none;
    if (!n) n = &none;
    const auto file = net->string("settings_file").value_or("network_settings.json");
    c.network_file = file.empty() ? "" : resolve(base, file);
    std::error_code ec;
    if (!c.network_file.empty() && fs::exists(c.network_file, ec)) {
        try {
            c.network = net::parse_settings(json::parse_file(c.network_file), c.network_config);
        } catch (const std::exception& e) {
            throw std::runtime_error(c.network_file + ": " + e.what());
        }
    }
    for (const char* moved : {"interface", "output_video", "output_audio", "output_ancillary"})
        if (n->find(moved)) throw std::runtime_error(std::string("nmos.") + moved + " is now in \"network\": \"interfaces\", and \"output\" with \"video\", \"audio\" and \"ancillary\"");

    // One value, or a list of them.
    const auto each = [](const json::Value& of, const char* key, const auto& f) {
        const auto* v = of.find(key);
        if (!v || v->is_null()) return;
        if (v->is_array()) for (const auto& x : v->as_array()) f(x);
        else f(*v);
    };
    auto& o = c.nmos;
    o.host = n->string("host").value_or(o.host);
    o.state_file = resolve(base, n->string("state_file").value_or("nmos_state.json"));
    each(*n, "registry", [&](const json::Value& v) {
        if (!v.is_string()) throw std::runtime_error("nmos.registry must be an address or a list of addresses");
        if (!v.as_string().empty()) o.registries.push_back(nmos::base_url(v.as_string()));
    });
    if (const auto* out = net->find("output")) {
        std::vector<std::pair<std::string, int>> used;
        for (std::size_t e = 0; e < net::kEssences; ++e) {
            const std::string kind = e == 0 ? "video" : e == 1 ? "audio" : "ancillary", setting = "network.output." + kind;
            each(*out, kind.c_str(), [&](const json::Value& v) {
                const auto a = nmos::multicast_address(v.is_string() ? v.as_string() : "", setting);
                if (std::find(used.begin(), used.end(), a) != used.end()) throw std::runtime_error(setting + ": " + a.first + ":" + std::to_string(a.second) + " is given twice");
                used.push_back(a);
                c.output_to[e].push_back(a);
            });
            if (c.output_to[e].size() > net::kPaths) throw std::runtime_error(setting + " can be two addresses at most, red and blue");
        }
    }
    bool any = false;
    for (auto& in : c.inputs)
        if (in.type == "st2110" && in.net_device != "sim") { in.route = std::make_shared<net::Route>(); any = true; }   // "sim" is its own sender
    if (c.output_enabled) { c.output_route = std::make_shared<net::Route>(); any = true; }
    c.send_format = std::make_shared<net::SendFormat>(c.network);
    bool card = c.output_enabled && c.output_device == "card";
    for (const auto& in : c.inputs) card = card || (in.type == "st2110" && in.net_device == "card");
    if (card || c.ptp_device == "card") {
        if (c.network.interfaces.empty()) throw std::runtime_error("the network card needs its ports: \"network\": \"interfaces\"");
        if (c.ptp_device == "sim") throw std::runtime_error("network.ptp.device must be \"card\" with inputs or an output on the network card");
        c.ptp_device = "card";   // all of it goes by the card's clock
        c.card_options = net::parse_card(*net);
        c.uses_card = true;
    }
    if (!any && c.uses_card) return;   // for its clock alone
    if (!any && doc.find("network") && !doc.find("nmos") && !net->find("interfaces") && !net->find("output")) return;   // it is about the clock only
    if (!any) throw std::runtime_error("there is nothing to connect: it needs an \"output\", or an input that listens to the network");
    c.network_enabled = true;
}

}  // namespace

std::string utc_now() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
    const std::time_t tt = system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &tt);
#else
    gmtime_r(&tt, &tm);
#endif
    char buf[96];  // room for any int the compiler cannot bound
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, static_cast<int>(ms));
    return buf;
}

Config load_config(const std::string& path) {
    Config c;
    c.config_path = path;
    const fs::path base = fs::absolute(path).parent_path();
    json::Value doc;
    try {
        doc = json::parse_file(path);
    } catch (const std::exception& e) {
        throw std::runtime_error(path + ": " + e.what());
    }
    if (!doc.is_object()) throw std::runtime_error(path + ": not a JSON object");

    const auto* in1 = doc.find("input");
    const auto* ins = doc.find("inputs");
    if (in1 && ins) throw std::runtime_error(path + ": give \"input\" or \"inputs\", not both");
    std::vector<const json::Value*> in_list;
    if (ins) {
        if (!ins->is_array() || ins->as_array().empty() || ins->as_array().size() > std::size_t(kMaxInputs))
            throw std::runtime_error(path + ": \"inputs\" must be a list of 1 to " + std::to_string(kMaxInputs) + " inputs");
        for (const auto& v : ins->as_array()) in_list.push_back(&v);
    } else if (in1) {
        in_list.push_back(in1);
    }
    if (in_list.empty()) throw std::runtime_error(path + ": missing \"input\" object");
    for (std::size_t i = 0; i < in_list.size(); ++i) {
        const json::Value* in = in_list[i];
        const std::string where = in_list.size() > 1 ? "inputs[" + std::to_string(i) + "]" : std::string("input");
        if (!in->is_object()) throw std::runtime_error(path + ": " + where + " must be an object");
        InputConfig x;
        x.index = static_cast<int>(i);
        x.type = in->string("type").value_or("file");
        if (x.type == "file") {
            x.path = resolve(base, in->string("path").value_or(""));
            if (x.path.empty()) throw std::runtime_error(path + ": " + where + ".path is required for a file input");
            x.audio_path = resolve(base, in->string("audio_path").value_or(""));
            x.realtime = get_bool(*in, "realtime", true, path);
            x.loop = get_bool(*in, "loop", false, path);
        } else if (x.type == "generator") {
            // The in-app loopback: generator output straight into the reader.
            if (in_list.size() > 1)
                throw std::runtime_error(path + ": the in-app loopback input works alone; for several inputs use \"output\" "
                                         "of type \"st2110\" with inputs on device \"sim-output\"");
            x.generator = parse_generator(*in, base, path + ": " + where);
            x.realtime = get_bool(*in, "realtime", true, path);
            const double mf = in->number("max_frames").value_or(0.0);
            if (!(mf >= 0 && mf == std::floor(mf))) throw std::runtime_error(path + ": " + where + ".max_frames must be a whole number >= 0");
            x.generator_max_frames = static_cast<long long>(mf);
        } else if (x.type == "st2110") {
            x.net_device = in->string("device").value_or("");
            if (x.net_device != "sim" && x.net_device != "sim-output" && x.net_device != "card")
                throw std::runtime_error(path + ": " + where + ".device must be \"card\", \"sim\" or \"sim-output\"");
            x.net_channels = static_cast<int>(in->number("channels").value_or(16));
            if (x.net_channels < 1 || x.net_channels > 64) throw std::runtime_error(path + ": " + where + ".channels must be 1-64");
            if (x.net_device == "sim") x.generator = parse_generator(*in, base, path + ": " + where);   // else the output's, below
            if (x.net_device == "card") {
                // What is expected; the pictures say what comes.
                const auto name = in->string("format").value_or("1080p59.94");
                try {
                    x.generator.format = gen::find_offered_format(name);
                } catch (const std::exception& e) {
                    throw std::runtime_error(path + ": " + where + ".format: " + e.what());
                }
            } else            if (x.generator.format.interlaced)
                throw std::runtime_error(path + ": " + where + ".format: the simulated ST 2110 input sends progressive formats only");
            x.realtime = get_bool(*in, "realtime", true, path);
            const double mf = in->number("max_frames").value_or(0.0);
            if (!(mf >= 0 && mf == std::floor(mf))) throw std::runtime_error(path + ": " + where + ".max_frames must be a whole number >= 0");
            x.generator_max_frames = static_cast<long long>(mf);
        } else {
            throw std::runtime_error(path + ": " + where + ".type must be \"file\", \"generator\" or \"st2110\"");
        }
        c.inputs.push_back(std::move(x));
    }

    // Generator out (spec 5.2c, 15.3): the generator played out of a card.
    if (const auto* o = doc.find("output")) {
        if (!o->is_object()) throw std::runtime_error(path + ": \"output\" must be an object");
        c.output_enabled = get_bool(*o, "enabled", true, path);
        if (o->string("type").value_or("st2110") != "st2110") throw std::runtime_error(path + ": output.type must be \"st2110\"");
        c.output_device = o->string("device").value_or("");
        if (c.output_device != "sim" && c.output_device != "card") throw std::runtime_error(path + ": output.device must be \"card\" or \"sim\"");
        c.output_preroll_frames = static_cast<int>(o->number("preroll_frames").value_or(60));
        if (c.output_preroll_frames < 2 || c.output_preroll_frames > 600)
            throw std::runtime_error(path + ": output.preroll_frames must be 2-600");
        c.output_generator = parse_generator(*o, base, path + ": output");
        if (c.output_enabled && c.inputs.front().type == "generator")
            throw std::runtime_error(path + ": \"output\" and the in-app loopback input are exclusive "
                                     "(use input.type \"st2110\" with device \"sim-output\" to loop the output back)");
    }

    for (auto& in : c.inputs) {
        if (in.type != "st2110" || in.net_device != "sim-output") continue;
        if (!c.output_enabled || c.output_device != "sim")
            throw std::runtime_error(path + ": an input on device \"sim-output\" needs an \"output\" on device \"sim\"");
        in.generator = c.output_generator;   // its format
    }

    // NTP: time.nist.gov, falling back to time.google.com, unless the
    // config names others ("" turns NTP or the fallback off). Servers saved
    // from the web UI's Settings (clock.settings_file) win over both.
    c.clock.ntp_server = utc::kDefaultNtpServer;
    c.clock.fallback_server = utc::kDefaultNtpFallback;
    std::string clock_file = resolve(base, "clock_settings.json");
    const auto* network = doc.find("network");
    if (network && !network->is_object()) throw std::runtime_error(path + ": \"network\" must be an object");
    if (const auto* p = network ? network->find("ptp") : nullptr) {
        const std::string where = path + ": network.ptp";
        if (!p->is_object()) throw std::runtime_error(where + " must be an object");
        c.ptp_device = p->string("device").value_or("");
        if (!c.ptp_device.empty() && c.ptp_device != "sim" && c.ptp_device != "card") throw std::runtime_error(where + ".device must be \"card\" or \"sim\"");
        auto& l = c.ptp;
        for (const auto& [key, to] : {std::pair{"poll_s", &l.poll_s}, std::pair{"window_s", &l.window_s}, std::pair{"lock_ns", &l.lock_ns},
                                      std::pair{"silent_s", &l.silent_s}, std::pair{"steady_s", &l.steady_s}, std::pair{"hold_ppm", &l.hold_ppm}}) {
            *to = p->number(key).value_or(*to);
            if (!(*to > 0)) throw std::runtime_error(where + "." + key + " must be a number > 0");
        }
    }
    c.latency_alert_ms = network ? network->number("latency_alert_ms").value_or(c.latency_alert_ms) : c.latency_alert_ms;
    if (!(c.latency_alert_ms > 0)) throw std::runtime_error(path + ": network.latency_alert_ms must be a number > 0");
    net::StampSettings stamp_check;
    if (const auto* k = network ? network->find("stamp_check") : nullptr) {
        const std::string where = path + ": network.stamp_check";
        if (!k->is_object()) throw std::runtime_error(where + " must be an object");
        auto& s = stamp_check;
        s.limit_us = k->number("limit_us").value_or(0);
        if (!(s.limit_us >= 0)) throw std::runtime_error(where + ".limit_us must be a number >= 0");
        const double learn = k->number("learn").value_or(s.learn);
        if (!(learn >= 2 && learn <= 1000 && learn == std::floor(learn))) throw std::runtime_error(where + ".learn must be 2-1000");
        s.learn = static_cast<int>(learn);
        for (const auto& [key, to] : {std::pair{"window_s", &s.window_s}, std::pair{"times", &s.times}, std::pair{"least_card_us", &s.least_card_us}, std::pair{"least_us", &s.least_us}}) {
            *to = k->number(key).value_or(*to);
            if (!(*to > 0)) throw std::runtime_error(where + "." + key + " must be a number > 0");
        }
    }
    if (const auto* k = doc.find("clock")) {
        if (!k->is_object()) throw std::runtime_error(path + ": \"clock\" must be an object");
        c.clock.ntp_server = k->string("ntp_server").value_or(c.clock.ntp_server);
        c.clock.fallback_server = k->string("fallback_server").value_or(c.clock.fallback_server);
        if (const auto f = k->string("settings_file")) clock_file = resolve(base, *f);
        if (const auto j = k->string("timecode_jam_time")) {
            try {
                c.timecode_jam_min = timecode::parse_jam_time(*j);
            } catch (const std::invalid_argument& e) {
                throw std::runtime_error(path + ": " + e.what());
            }
        }
        c.clock.interval_s = k->number("interval_s").value_or(64.0);
        c.clock.max_delay_ms = k->number("max_delay_ms").value_or(250.0);
        if (c.clock.interval_s < 1 || c.clock.interval_s > 3600 || c.clock.max_delay_ms <= 0)
            throw std::runtime_error(path + ": clock needs 1 <= interval_s <= 3600 and max_delay_ms > 0");
    }

    c.mode = doc.string("mode").value_or("AUTO");
    if (c.mode != "AUTO" && c.mode != "VALID" && c.mode != "GLASS")
        throw std::runtime_error(path + ": mode must be \"AUTO\", \"VALID\" or \"GLASS\"");
    if (const auto* g = doc.find("glass")) {
        if (!g->is_object()) throw std::runtime_error(path + ": \"glass\" must be an object");
        c.glass_distance_m = g->number("distance_m").value_or(0.0);
        c.glass_shutter_fraction = g->number("shutter_fraction").value_or(0.5);
        c.glass_phone_model = g->string("phone_model").value_or("");
        if (c.glass_distance_m < 0 || c.glass_distance_m > 50 || c.glass_shutter_fraction < 0 || c.glass_shutter_fraction > 1)
            throw std::runtime_error(path + ": glass needs 0 <= distance_m <= 50 and 0 <= shutter_fraction <= 1");
        if (const auto* r = g->find("roi")) {
            if (!r->is_array() || r->as_array().size() != 4)
                throw std::runtime_error(path + ": glass.roi must be [x, y, w, h]");
            std::array<int, 4> v{};
            for (std::size_t i = 0; i < 4; ++i) {
                if (!r->as_array()[i].is_number()) throw std::runtime_error(path + ": glass.roi must be numbers");
                v[i] = static_cast<int>(r->as_array()[i].as_number());
            }
            if (v[0] < 0 || v[1] < 0 || v[2] < 8 || v[3] < 8)
                throw std::runtime_error(path + ": glass.roi needs x, y >= 0 and w, h >= 8");
            c.glass_roi = v;
        }
    }
    c.profile_path = resolve(base, doc.string("profile").value_or(""));
    c.profile_dir = resolve(base, doc.string("profile_dir").value_or(""));
    if (c.mode == "VALID" && c.profile_path.empty() == c.profile_dir.empty())
        throw std::runtime_error(path + ": give exactly one of \"profile\" or \"profile_dir\"");
    if (!c.profile_path.empty() && !c.profile_dir.empty())
        throw std::runtime_error(path + ": give only one of \"profile\" or \"profile_dir\"");
    c.allow_profile_mismatch = get_bool(doc, "allow_profile_mismatch", false, path);
    c.calibration_path = resolve(base, doc.string("calibration").value_or(""));

    if (const auto* labels = doc.find("channel_labels")) {
        if (!labels->is_object()) throw std::runtime_error(path + ": channel_labels must be an object");
        for (const auto& [k, v] : labels->as_object()) {
            char* end = nullptr;
            const long ch = std::strtol(k.c_str(), &end, 10);
            if (*end || ch < 1 || ch > 64 || !v.is_string())
                throw std::runtime_error(path + ": channel_labels keys are channel numbers, values strings");
            c.channel_labels[static_cast<int>(ch)] = v.as_string();
        }
    }
    if (const auto* log = doc.find("log")) {
        c.log_stdout = get_bool(*log, "stdout", true, path);
        c.log_file = resolve(base, log->string("file").value_or(""));
        c.log_retention_days = static_cast<int>(log->number("retention_days").value_or(c.log_retention_days));
        c.log_max_file_mb = log->number("max_file_mb").value_or(c.log_max_file_mb);
        if (c.log_retention_days < 0 || c.log_max_file_mb < 0)
            throw std::runtime_error(path + ": log.retention_days and log.max_file_mb must be >= 0");
    }
    c.status_interval_s = doc.number("status_interval_s").value_or(c.status_interval_s);
    if (c.status_interval_s <= 0) throw std::runtime_error(path + ": status_interval_s must be > 0");
    if (const auto* a = doc.find("analyzer")) {
        c.filter_window = static_cast<int>(a->number("filter_window").value_or(c.filter_window));
        c.analysis_interval_s = a->number("analysis_interval_s").value_or(c.analysis_interval_s);
        c.video_window_cycles = a->number("video_window_cycles").value_or(c.video_window_cycles);
        c.buffer_s = a->number("buffer_s").value_or(c.buffer_s);
        if (c.filter_window < 1 || c.analysis_interval_s <= 0 || c.video_window_cycles < 1 || !(c.buffer_s >= 0))
            throw std::runtime_error(path + ": analyzer settings out of range");
    }
    c.web.clock_file = clock_file;
    c.web.clock_config_primary = c.clock.ntp_server;
    c.web.clock_config_fallback = c.clock.fallback_server;
    if (!clock_file.empty() && fs::exists(clock_file)) {
        try {
            const auto saved = json::parse_file(clock_file);
            c.clock.ntp_server = saved.string("ntp_server").value_or(c.clock.ntp_server);
            c.clock.fallback_server = saved.string("fallback_server").value_or(c.clock.fallback_server);
            if (const auto j = saved.string("timecode_jam_time")) c.timecode_jam_min = timecode::parse_jam_time(*j);
        } catch (const std::exception& e) {
            throw std::runtime_error(clock_file + ": " + e.what());
        }
    }
    c.web.ui_file = resolve(base, "web_ui.json");  // web.ui_file: "" turns saving layout defaults off
    if (const auto* w = doc.find("web")) {
        if (!w->is_object()) throw std::runtime_error(path + ": \"web\" must be an object");
        c.web_enabled = get_bool(*w, "enabled", true, path);
        c.web.host = w->string("host").value_or(c.web.host);
        c.web.port = static_cast<int>(w->number("port").value_or(c.web.port));
        c.web.static_dir = resolve(base, w->string("static_dir").value_or(""));
        if (c.web.port < 0 || c.web.port > 65535) throw std::runtime_error(path + ": web.port out of range");
        if (const auto* pv = w->find("preview")) {
            if (!pv->is_object()) throw std::runtime_error(path + ": web.preview must be an object");
            c.web.preview = get_bool(*pv, "enabled", true, path);
            c.web.preview_fps = pv->number("fps").value_or(c.web.preview_fps);
            c.web.preview_width = static_cast<int>(pv->number("width").value_or(c.web.preview_width));
            c.web.preview_quality = static_cast<int>(pv->number("quality").value_or(c.web.preview_quality));
            if (c.web.preview_fps < 0 || c.web.preview_fps > 60 || c.web.preview_width < 64 ||
                c.web.preview_quality < 1 || c.web.preview_quality > 100)
                throw std::runtime_error(path + ": web.preview needs 0 <= fps <= 60, width >= 64, 1 <= quality <= 100");
        }
        if (const auto* ct = w->find("controls")) {
            if (!ct->is_object()) throw std::runtime_error(path + ": web.controls must be an object");
            c.web.controls = get_bool(*ct, "enabled", true, path);
            // "token" was a password for the controls; older configs may still have it.
        }
        // Readout table columns: a default set of hidden columns, and the
        // file the page saves its own default to (next to the config).
        if (const auto uf = w->string("ui_file")) c.web.ui_file = resolve(base, *uf);
        if (const auto* cols = w->find("columns")) {
            const auto* h = cols->is_object() ? cols->find("hidden") : nullptr;
            if (!h || !h->is_array()) throw std::runtime_error(path + ": web.columns needs \"hidden\": [column keys]");
            c.web.default_hidden_columns.clear();
            for (const auto& v : h->as_array()) {
                if (!v.is_string()) throw std::runtime_error(path + ": web.columns.hidden must hold strings");
                c.web.default_hidden_columns.push_back(v.as_string());
            }
        }
    }
    // Names given on the page replace the config's; "web.labels_file": ""
    // turns saving them off.
    c.web.channel_labels = c.channel_labels;
    {
        const auto* w = doc.find("web");
        const auto lf = (w && w->is_object() ? w->string("labels_file") : std::nullopt).value_or("channel_labels.json");
        if (!lf.empty()) c.web.labels_file = resolve(base, lf);
    }
    {
        // Guards the generator settings and the channel names;
        // "generator.password_file": "" turns it off.
        const auto* g = doc.find("generator");
        const auto pf = (g && g->is_object() ? g->string("password_file") : std::nullopt).value_or("generator_password.json");
        if (!pf.empty()) c.web.generator_password_file = resolve(base, pf);
    }
    if (const auto* g = doc.find("generator")) {
        if (!g->is_object()) throw std::runtime_error(path + ": \"generator\" must be an object");
        c.panel_enabled = get_bool(*g, "enabled", true, path);
        auto& o = c.panel;
        o.text_file = resolve(base, g->string("text_file").value_or("generator_text.json"));
        o.fonts_dir = resolve(base, g->string("fonts_dir").value_or("fonts"));
        if (c.panel_enabled && !c.web_enabled)
            throw std::runtime_error(path + ": \"generator\" needs \"web\" enabled (it is edited in the web UI)");
        c.web.generator = c.panel_enabled;
        c.web.fonts_dir = o.fonts_dir;
    }
    if (doc.find("network") || doc.find("nmos")) {
        try {
            load_network(c, doc, base);
        } catch (const std::exception& e) {
            throw std::runtime_error(path + ": " + e.what());
        }
        c.nmos = node_options(c, c.network);
        c.ptp.domain = c.network.ptp_domain;   // the one saved on the page, if any
    }
    // An old config's "display" (offset colour limits) is ignored: the page
    // colours offsets by the AV timing bar's own limits.
    for (auto& in : c.inputs) in.stamp_check = stamp_check;
    return c;
}

void open_card(Config& cfg, std::function<void(const std::string&)> log) {
    if (!cfg.uses_card) return;
    int inputs = 0;
    for (const auto& in : cfg.inputs) inputs += in.type == "st2110" && in.net_device == "card";
    cfg.card = net::Card::open(cfg.network, cfg.card_options, inputs, std::move(log));
    for (auto& in : cfg.inputs) in.card = cfg.card;
}

std::unique_ptr<source::Source> open_source(const InputConfig& in, const std::atomic<bool>* stop,
                                            const std::function<void(int, int)>& drawn) {
    if (in.type == "file") {
        source::FileOptions o;
        o.path = in.path;
        o.audio_path = in.audio_path;
        o.realtime = in.realtime;
        o.loop = in.loop;
        o.stop = stop;
        return std::make_unique<source::FileSource>(std::move(o));
    }
    if (in.type == "st2110" && in.net_device != "sim") {
        profile::InputFormat f;
        const auto& v = in.generator.format;
        f.width = v.width;
        f.height = v.height;
        f.fps_num = v.fps_num * v.fields();
        f.fps_den = v.fps_den;
        f.progressive = !v.interlaced;
        f.by_field = v.interlaced;
        f.audio_channels = in.net_channels;
        if (in.net_device == "card") {
            if (!in.card) throw source::SourceError("the network card is not open");
            return std::make_unique<net::NetSource>(in.card->input(f, stop, in.route), in.stamp_check);
        }
        return std::make_unique<net::NetSource>(std::make_unique<net::WirePort>(net::shared_wire(), f, stop, in.route), in.stamp_check);
    }
    if (in.type == "generator" || in.type == "st2110") {
        gen::LoopbackOptions o;
        o.drawn = drawn;
        o.realtime = in.realtime;
        o.max_frames = in.generator_max_frames;
        o.stop = stop;
        o.utc_now = [] { return utc::process_clock().now_ns(); };
        o.utc_quality = [] { return utc::quality(utc::process_clock().status()); };
        try {
            auto from = std::make_unique<gen::LoopbackSource>(in.generator, o);
            if (in.type == "generator") return from;
            net::SimOptions s;
            s.realtime = in.realtime;
            return std::make_unique<net::NetSource>(std::make_unique<net::SimPort>(std::move(from), in.net_channels, std::move(s)), in.stamp_check);
        } catch (const std::exception& e) {
            throw source::SourceError(std::string("generator: ") + e.what());
        }
    }
    throw source::SourceError("input type \"" + in.type + "\" is not implemented yet");
}

std::unique_ptr<source::Source> open_source(const Config& cfg, const std::atomic<bool>* stop) {
    if (cfg.inputs.empty()) throw source::SourceError("no input configured");
    return open_source(cfg.inputs.front(), stop);
}

std::unique_ptr<playout::GeneratorOutput> open_output(const Config& cfg, const std::function<void(int, int)>& drawn) {
    timecode::set_process_jam(cfg.timecode_jam_min);
    if (!cfg.output_enabled) return nullptr;
    playout::PlayoutOptions o;
    o.drawn = drawn;
    o.preroll_frames = cfg.output_preroll_frames;
    o.utc_now = [] { return utc::process_clock().now_ns(); };
    o.utc_quality = [] { return utc::quality(utc::process_clock().status()); };
    o.ptp_good = [] {
        const auto* card = utc::process_clock().card();
        return !card || card->state().locked;
    };
    try {
        o.name = "simulated ST 2110 output";
        o.live_name = "network output";
        if (cfg.output_device == "card") {
            if (!cfg.card) throw std::runtime_error("the network card is not open");
            o.name = "ST 2110 output";
            o.open = [card = cfg.card, route = cfg.output_route, format = cfg.send_format] { return card->output(route, format); };
        } else
            o.open = [route = cfg.output_route] { return std::make_unique<net::SimOutput>(net::shared_wire(), net::SimSendOptions{}, route); };
        return std::make_unique<playout::GeneratorOutput>(cfg.output_generator, o);
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("output: ") + e.what());
    }
}

namespace {

// An input that cannot wait: its queue is long, tone estimates and the QR
// search run beside the reading.
bool is_live(const std::string& source_class) { return source_class == "st2110"; }

// One unit after the reader has seen it, with what the reader had to say, or
// only the latter (after a command). Made by the thread that measures the
// input, finished by the service thread.
struct Measured {
    std::optional<ingest::OwnedUnit> unit;
    std::string error;                // measuring it failed; the reader was restarted
    std::vector<live::Event> events;
    std::vector<live::Measurement> readings;
    std::shared_ptr<const live::Snapshot> snapshot;   // when it may have changed
    std::shared_ptr<const struct Reading> now;        // from this unit on: the input has another format
    std::string other_raster;         // raster::Check::other()
};

// How an input of one format is read: chosen at the start, and again when a
// card's input follows its source to another format.
struct Reading {
    profile::InputFormat fmt;
    std::string format_short;         // "1080p59.94"
    profile::SourceProfile prof;
    bool use_valid = true, use_glass = true;
    std::string no_valid_why;
    profile::FormatCheck check;
    bool overridden = false;
    std::optional<calibration::Entry> kcal_valid, kcal_glass;
    std::string glass_cfg_mode, glass_cal_mode;
};

// Rings when any input has something for the service thread.
struct Bell {
    std::mutex m;
    std::condition_variable cv;
};

// Several inputs: units measured but not finished by the service thread, at most
// (a frame and its sound are two: 1 s of input at 59.94). The reader waits
// beyond that, and its capture queue takes the rest.
constexpr std::size_t kMeasuredAhead = 120;
// Stream time between two snapshots of a reader with nothing new to say.
constexpr double kSnapshotIntervalS = 0.1;

// One input's whole analysis (MatchBox manual 8.3.8: every input is
// measured all the time): its source and capture queue, profile and K_cal,
// readers, QR sources, UTC timeline and watchdog.
//
// With several inputs each is measured on a thread of its own (start_reader), so
// that neither ever waits for the other. The reader (`an`) is then that thread's
// alone: the service thread sends commands (on_reader) and reads what comes
// back (take_measured, snapshot).
// Everything else is the service thread's. With one input the service thread
// does both, one unit at a time.
struct Lane : Reading {
    int index = 0;                    // 0-based
    source::Source* src = nullptr;
    std::string src_class;
    // The measuring thread's, like `an`: a reader for an input that has
    // changed its format, and how that one is read.
    std::function<std::pair<std::shared_ptr<const Reading>, std::unique_ptr<live::AutoReader>>(const profile::InputFormat&)> read_as;
    std::optional<int> coherence_ref; // the operator's, for the next reader too
    raster::Check raster;
    std::unique_ptr<live::AutoReader> an;
    std::string other_raster;         // the picture is in this format, not in fmt; empty: it fits
    utc::Timeline input_utc;          // stream time on this machine's clock, see utc_of()
    std::int64_t arrivals_from_ns = 0;   // pictures that arrived before this do not count for it
    std::unique_ptr<qrmon::Monitor> qr = std::make_unique<qrmon::Monitor>();
    double qr_from_s = -1e18;         // cycles from before this are another source's
    // The signal is gone, and what comes back can be another source: its
    // name, Latency and Content start anew.
    void forget_source(double t_s) {
        qr->reset();
        qr_from_s = t_s;
    }
    std::unique_ptr<ingest::Ingest> capture;
    // The capture thread's: levels, and when they are due on the page (wall
    // clock: a file read faster than real time does not flood the browser).
    meter::Meter meters;
    std::chrono::steady_clock::time_point next_meter;
    st2110::Status ip_now;
    std::string ip_why;
    std::string sound_refused;     // the last reason said
    bool no_stamps_said = false;
    latency::Alert latency_alert;
    double alert_due_s = 0;
    int ip_channels = 0;
    std::chrono::steady_clock::time_point last_unit;
    std::deque<double> analysis_errors;
    double stream_t = 0;
    bool stalled = false, ended = false;
    // When its status is due in the log and on the page (stream time), and
    // the same while it is stalled (wall clock).
    double next_status = 0, next_web = 0;
    std::chrono::steady_clock::time_point stall_log_at, stall_web_at;
    long long sound_filled = 0;       // times the card left out sound and silence took its place
    long long frames = 0;
    // Built-in generator self-calibration (loopback input only).
    gen::LoopbackSource* loopback = nullptr;
    bool self_cal = false;
    double self_cal_from = -1;
    std::vector<double> self_cal_deltas;
    std::set<long long> self_cal_cycles;
    std::optional<calibration::Entry> kcal_for(std::string_view mode) const {
        return mode == "GLASS" ? kcal_glass : kcal_valid;
    }

    Lane() = default;
    ~Lane() { stop_reader(); }
    Lane(const Lane&) = delete;
    Lane& operator=(const Lane&) = delete;

    // --- on the thread that measures ---

    // Shows the unit to the reader and collects what it says.
    Measured measure(ingest::OwnedUnit&& owned) {
        Measured out;
        const source::Unit u = owned.view();
        read_t = u.t_s < read_t - 1.0 ? u.t_s : std::max(read_t, u.t_s);
        try {
            switch (u.kind) {
                case source::Unit::Kind::Frame:
                    an->push_frame(u.frame, u.t_s);
                    if (!is_live(src_class)) break;
                    raster.push(u.frame, u.t_s);
                    if (raster.other() != other_seen) {
                        other_seen = raster.other();
                        // Nothing read from the picture before counts.
                        if (!other_seen.empty()) an->restart("the picture is " + other_seen + ", not the input's format", u.t_s);
                    }
                    break;
                case source::Unit::Kind::Audio:
                    if (u.missing) an->sound_missing(u.t_s, u.t_s + double(u.missing) / 48000);   // cards only
                    an->push_audio(u.audio, u.channels, u.t_s);
                    break;
                case source::Unit::Kind::Discontinuity:
                    an->discontinuity(u.text, u.t_s);
                    if (u.clock_restarted || u.format) {
                        raster.reset();
                        other_seen.clear();
                    }
                    if (u.format && read_as) {
                        collect(out);   // the old reader's last words
                        auto [now, reader] = read_as(*u.format);
                        an = std::move(reader);
                        if (coherence_ref) an->set_coherence_ref(coherence_ref);
                        out.now = std::move(now);
                    }
                    break;
                case source::Unit::Kind::End: break;
            }
        } catch (const std::exception& e) {
            out.error = e.what();
            if (out.error.empty()) out.error = "unknown";
            an->restart("analysis error", read_t);
        }
        out.unit = std::move(owned);
        collect(out);
        return out;
    }
    void collect(Measured& out) {
        for (auto& e : an->take_events()) out.events.push_back(std::move(e));
        for (auto& m : an->take_measurements()) out.readings.push_back(std::move(m));
        out.other_raster = other_seen;
    }

    // --- on the service thread ---

    // From here on this input is measured on its own thread, until its end.
    void start_reader(Bell& b) {
        bell = &b;
        latest = std::make_shared<const live::Snapshot>(an->snapshot());
        reader = std::thread([this] { read(); });
    }
    // Runs `f`, which uses the reader, on the thread that measures; what it
    // changes comes back like a unit's readings.
    void on_reader(std::function<void()> f) {
        if (reader.joinable()) {
            std::lock_guard lk(bell->m);
            commands.push_back(std::move(f));
        } else {
            f();
        }
    }
    // The next unit measured by the input's thread; false: none waiting.
    bool take_measured(Measured& out) {
        {
            std::lock_guard lk(bell->m);
            if (measured.empty()) return false;
            out = std::move(measured.front());
            measured.pop_front();
        }
        bell->cv.notify_all();
        if (out.snapshot) latest = out.snapshot;
        return true;
    }
    // Nothing waits to be measured or finished: what is missing is the
    // source's doing.
    bool idle() const {
        std::lock_guard lk(bell->m);
        return waiting_for_input && measured.empty();
    }
    // After the input's end, or to give up: the reader is this thread's again.
    void stop_reader() {
        if (!reader.joinable()) return;
        {
            std::lock_guard lk(bell->m);
            reader_quit = true;
        }
        bell->cv.notify_all();
        reader.join();
        for (auto& f : commands) f();
        commands.clear();
    }
    std::shared_ptr<const live::Snapshot> snapshot() const {
        return reader.joinable() ? latest : std::make_shared<const live::Snapshot>(an->snapshot());
    }

private:
    void read() {
        double snapshot_t = -1e300;
        for (bool end = false; !end;) {
            std::deque<std::function<void()>> todo;
            {
                std::unique_lock lk(bell->m);
                bell->cv.wait(lk, [&] { return reader_quit || measured.size() < kMeasuredAhead; });
                if (reader_quit) return;
                todo.swap(commands);
            }
            Measured out;
            if (!todo.empty()) {
                try {
                    for (auto& f : todo) f();
                } catch (const std::exception& e) {
                    out.error = e.what();
                }
                collect(out);
            } else {
                ingest::OwnedUnit u;
                if (!capture->pop_for(0.02, u)) {
                    std::lock_guard lk(bell->m);
                    waiting_for_input = true;
                    continue;
                }
                end = u.kind == source::Unit::Kind::End;
                {
                    std::lock_guard lk(bell->m);
                    waiting_for_input = false;
                }
                out = measure(std::move(u));
            }
            if (!todo.empty() || out.now || !out.error.empty() || !out.events.empty() || !out.readings.empty() ||
                std::abs(read_t - snapshot_t) >= kSnapshotIntervalS) {
                out.snapshot = std::make_shared<const live::Snapshot>(an->snapshot());
                snapshot_t = read_t;
            }
            {
                std::lock_guard lk(bell->m);
                measured.push_back(std::move(out));
            }
            bell->cv.notify_all();
        }
    }

    double read_t = 0;                    // stream time measured so far
    std::string other_seen;               // raster.other(), as last looked at
    std::shared_ptr<const live::Snapshot> latest;
    // Under bell->m:
    Bell* bell = nullptr;
    std::deque<Measured> measured;
    std::deque<std::function<void()>> commands;
    bool waiting_for_input = false, reader_quit = false;
    std::thread reader;
};

std::string short_format(const profile::InputFormat& fmt) {
    char b[32];
    std::snprintf(b, sizeof b, "%d%c%.2f", fmt.height, fmt.progressive ? 'p' : 'i', fmt.fps());
    std::string r = b;
    while (r.back() == '0') r.pop_back();
    if (r.back() == '.') r.pop_back();
    return r;
}

// Luma and audio as the capture queue holds them, bytes per second.
double queued_bytes_per_s(const profile::InputFormat& f) {
    return double(f.width) * f.height * f.fps() + double(f.sample_rate) * f.audio_channels * sizeof(double);
}

// Latency this far below 0 is not measuring noise.
constexpr double kLatencySlackMs = 2.0;
// Asks each card for its ST 2110 state about once a second, on a thread of
// its own: a driver call per value and flow, which must not hold up the
// measuring of any input. For display and the log only.
class IpPoller {
public:
    explicit IpPoller(std::vector<const source::Source*> srcs) : srcs_(std::move(srcs)), latest_(srcs_.size()) {
        if (!srcs_.empty()) thread_ = std::thread([this] { run(); });
    }
    ~IpPoller() {
        {
            std::lock_guard lk(m_);
            quit_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    IpPoller(const IpPoller&) = delete;
    IpPoller& operator=(const IpPoller&) = delete;

    // What the card said since the last call; nullopt: nothing new.
    std::optional<st2110::CardReport> take(const source::Source* src) {
        std::lock_guard lk(m_);
        for (std::size_t i = 0; i < srcs_.size(); ++i)
            if (srcs_[i] == src) return std::exchange(latest_[i], std::nullopt);
        return std::nullopt;
    }

private:
    void run() {
        std::unique_lock lk(m_);
        while (!cv_.wait_for(lk, std::chrono::seconds(1), [&] { return quit_; })) {
            for (std::size_t i = 0; i < srcs_.size() && !quit_; ++i) {
                lk.unlock();
                std::optional<st2110::CardReport> r;
                try {
                    r = srcs_[i]->ip_report();
                } catch (const std::exception&) {
                    // The next one may do: what is shown stays.
                }
                lk.lock();
                if (r) latest_[i] = std::move(r);
            }
        }
    }

    const std::vector<const source::Source*> srcs_;
    std::vector<std::optional<st2110::CardReport>> latest_;
    std::mutex m_;
    std::condition_variable cv_;
    bool quit_ = false;
    std::thread thread_;
};

}  // namespace

Summary run(const Config& cfg, source::Source& src, const std::vector<std::ostream*>& out,
            const std::atomic<bool>& stop, web::Server* web, const playout::GeneratorOutput* output) {
    return run(cfg, std::vector<source::Source*>{&src}, out, stop, web, output);
}

Summary run(const Config& cfg, const std::vector<source::Source*>& srcs, const std::vector<std::ostream*>& out,
            const std::atomic<bool>& stop, web::Server* web, const playout::GeneratorOutput* output, boot::Progress* boot) {
    Summary sum;
    if (srcs.empty()) throw std::invalid_argument("service::run: no input");
    const bool multi = srcs.size() > 1;
    std::vector<std::unique_ptr<Lane>> lanes;
    for (std::size_t i = 0; i < srcs.size(); ++i) {
        auto l = std::make_unique<Lane>();
        l->index = static_cast<int>(i);
        l->src = srcs[i];
        l->fmt = srcs[i]->format();
        l->src_class = srcs[i]->source_class();
        l->format_short = short_format(l->fmt);   // for fail()
        if (is_live(l->src_class)) {
            qrmon::Options q;
            q.background = true;
            l->qr = std::make_unique<qrmon::Monitor>(q);
        }
        l->next_status = cfg.status_interval_s;
        lanes.push_back(std::move(l));
    }
    // Whose stream time dates what is not about one input.
    Lane& first = *lanes.front();

    // Recent events, for clients that connect later.
    std::deque<std::pair<std::string, std::string>> recent;  // (t, text)
    // A log stream that stops taking lines is reported once, on the other
    // streams and the web UI, and in every status line until it takes lines
    // again (audit 3 M3).
    logfile::LogWriter log(
        out,
        [](const std::string& text) {
            return json::Object().add("t", utc_now()).add("type", "event").add("text", text).str();
        },
        [web](const std::string& event_line, const std::string& text) {
            if (web) web->publish("event", event_line);
            std::fprintf(stderr, "valid run: %s\n", text.c_str());
        });
    auto write = [&](const json::Object& o, const char* type, int input = web::Server::kAllInputs) {
        std::string s = o.str();
        if (web && std::string_view(type) != "status_log") web->publish(type, s, input);  // UI gets its own status
        log.write(std::move(s));
    };
    auto line = [](const char* type) {
        json::Object o;
        o.add("t", utc_now()).add("type", type);
        return o;
    };
    auto event = [&](double stream_t, const std::string& text) {
        auto o = line("event");
        o.add("stream_t", stream_t).add("text", text);
        recent.emplace_back(utc_now(), text);
        while (recent.size() > 50) recent.pop_front();
        write(o, "event");
    };
    // An input's own event: says which input when there are several.
    auto lane_event = [&](const Lane& l, double t, const std::string& text) {
        event(t, multi ? "input " + std::to_string(l.index + 1) + ": " + text : text);
    };
    auto tag = [&](json::Object& o, const Lane& l) -> json::Object& {
        if (multi) o.add("input", l.index + 1);
        return o;
    };
    auto fail = [&](int code, const std::string& msg) {
        if (web) {
            json::Object st;
            st.add("type", "status").add("state", code == kRefused ? "REFUSED" : "ERROR").add("error", msg)
                .add("format", first.fmt.describe()).add("source", first.src_class);
            web->set_status(st.str());
            web->publish("status", st.str());
        }
        write(line("error").add("message", msg), "error");
        sum.exit_code = code;
        sum.reason = msg;
        write(line("stop").add("reason", msg).add("exit_code", code).add("frames", sum.frames)
                  .add("measurements", sum.measurements), "stop");
        return sum;
    };
    auto input_name = [&](const Lane& l) { return multi ? "input " + std::to_string(l.index + 1) + " " : std::string(); };

    calibration::Store cal;
    try {
        cal = calibration::load(cfg.calibration_path);
    } catch (const std::exception& e) {
        return fail(kError, std::string("calibration: ") + e.what());
    }

    // How an input in this format is read. `refused`: why it cannot be; what
    // is returned then shows the mismatch and times nothing. Uses only what
    // does not change after the start: any thread. Throws on a bad profile.
    const std::size_t inputs = srcs.size();
    const auto choose = [&cfg, &cal, input_name](const Lane& l, const profile::InputFormat& fmt, std::string& refused) {
        Reading r;
        r.fmt = fmt;
        r.format_short = short_format(fmt);
        // Profile: explicit, or selected from a directory by the input format.
        // Readers: AUTO runs both and shows whichever signal is present;
        // VALID or GLASS pins one. The VALID reader needs a source profile;
        // in AUTO, an input no profile covers (a 720p30 camera) reads Glass only.
        r.use_valid = cfg.mode != "GLASS";
        r.use_glass = cfg.mode != "VALID";
        if (!r.use_valid) {
            // Glass only: no clock to profile.
        } else if (!cfg.profile_path.empty()) {
            r.prof = profile::load(cfg.profile_path);
        } else if (!cfg.profile_dir.empty()) {
            std::vector<std::string> report;
            auto sel = profile::select(cfg.profile_dir, fmt, &report);
            if (!sel) {
                std::string why = "no profile in '" + cfg.profile_dir + "' matches " + input_name(l) + "input " + fmt.describe();
                for (const auto& p : report) why += "; " + p;
                if (r.use_glass) {
                    r.use_valid = false;
                    r.no_valid_why = why;
                } else {
                    refused = why;
                }
            } else {
                r.prof = *sel;
            }
        } else {
            r.use_valid = false;
            r.no_valid_why = "no profile configured";
        }
        // K_cal keys: Glass calibrates per phone model (spec 8.3). The model
        // comes from the phone's own QR code (field 03) once one is read; until
        // then from the config's glass.phone_model, if any.
        r.glass_cfg_mode = cfg.glass_phone_model.empty() ? std::string("GLASS") : "GLASS:" + cfg.glass_phone_model;
        r.glass_cal_mode = r.glass_cfg_mode;
        if (r.use_valid) r.kcal_valid = cal.find("VALID", fmt.video_key(), l.src_class);
        if (r.use_glass) r.kcal_glass = cal.find(r.glass_cal_mode, fmt.video_key(), l.src_class);
        r.check = r.use_valid ? profile::check(r.prof, fmt) : profile::FormatCheck{};
        if (!r.use_valid) r.check.ok = true;
        if (!r.check.ok && !cfg.allow_profile_mismatch && refused.empty()) {
            refused = "profile '" + r.prof.name + "' does not match " + input_name(l) + "input " + fmt.describe();
            for (const auto& p : r.check.problems) refused += "; " + p;
        }
        r.overridden = !r.check.ok && cfg.allow_profile_mismatch;
        return r;
    };
    const auto make_reader = [&cfg, inputs](const Lane& l, const Reading& r) {
        live::Config lc;
        lc.profile = r.prof;
        lc.format = r.fmt;
        lc.allow_profile_mismatch = cfg.allow_profile_mismatch;
        lc.filter_window = cfg.filter_window;
        lc.analysis_interval_s = cfg.analysis_interval_s;
        lc.video_window_cycles = cfg.video_window_cycles;
        lc.background_estimates = is_live(l.src_class);
        // The network receiver places sound by its RTP numbers, to the sample.
        const std::optional<double> half_a_sample = l.src_class == "st2110" ? std::optional(0.5 / 48000) : std::nullopt;
        if (half_a_sample) lc.audio_tolerance_s = *half_a_sample;
        // Several inputs: a small fixed set each, together half the machine's
        // threads for the passes and one more each for the tone estimates.
        // With a full set each (8 + 3) their bursts filled every core of the
        // appliance PC (12 threads), and in 10 minutes with both inputs
        // searching again and again 9 pictures came in without sound and 17
        // went out late; with 3 + 1, none.
        if (inputs > 1) {
            lc.analysis_threads = std::clamp(int(usable_cores() / 2 / inputs), 1, 8);
            lc.estimate_threads = 1;
        }
        std::unique_ptr<live::Analyzer> valid_reader;
        std::unique_ptr<glass::Analyzer> glass_reader;
        if (r.use_glass) {
            glass::Config gc;
            gc.format = r.fmt;
            gc.distance_m = cfg.glass_distance_m;
            gc.shutter_fraction = cfg.glass_shutter_fraction;
            gc.roi = cfg.glass_roi;
            if (half_a_sample) gc.audio_tolerance_s = *half_a_sample;
            gc.filter_window = std::min(cfg.filter_window, 3);  // Glass sessions are short: 3 cycles = 12 s
            glass_reader = std::make_unique<glass::Analyzer>(gc);
        }
        if (r.use_valid) valid_reader = std::make_unique<live::Analyzer>(lc);
        return std::make_unique<live::AutoReader>(std::move(valid_reader), std::move(glass_reader));
    };
    auto say_uncal = [&](const Lane& l, double t) {
        if (!l.no_valid_why.empty()) lane_event(l, t, "VALID reader off (" + l.no_valid_why + "); reading MatchBox Glass only");
        if (l.use_valid && !l.kcal_valid && !l.self_cal)
            lane_event(l, t, "no K_cal for VALID " + l.fmt.video_key() + " from a " + l.src_class + " source: readings are UNCAL");
        if (l.use_glass && !l.kcal_glass)
            lane_event(l, t, "no K_cal for " + l.glass_cal_mode + " " + l.fmt.video_key() + " from a " + l.src_class +
                                 " source: Glass readings are UNCAL");
    };

    for (auto& lp : lanes) {
        Lane& l = *lp;
        std::string refused;
        try {
            static_cast<Reading&>(l) = choose(l, l.src->format(), refused);
        } catch (const std::exception& e) {
            return fail(kError, std::string("profile: ") + e.what());
        }
        const auto& kcal = l.use_valid ? l.kcal_valid : l.kcal_glass;  // the start line's

        {
            auto s = line("start");
            tag(s, l);
            s.add("version", kVersion).add("config", cfg.config_path).add("source", l.src_class)
                .add("input", l.src->describe()).add("format", l.fmt.describe()).add("mode", cfg.mode).add("valid_reader", l.use_valid)
                .add("glass_reader", l.use_glass).add("profile", l.prof.name)
                .add("profile_path", l.prof.path).add("profile_verified", l.prof.verified);
            if (multi) s.add("inputs", static_cast<int>(lanes.size()));
            if (kcal) s.add("k_cal_ms", kcal->k_cal_ms, 4).add("calibration", cal.path);
            else s.add_null("k_cal_ms").add("calibration", cal.path.empty() ? "none" : cal.path);
            write(s, "start");
        }
        if (!refused.empty()) return fail(kRefused, refused);
        // The built-in generator calibrates itself (Jack, Dec 14) from the
        // live stream: every offset, inversion and phase shift goes to 0 and
        // offset/tone changes are refused until the reader has measured
        // kSelfCalCycles cycles of it (LOCKED readings only); the median of those readings is the
        // path's K_cal. Then the configured offsets go back on air. An entry
        // in the calibration file still wins.
        l.loopback = dynamic_cast<gen::LoopbackSource*>(l.src);
        l.self_cal = l.use_valid && !l.kcal_valid && l.loopback;
        if (l.self_cal) {
            l.loopback->begin_hold();
            if (web) web->set_generator_lock(kSelfCalLock);
            lane_event(l, 0.0, "built-in generator: calibrating its path bias from the live stream, all offsets at 0; offset changes are locked until done");
        }
        say_uncal(l, 0.0);
        l.an = make_reader(l, l);
        l.read_as = [&l, choose, make_reader](const profile::InputFormat& fmt) {
            std::string why;   // the reader says the same: PROFILE_MISMATCH
            auto r = std::make_shared<const Reading>(choose(l, fmt, why));
            return std::pair(r, make_reader(l, *r));
        };
    }
    struct ReleaseOnExit {
        std::vector<std::unique_ptr<Lane>>* lanes;
        web::Server* web;
        ~ReleaseOnExit() {
            for (auto& l : *lanes) {
                if (!l->self_cal) continue;
                l->loopback->end_hold();
                if (web) web->set_generator_lock("");
            }
        }
    } self_cal_guard{&lanes, web};

    auto label = [&](int ch) {
        if (web) return web->channel_label(ch);  // can be changed on the page
        const auto it = cfg.channel_labels.find(ch);
        return it == cfg.channel_labels.end() ? std::string() : it->second;
    };
    auto corrected = [&](const Lane& l, double raw, std::string_view mode) -> std::optional<double> {
        const auto k = l.kcal_for(mode);
        if (!k) return std::nullopt;
        return raw - k->k_cal_ms;
    };

    // Wall-clock time (QR Notes part 7): NTP status, and each input's
    // timeline on UTC, for absolute latency against a QR code's T and for
    // Content between inputs.
    utc::Clock& clock = utc::process_clock();
    // The correction goes on here, not on the arrivals: one that changes holds
    // at once, not when the arrivals from before it are forgotten.
    const auto utc_of = [&clock](const Lane& l, double stream_s) -> std::optional<std::int64_t> {
        const auto pc = l.input_utc.to_utc(stream_s);
        if (!pc) return std::nullopt;
        return *pc + clock.offset_ns();
    };
    // Auto K_cal key: GLASS:<model> from the Glass phone's QR code. A
    // model with no entry falls back to the configured key's entry.
    auto glass_model_from_qr = [&](Lane& l, double t) {
        const auto* p = l.qr->primary();
        if (!p || !p->is_glass() || !p->device || p->device->model.empty()) return;
        const std::string want = "GLASS:" + p->device->model;
        if (want == l.glass_cal_mode) return;
        l.glass_cal_mode = want;
        l.kcal_glass = cal.find(want, l.fmt.video_key(), l.src_class);
        std::string text = "Glass phone " + p->device->model + " read from its QR code: ";
        char b[96];
        if (l.kcal_glass) {
            std::snprintf(b, sizeof b, "K_cal %+.4f ms (", l.kcal_glass->k_cal_ms);
            text += b + want + ")";
        } else if (const auto fb = cal.find(l.glass_cfg_mode, l.fmt.video_key(), l.src_class)) {
            l.kcal_glass = fb;
            std::snprintf(b, sizeof b, "no K_cal for %s, using %s's %+.4f ms", want.c_str(), l.glass_cfg_mode.c_str(), fb->k_cal_ms);
            text += b;
        } else {
            text += "no K_cal for " + want + " " + l.fmt.video_key() + " from a " + l.src_class + " source: Glass readings are UNCAL";
        }
        lane_event(l, t, text);
    };
    // Logs and files what the reader said; true: there were readings.
    auto drain = [&](Lane& l, const Measured& said) {
        bool any = false;
        for (const auto& e : said.events) lane_event(l, e.t_s, e.text);
        const auto& ms = said.readings;
        for (const auto& m : ms) {
            ++sum.measurements;
            any = true;
            auto o = line("measurement");
            tag(o, l);
            o.add("stream_t", m.audio_epoch_s).add("mode", m.mode).add("family", m.family).add("source", l.src_class)
                .add("format", l.fmt.video_key()).add("channel", m.channel);
            if (const auto lb = label(m.channel); !lb.empty()) o.add("label", lb);
            o.add("status", analysis::status_name(m.status)).add("calibrated", l.kcal_for(m.mode).has_value())
                .add("offset_ms", corrected(l, m.headline_ms, m.mode), 4).add("raw_ms", m.headline_ms, 4)
                .add("cycle_raw_ms", m.delta_ms, 4).add("audio_epoch_s", m.audio_epoch_s, 6)
                .add("video_epoch_s", m.video_epoch_s, 6);
            if (l.overridden) o.add("profile_overridden", true);
            write(o, "measurement", l.index);
            // Absolute latency against QR event times (QR Notes part 7).
            if (const auto v = utc_of(l, m.video_epoch_s); v && m.video_epoch_s >= l.qr_from_s)
                l.qr->epoch(*v, utc_of(l, m.audio_epoch_s));
            if (l.self_cal && l.self_cal_from >= 0 && std::string_view(m.mode) == "VALID" && std::string_view(m.family) == "VALID" &&
                m.status == analysis::Status::Locked && m.audio_epoch_s > l.self_cal_from) {
                l.self_cal_deltas.push_back(m.delta_ms);
                l.self_cal_cycles.insert(std::llround(m.audio_epoch_s / l.prof.cycle_period_s.value_or(4.004)));
            }
        }
        return any;
    };
    // The display model (spec 9.2): header, every channel, recent events.
    // The same object is the log's periodic status line (without events)
    // and the web UI's /api/status. It shows the reference input.
    auto clock_json = [&](const Lane& l) {
        const auto c = clock.status();
        json::Object k;
        if (c.server.empty()) k.add_null("ntp_server");
        else k.add("ntp_server", c.server);
        k.add("primary", c.primary).add("fallback", c.fallback).add("on_fallback", c.on_fallback);
        k.add("synced", c.synced).add("offset_ms", c.checked_ns ? std::optional<double>(c.os_offset_ms) : std::nullopt, 3)
            .add("counter_ppm", c.counter_ppm, 2)
            .add("delay_ms", c.checked_ns ? std::optional<double>(c.delay_ms) : std::nullopt, 3)
            .add("stratum", c.stratum).add("input_on_utc", utc_of(l, 0).has_value());
        if (c.error.empty()) k.add_null("error");
        else k.add("error", c.error);
        k.add("from", utc::from_name(c.from));
        if (const auto* card = clock.card()) {
            const auto p = card->state();
            json::Object o;
            o.add("card", card->describe()).add("locked", p.locked).add("grandmaster", p.facts.grandmaster).add("domain", p.facts.domain)
                .add("error_us", c.from == utc::From::Ptp || c.from == utc::From::PtpHeld ? std::optional<double>(1e3 * c.ptp_error_ms) : std::nullopt, 3)
                .add("offset_us", p.facts.offset_ns ? std::optional<double>(*p.facts.offset_ns * 1e-3) : std::nullopt, 3)
                .add("read_error_us", p.readable ? std::optional<double>(p.read_error_ns * 1e-3) : std::nullopt, 3)
                .add("minus_ntp_ms", c.ptp_minus_ntp_ms, 3)
                .add("steps", p.steps).add("losses", p.losses);
            if (p.why.empty()) o.add_null("why");
            else o.add("why", p.why);
            k.add_raw("ptp", o.str());
        } else {
            k.add_null("ptp");
        }
        return k.str();
    };
    // How the generator output reaches the card; null without one.
    auto output_json = [&]() -> std::string {
        if (!output) return "null";
        const auto st = output->stats();
        json::Object o;
        o.add("late", st.late).add("dropped", st.dropped)
            .add("refused", st.refused).add("reopens", st.reopens);
        if (st.error.empty()) o.add_null("error");
        else o.add("error", st.error);
        o.add("timecode", output->settings().timecode).add("timecode_refused", st.timecode_refused);
        return o.str();
    };
    // Transport timing against the PTP frame grid (valid/transport.hpp).
    auto transport_json = [&](const Lane& l) {
        const auto r = l.src->transport();
        json::Object o;
        o.add("state", transport::state_name(r.state));
        if (r.why.empty()) o.add_null("why");
        else o.add("why", r.why);
        if (r.state == transport::State::Measuring) {
            o.add("offset_us", r.offset_us, 1).add("min_us", r.min_us, 1).add("max_us", r.max_us, 1)
                .add("lines", r.lines).add("pixels", r.pixels);
        } else {
            o.add_null("offset_us");
        }
        o.add("frames", r.frames).add("resolution_us", r.resolution_us, 2);
        if (r.ptp_locked) o.add("ptp_locked", *r.ptp_locked);
        else o.add_null("ptp_locked");
        if (r.margin_ns) o.add("margin_ns", *r.margin_ns);
        else o.add_null("margin_ns");
        return o.str();
    };
    // Video Timing (MatchBox manual 8.3.8-8.3.11), one row per input.
    // Content = the input's picture timing against the reference input's
    // (0.0 for the reference itself; inputs with QR codes must share a
    // source). The reference is the input the page looks at (Jack, Dec 17). Latency = picture delay from the QR source's T, with (n/5)
    // the lower of the source's clock score and ours. "qr": the input's QR
    // source is being read now (Jack, Dec 17: a check so nobody guesses),
    // "qr_time": and it carries a usable time. Transport: the input's
    // offset from the PTP grid minus the reference's (both measuring).
    auto video_timing = [&](const utc::Quality& ours, Lane& rl) {
        const auto ref_tr = rl.src->transport();
        std::string rows = "[";
        for (auto& lp : lanes) {
            Lane& l = *lp;
            const double t = l.stream_t;
            const auto now_utc = utc_of(l, t);
            json::Object in;
            const bool is_ref = &l == &rl;
            // A QR code can be read in a picture that lies in the wrong frame,
            // but nothing is known of when that picture came in.
            const bool fits = l.other_raster.empty();
            // Its signal is gone: the last code read says nothing about now.
            // (A recording that ended keeps its last readings, as the table does.)
            const bool gone = l.stalled, ref_gone = rl.stalled;
            in.add("input", l.index + 1).add("ref", is_ref).add("format", l.format_short)
                .add("state", multi && l.ended ? "ENDED" : l.stalled ? "NO_INPUT" : !l.other_raster.empty() ? "FORMAT_MISMATCH" : live::state_name(l.snapshot()->state))
                .add("picture_format", l.other_raster)
                .add("content_ms", fits && rl.other_raster.empty() && !gone && !ref_gone ? qrmon::content_ms(*l.qr, *rl.qr) : std::nullopt, 1);
            const auto* p = l.qr->primary();
            const bool reading = p && !l.ended && !gone && t - p->last_seen_s <= qrmon::kReadS;
            in.add("qr", reading).add("qr_time", reading && p->time_usable());
            if (p) in.add("source", qrmon::describe(*p)).add("source_id", p->id).add("kind", p->is_glass() ? "GLASS" : "MATCHBOX");
            else in.add_null("source");
            std::optional<double> latency;
            std::optional<int> quality;
            int n = 0;
            bool clocks_disagree = false;
            if (fits && !gone && p && p->time_usable() && now_utc) {
                const auto tm = l.qr->timing(*p, *now_utc);
                latency = tm.video_ms;
                n = tm.n;
                quality = qrmon::clock_score(*p, ours);
                // Seen before it was sent: the clocks are further apart than
                // they say.
                if (latency && *latency < -kLatencySlackMs) {
                    quality = 0;
                    clocks_disagree = true;
                }
            }
            in.add("latency_ms", latency, 2).add("n", n).add("our_score", utc::score(ours))
                .add("clocks_disagree", clocks_disagree);
            if (l.latency_alert.text().empty()) in.add_null("latency_alert");
            else in.add("latency_alert", l.latency_alert.text());
            if (quality) in.add("quality", *quality);
            else in.add_null("quality");
            if (p) in.add("source_score", utc::score(qrmon::source_quality(*p, ours)));
            const auto tr = l.src->transport();
            std::optional<double> tr_us;
            if (tr.state == transport::State::Measuring && ref_tr.state == transport::State::Measuring)
                tr_us = tr.offset_us - ref_tr.offset_us;
            in.add("transport_us", tr_us, 1);
            if (rows.size() > 1) rows += ',';
            rows += in.str();
        }
        return json::Object().add("ref", rl.index + 1).add_raw("inputs", rows + "]").str();
    };
    bool clock_was_synced = false, clock_was_fallback = false;
    auto clock_was_from = utc::From::Os;
    long long card_steps = 0;
    std::optional<int> odd_tai;
    bool ptp_off_ntp = false;
    // The time UTC is taken from, where there is a card with PTP.
    auto check_card_clock = [&](double t, const utc::Status& c) {
        const auto* card = clock.card();
        if (!card) return;
        const auto p = card->state();
        char b[320];
        if (c.from != clock_was_from) {
            switch (c.from) {
                case utc::From::Ptp: std::snprintf(b, sizeof b, "UTC is taken from PTP, grandmaster %s", p.facts.grandmaster.c_str()); break;
                case utc::From::PtpHeld: std::snprintf(b, sizeof b, "PTP cannot be trusted: %s. UTC goes on from where it was", p.why.c_str()); break;
                case utc::From::Ntp: std::snprintf(b, sizeof b, "UTC is taken from the time server %s: PTP is not locked", c.server.c_str()); break;
                case utc::From::Os: std::snprintf(b, sizeof b, "UTC is taken from this computer's clock: neither PTP nor a time server"); break;
            }
            event(t, b);
            clock_was_from = c.from;
        }
        if (p.steps != card_steps) {
            std::snprintf(b, sizeof b, "the network card's clock jumped (%lld times so far)", p.steps);
            event(t, b);
            card_steps = p.steps;
            // Arrivals stamped around then are off. Pictures from before it can still
            // be waiting to be read: one of them would hold as the earliest for 10 s.
            for (auto& lp : lanes) {
                lp->input_utc.reset();
                lp->arrivals_from_ns = utc::system_ns();
            }
        }
        // Time stamps count TAI; a grandmaster that thinks otherwise of UTC is set up wrong.
        const auto tai = p.facts.tai_minus_utc_s;
        if (p.locked && tai && *tai != utc::kTaiMinusUtcNs / 1000000000 && tai != odd_tai) {
            std::snprintf(b, sizeof b, "the grandmaster says that UTC is %d s behind PTP time; it is %d s, which VALID uses. Check the grandmaster",
                          *tai, int(utc::kTaiMinusUtcNs / 1000000000));
            event(t, b);
            odd_tai = tai;
        }
        // Another time altogether, not a matter of either's error.
        const bool off = c.ptp_minus_ntp_ms && std::fabs(*c.ptp_minus_ntp_ms) > 500;
        if (off && !ptp_off_ntp) {
            std::snprintf(b, sizeof b, "PTP and the time server %s disagree by %+.3f s: one of them is wrong", c.server.c_str(), *c.ptp_minus_ntp_ms * 1e-3);
            event(t, b);
        }
        if (c.ptp_minus_ntp_ms) ptp_off_ntp = off;
    };
    auto check_clock = [&](double t) {
        const auto c = clock.status();
        check_card_clock(t, c);
        if (c.primary.empty() && !clock_was_synced) return;
        if (c.synced == clock_was_synced && c.on_fallback == clock_was_fallback) return;
        clock_was_synced = c.synced;
        clock_was_fallback = c.on_fallback;
        char b[320];
        if (c.synced) std::snprintf(b, sizeof b, "clock synced to %s%s (offset %+.1f ms, round trip %.1f ms, stratum %d)",
                                    c.on_fallback ? "fallback " : "", c.server.c_str(), c.os_offset_ms, c.delay_ms, c.stratum);
        else std::snprintf(b, sizeof b, "clock lost sync with %s%s%s", c.server.c_str(), c.error.empty() ? "" : ": ", c.error.c_str());
        event(t, b);
    };
    // ST 2110 diagnostics (build plan item 10, display only): the card's
    // PTP lock and margin of error and the input audio flow layout from its
    // SDPs, polled about once a second (IpPoller). Not a measurement
    // input: the reader still learns offsets from the signal alone.
    auto read_ip = [&](const Lane& l) {
        const auto r = l.src->ip_report();
        return r ? st2110::summarize(*r, l.ip_channels) : st2110::no_input(l.ip_why);
    };
    auto ip_layout = [](const st2110::Status& s) {
        std::string k;
        for (const auto& a : s.audio)
            k += std::to_string(a.id) + ":" + std::to_string(a.info.channels) + a.info.encoding + "/" +
                 st2110::compact_order(a.info.groups) + ";";
        return k;
    };
    for (auto& lp : lanes) {
        Lane& l = *lp;
        l.ip_why = l.src_class == "generator" ? "loopback" : l.src_class == "file" ? "file input" : l.src_class;
        const auto ci = static_cast<std::size_t>(l.index);
        l.ip_channels = ci < cfg.inputs.size() && cfg.inputs[ci].type == "st2110" ? cfg.inputs[ci].net_channels : 0;
        l.ip_now = read_ip(l);
        if (l.ip_now.input == st2110::InputKind::Ip) lane_event(l, 0.0, "2110 input: " + l.ip_now.text);
    }
    std::vector<const source::Source*> ip_cards;
    for (const auto& l : lanes)
        if (l->ip_now.input == st2110::InputKind::Ip) ip_cards.push_back(l->src);
    IpPoller ip_poller(std::move(ip_cards));
    auto check_sound = [&](Lane& l, double t) {
        const auto* n = dynamic_cast<const net::NetSource*>(l.src);
        if (!n) return;
        for (const auto& e : n->take_events()) lane_event(l, t, e);
        // A card's port knows once the first packets are in.
        if (!l.no_stamps_said && n->stamps() == net::Stamps::Software) {
            lane_event(l, t, "the network card does not stamp the packets' arrival: Latency is less exact");
            l.no_stamps_said = true;
        }
        auto why = n->sound_refused();
        if (why == l.sound_refused) return;
        lane_event(l, t, why.empty() ? std::string("the sound that comes is used") : "the sound that comes is not used: " + why);
        l.sound_refused = std::move(why);
    };
    // What speaks against the input's Latency (valid/latency_alert.hpp). Only where
    // there is one to speak of: a source whose code carries a time.
    auto check_latency = [&](Lane& l, double t) {
        const double now = static_cast<double>(utc::system_ns()) * 1e-9;
        if (now < l.alert_due_s) return;
        l.alert_due_s = now + 0.25;
        std::string kind, text;
        const auto now_utc = utc_of(l, t);
        const auto* p = l.qr->primary();
        if (!l.stalled && !l.ended && l.other_raster.empty() && p && p->time_usable() && now_utc) {
            if (const auto* n = dynamic_cast<const net::NetSource*>(l.src))
                text = latency::arrival_fault({n->stamps(), n->stamps_unusable_s(), 1e-3 * n->stamps_moved_us()}, cfg.latency_alert_ms);
            if (!text.empty()) kind = "arrival";
            // Our own generator's time is off by the same: its Latency is not.
            if (const auto* card = clock.card(); text.empty() && card && !qrmon::is_ours(*p)) {
                const auto state = card->state();
                text = latency::clock_fault(clock.status(), &state, cfg.latency_alert_ms);
                if (!text.empty()) kind = "clock";
            }
            if (text.empty())
                if (const auto ms = l.qr->timing(*p, *now_utc).video_ms; ms && *ms < -kLatencySlackMs) {
                    char b[160];
                    std::snprintf(b, sizeof b, "The picture arrives %.1f ms before it was sent.", -*ms);
                    text = b;
                    kind = "early";
                }
        }
        const bool had = !l.latency_alert.text().empty();
        if (!l.latency_alert.update(kind, text, now)) return;
        if (const auto& said = l.latency_alert.text(); !said.empty()) lane_event(l, t, "Latency unreliable: " + said);
        else if (had) lane_event(l, t, "the Latency alert is over");
    };
    auto check_ip = [&](Lane& l, double t) {
        const auto r = ip_poller.take(l.src);
        if (!r) return;
        st2110::Status was = std::move(l.ip_now);
        l.ip_now = st2110::summarize(*r, l.ip_channels);
        if (l.ip_now.input != st2110::InputKind::Ip) return;
        const auto& p = l.ip_now.ptp;
        if (was.input == st2110::InputKind::Ip && was.ptp.locked != p.locked)
            lane_event(l, t, p.locked ? "PTP locked to grandmaster " + p.grandmaster : std::string("PTP lock LOST"));
        else if (was.ptp.locked && p.locked && was.ptp.grandmaster != p.grandmaster)
            lane_event(l, t, "PTP grandmaster changed: " + was.ptp.grandmaster + " -> " + p.grandmaster);
        if (was.input == st2110::InputKind::Ip && ip_layout(was) != ip_layout(l.ip_now))
            lane_event(l, t, "2110 audio layout changed: " + l.ip_now.text);
    };
    // What the page shows about one input, and that input's line in the log.
    auto status = [&](Lane& l, bool with_events) {
        const double t = l.stream_t;
        const auto ours = utc::quality(clock.status());
        const auto s = *l.snapshot();
        const auto& broles = s.blits;  // BLITS roles, groups and downmixes (live reader)
        std::optional<double> blits_period;
        const bool glass_shown = s.mode == "GLASS";
        const auto shown_kcal = l.kcal_for(s.mode);
        std::string chans = "[";
        for (const auto& c : s.channels) {
            if (chans.size() > 1) chans += ',';
            json::Object o;
            o.add("channel", c.channel);
            if (const auto lb = label(c.channel); !lb.empty()) o.add("label", lb);
            // Group, measured as MatchBox does: GLITS A-H from the carrier
            // frequency, BLITS 1/2 from the section-3 tone (2 / 1.5 kHz).
            const auto bi = static_cast<std::size_t>(c.channel - 1);
            const blits::ChannelResult* br = bi < broles.size() ? &broles[bi] : nullptr;
            if (!glass_shown) {
                if (c.family == "BLITS" && br && br->variant)
                    o.add("group", std::to_string(br->variant)).add("group_source", "blits");
                else if (c.f0_hz && (c.leg != audio::Leg::None || c.status == analysis::Status::MonoSumSuspect))
                    if (const char g = audio::glits_group(*c.f0_hz))
                        o.add("group", std::string(1, g)).add("group_source", "glits");
            }
            // 5.1 role, read from the signal only (never from config): a
            // BLITS ident if one is heard, else the VALID8 pair from the
            // measured tone and leg.
            if (br && br->role) o.add("role", *br->role).add("role_source", "blits");
            else if (c.f0_hz && c.status != analysis::Status::FamilyMismatch)
                if (const char* r = audio::valid8_role(*c.f0_hz, c.leg))
                    o.add("role", std::string(r)).add("role_source", "valid8");
            if (br && br->roles.size() >= 2) {  // a downmix: every stem heard on this channel
                std::string rs = "[";
                for (const auto& r : br->roles) rs += (rs.size() > 1 ? ",\"" : "\"") + r + "\"";
                o.add_raw("roles", rs + "]");
            }
            if (br && br->set) o.add("blits_set", br->set);
            if (br && br->variant) o.add("blits_variant", br->variant);
            if (br && !br->family.empty()) o.add("blits_family", br->family);
            if (br && br->period_s && !blits_period) blits_period = br->period_s;
            if (!c.family.empty()) o.add("family", c.family);
            if (!glass_shown) o.add("level_dbfs", c.level_dbfs, 2);
            o.add("leg", audio::leg_name(c.leg)).add("status", analysis::status_name(c.status))
                .add("offset_ms", c.headline_ms ? corrected(l, *c.headline_ms, s.mode) : std::nullopt, 4)
                .add("raw_ms", c.headline_ms, 4).add("instant_raw_ms", c.instant_ms, 4)
                .add("min_raw_ms", c.min_ms, 4).add("max_raw_ms", c.max_ms, 4).add("std_ms", c.std_ms, 4)
                .add("n", c.n_total).add("f0_hz", c.f0_hz, 3)
                .add("coherence_samples", c.coherence_samples, 4)
                .add("carrier_minus_edge_samples", c.carrier_minus_edge_samples, 4)
                .add("carrier_residual_deg", c.carrier_residual_deg, 2);
            if (c.inverted) o.add("inverted", *c.inverted);
            else o.add_null("inverted");
            chans += o.str();
        }
        // The page keeps one fixed layout (Jack, Dec 18): always at least the
        // generator's 16 channels. Channels the input does not deliver (a
        // mixer or a 2110 flow often returns two or three) are listed as
        // NOT_DELIVERED so the cards never move.
        {
            int top = 0;
            for (const auto& c : s.channels) top = std::max(top, c.channel);
            for (int ch = top + 1; ch <= kShownChannels; ++ch) {
                if (chans.size() > 1) chans += ',';
                json::Object o;
                o.add("channel", ch);
                if (const auto lb = label(ch); !lb.empty()) o.add("label", lb);
                o.add("leg", "none").add("status", "NOT_DELIVERED");
                chans += o.str();
            }
        }
        chans += "]";
        // Coherence reference (spec 3.6): the channel every coherence
        // reading is measured against.
        json::Object cref;
        {
            const auto& r = s.coherence_ref;
            if (r.channel) cref.add("channel", *r.channel);
            else cref.add_null("channel");
            cref.add("pinned", r.pinned).add("fallback", r.fallback)
                .add("deviation_samples", r.deviation_samples, 4).add("compared", r.compared)
                .add("flagged", r.flagged).add("warning", r.warning);
        }
        auto o = line("status");
        o.add_raw("coherence_ref", cref.str());
        o.add("input", l.index + 1).add("inputs", static_cast<int>(lanes.size()));
        o.add("stream_t", t).add("state", multi && l.ended ? "ENDED" : l.stalled ? "NO_INPUT" : !l.other_raster.empty() ? "FORMAT_MISMATCH" : live::state_name(s.state)).add("mode", s.mode)
            .add("source", l.src_class)
            .add("format", l.fmt.describe()).add("picture_format", l.other_raster).add("profile", glass_shown ? std::string() : l.prof.name)
            .add("profile_verified", l.prof.verified)
            .add("profile_overridden", l.overridden).add("calibrated", shown_kcal.has_value()).add("calibrating", l.self_cal)
            .add("k_cal_ms", shown_kcal ? std::optional<double>(shown_kcal->k_cal_ms) : std::nullopt, 4)
            .add("k_cal_key", glass_shown ? l.glass_cal_mode : std::string("VALID"))
            .add("cycle_period_s", s.cycle_period_s, 6).add("blits_period_s", blits_period, 3);
        if (s.video_method.empty()) o.add_null("video_method");
        else o.add("video_method", s.video_method);
        // Acquired geometry in source pixels, for the preview overlay.
        if (s.geometry) {
            json::Object g;
            g.add("width", s.geometry->width).add("height", s.geometry->height)
                .add("center_x", s.geometry->center_x, 2).add("center_y", s.geometry->center_y, 2)
                .add("ring_radius", s.geometry->ring_radius, 2);
            if (s.band) g.add("band_lo", s.band->lo, 2).add("band_hi", s.band->hi, 2);
            o.add_raw("geometry", g.str());
        } else {
            o.add_null("geometry");
        }
        if (s.glass_roi) {
            const auto& r = *s.glass_roi;
            o.add_raw("glass_roi", json::Object().add("x", r[0]).add("y", r[1]).add("w", r[2]).add("h", r[3])
                                         .add("frame_width", l.fmt.width).add("frame_height", l.fmt.height).str());
        }
        if (s.glass_fade_peak) o.add("glass_fade_peak", *s.glass_fade_peak, 3);
        // The clock ring's BLITS map, from video alone (display only).
        if (s.ring_turn) o.add("ring_turn", *s.ring_turn);
        o.add("ring_phase_s", s.ring_phase_s, 3).add("ring_score", s.ring_score, 3);
        o.add("event_angle_deg", s.event_angle_deg, 3);
        o.add("hand_fit_rms_deg", s.hand_fit_rms_deg, 3).add("event_angle_source", s.event_angle_source)
            .add("discontinuities", s.discontinuities)
            .add_raw("clock", clock_json(l))
            .add_raw("transport", transport_json(l))
            .add_raw("st2110", st2110::to_json(l.ip_now))
            .add_raw("output", output_json())
            .add_raw("qr", l.qr->json(t, utc_of(l, t), ours))
            .add_raw("video_timing", video_timing(ours, l))
            .add_raw("channels", chans);
        if (is_live(l.src_class)) o.add("audio_filled", l.sound_filled);
        else o.add_null("audio_filled");
        if (const auto* n = dynamic_cast<const net::NetSource*>(l.src)) {
            const auto c = n->counts();
            std::string paths = "[";
            if (const auto now = n->paths())
                for (const auto& p : *now) {
                    const double quiet_s = p.last_ns ? static_cast<double>(utc::system_ns() + static_cast<std::int64_t>(transport::kTaiMinusUtc) * 1000000000 - p.last_ns) * 1e-9 : -1;
                    if (paths.size() > 1) paths += ',';
                    paths += json::Object().add("connected", p.wanted).add("up", p.wanted && quiet_s >= 0 && quiet_s < 1).add("packets", p.packets).add("lost", p.lost).add("foreign", p.foreign).str();
                }
            const auto refused = n->sound_refused();
            o.add_raw("network", json::Object().add_raw("paths", paths + "]").add_raw("sound_refused", refused.empty() ? "null" : json::quote(refused)).add("sound_packets", c.packets).add("sound_lost", c.lost).add("sound_reordered", c.reordered)
                                     .add("sound_late", c.late).add("pictures", c.pictures).add("pictures_incomplete", c.incomplete)
                                     .add("timestamp_jumps", c.jumps)
                                     .add("stamped_by", net::stamps_name(n->stamps())).add("stamp_moves", c.stamp_moves).add("stamps_replaced", n->stamps_replaced()).str());
        } else {
            o.add_null("network");
        }
        if (const auto log_error = log.error(); log_error.empty()) o.add_null("log_error");
        else o.add("log_error", log_error);
        // The booting screen stays until there is a picture to show; an input
        // with none (stalled) shows the page, which says so.
        const bool waiting = with_events && boot && l.frames == 0 && !l.stalled && !l.ended;
        if (waiting) {
            boot->say(multi ? "Waiting for input " + std::to_string(l.index + 1) + "'s picture" : "Waiting for the picture");
            o.add("booting", "Waiting for the picture");
            if (!l.self_cal) o.add_raw("boot", boot->json());
        }
        if (with_events && boot && l.self_cal) {   // from what this status shows anyway
            boot::Reader r;
            r.picture = l.frames > 0;
            r.clock = s.geometry.has_value();
            r.hand = s.state == live::State::Running;
            r.channels = static_cast<int>(s.channels.size());
            for (const auto& c : s.channels) {
                const bool locked = c.status == analysis::Status::Locked;
                r.tones += c.f0_hz.has_value();
                r.locked += locked;
                r.read += locked ? boot::kToLock : static_cast<double>(std::min<long long>(c.n_total, boot::kToLock));
                r.least_read = &c == &s.channels.front() ? c.n_total : std::min(r.least_read, c.n_total);
            }
            r.cycles = static_cast<int>(l.self_cal_cycles.size());
            r.cycles_needed = kSelfCalCycles;
            boot::follow(*boot, r);
            o.add_raw("boot", boot->json());
        }
        if (with_events) {
            std::string ev = "[";
            for (const auto& [et, text] : recent) {
                if (ev.size() > 1) ev += ',';
                ev += json::Object().add("t", et).add("text", text).str();
            }
            o.add_raw("events", ev + "]");
        }
        return o;
    };
    auto publish_status = [&](Lane& l) {
        if (!web) return;
        const std::string st = status(l, true).str();
        web->set_status(st, l.index);
        web->publish("status", st, l.index);
    };

    // Operator controls (spec 9.1): declared here, operated from the web UI,
    // applied on this thread between units. Each one is logged.
    if (web) {
        std::vector<web::Control> cs(3);
        cs[0].id = "restart";
        cs[0].label = "Restart measurement";
        cs[0].group = "Measurement";
        cs[0].help = "Discard the current readings and re-acquire the clock, hand band and tones on every channel.";
        cs[0].confirm = "Restart measurement on all channels? Readings are unavailable until re-acquired.";
        cs[1].id = "marker";
        cs[1].label = "Insert log marker";
        cs[1].group = "Measurement";
        cs[1].help = "Write an operator marker into the event list and the JSON log, to find this moment later.";
        cs[2].id = "coherence_ref";
        cs[2].label = "Coherence reference";
        cs[2].kind = web::Control::Kind::Choice;
        cs[2].group = "Coherence reference";
        cs[2].help = "The channel coherence is measured against (it reads 0.00). Automatic uses channel 1, checks it "
                     "against the median of channels 1-6 and moves to the next good one in 1-6 if it is off; a channel "
                     "picked here is never moved, only flagged.";
        cs[2].choices.push_back({"auto", "Auto"});
        for (int ch = 1; ch <= 16; ++ch) cs[2].choices.push_back({std::to_string(ch), std::to_string(ch)});
        cs[2].value = "auto";
        web->set_controls(std::move(cs));
    }
    auto apply_controls = [&] {
        if (!web) return;
        const double stream_t = first.stream_t;
        for (const auto& n : web->take_notes()) event(stream_t, n);
        for (const auto& a : web->take_actions()) {
            auto o = line("control");
            o.add("stream_t", stream_t).add("id", a.id);
            if (!a.value.empty()) o.add("value", a.value);
            o.add("peer", a.peer);
            write(o, "control");
            if (a.id == "restart") {
                for (auto& l : lanes)
                    l->on_reader([l = l.get(), why = "operator restart (" + a.peer + ")", t = l->stream_t] { l->an->restart(why, t); });
            } else if (a.id == "marker") {
                event(stream_t, "operator marker (" + a.peer + ")");
            } else if (a.id == "coherence_ref") {
                try {
                    const auto ch = a.value == "auto" ? std::nullopt : std::optional<int>(std::stoi(a.value));
                    for (const auto& l : lanes)
                        if (ch && l->use_valid && (*ch < 1 || *ch > l->fmt.audio_channels))
                            throw std::invalid_argument("coherence reference channel out of range");
                    for (auto& l : lanes) l->on_reader([l = l.get(), ch] {
                        l->coherence_ref = ch;
                        l->an->set_coherence_ref(ch);
                    });
                } catch (const std::exception& e) {
                    event(stream_t, std::string("coherence reference not changed: ") + e.what());
                }
            }
        }
    };

    // Generator out health (spec 15.3: an underrun is a fault), polled on
    // the wall clock.
    playout::GeneratorOutput::Stats out_seen;
    auto next_out_check = std::chrono::steady_clock::now();
    auto check_output = [&] {
        if (!output) return;
        const auto now = std::chrono::steady_clock::now();
        if (now < next_out_check) return;
        next_out_check = now + std::chrono::seconds(1);
        const auto st = output->stats();
        const long long late = st.late - out_seen.late, dropped = st.dropped - out_seen.dropped;
        const double stream_t = first.stream_t;
        if (late > 0 || dropped > 0)
            event(stream_t, "generator out: " + std::to_string(late) + " late, " + std::to_string(dropped) +
                                " dropped frame(s) (" + std::to_string(st.late) + " / " + std::to_string(st.dropped) +
                                " in total)");
        if (!st.error.empty() && out_seen.error.empty()) event(stream_t, "generator out stopped: " + st.error + "; trying to start it again");
        if (st.timecode_refused != out_seen.timecode_refused && st.timecode_refused)
            event(stream_t, "generator out: the card does not send the timecode; it is tried again every few seconds");
        if (st.refused > out_seen.refused)
            event(stream_t, "generator out: the card refused " + std::to_string(st.refused - out_seen.refused) + " picture(s) (" +
                                std::to_string(st.refused) + " in total)");
        if (st.reopens > out_seen.reopens) {
            event(stream_t, "generator out started again, it had stopped: " + st.reopen_reason);
        }
        out_seen = st;
    };
    // An exception inside the analysis restarts the measurement (measure()
    // did, or the caller does) instead of ending the service: an appliance
    // must keep running. Repeated failures within a minute of stream time
    // still end it.
    auto analysis_failed = [&](Lane& l, const char* what) {
        lane_event(l, l.stream_t, std::string("analysis error: ") + what + "; measurement restarted");
        l.analysis_errors.push_back(l.stream_t);
        while (!l.analysis_errors.empty() && l.analysis_errors.front() < l.stream_t - 60.0) l.analysis_errors.pop_front();
        if (l.analysis_errors.size() >= kMaxAnalysisErrors)
            throw std::runtime_error(input_name(l) + "analysis failed " + std::to_string(kMaxAnalysisErrors) +
                                     " times within 60 s; last: " + what);
    };
    // One input keeps its last state at the end, as before; with several, an
    // input that has ended says so ("ENDED").
    // Each input's status goes out at intervals of its own stream time. Its
    // page also shows the other inputs' Video Timing, so an ended one's is
    // sent along with those still running.
    auto timers = [&](Lane& l, bool measured) {
        if (l.stream_t >= l.next_status) {
            write(status(l, false), "status_log");
            l.next_status = l.stream_t + cfg.status_interval_s;
        }
        if (measured || l.stream_t >= l.next_web) {
            for (auto& o : lanes)
                if (o.get() == &l || o->ended) publish_status(*o);
            l.next_web = l.stream_t + kWebStatusIntervalS;
        }
    };
    auto self_calibrate = [&](Lane& l) {
        if (l.self_cal && l.self_cal_from < 0 && !l.loopback->change_pending()) l.self_cal_from = l.stream_t;
        if (!l.self_cal || static_cast<int>(l.self_cal_cycles.size()) < kSelfCalCycles) return;
        const double k = dsp::median(l.self_cal_deltas);
        const auto [lo, hi] = std::minmax_element(l.self_cal_deltas.begin(), l.self_cal_deltas.end());
        calibration::Entry e;
        e.format = l.fmt.video_key();
        e.source = l.src_class;
        e.k_cal_ms = k;
        e.note = "built-in generator self-calibration (live stream, offsets 0)";
        l.kcal_valid = e;
        l.self_cal = false;
        l.loopback->end_hold();
        if (web) web->set_generator_lock("");
        char buf[200];
        std::snprintf(buf, sizeof buf,
                      "built-in generator self-calibrated: K_cal %+.4f ms (%zu readings over %d cycles, spread %.4f ms); offsets unlocked",
                      k, l.self_cal_deltas.size(), kSelfCalCycles, *hi - *lo);
        lane_event(l, l.stream_t, buf);
    };
    // Everything else a measured unit brings: clocks, meters, log lines, the
    // web page, controls. Service thread. False: the input has ended.
    auto process = [&](Lane& l, Measured& done) -> bool {
        if (!done.unit) {   // a command's result
            if (!done.error.empty()) analysis_failed(l, done.error.c_str());
            timers(l, drain(l, done));
            return true;
        }
        ingest::OwnedUnit& owned = *done.unit;
        l.last_unit = std::chrono::steady_clock::now();
        if (l.stalled) {
            l.stalled = false;
            lane_event(l, owned.t_s, "input resumed");
        }
        const source::Unit u = owned.view();
        if (u.kind == source::Unit::Kind::End) {
            if (!owned.error.empty()) throw std::runtime_error(input_name(l) + owned.error);
            l.ended = true;
            l.stop_reader();
            if (sum.reason.empty() || &l == &first)
                sum.reason = stop.load() ? "stopped" : (u.text.empty() ? "end of input" : u.text);
            if (multi && !stop.load()) lane_event(l, l.stream_t, "ended (" + (u.text.empty() ? std::string("end of input") : u.text) + ")");
            return false;
        }
        if (l.other_raster != done.other_raster) {
            l.other_raster = done.other_raster;
            lane_event(l, u.t_s, l.other_raster.empty()
                                     ? "the picture fits the input's format, " + l.format_short
                                     : "the picture is " + l.other_raster + ", but the input takes it for " + l.format_short +
                                           ": the source changed its format. Route it to this input again");
        }
        if (u.t_s < l.stream_t - 1.0) {
            // Stream time restarted lower (a card's streams restarted):
            // its status timers follow it.
            l.next_status = u.t_s;
            l.next_web = u.t_s;
            l.stream_t = u.t_s;
        }
        l.stream_t = std::max(l.stream_t, u.t_s);
        try {
            switch (u.kind) {
                case source::Unit::Kind::Frame:
                    ++sum.frames;
                    ++l.frames;
                    l.qr->push(u.frame, u.t_s);
                    if (owned.arrived_ns >= l.arrivals_from_ns) l.input_utc.observe(u.t_s, clock.paced_ns(owned.arrived_ns));
                    for (const auto& [et, text] : l.qr->take_events()) lane_event(l, et, text);
                    if (l.use_glass) glass_model_from_qr(l, u.t_s);
                    break;
                case source::Unit::Kind::Audio:
                    if (u.missing) {
                        ++l.sound_filled;
                        char b[128];
                        std::snprintf(b, sizeof b, "%.1f ms of sound did not arrive; the reading goes on without the cycle it touches",
                                      1e3 * double(u.missing) / l.fmt.sample_rate);
                        lane_event(l, u.t_s, b);
                    }
                    break;
                case source::Unit::Kind::Discontinuity:
                    // The earliest arrival of the 10 s before would put
                    // events too early, and Latency too low, by the time the
                    // input was closed.
                    if (u.signal_lost) l.forget_source(u.t_s);
                    if (u.clock_restarted) {
                        l.input_utc.reset();
                    }
                    if (done.now) {
                        static_cast<Reading&>(l) = *done.now;
                        const bool timed = l.use_valid && (l.check.ok || l.overridden);
                        lane_event(l, u.t_s, "input format is now " + l.format_short + ", " +
                                                 (timed ? "read with profile '" + l.prof.name + "'" : std::string("which no VALID profile covers")));
                        say_uncal(l, u.t_s);
                        // Another picture altogether: its codes are looked for anew.
                        qrmon::Options q;
                        q.background = is_live(l.src_class);
                        l.qr = std::make_unique<qrmon::Monitor>(q);
                    }
                    break;
                case source::Unit::Kind::End: break;
            }
        } catch (const std::exception& e) {
            analysis_failed(l, e.what());
            l.on_reader([&l, t = l.stream_t] { l.an->restart("analysis error", t); });
        }
        if (!done.error.empty()) analysis_failed(l, done.error.c_str());
        check_output();
        check_clock(first.stream_t);
        check_ip(l, l.stream_t);
        check_sound(l, l.stream_t);
        check_latency(l, l.stream_t);
        apply_controls();
        self_calibrate(l);
        timers(l, drain(l, done));
        l.capture->recycle(std::move(owned));
        return true;
    };
    for (auto& l : lanes) publish_status(*l);
    try {
        // Capture threads (spec 5.3), one per input: each reads its source
        // and feeds what only shows it (preview, meters, Listen); this thread
        // only measures.
        for (auto& lp : lanes) {
            Lane* l = lp.get();
            const bool card = is_live(l->src_class);
            // A card's input can turn to a larger format while it runs.
            double bytes_per_s = queued_bytes_per_s(l->fmt);
            if (card) {
                auto most = l->fmt;
                most.width = 1920, most.height = 1080, most.fps_num = 60000, most.fps_den = 1001;
                bytes_per_s = std::max(bytes_per_s, queued_bytes_per_s(most));
            }
            const std::size_t buffer = card ? ingest::live_buffer_bytes(cfg.buffer_s, bytes_per_s, lanes.size(),
                                                                        ingest::physical_memory_bytes())
                                            : kIngestBufferBytes;
            if (card) {
                char b[96];
                std::snprintf(b, sizeof b, "capture buffer: up to %.1f s (%.0f MB)", double(buffer) / bytes_per_s,
                              double(buffer) / (1 << 20));
                lane_event(*l, 0.0, b);
            }
            l->capture = std::make_unique<ingest::Ingest>(*l->src, buffer, [web, l, rate = l->fmt.sample_rate](const source::Unit& u) {
                if (!web) return;
                if (u.kind == source::Unit::Kind::Audio) {
                    web->offer_audio(u.audio, u.channels, rate, l->index);
                    l->meters.push(u.audio, u.channels);
                    const auto now = std::chrono::steady_clock::now();
                    if (now < l->next_meter || l->meters.empty()) return;
                    web->publish("meters", l->meters.take_json(), l->index);
                    l->next_meter = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                              std::chrono::duration<double>(kMeterIntervalS));
                    return;
                }
                web->offer_frame(u.frame, u.t_s, l->index);
                // Chroma only for frames the colour preview will take (display
                // only; the analysis queue gets luma either way).
                l->src->set_want_color(web->preview_wants_color(l->index));
            }, card);
            l->last_unit = std::chrono::steady_clock::now();
        }
        // With one input every unit is measured and finished here, one at a
        // time. With more, each is measured on its own thread and finished
        // here: an input whose analysis takes long, or starts again, holds up
        // neither the others nor the page.
        Bell bell;
        struct StopReaders {   // before the bell goes
            std::vector<std::unique_ptr<Lane>>* lanes;
            ~StopReaders() {
                for (auto& l : *lanes) l->stop_reader();
            }
        } stop_readers{&lanes};
        if (multi)
            for (auto& l : lanes) l->start_reader(bell);
        // The next measured unit of an input; false: none waiting.
        auto next_measured = [&](Lane& l, double wait_s, Measured& done) {
            if (multi) return l.take_measured(done);
            ingest::OwnedUnit owned;
            if (!l.capture->pop_for(wait_s, owned)) return false;
            done = l.measure(std::move(owned));
            return true;
        };
        for (;;) {
            // In turn, a unit of each.
            bool any = false, live = false;
            for (auto& lp : lanes) {
                Lane& l = *lp;
                if (l.ended) continue;
                live = true;
                Measured done;
                if (!next_measured(l, 0.25, done)) continue;
                any = true;
                process(l, done);
            }
            if (!live) break;
            if (!any) {
                if (multi) {
                    std::unique_lock lk(bell.m);
                    bell.cv.wait_for(lk, std::chrono::milliseconds(20));
                }
                apply_controls();
                        check_output();   // its health does not wait for an input
            }
            // Input watchdog: after kInputStallS with nothing from an input,
            // stop showing its old readings. Only an input with nothing left
            // to measure counts: one still queued is waiting for its analysis,
            // not for its source.
            const auto now = std::chrono::steady_clock::now();
            for (auto& lp : lanes) {
                Lane& l = *lp;
                if (l.ended || (multi ? !l.idle() : any)) continue;
                const double idle = std::chrono::duration<double>(now - l.last_unit).count();
                if (!l.stalled && idle >= kInputStallS) {
                    l.stalled = true;
                    l.forget_source(l.stream_t);
                    l.on_reader([&l, t = l.stream_t] {
                        l.an->discontinuity("no input for " + std::to_string(static_cast<int>(kInputStallS)) + " s", t);
                    });
                    if (!multi) {
                        Measured said;
                        l.collect(said);
                        drain(l, said);
                    }
                    l.stall_web_at = l.stall_log_at = now;   // show it at once
                }
                if (!l.stalled) continue;
                // Nothing drives a stalled input's status timers (they run on
                // its stream time): refresh its page at the normal rate and
                // keep its status lines coming in the log (NO_INPUT), both on
                // the wall clock.
                const auto in = [now](double s) {
                    return now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(s));
                };
                if (now >= l.stall_web_at) {
                    publish_status(l);
                    l.stall_web_at = in(kWebStatusIntervalS);
                }
                if (now >= l.stall_log_at) {
                    write(status(l, false), "status_log");
                    l.stall_log_at = in(cfg.status_interval_s);
                }
            }
        }
        if (web) web->set_controls({});  // nothing left to operate
        for (auto& lp : lanes) {
            if (!stop.load()) {
                lp->an->flush();
            }
            Measured said;
            lp->collect(said);
            drain(*lp, said);
        }
        for (auto& l : lanes) {
            write(status(*l, false), "status_log");
            publish_status(*l);
        }
    } catch (const std::exception& e) {
        if (web) web->set_controls({});
        return fail(kError, e.what());
    }
    for (auto& lp : lanes) sum.discontinuities += lp->an->snapshot().discontinuities;
    double end_t = 0;
    for (auto& lp : lanes) end_t = std::max(end_t, lp->stream_t);
    write(line("stop").add("reason", sum.reason).add("exit_code", sum.exit_code).add("stream_t", end_t)
              .add("frames", sum.frames).add("measurements", sum.measurements)
              .add("discontinuities", sum.discontinuities), "stop");
    return sum;
}

}  // namespace valid::service
