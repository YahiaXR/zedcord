#include "ztdiscord.h"
#include "wp81_fa_atlas_data.h"

#include <stdint.h>
#include <stdlib.h>
#include <zlib.h>

#define ICON_CONTENT_FRAC 0.75 /* 192 / 256 inner glyph bbox inside each 64x64 cell */

static gpu_tex_t g_atlas_tex = 0;

void wp81_icons_init(void) {
	if (g_atlas_tex && gpu_tex_valid(g_atlas_tex)) return;
	if (!gpu_batch_ready()) return;

	uint8_t *atlas = malloc(WP81_FA_RAW_LEN);
	if (!atlas) return;

	uLongf dst_len = (uLongf)WP81_FA_RAW_LEN;
	int zrc = uncompress(atlas, &dst_len, k_wp81_fa_atlas_zlib, (uLong)WP81_FA_ZLIB_LEN);
	if (zrc != Z_OK || dst_len != (uLongf)WP81_FA_RAW_LEN) {
		free(atlas);
		return;
	}

	gpu_tex_t tex = gpu_tex_create(WP81_FA_ATLAS_W, WP81_FA_ATLAS_H, GPU_FMT_ALPHA8);
	if (tex) {
		gpu_tex_pin(tex, true);
		if (gpu_tex_upload_pixels(tex, WP81_FA_ATLAS_W, WP81_FA_ATLAS_H,
		    GPU_FMT_ALPHA8, atlas, WP81_FA_ATLAS_W, true)) {
			g_atlas_tex = tex;
		} else {
			gpu_tex_free(tex);
		}
	}
	free(atlas);
}

void wp81_icons_shutdown(void) {
	if (g_atlas_tex) {
		gpu_tex_free(g_atlas_tex);
		g_atlas_tex = 0;
	}
}

bool wp81_icons_ready(void) {
	return g_atlas_tex != 0 && gpu_tex_valid(g_atlas_tex);
}

void wp81_icon_draw(enum Wp81IconId id, double cx, double cy, double size, uint32_t rgba) {
	if ((int)id < 0 || id >= ICON_COUNT || size <= 0.0) return;
	if (!wp81_icons_ready()) return;
	float a = (float)(rgba & 0xFFu) / 255.0f;
	if (a <= 0.001f) return;
	uint32_t rgb = (rgba >> 8) & 0xFFFFFFu;

	int col = (int)id % WP81_FA_COLS;
	int row = (int)id / WP81_FA_COLS;
	double u0 = ((double)(col * WP81_FA_CELL_PX) + 0.5) / (double)WP81_FA_ATLAS_W;
	double v0 = ((double)(row * WP81_FA_CELL_PX) + 0.5) / (double)WP81_FA_ATLAS_H;
	double u1 = ((double)((col + 1) * WP81_FA_CELL_PX) - 0.5) / (double)WP81_FA_ATLAS_W;
	double v1 = ((double)((row + 1) * WP81_FA_CELL_PX) - 0.5) / (double)WP81_FA_ATLAS_H;

	double draw_sz = size / ICON_CONTENT_FRAC;
	gpu_batch_alpha_quad(g_atlas_tex, u0, v0, u1, v1,
		cx - draw_sz * 0.5, cy - draw_sz * 0.5, draw_sz, draw_sz, rgb, a);
}

void wp81_circle_btn_draw(enum Wp81IconId id, double cx, double cy, double diam, bool pressed, uint32_t accent_rgba) {
	if (diam <= 0.0) return;
	float a = (float)(accent_rgba & 0xFFu) / 255.0f;
	if (a <= 0.001f) return;
	uint32_t fg_rgb = (accent_rgba >> 8) & 0xFFFFFFu;
	double r = diam * 0.5;
	if (pressed) {
		gpu_batch_sdf_circle(cx, cy, r, 0.0, fg_rgb, a);
		uint32_t bg_rgb = zmc_bg_color();
		wp81_icon_draw(id, cx, cy, diam * 0.48, wp81_rgba(bg_rgb, a));
	} else {
		gpu_batch_sdf_circle(cx, cy, r, 2.0, fg_rgb, a);
		wp81_icon_draw(id, cx, cy, diam * 0.48, accent_rgba);
	}
}
