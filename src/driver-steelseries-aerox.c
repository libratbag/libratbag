/*
 * Copyright © 2026 libratbag contributors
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
 * Driver for the SteelSeries Aerox 9 Wireless.
 *
 * The protocol comes from rivalcfg (https://github.com/flozz/rivalcfg),
 * including the button table from rivalcfg PR #243 by Zebreus. Every
 * command is a 64-byte output report on the 0xffc0 vendor interface,
 * without a report ID. A command with bit 7 set reads the setting back,
 * and the reply's first byte repeats the command. Replies are not cleared
 * between commands, so only the bytes a command defines are meaningful.
 *
 * The firmware version (0x90) is the exception: its reply is the version
 * as a NUL-terminated string, with no command byte.
 *
 * Over Bluetooth there is a single hidraw node, and the commands go to its
 * report 4. Each reply then starts with the report ID, and writes behave
 * like wired ones.
 *
 * Through the 2.4 GHz receiver, writes only take effect with bit 6 of the
 * command byte set, and the receiver answers each one. Reads use the plain
 * command on both transports.
 */

#include "config.h"
#include <errno.h>
#include <linux/input.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "libratbag-private.h"
#include "libratbag-hidraw.h"
#include "libratbag-data.h"

#define AEROX_USAGE_PAGE		0xffc0
/* Over Bluetooth the vendor interface is report 4 of the only hidraw node. */
#define AEROX_BT_REPORT_ID		4
#define AEROX_REPORT_SIZE		64
#define AEROX_READ_TIMEOUT_MS		500

#define AEROX_CMD_ZONE_COLOR		0x21
#define AEROX_CMD_ILLUMINATION		0x23
#define AEROX_BRIGHTNESS_FULL		0x0f
#define AEROX_CMD_REACTIVE		0x26
#define AEROX_CMD_SHOW_STARTUP		0x22
#define AEROX_CMD_BUTTONS		0x2a
#define AEROX_CMD_REPORT_RATE		0x2b
#define AEROX_CMD_DPI			0x2d
#define AEROX_CMD_SAVE			0x11
#define AEROX_CMD_READ			0x80
#define AEROX_CMD_RECEIVER		0x40
#define AEROX_CMD_STARTUP_LIGHTING	0x27
#define AEROX_CMD_FIRMWARE		0x90

#define AEROX_FIELD_SIZE		5
#define AEROX_NUM_SLOTS			20
#define AEROX_TABLE_SIZE		(AEROX_NUM_SLOTS * AEROX_FIELD_SIZE)
#define AEROX_NUM_PROFILES		1
#define AEROX_NUM_DPI			5
#define AEROX_NUM_LEDS			3
#define AEROX_MAX_MODIFIERS		3

#define AEROX_ACTION_DISABLED		0x00
#define AEROX_ACTION_RES_CYCLE		0x30
#define AEROX_ACTION_WHEEL_UP		0x31
#define AEROX_ACTION_WHEEL_DOWN		0x32
#define AEROX_ACTION_KEYBOARD		0x51
#define AEROX_ACTION_CONSUMER		0x61

/* The button table is read and written in three pages of 6, 6 and 8 fields. */
static const unsigned int aerox_page_fields[] = { 6, 6, 8 };

/*
 * Table slot of each libratbag button. Slots 3 and 4 hold codes 0x33 and
 * 0x34 by default but match no physical button, so the driver leaves them
 * alone. The thumb grid is in printed-label order (1 to 12); the table
 * stores it column by column from the top row.
 */
static const unsigned int aerox9_button_slots[] = {
	0,	/* left */
	1,	/* right */
	2,	/* wheel click */
	14, 10, 6, 15, 11, 7, 16, 12, 8, 17, 13, 9, /* thumb 1-12 */
	5,	/* CPI button behind the wheel */
	18,	/* wheel up */
	19,	/* wheel down */
};

/*
 * Sensor code for 100 to 18000 dpi in steps of 100, from rivalcfg's
 * TrueMove Air table (rivalcfg/devices/dpi/truemove_air.py).
 */
static const uint8_t aerox_dpi_codes[] = {
	0x00, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x09, 0x0a, 0x0b, 0x0c, 0x0d,
	0x0e, 0x10, 0x11, 0x12, 0x13, 0x14, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b,
	0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x23, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a,
	0x2c, 0x2d, 0x2e, 0x2f, 0x30, 0x32, 0x33, 0x34, 0x35, 0x36, 0x38, 0x39,
	0x3a, 0x3b, 0x3c, 0x3e, 0x3f, 0x40, 0x41, 0x42, 0x44, 0x45, 0x46, 0x47,
	0x48, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x50, 0x51, 0x52, 0x53, 0x54, 0x56,
	0x57, 0x58, 0x59, 0x5a, 0x5c, 0x5d, 0x5e, 0x5f, 0x60, 0x62, 0x63, 0x64,
	0x65, 0x66, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6e, 0x6f, 0x70, 0x71, 0x72,
	0x74, 0x75, 0x76, 0x77, 0x78, 0x7a, 0x7b, 0x7c, 0x7d, 0x7e, 0x80, 0x81,
	0x82, 0x83, 0x84, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x8c, 0x8d, 0x8e, 0x8f,
	0x90, 0x92, 0x93, 0x94, 0x95, 0x96, 0x98, 0x99, 0x9a, 0x9b, 0x9c, 0x9e,
	0x9f, 0xa0, 0xa1, 0xa2, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xaa, 0xab, 0xac,
	0xad, 0xae, 0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9,
	0xba, 0xbb, 0xbc, 0xbd, 0xbf, 0xc0, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
	0xc9, 0xca, 0xcb, 0xcc, 0xcd, 0xcf, 0xd0, 0xd1, 0xd2, 0xd3, 0xd5, 0xd6,
};

#define AEROX_DPI_MIN	100
#define AEROX_DPI_STEP	100

/* Report rate codes, indexed by code. */
static const unsigned int aerox_report_rates_by_code[] = { 1000, 500, 250, 125 };
static const unsigned int aerox_report_rates[] = { 125, 250, 500, 1000 };

/* Receiver product IDs. Writes through these need AEROX_CMD_RECEIVER. */
static const uint16_t aerox_receiver_pids[] = {
	0x1858,	/* Aerox 9 Wireless */
	0x1874,	/* Aerox 9 Wireless WOW Edition */
};

struct aerox_data {
	bool receiver;
	/* 0 over USB, AEROX_BT_REPORT_ID over Bluetooth. */
	uint8_t report_id;
	/* Last table read from or written to the device. */
	uint8_t table[AEROX_TABLE_SIZE];
	/* Startup lighting: rainbow flag, reactive flag. */
	uint8_t startup[2];
	/*
	 * Illumination settings: brightness (0f is full, 00 is off), 01,
	 * Smart Illumination flag, 00, dim timer in ms (24-bit LE).
	 */
	uint8_t illumination[7];
	bool reactive;
};

static int
aerox_test_hidraw(struct ratbag_device *device)
{
	return ratbag_hidraw_get_usage_page(device, 0) == AEROX_USAGE_PAGE ||
	       ratbag_hidraw_get_usage_page(device, AEROX_BT_REPORT_ID) == AEROX_USAGE_PAGE;
}

/*
 * Wait up to timeout_ms for one input report and copy it to reply without
 * the report ID. Returns the copied length, 0 for a report from another
 * collection, or a negative error.
 */
static int
aerox_recv(struct ratbag_device *device, int timeout_ms,
	   uint8_t reply[AEROX_REPORT_SIZE])
{
	struct aerox_data *drv_data = ratbag_get_drv_data(device);
	struct pollfd fds = { .fd = device->hidraw[0].fd, .events = POLLIN };
	uint8_t buf[AEROX_REPORT_SIZE + 1];
	size_t skip = drv_data->report_id ? 1 : 0;
	int rc;

	rc = poll(&fds, 1, timeout_ms);
	if (rc < 0)
		return -errno;
	if (rc == 0)
		return -ETIMEDOUT;

	rc = read(fds.fd, buf, sizeof(buf));
	if (rc < 0)
		return -errno;

	log_buf_raw(device->ratbag, "input report:  ", buf, rc);
	if ((size_t)rc <= skip || (skip && buf[0] != drv_data->report_id))
		return 0;

	rc -= (int)skip;
	if (rc > AEROX_REPORT_SIZE)
		rc = AEROX_REPORT_SIZE;
	memcpy(reply, &buf[skip], (size_t)rc);

	return rc;
}

/* Discard pending input reports, waiting up to timeout_ms for each. */
static void
aerox_drain(struct ratbag_device *device, int timeout_ms)
{
	struct pollfd fds = { .fd = device->hidraw[0].fd, .events = POLLIN };
	uint8_t buf[AEROX_REPORT_SIZE];

	while (poll(&fds, 1, timeout_ms) > 0) {
		if (read(fds.fd, buf, sizeof(buf)) <= 0)
			break;
	}
}

/* Wait for an input report whose first byte is cmd. */
static int
aerox_wait_reply(struct ratbag_device *device, uint8_t cmd,
		 uint8_t reply[AEROX_REPORT_SIZE])
{
	uint64_t end = now(CLOCK_MONOTONIC_RAW) / 1000000 + AEROX_READ_TIMEOUT_MS;

	for (;;) {
		uint64_t ms = now(CLOCK_MONOTONIC_RAW) / 1000000;
		int rc;

		if (ms >= end)
			return -ETIMEDOUT;

		rc = aerox_recv(device, (int)(end - ms), reply);
		if (rc < 0)
			return rc;
		if (rc > 0 && reply[0] == cmd)
			return rc;
	}
}

static int
aerox_send(struct ratbag_device *device, const uint8_t *cmd, size_t len)
{
	struct aerox_data *drv_data = ratbag_get_drv_data(device);
	/* Report ID, then the 64-byte report. */
	uint8_t buf[AEROX_REPORT_SIZE + 1] = { drv_data->report_id };

	if (len == 0 || len > AEROX_REPORT_SIZE)
		return -EINVAL;

	memcpy(&buf[1], cmd, len);

	return ratbag_hidraw_output_report(device, buf, sizeof(buf));
}

static int
aerox_read(struct ratbag_device *device, const uint8_t *cmd, size_t len,
	   uint8_t reply[AEROX_REPORT_SIZE])
{
	int rc;

	aerox_drain(device, 0);

	rc = aerox_send(device, cmd, len);
	if (rc < 0)
		return rc;

	rc = aerox_wait_reply(device, cmd[0], reply);
	if (rc < 0)
		return rc;

	return 0;
}

static int
aerox_write(struct ratbag_device *device, const uint8_t *cmd, size_t len)
{
	struct aerox_data *drv_data = ratbag_get_drv_data(device);
	uint8_t buf[AEROX_REPORT_SIZE];
	uint8_t reply[AEROX_REPORT_SIZE];
	int rc;

	if (len == 0 || len > sizeof(buf))
		return -EINVAL;

	memcpy(buf, cmd, len);
	if (drv_data->receiver)
		buf[0] |= AEROX_CMD_RECEIVER;

	aerox_drain(device, 0);

	rc = aerox_send(device, buf, len);
	if (rc < 0)
		return rc;

	if (drv_data->receiver || drv_data->report_id) {
		/*
		 * The receiver confirms each write by echoing the command, and
		 * so does the mouse over Bluetooth. Waiting for the echo also
		 * skips the pointer reports that share the Bluetooth node.
		 */
		rc = aerox_wait_reply(device, buf[0], reply);
		if (rc < 0) {
			log_error(device->ratbag,
				  "%s: no reply to command 0x%02x, is the mouse switched on?\n",
				  device->name, buf[0]);
			return rc;
		}
	} else {
		/* Wired writes are echoed too, but take effect without waiting for it. */
		aerox_drain(device, 20);
	}

	msleep(10);

	return 0;
}

/*
 * The version is informational, so a missing or odd reply is not an error.
 * Through the receiver 0x90 returns the receiver's own version instead of
 * the mouse's, and 0xd0 only returns 40 ff, so the receiver gets no version.
 */
static void
aerox_read_firmware(struct ratbag_device *device)
{
	struct aerox_data *drv_data = ratbag_get_drv_data(device);
	uint8_t cmd[] = { AEROX_CMD_FIRMWARE };
	uint8_t reply[AEROX_REPORT_SIZE];
	int rc;

	if (drv_data->receiver)
		return;

	aerox_drain(device, 0);

	if (aerox_send(device, cmd, sizeof(cmd)) < 0)
		return;
	rc = aerox_recv(device, AEROX_READ_TIMEOUT_MS, reply);
	if (rc <= 0)
		return;

	for (int i = 0; i < rc; i++) {
		if (reply[i] == '\0') {
			if (i > 0)
				ratbag_device_set_firmware_version(device, (char *)reply);
			return;
		}
		if ((reply[i] < '0' || reply[i] > '9') && reply[i] != '.')
			return;
	}
}

static unsigned int
aerox_dpi_from_code(uint8_t code)
{
	for (size_t i = 0; i < ARRAY_LENGTH(aerox_dpi_codes); i++) {
		if (aerox_dpi_codes[i] == code)
			return AEROX_DPI_MIN + (unsigned int)i * AEROX_DPI_STEP;
	}

	return 0;
}

static int
aerox_code_from_dpi(unsigned int dpi)
{
	unsigned int idx;

	if (dpi < AEROX_DPI_MIN || dpi % AEROX_DPI_STEP)
		return -EINVAL;

	idx = (dpi - AEROX_DPI_MIN) / AEROX_DPI_STEP;
	if (idx >= ARRAY_LENGTH(aerox_dpi_codes))
		return -EINVAL;

	return aerox_dpi_codes[idx];
}

static unsigned int
aerox_modifier_from_usage(uint8_t usage)
{
	switch (usage) {
	case 0xe0: return MODIFIER_LEFTCTRL;
	case 0xe1: return MODIFIER_LEFTSHIFT;
	case 0xe2: return MODIFIER_LEFTALT;
	case 0xe3: return MODIFIER_LEFTMETA;
	case 0xe4: return MODIFIER_RIGHTCTRL;
	case 0xe5: return MODIFIER_RIGHTSHIFT;
	case 0xe6: return MODIFIER_RIGHTALT;
	case 0xe7: return MODIFIER_RIGHTMETA;
	default: return 0;
	}
}

static void
aerox_set_unknown(struct ratbag_button *button, const uint8_t *field)
{
	struct ratbag_button_action action = BUTTON_ACTION_UNKNOWN;

	log_debug(button->profile->device->ratbag,
		  "button %u: unknown action %02x %02x %02x %02x %02x\n",
		  button->index, field[0], field[1], field[2], field[3], field[4]);
	ratbag_button_set_action(button, &action);
}

static void
aerox_parse_keyboard(struct ratbag_button *button, const uint8_t *field)
{
	struct ratbag_device *device = button->profile->device;
	unsigned int modifiers = 0;
	uint8_t key_usage = 0;
	unsigned int key;

	/* Up to 3 modifier usages, then the key usage. Zero ends the list. */
	for (int i = 1; i < AEROX_FIELD_SIZE && field[i]; i++) {
		if (key_usage) {
			unsigned int modifier = aerox_modifier_from_usage(key_usage);

			if (!modifier) {
				aerox_set_unknown(button, field);
				return;
			}
			modifiers |= modifier;
		}
		key_usage = field[i];
	}

	key = ratbag_hidraw_get_keycode_from_keyboard_usage(device, key_usage);
	if (!key) {
		aerox_set_unknown(button, field);
		return;
	}

	ratbag_button_macro_new_from_keycode(button, key, modifiers);
}

static void
aerox_parse_field(struct ratbag_button *button, const uint8_t *field)
{
	struct ratbag_device *device = button->profile->device;
	struct ratbag_button_action action = BUTTON_ACTION_NONE;
	unsigned int key;

	switch (field[0]) {
	case AEROX_ACTION_DISABLED:
		break;
	case 0x01 ... 0x05:
		action.type = RATBAG_BUTTON_ACTION_TYPE_BUTTON;
		action.action.button = field[0];
		break;
	case AEROX_ACTION_RES_CYCLE:
		action.type = RATBAG_BUTTON_ACTION_TYPE_SPECIAL;
		action.action.special = RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_CYCLE_UP;
		break;
	case AEROX_ACTION_WHEEL_UP:
		action.type = RATBAG_BUTTON_ACTION_TYPE_SPECIAL;
		action.action.special = RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_UP;
		break;
	case AEROX_ACTION_WHEEL_DOWN:
		action.type = RATBAG_BUTTON_ACTION_TYPE_SPECIAL;
		action.action.special = RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_DOWN;
		break;
	case AEROX_ACTION_KEYBOARD:
		aerox_parse_keyboard(button, field);
		return;
	case AEROX_ACTION_CONSUMER:
		key = ratbag_hidraw_get_keycode_from_consumer_usage(device, field[1]);
		if (!key) {
			aerox_set_unknown(button, field);
			return;
		}
		action.type = RATBAG_BUTTON_ACTION_TYPE_KEY;
		action.action.key = key;
		break;
	default:
		aerox_set_unknown(button, field);
		return;
	}

	ratbag_button_set_action(button, &action);
}

static int
aerox_encode_keyboard(struct ratbag_device *device, unsigned int key,
		      unsigned int modifiers, uint8_t *field)
{
	static const uint8_t modifier_usages[] = {
		0xe0, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
	};
	uint8_t usage;
	int idx = 0;

	if (__builtin_popcount(modifiers) > AEROX_MAX_MODIFIERS) {
		log_error(device->ratbag, "%s: at most %d modifiers per button\n",
			  device->name, AEROX_MAX_MODIFIERS);
		return -EINVAL;
	}

	usage = ratbag_hidraw_get_keyboard_usage_from_keycode(device, key);
	if (usage) {
		field[idx++] = AEROX_ACTION_KEYBOARD;
		for (size_t i = 0; i < ARRAY_LENGTH(modifier_usages); i++) {
			if (modifiers & (1U << i))
				field[idx++] = modifier_usages[i];
		}
		field[idx] = usage;
		return 0;
	}

	if (!modifiers) {
		uint16_t consumer = ratbag_hidraw_get_consumer_usage_from_keycode(device, key);

		if (consumer && consumer <= 0xff) {
			field[0] = AEROX_ACTION_CONSUMER;
			field[1] = (uint8_t)consumer;
			return 0;
		}
	}

	log_error(device->ratbag, "%s: key %u cannot be assigned to a button\n",
		  device->name, key);
	return -EINVAL;
}

static int
aerox_encode_field(struct ratbag_button *button, uint8_t *field)
{
	struct ratbag_device *device = button->profile->device;
	struct ratbag_button_action *action = &button->action;
	unsigned int key, modifiers;

	memset(field, 0, AEROX_FIELD_SIZE);

	switch (action->type) {
	case RATBAG_BUTTON_ACTION_TYPE_NONE:
		field[0] = AEROX_ACTION_DISABLED;
		return 0;
	case RATBAG_BUTTON_ACTION_TYPE_BUTTON:
		if (action->action.button < 1 || action->action.button > 5)
			return -EINVAL;
		field[0] = (uint8_t)action->action.button;
		return 0;
	case RATBAG_BUTTON_ACTION_TYPE_SPECIAL:
		switch (action->action.special) {
		case RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_CYCLE_UP:
			field[0] = AEROX_ACTION_RES_CYCLE;
			return 0;
		case RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_UP:
			field[0] = AEROX_ACTION_WHEEL_UP;
			return 0;
		case RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_DOWN:
			field[0] = AEROX_ACTION_WHEEL_DOWN;
			return 0;
		default:
			return -EINVAL;
		}
	case RATBAG_BUTTON_ACTION_TYPE_KEY:
		return aerox_encode_keyboard(device, action->action.key, 0, field);
	case RATBAG_BUTTON_ACTION_TYPE_MACRO:
		if (ratbag_action_keycode_from_macro(action, &key, &modifiers) < 0) {
			log_error(device->ratbag,
				  "%s: button %u: only single keys with modifiers are supported\n",
				  device->name, button->index);
			return -EINVAL;
		}
		return aerox_encode_keyboard(device, key, modifiers, field);
	default:
		return -EINVAL;
	}
}

static int
aerox_read_buttons(struct ratbag_profile *profile)
{
	struct ratbag_device *device = profile->device;
	struct aerox_data *drv_data = ratbag_get_drv_data(device);
	struct ratbag_button *button;
	uint8_t reply[AEROX_REPORT_SIZE];
	size_t offset = 0;
	int rc;

	for (size_t page = 0; page < ARRAY_LENGTH(aerox_page_fields); page++) {
		uint8_t cmd[] = { AEROX_CMD_BUTTONS | AEROX_CMD_READ, (uint8_t)page };
		size_t size = aerox_page_fields[page] * AEROX_FIELD_SIZE;

		rc = aerox_read(device, cmd, sizeof(cmd), reply);
		if (rc < 0)
			return rc;

		memcpy(&drv_data->table[offset], &reply[1], size);
		offset += size;
	}

	ratbag_profile_for_each_button(profile, button) {
		unsigned int slot = aerox9_button_slots[button->index];

		aerox_parse_field(button, &drv_data->table[slot * AEROX_FIELD_SIZE]);
	}

	return 0;
}

static int
aerox_read_dpi(struct ratbag_profile *profile)
{
	struct ratbag_device *device = profile->device;
	struct ratbag_resolution *resolution;
	uint8_t cmd[] = { AEROX_CMD_DPI | AEROX_CMD_READ };
	uint8_t reply[AEROX_REPORT_SIZE];
	unsigned int count, selected;
	int rc;

	rc = aerox_read(device, cmd, sizeof(cmd), reply);
	if (rc < 0)
		return rc;

	/* count, selected (0-based), then one sensor code per preset */
	count = reply[1];
	selected = reply[2];
	if (count < 1 || count > AEROX_NUM_DPI || selected >= count) {
		log_error(device->ratbag, "%s: invalid dpi reply (%u presets, %u selected)\n",
			  device->name, count, selected);
		return -EPROTO;
	}

	ratbag_profile_for_each_resolution(profile, resolution) {
		unsigned int dpi = 0;

		if (resolution->index < count)
			dpi = aerox_dpi_from_code(reply[3 + resolution->index]);

		if (dpi == 0) {
			resolution->is_disabled = true;
			dpi = 400 * (resolution->index + 1);
		}

		ratbag_resolution_set_resolution(resolution, dpi, dpi);
		resolution->is_active = resolution->index == selected;
		resolution->is_default = resolution->is_active;
	}

	return 0;
}

static int
aerox_read_report_rate(struct ratbag_profile *profile)
{
	uint8_t cmd[] = { AEROX_CMD_REPORT_RATE | AEROX_CMD_READ };
	uint8_t reply[AEROX_REPORT_SIZE];
	int rc;

	rc = aerox_read(profile->device, cmd, sizeof(cmd), reply);
	if (rc < 0)
		return rc;

	if (reply[1] < ARRAY_LENGTH(aerox_report_rates_by_code))
		profile->hz = aerox_report_rates_by_code[reply[1]];

	return 0;
}

/*
 * The zone colors cannot be read back. The startup lighting setting
 * says whether the mouse starts in rainbow mode, so report that.
 */
static int
aerox_read_leds(struct ratbag_profile *profile)
{
	struct aerox_data *drv_data = ratbag_get_drv_data(profile->device);
	uint8_t cmd[] = { AEROX_CMD_STARTUP_LIGHTING | AEROX_CMD_READ };
	uint8_t reply[AEROX_REPORT_SIZE];
	struct ratbag_led *led;
	int rc;

	rc = aerox_read(profile->device, cmd, sizeof(cmd), reply);
	if (rc < 0)
		return rc;

	drv_data->startup[0] = reply[1] ? 1 : 0;
	drv_data->startup[1] = reply[2] ? 1 : 0;

	cmd[0] = AEROX_CMD_ILLUMINATION | AEROX_CMD_READ;
	rc = aerox_read(profile->device, cmd, sizeof(cmd), reply);
	if (rc < 0)
		return rc;
	memcpy(drv_data->illumination, &reply[1], sizeof(drv_data->illumination));

	cmd[0] = AEROX_CMD_REACTIVE | AEROX_CMD_READ;
	rc = aerox_read(profile->device, cmd, sizeof(cmd), reply);
	if (rc < 0)
		return rc;
	drv_data->reactive = reply[1] != 0;

	ratbag_profile_for_each_led(profile, led) {
		if (!drv_data->illumination[0])
			led->mode = RATBAG_LED_OFF;
		else if (drv_data->startup[0])
			led->mode = RATBAG_LED_CYCLE;
		else
			led->mode = RATBAG_LED_ON;
	}

	return 0;
}

static int
aerox_probe(struct ratbag_device *device)
{
	_cleanup_free_ struct aerox_data *drv_data = NULL;
	struct ratbag_profile *profile;
	struct ratbag_resolution *resolution;
	struct ratbag_button *button;
	struct ratbag_led *led;
	unsigned int dpis[ARRAY_LENGTH(aerox_dpi_codes)];
	int rc;

	rc = ratbag_find_hidraw(device, aerox_test_hidraw);
	if (rc)
		return rc;

	drv_data = zalloc(sizeof(*drv_data));
	for (size_t i = 0; i < ARRAY_LENGTH(aerox_receiver_pids); i++) {
		if (device->ids.product == aerox_receiver_pids[i])
			drv_data->receiver = true;
	}
	if (ratbag_hidraw_get_usage_page(device, 0) != AEROX_USAGE_PAGE)
		drv_data->report_id = AEROX_BT_REPORT_ID;
	ratbag_set_drv_data(device, drv_data);

	/* Both connections report the same USB name. The data files name them apart. */
	free(device->name);
	device->name = strdup_safe(ratbag_device_data_get_name(device->data));

	for (size_t i = 0; i < ARRAY_LENGTH(dpis); i++)
		dpis[i] = AEROX_DPI_MIN + (unsigned int)i * AEROX_DPI_STEP;

	ratbag_device_init_profiles(device,
				    AEROX_NUM_PROFILES,
				    AEROX_NUM_DPI,
				    ARRAY_LENGTH(aerox9_button_slots),
				    AEROX_NUM_LEDS);

	profile = ratbag_device_get_profile(device, 0);
	profile->is_active = true;
	ratbag_profile_set_report_rate_list(profile, aerox_report_rates,
					    ARRAY_LENGTH(aerox_report_rates));

	ratbag_profile_for_each_resolution(profile, resolution) {
		ratbag_resolution_set_dpi_list(resolution, dpis, ARRAY_LENGTH(dpis));
		ratbag_resolution_set_cap(resolution, RATBAG_RESOLUTION_CAP_DISABLE);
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
		led->brightness = 255;
		ratbag_led_set_mode_capability(led, RATBAG_LED_OFF);
		ratbag_led_set_mode_capability(led, RATBAG_LED_ON);
		ratbag_led_set_mode_capability(led, RATBAG_LED_CYCLE);
	}

	aerox_read_firmware(device);

	rc = aerox_read_buttons(profile);
	if (rc == 0)
		rc = aerox_read_dpi(profile);
	if (rc == 0)
		rc = aerox_read_report_rate(profile);
	if (rc == 0)
		rc = aerox_read_leds(profile);

	ratbag_profile_unref(profile);

	if (rc < 0) {
		log_error(device->ratbag, "%s: failed to read the settings: %s\n",
			  device->name, strerror(-rc));
		ratbag_set_drv_data(device, NULL);
		ratbag_close_hidraw(device);
		return rc == -ETIMEDOUT ? -ENODEV : rc;
	}

	drv_data = NULL; /* now owned by the device */

	return 0;
}

static int
aerox_write_buttons(struct ratbag_profile *profile)
{
	struct ratbag_device *device = profile->device;
	struct aerox_data *drv_data = ratbag_get_drv_data(device);
	struct ratbag_button *button;
	uint8_t table[AEROX_TABLE_SIZE];
	size_t offset = 0;
	int rc;

	/* Keep the bytes of unchanged buttons and of the unused slots. */
	memcpy(table, drv_data->table, sizeof(table));

	ratbag_profile_for_each_button(profile, button) {
		unsigned int slot = aerox9_button_slots[button->index];

		if (!button->dirty)
			continue;

		rc = aerox_encode_field(button, &table[slot * AEROX_FIELD_SIZE]);
		if (rc < 0) {
			log_error(device->ratbag, "%s: cannot encode button %u\n",
				  device->name, button->index);
			return rc;
		}
	}

	for (size_t page = 0; page < ARRAY_LENGTH(aerox_page_fields); page++) {
		uint8_t cmd[2 + 8 * AEROX_FIELD_SIZE] = { AEROX_CMD_BUTTONS, (uint8_t)page };
		size_t size = aerox_page_fields[page] * AEROX_FIELD_SIZE;

		memcpy(&cmd[2], &table[offset], size);
		offset += size;

		rc = aerox_write(device, cmd, 2 + size);
		if (rc < 0)
			return rc;
	}

	memcpy(drv_data->table, table, sizeof(table));

	return 0;
}

static int
aerox_write_dpi(struct ratbag_profile *profile)
{
	struct ratbag_device *device = profile->device;
	struct ratbag_resolution *resolution;
	uint8_t cmd[3 + AEROX_NUM_DPI] = { AEROX_CMD_DPI };
	unsigned int count = 0, selected = 0;

	ratbag_profile_for_each_resolution(profile, resolution) {
		int code;

		if (resolution->is_disabled)
			continue;

		code = aerox_code_from_dpi(resolution->dpi_x);
		if (code < 0) {
			log_error(device->ratbag, "%s: unsupported resolution %u dpi\n",
				  device->name, resolution->dpi_x);
			return -EINVAL;
		}

		if (resolution->is_active)
			selected = count;
		cmd[3 + count++] = (uint8_t)code;
	}

	if (count == 0)
		return -EINVAL;

	cmd[1] = (uint8_t)count;
	cmd[2] = (uint8_t)selected;

	return aerox_write(device, cmd, 3 + count);
}

static int
aerox_write_report_rate(struct ratbag_profile *profile)
{
	uint8_t cmd[] = { AEROX_CMD_REPORT_RATE, 0 };

	for (size_t i = 0; i < ARRAY_LENGTH(aerox_report_rates_by_code); i++) {
		if (aerox_report_rates_by_code[i] == profile->hz) {
			cmd[1] = (uint8_t)i;
			return aerox_write(profile->device, cmd, sizeof(cmd));
		}
	}

	return -EINVAL;
}

/*
 * There is no rainbow command as such. AEROX_CMD_SHOW_STARTUP makes all
 * zones show the startup lighting, so cycle mode sets the startup lighting
 * to rainbow first. A zone color sent afterwards replaces the rainbow on
 * that zone only.
 */
static int
aerox_write_leds(struct ratbag_profile *profile)
{
	struct ratbag_device *device = profile->device;
	struct aerox_data *drv_data = ratbag_get_drv_data(device);
	struct ratbag_led *led;
	uint8_t rainbow = 0;
	uint8_t brightness;
	bool lit = false;
	int rc;

	ratbag_profile_for_each_led(profile, led) {
		if (led->mode == RATBAG_LED_CYCLE)
			rainbow = 1;
		if (led->mode != RATBAG_LED_OFF)
			lit = true;
	}

	/*
	 * Piper has no controls for these, and both blank the LEDs:
	 * Smart Illumination while the mouse moves, reactive lighting on
	 * clicks. Switch them off so the mouse shows what was set. The dim
	 * timer is kept.
	 *
	 * Brightness 0 hides every zone color, the way SteelSeries GG
	 * disables illumination. Zone colors can't be read back, so a read
	 * only sees the LEDs as off when brightness is 0. Set it to 0 when
	 * every zone is off. When a zone is lit, restore full brightness if
	 * it is 0, and keep a brightness set in GG otherwise.
	 */
	brightness = drv_data->illumination[0];
	if (!lit)
		brightness = 0;
	else if (!brightness)
		brightness = AEROX_BRIGHTNESS_FULL;

	if (drv_data->illumination[2] || brightness != drv_data->illumination[0]) {
		uint8_t cmd[1 + sizeof(drv_data->illumination)] = { AEROX_CMD_ILLUMINATION };

		drv_data->illumination[0] = brightness;
		drv_data->illumination[2] = 0;
		memcpy(&cmd[1], drv_data->illumination, sizeof(drv_data->illumination));
		rc = aerox_write(device, cmd, sizeof(cmd));
		if (rc < 0)
			return rc;
	}

	if (drv_data->reactive) {
		uint8_t cmd[] = { AEROX_CMD_REACTIVE, 0, 0, 0, 0, 0 };

		rc = aerox_write(device, cmd, sizeof(cmd));
		if (rc < 0)
			return rc;
		drv_data->reactive = false;
	}

	/* Keep the startup lighting in step, so the mode survives a power cycle. */
	if (rainbow != drv_data->startup[0] || drv_data->startup[1]) {
		uint8_t cmd[] = { AEROX_CMD_STARTUP_LIGHTING, rainbow, 0 };

		rc = aerox_write(device, cmd, sizeof(cmd));
		if (rc < 0)
			return rc;
		drv_data->startup[0] = rainbow;
		drv_data->startup[1] = 0;
	}

	if (rainbow) {
		uint8_t cmd[] = { AEROX_CMD_SHOW_STARTUP, 0xff };

		rc = aerox_write(device, cmd, sizeof(cmd));
		if (rc < 0)
			return rc;
	}

	ratbag_profile_for_each_led(profile, led) {
		uint8_t cmd[] = { AEROX_CMD_ZONE_COLOR, 0x01, (uint8_t)led->index, 0, 0, 0 };

		switch (led->mode) {
		case RATBAG_LED_CYCLE:
			continue;
		case RATBAG_LED_ON:
			cmd[3] = led->color.red;
			cmd[4] = led->color.green;
			cmd[5] = led->color.blue;
			break;
		case RATBAG_LED_OFF:
			break;
		default:
			return -EINVAL;
		}

		rc = aerox_write(device, cmd, sizeof(cmd));
		if (rc < 0)
			return rc;
	}

	return 0;
}

static int
aerox_commit(struct ratbag_device *device)
{
	struct ratbag_profile *profile;
	struct ratbag_resolution *resolution;
	struct ratbag_button *button;
	struct ratbag_led *led;
	bool dpi_dirty = false, buttons_dirty = false, leds_dirty = false;
	uint8_t save[] = { AEROX_CMD_SAVE, 0x00 };
	int rc;

	profile = ratbag_device_get_profile(device, 0);

	ratbag_profile_for_each_resolution(profile, resolution)
		dpi_dirty |= resolution->dirty;
	ratbag_profile_for_each_button(profile, button)
		buttons_dirty |= button->dirty;
	ratbag_profile_for_each_led(profile, led)
		leds_dirty |= led->dirty;

	rc = 0;
	if (profile->rate_dirty)
		rc = aerox_write_report_rate(profile);
	if (rc == 0 && dpi_dirty)
		rc = aerox_write_dpi(profile);
	if (rc == 0 && buttons_dirty)
		rc = aerox_write_buttons(profile);
	if (rc == 0 && leds_dirty)
		rc = aerox_write_leds(profile);
	if (rc == 0)
		rc = aerox_write(device, save, sizeof(save));

	ratbag_profile_unref(profile);

	if (rc < 0)
		log_error(device->ratbag, "%s: failed to write the settings: %s\n",
			  device->name, strerror(-rc));

	return rc;
}

static void
aerox_remove(struct ratbag_device *device)
{
	ratbag_close_hidraw(device);
	free(ratbag_get_drv_data(device));
}

struct ratbag_driver steelseries_aerox_driver = {
	.name = "SteelSeries Aerox",
	.id = "steelseries_aerox",
	.probe = aerox_probe,
	.remove = aerox_remove,
	.commit = aerox_commit,
};
