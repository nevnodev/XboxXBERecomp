// mixer output through SDL's audio stream (Core Audio on macOS), in place of audio/xaudio2.cpp
#include <SDL3/SDL.h>

#include <chrono>
#include <thread>
#include <vector>

#include "app/app.h"
#include "audio/audio.h"
#include "core/log.h"

namespace audio {

namespace {

struct Output {
    std::function<void(float*, uint32_t)> render;
    std::vector<float> buf = std::vector<float>(kRate / 100 * 2);
};

// The mixer runs on a thread of its own, as the XAudio2 output does: it keeps kAhead 10 ms pieces queued in SDL's
// stream, checking every 2 ms. Rendering in SDL's device callback instead left no headroom (it asks for what the
// device needs that moment), so a slow mix (the title's sound thread holding the mixer) emptied the device: crackles.
// Paused (app::Paused), nothing is pulled and the title's sample clock stands still.
constexpr int kPiece = int(kRate / 100) * 2 * int(sizeof(float));
constexpr int kAhead = 4;

void Pump(Output* o, SDL_AudioStream* stream) {
    uint32_t dry = 0;  // times the queue was found empty in the last 10 s (each likely a gap heard)
    auto report = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (;;) {
        if (auto now = std::chrono::steady_clock::now(); now >= report) {
            if (dry) LOGR("audio: the output ran dry %u times in the last 10 s", dry);
            dry = 0;
            report = now + std::chrono::seconds(10);
        }
        int queued = SDL_GetAudioStreamQueued(stream);
        if (queued >= kPiece * kAhead || app::Paused()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        if (queued == 0) dry++;
        o->render(o->buf.data(), kRate / 100);
        SDL_PutAudioStreamData(stream, o->buf.data(), kPiece);
    }
}

}  // namespace

void StartOutput(std::function<void(float*, uint32_t)> render) {
    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) LOGE("audio: SDL audio failed: %s", SDL_GetError());
    SDL_AudioSpec spec{SDL_AUDIO_F32, 2, int(kRate)};
    auto* out = new Output{std::move(render)};  // lives as long as the process
    SDL_AudioStream* stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    if (!stream) {
        // as with XAudio2 unavailable: a title's streams and movies are timed by the samples taken, so they are
        // still taken every 10 ms, the output dropped
        LOGE("audio: no output device (%s), no sound; the mixer is pulled on the clock instead", SDL_GetError());
        std::thread([out] {
            auto next = std::chrono::steady_clock::now();
            for (;;) {
                if (!app::Paused()) out->render(out->buf.data(), kRate / 100);
                next += std::chrono::milliseconds(10);
                std::this_thread::sleep_until(next);
            }
        }).detach();
        return;
    }
    const char* name = SDL_GetAudioDeviceName(SDL_GetAudioStreamDevice(stream));
    LOGI("audio: output on %s, %u Hz stereo", name ? name : "the default device", kRate);
    SDL_ResumeAudioStreamDevice(stream);
    std::thread(Pump, out, stream).detach();
}

}  // namespace audio
