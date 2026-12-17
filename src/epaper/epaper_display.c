/*
 * E-paper display module (WeAct Studio 1.54" 200x200, SSD1681).
 *
 * Includes a companion "blinking eyes" idle mode (inspired by Mochi-style
 * robot eyes), a framed Focus Timer screen when the cube is rotated, and
 * 4-way (0 / 90 / 180 / 270 deg) framebuffer rotation so the screen stays
 * upright on whichever cube face is resting on the desk.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/display/cfb.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>

#include "epaper_display.h"

LOG_MODULE_REGISTER(epaper, LOG_LEVEL_DBG);

STRUCT_SECTION_START_EXTERN(cfb_font);
STRUCT_SECTION_END_EXTERN(cfb_font);

#define EPAPER_WIDTH            200
#define EPAPER_HEIGHT           200
#define EPAPER_BUF_SIZE         ((EPAPER_WIDTH * EPAPER_HEIGHT) / 8)

#define EPAPER_STACK_SIZE       4096
#define EPAPER_PRIORITY         7
#define EPAPER_QUEUE_LEN        6

/* Idle animation timing: eyes stay open, then blink (cheap partial refresh) */
#define EYES_OPEN_HOLD_MS       12000
#define EYES_BLINK_HOLD_MS      300

/* Do a full refresh (flashes, clears ghosting) after this many partial refreshes */
#define FULL_REFRESH_EVERY      50

enum epaper_msg_type {
	EPAPER_MSG_EYES,
	EPAPER_MSG_EYES_SLEEP,
	EPAPER_MSG_TEXT,
	EPAPER_MSG_SCREEN,
	EPAPER_MSG_ROTATE,
};

struct epaper_msg {
	enum epaper_msg_type type;
	char title[EPAPER_LINE_MAX_LEN];
	char main_line[EPAPER_LINE_MAX_LEN];
	char sub_line[EPAPER_LINE_MAX_LEN];
	int progress_pct;
};

K_MSGQ_DEFINE(epaper_msgq, sizeof(struct epaper_msg), EPAPER_QUEUE_LEN, 4);
K_THREAD_STACK_DEFINE(epaper_stack, EPAPER_STACK_SIZE);

static struct k_thread epaper_thread_data;
static bool epaper_started;

static const struct device *const display_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

/* 200x200 1-bit VTILED MSB-first framebuffer matching SSD1681 normal scan mode */
static uint8_t fb_buf[EPAPER_BUF_SIZE];
static const struct cfb_font *active_font;
static atomic_t target_rot_deg = ATOMIC_INIT(0);
static int active_rot_deg;

/*
 * Refresh strategy (SSD1681 via Zephyr ssd16xx driver):
 *   - full refresh   : scene or orientation changes. Flashes black/white (~2 s)
 *                      but clears ghosting.
 *   - partial refresh: small updates (eye blink/gaze, progress bar). Fast
 *                      (~0.5 s) and no flashing. Forced full refresh every
 *                      FULL_REFRESH_EVERY partial updates.
 */
static int partials_since_full;

static void fb_clear(void)
{
	memset(fb_buf, 0, sizeof(fb_buf));
}

static void fb_invert_all(void)
{
	for (size_t i = 0; i < sizeof(fb_buf); i++) {
		fb_buf[i] = ~fb_buf[i];
	}
}

static inline void fb_set_pixel(int x, int y)
{
	if (x < 0 || x >= EPAPER_WIDTH || y < 0 || y >= EPAPER_HEIGHT) {
		return;
	}

	int rx;
	int ry;

	switch (active_rot_deg) {
	case 90:
		rx = (EPAPER_WIDTH - 1) - y;
		ry = x;
		break;
	case 180:
		rx = (EPAPER_WIDTH - 1) - x;
		ry = (EPAPER_HEIGHT - 1) - y;
		break;
	case 270:
		rx = y;
		ry = (EPAPER_HEIGHT - 1) - x;
		break;
	case 0:
	default:
		rx = x;
		ry = y;
		break;
	}

	fb_buf[(ry / 8) * EPAPER_WIDTH + rx] |= BIT(7 - (ry % 8));
}

static void draw_hline(int x1, int x2, int y)
{
	if (x2 < x1) {
		return;
	}
	for (int x = x1; x <= x2; x++) {
		fb_set_pixel(x, y);
	}
}

static void draw_vline(int x, int y1, int y2)
{
	if (y2 < y1) {
		return;
	}
	for (int y = y1; y <= y2; y++) {
		fb_set_pixel(x, y);
	}
}

static void draw_rect(int x1, int y1, int x2, int y2)
{
	draw_hline(x1, x2, y1);
	draw_hline(x1, x2, y2);
	draw_vline(x1, y1, y2);
	draw_vline(x2, y1, y2);
}

static void fb_print(const char *str, int x, int y)
{
	if (!active_font || !str) {
		return;
	}

	const uint8_t fw = active_font->width;
	const uint8_t fh = active_font->height;
	const bool msb_first = (active_font->caps & CFB_FONT_MSB_FIRST) != 0;
	const bool hpacked = (active_font->caps & CFB_FONT_MONO_HPACKED) != 0;
	const size_t bytes_per_col = DIV_ROUND_UP(fh, 8U);
	const size_t bytes_per_row = DIV_ROUND_UP(fw, 8U);
	const size_t glyph_size = hpacked ? (fh * bytes_per_row) : (fw * bytes_per_col);

	for (size_t i = 0; str[i] != '\0'; i++) {
		uint8_t c = (uint8_t)str[i];

		if (x + fw > EPAPER_WIDTH) {
			x = 0;
			y += fh;
		}

		if (c >= active_font->first_char && c <= active_font->last_char) {
			const uint8_t *glyph = (const uint8_t *)active_font->data +
					       (c - active_font->first_char) * glyph_size;

			for (uint8_t gx = 0; gx < fw; gx++) {
				for (uint8_t gy = 0; gy < fh; gy++) {
					uint8_t b;
					uint8_t bit_idx;

					if (hpacked) {
						b = glyph[gy * bytes_per_row + (gx / 8U)];
						bit_idx = gx % 8U;
					} else {
						b = glyph[gx * bytes_per_col + (gy / 8U)];
						bit_idx = gy % 8U;
					}

					uint8_t mask = msb_first ? BIT(7U - bit_idx) : BIT(bit_idx);

					if (b & mask) {
						fb_set_pixel(x + gx, y + gy);
					}
				}
			}
		}

		x += fw;
	}
}

static void present(bool full)
{
	struct display_buffer_descriptor desc = {
		.buf_size = sizeof(fb_buf),
		.width = EPAPER_WIDTH,
		.height = EPAPER_HEIGHT,
		.pitch = EPAPER_WIDTH,
	};

	if (!full && partials_since_full >= FULL_REFRESH_EVERY) {
		full = true;
	}

	if (full) {
		display_blanking_on(display_dev);
		display_write(display_dev, 0, 0, &desc, fb_buf);
		display_blanking_off(display_dev);
		partials_since_full = 0;
	} else {
		display_write(display_dev, 0, 0, &desc, fb_buf);
		partials_since_full++;
	}
}

static void copy_line(char *dst, const char *src)
{
	strncpy(dst, src ? src : "", EPAPER_LINE_MAX_LEN - 1);
	dst[EPAPER_LINE_MAX_LEN - 1] = '\0';
}

static int isqrt_int(int n)
{
	if (n <= 0) {
		return 0;
	}
	int x = n;
	int y = (x + 1) / 2;

	while (y < x) {
		x = y;
		y = (x + n / x) / 2;
	}
	return x;
}

/*
 * Draw one rounded-rectangle eye with a circular pupil cutout (or closed eyelid).
 */
static void draw_single_eye(int x0, int y0, int w, int h,
			    int pupil_dx, int pupil_dy, bool closed)
{
	const int r = 12; /* corner radius */

	if (closed) {
		int ym = y0 + h / 2;
		int bar_h = 12;
		int by0 = ym - bar_h / 2;
		int br = bar_h / 2;

		for (int y = by0; y < by0 + bar_h; y++) {
			int dy = (y < by0 + br) ? (by0 + br - 1 - y) : (y - (by0 + bar_h - br));
			int inset = (dy > 0) ? (br - isqrt_int(br * br - dy * dy)) : 0;

			draw_hline(x0 + inset, x0 + w - 1 - inset, y);
		}
		return;
	}

	int px = x0 + 22 + pupil_dx;
	int py = y0 + 24 + pupil_dy;
	int pr = 13;

	for (int y = y0; y < y0 + h; y++) {
		int xl = x0;
		int xr = x0 + w - 1;

		if (y < y0 + r) {
			int dy = (y0 + r - 1) - y;
			int inset = r - isqrt_int(r * r - dy * dy);

			xl += inset;
			xr -= inset;
		} else if (y >= y0 + h - r) {
			int dy = y - (y0 + h - r);
			int inset = r - isqrt_int(r * r - dy * dy);

			xl += inset;
			xr -= inset;
		}

		int pdy = y - py;

		if (pdy > -pr && pdy < pr) {
			int half_chord = isqrt_int(pr * pr - pdy * pdy);
			int pxl = px - half_chord;
			int pxr = px + half_chord;

			if (pxl > xl) {
				draw_hline(xl, pxl - 1, y);
			}
			if (pxr < xr) {
				draw_hline(pxr + 1, xr, y);
			}
		} else {
			draw_hline(xl, xr, y);
		}
	}
}

static void draw_eyes_frame(int pupil_dx, int pupil_dy, bool closed, bool sleeping,
			    bool full)
{
	fb_clear();

	draw_single_eye(26, 64, 62, 72, pupil_dx, pupil_dy, closed);
	draw_single_eye(112, 64, 62, 72, pupil_dx, pupil_dy, closed);

	if (sleeping) {
		fb_print("Zzz", 136, 16);
	}

	fb_invert_all();
	present(full);
}

static void draw_text(const char *text)
{
	fb_clear();
	fb_print(text, 0, 0);
	present(true);
}

static void draw_screen(const struct epaper_msg *m, bool full)
{
	int progress_pct = m->progress_pct;

	fb_clear();

	/* Outer border frame (200x200) */
	draw_rect(4, 4, 195, 195);

	/* Header divider line */
	draw_hline(4, 195, 38);

	/* Text lines */
	fb_print(m->title, 14, 12);
	fb_print(m->main_line, 14, 65);
	fb_print(m->sub_line, 14, 110);

	/* Progress bar */
	if (progress_pct >= 0) {
		if (progress_pct > 100) {
			progress_pct = 100;
		}

		draw_rect(14, 155, 185, 175);

		int fill_width = (167 * progress_pct) / 100;

		if (fill_width > 0) {
			for (int y = 157; y <= 173; y++) {
				draw_hline(16, 16 + fill_width, y);
			}
		}
	}

	present(full);
}

static int display_setup(void)
{
	if (!device_is_ready(display_dev)) {
		LOG_ERR("Display %s not ready - check SPI wiring", display_dev->name);
		return -ENODEV;
	}

	if (display_set_pixel_format(display_dev, PIXEL_FORMAT_MONO01) != 0 &&
	    display_set_pixel_format(display_dev, PIXEL_FORMAT_MONO10) != 0) {
		LOG_ERR("Failed to set a mono pixel format");
		return -ENOTSUP;
	}

	size_t num_fonts = 0;
	const struct cfb_font *fonts = TYPE_SECTION_START(cfb_font);

	STRUCT_SECTION_COUNT(cfb_font, &num_fonts);
	for (size_t idx = 0; idx < num_fonts; idx++) {
		if (fonts[idx].height <= 24) {
			active_font = &fonts[idx];
			break;
		}
	}

	fb_clear();
	LOG_INF("WeAct 1.54\" E-Paper (200x200 SSD1681) initialized");
	return 0;
}

static void redraw_active_scene(int scene, const struct epaper_msg *saved_msg,
				bool eyes_closed, int dx, int dy)
{
	if (scene == 0) { /* SCENE_EYES */
		draw_eyes_frame(dx, dy, eyes_closed, false, true);
	} else if (scene == 1) { /* SCENE_EYES_SLEEP */
		draw_eyes_frame(0, 0, true, true, true);
	} else if (scene == 2) { /* SCENE_FOCUS */
		draw_screen(saved_msg, true);
	} else { /* SCENE_TEXT */
		draw_text(saved_msg->main_line);
	}
}

static void epaper_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	enum { SCENE_EYES = 0, SCENE_EYES_SLEEP = 1, SCENE_FOCUS = 2, SCENE_TEXT = 3 } scene = SCENE_EYES;
	char last_title[EPAPER_LINE_MAX_LEN] = "";
	struct epaper_msg saved_msg = {0};
	struct epaper_msg msg;
	bool eyes_closed = false;
	int gaze_step = 0;
	static const int gaze_offsets[][2] = {
		{0, 0},
		{8, 0},
		{4, 4},
		{-3, 2},
	};

	if (display_setup() != 0) {
		LOG_ERR("E-paper display thread stopped");
		return;
	}

	active_rot_deg = (int)atomic_get(&target_rot_deg);
	LOG_INF("Showing default companion eyes screen (rot=%d deg)", active_rot_deg);
	draw_eyes_frame(0, 0, false, false, true);

	while (1) {
		k_timeout_t wait = (scene == SCENE_EYES)
			? K_MSEC(eyes_closed ? EYES_BLINK_HOLD_MS : EYES_OPEN_HOLD_MS)
			: K_FOREVER;

		if (k_msgq_get(&epaper_msgq, &msg, wait) == 0) {
			/* Drain queue while keeping the latest non-rotate scene command if any */
			struct epaper_msg next_msg;

			while (k_msgq_get(&epaper_msgq, &next_msg, K_NO_WAIT) == 0) {
				if (next_msg.type != EPAPER_MSG_ROTATE || msg.type == EPAPER_MSG_ROTATE) {
					msg = next_msg;
				}
			}

			int desired_rot = (int)atomic_get(&target_rot_deg);
			bool rot_changed = (desired_rot != active_rot_deg);

			if (rot_changed) {
				active_rot_deg = desired_rot;
				LOG_INF("Display rotation updated to %d deg", active_rot_deg);
			}

			if (msg.type == EPAPER_MSG_ROTATE) {
				if (rot_changed) {
					int dx = gaze_offsets[gaze_step][0];
					int dy = gaze_offsets[gaze_step][1];

					redraw_active_scene(scene, &saved_msg, eyes_closed, dx, dy);
				}
			} else if (msg.type == EPAPER_MSG_EYES) {
				scene = SCENE_EYES;
				eyes_closed = false;
				LOG_DBG("Switching to blinking eyes screen (full refresh)");
				draw_eyes_frame(0, 0, false, false, true);
			} else if (msg.type == EPAPER_MSG_EYES_SLEEP) {
				scene = SCENE_EYES_SLEEP;
				LOG_INF("Entering zero-power sleeping eyes screen (Zzz)");
				draw_eyes_frame(0, 0, true, true, true);
			} else if (msg.type == EPAPER_MSG_SCREEN) {
				bool full = rot_changed ||
					    (scene != SCENE_FOCUS) ||
					    (strcmp(last_title, msg.title) != 0);

				scene = SCENE_FOCUS;
				saved_msg = msg;
				copy_line(last_title, msg.title);
				LOG_DBG("Screen: \"%s\" / \"%s\" / \"%s\" / %d%% (%s refresh, rot=%d)",
					msg.title, msg.main_line, msg.sub_line, msg.progress_pct,
					full ? "full" : "partial", active_rot_deg);
				draw_screen(&msg, full);
			} else {
				scene = SCENE_TEXT;
				saved_msg = msg;
				LOG_DBG("Text: \"%s\"", msg.main_line);
				draw_text(msg.main_line);
			}
		} else if (scene == SCENE_EYES) {
			int desired_rot = (int)atomic_get(&target_rot_deg);
			bool rot_changed = (desired_rot != active_rot_deg);

			if (rot_changed) {
				active_rot_deg = desired_rot;
			}

			eyes_closed = !eyes_closed;
			int dx = gaze_offsets[gaze_step][0];
			int dy = gaze_offsets[gaze_step][1];

			if (!eyes_closed) {
				gaze_step = (gaze_step + 1) % ARRAY_SIZE(gaze_offsets);
			}
			draw_eyes_frame(dx, dy, eyes_closed, false, rot_changed);
		}
	}
}

/* ---- public API ---- */

int epaper_display_start(void)
{
	if (epaper_started) {
		return -EALREADY;
	}
	epaper_started = true;

	k_tid_t tid = k_thread_create(&epaper_thread_data, epaper_stack,
				      K_THREAD_STACK_SIZEOF(epaper_stack),
				      epaper_thread, NULL, NULL, NULL,
				      EPAPER_PRIORITY, 0, K_NO_WAIT);

	k_thread_name_set(tid, "epaper");
	return 0;
}

void epaper_display_set_rotation(int rot_deg)
{
	if (rot_deg != 0 && rot_deg != 90 && rot_deg != 180 && rot_deg != 270) {
		return;
	}

	atomic_val_t prev = atomic_set(&target_rot_deg, (atomic_val_t)rot_deg);

	if ((int)prev != rot_deg && epaper_started) {
		struct epaper_msg msg = {
			.type = EPAPER_MSG_ROTATE,
			.progress_pct = -1,
		};

		(void)k_msgq_put(&epaper_msgq, &msg, K_NO_WAIT);
	}
}

int epaper_display_show_eyes(void)
{
	struct epaper_msg msg = {
		.type = EPAPER_MSG_EYES,
		.progress_pct = -1,
	};

	return k_msgq_put(&epaper_msgq, &msg, K_NO_WAIT) == 0 ? 0 : -ENOMEM;
}

int epaper_display_sleep_eyes(void)
{
	struct epaper_msg msg = {
		.type = EPAPER_MSG_EYES_SLEEP,
		.progress_pct = -1,
	};

	return k_msgq_put(&epaper_msgq, &msg, K_NO_WAIT) == 0 ? 0 : -ENOMEM;
}

int epaper_display_show_screen(const char *title, const char *main_line,
			       const char *sub_line, int progress_pct)
{
	struct epaper_msg msg = {
		.type = EPAPER_MSG_SCREEN,
		.progress_pct = progress_pct,
	};

	copy_line(msg.title, title);
	copy_line(msg.main_line, main_line);
	copy_line(msg.sub_line, sub_line);

	return k_msgq_put(&epaper_msgq, &msg, K_NO_WAIT) == 0 ? 0 : -ENOMEM;
}

int epaper_display_show_text(const char *text)
{
	struct epaper_msg msg = {
		.type = EPAPER_MSG_TEXT,
		.progress_pct = -1,
	};

	copy_line(msg.main_line, text);

	return k_msgq_put(&epaper_msgq, &msg, K_NO_WAIT) == 0 ? 0 : -ENOMEM;
}
