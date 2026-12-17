/*
 * E-paper display module (WeAct Studio 1.54" 200x200, SSD1681).
 *
 * Includes a companion "blinking eyes" idle mode (inspired by Mochi-style
 * robot eyes) and a framed Focus Timer screen when the cube is rotated.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <math.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/display/cfb.h>
#include <zephyr/logging/log.h>

#include "epaper_display.h"

LOG_MODULE_REGISTER(epaper, LOG_LEVEL_DBG);

#define EPAPER_STACK_SIZE       4096
#define EPAPER_PRIORITY         7
#define EPAPER_QUEUE_LEN        4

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

/*
 * Refresh strategy (SSD1681 via Zephyr ssd16xx driver):
 *   - full refresh   : scene changes (eyes <-> focus screen, sleep, startup).
 *                      Flashes black/white (~2 s) but clears ghosting.
 *   - partial refresh: small updates (eye blink/gaze, progress bar). Fast
 *                      (~0.5 s) and no flashing. A full refresh is forced every
 *                      FULL_REFRESH_EVERY partial updates.
 *
 * The driver waits on the BUSY pin before every command, so no extra delays
 * are needed here.
 */
static int partials_since_full;

static void present(bool full)
{
	if (!full && partials_since_full >= FULL_REFRESH_EVERY) {
		full = true;
	}

	if (full) {
		/* Blanking on: frame goes to controller RAM without refreshing ... */
		display_blanking_on(display_dev);
		cfb_framebuffer_finalize(display_dev);
		/* ... blanking off: triggers one full-screen refresh. */
		display_blanking_off(display_dev);
		partials_since_full = 0;
	} else {
		/* Blanking off: driver uses the fast partial refresh profile. */
		cfb_framebuffer_finalize(display_dev);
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

static void draw_hline(int x1, int x2, int y)
{
	if (x2 < x1) {
		return;
	}
	struct cfb_position p1 = {x1, y};
	struct cfb_position p2 = {x2, y};

	cfb_draw_line(display_dev, &p1, &p2);
}

/*
 * Draw one rounded-rectangle eye with a circular pupil cutout (or closed eyelid).
 * Matches the companion-cube look: rounded block eye + offset round pupil.
 */
static void draw_single_eye(int x0, int y0, int w, int h,
			    int pupil_dx, int pupil_dy, bool closed)
{
	const int r = 12; /* corner radius */

	if (closed) {
		/* Closed/blinking eye: thick rounded horizontal bar across the middle */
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

	/* Open eye: rounded rectangle with a circular pupil cutout */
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

/*
 * Draw the pair of companion eyes on the 200x200 display.
 * Inverted framebuffer is used during eyes mode so the background is dark and
 * the eyes glow white with dark pupils, matching the reference photo.
 */
static void draw_eyes_frame(int pupil_dx, int pupil_dy, bool closed, bool sleeping,
			    bool full)
{
	cfb_framebuffer_clear(display_dev, false);

	/* Left and right eyes centered on 200x200 canvas */
	draw_single_eye(26, 64, 62, 72, pupil_dx, pupil_dy, closed);
	draw_single_eye(112, 64, 62, 72, pupil_dx, pupil_dy, closed);

	if (sleeping) {
		cfb_print(display_dev, "Zzz", 136, 16);
	}

	/* Invert the 200x200 frame so background is black, eye sclera is white, and pupil is black */
	cfb_invert_area(display_dev, 0, 0, 200, 200);
	present(full);
}

static void draw_text(const char *text)
{
	cfb_framebuffer_clear(display_dev, false);
	cfb_print(display_dev, text, 0, 0);
	present(true);
}

static void draw_screen(const struct epaper_msg *m, bool full)
{
	int progress_pct = m->progress_pct;

	cfb_framebuffer_clear(display_dev, false);

	/* Outer border frame (200x200) */
	struct cfb_position top_left = {4, 4};
	struct cfb_position bottom_right = {195, 195};

	cfb_draw_rect(display_dev, &top_left, &bottom_right);

	/* Header divider line */
	struct cfb_position line_start = {4, 38};
	struct cfb_position line_end = {195, 38};

	cfb_draw_line(display_dev, &line_start, &line_end);

	/* Text lines */
	cfb_print(display_dev, m->title, 14, 12);
	cfb_print(display_dev, m->main_line, 14, 65);
	cfb_print(display_dev, m->sub_line, 14, 110);

	/* Progress bar */
	if (progress_pct >= 0) {
		if (progress_pct > 100) {
			progress_pct = 100;
		}

		struct cfb_position bar_tl = {14, 155};
		struct cfb_position bar_br = {185, 175};

		cfb_draw_rect(display_dev, &bar_tl, &bar_br);

		int fill_width = (167 * progress_pct) / 100;

		if (fill_width > 0) {
			for (int y = 157; y <= 173; y++) {
				struct cfb_position p1 = {16, y};
				struct cfb_position p2 = {16 + fill_width, y};

				cfb_draw_line(display_dev, &p1, &p2);
			}
		}
	}

	present(full);
}

static int display_setup(void)
{
	int ret;

	if (!device_is_ready(display_dev)) {
		LOG_ERR("Display %s not ready - check SPI wiring", display_dev->name);
		return -ENODEV;
	}

	/* The SSD16xx driver only supports MONO01 (try it first to avoid an error log) */
	if (display_set_pixel_format(display_dev, PIXEL_FORMAT_MONO01) != 0 &&
	    display_set_pixel_format(display_dev, PIXEL_FORMAT_MONO10) != 0) {
		LOG_ERR("Failed to set a mono pixel format");
		return -ENOTSUP;
	}

	ret = cfb_framebuffer_init(display_dev);
	if (ret != 0) {
		LOG_ERR("cfb init failed: %d", ret);
		return ret;
	}

	/* The driver already cleared and refreshed the panel at init; only clear our buffer */
	cfb_framebuffer_clear(display_dev, false);

	/* Pick the first font that is at most 24 px high */
	uint8_t fw, fh;
	int num_fonts = cfb_get_numof_fonts(display_dev);

	for (int idx = 0; idx < num_fonts; idx++) {
		if (cfb_get_font_size(display_dev, idx, &fw, &fh) == 0 && fh <= 24) {
			cfb_framebuffer_set_font(display_dev, idx);
			break;
		}
	}

	LOG_INF("WeAct 1.54\" E-Paper (200x200 SSD1681) initialized");
	return 0;
}

static void epaper_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	enum { SCENE_EYES, SCENE_EYES_SLEEP, SCENE_FOCUS, SCENE_TEXT } scene = SCENE_EYES;
	char last_title[EPAPER_LINE_MAX_LEN] = "";
	struct epaper_msg msg;
	bool eyes_closed = false;
	int gaze_step = 0;
	static const int gaze_offsets[][2] = {
		{0, 0},   /* look upper-left (like reference photo) */
		{8, 0},   /* look center-right */
		{4, 4},   /* look center */
		{-3, 2},  /* look far left */
	};

	if (display_setup() != 0) {
		LOG_ERR("E-paper display thread stopped");
		return;
	}

	LOG_INF("Showing default companion eyes screen");
	draw_eyes_frame(0, 0, false, false, true);

	while (1) {
		k_timeout_t wait = (scene == SCENE_EYES)
			? K_MSEC(eyes_closed ? EYES_BLINK_HOLD_MS : EYES_OPEN_HOLD_MS)
			: K_FOREVER;

		if (k_msgq_get(&epaper_msgq, &msg, wait) == 0) {
			/* Drain queue so we only render the latest state */
			while (k_msgq_get(&epaper_msgq, &msg, K_NO_WAIT) == 0) {
			}

			if (msg.type == EPAPER_MSG_EYES) {
				scene = SCENE_EYES;
				eyes_closed = false;
				LOG_DBG("Switching to blinking eyes screen (full refresh)");
				draw_eyes_frame(0, 0, false, false, true);
			} else if (msg.type == EPAPER_MSG_EYES_SLEEP) {
				scene = SCENE_EYES_SLEEP;
				LOG_INF("Entering zero-power sleeping eyes screen (Zzz)");
				draw_eyes_frame(0, 0, true, true, true);
			} else if (msg.type == EPAPER_MSG_SCREEN) {
				/* Same focus screen (same title) -> fast partial update */
				bool full = (scene != SCENE_FOCUS) ||
					    (strcmp(last_title, msg.title) != 0);

				scene = SCENE_FOCUS;
				copy_line(last_title, msg.title);
				LOG_DBG("Screen: \"%s\" / \"%s\" / \"%s\" / %d%% (%s refresh)",
					msg.title, msg.main_line, msg.sub_line, msg.progress_pct,
					full ? "full" : "partial");
				draw_screen(&msg, full);
			} else {
				scene = SCENE_TEXT;
				LOG_DBG("Text: \"%s\"", msg.main_line);
				draw_text(msg.main_line);
			}
		} else if (scene == SCENE_EYES) {
			/* Periodic blink + subtle gaze animation (partial refresh) */
			eyes_closed = !eyes_closed;
			int dx = gaze_offsets[gaze_step][0];
			int dy = gaze_offsets[gaze_step][1];

			if (!eyes_closed) {
				gaze_step = (gaze_step + 1) % ARRAY_SIZE(gaze_offsets);
			}
			draw_eyes_frame(dx, dy, eyes_closed, false, false);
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
