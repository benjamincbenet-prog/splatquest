#include "voice.h"

#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#include "../third_party/miniaudio/miniaudio.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "log.h"

namespace {

// G.711 mu-law.
uint8_t muEncode(int16_t pcm) {
  const int BIAS = 0x84, CLIP = 32635;
  int sign = (pcm >> 8) & 0x80;
  int s = sign ? -int(pcm) : int(pcm);
  if (s > CLIP) s = CLIP;
  s += BIAS;
  int exp = 7;
  for (int mask = 0x4000; (s & mask) == 0 && exp > 0; exp--, mask >>= 1) {
  }
  int mant = (s >> (exp + 3)) & 0x0f;
  return uint8_t(~(sign | (exp << 4) | mant));
}

int16_t muDecode(uint8_t u) {
  u = uint8_t(~u);
  int sign = u & 0x80, exp = (u >> 4) & 7, mant = u & 0x0f;
  int s = ((mant << 3) + 0x84) << exp;
  s -= 0x84;
  return int16_t(sign ? -s : s);
}

constexpr float GATE = 0.012f;      // RMS below this is silence (not sent)
constexpr int HANGOVER = 15;        // frames (300 ms) kept after speech stops
constexpr size_t PRIME = Voice::FRAME * 3;  // 60 ms buffered before a stream starts playing
constexpr size_t MAX_BUFFER = Voice::RATE / 4;  // drop the oldest beyond 250 ms (latency cap)

}  // namespace

struct Voice::Device {
  ma_device dev;
};

Voice::Voice() = default;
Voice::~Voice() { stop(); }

bool Voice::start(bool talk, std::string* error) {
  if (!playback_) {
    auto* d = new Device;
    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_f32;
    cfg.playback.channels = 2;
    cfg.sampleRate = 48000;
    cfg.performanceProfile = ma_performance_profile_low_latency;
    cfg.aaudio.usage = ma_aaudio_usage_game;
    cfg.dataCallback = [](ma_device* dev, void* out, const void*, ma_uint32 n) {
      static_cast<Voice*>(dev->pUserData)->onPlayback(static_cast<float*>(out), n, dev->playback.channels, dev->sampleRate);
    };
    cfg.pUserData = this;
    if (ma_device_init(nullptr, &cfg, &d->dev) != MA_SUCCESS || ma_device_start(&d->dev) != MA_SUCCESS) {
      delete d;
      if (error) *error = "Couldn't open the speakers";
      return false;
    }
    playback_ = d;
  }
  if (talk && !capture_) {
    auto* d = new Device;
    ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
    cfg.capture.format = ma_format_s16;
    cfg.capture.channels = 1;
    cfg.sampleRate = RATE;
    // Voice preset: echo cancellation and noise suppression where the platform has them.
    cfg.aaudio.inputPreset = ma_aaudio_input_preset_voice_communication;
    cfg.opensl.recordingPreset = ma_opensl_recording_preset_voice_communication;
    cfg.dataCallback = [](ma_device* dev, void*, const void* in, ma_uint32 n) {
      static_cast<Voice*>(dev->pUserData)->onCapture(static_cast<const int16_t*>(in), n);
    };
    cfg.pUserData = this;
    if (ma_device_init(nullptr, &cfg, &d->dev) != MA_SUCCESS || ma_device_start(&d->dev) != MA_SUCCESS) {
      delete d;
      if (error) *error = "Couldn't open the microphone (permission?)";
      return false;
    }
    capture_ = d;
  } else if (!talk && capture_) {
    ma_device_uninit(&capture_->dev);
    delete capture_;
    capture_ = nullptr;
    micLevel_ = 0;
  }
  return true;
}

void Voice::stop() {
  for (Device** d : {&capture_, &playback_}) {
    if (!*d) continue;
    ma_device_uninit(&(*d)->dev);
    delete *d;
    *d = nullptr;
  }
  std::lock_guard<std::mutex> l(mu_);
  streams_.clear();
  outgoing_.clear();
  micBuf_.clear();
}

void Voice::onCapture(const int16_t* in, uint32_t frames) {
  micBuf_.insert(micBuf_.end(), in, in + frames);
  while (micBuf_.size() >= size_t(FRAME)) {
    double sum = 0;
    for (int i = 0; i < FRAME; i++) sum += double(micBuf_[size_t(i)]) * micBuf_[size_t(i)];
    float rms = float(std::sqrt(sum / FRAME) / 32768.0);
    micLevel_ = std::min(1.f, rms * 8);
    if (rms > GATE) hangover_ = HANGOVER;
    if (hangover_ > 0) {
      hangover_--;
      std::vector<uint8_t> f(2 + FRAME);
      f[0] = uint8_t(seq_ & 0xff);
      f[1] = uint8_t(seq_ >> 8);
      for (int i = 0; i < FRAME; i++) f[2 + size_t(i)] = muEncode(micBuf_[size_t(i)]);
      std::lock_guard<std::mutex> l(mu_);
      if (outgoing_.size() < 25) outgoing_.push_back(std::move(f));
    }
    seq_++;
    micBuf_.erase(micBuf_.begin(), micBuf_.begin() + FRAME);
  }
}

std::vector<std::vector<uint8_t>> Voice::takeOutgoing() {
  std::lock_guard<std::mutex> l(mu_);
  std::vector<std::vector<uint8_t>> out;
  out.swap(outgoing_);
  return out;
}

void Voice::receive(uint32_t peer, const uint8_t* data, size_t n) {
  if (n < 2 + size_t(FRAME) || !playback_) return;
  std::lock_guard<std::mutex> l(mu_);
  Stream& s = streams_[peer];
  for (int i = 0; i < FRAME; i++) {
    if (s.count == s.ring.size()) {  // full: drop the oldest
      s.read = (s.read + 1) % s.ring.size();
      s.count--;
    }
    s.ring[s.write] = float(muDecode(data[2 + size_t(i)])) / 32768.f;
    s.write = (s.write + 1) % s.ring.size();
    s.count++;
  }
  // Keep latency bounded if the network delivered a burst.
  while (s.count > MAX_BUFFER) {
    s.read = (s.read + 1) % s.ring.size();
    s.count--;
  }
}

void Voice::dropPeer(uint32_t peer) {
  std::lock_guard<std::mutex> l(mu_);
  streams_.erase(peer);
}

void Voice::setSpatial(uint32_t peer, float gain, float pan) {
  std::lock_guard<std::mutex> l(mu_);
  auto it = streams_.find(peer);
  if (it == streams_.end()) return;
  it->second.gain = gain;
  it->second.pan = std::clamp(pan, -1.f, 1.f);
}

float Voice::level(uint32_t peer) {
  std::lock_guard<std::mutex> l(mu_);
  auto it = streams_.find(peer);
  return it == streams_.end() ? 0.f : it->second.level;
}

void Voice::onPlayback(float* out, uint32_t frames, uint32_t channels, uint32_t rate) {
  std::fill(out, out + size_t(frames) * channels, 0.f);
  std::lock_guard<std::mutex> l(mu_);
  const double step = double(RATE) / double(rate);
  for (auto& [id, s] : streams_) {
    if (!s.primed) {
      if (s.count < PRIME) continue;
      s.primed = true;
    }
    // Constant-power pan.
    float a = (s.pan + 1) * 0.785398f;
    float gl = std::cos(a) * s.gain, gr = std::sin(a) * s.gain;
    float peak = 0;
    for (uint32_t i = 0; i < frames; i++) {
      if (s.count < 2) {
        s.primed = false;  // ran dry: wait for a cushion again
        break;
      }
      size_t i0 = s.read, i1 = (s.read + 1) % s.ring.size();
      float v = s.ring[i0] + (s.ring[i1] - s.ring[i0]) * float(s.phase);
      peak = std::max(peak, std::fabs(v));
      if (channels >= 2) {
        out[i * channels] += v * gl;
        out[i * channels + 1] += v * gr;
      } else {
        out[i] += v * s.gain;
      }
      s.phase += step;
      while (s.phase >= 1) {
        s.phase -= 1;
        s.read = (s.read + 1) % s.ring.size();
        s.count--;
      }
    }
    s.level = std::max(peak * 4, s.level * 0.9f);
  }
  for (size_t i = 0; i < size_t(frames) * channels; i++) out[i] = std::clamp(out[i], -1.f, 1.f);
}
