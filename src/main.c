/*
 * Focus Cube ("Wuerfel") Firmware for ESP32-S3
 *
 * Hardware:
 *   - MPU-6050 (I2C0: SDA=GPIO8, SCL=GPIO9, addr=0x68)
 *   - WeAct Studio 1.54" 200x200 E-Paper Display (SSD1681 on SPI2:
 *     CS=GPIO10, MOSI/SDA=GPIO11, SCLK/SCL=GPIO12, DC=GPIO14, RES=GPIO15, BUSY=GPIO16)
 *   - 2x R13-507 16mm Momentary Pushbuttons:
 *     - Button 1 (sw1, GPIO4): Manual Start (15 min) / Reset-Stop toggle
 *     - Button 2 (sw2, GPIO5): Reserved for future use
 *   - Status LED (led0, GPIO2)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <math.h>
#include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/logging/log.h>

#include "epaper/epaper_display.h"

LOG_MODULE_REGISTER(focus_cube, LOG_LEVEL_DBG);

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define RAD_TO_DEG              (180.0 / M_PI)

/* Gyro sampling & calibration */
#define SAMPLE_PERIOD_MS        20
#define CALIB_SAMPLES           100
#define CALIB_PERIOD_MS         10

/* Rotation gesture thresholds */
#define DEADBAND_DPS            1.5   /* ignore noise below this rate */
#define GESTURE_START_DPS       25.0  /* a turn begins above this rate */
#define GESTURE_END_DPS         10.0  /* a turn ends when slower than this ... */
#define GESTURE_END_MS          300   /* ... for this long */
#define MIN_TURN_DEG            60.0  /* smaller turns are ignored */
#define TURN_90_MAX_DEG         135.0 /* 60..135   -> 90 deg (15 min) */
#define TURN_180_MAX_DEG        225.0 /* 135..225  -> 180 deg (30 min) */

/* Timer durations */
#define TIMER_SHORT_MIN         15
#define TIMER_LONG_MIN          30

/* Battery-saving idle sleep after 5 minutes of no movement */
#define IDLE_SLEEP_TIMEOUT_MS   (5 * 60 * 1000)
#define WAKE_NUDGE_DPS          8.0

/* Button debounce */
#define BUTTON_DEBOUNCE_MS      200

/*
 * Glued MPU-6050 orientation calibration (glued on vertical inner side wall):
 *   - Normal upright cube position has sensor +Y pointing UP (accel Y ~= +10.0 m/s^2).
 *   - Cube rotation (90 deg quadrant / 180 deg flip facing front E-Paper)
 *     is around the sensor's +X axis (+dX = clockwise, -dX = anticlockwise).
 */
#define ROTATION_AXIS_INDEX     0     /* 0 = X axis, 1 = Y axis, 2 = Z axis */
#define ROTATION_CW_SIGN        (1.0) /* +dX = clockwise (+90.4 deg), -dX = anticlockwise (-90.9 deg) */

/* Devicetree specs */
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(sw0))
static const struct gpio_dt_spec btn_boot = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
static struct gpio_callback btn_boot_cb_data;
static volatile bool btn_boot_pressed_flag;
static int64_t last_btn_boot_ms;

static void btn_boot_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	int64_t now = k_uptime_get();

	if (now - last_btn_boot_ms >= BUTTON_DEBOUNCE_MS) {
		last_btn_boot_ms = now;
		btn_boot_pressed_flag = true;
	}
}

static void init_onboard_button(void)
{
	if (gpio_is_ready_dt(&btn_boot)) {
		gpio_pin_configure_dt(&btn_boot, GPIO_INPUT);
		gpio_pin_interrupt_configure_dt(&btn_boot, GPIO_INT_EDGE_TO_ACTIVE);
		gpio_init_callback(&btn_boot_cb_data, btn_boot_isr, BIT(btn_boot.pin));
		gpio_add_callback(btn_boot.port, &btn_boot_cb_data);
		LOG_INF("Onboard BOOT button ready on GPIO %d (Start/Stop toggle)", btn_boot.pin);
	}
}
#endif

/* Timer state */
static bool timer_running;
static bool timer_complete_shown;
static int timer_start_dir; /* +1 = started via CW turn, -1 = CCW turn, 0 = button */
static int64_t timer_start_ms;
static int64_t timer_end_ms;
static int timer_total_min;
static int last_logged_remaining_min;

/*
 * Compute E-Paper UI rotation (0 / 90 / 180 / 270 deg) from gravity in the
 * sensor's YZ plane so text and eyes always appear right-side up:
 *   - Normal upright (Y ~= +9.8)       ->   0 deg
 *   - Turned 90 deg CW (Z ~= -9.8)     -> 270 deg (counter-rotates UI 90 deg CCW)
 *   - Turned 180 deg (Y ~= -9.8)       -> 180 deg
 *   - Turned 90 deg CCW (Z ~= +9.8)    ->  90 deg (counter-rotates UI 90 deg CW)
 * Returns -1 if the cube is tilted mid-air / near 45 deg.
 */
static int accel_to_display_rotation(double ay, double az)
{
	double abs_y = fabs(ay);
	double abs_z = fabs(az);

	if (abs_y < 5.0 && abs_z < 5.0) {
		return -1;
	}

	if (abs_y > abs_z + 1.5) {
		return (ay >= 0.0) ? 0 : 180;
	} else if (abs_z > abs_y + 1.5) {
		return (az >= 0.0) ? 90 : 270;
	}

	return -1;
}

/* Update the e-paper screen (drawn asynchronously by the epaper display thread) */
static void epd_update_screen(const char *status_title, const char *main_line,
			      const char *sub_line, int progress_pct)
{
	epaper_display_show_screen(status_title, main_line, sub_line, progress_pct);
}

static int read_imu_xyz(const struct device *dev, double gyro_dps[3], double accel_ms2[3])
{
	struct sensor_value gyro[3];
	struct sensor_value accel[3];
	int rc;

	rc = sensor_sample_fetch(dev);
	if (rc != 0) {
		return rc;
	}

	rc = sensor_channel_get(dev, SENSOR_CHAN_GYRO_XYZ, gyro);
	if (rc != 0) {
		return rc;
	}

	for (int i = 0; i < 3; i++) {
		gyro_dps[i] = sensor_value_to_double(&gyro[i]) * RAD_TO_DEG;
	}

	if (accel_ms2 != NULL) {
		rc = sensor_channel_get(dev, SENSOR_CHAN_ACCEL_XYZ, accel);
		if (rc != 0) {
			return rc;
		}
		for (int i = 0; i < 3; i++) {
			accel_ms2[i] = sensor_value_to_double(&accel[i]);
		}
	}

	return 0;
}

static int calibrate_imu_3axis(const struct device *dev, double bias_dps[3], int *initial_rot_deg)
{
	double gyro_sum[3] = {0.0, 0.0, 0.0};
	double accel_sum[3] = {0.0, 0.0, 0.0};
	int ok = 0;

	for (int i = 0; i < CALIB_SAMPLES; i++) {
		double g[3];
		double a[3];

		if (read_imu_xyz(dev, g, a) == 0) {
			for (int k = 0; k < 3; k++) {
				gyro_sum[k] += g[k];
				accel_sum[k] += a[k];
			}
			ok++;
		}
		k_msleep(CALIB_PERIOD_MS);
	}

	if (ok == 0) {
		return -EIO;
	}

	double ax = accel_sum[0] / ok;
	double ay = accel_sum[1] / ok;
	double az = accel_sum[2] / ok;

	for (int k = 0; k < 3; k++) {
		bias_dps[k] = gyro_sum[k] / ok;
	}

	int rot = accel_to_display_rotation(ay, az);

	if (initial_rot_deg != NULL) {
		*initial_rot_deg = (rot >= 0) ? rot : 0;
	}

	LOG_INF("IMU resting accel: X=%.2f Y=%.2f Z=%.2f m/s^2 (display rot=%d deg)",
		ax, ay, az, (rot >= 0) ? rot : 0);
	LOG_INF("Gyro bias: X=%.2f Y=%.2f Z=%.2f deg/s (active rotation axis: +X)",
		bias_dps[0], bias_dps[1], bias_dps[2]);

	return 0;
}

static void start_timer(int minutes)
{
	char line1[24];
	char line2[24];

	timer_running = true;
	timer_complete_shown = false;
	timer_total_min = minutes;
	timer_start_ms = k_uptime_get();
	timer_end_ms = timer_start_ms + (int64_t)minutes * 60 * 1000;
	last_logged_remaining_min = minutes;
	gpio_pin_set_dt(&led, 1);

	LOG_INF("Timer for %d minutes started", minutes);

	snprintf(line1, sizeof(line1), "%d:00 LEFT", minutes);
	snprintf(line2, sizeof(line2), "Preset: %d min", minutes);
	epd_update_screen("FOCUS ACTIVE", line1, line2, 0);
}

static void stop_timer(const char *reason)
{
	int64_t elapsed_s = (k_uptime_get() - timer_start_ms) / 1000;

	timer_running = false;
	timer_complete_shown = false;
	timer_start_dir = 0;
	gpio_pin_set_dt(&led, 0);

	LOG_INF("Timer stopped (%s) after %d:%02d (of %d minutes)",
		reason, (int)(elapsed_s / 60), (int)(elapsed_s % 60), timer_total_min);

	/* Return to the default blinking eyes companion screen */
	epaper_display_show_eyes();
}

static void handle_turn(double angle_cw_deg, const double raw_deg[3])
{
	double abs_angle = fabs(angle_cw_deg);
	int turn_dir = (angle_cw_deg >= 0.0) ? 1 : -1;

	LOG_INF("Turn detected: %.1f deg (%s) | raw [dX=%.1f, dY=%.1f, dZ=%.1f] deg",
		angle_cw_deg,
		turn_dir > 0 ? "clockwise" : "anticlockwise",
		raw_deg[0], raw_deg[1], raw_deg[2]);

	if (abs_angle < MIN_TURN_DEG) {
		LOG_DBG("Turn too small (< %.0f deg), ignored", MIN_TURN_DEG);
		return;
	}

	/* If a timer is running, turning in the opposite direction stops it */
	if (timer_running) {
		if (timer_start_dir == 0 || turn_dir != timer_start_dir) {
			stop_timer(turn_dir > 0 ? "CW reverse turn" : "CCW reverse turn");
			return;
		}
	} else if (timer_complete_shown) {
		if (timer_start_dir == 0 || turn_dir != timer_start_dir) {
			timer_complete_shown = false;
			timer_start_dir = 0;
			epaper_display_show_eyes();
			return;
		}
	}

	/* Idle (or restarting in the same direction): 90 deg = 15m, 180 deg = 30m in either direction */
	if (abs_angle <= TURN_90_MAX_DEG) {
		timer_start_dir = turn_dir;
		start_timer(TIMER_SHORT_MIN);
	} else if (abs_angle <= TURN_180_MAX_DEG) {
		timer_start_dir = turn_dir;
		start_timer(TIMER_LONG_MIN);
	} else {
		LOG_WRN("Turn of %.0f deg not recognized (use ~90 or ~180 deg)", abs_angle);
	}
}

static void check_timer(void)
{
	if (!timer_running) {
		return;
	}

	int64_t now = k_uptime_get();

	if (now >= timer_end_ms) {
		char done_msg[24];

		timer_running = false;
		timer_complete_shown = true;
		gpio_pin_set_dt(&led, 0);
		LOG_INF("Timer of %d minutes finished!", timer_total_min);

		snprintf(done_msg, sizeof(done_msg), "%d MIN DONE!", timer_total_min);
		epd_update_screen("COMPLETE", done_msg, "Great focus!", 100);
		return;
	}

	int remaining_min = (int)((timer_end_ms - now + 59999) / 60000);

	if (remaining_min != last_logged_remaining_min) {
		char line1[24];
		char line2[24];
		int elapsed_min = timer_total_min - remaining_min;
		int pct = (elapsed_min * 100) / timer_total_min;

		last_logged_remaining_min = remaining_min;
		LOG_INF("%d minutes remaining", remaining_min);

		snprintf(line1, sizeof(line1), "%d:00 LEFT", remaining_min);
		snprintf(line2, sizeof(line2), "Preset: %d min", timer_total_min);
		epd_update_screen("FOCUS ACTIVE", line1, line2, pct);
	}
}

int main(void)
{
	const struct device *const mpu6050 = DEVICE_DT_GET_ONE(invensense_mpu6050);
	double gyro_bias_dps[3] = {0.0, 0.0, 0.0};
	int current_disp_rot = 0;
	int ret;

	if (gpio_is_ready_dt(&led)) {
		ret = gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
		if (ret < 0) {
			LOG_ERR("Failed to configure LED GPIO: %d", ret);
		}
	}

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(sw0))
	init_onboard_button();
#endif

	if (!device_is_ready(mpu6050)) {
		epaper_display_start();
		LOG_WRN("MPU-6050 device (%s) is not ready - running display demo without gyro",
			mpu6050->name);
		while (1) {
			if (gpio_is_ready_dt(&led)) {
				gpio_pin_toggle_dt(&led);
			}
			k_msleep(1000);
		}
	}

	LOG_INF("Calibrating 3-axis IMU - keep the cube still...");
	if (calibrate_imu_3axis(mpu6050, gyro_bias_dps, &current_disp_rot) != 0) {
		LOG_ERR("IMU calibration failed");
		epaper_display_start();
		return 0;
	}

	/* Set initial upright rotation before starting display thread so first draw is upright */
	epaper_display_set_rotation(current_disp_rot);
	epaper_display_start();

	LOG_INF("Calibration done. Turn 90d=15m, 180d=30m (CW or CCW); opposite turn=stop");

	bool in_turn = false;
	bool eyes_asleep = false;
	double angle_cw_deg = 0.0;
	double raw_turn_deg[3] = {0.0, 0.0, 0.0};
	int still_ms = 0;
	int pending_disp_rot = current_disp_rot;
	int disp_rot_stable_samples = 0;
	int64_t last_activity_ms = k_uptime_get();
	int64_t last_us = k_ticks_to_us_near64(k_uptime_ticks());

	while (1) {
		k_msleep(SAMPLE_PERIOD_MS);

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(sw0))
		if (btn_boot_pressed_flag) {
			btn_boot_pressed_flag = false;
			last_activity_ms = k_uptime_get();
			if (timer_running) {
				stop_timer("BOOT button");
			} else {
				eyes_asleep = false;
				timer_start_dir = 0;
				start_timer(TIMER_SHORT_MIN);
			}
		}
#endif

		double g_raw[3];
		double a_raw[3];

		if (read_imu_xyz(mpu6050, g_raw, a_raw) != 0) {
			LOG_WRN("MPU-6050 transient read glitch");
			last_us = k_ticks_to_us_near64(k_uptime_ticks());
			continue;
		}

		int64_t now_us = k_ticks_to_us_near64(k_uptime_ticks());
		double dt = (now_us - last_us) / 1e6;

		last_us = now_us;
		if (dt <= 0.0 || dt > 0.10) {
			dt = SAMPLE_PERIOD_MS / 1000.0;
		}

		double w[3];

		for (int k = 0; k < 3; k++) {
			w[k] = g_raw[k] - gyro_bias_dps[k];
			if (fabs(w[k]) < DEADBAND_DPS) {
				w[k] = 0.0;
			}
		}

		double omega_3d = sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
		double rate_cw = w[ROTATION_AXIS_INDEX] * ROTATION_CW_SIGN;

		/* Wake sleeping companion eyes on any nudge or active timer */
		if (omega_3d > WAKE_NUDGE_DPS || timer_running) {
			last_activity_ms = k_uptime_get();
			if (eyes_asleep && !timer_running) {
				eyes_asleep = false;
				epaper_display_show_eyes();
			}
		} else if (!timer_running && !eyes_asleep &&
			   (k_uptime_get() - last_activity_ms >= IDLE_SLEEP_TIMEOUT_MS)) {
			eyes_asleep = true;
			epaper_display_sleep_eyes();
		}

		if (!in_turn) {
			if (omega_3d > GESTURE_START_DPS) {
				in_turn = true;
				angle_cw_deg = rate_cw * dt;
				for (int k = 0; k < 3; k++) {
					raw_turn_deg[k] = w[k] * dt;
				}
				still_ms = 0;
				disp_rot_stable_samples = 0;
			} else if (omega_3d < GESTURE_END_DPS) {
				/* Also keep display upright if cube was slowly rotated onto another face */
				int cand_rot = accel_to_display_rotation(a_raw[1], a_raw[2]);

				if (cand_rot >= 0 && cand_rot != current_disp_rot) {
					if (cand_rot == pending_disp_rot) {
						disp_rot_stable_samples++;
						if (disp_rot_stable_samples >= 20) {
							current_disp_rot = cand_rot;
							disp_rot_stable_samples = 0;
							epaper_display_set_rotation(current_disp_rot);
						}
					} else {
						pending_disp_rot = cand_rot;
						disp_rot_stable_samples = 1;
					}
				} else {
					disp_rot_stable_samples = 0;
				}
			}
		} else {
			angle_cw_deg += rate_cw * dt;
			for (int k = 0; k < 3; k++) {
				raw_turn_deg[k] += w[k] * dt;
			}

			if (omega_3d < GESTURE_END_DPS) {
				still_ms += (int)(dt * 1000.0);
				if (still_ms >= GESTURE_END_MS) {
					in_turn = false;

					/* Update display orientation BEFORE queueing new timer/eyes screen */
					int new_rot = accel_to_display_rotation(a_raw[1], a_raw[2]);

					if (new_rot >= 0 && new_rot != current_disp_rot) {
						current_disp_rot = new_rot;
						epaper_display_set_rotation(current_disp_rot);
					}
					disp_rot_stable_samples = 0;

					handle_turn(angle_cw_deg, raw_turn_deg);
				}
			} else {
				still_ms = 0;
			}
		}

		check_timer();
	}

	return 0;
}
