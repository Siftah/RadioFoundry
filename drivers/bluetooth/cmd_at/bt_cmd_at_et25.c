// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The RadioFoundry Authors
// Copyright (c) 2026 RadioFoundry DM36-BT01 contributors
#include "config.h"
#if CONFIG_BT && CONFIG_BT01
#include "accessory/bt01_control.h"
#include "bluetooth/bt_cmdset.h"
#include "bluetooth/bt_spkmic.h"
#include "hal_time.h"
#include "bt_at.h"
#include "bt_cmd_at_et25.h"

#define ET25_BOOT_MS 500u
#define ET25_REPLY_MS 750u
#define ET25_SPP_PAYLOAD 1u
#define ET25_DISCARD_PAYLOAD 2u
#define ET25_LOOKS 3u
#define ET25_SPP_WAIT_MS 10000u	// the mic's SPP link follows its hands-free one within this (seen > 3 s)
#define ET25_AUDIO_MS 3000	// the audio link asked for this long after the session began, and again if it isn't up
#define ET25_CONN_Q_MS 2000u	// how often a link without an address is asked about again

// Requests once the module is on: the radio searches and connects, the mic only answers (its classic link and SPP
// come up together). Asked and taken under the device layer's lock, so plain bits do (no 16-bit atomics on every
// core)
enum { ET25_DO_DISC = 1u, ET25_DO_SCAN = 2u, ET25_DO_CONN = 4u, ET25_DO_CONN_Q = 8u, ET25_DO_MICGAIN = 16u };

static bool fault;
static bool closing;
static bool disc_sent;
static bool conn_sent, conn_again;	// AT+CONN= awaits its answer; refused once, it goes again after AT+DISC
static uint8_t classic[6];	// the classic (hands-free) link's device, all zero none
static uint32_t classic_ms;	// when it came up
static bool probed;	// asked AT+VER? since power-on: the menu offers Bluetooth only with a module found
static uint8_t looks;	// starts to ask it with Bluetooth off (a UART fault starts again, ET25_LOOKS at most)
static uint8_t want;
static uint8_t conn_addr[6];
static uint8_t mic_level;	// AT+MICGAIN: what the module sends on to the radio of the linked microphone
static bt01_control_rx_t record;
static uint8_t control[BT_LINE_KEEP];
static uint32_t uart_ms, record_ms, conn_q_ms;
static bool conn_q_asked;
#if CONFIG_BT_AUDIO
static uint8_t audio_want;	// BT_AUDIO_* the device layer wants: BT_AUDIO_LINK is all this module needs
static uint32_t audio_ms;	// when AT+AUDIO last went out, or the session began
#endif

// ms went by since at. Signed: a byte read during a poll is stamped later than the poll's own time (now)
static bool past(uint32_t now, uint32_t at, int32_t ms)
{
	return (int32_t)(now - at) >= ms;
}

static void reset_requests(void)
{
	disc_sent = conn_sent = conn_again = false;
	memset(classic, 0, sizeof(classic));
	memset(conn_addr, 0, sizeof(conn_addr));
	classic_ms = 0;
	want = 0;
}

static void end_peer(bt_t *b)
{
	bt_release(b);
	b->detents = 0;
	b->data_link = false;
	b->data_uses = 0;
	b->data_kind = HAL_BT_KIND_OTHER;
	b->mic_session = false;
	b->audio = false;
	record = (bt01_control_rx_t){ 0 };
	memset(b->data_addr, 0, sizeof(b->data_addr));
	conn_q_asked = false;
	b->link_gen++;
	bt_spkmic_init();
}

static int8_t init(bt_session_t *s, bt_t *b, bool fitted, bool on, uint8_t steps, uint32_t now)
{
	(void)b;
	(void)on;
	(void)steps;
	fault = closing = probed = false;
	looks = 0;
	reset_requests();
	bt_session_go(s, fitted ? BT_S_CUT : BT_S_ABSENT, 0, now);
	return 0;
}

// The module restarted by itself: everything it held is gone, and it is set up again
static void error(bt_t *b)
{
	bt_error(b);
	end_peer(b);
	fault = true;
}

// Bytes were lost (a UART error, a line too long or cut, a payload that stopped short): what was under way is dropped
// and whatever the mic held let go. The link and its session stay, so a burst of keys doesn't end the link
static void lost(bt_t *b)
{
	bt_error(b);
	record = (bt01_control_rx_t){ 0 };
	bt_spkmic_release();
}

static void disable(bt_t *b)
{
	bt_error(b);
	end_peer(b);
	closing = probed;	// not yet asked: the module is found first (tick), then powered down
}

static uint16_t payload_length(const char *s)
{
	uint16_t n = 0;
	for (; *s != '\0'; s++) {
		if (*s < '0' || *s > '9') {
			return 0;
		}
		n = (uint16_t)(n * 10u + (uint16_t)(*s - '0'));
		if (n > BT_SEND_MAX) {
			return 0;
		}
	}
	return n;
}

// The device's hands-free link came up a moment ago: its SPP link follows by itself
static bool spp_coming(const uint8_t addr[6])
{
	return memcmp(classic, addr, 6u) == 0 && hal_millis() - classic_ms < ET25_SPP_WAIT_MS;
}

static void line(bt_t *b)
{
	const char *s = b->line;
	b->lines++;
	if (bt_starts(s, "+VER:ET25_BFDZ_V") && s[16] != '\0') {
		bt_copy(b->module_ver, sizeof(b->module_ver), s + 5, strlen(s + 5));
		b->present = true;
		bt_reply(b, BT_R_VER);
	} else if (strcmp(s, "OK") == 0) {
		disc_sent = conn_sent = false;
		bt_reply(b, BT_R_OK);
	} else if (bt_starts(s, "+ERR") || strcmp(s, "ERR") == 0) {
		if (disc_sent) {
			closing = true;	// the link wouldn't end: a restart ends it
			disc_sent = false;
		} else if (conn_sent && !conn_again && !spp_coming(conn_addr)) {
			// Refused: the module may hold the mic's hands-free link alone (it relinked that by itself). Ended,
			// the mic is called again, once
			conn_again = true;
			want |= ET25_DO_DISC | ET25_DO_CONN;
		}
		conn_sent = false;
		bt_reply(b, BT_R_ERR);
	} else if (bt_named(s, "+AUDIO")) {
		b->audio = s[7] == '1';
	} else if (bt_named(s, "+SCAN")) {
		bt_at_scan_line(b, s + 6);
		bt_reply(b, BT_R_OK);	// a scan that finds devices answers with them, no OK
	} else if (bt_named(s, "+CONN")) {
		uint8_t addr[6];
		bt_reply(b, BT_R_OK);	// AT+CONN? answers with one line per role, no OK
		if (!bt_addr(s + 6, addr) || bt_addr_zero(addr)) {
			return;
		}
		if (strlen(s) != 22u || strcmp(s + 18, ",SPP") != 0) {
			if (memcmp(classic, addr, sizeof(addr)) != 0) {
				memcpy(classic, addr, sizeof(addr));
				classic_ms = hal_millis();
			}
			return;
		}
		if (!bt_addr_zero(b->data_addr) && memcmp(b->data_addr, addr, sizeof(addr)) != 0) {
			// The payload header does not identify its sender. End the session rather than guess.
			end_peer(b);
			closing = true;
		}
		if (!closing) {
			memcpy(b->data_addr, addr, sizeof(addr));
			conn_again = false;
		}
	} else if (strcmp(s, "+READY") == 0 && b->present) {
		error(b);
	} else if (bt_named(s, "+DISC")) {
		// Treat any disconnect as a loss of the control link.
		end_peer(b);
		memset(classic, 0, sizeof(classic));
	} else if (bt_starts(s, "+ADATA:") || bt_starts(s, "+DATA:")) {
		const char *comma = strchr(s, ',');
		uint16_t n = comma != NULL ? payload_length(comma + 1) : 0u;
		if (n != 0u) {
			// Other module channels also deliver raw bytes. Consume their lengths without interpreting the data.
			b->in = bt_starts(s, "+ADATA:00,") ? ET25_SPP_PAYLOAD : ET25_DISCARD_PAYLOAD;
			b->payload = n;
		} else {
			lost(b);
		}
	}
}

static void control_byte(bt_t *b, uint8_t c)
{
	if (fault || closing) {
		return;
	}
	if (bt_addr_zero(b->data_addr)) {
		// A link the module made or took without a +CONN line: its address is asked for, its data dropped till then
		if (!conn_q_asked || uart_ms - conn_q_ms >= ET25_CONN_Q_MS) {
			want |= ET25_DO_CONN_Q;
			conn_q_asked = true;
			conn_q_ms = uart_ms;
		}
		return;
	}
	record_ms = uart_ms;
	if (!bt01_control_rx(&record, control, sizeof(control), c)) {
		return;
	}
	bool open = record.length == BT01_CONTROL_OPEN_LEN && memcmp(control, BT01_CONTROL_OPEN, record.length) == 0;
	if (open && !b->data_link) {
		b->data_kind = HAL_BT_KIND_MIC;
		b->data_link = true;
		b->link_gen++;
#if CONFIG_BT_AUDIO
		audio_ms = uart_ms;
#endif
	}
	// Discover the peer from its opening frame, but do not deliver any controls until it is approved.
	if (b->data_link && (b->data_uses & HAL_BT_USE_PTT) != 0u &&
	    (open || (b->mic_session && control[0] != 0x01)) && b->mic_bin != NULL) {
		b->mic_bin(control, record.length, record.length);
		b->mic_session = true;
	}
}

static void byte(bt_t *b, uint8_t c)
{
	uart_ms = hal_millis();
	if (b->in != BT_IN_LINE) {
		if (b->in == ET25_SPP_PAYLOAD) {
			control_byte(b, c);
		}
		if (++b->n == b->payload) {
			b->n = 0;
			b->in = BT_IN_LINE;
		}
		return;
	}
	if (c == '\n') {
		uint16_t n = b->n;
		bool cr = n != 0u && n < BT_LINE_KEEP && b->line[n - 1u] == '\r';
		if (n >= BT_LINE_KEEP || !bt_line_end(b) || strlen(b->line) != (size_t)n - cr) {
			lost(b);
		} else {
			line(b);
		}
	} else {
		bt_line_add(b, c);
	}
}

static void stall(bt_t *b, uint32_t now)
{
	if (((b->in != BT_IN_LINE || b->n != 0) && past(now, uart_ms, 250)) ||
	    (record.field != 0u && past(now, record_ms, 250))) {
		lost(b);
	}
}

static bt_do_t tick(bt_session_t *s, bt_t *b, bool on, bool stored, uint32_t now)
{
	(void)stored;
	const bt_do_t idle = { NULL, -1 };
	const bt_do_t off = { NULL, 0 };
	// Off from power-on: the module is still asked once, then powered down
	bool look = !on && !probed && !fault && looks < ET25_LOOKS &&
		    (s->state == BT_S_OFF || s->state == BT_S_CUT || s->state == BT_S_BOOT || s->state == BT_S_PROBE);
	if ((!on && !look) || fault || closing) {
		if (!on && s->state == BT_S_OFF && !fault && !closing) {
			return idle;
		}
		end_peer(b);
		bt_session_go(s, BT_S_OFF, 0, now);
		fault = closing = false;
		reset_requests();
		return off;
	}
	switch (s->state) {
	case BT_S_OFF:
	case BT_S_CUT:
		reset_requests();	// no connection can carry over into a new module boot
		b->present = false;
		b->module_ver[0] = '\0';
		b->n = 0;
		b->in = BT_IN_LINE;
		if (!on) {
			looks++;
		}
		bt_session_go(s, BT_S_BOOT, 0, now);
		return (bt_do_t){ NULL, 1 };
	case BT_S_BOOT:
		if (now - s->t >= ET25_BOOT_MS) {
			bt_session_go(s, BT_S_PROBE, 0, now);
		}
		break;
	case BT_S_PROBE:
	case BT_S_SETUP:
		if (!s->sent) {
			s->mark = b->replies;
			s->sent = true;
			s->t = now;
			return (bt_do_t){ s->state == BT_S_PROBE ? BT_AT_PROBE : "AT+SCAN=1\r\n", -1 };
		}
		if (s->state == BT_S_PROBE && b->present) {
			probed = true;
			if (!on) {
				bt_session_go(s, BT_S_OFF, 0, now);
				return off;
			}
			bt_session_go(s, BT_S_SETUP, 0, now);
		} else if (s->state == BT_S_SETUP) {
			// The version probe already found the module. A busy or rejected scan doesn't undo that.
			if ((s->mark != b->replies && (b->reply == BT_R_OK || b->reply == BT_R_ERR)) ||
			    now - s->t >= ET25_REPLY_MS) {
				bt_session_go(s, BT_S_ON, 0, now);
			}
		} else if ((s->mark != b->replies && b->reply == BT_R_ERR) || now - s->t >= ET25_REPLY_MS) {
			probed = true;
			end_peer(b);
			bt_session_go(s, BT_S_ABSENT, 0, now);
			return off;
		}
		break;
	case BT_S_ON:
		if (!bt_addr_zero(classic) && bt_addr_zero(b->data_addr) && !conn_again &&
		    past(now, classic_ms, ET25_SPP_WAIT_MS)) {
			// The hands-free link alone: ended and called again, once, for its SPP link too
			memcpy(conn_addr, classic, 6u);
			conn_again = true;
			want |= ET25_DO_DISC | ET25_DO_CONN;
		}
		break;
	default:
		break;
	}
	return idle;
}

#if CONFIG_BT_AUDIO
// The audio link as wanted: open while the mic's session is up. The module's line in and out stay on by themselves
// (SPKEN and MICEN read 1), so the link is the only switch
static uint8_t audio_line(const bt_t *b, char *out)
{
	bool open = (audio_want & BT_AUDIO_LINK) != 0u;
	uint32_t now = hal_millis();
	if (open == b->audio || bt_addr_zero(classic) || !b->mic_session || !past(now, audio_ms, ET25_AUDIO_MS)) {
		return 0;
	}
	audio_ms = now;
	return bt_ctl_put(out, 0, open ? "AT+AUDIO=1" : "AT+AUDIO=0");
}
#endif

static uint8_t request(bt_t *b, char *out, bool audio_only)
{
	char hex[13];
	uint8_t k;
	uint8_t what = audio_only ? 0u : (uint8_t)(want & -want);	// the lowest asked
	want &= (uint8_t)~what;
	switch (what) {
	case ET25_DO_DISC:
		k = bt_ctl_put(out, 0, "AT+DISC=000000000000");
		disc_sent = true;
		break;
	case ET25_DO_SCAN:
		b->scan_n = 0;
		b->scanning = true;
		k = bt_ctl_put(out, 0, "AT+SCAN=1");
		break;
	case ET25_DO_CONN_Q: k = bt_ctl_put(out, 0, "AT+CONN?"); break;
	case ET25_DO_MICGAIN: k = bt_ctl_num(out, bt_ctl_put(out, 0, "AT+MICGAIN="), mic_level); break;
	case ET25_DO_CONN:
		bt_addr_text(conn_addr, hex);
		k = bt_ctl_put(out, bt_ctl_put(out, 0, "AT+CONN="), hex);
		conn_sent = true;
		break;
	default:
#if CONFIG_BT_AUDIO
		k = audio_line(b, out);
#else
		k = 0;
#endif
		if (k == 0u) {
			return 0;
		}
		break;
	}
	out[k++] = '\r';
	out[k++] = '\n';
	return k;
}

static bool ask(bt_t *b, uint8_t what, const hal_bt_peer_t *p, uint8_t v)
{
	switch (what) {
	case BT_ASK_MIC_LEVEL:
		mic_level = v;
		want |= ET25_DO_MICGAIN;
		return true;
#if CONFIG_BT_AUDIO
	case BT_ASK_AUDIO: audio_want = v; return true;
#endif
	case BT_ASK_SEARCH: want |= ET25_DO_SCAN; return true;
	case BT_ASK_CONNECT:
		if (p == NULL || p->kind == HAL_BT_KIND_PTT || bt_addr_zero(p->addr)) {
			return false;
		}
		if (memcmp(p->addr, b->data_addr, 6u) == 0 || spp_coming(p->addr)) {
			return true;	// linked, or its SPP link on the way: a second call is refused (+ERR:2)
		}
		memcpy(conn_addr, p->addr, 6u);
		conn_again = false;
		want |= ET25_DO_CONN;
		return true;
	case BT_ASK_DISCONNECT:
		if (p != NULL && memcmp(p->addr, b->data_addr, 6u) != 0) {
			return false;
		}
		end_peer(b);
		want |= ET25_DO_DISC;
		return true;
	case BT_ASK_SET_UP:
		want |= ET25_DO_CONN_Q;	// a link the module made by itself while it started
		return true;
	default: return false;
	}
}

static uint8_t data_ready(const bt_t *b)
{
	return !fault && !closing && b->data_link && b->mic_session && (b->data_uses & HAL_BT_USE_PTT) != 0u ?
	       BT_DATA_OK : BT_DATA_NONE;
}

static uint8_t data_head(bt_t *b, uint8_t to, uint16_t n, char *head)
{
	(void)to;
	uint8_t length = bt_at_tunnel_header(b, head, false, 1u, (uint16_t)(n + BT01_CONTROL_HEADER));
	bt01_control_header((uint8_t *)head + length, (uint8_t)n);
	return (uint8_t)(length + BT01_CONTROL_HEADER);
}

const bt_cmdset_t bt_cmd_at_et25 = {
	.lacks = HAL_BT_CAP_LE | HAL_BT_CAP_NAME | HAL_BT_CAP_PIN | HAL_BT_CAP_SPK_LEVEL | HAL_BT_CAP_DATA,
	.audio_held = true,
	.mic_end = "\r\n",
	.line_end = "\r\n",
	.init = init,
	.byte = byte,
	.error = lost,
	.stall = stall,
	.tick = tick,
	.request = request,
	.ask = ask,
	.data_ready = data_ready,
	.data_head = data_head,
	.disable = disable,
};
#endif
