/*
 * Copyright © 2026 Kaloian Kozlev
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include "config.h"

#include <errno.h>
#include <linux/input-event-codes.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "libratbag-enums.h"
#include "libratbag-hidraw.h"
#include "libratbag-private.h"
#include "libratbag-util.h"

/*
 * Fury does not publish the Tanto T4 protocol. These report IDs and packet
 * layouts were determined by recording the official Windows application while
 * changing one setting at a time:
 *
 *   0x04 - DPI stages, active stage and sensor options
 *   0x05 - power settings and debounce (wired)
 *   0x06 - USB polling rate
 *   0x08 - programmable button assignments
 *
 * The mouse advertises these as HID feature reports. Sending a feature report
 * stores a complete settings block, rather than changing only one field.
 */
#define TANTO_REPORT_DPI 0x04
#define TANTO_REPORT_POWER 0x05
#define TANTO_REPORT_RATE 0x06
#define TANTO_REPORT_BUTTONS 0x08
#define TANTO_RATE_REPORT_SIZE 9
#define TANTO_WIRED_PID 0x3005
#define TANTO_DEBOUNCE_MIN 4
#define TANTO_DEBOUNCE_MAX 50
#define TANTO_DEBOUNCE_STEP 2

DEFINE_TRIVIAL_CLEANUP_FUNC(struct ratbag_profile *, ratbag_profile_unref);

/*
 * These are captured Main profile defaults, not hardware readback. The last
 * stage starts disabled and has no programmed DPI value in the template.
 */
static const unsigned int tanto_rates[] = { 125, 250, 500, 1000 };
static const unsigned int tanto_default_dpi[] = {
	800, 1600, 2400, 3200, 4800, 7200, 12000, 0,
};

/*
 * Report 0x08 contains eighteen three-byte entries even though the mouse has
 * only six configurable physical buttons. A synchronized video/USB capture
 * showed that UI buttons 1..6 map to protocol entries 1,2,3,7,8,4. The array
 * is zero-based because it is used as an offset into the C report buffer.
 */
static const uint8_t tanto_button_entries[] = { 0, 1, 2, 6, 7, 3 };

/*
 * Complete reports captured from the official software. Keep unexposed bytes
 * from these templates; a write may replace settings made outside libratbag
 * in the same report. Never send a template on probe or to an unrelated block.
 */
static const uint8_t tanto_default_dpi_report[52] = {
	0x04, 0x38, 0x01, 0x00, 0x01, 0x7f, 0x00, 0x00,
	0x12, 0x25, 0x38, 0x4b, 0x70, 0xa9, 0x8d, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
	0x02, 0xff, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00,
	0x00, 0xff, 0x00, 0xff, 0xff, 0xff, 0xff, 0x00,
	0xff, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0x01, 0x11, 0xd5,
};

static const uint8_t tanto_default_button_report[59] = {
	0x08, 0x3b, 0x01, 0x02, 0x00, 0x00, 0x03, 0x00,
	0x00, 0x04, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x3c,
	0x00, 0x00, 0x0d, 0x00, 0x00, 0x01, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x3c, 0x00, 0x00, 0x01, 0x00,
	0x00, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x01,
	0x00, 0x00, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00,
	0x01, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x09, 0x00,
	0x00, 0x00, 0xb7,
};

static const uint8_t tanto_default_power_report[13] = {
	TANTO_REPORT_POWER, 0x0f, 0x01, 0x00, 0x03, 0xa8, 0x00,
	0x00, 0xff, 0x01, 0x04, 0x01, 0xaf,
};

/*
 * The PAW3311 sensor does not store the displayed DPI value directly. The
 * official application translates each supported DPI value into this one-byte
 * sensor code. The table was recovered from the vendor executable and checked
 * against USB captures for 800/850 and 1600/1650 DPI.
 */
static const uint8_t tanto_dpi_codes[220] = {
	1,2,3,4,5,6,8,9,10,11,12,14,15,16,17,18,19,21,22,23,
	24,25,27,28,29,30,31,32,34,35,36,37,38,39,41,42,43,44,45,47,
	48,49,50,51,52,54,55,56,57,58,59,61,62,63,64,65,67,68,69,70,
	71,72,74,75,76,77,78,79,81,82,83,84,85,87,88,89,90,91,92,94,
	95,96,97,98,99,101,102,103,104,105,107,108,109,110,111,112,114,115,116,117,
	118,119,121,122,123,124,125,127,128,129,130,131,132,134,135,136,137,138,139,141,
	142,143,144,145,147,148,149,150,151,152,154,155,156,157,158,159,161,162,163,164,
	165,167,168,169,170,171,172,174,175,176,177,178,179,181,182,183,184,185,187,188,
	189,190,191,192,194,195,196,197,198,199,201,202,203,204,205,207,208,209,210,211,
	212,214,215,216,217,218,219,221,222,223,224,225,227,228,229,230,231,232,234,235,
	118,119,121,122,123,124,125,127,128,129,130,131,132,134,135,136,137,138,139,141,
};

static void
tanto_checksum(uint8_t *report, size_t size)
{
	size_t checksum_offset = size - 2;
	unsigned int sum = 0;

	/* Big-endian sum of the payload, excluding the three-byte header. */
	for (size_t i = 3; i < checksum_offset; i++)
		sum += report[i];
	report[checksum_offset] = (sum >> 8) & 0xff;
	report[checksum_offset + 1] = sum & 0xff;
}

static bool
tanto_is_wired(const struct ratbag_device *device)
{
	return device->ids.product == TANTO_WIRED_PID;
}

static int
tanto_test_hidraw(struct ratbag_device *device)
{
	_cleanup_(udev_device_unrefp) struct udev_device *hidraw =
		udev_device_new_from_subsystem_sysname(device->ratbag->udev, "hidraw",
						      device->hidraw[0].sysname);
	struct udev_device *interface;
	const char *number;

	if (!hidraw)
		return 0;
	interface = udev_device_get_parent_with_subsystem_devtype(hidraw, "usb", "usb_interface");
	if (!interface)
		return 0;
	number = udev_device_get_sysattr_value(interface, "bInterfaceNumber");
	if (!number || !streq(number, "02"))
		return 0;

	return ratbag_hidraw_has_report(device, TANTO_REPORT_DPI) &&
	       ratbag_hidraw_has_report(device, TANTO_REPORT_RATE) &&
	       ratbag_hidraw_has_report(device, TANTO_REPORT_BUTTONS) &&
	       (!tanto_is_wired(device) || ratbag_hidraw_has_report(device, TANTO_REPORT_POWER));
}

static int
tanto_set_feature(struct ratbag_device *device, uint8_t *report, size_t size)
{
	/* report[0] is both the HID report ID and the first transmitted byte. */
	int rc = ratbag_hidraw_set_feature_report(device, report[0], report, size);

	if (rc == (int)size)
		return 0;
	log_error(device->ratbag, "%s: Feature report %#04x wrote %d (expected %zu)\n",
		  device->name, report[0], rc, size);
	return rc < 0 ? rc : -EIO;
}

#define TANTO_DPI_LOW_STEP 50
#define TANTO_DPI_LOW_COUNT 200
#define TANTO_DPI_HIGH_STEP 100
#define TANTO_DPI_LOW_MAX (TANTO_DPI_LOW_STEP * TANTO_DPI_LOW_COUNT)

static int
tanto_encode_dpi(unsigned int dpi, uint8_t *code, uint8_t *high_range)
{
	unsigned int index;

	if (dpi < TANTO_DPI_LOW_STEP)
		return -EINVAL;
	if (dpi <= TANTO_DPI_LOW_MAX) {
		if (dpi % TANTO_DPI_LOW_STEP)
			return -EINVAL;
		index = dpi / TANTO_DPI_LOW_STEP;
	} else {
		if (dpi % TANTO_DPI_HIGH_STEP)
			return -EINVAL;
		index = TANTO_DPI_LOW_COUNT + (dpi - TANTO_DPI_LOW_MAX) / TANTO_DPI_HIGH_STEP;
	}
	if (index > ARRAY_LENGTH(tanto_dpi_codes))
		return -EINVAL;
	*code = tanto_dpi_codes[index - 1];
	*high_range = index > TANTO_DPI_LOW_COUNT;
	return 0;
}

static void
tanto_init_button(struct ratbag_button *button, unsigned int index)
{
	static const struct ratbag_button_action defaults[] = {
		BUTTON_ACTION_BUTTON(1),
		BUTTON_ACTION_BUTTON(2),
		BUTTON_ACTION_BUTTON(3),
		BUTTON_ACTION_NONE,
		BUTTON_ACTION_NONE,
		BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_CYCLE_UP),
	};

	/* Limit clients to the action families this backend can safely encode. */
	ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_NONE);
	ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_BUTTON);
	ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_SPECIAL);
	ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_KEY);
	ratbag_button_set_action(button, &defaults[index]);
}

static int
tanto_probe(struct ratbag_device *device)
{
	_cleanup_(ratbag_profile_unrefp) struct ratbag_profile *profile = NULL;
	struct ratbag_resolution *resolution;
	struct ratbag_button *button;
	unsigned int dpis[ARRAY_LENGTH(tanto_dpi_codes)];
	int rc;

	/* Find and open the one HID interface that carries configuration reports. */
	rc = ratbag_find_hidraw(device, tanto_test_hidraw);
	if (rc)
		return rc;

	ratbag_device_init_profiles(device, 1, ARRAY_LENGTH(tanto_default_dpi),
				    ARRAY_LENGTH(tanto_button_entries), 0);
	profile = ratbag_device_get_profile(device, 0);
	profile->is_active = true;
	profile->is_enabled = true;
	profile->hz = 1000;
	/* Be explicit that displayed values are defaults, not device readback. */
	ratbag_profile_set_cap(profile, RATBAG_PROFILE_CAP_WRITE_ONLY);
	ratbag_profile_set_report_rate_list(profile, tanto_rates,
					    ARRAY_LENGTH(tanto_rates));

	/* Don't add new sensor/power controls on the unverified receiver path. */
	if (tanto_is_wired(device)) {
		unsigned int debounces[(TANTO_DEBOUNCE_MAX - TANTO_DEBOUNCE_MIN) /
				       TANTO_DEBOUNCE_STEP + 1];

		for (size_t i = 0; i < ARRAY_LENGTH(debounces); i++)
			debounces[i] = TANTO_DEBOUNCE_MIN + i * TANTO_DEBOUNCE_STEP;
		profile->angle_snapping = tanto_default_dpi_report[3];
		profile->debounce = tanto_default_power_report[10] * TANTO_DEBOUNCE_STEP;
		ratbag_profile_set_debounce_list(profile, debounces, ARRAY_LENGTH(debounces));
	}

	for (size_t i = 0; i < TANTO_DPI_LOW_COUNT; i++)
		dpis[i] = (i + 1) * TANTO_DPI_LOW_STEP;
	for (size_t i = TANTO_DPI_LOW_COUNT; i < ARRAY_LENGTH(dpis); i++)
		dpis[i] = TANTO_DPI_LOW_MAX + (i + 1 - TANTO_DPI_LOW_COUNT) * TANTO_DPI_HIGH_STEP;

	ratbag_profile_for_each_resolution(profile, resolution) {
		resolution->dpi_x = resolution->dpi_y =
			tanto_default_dpi[resolution->index];
		resolution->is_active = resolution->index + 1 == tanto_default_dpi_report[24];
		resolution->is_default = resolution->is_active;
		resolution->is_disabled = !(tanto_default_dpi_report[5] & (1 << resolution->index));
		ratbag_resolution_set_dpi_list(resolution, dpis, ARRAY_LENGTH(dpis));
		ratbag_resolution_set_cap(resolution, RATBAG_RESOLUTION_CAP_DISABLE);
	}

	ratbag_profile_for_each_button(profile, button)
		tanto_init_button(button, button->index);

	return 0;
}

static int
tanto_prepare_rate(unsigned int hz, uint8_t report[TANTO_RATE_REPORT_SIZE])
{
	static const uint8_t template[TANTO_RATE_REPORT_SIZE] = {
		TANTO_REPORT_RATE, TANTO_RATE_REPORT_SIZE, 0x01,
	};
	uint8_t interval;

	if (hz != 125 && hz != 250 && hz != 500 && hz != 1000)
		return -EINVAL;
	/*
	 * The packet stores the report interval in milliseconds and its one's
	 * complement. Example: 500 Hz -> interval 2 -> bytes 02 fd.
	 */
	memcpy(report, template, sizeof(template));
	interval = 1000 / hz;
	report[3] = interval;
	report[4] = interval ^ 0xff;
	return 0;
}

static int
tanto_prepare_dpi(struct ratbag_profile *profile, uint8_t report[sizeof(tanto_default_dpi_report)])
{
	struct ratbag_resolution *resolution;
	uint8_t enabled = 0;
	unsigned int active = 0;

	memcpy(report, tanto_default_dpi_report, sizeof(tanto_default_dpi_report));
	if (profile->angle_snapping_dirty || profile->angle_snapping != -1) {
		if (profile->angle_snapping != 0 && profile->angle_snapping != 1)
			return -EINVAL;
		report[3] = profile->angle_snapping;
	}
	ratbag_profile_for_each_resolution(profile, resolution) {
		unsigned int index = resolution->index;
		uint8_t code, high_range;
		int rc;

		/* The hardware supports one DPI value per stage, not separate X/Y. */
		if (resolution->dpi_x != resolution->dpi_y)
			return -EINVAL;
		if (!resolution->dpi_x && resolution->is_disabled)
			continue;
		rc = tanto_encode_dpi(resolution->dpi_x, &code, &high_range);
		if (rc)
			return rc;
		report[8 + index] = code;
		report[16 + index] = high_range;
		/* Bit N in byte 5 enables or disables DPI stage N. */
		if (!resolution->is_disabled)
			enabled |= 1 << index;
		if (resolution->is_active)
			active = index + 1;
	}
	/* Reject an unusable profile or an active stage that was disabled. */
	if (!active || !(enabled & (1 << (active - 1))))
		return -EINVAL;
	report[5] = enabled;
	report[24] = active;
	tanto_checksum(report, sizeof(tanto_default_dpi_report));
	return 0;
}

static int
tanto_prepare_power(int debounce, uint8_t report[sizeof(tanto_default_power_report)])
{
	if (debounce < TANTO_DEBOUNCE_MIN || debounce > TANTO_DEBOUNCE_MAX ||
	    debounce % TANTO_DEBOUNCE_STEP)
		return -EINVAL;

	/* libratbag can't edit the sleep/hibernation fields, so retain Main. */
	memcpy(report, tanto_default_power_report, sizeof(tanto_default_power_report));
	report[10] = debounce / TANTO_DEBOUNCE_STEP;
	tanto_checksum(report, sizeof(tanto_default_power_report));
	return 0;
}

static int
tanto_encode_button(const struct ratbag_button_action *action)
{
	static const uint8_t mouse[] = { 0, 0x02, 0x03, 0x04, 0x05, 0x06 };
	static const struct {
		enum ratbag_button_action_special action;
		uint8_t code;
	} special[] = {
		{ RATBAG_BUTTON_ACTION_SPECIAL_DOUBLECLICK, 0x07 },
		{ RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_UP, 0x09 },
		{ RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_DOWN, 0x0a },
		{ RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_LEFT, 0x0b },
		{ RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_RIGHT, 0x0c },
		{ RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_CYCLE_UP, 0x0d },
		{ RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_UP, 0x0e },
		{ RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_DOWN, 0x0f },
	};
	static const uint8_t keys[] = {
		[KEY_MEDIA] = 0x15, [KEY_PREVIOUSSONG] = 0x16, [KEY_NEXTSONG] = 0x17,
		[KEY_PLAYPAUSE] = 0x18, [KEY_STOPCD] = 0x19, [KEY_MUTE] = 0x1a,
		[KEY_VOLUMEUP] = 0x1b, [KEY_VOLUMEDOWN] = 0x1c, [KEY_CALC] = 0x1d,
		[KEY_EMAIL] = 0x1e, [KEY_FORWARD] = 0x20, [KEY_BACK] = 0x21,
		[KEY_STOP] = 0x22, [KEY_FILE] = 0x23, [KEY_REFRESH] = 0x24,
		[KEY_HOMEPAGE] = 0x25, [KEY_SEARCH] = 0x26,
	};
	unsigned int index;

	switch (action->type) {
	case RATBAG_BUTTON_ACTION_TYPE_NONE:
		return 0x01;
	case RATBAG_BUTTON_ACTION_TYPE_BUTTON:
		index = action->action.button;
		if (index < ARRAY_LENGTH(mouse) && mouse[index])
			return mouse[index];
		break;
	case RATBAG_BUTTON_ACTION_TYPE_SPECIAL:
		for (size_t i = 0; i < ARRAY_LENGTH(special); i++) {
			if (action->action.special == special[i].action)
				return special[i].code;
		}
		break;
	case RATBAG_BUTTON_ACTION_TYPE_KEY:
		index = action->action.key;
		if (index < ARRAY_LENGTH(keys) && keys[index])
			return keys[index];
		break;
	default:
		break;
	}
	return -ENOTSUP;
}

static int
tanto_prepare_buttons(struct ratbag_profile *profile, uint8_t report[sizeof(tanto_default_button_report)])
{
	struct ratbag_button *button;

	memcpy(report, tanto_default_button_report, sizeof(tanto_default_button_report));
	ratbag_profile_for_each_button(profile, button) {
		unsigned int offset = 3 + tanto_button_entries[button->index] * 3;
		int code = tanto_encode_button(&button->action);

		if (code < 0)
			return code;
		/* All supported actions have zero parameter bytes in the template. */
		report[offset] = code;
	}
	tanto_checksum(report, sizeof(tanto_default_button_report));
	return 0;
}

static int
tanto_commit(struct ratbag_device *device)
{
	_cleanup_(ratbag_profile_unrefp) struct ratbag_profile *profile =
		ratbag_device_get_profile(device, 0);
	struct ratbag_resolution *resolution;
	struct ratbag_button *button;
	uint8_t dpi[sizeof(tanto_default_dpi_report)];
	uint8_t power[sizeof(tanto_default_power_report)];
	uint8_t rate[TANTO_RATE_REPORT_SIZE];
	uint8_t buttons[sizeof(tanto_default_button_report)];
	bool dpi_dirty = profile->angle_snapping_dirty;
	bool buttons_dirty = false;
	int rc;

	if (!profile->dirty)
		return 0;

	if (!tanto_is_wired(device) && (profile->angle_snapping_dirty || profile->debounce_dirty))
		return -ENOTSUP;
	ratbag_profile_for_each_resolution(profile, resolution)
		dpi_dirty |= resolution->dirty;
	ratbag_profile_for_each_button(profile, button)
		buttons_dirty |= button->dirty;

	/* Preflight every modified block before starting a non-atomic write. */
	if (dpi_dirty) {
		rc = tanto_prepare_dpi(profile, dpi);
		if (rc)
			return rc;
	}
	if (profile->debounce_dirty) {
		rc = tanto_prepare_power(profile->debounce, power);
		if (rc)
			return rc;
	}
	if (profile->rate_dirty) {
		rc = tanto_prepare_rate(profile->hz, rate);
		if (rc)
			return rc;
	}
	if (buttons_dirty) {
		rc = tanto_prepare_buttons(profile, buttons);
		if (rc)
			return rc;
	}

	/* On failure, leave only the unconfirmed blocks dirty for a retry. */
	if (dpi_dirty) {
		rc = tanto_set_feature(device, dpi, sizeof(dpi));
		if (rc)
			return rc;
		profile->angle_snapping_dirty = false;
		ratbag_profile_for_each_resolution(profile, resolution)
			resolution->dirty = false;
	}
	if (profile->debounce_dirty) {
		rc = tanto_set_feature(device, power, sizeof(power));
		if (rc)
			return rc;
		profile->debounce_dirty = false;
	}
	if (profile->rate_dirty) {
		rc = tanto_set_feature(device, rate, sizeof(rate));
		if (rc)
			return rc;
		profile->rate_dirty = false;
	}
	if (buttons_dirty)
		return tanto_set_feature(device, buttons, sizeof(buttons));
	return 0;
}

struct ratbag_driver tanto_driver = {
	/* Registration record used by libratbag's generic driver dispatcher. */
	.name = "Fury Tanto T4",
	.id = "tanto",
	.probe = tanto_probe,
	.remove = ratbag_close_hidraw,
	.commit = tanto_commit,
};
