// Ambient pad generator for live use: a sustained root-fifth-octave chord made of slightly
// detuned oscillators, a low-pass filter and a small stereo reverb. A key change crossfades
// from the old voice to the new one; switching on and off fades in and out.
//
// render() runs on the audio thread: it never allocates, locks or waits. The command thread
// only writes the atomics in Controls.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

namespace pad {

constexpr double kPi = 3.14159265358979323846;

enum Texture : int { kWarm = 0, kBright = 1 };

struct Controls {
  std::atomic<bool> enabled{false};
  std::atomic<int> key{0};               // 0 = C ... 11 = B
  std::atomic<int> texture{kWarm};
  std::atomic<float> volume{0.6F};
  std::atomic<float> brightness{0.5F};   // low-pass filter: 0 dark, 1 open
  std::atomic<float> fadeSeconds{2.0F};  // fade in/out and key crossfade
  std::atomic<int> outputChannel{-1};    // same routes as a track
};

class Synth {
 public:
  Synth() {
    for (auto& line : reverb_) line.buffer.assign(maxDelayLength(), 0.0F);
  }

  // Writes `frames` of interleaved stereo pad into `stereo`. Returns false, with the buffer
  // left untouched, when the pad is off and its reverb tail has died out.
  bool render(float* stereo, unsigned frames, unsigned sampleRate, const Controls& controls) {
    if (sampleRate == 0) return false;
    const bool enabled = controls.enabled.load();
    const int key = std::clamp(controls.key.load(), 0, 11);
    const int texture = controls.texture.load() == kBright ? kBright : kWarm;
    updateVoices(enabled, key, texture, sampleRate);
    if (!anyVoiceActive()) {
      if (tailRemaining_ == 0) return false;
    } else {
      tailRemaining_ = sampleRate * 3;
    }

    const float fadeStep = 1.0F / (std::clamp(controls.fadeSeconds.load(), 0.05F, 10.0F) * sampleRate);
    const float volumeTarget = std::clamp(controls.volume.load(), 0.0F, 1.0F);
    const float brightnessTarget = std::clamp(controls.brightness.load(), 0.0F, 1.0F);
    const float smoothing = 1.0F - std::exp(-1.0F / (0.05F * sampleRate));
    const float textureCutoff = texture == kBright ? 1.4F : 0.7F;

    for (unsigned frame = 0; frame < frames; ++frame) {
      if (frame % kControlBlock == 0) {
        brightness_ += (brightnessTarget - brightness_) * 0.03F;
        lfoPhase_ += kControlBlock * 0.07 / sampleRate;
        if (lfoPhase_ >= 1.0) lfoPhase_ -= 1.0;
        const double movement = 1.0 + 0.12 * std::sin(2.0 * kPi * lfoPhase_);
        const double cutoff = 150.0 * std::pow(2.0, brightness_ * 6.5) * textureCutoff * movement;
        setFilter(std::clamp(cutoff, 40.0, 0.45 * sampleRate), sampleRate);
      }
      float left = 0.0F;
      float right = 0.0F;
      for (auto& voice : voices_) {
        if (!voice.active) continue;
        if (voice.position < voice.target) voice.position = std::min(voice.target, voice.position + fadeStep);
        else if (voice.position > voice.target) voice.position = std::max(voice.target, voice.position - fadeStep);
        if (voice.position <= 0.0F && voice.target <= 0.0F) {
          voice.active = false;
          continue;
        }
        // Equal-power curve: two voices crossing keep the same loudness.
        const float gain = static_cast<float>(std::sin(voice.position * kPi * 0.5));
        float voiceLeft = 0.0F;
        float voiceRight = 0.0F;
        for (auto& oscillator : voice.oscillators) {
          if (oscillator.frequency <= 0.0) continue;
          const double increment = oscillator.frequency / sampleRate;
          const float sample = oscillator.sine
            ? static_cast<float>(std::sin(2.0 * kPi * oscillator.phase))
            : sawtooth(oscillator.phase, increment);
          oscillator.phase += increment;
          if (oscillator.phase >= 1.0) oscillator.phase -= 1.0;
          voiceLeft += sample * oscillator.left;
          voiceRight += sample * oscillator.right;
        }
        left += voiceLeft * gain;
        right += voiceRight * gain;
      }
      left = lowPass(left, filter_[0]);
      right = lowPass(right, filter_[1]);
      float wetLeft = 0.0F;
      float wetRight = 0.0F;
      reverb(left, right, wetLeft, wetRight, sampleRate);
      volume_ += (volumeTarget - volume_) * smoothing;
      const float level = volume_ * kOutputLevel;
      stereo[frame * 2] = (left * kDry + wetLeft * kWet) * level;
      stereo[frame * 2 + 1] = (right * kDry + wetRight * kWet) * level;
      if (!anyVoiceActive() && tailRemaining_ > 0) --tailRemaining_;
    }
    if (!anyVoiceActive() && tailRemaining_ == 0) clearReverb();
    return true;
  }

 private:
  static constexpr int kMaxVoices = 4;
  static constexpr unsigned kControlBlock = 32;
  static constexpr unsigned kMaxSampleRate = 192000;
  static constexpr float kOutputLevel = 0.55F;
  static constexpr float kDry = 0.8F;
  static constexpr float kWet = 0.45F;
  static constexpr float kFeedback = 0.82F;
  static constexpr float kDamping = 0.45F;
  // Reverb delay lengths at 48 kHz (60 to 100 ms), scaled for other sample rates.
  static constexpr std::array<unsigned, 4> kDelays{2851, 3389, 4127, 4799};

  struct Oscillator {
    double phase{0.0};
    double frequency{0.0};
    float left{0.0F};
    float right{0.0F};
    bool sine{false};
  };

  struct Voice {
    bool active{false};
    int key{-1};
    int texture{-1};
    float position{0.0F};
    float target{0.0F};
    std::array<Oscillator, 8> oscillators{};
  };

  struct Filter {
    float first1{0.0F};
    float first2{0.0F};
    float second1{0.0F};
    float second2{0.0F};
  };

  struct DelayLine {
    std::vector<float> buffer;
    size_t index{0};
    float damped{0.0F};
  };

  struct Partial {
    double ratio;
    double cents;
    float left;
    float right;
    float level;
    bool sine;
  };

  static size_t maxDelayLength() {
    return static_cast<size_t>(kDelays.back()) * kMaxSampleRate / 48000 + 1;
  }

  static float sawtooth(double phase, double increment) {
    // PolyBLEP: removes the aliasing of a plain sawtooth at its jump.
    double correction = 0.0;
    if (phase < increment) {
      const double t = phase / increment;
      correction = t + t - t * t - 1.0;
    } else if (phase > 1.0 - increment) {
      const double t = (phase - 1.0) / increment;
      correction = t * t + t + t + 1.0;
    }
    return static_cast<float>(2.0 * phase - 1.0 - correction);
  }

  bool anyVoiceActive() const {
    return std::any_of(voices_.begin(), voices_.end(), [](const Voice& voice) { return voice.active; });
  }

  void updateVoices(bool enabled, int key, int texture, unsigned sampleRate) {
    Voice* lead = leadIndex_ >= 0 ? &voices_[leadIndex_] : nullptr;
    if (!enabled) {
      for (auto& voice : voices_) voice.target = 0.0F;
      leadIndex_ = -1;
      return;
    }
    if (lead && lead->active && lead->key == key && lead->texture == texture) {
      lead->target = 1.0F;
      return;
    }
    for (auto& voice : voices_) voice.target = 0.0F;
    // Switched back on, or back to a key still fading out: that voice comes back smoothly.
    for (int index = 0; index < kMaxVoices; ++index) {
      Voice& voice = voices_[index];
      if (voice.active && voice.key == key && voice.texture == texture) {
        voice.target = 1.0F;
        leadIndex_ = index;
        return;
      }
    }
    int slot = -1;
    for (int index = 0; index < kMaxVoices && slot < 0; ++index) {
      if (!voices_[index].active) slot = index;
    }
    if (slot < 0) {
      slot = 0;
      for (int index = 1; index < kMaxVoices; ++index) {
        if (voices_[index].position < voices_[slot].position) slot = index;
      }
    }
    startVoice(voices_[slot], key, texture, sampleRate);
    leadIndex_ = slot;
  }

  void startVoice(Voice& voice, int key, int texture, unsigned) {
    static constexpr std::array<Partial, 8> kWarmPartials{{
      {1.0, -7.0, 0.26F, 0.12F, 1.0F, false}, {1.0, 7.0, 0.12F, 0.26F, 1.0F, false},
      {1.5, -5.0, 0.15F, 0.09F, 1.0F, false}, {1.5, 5.0, 0.09F, 0.15F, 1.0F, false},
      {2.0, -9.0, 0.05F, 0.10F, 1.0F, false}, {2.0, 9.0, 0.10F, 0.05F, 1.0F, false},
      {0.5, 0.0, 0.22F, 0.22F, 1.0F, true}, {1.0, 0.0, 0.14F, 0.14F, 1.0F, true}
    }};
    static constexpr std::array<Partial, 8> kBrightPartials{{
      {1.0, -8.0, 0.22F, 0.11F, 1.0F, false}, {1.0, 8.0, 0.11F, 0.22F, 1.0F, false},
      {1.5, -6.0, 0.15F, 0.08F, 1.0F, false}, {1.5, 6.0, 0.08F, 0.15F, 1.0F, false},
      {2.0, -11.0, 0.08F, 0.14F, 1.0F, false}, {2.0, 11.0, 0.14F, 0.08F, 1.0F, false},
      {4.0, -13.0, 0.06F, 0.03F, 1.0F, false}, {4.0, 13.0, 0.03F, 0.06F, 1.0F, false}
    }};
    const auto& partials = texture == kBright ? kBrightPartials : kWarmPartials;
    const double root = 130.8127826502993 * std::pow(2.0, key / 12.0);  // C3 to B3
    for (size_t index = 0; index < partials.size(); ++index) {
      const Partial& partial = partials[index];
      Oscillator& oscillator = voice.oscillators[index];
      oscillator.frequency = root * partial.ratio * std::pow(2.0, partial.cents / 1200.0);
      oscillator.left = partial.left * partial.level;
      oscillator.right = partial.right * partial.level;
      oscillator.sine = partial.sine;
      // Spread start phases so the detuned pairs do not begin in step (a loud first beat).
      oscillator.phase = std::fmod(0.137 * static_cast<double>(index * 7 + key), 1.0);
    }
    voice.active = true;
    voice.key = key;
    voice.texture = texture;
    voice.position = 0.0F;
    voice.target = 1.0F;
  }

  void setFilter(double cutoff, unsigned sampleRate) {
    // Two cascaded state-variable low-pass stages (24 dB per octave), Butterworth damping.
    const double g = std::tan(kPi * cutoff / sampleRate);
    constexpr double k = 1.4142135623730951;
    a1_ = static_cast<float>(1.0 / (1.0 + g * (g + k)));
    a2_ = static_cast<float>(g * a1_);
    a3_ = static_cast<float>(g * a2_);
  }

  float stage(float input, float& state1, float& state2) const {
    const float v3 = input - state2;
    const float v1 = a1_ * state1 + a2_ * v3;
    const float v2 = state2 + a2_ * state1 + a3_ * v3;
    state1 = 2.0F * v1 - state1;
    state2 = 2.0F * v2 - state2;
    return v2;
  }

  float lowPass(float input, Filter& filter) const {
    return stage(stage(input, filter.first1, filter.first2), filter.second1, filter.second2);
  }

  void reverb(float left, float right, float& wetLeft, float& wetRight, unsigned sampleRate) {
    // Four-line feedback delay network with a Householder mix and damping in the loop.
    std::array<float, 4> taps{};
    std::array<size_t, 4> lengths{};
    for (size_t line = 0; line < reverb_.size(); ++line) {
      lengths[line] = std::clamp<size_t>(static_cast<size_t>(kDelays[line]) * sampleRate / 48000, 1,
        reverb_[line].buffer.size());
      DelayLine& delay = reverb_[line];
      if (delay.index >= lengths[line]) delay.index = 0;
      taps[line] = delay.buffer[delay.index];
    }
    const float half = 0.5F * (taps[0] + taps[1] + taps[2] + taps[3]);
    for (size_t line = 0; line < reverb_.size(); ++line) {
      DelayLine& delay = reverb_[line];
      const float mixed = taps[line] - half;
      delay.damped += (mixed - delay.damped) * (1.0F - kDamping);
      const float input = line % 2 == 0 ? left : right;
      delay.buffer[delay.index] = input + kFeedback * delay.damped;
      delay.index = (delay.index + 1) % lengths[line];
    }
    wetLeft = 0.5F * (taps[0] + taps[2]);
    wetRight = 0.5F * (taps[1] + taps[3]);
  }

  void clearReverb() {
    for (auto& line : reverb_) {
      std::fill(line.buffer.begin(), line.buffer.end(), 0.0F);
      line.damped = 0.0F;
      line.index = 0;
    }
    filter_ = {};
  }

  std::array<Voice, kMaxVoices> voices_{};
  int leadIndex_{-1};
  std::array<Filter, 2> filter_{};
  std::array<DelayLine, 4> reverb_{};
  float a1_{1.0F};
  float a2_{0.0F};
  float a3_{0.0F};
  float brightness_{0.5F};
  float volume_{0.0F};
  double lfoPhase_{0.0};
  unsigned tailRemaining_{0};
};

}  // namespace pad
