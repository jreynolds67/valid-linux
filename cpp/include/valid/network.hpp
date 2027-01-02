// What is connected to what, and the settings of the network, while VALID runs:
// owns the nmos::Node that keeps the connections (also when NMOS is off, then
// without its APIs and registry) and starts it anew when the settings change.
#pragma once

#include "valid/service.hpp"

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace valid::service {

// The Node for these settings, with the config's inputs and output.
nmos::Options node_options(const Config& c, const net::Settings& s);

class Network {
public:
    // note: for the log, from any thread.
    Network(const Config& c, std::function<void(const std::string&)> note);
    ~Network();
    Network(const Network&) = delete;
    Network& operator=(const Network&) = delete;
    // What cannot be had yet (an interface without its address while the machine
    // starts, a port in use) is said, and tried again every few seconds: until then
    // nothing is connected.
    void start();
    net::Settings settings() const;
    // Called with the PTP domain when it changes; the clock's.
    void on_ptp_domain(std::function<void(int)> f);

    // For the page. The setters throw std::invalid_argument, and then what was
    // there before is still in use.
    std::string page_json() const;                  // the settings, the config's, the interfaces of this machine
    void set(const json::Value* doc);              // parse_settings(); nullptr: as in the config
    std::string status_json() const;               // Node::status_json()
    void set_registry(const std::optional<std::string>& r);
    void set_output(const json::Value* list, const std::string& peer);
    void set_input(const json::Value& list, const std::string& peer);
    int port() const;

private:
    net::Settings saved() const;                   // now_ with later_
    void run(const net::Settings& s);              // the Node anew
    Config cfg_;
    std::function<void(const std::string&)> note_;
    std::function<void(int)> ptp_domain_;
    mutable std::mutex m_;
    net::Settings now_;
    std::vector<net::Interface> later_;            // as the page has them: with a card in use from the next start of VALID
    std::unique_ptr<nmos::Node> node_;             // null: error_ says why
    std::string error_;
    bool quit_ = false;
    std::condition_variable cv_;
    std::thread again_;
};

}  // namespace valid::service
