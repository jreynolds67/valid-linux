#include "valid/net/card.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <stdexcept>

namespace valid::net {

std::string card_port(const std::string& name, const std::string& sys) {
    if (name.empty()) throw std::runtime_error("a port of the network card needs its name or its PCI address");
    if (name.find(':') != std::string::npos) {
        const auto hex = [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; };
        // 0000:3b:00.0, or without the domain.
        std::string s = name;
        if (s.size() == 7) s = "0000:" + s;
        static constexpr char kLike[] = "hhhh:hh:hh.h";
        bool pci = s.size() == sizeof kLike - 1;
        for (std::size_t i = 0; pci && i < s.size(); ++i) pci = kLike[i] == 'h' ? hex(s[i]) : s[i] == kLike[i];
        if (!pci) return name;
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }
    if (name.find('/') != std::string::npos) throw std::runtime_error("\"" + name + "\" is not the name of a network port");
    std::error_code ec;
    const auto device = std::filesystem::canonical(sys + "/class/net/" + name + "/device", ec);
    if (ec)
        throw std::runtime_error("there is no network card port \"" + name + "\". Once a port is handed to VALID, Linux no longer knows its name: "
                                 "give its PCI address, as in 0000:3b:00.0");
    return device.filename().string();
}

#ifndef VALID_HAS_MTL
bool Card::built() { return false; }
std::shared_ptr<Card> Card::open(const Settings&, const CardOptions&, int, std::function<void(const std::string&)>) {
    throw std::runtime_error("this copy of VALID was built without support for the network card (deploy/linux/card/build.sh)");
}
#endif

}  // namespace valid::net
