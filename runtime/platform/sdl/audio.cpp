// mixer output through SDL's audio stream (Core Audio on macOS), in place of audio/xaudio2.cpp
#include <SDL3/SDL.h>
#ifdef __APPLE__
#include <pthread.h>
#include <sys/qos.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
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
constexpr int kAhead = 6, kLow = 1;  // at most 60 ms queued; under 10 ms, mixed at once

void Pump(Output* o, SDL_AudioStream* stream) {
    // macOS: an ordinary thread's 2 ms sleep came back 15-33 ms late (timer coalescing, App Nap, efficiency cores),
    // which emptied the queue: crackles. The mixer's thread asks for the scheduling an audio thread gets.
    if (!SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_TIME_CRITICAL))
        LOGI("audio: the mixer thread's priority was not raised: %s", SDL_GetError());
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    using clock = std::chrono::steady_clock;
    uint32_t dry = 0;  // times the queue was found empty in the last 10 s (each likely a gap heard)
    // XBE_AUDIO_STATS=1: every 10 s, the slowest mix of a 10 ms piece, the latest wake from a 2 ms sleep, and the
    // least queued ahead (ms), to tell a slow mixer from a late thread
    static const bool stats = [] { const char* e = std::getenv("XBE_AUDIO_STATS"); return e && *e == '1'; }();
    double slowest = 0, latest = 0;
    int least = kPiece * kAhead;
    auto report = clock::now() + std::chrono::seconds(10);
    auto due = clock::now();  // when the next piece is to be mixed
    for (;;) {
        if (auto now = clock::now(); now >= report) {
            if (dry) LOGR("audio: the output ran dry %u times in the last 10 s", dry);
            if (stats)
                LOGR("audio stats: slowest mix %.2f ms, latest wake %.2f ms late, least ahead %.1f ms", slowest, latest,
                     least * 10.0 / kPiece);
            dry = 0, slowest = latest = 0, least = kPiece * kAhead;
            report = now + std::chrono::seconds(10);
        }
        int queued = SDL_GetAudioStreamQueued(stream);
        if (!app::Paused()) least = std::min(least, queued);
        // one piece every 10 ms by the clock, not several at once when Core Audio takes a large slice: a title that
        // mixes its own sound into a short looping buffer (Fight Night's is 50 ms) writes a little ahead of the play
        // position each 10 ms, and a burst of pieces read past what it had written (old data: crackles at the seams).
        // Ahead of the clock only when the queue runs low.
        const auto now = clock::now();
        if (now - due > std::chrono::milliseconds(50)) due = now;  // a stall (paused, a slow start): the clock again
        const bool low = queued < kPiece * kLow;
        if (queued >= kPiece * kAhead || app::Paused() || (!low && now < due)) {
            auto before = clock::now();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            latest = std::max(latest, std::chrono::duration<double, std::milli>(clock::now() - before).count() - 2);
            continue;
        }
        if (queued == 0) dry++;
        due += std::chrono::milliseconds(10);
        auto before = clock::now();
        o->render(o->buf.data(), kRate / 100);
        slowest = std::max(slowest, std::chrono::duration<double, std::milli>(clock::now() - before).count());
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
