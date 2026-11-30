// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

// Bounded 196-byte bidirectional RF load diagnostic. It does not carry audio.
#ifdef __cplusplus
extern "C" {
#endif

esp_err_t espnow_probe_start(const uint8_t peer[6], bool echo, uint32_t duration_ms);
void espnow_probe_stop(void);
void espnow_probe_print(void);

#ifdef __cplusplus
}
#endif
