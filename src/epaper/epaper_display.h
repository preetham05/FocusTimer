/*
 * E-paper display module (WeAct Studio 1.54" 200x200, SSD1681).
 *
 * Runs in its own thread:
 *   - Default idle mode shows animated/blinking companion eyes (like Dasai Mochi).
 *   - When the focus timer starts (via gyro rotation), it switches to the
 *     Focus Timer screen.
 *   - When the timer stops, it returns to the blinking eyes screen.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef EPAPER_DISPLAY_H_
#define EPAPER_DISPLAY_H_

#ifdef __cplusplus
extern "C" {
#endif

/** Maximum number of characters per text line (including terminator). */
#define EPAPER_LINE_MAX_LEN 24

/**
 * @brief Start the display thread.
 *
 * Initializes the e-paper panel and enters the default blinking-eyes screen.
 *
 * @retval 0 on success
 * @retval -EALREADY if already started
 */
int epaper_display_start(void);

/**
 * @brief Switch the display to the default blinking eyes companion screen.
 *
 * Non-blocking: queued to the display thread.
 *
 * @retval 0 on success
 * @retval -ENOMEM if the queue is full
 */
int epaper_display_show_eyes(void);

/**
 * @brief Put the companion eyes into zero-power static sleep ("Zzz" closed eyes)
 *        after prolonged inactivity to save battery.
 *
 * @retval 0 on success
 * @retval -ENOMEM if the queue is full
 */
int epaper_display_sleep_eyes(void);

/**
 * @brief Show a framed focus timer screen: title, main line, sub line and progress bar.
 *
 * Non-blocking: the request is queued and drawn by the display thread.
 *
 * @param title        Header text
 * @param main_line    Large middle text
 * @param sub_line     Smaller text below the main line
 * @param progress_pct 0..100 draws a progress bar, negative hides it
 *
 * @retval 0 on success
 * @retval -ENOMEM if the queue is full
 */
int epaper_display_show_screen(const char *title, const char *main_line,
			       const char *sub_line, int progress_pct);

/**
 * @brief Show a single line of text (non-blocking).
 *
 * @retval 0 on success
 * @retval -ENOMEM if the queue is full
 */
int epaper_display_show_text(const char *text);

/**
 * @brief Set the display image rotation (0, 90, 180, or 270 degrees CW)
 *        so the UI stays upright as the cube is rotated onto different faces.
 *
 * If the rotation changed, queues a full-refresh redraw of the active scene.
 *
 * @param rot_deg 0, 90, 180, or 270
 */
void epaper_display_set_rotation(int rot_deg);

#ifdef __cplusplus
}
#endif

#endif /* EPAPER_DISPLAY_H_ */
