#include "valid/decklink/card.hpp"

#include "valid/decklink/mock.hpp"

#include <cctype>

namespace valid::decklink {

// Implemented in sdk_card.cpp when VALID_DECKLINK is on, else below.
std::vector<DeviceInfo> sdk_list_devices(std::string* why);
std::shared_ptr<Card> sdk_open_card(int index);

#ifndef VALID_DECKLINK_SDK
std::vector<DeviceInfo> sdk_list_devices(std::string* why) {
    if (why) *why = "this build has no DeckLink SDK binding (configure with -DVALID_DECKLINK=ON)";
    return {};
}
std::shared_ptr<Card> sdk_open_card(int) {
    throw CardError("this build has no DeckLink SDK binding (configure with -DVALID_DECKLINK=ON)");
}
bool sdk_compiled() { return false; }
#endif

std::string DeviceInfo::describe() const {
    std::string d = "[" + id + "] " + (name.empty() ? model : name);
    d += can_capture && can_playout ? " (capture + playout" : can_capture ? " (capture" : can_playout ? " (playout" : " (no video I/O";
    if (max_audio_channels) d += ", " + std::to_string(max_audio_channels) + " audio ch";
    return d + ")";
}

std::vector<DeviceInfo> list_devices(std::string* why) {
    std::vector<DeviceInfo> out;
    try {
        out = sdk_list_devices(why);
    } catch (const std::exception& e) {
        if (why) *why = e.what();
    }
    MockOptions o;
    DeviceInfo mock;
    mock.id = "mock";
    mock.model = "Mock DeckLink";
    mock.name = o.name;
    mock.persistent_id = "mock";
    mock.can_capture = mock.can_playout = true;
    mock.max_audio_channels = o.max_audio_channels;
    out.push_back(mock);
    return out;
}

std::shared_ptr<Card> open_card(const std::string& device) {
    if (device == "mock") return shared_mock();
    std::string why;
    const auto devs = list_devices(&why);
    bool numeric = !device.empty();
    for (char c : device) numeric = numeric && std::isdigit(static_cast<unsigned char>(c));
    auto lower = [](std::string s) {
        for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    for (const auto& d : devs) {
        if (d.id == "mock") continue;
        if ((numeric && d.id == device) || (!numeric && !device.empty() && lower(d.name).find(lower(device)) != std::string::npos))
            return sdk_open_card(std::stoi(d.id));
    }
    std::string msg = "no DeckLink device '" + device + "'";
    if (!why.empty()) msg += " (" + why + ")";
    msg += "; available:";
    for (const auto& d : devs) msg += " " + d.describe() + ";";
    throw CardError(msg);
}

Routes routes_of(const st2110::CardReport& r) {
    Routes now;
    for (const auto& f : r.flows) {
        if (!f.input || f.sdp.empty()) continue;
        if (f.type == st2110::FlowType::Video && now.video.empty()) now.video = f.sdp;
        if (f.type == st2110::FlowType::Audio && now.audio.empty()) now.audio = f.sdp;
    }
    return now;
}

std::string connected_again(bool picture, bool sound) {
    return std::string("nothing was connected to this input, as after a restart of the PC: the ") +
           (picture && sound ? "picture and sound it had before are" : picture ? "picture it had before is" : "sound it had before is") +
           " connected again";
}

std::int64_t first_line_ns(std::int64_t host_ns, std::int64_t handover_ns, std::int64_t frame_ns, int held_frames) {
    if (handover_ns < 0 || handover_ns >= frame_ns) return 0;
    return host_ns - handover_ns - (1 + held_frames) * frame_ns;
}

}  // namespace valid::decklink
