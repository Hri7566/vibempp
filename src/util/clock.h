#pragma once
// One time domain for the whole program: "local ms", a monotonic clock that
// starts at the wall-clock time of process start. Protocol times (server ms)
// are converted with MppClient::server_to_local / local_to_server.
#include <chrono>
#include <cstdint>

namespace mpp {

struct Clock {
  static double ms() {
    using namespace std::chrono;
    static const auto steady0 = steady_clock::now();
    static const double wall0 =
        duration<double, std::milli>(system_clock::now().time_since_epoch()).count();
    return wall0 + duration<double, std::milli>(steady_clock::now() - steady0).count();
  }
  static int64_t us_steady() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
  }
};

}  // namespace mpp
