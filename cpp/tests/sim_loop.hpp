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

// Passes everything on: for a sender that does one thing otherwise.
class Through : public valid::playout::Output {
public:
    explicit Through(std::unique_ptr<valid::playout::Output> to) : to_(std::move(to)) {}
    void enable(const valid::playout::Mode& m, int ch) override { to_->enable(m, ch); }
    void schedule_frame(const std::uint8_t* p, long rb, std::int64_t k, const valid::timecode::Timecode* tc) override { to_->schedule_frame(p, rb, k, tc); }
    void schedule_audio(const std::int32_t* s, long n, std::int64_t at) override { to_->schedule_audio(s, n, at); }
    bool send_timecode(bool on) override { return to_->send_timecode(on); }
    void start(std::int64_t k) override { to_->start(k); }
    void stop() override { to_->stop(); }
    std::uint32_t buffered_frames() override { return to_->buffered_frames(); }
    int min_preroll() const override { return to_->min_preroll(); }
    std::optional<double> stream_time_s() override { return to_->stream_time_s(); }
    void on_completion(valid::playout::CompletionFn cb) override { to_->on_completion(std::move(cb)); }

protected:
    std::unique_ptr<valid::playout::Output> to_;
};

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
