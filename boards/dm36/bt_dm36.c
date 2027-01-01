// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
#include "config.h"
#if CONFIG_BT
#include "bluetooth/bt_dev.h"
#if CONFIG_BT01
#include "bluetooth/cmd_at/bt_cmd_at_et25.h"
#else
#include "bluetooth/cmd_at/bt_cmd_at_probe.h"
#endif
#include "dm32.h"
#include "hal_time.h"
#include "pins.h"
#include "platform.h"

#define BT_BAUD		115200u
#define BT_UART_MUX	(0xFu << 13)
#define BT_POWER_MAX_MS	2000u

static bool powered;
#if !CONFIG_BT01
static bool query_sent;
static uint32_t power_ms;
#endif
static hrc_link_uart_stats_t uart_stats;

static bool quiet(void)
{
	return !board_radio_is_transmitting() && (board_amp_users() == 0u);
}

static bool supply(bool on)
{
	if (on && !quiet()) {
		return false;
	}
	if (on) {
		hrc_irq_enable(IRQ_UART3, false);
		IO_DIPLEX0 &= ~BT_UART_MUX;
		hrc_link_uart_init(UART3_BASE, IRQ_UART3, BT_BAUD);
		hrc_link_uart_stats(&uart_stats);
		hrc_pin_out(PIN_BT_ENABLE, true);
#if !CONFIG_BT01
		power_ms = hal_millis();
		query_sent = false;
#endif
	} else {
		hrc_pin_out(PIN_BT_ENABLE, false);
		hrc_irq_enable(IRQ_UART3, false);
		hrc_uart_rx_irq(UART3_BASE, false);
		IO_DIPLEX0 |= BT_UART_MUX;
	}
	powered = on;
	return true;
}

static void service(void)
{
	if (!powered) {
		return;
	}
#if !CONFIG_BT01
	// The shared session pauses while the radio is busy. The bench probe must still end.
	if (hal_millis() - power_ms >= BT_POWER_MAX_MS) {
		(void)supply(false);
		bt_dev_task_lock();
		bt_dev_error();
		bt_dev_task_unlock();
		return;
	}
#endif
	// Bound the work per key scan, even if the UART keeps receiving.
	uint8_t bytes[32];
	hrc_link_uart_stats_t stats;
	bt_dev_task_lock();
	hrc_link_uart_stats(&stats);
	size_t n = hrc_link_uart_read(bytes, sizeof(bytes));
#if CONFIG_BT01
	bool ready = true;
#else
	// Enabling the module can cause a framing error before its TX pin settles. Only faults after the query
	// may have damaged the version reply.
	bool ready = query_sent;
#endif
	bool fault = ready && (stats.line_errors != uart_stats.line_errors || stats.overruns != uart_stats.overruns);
	if (fault) {
		bt_dev_error();
	} else if (ready) {
		for (size_t i = 0; i < n; i++) {
			bt_dev_byte(bytes[i]);
		}
	}
	bt_dev_task_unlock();
#if !CONFIG_BT01
	if (fault) {
		(void)supply(false);
	}
#endif
	uart_stats = stats;
}

static bool send(const bt_part_t *parts, uint8_t count)
{
	if (!powered || (!CONFIG_BT01 && !quiet())) {
		return false;
	}
#if !CONFIG_BT01
	// Drop any boot bytes still queued between the last poll and the query.
	uint8_t stale[32];
	bt_dev_task_lock();
	while (hrc_link_uart_read(stale, sizeof(stale)) == sizeof(stale)) {
	}
	hrc_uart_rx_clear(UART3_BASE);
	hrc_link_uart_stats(&uart_stats);
	bt_dev_task_unlock();
#endif
	for (uint8_t i = 0; i < count; i++) {
		if (hrc_link_uart_write(parts[i].p, parts[i].n) != parts[i].n) {
			(void)supply(false);
			bt_dev_task_lock();
			bt_dev_error();
			bt_dev_task_unlock();
			return false;
		}
	}
#if !CONFIG_BT01
	query_sent = true;
#endif
	return true;
}

#if CONFIG_BT_AUDIO
static uint8_t radio_audio(void)
{
	return board_radio_is_transmitting() ? BT_RADIO_TX :
	       board_receive_audio() ? BT_RADIO_RX : BT_RADIO_IDLE;
}

// Received audio always reaches the module: only the radio's own speaker is switched
static void route(uint8_t path, bool local)
{
	hrc_pin_write(PIN_BT_MIC, path == BT_ROUTE_TX);
	board_amp_cut(path == BT_ROUTE_RX && !local);
}
#endif

#if CONFIG_BT01 && CONFIG_BT_AUDIO
// A BT01's voice reaches the transmitter from 6 up, and at 3 not at all. The module's own default, 24, is loud and picks
// up a nearby receiver's speaker (hardware-dm36.md 6.2)
static const uint8_t mic_gains[HAL_BT_GAIN_LEVELS] = { 3, 6, 9, 12, 24 };
#endif

const bt_port_t bt_port = {
#if CONFIG_BT01
	.cmdset = &bt_cmd_at_et25,
#if CONFIG_BT_AUDIO
	.mic_gains = mic_gains,
#endif
#else
	.cmdset = &bt_cmdset_at_probe,
#endif
	.service = service,
	.send = send,
	.supply = supply,
	.quiet = quiet,
#if CONFIG_BT_AUDIO
	.radio_audio = radio_audio,
	.route = route,
	.own_ptt_own_mic = true,
#endif
};
#endif
