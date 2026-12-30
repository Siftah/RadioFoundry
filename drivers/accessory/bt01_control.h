// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// Copyright (c) 2026 RadioFoundry DM36-BT01 contributors
#ifndef BT01_CONTROL_H
#define BT01_CONTROL_H

#include <stdbool.h>
#include <stdint.h>

// An explicit opening frame for the experimental control-only SPP link.
// The remainder of the session uses the normal BT01 frames.
#define BT01_CONTROL_OPEN "\x01" "RFCTL COM MODE"
#define BT01_CONTROL_OPEN_LEN (sizeof(BT01_CONTROL_OPEN) - 1u)
#define BT01_CONTROL_HEADER 3u
#define BT01_CONTROL_MAX 200u

typedef struct {
	uint8_t field, length, used;
} bt01_control_rx_t;

static inline void bt01_control_header(uint8_t out[BT01_CONTROL_HEADER], uint8_t length)
{
	out[0] = 'B';
	out[1] = 'T';
	out[2] = length;
}

// SPP is a byte stream; the module's individual UART indications can split or combine these records.
static inline bool bt01_control_rx(bt01_control_rx_t *r, uint8_t *payload, uint8_t capacity, uint8_t byte)
{
	switch (r->field) {
	case 0:
		r->field = byte == 'B' ? 1u : 0u;
		return false;
	case 1:
		r->field = byte == 'T' ? 2u : byte == 'B' ? 1u : 0u;
		return false;
	case 2:
		r->used = 0;
		r->length = byte;
		r->field = byte != 0u && byte <= capacity ? 3u : 0u;
		return false;
	default:
		payload[r->used++] = byte;
		if (r->used == r->length) {
			r->field = 0;
			return true;
		}
		return false;
	}
}

#endif
