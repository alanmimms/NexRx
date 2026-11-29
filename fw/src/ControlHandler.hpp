#pragma once

#include <zephyr/kernel.h>
#include <stdint.h>

namespace nexrx {

class ControlHandler {
public:
  static ControlHandler& instance();
  void process();

private:
  ControlHandler() = default;
};

} // namespace nexrx
