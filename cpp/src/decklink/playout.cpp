#include "valid/decklink/playout.hpp"

namespace valid::decklink {

namespace {
playout::PlayoutOptions on_card(const gen::GeneratorConfig& cfg, PlayoutOptions& opt) {
    find_mode(cfg.format.name);   // refused before the card is opened
    const auto card = opt.card ? opt.card : open_card(opt.device);
    const auto dev = card->info();
    if (!dev.can_playout) throw CardError(dev.describe() + " cannot play out");
    if (dev.max_audio_channels && dev.max_audio_channels < gen::kChannels)
        throw CardError(dev.describe() + " plays at most " + std::to_string(dev.max_audio_channels) +
                        " audio channels; the generator needs " + std::to_string(gen::kChannels));
    opt.name = std::string(dev.id == "mock" ? "mock card " : "DeckLink ") + dev.describe();
    opt.live_name = "DeckLink output";
    opt.open = [card, send = opt.send] {
        auto out = card->open_output();
        out->set_send_mode(send);
        return out;
    };
    return opt;
}
}  // namespace

GeneratorOutput::GeneratorOutput(const gen::GeneratorConfig& cfg, PlayoutOptions opt)
    : playout::GeneratorOutput(cfg, on_card(cfg, opt)) {}

}  // namespace valid::decklink
