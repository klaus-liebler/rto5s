// SPDX-License-Identifier: MIT
//
// The MPU of the Cortex-M7: the ARMv7-M PMSA the Cortex-M4 has too (cm4/mpu.hpp), as cm7::mpu.
#pragma once

#include "rtos/port/cm4/mpu.hpp"

namespace rtos::port::cm7 {
namespace mpu = cm4::mpu;
}
