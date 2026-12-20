#pragma once
// An I3DL2 reverb, as the console's DSP image runs for a title that sets IDirectSound_SetI3DL2Listener: its input is
// the voices' send to the image's reverb (a mix bin, GameInfo::reverb_send), its output added to the speakers.
//
// The settings are I3DL2's (DSI3DL2LISTENER): Room and RoomHF the level of all of it (mB, RoomHF at HFReference),
// Reflections and Reverb the early and late parts against Room (mB), their delays (s), DecayTime (s) and DecayHFRatio
// for the late part, Diffusion and Density (%). Built here as: the input filtered for RoomHF, a delay line with the
// early reflections tapped from it, then the late part: allpass diffusers into an eight-line feedback delay network
// (Householder mixing), each line losing DecayTime's 60 dB with its own one-pole filter for the high decay. The late
// part's level is measured once for each setting (an impulse through it), so Reverb sets its energy, as I3DL2 says;
// the early and late parts each have an energy of 1 across the two sides before their levels.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace xdk {

struct I3dl2 {
    int32_t room = -10000, room_hf = 0;
    float rolloff = 0, decay = 1.49f, hf_ratio = 0.83f;
    int32_t reflections = -2602;
    float reflections_delay = 0.007f;
    int32_t reverb = 200;
    float reverb_delay = 0.011f, diffusion = 100, density = 100, hf_reference = 5000;
};

class I3dl2Reverb {
public:
    explicit I3dl2Reverb(float rate = 48000) : rate_(rate) {
        pre_.assign(size_t(rate * 0.45f) + 8, 0.0f);
        for (int i = 0; i < kAllpass; i++) ap_[i].buf.assign(size_t(kAllpassMs[i] * rate / 1000) + 1, 0.0f);
        for (int i = 0; i < kLines; i++) line_[i].buf.assign(size_t(kLineMs[i] * rate / 1000) + 2, 0.0f);
    }

    bool On() const { return on_; }

    void Set(const I3dl2& p) {
        p_ = p;
        on_ = p.room > -10000;
        const float w = 2 * 3.14159265f * std::clamp(p.hf_reference, 20.0f, rate_ / 2.2f) / rate_;
        in_a_ = OnePole(Db(std::min(p.room_hf, 0)), w);
        in_gain_ = Db(p.room);
        refl_gain_ = Db(p.reflections);
        late_gain_ = Db(p.reverb);
        refl_at_ = size_t(std::clamp(p.reflections_delay, 0.0f, 0.3f) * rate_);
        late_at_ = refl_at_ + size_t(std::clamp(p.reverb_delay, 0.0f, 0.1f) * rate_);
        const float diff = std::clamp(p.diffusion, 0.0f, 100.0f) / 100;
        ap_g_ = 0.7f * diff;
        // density: the lines' lengths, from half to all of theirs
        const float dens = 0.5f + 0.5f * std::clamp(p.density, 0.0f, 100.0f) / 100;
        const float decay = std::clamp(p.decay, 0.1f, 20.0f), hf = std::clamp(p.hf_ratio, 0.1f, 2.0f);
        for (int i = 0; i < kLines; i++) {
            Line& l = line_[i];
            l.len = std::max<size_t>(8, size_t(kLineMs[i] * dens * rate_ / 1000));
            const float n = float(l.len);
            const float g_dc = std::pow(10.0f, -3.0f * n / (decay * rate_));
            const float g_hf = std::pow(10.0f, -3.0f * n / (decay * hf * rate_));
            l.a = OnePole(std::min(1.0f, g_hf / g_dc), w);
            l.b = g_dc * (1 - l.a);
        }
        // the late part's level: an impulse through it, its energy made 1 (then Reverb's level)
        Clear();
        double energy = 0;
        const size_t probe = size_t(std::min(decay, 4.0f) * rate_);
        for (size_t t = 0; t < probe; t++) {
            float l = 0, r = 0;
            Late(t == 0 ? 1.0f : 0.0f, l, r);
            energy += double(l) * l + double(r) * r;  // both sides: each half, as the reflections
        }
        late_norm_ = energy > 1e-12 ? float(1.0 / std::sqrt(energy)) : 0.0f;
        Clear();
    }

    // mono send in, added to interleaved stereo out
    void Process(const float* in, float* out, uint32_t frames) {
        if (!on_) return;
        const size_t n = pre_.size();
        for (uint32_t i = 0; i < frames; i++) {
            lp_ += (1 - in_a_) * (in[i] * in_gain_ - lp_);
            if (std::fabs(lp_) < 1e-20f) lp_ = 0;  // no denormals
            pre_[pos_] = lp_;
            float l = 0, r = 0;
            for (int k = 0; k < kTaps; k++) {
                const size_t d = refl_at_ + size_t(kTapMs[k] * rate_ / 1000);
                const float s = pre_[(pos_ + n - std::min(d, n - 1)) % n] * kTapGain[k];
                (k & 1 ? r : l) += s;
            }
            float ll = 0, lr = 0;
            Late(pre_[(pos_ + n - std::min(late_at_, n - 1)) % n], ll, lr);
            out[i * 2] += l * refl_gain_ + ll * late_gain_ * late_norm_;
            out[i * 2 + 1] += r * refl_gain_ + lr * late_gain_ * late_norm_;
            pos_ = (pos_ + 1) % n;
        }
    }

private:
    static constexpr int kLines = 8, kAllpass = 4, kTaps = 6;
    static constexpr float kLineMs[kLines] = {29.7f, 37.1f, 41.1f, 43.7f, 53.3f, 59.9f, 67.1f, 73.1f};
    static constexpr float kAllpassMs[kAllpass] = {4.77f, 3.59f, 12.73f, 9.31f};
    // the early reflections: left and right in turn, their energy 1
    static constexpr float kTapMs[kTaps] = {0.0f, 2.3f, 5.1f, 8.6f, 12.9f, 17.7f};
    static constexpr float kTapGain[kTaps] = {0.55f, 0.5f, 0.42f, 0.38f, 0.3f, 0.27f};

    struct Line {
        std::vector<float> buf;
        size_t len = 8, at = 0;
        float a = 0, b = 1, z = 0;
    };
    struct Allpass {
        std::vector<float> buf;
        size_t at = 0;
    };

    static float Db(int32_t mb) { return mb <= -10000 ? 0.0f : std::pow(10.0f, float(mb) / 2000.0f); }
    // a one-pole low pass's pole for gain g (0..1) at w, 1 at 0 Hz
    static float OnePole(float g, float w) {
        if (g >= 0.9999f) return 0;
        g = std::max(g, 0.001f);
        const float c = std::cos(w), g2 = g * g;
        const float qa = 1 - g2, qb = 2 * g2 * c - 2, qc = 1 - g2;
        const float disc = std::max(0.0f, qb * qb - 4 * qa * qc);
        return std::clamp((-qb - std::sqrt(disc)) / (2 * qa), 0.0f, 0.999f);
    }

    void Clear() {
        for (auto& l : line_) std::fill(l.buf.begin(), l.buf.end(), 0.0f), l.z = 0, l.at = 0;
        for (auto& a : ap_) std::fill(a.buf.begin(), a.buf.end(), 0.0f), a.at = 0;
    }

    void Late(float x, float& l, float& r) {
        for (int i = 0; i < kAllpass; i++) {  // diffusion
            Allpass& a = ap_[i];
            const float d = a.buf[a.at];
            const float v = x + ap_g_ * d;
            a.buf[a.at] = v;
            x = d - ap_g_ * v;
            a.at = (a.at + 1) % a.buf.size();
        }
        std::array<float, kLines> o;
        float sum = 0;
        for (int i = 0; i < kLines; i++) {
            Line& ln = line_[i];
            const float d = ln.buf[ln.at];
            ln.z = ln.b * d + ln.a * ln.z;  // the line's loss, more of it high
            if (std::fabs(ln.z) < 1e-20f) ln.z = 0;
            o[i] = ln.z;
            sum += o[i];
        }
        const float h = 2.0f / kLines * sum;
        for (int i = 0; i < kLines; i++) {
            Line& ln = line_[i];
            ln.buf[ln.at] = o[i] - h + (i & 2 ? -x : x);  // Householder mixing, the input into every line
            ln.at = (ln.at + 1) % ln.len;
            (i & 1 ? r : l) += i & 4 ? -o[i] : o[i];
        }
    }

    float rate_;
    I3dl2 p_;
    bool on_ = false;
    float in_a_ = 0, in_gain_ = 0, refl_gain_ = 0, late_gain_ = 0, late_norm_ = 0, ap_g_ = 0, lp_ = 0;
    size_t refl_at_ = 0, late_at_ = 0, pos_ = 0;
    std::vector<float> pre_;
    Allpass ap_[kAllpass];
    Line line_[kLines];
};

}  // namespace xdk
