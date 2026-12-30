// The little HTTP/1.1 that NMOS needs: a server for the Node's APIs and a
// client for the registry. Plain sockets, as in web.cpp; no TLS. Apart from the
// operator page's server because a controller is another kind of client: any
// origin, PATCH, bodies sent in chunks, and a port of its own.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <thread>

namespace valid::nmos {

struct Request {
    std::string method, path;                     // the path without its query
    std::map<std::string, std::string> headers;   // names in lower case
    std::string body, peer;
};

struct Response {
    int code = 200;
    std::string body{};
    std::string type = "application/json";
    std::string headers{};                        // more of them, each ending in CR LF
};

class HttpServer {
public:
    using Handler = std::function<Response(const Request&)>;
    // Called between requests at least every 100 ms, and after the time (in
    // seconds) it returned.
    using Tick = std::function<double()>;
    HttpServer(Handler h, Tick t) : handler_(std::move(h)), tick_(std::move(t)) {}
    ~HttpServer() { stop(); }
    // Throws std::runtime_error if the port cannot be had. 0: any free one.
    void start(const std::string& host, int port);
    void stop();
    int port() const { return port_; }

private:
    void loop();
    Handler handler_;
    Tick tick_;
    int port_ = 0;
    std::intptr_t listen_ = -1;
    std::atomic<bool> running_{false};
    std::thread thread_;
};

struct Reply {
    int code = 0;             // 0: none came, and `error` says why
    std::string body, error;
    std::map<std::string, std::string> headers;
};

// base: "http://host:port". A null `body` sends an empty one without a type.
// Gives up after timeout_s, or soon after *stop.
Reply request(const std::string& method, const std::string& base, const std::string& path, const std::string* body,
              double timeout_s, const std::atomic<bool>* stop = nullptr);

// "10.0.0.5", "10.0.0.5:8080" or a whole URL -> "http://10.0.0.5:8080".
// Throws std::invalid_argument for what is none, and for https.
std::string base_url(const std::string& text);

// This machine's IPv4 address on the way to base's host; empty: no way there.
// Sends nothing.
std::string local_address_towards(const std::string& base);

// The interface that has this address: its name and MAC ("aa-bb-..."), empty where unknown.
struct NetInterface {
    std::string name, mac, ip, mask;
};
NetInterface interface_of(const std::string& ip_or_name);
// Those with an IPv4 address, without the loopback.
std::vector<NetInterface> interfaces();

}  // namespace valid::nmos
