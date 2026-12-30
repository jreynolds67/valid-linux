// The generator's output on a simulated network, and inputs that hear it.
#pragma once

#include "valid/gen/generator.hpp"
#include "valid/net/sim_output.hpp"
#include "valid/playout/generator_output.hpp"

#include <functional>
#include <memory>

inline valid::profile::InputFormat input_format(const valid::gen::VideoFormat& v, int channels = 16) {
    valid::profile::InputFormat f;
    f.width = v.width;
    f.height = v.height;
    f.fps_num = v.fps_num * v.fields();
    f.fps_den = v.fps_den;
    f.progressive = !v.interlaced;
    f.by_field = v.interlaced;
    f.audio_channels = channels;
    return f;
}

struct LoopOptions {
    bool realtime = true;
    int channels = 16;                     // of the input
    const char* opened_for = nullptr;      // the input's format, if not the output's
    valid::playout::PlayoutOptions out;    // open and name are set here
    // Goes between the output and the simulated sender.
    std::function<std::unique_ptr<valid::playout::Output>(std::unique_ptr<valid::playout::Output>)> wrap;
};

struct Loop {
    std::shared_ptr<valid::net::SimWire> wire = std::make_shared<valid::net::SimWire>();
    std::unique_ptr<valid::net::NetSource> in;      // listens before anything is sent
    std::unique_ptr<valid::playout::GeneratorOutput> out;
    explicit Loop(const valid::gen::GeneratorConfig& g, LoopOptions o = {}) {
        in = listen(o.opened_for ? valid::gen::find_format(o.opened_for) : g.format, o.channels);
        o.out.name = "simulated";
        o.out.open = [w = wire, realtime = o.realtime, wrap = o.wrap]() -> std::unique_ptr<valid::playout::Output> {
            valid::net::SimSendOptions s;
            s.realtime = realtime;
            auto sender = std::make_unique<valid::net::SimOutput>(w, s);
            if (wrap) return wrap(std::move(sender));
            return sender;
        };
        out = std::make_unique<valid::playout::GeneratorOutput>(g, o.out);
    }
    std::unique_ptr<valid::net::NetSource> listen(const valid::gen::VideoFormat& f, int channels = 16, const std::atomic<bool>* stop = nullptr) {
        return std::make_unique<valid::net::NetSource>(std::make_unique<valid::net::WirePort>(wire, input_format(f, channels), stop));
    }
};
