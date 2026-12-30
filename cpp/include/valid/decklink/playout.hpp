// The generator played out of a DeckLink: playout::GeneratorOutput on a Card.
#pragma once

#include "valid/decklink/card.hpp"
#include "valid/playout/generator_output.hpp"

namespace valid::decklink {

struct PlayoutOptions : playout::PlayoutOptions {
    std::string device = "0";           // see open_card()
    std::shared_ptr<Card> card;         // use this card instead of opening `device`
    SendMode send = SendMode::Auto;     // how pictures reach the card
};

class GeneratorOutput final : public playout::GeneratorOutput {
public:
    GeneratorOutput(const gen::GeneratorConfig& cfg, PlayoutOptions opt);
};

using playout::kMaxPrerollS;

}  // namespace valid::decklink
