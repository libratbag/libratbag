/*
 * Copyright © 2026 Kevin Joyce
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

/*
 * Driver for the Redragon Sniper Pro M801P-RGB gaming mouse
 * (wired usb:25a7:fa0a, wireless receiver usb:25a7:fa09).
 *
 * The mouse uses a 17-byte HID feature report (ID 0x08, usage page 0xff02)
 * for requests and replies with a 17-byte HID input report (ID 0x09, usage
 * page 0xff01) echoing the request header and payload. Both packets and
 * onboard memory records end with a checksum byte:
 *     (0x55 - sum(preceding bytes)) & 0xff
 *
 * Request format:
 *   08 08 00 AH AL N            read N (<= 10) bytes from address AH:AL
 *   08 07 00 AH AL N <data>     write N (<= 10) bytes to address AH:AL
 *
 * Onboard memory map (active profile):
 *   0x00          report rate divisor (1000 / Hz), checksum
 *   0x02          number of enabled DPI stages (1..5), checksum
 *   0x04          active DPI stage (0..4, 0-indexed), checksum
 *   0x0c          5 DPI presets: raw_x, raw_y, 0x00, checksum (PAW3335 codes)
 *   0x2c          DPI indicator RGB colors (4 bytes each)
 *   0x54          logo LED RGB color (R, G, B, checksum)
 *   0x58          logo LED mode (0=off, 1=on, 2=breathing, 3=cycle), checksum
 *   0x5a          logo LED brightness (0..255), checksum
 *   0x5c          logo LED speed (1..5), checksum
 *   0x60          button records (4 bytes each: type, p1, p2, checksum)
 *   0xa0          bottom underglow strip (7 bytes):
 *                 mode (0=streaming/cycle, 1=breathing, 2=steady/on, 4=off),
 *                 R, G, B, speed, brightness, checksum
 *   0x100 + 0x20 * rec
 *                 key sequence for type 0x05 button record:
 *                 count, count * (kind, code_lo, code_hi), checksum
 *   0x300 + 0x180 * slot
 *                 macro slot (0..14): name_len, UTF-16LE name (30 bytes total),
 *                 BE16 event_count, count * (kind, code_lo, code_hi, BE16 delay_ms),
 *                 checksum over event_count and events
 */

#include "config.h"

#include <errno.h>
#include <linux/input-event-codes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "libratbag-hidraw.h"
#include "libratbag-private.h"

#define M801P_REPORT_REQUEST	0x08
#define M801P_REPORT_ANSWER	0x09
#define M801P_REPORT_SIZE	17

#define M801P_CMD_WRITE		0x07
#define M801P_CMD_READ		0x08
#define M801P_CHUNK_MAX		10
#define M801P_RETRIES		3

#define M801P_NUM_PROFILES	1
#define M801P_NUM_RESOLUTIONS	5
#define M801P_NUM_BUTTONS	9
#define M801P_NUM_LEDS		2

#define M801P_ADDR_REPORT_RATE		0x00
#define M801P_ADDR_DPI_COUNT		0x02
#define M801P_ADDR_ACTIVE_DPI		0x04
#define M801P_ADDR_DPI			0x0c
#define M801P_ADDR_LED_COLOR		0x54
#define M801P_ADDR_LED_MODE		0x58
#define M801P_ADDR_LED_BRIGHTNESS	0x5a
#define M801P_ADDR_LED_SPEED		0x5c
#define M801P_ADDR_RECORDS		0x60
#define M801P_ADDR_STRIP		0xa0
#define M801P_STRIP_SIZE		7
#define M801P_SETTINGS_SIZE		0xa8

#define M801P_ADDR_SLOTS		0x100
#define M801P_SLOT_SIZE			0x20
#define M801P_SLOT_MAX_EVENTS		6

#define M801P_ADDR_MACROS		0x300
#define M801P_MACRO_SIZE		0x180
#define M801P_MACRO_COUNT		15
#define M801P_MACRO_NAME_SIZE		0x1e
#define M801P_MACRO_MAX_EVENTS		((M801P_MACRO_SIZE - M801P_MACRO_NAME_SIZE - 3) / 5)
#define M801P_MACRO_DEFAULT_DELAY_MS	3

#define M801P_DPI_MIN		100
#define M801P_DPI_STEP		100

#define M801P_LED_SPEED_MIN	1
#define M801P_LED_SPEED_MAX	5

#define M801P_LAST_ORDINARY_KEY	0x73

#define M801P_EVENT_DOWN	0x80
#define M801P_EVENT_UP		0x40
#define M801P_EVENT_KIND(k_)	((k_) & 0x0f)
#define M801P_EVENT_RELEASE(k_)	(M801P_EVENT_KIND(k_) | M801P_EVENT_UP)

enum m801p_record_type {
	M801P_TYPE_DISABLED = 0x00,
	M801P_TYPE_MOUSE = 0x01,
	M801P_TYPE_DPI = 0x02,
	M801P_TYPE_SCROLL = 0x03,
	M801P_TYPE_FIRE = 0x04,
	M801P_TYPE_SEQUENCE = 0x05,
	M801P_TYPE_MACRO = 0x06,
	M801P_TYPE_REPORT_RATE_SWITCH = 0x07,
	M801P_TYPE_LED_TOGGLE = 0x08,
	M801P_TYPE_PROFILE_SWITCH = 0x09,
};

enum m801p_dpi_func {
	M801P_DPI_CYCLE = 0x01,
	M801P_DPI_UP = 0x02,
	M801P_DPI_DOWN = 0x03,
};

enum m801p_scroll_func {
	M801P_SCROLL_UP = 0x01,
	M801P_SCROLL_DOWN = 0x02,
};

#define M801P_DOUBLECLICK_INTERVAL	0x32
#define M801P_DOUBLECLICK_COUNT		0x02

enum m801p_event_kind {
	M801P_EVENT_MODIFIER = 0x80,
	M801P_EVENT_KEY = 0x81,
	M801P_EVENT_CONSUMER = 0x82,
	M801P_EVENT_MOUSE = 0x84,
};

enum m801p_led_mode {
	M801P_LED_OFF = 0x00,
	M801P_LED_STEADY = 0x01,
	M801P_LED_BREATHING = 0x02,
	M801P_LED_NEON = 0x03,
};

enum m801p_strip_mode {
	M801P_STRIP_STREAMING = 0x00,
	M801P_STRIP_BREATHING = 0x01,
	M801P_STRIP_STEADY = 0x02,
	M801P_STRIP_OFF = 0x04,
};

/*
 * Bottom underglow strip speed tables (index 0 = slowest, index 9 = fastest),
 * matching the vendor software lookup tables.
 */
static const uint8_t m801p_strip_stream_speeds[] = {
	0x2d, 0x28, 0x23, 0x1e, 0x19, 0x13, 0x0f, 0x0a, 0x05, 0x03,
};

static const uint8_t m801p_strip_breath_speeds[] = {
	0xff, 0xe6, 0xd2, 0xbe, 0xaa, 0x96, 0x82, 0x6e, 0x46, 0x28,
};

/*
 * Mapping from libratbag button index to firmware record index at 0x60.
 * Records 8/9 hold scroll wheel up/down and record 11 is the underside
 * profile switch; records 12..15 are unused on the M801P-RGB.
 */
static const uint8_t m801p_button_records[M801P_NUM_BUTTONS] = {
	7,	/* 0: left */
	6,	/* 1: right */
	10,	/* 2: middle */
	3,	/* 3: back (side) */
	4,	/* 4: forward (side) */
	1,	/* 5: DPI up */
	0,	/* 6: DPI down */
	2,	/* 7: fire (rapid fire beside left button) */
	5,	/* 8: sniper / extra side button */
};

static const uint8_t m801p_mouse_masks[] = { 0x01, 0x02, 0x04, 0x08, 0x10 };

static const unsigned int m801p_report_rates[] = { 125, 250, 500, 1000 };

static const unsigned int m801p_modifier_keys[] = {
	KEY_LEFTCTRL, KEY_LEFTSHIFT, KEY_LEFTALT, KEY_LEFTMETA,
	KEY_RIGHTCTRL, KEY_RIGHTSHIFT, KEY_RIGHTALT, KEY_RIGHTMETA,
};

/*
 * PixArt PAW3335 raw DPI register codes for 100..16000 DPI in 100 DPI steps.
 */
static const uint8_t m801p_dpi_codes[] = {
	0x00, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x10, 0x11, 0x12,
	0x13, 0x14, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x23, 0x25, 0x26,
	0x27, 0x28, 0x29, 0x2a, 0x2c, 0x2d, 0x2e, 0x2f, 0x30, 0x32, 0x33, 0x34, 0x35, 0x36, 0x38, 0x39,
	0x3a, 0x3b, 0x3c, 0x3e, 0x3f, 0x40, 0x41, 0x42, 0x44, 0x45, 0x46, 0x47, 0x48, 0x4a, 0x4b, 0x4c,
	0x4d, 0x4e, 0x50, 0x51, 0x52, 0x53, 0x54, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5c, 0x5d, 0x5e, 0x5f,
	0x60, 0x62, 0x63, 0x64, 0x65, 0x66, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6e, 0x6f, 0x70, 0x71, 0x72,
	0x74, 0x75, 0x76, 0x77, 0x78, 0x7a, 0x7b, 0x7c, 0x7d, 0x7e, 0x80, 0x81, 0x82, 0x83, 0x84, 0x86,
	0x87, 0x88, 0x89, 0x8a, 0x8c, 0x8d, 0x8e, 0x8f, 0x90, 0x92, 0x93, 0x94, 0x95, 0x96, 0x98, 0x99,
	0x9a, 0x9b, 0x9c, 0x9e, 0x9f, 0xa0, 0xa1, 0xa2, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xaa, 0xab, 0xac,
	0xad, 0xae, 0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd,
};

struct m801p_data {
	uint8_t settings[M801P_SETTINGS_SIZE];
};

static int
m801p_clamp(int value, int low, int high)
{
	if (value < low)
		return low;
	if (value > high)
		return high;
	return value;
}

static uint8_t
m801p_checksum(const uint8_t *data, size_t len)
{
	uint8_t sum = 0x55;

	for (size_t i = 0; i < len; i++)
		sum -= data[i];

	return sum;
}

static const uint8_t *
m801p_cached_record(const struct m801p_data *data, const struct ratbag_button *button)
{
	return &data->settings[M801P_ADDR_RECORDS + 4 * m801p_button_records[button->index]];
}

static size_t
m801p_nearest_speed_index(const uint8_t *table, size_t len, uint8_t raw)
{
	size_t best = 0;
	int best_diff = 256;

	for (size_t i = 0; i < len; i++) {
		int diff = abs((int)table[i] - (int)raw);
		if (diff < best_diff) {
			best_diff = diff;
			best = i;
		}
	}

	return best;
}

static unsigned int
m801p_raw_to_dpi(uint8_t raw)
{
	size_t best = 0;
	int best_diff = 256;

	for (size_t i = 0; i < ARRAY_LENGTH(m801p_dpi_codes); i++) {
		int diff = abs((int)m801p_dpi_codes[i] - (int)raw);
		if (diff == 0)
			return M801P_DPI_MIN + M801P_DPI_STEP * (unsigned int)i;
		if (diff < best_diff) {
			best_diff = diff;
			best = i;
		}
	}

	return M801P_DPI_MIN + M801P_DPI_STEP * (unsigned int)best;
}

static int
m801p_dpi_to_raw(unsigned int dpi, uint8_t *raw_out)
{
	unsigned int idx;

	if (dpi < M801P_DPI_MIN || (dpi - M801P_DPI_MIN) % M801P_DPI_STEP != 0)
		return -EINVAL;

	idx = (dpi - M801P_DPI_MIN) / M801P_DPI_STEP;
	if (idx >= ARRAY_LENGTH(m801p_dpi_codes))
		return -EINVAL;

	*raw_out = m801p_dpi_codes[idx];
	return 0;
}

static bool
m801p_is_answer(uint8_t *buf, size_t len)
{
	return len >= 6 && buf[0] == M801P_REPORT_ANSWER;
}

static int
m801p_try_request(struct ratbag_device *device, uint8_t cmd, uint16_t addr,
		  const uint8_t *data, uint8_t len, uint8_t *out)
{
	uint8_t request[M801P_REPORT_SIZE] = {
		M801P_REPORT_REQUEST,
		cmd,
		0x00,
		(uint8_t)(addr >> 8),
		(uint8_t)(addr & 0xff),
		len,
	};
	const uint8_t expected[6] = {
		M801P_REPORT_ANSWER,
		cmd,
		0x00,
		(uint8_t)(addr >> 8),
		(uint8_t)(addr & 0xff),
		len,
	};
	uint8_t answer[64];
	int rc;

	if (len > M801P_CHUNK_MAX)
		return -EINVAL;

	if (data)
		memcpy(&request[6], data, len);
	request[M801P_REPORT_SIZE - 1] = m801p_checksum(request, M801P_REPORT_SIZE - 1);

	rc = ratbag_hidraw_set_feature_report(device, M801P_REPORT_REQUEST,
					      request, sizeof(request));
	if (rc < 0)
		return rc;
	if (rc != (int)sizeof(request))
		return -EIO;

	for (;;) {
		rc = ratbag_hidraw_read_input_report(device, answer, sizeof(answer),
						     m801p_is_answer);
		if (rc < 0)
			return rc;
		if (rc == 0)
			return -ETIMEDOUT;

		if (rc >= M801P_REPORT_SIZE &&
		    memcmp(answer, expected, sizeof(expected)) == 0) {
			if (answer[M801P_REPORT_SIZE - 1] !=
			    m801p_checksum(answer, M801P_REPORT_SIZE - 1)) {
				log_debug(device->ratbag,
					  "redragon_m801p: checksum mismatch in answer at 0x%04x\n",
					  addr);
				return -EIO;
			}
			break;
		}
	}

	if (out)
		memcpy(out, &answer[6], len);

	return 0;
}

static int
m801p_request(struct ratbag_device *device, uint8_t cmd, uint16_t addr,
	      const uint8_t *data, uint8_t len, uint8_t *out)
{
	int rc = -EIO;

	for (int i = 0; i < M801P_RETRIES; i++) {
		rc = m801p_try_request(device, cmd, addr, data, len, out);
		if (rc == 0)
			return 0;
	}

	log_error(device->ratbag,
		  "redragon_m801p: %s of %u bytes at 0x%04x failed (%s)\n",
		  cmd == M801P_CMD_READ ? "read" : "write",
		  len, addr, strerror(-rc));
	return rc;
}

static int
m801p_read(struct ratbag_device *device, uint16_t addr, uint8_t *buf, size_t len)
{
	for (size_t done = 0; done < len; done += M801P_CHUNK_MAX) {
		uint8_t chunk = (uint8_t)min((size_t)M801P_CHUNK_MAX, len - done);
		int rc = m801p_request(device, M801P_CMD_READ,
				       (uint16_t)(addr + done), NULL, chunk, buf + done);
		if (rc)
			return rc;
	}

	return 0;
}

static int
m801p_write(struct ratbag_device *device, uint16_t addr, const uint8_t *data, size_t len)
{
	uint8_t verify[M801P_MACRO_SIZE];
	int rc;

	if (len > sizeof(verify))
		return -EINVAL;

	for (size_t done = 0; done < len; done += M801P_CHUNK_MAX) {
		uint8_t chunk = (uint8_t)min((size_t)M801P_CHUNK_MAX, len - done);
		rc = m801p_request(device, M801P_CMD_WRITE,
				   (uint16_t)(addr + done), data + done, chunk, NULL);
		if (rc)
			return rc;
	}

	rc = m801p_read(device, addr, verify, len);
	if (rc)
		return rc;

	if (memcmp(verify, data, len) != 0) {
		log_error(device->ratbag,
			  "redragon_m801p: verification mismatch after write at 0x%04x\n",
			  addr);
		return -EIO;
	}

	return 0;
}

static int
m801p_write_u8(struct ratbag_device *device, uint16_t addr, uint8_t value)
{
	const uint8_t data[2] = { value, m801p_checksum(&value, 1) };

	return m801p_write(device, addr, data, sizeof(data));
}

static int
m801p_test_hidraw(struct ratbag_device *device)
{
	return ratbag_hidraw_has_report(device, M801P_REPORT_REQUEST) &&
	       ratbag_hidraw_has_report(device, M801P_REPORT_ANSWER);
}

static unsigned int
m801p_event_to_keycode(struct ratbag_device *device, uint8_t kind, uint16_t code)
{
	switch (M801P_EVENT_KIND(kind) | M801P_EVENT_DOWN) {
	case M801P_EVENT_MODIFIER:
		for (size_t i = 0; i < ARRAY_LENGTH(m801p_modifier_keys); i++) {
			if (code == (1U << i))
				return m801p_modifier_keys[i];
		}
		return 0;
	case M801P_EVENT_KEY:
		return ratbag_hidraw_get_keycode_from_keyboard_usage(device, (uint8_t)code);
	case M801P_EVENT_CONSUMER:
		return ratbag_hidraw_get_keycode_from_consumer_usage(device, code);
	default:
		return 0;
	}
}

static bool
m801p_keycode_to_event(struct ratbag_device *device, unsigned int keycode,
		       uint8_t *kind, uint16_t *code)
{
	uint8_t usage;
	uint16_t consumer;

	for (size_t i = 0; i < ARRAY_LENGTH(m801p_modifier_keys); i++) {
		if (keycode == m801p_modifier_keys[i]) {
			*kind = M801P_EVENT_MODIFIER;
			*code = (uint16_t)(1U << i);
			return true;
		}
	}

	usage = ratbag_hidraw_get_keyboard_usage_from_keycode(device, keycode);
	if (usage && usage <= M801P_LAST_ORDINARY_KEY) {
		*kind = M801P_EVENT_KEY;
		*code = usage;
		return true;
	}

	consumer = ratbag_hidraw_get_consumer_usage_from_keycode(device, keycode);
	if (consumer) {
		*kind = M801P_EVENT_CONSUMER;
		*code = consumer;
		return true;
	}

	if (usage) {
		*kind = M801P_EVENT_KEY;
		*code = usage;
		return true;
	}

	return false;
}

static void
m801p_read_sequence(struct ratbag_button *button, const uint8_t *slot)
{
	struct ratbag_device *device = button->profile->device;
	struct ratbag_button_macro *macro;
	unsigned int count = min((unsigned int)slot[0], (unsigned int)((M801P_SLOT_SIZE - 2) / 3));
	unsigned int modifiers = 0;
	unsigned int key = 0;
	unsigned int keys = 0;
	unsigned int mod_count = 0;

	for (unsigned int i = 0; i < count; i++) {
		const uint8_t *event = &slot[1 + 3 * i];
		uint16_t code = (uint16_t)(event[1] | (event[2] << 8));

		if (!(event[0] & M801P_EVENT_DOWN))
			continue;

		if (M801P_EVENT_KIND(event[0]) == M801P_EVENT_KIND(M801P_EVENT_MODIFIER)) {
			modifiers |= code;
			mod_count++;
		} else {
			key = m801p_event_to_keycode(device, event[0], code);
			keys++;
		}
	}

	/* Standalone modifier key (e.g. Left Shift on the sniper button). */
	if (keys == 0 && mod_count == 1 && count == 2) {
		unsigned int mod_key = m801p_event_to_keycode(device, M801P_EVENT_MODIFIER,
							      (uint16_t)modifiers);
		if (mod_key) {
			button->action.type = RATBAG_BUTTON_ACTION_TYPE_KEY;
			button->action.action.key = mod_key;
			return;
		}
	}

	if (keys == 1 && key) {
		if (modifiers == 0) {
			button->action.type = RATBAG_BUTTON_ACTION_TYPE_KEY;
			button->action.action.key = key;
		} else if (ratbag_button_macro_new_from_keycode(button, key, modifiers) < 0) {
			button->action.type = RATBAG_BUTTON_ACTION_TYPE_UNKNOWN;
		}
		return;
	}

	if (count == 0) {
		button->action.type = RATBAG_BUTTON_ACTION_TYPE_UNKNOWN;
		return;
	}

	macro = ratbag_button_macro_new("sequence");
	for (unsigned int i = 0; i < count; i++) {
		const uint8_t *event = &slot[1 + 3 * i];
		uint16_t code = (uint16_t)(event[1] | (event[2] << 8));
		unsigned int keycode = m801p_event_to_keycode(device, event[0], code);

		if (!keycode) {
			ratbag_button_macro_unref(macro);
			button->action.type = RATBAG_BUTTON_ACTION_TYPE_UNKNOWN;
			return;
		}
		ratbag_button_macro_set_event(macro, i,
					      (event[0] & M801P_EVENT_DOWN) ?
						RATBAG_MACRO_EVENT_KEY_PRESSED :
						RATBAG_MACRO_EVENT_KEY_RELEASED,
					      keycode);
	}
	ratbag_button_copy_macro(button, macro);
	ratbag_button_macro_unref(macro);
}

static int
m801p_read_macro(struct ratbag_button *button, unsigned int index)
{
	struct ratbag_device *device = button->profile->device;
	uint16_t addr = (uint16_t)(M801P_ADDR_MACROS + M801P_MACRO_SIZE * index);
	uint8_t head[M801P_MACRO_NAME_SIZE + 2];
	uint8_t events[M801P_MACRO_MAX_EVENTS * 5];
	char name[M801P_MACRO_NAME_SIZE];
	struct ratbag_button_macro *macro;
	unsigned int count;
	unsigned int step = 0;
	size_t name_len;
	int rc;

	rc = m801p_read(device, addr, head, sizeof(head));
	if (rc)
		return rc;

	name_len = min((size_t)head[0], (size_t)(M801P_MACRO_NAME_SIZE - 1)) / 2;
	for (size_t i = 0; i < name_len; i++) {
		name[i] = (head[2 + 2 * i] == 0 && head[1 + 2 * i] < 0x80) ?
			  (char)head[1 + 2 * i] : '?';
	}
	name[name_len] = '\0';

	count = (unsigned int)((head[M801P_MACRO_NAME_SIZE] << 8) |
			       head[M801P_MACRO_NAME_SIZE + 1]);
	if (count == 0 || count > M801P_MACRO_MAX_EVENTS)
		return -EINVAL;

	rc = m801p_read(device, (uint16_t)(addr + sizeof(head)), events, 5 * count);
	if (rc)
		return rc;

	macro = ratbag_button_macro_new(name_len ? name : "macro");
	for (unsigned int i = 0; i < count; i++) {
		const uint8_t *event = &events[5 * i];
		uint16_t code = (uint16_t)(event[1] | (event[2] << 8));
		unsigned int keycode = m801p_event_to_keycode(device, event[0], code);
		unsigned int delay = (unsigned int)((event[3] << 8) | event[4]);

		if (!keycode || step + 2 > MAX_MACRO_EVENTS) {
			ratbag_button_macro_unref(macro);
			return -ENOTSUP;
		}
		ratbag_button_macro_set_event(macro, step++,
					      (event[0] & M801P_EVENT_DOWN) ?
						RATBAG_MACRO_EVENT_KEY_PRESSED :
						RATBAG_MACRO_EVENT_KEY_RELEASED,
					      keycode);
		if (delay != M801P_MACRO_DEFAULT_DELAY_MS)
			ratbag_button_macro_set_event(macro, step++,
						      RATBAG_MACRO_EVENT_WAIT, delay);
	}
	ratbag_button_copy_macro(button, macro);
	ratbag_button_macro_unref(macro);

	return 0;
}

static void
m801p_read_button(struct ratbag_button *button, const uint8_t *record)
{
	struct ratbag_device *device = button->profile->device;
	unsigned int record_index = m801p_button_records[button->index];
	uint8_t slot[M801P_SLOT_SIZE];

	button->action.type = RATBAG_BUTTON_ACTION_TYPE_UNKNOWN;

	switch (record[0]) {
	case M801P_TYPE_DISABLED:
		button->action.type = RATBAG_BUTTON_ACTION_TYPE_NONE;
		break;
	case M801P_TYPE_MOUSE:
		for (size_t i = 0; i < ARRAY_LENGTH(m801p_mouse_masks); i++) {
			if (record[1] == m801p_mouse_masks[i]) {
				button->action.type = RATBAG_BUTTON_ACTION_TYPE_BUTTON;
				button->action.action.button = (unsigned int)(i + 1);
				break;
			}
		}
		break;
	case M801P_TYPE_DPI:
		button->action.type = RATBAG_BUTTON_ACTION_TYPE_SPECIAL;
		switch (record[1]) {
		case M801P_DPI_CYCLE:
			button->action.action.special =
				RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_CYCLE_UP;
			break;
		case M801P_DPI_UP:
			button->action.action.special =
				RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_UP;
			break;
		case M801P_DPI_DOWN:
			button->action.action.special =
				RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_DOWN;
			break;
		default:
			button->action.type = RATBAG_BUTTON_ACTION_TYPE_UNKNOWN;
			break;
		}
		break;
	case M801P_TYPE_SCROLL:
		button->action.type = RATBAG_BUTTON_ACTION_TYPE_SPECIAL;
		switch (record[1]) {
		case M801P_SCROLL_UP:
			button->action.action.special =
				RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_UP;
			break;
		case M801P_SCROLL_DOWN:
			button->action.action.special =
				RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_DOWN;
			break;
		default:
			button->action.type = RATBAG_BUTTON_ACTION_TYPE_UNKNOWN;
			break;
		}
		break;
	case M801P_TYPE_FIRE:
		if (record[1] == M801P_DOUBLECLICK_INTERVAL &&
		    record[2] == M801P_DOUBLECLICK_COUNT) {
			button->action.type = RATBAG_BUTTON_ACTION_TYPE_SPECIAL;
			button->action.action.special =
				RATBAG_BUTTON_ACTION_SPECIAL_DOUBLECLICK;
		} else {
			log_debug(device->ratbag,
				  "redragon_m801p: button %u has custom fire action %02x %02x\n",
				  button->index, record[1], record[2]);
		}
		break;
	case M801P_TYPE_PROFILE_SWITCH:
		button->action.type = RATBAG_BUTTON_ACTION_TYPE_SPECIAL;
		button->action.action.special =
			RATBAG_BUTTON_ACTION_SPECIAL_PROFILE_CYCLE_UP;
		break;
	case M801P_TYPE_SEQUENCE:
		if (m801p_read(device,
			       (uint16_t)(M801P_ADDR_SLOTS + M801P_SLOT_SIZE * record_index),
			       slot, sizeof(slot)) == 0)
			m801p_read_sequence(button, slot);
		break;
	case M801P_TYPE_MACRO:
		if (record[1] >= M801P_MACRO_COUNT ||
		    m801p_read_macro(button, record[1]) < 0)
			button->action.type = RATBAG_BUTTON_ACTION_TYPE_UNKNOWN;
		break;
	default:
		log_debug(device->ratbag,
			  "redragon_m801p: button %u has unsupported action %02x %02x %02x\n",
			  button->index, record[0], record[1], record[2]);
		break;
	}
}

static int
m801p_read_settings(struct ratbag_device *device)
{
	struct m801p_data *data = device->drv_data;
	struct ratbag_profile *profile;
	struct ratbag_resolution *resolution;
	struct ratbag_button *button;
	struct ratbag_led *led;
	const uint8_t *settings = data->settings;
	int rc;

	rc = m801p_read(device, 0, data->settings, sizeof(data->settings));
	if (rc)
		return rc;

	ratbag_device_for_each_profile(device, profile) {
		profile->is_active = true;
		profile->hz = 1000;

		for (size_t i = 0; i < ARRAY_LENGTH(m801p_report_rates); i++) {
			if (settings[M801P_ADDR_REPORT_RATE] == 1000 / m801p_report_rates[i]) {
				profile->hz = m801p_report_rates[i];
				break;
			}
		}

		uint8_t dpi_count = settings[M801P_ADDR_DPI_COUNT];
		uint8_t active_dpi = settings[M801P_ADDR_ACTIVE_DPI];

		if (dpi_count < 1 || dpi_count > M801P_NUM_RESOLUTIONS)
			dpi_count = M801P_NUM_RESOLUTIONS;
		if (active_dpi >= dpi_count)
			active_dpi = 0;

		ratbag_profile_for_each_resolution(profile, resolution) {
			const uint8_t *slot = &settings[M801P_ADDR_DPI + 4 * resolution->index];

			resolution->dpi_x = m801p_raw_to_dpi(slot[0]);
			resolution->dpi_y = m801p_raw_to_dpi(slot[1]);
			resolution->is_disabled = (resolution->index >= dpi_count);
			resolution->is_active = (resolution->index == active_dpi);
			resolution->is_default = resolution->is_active;
		}

		ratbag_profile_for_each_button(profile, button) {
			m801p_read_button(button, m801p_cached_record(data, button));
		}

		ratbag_profile_for_each_led(profile, led) {
			if (led->index == 0) {
				int speed;

				switch (settings[M801P_ADDR_LED_MODE]) {
				case M801P_LED_STEADY:
					led->mode = RATBAG_LED_ON;
					break;
				case M801P_LED_BREATHING:
					led->mode = RATBAG_LED_BREATHING;
					break;
				case M801P_LED_NEON:
					led->mode = RATBAG_LED_CYCLE;
					break;
				default:
					led->mode = RATBAG_LED_OFF;
					break;
				}
				led->color.red = settings[M801P_ADDR_LED_COLOR];
				led->color.green = settings[M801P_ADDR_LED_COLOR + 1];
				led->color.blue = settings[M801P_ADDR_LED_COLOR + 2];
				led->brightness = settings[M801P_ADDR_LED_BRIGHTNESS];
				speed = m801p_clamp(settings[M801P_ADDR_LED_SPEED],
						    M801P_LED_SPEED_MIN, M801P_LED_SPEED_MAX);
				led->ms = (unsigned int)(M801P_LED_SPEED_MAX + 1 - speed) * 1000;
			} else {
				const uint8_t *strip = &settings[M801P_ADDR_STRIP];
				size_t speed_idx;

				switch (strip[0]) {
				case M801P_STRIP_STEADY:
					led->mode = RATBAG_LED_ON;
					break;
				case M801P_STRIP_BREATHING:
					led->mode = RATBAG_LED_BREATHING;
					break;
				case M801P_STRIP_STREAMING:
					led->mode = RATBAG_LED_CYCLE;
					break;
				default:
					led->mode = RATBAG_LED_OFF;
					break;
				}
				led->color.red = strip[1];
				led->color.green = strip[2];
				led->color.blue = strip[3];
				led->brightness = strip[5];
				if (led->mode == RATBAG_LED_CYCLE)
					speed_idx = m801p_nearest_speed_index(
						m801p_strip_stream_speeds,
						ARRAY_LENGTH(m801p_strip_stream_speeds),
						strip[4]);
				else
					speed_idx = m801p_nearest_speed_index(
						m801p_strip_breath_speeds,
						ARRAY_LENGTH(m801p_strip_breath_speeds),
						strip[4]);
				led->ms = (unsigned int)(ARRAY_LENGTH(m801p_strip_stream_speeds) -
							 speed_idx) * 1000;
			}
		}
	}

	return 0;
}

static int
m801p_write_record(struct ratbag_device *device, unsigned int record_index,
		   uint8_t type, uint8_t p1, uint8_t p2)
{
	uint8_t record[4] = { type, p1, p2, 0 };

	record[3] = m801p_checksum(record, 3);
	return m801p_write(device, (uint16_t)(M801P_ADDR_RECORDS + 4 * record_index),
			   record, sizeof(record));
}

static int
m801p_write_sequence(struct ratbag_device *device, unsigned int record_index,
		     const uint8_t *kinds, const uint16_t *codes, unsigned int count)
{
	uint8_t slot[M801P_SLOT_SIZE] = { 0 };
	size_t len = 1 + 3 * count;
	int rc;

	if (count == 0 || count > M801P_SLOT_MAX_EVENTS) {
		log_error(device->ratbag,
			  "redragon_m801p: key sequence supports at most %d events, got %u\n",
			  M801P_SLOT_MAX_EVENTS, count);
		return -EINVAL;
	}

	slot[0] = (uint8_t)count;
	for (unsigned int i = 0; i < count; i++) {
		slot[1 + 3 * i] = kinds[i];
		slot[2 + 3 * i] = (uint8_t)(codes[i] & 0xff);
		slot[3 + 3 * i] = (uint8_t)(codes[i] >> 8);
	}
	slot[len] = m801p_checksum(slot, len);

	rc = m801p_write(device,
			 (uint16_t)(M801P_ADDR_SLOTS + M801P_SLOT_SIZE * record_index),
			 slot, len + 1);
	if (rc)
		return rc;

	return m801p_write_record(device, record_index, M801P_TYPE_SEQUENCE, 0, 0);
}

static int
m801p_write_key(struct ratbag_device *device, unsigned int record_index,
		unsigned int keycode, unsigned int modifiers)
{
	uint8_t kinds[M801P_SLOT_MAX_EVENTS];
	uint16_t codes[M801P_SLOT_MAX_EVENTS];
	uint16_t modifier_bits[8];
	unsigned int modifier_count = 0;
	unsigned int count = 0;
	uint8_t kind;
	uint16_t code;

	if (!m801p_keycode_to_event(device, keycode, &kind, &code)) {
		log_error(device->ratbag,
			  "redragon_m801p: unsupported keycode %u\n", keycode);
		return -EINVAL;
	}

	for (unsigned int i = 0; i < 8; i++) {
		if (modifiers & (1U << i))
			modifier_bits[modifier_count++] = (uint16_t)(1U << i);
	}

	if (modifier_count > (M801P_SLOT_MAX_EVENTS / 2) - 1) {
		log_error(device->ratbag,
			  "redragon_m801p: key binding supports at most 2 modifiers\n");
		return -EINVAL;
	}

	for (unsigned int i = 0; i < modifier_count; i++) {
		kinds[count] = M801P_EVENT_MODIFIER;
		codes[count++] = modifier_bits[i];
	}
	kinds[count] = kind;
	codes[count++] = code;
	for (unsigned int i = 0; i < modifier_count; i++) {
		kinds[count] = M801P_EVENT_RELEASE(M801P_EVENT_MODIFIER);
		codes[count++] = modifier_bits[i];
	}
	kinds[count] = M801P_EVENT_RELEASE(kind);
	codes[count++] = code;

	return m801p_write_sequence(device, record_index, kinds, codes, count);
}

static int
m801p_write_macro(struct ratbag_device *device, unsigned int record_index,
		  unsigned int index, const struct ratbag_macro *macro)
{
	uint8_t buf[M801P_MACRO_SIZE] = { 0 };
	uint8_t *events = &buf[M801P_MACRO_NAME_SIZE + 2];
	size_t name_len = 0;
	unsigned int count = 0;
	int rc;

	for (int i = 0; i < MAX_MACRO_EVENTS; i++) {
		const struct ratbag_macro_event *macro_event = &macro->events[i];
		uint8_t kind;
		uint16_t code;

		if (macro_event->type == RATBAG_MACRO_EVENT_NONE ||
		    macro_event->type == RATBAG_MACRO_EVENT_INVALID)
			break;

		if (macro_event->type == RATBAG_MACRO_EVENT_WAIT) {
			uint8_t *delay_bytes;
			unsigned int delay;

			if (count == 0)
				continue;
			delay_bytes = &events[5 * (count - 1) + 3];
			delay = (unsigned int)((delay_bytes[0] << 8) | delay_bytes[1]);
			if (delay == M801P_MACRO_DEFAULT_DELAY_MS)
				delay = 0;
			delay = min(delay + macro_event->event.timeout, 0xffffU);
			delay_bytes[0] = (uint8_t)(delay >> 8);
			delay_bytes[1] = (uint8_t)(delay & 0xff);
			continue;
		}

		if (count == M801P_MACRO_MAX_EVENTS) {
			log_error(device->ratbag,
				  "redragon_m801p: macro exceeds maximum of %d events\n",
				  M801P_MACRO_MAX_EVENTS);
			return -EINVAL;
		}
		if (!m801p_keycode_to_event(device, macro_event->event.key, &kind, &code)) {
			log_error(device->ratbag,
				  "redragon_m801p: unsupported macro keycode %u\n",
				  macro_event->event.key);
			return -EINVAL;
		}

		uint8_t *event = &events[5 * count++];
		event[0] = (macro_event->type == RATBAG_MACRO_EVENT_KEY_PRESSED) ?
			   kind : M801P_EVENT_RELEASE(kind);
		event[1] = (uint8_t)(code & 0xff);
		event[2] = (uint8_t)(code >> 8);
		event[3] = 0;
		event[4] = M801P_MACRO_DEFAULT_DELAY_MS;
	}

	if (count == 0)
		return m801p_write_record(device, record_index, M801P_TYPE_DISABLED, 0, 0);

	if (macro->name) {
		for (; macro->name[name_len] && name_len < (M801P_MACRO_NAME_SIZE - 1) / 2; name_len++)
			buf[1 + 2 * name_len] = (uint8_t)macro->name[name_len];
	}
	buf[0] = (uint8_t)(2 * name_len);

	buf[M801P_MACRO_NAME_SIZE] = (uint8_t)(count >> 8);
	buf[M801P_MACRO_NAME_SIZE + 1] = (uint8_t)(count & 0xff);
	buf[M801P_MACRO_NAME_SIZE + 2 + 5 * count] =
		m801p_checksum(&buf[M801P_MACRO_NAME_SIZE], 2 + 5 * count);

	rc = m801p_write(device, (uint16_t)(M801P_ADDR_MACROS + M801P_MACRO_SIZE * index),
			 buf, M801P_MACRO_NAME_SIZE + 3 + 5 * count);
	if (rc)
		return rc;

	return m801p_write_record(device, record_index, M801P_TYPE_MACRO, (uint8_t)index, 1);
}

static int
m801p_alloc_macro_slot(struct ratbag_profile *profile, struct ratbag_button *button)
{
	const struct m801p_data *data = profile->device->drv_data;
	bool used[M801P_MACRO_COUNT] = { false };
	struct ratbag_button *other;
	const uint8_t *own_record = m801p_cached_record(data, button);

	ratbag_profile_for_each_button(profile, other) {
		const uint8_t *other_record = m801p_cached_record(data, other);

		if (other != button &&
		    other_record[0] == M801P_TYPE_MACRO &&
		    other_record[1] < M801P_MACRO_COUNT)
			used[other_record[1]] = true;
	}

	if (own_record[0] == M801P_TYPE_MACRO &&
	    own_record[1] < M801P_MACRO_COUNT &&
	    !used[own_record[1]])
		return own_record[1];

	for (int i = 0; i < M801P_MACRO_COUNT; i++) {
		if (!used[i])
			return i;
	}

	return -ENOSPC;
}

static int
m801p_write_button(struct ratbag_profile *profile, struct ratbag_button *button)
{
	struct ratbag_device *device = profile->device;
	struct m801p_data *data = device->drv_data;
	const struct ratbag_button_action *action = &button->action;
	unsigned int record_index = m801p_button_records[button->index];
	unsigned int key, modifiers;
	int rc = -EINVAL;
	int slot;

	switch (action->type) {
	case RATBAG_BUTTON_ACTION_TYPE_NONE:
		rc = m801p_write_record(device, record_index, M801P_TYPE_DISABLED, 0, 0);
		break;
	case RATBAG_BUTTON_ACTION_TYPE_BUTTON:
		if (action->action.button < 1 ||
		    action->action.button > ARRAY_LENGTH(m801p_mouse_masks))
			return -EINVAL;
		rc = m801p_write_record(device, record_index, M801P_TYPE_MOUSE,
					m801p_mouse_masks[action->action.button - 1], 0);
		break;
	case RATBAG_BUTTON_ACTION_TYPE_SPECIAL:
		switch (action->action.special) {
		case RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_CYCLE_UP:
			rc = m801p_write_record(device, record_index,
						M801P_TYPE_DPI, M801P_DPI_CYCLE, 0);
			break;
		case RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_UP:
			rc = m801p_write_record(device, record_index,
						M801P_TYPE_DPI, M801P_DPI_UP, 0);
			break;
		case RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_DOWN:
			rc = m801p_write_record(device, record_index,
						M801P_TYPE_DPI, M801P_DPI_DOWN, 0);
			break;
		case RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_UP:
			rc = m801p_write_record(device, record_index,
						M801P_TYPE_SCROLL, M801P_SCROLL_UP, 0);
			break;
		case RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_DOWN:
			rc = m801p_write_record(device, record_index,
						M801P_TYPE_SCROLL, M801P_SCROLL_DOWN, 0);
			break;
		case RATBAG_BUTTON_ACTION_SPECIAL_DOUBLECLICK:
			rc = m801p_write_record(device, record_index,
						M801P_TYPE_FIRE,
						M801P_DOUBLECLICK_INTERVAL,
						M801P_DOUBLECLICK_COUNT);
			break;
		case RATBAG_BUTTON_ACTION_SPECIAL_PROFILE_CYCLE_UP:
			rc = m801p_write_record(device, record_index,
						M801P_TYPE_PROFILE_SWITCH, 0, 0);
			break;
		default:
			return -EINVAL;
		}
		break;
	case RATBAG_BUTTON_ACTION_TYPE_KEY:
		rc = m801p_write_key(device, record_index, action->action.key, 0);
		break;
	case RATBAG_BUTTON_ACTION_TYPE_MACRO:
		if (ratbag_action_keycode_from_macro(action, &key, &modifiers) > 0) {
			rc = m801p_write_key(device, record_index, key, modifiers);
			break;
		}
		slot = m801p_alloc_macro_slot(profile, button);
		if (slot < 0)
			return slot;
		rc = m801p_write_macro(device, record_index, (unsigned int)slot, action->macro);
		break;
	case RATBAG_BUTTON_ACTION_TYPE_UNKNOWN:
		return -EINVAL;
	}

	if (rc)
		return rc;

	return m801p_read(device, (uint16_t)(M801P_ADDR_RECORDS + 4 * record_index),
			  &data->settings[M801P_ADDR_RECORDS + 4 * record_index], 4);
}

static int
m801p_write_profile(struct ratbag_profile *profile)
{
	struct ratbag_device *device = profile->device;
	struct m801p_data *data = device->drv_data;
	struct ratbag_resolution *resolution;
	struct ratbag_button *button;
	struct ratbag_led *led;
	int rc;

	if (profile->rate_dirty) {
		uint8_t div;

		if (profile->hz == 0 || 1000 % profile->hz != 0)
			return -EINVAL;
		div = (uint8_t)(1000 / profile->hz);
		rc = m801p_write_u8(device, M801P_ADDR_REPORT_RATE, div);
		if (rc)
			return rc;
		data->settings[M801P_ADDR_REPORT_RATE] = div;
	}

	ratbag_profile_for_each_resolution(profile, resolution) {
		uint8_t level[4];
		uint8_t raw_x, raw_y;
		uint16_t addr = (uint16_t)(M801P_ADDR_DPI + 4 * resolution->index);

		if (!resolution->dirty)
			continue;

		rc = m801p_dpi_to_raw(resolution->dpi_x, &raw_x);
		if (rc)
			return rc;
		rc = m801p_dpi_to_raw(resolution->dpi_y, &raw_y);
		if (rc)
			return rc;

		level[0] = raw_x;
		level[1] = raw_y;
		level[2] = 0x00;
		level[3] = m801p_checksum(level, 3);

		if (memcmp(&data->settings[addr], level, sizeof(level)) != 0) {
			rc = m801p_write(device, addr, level, sizeof(level));
			if (rc)
				return rc;
			memcpy(&data->settings[addr], level, sizeof(level));
		}
	}

	{
		uint8_t enabled_count = 0;
		bool saw_disabled = false;

		ratbag_profile_for_each_resolution(profile, resolution) {
			if (resolution->is_disabled) {
				saw_disabled = true;
			} else {
				if (saw_disabled) {
					log_error(device->ratbag,
						  "redragon_m801p: only trailing DPI stages can be disabled\n");
					return -EINVAL;
				}
				enabled_count++;
			}
		}

		if (enabled_count < 1)
			return -EINVAL;

		if (enabled_count != data->settings[M801P_ADDR_DPI_COUNT]) {
			rc = m801p_write_u8(device, M801P_ADDR_DPI_COUNT, enabled_count);
			if (rc)
				return rc;
			data->settings[M801P_ADDR_DPI_COUNT] = enabled_count;
		}
	}

	ratbag_profile_for_each_resolution(profile, resolution) {
		uint8_t active = (uint8_t)resolution->index;

		if (resolution->is_active &&
		    active != data->settings[M801P_ADDR_ACTIVE_DPI]) {
			rc = m801p_write_u8(device, M801P_ADDR_ACTIVE_DPI, active);
			if (rc)
				return rc;
			data->settings[M801P_ADDR_ACTIVE_DPI] = active;
		}
	}

	ratbag_profile_for_each_button(profile, button) {
		if (!button->dirty)
			continue;
		rc = m801p_write_button(profile, button);
		if (rc) {
			log_error(device->ratbag,
				  "redragon_m801p: writing button %u failed (%s)\n",
				  button->index, strerror(-rc));
			return rc;
		}
	}

	ratbag_profile_for_each_led(profile, led) {
		if (!led->dirty)
			continue;

		if (led->index == 0) {
			uint8_t color[4];
			uint8_t mode = M801P_LED_OFF;
			uint8_t brightness;
			uint8_t speed;

			switch (led->mode) {
			case RATBAG_LED_ON:
				mode = M801P_LED_STEADY;
				break;
			case RATBAG_LED_BREATHING:
				mode = M801P_LED_BREATHING;
				break;
			case RATBAG_LED_CYCLE:
				mode = M801P_LED_NEON;
				break;
			case RATBAG_LED_OFF:
				mode = M801P_LED_OFF;
				break;
			}

			color[0] = (uint8_t)led->color.red;
			color[1] = (uint8_t)led->color.green;
			color[2] = (uint8_t)led->color.blue;
			color[3] = m801p_checksum(color, 3);

			brightness = (uint8_t)m801p_clamp((int)led->brightness, 0, 255);
			speed = (uint8_t)m801p_clamp(M801P_LED_SPEED_MAX + 1 - (int)((led->ms + 500) / 1000),
						     M801P_LED_SPEED_MIN, M801P_LED_SPEED_MAX);

			rc = m801p_write(device, M801P_ADDR_LED_COLOR, color, sizeof(color));
			if (rc)
				return rc;
			rc = m801p_write_u8(device, M801P_ADDR_LED_BRIGHTNESS, brightness);
			if (rc)
				return rc;
			rc = m801p_write_u8(device, M801P_ADDR_LED_SPEED, speed);
			if (rc)
				return rc;
			rc = m801p_write_u8(device, M801P_ADDR_LED_MODE, mode);
			if (rc)
				return rc;
		} else {
			uint8_t strip[M801P_STRIP_SIZE];
			int speed_idx;

			memcpy(strip, &data->settings[M801P_ADDR_STRIP], sizeof(strip));
			speed_idx = m801p_clamp((int)ARRAY_LENGTH(m801p_strip_stream_speeds) -
						(int)((led->ms + 500) / 1000),
						0, (int)ARRAY_LENGTH(m801p_strip_stream_speeds) - 1);

			switch (led->mode) {
			case RATBAG_LED_ON:
				strip[0] = M801P_STRIP_STEADY;
				strip[1] = (uint8_t)led->color.red;
				strip[2] = (uint8_t)led->color.green;
				strip[3] = (uint8_t)led->color.blue;
				strip[4] = m801p_strip_breath_speeds[speed_idx];
				strip[5] = (uint8_t)m801p_clamp((int)led->brightness, 0, 255);
				break;
			case RATBAG_LED_BREATHING:
				strip[0] = M801P_STRIP_BREATHING;
				strip[1] = (uint8_t)led->color.red;
				strip[2] = (uint8_t)led->color.green;
				strip[3] = (uint8_t)led->color.blue;
				strip[4] = m801p_strip_breath_speeds[speed_idx];
				strip[5] = (uint8_t)m801p_clamp((int)led->brightness, 0, 255);
				break;
			case RATBAG_LED_CYCLE:
				strip[0] = M801P_STRIP_STREAMING;
				strip[1] = (uint8_t)led->color.red;
				strip[2] = (uint8_t)led->color.green;
				strip[3] = (uint8_t)led->color.blue;
				strip[4] = m801p_strip_stream_speeds[speed_idx];
				strip[5] = (uint8_t)m801p_clamp((int)led->brightness, 0, 255);
				break;
			case RATBAG_LED_OFF:
				strip[0] = M801P_STRIP_OFF;
				break;
			}

			strip[6] = m801p_checksum(strip, 6);
			rc = m801p_write(device, M801P_ADDR_STRIP, strip, sizeof(strip));
			if (rc)
				return rc;
			memcpy(&data->settings[M801P_ADDR_STRIP], strip, sizeof(strip));
		}
	}

	return 0;
}

static int
m801p_probe(struct ratbag_device *device)
{
	struct ratbag_profile *profile;
	struct ratbag_resolution *resolution;
	struct ratbag_button *button;
	struct ratbag_led *led;
	unsigned int dpis[ARRAY_LENGTH(m801p_dpi_codes)];
	int rc;

	rc = ratbag_find_hidraw(device, m801p_test_hidraw);
	if (rc)
		return rc;

	device->drv_data = zalloc(sizeof(struct m801p_data));

	ratbag_device_init_profiles(device,
				    M801P_NUM_PROFILES,
				    M801P_NUM_RESOLUTIONS,
				    M801P_NUM_BUTTONS,
				    M801P_NUM_LEDS);

	for (size_t i = 0; i < ARRAY_LENGTH(dpis); i++)
		dpis[i] = M801P_DPI_MIN + M801P_DPI_STEP * (unsigned int)i;

	ratbag_device_for_each_profile(device, profile) {
		ratbag_profile_set_report_rate_list(profile, m801p_report_rates,
						    ARRAY_LENGTH(m801p_report_rates));

		ratbag_profile_for_each_resolution(profile, resolution) {
			ratbag_resolution_set_cap(resolution,
						  RATBAG_RESOLUTION_CAP_SEPARATE_XY_RESOLUTION);
			ratbag_resolution_set_cap(resolution,
						  RATBAG_RESOLUTION_CAP_DISABLE);
			ratbag_resolution_set_dpi_list(resolution, dpis, ARRAY_LENGTH(dpis));
		}

		ratbag_profile_for_each_button(profile, button) {
			ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_NONE);
			ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_BUTTON);
			ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_SPECIAL);
			ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_KEY);
			ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_MACRO);
		}

		ratbag_profile_for_each_led(profile, led) {
			led->colordepth = RATBAG_LED_COLORDEPTH_RGB_888;
			ratbag_led_set_mode_capability(led, RATBAG_LED_OFF);
			ratbag_led_set_mode_capability(led, RATBAG_LED_ON);
			ratbag_led_set_mode_capability(led, RATBAG_LED_BREATHING);
			ratbag_led_set_mode_capability(led, RATBAG_LED_CYCLE);
		}
	}

	rc = m801p_read_settings(device);
	if (rc) {
		log_error(device->ratbag,
			  "redragon_m801p: failed to read device settings (%s)\n",
			  strerror(-rc));
		goto err;
	}

	return 0;

err:
	ratbag_close_hidraw(device);
	free(device->drv_data);
	device->drv_data = NULL;
	return rc;
}

static void
m801p_remove(struct ratbag_device *device)
{
	ratbag_close_hidraw(device);
	free(device->drv_data);
}

static int
m801p_commit(struct ratbag_device *device)
{
	struct ratbag_profile *profile;
	int rc;

	ratbag_device_for_each_profile(device, profile) {
		if (!profile->dirty)
			continue;

		rc = m801p_write_profile(profile);
		if (rc)
			return rc;
	}

	return 0;
}

struct ratbag_driver redragon_m801p_driver = {
	.name = "Redragon M801P",
	.id = "redragon_m801p",
	.probe = m801p_probe,
	.remove = m801p_remove,
	.commit = m801p_commit,
};
