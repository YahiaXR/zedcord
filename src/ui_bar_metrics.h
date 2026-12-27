#ifndef ZTD_UI_BAR_METRICS_H
#define ZTD_UI_BAR_METRICS_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

struct ui_bar_metrics {
	double bar_w;
	double bar_h;
	double bar_top;
	double pad_x;
	double pad_y;
	double gap;
	double btn_size;
	double input_h;
	double input_y;
	double divider_h;
	uint32_t bar_bg;
	uint32_t divider_rgb;
	uint32_t input_bg;
	uint32_t input_border;
	uint32_t input_focus_border;
	uint32_t btn_bg;
	uint32_t btn_active_bg;
	uint32_t btn_fg;
	uint32_t btn_active_fg;
	uint32_t input_fg;
	uint32_t placeholder_fg;
};

static inline void ui_bar_metrics_compute(double w, double usable_h, bool light_theme,
	uint32_t accent_rgb, struct ui_bar_metrics *out) {
	if (!out) return;
	out->bar_w = (w > 0.0) ? w : 360.0;
	out->bar_h = 60.0;
	out->bar_top = floor(usable_h - out->bar_h);
	out->pad_x = 12.0;
	out->pad_y = 8.0;
	out->gap = 6.0;
	out->btn_size = out->bar_h - 2.0 * out->pad_y; /* 44.0 */
	out->input_h = out->btn_size;
	out->input_y = out->bar_top + out->pad_y;
	out->divider_h = 1.0;

	if (light_theme) {
		out->bar_bg = 0xF0F0F0u;
		out->divider_rgb = 0xCCCCCCu;
		out->input_bg = 0xFFFFFFu;
		out->input_border = 0xB8B8B8u;
		out->btn_bg = 0xE2E2E2u;
		out->btn_fg = 0x111111u;
		out->input_fg = 0x000000u;
		out->placeholder_fg = 0x767676u;
	} else {
		out->bar_bg = 0x141414u;
		out->divider_rgb = 0x383838u;
		out->input_bg = 0x1E1E1Eu;
		out->input_border = 0x4A4A4Au;
		out->btn_bg = 0x1C1C1Cu;
		out->btn_fg = 0xFFFFFFu;
		out->input_fg = 0xFFFFFFu;
		out->placeholder_fg = 0x8E8E8Eu;
	}
	out->input_focus_border = accent_rgb;
	out->btn_active_bg = accent_rgb;
	out->btn_active_fg = 0xFFFFFFu;
}

/* Convenience macro matching ui_bar_metrics(w, usable_h, &out) using zmc theme/accent. */
#define ui_bar_metrics(w, usable_h, out_ptr) \
	ui_bar_metrics_compute((w), (usable_h), (zmc.theme == ZMC_THEME_LIGHT), zmc.accent, (out_ptr))

#endif
