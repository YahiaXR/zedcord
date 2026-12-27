#include "ztdiscord.h"
#include "emoji_data.h"
#include "ui_bar_metrics.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PICKER_MAX_ITEMS 2048
#define PICKER_MAX_GIFS 32
#define PICKER_COLS_EMOJI 7
#define PICKER_VIS_ROWS_EMOJI 5
#define PICKER_COLS_STICKER 3
#define PICKER_COLS_GIF 2
#define PICKER_GAP_EMOJI 5.0
#define PICKER_GAP_STICKER 7.0
#define PICKER_GAP_GIF 7.0
#define PICKER_SUBTAB_H 26.0
#define PICKER_GRID_PAD_TOP 2.0
#define PICKER_GRID_PAD_BOT 4.0
#define PICKER_CHROME_H (PICKER_SUBTAB_H + PICKER_GRID_PAD_TOP + PICKER_GRID_PAD_BOT)
#define PICKER_MIN_H 220.0
#define PICKER_MAX_FRAC 0.56
#define PICKER_LO_FRAC 0.36
#define PICKER_HI_FRAC 0.44
#define PICKER_TILT_NS_TAG 0x50494B5200000000ULL
#define PICKER_MAX_VIS_ANIMS 128
#define PICKER_TILE_FADE_MS 140.0
#define PICKER_FADE_SLOTS 128
#define PICKER_SWIPE_COMMIT_FRAC 0.22
#define PICKER_SWIPE_VEL_DP 360.0
#define PICKER_MAX_PROMOTED 4
#define PICKER_MAX_PINNED 128
#define PICKER_SETTLE_US 220000ULL
#define PICKER_SETTLE_WAKE_US 250000ULL

struct picker_item {
	char label[128];
	char display[64];
	char id[32];
	char guild_id[32];
	int animated;
	int format_type;
	bool is_fav;
	char url[512];
	char preview_url[512];
	char poster_url[512];
};

struct tile_fade_slot {
	char key[96];
	uint64_t loaded_us;
};

struct picker_layout {
	struct ui_bar_metrics bm;
	double w;
	double drawer_h;
	double drawer_top;
	double subtab_y;
	double grid_x;
	double grid_y;
	double grid_w;
	double grid_h;
	int cols;
	double gap;
	double cell_w;
	double cell_h;
	double ctrl_y;
	double search_x;
	double search_w;
	double tab_x0;
	bool bottom_anchored;
};

static bool g_open = false;
static bool g_react_mode = false;
static enum picker_mode g_mode = PICKER_MODE_EMOJI;
static enum picker_emoji_sub g_emoji_sub = PICKER_EMOJI_RECENT;
static char g_target_ch[32];
static char g_target_msg[32];
static char g_reply_id[32];

static struct picker_item *g_items = NULL;
static int g_items_cap = 0;
static int g_n_items = 0;

static char g_search_query[128];
static char g_preedit[128];
static int g_preedit_c0 = 0;
static int g_preedit_c1 = 0;
static bool g_search_typing = false;
static const struct bottom_dock_anim *g_dock_anim = NULL;

static struct tile_fade_slot g_fade_slots[PICKER_FADE_SLOTS];
static int g_fade_cursor = 0;
static bool g_tile_fading = false;
static bool g_anim_was_paused = false;
static uint64_t g_anim_frozen_ms = 0;

static struct wp81_jumplist g_jl;
static struct scroll_state g_scroll;
static struct input_resampler g_resampler;
static uint64_t g_last_step_us = 0;
static double g_down_scroll = 0.0;
static double g_sub_drag_dx = 0.0;
static double g_sub_anim_x = 0.0;
static bool g_touch_active = false;
static bool g_touch_on_chrome = false;
static int g_touch_id = -1;
static double g_touch_down_x = 0.0;
static double g_touch_down_y = 0.0;
static bool g_touch_moved = false;
static int g_pressed_idx = -1;
static bool g_has_visible_anim = false;
static bool g_frecency_requested = false;
static bool g_stickers_pending = false;
static int g_last_fav_count = -1;
static uint64_t g_scroll_last_move_us = 0;
static int g_picker_diag = -1;
static uint64_t g_picker_open_us = 0;
static bool g_first_frame_logged = false;
static uint32_t g_picker_render_count = 0;
static gpu_tex_t g_pinned_tex[PICKER_MAX_PINNED];
static int g_n_pinned_tex = 0;

static void picker_unpin_all(void) {
	for (int i = 0; i < g_n_pinned_tex; i++) {
		if (g_pinned_tex[i]) gpu_tex_pin(g_pinned_tex[i], false);
	}
	g_n_pinned_tex = 0;
}

static void picker_pin_push(gpu_tex_t *arr, int *n, gpu_tex_t tex) {
	if (!tex || *n >= PICKER_MAX_PINNED) return;
	for (int i = 0; i < *n; i++) {
		if (arr[i] == tex) return;
	}
	arr[(*n)++] = tex;
	gpu_tex_pin(tex, true);
}

static void picker_pin_commit(const gpu_tex_t *new_arr, int n_new) {
	for (int i = 0; i < g_n_pinned_tex; i++) {
		gpu_tex_t old_t = g_pinned_tex[i];
		if (!old_t) continue;
		bool still_vis = false;
		for (int j = 0; j < n_new; j++) {
			if (new_arr[j] == old_t) { still_vis = true; break; }
		}
		if (!still_vis) gpu_tex_pin(old_t, false);
	}
	if (n_new > 0) memcpy(g_pinned_tex, new_arr, (size_t)n_new * sizeof(gpu_tex_t));
	g_n_pinned_tex = n_new;
}

static bool picker_diag_enabled(void) {
	if (g_picker_diag < 0) {
		const char *e = getenv("ZTD_GIF_DIAG");
		g_picker_diag = (e && e[0] && strcmp(e, "0") != 0) ? 1 : 0;
	}
	return g_picker_diag != 0;
}

static bool picker_item_is_scroll_moving(void) {
	return g_touch_active || g_scroll.dragging || (fabs(g_scroll.velocity) > 20.0);
}

static void picker_item_media_urls(const struct picker_item *it,
	char *poster_out, size_t poster_n,
	char *anim_out, size_t anim_n,
	MediaKind *kind_out, int *max_px_out, bool *is_anim_out) {
	if (poster_n > 0) poster_out[0] = '\0';
	if (anim_n > 0) anim_out[0] = '\0';
	*kind_out = MEDIA_KIND_IMAGE;
	*max_px_out = 160;
	*is_anim_out = false;

	if (g_mode == PICKER_MODE_EMOJI) {
		if (!it->id[0]) return;
		snprintf(poster_out, poster_n, "https://cdn.discordapp.com/emojis/%.31s.webp?size=64", it->id);
		if (it->animated) {
			snprintf(anim_out, anim_n, "https://cdn.discordapp.com/emojis/%.31s.gif?size=64", it->id);
			*is_anim_out = true;
		}
		*kind_out = MEDIA_KIND_EMOJI;
		*max_px_out = 64;
	} else if (g_mode == PICKER_MODE_STICKERS) {
		if (!it->id[0]) return;
		if (it->format_type == 4) {
			snprintf(anim_out, anim_n, "https://media.discordapp.net/stickers/%.31s.gif?size=160", it->id);
			*kind_out = MEDIA_KIND_GIF;
			*is_anim_out = true;
		} else if (it->format_type == 3) {
			snprintf(anim_out, anim_n, "https://cdn.discordapp.com/stickers/%.31s.json", it->id);
			*kind_out = MEDIA_KIND_LOTTIE;
			*is_anim_out = true;
		} else {
			snprintf(poster_out, poster_n, "https://media.discordapp.net/stickers/%.31s.webp?size=160&passthrough=false", it->id);
			snprintf(anim_out, anim_n, "https://media.discordapp.net/stickers/%.31s.png?size=160", it->id);
			*kind_out = MEDIA_KIND_STICKER;
			*is_anim_out = (it->format_type == 2);
		}
		*max_px_out = 160;
	} else {
		if (it->poster_url[0]) snprintf(poster_out, poster_n, "%s", it->poster_url);
		const char *fb = it->preview_url[0] ? it->preview_url : it->url;
		if (fb[0]) snprintf(anim_out, anim_n, "%s", fb);
		*kind_out = (strstr(anim_out, ".mp4") || strstr(anim_out, ".webm")) ? MEDIA_KIND_GIFV : MEDIA_KIND_GIF;
		*max_px_out = 160;
		*is_anim_out = (anim_out[0] != '\0');
	}
}

static bool picker_emoji_locked(const struct picker_item *it, uint64_t cur_gid) {
	if (!it->id[0]) return false;
	if (fake_nitro_is_active(&g_app) && g_app.fake_nitro.fake_emojis) return false;
	return !fake_nitro_can_send_emoji_native(&g_app, cur_gid, snowflake_to_u64(it->guild_id), it->animated != 0);
}

static bool picker_sticker_locked(const struct picker_item *it, uint64_t cur_gid) {
	if (fake_nitro_is_active(&g_app) && g_app.fake_nitro.fake_stickers) return false;
	return !fake_nitro_can_send_sticker_native(&g_app, cur_gid, snowflake_to_u64(it->guild_id), it->format_type);
}

static void picker_push_vis_key(char buf[PICKER_MAX_VIS_ANIMS][544],
	const char *keys[PICKER_MAX_VIS_ANIMS], int *n, const char *s) {
	if (!s || !s[0] || *n >= PICKER_MAX_VIS_ANIMS) return;
	snprintf(buf[*n], 544, "%s", s);
	keys[*n] = buf[*n];
	(*n)++;
}

static pthread_mutex_t g_gif_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ztd_gif_item g_gif_buf[PICKER_MAX_GIFS];
static int g_gif_buf_n = 0;
static bool g_gif_loading = false;
static bool g_gif_dirty = false;
static bool g_gif_has_pending = false;
static char g_gif_pending_q[128];

static double picker_dpi_scale(void) {
	return zmc.scale > 0 ? (double)zmc.scale : 1.0;
}

static bool icontains(const char *hay, const char *needle) {
	if (!needle || !needle[0]) return true;
	if (!hay || !hay[0]) return false;
	size_t nlen = strlen(needle);
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
		if (i == nlen) return true;
	}
	return false;
}

static char *dup_c11(const char *s) {
	const char *src = s ? s : "";
	size_t n = strlen(src);
	char *out = malloc(n + 1);
	if (!out) return NULL;
	memcpy(out, src, n + 1);
	return out;
}

static struct picker_item *items_push(void) {
	if (g_n_items >= PICKER_MAX_ITEMS) return NULL;
	if (g_n_items >= g_items_cap) {
		int ncap = g_items_cap ? g_items_cap * 2 : 64;
		if (ncap > PICKER_MAX_ITEMS) ncap = PICKER_MAX_ITEMS;
		struct picker_item *ni = realloc(g_items, (size_t)ncap * sizeof(*ni));
		if (!ni) return NULL;
		g_items = ni;
		g_items_cap = ncap;
	}
	struct picker_item *it = &g_items[g_n_items++];
	memset(it, 0, sizeof(*it));
	return it;
}

static void items_free(void) {
	free(g_items);
	g_items = NULL;
	g_items_cap = 0;
	g_n_items = 0;
}

static const char *active_channel_id(void) {
	return g_target_ch[0] ? g_target_ch : g_app.active_channel_id;
}

static bool is_recent_bottom_anchored(void) {
	return g_mode == PICKER_MODE_EMOJI && g_emoji_sub == PICKER_EMOJI_RECENT && !g_search_query[0];
}

static void tile_fade_reset(void) {
	memset(g_fade_slots, 0, sizeof(g_fade_slots));
	g_fade_cursor = 0;
	g_tile_fading = false;
}

static float tile_fade_alpha(const char *key, uint64_t now_us) {
	if (!key || !key[0]) return 1.0f;
	for (int i = 0; i < PICKER_FADE_SLOTS; i++) {
		if (g_fade_slots[i].loaded_us && strncmp(g_fade_slots[i].key, key, sizeof(g_fade_slots[i].key) - 1) == 0) {
			double ms = now_us >= g_fade_slots[i].loaded_us ? (double)(now_us - g_fade_slots[i].loaded_us) / 1000.0 : 0.0;
			if (ms >= PICKER_TILE_FADE_MS) return 1.0f;
			g_tile_fading = true;
			double t = ms / PICKER_TILE_FADE_MS;
			return (float)wp81_quintic_out(t);
		}
	}
	struct tile_fade_slot *s = &g_fade_slots[g_fade_cursor % PICKER_FADE_SLOTS];
	g_fade_cursor = (g_fade_cursor + 1) % PICKER_FADE_SLOTS;
	snprintf(s->key, sizeof(s->key), "%s", key);
	s->loaded_us = now_us ? now_us : 1;
	g_tile_fading = true;
	return 0.05f;
}

static void picker_cell_rect(int idx, bool bottom_anchored,
	double grid_x, double grid_y, double grid_w, double grid_h,
	double cell_sz, double gap, double scroll_y,
	double *rx, double *ry, double *rw, double *rh) {
	double content_w = (double)PICKER_COLS_EMOJI * cell_sz + (double)(PICKER_COLS_EMOJI - 1) * gap;
	double start_x = grid_x + floor((grid_w - content_w) * 0.5);
	double step = cell_sz + gap;
	if (bottom_anchored) {
		/* Recent MRU index 0 anchored at bottom-right, stacking right-to-left then upward. */
		int col = (PICKER_COLS_EMOJI - 1) - (idx % PICKER_COLS_EMOJI);
		int row_from_bottom = idx / PICKER_COLS_EMOJI;
		double grid_bottom = grid_y + grid_h;
		*rx = start_x + (double)col * step;
		*ry = grid_bottom - (double)(row_from_bottom + 1) * cell_sz - (double)row_from_bottom * gap + scroll_y;
	} else {
		int col = idx % PICKER_COLS_EMOJI;
		int row = idx / PICKER_COLS_EMOJI;
		*rx = start_x + (double)col * step;
		*ry = grid_y + (double)row * step - scroll_y;
	}
	*rw = cell_sz;
	*rh = cell_sz;
}

static void picker_grid_cell_rect(const struct picker_layout *L, int idx, double scroll_y,
	double *rx, double *ry, double *rw, double *rh) {
	if (L->cols == PICKER_COLS_EMOJI) {
		picker_cell_rect(idx, L->bottom_anchored, L->grid_x, L->grid_y, L->grid_w, L->grid_h,
			L->cell_w, L->gap, scroll_y, rx, ry, rw, rh);
		return;
	}
	double content_w = (double)L->cols * L->cell_w + (double)(L->cols - 1) * L->gap;
	double start_x = L->grid_x + floor((L->grid_w - content_w) * 0.5);
	int col = idx % L->cols;
	int row = idx / L->cols;
	*rx = start_x + (double)col * (L->cell_w + L->gap);
	*ry = L->grid_y + (double)row * (L->cell_h + L->gap) - scroll_y;
	*rw = L->cell_w;
	*rh = L->cell_h;
}

double ui_picker_docked_height(double usable_h) {
	if (!ui_picker_is_open()) return 0.0;
	if (usable_h <= 0.0) return 0.0;
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double grid_w = fmax(120.0, w - 2.0 * ZMC_MARGIN);
	double cell_sz = floor((grid_w - (double)(PICKER_COLS_EMOJI - 1) * PICKER_GAP_EMOJI) / (double)PICKER_COLS_EMOJI);
	if (cell_sz < 24.0) cell_sz = 24.0;
	double h = PICKER_CHROME_H + (double)PICKER_VIS_ROWS_EMOJI * cell_sz + (double)(PICKER_VIS_ROWS_EMOJI - 1) * PICKER_GAP_EMOJI;
	double lo = PICKER_MIN_H;
	double hi = usable_h * PICKER_HI_FRAC;
	double cap = usable_h * PICKER_MAX_FRAC;
	if (hi < lo) hi = lo;
	if (h < lo) h = lo;
	if (h > hi) h = hi;
	if (h > cap) h = cap;
	struct ui_bar_metrics bm;
	ui_bar_metrics(w, usable_h, &bm);
	double max_room = bm.bar_top - 40.0;
	if (max_room > 0.0 && h > max_room) h = max_room;
	return floor(fmax(0.0, h));
}

static void picker_compute_layout(double usable_h, struct picker_layout *L) {
	memset(L, 0, sizeof(*L));
	L->w = zmc.width > 0 ? (double)zmc.width : 360.0;
	ui_bar_metrics(L->w, usable_h, &L->bm);
	L->drawer_h = ui_picker_docked_height(usable_h);
	L->drawer_top = L->bm.bar_top - L->drawer_h;
	L->subtab_y = L->drawer_top + 1.0;
	L->grid_x = ZMC_MARGIN;
	L->grid_w = fmax(120.0, L->w - 2.0 * ZMC_MARGIN);
	L->grid_y = L->subtab_y + PICKER_SUBTAB_H + PICKER_GRID_PAD_TOP;
	L->grid_h = fmax(48.0, L->drawer_h - PICKER_CHROME_H);
	L->ctrl_y = L->bm.input_y;
	double tabs_total_w = 3.0 * L->bm.btn_size + 2.0 * L->bm.gap;
	L->tab_x0 = L->bm.bar_w - L->bm.pad_x - tabs_total_w;
	L->search_x = L->bm.pad_x;
	L->search_w = fmax(80.0, L->tab_x0 - L->bm.gap - L->search_x);
	L->bottom_anchored = is_recent_bottom_anchored();

	if (g_mode == PICKER_MODE_EMOJI) {
		L->cols = PICKER_COLS_EMOJI;
		L->gap = PICKER_GAP_EMOJI;
		double cw = floor((L->grid_w - (double)(PICKER_COLS_EMOJI - 1) * L->gap) / (double)PICKER_COLS_EMOJI);
		double ch = floor((L->grid_h - (double)(PICKER_VIS_ROWS_EMOJI - 1) * L->gap) / (double)PICKER_VIS_ROWS_EMOJI);
		double sq = fmin(cw, ch);
		if (sq < 22.0) sq = 22.0;
		L->cell_w = sq;
		L->cell_h = sq;
	} else if (g_mode == PICKER_MODE_STICKERS) {
		L->cols = PICKER_COLS_STICKER;
		L->gap = PICKER_GAP_STICKER;
		L->cell_w = floor((L->grid_w - (L->cols - 1) * L->gap) / L->cols);
		if (L->cell_w < 48.0) L->cell_w = 48.0;
		L->cell_h = floor(fmin(L->cell_w + 14.0, (L->grid_h - L->gap) * 0.52));
		if (L->cell_h < 56.0) L->cell_h = 56.0;
	} else {
		L->cols = PICKER_COLS_GIF;
		L->gap = PICKER_GAP_GIF;
		L->cell_w = floor((L->grid_w - (L->cols - 1) * L->gap) / L->cols);
		if (L->cell_w < 64.0) L->cell_w = 64.0;
		L->cell_h = floor(fmin(L->cell_w * 0.62 + 12.0, (L->grid_h - L->gap) * 0.52));
		if (L->cell_h < 56.0) L->cell_h = 56.0;
	}
}

static void picker_update_max_scroll(const struct picker_layout *L) {
	if (g_n_items <= 0 || L->cols <= 0) {
		g_scroll.max_offset = 0.0;
		g_scroll.offset = 0.0;
		return;
	}
	int rows = (g_n_items + L->cols - 1) / L->cols;
	double step = L->cell_h + L->gap;
	double total_h = (double)rows * step - L->gap;
	double max_off = fmax(0.0, total_h - L->grid_h);
	g_scroll.max_offset = max_off;
	if (g_scroll.offset > max_off) g_scroll.offset = max_off;
	if (g_scroll.offset < 0.0) g_scroll.offset = 0.0;
}

static void *gif_fetch_thread(void *arg) {
	char *q = arg;
	struct ztd_gif_item tmp[PICKER_MAX_GIFS];
	int n = (q && q[0]) ? rest_fetch_gifs_search(q, tmp, PICKER_MAX_GIFS) : rest_fetch_gifs_trending(tmp, PICKER_MAX_GIFS);
	free(q);

	char *next_q = NULL;
	pthread_mutex_lock(&g_gif_lock);
	g_gif_buf_n = n > 0 ? n : 0;
	for (int i = 0; i < g_gif_buf_n; i++) g_gif_buf[i] = tmp[i];
	g_gif_dirty = true;
	if (g_gif_has_pending) {
		g_gif_has_pending = false;
		next_q = dup_c11(g_gif_pending_q);
		if (!next_q) g_gif_loading = false;
	} else {
		g_gif_loading = false;
	}
	pthread_mutex_unlock(&g_gif_lock);

	store_wake_ui();
	if (next_q) {
		pthread_t th;
		if (pthread_create(&th, NULL, gif_fetch_thread, next_q) == 0) {
			pthread_detach(th);
		} else {
			free(next_q);
			pthread_mutex_lock(&g_gif_lock);
			g_gif_loading = false;
			pthread_mutex_unlock(&g_gif_lock);
		}
	}
	return NULL;
}

static void start_gif_fetch(const char *query) {
	const char *qstr = query ? query : "";
	pthread_mutex_lock(&g_gif_lock);
	if (g_gif_loading) {
		g_gif_has_pending = true;
		snprintf(g_gif_pending_q, sizeof(g_gif_pending_q), "%s", qstr);
		pthread_mutex_unlock(&g_gif_lock);
		return;
	}
	g_gif_loading = true;
	g_gif_has_pending = false;
	pthread_mutex_unlock(&g_gif_lock);

	char *q = dup_c11(qstr);
	if (!q) {
		pthread_mutex_lock(&g_gif_lock);
		g_gif_loading = false;
		pthread_mutex_unlock(&g_gif_lock);
		return;
	}
	pthread_t th;
	if (pthread_create(&th, NULL, gif_fetch_thread, q) == 0) {
		pthread_detach(th);
	} else {
		free(q);
		pthread_mutex_lock(&g_gif_lock);
		g_gif_loading = false;
		pthread_mutex_unlock(&g_gif_lock);
	}
}

static void rebuild_items(void) {
	g_n_items = 0;
	if (g_mode == PICKER_MODE_EMOJI) {
		if (g_search_query[0]) {
			for (int i = 0; i < k_n_discord_emojis; i++) {
				if (icontains(k_discord_emojis[i].shortcode, g_search_query) ||
				    icontains(k_discord_emojis[i].name, g_search_query)) {
					struct picker_item *it = items_push();
					if (!it) break;
					snprintf(it->label, sizeof(it->label), "%s", k_discord_emojis[i].shortcode);
					snprintf(it->display, sizeof(it->display), "%s", k_discord_emojis[i].utf8);
				}
			}
			struct ztd_emoji em[160];
			int en = store_get_all_emojis(em, 160);
			for (int i = 0; i < en; i++) {
				if (icontains(em[i].name, g_search_query)) {
					struct picker_item *it = items_push();
					if (!it) break;
					snprintf(it->label, sizeof(it->label), "%s", em[i].name);
					snprintf(it->display, sizeof(it->display), "%s", em[i].name);
					snprintf(it->id, sizeof(it->id), "%.31s", em[i].id);
					snprintf(it->guild_id, sizeof(it->guild_id), "%.31s", em[i].guild_id);
					it->animated = em[i].animated;
					snprintf(it->poster_url, sizeof(it->poster_url), "https://cdn.discordapp.com/emojis/%.31s.webp?size=64", em[i].id);
					snprintf(it->url, sizeof(it->url), "https://cdn.discordapp.com/emojis/%.31s.%s?size=64",
						em[i].id, em[i].animated ? "gif" : "webp");
				}
			}
		} else if (g_emoji_sub == PICKER_EMOJI_RECENT) {
			struct ztd_recent_emoji rec[100];
			int n = store_get_recent_emojis(rec, 100);
			for (int i = 0; i < n; i++) {
				struct picker_item *it = items_push();
				if (!it) break;
				snprintf(it->label, sizeof(it->label), "%s", rec[i].display);
				snprintf(it->display, sizeof(it->display), "%s", rec[i].display);
				snprintf(it->id, sizeof(it->id), "%.31s", rec[i].emoji_id);
				it->animated = rec[i].animated;
				if (rec[i].emoji_id[0]) {
					uint64_t egid = store_get_emoji_guild_id(snowflake_to_u64(rec[i].emoji_id));
					if (egid != 0) snprintf(it->guild_id, sizeof(it->guild_id), "%llu", (unsigned long long)egid);
					snprintf(it->poster_url, sizeof(it->poster_url), "https://cdn.discordapp.com/emojis/%.31s.webp?size=64", rec[i].emoji_id);
					snprintf(it->url, sizeof(it->url), "https://cdn.discordapp.com/emojis/%.31s.%s?size=64",
						rec[i].emoji_id, rec[i].animated ? "gif" : "webp");
				}
			}
			if (g_n_items == 0) {
				for (int i = 0; i < 40 && i < k_n_discord_emojis; i++) {
					struct picker_item *it = items_push();
					if (!it) break;
					snprintf(it->label, sizeof(it->label), "%s", k_discord_emojis[i].shortcode);
					snprintf(it->display, sizeof(it->display), "%s", k_discord_emojis[i].utf8);
				}
			}
		} else if (g_emoji_sub == PICKER_EMOJI_STANDARD) {
			for (int i = 0; i < k_n_discord_emojis; i++) {
				struct picker_item *it = items_push();
				if (!it) break;
				snprintf(it->label, sizeof(it->label), "%s", k_discord_emojis[i].shortcode);
				snprintf(it->display, sizeof(it->display), "%s", k_discord_emojis[i].utf8);
			}
		} else {
			bool fn_all = fake_nitro_is_active(&g_app) && g_app.fake_nitro.fake_emojis;
			struct ztd_emoji *cur_em = calloc(256, sizeof(*cur_em));
			int cur_n = (cur_em && g_app.active_guild_id[0]) ? store_get_guild_emojis(g_app.active_guild_id, cur_em, 256) : 0;
			if (!fn_all && cur_n == 0 && cur_em) {
				cur_n = store_get_all_emojis(cur_em, 256);
			}
			for (int i = 0; i < cur_n; i++) {
				struct picker_item *it = items_push();
				if (!it) break;
				snprintf(it->label, sizeof(it->label), "%s", cur_em[i].name);
				snprintf(it->display, sizeof(it->display), "%s", cur_em[i].name);
				snprintf(it->id, sizeof(it->id), "%.31s", cur_em[i].id);
				snprintf(it->guild_id, sizeof(it->guild_id), "%.31s", cur_em[i].guild_id);
				it->animated = cur_em[i].animated;
				snprintf(it->poster_url, sizeof(it->poster_url), "https://cdn.discordapp.com/emojis/%.31s.webp?size=64", cur_em[i].id);
				snprintf(it->url, sizeof(it->url), "https://cdn.discordapp.com/emojis/%.31s.%s?size=64",
					cur_em[i].id, cur_em[i].animated ? "gif" : "webp");
			}
			if (fn_all) {
				struct ztd_emoji *all_em = calloc(512, sizeof(*all_em));
				int all_n = all_em ? store_get_all_emojis(all_em, 512) : 0;
				for (int i = 0; i < all_n; i++) {
					bool dup = false;
					for (int k = 0; k < g_n_items; k++) {
						if (g_items[k].id[0] && strcmp(g_items[k].id, all_em[i].id) == 0) {
							dup = true;
							break;
						}
					}
					if (dup) continue;
					struct picker_item *it = items_push();
					if (!it) break;
					snprintf(it->label, sizeof(it->label), "%s", all_em[i].name);
					snprintf(it->display, sizeof(it->display), "%s", all_em[i].name);
					snprintf(it->id, sizeof(it->id), "%.31s", all_em[i].id);
					snprintf(it->guild_id, sizeof(it->guild_id), "%.31s", all_em[i].guild_id);
					it->animated = all_em[i].animated;
					snprintf(it->poster_url, sizeof(it->poster_url), "https://cdn.discordapp.com/emojis/%.31s.webp?size=64", all_em[i].id);
					snprintf(it->url, sizeof(it->url), "https://cdn.discordapp.com/emojis/%.31s.%s?size=64",
						all_em[i].id, all_em[i].animated ? "gif" : "webp");
				}
				free(all_em);
			}
			free(cur_em);
		}
	} else if (g_mode == PICKER_MODE_STICKERS) {
		struct ztd_sticker_snap *snap = rest_acquire_stickers_snap(g_app.active_guild_id);
		if (snap) {
			g_stickers_pending = false;
			for (int i = 0; i < snap->count; i++) {
				const struct ztd_sticker *stk = &snap->items[i];
				if (g_search_query[0] &&
				    !icontains(stk->name, g_search_query) &&
				    !icontains(stk->description, g_search_query)) {
					continue;
				}
				struct picker_item *it = items_push();
				if (!it) break;
				snprintf(it->label, sizeof(it->label), "%.127s", stk->name);
				snprintf(it->display, sizeof(it->display), "%.63s", stk->name);
				snprintf(it->id, sizeof(it->id), "%.31s", stk->id);
				snprintf(it->guild_id, sizeof(it->guild_id), "%.31s", stk->guild_id);
				it->format_type = stk->format_type;
			}
			rest_release_stickers_snap(snap);
		} else {
			g_stickers_pending = true;
		}
	} else if (g_mode == PICKER_MODE_GIFS) {
		struct ztd_fav_gifs_snap *fs = rest_acquire_fav_gifs_snap();
		if (fs) {
			g_last_fav_count = fs->count;
			for (int i = 0; i < fs->count; i++) {
				const struct ztd_gif_item *fg = &fs->items[i];
				if (g_search_query[0] && !icontains(fg->title, g_search_query) && !icontains(fg->url, g_search_query)) {
					continue;
				}
				struct picker_item *it = items_push();
				if (!it) break;
				snprintf(it->label, sizeof(it->label), "%.127s", fg->title[0] ? fg->title : "favorite");
				snprintf(it->url, sizeof(it->url), "%s", fg->url);
				snprintf(it->preview_url, sizeof(it->preview_url), "%s", fg->preview_url[0] ? fg->preview_url : fg->url);
				snprintf(it->poster_url, sizeof(it->poster_url), "%s", fg->poster_url);
				it->is_fav = true;
			}
			rest_release_fav_gifs_snap(fs);
		} else {
			g_last_fav_count = -1;
		}

		pthread_mutex_lock(&g_gif_lock);
		int n = g_gif_buf_n;
		for (int i = 0; i < n; i++) {
			struct picker_item *it = items_push();
			if (!it) break;
			snprintf(it->label, sizeof(it->label), "%.127s", g_gif_buf[i].title[0] ? g_gif_buf[i].title : "gif");
			snprintf(it->url, sizeof(it->url), "%s", g_gif_buf[i].url);
			snprintf(it->preview_url, sizeof(it->preview_url), "%s",
				g_gif_buf[i].preview_url[0] ? g_gif_buf[i].preview_url : g_gif_buf[i].url);
			snprintf(it->poster_url, sizeof(it->poster_url), "%s", g_gif_buf[i].poster_url);
		}
		pthread_mutex_unlock(&g_gif_lock);
	}

	struct picker_layout L;
	picker_compute_layout(ztd_usable_h(), &L);
	picker_update_max_scroll(&L);
}

static void reset_scroll_state(void) {
	scroll_state_init(&g_scroll);
	input_resampler_init(&g_resampler);
	g_down_scroll = 0.0;
	g_sub_drag_dx = 0.0;
	g_sub_anim_x = 0.0;
	g_touch_active = false;
	g_touch_on_chrome = false;
	g_touch_id = -1;
	g_touch_moved = false;
	g_pressed_idx = -1;
}

static void ensure_gifs_loaded(void) {
	if (!g_frecency_requested) {
		struct ztd_fav_gifs_snap *fs = rest_acquire_fav_gifs_snap();
		bool empty = (!fs || fs->count == 0);
		if (fs) rest_release_fav_gifs_snap(fs);
		if (empty) {
			g_frecency_requested = true;
			rest_fetch_frecency_settings_async();
		}
	}
	pthread_mutex_lock(&g_gif_lock);
	bool need_fetch = (g_gif_buf_n == 0 && !g_gif_loading);
	pthread_mutex_unlock(&g_gif_lock);
	if (need_fetch || g_search_query[0]) {
		start_gif_fetch(g_search_query);
	}
}

static void picker_switch_mode(enum picker_mode mode) {
	if (g_react_mode && mode != PICKER_MODE_EMOJI) return;
	if (g_mode == mode) return;
	g_mode = mode;
	g_sub_drag_dx = 0.0;
	g_sub_anim_x = 0.0;
	g_scroll.offset = 0.0;
	g_scroll.velocity = 0.0;
	g_scroll.flinging = false;
	g_scroll.squish = 0.0;
	g_scroll.squish_vel = 0.0;
	g_pressed_idx = -1;
	g_scroll_last_move_us = 0;
	g_picker_open_us = platform_now_us();
	g_first_frame_logged = false;
	g_picker_render_count = 0;
	picker_unpin_all();
	tile_fade_reset();
	wp81_tilt_release_all(g_picker_open_us);
	media_demote_all_except(NULL, 0);
	if (g_mode == PICKER_MODE_GIFS) ensure_gifs_loaded();
	rebuild_items();
	if (g_mode != PICKER_MODE_GIFS) {
		media_set_visible_anim_keys(NULL, 0);
		media_cancel_offscreen_jobs(NULL, 0);
	}
	ztd_frame_sync();
	zmc_present();
}

static void picker_switch_emoji_sub(enum picker_emoji_sub sub, double anim_from_dx) {
	if (g_emoji_sub == sub && !g_search_query[0]) {
		g_sub_anim_x = anim_from_dx;
		return;
	}
	g_emoji_sub = sub;
	g_search_query[0] = '\0';
	g_scroll.offset = 0.0;
	g_scroll.velocity = 0.0;
	g_scroll.flinging = false;
	g_scroll.squish = 0.0;
	g_scroll.squish_vel = 0.0;
	g_sub_drag_dx = 0.0;
	g_sub_anim_x = anim_from_dx;
	g_pressed_idx = -1;
	wp81_tilt_release_all(platform_now_us());
	rebuild_items();
	ztd_frame_sync();
	zmc_present();
}

static void open_common(enum picker_mode mode, bool react_mode,
	const char *ch_id, const char *msg_id, const char *reply_id) {
	g_open = true;
	g_react_mode = react_mode;
	g_mode = mode;
	g_emoji_sub = PICKER_EMOJI_RECENT;
	snprintf(g_target_ch, sizeof(g_target_ch), "%s", ch_id ? ch_id : "");
	snprintf(g_target_msg, sizeof(g_target_msg), "%s", msg_id ? msg_id : "");
	snprintf(g_reply_id, sizeof(g_reply_id), "%s", reply_id ? reply_id : "");
	g_search_query[0] = '\0';
	g_preedit[0] = '\0';
	g_preedit_c0 = 0;
	g_preedit_c1 = 0;
	g_search_typing = false;
	g_has_visible_anim = false;
	g_stickers_pending = false;
	g_frecency_requested = false;
	g_anim_was_paused = false;
	g_anim_frozen_ms = 0;
	g_scroll_last_move_us = 0;
	tile_fade_reset();
	g_last_step_us = platform_now_us();
	g_picker_open_us = g_last_step_us;
	g_first_frame_logged = false;
	g_picker_render_count = 0;
	picker_unpin_all();
	reset_scroll_state();
	wp81_tilt_release_all(g_last_step_us);
	if (g_mode == PICKER_MODE_GIFS) ensure_gifs_loaded();
	rebuild_items();
	wp81_jumplist_open(&g_jl, g_last_step_us);
	ztd_frame_sync();
	zmc_present();
}

void ui_picker_open_composer(void) {
	open_common(PICKER_MODE_EMOJI, false, g_app.active_channel_id, "", "");
}

void ui_picker_open_react(const char *ch_id, const char *msg_id) {
	open_common(PICKER_MODE_EMOJI, true, ch_id, msg_id, "");
}

void ui_picker_open_stickers(const char *ch_id, const char *reply_id) {
	open_common(PICKER_MODE_STICKERS, false, ch_id, "", reply_id);
}

void ui_picker_open_gifs(const char *ch_id, const char *reply_id) {
	open_common(PICKER_MODE_GIFS, false, ch_id, "", reply_id);
}

void ui_picker_close(void) {
	if (g_search_typing) {
		g_search_typing = false;
		ztd_set_keyboard(false, 0);
	}
	wp81_tilt_release_all(platform_now_us());
	g_pressed_idx = -1;
	g_touch_active = false;
	media_set_touch_active(false);
	g_scroll.flinging = false;
	g_scroll.dragging = false;
	picker_unpin_all();
	media_picker_set_scrolling(false);
	media_demote_all_except(NULL, 0);
	if (!g_open) return;
	if (!g_jl.closing) {
		wp81_jumplist_close(&g_jl, platform_now_us());
	}
	ztd_frame_sync();
	zmc_present();
}

bool ui_picker_is_open(void) {
	return g_open || wp81_jumplist_is_open_or_anim(&g_jl);
}

bool ui_picker_is_typing(void) {
	return ui_picker_is_open() && g_search_typing;
}

bool ui_picker_back(void) {
	if (!ui_picker_is_open()) return false;
	if (g_search_typing) {
		g_search_typing = false;
		ztd_set_keyboard(false, 0);
		zmc_present();
		return true;
	}
	ui_picker_close();
	return true;
}

void ui_picker_resized(void) {
	reset_scroll_state();
	if (ui_picker_is_open()) {
		struct picker_layout L;
		picker_compute_layout(ztd_usable_h(), &L);
		picker_update_max_scroll(&L);
		zmc_present();
	}
}

bool ui_picker_wants_frame(void) {
	if (!ui_picker_is_open()) return false;
	if (g_touch_active) return true;
	if (wp81_jumplist_active(&g_jl)) return true;
	if (g_scroll.flinging || fabs(g_scroll.squish) > 0.001) return true;
	if (fabs(g_sub_anim_x) > 0.5) return true;
	if (wp81_tilt_any_active()) return true;
	if (g_tile_fading) return true;
	if (g_has_visible_anim && !g_touch_active && !g_scroll.dragging && !g_scroll.flinging) return true;
	if ((g_mode == PICKER_MODE_GIFS || g_mode == PICKER_MODE_STICKERS ||
	     (g_mode == PICKER_MODE_EMOJI && g_emoji_sub != PICKER_EMOJI_STANDARD)) &&
	    g_scroll_last_move_us > 0) {
		uint64_t now_us = platform_now_us();
		if (now_us >= g_scroll_last_move_us && (now_us - g_scroll_last_move_us) < PICKER_SETTLE_WAKE_US) {
			return true;
		}
	}
	if (g_dock_anim && bottom_dock_active(g_dock_anim)) return true;
	if (g_mode == PICKER_MODE_STICKERS && g_stickers_pending) return true;
	if (g_mode == PICKER_MODE_GIFS) {
		pthread_mutex_lock(&g_gif_lock);
		bool busy = g_gif_loading || g_gif_dirty;
		pthread_mutex_unlock(&g_gif_lock);
		if (busy) return true;
	}
	return false;
}

void ui_picker_step_frame(void) {
	if (!ui_picker_is_open()) return;
	uint64_t now_us = platform_now_us();
	double dt_s = (g_last_step_us > 0 && now_us > g_last_step_us) ? (double)(now_us - g_last_step_us) / 1e6 : 0.016;
	if (dt_s < 0.001) dt_s = 0.001;
	if (dt_s > 0.05) dt_s = 0.05;
	g_last_step_us = now_us;

	wp81_jumplist_step(&g_jl, now_us);
	if (!wp81_jumplist_is_open_or_anim(&g_jl)) {
		g_open = false;
		g_react_mode = false;
		g_has_visible_anim = false;
		g_stickers_pending = false;
		g_touch_active = false;
		media_set_touch_active(false);
		picker_unpin_all();
		media_set_visible_anim_keys(NULL, 0);
		media_cancel_offscreen_jobs(NULL, 0);
		media_demote_all_except(NULL, 0);
		media_picker_set_scrolling(false);
		tile_fade_reset();
		items_free();
		reset_scroll_state();
		ztd_frame_sync();
		zmc_present();
		return;
	}

	if (g_mode == PICKER_MODE_GIFS) {
		bool rebuild = false;
		pthread_mutex_lock(&g_gif_lock);
		if (g_gif_dirty) {
			g_gif_dirty = false;
			rebuild = true;
		}
		pthread_mutex_unlock(&g_gif_lock);

		struct ztd_fav_gifs_snap *fs = rest_acquire_fav_gifs_snap();
		int fav_n = fs ? fs->count : -1;
		if (fs) rest_release_fav_gifs_snap(fs);
		if (fav_n != g_last_fav_count) rebuild = true;

		if (rebuild) rebuild_items();
	} else if (g_mode == PICKER_MODE_STICKERS && g_stickers_pending) {
		struct ztd_sticker_snap *snap = rest_acquire_stickers_snap(g_app.active_guild_id);
		if (snap) {
			rest_release_stickers_snap(snap);
			rebuild_items();
		}
	}

	scroll_state_step(&g_scroll, dt_s, (float)picker_dpi_scale());
	if (g_scroll.flinging) {
		/* Crisp WP8.1 list damping so picker settles swiftly without tail creep. */
		g_scroll.velocity *= exp(-1.15 * dt_s);
		if (fabs(g_scroll.velocity) < 12.0 * picker_dpi_scale()) {
			g_scroll.velocity = 0.0;
			g_scroll.flinging = false;
		}
	}
	bool scroll_moving = picker_item_is_scroll_moving();
	if (scroll_moving) g_scroll_last_move_us = now_us;
	bool settling = !scroll_moving && g_scroll_last_move_us > 0 &&
		now_us >= g_scroll_last_move_us && (now_us - g_scroll_last_move_us) < PICKER_SETTLE_US;
	media_picker_set_scrolling(scroll_moving || settling);
	if (!g_touch_active && fabs(g_sub_anim_x) > 0.01) {
		g_sub_anim_x *= exp(-14.0 * dt_s);
		if (fabs(g_sub_anim_x) <= 0.5) g_sub_anim_x = 0.0;
	}
	wp81_tilt_step(now_us);
}

static void picker_activate_item(int idx) {
	if (idx < 0 || idx >= g_n_items) return;
	const struct picker_item *it = &g_items[idx];
	const char *ch = active_channel_id();
	uint64_t cur_gid = snowflake_to_u64(g_app.active_guild_id);

	if (g_mode == PICKER_MODE_EMOJI) {
		if (picker_emoji_locked(it, cur_gid)) {
			ui_chat_set_toast("Enable Fake Nitro in Settings to use this emoji");
			ui_picker_close();
			return;
		}
		char key[128];
		if (it->id[0]) snprintf(key, sizeof(key), "%s:%s", it->display, it->id);
		else snprintf(key, sizeof(key), "%s", it->display);
		async_db_recent_emoji_bump(key, it->display, it->id, it->animated);
		if (g_react_mode) {
			rest_reaction_async(ch, g_target_msg, it->display, it->id, it->animated, false, true);
			ui_picker_close();
		} else {
			char ins[128];
			if (it->id[0]) snprintf(ins, sizeof(ins), "<%s:%s:%s> ", it->animated ? "a" : "", it->display, it->id);
			else snprintf(ins, sizeof(ins), "%s", it->display);
			ui_chat_insert_text(ins);
		}
	} else if (g_mode == PICKER_MODE_STICKERS) {
		uint64_t sgid = snowflake_to_u64(it->guild_id);
		if (fake_nitro_can_send_sticker_native(&g_app, cur_gid, sgid, it->format_type)) {
			rest_send_sticker_async(ch, it->id, g_reply_id);
		} else if (fake_nitro_is_active(&g_app) && g_app.fake_nitro.fake_stickers) {
			char url[512];
			fake_nitro_build_sticker_url(&g_app.fake_nitro, snowflake_to_u64(it->id),
				it->format_type, it->label, url, sizeof(url));
			rest_send_async(ch, url, g_reply_id);
		} else {
			ui_chat_set_toast("Enable Fake Nitro in Settings to send this sticker");
			ui_picker_close();
			return;
		}
		g_app.force_scroll_end = true;
		ui_picker_close();
	} else if (g_mode == PICKER_MODE_GIFS) {
		if (it->url[0]) {
			rest_send_async(ch, it->url, g_reply_id);
			g_app.force_scroll_end = true;
		}
		ui_picker_close();
	}
}

static void picker_visible_row_range(const struct picker_layout *L, int total_cells,
	int *out_r0, int *out_r1) {
	if (total_cells <= 0 || L->cols <= 0) {
		*out_r0 = 0;
		*out_r1 = -1;
		return;
	}
	double row_step = fmax(1.0, L->cell_h + L->gap);
	int max_row = (total_cells - 1) / L->cols;
	int r0 = (int)floor(g_scroll.offset / row_step);
	int r1 = (int)floor((g_scroll.offset + L->grid_h) / row_step);
	if (r0 < 0) r0 = 0;
	if (r1 > max_row) r1 = max_row;
	*out_r0 = r0;
	*out_r1 = r1;
}

static int picker_hit_item(const struct picker_layout *L, double x, double y, double *fx_out, double *fy_out) {
	if (g_n_items <= 0 || L->cols <= 0) return -1;
	double gx_off = (g_mode == PICKER_MODE_EMOJI) ? (g_sub_drag_dx + g_sub_anim_x) : 0.0;
	int vis_r0 = 0, vis_r1 = -1;
	picker_visible_row_range(L, g_n_items, &vis_r0, &vis_r1);
	if (vis_r1 < vis_r0) return -1;
	int first_i = vis_r0 * L->cols;
	int last_i = (vis_r1 + 1) * L->cols;
	if (last_i > g_n_items) last_i = g_n_items;
	for (int i = first_i; i < last_i; i++) {
		double rx, ry, rw, rh;
		picker_grid_cell_rect(L, i, g_scroll.offset, &rx, &ry, &rw, &rh);
		rx += gx_off;
		if (ry + rh < L->grid_y || ry > L->grid_y + L->grid_h) continue;
		if (x >= rx && x <= rx + rw && y >= ry && y <= ry + rh) {
			if (fx_out) *fx_out = rw > 0.0 ? (x - rx) / rw : 0.5;
			if (fy_out) *fy_out = rh > 0.0 ? (y - ry) / rh : 0.5;
			return i;
		}
	}
	return -1;
}

static int compute_jl_idx(const struct picker_layout *L, double rx, double ry, double rw, double rh) {
	double step_x = L->cell_w + L->gap;
	double step_y = L->cell_h + L->gap;
	int col = step_x > 0.0 ? (int)floor((rx + rw * 0.5 - L->grid_x) / step_x) : 0;
	int row = step_y > 0.0 ? (int)floor((ry + rh * 0.5 - L->grid_y) / step_y) : 0;
	if (col < 0) col = 0;
	if (col >= PICKER_COLS_EMOJI) col = PICKER_COLS_EMOJI - 1;
	if (row < 0) row = 0;
	if (row >= PICKER_VIS_ROWS_EMOJI) row = PICKER_VIS_ROWS_EMOJI - 1;
	return row * PICKER_COLS_EMOJI + col;
}

static float drawer_chrome_alpha(uint64_t now_us) {
	if (!wp81_jumplist_active(&g_jl)) return g_jl.open ? 1.0f : 0.0f;
	double elapsed = now_us >= g_jl.start_us ? (double)(now_us - g_jl.start_us) / 1000.0 : 0.0;
	if (!g_jl.closing) {
		double t = elapsed / (WP81_JUMPLIST_IN_MS * 0.55);
		return (float)wp81_quintic_out(t);
	}
	double t = elapsed / WP81_JUMPLIST_OUT_MS;
	return (float)fmax(0.0, 1.0 - wp81_quartic_in(t));
}

static void draw_tile_bg_3d(double rx, double ry, double rw, double rh,
	float rx_deg, float tz, float vw, float vh, uint32_t color, float alpha) {
	struct wp81_quad3d q;
	wp81_project_quad((float)rx, (float)ry, (float)rw, (float)rh,
		(float)(rx + rw * 0.5), (float)(ry + rh * 0.5),
		rx_deg, 0.0f, tz, 1.0f, 1.0f, vw, vh, &q);
	float xy[8] = { q.x[0], q.y[0], q.x[1], q.y[1], q.x[2], q.y[2], q.x[3], q.y[3] };
	gpu_batch_push_quad_3d(0, false, false, xy, 0.0, 0.0, 0.0, 0.0, color, alpha);
}

static void draw_sprite_3d(gpu_tex_t tex, double u0, double v0, double u1, double v1,
	double dx, double dy, double dw, double dh,
	double ox, double oy, float rx_deg, float tz, float vw, float vh, float alpha) {
	struct wp81_quad3d q;
	wp81_project_quad((float)dx, (float)dy, (float)dw, (float)dh,
		(float)ox, (float)oy,
		rx_deg, 0.0f, tz, 1.0f, 1.0f, vw, vh, &q);
	float xy[8] = { q.x[0], q.y[0], q.x[1], q.y[1], q.x[2], q.y[2], q.x[3], q.y[3] };
	gpu_batch_push_quad_3d(tex, false, false, xy, u0, v0, u1, v1, 0xFFFFFFu, alpha);
}

static void draw_top_subtabs(const struct picker_layout *L, uint32_t fg, uint32_t acc, uint32_t muted, float alpha) {
	if (g_mode == PICKER_MODE_EMOJI) {
		static const char *const names[3] = { "recent", "standard", "server" };
		double seg_w = L->grid_w / 3.0;
		double drag_norm = L->grid_w > 1.0 ? -((g_sub_drag_dx + g_sub_anim_x) / L->grid_w) : 0.0;
		double active_pos = (double)g_emoji_sub + drag_norm;
		if (active_pos < 0.0) active_pos = 0.0;
		if (active_pos > 2.0) active_pos = 2.0;

		for (int i = 0; i < 3; i++) {
			bool act = ((int)g_emoji_sub == i && !g_search_query[0]);
			double cx = L->grid_x + ((double)i + 0.5) * seg_w;
			gpu_text_draw_str_centred(names[i], act ? ZTD_FONT_SEMIBOLD : ZTD_FONT_REGULAR,
				12.0, cx, L->subtab_y + 5.0, act ? acc : muted, alpha);
		}
		if (!g_search_query[0]) {
			double ind_w = fmin(58.0, seg_w * 0.6);
			double ind_cx = L->grid_x + (active_pos + 0.5) * seg_w;
			gpu_batch_rect(ind_cx - ind_w * 0.5, L->subtab_y + PICKER_SUBTAB_H - 2.0, ind_w, 2.0, acc, alpha);
		}
	} else if (g_mode == PICKER_MODE_STICKERS) {
		gpu_text_draw_str("stickers", ZTD_FONT_SEMIBOLD, 12.0, L->grid_x, L->subtab_y + 5.0, L->grid_w, true, acc, alpha);
	} else {
		const char *lbl = g_search_query[0] ? "gifs search" : (g_gif_loading ? "gifs loading..." : "favorites & trending gifs");
		gpu_text_draw_str(lbl, ZTD_FONT_SEMIBOLD, 12.0, L->grid_x, L->subtab_y + 5.0, L->grid_w, true, fg, alpha * 0.9f);
	}
}

static void draw_control_strip(const struct picker_layout *L, uint32_t fg, uint32_t acc, float alpha, uint64_t now_us) {
	(void)fg;
	(void)acc;
	const struct ui_bar_metrics *bm = &L->bm;
	bool anim = (g_dock_anim && bottom_dock_active(g_dock_anim));
	double shell_dy = 0.0;
	float shell_a = alpha;
	if (anim) {
		double sdy = 0.0;
		float sa = 1.0f;
		bottom_dock_shell_eval(g_dock_anim, bm->bar_h, now_us, &sdy, &sa);
		shell_dy = sdy;
		shell_a = alpha * sa;
	}

	/* Unified bottom bar shell & 1dp hairline divider with zero dead gap underneath. */
	gpu_batch_rect(0.0, bm->bar_top + shell_dy, bm->bar_w, bm->bar_h, bm->bar_bg, shell_a);
	gpu_batch_rect(0.0, bm->bar_top + shell_dy, bm->bar_w, bm->divider_h, bm->divider_rgb, shell_a);

	gpu_batch_scissor_push(0.0, bm->bar_top, bm->bar_w, bm->bar_h);

	double in_dy = shell_dy;
	float in_a = shell_a;
	if (anim) {
		double idy = 0.0;
		float ia = 1.0f;
		bottom_dock_item_eval(g_dock_anim, 0, 4, bm->bar_h, now_us, &idy, &ia);
		in_dy += idy;
		in_a *= ia;
	}

	double iy = bm->input_y + in_dy;
	uint32_t search_bd = g_search_typing ? bm->input_focus_border : bm->input_border;
	gpu_batch_rect(L->search_x, iy, L->search_w, bm->input_h, bm->input_bg, in_a);
	gpu_batch_sdf_rect(L->search_x, iy, L->search_w, bm->input_h, 0.0, g_search_typing ? 2.0 : 1.0, search_bd, in_a);

	double search_cy = iy + bm->input_h * 0.5;
	if (wp81_icons_ready()) {
		wp81_icon_draw(ICON_SEARCH, L->search_x + 14.0, search_cy, 13.5, wp81_rgba(bm->placeholder_fg, in_a));
	}
	double text_x = L->search_x + (wp81_icons_ready() ? 28.0 : 10.0);
	double text_y = iy + (bm->input_h - 16.0) * 0.5;
	double text_max_w = fmax(24.0, (L->search_x + L->search_w) - text_x - (g_search_query[0] ? 28.0 : 10.0));

	if (g_search_query[0] || g_preedit[0]) {
		double cur_x = text_x;
		if (g_search_query[0]) {
			gpu_text_draw_str(g_search_query, ZTD_FONT_REGULAR, 13.0, cur_x, text_y,
				text_max_w, true, bm->input_fg, in_a);
			cur_x += gpu_text_measure_width(g_search_query, ZTD_FONT_REGULAR, 13.0);
		}
		if (g_preedit[0] && cur_x < text_x + text_max_w) {
			double rem_w = text_x + text_max_w - cur_x;
			double pw = fmin(rem_w, gpu_text_measure_width(g_preedit, ZTD_FONT_REGULAR, 13.0));
			gpu_text_draw_str(g_preedit, ZTD_FONT_REGULAR, 13.0, cur_x, text_y,
				rem_w, true, bm->input_fg, in_a);
			/* Subtle underline under live IME preedit */
			gpu_batch_rect(cur_x, text_y + 16.0, pw, 1.0, bm->input_focus_border, in_a * 0.85f);
			if (g_search_typing) {
				int ci = g_preedit_c1;
				int plen = (int)strlen(g_preedit);
				if (ci < 0) ci = 0;
				if (ci > plen) ci = plen;
				char prefix[128];
				memcpy(prefix, g_preedit, (size_t)ci);
				prefix[ci] = '\0';
				double cx = cur_x + fmin(rem_w, gpu_text_measure_width(prefix, ZTD_FONT_REGULAR, 13.0));
				gpu_batch_rect(cx, text_y, 1.5, 16.0, bm->input_focus_border, in_a);
			}
		} else if (g_search_typing && cur_x < text_x + text_max_w) {
			gpu_batch_rect(cur_x + 1.0, text_y, 1.5, 16.0, bm->input_focus_border, in_a);
		}
		if (g_search_query[0]) {
			if (wp81_icons_ready()) {
				wp81_icon_draw(ICON_CLOSE, L->search_x + L->search_w - 14.0, search_cy,
					12.0, wp81_rgba(bm->placeholder_fg, in_a));
			} else {
				gpu_text_draw_str_centred("x", ZTD_FONT_SEMIBOLD, 13.0,
					L->search_x + L->search_w - 14.0, text_y, bm->placeholder_fg, in_a);
			}
		}
	} else {
		gpu_text_draw_str("search emoji / stickers / gifs...", ZTD_FONT_REGULAR, 12.0,
			text_x, text_y + 1.0, text_max_w, true, bm->placeholder_fg, in_a);
		if (g_search_typing) {
			gpu_batch_rect(text_x, text_y, 1.5, 16.0, bm->input_focus_border, in_a);
		}
	}

	static const enum Wp81IconId mode_icons[3] = { ICON_EMOJI, ICON_STICKER, ICON_GIF };
	static const char *const glyph[3] = { "E", "S", "G" };
	for (int i = 0; i < 3; i++) {
		double bdy = shell_dy;
		float ba = shell_a;
		if (anim) {
			double idy = 0.0;
			float ia = 1.0f;
			bottom_dock_item_eval(g_dock_anim, 1 + i, 4, bm->bar_h, now_us, &idy, &ia);
			bdy += idy;
			ba *= ia;
		}
		double bx = L->tab_x0 + (double)i * (bm->btn_size + bm->gap);
		double by = bm->input_y + bdy;
		bool active = ((int)g_mode == i);
		bool disabled = (g_react_mode && i != 0);
		if (disabled) ba *= 0.35f;
		/* Borderless flat Metro square tiles */
		gpu_batch_rect(bx, by, bm->btn_size, bm->btn_size, active ? bm->btn_active_bg : bm->btn_bg, ba);
		uint32_t ic_rgb = active ? bm->btn_active_fg : bm->btn_fg;
		if (wp81_icons_ready()) {
			wp81_icon_draw(mode_icons[i], bx + bm->btn_size * 0.5, by + bm->btn_size * 0.5,
				fmin(bm->btn_size * 0.56, 22.0), wp81_rgba(ic_rgb, ba));
		} else {
			gpu_text_draw_str_centred(glyph[i], ZTD_FONT_SEMIBOLD, 15.0,
				bx + bm->btn_size * 0.5, by + (bm->btn_size - 18.0) * 0.5,
				ic_rgb, ba);
		}
	}

	gpu_batch_scissor_pop();
}

void ui_picker_render(double usable_h) {
	if (!ui_picker_is_open()) return;

	struct picker_layout L;
	picker_compute_layout(usable_h, &L);
	picker_update_max_scroll(&L);

	double vh = zmc.height > 0 ? (double)zmc.height : usable_h;
	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t bg = light ? 0xF5F5F5u : 0x101010u;
	uint32_t div_col = light ? 0xCFCFCFu : 0x333333u;
	uint32_t tile_bg = light ? 0xE6E6E6u : 0x1A1A1Au;
	uint32_t fg = zmc_fg_color();
	uint32_t muted = light ? 0x666666u : 0xA8A8A8u;
	uint32_t acc = zmc.accent & 0xFFFFFFu;

	uint64_t now_us = platform_now_us();
	uint64_t cur_gid = snowflake_to_u64(g_app.active_guild_id);

	/* Pause animation promotion while touching/dragging/flinging or within 220ms settle window. */
	bool scroll_moving = picker_item_is_scroll_moving();
	if (scroll_moving) g_scroll_last_move_us = now_us;
	bool settled = !g_touch_active && !g_scroll.dragging && fabs(g_scroll.velocity) <= 20.0 &&
		(g_scroll_last_move_us == 0 ||
		 (now_us >= g_scroll_last_move_us && (now_us - g_scroll_last_move_us) >= PICKER_SETTLE_US));
	media_picker_set_scrolling(!settled);
	if (scroll_moving) {
		if (!g_anim_was_paused) {
			g_anim_frozen_ms = now_us / 1000ULL;
			g_anim_was_paused = true;
		}
	} else {
		g_anim_was_paused = false;
	}

	bool jl_anim = wp81_jumplist_active(&g_jl);
	float chrome_a = drawer_chrome_alpha(now_us);

	gpu_batch_rect(0.0, L.drawer_top, L.w, L.drawer_h, bg, chrome_a);
	gpu_batch_rect(0.0, L.drawer_top, L.w, 1.0, div_col, chrome_a);

	draw_top_subtabs(&L, fg, acc, muted, chrome_a);

	gpu_batch_scissor_push(L.grid_x, L.grid_y, L.grid_w, L.grid_h);
	bool do_squish = (!jl_anim && fabs(g_scroll.squish) > 0.002);
	if (do_squish) {
		double s = L.bottom_anchored ? -g_scroll.squish : g_scroll.squish;
		gpu_batch_push_squish(L.grid_y, L.grid_y + L.grid_h, s);
	}

	g_has_visible_anim = false;
	g_tile_fading = false;
	char vis_key_buf[PICKER_MAX_VIS_ANIMS][544];
	const char *vis_keys[PICKER_MAX_VIS_ANIMS];
	int n_vis_keys = 0;

	double gx_off = (g_mode == PICKER_MODE_EMOJI) ? (g_sub_drag_dx + g_sub_anim_x) : 0.0;
	double clip_top = L.grid_y;
	double clip_bot = L.grid_y + L.grid_h;

	/* Compute strict O(visible_cells) row range + 1 prefetch row prioritized by distance from center. */
	int draw_count = g_n_items;
	if (L.bottom_anchored) {
		int min_cells = PICKER_COLS_EMOJI * PICKER_VIS_ROWS_EMOJI;
		int padded = ((g_n_items + PICKER_COLS_EMOJI - 1) / PICKER_COLS_EMOJI) * PICKER_COLS_EMOJI;
		draw_count = padded > min_cells ? padded : min_cells;
	}

	int vis_r0 = 0, vis_r1 = -1;
	picker_visible_row_range(&L, draw_count, &vis_r0, &vis_r1);
	int center_row = (vis_r0 + vis_r1) / 2;
	int first_i = 0, last_i = 0;
	if (draw_count > 0 && L.cols > 0 && vis_r1 >= vis_r0) {
		int max_row = (draw_count - 1) / L.cols;
		int iter_r0 = vis_r0 > 0 ? vis_r0 - 1 : 0;
		int iter_r1 = vis_r1 < max_row ? vis_r1 + 1 : max_row;
		first_i = iter_r0 * L.cols;
		last_i = (iter_r1 + 1) * L.cols;
		if (last_i > draw_count) last_i = draw_count;
	}

	if (g_n_items == 0 && !L.bottom_anchored) {
		const char *empty_msg = "nothing here yet";
		if (g_mode == PICKER_MODE_STICKERS) empty_msg = g_stickers_pending ? "loading stickers..." : "no stickers found";
		else if (g_mode == PICKER_MODE_GIFS) empty_msg = g_gif_loading ? "loading gifs..." : "no gifs found";
		else if (g_search_query[0]) empty_msg = "no matching emoji";
		gpu_text_draw_str_centred(empty_msg, ZTD_FONT_REGULAR, 13.0,
			L.grid_x + L.grid_w * 0.5, L.grid_y + L.grid_h * 0.5 - 8.0, muted, chrome_a);
	}

	/* Stage-2 animation promotion: pick up to 4 centered visible animated items once settled. */
	struct {
		char anim_url[512];
		MediaKind kind;
		int max_px;
		int dist_row;
		double dist_x;
	} prom_cands[PICKER_MAX_PROMOTED];
	const char *prom_urls[PICKER_MAX_PROMOTED];
	int n_prom = 0;

	if (settled && L.cols > 0) {
		double center_x = L.grid_x + L.grid_w * 0.5;
		for (int i = first_i; i < last_i && i < g_n_items; i++) {
			double rx, ry, rw, rh;
			picker_grid_cell_rect(&L, i, g_scroll.offset, &rx, &ry, &rw, &rh);
			rx += gx_off;
			if (!(ry + rh > clip_top && ry < clip_bot)) continue;

			char purl[512], aurl[512];
			MediaKind mk;
			int max_px;
			bool is_anim = false;
			picker_item_media_urls(&g_items[i], purl, sizeof(purl), aurl, sizeof(aurl), &mk, &max_px, &is_anim);
			if (!is_anim || !aurl[0]) continue;

			bool dup = false;
			for (int k = 0; k < n_prom; k++) {
				if (strcmp(prom_cands[k].anim_url, aurl) == 0) { dup = true; break; }
			}
			if (dup) continue;

			int dist_row = abs((i / L.cols) - center_row);
			double dist_x = fabs((rx + rw * 0.5) - center_x);
			int ins = n_prom;
			for (int k = 0; k < n_prom; k++) {
				if (dist_row < prom_cands[k].dist_row ||
				    (dist_row == prom_cands[k].dist_row && dist_x < prom_cands[k].dist_x)) {
					ins = k;
					break;
				}
			}
			if (ins >= PICKER_MAX_PROMOTED) continue;
			if (n_prom < PICKER_MAX_PROMOTED) n_prom++;
			for (int k = n_prom - 1; k > ins; k--) prom_cands[k] = prom_cands[k - 1];
			snprintf(prom_cands[ins].anim_url, sizeof(prom_cands[ins].anim_url), "%s", aurl);
			prom_cands[ins].kind = mk;
			prom_cands[ins].max_px = max_px;
			prom_cands[ins].dist_row = dist_row;
			prom_cands[ins].dist_x = dist_x;
		}
		for (int k = 0; k < n_prom; k++) {
			media_promote_animated(prom_cands[k].anim_url, prom_cands[k].kind, prom_cands[k].max_px);
			prom_urls[k] = prom_cands[k].anim_url;
		}
		media_demote_all_except(n_prom > 0 ? prom_urls : NULL, n_prom);
		if (n_prom > 0) g_has_visible_anim = true;
	} else {
		media_demote_all_except(NULL, 0);
	}

	bool painted_any_tex = false;
	gpu_tex_t new_pinned[PICKER_MAX_PINNED];
	int n_new_pinned = 0;

	for (int i = first_i; i < last_i; i++) {
		double rx, ry, rw, rh;
		picker_grid_cell_rect(&L, i, g_scroll.offset, &rx, &ry, &rw, &rh);
		rx += gx_off;

		int item_row = L.cols > 0 ? (i / L.cols) : 0;
		bool in_vis = (ry + rh > clip_top && ry < clip_bot);
		bool in_prefetch = (!in_vis && item_row >= vis_r0 - 1 && item_row <= vis_r1 + 1);
		if (!in_vis && !in_prefetch) continue;

		int prio = abs(item_row - center_row);

		/* Prefetch Stage-1 posters for offscreen row +/- 1 without drawing. */
		if (in_prefetch && i < g_n_items) {
			const struct picker_item *pit = &g_items[i];
			char purl[512], aurl[512];
			MediaKind mk;
			int max_px;
			bool is_anim = false;
			picker_item_media_urls(pit, purl, sizeof(purl), aurl, sizeof(aurl), &mk, &max_px, &is_anim);
			if (purl[0] || aurl[0]) {
				const char *fb = aurl[0] ? aurl : purl;
				media_request_poster(purl, fb, mk, max_px, prio);
				picker_push_vis_key(vis_key_buf, vis_keys, &n_vis_keys, purl);
				if (aurl[0] && strcmp(aurl, purl) != 0) {
					picker_push_vis_key(vis_key_buf, vis_keys, &n_vis_keys, aurl);
				}
			}
			continue;
		}
		if (!in_vis) continue;

		float rx_deg = 0.0f, cell_a = 1.0f, tz = 0.0f;
		if (jl_anim) {
			int jl_idx = compute_jl_idx(&L, rx, ry, rw, rh);
			wp81_jumplist_cell_eval_grid(&g_jl, jl_idx, PICKER_COLS_EMOJI, PICKER_VIS_ROWS_EMOJI,
				now_us, &rx_deg, &cell_a, &tz);
			if (cell_a <= 0.004f) continue;
		}

		/* Unoccupied slots in Recent render as clean dark blank Metro tiles (non-interactive). */
		if (i >= g_n_items) {
			if (jl_anim) {
				draw_tile_bg_3d(rx, ry, rw, rh, rx_deg, tz, (float)L.w, (float)vh, tile_bg, cell_a);
			} else {
				gpu_batch_rect(rx, ry, rw, rh, tile_bg, 1.0f);
			}
			continue;
		}

		const struct picker_item *it = &g_items[i];
		float tilt_p = 0.0f, tilt_fx = 0.5f, tilt_fy = 0.5f;
		bool use_tilt = (!jl_anim && wp81_tilt_query(PICKER_TILT_NS_TAG | (uint64_t)(uint32_t)i, &tilt_p, &tilt_fx, &tilt_fy) && tilt_p > 0.005f);

		if (jl_anim) {
			draw_tile_bg_3d(rx, ry, rw, rh, rx_deg, tz, (float)L.w, (float)vh, tile_bg, cell_a);
		} else {
			if (use_tilt) gpu_batch_push_tilt(rx, ry, rw, rh, tilt_p, tilt_fx, tilt_fy);
			gpu_batch_rect(rx, ry, rw, rh, tile_bg, 1.0f);
		}

		if (g_mode == PICKER_MODE_EMOJI && !it->id[0]) {
			double esz = rw * 0.64;
			if (jl_anim) {
				gpu_batch_push_swivel(ry, rh, rx_deg);
				gpu_batch_push_alpha(cell_a);
			}
			gpu_text_draw_emoji(it->display, rx + rw * 0.5, ry + rh * 0.5, esz, 1.0f);
			if (jl_anim) {
				gpu_batch_pop_alpha();
				gpu_batch_pop_transform();
			}
		} else {
			char purl[512], aurl[512];
			MediaKind mk;
			int max_px;
			bool is_anim = false;
			picker_item_media_urls(it, purl, sizeof(purl), aurl, sizeof(aurl), &mk, &max_px, &is_anim);

			float lock_a = 1.0f;
			if (g_mode == PICKER_MODE_EMOJI && picker_emoji_locked(it, cur_gid)) lock_a = 0.35f;
			else if (g_mode == PICKER_MODE_STICKERS && picker_sticker_locked(it, cur_gid)) lock_a = 0.35f;

			if (purl[0] || aurl[0]) {
				const char *fb = aurl[0] ? aurl : purl;
				MediaHandle mh = media_request_poster(purl, fb, mk, max_px, prio);
				MediaHandle draw_h = mh;

				if (settled && is_anim && aurl[0]) {
					for (int k = 0; k < n_prom; k++) {
						if (strcmp(prom_urls[k], aurl) == 0) {
							MediaHandle anim_h;
							memset(&anim_h, 0, sizeof(anim_h));
							if (media_get_animated_handle(aurl, &anim_h) && anim_h.tex_id) {
								draw_h = anim_h;
							}
							break;
						}
					}
				}

				if (draw_h.tex_id) {
					painted_any_tex = true;
					picker_pin_push(new_pinned, &n_new_pinned, draw_h.tex_id);
					if (mh.tex_id && mh.tex_id != draw_h.tex_id) {
						picker_pin_push(new_pinned, &n_new_pinned, mh.tex_id);
					}
					const char *fkey = purl[0] ? purl : fb;
					float fa = tile_fade_alpha(fkey, now_us);
					float alpha = fa * lock_a;
					double qx, qy, qw, qh;
					if (g_mode == PICKER_MODE_EMOJI) {
						double pad = fmax(4.0, rw * 0.12);
						qw = rw - pad * 2.0;
						qh = qw;
						qx = rx + pad;
						qy = ry + pad;
					} else {
						double pad = (g_mode == PICKER_MODE_STICKERS) ? 4.0 : 2.0;
						double dw = rw - pad * 2.0;
						double dh = rh - pad * 2.0;
						double tw = draw_h.tex_w > 0 ? (double)draw_h.tex_w : dw;
						double th = draw_h.tex_h > 0 ? (double)draw_h.tex_h : dh;
						double sc = fmin(dw / fmax(1.0, tw), dh / fmax(1.0, th));
						qw = tw * sc;
						qh = th * sc;
						qx = rx + pad + (dw - qw) * 0.5;
						qy = ry + pad + (dh - qh) * 0.5;
					}
					if (jl_anim) {
						draw_sprite_3d(draw_h.tex_id, 0.0, 0.0, 1.0, 1.0,
							qx, qy, qw, qh, rx + rw * 0.5, ry + rh * 0.5, rx_deg, tz, (float)L.w, (float)vh, cell_a * alpha);
					} else {
						gpu_batch_quad(draw_h.tex_id, 0.0, 0.0, 1.0, 1.0, qx, qy, qw, qh, alpha);
					}
					if (g_mode == PICKER_MODE_GIFS && it->is_fav) {
						if (jl_anim) {
							gpu_batch_push_swivel(ry, rh, rx_deg);
							gpu_batch_push_alpha(cell_a * alpha);
						}
						gpu_batch_rect(rx + rw - 10.0, ry + 4.0, 6.0, 6.0, acc, jl_anim ? 1.0f : alpha);
						if (jl_anim) {
							gpu_batch_pop_alpha();
							gpu_batch_pop_transform();
						}
					}
				}
				/* When tex_id == 0, leave clean dark blank Metro tile (no fallback text). */

				picker_push_vis_key(vis_key_buf, vis_keys, &n_vis_keys, purl);
				if (aurl[0] && strcmp(aurl, purl) != 0) {
					picker_push_vis_key(vis_key_buf, vis_keys, &n_vis_keys, aurl);
				}
			}
		}

		if (use_tilt) gpu_batch_pop_transform();
	}

	picker_pin_commit(new_pinned, n_new_pinned);

	if (painted_any_tex && picker_diag_enabled() && !g_first_frame_logged) {
		const char *mname = (g_mode == PICKER_MODE_EMOJI) ? "emoji"
			: (g_mode == PICKER_MODE_STICKERS) ? "stickers" : "gifs";
		uint64_t dt_us = now_us >= g_picker_open_us ? (now_us - g_picker_open_us) : 0;
		fprintf(stderr, "[ZTD_PICKER_DIAG] mode=%s first_frame_ms=%.2f items=%d cached=%d\n",
			mname, (double)dt_us / 1000.0, g_n_items, (g_picker_render_count == 0) ? 1 : 0);
		g_first_frame_logged = true;
	}
	g_picker_render_count++;

	if (do_squish) gpu_batch_pop_transform();
	gpu_batch_scissor_pop();

	media_cancel_offscreen_jobs(n_vis_keys > 0 ? vis_keys : NULL, n_vis_keys);
	media_set_visible_anim_keys(n_prom > 0 ? prom_urls : NULL, n_prom);

	draw_control_strip(&L, fg, acc, chrome_a, now_us);
}

static bool handle_chrome_tap(const struct picker_layout *L, double x, double y) {
	if (y >= L->bm.bar_top) {
		if (g_dock_anim && bottom_dock_touch_locked(g_dock_anim)) return true;
		for (int i = 0; i < 3; i++) {
			double bx = L->tab_x0 + (double)i * (L->bm.btn_size + L->bm.gap);
			if (x >= bx && x <= bx + L->bm.btn_size) {
				picker_switch_mode((enum picker_mode)i);
				return true;
			}
		}
		if (x >= L->search_x && x <= L->search_x + L->search_w) {
			if (g_search_query[0] && x >= L->search_x + L->search_w - 28.0) {
				g_search_query[0] = '\0';
				g_preedit[0] = '\0';
				g_preedit_c0 = 0;
				g_preedit_c1 = 0;
				rebuild_items();
				if (g_mode == PICKER_MODE_GIFS) start_gif_fetch("");
				zmc_present();
				return true;
			}
			g_search_typing = true;
			ztd_set_keyboard(true, (int)(L->drawer_top + L->drawer_h));
			zmc_present();
			return true;
		}
		return true;
	}
	if (g_mode == PICKER_MODE_EMOJI && y >= L->subtab_y && y < L->grid_y) {
		double seg_w = L->grid_w / 3.0;
		int idx = (int)floor((x - L->grid_x) / seg_w);
		if (idx < 0) idx = 0;
		if (idx > 2) idx = 2;
		double dir = ((int)g_emoji_sub < idx) ? L->grid_w * 0.35 : ((int)g_emoji_sub > idx ? -L->grid_w * 0.35 : 0.0);
		picker_switch_emoji_sub((enum picker_emoji_sub)idx, dir);
		return true;
	}
	return false;
}

bool ui_picker_touch(int phase, int id, double x, double y, uint32_t time, double usable_h) {
	if (!ui_picker_is_open()) return false;
	struct picker_layout L;
	picker_compute_layout(usable_h, &L);
	picker_update_max_scroll(&L);

	uint64_t now_us = platform_now_us();
	int64_t now_ns = input_mono_ns();
	float dpi = (float)picker_dpi_scale();

	if (phase == 0) {
		if (g_jl.closing) return true;
		if (y < L.drawer_top) {
			ui_picker_close();
			return true;
		}
		if (y >= L.bm.bar_top && g_dock_anim && bottom_dock_touch_locked(g_dock_anim)) {
			return true;
		}
		g_touch_active = true;
		media_set_touch_active(true);
		g_touch_id = id;
		g_touch_down_x = x;
		g_touch_down_y = y;
		g_touch_moved = false;
		g_touch_on_chrome = (y >= L.bm.bar_top || y < L.grid_y);
		g_down_scroll = g_scroll.offset;
		g_sub_drag_dx = 0.0;
		g_sub_anim_x = 0.0;

		if (!g_touch_on_chrome) {
			input_resampler_push_down(&g_resampler, id, (float)x, (float)y, now_ns);
			scroll_state_down(&g_scroll, id, (float)x, (float)y, dpi);
			double fx = 0.5, fy = 0.5;
			int hit = picker_hit_item(&L, x, y, &fx, &fy);
			g_pressed_idx = hit;
			if (hit >= 0) {
				double rx, ry, rw, rh;
				picker_grid_cell_rect(&L, hit, g_scroll.offset, &rx, &ry, &rw, &rh);
				wp81_tilt_begin(PICKER_TILT_NS_TAG | (uint64_t)(uint32_t)hit,
					(float)rx, (float)ry, (float)rw, (float)rh, (float)fx, (float)fy, now_us);
				ztd_frame_sync();
			}
		}
		return true;
	}

	if (!g_touch_active || id != g_touch_id) return true;

	if (phase == 1) {
		if (g_touch_on_chrome) {
			if (fabs(x - g_touch_down_x) > 10.0 || fabs(y - g_touch_down_y) > 10.0) g_touch_moved = true;
			return true;
		}
		input_resampler_push_move(&g_resampler, id, (float)x, (float)y, now_ns);
		float rx = 0.0f, ry = 0.0f, dx = 0.0f, dy = 0.0f;
		input_resample_at(&g_resampler, now_ns, &rx, &ry, &dx, &dy, dpi);
		enum scroll_axis ax = scroll_state_move(&g_scroll, dx, dy, (float)x, (float)y, dpi, g_mode == PICKER_MODE_EMOJI);

		if (ax != SCROLL_AXIS_NONE) {
			g_touch_moved = true;
			if (g_pressed_idx >= 0) {
				wp81_tilt_release(PICKER_TILT_NS_TAG | (uint64_t)(uint32_t)g_pressed_idx, now_us);
				g_pressed_idx = -1;
			}
		}
		if (ax == SCROLL_AXIS_HORIZ && g_mode == PICKER_MODE_EMOJI) {
			g_sub_drag_dx = x - g_touch_down_x;
			if (g_emoji_sub == PICKER_EMOJI_RECENT && g_sub_drag_dx > 0.0) g_sub_drag_dx *= 0.28;
			if (g_emoji_sub == PICKER_EMOJI_SERVER && g_sub_drag_dx < 0.0) g_sub_drag_dx *= 0.28;
		} else if (ax == SCROLL_AXIS_VERT) {
			g_scroll_last_move_us = now_us;
			media_picker_set_scrolling(true);
			double delta = L.bottom_anchored ? (y - g_touch_down_y) : -(y - g_touch_down_y);
			double target = g_down_scroll + delta;
			if (target < 0.0) {
				g_scroll.squish = fmax(-1.0, target / 140.0);
				g_scroll.offset = 0.0;
			} else if (target > g_scroll.max_offset) {
				g_scroll.squish = fmin(1.0, (target - g_scroll.max_offset) / 140.0);
				g_scroll.offset = g_scroll.max_offset;
			} else {
				g_scroll.squish = 0.0;
				g_scroll.offset = target;
			}
		}
		return true;
	}

	if (phase == 2) {
		g_touch_active = false;
		media_set_touch_active(false);
		g_touch_id = -1;
		if (g_pressed_idx >= 0) {
			wp81_tilt_release(PICKER_TILT_NS_TAG | (uint64_t)(uint32_t)g_pressed_idx, now_us);
			g_pressed_idx = -1;
		}
		if (g_touch_on_chrome) {
			if (!g_touch_moved) handle_chrome_tap(&L, g_touch_down_x, g_touch_down_y);
			return true;
		}
		input_resampler_push_up(&g_resampler, id, now_ns);
		enum scroll_axis ax = g_scroll.axis;
		if (ax == SCROLL_AXIS_HORIZ && g_mode == PICKER_MODE_EMOJI) {
			float vx = input_resampler_release_velocity(&g_resampler, false, dpi);
			bool go_next = (g_sub_drag_dx < -L.grid_w * PICKER_SWIPE_COMMIT_FRAC) || (vx < -PICKER_SWIPE_VEL_DP * dpi);
			bool go_prev = (g_sub_drag_dx > L.grid_w * PICKER_SWIPE_COMMIT_FRAC) || (vx > PICKER_SWIPE_VEL_DP * dpi);
			scroll_state_cancel(&g_scroll);
			if (go_next && g_emoji_sub < PICKER_EMOJI_SERVER) {
				picker_switch_emoji_sub((enum picker_emoji_sub)((int)g_emoji_sub + 1), g_sub_drag_dx + L.grid_w * 0.45);
			} else if (go_prev && g_emoji_sub > PICKER_EMOJI_RECENT) {
				picker_switch_emoji_sub((enum picker_emoji_sub)((int)g_emoji_sub - 1), g_sub_drag_dx - L.grid_w * 0.45);
			} else {
				g_sub_anim_x = g_sub_drag_dx;
				g_sub_drag_dx = 0.0;
			}
			ztd_frame_sync();
			zmc_present();
			return true;
		}
		if (ax == SCROLL_AXIS_VERT) {
			float vy = input_resampler_release_velocity(&g_resampler, true, dpi);
			float off_vel = (L.bottom_anchored ? vy : -vy) * 1.12f;
			scroll_state_up(&g_scroll, off_vel, now_ns, dpi);
			g_scroll_last_move_us = now_us;
			media_picker_set_scrolling(true);
			ztd_frame_sync();
			zmc_present();
			return true;
		}
		scroll_state_cancel(&g_scroll);
		if (!g_touch_moved) {
			int hit = picker_hit_item(&L, g_touch_down_x, g_touch_down_y, NULL, NULL);
			if (hit >= 0) picker_activate_item(hit);
		}
		zmc_present();
		return true;
	}

	g_touch_active = false;
	media_set_touch_active(false);
	g_touch_id = -1;
	g_sub_drag_dx = 0.0;
	if (g_pressed_idx >= 0) {
		wp81_tilt_release(PICKER_TILT_NS_TAG | (uint64_t)(uint32_t)g_pressed_idx, now_us);
		g_pressed_idx = -1;
	}
	input_resampler_cancel(&g_resampler);
	scroll_state_cancel(&g_scroll);
	return true;
}

void ui_picker_preedit(const char *text, int cursor_begin, int cursor_end) {
	if (!text) text = "";
	snprintf(g_preedit, sizeof(g_preedit), "%s", text);
	int len = (int)strlen(g_preedit);
	if (cursor_begin < 0) cursor_begin = 0;
	if (cursor_begin > len) cursor_begin = len;
	if (cursor_end < 0) cursor_end = 0;
	if (cursor_end > len) cursor_end = len;
	g_preedit_c0 = cursor_begin;
	g_preedit_c1 = cursor_end;
	if (ui_picker_is_open()) {
		ztd_frame_sync();
		zmc_present();
	}
}

void ui_picker_delete_bytes(uint32_t before_bytes) {
	if (!ui_picker_is_open() || !g_search_typing || before_bytes == 0) return;
	size_t n = strlen(g_search_query);
	if (before_bytes >= n) {
		g_search_query[0] = '\0';
	} else {
		size_t target = n - before_bytes;
		while (target > 0 && ((unsigned char)g_search_query[target] & 0xC0) == 0x80) target--;
		g_search_query[target] = '\0';
	}
	g_preedit[0] = '\0';
	g_preedit_c0 = 0;
	g_preedit_c1 = 0;
	g_scroll.offset = 0.0;
	g_scroll.velocity = 0.0;
	g_scroll.flinging = false;
	rebuild_items();
	if (g_mode == PICKER_MODE_GIFS) start_gif_fetch(g_search_query);
	ztd_frame_sync();
	zmc_present();
}

void ui_picker_set_dock_anim(const struct bottom_dock_anim *anim) {
	g_dock_anim = anim;
}

void ui_picker_text(const char *typed) {
	if (!ui_picker_is_open() || !g_search_typing || !typed || !typed[0]) return;

	if (typed[0] == '\b') {
		size_t n = strlen(g_search_query);
		while (n > 0 && ((unsigned char)g_search_query[n - 1] & 0xC0) == 0x80) n--;
		if (n > 0) n--;
		g_search_query[n] = '\0';
	} else if (typed[0] == '\n' || typed[0] == '\r') {
		g_search_typing = false;
		g_preedit[0] = '\0';
		g_preedit_c0 = 0;
		g_preedit_c1 = 0;
		ztd_set_keyboard(false, 0);
		if (g_mode == PICKER_MODE_GIFS) start_gif_fetch(g_search_query);
		zmc_present();
		return;
	} else {
		size_t cur = strlen(g_search_query);
		size_t add = strlen(typed);
		if (cur + add < sizeof(g_search_query) - 1) {
			memcpy(g_search_query + cur, typed, add);
			g_search_query[cur + add] = '\0';
		}
	}

	g_preedit[0] = '\0';
	g_preedit_c0 = 0;
	g_preedit_c1 = 0;
	g_scroll.offset = 0.0;
	g_scroll.velocity = 0.0;
	g_scroll.flinging = false;
	rebuild_items();
	if (g_mode == PICKER_MODE_GIFS) start_gif_fetch(g_search_query);
	ztd_frame_sync();
	zmc_present();
}
