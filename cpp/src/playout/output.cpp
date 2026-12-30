#include "valid/playout/output.hpp"

namespace valid::playout {

const std::vector<Mode>& modes() {
    // HD, the formats the generator renders (spec 15.1). The
    // appliance default is 1080p59.94 (ST 2110-20, DeckLink IP).
    static const std::vector<Mode> m = {
        {"1080p59.94", 1920, 1080, 60000, 1001, true}, {"1080p50", 1920, 1080, 50, 1, true},
        {"1080p29.97", 1920, 1080, 30000, 1001, true}, {"1080p25", 1920, 1080, 25, 1, true},
        {"1080p23.98", 1920, 1080, 24000, 1001, true}, {"1080p24", 1920, 1080, 24, 1, true},
        {"720p59.94", 1280, 720, 60000, 1001, true},   {"720p50", 1280, 720, 50, 1, true},
        {"1080i59.94", 1920, 1080, 30000, 1001, false}, {"1080i50", 1920, 1080, 25, 1, false},
    };
    return m;
}

Mode find_mode(const std::string& name) {
    std::string known;
    for (const auto& m : modes()) {
        if (m.name == name) return m;
        known += " " + m.name;
    }
    throw OutputError("unknown video mode '" + name + "'; supported:" + known);
}

const Mode* match_mode(int width, int height, int fps_num, int fps_den, bool progressive) {
    for (const auto& m : modes())
        if (m.width == width && m.height == height && (long long)m.fps_num * fps_den == (long long)fps_num * m.fps_den &&
            m.progressive == progressive)
            return &m;
    return nullptr;
}

}  // namespace valid::playout
