#include "netio/base/clock.h"

namespace netio {

SystemClock& SystemClock::Instance() {
  static SystemClock instance;
  return instance;
}

}  // namespace netio
