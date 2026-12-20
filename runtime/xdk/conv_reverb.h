#pragma once
// A convolution reverb: a mono send through a recorded stereo impulse response (another console's reverb, captured),
// in place of the I3DL2 model (i3dl2_reverb.h) when a title supplies one (GameInfo::reverb_ir).
//
// Uniformly partitioned overlap-save: blocks of kBlock samples, each partition of the response and each block of input
// in the frequency domain (FFTs of 2 x kBlock), summed over the partitions; the output comes one block late
// (kBlock / 48000 s, 5 ms). The response is scaled to an energy of 1 on each side, so its level is the caller's gain.
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <vector>

namespace xdk {

class ConvReverb {
public:
    static constexpr uint32_t kBlock = 256, kFft = 2 * kBlock, kBins = kBlock + 1;

    // lr: the response, interleaved stereo; frames long
    void Set(const float* lr, uint32_t frames) {
        parts_ = std::max<uint32_t>(1, (frames + kBlock - 1) / kBlock);
        double e[2] = {0, 0};
        for (uint32_t i = 0; i < frames; i++)
            for (int c = 0; c < 2; c++) e[c] += double(lr[i * 2 + c]) * lr[i * 2 + c];
        for (int c = 0; c < 2; c++) {
            const float norm = e[c] > 1e-12 ? float(1.0 / std::sqrt(e[c])) : 0.0f;
            h_[c].assign(size_t(parts_) * kBins, {});
            std::vector<std::complex<float>> buf(kFft);
            for (uint32_t p = 0; p < parts_; p++) {
                std::fill(buf.begin(), buf.end(), std::complex<float>{});
                for (uint32_t k = 0; k < kBlock && p * kBlock + k < frames; k++) buf[k] = lr[(p * kBlock + k) * 2 + c] * norm;
                Fft(buf.data(), false);
                std::copy(buf.begin(), buf.begin() + kBins, h_[c].begin() + size_t(p) * kBins);
            }
        }
        x_.assign(size_t(parts_) * kBins, {});
        prev_.assign(kBlock, 0.0f);
        in_.assign(kBlock, 0.0f);
        out_.assign(kBlock * 2, 0.0f);
        fill_ = 0;
        head_ = 0;
        on_ = frames > 0;
    }

    bool On() const { return on_; }

    // mono send in, added to interleaved stereo out with the gain
    void Process(const float* in, float* out, uint32_t frames, float gain) {
        if (!on_) return;
        for (uint32_t i = 0; i < frames; i++) {
            in_[fill_] = in[i];
            out[i * 2] += out_[fill_ * 2] * gain;
            out[i * 2 + 1] += out_[fill_ * 2 + 1] * gain;
            if (++fill_ == kBlock) {
                Block();
                fill_ = 0;
            }
        }
    }

private:
    void Block() {
        // the input's spectrum: the last two blocks
        std::vector<std::complex<float>>& buf = buf_;
        buf.resize(kFft);
        for (uint32_t k = 0; k < kBlock; k++) buf[k] = prev_[k], buf[kBlock + k] = in_[k];
        std::copy(in_.begin(), in_.end(), prev_.begin());
        Fft(buf.data(), false);
        head_ = (head_ + parts_ - 1) % parts_;
        std::copy(buf.begin(), buf.begin() + kBins, x_.begin() + size_t(head_) * kBins);
        for (int c = 0; c < 2; c++) {
            acc_.assign(kBins, {});
            for (uint32_t p = 0; p < parts_; p++) {
                const std::complex<float>* x = &x_[size_t((head_ + p) % parts_) * kBins];
                const std::complex<float>* h = &h_[c][size_t(p) * kBins];
                for (uint32_t k = 0; k < kBins; k++) acc_[k] += x[k] * h[k];
            }
            for (uint32_t k = 0; k < kBins; k++) buf[k] = acc_[k];
            for (uint32_t k = 1; k < kBlock; k++) buf[kFft - k] = std::conj(acc_[k]);
            Fft(buf.data(), true);
            for (uint32_t k = 0; k < kBlock; k++) {
                float v = buf[kBlock + k].real() / kFft;
                if (std::fabs(v) < 1e-25f) v = 0;
                out_[k * 2 + c] = v;
            }
        }
    }

    static void Fft(std::complex<float>* a, bool inverse) {
        static const std::vector<std::complex<float>> tw = [] {
            std::vector<std::complex<float>> t(kFft / 2);
            for (uint32_t i = 0; i < kFft / 2; i++) t[i] = std::polar(1.0f, -2.0f * 3.14159265358979f * i / kFft);
            return t;
        }();
        for (uint32_t i = 1, j = 0; i < kFft; i++) {
            uint32_t bit = kFft >> 1;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) std::swap(a[i], a[j]);
        }
        for (uint32_t len = 2; len <= kFft; len <<= 1) {
            const uint32_t step = kFft / len;
            for (uint32_t i = 0; i < kFft; i += len)
                for (uint32_t k = 0; k < len / 2; k++) {
                    std::complex<float> w = tw[k * step];
                    if (inverse) w = std::conj(w);
                    const std::complex<float> u = a[i + k], v = a[i + k + len / 2] * w;
                    a[i + k] = u + v;
                    a[i + k + len / 2] = u - v;
                }
        }
    }

    bool on_ = false;
    uint32_t parts_ = 1, fill_ = 0, head_ = 0;
    std::vector<std::complex<float>> h_[2], x_, acc_, buf_;
    std::vector<float> prev_, in_, out_;
};

}  // namespace xdk
