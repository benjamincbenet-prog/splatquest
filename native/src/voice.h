#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Room voice chat: 16 kHz mono microphone frames (20 ms, mu-law: 16 kB/s per speaker) go
// through the room relay; everyone else's audio is mixed with distance falloff and panning.
// Audio I/O is miniaudio (AAudio/OpenSL on Quest, PulseAudio/ALSA on Linux).
class Voice {
 public:
  static constexpr int RATE = 16000, FRAME = 320;  // 20 ms

  Voice();
  ~Voice();
  // Playback runs while in a room; the microphone only while `talk` is on.
  bool start(bool talk, std::string* error);
  void stop();
  bool running() const { return playback_ != nullptr; }
  bool talking() const { return capture_ != nullptr; }

  // Encoded microphone frames to send (u16 sequence + FRAME mu-law bytes), oldest first.
  std::vector<std::vector<uint8_t>> takeOutgoing();
  // A frame from someone in the room.
  void receive(uint32_t peer, const uint8_t* data, size_t n);
  void dropPeer(uint32_t peer);
  // Per-peer spatialization, from the main thread: gain 0..1 and pan -1 (left) .. 1 (right).
  void setSpatial(uint32_t peer, float gain, float pan);
  // Recent loudness 0..1 of a peer / of our microphone (for "talking" indicators).
  float level(uint32_t peer);
  float micLevel() const { return micLevel_; }

  // miniaudio callbacks
  void onCapture(const int16_t* in, uint32_t frames);
  void onPlayback(float* out, uint32_t frames, uint32_t channels, uint32_t rate);

 private:
  struct Stream {
    std::vector<float> ring = std::vector<float>(RATE);  // 1 s
    size_t read = 0, write = 0, count = 0;
    double phase = 0;
    bool primed = false;
    float gain = 1, pan = 0, level = 0;
  };
  struct Device;
  Device* playback_ = nullptr;
  Device* capture_ = nullptr;
  std::mutex mu_;
  std::map<uint32_t, Stream> streams_;
  std::vector<int16_t> micBuf_;
  std::vector<std::vector<uint8_t>> outgoing_;
  uint16_t seq_ = 0;
  int hangover_ = 0;
  std::atomic<float> micLevel_{0};
};
