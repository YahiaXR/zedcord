#ifndef ZTD_GPU_TEXT_H
#define ZTD_GPU_TEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "text_spans.h"

#define ZTD_GLYPH_BOLD   (1u << 0)
#define ZTD_GLYPH_ITALIC (1u << 1)
#define ZTD_GLYPH_MONO   (1u << 2)

enum ztd_font_id {
	ZTD_FONT_LIGHT = 0,
	ZTD_FONT_SEMILIGHT = 1,
	ZTD_FONT_REGULAR = 2,
	ZTD_FONT_SEMIBOLD = 3,
	ZTD_FONT_MONO = 4,
};

struct ztd_glyph_pos {
	uint16_t ft_face_id;
	uint16_t px_size;
	uint32_t glyph_id;
	float x, y, w, h;
	uint8_t is_color;
	uint8_t style_flags;
	uint8_t _pad[2];
};

struct ztd_shaped_run {
	int count;
	int scale;
	float width_pt;
	float height_pt;
	float line_h_pt;
	bool has_color;
	struct ztd_glyph_pos *glyphs;
};

void gpu_text_init(int scale);
void gpu_text_prewarm_common(void);
void gpu_text_set_scale(int scale);
void gpu_text_set_snap_baseline_y(bool enable);
void gpu_text_shutdown(void);
void gpu_text_trim_idle(void);

struct ztd_shaped_run *gpu_text_shape_wrapped(const char *utf8, int font_id, double size_pt, double wrap_w_pt, int scale);
struct ztd_shaped_run *gpu_text_shape_styled(const char *utf8, int font_id, double size_pt, double wrap_w_pt, int scale, uint8_t style_flags);
struct ztd_shaped_run *gpu_text_shape_line(const char *utf8, int font_id, double size_pt, double max_w_pt, bool ellipsize, int scale);
void gpu_text_run_free(struct ztd_shaped_run *run);
double gpu_text_measure_width(const char *utf8, int font_id, double size_pt);
double gpu_text_measure_px(const char *utf8, int font_id, double size_pt);
void gpu_text_compute_span_rects(const struct ztd_shaped_run *run, struct text_span_list *spans,
	const char *utf8, double wrap_w_pt, int font_id, double size_pt);

void gpu_text_draw_run(const struct ztd_shaped_run *run, double x, double y, uint32_t rgb, float alpha);
void gpu_text_draw_run_pass(const struct ztd_shaped_run *run, double x, double y, uint32_t rgb, float alpha, int pass_filter);
void gpu_text_draw_spanned_runs(const struct ztd_shaped_run *run, const struct text_span_list *spans,
	double x, double y, uint32_t base_rgb, uint32_t accent_rgb, bool outgoing_bubble, float alpha);
void gpu_text_draw_spanned_ex(const struct ztd_shaped_run *run, const struct text_span_list *spans,
	double x, double y, uint32_t base_rgb, uint32_t accent_rgb, bool outgoing_bubble,
	uint32_t revealed_spoiler_mask, float alpha);
void gpu_text_draw_str(const char *utf8, int font_id, double size_pt, double x, double y, double max_w_pt, bool ellipsize, uint32_t rgb, float alpha);
void gpu_text_draw_str_wrapped(const char *utf8, int font_id, double size_pt, double x, double y, double wrap_w_pt, uint32_t rgb, float alpha);
void gpu_text_draw_str_centred(const char *utf8, int font_id, double size_pt, double cx, double y, uint32_t rgb, float alpha);
void gpu_text_draw_emoji(const char *utf8, double cx, double cy, double size_pt, float alpha);
void gpu_text_draw_at_glyph_centered(double cx, double cy, double size_pt, uint32_t rgb, float alpha);

#endif
