/* SPDX-License-Identifier: MIT
 *
 * ULP-RISC-V program of the self-test (test_ulp in target.cpp): counts its runs and computes a
 * value that needs RV32M (multiply, divide, remainder) from the main CPU's input.
 */
#include <stdint.h>

#include "rtos_ulp.h"

volatile uint32_t ulp_input;
volatile uint32_t ulp_runs;
volatile uint32_t ulp_value;

int main(void) {
    const uint32_t runs = ulp_runs + 1;
    const uint32_t in = ulp_input;
    ulp_value = in * runs + in / 3u + in % 7u;
    ulp_runs = runs;
    return 0;
}
