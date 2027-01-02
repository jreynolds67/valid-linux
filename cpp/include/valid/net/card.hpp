// The network card itself: VALID's inputs, output and clock on it, by way of Intel's
// Media Transport Library (MTL) and DPDK, which take the card's ports from Linux.
//
//   clock()    the card's PTP clock. Which grandmaster it follows, and when it goes
//              over to another, is ours to choose (card_master.hpp); the library
//              would keep the first one it hears for good.
//   input()    sound packets and pictures with the card's own arrival times.
//   output()   the generator's picture, sound and timecode, each packet timed by
//              the card. All three on one grid of PTP time (card_grid.hpp).
//
// Built only where MTL is found, with the patches in deploy/linux/card.
//
// NOT TRIED ON A CARD YET, only between two network ports made of software, which
// have no clock of their own and do not time what they send.
//
// PTP is heard on the first port (red) alone: the library reads one card clock. If
// red fails, the clock runs on by itself, and picture and sound go on by blue.
#pragma once

#include "valid/net/card_options.hpp"
#include "valid/net/receiver.hpp"
#include "valid/net/route.hpp"
#include "valid/net/settings.hpp"
#include "valid/playout/output.hpp"
#include "valid/ptp.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace valid::net {

class Card {
public:
    // Takes the ports in `s.interfaces` for as long as the program runs: the
    // library cannot be started a second time, so nor can this. `inputs`: so many
    // at most listen at a time. `log`: lines of the library and of what is done
    // here, from any thread. The calling thread, and what it starts later, keeps
    // off CardOptions::cores (but the first). Throws std::runtime_error with what is to be done.
    static std::shared_ptr<Card> open(const Settings& s, const CardOptions& o, int inputs, std::function<void(const std::string&)> log = {});
    // False: this program was built without the library, and open() throws.
    static bool built();

    virtual ~Card() = default;
    virtual std::string describe() const = 0;
    // For utc::Clock::use_card(). Once.
    virtual std::unique_ptr<ptp::CardClock> clock() = 0;
    // Puts the card's stamps on the clock of the process. Before any input; must
    // outlive them. Without it, or while a port gives no stamps, inputs go by the
    // time at which a packet was handed over, and say so (Port::stamps()).
    virtual void follower(const ptp::Follower* f) = 0;
    // `fmt`: what is expected; the pictures say what comes. Follows `route`.
    virtual std::unique_ptr<Port> input(const profile::InputFormat& fmt, const std::atomic<bool>* stop, std::shared_ptr<const Route> route) = 0;
    // `f`: once it changes the output stops, and is to be opened anew. None: the usual.
    virtual std::unique_ptr<playout::Output> output(std::shared_ptr<const Route> route, std::shared_ptr<const SendFormat> f = nullptr) = 0;
    // Of a port, as "aa-bb-cc-dd-ee-ff"; "" if it is not known.
    virtual std::string mac(std::size_t path) const = 0;
    // Processors in use, each wholly.
    virtual int cores() const = 0;
};

// The library's name for an interface: a PCI address stays, a name becomes the PCI
// address of its device. "kernel:" and "dpdk_af_packet:" with a name, for tests on any
// port of Linux, stay too. Throws std::runtime_error. `sys`: where Linux shows devices.
std::string card_port(const std::string& name, const std::string& sys = "/sys");

}  // namespace valid::net
