#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#ifdef _WIN32
#include <windows.h>
#endif

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#include "RtAudio.h"
#include "json.hpp"
#include "pad_synth.h"
#include "signalsmith-stretch/signalsmith-stretch.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;
constexpr unsigned int kSampleRate = 48000;
constexpr unsigned int kChannels = 2;

// Tempo sync is opt-in per song. When it is on, every track of the song shares one ratio,
// and differences under kTempoDeadband are treated as detector error, not as a tempo change.
constexpr double kTempoDeadband = 0.01;
constexpr double kTempoMinConfidence = 0.3;
constexpr double kTempoMinRatio = 0.75;
constexpr double kTempoMaxRatio = 1.5;

// Short gain ramps that remove audible clicks on pause, stop, seek and loop jumps.
constexpr unsigned int kDeclickMilliseconds = 6;
constexpr unsigned int kLoopFadeMilliseconds = 5;
constexpr int kTransportNone = 0;
constexpr int kTransportPause = 1;
constexpr int kTransportStop = 2;
constexpr int kTransportSeek = 3;

// Playback audio is kept as 16-bit PCM scaled to the track's own peak: half the memory and
// cache size of 32-bit float, with the noise floor 96 dB under the loudest sample of the track.
struct PcmAudio {
  std::vector<int16_t> data;
  float scale{0.0F};
  size_t frames() const { return data.size() / kChannels; }
};

struct AudioTrack {
  std::string id;
  std::string name;
  std::string path;
  std::string cacheKey;
  PcmAudio pcm;
  bool pitchEnabled{true};
  double analyzedBpm{0.0};
  double tempoConfidence{0.0};
  bool tempoSynced{false};
  std::vector<float> waveformMinimum;
  std::vector<float> waveformMaximum;
  bool cacheHit{false};
  std::string cacheWarning;
  std::atomic<float> volume{1.0F};
  std::atomic<float> pan{0.0F};
  std::atomic<int> outputChannel{-1};
};

using TrackSet = std::vector<std::shared_ptr<AudioTrack>>;

struct TransitionDeck {
  std::shared_ptr<const TrackSet> tracks;
  std::atomic<uint64_t> position{0};
  uint64_t duration{0};
  float masterVolume{1.0F};
  float setlistVolume{1.0F};
  float clickVolume{0.0F};
  bool clickEnabled{false};
  int clickOutputChannel{-1};
  double clickBpm{120.0};
  int clickBeats{4};
  unsigned int sampleRate{kSampleRate};
  std::atomic<uint64_t> fadeRemaining{0};
};

// Everything that changes when a new song starts. The audio callback applies it at the start
// of a buffer, so the old song never plays at the new song's position (or the other way round).
struct SongSwap {
  std::shared_ptr<const TrackSet> tracks;
  std::shared_ptr<TransitionDeck> outgoing;
  uint64_t startFrame{0};
  uint64_t duration{0};
  float masterVolume{1.0F};
  float setlistVolume{1.0F};
  bool clickEnabled{false};
  float clickVolume{0.6F};
  int clickOutputChannel{-1};
  double clickBpm{120.0};
  int clickBeats{4};
};

constexpr int kDeviceLostExitCode = 3;

struct AudioEngine {
  std::shared_ptr<const TrackSet> tracks{std::make_shared<const TrackSet>()};
  std::vector<std::shared_ptr<const TrackSet>> retiredTrackSets;
  std::shared_ptr<TransitionDeck> transition;
  std::shared_ptr<SongSwap> pendingSwap;
  std::unique_ptr<RtAudio> audio;
  std::string api;
  unsigned int deviceId{0};
  std::atomic<bool> playing{false};
  std::atomic<bool> finished{false};
  std::atomic<uint64_t> position{0};
  std::atomic<uint64_t> duration{0};
  std::atomic<float> masterVolume{1.0F};
  std::atomic<float> setlistVolume{1.0F};
  std::atomic<float> clickVolume{0.0F};
  std::atomic<int> clickOutputChannel{-1};
  std::atomic<double> clickBpm{120.0};
  std::atomic<int> clickBeats{4};
  std::atomic<bool> clickEnabled{false};
  std::atomic<uint64_t> loopStart{0};
  std::atomic<uint64_t> loopEnd{0};
  std::atomic<int> pendingTransport{kTransportNone};
  std::atomic<uint64_t> pendingSeek{0};
  std::atomic<float> rampGain{0.0F};
  // Grows with every buffer: if it stops, the interface is gone or its driver hung.
  std::atomic<uint64_t> callbackCount{0};
  unsigned int outputChannels{2};
  unsigned int sampleRate{kSampleRate};
  unsigned int bufferFrames{512};
  unsigned int requestedSampleRate{0};
  // Ambient pad: independent of the song transport, mixed into every buffer while audible.
  // Test beeps for the setup assistant, on one physical output while nothing plays.
  std::atomic<int> toneChannel{-1};
  std::atomic<uint64_t> toneRemaining{0};
  pad::Controls pad;
  pad::Synth padSynth;
  std::vector<float> padBuffer = std::vector<float>(4096 * kChannels, 0.0F);
};

std::mutex outputMutex;
// Self-tests print only their result.
std::atomic<bool> eventsMuted{false};

void emit(const json& message) {
  if (eventsMuted.load()) return;
  std::lock_guard<std::mutex> lock(outputMutex);
  // Device and file names may carry bytes that are not valid UTF-8: replace them, never fail.
  std::cout << message.dump(-1, ' ', false, json::error_handler_t::replace) << std::endl;
}

RtAudio::Api parseApi(const std::string& value) {
  if (value == "asio") return RtAudio::WINDOWS_ASIO;
  if (value == "wasapi") return RtAudio::WINDOWS_WASAPI;
  if (value == "core") return RtAudio::MACOSX_CORE;
  if (value == "directsound") return RtAudio::WINDOWS_DS;
  throw std::runtime_error("API de audio no reconocida.");
}

std::string apiName(RtAudio::Api api) {
  switch (api) {
    case RtAudio::WINDOWS_ASIO: return "asio";
    case RtAudio::WINDOWS_WASAPI: return "wasapi";
    case RtAudio::MACOSX_CORE: return "core";
    case RtAudio::WINDOWS_DS: return "directsound";
    default: return "unknown";
  }
}

json listDevices(const std::string& apiString) {
  RtAudio::Api api = parseApi(apiString);
  RtAudio audio(api, [](RtAudioErrorType, const std::string&) {});
  json devices = json::array();
  for (const unsigned int deviceId : audio.getDeviceIds()) {
    const RtAudio::DeviceInfo info = audio.getDeviceInfo(deviceId);
    if (info.outputChannels == 0 || info.name.empty()) continue;
    devices.push_back({
      {"id", deviceId},
      {"name", info.name},
      {"api", apiName(api)},
      {"outputChannels", info.outputChannels},
      {"sampleRate", info.preferredSampleRate == 0 ? kSampleRate : info.preferredSampleRate},
      {"sampleRates", info.sampleRates},
      {"isDefault", info.isDefaultOutput}
    });
  }
  return {{"devices", devices}};
}

struct TempoEstimate {
  double bpm{0.0};
  double confidence{0.0};
};

TempoEstimate analyzeTempo(const std::vector<float>& samples, unsigned int sampleRate) {
  constexpr unsigned int envelopeRate = 100;
  const size_t frameCount = samples.size() / kChannels;
  const size_t windowFrames = std::max<size_t>(1, sampleRate / envelopeRate);
  const size_t windowCount = (frameCount + windowFrames - 1) / windowFrames;
  if (windowCount < 200) return {};

  std::vector<double> envelope(windowCount);
  for (size_t window = 0; window < windowCount; ++window) {
    const size_t start = window * windowFrames;
    const size_t end = std::min(frameCount, start + windowFrames);
    double energy = 0.0;
    for (size_t frame = start; frame < end; ++frame) {
      const double left = samples[frame * kChannels];
      const double right = samples[frame * kChannels + 1];
      energy += (left * left + right * right) * 0.5;
    }
    envelope[window] = std::sqrt(energy / std::max<size_t>(1, end - start));
  }

  std::vector<double> onsets(windowCount, 0.0);
  for (size_t index = 1; index < windowCount; ++index) {
    onsets[index] = std::max(0.0, envelope[index] - envelope[index - 1]);
  }

  double bestScore = 0.0;
  size_t bestLag = 0;
  const size_t shortestLag = envelopeRate * 60 / 200;
  const size_t longestLag = envelopeRate * 60 / 55;
  std::vector<double> scores(longestLag + 2, -1.0);
  for (size_t lag = shortestLag; lag <= longestLag && lag < windowCount / 3; ++lag) {
    double cross = 0.0;
    double firstEnergy = 0.0;
    double secondEnergy = 0.0;
    for (size_t index = lag; index < windowCount; ++index) {
      const double first = onsets[index];
      const double second = onsets[index - lag];
      cross += first * second;
      firstEnergy += first * first;
      secondEnergy += second * second;
    }
    const double denominator = std::sqrt(firstEnergy * secondEnergy);
    const double score = denominator > 0.0 ? cross / denominator : 0.0;
    scores[lag] = score;
    if (score > bestScore) {
      bestScore = score;
      bestLag = lag;
    }
  }
  if (bestLag == 0 || bestScore < 0.12) return {0.0, bestScore};

  // Refine the peak between neighbouring lags. Without this the estimate can only take
  // values of 6000 / integer (72 BPM is read as 72.29 or 71.43).
  double refinedLag = static_cast<double>(bestLag);
  if (bestLag > shortestLag && bestLag + 1 < scores.size()
      && scores[bestLag - 1] >= 0.0 && scores[bestLag + 1] >= 0.0) {
    const double before = scores[bestLag - 1];
    const double after = scores[bestLag + 1];
    const double curvature = before - 2.0 * bestScore + after;
    if (curvature < 0.0) {
      refinedLag += std::clamp(0.5 * (before - after) / curvature, -0.5, 0.5);
    }
  }
  return {static_cast<double>(envelopeRate * 60) / refinedLag, bestScore};
}

PcmAudio quantizePcm(const std::vector<float>& samples) {
  PcmAudio pcm;
  float peak = 0.0F;
  for (const float sample : samples) {
    if (std::isfinite(sample)) peak = std::max(peak, std::abs(sample));
  }
  if (peak <= 0.0F) peak = 1.0F;
  pcm.scale = peak / 32767.0F;
  const float toInteger = 32767.0F / peak;
  pcm.data.resize(samples.size());
  // Triangular dither (±1 step) so quiet fades stay smooth. Digital silence stays silent.
  uint32_t seed = 0x9E3779B9U;
  auto random = [&seed] {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return static_cast<float>(seed) / 4294967296.0F;
  };
  for (size_t index = 0; index < samples.size(); ++index) {
    const float sample = samples[index];
    if (sample == 0.0F || !std::isfinite(sample)) {
      pcm.data[index] = 0;
      continue;
    }
    const float dither = random() + random() - 1.0F;
    const float value = std::clamp(sample * toInteger + dither, -32767.0F, 32767.0F);
    // Round half away from zero without a library call: this runs for every sample.
    pcm.data[index] = static_cast<int16_t>(value >= 0.0F ? value + 0.5F : value - 0.5F);
  }
  return pcm;
}

std::vector<float> pcmToFloat(const PcmAudio& pcm) {
  std::vector<float> samples(pcm.data.size());
  for (size_t index = 0; index < pcm.data.size(); ++index) samples[index] = pcm.data[index] * pcm.scale;
  return samples;
}

// Changes key and/or duration of interleaved stereo audio in place.
void processSamples(std::vector<float>& samples, int semitones, double durationRatio, unsigned int sampleRate) {
  if ((semitones == 0 && std::abs(durationRatio - 1.0) < 0.001) || samples.empty()) return;

  const size_t frames = samples.size() / kChannels;
  const size_t outputFrames = std::max<size_t>(1, static_cast<size_t>(std::llround(frames * durationRatio)));
  if (frames > static_cast<size_t>(INT_MAX) || outputFrames > static_cast<size_t>(INT_MAX)) {
    throw std::runtime_error("La pista es demasiado larga para el procesamiento de tiempo y tono.");
  }
  std::vector<std::vector<float>> input(kChannels, std::vector<float>(frames));
  for (size_t frame = 0; frame < frames; ++frame) {
    input[0][frame] = samples[frame * kChannels];
    input[1][frame] = samples[frame * kChannels + 1];
  }
  // Free the interleaved copy while the stretcher runs: several tracks are processed at once.
  std::vector<float>().swap(samples);
  std::vector<std::vector<float>> output(kChannels, std::vector<float>(outputFrames));

  float* inputChannels[kChannels] = {input[0].data(), input[1].data()};
  float* outputChannels[kChannels] = {output[0].data(), output[1].data()};
  signalsmith::stretch::SignalsmithStretch<float> stretcher;
  stretcher.presetDefault(kChannels, static_cast<float>(sampleRate));
  stretcher.setTransposeSemitones(static_cast<float>(semitones));
  // exact() compensates the stretcher's own delay (about 120 ms). With process() a transposed
  // stem played that much behind the click and the protected guide.
  if (!stretcher.exact(inputChannels, static_cast<int>(frames), outputChannels, static_cast<int>(outputFrames))) {
    if (std::abs(durationRatio - 1.0) >= 0.001) {
      throw std::runtime_error("La pista es demasiado corta para sincronizar su tempo sin alterar el tono.");
    }
    // A fraction of a second of audio is too short to transpose: it stays as it is.
    output = std::move(input);
  }

  input.clear();
  samples.resize(outputFrames * kChannels);
  for (size_t frame = 0; frame < outputFrames; ++frame) {
    samples[frame * kChannels] = output[0][frame];
    samples[frame * kChannels + 1] = output[1][frame];
  }
}

size_t countRisingCrossings(const std::vector<float>& samples, size_t startFrame, size_t endFrame) {
  size_t crossings = 0;
  for (size_t frame = startFrame + 1; frame < endFrame && frame * kChannels < samples.size(); ++frame) {
    if (samples[(frame - 1) * kChannels] <= 0.0F && samples[frame * kChannels] > 0.0F) ++crossings;
  }
  return crossings;
}

std::vector<float> makeSine(double frequency, size_t frames) {
  std::vector<float> samples(frames * kChannels);
  for (size_t frame = 0; frame < frames; ++frame) {
    const float sample = static_cast<float>(std::sin(6.283185307179586 * frequency * frame / kSampleRate));
    samples[frame * kChannels] = sample;
    samples[frame * kChannels + 1] = sample;
  }
  return samples;
}

std::vector<float> makePulseTrain(double bpm, double seconds) {
  const size_t frames = static_cast<size_t>(kSampleRate * seconds);
  std::vector<float> samples(frames * kChannels);
  const double beatFrames = kSampleRate * 60.0 / bpm;
  for (size_t frame = 0; frame < frames; ++frame) {
    float sample = static_cast<float>(0.15 * std::sin(6.283185307179586 * 440.0 * frame / kSampleRate));
    const double frameInBeat = std::fmod(static_cast<double>(frame), beatFrames);
    if (frameInBeat < kSampleRate / 20.0) {
      const float envelope = static_cast<float>(std::exp(-20.0 * frameInBeat / kSampleRate));
      sample += envelope * static_cast<float>(std::sin(6.283185307179586 * 900.0 * frame / kSampleRate));
    }
    samples[frame * kChannels] = sample;
    samples[frame * kChannels + 1] = sample;
  }
  return samples;
}

json testPitchShift() {
  constexpr double inputFrequency = 440.0;
  constexpr size_t frames = kSampleRate;
  std::vector<float> samples = makeSine(inputFrequency, frames);
  processSamples(samples, 12, 1.0, kSampleRate);
  constexpr size_t startFrame = 10000;
  constexpr size_t endFrame = 40000;
  const double measuredFrequency = static_cast<double>(countRisingCrossings(samples, startFrame, endFrame))
    * kSampleRate / (endFrame - startFrame);
  return {
    {"passed", std::abs(measuredFrequency - 880.0) < 40.0 && samples.size() == frames * kChannels},
    {"inputHz", inputFrequency},
    {"outputHz", measuredFrequency},
    {"inputFrames", frames},
    {"outputFrames", samples.size() / kChannels}
  };
}

// Short 1 kHz bursts every half second (times spacing), like a click or a drum hit.
std::vector<float> makeHits(size_t frames, double spacing = 1.0) {
  std::vector<float> samples(frames * kChannels, 0.0F);
  constexpr size_t burst = kSampleRate / 100;
  const auto period = static_cast<size_t>(kSampleRate / 2 * spacing);
  for (size_t start = period / 2; start + burst < frames; start += period) {
    for (size_t offset = 0; offset < burst; ++offset) {
      const float value = 0.8F * static_cast<float>(std::sin(6.283185307179586 * 1000.0 * offset / kSampleRate))
        * (1.0F - static_cast<float>(offset) / burst);
      samples[(start + offset) * kChannels] = value;
      samples[(start + offset) * kChannels + 1] = value;
    }
  }
  return samples;
}

// Energy per millisecond, for comparing where the hits fall.
std::vector<double> millisecondEnvelope(const std::vector<float>& samples) {
  constexpr size_t window = kSampleRate / 1000;
  std::vector<double> envelope(samples.size() / kChannels / window, 0.0);
  for (size_t index = 0; index < envelope.size(); ++index) {
    for (size_t frame = index * window; frame < (index + 1) * window; ++frame) {
      envelope[index] += samples[frame * kChannels] * samples[frame * kChannels];
    }
  }
  return envelope;
}

// Lag (ms) at which the processed audio lines up best with the original.
int bestLagMilliseconds(const std::vector<float>& original, const std::vector<float>& processed) {
  const auto first = millisecondEnvelope(original);
  const auto second = millisecondEnvelope(processed);
  int bestLag = 0;
  double bestScore = -1.0;
  for (int lag = -300; lag <= 300; ++lag) {
    double score = 0.0;
    for (size_t index = 0; index < first.size(); ++index) {
      const long long other = static_cast<long long>(index) + lag;
      if (other >= 0 && other < static_cast<long long>(second.size())) score += first[index] * second[other];
    }
    if (score > bestScore) {
      bestScore = score;
      bestLag = lag;
    }
  }
  return bestLag;
}

json testPitchAlignment() {
  // After a key change the hits must stay exactly where they were: a delay puts the
  // transposed stems behind the click and the protected guide.
  const std::vector<float> original = makeHits(kSampleRate * 4);
  json lags = json::array();
  bool aligned = true;
  for (const int semitones : {-5, -2, 2, 7}) {
    std::vector<float> shifted = original;
    processSamples(shifted, semitones, 1.0, kSampleRate);
    const int lag = bestLagMilliseconds(original, shifted);
    lags.push_back(lag);
    aligned = aligned && std::abs(lag) <= 2 && shifted.size() == original.size();
  }
  // With tempo sync the hits move to the new tempo, still without a delay.
  for (const double ratio : {0.9, 1.1}) {
    std::vector<float> stretched = original;
    processSamples(stretched, 2, ratio, kSampleRate);
    const auto expected = makeHits(stretched.size() / kChannels, ratio);
    const int lag = bestLagMilliseconds(expected, stretched);
    lags.push_back(lag);
    aligned = aligned && std::abs(lag) <= 2;
  }
  return {{"passed", aligned}, {"lagMilliseconds", lags}};
}

json testTempoSync() {
  constexpr double sourceBpm = 100.0;
  std::vector<float> samples = makePulseTrain(sourceBpm, 10.0);
  const size_t inputFrames = samples.size() / kChannels;

  const auto estimate = analyzeTempo(samples, kSampleRate);
  const double ratio = estimate.bpm / 120.0;
  processSamples(samples, 0, ratio, kSampleRate);
  const size_t expectedFrames = static_cast<size_t>(std::llround(inputFrames * ratio));
  constexpr size_t measurementStart = kSampleRate / 10;
  constexpr size_t measurementEnd = kSampleRate / 3;
  const double measuredFrequency = static_cast<double>(countRisingCrossings(samples, measurementStart, measurementEnd))
    * kSampleRate / (measurementEnd - measurementStart);
  const bool passed = std::abs(estimate.bpm - sourceBpm) < 1.0
    && estimate.confidence >= 0.12
    && std::abs(measuredFrequency - 440.0) < 40.0
    && samples.size() / kChannels == expectedFrames;
  return {
    {"passed", passed},
    {"expectedBpm", sourceBpm},
    {"detectedBpm", estimate.bpm},
    {"confidence", estimate.confidence},
    {"targetBpm", 120.0},
    {"toneHzAfterStretch", measuredFrequency},
    {"inputFrames", inputFrames},
    {"outputFrames", samples.size() / kChannels}
  };
}

int effectivePitch(int semitones, bool enabled) {
  return enabled ? semitones : 0;
}

struct SongTempo {
  double ratio{1.0};
  double detectedBpm{0.0};
};

// One ratio for the whole song: the median of the confident per-track estimates, folded into
// the target's octave. Applying a separate ratio per track would make the stems drift apart.
// 2 = click track, 1 = drums, 0 = the rest. The tempo read from a guitar or from a spoken guide
// is often wrong, so it only counts when the song has no click and no drums.
int tempoReliability(const std::string& name) {
  std::string lower = name;
  std::transform(lower.begin(), lower.end(), lower.begin(),
    [](unsigned char letter) { return static_cast<char>(std::tolower(letter)); });
  const auto has = [&lower](const char* word) { return lower.find(word) != std::string::npos; };
  if (has("click") || has("claqueta") || has("metron") || has("metr\xC3\xB3n")) return 2;
  if (has("drum") || has("bater") || has("perc") || has("loop")) return 1;
  return 0;
}

SongTempo songTempoRatio(const TrackSet& tracks, double targetBpm, bool tempoSync) {
  SongTempo result;
  if (!tempoSync || !std::isfinite(targetBpm) || targetBpm < 30.0 || targetBpm > 300.0) return result;
  std::vector<double> estimates;
  int best = 0;
  for (const auto& track : tracks) {
    if (!track || !std::isfinite(track->analyzedBpm) || track->analyzedBpm <= 0.0
        || track->tempoConfidence < kTempoMinConfidence) continue;
    double bpm = track->analyzedBpm;
    while (bpm > targetBpm * 1.41) bpm /= 2.0;
    while (bpm < targetBpm * 0.71) bpm *= 2.0;
    const int reliability = tempoReliability(track->name);
    if (reliability < best) continue;
    if (reliability > best) estimates.clear();
    best = reliability;
    estimates.push_back(bpm);
  }
  if (estimates.empty()) return result;
  std::sort(estimates.begin(), estimates.end());
  const size_t middle = estimates.size() / 2;
  result.detectedBpm = estimates.size() % 2 == 1
    ? estimates[middle]
    : (estimates[middle - 1] + estimates[middle]) / 2.0;
  const double ratio = result.detectedBpm / targetBpm;
  if (ratio >= kTempoMinRatio && ratio <= kTempoMaxRatio && std::abs(ratio - 1.0) >= kTempoDeadband) {
    result.ratio = ratio;
  }
  return result;
}

bool needsProcessing(const AudioTrack& track, int semitones, double ratio) {
  return effectivePitch(semitones, track.pitchEnabled) != 0 || std::abs(ratio - 1.0) >= 0.001;
}

// Pitch only reaches tracks with "DSP canción" on; the tempo ratio reaches every track so a
// protected guide stays in time with the music.
void processSongTrack(AudioTrack& track, std::vector<float>& samples, int semitones, double ratio,
                      unsigned int sampleRate) {
  processSamples(samples, effectivePitch(semitones, track.pitchEnabled), ratio, sampleRate);
  track.tempoSynced = std::abs(ratio - 1.0) >= 0.001;
}

int safeRoute(int route, unsigned int outputChannels);

void addRoutedClick(float* output, unsigned int outputChannels, int route, float sample) {
  if (route >= 0) {
    if (static_cast<unsigned int>(route) < outputChannels) {
      output[route] += sample;
    }
  } else if (route <= -2) {
    const unsigned int firstChannel = static_cast<unsigned int>(-route - 2);
    if (firstChannel + 1 < outputChannels) {
      output[firstChannel] += sample;
      output[firstChannel + 1] += sample;
    }
  } else if (outputChannels >= 2) {
    output[0] += sample;
    output[1] += sample;
  }
}

int routedChannelCount(int route) {
  if (route >= 0) return route + 1;
  if (route <= -2) return -route;
  return 2;
}

// A route the current interface cannot play goes to the master instead of silencing the track.
int safeRoute(int route, unsigned int outputChannels) {
  return routedChannelCount(route) > static_cast<int>(outputChannels) ? -1 : route;
}

void mixTrackFrame(float* output, unsigned int outputChannels, const AudioTrack& track,
                   uint64_t frame, float gain) {
  const size_t sourceIndex = static_cast<size_t>(frame) * kChannels;
  if (sourceIndex + 1 >= track.pcm.data.size()) return;
  const float left = track.pcm.data[sourceIndex] * track.pcm.scale;
  const float right = track.pcm.data[sourceIndex + 1] * track.pcm.scale;
  const int route = track.outputChannel.load();
  if (route >= 0) {
    if (static_cast<unsigned int>(route) < outputChannels) {
      output[route] += (left + right) * 0.5F * gain;
    }
  } else if (route <= -2) {
    const unsigned int firstChannel = static_cast<unsigned int>(-route - 2);
    if (firstChannel + 1 < outputChannels) {
      output[firstChannel] += left * gain;
      output[firstChannel + 1] += right * gain;
    }
  } else if (outputChannels >= 2) {
    const float pan = std::clamp(track.pan.load(), -1.0F, 1.0F);
    const float leftGain = pan > 0.0F ? 1.0F - pan : 1.0F;
    const float rightGain = pan < 0.0F ? 1.0F + pan : 1.0F;
    output[0] += left * leftGain * gain;
    output[1] += right * rightGain * gain;
  }
}

float clickSample(uint64_t frame, unsigned int sampleRate, double bpm, int beats, float volume) {
  const double beatFrames = static_cast<double>(sampleRate) * 60.0 / bpm;
  const auto beat = static_cast<uint64_t>(static_cast<double>(frame) / beatFrames);
  const double beatPosition = static_cast<double>(frame) - static_cast<double>(beat) * beatFrames;
  if (beatPosition >= sampleRate * 0.035) return 0.0F;
  const float accent = beat % static_cast<uint64_t>(std::max(1, beats)) == 0 ? 1.0F : 0.65F;
  const float envelope = static_cast<float>(1.0 - beatPosition / (sampleRate * 0.035));
  const double frequency = accent > 0.9F ? 1560.0 : 1040.0;
  return static_cast<float>(std::sin(6.283185307179586 * frequency * beatPosition / sampleRate))
    * envelope * volume * accent * 0.65F;
}

float transitionFadeGain(uint64_t remaining, uint64_t frameOffset, uint64_t total) {
  if (remaining <= frameOffset) return 0.0F;
  return static_cast<float>(remaining - frameOffset) / static_cast<float>(std::max<uint64_t>(1, total));
}

json testPitchProtection() {
  // A protected guide keeps its pitch but still follows the song's shared tempo ratio.
  AudioTrack guide;
  guide.pitchEnabled = false;
  constexpr double inputFrequency = 440.0;
  constexpr size_t frames = kSampleRate;
  std::vector<float> samples = makeSine(inputFrequency, frames);
  constexpr double durationRatio = 0.9;
  processSongTrack(guide, samples, 12, durationRatio, kSampleRate);
  constexpr size_t startFrame = 10000;
  constexpr size_t endFrame = 40000;
  const double measuredFrequency = static_cast<double>(countRisingCrossings(samples, startFrame, endFrame))
    * kSampleRate / (endFrame - startFrame);
  const size_t expectedFrames = static_cast<size_t>(std::llround(frames * durationRatio));
  return {
    {"passed", std::abs(measuredFrequency - inputFrequency) < 20.0
      && samples.size() == expectedFrames * kChannels},
    {"inputHz", inputFrequency},
    {"outputHz", measuredFrequency},
    {"inputFrames", frames},
    {"outputFrames", samples.size() / kChannels},
    {"expectedFrames", expectedFrames}
  };
}

json testClickRouting() {
  std::vector<float> output(6, 0.0F);
  addRoutedClick(output.data(), 6, 4, 0.5F);
  const bool monoPassed = output[4] == 0.5F && output[3] == 0.0F;
  std::fill(output.begin(), output.end(), 0.0F);
  addRoutedClick(output.data(), 6, -4, 0.5F);
  const bool stereoPassed = output[2] == 0.5F && output[3] == 0.5F
    && output[1] == 0.0F;
  std::fill(output.begin(), output.end(), 0.0F);
  addRoutedClick(output.data(), 6, -1, 0.5F);
  const bool masterPassed = output[0] == 0.5F && output[1] == 0.5F
    && routedChannelCount(4) == 5 && routedChannelCount(-4) == 4;
  return {{"passed", monoPassed && stereoPassed && masterPassed}};
}

json testTempoSyncOptIn() {
  // Two stems of the same 72 BPM song, read by the detector as slightly different tempos.
  TrackSet tracks;
  for (const double bpm : {72.29, 71.43}) {
    auto track = std::make_shared<AudioTrack>();
    track->analyzedBpm = bpm;
    track->tempoConfidence = 0.9;
    tracks.push_back(track);
  }
  const SongTempo off = songTempoRatio(tracks, 72.0, false);
  const SongTempo nearTarget = songTempoRatio(tracks, 72.0, true);
  const SongTempo realChange = songTempoRatio(tracks, 60.0, true);
  const auto pulse = analyzeTempo(makePulseTrain(72.0, 30.0), kSampleRate);
  const bool passed = off.ratio == 1.0
    && nearTarget.ratio == 1.0
    && std::abs(realChange.ratio - 71.86 / 60.0) < 0.01
    && std::abs(pulse.bpm - 72.0) < 0.5;
  return {
    {"passed", passed},
    {"ratioWhenOff", off.ratio},
    {"ratioWithinDeadband", nearTarget.ratio},
    {"ratioForRealChange", realChange.ratio},
    {"pulseBpm", pulse.bpm}
  };
}

json testSharedTempoRatio() {
  AudioTrack music;
  AudioTrack guide;
  guide.pitchEnabled = false;
  constexpr size_t frames = kSampleRate;
  std::vector<float> musicSamples = makeSine(440.0, frames);
  std::vector<float> guideSamples = makeSine(440.0, frames);
  constexpr double ratio = 0.9;
  processSongTrack(music, musicSamples, 12, ratio, kSampleRate);
  processSongTrack(guide, guideSamples, 12, ratio, kSampleRate);
  const double musicHz = static_cast<double>(countRisingCrossings(musicSamples, 10000, 40000)) * kSampleRate / 30000.0;
  const double guideHz = static_cast<double>(countRisingCrossings(guideSamples, 10000, 40000)) * kSampleRate / 30000.0;
  const bool passed = musicSamples.size() == guideSamples.size()
    && std::abs(musicHz - 880.0) < 40.0
    && std::abs(guideHz - 440.0) < 20.0
    && music.tempoSynced && guide.tempoSynced;
  return {{"passed", passed}, {"musicHz", musicHz}, {"guideHz", guideHz},
    {"musicFrames", musicSamples.size() / kChannels}, {"guideFrames", guideSamples.size() / kChannels}};
}

json testRouteFallback() {
  const bool passed = safeRoute(5, 2) == -1
    && safeRoute(-4, 2) == -1
    && safeRoute(1, 2) == 1
    && safeRoute(-2, 2) == -2
    && safeRoute(-1, 2) == -1
    && safeRoute(7, 8) == 7;
  return {{"passed", passed}};
}

constexpr size_t kWaveformBins = 1024;
constexpr char kCacheMagic[] = "COMPAS03";

// One file per track with the decoded audio, plus one per key/tempo version that was played.
struct TrackCacheHeader {
  char magic[8]{};
  char key[65]{};
  uint32_t sampleRate{0};
  uint32_t waveformBins{0};
  double analyzedBpm{0.0};
  double tempoConfidence{0.0};
  uint64_t frameCount{0};
  int32_t semitones{0};
  float sampleScale{0.0F};
  double tempoRatio{1.0};
};

struct WaveformPeaks {
  std::vector<float> minimum;
  std::vector<float> maximum;
};

WaveformPeaks makeWaveform(const std::vector<float>& samples) {
  WaveformPeaks peaks{
    std::vector<float>(kWaveformBins, std::numeric_limits<float>::max()),
    std::vector<float>(kWaveformBins, std::numeric_limits<float>::lowest())
  };
  const size_t frameCount = samples.size() / kChannels;
  for (size_t frame = 0; frame < frameCount; ++frame) {
    const size_t bin = std::min(kWaveformBins - 1, frame * kWaveformBins / frameCount);
    const float left = samples[frame * kChannels];
    const float right = samples[frame * kChannels + 1];
    peaks.minimum[bin] = std::min(peaks.minimum[bin], std::min(left, right));
    peaks.maximum[bin] = std::max(peaks.maximum[bin], std::max(left, right));
  }
  float peak = 0.0F;
  for (size_t bin = 0; bin < kWaveformBins; ++bin) {
    if (peaks.minimum[bin] == std::numeric_limits<float>::max()) peaks.minimum[bin] = 0.0F;
    if (peaks.maximum[bin] == std::numeric_limits<float>::lowest()) peaks.maximum[bin] = 0.0F;
    peak = std::max(peak, std::max(std::abs(peaks.minimum[bin]), std::abs(peaks.maximum[bin])));
  }
  if (peak > 0.0F) {
    for (size_t bin = 0; bin < kWaveformBins; ++bin) {
      peaks.minimum[bin] /= peak;
      peaks.maximum[bin] /= peak;
    }
  }
  return peaks;
}

// Which version of a track a cache file holds. The plain decoded audio is {0, 1}.
struct CacheVariant {
  int semitones{0};
  double ratio{1.0};
  bool isBase() const { return semitones == 0 && std::abs(ratio - 1.0) < 0.001; }
  long long ratioCode() const { return isBase() ? 1000000LL : std::llround(ratio * 1000000.0); }
};

std::filesystem::path cacheFilePath(const std::string& cacheDirectory, const std::string& cacheKey,
                                    const CacheVariant& variant) {
  std::string name = cacheKey;
  if (!variant.isBase()) {
    // v2: processed with the delay compensated. Older transposed files are ignored and pruned.
    name += ".p" + std::to_string(variant.semitones) + ".t" + std::to_string(variant.ratioCode()) + ".v2";
  }
  return std::filesystem::u8path(cacheDirectory) / (name + ".cmpcache");
}

enum class CacheRead { kAudio, kAnalysisOnly };

// Reads a cache file into the track. Files from an older version of the app or from another
// sample rate are replaced without a warning; only damaged files produce one.
bool readTrackCache(AudioTrack& track, const std::string& cacheDirectory, const CacheVariant& variant,
                    unsigned int sampleRate, CacheRead mode) {
  if (cacheDirectory.empty() || track.cacheKey.size() != 64) return false;
  const std::filesystem::path cachePath = cacheFilePath(cacheDirectory, track.cacheKey, variant);
  std::error_code fileError;
  if (!std::filesystem::exists(cachePath, fileError)) {
    if (fileError) track.cacheWarning = "No se pudo consultar la caché: " + fileError.message();
    return false;
  }
  std::ifstream input(cachePath, std::ios::binary);
  TrackCacheHeader header{};
  if (!input.read(reinterpret_cast<char*>(&header), sizeof(header))
      || std::string(header.magic, sizeof(header.magic)) != kCacheMagic
      || header.sampleRate != sampleRate) {
    return false;
  }
  header.key[sizeof(header.key) - 1] = '\0';
  if (std::string(header.key) != track.cacheKey
      || header.waveformBins != kWaveformBins
      || header.semitones != variant.semitones
      || (variant.isBase() ? std::abs(header.tempoRatio - 1.0) >= 0.001
                           : std::llround(header.tempoRatio * 1000000.0) != variant.ratioCode())
      || !std::isfinite(header.analyzedBpm) || header.analyzedBpm < 0.0
      || !std::isfinite(header.tempoConfidence) || header.tempoConfidence < 0.0 || header.tempoConfidence > 1.0
      || !std::isfinite(header.sampleScale) || header.sampleScale <= 0.0F
      || header.frameCount == 0
      || header.frameCount > static_cast<uint64_t>(INT_MAX / kChannels)) {
    track.cacheWarning = "La caché de «" + track.name + "» no es válida; se analizará de nuevo.";
    return false;
  }
  track.analyzedBpm = header.analyzedBpm;
  track.tempoConfidence = header.tempoConfidence;
  if (mode == CacheRead::kAnalysisOnly) return true;

  std::vector<float> minimum(header.waveformBins);
  std::vector<float> maximum(header.waveformBins);
  PcmAudio pcm;
  pcm.scale = header.sampleScale;
  pcm.data.resize(static_cast<size_t>(header.frameCount) * kChannels);
  if (!input.read(reinterpret_cast<char*>(minimum.data()), static_cast<std::streamsize>(minimum.size() * sizeof(float)))
      || !input.read(reinterpret_cast<char*>(maximum.data()), static_cast<std::streamsize>(maximum.size() * sizeof(float)))
      || !input.read(reinterpret_cast<char*>(pcm.data.data()),
                     static_cast<std::streamsize>(pcm.data.size() * sizeof(int16_t)))) {
    track.cacheWarning = "La caché de «" + track.name + "» está incompleta; se analizará de nuevo.";
    return false;
  }
  const auto invalidPeak = [](float value) { return !std::isfinite(value) || value < -1.0F || value > 1.0F; };
  if (std::any_of(minimum.begin(), minimum.end(), invalidPeak)
      || std::any_of(maximum.begin(), maximum.end(), invalidPeak)) {
    track.cacheWarning = "La caché de «" + track.name + "» contiene datos inválidos; se analizará de nuevo.";
    return false;
  }
  input.close();
  track.waveformMinimum = std::move(minimum);
  track.waveformMaximum = std::move(maximum);
  track.pcm = std::move(pcm);
  track.cacheHit = true;
  // The app removes the least recently used files when the cache grows past its limit.
  std::filesystem::last_write_time(cachePath, std::filesystem::file_time_type::clock::now(), fileError);
  return true;
}

void writeTrackCache(const AudioTrack& track, const std::string& cacheDirectory, const CacheVariant& variant,
                     unsigned int sampleRate, std::string& warning) {
  if (cacheDirectory.empty() || track.cacheKey.size() != 64 || track.pcm.data.empty()) return;
  const std::filesystem::path cachePath = cacheFilePath(cacheDirectory, track.cacheKey, variant);
  // Unique per thread: a song can use the same file twice.
  std::filesystem::path temporaryPath = cachePath;
  temporaryPath += "." + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())) + ".tmp";
  std::error_code fileError;
  std::filesystem::create_directories(cachePath.parent_path(), fileError);
  if (fileError) {
    warning = "No se pudo crear la caché de análisis: " + fileError.message();
    return;
  }
  TrackCacheHeader header{};
  std::copy(std::begin(kCacheMagic), std::end(kCacheMagic) - 1, header.magic);
  std::copy(track.cacheKey.begin(), track.cacheKey.end(), header.key);
  header.sampleRate = sampleRate;
  header.waveformBins = static_cast<uint32_t>(track.waveformMinimum.size());
  header.analyzedBpm = track.analyzedBpm;
  header.tempoConfidence = track.tempoConfidence;
  header.frameCount = track.pcm.frames();
  header.semitones = variant.semitones;
  header.sampleScale = track.pcm.scale;
  header.tempoRatio = variant.isBase() ? 1.0 : variant.ratio;

  {
    std::ofstream output(temporaryPath, std::ios::binary | std::ios::trunc);
    if (!output
        || !output.write(reinterpret_cast<const char*>(&header), sizeof(header))
        || !output.write(reinterpret_cast<const char*>(track.waveformMinimum.data()),
                         static_cast<std::streamsize>(track.waveformMinimum.size() * sizeof(float)))
        || !output.write(reinterpret_cast<const char*>(track.waveformMaximum.data()),
                         static_cast<std::streamsize>(track.waveformMaximum.size() * sizeof(float)))
        || !output.write(reinterpret_cast<const char*>(track.pcm.data.data()),
                         static_cast<std::streamsize>(track.pcm.data.size() * sizeof(int16_t)))
        || !output.flush()) {
      warning = "No se pudo guardar la caché de «" + track.name + "».";
      output.close();
      std::filesystem::remove(temporaryPath, fileError);
      return;
    }
  }
  std::filesystem::remove(cachePath, fileError);
  fileError.clear();
  std::filesystem::rename(temporaryPath, cachePath, fileError);
  if (fileError) {
    warning = "No se pudo finalizar la caché de «" + track.name + "»: " + fileError.message();
    std::filesystem::remove(temporaryPath, fileError);
  }
}

json testTrackCache() {
  const auto token = std::chrono::steady_clock::now().time_since_epoch().count();
  const std::filesystem::path directory = std::filesystem::temp_directory_path()
    / ("compas-cache-test-" + std::to_string(token));
  const std::vector<float> samples = makeSine(440.0, 2048);
  AudioTrack original;
  original.name = "cache test";
  original.cacheKey = std::string(64, 'a');
  original.analyzedBpm = 120.0;
  original.tempoConfidence = 0.9;
  original.pcm = quantizePcm(samples);
  const auto originalWaveform = makeWaveform(samples);
  original.waveformMinimum = originalWaveform.minimum;
  original.waveformMaximum = originalWaveform.maximum;
  const bool hasBipolarPeaks = std::any_of(original.waveformMinimum.begin(), original.waveformMinimum.end(),
      [](float value) { return value < -0.9F; })
    && std::any_of(original.waveformMaximum.begin(), original.waveformMaximum.end(),
      [](float value) { return value > 0.9F; });
  std::string warning;
  const CacheVariant base{};
  const CacheVariant transposed{2, 1.0};
  writeTrackCache(original, directory.u8string(), base, kSampleRate, warning);
  writeTrackCache(original, directory.u8string(), transposed, kSampleRate, warning);

  const auto reader = [&original] {
    auto track = std::make_unique<AudioTrack>();
    track->name = original.name;
    track->cacheKey = original.cacheKey;
    return track;
  };
  auto restored = reader();
  const bool loaded = readTrackCache(*restored, directory.u8string(), base, kSampleRate, CacheRead::kAudio);
  auto analysis = reader();
  const bool analysisLoaded = readTrackCache(*analysis, directory.u8string(), transposed, kSampleRate,
    CacheRead::kAnalysisOnly);
  auto otherKey = reader();
  const bool otherKeyMissing = !readTrackCache(*otherKey, directory.u8string(), CacheVariant{3, 1.0}, kSampleRate,
    CacheRead::kAudio) && otherKey->cacheWarning.empty();
  auto otherRate = reader();
  const bool otherRateIgnored = !readTrackCache(*otherRate, directory.u8string(), base, 44100, CacheRead::kAudio)
    && otherRate->cacheWarning.empty();

  // 16 bits: within about one step of the original float audio.
  float largestError = 0.0F;
  const std::vector<float> roundTrip = pcmToFloat(restored->pcm);
  for (size_t index = 0; index < samples.size() && index < roundTrip.size(); ++index) {
    largestError = std::max(largestError, std::abs(roundTrip[index] - samples[index]));
  }
  std::error_code fileError;
  const auto fileSize = std::filesystem::file_size(cacheFilePath(directory.u8string(), original.cacheKey, base), fileError);
  const bool passed = warning.empty() && loaded && restored->cacheHit
    && hasBipolarPeaks
    && restored->pcm.data == original.pcm.data
    && restored->pcm.scale == original.pcm.scale
    && restored->waveformMinimum == original.waveformMinimum
    && restored->waveformMaximum == original.waveformMaximum
    && restored->analyzedBpm == original.analyzedBpm
    && analysisLoaded && analysis->pcm.data.empty() && !analysis->cacheHit && analysis->analyzedBpm == 120.0
    && otherKeyMissing && otherRateIgnored
    && roundTrip.size() == samples.size() && largestError < 2.0F / 32767.0F
    && fileSize < samples.size() * sizeof(float) / 2 + 16384;
  std::filesystem::remove_all(directory, fileError);
  return {{"passed", passed}, {"cacheHit", loaded}, {"waveformBins", restored->waveformMinimum.size()},
    {"largestError", largestError}, {"fileBytes", fileSize}, {"floatBytes", samples.size() * sizeof(float)}};
}

json testTransitionFade() {
  constexpr uint64_t fadeFrames = 100;
  const bool passed = transitionFadeGain(fadeFrames, 0, fadeFrames) == 1.0F
    && std::abs(transitionFadeGain(fadeFrames, fadeFrames / 2, fadeFrames) - 0.5F) < 0.001F
    && transitionFadeGain(fadeFrames, fadeFrames, fadeFrames) == 0.0F
    && transitionFadeGain(fadeFrames, fadeFrames + 1, fadeFrames) == 0.0F;
  return {{"passed", passed}, {"fadeFrames", fadeFrames}};
}

std::vector<float> decodeAudioFile(const std::string& path, const std::string& name, unsigned int targetRate) {
  ma_decoder_config config = ma_decoder_config_init(ma_format_f32, kChannels, targetRate);
  ma_decoder decoder{};
#ifdef _WIN32
  const std::filesystem::path audioPath = std::filesystem::u8path(path);
  ma_result result = ma_decoder_init_file_w(audioPath.c_str(), &config, &decoder);
#else
  ma_result result = ma_decoder_init_file(path.c_str(), &config, &decoder);
#endif
  if (result != MA_SUCCESS) {
    throw std::runtime_error("No se pudo decodificar «" + name + "» (" + ma_result_description(result) + ").");
  }

  ma_uint64 frameCount = 0;
  result = ma_decoder_get_length_in_pcm_frames(&decoder, &frameCount);
  if (result != MA_SUCCESS || frameCount == 0 || frameCount > static_cast<ma_uint64>(INT_MAX / kChannels)) {
    ma_decoder_uninit(&decoder);
    throw std::runtime_error("La duración de «" + name + "» no es válida.");
  }

  std::vector<float> samples(static_cast<size_t>(frameCount) * kChannels);
  ma_uint64 framesRead = 0;
  result = ma_decoder_read_pcm_frames(&decoder, samples.data(), frameCount, &framesRead);
  ma_decoder_uninit(&decoder);
  if (result != MA_SUCCESS || framesRead == 0) {
    throw std::runtime_error("No se pudo leer el audio de «" + name + "».");
  }
  samples.resize(static_cast<size_t>(framesRead) * kChannels);
  return samples;
}

std::shared_ptr<AudioTrack> makeTrack(const json& request) {
  auto track = std::make_shared<AudioTrack>();
  track->path = request.at("path").get<std::string>();
  track->name = request.value("name", track->path);
  track->id = request.value("id", std::string{});
  track->cacheKey = request.value("cacheKey", std::string{});
  track->volume.store(request.value("volume", 1.0F));
  track->pan.store(request.value("pan", 0.0F));
  track->outputChannel.store(request.value("outputChannel", -1));
  track->pitchEnabled = request.value("pitchEnabled", true);
  return track;
}

// Decodes a track from its file, analyzes it and stores the decoded audio in the cache.
// Returns the float audio for any key or tempo change that still has to be applied.
std::vector<float> decodeAndAnalyze(AudioTrack& track, unsigned int sampleRate, const std::string& cacheDirectory) {
  std::vector<float> samples = decodeAudioFile(track.path, track.name, sampleRate);
  const auto estimate = analyzeTempo(samples, sampleRate);
  track.analyzedBpm = estimate.bpm;
  track.tempoConfidence = estimate.confidence;
  auto waveform = makeWaveform(samples);
  track.waveformMinimum = std::move(waveform.minimum);
  track.waveformMaximum = std::move(waveform.maximum);
  track.pcm = quantizePcm(samples);
  track.cacheHit = false;
  writeTrackCache(track, cacheDirectory, CacheVariant{}, sampleRate, track.cacheWarning);
  return samples;
}

// The decoded audio of a track as float, from the cache when it is there.
std::vector<float> loadDecodedSamples(AudioTrack& track, unsigned int sampleRate, const std::string& cacheDirectory) {
  if (readTrackCache(track, cacheDirectory, CacheVariant{}, sampleRate, CacheRead::kAudio)) {
    std::vector<float> samples = pcmToFloat(track.pcm);
    track.pcm = PcmAudio{};
    track.cacheHit = false;
    return samples;
  }
  return decodeAndAnalyze(track, sampleRate, cacheDirectory);
}

// A song decoded and processed for one key and sample rate, ready to start instantly.
struct PreparedSong {
  std::string songId;
  std::string key;
  unsigned int sampleRate{kSampleRate};
  std::shared_ptr<TrackSet> tracks{std::make_shared<TrackSet>()};
  uint64_t duration{0};
  size_t cachedTracks{0};
  double tempoRatio{1.0};
  double detectedBpm{0.0};
  json waveforms = json::array();
  json analysis = json::array();
};

std::string processingKey(const json& request, unsigned int sampleRate) {
  const bool tempoSync = request.value("tempoSync", false);
  json key = {
    {"sampleRate", sampleRate},
    {"semitones", request.value("pitchSemitones", 0)},
    {"tempoSync", tempoSync},
    {"targetBpm", tempoSync ? request.value("targetBpm", 120.0) : 0.0},
    {"tracks", json::array()}
  };
  if (request.contains("tracks") && request.at("tracks").is_array()) {
    for (const auto& track : request.at("tracks")) {
      key["tracks"].push_back(json::array({
        track.value("id", std::string{}),
        track.value("path", std::string{}),
        track.value("cacheKey", std::string{}),
        track.value("pitchEnabled", true)
      }));
    }
  }
  return key.dump();
}

// Loading runs below normal priority so it never competes with the audio or the interface.
void lowerThreadPriority() {
#ifdef _WIN32
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__APPLE__)
  pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
}

void parallelFor(size_t count, const std::function<void(size_t)>& task, const std::function<bool()>& cancelled,
                 unsigned int maxWorkers) {
  if (count == 0) return;
  const unsigned int hardware = std::max(1U, std::thread::hardware_concurrency());
  const unsigned int limit = std::max(1U, maxWorkers);
  const size_t workerCount = std::min<size_t>(count, std::clamp(hardware > 2 ? hardware - 1 : 1U, 1U, limit));
  std::atomic<size_t> next{0};
  std::exception_ptr failure;
  std::mutex failureMutex;
  auto worker = [&] {
    while (!cancelled()) {
      {
        std::lock_guard<std::mutex> lock(failureMutex);
        if (failure) return;
      }
      const size_t index = next.fetch_add(1);
      if (index >= count) return;
      try {
        task(index);
      } catch (...) {
        std::lock_guard<std::mutex> lock(failureMutex);
        if (!failure) failure = std::current_exception();
        return;
      }
    }
  };
  std::vector<std::thread> threads;
  for (size_t index = 1; index < workerCount; ++index) {
    threads.emplace_back([&worker] {
      lowerThreadPriority();
      worker();
    });
  }
  worker();
  for (auto& thread : threads) thread.join();
  if (failure) std::rethrow_exception(failure);
}

std::shared_ptr<PreparedSong> prepareSong(const json& request, unsigned int sampleRate,
                                          const std::function<bool()>& cancelled, unsigned int maxWorkers) {
  auto song = std::make_shared<PreparedSong>();
  song->songId = request.value("songId", std::string{});
  song->sampleRate = sampleRate;
  song->key = processingKey(request, sampleRate);
  const auto& trackRequests = request.at("tracks");
  if (!trackRequests.is_array()) throw std::runtime_error("La lista de pistas no es válida.");
  const std::string cacheDirectory = request.value("cacheDirectory", std::string{});
  const int semitones = request.value("pitchSemitones", 0);
  const double targetBpm = request.value("targetBpm", 120.0);
  const bool tempoSync = request.value("tempoSync", false);
  const size_t count = trackRequests.size();
  auto tracks = std::make_shared<TrackSet>(count);
  // Float audio of freshly decoded tracks that may still need a key or tempo change.
  std::vector<std::vector<float>> decoded(count);
  const auto reportWarning = [&song](AudioTrack& track) {
    if (track.cacheWarning.empty()) return;
    emit({{"event", "cache-warning"}, {"songId", song->songId}, {"message", track.cacheWarning}});
    track.cacheWarning.clear();
  };

  // 1. The analysis of every track, which the song's tempo ratio needs. Tracks that will play
  //    unchanged are loaded completely here; the rest only read their analysis.
  std::atomic<size_t> analyzed{0};
  parallelFor(count, [&](size_t index) {
    auto track = makeTrack(trackRequests[index]);
    const bool mayChange = tempoSync || effectivePitch(semitones, track->pitchEnabled) != 0;
    const CacheRead mode = mayChange ? CacheRead::kAnalysisOnly : CacheRead::kAudio;
    if (!readTrackCache(*track, cacheDirectory, CacheVariant{}, sampleRate, mode)) {
      std::vector<float> samples = decodeAndAnalyze(*track, sampleRate, cacheDirectory);
      if (mayChange) {
        decoded[index] = std::move(samples);
        track->pcm = PcmAudio{};
      }
    }
    reportWarning(*track);
    const std::string name = track->name;
    (*tracks)[index] = std::move(track);
    emit({{"event", "preparing"}, {"songId", song->songId}, {"stage", "decode"}, {"track", name},
      {"done", analyzed.fetch_add(1) + 1}, {"total", count}});
  }, cancelled, maxWorkers);
  if (cancelled()) return nullptr;

  // 2. The version that plays: from the cache, or processed once and stored for next time.
  const SongTempo tempo = songTempoRatio(*tracks, targetBpm, tempoSync);
  std::vector<size_t> pending;
  for (size_t index = 0; index < count; ++index) {
    if ((*tracks)[index]->pcm.data.empty()) pending.push_back(index);
  }
  std::atomic<size_t> finished{0};
  parallelFor(pending.size(), [&](size_t item) {
    const size_t index = pending[item];
    AudioTrack& track = *(*tracks)[index];
    const CacheVariant variant{effectivePitch(semitones, track.pitchEnabled), tempo.ratio};
    track.tempoSynced = std::abs(tempo.ratio - 1.0) >= 0.001;
    std::string stage = "cache";
    if (variant.isBase() && !decoded[index].empty()) {
      stage = "decode";
      track.pcm = quantizePcm(decoded[index]);
    } else if (!readTrackCache(track, cacheDirectory, variant, sampleRate, CacheRead::kAudio)) {
      stage = variant.isBase() ? "decode" : "pitch";
      std::vector<float> samples = std::move(decoded[index]);
      if (samples.empty()) samples = loadDecodedSamples(track, sampleRate, cacheDirectory);
      if (!variant.isBase()) {
        processSongTrack(track, samples, semitones, tempo.ratio, sampleRate);
        auto waveform = makeWaveform(samples);
        track.waveformMinimum = std::move(waveform.minimum);
        track.waveformMaximum = std::move(waveform.maximum);
        track.cacheHit = false;
      }
      track.pcm = quantizePcm(samples);
      if (!variant.isBase()) writeTrackCache(track, cacheDirectory, variant, sampleRate, track.cacheWarning);
    }
    std::vector<float>().swap(decoded[index]);
    reportWarning(track);
    emit({{"event", "preparing"}, {"songId", song->songId}, {"stage", stage}, {"track", track.name},
      {"done", finished.fetch_add(1) + 1}, {"total", pending.size()}});
  }, cancelled, maxWorkers);
  if (cancelled()) return nullptr;

  song->tempoRatio = tempo.ratio;
  song->detectedBpm = tempo.detectedBpm;
  for (const auto& track : *tracks) {
    if (track->cacheHit) ++song->cachedTracks;
    song->duration = std::max<uint64_t>(song->duration, track->pcm.frames());
    song->waveforms.push_back({{"id", track->id}, {"name", track->name},
      {"minimum", track->waveformMinimum}, {"maximum", track->waveformMaximum}});
    song->analysis.push_back({
      {"id", track->id},
      {"bpm", track->analyzedBpm},
      {"confidence", track->tempoConfidence},
      {"synced", track->tempoSynced}
    });
  }
  song->tracks = std::move(tracks);
  return song;
}

void writeTestWav(const std::filesystem::path& path, const std::vector<float>& samples) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  const auto write32 = [&output](uint32_t value) { output.write(reinterpret_cast<const char*>(&value), 4); };
  const auto write16 = [&output](uint16_t value) { output.write(reinterpret_cast<const char*>(&value), 2); };
  const auto dataBytes = static_cast<uint32_t>(samples.size() * sizeof(int16_t));
  output.write("RIFF", 4);
  write32(36 + dataBytes);
  output.write("WAVEfmt ", 8);
  write32(16);
  write16(1);
  write16(kChannels);
  write32(kSampleRate);
  write32(kSampleRate * kChannels * 2);
  write16(kChannels * 2);
  write16(16);
  output.write("data", 4);
  write32(dataBytes);
  for (const float sample : samples) {
    const auto value = static_cast<int16_t>(std::clamp(std::lround(sample * 32767.0F), -32767L, 32767L));
    output.write(reinterpret_cast<const char*>(&value), sizeof(value));
  }
}

double measuredHz(const PcmAudio& pcm) {
  const std::vector<float> samples = pcmToFloat(pcm);
  return static_cast<double>(countRisingCrossings(samples, 10000, 40000)) * kSampleRate / 30000.0;
}

json testTransposedCache() {
  // A song played in another key is processed once; the next time it comes from the cache.
  // The guide (no key change) reuses the decoded audio and gets no transposed copy.
  eventsMuted.store(true);
  const auto token = std::chrono::steady_clock::now().time_since_epoch().count();
  const std::filesystem::path directory = std::filesystem::temp_directory_path()
    / ("compas-transpose-test-" + std::to_string(token));
  std::filesystem::create_directories(directory);
  writeTestWav(directory / "music.wav", makeSine(440.0, kSampleRate * 2));
  writeTestWav(directory / "guide.wav", makeSine(220.0, kSampleRate * 2));
  const std::string musicKey(64, 'b');
  const std::string guideKey(64, 'c');
  const json request = {
    {"songId", "test"}, {"cacheDirectory", directory.u8string()}, {"pitchSemitones", 2},
    {"tempoSync", false}, {"targetBpm", 120.0},
    {"tracks", json::array({
      {{"id", "m"}, {"name", "music"}, {"path", (directory / "music.wav").u8string()},
        {"cacheKey", musicKey}, {"pitchEnabled", true}},
      {{"id", "g"}, {"name", "guide"}, {"path", (directory / "guide.wav").u8string()},
        {"cacheKey", guideKey}, {"pitchEnabled", false}}
    })}
  };
  const auto never = [] { return false; };
  const auto firstStart = std::chrono::steady_clock::now();
  const auto first = prepareSong(request, kSampleRate, never, 2);
  const auto secondStart = std::chrono::steady_clock::now();
  const auto second = prepareSong(request, kSampleRate, never, 2);
  const auto secondEnd = std::chrono::steady_clock::now();
  const auto milliseconds = [](auto from, auto to) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
  };
  const double musicHz = measuredHz((*second->tracks)[0]->pcm);
  const double guideHz = measuredHz((*second->tracks)[1]->pcm);
  const bool transposedFile = std::filesystem::exists(cacheFilePath(directory.u8string(), musicKey, CacheVariant{2, 1.0}));
  const bool guideTransposedFile = std::filesystem::exists(cacheFilePath(directory.u8string(), guideKey, CacheVariant{2, 1.0}));
  const bool samePlayback = (*first->tracks)[0]->pcm.data == (*second->tracks)[0]->pcm.data
    && (*first->tracks)[1]->pcm.data == (*second->tracks)[1]->pcm.data;
  const bool passed = first->cachedTracks == 0 && second->cachedTracks == 2
    && samePlayback && transposedFile && !guideTransposedFile
    && std::abs(musicHz - 493.88) < 25.0 && std::abs(guideHz - 220.0) < 15.0
    && first->duration == second->duration && second->duration == kSampleRate * 2;
  std::error_code fileError;
  std::filesystem::remove_all(directory, fileError);
  eventsMuted.store(false);
  return {{"passed", passed}, {"firstCached", first->cachedTracks}, {"secondCached", second->cachedTracks},
    {"musicHz", musicHz}, {"guideHz", guideHz}, {"firstMs", milliseconds(firstStart, secondStart)},
    {"secondMs", milliseconds(secondStart, secondEnd)}};
}

void applyPendingSwap(AudioEngine& engine) {
  auto swap = std::atomic_exchange(&engine.pendingSwap, std::shared_ptr<SongSwap>{});
  if (!swap) return;
  const auto current = std::atomic_load(&engine.tracks);
  if (swap->outgoing && engine.playing.load() && engine.rampGain.load() > 0.0F) {
    swap->outgoing->tracks = current;
    swap->outgoing->position.store(engine.position.load());
    swap->outgoing->duration = engine.duration.load();
    std::atomic_store(&engine.transition, swap->outgoing);
  } else {
    std::atomic_store(&engine.transition, std::shared_ptr<TransitionDeck>{});
  }
  std::atomic_store(&engine.tracks, swap->tracks);
  engine.position.store(swap->startFrame);
  engine.duration.store(swap->duration);
  engine.masterVolume.store(swap->masterVolume);
  engine.setlistVolume.store(swap->setlistVolume);
  engine.clickEnabled.store(swap->clickEnabled);
  engine.clickVolume.store(swap->clickVolume);
  engine.clickOutputChannel.store(swap->clickOutputChannel);
  engine.clickBpm.store(swap->clickBpm);
  engine.clickBeats.store(swap->clickBeats);
  engine.loopStart.store(0);
  engine.loopEnd.store(0);
}

// Adds the pad to the output on its own route (master, mono or stereo pair), like a track.
void mixPad(AudioEngine& engine, float* output, unsigned int frames, unsigned int channels) {
  const unsigned int chunk = static_cast<unsigned int>(engine.padBuffer.size() / kChannels);
  const int route = safeRoute(engine.pad.outputChannel.load(), channels);
  for (unsigned int done = 0; done < frames;) {
    const unsigned int count = std::min(chunk, frames - done);
    if (!engine.padSynth.render(engine.padBuffer.data(), count, engine.sampleRate, engine.pad)) return;
    for (unsigned int frame = 0; frame < count; ++frame) {
      float* out = output + static_cast<size_t>(done + frame) * channels;
      const float left = engine.padBuffer[frame * kChannels];
      const float right = engine.padBuffer[frame * kChannels + 1];
      if (route >= 0) {
        out[route] += (left + right) * 0.5F;
      } else if (route <= -2) {
        const unsigned int first = static_cast<unsigned int>(-route - 2);
        out[first] += left;
        out[first + 1] += right;
      } else if (channels >= 2) {
        out[0] += left;
        out[1] += right;
      }
    }
    done += count;
  }
}

// Three short beeps at a safe level (about -18 dBFS).
void mixTone(AudioEngine& engine, float* output, unsigned int frames, unsigned int channels) {
  const uint64_t remaining = engine.toneRemaining.load();
  const int channel = engine.toneChannel.load();
  if (remaining == 0 || channel < 0 || static_cast<unsigned int>(channel) >= channels) return;
  const uint64_t beep = engine.sampleRate * 2 / 5;
  const uint64_t audible = beep / 2;
  const uint64_t fade = std::max<uint64_t>(1, engine.sampleRate / 100);
  const uint64_t count = std::min<uint64_t>(remaining, frames);
  for (uint64_t frame = 0; frame < count; ++frame) {
    const uint64_t position = (beep * 3 - (remaining - frame)) % beep;
    if (position >= audible) continue;
    const float envelope = std::min(1.0F, static_cast<float>(std::min(position, audible - position)) / static_cast<float>(fade));
    output[frame * channels + static_cast<size_t>(channel)] += 0.125F * envelope
      * static_cast<float>(std::sin(6.283185307179586 * 660.0 * static_cast<double>(position) / engine.sampleRate));
  }
  engine.toneRemaining.store(remaining - count);
}

int audioCallback(void* outputBuffer, void*, unsigned int frames,
                  double, RtAudioStreamStatus, void* userData) {
  auto* engine = static_cast<AudioEngine*>(userData);
  auto* output = static_cast<float*>(outputBuffer);
  const unsigned int channels = engine->outputChannels;
  engine->callbackCount.fetch_add(1, std::memory_order_relaxed);
  std::fill(output, output + static_cast<size_t>(frames) * channels, 0.0F);
  applyPendingSwap(*engine);
  if (!engine->playing.load()) {
    engine->rampGain.store(0.0F);
    mixTone(*engine, output, frames, channels);
    mixPad(*engine, output, frames, channels);
    return 0;
  }

  const auto tracks = std::atomic_load(&engine->tracks);
  const auto transition = std::atomic_load(&engine->transition);
  const uint64_t endFrame = engine->duration.load();
  const float master = engine->masterVolume.load();
  const float setlistMaster = engine->setlistVolume.load();
  const bool clickEnabled = engine->clickEnabled.load();
  const float clickVolume = engine->clickVolume.load();
  const int clickRoute = engine->clickOutputChannel.load();
  const double clickBpm = engine->clickBpm.load();
  const int clickBeats = engine->clickBeats.load();
  const unsigned int sampleRate = engine->sampleRate;
  const uint64_t loopStart = engine->loopStart.load();
  const uint64_t loopEnd = engine->loopEnd.load();
  const bool looping = loopEnd > loopStart + 4;
  const uint64_t loopFade = looping
    ? std::max<uint64_t>(1, std::min<uint64_t>(sampleRate * kLoopFadeMilliseconds / 1000, (loopEnd - loopStart) / 4))
    : 0;
  const float rampStep = 1.0F / static_cast<float>(std::max(1U, sampleRate * kDeclickMilliseconds / 1000));
  float ramp = engine->rampGain.load();
  uint64_t position = engine->position.load();
  int halt = kTransportNone;
  bool reachedEnd = false;

  for (unsigned int frame = 0; frame < frames; ++frame) {
    if (engine->pendingTransport.load() != kTransportNone) {
      ramp -= rampStep;
      if (ramp <= 0.0F) {
        ramp = 0.0F;
        const int action = engine->pendingTransport.exchange(kTransportNone);
        if (action == kTransportSeek) {
          position = std::min(engine->pendingSeek.load(), endFrame);
        } else if (action == kTransportPause || action == kTransportStop) {
          halt = action;
          break;
        }
      }
    } else if (ramp < 1.0F) {
      ramp = std::min(1.0F, ramp + rampStep);
    }
    if (position >= endFrame) {
      reachedEnd = true;
      break;
    }

    float* out = output + static_cast<size_t>(frame) * channels;
    // Inside the last few milliseconds of a loop, blend in the audio that leads into the
    // loop start so the jump back is continuous.
    float headWeight = 0.0F;
    uint64_t headFrame = 0;
    if (looping && position < loopEnd && loopEnd - position <= loopFade) {
      const uint64_t remaining = loopEnd - position;
      if (loopStart >= remaining) {
        headFrame = loopStart - remaining;
        headWeight = 1.0F - static_cast<float>(remaining) / static_cast<float>(loopFade);
      }
    }
    const float tailWeight = 1.0F - headWeight;
    for (const auto& track : *tracks) {
      const float gain = track->volume.load() * master;
      mixTrackFrame(out, channels, *track, position, gain * tailWeight);
      if (headWeight > 0.0F) mixTrackFrame(out, channels, *track, headFrame, gain * headWeight);
    }
    if (clickEnabled) {
      float click = clickSample(position, sampleRate, clickBpm, clickBeats, clickVolume) * tailWeight;
      if (headWeight > 0.0F) click += clickSample(headFrame, sampleRate, clickBpm, clickBeats, clickVolume) * headWeight;
      addRoutedClick(out, channels, clickRoute, click);
    }
    const float outputGain = setlistMaster * ramp;
    for (unsigned int channel = 0; channel < channels; ++channel) out[channel] *= outputGain;

    if (transition) {
      const uint64_t remaining = transition->fadeRemaining.load();
      const uint64_t transitionFrame = transition->position.load() + frame;
      if (remaining > frame && transitionFrame < transition->duration) {
        const uint64_t fadeTotal = static_cast<uint64_t>(transition->sampleRate) * 35 / 100;
        const float fade = transitionFadeGain(remaining, frame, fadeTotal) * ramp;
        for (const auto& track : *transition->tracks) {
          mixTrackFrame(out, channels, *track, transitionFrame,
            track->volume.load() * transition->masterVolume * fade * transition->setlistVolume);
        }
        if (transition->clickEnabled) {
          const float click = clickSample(transitionFrame, transition->sampleRate, transition->clickBpm,
            transition->clickBeats, transition->clickVolume) * fade * transition->setlistVolume;
          addRoutedClick(out, channels, transition->clickOutputChannel, click);
        }
      }
    }

    if (looping && position + 1 == loopEnd) {
      position = loopStart;
    } else {
      ++position;
    }
  }
  engine->rampGain.store(ramp);
  if (transition) {
    const uint64_t remaining = transition->fadeRemaining.load();
    const uint64_t consumed = std::min<uint64_t>(remaining, frames);
    transition->position.store(std::min(transition->position.load() + frames, transition->duration));
    transition->fadeRemaining.store(remaining - consumed);
    if (remaining <= frames) std::atomic_store(&engine->transition, std::shared_ptr<TransitionDeck>{});
  }
  if (halt != kTransportNone) {
    engine->playing.store(false);
    engine->position.store(halt == kTransportStop ? 0 : position);
  } else {
    engine->position.store(position);
    if (reachedEnd) {
      engine->playing.store(false);
      engine->finished.store(true);
    }
  }
  mixPad(*engine, output, frames, channels);
  return 0;
}

std::shared_ptr<TrackSet> constantTracks(float value, size_t frames) {
  auto track = std::make_shared<AudioTrack>();
  track->pcm = quantizePcm(std::vector<float>(frames * kChannels, value));
  return std::make_shared<TrackSet>(TrackSet{track});
}

json testDualDeckCrossfade() {
  AudioEngine engine;
  engine.outputChannels = 2;
  engine.sampleRate = 1000;
  engine.duration.store(1000);
  engine.playing.store(true);
  engine.rampGain.store(1.0F);
  std::atomic_store(&engine.tracks, std::shared_ptr<const TrackSet>(constantTracks(0.2F, 1000)));
  auto outgoing = std::make_shared<TransitionDeck>();
  outgoing->tracks = constantTracks(0.8F, 1000);
  outgoing->duration = 1000;
  outgoing->sampleRate = 1000;
  outgoing->fadeRemaining.store(350);
  std::atomic_store(&engine.transition, outgoing);
  std::vector<float> output(100 * kChannels, 0.0F);
  audioCallback(output.data(), nullptr, 100, 0.0, RTAUDIO_INPUT_OVERFLOW, &engine);
  const float firstFrame = output[0];
  const float lastFrame = output[(99 * kChannels)];
  return {{"passed", std::abs(firstFrame - 1.0F) < 0.001F
      && lastFrame < firstFrame && lastFrame > 0.2F},
    {"firstFrame", firstFrame}, {"lastFrame", lastFrame}};
}

json testSongSwap() {
  // Starting a new song while another plays: both change together at a buffer boundary.
  AudioEngine engine;
  engine.outputChannels = 2;
  engine.sampleRate = 1000;
  engine.duration.store(1000);
  engine.position.store(500);
  engine.playing.store(true);
  engine.rampGain.store(1.0F);
  std::atomic_store(&engine.tracks, std::shared_ptr<const TrackSet>(constantTracks(0.8F, 1000)));
  auto swap = std::make_shared<SongSwap>();
  swap->tracks = constantTracks(0.2F, 1000);
  swap->duration = 1000;
  swap->startFrame = 0;
  swap->outgoing = std::make_shared<TransitionDeck>();
  swap->outgoing->sampleRate = 1000;
  swap->outgoing->fadeRemaining.store(350);
  std::atomic_store(&engine.pendingSwap, swap);
  std::vector<float> output(100 * kChannels, 0.0F);
  audioCallback(output.data(), nullptr, 100, 0.0, RTAUDIO_INPUT_OVERFLOW, &engine);
  const auto transition = std::atomic_load(&engine.transition);
  const bool passed = std::abs(output[0] - 1.0F) < 0.001F
    && engine.position.load() == 100
    && transition && transition->position.load() == 600;
  return {{"passed", passed}, {"firstFrame", output[0]}, {"position", engine.position.load()}};
}

json testLoopCrossfade() {
  AudioEngine engine;
  engine.outputChannels = 2;
  engine.sampleRate = kSampleRate;
  constexpr size_t frames = 10000;
  auto track = std::make_shared<AudioTrack>();
  std::vector<float> ramp(frames * kChannels);
  for (size_t frame = 0; frame < frames; ++frame) {
    ramp[frame * kChannels] = static_cast<float>(frame) / frames;
    ramp[frame * kChannels + 1] = static_cast<float>(frame) / frames;
  }
  track->pcm = quantizePcm(ramp);
  std::atomic_store(&engine.tracks, std::shared_ptr<const TrackSet>(std::make_shared<TrackSet>(TrackSet{track})));
  engine.duration.store(frames);
  engine.position.store(1700);
  engine.loopStart.store(1000);
  engine.loopEnd.store(2000);
  engine.playing.store(true);
  engine.rampGain.store(1.0F);
  std::vector<float> output(400 * kChannels, 0.0F);
  audioCallback(output.data(), nullptr, 400, 0.0, RTAUDIO_INPUT_OVERFLOW, &engine);
  float largestStep = 0.0F;
  for (size_t frame = 1; frame < 400; ++frame) {
    largestStep = std::max(largestStep, std::abs(output[frame * kChannels] - output[(frame - 1) * kChannels]));
  }
  const bool passed = engine.position.load() == 1100 && largestStep < 0.002F;
  return {{"passed", passed}, {"position", engine.position.load()}, {"largestStep", largestStep}};
}

// Energy of one frequency in the left channel of interleaved stereo (Goertzel).
double toneEnergy(const std::vector<float>& stereo, size_t startFrame, size_t endFrame, double frequency) {
  const double coefficient = 2.0 * std::cos(2.0 * 3.141592653589793 * frequency / kSampleRate);
  double previous = 0.0;
  double beforePrevious = 0.0;
  for (size_t frame = startFrame; frame < endFrame; ++frame) {
    const double current = stereo[frame * kChannels] + coefficient * previous - beforePrevious;
    beforePrevious = previous;
    previous = current;
  }
  return previous * previous + beforePrevious * beforePrevious - coefficient * previous * beforePrevious;
}

float largestStep(const std::vector<float>& stereo, size_t startFrame, size_t endFrame) {
  float step = 0.0F;
  for (size_t frame = std::max<size_t>(1, startFrame); frame < endFrame; ++frame) {
    step = std::max(step, std::abs(stereo[frame * kChannels] - stereo[(frame - 1) * kChannels]));
  }
  return step;
}

json testPad() {
  // Fade in, a key change from C to A with a crossfade, then fade out: no jumps, the right
  // notes, and silence once the reverb tail is over.
  auto synth = std::make_unique<pad::Synth>();
  pad::Controls controls;
  controls.volume.store(1.0F);
  controls.brightness.store(1.0F);
  controls.fadeSeconds.store(1.0F);
  controls.texture.store(pad::kBright);
  std::vector<float> audio;
  std::vector<float> block(512 * kChannels);
  bool finite = true;
  const auto run = [&](double seconds) {
    for (size_t frame = 0; frame < static_cast<size_t>(seconds * kSampleRate); frame += 512) {
      std::fill(block.begin(), block.end(), 0.0F);
      synth->render(block.data(), 512, kSampleRate, controls);
      for (const float sample : block) finite = finite && std::isfinite(sample);
      audio.insert(audio.end(), block.begin(), block.end());
    }
  };
  const auto frames = [&audio] { return audio.size() / kChannels; };
  controls.key.store(0);
  controls.enabled.store(true);
  run(2.0);
  const size_t changeFrame = frames();
  controls.key.store(9);
  run(2.0);
  const size_t offFrame = frames();
  controls.enabled.store(false);
  run(4.5);
  const bool silentAfterTail = !synth->render(block.data(), 512, kSampleRate, controls);

  float peak = 0.0F;
  for (const float sample : audio) peak = std::max(peak, std::abs(sample));
  // The warm texture at full volume and brightness must not clip either.
  auto warm = std::make_unique<pad::Synth>();
  pad::Controls warmControls;
  warmControls.volume.store(1.0F);
  warmControls.brightness.store(1.0F);
  warmControls.fadeSeconds.store(1.0F);
  warmControls.enabled.store(true);
  for (int buffer = 0; buffer < 300; ++buffer) {
    warm->render(block.data(), 512, kSampleRate, warmControls);
    for (const float sample : block) peak = std::max(peak, std::abs(sample));
  }
  const double cBefore = toneEnergy(audio, changeFrame - kSampleRate / 2, changeFrame, 130.81);
  const double aBefore = toneEnergy(audio, changeFrame - kSampleRate / 2, changeFrame, 220.0);
  const double cAfter = toneEnergy(audio, offFrame - kSampleRate / 2, offFrame, 130.81);
  const double aAfter = toneEnergy(audio, offFrame - kSampleRate / 2, offFrame, 220.0);
  const float steadyStep = largestStep(audio, changeFrame - kSampleRate, changeFrame);
  const float crossfadeStep = largestStep(audio, changeFrame, changeFrame + kSampleRate);
  const float startStep = largestStep(audio, 0, kSampleRate / 10);
  const float endLevel = largestStep(audio, frames() - kSampleRate / 10, frames());
  const bool passed = finite && peak > 0.05F && peak <= 0.95F
    && cBefore > 10.0 * aBefore && aAfter > 10.0 * cAfter
    && crossfadeStep <= steadyStep * 1.5F + 0.002F
    && startStep < steadyStep * 0.25F && endLevel < 0.0001F && silentAfterTail;
  return {{"passed", passed}, {"peak", peak}, {"steadyStep", steadyStep}, {"crossfadeStep", crossfadeStep},
    {"startStep", startStep}, {"cOverABefore", cBefore / std::max(aBefore, 1e-12)},
    {"aOverCAfter", aAfter / std::max(cAfter, 1e-12)}, {"silentAfterTail", silentAfterTail}};
}

json testPadTransport() {
  // The pad keeps sounding with the song stopped, and goes only to its own output.
  auto engine = std::make_unique<AudioEngine>();
  engine->outputChannels = 6;
  engine->sampleRate = kSampleRate;
  engine->pad.fadeSeconds.store(1.0F);
  engine->pad.volume.store(1.0F);
  engine->pad.outputChannel.store(3);
  engine->pad.enabled.store(true);
  std::vector<float> output(512 * 6);
  std::vector<double> energy(6, 0.0);
  const auto run = [&](int buffers) {
    std::fill(energy.begin(), energy.end(), 0.0);
    for (int buffer = 0; buffer < buffers; ++buffer) {
      audioCallback(output.data(), nullptr, 512, 0.0, 0, engine.get());
      for (size_t index = 0; index < output.size(); ++index) energy[index % 6] += output[index] * output[index];
    }
  };
  run(100);
  const bool stoppedPlays = energy[3] > 0.1;
  const bool ownOutput = energy[0] == 0.0 && energy[1] == 0.0 && energy[2] == 0.0 && energy[4] == 0.0 && energy[5] == 0.0;
  // A song starts and stops underneath: the pad does not notice.
  std::atomic_store(&engine->tracks, std::shared_ptr<const TrackSet>(constantTracks(0.0F, kSampleRate)));
  engine->duration.store(kSampleRate);
  engine->playing.store(true);
  engine->rampGain.store(1.0F);
  engine->pendingTransport.store(kTransportStop);
  run(20);
  const bool survivesStop = energy[3] > 0.01 && !engine->playing.load();
  // Missing outputs fall back to the master pair.
  engine->pad.outputChannel.store(-8);
  run(20);
  const bool fallback = energy[0] > 0.01 && energy[1] > 0.01 && energy[3] == 0.0;
  return {{"passed", stoppedPlays && ownOutput && survivesStop && fallback}, {"stoppedPlays", stoppedPlays},
    {"ownOutput", ownOutput}, {"survivesStop", survivesStop}, {"fallback", fallback}};
}

json testOutputTone() {
  // The test beeps reach only the chosen output, at a moderate level, and end by themselves.
  bool isolated = true;
  bool audible = true;
  float peak = 0.0F;
  for (const unsigned int channels : {2U, 4U, 18U}) {
    for (unsigned int target = 0; target < channels; ++target) {
      auto engine = std::make_unique<AudioEngine>();
      engine->outputChannels = channels;
      engine->sampleRate = kSampleRate;
      engine->toneChannel.store(static_cast<int>(target));
      engine->toneRemaining.store(static_cast<uint64_t>(kSampleRate * 2 / 5) * 3);
      std::vector<float> output(512 * channels);
      double energy = 0.0;
      for (int buffer = 0; buffer < 150; ++buffer) {
        audioCallback(output.data(), nullptr, 512, 0.0, 0, engine.get());
        for (size_t index = 0; index < output.size(); ++index) {
          if (index % channels == target) energy += output[index] * output[index];
          else isolated = isolated && output[index] == 0.0F;
          peak = std::max(peak, std::abs(output[index]));
        }
      }
      audible = audible && energy > 10.0 && engine->toneRemaining.load() == 0;
    }
  }
  return {{"passed", isolated && audible && peak > 0.1F && peak <= 0.1251F}, {"isolated", isolated},
    {"audible", audible}, {"peak", peak}};
}

json testDeclick() {
  AudioEngine engine;
  engine.outputChannels = 2;
  engine.sampleRate = kSampleRate;
  std::atomic_store(&engine.tracks, std::shared_ptr<const TrackSet>(constantTracks(1.0F, kSampleRate)));
  engine.duration.store(kSampleRate);
  engine.playing.store(true);
  engine.rampGain.store(1.0F);
  engine.pendingTransport.store(kTransportPause);
  std::vector<float> output(512 * kChannels, 0.0F);
  audioCallback(output.data(), nullptr, 512, 0.0, RTAUDIO_INPUT_OVERFLOW, &engine);
  bool decreasing = true;
  for (size_t frame = 1; frame < 512; ++frame) {
    if (output[frame * kChannels] > output[(frame - 1) * kChannels]) decreasing = false;
  }
  const bool pausePassed = output[0] > 0.99F && output[0] < 1.0F && decreasing
    && output[300 * kChannels] == 0.0F && !engine.playing.load() && engine.position.load() < 300;

  // A seek fades out, jumps and fades back in without stopping.
  engine.playing.store(true);
  engine.position.store(0);
  engine.rampGain.store(1.0F);
  engine.pendingSeek.store(10000);
  engine.pendingTransport.store(kTransportSeek);
  std::vector<float> seekOutput(1024 * kChannels, 0.0F);
  audioCallback(seekOutput.data(), nullptr, 1024, 0.0, RTAUDIO_INPUT_OVERFLOW, &engine);
  float largestStep = 0.0F;
  for (size_t frame = 1; frame < 1024; ++frame) {
    largestStep = std::max(largestStep, std::abs(seekOutput[frame * kChannels] - seekOutput[(frame - 1) * kChannels]));
  }
  const uint64_t seekPosition = engine.position.load();
  const bool seekPassed = engine.playing.load() && seekPosition > 10000 && seekPosition < 10000 + 1024
    && largestStep < 0.01F;
  return {{"passed", pausePassed && seekPassed}, {"pausePassed", pausePassed}, {"seekPassed", seekPassed},
    {"seekPosition", seekPosition}, {"largestSeekStep", largestStep}};
}

void closeStream(AudioEngine& engine) {
  if (!engine.audio) return;
  try {
    if (engine.audio->isStreamRunning()) engine.audio->stopStream();
    if (engine.audio->isStreamOpen()) engine.audio->closeStream();
  } catch (const std::exception& error) {
    throw std::runtime_error(error.what());
  }
  engine.audio.reset();
}

struct LoadResult {
  uint64_t id{0};
  std::shared_ptr<PreparedSong> song;
  std::string error;
};

// Decodes and processes songs on its own thread so the transport keeps answering while a
// song loads. Only the newest request matters: submitting a new one cancels the previous.
class Loader {
 public:
  Loader() : worker_([this] { run(); }) {}
  ~Loader() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
      latest_.fetch_add(1);
    }
    wake_.notify_all();
    if (worker_.joinable()) worker_.join();
  }
  Loader(const Loader&) = delete;
  Loader& operator=(const Loader&) = delete;

  uint64_t submit(const json& request, unsigned int sampleRate, unsigned int workers) {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t id = latest_.fetch_add(1) + 1;
    job_ = Job{id, request, sampleRate, workers};
    wake_.notify_one();
    return id;
  }

  void cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    latest_.fetch_add(1);
    job_.reset();
  }

  bool take(LoadResult& result) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (results_.empty()) return false;
    result = std::move(results_.front());
    results_.pop_front();
    return true;
  }

 private:
  struct Job {
    uint64_t id{0};
    json request;
    unsigned int sampleRate{kSampleRate};
    unsigned int workers{4};
  };

  void run() {
    lowerThreadPriority();
    while (true) {
      Job job;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        wake_.wait(lock, [this] { return stopping_ || job_.has_value(); });
        if (stopping_) return;
        job = std::move(*job_);
        job_.reset();
      }
      LoadResult result;
      result.id = job.id;
      try {
        result.song = prepareSong(job.request, job.sampleRate, [this, id = job.id] { return latest_.load() != id; },
          job.workers);
      } catch (const std::exception& error) {
        result.error = error.what();
      }
      std::lock_guard<std::mutex> lock(mutex_);
      if (latest_.load() == job.id) results_.push_back(std::move(result));
    }
  }

  std::mutex mutex_;
  std::condition_variable wake_;
  std::optional<Job> job_;
  std::deque<LoadResult> results_;
  std::atomic<uint64_t> latest_{0};
  bool stopping_{false};
  std::thread worker_;
};

struct PendingLoad {
  uint64_t jobId{0};
  std::string songId;
  std::string key;
  bool playWhenReady{false};
  json playRequest;
};

void applyTrackMix(const TrackSet& tracks, const json& values, unsigned int outputChannels) {
  if (!values.is_array()) throw std::runtime_error("La mezcla enviada no es válida.");
  std::map<std::string, const json*> byId;
  for (const auto& value : values) byId[value.value("id", std::string{})] = &value;
  for (const auto& track : tracks) {
    const auto found = byId.find(track->id);
    if (found == byId.end()) continue;
    const json& value = *found->second;
    track->volume.store(value.value("volume", 1.0F));
    track->pan.store(value.value("pan", 0.0F));
    track->outputChannel.store(safeRoute(value.value("outputChannel", -1), outputChannels));
  }
}

// Detects an interface that stopped asking for audio. Only time spent watching counts, so a
// slow device opening or a suspended computer is never mistaken for a lost interface.
class StreamWatchdog {
 public:
  bool stalled(bool streamOpen, uint64_t callbacks, std::chrono::steady_clock::time_point now) {
    const auto elapsed = std::min<std::chrono::steady_clock::duration>(now - last_, std::chrono::milliseconds(50));
    last_ = now;
    if (!streamOpen || callbacks != callbacks_) {
      callbacks_ = callbacks;
      silent_ = {};
      return false;
    }
    silent_ += elapsed;
    return silent_ >= std::chrono::seconds(3);
  }

 private:
  std::chrono::steady_clock::time_point last_{std::chrono::steady_clock::now()};
  std::chrono::steady_clock::duration silent_{};
  uint64_t callbacks_{0};
};

json testTempoReference() {
  // A click at the song's tempo decides: wrong readings of other tracks never change the speed.
  TrackSet tracks;
  const auto add = [&tracks](const char* name, double bpm) {
    auto track = std::make_shared<AudioTrack>();
    track->name = name;
    track->analyzedBpm = bpm;
    track->tempoConfidence = 1.0;
    tracks.push_back(std::move(track));
  };
  add("Guide", 176.0);
  add("GT 1", 98.0);
  add("Bass", 92.0);
  const double withoutReference = songTempoRatio(tracks, 150.0, true).ratio;
  add("Drums", 140.0);
  const double withDrums = songTempoRatio(tracks, 150.0, true).ratio;
  add("Click", 150.0);
  const double withClick = songTempoRatio(tracks, 150.0, true).ratio;
  return {{"passed", withoutReference != 1.0 && std::abs(withDrums - 140.0 / 150.0) < 0.001 && withClick == 1.0},
    {"withoutReference", withoutReference}, {"withDrums", withDrums}, {"withClick", withClick}};
}

json testWatchdog() {
  using namespace std::chrono;
  StreamWatchdog watchdog;
  auto now = steady_clock::now();
  bool falseAlarm = false;
  uint64_t callbacks = 0;
  for (int step = 0; step < 2000; ++step) falseAlarm |= watchdog.stalled(true, ++callbacks, now += milliseconds(5));
  falseAlarm |= watchdog.stalled(true, callbacks, now += minutes(10));
  for (int step = 0; step < 2000; ++step) falseAlarm |= watchdog.stalled(false, callbacks, now += milliseconds(5));
  int steps = 0;
  while (steps < 2000 && !watchdog.stalled(true, callbacks, now += milliseconds(5))) ++steps;
  return {{"passed", !falseAlarm && steps >= 590 && steps <= 610}, {"falseAlarm", falseAlarm},
    {"detectedAfterMs", steps * 5}};
}

class EngineSession {
 public:
  ~EngineSession() {
    engine_.playing.store(false);
    try {
      closeStream(engine_);
    } catch (const std::exception&) {
    }
  }

  void handle(const json& request) {
    const auto action = request.at("action").get<std::string>();
    if (action == "play") handlePlay(request);
    else if (action == "prepare") handlePrepare(request);
    else if (action == "release") handleRelease(request);
    else if (action == "pause") handlePause();
    else if (action == "resume") handleResume();
    else if (action == "stop") handleStop();
    else if (action == "seek") handleSeek(request);
    else if (action == "mix") handleMix(request);
    else if (action == "loop") handleLoop(request);
    else if (action == "status") handleStatus();
    else if (action == "pad") handlePad(request);
    else if (action == "tone") handleTone(request);
    else throw std::runtime_error("Comando de audio desconocido.");
  }

  void poll() {
    // Core Audio closes the stream by itself when the interface is unplugged; closing it on
    // purpose also drops engine_.audio, so a silent one always means a lost interface.
    if (watchdog_.stalled(engine_.audio != nullptr, engine_.callbackCount.load(),
                          std::chrono::steady_clock::now())) {
      // Closing a dead driver can hang forever; the app starts a clean engine on the next Play.
      std::_Exit(kDeviceLostExitCode);
    }
    LoadResult result;
    while (loader_.take(result)) onLoadResult(std::move(result));
    if (engine_.finished.exchange(false)) {
      emit({{"event", "ended"}, {"songId", activeSongId()}});
    }
    engine_.retiredTrackSets.erase(std::remove_if(engine_.retiredTrackSets.begin(), engine_.retiredTrackSets.end(),
      [](const auto& trackSet) { return trackSet.use_count() == 1; }), engine_.retiredTrackSets.end());
  }

  void shutdown() {
    engine_.playing.store(false);
    loader_.cancel();
    closeStream(engine_);
  }

 private:
  std::string activeSongId() const { return active_ ? active_->songId : std::string{}; }

  // Fewer loading threads while music plays, so a modest computer keeps headroom for the audio.
  unsigned int loadWorkers() const {
    if (!engine_.playing.load()) return 4U;
    return std::clamp(std::max(1U, std::thread::hardware_concurrency()) / 2, 1U, 3U);
  }

  static void validateSongRequest(const json& request) {
    const int semitones = request.value("pitchSemitones", 0);
    if (semitones < -12 || semitones > 12) throw std::runtime_error("El cambio de tono no es válido.");
    const double targetBpm = request.value("targetBpm", 120.0);
    if (!std::isfinite(targetBpm) || targetBpm < 30.0 || targetBpm > 300.0) {
      throw std::runtime_error("El tempo objetivo de sincronización no es válido.");
    }
    if (!request.contains("tracks") || !request.at("tracks").is_array()) {
      throw std::runtime_error("La lista de pistas no es válida.");
    }
  }

  // Opens the selected device, or keeps the open one when the configuration did not change.
  // Returns false (and leaves everything alone) when a reopen would interrupt playback.
  bool ensureStream(const json& request, bool allowInterrupt) {
    const std::string apiString = request.value("api", "asio");
    const RtAudio::Api api = parseApi(apiString);
    const unsigned int deviceId = request.at("deviceId").get<unsigned int>();
    const unsigned int requestedSampleRate = request.value("sampleRate", 0U);
    const unsigned int requestedBufferFrames = request.value("bufferFrames", 512U);
    if (requestedSampleRate != 0
        && requestedSampleRate != 44100 && requestedSampleRate != 48000
        && requestedSampleRate != 88200 && requestedSampleRate != 96000) {
      throw std::runtime_error("La frecuencia de muestreo seleccionada no está permitida.");
    }
    if (requestedBufferFrames != 64 && requestedBufferFrames != 128
        && requestedBufferFrames != 256 && requestedBufferFrames != 512
        && requestedBufferFrames != 1024 && requestedBufferFrames != 2048) {
      throw std::runtime_error("El tamaño del búfer seleccionado no está permitido.");
    }
    const bool reuse = engine_.audio
      && engine_.audio->isStreamOpen()
      && engine_.api == apiString
      && engine_.deviceId == deviceId
      && engine_.requestedSampleRate == requestedSampleRate
      && engine_.bufferFrames == requestedBufferFrames;
    if (reuse) return true;
    if (!allowInterrupt && engine_.playing.load()) return false;

    // Release the current device before probing the new one: ASIO loads one driver per process.
    engine_.playing.store(false);
    closeStream(engine_);
    std::atomic_store(&engine_.pendingSwap, std::shared_ptr<SongSwap>{});
    std::atomic_store(&engine_.transition, std::shared_ptr<TransitionDeck>{});
    std::atomic_store(&engine_.tracks, std::shared_ptr<const TrackSet>(std::make_shared<TrackSet>()));
    engine_.retiredTrackSets.clear();
    active_.reset();
    if (pending_) {
      loader_.cancel();
      pending_.reset();
    }

    auto audio = std::make_unique<RtAudio>(api, [](RtAudioErrorType, const std::string&) {});
    const auto devices = audio->getDeviceIds();
    if (std::find(devices.begin(), devices.end(), deviceId) == devices.end()) {
      throw std::runtime_error("El dispositivo de audio seleccionado ya no está disponible.");
    }
    const RtAudio::DeviceInfo device = audio->getDeviceInfo(deviceId);
    if (device.name.empty() || device.outputChannels == 0) {
      throw std::runtime_error("El dispositivo seleccionado no ofrece salidas de audio.");
    }
    if (device.outputChannels < 2) {
      throw std::runtime_error("El dispositivo seleccionado necesita al menos 2 salidas.");
    }
    const unsigned int preferredSampleRate = device.preferredSampleRate == 0 ? kSampleRate : device.preferredSampleRate;
    const unsigned int sampleRate = requestedSampleRate == 0 ? preferredSampleRate : requestedSampleRate;
    if (requestedSampleRate != 0 && !device.sampleRates.empty()
        && std::find(device.sampleRates.begin(), device.sampleRates.end(), requestedSampleRate) == device.sampleRates.end()) {
      throw std::runtime_error("El dispositivo no admite la frecuencia de muestreo seleccionada.");
    }
    if (prepared_ && prepared_->sampleRate != sampleRate) prepared_.reset();

    engine_.audio = std::move(audio);
    engine_.api = apiString;
    engine_.deviceId = deviceId;
    engine_.sampleRate = sampleRate;
    engine_.bufferFrames = requestedBufferFrames;
    engine_.requestedSampleRate = requestedSampleRate;
    engine_.outputChannels = device.outputChannels;
    engine_.position.store(0);
    engine_.duration.store(0);
    engine_.pendingTransport.store(kTransportNone);

    RtAudio::StreamParameters output;
    output.deviceId = deviceId;
    output.nChannels = engine_.outputChannels;
    output.firstChannel = 0;
    unsigned int bufferFrames = requestedBufferFrames;
    auto result = engine_.audio->openStream(&output, nullptr, RTAUDIO_FLOAT32, engine_.sampleRate,
      &bufferFrames, audioCallback, &engine_);
    if (result == RTAUDIO_NO_ERROR) result = engine_.audio->startStream();
    if (result != RTAUDIO_NO_ERROR) {
      const std::string message = engine_.audio->getErrorText();
      engine_.audio.reset();
      throw std::runtime_error(message.empty() ? "No se pudo abrir el dispositivo de audio." : message);
    }
    return true;
  }

  void handlePlay(const json& request) {
    validateSongRequest(request);
    ensureStream(request, true);
    const std::string songId = request.value("songId", std::string{});
    const std::string key = processingKey(request, engine_.sampleRate);
    if (prepared_ && prepared_->songId == songId && prepared_->key == key) {
      auto song = std::move(prepared_);
      activate(song, request);
      return;
    }
    if (active_ && active_->songId == songId && active_->key == key) {
      activate(active_, request);
      return;
    }
    if (pending_ && pending_->songId == songId && pending_->key == key) {
      pending_->playWhenReady = true;
      pending_->playRequest = request;
      return;
    }
    // A pitch change of the current song keeps the queued next song ready.
    if (prepared_ && prepared_->songId != songId && !request.value("followPosition", false)) prepared_.reset();
    pending_ = PendingLoad{loader_.submit(request, engine_.sampleRate, loadWorkers()), songId, key, true, request};
  }

  void handlePrepare(const json& request) {
    validateSongRequest(request);
    const std::string songId = request.value("songId", std::string{});
    if (!ensureStream(request, false)) {
      emit({{"event", "prepare-deferred"}, {"songId", songId}});
      return;
    }
    const std::string key = processingKey(request, engine_.sampleRate);
    if (active_ && active_->songId == songId && active_->key == key) {
      emit({{"event", "prepared"}, {"songId", songId}, {"active", true}});
      return;
    }
    if (prepared_ && prepared_->songId == songId && prepared_->key == key) {
      emit({{"event", "prepared"}, {"songId", songId}});
      return;
    }
    if (pending_ && pending_->songId == songId && pending_->key == key) return;
    if (pending_ && pending_->playWhenReady) {
      // Never cancel a song that is about to start; the app asks again once it plays.
      emit({{"event", "prepare-deferred"}, {"songId", songId}});
      return;
    }
    prepared_.reset();
    pending_ = PendingLoad{loader_.submit(request, engine_.sampleRate, loadWorkers()), songId, key, false, json::object()};
  }

  void handleRelease(const json& request) {
    const std::string songId = request.value("songId", std::string{});
    if (prepared_ && prepared_->songId == songId) prepared_.reset();
    if (pending_ && !pending_->playWhenReady && pending_->songId == songId) {
      loader_.cancel();
      pending_.reset();
    }
  }

  void onLoadResult(LoadResult result) {
    if (!pending_ || pending_->jobId != result.id) return;
    PendingLoad load = std::move(*pending_);
    pending_.reset();
    if (!result.error.empty()) {
      emit({{"event", "error"}, {"kind", "load"}, {"songId", load.songId}, {"message", result.error},
        {"playing", engine_.playing.load()}});
      return;
    }
    if (!result.song) return;
    if (result.song->sampleRate != engine_.sampleRate) {
      emit({{"event", "error"}, {"kind", "load"}, {"songId", load.songId},
        {"message", "Cambió la frecuencia de muestreo mientras se preparaba la canción. Vuelve a intentarlo."},
        {"playing", engine_.playing.load()}});
      return;
    }
    if (load.playWhenReady) {
      try {
        activate(result.song, load.playRequest);
      } catch (const std::exception& error) {
        emit({{"event", "error"}, {"kind", "load"}, {"songId", load.songId}, {"message", error.what()},
          {"playing", engine_.playing.load()}});
      }
    } else {
      prepared_ = std::move(result.song);
      emit({{"event", "prepared"}, {"songId", load.songId}});
    }
  }

  void activate(const std::shared_ptr<PreparedSong>& song, const json& request) {
    if (!engine_.audio || !engine_.audio->isStreamOpen()) throw std::runtime_error("El dispositivo de audio no está abierto.");
    if (song->sampleRate != engine_.sampleRate) throw std::runtime_error("La canción se preparó con otra frecuencia de muestreo.");
    const unsigned int outputs = engine_.outputChannels;
    const auto& trackValues = request.at("tracks");
    json rerouted = json::array();
    for (const auto& value : trackValues) {
      const int route = value.value("outputChannel", -1);
      if (safeRoute(route, outputs) != route) rerouted.push_back(value.value("name", std::string{}));
    }
    applyTrackMix(*song->tracks, trackValues, outputs);
    const json click = request.value("metronome", json::object());
    int clickRoute = click.value("outputChannel", -1);
    if (safeRoute(clickRoute, outputs) != clickRoute) {
      rerouted.push_back("Click");
      clickRoute = -1;
    }
    const bool clickOnly = request.value("clickOnly", false);
    const uint64_t playbackDuration = clickOnly ? UINT64_MAX : song->duration;
    const double startOffset = request.value("startOffsetSeconds", 0.0);
    if (!std::isfinite(startOffset) || startOffset < 0.0) {
      throw std::runtime_error("La posición inicial de la canción no es válida.");
    }
    const bool audible = engine_.playing.load() && engine_.pendingTransport.load() == kTransportNone;
    uint64_t startFrame = static_cast<uint64_t>(startOffset * engine_.sampleRate);
    // A key change during playback continues from where the music is now, not from where it
    // was when the change was requested.
    if (request.value("followPosition", false) && audible && active_ && active_->songId == song->songId) {
      startFrame = engine_.position.load();
    }
    startFrame = std::min(startFrame, playbackDuration);

    auto swap = std::make_shared<SongSwap>();
    swap->tracks = song->tracks;
    swap->startFrame = startFrame;
    swap->duration = playbackDuration;
    swap->masterVolume = request.value("masterVolume", 1.0F);
    swap->setlistVolume = request.value("setlistVolume", 1.0F);
    swap->clickEnabled = click.value("enabled", false);
    swap->clickVolume = click.value("volume", 0.6F);
    swap->clickOutputChannel = clickRoute;
    swap->clickBpm = click.value("bpm", 120.0);
    swap->clickBeats = click.value("beats", 4);
    if (audible) {
      auto outgoing = std::make_shared<TransitionDeck>();
      outgoing->masterVolume = engine_.masterVolume.load();
      outgoing->setlistVolume = engine_.setlistVolume.load();
      outgoing->clickEnabled = engine_.clickEnabled.load();
      outgoing->clickVolume = engine_.clickVolume.load();
      outgoing->clickOutputChannel = engine_.clickOutputChannel.load();
      outgoing->clickBpm = engine_.clickBpm.load();
      outgoing->clickBeats = engine_.clickBeats.load();
      outgoing->sampleRate = engine_.sampleRate;
      outgoing->fadeRemaining.store(static_cast<uint64_t>(engine_.sampleRate) * 35 / 100);
      swap->outgoing = std::move(outgoing);
    }

    auto previous = std::atomic_load(&engine_.tracks);
    if (previous && !previous->empty()) engine_.retiredTrackSets.push_back(previous);
    engine_.finished.store(false);
    engine_.pendingTransport.store(kTransportNone);
    lastSwap_ = swap;
    std::atomic_store(&engine_.pendingSwap, swap);
    engine_.playing.store(true);
    active_ = song;

    emit({{"event", "playing"}, {"durationFrames", song->duration},
      {"positionFrames", startFrame},
      {"sampleRate", engine_.sampleRate}, {"outputChannels", engine_.outputChannels},
      {"bufferFrames", engine_.bufferFrames}, {"cachedTracks", song->cachedTracks},
      {"songId", song->songId}, {"tempoRatio", song->tempoRatio}, {"detectedBpm", song->detectedBpm},
      {"rerouted", rerouted}, {"waveforms", song->waveforms}, {"trackAnalysis", song->analysis}});
  }

  void waitForTransportIdle() {
    for (int attempt = 0; attempt < 60 && engine_.playing.load()
         && engine_.pendingTransport.load() != kTransportNone; ++attempt) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  void handlePause() {
    // A song that was about to start finishes loading but waits for Play.
    if (pending_) pending_->playWhenReady = false;
    if (engine_.playing.load()) {
      if (engine_.pendingTransport.load() == kTransportSeek) waitForTransportIdle();
      int expected = kTransportNone;
      engine_.pendingTransport.compare_exchange_strong(expected, kTransportPause);
    }
    emit({{"event", "paused"}, {"positionFrames", engine_.position.load()}, {"songId", activeSongId()},
      {"sampleRate", engine_.sampleRate}});
  }

  void handleResume() {
    if (!engine_.audio || !engine_.audio->isStreamOpen() || !active_) {
      throw std::runtime_error("No hay una canción preparada para reanudar.");
    }
    if (engine_.playing.load()) {
      int expected = kTransportPause;
      engine_.pendingTransport.compare_exchange_strong(expected, kTransportNone);
    } else {
      engine_.pendingTransport.store(kTransportNone);
    }
    engine_.finished.store(false);
    engine_.playing.store(true);
    emit({{"event", "resumed"}, {"positionFrames", engine_.position.load()}, {"songId", activeSongId()},
      {"sampleRate", engine_.sampleRate}});
  }

  void handleStop() {
    if (pending_) pending_->playWhenReady = false;
    if (engine_.playing.load()) {
      engine_.pendingTransport.store(kTransportStop);
    } else {
      engine_.pendingTransport.store(kTransportNone);
      engine_.position.store(0);
    }
    emit({{"event", "stopped"}, {"songId", activeSongId()}});
  }

  void handleSeek(const json& request) {
    const uint64_t target = std::min<uint64_t>(request.at("positionFrames").get<uint64_t>(), engine_.duration.load());
    if (engine_.playing.load()) waitForTransportIdle();
    if (engine_.playing.load()) {
      engine_.pendingSeek.store(target);
      engine_.pendingTransport.store(kTransportSeek);
    } else {
      engine_.position.store(target);
    }
  }

  void handleMix(const json& request) {
    const std::string songId = request.value("songId", std::string{});
    const unsigned int outputs = engine_.outputChannels;
    if (active_ && songId == active_->songId) {
      engine_.masterVolume.store(request.value("masterVolume", engine_.masterVolume.load()));
      engine_.setlistVolume.store(request.value("setlistVolume", engine_.setlistVolume.load()));
      if (request.contains("tracks")) applyTrackMix(*active_->tracks, request.at("tracks"), outputs);
      const auto metronome = request.value("metronome", json::object());
      engine_.clickEnabled.store(metronome.value("enabled", engine_.clickEnabled.load()));
      engine_.clickVolume.store(metronome.value("volume", engine_.clickVolume.load()));
      engine_.clickOutputChannel.store(safeRoute(metronome.value("outputChannel", engine_.clickOutputChannel.load()), outputs));
      engine_.clickBpm.store(metronome.value("bpm", engine_.clickBpm.load()));
      engine_.clickBeats.store(metronome.value("beats", engine_.clickBeats.load()));
    } else if (prepared_ && songId == prepared_->songId && request.contains("tracks")) {
      applyTrackMix(*prepared_->tracks, request.at("tracks"), outputs);
    }
  }

  void handleLoop(const json& request) {
    if (!active_ || request.value("songId", std::string{}) != active_->songId) return;
    if (!request.value("enabled", false)) {
      engine_.loopEnd.store(0);
      engine_.loopStart.store(0);
      return;
    }
    const uint64_t start = request.at("startFrames").get<uint64_t>();
    const uint64_t end = std::min<uint64_t>(request.at("endFrames").get<uint64_t>(), active_->duration);
    if (end <= start + engine_.sampleRate / 10) {
      throw std::runtime_error("La región es demasiado corta para repetirla.");
    }
    engine_.loopEnd.store(0);
    engine_.loopStart.store(start);
    engine_.loopEnd.store(end);
  }

  // The pad plays on the open device and opens it when no song has been played yet. A device
  // change in the settings reaches it with the next song, never by cutting the audio.
  void handlePad(const json& request) {
    const int key = request.value("key", engine_.pad.key.load());
    const std::string texture = request.value("texture", std::string{"warm"});
    const float volume = request.value("volume", engine_.pad.volume.load());
    const float brightness = request.value("brightness", engine_.pad.brightness.load());
    const float fadeSeconds = request.value("fadeSeconds", engine_.pad.fadeSeconds.load());
    const int route = request.value("outputChannel", engine_.pad.outputChannel.load());
    if (key < 0 || key > 11) throw std::runtime_error("La tonalidad del pad no es válida.");
    if (texture != "warm" && texture != "bright") throw std::runtime_error("La textura del pad no es válida.");
    if (!std::isfinite(volume) || volume < 0.0F || volume > 1.0F
        || !std::isfinite(brightness) || brightness < 0.0F || brightness > 1.0F
        || !std::isfinite(fadeSeconds) || fadeSeconds < 1.0F || fadeSeconds > 3.0F) {
      throw std::runtime_error("La configuración del pad no es válida.");
    }
    const bool enabled = request.value("enabled", false);
    if (enabled && (!engine_.audio || !engine_.audio->isStreamOpen())) ensureStream(request, true);
    auto& controls = engine_.pad;
    controls.volume.store(volume);
    controls.brightness.store(brightness);
    controls.fadeSeconds.store(fadeSeconds);
    controls.outputChannel.store(route);
    controls.texture.store(texture == "bright" ? pad::kBright : pad::kWarm);
    controls.key.store(key);
    controls.enabled.store(enabled);
    const bool rerouted = engine_.audio && safeRoute(route, engine_.outputChannels) != route;
    emit({{"event", "pad"}, {"enabled", enabled}, {"key", key}, {"rerouted", rerouted}});
  }

  void handleTone(const json& request) {
    if (engine_.playing.load() || (pending_ && pending_->playWhenReady)) {
      throw std::runtime_error("Detén la música antes de probar las salidas.");
    }
    ensureStream(request, true);
    const int output = request.at("output").get<int>();
    if (output < 0 || static_cast<unsigned int>(output) >= engine_.outputChannels) {
      throw std::runtime_error("La interfaz no tiene esa salida.");
    }
    engine_.toneRemaining.store(0);
    engine_.toneChannel.store(output);
    engine_.toneRemaining.store(static_cast<uint64_t>(engine_.sampleRate * 2 / 5) * 3);
    emit({{"event", "tone"}, {"output", output}, {"outputChannels", engine_.outputChannels}});
  }

  void handleStatus() {
    emit({{"event", "status"}, {"playing", engine_.playing.load()},
      {"positionFrames", engine_.position.load()}, {"durationFrames", engine_.duration.load()},
      {"sampleRate", engine_.sampleRate}, {"songId", activeSongId()}});
  }

  AudioEngine engine_;
  std::shared_ptr<PreparedSong> active_;
  std::shared_ptr<PreparedSong> prepared_;
  std::optional<PendingLoad> pending_;
  std::shared_ptr<SongSwap> lastSwap_;
  StreamWatchdog watchdog_;
  Loader loader_;
};

void runEngine() {
  auto session = std::make_unique<EngineSession>();
  std::mutex queueMutex;
  std::queue<std::string> commands;
  std::atomic<bool> inputEnded{false};

  std::thread inputThread([&] {
    std::string line;
    while (std::getline(std::cin, line)) {
      std::lock_guard<std::mutex> lock(queueMutex);
      commands.push(line);
    }
    inputEnded.store(true);
  });

  emit({{"event", "ready"}});
  while (true) {
    std::string line;
    {
      std::lock_guard<std::mutex> lock(queueMutex);
      if (!commands.empty()) {
        line = std::move(commands.front());
        commands.pop();
      }
    }
    session->poll();
    if (line.empty()) {
      if (inputEnded.load()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      continue;
    }

    std::string songId;
    try {
      const json request = json::parse(line);
      songId = request.value("songId", std::string{});
      if (request.at("action").get<std::string>() == "shutdown") break;
      session->handle(request);
    } catch (const std::exception& error) {
      emit({{"event", "error"}, {"kind", "command"}, {"message", error.what()}, {"songId", songId}});
    }
  }

  try {
    session->shutdown();
  } catch (const std::exception& error) {
    emit({{"event", "error"}, {"message", error.what()}});
  }
  session.reset();
  if (inputThread.joinable()) {
    inputThread.detach();
  }
}

int main(int argc, char** argv) {
  const std::vector<std::pair<std::string, json (*)()>> tests = {
    {"--test-pitch", testPitchShift},
    {"--test-pitch-alignment", testPitchAlignment},
    {"--test-tempo-sync", testTempoSync},
    {"--test-tempo-sync-opt-in", testTempoSyncOptIn},
    {"--test-shared-tempo-ratio", testSharedTempoRatio},
    {"--test-pitch-protection", testPitchProtection},
    {"--test-click-routing", testClickRouting},
    {"--test-route-fallback", testRouteFallback},
    {"--test-transition-fade", testTransitionFade},
    {"--test-dual-deck-crossfade", testDualDeckCrossfade},
    {"--test-song-swap", testSongSwap},
    {"--test-loop-crossfade", testLoopCrossfade},
    {"--test-declick", testDeclick},
    {"--test-watchdog", testWatchdog},
    {"--test-output-tone", testOutputTone},
    {"--test-tempo-reference", testTempoReference},
    {"--test-track-cache", testTrackCache},
    {"--test-transposed-cache", testTransposedCache},
    {"--test-pad", testPad},
    {"--test-pad-transport", testPadTransport}
  };
  try {
    if (argc >= 2 && std::string(argv[1]) == "--list-devices") {
      const std::string api = argc >= 3 ? argv[2] : "asio";
      std::cout << listDevices(api).dump(-1, ' ', false, json::error_handler_t::replace) << std::endl;
      return 0;
    }
    if (argc >= 2) {
      for (const auto& [name, test] : tests) {
        if (name != argv[1]) continue;
        const auto result = test();
        std::cout << result.dump() << std::endl;
        return result.at("passed").get<bool>() ? 0 : 1;
      }
    }
    runEngine();
    return 0;
  } catch (const std::exception& error) {
    emit({{"event", "error"}, {"message", error.what()}});
    return 1;
  }
}
