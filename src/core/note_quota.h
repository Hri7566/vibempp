#pragma once
// Port of MPP's NoteQuota (src/libs/NoteQuota.ts). Ticked every 2 s.
#include <deque>

namespace mpp {

class NoteQuota {
 public:
  struct Params {
    int allowance, max, max_hist_len;
  };
  static constexpr Params kLobby{200, 600, 3};
  static constexpr Params kNormal{400, 1200, 3};
  static constexpr Params kOffline{8000, 24000, 3};

  NoteQuota() { set_params(kOffline); }

  // Mirrors setParams: zero fields fall back to current/offline values.
  // Values come from the server, so they are clamped to sane ranges.
  bool set_params(Params p) {
    auto clamp = [](int v, int hi) { return v < 0 ? 0 : v > hi ? hi : v; };
    p.allowance = clamp(p.allowance, 100'000'000);
    p.max = clamp(p.max, 300'000'000);
    p.max_hist_len = clamp(p.max_hist_len, 64);
    int a = p.allowance ? p.allowance : (allowance_ ? allowance_ : kOffline.allowance);
    int m = p.max ? p.max : (max_ ? max_ : kOffline.max);
    int h = p.max_hist_len ? p.max_hist_len : (hist_len_ ? hist_len_ : kOffline.max_hist_len);
    if (a == allowance_ && m == max_ && h == hist_len_) return false;
    allowance_ = a;
    max_ = m;
    hist_len_ = h;
    reset();
    return true;
  }
  void reset() {
    points_ = max_;
    history_.assign(size_t(hist_len_), points_);
  }
  void tick() {
    history_.push_front(points_);
    history_.resize(size_t(hist_len_));
    if (points_ < max_) {
      points_ += allowance_;
      if (points_ > max_) points_ = max_;
    }
  }
  bool spend(int needed) {
    long sum = 0;
    for (int h : history_) sum += h;
    if (sum <= 0) needed *= allowance_;
    if (points_ < needed) return false;
    points_ -= needed;
    return true;
  }
  int points() const { return points_; }
  int max() const { return max_; }
  int allowance() const { return allowance_; }

 private:
  int allowance_ = 0, max_ = 0, hist_len_ = 0;
  int points_ = 0;
  std::deque<int> history_;
};

}  // namespace mpp
