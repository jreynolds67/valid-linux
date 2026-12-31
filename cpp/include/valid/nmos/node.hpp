// NMOS: VALID as a Node of the plant's registry (AMWA IS-04 v1.3 and v1.2)
// whose inputs and output a controller can connect (IS-05 v1.1 and v1.0).
//
// The Node describes one Device. Each input has a video and an audio Receiver,
// which say what they can take (BCP-004-01); the output has a video, an audio and
// an ancillary Sender, with a Source and a Flow each. With two network interfaces
// each of them has two paths (ST 2022-7).
// What a controller activates goes into the net::Route of that input or
// output, which its port follows. Nothing else in VALID hears of it: a new
// source comes to the reader as a lost signal, like any other.
//
//   - Ids are made once and kept in state_file, with the connections made, so
//     that a restart is the same Node with the same connections.
//   - The registry is given by address; there is no search for one by DNS-SD.
//     Of several, the first that answers is used, the next when it fails.
//   - One resource that the registry refuses does not take the others with it.
//     What it refers to is looked up in the registry and sent again if it is
//     not there, then the resource itself, at most kTries times. A Node that
//     started over instead would never be registered with a registry that
//     refuses one thing. Every refusal is kept with the registry's own words.
//   - A registry that keeps dropping the Node is given longer and longer pauses.
//   - The plant's system server (IS-09), if one is given, is asked once at the
//     start, and again until it answers: how often to send heartbeats, and the
//     PTP domain. Without an answer all goes on as without a server.
//
// Not done: DNS-SD, https and authorization, IS-09's syslog, and IS-04's old way
// to connect (PUT .../target).
#pragma once

#include "valid/json.hpp"
#include "valid/net/route.hpp"
#include "valid/nmos/http.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace valid::nmos {

inline constexpr int kTries = 3;

struct Format {                            // of pictures; the rate is of whole frames
    std::string name;
    int width = 0, height = 0, fps_num = 0, fps_den = 1;
    bool interlaced = false;               // upper field first
};

struct ReceiverConfig {
    std::string key;                       // names it in state_file: "input1/video"
    int input = 0;                         // its number, for the page
    std::string label, group;              // group: the input, "Input 1"
    net::Essence essence = net::Essence::Video;
    std::shared_ptr<net::Route> route;
    std::vector<Format> formats;           // video: those it reads; empty: not said
};

struct SenderConfig {
    std::string key, label, group;
    net::Essence essence = net::Essence::Video;
    std::shared_ptr<net::Route> route;
    // Where it sends until a controller says otherwise, and for "auto": a group
    // and a port for each path; a group of "": none until one is given.
    std::vector<std::pair<std::string, int>> to;
    // Video and ancillary.
    Format format;
    std::string packing = "2110BPM", sender_type = "2110TPN";
    int payload_type = 96;
    // Audio: L24 at 48 kHz.
    int channels = 0;
    double ptime_ms = 0.125;
};

// The clock the output is stamped with. nullopt in Node::set_clock(): this PC's own.
struct PtpClock {
    std::string grandmaster;               // "08-00-11-ff-fe-21-e4-74"
    int domain = 0;
    bool locked = false, traceable = false;
    bool operator==(const PtpClock&) const = default;
};

// A network interface of the streams. What is empty is asked of the system, which
// does not know a port that a driver of ours has taken over.
struct PathConfig {
    std::string interface, ip, mac;        // interface: name or address; empty: the one that has Options::address
};

// The plant's settings (IS-09).
struct System {
    std::string id, version, label;
    int heartbeat_s = 5, ptp_domain = 0, announce_receipt_timeout = 3;
    bool operator==(const System&) const = default;
};

struct Options {
    std::string label = "VALID";
    bool serve = true;                     // false: no APIs and no registry; only keeps the connections, and changes them for the page
    std::string host = "0.0.0.0";          // to listen on
    int port = 3212;                       // 0: any free one (tests)
    std::string address;                   // where others reach the Node; empty: this machine's address towards the registry
    std::vector<PathConfig> paths{{}};     // one, or two (red, blue)
    std::vector<std::string> registries;   // "http://host:port", best first; one set on the page replaces them
    std::vector<std::string> systems;      // IS-09 servers, likewise; empty: none is asked
    std::string state_file;                // empty: new ids at every start
    double heartbeat_s = 5;
    double timeout_s = 4;                  // of a request to the registry
    double retry_s = 5;                    // before what was refused is tried again
    std::vector<ReceiverConfig> receivers;
    std::vector<SenderConfig> senders;
    std::function<std::int64_t()> now_tai_ns;      // default: the system clock
    std::function<std::optional<PtpClock>()> clock;  // asked all the time, for set_clock()
    std::function<void(const std::string&)> note;  // for the log; from any thread, may be called with a lock held
};

// "239.1.2.3" or "239.1.2.3:5004" (the default port). Throws
// std::invalid_argument, naming the setting.
std::pair<std::string, int> multicast_address(const std::string& text, const std::string& setting);

class Node {
public:
    explicit Node(Options opt);
    ~Node();
    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

    // Listens, restores the connections and starts to register. Throws
    // std::runtime_error if the port cannot be had.
    void start();
    // Takes the Node out of the registry and ends.
    void stop();
    int port() const { return server_.port(); }

    void set_clock(std::optional<PtpClock> clock);
    // The plant's settings, once its server has answered.
    std::optional<System> system() const;
    // The registry to use from now on, kept in state_file; "": none; nullopt: the
    // configured ones again. Throws std::invalid_argument.
    void set_registry(const std::optional<std::string>& text);
    // Sends the output's streams elsewhere, as a controller would: a list of
    // {"kind": "video" | "audio" | "data", "on": bool, "to": ["group:port", ...]},
    // an address for each path, "" for a path it is not sent on. nullptr: where the
    // config says. Throws std::invalid_argument, and then nothing has changed.
    void set_output(const json::Value* list, const std::string& peer);
    // Connects inputs without a controller: a list of {"input": 1, "kind":
    // "video" | "audio", "to": ["group:port", "group:port from source", ""]}, an
    // address for each path; all "": disconnected. Sound also has "channels" (16)
    // and "bits" (24), which its packets do not say. Throws likewise.
    void set_input(const json::Value& list, const std::string& peer);
    // For the page: the registry's state and what is connected.
    std::string status_json() const;

    // The APIs, as the HTTP server calls them.
    Response handle(const Request& q);
    // Does the activations that are due; seconds until it wants to be called again.
    double tick();

private:
    using Params = std::map<std::string, json::Value>;
    struct Resource {
        std::string type, id;              // "node", "device", "source", "flow", "sender", "receiver"
        std::map<std::string, json::Value> data;
        std::int64_t version = 0;
    };
    struct Settings {                      // what is staged, or active
        bool master_enable = false;
        std::optional<std::string> peer;   // sender_id or receiver_id
        std::vector<Params> params;        // by path
        std::optional<std::string> file, file_type;   // a Receiver's transport file
    };
    struct Activation {
        std::optional<std::string> mode, requested, time;
    };
    struct End {                           // a Sender or a Receiver
        bool sender = false;
        std::size_t index = 0;             // in opt_.senders or opt_.receivers
        std::string id, key, label;
        net::Essence essence = net::Essence::Video;
        std::shared_ptr<net::Route> route;
        Settings staged, active;
        Activation staged_when, active_when;
        std::optional<std::int64_t> due;   // a scheduled activation
        std::int64_t file_version = 0;     // of a Sender's SDP
    };
    struct Refusal {
        std::int64_t version = 0;
        int tries = 0;
        double again_at = 0;
        bool ready = false;                // looked into: send it again
        std::string why;
    };

    std::int64_t now() const;
    std::int64_t new_version();
    void note(const std::string& text);
    void load_state();
    void save_state();
    std::string id_of(const std::string& key);
    void build();
    void changed(const std::string& id);   // a new version of this resource
    Resource* find(const std::string& id);
    json::Value clock_json() const;
    json::Value caps(const End& e) const;
    std::string api_base() const;
    void set_address(const std::string& address);

    Response node_api(const Request& q, const std::vector<std::string>& at);
    Response connection_api(const Request& q, const std::vector<std::string>& at);
    Response patch(End& e, const json::Value& body, const std::string& peer);
    Response bulk(bool senders, const Request& q);
    // Throws std::invalid_argument when what is staged cannot be activated.
    void activate(End& e, const std::string& mode, const std::optional<std::string>& requested, const std::string& peer);
    void apply(End& e);
    static std::string where(const End& e);
    static std::string target(const Params& p);   // of a Sender; "": no address
    void take_file(End& e, Settings& s) const;
    json::Value settings_json(const End& e, const Settings& s, const Activation& a) const;
    json::Value constraints(const End& e) const;
    std::string sdp(const End& e) const;

    // The registry's side, on its own thread.
    void registry_loop();
    void ask_system();                      // when it is time to
    enum class Outcome { Trouble, Left };   // Left: stopped, or other registries
    Outcome session(const std::string& base, unsigned generation);
    // Until then, or until something else than `seen` is to be sent. false: stopped, or other registries.
    bool wait(double until, unsigned generation, std::optional<std::int64_t> seen = std::nullopt);
    void unregister();
    void set_state(const std::string& state, const std::string& error = {});

    Options opt_;
    HttpServer server_;
    std::atomic<bool> stop_{false};
    std::thread registry_thread_;
    bool started_ = false;

    mutable std::mutex m_;                 // everything below
    std::condition_variable cv_;
    std::map<std::string, std::string> ids_;
    json::Value saved_;                    // state_file as it was read
    std::vector<Resource> resources_;      // parents first
    std::vector<End> ends_;
    std::int64_t last_version_ = 0;
    std::string address_;
    std::vector<NetInterface> interfaces_;  // by path
    std::string caps_version_;
    std::optional<System> system_;
    std::string system_error_;
    std::string system_seen_;               // id and version at the last start
    std::optional<PtpClock> clock_;
    std::optional<std::string> page_registry_;
    std::vector<std::string> registries_;
    unsigned generation_ = 0;              // of registries_
    // What the page shows of the registry.
    std::string state_ = "off", error_, url_, api_;
    std::int64_t since_ns_ = 0;
    long long drops_ = 0;
    std::map<std::string, Refusal> refused_;   // by resource id
    std::deque<std::string> log_;          // what was asked and answered, but for heartbeats

    // The registry thread's own.
    std::map<std::string, std::int64_t> registered_;   // id -> version
    std::string registered_at_;            // base of the registry that has them
    double full_since_ = 0;
    int quick_drops_ = 0;
    double not_before_ = 0;
    double backoff_ = 1;
    double system_at_ = 0, system_backoff_ = 1;   // when to ask again
};

}  // namespace valid::nmos
