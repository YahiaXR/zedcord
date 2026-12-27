#include "ztdiscord.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_SYNTHESIS_H
#include <malloc.h>
#include <math.h>
#include <pango/pangofc-font.h>
#include <pango/pangoft2.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FONT_FACES 128
#define MONO_ATLAS_W 1024
#define MONO_ATLAS_H 1024
#define COL_ATLAS_W 1024
#define COL_ATLAS_H 512
#define GLYPH_HT_SIZE 4096
#define GLYPH_HT_MASK (GLYPH_HT_SIZE - 1)
#define STR_CACHE_SLOTS 256
#define EMOJI_CACHE_SLOTS 128
#define SHAPE_CANON_PX 32.0
#define MAX_COLOR_GLYPH_PX 96
#define MAX_MONO_GLYPH_PX 256

struct font_face_entry {
	bool in_use;
	bool is_color;
	uint16_t id;
	char family[64];
	char style[32];
	PangoFont *pfont;
	FT_Face ft_face;
};

struct glyph_entry {
	bool valid;
	uint8_t is_color;
	uint8_t style_flags;
	uint16_t ft_face_id;
	uint16_t px_size;
	uint32_t glyph_id;
	uint32_t epoch;
	float u0, v0, u1, v1;
	float bx, by, bw, bh;
};

struct str_cache_entry {
	bool in_use;
	uint64_t hash;
	uint64_t lru_tick;
	int font_id;
	int size_q;
	int width_q;
	int flags;
	int scale;
	size_t text_len;
	char *text;
	struct ztd_shaped_run *run;
};

struct emoji_cache_entry {
	bool in_use;
	uint64_t hash;
	uint64_t lru_tick;
	int size_q;
	int scale;
	size_t text_len;
	char *text;
	struct ztd_shaped_run *run;
};

static pthread_mutex_t g_shape_lock = PTHREAD_MUTEX_INITIALIZER;
static PangoFontMap *g_fm = NULL;
static PangoContext *g_ctx = NULL;
static PangoLayout *g_layout = NULL;
static PangoFontDescription *g_descs[5];
static int g_scale = 1;
static bool g_snap_baseline_y = false;

static struct font_face_entry g_faces[MAX_FONT_FACES];
static int g_n_faces = 0;

static gpu_tex_t g_mono_tex = 0;
static int g_mono_cx = 2, g_mono_cy = 2, g_mono_row_h = 0;
static uint32_t g_mono_epoch = 1;

static gpu_tex_t g_col_tex = 0;
static int g_col_cx = 2, g_col_cy = 2, g_col_row_h = 0;
static uint32_t g_col_epoch = 1;

static struct glyph_entry g_ht[GLYPH_HT_SIZE];
static int g_ht_used = 0;

static struct str_cache_entry g_str_cache[STR_CACHE_SLOTS];
static uint64_t g_str_tick = 1;

static struct emoji_cache_entry g_emoji_cache[EMOJI_CACHE_SLOTS];
static uint64_t g_emoji_tick = 1;

static uint8_t *g_rast_buf = NULL;
static size_t g_rast_cap = 0;
static uint8_t *g_pad_buf = NULL;
static size_t g_pad_cap = 0;
static int g_prewarmed_scale = 0;

static const char *font_family_for_id(int font_id) {
	switch (font_id) {
	case ZTD_FONT_LIGHT: return FONT_LIGHT;
	case ZTD_FONT_SEMILIGHT: return FONT_SEMILIGHT;
	case ZTD_FONT_SEMIBOLD: return FONT_SEMIBOLD;
	case ZTD_FONT_MONO: return FONT_MONO;
	case ZTD_FONT_REGULAR:
	default: return FONT_REGULAR;
	}
}

static void ensure_shaper_locked(void) {
	if (g_layout) return;
	g_fm = pango_ft2_font_map_new();
	if (!g_fm) return;
	pango_ft2_font_map_set_resolution(PANGO_FT2_FONT_MAP(g_fm), 96.0, 96.0);
	g_ctx = pango_font_map_create_context(g_fm);
	if (!g_ctx) return;
	g_layout = pango_layout_new(g_ctx);
	for (int i = 0; i < 5; i++) {
		g_descs[i] = pango_font_description_from_string(font_family_for_id(i));
	}
}

static uint64_t fnv1a_str(const char *s, size_t len) {
	uint64_t h = 14695981039346656037ULL;
	for (size_t i = 0; i < len; i++) {
		h ^= (uint64_t)(unsigned char)s[i];
		h *= 1099511628211ULL;
	}
	return h;
}

static uint32_t glyph_hash(uint16_t face_id, uint32_t gid, uint16_t px_size, uint8_t style_flags) {
	uint64_t k = ((uint64_t)face_id << 48) ^ ((uint64_t)px_size << 32) ^
		((uint64_t)style_flags << 24) ^ (uint64_t)gid;
	k ^= k >> 33;
	k *= 0xff51afd7ed558ccdULL;
	k ^= k >> 33;
	k *= 0xc4ceb9fe1a85ec53ULL;
	k ^= k >> 33;
	return (uint32_t)k;
}

static uint8_t *ensure_rast_buf(size_t need) {
	if (need > g_rast_cap) {
		uint8_t *nb = realloc(g_rast_buf, need);
		if (!nb) return NULL;
		g_rast_buf = nb;
		g_rast_cap = need;
	}
	return g_rast_buf;
}

static uint8_t *ensure_pad_buf(size_t need) {
	if (need > g_pad_cap) {
		uint8_t *nb = realloc(g_pad_buf, need);
		if (!nb) return NULL;
		g_pad_buf = nb;
		g_pad_cap = need;
	}
	return g_pad_buf;
}

static void clear_atlas_tex(gpu_tex_t tex, int fmt) {
	if (!tex) return;
	int aw = (fmt == GPU_FMT_RGBA8) ? COL_ATLAS_W : MONO_ATLAS_W;
	int ah = (fmt == GPU_FMT_RGBA8) ? COL_ATLAS_H : MONO_ATLAS_H;
	int bpp = (fmt == GPU_FMT_RGBA8) ? 4 : 1;
	size_t bytes = (size_t)aw * (size_t)ah * (size_t)bpp;
	uint8_t *zero_buf = calloc(bytes, 1);
	if (!zero_buf) return;
	gpu_tex_upload_pixels(tex, aw, ah, fmt, zero_buf, aw * bpp, true);
	free(zero_buf);
}

static bool init_atlas(gpu_tex_t *tex, int fmt) {
	int aw = (fmt == GPU_FMT_RGBA8) ? COL_ATLAS_W : MONO_ATLAS_W;
	int ah = (fmt == GPU_FMT_RGBA8) ? COL_ATLAS_H : MONO_ATLAS_H;
	gpu_tex_t t = gpu_tex_create(aw, ah, fmt);
	if (!t) return false;
	gpu_tex_pin(t, true);
	clear_atlas_tex(t, fmt);
	*tex = t;
	return true;
}

static void ht_rebuild_excluding(bool drop_color) {
	struct glyph_entry *keep = malloc(sizeof(g_ht));
	if (!keep) {
		memset(g_ht, 0, sizeof(g_ht));
		g_ht_used = 0;
		return;
	}
	int n_keep = 0;
	for (int i = 0; i < GLYPH_HT_SIZE; i++) {
		if (!g_ht[i].valid) continue;
		if ((g_ht[i].is_color != 0) == drop_color) continue;
		uint32_t ep = g_ht[i].is_color ? g_col_epoch : g_mono_epoch;
		if (g_ht[i].epoch != ep) continue;
		keep[n_keep++] = g_ht[i];
	}
	memset(g_ht, 0, sizeof(g_ht));
	g_ht_used = 0;
	for (int i = 0; i < n_keep; i++) {
		uint32_t slot = glyph_hash(keep[i].ft_face_id, keep[i].glyph_id, keep[i].px_size, keep[i].style_flags) & GLYPH_HT_MASK;
		while (g_ht[slot].valid) slot = (slot + 1u) & GLYPH_HT_MASK;
		g_ht[slot] = keep[i];
		g_ht_used++;
	}
	free(keep);
}

static void reset_mono_atlas(void) {
	gpu_batch_flush();
	g_mono_cx = 2;
	g_mono_cy = 2;
	g_mono_row_h = 0;
	g_mono_epoch++;
	clear_atlas_tex(g_mono_tex, GPU_FMT_ALPHA8);
	ht_rebuild_excluding(false);
}

static void reset_color_atlas(void) {
	gpu_batch_flush();
	g_col_cx = 2;
	g_col_cy = 2;
	g_col_row_h = 0;
	g_col_epoch++;
	clear_atlas_tex(g_col_tex, GPU_FMT_RGBA8);
	ht_rebuild_excluding(true);
}

static bool shelf_alloc(bool is_color, int bw, int bh, int *ox, int *oy) {
	int aw = is_color ? COL_ATLAS_W : MONO_ATLAS_W;
	int ah = is_color ? COL_ATLAS_H : MONO_ATLAS_H;
	if (bw <= 0 || bh <= 0 || bw + 4 > aw || bh + 4 > ah) return false;
	int *cx = is_color ? &g_col_cx : &g_mono_cx;
	int *cy = is_color ? &g_col_cy : &g_mono_cy;
	int *rh = is_color ? &g_col_row_h : &g_mono_row_h;

	if (*cx + bw + 2 > aw) {
		*cx = 2;
		*cy += *rh + 4;
		*rh = 0;
	}
	if (*cy + bh + 2 > ah) {
		if (is_color) reset_color_atlas();
		else reset_mono_atlas();
		if (*cx + bw + 2 > aw || *cy + bh + 2 > ah) return false;
	}
	*ox = *cx;
	*oy = *cy;
	*cx += bw + 4;
	if (bh > *rh) *rh = bh;
	return true;
}

static struct glyph_entry *ht_find(uint16_t face_id, uint32_t gid, uint16_t px_size, uint8_t style_flags) {
	uint32_t slot = glyph_hash(face_id, gid, px_size, style_flags) & GLYPH_HT_MASK;
	for (int i = 0; i < GLYPH_HT_SIZE; i++) {
		struct glyph_entry *e = &g_ht[slot];
		if (!e->valid) return NULL;
		if (e->ft_face_id == face_id && e->glyph_id == gid && e->px_size == px_size && e->style_flags == style_flags) {
			uint32_t ep = e->is_color ? g_col_epoch : g_mono_epoch;
			if (e->epoch == ep) return e;
		}
		slot = (slot + 1u) & GLYPH_HT_MASK;
	}
	return NULL;
}

static struct glyph_entry *ht_insert(const struct glyph_entry *val) {
	if (g_ht_used >= GLYPH_HT_SIZE - 1) return NULL;
	uint32_t slot = glyph_hash(val->ft_face_id, val->glyph_id, val->px_size, val->style_flags) & GLYPH_HT_MASK;
	for (int i = 0; i < GLYPH_HT_SIZE; i++) {
		struct glyph_entry *e = &g_ht[slot];
		if (!e->valid) {
			*e = *val;
			g_ht_used++;
			return e;
		}
		if (e->ft_face_id == val->ft_face_id && e->glyph_id == val->glyph_id &&
		    e->px_size == val->px_size && e->style_flags == val->style_flags) {
			*e = *val;
			return e;
		}
		slot = (slot + 1u) & GLYPH_HT_MASK;
	}
	return NULL;
}

static inline FT_Face lock_ft_face(PangoFont *font) {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
	return pango_fc_font_lock_face(PANGO_FC_FONT(font));
#pragma GCC diagnostic pop
}

static inline void unlock_ft_face(PangoFont *font) {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
	pango_fc_font_unlock_face(PANGO_FC_FONT(font));
#pragma GCC diagnostic pop
}

static uint16_t get_or_add_face_locked(PangoFont *font, bool *out_color) {
	*out_color = false;
	if (!font) return 0xFFFFu;
	for (int i = 0; i < g_n_faces; i++) {
		if (g_faces[i].in_use && g_faces[i].pfont == font) {
			*out_color = g_faces[i].is_color;
			return g_faces[i].id;
		}
	}
	if (!PANGO_IS_FC_FONT(font)) return 0xFFFFu;
	FT_Face ft = lock_ft_face(font);
	if (!ft) return 0xFFFFu;
	bool is_col = FT_HAS_COLOR(ft) != 0;
	const char *fam = ft->family_name ? ft->family_name : "";
	const char *sty = ft->style_name ? ft->style_name : "";
	for (int i = 0; i < g_n_faces; i++) {
		if (!g_faces[i].in_use) continue;
		if (g_faces[i].ft_face == ft ||
		    (is_col && g_faces[i].is_color) ||
		    (fam[0] && strcmp(g_faces[i].family, fam) == 0 && strcmp(g_faces[i].style, sty) == 0)) {
			unlock_ft_face(font);
			*out_color = g_faces[i].is_color;
			return g_faces[i].id;
		}
	}
	unlock_ft_face(font);
	if (g_n_faces >= MAX_FONT_FACES) return 0xFFFFu;
	int idx = g_n_faces++;
	g_faces[idx].in_use = true;
	g_faces[idx].is_color = is_col;
	g_faces[idx].id = (uint16_t)idx;
	snprintf(g_faces[idx].family, sizeof(g_faces[idx].family), "%.63s", fam);
	snprintf(g_faces[idx].style, sizeof(g_faces[idx].style), "%.31s", sty);
	g_faces[idx].pfont = g_object_ref(font);
	g_faces[idx].ft_face = ft;
	*out_color = is_col;
	return (uint16_t)idx;
}

static void str_cache_clear(void) {
	for (int i = 0; i < STR_CACHE_SLOTS; i++) {
		if (g_str_cache[i].in_use) {
			free(g_str_cache[i].text);
			gpu_text_run_free(g_str_cache[i].run);
			memset(&g_str_cache[i], 0, sizeof(g_str_cache[i]));
		}
	}
}

static void emoji_cache_clear(void) {
	for (int i = 0; i < EMOJI_CACHE_SLOTS; i++) {
		if (g_emoji_cache[i].in_use) {
			free(g_emoji_cache[i].text);
			gpu_text_run_free(g_emoji_cache[i].run);
			memset(&g_emoji_cache[i], 0, sizeof(g_emoji_cache[i]));
		}
	}
}

static const struct glyph_entry *ensure_glyph_styled(uint16_t face_id, uint32_t gid, uint16_t px_size, bool is_color, uint8_t style_flags);

static void prewarm_run_glyphs(const char *txt, int font_id, double size_pt) {
	struct ztd_shaped_run *run = gpu_text_shape_line(txt, font_id, size_pt, -1.0, false, g_scale);
	if (!run) return;
	for (int i = 0; i < run->count; i++) {
		const struct ztd_glyph_pos *g = &run->glyphs[i];
		ensure_glyph_styled(g->ft_face_id, g->glyph_id, g->px_size, g->is_color != 0, g->style_flags);
	}
	gpu_text_run_free(run);
}

void gpu_text_prewarm_common(void) {
	if (g_prewarmed_scale == g_scale && g_mono_tex && g_col_tex) return;
	pthread_mutex_lock(&g_shape_lock);
	ensure_shaper_locked();
	pthread_mutex_unlock(&g_shape_lock);
	if (!gpu_batch_ready()) return;
	if (!g_mono_tex) init_atlas(&g_mono_tex, GPU_FMT_ALPHA8);
	if (!g_col_tex) init_atlas(&g_col_tex, GPU_FMT_RGBA8);

	/* Lean core UI ASCII + common WP8.1 symbols to keep atlas pressure & RSS minimal */
	static const char *const k_ascii_sym =
		"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 .,:@#!?-/()_\xE2\x80\xA2\xC3\x97";
	static const char *const k_pivot_hdr =
		"abcdefghijklmnopqrstuvwxyz0123456789 .,:@#!?-/()_";

	static const struct { int font_id; double sz; bool full_ascii; } k_fonts[] = {
		{ ZTD_FONT_LIGHT,     56.0, false },
		{ ZTD_FONT_LIGHT,     30.0, false },
		{ ZTD_FONT_SEMILIGHT, 24.0, true  },
		{ ZTD_FONT_SEMILIGHT, 19.0, true  },
		{ ZTD_FONT_REGULAR,   14.5, true  },
		{ ZTD_FONT_REGULAR,   13.0, true  },
		{ ZTD_FONT_SEMIBOLD,  12.5, true  },
		{ ZTD_FONT_SEMIBOLD,  11.5, true  },
	};
	for (size_t i = 0; i < sizeof(k_fonts) / sizeof(k_fonts[0]); i++) {
		const char *txt = (k_fonts[i].full_ascii || g_scale <= 1) ? k_ascii_sym : k_pivot_hdr;
		prewarm_run_glyphs(txt, k_fonts[i].font_id, k_fonts[i].sz);
	}
	/* Map NotoColorEmoji once at startup (single face avoids extra VMA) */
	prewarm_run_glyphs("\xF0\x9F\x98\x80", ZTD_FONT_REGULAR, 14.5);
	g_prewarmed_scale = g_scale;
}

void gpu_text_init(int scale) {
	g_scale = scale > 0 ? scale : 1;
	pthread_mutex_lock(&g_shape_lock);
	ensure_shaper_locked();
	pthread_mutex_unlock(&g_shape_lock);
	if (!g_mono_tex && gpu_batch_ready()) {
		init_atlas(&g_mono_tex, GPU_FMT_ALPHA8);
	}
	if (!g_col_tex && gpu_batch_ready()) {
		init_atlas(&g_col_tex, GPU_FMT_RGBA8);
	}
	gpu_text_prewarm_common();
	malloc_trim(0);
}

void gpu_text_set_scale(int scale) {
	int ns = scale > 0 ? scale : 1;
	if (ns == g_scale) return;
	g_scale = ns;
	g_prewarmed_scale = 0;
	str_cache_clear();
	emoji_cache_clear();
}

void gpu_text_set_snap_baseline_y(bool enable) {
	g_snap_baseline_y = enable;
}

void gpu_text_trim_idle(void) {
	str_cache_clear();
	emoji_cache_clear();
	free(g_rast_buf);
	g_rast_buf = NULL;
	g_rast_cap = 0;
	free(g_pad_buf);
	g_pad_buf = NULL;
	g_pad_cap = 0;
	malloc_trim(0);
}

void gpu_text_shutdown(void) {
	str_cache_clear();
	emoji_cache_clear();
	if (g_mono_tex) {
		gpu_tex_free(g_mono_tex);
		g_mono_tex = 0;
	}
	if (g_col_tex) {
		gpu_tex_free(g_col_tex);
		g_col_tex = 0;
	}
	g_prewarmed_scale = 0;
	memset(g_ht, 0, sizeof(g_ht));
	g_ht_used = 0;
	g_mono_cx = g_mono_cy = 2;
	g_mono_row_h = 0;
	g_col_cx = g_col_cy = 2;
	g_col_row_h = 0;
	free(g_rast_buf);
	g_rast_buf = NULL;
	g_rast_cap = 0;
	free(g_pad_buf);
	g_pad_buf = NULL;
	g_pad_cap = 0;

	pthread_mutex_lock(&g_shape_lock);
	for (int i = 0; i < g_n_faces; i++) {
		if (g_faces[i].in_use && g_faces[i].pfont) {
			g_object_unref(g_faces[i].pfont);
		}
		memset(&g_faces[i], 0, sizeof(g_faces[i]));
	}
	g_n_faces = 0;
	for (int i = 0; i < 5; i++) {
		if (g_descs[i]) {
			pango_font_description_free(g_descs[i]);
			g_descs[i] = NULL;
		}
	}
	if (g_layout) {
		g_object_unref(g_layout);
		g_layout = NULL;
	}
	if (g_ctx) {
		g_object_unref(g_ctx);
		g_ctx = NULL;
	}
	if (g_fm) {
		g_object_unref(g_fm);
		g_fm = NULL;
	}
	pthread_mutex_unlock(&g_shape_lock);
}

static struct ztd_shaped_run *shape_impl(const char *utf8, int font_id, double size_pt,
	double width_pt, bool wrapped, bool ellipsize, int scale, uint8_t style_flags) {
	if (!utf8 || !utf8[0]) return NULL;
	if ((style_flags & ZTD_GLYPH_MONO) != 0) font_id = ZTD_FONT_MONO;
	if (font_id < 0 || font_id > 4) font_id = ZTD_FONT_REGULAR;
	int sc = scale > 0 ? scale : (g_scale > 0 ? g_scale : 1);
	if (size_pt < 4.0) size_pt = 4.0;
	int px_i = (int)lround(size_pt * (double)sc);
	if (px_i < 6) px_i = 6;
	if (px_i > MAX_MONO_GLYPH_PX) px_i = MAX_MONO_GLYPH_PX;
	uint16_t px_size = (uint16_t)px_i;
	double pu_scale = size_pt / (SHAPE_CANON_PX * (double)PANGO_SCALE);
	double w_to_pu = (SHAPE_CANON_PX / size_pt) * (double)PANGO_SCALE;

	pthread_mutex_lock(&g_shape_lock);
	ensure_shaper_locked();
	if (!g_layout || !g_descs[font_id]) {
		pthread_mutex_unlock(&g_shape_lock);
		return NULL;
	}

	pango_font_description_set_absolute_size(g_descs[font_id], SHAPE_CANON_PX * (double)PANGO_SCALE);
	pango_layout_set_font_description(g_layout, g_descs[font_id]);
	pango_layout_set_auto_dir(g_layout, TRUE);
	if (wrapped) {
		pango_layout_set_single_paragraph_mode(g_layout, FALSE);
		pango_layout_set_wrap(g_layout, PANGO_WRAP_WORD_CHAR);
		pango_layout_set_ellipsize(g_layout, PANGO_ELLIPSIZE_NONE);
		pango_layout_set_width(g_layout, width_pt > 0.0 ? (int)lround(width_pt * w_to_pu) : -1);
	} else {
		pango_layout_set_single_paragraph_mode(g_layout, TRUE);
		pango_layout_set_ellipsize(g_layout, ellipsize ? PANGO_ELLIPSIZE_END : PANGO_ELLIPSIZE_NONE);
		pango_layout_set_width(g_layout, width_pt > 0.0 ? (int)lround(width_pt * w_to_pu) : -1);
	}
	pango_layout_set_text(g_layout, utf8, -1);

	int cap = 32;
	int n = 0;
	bool has_color = false;
	struct ztd_glyph_pos *glyphs = malloc((size_t)cap * sizeof(*glyphs));
	if (!glyphs) {
		pthread_mutex_unlock(&g_shape_lock);
		return NULL;
	}

	float line_h_pt = 0.0f;
	PangoLayoutIter *iter = pango_layout_get_iter(g_layout);
	if (iter) {
		PangoRectangle first_log;
		pango_layout_iter_get_line_extents(iter, NULL, &first_log);
		line_h_pt = (float)((double)first_log.height * pu_scale);
		do {
			PangoLayoutRun *run = pango_layout_iter_get_run_readonly(iter);
			if (!run || !run->item || !run->glyphs) continue;
			bool is_col = false;
			uint16_t face_id = get_or_add_face_locked(run->item->analysis.font, &is_col);
			if (face_id == 0xFFFFu) continue;
			int baseline_pu = pango_layout_iter_get_baseline(iter);
			PangoRectangle run_log;
			pango_layout_iter_get_run_extents(iter, NULL, &run_log);
			int pen_x = run_log.x;
			for (int i = 0; i < run->glyphs->num_glyphs; i++) {
				const PangoGlyphInfo *gi = &run->glyphs->glyphs[i];
				if (gi->glyph != PANGO_GLYPH_EMPTY && !(gi->glyph & PANGO_GLYPH_UNKNOWN_FLAG)) {
					if (n >= cap) {
						int ncap = cap * 2;
						struct ztd_glyph_pos *ng = realloc(glyphs, (size_t)ncap * sizeof(*ng));
						if (!ng) break;
						glyphs = ng;
						cap = ncap;
					}
					struct ztd_glyph_pos *gp = &glyphs[n++];
					gp->ft_face_id = face_id;
					gp->px_size = px_size;
					gp->glyph_id = gi->glyph;
					gp->x = (float)((double)(pen_x + gi->geometry.x_offset) * pu_scale);
					gp->y = (float)((double)(baseline_pu + gi->geometry.y_offset) * pu_scale);
					gp->w = is_col ? (float)size_pt : 0.0f;
					gp->h = is_col ? (float)size_pt : 0.0f;
					gp->is_color = is_col ? 1u : 0u;
					gp->style_flags = is_col ? 0u : style_flags;
					gp->_pad[0] = gp->_pad[1] = 0;
					if (is_col) has_color = true;
				}
				pen_x += gi->geometry.width;
			}
		} while (pango_layout_iter_next_run(iter));
		pango_layout_iter_free(iter);
	}

	PangoRectangle log_rect;
	pango_layout_get_extents(g_layout, NULL, &log_rect);
	pthread_mutex_unlock(&g_shape_lock);

	struct ztd_shaped_run *sr = calloc(1, sizeof(*sr));
	if (!sr) {
		free(glyphs);
		return NULL;
	}
	sr->count = n;
	sr->scale = sc;
	sr->width_pt = (float)((double)log_rect.width * pu_scale);
	sr->height_pt = (float)((double)log_rect.height * pu_scale);
	sr->line_h_pt = line_h_pt > 0.0f ? line_h_pt : (float)(size_pt * 1.25);
	sr->has_color = has_color;
	sr->glyphs = glyphs;
	return sr;
}

struct ztd_shaped_run *gpu_text_shape_wrapped(const char *utf8, int font_id, double size_pt, double wrap_w_pt, int scale) {
	return shape_impl(utf8, font_id, size_pt, wrap_w_pt, true, false, scale, 0);
}

struct ztd_shaped_run *gpu_text_shape_styled(const char *utf8, int font_id, double size_pt, double wrap_w_pt, int scale, uint8_t style_flags) {
	return shape_impl(utf8, font_id, size_pt, wrap_w_pt, true, false, scale, style_flags);
}

struct ztd_shaped_run *gpu_text_shape_line(const char *utf8, int font_id, double size_pt, double max_w_pt, bool ellipsize, int scale) {
	return shape_impl(utf8, font_id, size_pt, max_w_pt, false, ellipsize, scale, 0);
}

void gpu_text_run_free(struct ztd_shaped_run *run) {
	if (!run) return;
	free(run->glyphs);
	free(run);
}

double gpu_text_measure_width(const char *utf8, int font_id, double size_pt) {
	if (!utf8 || !utf8[0]) return 0.0;
	if (font_id < 0 || font_id > 4) font_id = ZTD_FONT_REGULAR;
	if (size_pt < 4.0) size_pt = 4.0;
	double pu_scale = size_pt / (SHAPE_CANON_PX * (double)PANGO_SCALE);

	pthread_mutex_lock(&g_shape_lock);
	ensure_shaper_locked();
	if (!g_layout || !g_descs[font_id]) {
		pthread_mutex_unlock(&g_shape_lock);
		return 0.0;
	}
	pango_font_description_set_absolute_size(g_descs[font_id], SHAPE_CANON_PX * (double)PANGO_SCALE);
	pango_layout_set_font_description(g_layout, g_descs[font_id]);
	pango_layout_set_auto_dir(g_layout, TRUE);
	pango_layout_set_single_paragraph_mode(g_layout, TRUE);
	pango_layout_set_ellipsize(g_layout, PANGO_ELLIPSIZE_NONE);
	pango_layout_set_width(g_layout, -1);
	pango_layout_set_text(g_layout, utf8, -1);
	PangoRectangle log_rect;
	pango_layout_get_extents(g_layout, NULL, &log_rect);
	pthread_mutex_unlock(&g_shape_lock);
	return (double)log_rect.width * pu_scale;
}

double gpu_text_measure_px(const char *utf8, int font_id, double size_pt) {
	return gpu_text_measure_width(utf8, font_id, size_pt) * (g_scale > 0 ? (double)g_scale : 1.0);
}

void gpu_text_compute_span_rects(const struct ztd_shaped_run *run, struct text_span_list *spans,
	const char *utf8, double wrap_w_pt, int font_id, double size_pt) {
	(void)run;
	if (!spans) return;
	free(spans->rects);
	spans->rects = NULL;
	spans->n_rects = 0;
	if (!utf8 || !utf8[0] || !spans->spans || spans->n_spans <= 0) return;
	if (font_id < 0 || font_id > 4) font_id = ZTD_FONT_REGULAR;
	if (size_pt < 4.0) size_pt = 4.0;
	size_t text_len = strlen(utf8);
	double pu_scale = size_pt / (SHAPE_CANON_PX * (double)PANGO_SCALE);
	double w_to_pu = (SHAPE_CANON_PX / size_pt) * (double)PANGO_SCALE;

	pthread_mutex_lock(&g_shape_lock);
	ensure_shaper_locked();
	if (!g_layout || !g_descs[font_id]) {
		pthread_mutex_unlock(&g_shape_lock);
		return;
	}

	pango_font_description_set_absolute_size(g_descs[font_id], SHAPE_CANON_PX * (double)PANGO_SCALE);
	pango_layout_set_font_description(g_layout, g_descs[font_id]);
	pango_layout_set_auto_dir(g_layout, TRUE);
	pango_layout_set_single_paragraph_mode(g_layout, FALSE);
	pango_layout_set_wrap(g_layout, PANGO_WRAP_WORD_CHAR);
	pango_layout_set_ellipsize(g_layout, PANGO_ELLIPSIZE_NONE);
	pango_layout_set_width(g_layout, wrap_w_pt > 0.0 ? (int)lround(wrap_w_pt * w_to_pu) : -1);
	pango_layout_set_text(g_layout, utf8, -1);

	struct text_span_rect *rects = NULL;
	int n_rects = 0;
	int cap = 0;

	PangoLayoutIter *iter = pango_layout_get_iter(g_layout);
	if (iter) {
		do {
			PangoLayoutLine *line = pango_layout_iter_get_line_readonly(iter);
			if (!line) continue;
			int l_start = line->start_index;
			int l_end = line->start_index + line->length;
			if (l_end <= l_start) continue;
			PangoRectangle line_log;
			pango_layout_iter_get_line_extents(iter, NULL, &line_log);
			double ly = (double)line_log.y * pu_scale;
			double lh = (double)line_log.height * pu_scale;
			if (lh <= 0.001) continue;
			for (int si = 0; si < spans->n_spans && si <= 65535; si++) {
				const struct text_span *sp = &spans->spans[si];
				if (sp->kind == SPAN_TEXT || sp->len_byte == 0) continue;
				int s_start = (int)sp->start_byte;
				int s_end = s_start + (int)sp->len_byte;
				if ((size_t)s_start >= text_len) continue;
				if ((size_t)s_end > text_len) s_end = (int)text_len;
				int o_start = s_start > l_start ? s_start : l_start;
				int o_end = s_end < l_end ? s_end : l_end;
				if (o_start >= o_end) continue;
				int *ranges = NULL;
				int n_ranges = 0;
				pango_layout_line_get_x_ranges(line, o_start, o_end, &ranges, &n_ranges);
				for (int ri = 0; ri < n_ranges; ri++) {
					double x0 = (double)(line_log.x + ranges[ri * 2 + 0]) * pu_scale;
					double x1 = (double)(line_log.x + ranges[ri * 2 + 1]) * pu_scale;
					if (x1 < x0) {
						double tmp = x0;
						x0 = x1;
						x1 = tmp;
					}
					double rw = x1 - x0;
					if (rw <= 0.001) continue;
					if (n_rects >= cap) {
						int ncap = cap ? cap * 2 : 16;
						struct text_span_rect *nr = realloc(rects, (size_t)ncap * sizeof(*nr));
						if (!nr) break;
						rects = nr;
						cap = ncap;
					}
					struct text_span_rect *rc = &rects[n_rects++];
					rc->x = (float)x0;
					rc->y = (float)ly;
					rc->w = (float)rw;
					rc->h = (float)lh;
					rc->span_idx = (uint16_t)si;
					rc->kind = sp->kind;
					rc->_pad = 0;
				}
				g_free(ranges);
			}
		} while (pango_layout_iter_next_line(iter));
		pango_layout_iter_free(iter);
	}

	pthread_mutex_unlock(&g_shape_lock);
	if (n_rects > 0) {
		spans->rects = rects;
		spans->n_rects = n_rects;
	} else {
		free(rects);
	}
}

static const struct glyph_entry *ensure_glyph_styled(uint16_t face_id, uint32_t gid, uint16_t px_size, bool is_color, uint8_t style_flags) {
	if (is_color) style_flags = 0;
	style_flags &= (ZTD_GLYPH_BOLD | ZTD_GLYPH_ITALIC | ZTD_GLYPH_MONO);
	const struct glyph_entry *cached = ht_find(face_id, gid, px_size, style_flags);
	if (cached) return cached;

	if (is_color) {
		if (!g_col_tex && !init_atlas(&g_col_tex, GPU_FMT_RGBA8)) return NULL;
	} else {
		if (!g_mono_tex && !init_atlas(&g_mono_tex, GPU_FMT_ALPHA8)) return NULL;
	}

	int out_w = 0, out_h = 0;
	float bx = 0.0f, by = 0.0f;
	bool ok = false;
	bool out_is_color = is_color;

	pthread_mutex_lock(&g_shape_lock);
	if (face_id >= g_n_faces || !g_faces[face_id].in_use || !g_faces[face_id].pfont) {
		pthread_mutex_unlock(&g_shape_lock);
		return NULL;
	}
	PangoFont *pfont = g_faces[face_id].pfont;
	FT_Face ft = lock_ft_face(pfont);
	if (!ft) {
		pthread_mutex_unlock(&g_shape_lock);
		return NULL;
	}

	int strike_h = (int)px_size;
	if (is_color && !FT_IS_SCALABLE(ft) && ft->num_fixed_sizes > 0) {
		int best = 0;
		int best_h = 0;
		int largest = 0;
		int largest_h = 0;
		for (int i = 0; i < ft->num_fixed_sizes; i++) {
			int sh = (int)ft->available_sizes[i].height;
			if (sh <= 0) sh = (int)(ft->available_sizes[i].y_ppem >> 6);
			if (sh > largest_h) {
				largest_h = sh;
				largest = i;
			}
			if (sh >= (int)px_size && (best_h == 0 || sh < best_h)) {
				best_h = sh;
				best = i;
			}
		}
		if (best_h == 0) {
			best = largest;
			best_h = largest_h;
		}
		FT_Select_Size(ft, best);
		if (best_h > 0) strike_h = best_h;
	} else {
		FT_Set_Pixel_Sizes(ft, 0, px_size);
	}

	FT_Int32 load_flags = is_color ? FT_LOAD_COLOR : FT_LOAD_DEFAULT;
	if (!is_color && (style_flags & (ZTD_GLYPH_BOLD | ZTD_GLYPH_ITALIC))) {
		load_flags |= FT_LOAD_NO_BITMAP;
	}
	if (FT_Load_Glyph(ft, gid, load_flags) != 0) {
		if (!is_color || FT_Load_Glyph(ft, gid, FT_LOAD_DEFAULT) != 0) {
			unlock_ft_face(pfont);
			pthread_mutex_unlock(&g_shape_lock);
			return NULL;
		}
	}
	FT_GlyphSlot slot = ft->glyph;
	if (!is_color && slot->format == FT_GLYPH_FORMAT_OUTLINE) {
		if (style_flags & ZTD_GLYPH_ITALIC) {
			FT_Matrix shear;
			shear.xx = 0x10000L;
			shear.xy = (FT_Fixed)(0.21f * 65536.0f);
			shear.yx = 0;
			shear.yy = 0x10000L;
			FT_Outline_Transform(&slot->outline, &shear);
		}
		if (style_flags & ZTD_GLYPH_BOLD) {
			FT_GlyphSlot_Embolden(slot);
		}
	} else if (!is_color && (style_flags & ZTD_GLYPH_BOLD) && slot->format == FT_GLYPH_FORMAT_BITMAP) {
		FT_GlyphSlot_Embolden(slot);
	}
	if (slot->format != FT_GLYPH_FORMAT_BITMAP) {
		if (FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL) != 0) {
			unlock_ft_face(pfont);
			pthread_mutex_unlock(&g_shape_lock);
			return NULL;
		}
	}

	FT_Bitmap *bm = &slot->bitmap;
	int sw = (int)bm->width;
	int sh = (int)bm->rows;
	if (sw <= 0 || sh <= 0 || !bm->buffer) {
		unlock_ft_face(pfont);
		pthread_mutex_unlock(&g_shape_lock);
		struct glyph_entry empty = { 0 };
		empty.valid = true;
		empty.is_color = is_color ? 1u : 0u;
		empty.style_flags = style_flags;
		empty.ft_face_id = face_id;
		empty.px_size = px_size;
		empty.glyph_id = gid;
		empty.epoch = is_color ? g_col_epoch : g_mono_epoch;
		return ht_insert(&empty);
	}

	if (is_color && bm->pixel_mode == FT_PIXEL_MODE_BGRA) {
		double ratio = (strike_h > 0) ? (double)px_size / (double)strike_h : 1.0;
		int tw = (int)lround((double)sw * ratio);
		int th = (int)lround((double)sh * ratio);
		if (tw < 1) tw = 1;
		if (th < 1) th = 1;
		if (tw > MAX_COLOR_GLYPH_PX || th > MAX_COLOR_GLYPH_PX) {
			double s = (double)MAX_COLOR_GLYPH_PX / (double)(tw > th ? tw : th);
			tw = (int)lround((double)tw * s);
			th = (int)lround((double)th * s);
			if (tw < 1) tw = 1;
			if (th < 1) th = 1;
		}
		uint8_t *dst = ensure_rast_buf((size_t)tw * (size_t)th * 4u);
		if (dst) {
			int pitch = bm->pitch;
			for (int dy = 0; dy < th; dy++) {
				int sy0 = (dy * sh) / th;
				int sy1 = ((dy + 1) * sh) / th;
				if (sy1 <= sy0) sy1 = sy0 + 1;
				if (sy1 > sh) sy1 = sh;
				for (int dx = 0; dx < tw; dx++) {
					int sx0 = (dx * sw) / tw;
					int sx1 = ((dx + 1) * sw) / tw;
					if (sx1 <= sx0) sx1 = sx0 + 1;
					if (sx1 > sw) sx1 = sw;
					uint32_t sr = 0, sg = 0, sb = 0, sa = 0, cnt = 0;
					for (int sy = sy0; sy < sy1; sy++) {
						const uint8_t *row = (pitch >= 0)
							? bm->buffer + (size_t)sy * (size_t)pitch
							: bm->buffer + (size_t)(sh - 1 - sy) * (size_t)(-pitch);
						for (int sx = sx0; sx < sx1; sx++) {
							const uint8_t *p = row + sx * 4;
							sb += p[0];
							sg += p[1];
							sr += p[2];
							sa += p[3];
							cnt++;
						}
					}
					uint8_t *dp = dst + ((size_t)dy * (size_t)tw + (size_t)dx) * 4u;
					dp[0] = (uint8_t)(sr / cnt);
					dp[1] = (uint8_t)(sg / cnt);
					dp[2] = (uint8_t)(sb / cnt);
					dp[3] = (uint8_t)(sa / cnt);
				}
			}
			out_w = tw;
			out_h = th;
			bx = (float)((double)slot->bitmap_left * (double)tw / (double)sw);
			by = (float)((double)slot->bitmap_top * (double)th / (double)sh);
			ok = true;
		}
	} else if (!is_color && (bm->pixel_mode == FT_PIXEL_MODE_GRAY || bm->pixel_mode == FT_PIXEL_MODE_MONO)) {
		if (sw <= MAX_MONO_GLYPH_PX && sh <= MAX_MONO_GLYPH_PX) {
			uint8_t *dst = ensure_rast_buf((size_t)sw * (size_t)sh);
			if (dst) {
				int pitch = bm->pitch;
				for (int y = 0; y < sh; y++) {
					const uint8_t *row = (pitch >= 0)
						? bm->buffer + (size_t)y * (size_t)pitch
						: bm->buffer + (size_t)(sh - 1 - y) * (size_t)(-pitch);
					uint8_t *drow = dst + (size_t)y * (size_t)sw;
					if (bm->pixel_mode == FT_PIXEL_MODE_GRAY) {
						memcpy(drow, row, (size_t)sw);
					} else {
						for (int x = 0; x < sw; x++) {
							drow[x] = (row[x >> 3] & (0x80u >> (x & 7))) ? 255u : 0u;
						}
					}
				}
				out_w = sw;
				out_h = sh;
				bx = (float)slot->bitmap_left;
				by = (float)slot->bitmap_top;
				ok = true;
			}
		}
	} else if (is_color && (bm->pixel_mode == FT_PIXEL_MODE_GRAY || bm->pixel_mode == FT_PIXEL_MODE_MONO)) {
		if (sw <= MAX_COLOR_GLYPH_PX && sh <= MAX_COLOR_GLYPH_PX) {
			uint8_t *dst = ensure_rast_buf((size_t)sw * (size_t)sh * 4u);
			if (dst) {
				int pitch = bm->pitch;
				for (int y = 0; y < sh; y++) {
					const uint8_t *row = (pitch >= 0)
						? bm->buffer + (size_t)y * (size_t)pitch
						: bm->buffer + (size_t)(sh - 1 - y) * (size_t)(-pitch);
					uint8_t *drow = dst + (size_t)y * (size_t)sw * 4u;
					for (int x = 0; x < sw; x++) {
						uint8_t a = (bm->pixel_mode == FT_PIXEL_MODE_GRAY)
							? row[x]
							: ((row[x >> 3] & (0x80u >> (x & 7))) ? 255u : 0u);
						drow[x * 4 + 0] = a;
						drow[x * 4 + 1] = a;
						drow[x * 4 + 2] = a;
						drow[x * 4 + 3] = a;
					}
				}
				out_w = sw;
				out_h = sh;
				bx = (float)slot->bitmap_left;
				by = (float)slot->bitmap_top;
				ok = true;
			}
		}
	}

	unlock_ft_face(pfont);
	pthread_mutex_unlock(&g_shape_lock);

	if (!ok) return NULL;

	if (g_ht_used > (GLYPH_HT_SIZE * 3) / 4) {
		if (out_is_color) reset_color_atlas();
		else reset_mono_atlas();
		if (g_ht_used > (GLYPH_HT_SIZE * 3) / 4) {
			if (out_is_color) reset_mono_atlas();
			else if (g_col_tex) reset_color_atlas();
		}
	}

	uint32_t ep_before = out_is_color ? g_col_epoch : g_mono_epoch;
	int ax = 0, ay = 0;
	if (!shelf_alloc(out_is_color, out_w, out_h, &ax, &ay)) return NULL;
	bool did_reset = ((out_is_color ? g_col_epoch : g_mono_epoch) != ep_before);

	gpu_tex_t atlas = out_is_color ? g_col_tex : g_mono_tex;
	int aw = out_is_color ? COL_ATLAS_W : MONO_ATLAS_W;
	int ah = out_is_color ? COL_ATLAS_H : MONO_ATLAS_H;
	int fmt = out_is_color ? GPU_FMT_RGBA8 : GPU_FMT_ALPHA8;
	int bpp = out_is_color ? 4 : 1;
	int pw = out_w + 2;
	int ph = out_h + 2;
	int pstride = pw * bpp;
	uint8_t *pbuf = ensure_pad_buf((size_t)pstride * (size_t)ph);
	if (pbuf) {
		memset(pbuf, 0, (size_t)pstride * (size_t)ph);
		int sstride = out_w * bpp;
		for (int ry = 0; ry < out_h; ry++) {
			memcpy(pbuf + (size_t)(ry + 1) * (size_t)pstride + (size_t)bpp,
				g_rast_buf + (size_t)ry * (size_t)sstride, (size_t)sstride);
		}
		bool up_ok = did_reset
			? gpu_tex_upload_subrect_pixels(atlas, ax - 1, ay - 1, pw, ph, fmt, pbuf, pstride, true)
			: gpu_tex_upload_subrect_noflush(atlas, ax - 1, ay - 1, pw, ph, fmt, pbuf, pstride, true);
		if (!up_ok) return NULL;
	} else {
		int stride = out_w * bpp;
		bool up_ok = did_reset
			? gpu_tex_upload_subrect_pixels(atlas, ax, ay, out_w, out_h, fmt, g_rast_buf, stride, true)
			: gpu_tex_upload_subrect_noflush(atlas, ax, ay, out_w, out_h, fmt, g_rast_buf, stride, true);
		if (!up_ok) return NULL;
	}

	struct glyph_entry entry;
	entry.valid = true;
	entry.is_color = out_is_color ? 1u : 0u;
	entry.style_flags = style_flags;
	entry.ft_face_id = face_id;
	entry.px_size = px_size;
	entry.glyph_id = gid;
	entry.epoch = out_is_color ? g_col_epoch : g_mono_epoch;
	float fx0 = (float)ax + 0.5f;
	float fy0 = (float)ay + 0.5f;
	float fx1 = (float)(ax + (out_w > 1 ? out_w : 1)) - 0.5f;
	float fy1 = (float)(ay + (out_h > 1 ? out_h : 1)) - 0.5f;
	if (fx1 < fx0) fx1 = fx0;
	if (fy1 < fy0) fy1 = fy0;
	entry.u0 = fx0 / (float)aw;
	entry.v0 = fy0 / (float)ah;
	entry.u1 = fx1 / (float)aw;
	entry.v1 = fy1 / (float)ah;
	entry.bx = bx;
	entry.by = by;
	entry.bw = (float)out_w;
	entry.bh = (float)out_h;
	return ht_insert(&entry);
}

static const struct glyph_entry *ensure_glyph(uint16_t face_id, uint32_t gid, uint16_t px_size, bool is_color) {
	return ensure_glyph_styled(face_id, gid, px_size, is_color, 0);
}

static void draw_pass(const struct ztd_shaped_run *run, double x, double y,
	uint32_t rgb, float alpha, bool color_pass) {
	float inv_scale = (float)(run->scale > 0 ? run->scale : (g_scale > 0 ? g_scale : 1));
	for (int i = 0; i < run->count; i++) {
		const struct ztd_glyph_pos *g = &run->glyphs[i];
		if ((g->is_color != 0) != color_pass) continue;
		const struct glyph_entry *e = ensure_glyph_styled(g->ft_face_id, g->glyph_id, g->px_size, color_pass, g->style_flags);
		if (!e || e->bw <= 0.0f || e->bh <= 0.0f) continue;
		gpu_tex_t atlas = color_pass ? g_col_tex : g_mono_tex;
		double gx = x + (double)g->x + (double)e->bx / (double)inv_scale;
		double gy = y + (double)g->y - (double)e->by / (double)inv_scale;
		double gw = (double)e->bw / (double)inv_scale;
		double gh = (double)e->bh / (double)inv_scale;
		gpu_batch_glyph_quad(atlas, color_pass, e->u0, e->v0, e->u1, e->v1, gx, gy, gw, gh, rgb, alpha);
	}
}

void gpu_text_draw_run_pass(const struct ztd_shaped_run *run, double x, double y,
	uint32_t rgb, float alpha, int pass_filter) {
	if (!run || run->count <= 0 || alpha <= 0.001f) return;
	if (g_snap_baseline_y) {
		double sc = g_scale > 0 ? (double)g_scale : 1.0;
		y = floor(y * sc + 0.5) / sc;
	}
	if (pass_filter == 0) {
		draw_pass(run, x, y, rgb, alpha, false);
	} else if (pass_filter == 1) {
		if (run->has_color) draw_pass(run, x, y, rgb, alpha, true);
	} else {
		draw_pass(run, x, y, rgb, alpha, false);
		if (run->has_color) draw_pass(run, x, y, rgb, alpha, true);
	}
}

void gpu_text_draw_run(const struct ztd_shaped_run *run, double x, double y, uint32_t rgb, float alpha) {
	gpu_text_draw_run_pass(run, x, y, rgb, alpha, -1);
}

static bool is_mention_span_kind(uint8_t kind) {
	return kind == SPAN_MENTION_EVERYONE ||
	       kind == SPAN_MENTION_HERE ||
	       kind == SPAN_MENTION_USER ||
	       kind == SPAN_MENTION_ROLE ||
	       kind == SPAN_MENTION_CHANNEL;
}

static bool is_url_span_kind(uint8_t kind) {
	return kind == SPAN_URL || kind == SPAN_MASKED_URL;
}

void gpu_text_draw_spanned_ex(const struct ztd_shaped_run *run, const struct text_span_list *spans,
	double x, double y, uint32_t base_rgb, uint32_t accent_rgb, bool outgoing_bubble,
	uint32_t revealed_spoiler_mask, float alpha) {
	if (!run || run->count <= 0 || alpha <= 0.001f) return;
	if (!spans || !spans->spans || spans->n_spans <= 0 || !spans->rects || spans->n_rects <= 0) {
		gpu_text_draw_run(run, x, y, base_rgb, alpha);
		return;
	}
	if (g_snap_baseline_y) {
		double sc = g_scale > 0 ? (double)g_scale : 1.0;
		y = floor(y * sc + 0.5) / sc;
	}

	/* Background pills: mentions, inline code, timestamps, revealed spoilers */
	for (int i = 0; i < spans->n_rects; i++) {
		const struct text_span_rect *rc = &spans->rects[i];
		const struct text_span *sp = ((int)rc->span_idx < spans->n_spans) ? &spans->spans[rc->span_idx] : NULL;
		if (is_mention_span_kind(rc->kind)) {
			uint32_t pill_rgb;
			float pill_alpha;
			if (outgoing_bubble) {
				pill_rgb = 0xFFFFFFu;
				pill_alpha = 0.24f * alpha;
			} else if (sp && sp->has_color) {
				pill_rgb = sp->color_rgb;
				pill_alpha = 0.22f * alpha;
			} else {
				pill_rgb = accent_rgb;
				pill_alpha = 0.25f * alpha;
			}
			gpu_batch_sdf_rect(x + (double)rc->x, y + (double)rc->y,
				(double)rc->w, (double)rc->h, 3.0, 0.0, pill_rgb, pill_alpha);
		} else if (rc->kind == SPAN_CODE_INLINE || (sp && (sp->style_mask & MD_STYLE_CODE))) {
			uint32_t pill_rgb = outgoing_bubble ? 0x000000u : 0x202225u;
			float pill_alpha = outgoing_bubble ? (0.28f * alpha) : (0.72f * alpha);
			gpu_batch_sdf_rect(x + (double)rc->x - 1.5, y + (double)rc->y,
				(double)rc->w + 3.0, (double)rc->h, 3.0, 0.0, pill_rgb, pill_alpha);
		} else if (rc->kind == SPAN_TIMESTAMP) {
			uint32_t pill_rgb = outgoing_bubble ? 0xFFFFFFu : 0x4F545Cu;
			float pill_alpha = outgoing_bubble ? (0.22f * alpha) : (0.48f * alpha);
			gpu_batch_sdf_rect(x + (double)rc->x - 1.5, y + (double)rc->y,
				(double)rc->w + 3.0, (double)rc->h, 3.0, 0.0, pill_rgb, pill_alpha);
		} else if (rc->kind == SPAN_SPOILER || (sp && (sp->style_mask & MD_STYLE_SPOILER))) {
			uint8_t sidx = sp ? sp->spoiler_idx : 0;
			bool revealed = (sidx < 32) && ((revealed_spoiler_mask & (1u << sidx)) != 0);
			if (revealed) {
				uint32_t tint = outgoing_bubble ? 0xFFFFFFu : 0x40444Bu;
				gpu_batch_sdf_rect(x + (double)rc->x, y + (double)rc->y,
					(double)rc->w, (double)rc->h, 2.5, 0.0, tint, 0.30f * alpha);
			}
		}
	}

	float inv_scale = (float)(run->scale > 0 ? run->scale : (g_scale > 0 ? g_scale : 1));
	int passes = run->has_color ? 2 : 1;
	for (int p = 0; p < passes; p++) {
		bool color_pass = (p != 0);
		gpu_tex_t atlas = color_pass ? g_col_tex : g_mono_tex;
		for (int i = 0; i < run->count; i++) {
			const struct ztd_glyph_pos *g = &run->glyphs[i];
			if ((g->is_color != 0) != color_pass) continue;

			/* Probe nominal glyph bbox to match overlapping spans */
			const struct glyph_entry *e0 = ensure_glyph_styled(g->ft_face_id, g->glyph_id, g->px_size, color_pass, g->style_flags);
			if (!e0 || e0->bw <= 0.0f || e0->bh <= 0.0f) continue;
			double gx0 = (double)g->x + (double)e0->bx / (double)inv_scale;
			double gy0 = (double)g->y - (double)e0->by / (double)inv_scale;
			double gw0 = (double)e0->bw / (double)inv_scale;
			double gh0 = (double)e0->bh / (double)inv_scale;
			double gcx = gx0 + gw0 * 0.5;
			double gcy = gy0 + gh0 * 0.5;

			uint32_t col = base_rgb;
			uint8_t extra_style = g->style_flags;
			bool hidden_spoiler = false;
			for (int ri = 0; ri < spans->n_rects; ri++) {
				const struct text_span_rect *rc = &spans->rects[ri];
				if (gcx >= (double)rc->x && gcx <= (double)(rc->x + rc->w) &&
				    gcy >= (double)rc->y && gcy <= (double)(rc->y + rc->h)) {
					const struct text_span *sp = ((int)rc->span_idx < spans->n_spans) ? &spans->spans[rc->span_idx] : NULL;
					if (sp) {
						if (sp->style_mask & MD_STYLE_BOLD) extra_style |= ZTD_GLYPH_BOLD;
						if (sp->style_mask & MD_STYLE_ITALIC) extra_style |= ZTD_GLYPH_ITALIC;
						if (sp->style_mask & MD_STYLE_CODE) extra_style |= ZTD_GLYPH_MONO;
						if ((rc->kind == SPAN_SPOILER || (sp->style_mask & MD_STYLE_SPOILER)) &&
						    (sp->spoiler_idx >= 32 || (revealed_spoiler_mask & (1u << sp->spoiler_idx)) == 0)) {
							hidden_spoiler = true;
						}
					} else if (rc->kind == SPAN_SPOILER && (revealed_spoiler_mask & 1u) == 0) {
						hidden_spoiler = true;
					}
					if (outgoing_bubble) {
						col = 0xFFFFFFu;
					} else if (is_url_span_kind(rc->kind)) {
						col = accent_rgb;
					} else if (is_mention_span_kind(rc->kind)) {
						col = (sp && sp->has_color) ? sp->color_rgb : accent_rgb;
					}
				}
			}
			if (hidden_spoiler) continue;

			const struct glyph_entry *e = (extra_style != g->style_flags && !color_pass)
				? ensure_glyph_styled(g->ft_face_id, g->glyph_id, g->px_size, color_pass, extra_style)
				: e0;
			if (!e || e->bw <= 0.0f || e->bh <= 0.0f) continue;
			if (!atlas) atlas = color_pass ? g_col_tex : g_mono_tex;
			double gx_local = (double)g->x + (double)e->bx / (double)inv_scale;
			double gy_local = (double)g->y - (double)e->by / (double)inv_scale;
			double gw = (double)e->bw / (double)inv_scale;
			double gh = (double)e->bh / (double)inv_scale;
			gpu_batch_glyph_quad(atlas, color_pass, e->u0, e->v0, e->u1, e->v1,
				x + gx_local, y + gy_local, gw, gh, col, alpha);
		}
	}

	/* Foreground decorations: underline, strikethrough, link underline, unrevealed spoiler blackout */
	uint32_t link_col = outgoing_bubble ? 0xFFFFFFu : accent_rgb;
	for (int i = 0; i < spans->n_rects; i++) {
		const struct text_span_rect *rc = &spans->rects[i];
		const struct text_span *sp = ((int)rc->span_idx < spans->n_spans) ? &spans->spans[rc->span_idx] : NULL;
		if (is_url_span_kind(rc->kind)) {
			gpu_batch_rect(x + (double)rc->x, y + (double)rc->y + (double)rc->h - 1.0,
				(double)rc->w, 1.0, link_col, alpha * 0.90f);
		}
		if (sp && (sp->style_mask & MD_STYLE_UNDERLINE)) {
			gpu_batch_rect(x + (double)rc->x, y + (double)rc->y + (double)rc->h - 1.0,
				(double)rc->w, 1.0, outgoing_bubble ? 0xFFFFFFu : base_rgb, alpha * 0.90f);
		}
		if (sp && (sp->style_mask & MD_STYLE_STRIKE)) {
			gpu_batch_rect(x + (double)rc->x, y + (double)rc->y + (double)rc->h * 0.52,
				(double)rc->w, 1.1, outgoing_bubble ? 0xFFFFFFu : base_rgb, alpha * 0.85f);
		}
		if (rc->kind == SPAN_SPOILER || (sp && (sp->style_mask & MD_STYLE_SPOILER))) {
			uint8_t sidx = sp ? sp->spoiler_idx : 0;
			bool revealed = (sidx < 32) && ((revealed_spoiler_mask & (1u << sidx)) != 0);
			if (!revealed) {
				uint32_t box_rgb = outgoing_bubble ? 0x111111u : 0x202225u;
				gpu_batch_sdf_rect(x + (double)rc->x, y + (double)rc->y,
					(double)rc->w, (double)rc->h, 2.5, 0.0, box_rgb, alpha);
			}
		}
	}
}

void gpu_text_draw_spanned_runs(const struct ztd_shaped_run *run, const struct text_span_list *spans,
	double x, double y, uint32_t base_rgb, uint32_t accent_rgb, bool outgoing_bubble, float alpha) {
	gpu_text_draw_spanned_ex(run, spans, x, y, base_rgb, accent_rgb, outgoing_bubble, 0u, alpha);
}

static const struct ztd_shaped_run *str_cache_get(const char *utf8, int font_id, double size_pt,
	double width_pt, bool wrapped, bool ellipsize) {
	if (!utf8 || !utf8[0]) return NULL;
	size_t len = strlen(utf8);
	uint64_t h = fnv1a_str(utf8, len);
	int size_q = (int)lround(size_pt * 16.0);
	int width_q = width_pt > 0.0 ? (int)lround(width_pt * 16.0) : -1;
	int flags = (wrapped ? 1 : 0) | (ellipsize ? 2 : 0);
	int sc = g_scale > 0 ? g_scale : 1;

	int free_idx = -1;
	int lru_idx = 0;
	uint64_t lru_tick = UINT64_MAX;
	for (int i = 0; i < STR_CACHE_SLOTS; i++) {
		struct str_cache_entry *e = &g_str_cache[i];
		if (!e->in_use) {
			if (free_idx < 0) free_idx = i;
			continue;
		}
		if (e->hash == h && e->text_len == len && e->font_id == font_id &&
		    e->size_q == size_q && e->width_q == width_q && e->flags == flags &&
		    e->scale == sc && memcmp(e->text, utf8, len) == 0) {
			e->lru_tick = ++g_str_tick;
			return e->run;
		}
		if (e->lru_tick < lru_tick) {
			lru_tick = e->lru_tick;
			lru_idx = i;
		}
	}

	struct ztd_shaped_run *run = shape_impl(utf8, font_id, size_pt, width_pt, wrapped, ellipsize, sc, 0);
	if (!run) return NULL;
	char *copy = malloc(len + 1);
	if (!copy) {
		gpu_text_run_free(run);
		return NULL;
	}
	memcpy(copy, utf8, len + 1);

	int idx = free_idx >= 0 ? free_idx : lru_idx;
	struct str_cache_entry *dst = &g_str_cache[idx];
	if (dst->in_use) {
		free(dst->text);
		gpu_text_run_free(dst->run);
	}
	dst->in_use = true;
	dst->hash = h;
	dst->lru_tick = ++g_str_tick;
	dst->font_id = font_id;
	dst->size_q = size_q;
	dst->width_q = width_q;
	dst->flags = flags;
	dst->scale = sc;
	dst->text_len = len;
	dst->text = copy;
	dst->run = run;
	return run;
}

void gpu_text_draw_str(const char *utf8, int font_id, double size_pt, double x, double y,
	double max_w_pt, bool ellipsize, uint32_t rgb, float alpha) {
	const struct ztd_shaped_run *run = str_cache_get(utf8, font_id, size_pt, max_w_pt, false, ellipsize);
	if (run) gpu_text_draw_run(run, x, y, rgb, alpha);
}

void gpu_text_draw_str_wrapped(const char *utf8, int font_id, double size_pt, double x, double y,
	double wrap_w_pt, uint32_t rgb, float alpha) {
	const struct ztd_shaped_run *run = str_cache_get(utf8, font_id, size_pt, wrap_w_pt, true, false);
	if (run) gpu_text_draw_run(run, x, y, rgb, alpha);
}

void gpu_text_draw_str_centred(const char *utf8, int font_id, double size_pt, double cx, double y,
	uint32_t rgb, float alpha) {
	const struct ztd_shaped_run *run = str_cache_get(utf8, font_id, size_pt, -1.0, false, false);
	if (run) gpu_text_draw_run(run, cx - (double)run->width_pt * 0.5, y, rgb, alpha);
}

void gpu_text_draw_emoji(const char *utf8, double cx, double cy, double size_pt, float alpha) {
	if (!utf8 || !utf8[0] || alpha <= 0.001f) return;
	size_t len = strlen(utf8);
	uint64_t h = fnv1a_str(utf8, len);
	int size_q = (int)lround(size_pt * 16.0);
	int sc = g_scale > 0 ? g_scale : 1;

	const struct ztd_shaped_run *run = NULL;
	int free_idx = -1;
	int lru_idx = 0;
	uint64_t lru_tick = UINT64_MAX;
	for (int i = 0; i < EMOJI_CACHE_SLOTS; i++) {
		struct emoji_cache_entry *e = &g_emoji_cache[i];
		if (!e->in_use) {
			if (free_idx < 0) free_idx = i;
			continue;
		}
		if (e->hash == h && e->text_len == len && e->size_q == size_q &&
		    e->scale == sc && memcmp(e->text, utf8, len) == 0) {
			e->lru_tick = ++g_emoji_tick;
			run = e->run;
			break;
		}
		if (e->lru_tick < lru_tick) {
			lru_tick = e->lru_tick;
			lru_idx = i;
		}
	}

	if (!run) {
		struct ztd_shaped_run *nr = shape_impl(utf8, ZTD_FONT_REGULAR, size_pt, -1.0, false, false, sc, 0);
		if (!nr) return;
		char *copy = malloc(len + 1);
		if (!copy) {
			gpu_text_run_free(nr);
			return;
		}
		memcpy(copy, utf8, len + 1);
		int idx = free_idx >= 0 ? free_idx : lru_idx;
		struct emoji_cache_entry *dst = &g_emoji_cache[idx];
		if (dst->in_use) {
			free(dst->text);
			gpu_text_run_free(dst->run);
		}
		dst->in_use = true;
		dst->hash = h;
		dst->lru_tick = ++g_emoji_tick;
		dst->size_q = size_q;
		dst->scale = sc;
		dst->text_len = len;
		dst->text = copy;
		dst->run = nr;
		run = nr;
	}

	if (!run || run->count <= 0) return;
	float inv_scale = (float)(run->scale > 0 ? run->scale : sc);
	bool have_box = false;
	double min_x = 0.0, min_y = 0.0, max_x = 0.0, max_y = 0.0;
	for (int i = 0; i < run->count; i++) {
		const struct ztd_glyph_pos *g = &run->glyphs[i];
		bool col = (g->is_color != 0);
		const struct glyph_entry *e = ensure_glyph(g->ft_face_id, g->glyph_id, g->px_size, col);
		if (!e || e->bw <= 0.0f || e->bh <= 0.0f) continue;
		double gx0 = (double)g->x + (double)e->bx / (double)inv_scale;
		double gy0 = (double)g->y - (double)e->by / (double)inv_scale;
		double gx1 = gx0 + (double)e->bw / (double)inv_scale;
		double gy1 = gy0 + (double)e->bh / (double)inv_scale;
		if (!have_box) {
			min_x = gx0; min_y = gy0; max_x = gx1; max_y = gy1;
			have_box = true;
		} else {
			if (gx0 < min_x) min_x = gx0;
			if (gy0 < min_y) min_y = gy0;
			if (gx1 > max_x) max_x = gx1;
			if (gy1 > max_y) max_y = gy1;
		}
	}
	if (!have_box) return;
	double ox = cx - (min_x + max_x) * 0.5;
	double oy = cy - (min_y + max_y) * 0.5;
	gpu_text_draw_run(run, ox, oy, 0xFFFFFFu, alpha);
}

void gpu_text_draw_at_glyph_centered(double cx, double cy, double size_pt, uint32_t rgb, float alpha) {
	if (alpha <= 0.001f) return;
	static const int fonts[2] = { ZTD_FONT_LIGHT, ZTD_FONT_SEMILIGHT };
	int sc = g_scale > 0 ? g_scale : 1;
	for (int f = 0; f < 2; f++) {
		const struct ztd_shaped_run *run = str_cache_get("@", fonts[f], size_pt, -1.0, false, false);
		if (!run || run->count <= 0) continue;
		float inv_scale = (float)(run->scale > 0 ? run->scale : sc);
		bool have_box = false;
		double min_x = 0.0, min_y = 0.0, max_x = 0.0, max_y = 0.0;
		for (int i = 0; i < run->count; i++) {
			const struct ztd_glyph_pos *g = &run->glyphs[i];
			bool col = (g->is_color != 0);
			const struct glyph_entry *e = ensure_glyph(g->ft_face_id, g->glyph_id, g->px_size, col);
			if (!e || e->bw <= 0.0f || e->bh <= 0.0f) continue;
			double gx0 = (double)g->x + (double)e->bx / (double)inv_scale;
			double gy0 = (double)g->y - (double)e->by / (double)inv_scale;
			double gx1 = gx0 + (double)e->bw / (double)inv_scale;
			double gy1 = gy0 + (double)e->bh / (double)inv_scale;
			if (!have_box) {
				min_x = gx0; min_y = gy0; max_x = gx1; max_y = gy1;
				have_box = true;
			} else {
				if (gx0 < min_x) min_x = gx0;
				if (gy0 < min_y) min_y = gy0;
				if (gx1 > max_x) max_x = gx1;
				if (gy1 > max_y) max_y = gy1;
			}
		}
		if (!have_box) continue;
		double ox = cx - (min_x + max_x) * 0.5;
		double oy = cy - (min_y + max_y) * 0.5;
		gpu_text_draw_run(run, ox, oy, rgb, alpha);
		return;
	}
}
