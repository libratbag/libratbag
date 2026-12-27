/*
 * Copyright © 2026 bardiz12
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
 * Driver for Yuan Da Xin (0x04f3:0x026e wired / 0x04f3:0x026f 2.4GHz) OEM
 * gaming mice (such as the Ryunix Kojin MX10 with PixArt PAW3395 sensor).
 *
 * Protocol overview (vendor HID interface 1):
 *   - Input Report 0x04 (32 bytes): live telemetry emitted after reading
 *     Feature Report 0x05 (online flag, active DPI stage, polling rate code,
 *     battery percentage, charging state, LED mode).
 *   - Feature Report 0x05 (32 bytes): firmware handshake ("1010"), online
 *     flag, and maximum supported polling rate class.
 *   - Feature Report 0x06 (32 bytes): write-only configuration command frame
 *     [0x06, cmd, seq, subcmd, checksum, payload...] followed by a GET_FEATURE
 *     0x06 read whose byte[1] == 0x01 indicates acknowledgement.
 */

#include "config.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "libratbag-enums.h"
#include "libratbag-hidraw.h"
#include "libratbag-private.h"
#include "libratbag-util.h"
#include "shared-macro.h"

#define YUANDAXIN_REPORT_ID_INPUT	0x04
#define YUANDAXIN_REPORT_ID_STATUS	0x05
#define YUANDAXIN_REPORT_ID_CMD		0x06

#define YUANDAXIN_REPORT_SIZE		32
#define YUANDAXIN_CMD_SUBCMD		0x01
#define YUANDAXIN_DPI_SUBCMD_X		0x02
#define YUANDAXIN_DPI_SUBCMD_Y		0x12
#define YUANDAXIN_ACK_OK		0x01
#define YUANDAXIN_CMD_DELAY_MS		60

#define YUANDAXIN_NUM_PROFILES		1
#define YUANDAXIN_NUM_RESOLUTIONS	6
#define YUANDAXIN_NUM_BUTTONS		6
#define YUANDAXIN_NUM_LEDS		1

#define YUANDAXIN_DPI_MIN		50
#define YUANDAXIN_DPI_MAX		26000
#define YUANDAXIN_DPI_STEP		50

#define YUANDAXIN_LED_MAX_DURATION_MS	10000

enum yuandaxin_cmd {
	YUANDAXIN_CMD_BUTTONS		= 0x01,
	YUANDAXIN_CMD_DPI		= 0x02,
	YUANDAXIN_CMD_DPI_COLORS	= 0x03,
	YUANDAXIN_CMD_POLLING_RATE	= 0x04,
	YUANDAXIN_CMD_LOD		= 0x05,
	YUANDAXIN_CMD_LIGHTING		= 0x06,
	YUANDAXIN_CMD_POWER_SLEEP	= 0x07,
	YUANDAXIN_CMD_SENSOR_OPTIONS	= 0x08,
};

enum yuandaxin_led_mode {
	YUANDAXIN_LED_OFF		= 0x00,
	YUANDAXIN_LED_SPECTRUM		= 0x01,
	YUANDAXIN_LED_BREATHING		= 0x02,
	YUANDAXIN_LED_STEADY		= 0x03,
	YUANDAXIN_LED_NEON		= 0x04,
	YUANDAXIN_LED_MARQUEE		= 0x05,
	YUANDAXIN_LED_CYCLING		= 0x06,
	YUANDAXIN_LED_WAVE		= 0x07,
};

struct yuandaxin_rate_map {
	uint8_t code;
	unsigned int hz;
};

static const struct yuandaxin_rate_map yuandaxin_rates[] = {
	{ 0x08, 125 },
	{ 0x04, 250 },
	{ 0x02, 500 },
	{ 0x01, 1000 },
	{ 0x11, 2000 },
	{ 0x12, 4000 },
	{ 0x14, 8000 },
};

static const unsigned int yuandaxin_default_dpis[YUANDAXIN_NUM_RESOLUTIONS] = {
	400, 800, 1600, 3200, 6400, 12000,
};

struct yuandaxin_data {
	uint8_t seq;
	uint8_t max_rate_code;
	uint8_t active_stage;
	uint8_t led_mode_raw;
};

struct yuandaxin_button_mapping {
	uint8_t code[3];
	struct ratbag_button_action action;
};

static const struct yuandaxin_button_mapping yuandaxin_button_mappings[] = {
	{ { 0x60, 0x00, 0x00 }, BUTTON_ACTION_NONE },
	{ { 0x10, 0x01, 0x00 }, BUTTON_ACTION_BUTTON(1) },
	{ { 0x10, 0x02, 0x00 }, BUTTON_ACTION_BUTTON(2) },
	{ { 0x10, 0x04, 0x00 }, BUTTON_ACTION_BUTTON(3) },
	{ { 0x10, 0x08, 0x00 }, BUTTON_ACTION_BUTTON(4) },
	{ { 0x10, 0x10, 0x00 }, BUTTON_ACTION_BUTTON(5) },
	{ { 0x10, 0x20, 0x00 }, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_UP) },
	{ { 0x10, 0x40, 0x00 }, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_DOWN) },
	{ { 0x30, 0x32, 0x00 }, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_DOUBLECLICK) },
	{ { 0x40, 0x01, 0x00 }, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_CYCLE_UP) },
	{ { 0x40, 0x02, 0x00 }, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_UP) },
	{ { 0x40, 0x03, 0x00 }, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_DOWN) },
	{ { 0x60, 0x06, 0x00 }, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_LEFT) },
	{ { 0x60, 0x07, 0x00 }, BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_WHEEL_RIGHT) },
};

/*
 * Wire button slot order for CMD 0x01 (6 logical programmable slots):
 *   0: Left click
 *   1: Right click
 *   2: Middle click
 *   3: Rear side buttons (Back)  - on ambidextrous models like the Ryunix Kojin
 *      MX10, the left-rear and right-rear physical side buttons are paired in
 *      hardware to this single logical slot.
 *   4: Front side buttons (Forward) - paired left-front and right-front
 *      physical side buttons on ambidextrous models.
 *   5: DPI loop button behind the scroll wheel
 */
static const struct ratbag_button_action yuandaxin_default_buttons[YUANDAXIN_NUM_BUTTONS] = {
	BUTTON_ACTION_BUTTON(1),
	BUTTON_ACTION_BUTTON(2),
	BUTTON_ACTION_BUTTON(3),
	BUTTON_ACTION_BUTTON(4),
	BUTTON_ACTION_BUTTON(5),
	BUTTON_ACTION_SPECIAL(RATBAG_BUTTON_ACTION_SPECIAL_RESOLUTION_CYCLE_UP),
};

static unsigned int
yuandaxin_code_to_hz(uint8_t code)
{
	const struct yuandaxin_rate_map *entry;

	ARRAY_FOR_EACH(yuandaxin_rates, entry) {
		if (entry->code == code)
			return entry->hz;
	}

	return 0;
}

static int
yuandaxin_hz_to_code(unsigned int hz, uint8_t *code_out)
{
	const struct yuandaxin_rate_map *entry;

	ARRAY_FOR_EACH(yuandaxin_rates, entry) {
		if (entry->hz == hz) {
			*code_out = entry->code;
			return 0;
		}
	}

	return -EINVAL;
}

static enum ratbag_led_mode
yuandaxin_raw_to_led_mode(uint8_t raw)
{
	switch (raw) {
	case YUANDAXIN_LED_OFF:
		return RATBAG_LED_OFF;
	case YUANDAXIN_LED_STEADY:
		return RATBAG_LED_ON;
	case YUANDAXIN_LED_BREATHING:
		return RATBAG_LED_BREATHING;
	case YUANDAXIN_LED_SPECTRUM:
	case YUANDAXIN_LED_NEON:
	case YUANDAXIN_LED_MARQUEE:
	case YUANDAXIN_LED_CYCLING:
	case YUANDAXIN_LED_WAVE:
		return RATBAG_LED_CYCLE;
	default:
		return RATBAG_LED_OFF;
	}
}

static uint8_t
yuandaxin_led_mode_to_raw(enum ratbag_led_mode mode)
{
	switch (mode) {
	case RATBAG_LED_OFF:
		return YUANDAXIN_LED_OFF;
	case RATBAG_LED_ON:
		return YUANDAXIN_LED_STEADY;
	case RATBAG_LED_BREATHING:
		return YUANDAXIN_LED_BREATHING;
	case RATBAG_LED_CYCLE:
		return YUANDAXIN_LED_SPECTRUM;
	default:
		return YUANDAXIN_LED_OFF;
	}
}

static bool
yuandaxin_filter_telemetry(uint8_t *buf, size_t len)
{
	return len >= 7 && buf[0] == YUANDAXIN_REPORT_ID_INPUT;
}

static int
yuandaxin_send_cmd(struct ratbag_device *device,
		   enum yuandaxin_cmd cmd,
		   uint8_t subcmd,
		   const uint8_t *payload,
		   size_t payload_len)
{
	struct yuandaxin_data *drv_data = ratbag_get_drv_data(device);
	uint8_t buf[YUANDAXIN_REPORT_SIZE] = { 0 };
	uint8_t ack[YUANDAXIN_REPORT_SIZE] = { 0 };
	unsigned int sum = 0;
	int rc;

	if (payload_len > YUANDAXIN_REPORT_SIZE - 5)
		return -EINVAL;

	buf[0] = YUANDAXIN_REPORT_ID_CMD;
	buf[1] = (uint8_t)cmd;
	buf[2] = ++drv_data->seq;
	buf[3] = subcmd;
	buf[4] = 0x00;

	if (payload && payload_len > 0)
		memcpy(&buf[5], payload, payload_len);

	for (size_t i = 0; i < sizeof(buf); i++)
		sum += buf[i];
	buf[4] = (uint8_t)(sum & 0xFF);

	rc = ratbag_hidraw_set_feature_report(device, YUANDAXIN_REPORT_ID_CMD,
					      buf, sizeof(buf));
	if (rc < 0) {
		log_error(device->ratbag,
			  "yuandaxin: failed to send cmd 0x%02x: %s (%d)\n",
			  cmd, strerror(-rc), rc);
		return rc;
	}

	msleep(YUANDAXIN_CMD_DELAY_MS);

	ack[0] = YUANDAXIN_REPORT_ID_CMD;
	rc = ratbag_hidraw_get_feature_report(device, YUANDAXIN_REPORT_ID_CMD,
					      ack, sizeof(ack));
	if (rc < 0) {
		log_error(device->ratbag,
			  "yuandaxin: failed to read ACK for cmd 0x%02x: %s (%d)\n",
			  cmd, strerror(-rc), rc);
		return rc;
	}

	if (ack[1] != YUANDAXIN_ACK_OK) {
		msleep(YUANDAXIN_CMD_DELAY_MS);
		memset(ack, 0, sizeof(ack));
		ack[0] = YUANDAXIN_REPORT_ID_CMD;
		rc = ratbag_hidraw_get_feature_report(device, YUANDAXIN_REPORT_ID_CMD,
						      ack, sizeof(ack));
		if (rc < 0)
			return rc;

		if (ack[1] != YUANDAXIN_ACK_OK) {
			log_error(device->ratbag,
				  "yuandaxin: command 0x%02x not acknowledged (0x%02x)\n",
				  cmd, ack[1]);
			return -EIO;
		}
	}

	return 0;
}

static int
yuandaxin_write_report_rate(struct ratbag_device *device, unsigned int hz)
{
	uint8_t code = 0;
	int rc;

	rc = yuandaxin_hz_to_code(hz, &code);
	if (rc < 0) {
		log_error(device->ratbag,
			  "yuandaxin: unsupported report rate %u Hz\n", hz);
		return rc;
	}

	return yuandaxin_send_cmd(device, YUANDAXIN_CMD_POLLING_RATE,
				  YUANDAXIN_CMD_SUBCMD, &code, 1);
}

static uint16_t
yuandaxin_encode_dpi(unsigned int dpi)
{
	unsigned int clamped = dpi;

	if (clamped < YUANDAXIN_DPI_MIN)
		clamped = YUANDAXIN_DPI_MIN;
	else if (clamped > YUANDAXIN_DPI_MAX)
		clamped = YUANDAXIN_DPI_MAX;

	return (uint16_t)((clamped / YUANDAXIN_DPI_STEP) - 1);
}

static int
yuandaxin_write_dpi(struct ratbag_device *device, struct ratbag_profile *profile)
{
	struct yuandaxin_data *drv_data = ratbag_get_drv_data(device);
	struct ratbag_resolution *resolution;
	uint8_t payload_x[18] = { 0 };
	uint8_t payload_y[18] = { 0 };
	uint8_t active_stage = drv_data->active_stage;
	uint8_t enable_mask = 0;
	int rc;

	ratbag_profile_for_each_resolution(profile, resolution) {
		uint16_t step_x, step_y;

		if (resolution->index >= YUANDAXIN_NUM_RESOLUTIONS)
			continue;

		if (resolution->is_active)
			active_stage = (uint8_t)resolution->index;

		if (!resolution->is_disabled)
			enable_mask |= (uint8_t)(1U << resolution->index);

		step_x = yuandaxin_encode_dpi(resolution->dpi_x);
		step_y = yuandaxin_encode_dpi(resolution->dpi_y);
		set_unaligned_le_u16(&payload_x[2 + resolution->index * 2], step_x);
		set_unaligned_le_u16(&payload_y[2 + resolution->index * 2], step_y);
	}

	if (active_stage >= YUANDAXIN_NUM_RESOLUTIONS)
		active_stage = 0;

	enable_mask |= (uint8_t)(1U << active_stage);

	payload_x[0] = active_stage;
	payload_x[1] = enable_mask;
	payload_y[0] = active_stage;
	payload_y[1] = enable_mask;
	drv_data->active_stage = active_stage;

	/*
	 * Firmware expects two sequential CMD 0x02 frames for PAW3395:
	 * subcmd 0x02 for X-axis stages, followed by subcmd 0x12 for Y-axis stages.
	 */
	rc = yuandaxin_send_cmd(device, YUANDAXIN_CMD_DPI,
				YUANDAXIN_DPI_SUBCMD_X,
				payload_x, sizeof(payload_x));
	if (rc < 0)
		return rc;

	return yuandaxin_send_cmd(device, YUANDAXIN_CMD_DPI,
				  YUANDAXIN_DPI_SUBCMD_Y,
				  payload_y, sizeof(payload_y));
}

static int
yuandaxin_button_action_to_raw(struct ratbag_device *device,
			       const struct ratbag_button_action *action,
			       uint8_t out[3])
{
	const struct yuandaxin_button_mapping *mapping;

	if (action->type == RATBAG_BUTTON_ACTION_TYPE_KEY) {
		uint8_t hid_key = ratbag_hidraw_get_keyboard_usage_from_keycode(device, action->action.key);
		if (hid_key != 0) {
			out[0] = 0x70;
			out[1] = 0x00;
			out[2] = hid_key;
			return 0;
		}

		uint16_t consumer = ratbag_hidraw_get_consumer_usage_from_keycode(device, action->action.key);
		if (consumer != 0) {
			out[0] = 0x80;
			out[1] = (uint8_t)(consumer & 0xFF);
			out[2] = (uint8_t)((consumer >> 8) & 0xFF);
			return 0;
		}

		return -EINVAL;
	}

	ARRAY_FOR_EACH(yuandaxin_button_mappings, mapping) {
		if (ratbag_button_action_match(&mapping->action, action)) {
			memcpy(out, mapping->code, 3);
			return 0;
		}
	}

	return -EINVAL;
}

static int
yuandaxin_write_buttons(struct ratbag_device *device, struct ratbag_profile *profile)
{
	struct ratbag_button *button;
	uint8_t payload[YUANDAXIN_NUM_BUTTONS * 3] = { 0 };
	int rc;

	ratbag_profile_for_each_button(profile, button) {
		if (button->index >= YUANDAXIN_NUM_BUTTONS)
			continue;

		rc = yuandaxin_button_action_to_raw(device, &button->action,
						    &payload[button->index * 3]);
		if (rc < 0) {
			log_error(device->ratbag,
				  "yuandaxin: unsupported action on button %u\n",
				  button->index);
			return rc;
		}
	}

	return yuandaxin_send_cmd(device, YUANDAXIN_CMD_BUTTONS,
				  YUANDAXIN_CMD_SUBCMD,
				  payload, sizeof(payload));
}

static uint8_t
yuandaxin_normalize_brightness(unsigned int brightness)
{
	if (brightness == 0)
		return 1;

	/* Map 1..255 to firmware range 1..4 */
	return (uint8_t)(1 + ((brightness - 1) * 4) / 255);
}

static uint8_t
yuandaxin_normalize_speed(unsigned int ms)
{
	/* Lower duration -> faster speed (3 = fast, 2 = medium, 1 = slow) */
	if (ms <= 3333)
		return 3;
	if (ms <= 6666)
		return 2;
	return 1;
}

static int
yuandaxin_write_led(struct ratbag_device *device, struct ratbag_led *led)
{
	struct yuandaxin_data *drv_data = ratbag_get_drv_data(device);
	uint8_t payload[25] = { 0 };
	uint8_t mode_raw = yuandaxin_led_mode_to_raw(led->mode);
	uint8_t brightness = yuandaxin_normalize_brightness(led->brightness);
	uint8_t speed = yuandaxin_normalize_speed(led->ms);

	payload[0] = 0x00;
	payload[1] = mode_raw;
	payload[2] = (uint8_t)((brightness << 4) | (speed & 0x0F));
	payload[3] = 0x00;

	drv_data->led_mode_raw = mode_raw;

	return yuandaxin_send_cmd(device, YUANDAXIN_CMD_LIGHTING,
				  YUANDAXIN_CMD_SUBCMD,
				  payload, sizeof(payload));
}

static int
yuandaxin_test_hidraw(struct ratbag_device *device)
{
	return ratbag_hidraw_has_report(device, YUANDAXIN_REPORT_ID_INPUT) &&
	       ratbag_hidraw_has_report(device, YUANDAXIN_REPORT_ID_STATUS) &&
	       ratbag_hidraw_has_report(device, YUANDAXIN_REPORT_ID_CMD);
}

static size_t
yuandaxin_build_rate_list(uint8_t max_rate_code, unsigned int rates_out[8])
{
	size_t n = 0;

	rates_out[n++] = 125;
	rates_out[n++] = 250;
	if (max_rate_code == 0x31)
		return n;

	rates_out[n++] = 500;
	rates_out[n++] = 1000;

	if (max_rate_code >= 2)
		rates_out[n++] = 2000;
	if (max_rate_code >= 4)
		rates_out[n++] = 4000;
	if (max_rate_code >= 8)
		rates_out[n++] = 8000;

	return n;
}

static int
yuandaxin_probe(struct ratbag_device *device)
{
	struct yuandaxin_data *drv_data;
	struct ratbag_profile *profile;
	struct ratbag_resolution *resolution;
	struct ratbag_button *button;
	struct ratbag_led *led;
	uint8_t status[YUANDAXIN_REPORT_SIZE] = { 0 };
	uint8_t telemetry[YUANDAXIN_REPORT_SIZE] = { 0 };
	unsigned int rates[8] = { 0 };
	size_t nrates;
	unsigned int current_hz = 1000;
	uint8_t active_stage = 1;
	uint8_t led_mode_raw = YUANDAXIN_LED_OFF;
	int rc;

	rc = ratbag_find_hidraw(device, yuandaxin_test_hidraw);
	if (rc)
		return rc;

	status[0] = YUANDAXIN_REPORT_ID_STATUS;
	rc = ratbag_hidraw_get_feature_report(device, YUANDAXIN_REPORT_ID_STATUS,
					      status, sizeof(status));
	if (rc < 7) {
		log_error(device->ratbag,
			  "yuandaxin: failed to query status report: %d\n", rc);
		ratbag_close_hidraw(device);
		return -ENODEV;
	}

	if (memcmp(&status[1], "1010", 4) != 0) {
		log_debug(device->ratbag,
			  "yuandaxin: unexpected firmware signature (0x%02x 0x%02x 0x%02x 0x%02x)\n",
			  status[1], status[2], status[3], status[4]);
		ratbag_close_hidraw(device);
		return -ENODEV;
	}

	if (status[5] == 0x00) {
		log_debug(device->ratbag,
			  "yuandaxin: wireless device is offline/disconnected\n");
		ratbag_close_hidraw(device);
		return -ENODEV;
	}

	/* Reading Feature Report 0x05 triggers an Input Report 0x04 telemetry packet */
	rc = ratbag_hidraw_read_input_report(device, telemetry, sizeof(telemetry),
					     yuandaxin_filter_telemetry);
	if (rc >= 7) {
		unsigned int hz = yuandaxin_code_to_hz(telemetry[3]);

		if (telemetry[2] < YUANDAXIN_NUM_RESOLUTIONS)
			active_stage = telemetry[2];
		if (hz > 0)
			current_hz = hz;
		led_mode_raw = telemetry[6];

		log_debug(device->ratbag,
			  "yuandaxin: telemetry stage=%u hz=%u battery=%u%% charging=%u led=0x%02x max_rate_code=0x%02x\n",
			  active_stage, current_hz, telemetry[4], telemetry[5],
			  led_mode_raw, status[6]);
	} else {
		log_debug(device->ratbag,
			  "yuandaxin: no telemetry input report received (%d), using defaults\n",
			  rc);
	}

	drv_data = zalloc(sizeof(*drv_data));
	drv_data->max_rate_code = status[6];
	drv_data->active_stage = active_stage;
	drv_data->led_mode_raw = led_mode_raw;
	ratbag_set_drv_data(device, drv_data);

	ratbag_device_init_profiles(device,
				    YUANDAXIN_NUM_PROFILES,
				    YUANDAXIN_NUM_RESOLUTIONS,
				    YUANDAXIN_NUM_BUTTONS,
				    YUANDAXIN_NUM_LEDS);

	nrates = yuandaxin_build_rate_list(drv_data->max_rate_code, rates);

	ratbag_device_for_each_profile(device, profile) {
		profile->is_active = true;
		profile->hz = current_hz;

		ratbag_profile_set_cap(profile, RATBAG_PROFILE_CAP_WRITE_ONLY);
		ratbag_profile_set_report_rate_list(profile, rates, nrates);

		ratbag_profile_for_each_resolution(profile, resolution) {
			ratbag_resolution_set_dpi_list_from_range(resolution,
								  YUANDAXIN_DPI_MIN,
								  YUANDAXIN_DPI_MAX);
			ratbag_resolution_set_cap(resolution,
						  RATBAG_RESOLUTION_CAP_SEPARATE_XY_RESOLUTION);
			ratbag_resolution_set_cap(resolution,
						  RATBAG_RESOLUTION_CAP_DISABLE);
			resolution->dpi_x = yuandaxin_default_dpis[resolution->index];
			resolution->dpi_y = resolution->dpi_x;
			resolution->is_active = (resolution->index == active_stage);
			resolution->is_default = resolution->is_active;
		}

		ratbag_profile_for_each_button(profile, button) {
			ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_NONE);
			ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_BUTTON);
			ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_SPECIAL);
			ratbag_button_enable_action_type(button, RATBAG_BUTTON_ACTION_TYPE_KEY);
			button->action = yuandaxin_default_buttons[button->index];
		}

		ratbag_profile_for_each_led(profile, led) {
			led->mode = yuandaxin_raw_to_led_mode(led_mode_raw);
			led->colordepth = RATBAG_LED_COLORDEPTH_MONOCHROME;
			led->brightness = 255;
			led->ms = 5000;
			ratbag_led_set_mode_capability(led, RATBAG_LED_OFF);
			ratbag_led_set_mode_capability(led, RATBAG_LED_ON);
			ratbag_led_set_mode_capability(led, RATBAG_LED_BREATHING);
			ratbag_led_set_mode_capability(led, RATBAG_LED_CYCLE);
		}
	}

	return 0;
}

static int
yuandaxin_commit(struct ratbag_device *device)
{
	struct ratbag_profile *profile;
	int rc;

	ratbag_device_for_each_profile(device, profile) {
		struct ratbag_resolution *resolution;
		struct ratbag_button *button;
		struct ratbag_led *led;
		bool dpi_dirty = false;
		bool buttons_dirty = false;

		if (!profile->dirty)
			continue;

		if (profile->rate_dirty) {
			rc = yuandaxin_write_report_rate(device, profile->hz);
			if (rc < 0)
				return rc;
		}

		ratbag_profile_for_each_resolution(profile, resolution) {
			if (resolution->dirty) {
				dpi_dirty = true;
				break;
			}
		}

		if (dpi_dirty) {
			rc = yuandaxin_write_dpi(device, profile);
			if (rc < 0)
				return rc;
		}

		ratbag_profile_for_each_button(profile, button) {
			if (button->dirty) {
				buttons_dirty = true;
				break;
			}
		}

		if (buttons_dirty) {
			rc = yuandaxin_write_buttons(device, profile);
			if (rc < 0)
				return rc;
		}

		ratbag_profile_for_each_led(profile, led) {
			if (!led->dirty)
				continue;

			rc = yuandaxin_write_led(device, led);
			if (rc < 0)
				return rc;
		}
	}

	return RATBAG_SUCCESS;
}

static void
yuandaxin_remove(struct ratbag_device *device)
{
	ratbag_close_hidraw(device);
	free(ratbag_get_drv_data(device));
	ratbag_set_drv_data(device, NULL);
}

struct ratbag_driver yuandaxin_driver = {
	.name = "Yuan Da Xin",
	.id = "yuandaxin",
	.probe = yuandaxin_probe,
	.remove = yuandaxin_remove,
	.commit = yuandaxin_commit,
};
