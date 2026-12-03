// Gesher media: the single-producer/single-consumer float ring between a
// device's real-time input callback and the capture engine's thread (audio
// slice 3). Header-only and platform-free so the Linux host tests it
// (tests/mac/audio_capture_test.cc) exactly as the CoreAudio source uses it.
//
// The discipline is the output sink's (sink_coreaudio.cc), mirrored:
//  - frame counters only ever grow (uint64): write_ is the producer's, read_
//    the consumer's; the ring size is a power of two and indexes are counter
//    & (size - 1), so wrap-around needs no special case;
//  - the producer (the device callback) never locks, allocates or waits;
//  - the producer never overwrites unread frames: when the ring is full it
//    keeps the OLDEST frames and drops the rest of the block (an overrun),
//    exactly one overrun counted per Write that dropped anything, the dropped
//    frames counted separately;
//  - the consumer's Read() that finds fewer frames than it asked for counts an
//    underrun (the output sink's definition, seen from the other side); Pull()
//    drains whatever is there and never counts one, because the capture
//    engine polls and an empty poll is not a fault.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace gesher::media {

class InputRing {
 public:
  // capacity_frames is rounded up to a power of two.
  InputRing(uint32_t channels, size_t capacity_frames) : channels_(channels) {
    size_t n = 1;
    while (n < capacity_frames) n <<= 1;
    mask_ = n - 1;
    data_.assign(n * channels_, 0.0f);
  }

  uint32_t channels() const { return channels_; }
  size_t capacity_frames() const { return mask_ + 1; }

  // Producer thread only. `frames` interleaved frames. Returns the frames kept.
  size_t Write(const float* src, size_t frames) {
    const uint64_t write = write_.load(std::memory_order_relaxed);
    const uint64_t read = read_.load(std::memory_order_acquire);
    const size_t free_frames = capacity_frames() - static_cast<size_t>(write - read);
    const size_t n = std::min(frames, free_frames);
    for (size_t i = 0; i < n; i++) {
      std::memcpy(&data_[static_cast<size_t>((write + i) & mask_) * channels_], src + i * channels_,
                  channels_ * sizeof(float));
    }
    if (n < frames) {
      overruns_.fetch_add(1, std::memory_order_relaxed);
      overrun_frames_.fetch_add(frames - n, std::memory_order_relaxed);
    }
    write_.store(write + n, std::memory_order_release);
    return n;
  }

  // Producer thread only: `frames` frames of silence (a block the device
  // delivered as an error), keeping the frame count honest.
  size_t WriteSilence(size_t frames) {
    const uint64_t write = write_.load(std::memory_order_relaxed);
    const uint64_t read = read_.load(std::memory_order_acquire);
    const size_t free_frames = capacity_frames() - static_cast<size_t>(write - read);
    const size_t n = std::min(frames, free_frames);
    for (size_t i = 0; i < n; i++) {
      std::memset(&data_[static_cast<size_t>((write + i) & mask_) * channels_], 0, channels_ * sizeof(float));
    }
    if (n < frames) {
      overruns_.fetch_add(1, std::memory_order_relaxed);
      overrun_frames_.fetch_add(frames - n, std::memory_order_relaxed);
    }
    write_.store(write + n, std::memory_order_release);
    return n;
  }

  // Consumer thread only. Appends everything available to `out`; returns frames.
  size_t Pull(std::vector<float>* out) {
    const uint64_t read = read_.load(std::memory_order_relaxed);
    const uint64_t write = write_.load(std::memory_order_acquire);
    const size_t n = static_cast<size_t>(write - read);
    if (n == 0) return 0;
    const size_t at = out->size();
    out->resize(at + n * channels_);
    CopyOut(read, n, out->data() + at);
    read_.store(read + n, std::memory_order_release);
    return n;
  }

  // Consumer thread only. Copies up to `frames`; a short count is an underrun.
  size_t Read(float* dst, size_t frames) {
    const uint64_t read = read_.load(std::memory_order_relaxed);
    const uint64_t write = write_.load(std::memory_order_acquire);
    const size_t n = std::min(frames, static_cast<size_t>(write - read));
    CopyOut(read, n, dst);
    if (n < frames) {
      underruns_.fetch_add(1, std::memory_order_relaxed);
      underrun_frames_.fetch_add(frames - n, std::memory_order_relaxed);
    }
    read_.store(read + n, std::memory_order_release);
    return n;
  }

  size_t Available() const {
    return static_cast<size_t>(write_.load(std::memory_order_acquire) - read_.load(std::memory_order_acquire));
  }
  uint64_t frames_written() const { return write_.load(std::memory_order_acquire); }
  uint64_t frames_read() const { return read_.load(std::memory_order_acquire); }
  uint64_t overruns() const { return overruns_.load(std::memory_order_relaxed); }
  uint64_t overrun_frames() const { return overrun_frames_.load(std::memory_order_relaxed); }
  uint64_t underruns() const { return underruns_.load(std::memory_order_relaxed); }
  uint64_t underrun_frames() const { return underrun_frames_.load(std::memory_order_relaxed); }

 private:
  void CopyOut(uint64_t read, size_t n, float* dst) const {
    for (size_t i = 0; i < n; i++) {
      std::memcpy(dst + i * channels_, &data_[static_cast<size_t>((read + i) & mask_) * channels_],
                  channels_ * sizeof(float));
    }
  }

  uint32_t channels_;
  size_t mask_ = 0;
  std::vector<float> data_;
  std::atomic<uint64_t> write_{0};
  std::atomic<uint64_t> read_{0};
  std::atomic<uint64_t> overruns_{0};
  std::atomic<uint64_t> overrun_frames_{0};
  std::atomic<uint64_t> underruns_{0};
  std::atomic<uint64_t> underrun_frames_{0};
};

}  // namespace gesher::media
