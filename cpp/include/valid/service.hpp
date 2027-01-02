// The measurement service (spec 9.3): `valid run --config <file>`.
//
// Reads a source, runs the live analyzer and writes the JSON-lines log:
// one line per channel per measurement, plus events, periodic status, and
// start/stop records. The log is the machine-readable record and the feed
// for the web UI.
//
// Configuration (JSON; relative paths are relative to the config file):
//
//   {
//     // "inputs": [ {...}, {...} ] instead analyses up to four inputs at once
//     "input": { "type": "file", "path": "media/x.mov",
//                "audio_path": "...", "realtime": true, "loop": false },
//     // or { "type": "st2110", "device": "sim", "channels": 16, ...generator settings... }
//     //    (a simulated ST 2110 network input; no real network card yet), or
//     //    "device": "sim-output": what "output" below sends, or
//     //    "device": "card": the network card (net/card.hpp); "format" (1080p59.94) is
//     //    what is expected, and what comes is found out
//     // or { "type": "generator", ...generator settings...,  (in-app loopback;
//     //        "max_frames": 0 }  > 0 ends the run after that many frames)
//     "output": { "type": "st2110", "device": "sim", "preroll_frames": 60,
//                 "format": "1080p59.94", "level_dbfs": -20, "offset_ms": 0, ... },
//     "mode": "AUTO",                                 // or "VALID" / "GLASS" (spec 4, 6.7-6.8)
//     "glass": { "distance_m": 0, "shutter_fraction": 0.5,
//                "roi": [x, y, w, h], "phone_model": "iPhone 15" },
//     "profile": "profiles/valid8_1080p5994.json",   // or "profile_dir": "profiles"
//     "allow_profile_mismatch": false,
//     "calibration": "calibration.json",
//     "channel_labels": { "1": "PGM L", "2": "PGM R" },
//     "log": { "stdout": true, "file": "logs/valid.jsonl",
//              "retention_days": 30, "max_file_mb": 256 },  // rotated daily
//     "status_interval_s": 10,
//     "analyzer": { "filter_window": 5, "analysis_interval_s": 1.0,
//                   "video_window_cycles": 4.0,
//                   "buffer_s": 10 },   // capture card only; see below
//     "web": { "enabled": true, "host": "127.0.0.1", "port": 8080,
//              "static_dir": "",
//              "preview": { "enabled": true, "fps": 30, "width": 1280, "quality": 70 },
//              "controls": { "enabled": true } },
//     "generator": { "enabled": true, "text_file": "generator_text.json",
//                    "fonts_dir": "fonts" },
//     "network": { "interfaces": [ { "name": "ens1f0", "ip": "192.0.2.11", "mask": "255.255.255.0" } ],
//                  "ptp": { "domain": 0 },
//                  "output": { "video": "233.252.0.1:5004", "audio": "233.252.0.2:5004",
//                              "ancillary": "233.252.0.3:5004" } },
//     "nmos": { "enabled": true, "registry": "192.0.2.10:8080" }
//   }
//
// With "network" or "nmos" the inputs on device "sim-output" and the output have
// addresses: an input that never was connected hears nothing, and the output goes
// to those of "output" until it is given others (on the page or by a controller).
// A second interface is blue (ST 2022-7), and then each address is a list of two.
// Also in "network": "settings_file" (network_settings.json), where the page
// keeps what is entered there, which wins over both objects; "gateway" and "mac"
// of an interface; "packing" ("BPM" or "GPM") and "payload_types" of the output.
// "nmos" registers them with an NMOS registry (nmos/node.hpp), and a controller
// decides what they are connected to. "registry" may be a list, best first. Also:
// "port" (3212), "host", "address", "label", "state_file"
// (nmos_state.json), "system" (IS-09).
//
// "mode" AUTO (default) runs the VALID reader and the MatchBox Glass reader
// (glass.hpp: a phone held in front of a camera) on the same input and
// shows whichever signal is present (auto_reader.hpp). VALID or GLASS pins
// one. The VALID reader needs a profile; in AUTO an input no profile covers
// is read as Glass only, and "profile"/"profile_dir" may be omitted. "glass":
// distance_m removes the phone-to-mic acoustic delay (default 0: reported
// in the offset); shutter_fraction is the camera shutter as a fraction of
// the frame period; roi pins the phone region in source pixels (default:
// found from the picture); phone_model keys K_cal ("GLASS:<model>"), since
// each phone's screen and speaker latency differ (spec 8.3).
//
// "network" {"ptp": {"device": "card", "domain": 0}} takes the time from the network card's PTP clock
// ("sim": from a simulated one) while that can be trusted, and else from "clock" (NTP).
// "domain" is the plant's PTP domain (0 if left out). The limits of what is
// trusted have settings too, by the names in ptp::Settings (valid/ptp.hpp); their
// defaults are provisional until a real card was measured.
//
// "generator" adds the ident text editor to the web UI (spec 15.6; needs
// "web"). Text is saved to text_file; fonts are the .ttf/.otf files in
// fonts_dir. An output_dir in an older config is ignored. See genpanel.hpp.
// Changing anything there needs the generator password, chosen on the page
// and kept (hashed) in "password_file" (default generator_password.json
// next to the config; "" turns the password off).
//
// The web UI (spec 9) is served by the same process when "web" is present
// (and not disabled): /api/status carries the display model built here,
// /api/events every log line plus status updates twice a second. Frames
// are offered to the live preview; the operator controls declared in run()
// (restart, log marker, coherence reference) are applied
// between units and each logged as a "control" line.
//
// "buffer_s": how many seconds of a capture card's input may wait while the
// analysis is busy (acquiring 16 channels takes it several seconds) before
// frames are dropped. 1080p59.94 with 16 channels takes about 130 MB per
// second, used only while behind. Limited to half the memory. Left out or 0:
// 10 s, limited to an eighth of the memory.
//
// Line types: start, event, measurement, status, control, stop, error. Every line
// carries "t" (UTC wall time, ISO 8601) and "type". Offsets are in ms,
// + = audio late. "raw_ms" is the uncorrected rolling median; "offset_ms"
// is raw_ms - K_cal and is null (calibrated: false, i.e. UNCAL) unless the
// calibration store has an entry for this mode, format and source class.
#pragma once

#include "valid/boot.hpp"
#include "valid/calibration.hpp"
#include "valid/playout/generator_output.hpp"
#include "valid/genpanel.hpp"
#include "valid/live.hpp"
#include "valid/latency_alert.hpp"
#include "valid/net/card.hpp"
#include "valid/net/stamp_check.hpp"
#include "valid/net/route.hpp"
#include "valid/net/settings.hpp"
#include "valid/nmos/node.hpp"
#include "valid/gen/generator.hpp"
#include "valid/source.hpp"
#include "valid/web.hpp"
#include "valid/utc.hpp"

#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace valid::service {

// One input (spec 5.2): a file, the in-app loopback, or the network.
struct InputConfig {
    int index = 0;                    // 0-based position in "inputs" (input 1 is 0)
    std::string type = "file";        // "file" | "generator" | "st2110"
    std::string path, audio_path;
    bool realtime = true, loop = false;
    // type "generator": the in-app loopback (spec 15). Its settings
    // stay with the source; the analyzer never sees them.
    gen::GeneratorConfig generator;
    long long generator_max_frames = 0;  // 0: until stopped
    // type "st2110": a plain network card (valid/net). So far simulated only.
    // Device "sim": sent by a generator of its own, with the settings above;
    // "sim-output": what the simulated output sends; "card": from the network card.
    std::string net_device = "sim";
    int net_channels = 16;
    net::StampSettings stamp_check;      // the config's "network.stamp_check", the same for all
    std::shared_ptr<net::Route> route;   // what NMOS connects it to; null: it hears all
    std::shared_ptr<net::Card> card;     // open_card()
};

// Inputs analysed at once (MatchBox manual 8.3.8: Video Timing between
// inputs). Nothing else depends on the number; what limits it is the machine.
inline constexpr int kMaxInputs = 4;

struct Config {
    std::string config_path;

    // "input" (one) or "inputs" (1 to kMaxInputs). Every input is analysed
    // in full all the time; the web UI shows the one picked as the
    // reference in Video Timing (Jack, Dec 17), and Content is each input's
    // picture timing against it.
    std::vector<InputConfig> inputs;

    // Top-level "output": the generator sent on the network: "sim", or "card".
    bool output_enabled = false;
    std::string output_device = "sim";
    int output_preroll_frames = 60;
    gen::GeneratorConfig output_generator;
    std::shared_ptr<net::Route> output_route;   // where NMOS lets it send; null: no addresses

    // "network" and "nmos", or what the page saved over them (network.hpp).
    bool network_enabled = false;               // either is in the config: ports follow the routes
    net::Settings network, network_config;      // in use at the start; as the config has them
    std::string network_file;                   // what the page saves; "": nothing is kept
    std::array<std::vector<std::pair<std::string, int>>, net::kEssences> output_to;   // the config's addresses, red and blue
    nmos::Options nmos;                         // node_options(*this, network)

    std::string mode = "AUTO";  // "AUTO" | "VALID" | "GLASS"
    double glass_distance_m = 0, glass_shutter_fraction = 0.5;
    std::optional<std::array<int, 4>> glass_roi;
    std::string glass_phone_model;

    // "clock": NTP for absolute latency (valid/utc.hpp): time.nist.gov, then
    // time.google.com, unless configured or saved from Settings.
    utc::ClockConfig clock;
    // The network card, if an input, the output or the clock is on it ("network.card").
    bool uses_card = false;
    net::CardOptions card_options;
    std::shared_ptr<net::Card> card;            // open_card()
    std::shared_ptr<net::SendFormat> send_format;   // what the output is to send by, when the page changes it too
    // "network.ptp": the network card's clock (valid/ptp.hpp); empty device: none.
    std::string ptp_device;
    double latency_alert_ms = latency::kAlertMs;   // "network.latency_alert_ms" (valid/latency_alert.hpp)
    ptp::Settings ptp;
    int timecode_jam_min = 0;   // timecode::set_process_jam at the start

    std::string profile_path, profile_dir;  // at most one (exactly one in VALID mode)
    bool allow_profile_mismatch = false;
    std::string calibration_path;
    std::map<int, std::string> channel_labels;

    bool log_stdout = true;
    std::string log_file;
    int log_retention_days = 30;   // rotated daily (logfile.hpp); 0 = keep all
    double log_max_file_mb = 256;  // also rotated past this size; 0 = no limit
    double status_interval_s = 10.0;

    int filter_window = 5;
    double analysis_interval_s = 1.0;
    double video_window_cycles = 4.0;
    double buffer_s = 0;  // live input queue; 0: automatic (ingest::live_buffer_bytes)

    bool web_enabled = false;
    web::Options web;

    // Top-level "generator": the web UI's generator editor (not the input).
    bool panel_enabled = false;
    genpanel::Options panel;
};

// Throws std::runtime_error (with the file name) on any invalid setting.
Config load_config(const std::string& path);

// Takes the network card's ports, if the config uses it: once, before anything that is
// to keep off its processors is started. Throws std::runtime_error.
void open_card(Config& cfg, std::function<void(const std::string&)> log);

// `drawn`, here and below: how far a built-in generator is with drawing its
// pictures, the longest part of the start (for the booting screen).
std::unique_ptr<source::Source> open_source(const InputConfig& in, const std::atomic<bool>* stop,
                                            const std::function<void(int, int)>& drawn = {});
// Input 1.
std::unique_ptr<source::Source> open_source(const Config& cfg, const std::atomic<bool>* stop);
// The configured generator output, started; nullptr if none. Throws
// std::runtime_error naming the device or setting the card refused.
std::unique_ptr<playout::GeneratorOutput> open_output(const Config& cfg, const std::function<void(int, int)>& drawn = {});

enum ExitCode { kOk = 0, kError = 1, kUsage = 2, kRefused = 3 };

struct Summary {
    int exit_code = kOk;
    std::string reason;
    long long frames = 0, measurements = 0, discontinuities = 0;
};

// Runs until the source ends or `stop` is set. Every line is written to
// each stream in `out` and flushed, and published to `web` if given.
// `output`, when given, is the generator out (spec 15.3) running beside
// the reader: its late and dropped frames and a feeder failure are logged
// as events (the reader carries on).
// `srcs` are the configured inputs, in order (one per cfg.inputs entry).
// With more than one, every log line from an input carries "input" (1-based)
// and its events say which input; the run ends when every input has ended.
// `boot`, when given, is the page's booting screen: up until the first
// picture is in, and until the built-in generator has calibrated itself.
Summary run(const Config& cfg, const std::vector<source::Source*>& srcs, const std::vector<std::ostream*>& out,
            const std::atomic<bool>& stop, web::Server* web = nullptr,
            const playout::GeneratorOutput* output = nullptr, boot::Progress* boot = nullptr);
Summary run(const Config& cfg, source::Source& src, const std::vector<std::ostream*>& out,
            const std::atomic<bool>& stop, web::Server* web = nullptr,
            const playout::GeneratorOutput* output = nullptr);

// "2026-12-06T14:22:01.123Z"
std::string utc_now();

inline constexpr const char* kVersion = "0.5.0";

}  // namespace valid::service
