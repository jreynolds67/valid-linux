#include "valid/nmos/http.hpp"

#include "valid/low_priority.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <vector>

#ifdef _WIN32
#ifndef FD_SETSIZE
#define FD_SETSIZE 256
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace valid::nmos {

namespace {

#ifdef _WIN32
using sock_t = SOCKET;
using socklen_t = int;
constexpr sock_t kBad = INVALID_SOCKET;
constexpr int kSendFlags = 0;
void close_sock(sock_t s) { closesocket(s); }
bool would_block() { return WSAGetLastError() == WSAEWOULDBLOCK; }
bool connecting() { return would_block(); }
void set_nonblocking(sock_t s) { u_long on = 1; ioctlsocket(s, FIONBIO, &on); }
void sockets_up() {
    static const bool up = [] { WSADATA d; return WSAStartup(MAKEWORD(2, 2), &d) == 0; }();
    (void)up;
}
#else
using sock_t = int;
constexpr sock_t kBad = -1;
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif
void close_sock(sock_t s) { ::close(s); }
bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
bool connecting() { return errno == EINPROGRESS || errno == EINTR; }
void set_nonblocking(sock_t s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
void sockets_up() {}
#endif

constexpr std::size_t kMaxHead = 16384;
constexpr std::size_t kMaxBody = 1u << 20;      // a bulk request with a transport file for each receiver
constexpr std::size_t kMaxClients = 32;
constexpr double kRequestS = 10.0;              // for a whole request, and for its answer to be taken

double now_s() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    const auto a = s.find_first_not_of(" \t\r");
    return a == std::string::npos ? std::string() : s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
}

std::map<std::string, std::string> parse_headers(const std::string& head) {
    std::map<std::string, std::string> h;
    for (auto at = head.find("\r\n"); at != std::string::npos;) {
        const auto next = head.find("\r\n", at + 2);
        const auto l = head.substr(at + 2, next == std::string::npos ? std::string::npos : next - at - 2);
        if (const auto colon = l.find(':'); colon != std::string::npos) h.emplace(lower(trim(l.substr(0, colon))), trim(l.substr(colon + 1)));
        at = next;
    }
    return h;
}

enum class Body { Whole, More, Bad };

// The body that starts at `from`: by its length, in chunks, or (a reply only) up to the end.
Body take_body(const std::string& in, std::size_t from, const std::map<std::string, std::string>& h, bool until_close, bool closed, std::string& out) {
    out.clear();
    if (const auto te = h.find("transfer-encoding"); te != h.end() && lower(te->second).find("chunked") != std::string::npos) {
        for (std::size_t at = from;;) {
            const auto eol = in.find("\r\n", at);
            if (eol == std::string::npos) return in.size() - at > 64 ? Body::Bad : Body::More;
            char* end = nullptr;
            const std::string size = in.substr(at, eol - at);
            const auto n = std::strtoul(size.c_str(), &end, 16);
            if (end == size.c_str() || n > kMaxBody || out.size() + n > kMaxBody) return Body::Bad;
            at = eol + 2;
            if (n == 0) return in.find("\r\n", at) == std::string::npos ? Body::More : Body::Whole;
            if (in.size() < at + n + 2) return Body::More;
            out.append(in, at, n);
            at += n + 2;
        }
    }
    if (const auto cl = h.find("content-length"); cl != h.end()) {
        char* end = nullptr;
        const auto n = std::strtoul(cl->second.c_str(), &end, 10);
        if (end == cl->second.c_str() || *end || n > kMaxBody) return Body::Bad;
        if (in.size() < from + n) return Body::More;
        out = in.substr(from, n);
        return Body::Whole;
    }
    if (!until_close) return Body::Whole;
    if (in.size() - from > kMaxBody) return Body::Bad;
    if (!closed) return Body::More;
    out = in.substr(from);
    return Body::Whole;
}

const char* reason(int code) {
    switch (code) {
        case 200: return "OK";
        case 202: return "Accepted";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 423: return "Locked";
        case 501: return "Not Implemented";
        default: return code < 400 ? "OK" : "Error";
    }
}

std::string wire(const Response& r, const Request& q) {
    const auto want = q.headers.find("access-control-request-headers");
    std::string o = "HTTP/1.1 " + std::to_string(r.code) + " " + reason(r.code) + "\r\nContent-Type: " + r.type +
                    "\r\nContent-Length: " + std::to_string(r.body.size()) + "\r\nCache-Control: no-cache\r\nConnection: close\r\n" +
                    // Required of every NMOS API: a controller can be a web page from anywhere.
                    "Access-Control-Allow-Origin: *\r\nAccess-Control-Allow-Methods: GET, PUT, POST, PATCH, HEAD, OPTIONS, DELETE\r\n" +
                    "Access-Control-Allow-Headers: " + (want == q.headers.end() ? std::string("Content-Type, Accept") : want->second) +
                    "\r\nAccess-Control-Max-Age: 3600\r\n" + r.headers + "\r\n";
    return q.method == "HEAD" ? o : o + r.body;
}

struct Client {
    sock_t fd = kBad;
    std::string in, out, peer;
    double until = 0;
    bool answered = false, continued = false;
};

struct Url {
    std::string host;
    std::string port;
};

Url split(const std::string& base) {
    const std::string hp = base.substr(7);   // after http://
    const auto colon = hp.rfind(':');
    return {hp.substr(0, colon), hp.substr(colon + 1)};
}

std::optional<sockaddr_in> resolve(const std::string& base) {
    const auto u = split(base);
    addrinfo hints{}, *found = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(u.host.c_str(), u.port.c_str(), &hints, &found) != 0 || !found) return std::nullopt;
    sockaddr_in a{};
    std::memcpy(&a, found->ai_addr, sizeof a);
    freeaddrinfo(found);
    return a;
}

std::string text_of(const in_addr& a) {
    char b[INET_ADDRSTRLEN] = "";
    inet_ntop(AF_INET, &a, b, sizeof b);
    return b;
}

}  // namespace

void HttpServer::start(const std::string& host, int port) {
    sockets_up();
    const sock_t s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kBad) throw std::runtime_error("NMOS: cannot create a socket");
    int yes = 1;
#ifdef _WIN32
    constexpr int kPortOption = SO_EXCLUSIVEADDRUSE;   // see web.cpp
#else
    constexpr int kPortOption = SO_REUSEADDR;
#endif
    setsockopt(s, SOL_SOCKET, kPortOption, reinterpret_cast<const char*>(&yes), sizeof yes);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<unsigned short>(port));
    if (inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1 || ::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(s, 16) != 0) {
        close_sock(s);
        throw std::runtime_error("NMOS: cannot listen on " + host + ":" + std::to_string(port) + " (port in use?)");
    }
    socklen_t len = sizeof a;
    getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
    port_ = ntohs(a.sin_port);
    set_nonblocking(s);
    listen_ = static_cast<std::intptr_t>(s);
    running_ = true;
    thread_ = std::thread([this] { loop(); });
}

void HttpServer::stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();
    close_sock(static_cast<sock_t>(listen_));
}

void HttpServer::loop() {
    this_thread_can_wait();
    const auto ls = static_cast<sock_t>(listen_);
    std::vector<Client> clients;
    while (running_) {
        const double wait = std::clamp(tick_ ? tick_() : 0.1, 0.0, 0.1);
        fd_set rd, wr;
        FD_ZERO(&rd);
        FD_ZERO(&wr);
        sock_t top = ls;
        if (clients.size() < kMaxClients) FD_SET(ls, &rd);
        for (const auto& c : clients) {
            FD_SET(c.fd, c.out.empty() ? &rd : &wr);
            top = std::max(top, c.fd);
        }
        timeval tv{0, static_cast<decltype(timeval::tv_usec)>(wait * 1e6)};
        if (::select(static_cast<int>(top) + 1, &rd, &wr, nullptr, &tv) < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        const double now = now_s();
        for (auto& c : clients) {
            bool gone = now > c.until;
            if (!gone && c.out.empty() && FD_ISSET(c.fd, &rd)) {
                char b[16384];
                const auto n = ::recv(c.fd, b, sizeof b, 0);
                if (n > 0) c.in.append(b, static_cast<std::size_t>(n));
                else gone = n == 0 || !would_block();
                const auto end = c.in.find("\r\n\r\n");
                if (end == std::string::npos) {
                    gone = gone || c.in.size() > kMaxHead;
                } else if (!gone) {
                    Request q;
                    const std::string head = c.in.substr(0, end);
                    q.headers = parse_headers(head);
                    q.peer = c.peer;
                    const auto line = head.substr(0, head.find("\r\n"));
                    const auto a = line.find(' '), z = line.find(' ', a + 1);
                    if (a == std::string::npos || z == std::string::npos) { gone = true; }
                    else {
                        q.method = line.substr(0, a);
                        q.path = line.substr(a + 1, z - a - 1);
                        q.path = q.path.substr(0, q.path.find('?'));
                        const auto body = take_body(c.in, end + 4, q.headers, false, false, q.body);
                        if (body == Body::Bad) {
                            c.out = wire({413, R"({"code":413,"error":"the request is too large or malformed","debug":null})"}, q);
                        } else if (body == Body::Whole) {
                            Response r;
                            try {
                                r = handler_(q);
                            } catch (const std::exception&) {
                                r = {500, R"({"code":500,"error":"internal error","debug":null})"};
                            }
                            c.out = wire(r, q);
                        } else if (!c.continued && q.headers.count("expect")) {
                            // Some clients wait for this before they send the body.
                            c.continued = true;
                            constexpr char go[] = "HTTP/1.1 100 Continue\r\n\r\n";
                            (void)!::send(c.fd, go, sizeof go - 1, kSendFlags);
                        }
                    }
                }
            } else if (!gone && !c.out.empty() && FD_ISSET(c.fd, &wr)) {
                const auto n = ::send(c.fd, c.out.data(), static_cast<int>(c.out.size()), kSendFlags);
                if (n > 0) c.out.erase(0, static_cast<std::size_t>(n));
                gone = (n < 0 && !would_block()) || c.out.empty();
            }
            if (gone) {
                close_sock(c.fd);
                c.fd = kBad;
            }
        }
        std::erase_if(clients, [](const Client& c) { return c.fd == kBad; });
        if (FD_ISSET(ls, &rd)) {
            sockaddr_in a{};
            socklen_t len = sizeof a;
            const sock_t s = ::accept(ls, reinterpret_cast<sockaddr*>(&a), &len);
            if (s != kBad) {
#ifndef _WIN32
                if (s >= FD_SETSIZE) { close_sock(s); continue; }
#endif
                set_nonblocking(s);
                Client c;
                c.fd = s;
                c.peer = text_of(a.sin_addr);
                c.until = now + kRequestS;
                clients.push_back(std::move(c));
            }
        }
    }
    for (const auto& c : clients) close_sock(c.fd);
}

Reply request(const std::string& method, const std::string& base, const std::string& path, const std::string* body, double timeout_s,
              const std::atomic<bool>* stop) {
    sockets_up();
    Reply r;
    const double until = now_s() + timeout_s;
    const auto a = resolve(base);
    if (!a) { r.error = "cannot find the host"; return r; }
    const sock_t s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kBad) { r.error = "cannot create a socket"; return r; }
#ifndef _WIN32
    if (s >= FD_SETSIZE) { close_sock(s); r.error = "too many open files"; return r; }
#endif
    set_nonblocking(s);
    const auto done = [&](const char* why) {
        close_sock(s);
        r.error = why;
        return r;
    };
    // False: the time is up, or it is to stop.
    const auto ready = [&](bool write) {
        while (now_s() < until && !(stop && *stop)) {
            fd_set f, e;
            FD_ZERO(&f);
            FD_ZERO(&e);
            FD_SET(s, &f);
            FD_SET(s, &e);   // where Windows says that a connection failed
            timeval tv{0, 50000};
            if (::select(static_cast<int>(s) + 1, write ? nullptr : &f, write ? &f : nullptr, &e, &tv) > 0) return true;
        }
        return false;
    };
    if (::connect(s, reinterpret_cast<const sockaddr*>(&*a), sizeof *a) != 0) {
        if (!connecting()) return done("no connection");
        if (!ready(true)) return done("no connection in time");
        int err = 0;
        socklen_t len = sizeof err;
        getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
        if (err) return done("no connection");
    }
    const auto u = split(base);
    std::string out = method + " " + path + " HTTP/1.1\r\nHost: " + u.host + ":" + u.port + "\r\nAccept: application/json\r\nConnection: close\r\n";
    if (body) out += "Content-Type: application/json\r\n";
    if (body || method == "POST") out += "Content-Length: " + std::to_string(body ? body->size() : 0) + "\r\n";
    out += "\r\n";
    if (body) out += *body;
    while (!out.empty()) {
        if (!ready(true)) return done("no answer in time");
        const auto n = ::send(s, out.data(), static_cast<int>(out.size()), kSendFlags);
        if (n > 0) out.erase(0, static_cast<std::size_t>(n));
        else if (!would_block()) return done("the connection broke");
    }
    std::string in;
    for (bool closed = false;;) {
        auto end = in.find("\r\n\r\n");
        // An interim answer (100) comes before the real one.
        while (end != std::string::npos && in.size() > 9 && in[9] == '1') { in.erase(0, end + 4); end = in.find("\r\n\r\n"); }
        if (end != std::string::npos) {
            const std::string head = in.substr(0, end);
            const int code = head.size() > 9 && head.compare(0, 5, "HTTP/") == 0 ? std::atoi(head.c_str() + 9) : 0;
            if (code < 200 || code > 599) return done("not an HTTP answer");
            r.headers = parse_headers(head);
            const auto b = code == 204 ? Body::Whole : take_body(in, end + 4, r.headers, true, closed, r.body);
            if (b == Body::Bad) return done("not an HTTP answer");
            if (b == Body::Whole) {
                close_sock(s);
                r.code = code;
                return r;
            }
        } else if (in.size() > kMaxHead) {
            return done("not an HTTP answer");
        }
        if (closed) return done("the connection broke");
        if (!ready(false)) return done("no answer in time");
        char b[16384];
        const auto n = ::recv(s, b, sizeof b, 0);
        if (n > 0) in.append(b, static_cast<std::size_t>(n));
        else if (n == 0 || !would_block()) closed = true;
    }
}

std::string base_url(const std::string& text) {
    std::string t = trim(text);
    if (lower(t).rfind("https://", 0) == 0) throw std::invalid_argument("a registry over https is not supported");
    if (lower(t).rfind("http://", 0) == 0) t = t.substr(7);
    t = t.substr(0, t.find('/'));
    const auto colon = t.find(':');
    const std::string host = t.substr(0, colon), port = colon == std::string::npos ? "80" : t.substr(colon + 1);
    const bool host_ok = !host.empty() && host.size() <= 253 && std::all_of(host.begin(), host.end(), [](unsigned char c) { return std::isalnum(c) || c == '.' || c == '-'; });
    const bool port_ok = !port.empty() && port.size() <= 5 && std::all_of(port.begin(), port.end(), [](unsigned char c) { return std::isdigit(c); }) &&
                         std::atoi(port.c_str()) >= 1 && std::atoi(port.c_str()) <= 65535;
    if (!host_ok || !port_ok) throw std::invalid_argument("a registry is a host name or IPv4 address, optionally with :port");
    return "http://" + host + ":" + port;
}

std::string local_address_towards(const std::string& base) {
    sockets_up();
    const auto a = resolve(base);
    if (!a) return {};
    const sock_t s = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (s == kBad) return {};
    sockaddr_in me{};
    socklen_t len = sizeof me;
    const bool ok = ::connect(s, reinterpret_cast<const sockaddr*>(&*a), sizeof *a) == 0 && getsockname(s, reinterpret_cast<sockaddr*>(&me), &len) == 0;
    close_sock(s);
    return ok ? text_of(me.sin_addr) : std::string();
}

namespace {

std::vector<NetInterface> all_interfaces() {
    std::vector<NetInterface> out;
#ifndef _WIN32
    ifaddrs* all = nullptr;
    if (getifaddrs(&all) != 0) return out;
    for (const auto* i = all; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        NetInterface r;
        r.name = i->ifa_name;
        r.ip = text_of(reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr);
        if (i->ifa_netmask) r.mask = text_of(reinterpret_cast<const sockaddr_in*>(i->ifa_netmask)->sin_addr);
        std::ifstream f("/sys/class/net/" + r.name + "/address");
        std::string mac;
        if (f >> mac && mac.size() == 17 && mac != "00:00:00:00:00:00") {
            std::replace(mac.begin(), mac.end(), ':', '-');
            r.mac = lower(mac);
        }
        out.push_back(std::move(r));
    }
    freeifaddrs(all);
#endif
    return out;
}

}  // namespace

NetInterface interface_of(const std::string& ip_or_name) {
    for (auto& i : all_interfaces())
        if (i.ip == ip_or_name || i.name == ip_or_name) return i;
    return {};
}

std::vector<NetInterface> interfaces() {
    auto all = all_interfaces();
    std::erase_if(all, [](const NetInterface& i) { return i.ip.starts_with("127."); });
    return all;
}

}  // namespace valid::nmos
