// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
// Enqueue one click (1 = key press, 2 = long press). Safe from any thread; returns false if disabled/closing.
bool baldur_haptics_click(uint32_t kind);
#ifdef __cplusplus
}
#endif
