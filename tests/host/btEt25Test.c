// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// Copyright (c) 2026 RadioFoundry DM36-BT01 contributors
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "accessory/bt01.h"
#include "accessory/bt01_control.h"
#include "bluetooth/bt_dev.h"
#include "bluetooth/cmd_at/bt_cmd_at_et25.h"

static uint32_t now;
static uint32_t base;
static bool powered;
static bool quiet = true;
static uint8_t sent[BT_SEND_MAX];
static size_t sent_n;

uint32_t hal_millis(void) { return now; }
void bt_dev_task_lock(void) {}
void bt_dev_task_unlock(void) {}

static bool supply(bool on)
{
	powered = on;
	return true;
}

static bool is_quiet(void) { return quiet; }

static bool send(const bt_part_t *parts, uint8_t count)
{
	assert(powered);
	sent_n = 0;
	for (uint8_t i = 0; i < count; i++) {
		assert(sent_n + parts[i].n <= sizeof(sent));
		memcpy(sent + sent_n, parts[i].p, parts[i].n);
		sent_n += parts[i].n;
	}
	return true;
}

static uint8_t radio;		// BT_RADIO_*
static uint8_t routed;		// BT_ROUTE_*
static uint8_t radio_audio(void) { return radio; }
static void route(uint8_t path, bool local) { (void)local; routed = path; }

static const uint8_t mic_gains[HAL_BT_GAIN_LEVELS] = { 3, 6, 9, 12, 24 };

const bt_port_t bt_port = {
	.mic_gains = mic_gains,
	.radio_audio = radio_audio,
	.route = route,
	.own_ptt_own_mic = true,
	.cmdset = &bt_cmd_at_et25,
	.supply = supply,
	.send = send,
	.quiet = is_quiet,
};

static void bytes(const void *data, size_t n)
{
	const uint8_t *p = data;
	for (size_t i = 0; i < n; i++) {
		bt_dev_byte(p[i]);
	}
}

static void text(const char *s)
{
	bytes(s, strlen(s));
}

static void indication(const void *p, size_t n)
{
	char header[24];
	(void)snprintf(header, sizeof(header), "+ADATA:00,%zu\r\n", n);
	text(header);
	bytes(p, n);
	text("\r\n");
}

static void payload(const void *p, size_t n)
{
	uint8_t frame[BT01_CONTROL_HEADER + BT_LINE_KEEP];
	assert(n <= BT_LINE_KEEP);
	bt01_control_header(frame, (uint8_t)n);
	memcpy(frame + BT01_CONTROL_HEADER, p, n);
	indication(frame, n + BT01_CONTROL_HEADER);
}

// The last send was exactly this line
static bool sent_is(const char *line)
{
	return sent_n == strlen(line) && memcmp(sent, line, sent_n) == 0;
}

static uint8_t poll(uint32_t t)
{
	now = base + t;
	return bt_dev_poll(now);
}

// The module can acknowledge the scan, return devices, reject it, or stay silent.
enum { SETUP_OK, SETUP_FOUND, SETUP_REJECTED, SETUP_SILENT };

static const char *level = "AT+MICGAIN=9\r\n";	// what the stored setting asks for: 9 the default

static void start_session(uint32_t t, int answer)
{
	assert(poll(t) == 0 && powered);
	assert(poll(t + 500u) == 0);
	assert(poll(t + 501u) == 0);
	assert(sent_n == strlen("AT+VER?\r\n") && sent_is("AT+VER?\r\n"));
	text("+VER:ET25_BFDZ_V1004\r\n");
	assert(poll(t + 502u) == 0);
	assert(poll(t + 503u) == 0);
	assert(sent_n == strlen("AT+SCAN=1\r\n") && sent_is("AT+SCAN=1\r\n"));
	if (answer == SETUP_OK) {
		text("OK\r\n");
	} else if (answer == SETUP_FOUND) {
		text("+SCAN:DD13B2101B00,200404,-68,ELET_AGHF13DD\r\n");
	} else if (answer == SETUP_REJECTED) {
		text("+ERR:3\r\n");
	}
	assert(poll(t + (answer == SETUP_SILENT ? 1300u : 504u)) == 0);
	hal_bt_status_t st;
	bt_dev_hal.status(&st);
	assert(st.state == HAL_BT_ON && powered);
	// On: the links the module made by itself are asked for (one line per role, no OK)
	assert(sent_n == strlen("AT+CONN?\r\n") && sent_is("AT+CONN?\r\n"));
	text("+CONN:000000000000,AG\r\n+CONN:000000000000,PTTKEYDEVICE\r\n");
	text("+CONN:000000000000,HOSTDEVICE\r\n+CONN:000000000000,SPP\r\n");
	// Then the microphone level, at every start of the module
	assert(poll(t + (answer == SETUP_SILENT ? 1301u : 505u)) == 0);
	assert(sent_is(level));
	text("OK\r\n");
	sent_n = 0;
}

static void start_with(int answer)
{
	base += 10000u;
	now = base;
	bt_dev_init();
	start_session(3000u, answer);
}

static void start(void)
{
	start_with(SETUP_OK);
}

int main(void)
{
	const uint8_t addr[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
	const uint8_t ptt[] = { BT01_ID_KEYS, 1, 0, 0, 0 };
	const uint8_t channel[] = { BT01_ID_BLOCK, 0x2C, 0, BT01_GOTO, 2, 1 };
	const uint8_t zone[] = { BT01_ID_SET, BT01_SET_ZONE, 2, 0 };
	hal_bt_peer_t p;
	uint8_t value;
	start();
	const hal_bt_mic_view_t view = { .zone_size = 8, .pos = 1 };
	bt_dev_hal.mic_view(&view);
	static const char unrelated[] = "+CONN:112233445566,SPP\r\n";
	char other_header[24];
	(void)snprintf(other_header, sizeof(other_header), "+DATA:00,%zu\r\n", sizeof(unrelated) - 1u);
	text(other_header);
	text(unrelated);
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(bt_dev_hal.peers(HAL_BT_LINKED, 0, &p, 1) == 0);
	text("+CONN:112233445566,SPP\r\n");
	payload(ptt, sizeof(ptt));
	assert(bt_dev_hal.peers(HAL_BT_LINKED, 0, &p, 1) == 0);
	uint8_t header[BT01_CONTROL_HEADER];
	bt01_control_header(header, BT01_CONTROL_OPEN_LEN);
	indication(header, sizeof(header));
	assert(bt_dev_hal.peers(HAL_BT_LINKED, 0, &p, 1) == 0);
	indication(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(bt_dev_hal.peers(HAL_BT_LINKED, 0, &p, 1) == 1);
	assert(p.kind == HAL_BT_KIND_MIC && p.uses == 0 && memcmp(p.addr, addr, sizeof(addr)) == 0);
	sent_n = 0;
	payload(ptt, sizeof(ptt));
	payload(channel, sizeof(channel));
	// Nothing to the mic before it is allowed; the opening frame before any address asked for one
	assert(poll(3505) == 0 && sent_n == strlen("AT+CONN?\r\n") && sent_is("AT+CONN?\r\n"));
	text("+CONN:112233445566,SPP\r\n");
	sent_n = 0;
	assert(bt_dev_hal.mic_setting(&value) == HAL_BT_MIC_SET_NONE);
	assert(bt_dev_hal.allow(addr, HAL_BT_USE_PTT));
	payload(ptt, sizeof(ptt));
	assert(poll(3506) == 0);	// the peer has not opened an approved session yet
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(poll(3507) == 0 && sent_n != 0);
	assert(memcmp(sent, "AT+ADATA=01,008\r\nBT\x05", 20) == 0);
	assert(sent[20] == BT01_ID_ACK && sent[21] == BT01_ID_OPEN);
	text("OK\r\n");
	payload(channel, sizeof(channel));
	assert(bt_dev_hal.mic_setting(&value) == HAL_BT_MIC_SET_CHANNEL && value == 2);
	payload(zone, sizeof(zone));
	assert(bt_dev_hal.mic_setting(&value) == HAL_BT_MIC_SET_ZONE && value == 2);
	payload(ptt, sizeof(ptt));
	assert((poll(3508) & BT_KEY_PTT) != 0);
	assert(bt_dev_hal.allow(addr, 0));
	assert(poll(3509) == 0);
	assert(bt_dev_hal.allow(addr, HAL_BT_USE_PTT));
	payload(ptt, sizeof(ptt));
	assert(poll(3510) == 0);
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	payload(ptt, sizeof(ptt));
	assert((poll(3511) & BT_KEY_PTT) != 0);
	text("+DISC:112233445566,SPP\r\n");
	assert(poll(3512) == 0 && bt_dev_hal.peers(HAL_BT_LINKED, 0, &p, 1) == 0);
	text("+CONN:112233445566,SPP\r\n");
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(bt_dev_hal.allow(addr, HAL_BT_USE_PTT));
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	payload(ptt, sizeof(ptt));
	assert((poll(3513) & BT_KEY_PTT) != 0);
	text("+CONN:AABBCCDDEEFF,SPP\r\n");
	assert(poll(3514) == 0 && !powered && bt_dev_hal.peers(HAL_BT_LINKED, 0, &p, 1) == 0);

	start();
	text("+CONN:112233445566,SPP\r\n");
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(bt_dev_hal.allow(addr, HAL_BT_USE_PTT));
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	payload(ptt, sizeof(ptt));
	assert((poll(3505) & BT_KEY_PTT) != 0);
	quiet = false;
	hal_bt_config_t cfg = { .on = false, .mic_gain = HAL_BT_GAIN_LEVELS - 1u };
	level = "AT+MICGAIN=24\r\n";
	bt_dev_hal.config(&cfg);
	cfg.on = true;
	bt_dev_hal.config(&cfg);	// physical power-down is deferred while audio is live
	payload(ptt, sizeof(ptt));
	assert(poll(3506) == 0 && bt_dev_hal.peers(HAL_BT_LINKED, 0, &p, 1) == 0);
	assert(bt_dev_hal.mic_setting(&value) == HAL_BT_MIC_SET_NONE);
	quiet = true;
	assert(poll(6506) == 0 && !powered);

	start();
	text("+CONN:112233445566,SPP\r\n");
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(bt_dev_hal.allow(addr, HAL_BT_USE_PTT));
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	payload(ptt, sizeof(ptt));
	assert((poll(3505) & BT_KEY_PTT) != 0);
	// A header that can't be read loses its bytes, not the link: PTT is let go, the session goes on
	text("+ADATA:00,2x\r\n");
	assert(poll(3506) == 0 && powered);
	payload(ptt, sizeof(ptt));
	assert((poll(3507) & BT_KEY_PTT) != 0);
	// A UART error in the middle of a frame: the same, and so is a line too long to keep
	const uint8_t up[] = { BT01_ID_KEYS, 0, 0, 0, 0 };
	text("+ADATA:00,8\r\nBT");
	bt_dev_error();
	assert(poll(3508) == 0 && powered);
	for (int i = 0; i < 3; i++) {
		text("+ADATA:00,08\r\nBT\x05\x01\r\n");	// what's left of the frame read as a line, then dropped
	}
	char longline[BT_LINE_KEEP + 8];
	memset(longline, 'x', sizeof(longline) - 3u);
	memcpy(longline + sizeof(longline) - 3u, "\r\n", 3u);
	text(longline);
	assert(poll(3509) == 0 && powered);
	payload(ptt, sizeof(ptt));
	assert((poll(3510) & BT_KEY_PTT) != 0);
	payload(up, sizeof(up));
	assert((poll(3511) & BT_KEY_PTT) == 0 && powered);

	// A scan that finds the mic answers with it and no OK; one still under way, not at all
	start_with(SETUP_FOUND);
	start_with(SETUP_SILENT);

	// The radio searches and connects, as captured from the module with the mic on
	const uint8_t mic[6] = { 0xDD, 0x13, 0xB2, 0x10, 0x1B, 0x00 };
	start();
	assert(bt_dev_hal.scan(false));
	assert(poll(3505) == 0 && sent_n == strlen("AT+SCAN=1\r\n") && sent_is("AT+SCAN=1\r\n"));
	text("OK\r\n");
	text("+SCAN:DD13B2101B00,200404,-68,ELET_AGHF13DD\r\n");
	text("+SCAN:000000000000\r\n");
	hal_bt_status_t st;
	bt_dev_hal.status(&st);
	assert(!st.scanning && bt_dev_hal.peers(HAL_BT_FOUND, 0, &p, 1) == 1);
	assert(memcmp(p.addr, mic, sizeof(mic)) == 0 && strcmp(p.name, "ELET_AGHF13DD") == 0);
	sent_n = 0;
	assert(bt_dev_hal.connect(&p));
	assert(poll(3506) == 0 && sent_n == strlen("AT+CONN=DD13B2101B00\r\n") &&
	       sent_is("AT+CONN=DD13B2101B00\r\n"));
	text("OK\r\n");
	text("+CONN:DD13B2101B00,AG\r\n");
	text("+CONN:DD13B2101B00,SPP\r\n");
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(bt_dev_hal.peers(HAL_BT_LINKED, 0, &p, 1) == 1);
	assert(p.kind == HAL_BT_KIND_MIC && memcmp(p.addr, mic, sizeof(mic)) == 0);
	assert(bt_dev_hal.allow(mic, HAL_BT_USE_PTT));
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	payload(ptt, sizeof(ptt));
	assert((poll(3507) & BT_KEY_PTT) != 0);
	text("OK\r\n");	// the answer to the radio's acknowledgement
	// Disconnect ends the link without a restart, and the controls stop at once
	sent_n = 0;
	assert(bt_dev_hal.disconnect(NULL));
	assert(poll(3508) == 0 && sent_n == strlen("AT+DISC=000000000000\r\n") &&
	       sent_is("AT+DISC=000000000000\r\n"));
	assert(bt_dev_hal.peers(HAL_BT_LINKED, 0, &p, 1) == 0);
	text("OK\r\n");
	text("+DISC:DD13B2101B00,SPP\r\n");
	assert(poll(3509) == 0 && powered);
	// A module that refuses to end the link is restarted instead
	sent_n = 0;
	assert(bt_dev_hal.disconnect(NULL));
	assert(poll(3510) == 0 && memcmp(sent, "AT+DISC=", 8) == 0);
	text("+ERROR:1\r\n");
	assert(poll(3511) == 0 && !powered);

	// The module links the mic by itself and says nothing: its data asks for the address, then counts
	start();
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(bt_dev_hal.peers(HAL_BT_LINKED, 0, &p, 1) == 0);
	assert(poll(3600) == 0 && sent_n == strlen("AT+CONN?\r\n") && sent_is("AT+CONN?\r\n"));
	sent_n = 0;
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(poll(3700) == 0 && sent_n == 0);	// asked once, not at every payload
	text("+CONN:DD13B2101B00,AG\r\n+CONN:000000000000,PTTKEYDEVICE\r\n");
	text("+CONN:000000000000,HOSTDEVICE\r\n+CONN:DD13B2101B00,SPP\r\n");
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(bt_dev_hal.peers(HAL_BT_LINKED, 0, &p, 1) == 1);
	assert(p.kind == HAL_BT_KIND_MIC && memcmp(p.addr, mic, sizeof(mic)) == 0);
	assert(bt_dev_hal.allow(mic, HAL_BT_USE_PTT));
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	payload(ptt, sizeof(ptt));
	assert((poll(3800) & BT_KEY_PTT) != 0);

	// A reconnect the module refuses (it holds the mic's hands-free link alone) ends that link and goes again, once
	start();
	hal_bt_peer_t again = { .kind = HAL_BT_KIND_MIC };
	memcpy(again.addr, mic, sizeof(mic));
	assert(bt_dev_hal.connect(&again));
	assert(poll(3505) == 0 && sent_is("AT+CONN=DD13B2101B00\r\n"));
	text("+ERR:2\r\n");
	assert(poll(3506) == 0 && sent_is("AT+DISC=000000000000\r\n"));
	text("OK\r\n+DISC:DD13B2101B00,AG\r\n");
	assert(poll(3507) == 0 && sent_is("AT+CONN=DD13B2101B00\r\n"));
	sent_n = 0;
	text("+ERR:2\r\n");
	assert(poll(3508) == 0 && sent_n == 0 && powered);	// once only

	// A power cycle forgets the old hands-free link and grants the next link its own retry.
	text("+CONN:DD13B2101B00,AG\r\n");
	const hal_bt_config_t disabled = { .on = false }, enabled = { .on = true };
	bt_dev_hal.config(&disabled);
	assert(poll(4500) == 0 && !powered);
	bt_dev_hal.config(&enabled);
	level = "AT+MICGAIN=3\r\n";	// its mic_gain is the lowest
	start_session(5000, SETUP_OK);
	assert(poll(16000) == 0 && sent_n == 0);
	text("+CONN:DD13B2101B00,AG\r\n");
	assert(poll(25999) == 0 && sent_n == 0);
	assert(poll(26000) == 0 && sent_is("AT+DISC=000000000000\r\n"));
	text("OK\r\n+DISC:DD13B2101B00,AG\r\n");
	assert(poll(26001) == 0 && sent_is("AT+CONN=DD13B2101B00\r\n"));

	// A failed startup scan does not prevent the detected module from taking a connection.
	start_with(SETUP_REJECTED);
	assert(bt_dev_hal.connect(&again));
	assert(poll(3505) == 0 && sent_is("AT+CONN=DD13B2101B00\r\n"));

	// The core calls a paired mic twice: the second call, while its SPP link follows the hands-free one, isn't sent
	start();
	assert(bt_dev_hal.connect(&again));
	assert(poll(3505) == 0 && sent_is("AT+CONN=DD13B2101B00\r\n"));
	text("OK\r\n+CONN:DD13B2101B00,AG\r\n");
	sent_n = 0;
	assert(bt_dev_hal.connect(&again));
	assert(poll(3506) == 0 && sent_n == 0);
	text("+CONN:DD13B2101B00,SPP\r\n");
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(bt_dev_hal.peers(HAL_BT_LINKED, 0, &p, 1) == 1 && p.kind == HAL_BT_KIND_MIC);
	assert(bt_dev_hal.connect(&again));
	assert(poll(9000) == 0 && sent_n == 0);	// linked: not called again
	// A second call while the hands-free link waits for its SPP link isn't sent
	text("+DISC:DD13B2101B00,SPP\r\n+CONN:DD13B2101B00,AG\r\n");
	assert(bt_dev_hal.connect(&again));
	assert(poll(13001) == 0 && sent_n == 0);

	// As captured: the hands-free link comes up, the core calls again 6 s after its first call, and SPP is late
	start();
	assert(bt_dev_hal.connect(&again));
	assert(poll(3505) == 0 && sent_is("AT+CONN=DD13B2101B00\r\n"));
	text("OK\r\n");
	assert(poll(6000) == 0);
	text("+CONN:DD13B2101B00,AG\r\n");
	sent_n = 0;
	assert(bt_dev_hal.connect(&again));
	assert(poll(9505) == 0 && sent_n == 0);	// 3.5 s after the hands-free link: not called, not ended
	// No SPP link after the wait: ended and called once more
	assert(poll(16100) == 0 && sent_is("AT+DISC=000000000000\r\n"));
	text("OK\r\n+DISC:DD13B2101B00,AG\r\n");
	assert(poll(16101) == 0 && sent_is("AT+CONN=DD13B2101B00\r\n"));
	text("OK\r\n+CONN:DD13B2101B00,AG\r\n");
	sent_n = 0;
	assert(poll(30000) == 0 && sent_n == 0);	// once only
	text("+CONN:DD13B2101B00,SPP\r\n");
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(bt_dev_hal.peers(HAL_BT_LINKED, 0, &p, 1) == 1 && p.kind == HAL_BT_KIND_MIC);

	// The poll's time is read before the module's bytes are, so a byte can be a millisecond newer than the poll that
	// checks it: neither the message under way nor a held PTT is dropped, and a new hands-free link isn't ended
	start();
	assert(bt_dev_hal.connect(&again));
	assert(poll(3505) == 0);
	now = base + 3507;
	text("OK\r\n+CONN:DD13B2101B00,AG\r\n");
	sent_n = 0;
	assert(bt_dev_poll(base + 3506) == 0 && sent_n == 0);
	text("+CONN:DD13B2101B00,SPP\r\n");
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(bt_dev_hal.allow(mic, HAL_BT_USE_PTT));
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	payload(ptt, sizeof(ptt));
	assert((poll(3520) & BT_KEY_PTT) != 0);
	now = base + 3522;
	text("+ADA");
	assert((bt_dev_poll(base + 3521) & BT_KEY_PTT) != 0);
	text("TA:00,8\r\nBT\x05");
	assert((bt_dev_poll(base + 3521) & BT_KEY_PTT) != 0);
	bytes(up, sizeof(up));
	text("\r\n");
	assert((poll(3530) & BT_KEY_PTT) == 0 && powered);	// the release it carried arrived whole

	// Audio: the link opens 3 s after the session began and stays open; the BT01's PTT takes its microphone, the
	// radio's own PTT the radio's. Nothing goes to the device until the module says the link is up
	const uint8_t release[] = { BT01_ID_KEYS, 0, 0, 0, 0 };
	start();
	text("+CONN:DD13B2101B00,AG\r\n+CONN:DD13B2101B00,SPP\r\n");
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(bt_dev_hal.allow(mic, HAL_BT_USE_PTT | HAL_BT_USE_AUDIO));
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	bool asked = false;
	for (uint32_t t = 3510; t < 6400; t += 10) {
		(void)poll(t);
		text("OK\r\n");
		assert(!sent_is("AT+AUDIO=1\r\n"));
	}
	for (uint32_t t = 6400; t < 7600 && !asked; t += 10) {
		(void)poll(t);
		asked = sent_is("AT+AUDIO=1\r\n");
		text("OK\r\n");
	}
	assert(asked);
	radio = BT_RADIO_RX;
	(void)poll(7610);
	assert(routed == BT_ROUTE_NONE);	// not up yet
	text("+AUDIO:1\r\n");
	(void)poll(7620);
	assert(routed == BT_ROUTE_RX);
	radio = BT_RADIO_TX;			// the radio's own PTT
	(void)poll(7630);
	assert(routed == BT_ROUTE_NONE);
	radio = BT_RADIO_IDLE;
	(void)poll(7640);
	payload(ptt, sizeof(ptt));
	assert((poll(7650) & BT_KEY_PTT) != 0 && routed == BT_ROUTE_NONE);
	radio = BT_RADIO_TX;
	(void)poll(7660);
	assert(routed == BT_ROUTE_TX);
	payload(release, sizeof(release));
	assert((poll(7670) & BT_KEY_PTT) == 0 && routed == BT_ROUTE_TX);	// to the transmission's end
	text("+AUDIO:0\r\n");
	(void)poll(7680);
	assert(routed == BT_ROUTE_NONE);	// the link dropped: the radio's own microphone
	text("+AUDIO:1\r\n");
	radio = BT_RADIO_RX;
	(void)poll(7690);
	assert(routed == BT_ROUTE_RX);
	text("+DISC:DD13B2101B00,SPP\r\n");
	(void)poll(7700);
	assert(routed == BT_ROUTE_NONE);
	// Bluetooth off during a reception gives the radio its speaker back
	text("+CONN:DD13B2101B00,SPP\r\n");
	payload(BT01_CONTROL_OPEN, BT01_CONTROL_OPEN_LEN);
	assert(bt_dev_hal.allow(mic, HAL_BT_USE_PTT | HAL_BT_USE_AUDIO));
	text("+AUDIO:1\r\n");
	(void)poll(7710);
	assert(routed == BT_ROUTE_RX);
	const hal_bt_config_t audio_off = { .on = false };
	bt_dev_hal.config(&audio_off);
	(void)poll(7720);
	(void)poll(7730);
	assert(routed == BT_ROUTE_NONE);
	radio = BT_RADIO_IDLE;
	const hal_bt_config_t audio_on = { .on = true };
	bt_dev_hal.config(&audio_on);

	// Off from power-on: the module is found, then powered down, so the menu can turn Bluetooth on
	// The core gives the stored setting after the device layer started, as on the radio
	hal_bt_config_t off = { .on = false };
	base += 10000u;
	now = base;
	bt_dev_init();
	bt_dev_hal.config(&off);
	assert(poll(3000) == 0 && powered);
	assert(poll(3500) == 0);
	assert(poll(3501) == 0 && memcmp(sent, "AT+VER?\r\n", 9) == 0);
	text("+VER:ET25_BFDZ_V1004\r\n");
	assert(poll(3502) == 0 && !powered);
	bt_dev_hal.status(&st);
	assert(st.present && st.state == HAL_BT_OFF);
	assert(poll(9000) == 0 && !powered);	// asked once, not again
	bt_dev_hal.status(&st);
	assert(st.present && st.state == HAL_BT_OFF);
	hal_bt_config_t on = { .on = true };
	bt_dev_hal.config(&on);
	assert(poll(9001) == 0 && powered);
	puts("btEt25Test: PASSED");
	return 0;
}
