/* SPDX-License-Identifier: MIT */

#include "config.h"

#include <check.h>
#include <linux/input.h>
#include <stdlib.h>
#include <string.h>

#include "libratbag-private.h"

static struct ratbag_device *device;
static struct ratbag_profile *profile;
static unsigned int nwrites;
static unsigned int short_report;
static struct {
	uint8_t data[59];
	size_t len;
} writes[8];

int __wrap_ratbag_find_hidraw(struct ratbag_device *device,
			     int (*match)(struct ratbag_device *device));
int __wrap_ratbag_hidraw_set_feature_report(struct ratbag_device *device,
					   unsigned char report_id,
					   uint8_t *report, size_t len);

int
__wrap_ratbag_find_hidraw(struct ratbag_device *device,
			 int (*match)(struct ratbag_device *device))
{
	device->hidraw[0].fd = -1;
	return 0;
}

int
__wrap_ratbag_hidraw_set_feature_report(struct ratbag_device *device,
				       unsigned char report_id,
				       uint8_t *report, size_t len)
{
	ck_assert_uint_lt(nwrites, ARRAY_LENGTH(writes));
	ck_assert_uint_le(len, sizeof(writes[0].data));
	ck_assert_uint_eq(report_id, report[0]);
	memcpy(writes[nwrites].data, report, len);
	writes[nwrites++].len = len;
	return report_id == short_report ? len - 1 : len;
}

static int
open_restricted(const char *path, int flags, void *userdata)
{
	ck_abort_msg("Unexpected device open");
	return -1;
}

static void
close_restricted(int fd, void *userdata)
{
	ck_abort_msg("Unexpected device close");
}

static void
setup_device(unsigned int product)
{
	static const struct ratbag_interface iface = { open_restricted, close_restricted };
	struct input_id id = { .bustype = BUS_USB, .vendor = 0x1d57, .product = product };
	struct ratbag *ratbag = ratbag_create_context(&iface, NULL);

	nwrites = 0;
	short_report = 0;
	ck_assert_ptr_nonnull(ratbag);
	device = ratbag_device_new(ratbag, NULL, "Tanto test device", &id);
	ratbag_unref(ratbag);
	ck_assert(ratbag_assign_driver(device, &id, NULL));
	ck_assert_ptr_eq(device->driver, &tanto_driver);
	ck_assert_uint_eq(nwrites, 0);
	profile = ratbag_device_get_profile(device, 0);
	ck_assert_ptr_nonnull(profile);
	ck_assert(ratbag_profile_has_capability(profile, RATBAG_PROFILE_CAP_WRITE_ONLY));
}

static void
teardown_device(void)
{
	ratbag_profile_unref(profile);
	ck_assert_int_eq(device->refcount, 1);
	ratbag_device_unref(device);
}

START_TEST(wired_profile_packets)
{
	/* Independent expected bytes from tanto-linux's Main-based encoders. */
	static const uint8_t dpi[] = {
		0x04, 0x38, 0x01, 0x01, 0x01, 0xff, 0x00, 0x00,
		0x12, 0x25, 0x38, 0x4b, 0x70, 0xa9, 0x8d, 0x76,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01,
		0x08, 0xff, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00,
		0x00, 0xff, 0x00, 0xff, 0xff, 0xff, 0xff, 0x00,
		0xff, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0xff, 0x01, 0x12, 0xd3,
	};
	static const uint8_t power[] = {
		0x05, 0x0f, 0x01, 0x00, 0x03, 0xa8, 0x00, 0x00, 0xff, 0x01, 0x19, 0x01, 0xc4,
	};
	static const uint8_t rate[] = { 0x06, 0x09, 0x01, 0x04, 0xfb, 0, 0, 0, 0 };
	static const uint8_t buttons[] = {
		0x08, 0x3b, 0x01, 0x02, 0x00, 0x00, 0x03, 0x00,
		0x00, 0x04, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x3c,
		0x00, 0x00, 0x0d, 0x00, 0x00, 0x04, 0x00, 0x00,
		0x1b, 0x00, 0x00, 0x3c, 0x00, 0x00, 0x01, 0x00,
		0x00, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x01,
		0x00, 0x00, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00,
		0x01, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x09, 0x00,
		0x00, 0x00, 0xd4,
	};
	struct ratbag_resolution *stage;
	struct ratbag_button *forward, *back;
	unsigned int dpis[220], debounces[24];

	setup_device(0x3005);
	ck_assert_uint_eq(ratbag_profile_get_num_resolutions(profile), 8);
	stage = ratbag_profile_get_resolution(profile, 7);
	ck_assert(ratbag_resolution_is_disabled(stage));
	ck_assert_uint_eq(ratbag_resolution_get_dpi_list(stage, dpis, ARRAY_LENGTH(dpis)), 220);
	ck_assert_uint_eq(dpis[0], 50);
	ck_assert_uint_eq(dpis[199], 10000);
	ck_assert_uint_eq(dpis[200], 10100);
	ck_assert_uint_eq(dpis[219], 12000);
	ck_assert_uint_eq(ratbag_profile_get_debounce_list(profile, debounces, ARRAY_LENGTH(debounces)), 24);
	ck_assert_uint_eq(debounces[0], 4);
	ck_assert_uint_eq(debounces[23], 50);
	ck_assert_int_eq(ratbag_resolution_set_dpi(stage, 10050), RATBAG_ERROR_VALUE);
	ck_assert_int_eq(ratbag_resolution_set_dpi(stage, 10100), RATBAG_SUCCESS);
	ck_assert_int_eq(ratbag_resolution_set_disabled(stage, false), RATBAG_SUCCESS);
	ck_assert_int_eq(ratbag_resolution_set_active(stage), RATBAG_SUCCESS);
	ck_assert_int_eq(ratbag_profile_set_angle_snapping(profile, 1), RATBAG_SUCCESS);
	ck_assert_int_eq(ratbag_profile_set_debounce(profile, 50), RATBAG_SUCCESS);
	ck_assert_int_eq(ratbag_profile_set_report_rate(profile, 250), RATBAG_SUCCESS);
	forward = ratbag_profile_get_button(profile, 3);
	back = ratbag_profile_get_button(profile, 4);
	ck_assert_int_eq(ratbag_button_set_button(forward, 3), RATBAG_SUCCESS);
	ck_assert_int_eq(ratbag_button_set_key(back, KEY_VOLUMEUP), RATBAG_SUCCESS);
	ck_assert_int_eq(ratbag_device_commit(device), RATBAG_SUCCESS);
	ck_assert_uint_eq(nwrites, 4);
	ck_assert_uint_eq(writes[0].len, sizeof(dpi));
	ck_assert_mem_eq(writes[0].data, dpi, sizeof(dpi));
	ck_assert_uint_eq(writes[1].len, sizeof(power));
	ck_assert_mem_eq(writes[1].data, power, sizeof(power));
	ck_assert_uint_eq(writes[2].len, sizeof(rate));
	ck_assert_mem_eq(writes[2].data, rate, sizeof(rate));
	ck_assert_uint_eq(writes[3].len, sizeof(buttons));
	ck_assert_mem_eq(writes[3].data, buttons, sizeof(buttons));
	ratbag_button_unref(back);
	ratbag_button_unref(forward);
	ratbag_resolution_unref(stage);
	teardown_device();
}
END_TEST

START_TEST(preflight_and_retry)
{
	struct ratbag_button *forward;

	setup_device(0x3005);
	forward = ratbag_profile_get_button(profile, 3);
	/* Reapplying even the assumed initial rate is an explicit write. */
	ck_assert_int_eq(ratbag_profile_set_report_rate(profile, 1000), RATBAG_SUCCESS);
	ck_assert_int_eq(ratbag_button_set_key(forward, KEY_A), RATBAG_SUCCESS);
	ck_assert_int_eq(ratbag_device_commit(device), RATBAG_ERROR_DEVICE);
	ck_assert_uint_eq(nwrites, 0);

	ck_assert_int_eq(ratbag_button_set_button(forward, 5), RATBAG_SUCCESS);
	short_report = 0x08;
	ck_assert_int_eq(ratbag_device_commit(device), RATBAG_ERROR_DEVICE);
	ck_assert_uint_eq(nwrites, 2);
	ck_assert_uint_eq(writes[0].data[0], 0x06);
	ck_assert_uint_eq(writes[0].data[4], 0xfe);
	ck_assert_uint_eq(writes[1].data[0], 0x08);
	ck_assert_uint_eq(writes[1].data[21], 0x06);

	short_report = 0;
	ck_assert_int_eq(ratbag_device_commit(device), RATBAG_SUCCESS);
	ck_assert_uint_eq(nwrites, 3);
	ck_assert_mem_eq(writes[1].data, writes[2].data, writes[1].len);
	ck_assert_int_eq(ratbag_device_commit(device), RATBAG_SUCCESS);
	ck_assert_uint_eq(nwrites, 3);
	ratbag_button_unref(forward);
	teardown_device();
}
END_TEST

START_TEST(receiver_stage_selection)
{
	struct ratbag_resolution *stage;

	setup_device(0x3006);
	ck_assert_int_eq(ratbag_profile_get_angle_snapping(profile), -1);
	ck_assert_int_eq(ratbag_profile_get_debounce(profile), -1);
	stage = ratbag_profile_get_resolution(profile, 4);
	ck_assert_int_eq(ratbag_resolution_set_active(stage), RATBAG_SUCCESS);
	ck_assert_int_eq(ratbag_device_commit(device), RATBAG_SUCCESS);
	ck_assert_uint_eq(nwrites, 1);
	ck_assert_uint_eq(writes[0].len, 52);
	ck_assert_uint_eq(writes[0].data[0], 0x04);
	ck_assert_uint_eq(writes[0].data[5], 0x7f);
	ck_assert_uint_eq(writes[0].data[24], 5);
	ratbag_resolution_unref(stage);
	teardown_device();
}
END_TEST

int
main(void)
{
	Suite *suite = suite_create("Tanto");
	TCase *tc = tcase_create("Feature reports");
	SRunner *runner;
	int failed;

	tcase_add_test(tc, wired_profile_packets);
	tcase_add_test(tc, preflight_and_retry);
	tcase_add_test(tc, receiver_stage_selection);
	suite_add_tcase(suite, tc);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
