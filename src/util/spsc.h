#pragma once
// Bounded lock-free single-producer/single-consumer ring buffer.
// Used on real-time paths (MIDI thread -> audio thread, UI -> audio thread)
// where locks or allocation are not acceptable.
#include <atomic>
#include <cstddef>
#include <memory>
#include <new>
#include <optional>

namespace mpp {

template <typename T>
class Spsc {
 public:
  explicit Spsc(size_t capacity_pow2) : cap_(round_up(capacity_pow2)), mask_(cap_ - 1), buf_(new T[cap_]) {}

  bool push(const T& v) {
    const size_t h = head_.load(std::memory_order_relaxed);
    if (h - tail_cache_ >= cap_) {
      tail_cache_ = tail_.load(std::memory_order_acquire);
      if (h - tail_cache_ >= cap_) return false;  // full
    }
    buf_[h & mask_] = v;
    head_.store(h + 1, std::memory_order_release);
    return true;
  }

  bool pop(T& out) {
    const size_t t = tail_.load(std::memory_order_relaxed);
    if (t == head_cache_) {
      head_cache_ = head_.load(std::memory_order_acquire);
      if (t == head_cache_) return false;  // empty
    }
    out = buf_[t & mask_];
    tail_.store(t + 1, std::memory_order_release);
    return true;
  }

  size_t size_approx() const {
    return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
  }
  size_t capacity() const { return cap_; }

 private:
  static size_t round_up(size_t v) {
    size_t p = 1;
    while (p < v) p <<= 1;
    return p;
  }
  const size_t cap_, mask_;
  std::unique_ptr<T[]> buf_;
  alignas(64) std::atomic<size_t> head_{0};
  alignas(64) size_t tail_cache_ = 0;  // producer-owned
  alignas(64) std::atomic<size_t> tail_{0};
  alignas(64) size_t head_cache_ = 0;  // consumer-owned
};

}  // namespace mpp
