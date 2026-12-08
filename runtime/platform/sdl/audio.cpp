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

// SDL asks for more when its queue runs low: whole 10 ms pieces of the mixer, as the XAudio2 output submits them,
// so the title's sample clock moves as on Windows. Paused (app::Paused), nothing is pulled and the clock stands still.
void SDLCALL Feed(void* user, SDL_AudioStream* stream, int additional, int) {
    auto* o = static_cast<Output*>(user);
    if (app::Paused()) return;
    constexpr int kPiece = int(kRate / 100) * 2 * int(sizeof(float));
    for (int queued = 0; queued < additional; queued += kPiece) {
        o->render(o->buf.data(), kRate / 100);
        SDL_PutAudioStreamData(stream, o->buf.data(), kPiece);
    }
}

}  // namespace

void StartOutput(std::function<void(float*, uint32_t)> render) {
    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) LOGE("audio: SDL audio failed: %s", SDL_GetError());
    SDL_AudioSpec spec{SDL_AUDIO_F32, 2, int(kRate)};
    auto* out = new Output{std::move(render)};  // lives as long as the process
    SDL_AudioStream* stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, Feed, out);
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
}

}  // namespace audio
