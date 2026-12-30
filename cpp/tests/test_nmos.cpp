// NMOS (valid/nmos/node.hpp) against a registry of our own, which can forget
// the node, refuse a resource and fail. "route": a controller's connections in
// the running service, and what they do to the readings.
#include "valid/net/route.hpp"
#include "valid/nmos/node.hpp"
#include "valid/service.hpp"
#include "valid/st2110.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace valid;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

template <class F>
static bool soon(F f, double seconds = 8) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < end) {
        if (f()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return f();
}

// The registration API, as strict about order as IS-04 lets a registry be.
struct Registry {
    std::mutex m;
    std::map<std::string, json::Value> have;       // by id
    std::map<std::string, std::string> type;
    std::vector<std::string> asked;                // "POST source 201"
    std::string versions = R"(["v1.2/","v1.3/"])";
    std::string refuse;                            // a type not to take
    int refuse_times = 0;
    std::string lose;                              // a type to accept and forget at once
    int lose_times = 0;
    bool broken = false;
    int beats = 0;
    nmos::HttpServer http{[this](const nmos::Request& q) { return handle(q); }, [] { return 0.1; }};

    Registry() { http.start("127.0.0.1", 0); }
    ~Registry() { http.stop(); }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(http.port()); }
    static nmos::Response answer(int code, const std::string& error = {}) {
        nmos::Response r;
        r.code = code;
        r.body = error.empty() ? "{}" : json::Object().add("code", code).add("error", error).add_null("debug").str();
        return r;
    }
    nmos::Response handle(const nmos::Request& q) {
        std::lock_guard<std::mutex> lk(m);
        if (broken) return answer(503, "out of order");
        const std::string id = q.path.size() > 36 ? q.path.substr(q.path.size() - 36) : "";
        if (q.path == "/x-nmos/registration/") { auto r = answer(200); r.body = versions; return r; }
        if (q.path.find("/health/nodes/") != std::string::npos) {
            ++beats;
            return have.count(id) ? answer(200) : answer(404, "unknown node");
        }
        if (q.method == "DELETE") {
            asked.push_back("DELETE " + type[id]);
            if (type[id] == "node") { have.clear(); return answer(204); }
            return have.erase(id) ? answer(204) : answer(404, "unknown");
        }
        if (q.method == "GET") return have.count(id) ? answer(200) : answer(404, "unknown");
        const auto v = json::parse(q.body);
        const auto t = *v.string("type");
        const auto& d = *v.find("data");
        const auto got = *d.string("id");
        const auto say = [&](int code, const std::string& why = {}) {
            asked.push_back("POST " + t + " " + std::to_string(code));
            return answer(code, why);
        };
        if (t == refuse && refuse_times > 0) { --refuse_times; return say(400, "I do not like it"); }
        for (const char* key : {"node_id", "device_id", "source_id", "flow_id"})
            if (const auto ref = d.string(key); ref && !have.count(*ref)) return say(400, std::string("unknown ") + key);
        const bool old = have.count(got) != 0;
        type[got] = t;
        have[got] = d;
        if (t == lose && lose_times > 0) { --lose_times; have.erase(got); }
        return say(old ? 200 : 201);
    }
    std::size_t count() { std::lock_guard<std::mutex> lk(m); return have.size(); }
    int times(const std::string& what) {
        std::lock_guard<std::mutex> lk(m);
        int n = 0;
        for (const auto& a : asked) n += a == what;
        return n;
    }
    void forget() { std::lock_guard<std::mutex> lk(m); have.clear(); }
    int beaten() { std::lock_guard<std::mutex> lk(m); return beats; }
};

struct Fixture {
    std::shared_ptr<net::Route> in = std::make_shared<net::Route>(), out = std::make_shared<net::Route>();
    nmos::Options o;
    std::mutex m;
    std::vector<std::string> notes;
    explicit Fixture(std::vector<std::string> registries) {
        o.host = "127.0.0.1";
        o.port = 0;
        o.registries = std::move(registries);
        o.heartbeat_s = 0.1;
        o.timeout_s = 2;
        o.retry_s = 0.2;
        o.note = [this](const std::string& t) { std::lock_guard<std::mutex> lk(m); std::printf("  %s\n", t.c_str()); notes.push_back(t); };
        for (const auto e : {net::Essence::Video, net::Essence::Audio}) {
            const bool video = e == net::Essence::Video;
            nmos::ReceiverConfig r;
            r.key = video ? "input1/video" : "input1/audio";
            r.label = "In";
            r.group = "Input 1";
            r.essence = e;
            r.route = in;
            o.receivers.push_back(r);
            nmos::SenderConfig s;
            s.key = video ? "output/video" : "output/audio";
            s.label = "Out";
            s.group = "Output";
            s.essence = e;
            s.route = out;
            s.group_address = video ? "233.252.0.1" : "233.252.0.2";
            s.width = 1920;
            s.height = 1080;
            s.fps_num = 30000;
            s.fps_den = 1001;
            s.interlaced = true;
            s.channels = 16;
            o.senders.push_back(s);
        }
    }
};

struct Client {
    std::string base;
    nmos::Reply get(const std::string& path) const { return nmos::request("GET", base, path, nullptr, 3); }
    nmos::Reply patch(const std::string& path, const std::string& body) const { return nmos::request("PATCH", base, path, &body, 3); }
    json::Value json(const std::string& path) const {
        const auto r = get(path);
        if (r.code != 200) { std::printf("FAIL GET %s: %d %s\n", path.c_str(), r.code, r.error.c_str()); ++failures; return {}; }
        return json::parse(r.body);
    }
    // The id of the kind's sender or receiver whose format is this; nth of them.
    std::string id(const std::string& kind, const std::string& essence, int nth = 0) const {
        const auto all = json("/x-nmos/node/v1.3/" + kind + "s");
        for (const auto& x : all.as_array()) {
            const auto tags = json::dump(*x.find("tags"));
            if (tags.find(essence == "video" ? ":Video" : ":Audio") != std::string::npos && nth-- == 0) return *x.string("id");
        }
        return {};
    }
    std::string single(const std::string& kind, const std::string& id) const { return "/x-nmos/connection/v1.1/single/" + kind + "s/" + id + "/"; }
};

static std::string connect_body(const std::string& sdp, const std::string& sender, bool on = true) {
    return R"({"master_enable":)" + std::string(on ? "true" : "false") + ",\"sender_id\":" + (sender.empty() ? "null" : json::quote(sender)) +
           (sdp.empty() ? "" : ",\"transport_file\":{\"type\":\"application/sdp\",\"data\":" + json::quote(sdp) + "}") + R"(,"activation":{"mode":"activate_immediate"}})";
}

static void registration() {
    constexpr std::size_t kAll = 10;   // node, device, 2 each of sources, flows, senders, receivers
    {
        std::printf("registers, stays, comes back, leaves\n");
        Registry r;
        Fixture f({r.url()});
        nmos::Node n(f.o);
        n.start();
        CHECK(soon([&] { return r.count() == kAll; }));
        CHECK(soon([&] { return r.beaten() >= 5; }));
        CHECK(r.asked.size() == kAll && r.asked[0] == "POST node 201" && r.asked[1] == "POST device 201");
        CHECK(json::parse(n.status_json()).string("state") == "registered");
        r.forget();
        CHECK(soon([&] { return r.count() == kAll; }));
        CHECK(json::parse(n.status_json()).number("drops") == 1.0);
        n.stop();
        CHECK(r.count() == 0);
    }
    {
        std::printf("the registry still has an old registration, and speaks v1.2 only\n");
        Registry r;
        r.versions = R"(["v1.0/","v1.1/","v1.2/"])";
        Fixture f({r.url()});
        const auto state = (fs::temp_directory_path() / ("valid_nmos_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".json")).string();
        f.o.state_file = state;
        std::string id;
        {
            nmos::Node n(f.o);
            n.start();
            CHECK(soon([&] { return r.count() == kAll; }));
            id = *Client{"http://127.0.0.1:" + std::to_string(n.port())}.json("/x-nmos/node/v1.3/self").string("id");
            std::lock_guard<std::mutex> lk(r.m);
            r.broken = true;   // so that it cannot leave
        }
        { std::lock_guard<std::mutex> lk(r.m); r.broken = false; }
        CHECK(r.count() == kAll);
        nmos::Node n(f.o);
        n.start();
        CHECK(soon([&] { return r.times("DELETE node") == 1 && r.count() == kAll; }));
        CHECK(id == *Client{"http://127.0.0.1:" + std::to_string(n.port())}.json("/x-nmos/node/v1.3/self").string("id"));
        CHECK(json::parse(n.status_json()).string("api") == "v1.2");
        n.stop();
        fs::remove(state);
    }
    {
        std::printf("one source is accepted and then unknown: it is sent again, nothing starts over\n");
        Registry r;
        r.lose = "source";
        r.lose_times = 1;
        Fixture f({r.url()});
        nmos::Node n(f.o);
        n.start();
        CHECK(soon([&] { return r.count() == kAll; }));
        CHECK(r.times("POST node 201") == 1 && r.times("POST source 201") == 3);
        CHECK(soon([&] { return json::parse(n.status_json()).find("refused")->as_array().empty(); }));
        CHECK(json::parse(n.status_json()).number("drops") == 0.0);
        n.stop();
    }
    {
        std::printf("one flow is never taken: the rest stays registered, and the reason is shown\n");
        Registry r;
        r.refuse = "flow";
        r.refuse_times = 1000;
        Fixture f({r.url()});
        nmos::Node n(f.o);
        n.start();
        CHECK(soon([&] { return r.times("POST flow 400") == 2 * nmos::kTries; }));
        const int beats = r.beaten();
        CHECK(soon([&] { return r.beaten() > beats + 5; }));
        CHECK(r.times("POST flow 400") == 2 * nmos::kTries && r.times("POST node 201") == 1);
        CHECK(r.count() == 6);   // without the flows and their senders
        const auto s = json::parse(n.status_json());
        CHECK(s.string("state") == "registered" && s.find("refused")->as_array().size() == 4);
        CHECK(s.find("refused")->as_array()[0].string("why") == "HTTP 400: I do not like it");
        n.stop();
    }
    {
        std::printf("the first registry fails: the second takes over; another is chosen by hand\n");
        Registry a, b, c;
        Fixture f({a.url(), b.url()});
        nmos::Node n(f.o);
        n.start();
        CHECK(soon([&] { return a.count() == kAll; }));
        { std::lock_guard<std::mutex> lk(a.m); a.broken = true; }
        CHECK(soon([&] { return b.count() == kAll; }));
        n.set_registry(c.url());
        CHECK(soon([&] { return c.count() == kAll && b.count() == 0; }));
        n.set_registry("");
        CHECK(soon([&] { return c.count() == 0 && json::parse(n.status_json()).string("state") == "off"; }));
        bool refused = false;
        try { n.set_registry("ftp://x"); } catch (const std::invalid_argument&) { refused = true; }
        CHECK(refused);
        n.stop();
    }
    {
        std::printf("a registry that drops it each time is given pauses\n");
        Registry r;
        Fixture f({r.url()});
        nmos::Node n(f.o);
        n.start();
        for (const auto end = std::chrono::steady_clock::now() + 5s; std::chrono::steady_clock::now() < end;) {
            r.forget();
            std::this_thread::sleep_for(50ms);
        }
        std::printf("  registered %d times in 5 s\n", r.times("POST node 201"));
        CHECK(r.times("POST node 201") >= 2 && r.times("POST node 201") <= 4);
        n.stop();
    }
}

static void connections() {
    std::printf("connections\n");
    Fixture f({});
    const auto state = (fs::temp_directory_path() / ("valid_nmos_c" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".json")).string();
    f.o.state_file = state;
    std::string video_in;
    {
        nmos::Node n(f.o);
        n.start();
        const Client c{"http://127.0.0.1:" + std::to_string(n.port())};
        CHECK(!f.in->get()[0] && !f.in->get()[1]);   // nothing until a controller says so
        CHECK(f.out->get()[0] && f.out->get()[0]->group == "233.252.0.1" && f.out->get()[1]->group == "233.252.0.2");

        const auto vs = c.id("sender", "video"), as = c.id("sender", "audio"), ar = c.id("receiver", "audio");
        video_in = c.id("receiver", "video");
        const auto vsdp = c.get(c.single("sender", vs) + "transportfile"), asdp = c.get(c.single("sender", as) + "transportfile");
        CHECK(vsdp.headers.at("content-type").starts_with("application/sdp"));
        const auto vf = st2110::parse_sdp(vsdp.body), af = st2110::parse_sdp(asdp.body);
        CHECK(vf.size() == 1 && vf[0].width == 1920 && vf[0].height == 1080 && vf[0].framerate == "30000/1001" && vf[0].address == "233.252.0.1" && vf[0].port == 5004 && vf[0].warnings.empty());
        CHECK(vsdp.body.find("; interlace;") != std::string::npos);
        CHECK(af.size() == 1 && af[0].channels == 16 && af[0].encoding == "L24" && af[0].clock_rate == 48000 && af[0].warnings.empty());

        const auto staged = c.single("receiver", video_in) + "staged";
        // Refused, and nothing changed.
        const auto before = c.get(staged).body;
        const auto sdp = [&](std::string from, const std::string& to) {
            std::string s = vsdp.body;
            s.replace(s.find(from), from.size(), to);
            return connect_body(s, vs);
        };
        CHECK(c.patch(staged, connect_body(asdp.body, as)).code == 400);                  // sound into a picture
        CHECK(c.patch(staged, sdp("raw/90000", "jxsv/90000")).code == 400);               // compressed
        CHECK(c.patch(staged, sdp("depth=10", "depth=12")).code == 400);
        CHECK(c.patch(staged, sdp("YCbCr-4:2:2", "YCbCr-4:4:4")).code == 400);
        CHECK(c.patch(staged, connect_body("", vs)).code == 400);                         // to no address
        CHECK(c.patch(staged, "{").code == 400);
        CHECK(c.patch(staged, R"({"bad":1})").code == 400);
        CHECK(c.patch(staged, R"({"transport_params":[{"multicast_ip":"10.0.0.1"}]})").code == 400);
        CHECK(c.patch(staged, R"({"transport_params":[{"destination_port":70000}]})").code == 400);
        CHECK(c.patch(staged, R"({"transport_params":[{},{}]})").code == 400);
        CHECK(c.get(staged).body == before && !f.in->get()[0]);

        CHECK(c.patch(staged, connect_body(vsdp.body, vs)).code == 200);
        CHECK(f.in->get()[0] && f.in->get()[0]->group == "233.252.0.1" && f.in->get()[0]->source == "127.0.0.1" && !f.in->get()[1]);
        auto r = c.json("/x-nmos/node/v1.3/receivers/" + video_in);
        CHECK(r.find("subscription")->string("sender_id") == vs && r.find("subscription")->find("active")->as_bool());

        // Scheduled: kept back until its time, locked meanwhile, and can be cancelled.
        const auto astaged = c.single("receiver", ar) + "staged";
        const auto later = [&](const char* t) {
            return R"({"master_enable":true,"transport_params":[{"multicast_ip":"233.252.0.9","destination_port":6000}],"activation":{"mode":"activate_scheduled_relative","requested_time":")" + std::string(t) + "\"}}";
        };
        CHECK(c.patch(astaged, later("60:0")).code == 202);
        CHECK(c.patch(astaged, R"({"master_enable":true})").code == 423);
        CHECK(c.patch(astaged, R"({"activation":{"mode":null}})").code == 200);
        CHECK(c.patch(astaged, later("0:300000000")).code == 202 && !f.in->get()[1]);
        CHECK(soon([&] { return f.in->get()[1].has_value(); }, 2) && f.in->get()[1]->group == "233.252.0.9" && f.in->get()[1]->port == 6000);

        // The output elsewhere, and off.
        const auto send = c.single("sender", vs) + "staged";
        CHECK(c.patch(send, R"({"transport_params":[{"destination_ip":"233.252.0.7"}],"activation":{"mode":"activate_immediate"}})").code == 200);
        CHECK(f.out->get()[0]->group == "233.252.0.7" && c.get(c.single("sender", vs) + "transportfile").body.find("233.252.0.7") != std::string::npos);
        CHECK(c.patch(send, R"({"master_enable":false,"activation":{"mode":"activate_immediate"}})").code == 200 && !f.out->get()[0]);
        n.stop();
    }
    {
        // Again as it was, but for an output whose address was changed in the config.
        f.in->set(net::Essence::Video, std::nullopt);
        f.in->set(net::Essence::Audio, std::nullopt);
        nmos::Node n(f.o);
        n.start();
        CHECK(f.in->get()[0] && f.in->get()[0]->group == "233.252.0.1" && f.in->get()[1] && f.in->get()[1]->port == 6000 && !f.out->get()[0]);
        CHECK((Client{"http://127.0.0.1:" + std::to_string(n.port())}.id("receiver", "video") == video_in));
        n.stop();
    }
    {
        f.o.senders[0].group_address = "233.252.0.30";
        nmos::Node n(f.o);
        n.start();
        CHECK(f.out->get()[0] && f.out->get()[0]->group == "233.252.0.30");
        n.stop();
    }
    {
        std::ofstream(state) << "{ not json";
        nmos::Node n(f.o);
        n.start();
        CHECK(fs::exists(state + ".bad") && !f.in->get()[0]);
        n.stop();
    }
    fs::remove(state);
    fs::remove(state + ".bad");
}

// Both inputs on our own output through a controller. Input 1 is taken again
// while it reads, which must disturb nothing; input 2 is disconnected and
// connected again, which must be a break each time and give the same reading.
static void route(const fs::path& root) {
    const auto d = fs::temp_directory_path() / ("valid_nmos_route_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(d);
    const auto write = [&](const std::string& nmos) {
        std::ofstream(d / "c.json") << R"({"inputs":[{"type":"st2110","device":"sim-output"},{"type":"st2110","device":"sim-output"}],
            "output":{"type":"st2110","device":"sim","format":"720p59.94","offset_ms":3},"mode":"VALID","status_interval_s":1,"clock":{"ntp_server":""},
            "profile_dir":")" << (root / "docs" / "profiles").generic_string() << "\",\"nmos\":" << nmos << "}";
        return service::load_config((d / "c.json").string());
    };
    for (const char* bad : {R"({"output_video":"233.252.0.1"})", R"({"output_video":"10.0.0.1","output_audio":"233.252.0.2"})",
                            R"({"output_video":"233.252.0.1","output_audio":"233.252.0.1"})", R"({"registry":"https://x","output_video":"233.252.0.1","output_audio":"233.252.0.2"})"}) {
        bool refused = false;
        try { write(bad); } catch (const std::exception& e) { refused = true; std::printf("refused: %s\n", e.what()); }
        CHECK(refused);
    }
    auto cfg = write(R"({"port":0,"host":"127.0.0.1","output_video":"233.252.0.1","output_audio":"233.252.0.2"})");
    nmos::Node node(cfg.nmos);
    node.start();
    const Client c{"http://127.0.0.1:" + std::to_string(node.port())};
    std::map<std::string, std::string> sdp, sender;
    for (const char* k : {"video", "audio"}) {
        sender[k] = c.id("sender", k);
        sdp[k] = c.get(c.single("sender", sender[k]) + "transportfile").body;
    }
    const auto take = [&](int input, bool on) {
        for (const char* k : {"video", "audio"})
            CHECK(c.patch(c.single("receiver", c.id("receiver", k, input)) + "staged", connect_body(on ? sdp[k] : "", on ? sender[k] : "", on)).code == 200);
    };
    take(0, true);

    std::atomic<bool> stop{false};
    const auto sent = service::open_output(cfg);
    const auto a = service::open_source(cfg.inputs[0], &stop), b = service::open_source(cfg.inputs[1], &stop);
    std::ostringstream out;
    std::thread controller([&] {
        std::this_thread::sleep_for(3s);
        take(1, true);
        std::this_thread::sleep_for(22s);
        take(0, true);
        take(1, false);
        std::this_thread::sleep_for(6s);
        take(1, true);
        std::this_thread::sleep_for(24s);
        stop = true;
    });
    const auto sum = service::run(cfg, std::vector<source::Source*>{a.get(), b.get()}, {&out}, stop, nullptr, sent.get());
    controller.join();
    node.stop();
    CHECK(sum.exit_code == 0);

    std::istringstream is(out.str());
    std::map<int, std::vector<int>> locked;      // channels LOCKED, once a second
    std::map<int, double> breaks;
    std::map<int, int> right, wrong;
    for (std::string l; std::getline(is, l);) {
        const auto v = json::parse(l);
        const int in = static_cast<int>(v.number("input").value_or(0));
        if (v.string("type") == "event") std::printf("  %s\n", v.string("text").value_or("").c_str());
        if (v.string("type") == "measurement" && v.string("status") == "LOCKED")
            ++(std::abs(v.number("raw_ms").value_or(NAN) - 2.9896) < 0.005 ? right : wrong)[in];
        if (v.string("type") != "status") continue;
        int n = 0;
        for (const auto& ch : v.find("channels")->as_array()) n += ch.string("status") == "LOCKED";
        locked[in].push_back(n);
        breaks[in] = v.number("discontinuities").value_or(-1);
    }
    for (const int in : {1, 2}) {
        std::printf("input %d: %d LOCKED readings right, %d wrong; breaks %.0f; LOCKED each second:", in, right[in], wrong[in], breaks[in]);
        for (const int n : locked[in]) std::printf(" %d", n);
        std::printf("\n");
        CHECK(right[in] > 0 && wrong[in] == 0 && !locked[in].empty() && locked[in].back() == 16);
    }
    bool was = false, lost = false;
    for (const int n : locked[1]) { was = was || n == 16; CHECK(!was || n == 16); }   // once LOCKED, always
    was = false;
    for (const int n : locked[2]) { was = was || n == 16; lost = lost || (was && n == 0); }
    CHECK(lost);
    fs::remove_all(d);
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 2 && std::string(argv[1]) == "route") route(argv[2]);
    else { registration(); connections(); }
    std::printf("nmos: %s\n", failures ? "FAIL" : "all checks passed");
    return failures ? 1 : 0;
}
