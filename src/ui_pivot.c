#include "ztdiscord.h"
#include "zrnboard.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PIV_ROW_H 68.0
#define PIV_GCHAN_CAT_H 38.0
#define PIV_GCHAN_ROW_H 56.0
#define PIV_HDR_H 104.0
#define PIV_LBL_SIZE 56.0
#define PIV_LBL_GAP 26.0
#define PIV_MAX_VIS_ROWS 48
#define PIV_LONG_PRESS_US 500000u
#define PIV_MENU_MAX_ITEMS 4
#define PIV_MENU_ROW_H 48.0

static const uint32_t k_av_palette[8] = {
	0x5865F2u, 0x3BA55Du, 0xFAA61Au, 0xED4245u,
	0xEB459Eu, 0x1ABC9Cu, 0x9B59B6u, 0x3498DBu
};

struct piv_fb_av {
	double cx, cy, r;
	uint32_t bg_rgb;
	char initial[8];
	bool tilt_on;
	float tilt_press, tilt_fx, tilt_fy;
	double p_y;
};

struct piv_badge {
	char status[16];
	double x, y, sz;
	bool tilt_on;
	float tilt_press, tilt_fx, tilt_fy;
	double p_y;
};

struct piv_slice {
	int pane_idx;
	double x_off;
	bool is_primary;
	int r0, r1;
	double scr;
	bool squish_on;
	gpu_tex_t av_tex[PIV_MAX_VIS_ROWS];
	float av_uv[PIV_MAX_VIS_ROWS][4];
	bool av_cutout[PIV_MAX_VIS_ROWS];
	double unread_bw[PIV_MAX_VIS_ROWS];
	char unread_txt[PIV_MAX_VIS_ROWS][16];
	double row_y[PIV_MAX_VIS_ROWS];
	double row_h[PIV_MAX_VIS_ROWS];
	bool tilt_on[PIV_MAX_VIS_ROWS];
	float tilt_press[PIV_MAX_VIS_ROWS];
	float tilt_fx[PIV_MAX_VIS_ROWS];
	float tilt_fy[PIV_MAX_VIS_ROWS];
	struct piv_fb_av fb_avs[PIV_MAX_VIS_ROWS];
	int n_fb;
	struct piv_badge badges[PIV_MAX_VIS_ROWS];
	int n_badges;
};

enum piv_menu_act {
	PMENU_VIEW_PROFILE = 1,
	PMENU_OPEN_CHAT = 2,
	PMENU_COPY_ID = 3,
	PMENU_CLOSE_TAB = 4,
};

struct piv_menu_item {
	char label[48];
	enum piv_menu_act act;
};

struct piv_footer_layout {
	double bar_x, bar_y, bar_w, bar_h;
	double mnt_x, mnt_y, mnt_w, mnt_h, mnt_cx, mnt_cy;
	double set_x, set_y, set_w, set_h, set_cx, set_cy;
	double cy;
};

static struct pivot_nav g_nav;
static bool g_nav_inited = false;
static struct scroll_state g_vscroll;
static struct touch_guard g_tguard;
static struct bottom_dock_anim g_dock_anim;

static char g_lbl_text[PIVOT_MAX_PANES][140];
static double g_lbl_w[PIVOT_MAX_PANES];
static double g_lbl_x[PIVOT_MAX_PANES];
static double g_lbl_cycle_w = 0.0;
static int g_lbl_count = 0;
static int g_lbl_scale = 0;
static int g_lbl_width = 0;
static bool g_lbl_dirty = true;

static double g_piv_offset = 0.0;
static double g_piv_snap_from = 0.0;
static double g_piv_snap_to = 0.0;
static int g_piv_snap_step = 0;
static int g_prev_neighbor_idx = -1;
static bool g_piv_snapping = false;
static uint64_t g_piv_snap_start_us = 0;

static bool g_dragging = false;
static int g_drag_id = -1;
static int g_drag_axis = 0;
static double g_down_x = 0.0, g_down_y = 0.0;
static double g_last_x = 0.0, g_last_y = 0.0;
static double g_down_off = 0.0, g_down_scroll = 0.0;
static double g_vel_x = 0.0;
static uint32_t g_last_t = 0;
static bool g_moved = false;
static bool g_touch_in_composer = false;
static int g_composer_touch_id = -1;
static bool g_touch_in_bar = false;
static bool g_chat_touch_active = false;
static int g_footer_pressed_btn = 0; /* 0=none, 1=mentions, 2=settings */
static bool g_snap_baseline = false;
static uint64_t g_step_us = 0;

static bool g_lp_armed = false;
static int g_lp_id = -1;
static uint64_t g_lp_start_us = 0;
static bool g_lp_is_header = false;
static int g_lp_pane_idx = -1;
static int g_lp_row = -1;
static double g_lp_x = 0.0, g_lp_y = 0.0;

static bool g_menu_open = false;
static bool g_menu_closing = false;
static bool g_menu_anim = false;
static uint64_t g_menu_start_us = 0;
static double g_menu_x = 0.0, g_menu_y = 0.0, g_menu_w = 220.0, g_menu_row_h = PIV_MENU_ROW_H;
static int g_menu_pressed_idx = -1;
static bool g_menu_down_outside = false;
static double g_menu_down_x = 0.0, g_menu_down_y = 0.0;
static struct piv_menu_item g_menu_items[PIV_MENU_MAX_ITEMS];
static int g_menu_n_items = 0;
static int g_menu_pane_idx = -1;
static char g_menu_user_id[32];
static char g_menu_ch_id[32];
static char g_menu_guild_id[32];
static char g_menu_title[128];

static double g_hhmm_w = 0.0;
static char g_piv_toast[96];
static uint64_t g_piv_toast_until_ms = 0;

static void piv_set_toast(const char *msg) {
	snprintf(g_piv_toast, sizeof(g_piv_toast), "%s", msg ? msg : "");
	g_piv_toast_until_ms = platform_now_ms() + 2400ULL;
	ztd_frame_sync();
}

static int mod_pos(int a, int n) {
	if (n <= 0) return 0;
	return ((a % n) + n) % n;
}

static float dpi_scale_f(void) {
	return zmc.scale > 0 ? (float)zmc.scale : 1.0f;
}

static double piv_header_h(void) {
	return zmc_landscape() ? 70.0 : PIV_HDR_H;
}

static double piv_lbl_size(void) {
	return zmc_landscape() ? 40.0 : PIV_LBL_SIZE;
}

static double piv_usable_h(void) {
	double h = ztd_usable_h();
	return (h > 1.0) ? h : (double)zmc.height;
}

static bool pane_kind_is_chat(enum pivot_pane_kind k) {
	return k == PIVOT_DM || k == PIVOT_SERVER_CHANNEL;
}

static void set_snap_baseline(bool enable) {
	if (g_snap_baseline != enable) {
		g_snap_baseline = enable;
		gpu_text_set_snap_baseline_y(enable);
	}
}

static void ensure_nav(void) {
	if (g_nav_inited) return;
	pivot_nav_init(&g_nav);
	scroll_state_init(&g_vscroll);
	touch_guard_init(&g_tguard);
	bottom_dock_init(&g_dock_anim, DOCK_FOOTER);
	ui_chat_set_dock_anim(&g_dock_anim);
	ui_picker_set_dock_anim(&g_dock_anim);
	g_nav_inited = true;
	g_lbl_dirty = true;
}

static void ui_pivot_footer_layout(double w, double usable_h, struct piv_footer_layout *out) {
	if (!out) return;
	struct ui_bar_metrics bm;
	ui_bar_metrics(w, usable_h, &bm);
	out->bar_x = 0.0;
	out->bar_y = bm.bar_top;
	out->bar_w = bm.bar_w;
	out->bar_h = bm.bar_h;
	out->cy = bm.bar_top + bm.bar_h * 0.5;
	/* >= 48 x 48 dp hit targets for Settings and @ Mentions */
	out->set_w = 48.0;
	out->set_h = 48.0;
	out->set_x = bm.bar_w - ZMC_MARGIN * 0.5 - out->set_w;
	if (out->set_x + out->set_w > bm.bar_w) out->set_x = bm.bar_w - out->set_w;
	out->set_y = out->cy - out->set_h * 0.5;
	out->set_cx = out->set_x + out->set_w * 0.5;
	out->set_cy = out->cy;

	out->mnt_w = 48.0;
	out->mnt_h = 48.0;
	out->mnt_x = out->set_x - 4.0 - out->mnt_w;
	out->mnt_y = out->cy - out->mnt_h * 0.5;
	out->mnt_cx = out->mnt_x + out->mnt_w * 0.5;
	out->mnt_cy = out->cy;
}

static void sync_dock_for_active(bool immediate_if_same) {
	const struct pivot_pane *p = pivot_nav_active(&g_nav);
	enum bottom_dock_kind want = (p && pane_kind_is_chat(p->kind)) ? DOCK_COMPOSER : DOCK_FOOTER;
	if (ui_picker_is_open() && want == DOCK_COMPOSER) want = DOCK_PICKER_SEARCH;
	if (immediate_if_same && g_dock_anim.current == want && !g_dock_anim.active) return;
	bottom_dock_transition(&g_dock_anim, want, platform_now_us());
}

static uint64_t row_tilt_tag(int pane_idx, int row) {
	return ((uint64_t)0x50495600u << 32) |
	       ((uint64_t)(pane_idx & 0xFF) << 24) |
	       (uint64_t)(row & 0xFFFFFF);
}

static uint32_t hash_av_color(const char *name) {
	uint32_t h = 2166136261u;
	if (name) {
		for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
			h ^= *p;
			h *= 16777619u;
		}
	}
	return k_av_palette[h & 7u];
}

static void pick_initial(const char *name, char out[8]) {
	out[0] = '?';
	out[1] = '\0';
	if (!name) return;
	while (*name == ' ' || *name == '\t') name++;
	if (!*name) return;
	unsigned char c = (unsigned char)name[0];
	if (c < 0x80) {
		out[0] = (char)toupper(c);
		out[1] = '\0';
	} else {
		size_t n = 1;
		while (n < 4 && (name[n] & 0xC0) == 0x80) n++;
		memcpy(out, name, n);
		out[n] = '\0';
	}
}

static void format_header_label(const struct pivot_pane *p, double max_w, double lbl_sz, char *out, size_t out_n) {
	if (!out || out_n == 0) return;
	out[0] = '\0';
	if (!p) return;

	char raw[140];
	if (p->kind == PIVOT_SERVER_CHANNEL && p->title[0] && p->title[0] != '#') {
		snprintf(raw, sizeof(raw), "#%s", p->title);
	} else if (p->title[0]) {
		snprintf(raw, sizeof(raw), "%s", p->title);
	} else if (p->kind == PIVOT_MESSAGES) {
		snprintf(raw, sizeof(raw), "messages");
	} else if (p->kind == PIVOT_SERVERS) {
		snprintf(raw, sizeof(raw), "servers");
	} else if (p->kind == PIVOT_FRIENDS) {
		snprintf(raw, sizeof(raw), "friends");
	} else {
		snprintf(raw, sizeof(raw), "tab");
	}

	if (!pivot_nav_is_dynamic(p) || max_w <= 10.0) {
		snprintf(out, out_n, "%s", raw);
		return;
	}

	if (gpu_text_measure_width(raw, ZTD_FONT_LIGHT, lbl_sz) <= max_w) {
		snprintf(out, out_n, "%s", raw);
		return;
	}

	const char *ell = "...";
	double ell_w = gpu_text_measure_width(ell, ZTD_FONT_LIGHT, lbl_sz);
	size_t len = strlen(raw);
	size_t cut = len;
	while (cut > 0) {
		cut--;
		while (cut > 0 && (((unsigned char)raw[cut]) & 0xC0) == 0x80) cut--;
		char tmp[140];
		if (cut >= sizeof(tmp) - 4) continue;
		memcpy(tmp, raw, cut);
		tmp[cut] = '\0';
		if (gpu_text_measure_width(tmp, ZTD_FONT_LIGHT, lbl_sz) + ell_w <= max_w || cut == 0) {
			snprintf(out, out_n, "%s%s", tmp, ell);
			return;
		}
	}
	snprintf(out, out_n, "%s", ell);
}

static void ensure_label_metrics(void) {
	ensure_nav();
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	int width = zmc.width;
	if (!g_lbl_dirty && g_lbl_scale == scale && g_lbl_width == width &&
	    g_lbl_count == g_nav.count && g_lbl_cycle_w > 1.0) {
		return;
	}
	double lbl_sz = piv_lbl_size();
	double max_dyn_w = (double)width * 0.68;
	double x = 0.0;
	for (int i = 0; i < g_nav.count; i++) {
		format_header_label(&g_nav.panes[i], max_dyn_w, lbl_sz,
			g_lbl_text[i], sizeof(g_lbl_text[i]));
		g_lbl_x[i] = x;
		g_lbl_w[i] = gpu_text_measure_width(g_lbl_text[i], ZTD_FONT_LIGHT, lbl_sz);
		x += g_lbl_w[i] + PIV_LBL_GAP;
	}
	g_lbl_cycle_w = x;
	g_lbl_count = g_nav.count;
	g_lbl_scale = scale;
	g_lbl_width = width;
	g_lbl_dirty = false;
}

static double gchan_total_h(const struct ztd_lists_snap *snap) {
	if (!snap || !snap->gchans || snap->n_gchans <= 0) return 0.0;
	double h = 12.0;
	for (int i = 0; i < snap->n_gchans; i++) {
		h += (snap->gchans[i].type == 4) ? PIV_GCHAN_CAT_H : PIV_GCHAN_ROW_H;
	}
	return h;
}

static int gchan_hit_row(const struct ztd_lists_snap *snap, double ly) {
	if (!snap || !snap->gchans || ly < 0.0) return -1;
	double y = 0.0;
	for (int i = 0; i < snap->n_gchans; i++) {
		double rh = (snap->gchans[i].type == 4) ? PIV_GCHAN_CAT_H : PIV_GCHAN_ROW_H;
		if (ly >= y && ly < y + rh) return i;
		y += rh;
	}
	return -1;
}

static int pane_item_count(const struct ztd_lists_snap *snap, const struct pivot_pane *p) {
	if (!snap || !p) return 0;
	if (p->kind == PIVOT_MESSAGES) return snap->n_dms;
	if (p->kind == PIVOT_SERVERS) return snap->n_guilds;
	if (p->kind == PIVOT_SERVER_CHANNELS) {
		if (p->id[0] && snap->guild_id[0] && strcmp(p->id, snap->guild_id) != 0) return 0;
		return snap->n_gchans;
	}
	if (p->kind == PIVOT_FRIENDS) return snap->n_friends;
	return 0;
}

static double max_scroll_for_pane(const struct ztd_lists_snap *snap, const struct pivot_pane *p) {
	if (!p || pane_kind_is_chat(p->kind)) return 0.0;
	double vh = zmc.height - piv_header_h() - ZTD_BOTTOM_BAR_H;
	if (vh < 1.0) vh = 1.0;
	double total = 0.0;
	if (p->kind == PIVOT_SERVER_CHANNELS) {
		if (!snap || (p->id[0] && snap->guild_id[0] && strcmp(p->id, snap->guild_id) != 0)) {
			return 0.0;
		}
		total = gchan_total_h(snap);
	} else {
		total = pane_item_count(snap, p) * PIV_ROW_H + 12.0;
	}
	double ms = total - vh;
	return ms > 0.0 ? ms : 0.0;
}

static void sync_vscroll_from_active(void) {
	if (g_nav.count <= 0) return;
	int idx = g_nav.active_idx;
	if (idx < 0) idx = 0;
	if (idx >= g_nav.count) idx = g_nav.count - 1;
	g_vscroll.offset = g_nav.panes[idx].scroll_y;
	g_vscroll.velocity = 0.0;
	g_vscroll.flinging = false;
	g_vscroll.squish = 0.0;
	g_vscroll.squish_vel = 0.0;
}

static void store_vscroll_to_active(void) {
	if (g_nav.count <= 0) return;
	int idx = g_nav.active_idx;
	if (idx >= 0 && idx < g_nav.count) {
		g_nav.panes[idx].scroll_y = g_vscroll.offset;
	}
}

static void dismiss_chat_overlays_if_leaving_chat(enum pivot_pane_kind old_k, enum pivot_pane_kind new_k) {
	if (pane_kind_is_chat(old_k) && !pane_kind_is_chat(new_k)) {
		ztd_set_keyboard(false, 0);
		ui_picker_close();
	}
}

static void reset_pivot_touch_state(void) {
	g_touch_in_composer = false;
	g_composer_touch_id = -1;
	g_touch_in_bar = false;
	g_chat_touch_active = false;
	g_footer_pressed_btn = 0;
}

static void sync_active_pane_context(int idx, bool immediate) {
	if (idx < 0 || idx >= g_nav.count) return;
	reset_pivot_touch_state();
	const struct pivot_pane *p = &g_nav.panes[idx];
	if (p->kind == PIVOT_DM) {
		ztd_crash_set_context("pivot_dm", p->id, NULL);
		if (strcmp(g_app.active_channel_id, p->id) != 0 || !g_app.active_channel_is_dm) {
			ui_chat_clear_banners();
			snprintf(g_app.active_channel_id, sizeof(g_app.active_channel_id), "%s", p->id);
			snprintf(g_app.active_channel_title, sizeof(g_app.active_channel_title), "%s", p->title);
			g_app.active_channel_is_dm = true;
			g_app.force_scroll_end = true;
			async_snap_set_active_channel(p->id, zmc.width, zmc.scale > 0 ? zmc.scale : 1);
			if (immediate) {
				async_snap_publish_immediate(p->id);
				store_channel_clear_unread(p->id);
			} else {
				async_db_channel_clear_unread(p->id);
			}
			rest_fetch_messages_async(p->id);
		}
	} else if (p->kind == PIVOT_SERVER_CHANNEL) {
		ztd_crash_set_context("pivot_channel", p->id, NULL);
		if (strcmp(g_app.active_channel_id, p->id) != 0 || g_app.active_channel_is_dm) {
			ui_chat_clear_banners();
			snprintf(g_app.active_channel_id, sizeof(g_app.active_channel_id), "%s", p->id);
			snprintf(g_app.active_channel_title, sizeof(g_app.active_channel_title), "%s", p->title);
			g_app.active_channel_is_dm = false;
			if (p->guild_id[0]) {
				snprintf(g_app.active_guild_id, sizeof(g_app.active_guild_id), "%s", p->guild_id);
			}
			g_app.force_scroll_end = true;
			async_snap_set_active_channel(p->id, zmc.width, zmc.scale > 0 ? zmc.scale : 1);
			if (immediate) {
				async_snap_publish_immediate(p->id);
				store_channel_clear_unread(p->id);
			} else {
				async_db_channel_clear_unread(p->id);
			}
			rest_fetch_messages_async(p->id);
		}
	} else if (p->kind == PIVOT_SERVER_CHANNELS) {
		ui_chat_clear_banners();
		ztd_crash_set_context("pivot_server", p->id, NULL);
		if (strcmp(g_app.active_guild_id, p->id) != 0) {
			snprintf(g_app.active_guild_id, sizeof(g_app.active_guild_id), "%s", p->id);
			snprintf(g_app.active_guild_name, sizeof(g_app.active_guild_name), "%s", p->title);
			async_snap_set_active_guild(p->id);
			if (immediate) async_snap_publish_immediate(NULL);
			rest_fetch_guild_channels_async(p->id);
		}
	} else if (p->kind == PIVOT_MESSAGES) {
		ui_chat_clear_banners();
		ztd_crash_set_context("pivot_messages", "", NULL);
	} else if (p->kind == PIVOT_SERVERS) {
		ui_chat_clear_banners();
		ztd_crash_set_context("pivot_servers", "", NULL);
	} else if (p->kind == PIVOT_FRIENDS) {
		ui_chat_clear_banners();
		ztd_crash_set_context("pivot_friends", "", NULL);
	}
	sync_vscroll_from_active();
}

static void start_piv_snap(int step) {
	g_piv_snapping = true;
	g_piv_snap_from = g_piv_offset;
	g_piv_snap_step = step;
	g_prev_neighbor_idx = -1;
	if (step > 0) g_piv_snap_to = -(double)zmc.width;
	else if (step < 0) g_piv_snap_to = (double)zmc.width;
	else g_piv_snap_to = 0.0;
	g_piv_snap_start_us = platform_now_us();
	perf_mark_steady_scroll(true);
	ztd_frame_sync();
}

static void start_glide_to_active(int prev_idx, enum pivot_pane_kind prev_kind, bool forward) {
	int new_idx = g_nav.active_idx;
	if (new_idx >= 0 && new_idx < g_nav.count) {
		dismiss_chat_overlays_if_leaving_chat(prev_kind, g_nav.panes[new_idx].kind);
	}
	g_lbl_dirty = true;
	g_piv_snapping = true;
	g_piv_snap_step = 0;
	g_piv_snap_to = 0.0;
	double w = zmc.width > 1 ? (double)zmc.width : 1.0;
	g_piv_offset = forward ? w : -w;
	g_piv_snap_from = g_piv_offset;
	g_prev_neighbor_idx = (prev_idx >= 0 && prev_idx < g_nav.count && prev_idx != new_idx) ? prev_idx : -1;
	g_piv_snap_start_us = platform_now_us();
	perf_mark_steady_scroll(true);
	ztd_frame_sync();
}

bool ui_pivot_active_is_chat(void) {
	ensure_nav();
	if (ztd_nav_page() != GPU_PAGE_PIVOT) return false;
	const struct pivot_pane *p = pivot_nav_active(&g_nav);
	return p && pane_kind_is_chat(p->kind);
}

void ui_pivot_open_dm_pane(const char *ch_id, const char *title) {
	ensure_nav();
	if (!ch_id || !ch_id[0]) return;
	const struct pivot_pane *old_p = pivot_nav_active(&g_nav);
	int prev_idx = g_nav.active_idx;
	enum pivot_pane_kind prev_kind = old_p ? old_p->kind : PIVOT_MESSAGES;
	char prev_id[32] = "";
	if (old_p) snprintf(prev_id, sizeof(prev_id), "%s", old_p->id);

	int idx = pivot_nav_open_dm(&g_nav, ch_id, title);
	g_lbl_dirty = true;

	snprintf(g_app.active_channel_id, sizeof(g_app.active_channel_id), "%s", ch_id);
	snprintf(g_app.active_channel_title, sizeof(g_app.active_channel_title), "%s",
		(title && title[0]) ? title : g_nav.panes[idx].title);
	g_app.active_channel_is_dm = true;
	g_app.force_scroll_end = true;
	ztd_crash_set_context("pivot_dm", ch_id, NULL);
	async_snap_set_active_channel(ch_id, zmc.width, zmc.scale > 0 ? zmc.scale : 1);
	async_snap_publish_immediate(ch_id);
	rest_fetch_messages_async(ch_id);
	store_channel_clear_unread(ch_id);
	sync_vscroll_from_active();
	sync_dock_for_active(true);

	if (ztd_nav_page() != GPU_PAGE_PIVOT) {
		ztd_nav_go(GPU_PAGE_PIVOT, 1);
	}
	int mapped_prev = -1;
	if (prev_id[0]) mapped_prev = pivot_nav_find_pane(&g_nav, prev_kind, prev_id);
	else mapped_prev = pivot_nav_find_pane(&g_nav, prev_kind, NULL);
	if (mapped_prev < 0 && prev_idx >= 0 && prev_idx < g_nav.count) mapped_prev = prev_idx;
	start_glide_to_active(mapped_prev, prev_kind, true);
}

void ui_pivot_open_server_pane(const char *guild_id, const char *guild_name) {
	ensure_nav();
	if (!guild_id || !guild_id[0]) return;
	const struct pivot_pane *old_p = pivot_nav_active(&g_nav);
	enum pivot_pane_kind prev_kind = old_p ? old_p->kind : PIVOT_SERVERS;
	char prev_id[32] = "";
	if (old_p) snprintf(prev_id, sizeof(prev_id), "%s", old_p->id);

	int idx = pivot_nav_open_server(&g_nav, guild_id, guild_name);
	g_lbl_dirty = true;

	snprintf(g_app.active_guild_id, sizeof(g_app.active_guild_id), "%s", guild_id);
	snprintf(g_app.active_guild_name, sizeof(g_app.active_guild_name), "%s",
		(guild_name && guild_name[0]) ? guild_name : g_nav.panes[idx].title);
	ztd_crash_set_context("pivot_server", guild_id, NULL);
	async_snap_set_active_guild(guild_id);
	async_snap_publish_immediate(NULL);
	rest_fetch_guild_channels_async(guild_id);
	sync_vscroll_from_active();
	sync_dock_for_active(true);

	if (ztd_nav_page() != GPU_PAGE_PIVOT) {
		ztd_nav_go(GPU_PAGE_PIVOT, 1);
	}
	int mapped_prev = pivot_nav_find_pane(&g_nav, prev_kind, prev_id[0] ? prev_id : NULL);
	start_glide_to_active(mapped_prev, prev_kind, true);
}

void ui_pivot_open_channel_pane(const char *guild_id, const char *guild_name,
	const char *ch_id, const char *ch_title) {
	ensure_nav();
	if (!ch_id || !ch_id[0]) return;
	const struct pivot_pane *old_p = pivot_nav_active(&g_nav);
	enum pivot_pane_kind prev_kind = old_p ? old_p->kind : PIVOT_SERVER_CHANNELS;
	char prev_id[32] = "";
	if (old_p) snprintf(prev_id, sizeof(prev_id), "%s", old_p->id);

	int idx = pivot_nav_open_channel(&g_nav, guild_id, guild_name, ch_id, ch_title);
	g_lbl_dirty = true;

	if (guild_id && guild_id[0]) {
		snprintf(g_app.active_guild_id, sizeof(g_app.active_guild_id), "%s", guild_id);
	}
	if (guild_name && guild_name[0]) {
		snprintf(g_app.active_guild_name, sizeof(g_app.active_guild_name), "%s", guild_name);
	}
	snprintf(g_app.active_channel_id, sizeof(g_app.active_channel_id), "%s", ch_id);
	snprintf(g_app.active_channel_title, sizeof(g_app.active_channel_title), "%s",
		(ch_title && ch_title[0]) ? ch_title : g_nav.panes[idx].title);
	g_app.active_channel_is_dm = false;
	g_app.force_scroll_end = true;
	ztd_crash_set_context("pivot_channel", ch_id, NULL);
	async_snap_set_active_channel(ch_id, zmc.width, zmc.scale > 0 ? zmc.scale : 1);
	async_snap_publish_immediate(ch_id);
	rest_fetch_messages_async(ch_id);
	store_channel_clear_unread(ch_id);
	sync_vscroll_from_active();
	sync_dock_for_active(true);

	if (ztd_nav_page() != GPU_PAGE_PIVOT) {
		ztd_nav_go(GPU_PAGE_PIVOT, 1);
	}
	int mapped_prev = pivot_nav_find_pane(&g_nav, prev_kind, prev_id[0] ? prev_id : NULL);
	start_glide_to_active(mapped_prev, prev_kind, true);
}

void ztd_pivot_set_tab(int tab) {
	ensure_nav();
	int t = mod_pos(tab, 3);
	enum pivot_pane_kind want = (t == 0) ? PIVOT_MESSAGES : ((t == 1) ? PIVOT_SERVERS : PIVOT_FRIENDS);
	int idx = pivot_nav_find_pane(&g_nav, want, NULL);
	if (idx < 0) idx = 0;
	const struct pivot_pane *old_p = pivot_nav_active(&g_nav);
	enum pivot_pane_kind old_k = old_p ? old_p->kind : PIVOT_MESSAGES;
	dismiss_chat_overlays_if_leaving_chat(old_k, g_nav.panes[idx].kind);
	g_nav.active_idx = idx;
	g_piv_offset = 0.0;
	g_piv_snapping = false;
	g_piv_snap_step = 0;
	g_prev_neighbor_idx = -1;
	sync_vscroll_from_active();
}

int ztd_pivot_get_tab(void) {
	ensure_nav();
	const struct pivot_pane *p = pivot_nav_active(&g_nav);
	if (!p) return 0;
	if (p->kind == PIVOT_SERVERS || p->kind == PIVOT_SERVER_CHANNELS || p->kind == PIVOT_SERVER_CHANNEL) {
		return 1;
	}
	if (p->kind == PIVOT_FRIENDS) return 2;
	return 0;
}

static void push_row_tilt_s(bool on, double x_off, double row_y, double row_h,
	float press, float fx, float fy) {
	if (on) gpu_batch_push_tilt(x_off, row_y, zmc.width, row_h, press, fx, fy);
}

static void pop_row_tilt_s(bool on) {
	if (on) gpu_batch_pop_transform();
}

static void draw_list_slice_bg_and_badges(const struct ztd_lists_snap *snap, struct piv_slice *sl,
	double clip_top, double clip_bot, uint32_t bg_rgb, uint32_t fg_rgb) {
	const struct pivot_pane *p = &g_nav.panes[sl->pane_idx];
	double vh = clip_bot - clip_top;
	sl->r0 = 0; sl->r1 = -1; sl->n_fb = 0; sl->n_badges = 0; sl->squish_on = false;
	if (!snap || vh <= 0.0) return;

	if (p->kind == PIVOT_SERVER_CHANNELS) {
		if (p->id[0] && snap->guild_id[0] && strcmp(p->id, snap->guild_id) != 0) return;
		if (!snap->gchans || snap->n_gchans <= 0) return;
		sl->scr = sl->is_primary ? g_vscroll.offset : p->scroll_y;
		sl->squish_on = (sl->is_primary && fabs(g_piv_offset) < 0.5 && fabs(g_vscroll.squish) > 0.002);
		double y = 0.0;
		int count = 0;
		int first = -1, last = -1;
		for (int i = 0; i < snap->n_gchans; i++) {
			double rh = (snap->gchans[i].type == 4) ? PIV_GCHAN_CAT_H : PIV_GCHAN_ROW_H;
			if (y + rh >= sl->scr && y <= sl->scr + vh) {
				if (first < 0) first = i;
				int vi = i - first;
				if (vi >= PIV_MAX_VIS_ROWS) break;
				sl->row_y[vi] = clip_top + y - sl->scr;
				sl->row_h[vi] = rh;
				sl->tilt_on[vi] = false;
				if (snap->gchans[i].type != 4) {
					float pr = 0.0f, fx = 0.5f, fy = 0.5f;
					if (wp81_tilt_query(row_tilt_tag(sl->pane_idx, i), &pr, &fx, &fy) && pr > 0.005f) {
						sl->tilt_on[vi] = true;
						sl->tilt_press[vi] = pr;
						sl->tilt_fx[vi] = fx;
						sl->tilt_fy[vi] = fy;
					}
				}
				last = i;
				count++;
			}
			y += rh;
		}
		if (count > 0) {
			sl->r0 = first;
			sl->r1 = last;
		}
		(void)bg_rgb;
		(void)fg_rgb;
		return;
	}

	int n = pane_item_count(snap, p);
	sl->scr = sl->is_primary ? g_vscroll.offset : p->scroll_y;
	int r0 = (int)floor(sl->scr / PIV_ROW_H);
	int r1 = (int)ceil((sl->scr + vh) / PIV_ROW_H);
	if (r0 < 0) r0 = 0;
	if (r1 >= n) r1 = n - 1;
	if (r1 - r0 + 1 > PIV_MAX_VIS_ROWS) r1 = r0 + PIV_MAX_VIS_ROWS - 1;
	sl->r0 = r0; sl->r1 = r1;
	if (r1 < r0) return;

	memset(sl->av_tex, 0, sizeof(sl->av_tex));
	memset(sl->av_cutout, 0, sizeof(sl->av_cutout));
	memset(sl->unread_bw, 0, sizeof(sl->unread_bw));
	memset(sl->tilt_on, 0, sizeof(sl->tilt_on));
	sl->squish_on = (sl->is_primary && fabs(g_piv_offset) < 0.5 && fabs(g_vscroll.squish) > 0.002);

	if (sl->squish_on) gpu_batch_push_squish(clip_top, clip_bot, g_vscroll.squish);
	for (int row = r0; row <= r1; row++) {
		int vi = row - r0;
		double row_y = clip_top + row * PIV_ROW_H - sl->scr;
		sl->row_y[vi] = row_y;
		sl->row_h[vi] = PIV_ROW_H;
		float pr = 0.0f, fx = 0.5f, fy = 0.5f;
		bool ton = (wp81_tilt_query(row_tilt_tag(sl->pane_idx, row), &pr, &fx, &fy) && pr > 0.005f);
		sl->tilt_on[vi] = ton;
		sl->tilt_press[vi] = pr;
		sl->tilt_fx[vi] = fx;
		sl->tilt_fy[vi] = fy;

		if (p->kind == PIVOT_MESSAGES && snap->dms && snap->dms[row].unread_count > 0) {
			const struct ztd_channel *c = &snap->dms[row];
			snprintf(sl->unread_txt[vi], sizeof(sl->unread_txt[vi]), "%d",
				c->unread_count > 99 ? 99 : c->unread_count);
			double bw = (c->unread_count >= 10) ? 26.0 : 22.0;
			sl->unread_bw[vi] = bw;
			double bx = sl->x_off + zmc.width - ZMC_MARGIN - bw;
			push_row_tilt_s(ton, sl->x_off, row_y, PIV_ROW_H, pr, fx, fy);
			gpu_batch_sdf_rect(bx, row_y + 36.0, bw, 18.0, 0.0, 0.0, zmc.accent, 1.0f);
			pop_row_tilt_s(ton);
		}

		const char *kind = (p->kind == PIVOT_SERVERS) ? "icons" : "avatars";
		const char *id = "";
		const char *hash = "";
		const char *name = "";
		char fnbuf[96];
		if (p->kind == PIVOT_MESSAGES && snap->dms) {
			const struct ztd_channel *c = &snap->dms[row];
			id = c->recipient_id;
			hash = c->recipient_avatar;
			name = c->name[0] ? c->name : (c->recipient_name[0] ? c->recipient_name : "Direct Message");
			sl->av_cutout[vi] = (c->type == 1 && id[0] != '\0');
		} else if (p->kind == PIVOT_SERVERS && snap->guilds) {
			id = snap->guilds[row].id;
			hash = snap->guilds[row].icon;
			name = snap->guilds[row].name;
		} else if (p->kind == PIVOT_FRIENDS && snap->friends) {
			id = snap->friends[row].id;
			hash = snap->friends[row].avatar;
			display_name_pick(snap->friends[row].global_name, snap->friends[row].username, fnbuf, sizeof(fnbuf));
			name = fnbuf;
			sl->av_cutout[vi] = true;
		}

		sl->av_tex[vi] = media_avatar_tex(kind, id, hash, sl->av_uv[vi]);
		if (!sl->av_tex[vi] && sl->n_fb < PIV_MAX_VIS_ROWS) {
			struct piv_fb_av *fb = &sl->fb_avs[sl->n_fb++];
			fb->cx = sl->x_off + ZMC_MARGIN + 24.0;
			fb->cy = row_y + 10.0 + 24.0;
			fb->r = 24.0;
			fb->bg_rgb = hash_av_color(name);
			pick_initial(name, fb->initial);
			fb->tilt_on = ton;
			fb->tilt_press = pr;
			fb->tilt_fx = fx;
			fb->tilt_fy = fy;
			fb->p_y = row_y;
			push_row_tilt_s(ton, sl->x_off, row_y, PIV_ROW_H, pr, fx, fy);
			gpu_batch_sdf_circle(fb->cx, fb->cy, fb->r, 0.0, fb->bg_rgb, 1.0f);
			pop_row_tilt_s(ton);
		}
		if (p->kind == PIVOT_MESSAGES && snap->dms) {
			const struct ztd_channel *c = &snap->dms[row];
			if (c->type == 1 && c->recipient_id[0] && sl->n_badges < PIV_MAX_VIS_ROWS) {
				const char *st = (snap->dm_status && snap->dm_status[row][0]) ? snap->dm_status[row] : "offline";
				struct piv_badge *b = &sl->badges[sl->n_badges++];
				snprintf(b->status, sizeof(b->status), "%.15s", st);
				b->x = sl->x_off + ZMC_MARGIN;
				b->y = row_y + 10.0;
				b->sz = 48.0;
				b->tilt_on = ton;
				b->tilt_press = pr;
				b->tilt_fx = fx;
				b->tilt_fy = fy;
				b->p_y = row_y;
			}
		} else if (p->kind == PIVOT_FRIENDS && snap->friends && sl->n_badges < PIV_MAX_VIS_ROWS) {
			const char *st = snap->friends[row].status[0] ? snap->friends[row].status : "offline";
			struct piv_badge *b = &sl->badges[sl->n_badges++];
			snprintf(b->status, sizeof(b->status), "%.15s", st);
			b->x = sl->x_off + ZMC_MARGIN;
			b->y = row_y + 10.0;
			b->sz = 48.0;
			b->tilt_on = ton;
			b->tilt_press = pr;
			b->tilt_fx = fx;
			b->tilt_fy = fy;
			b->p_y = row_y;
		}
	}
	for (int i = 0; i < sl->n_badges; i++) {
		const struct piv_badge *b = &sl->badges[i];
		push_row_tilt_s(b->tilt_on, sl->x_off, b->p_y, PIV_ROW_H, b->tilt_press, b->tilt_fx, b->tilt_fy);
		gpu_batch_status_badge(b->status, b->x, b->y, b->sz, bg_rgb);
		pop_row_tilt_s(b->tilt_on);
	}
	if (sl->squish_on) gpu_batch_pop_transform();
}

static void draw_pane_slices(const struct ztd_lists_snap *snap, struct piv_slice *slices, int n_slices,
	double clip_top, double clip_bot, uint32_t bg_rgb, uint32_t fg_rgb) {
	if (clip_bot <= clip_top || n_slices <= 0) return;
	if (g_hhmm_w <= 0.0) g_hhmm_w = gpu_text_measure_width("00:00", ZTD_FONT_REGULAR, 11.5);
	uint32_t sub_rgb = 0x999999u;

	for (int s = 0; s < n_slices; s++) {
		struct piv_slice *sl = &slices[s];
		const struct pivot_pane *p = &g_nav.panes[sl->pane_idx];
		double sx0 = fmax(0.0, sl->x_off);
		double sx1 = fmin((double)zmc.width, sl->x_off + (double)zmc.width);
		if (sx1 <= sx0 + 0.5) {
			sl->r0 = 0;
			sl->r1 = -1;
			continue;
		}
		gpu_batch_scissor_push(sx0, clip_top, sx1 - sx0, clip_bot - clip_top);
		if (pane_kind_is_chat(p->kind)) {
			if (sl->is_primary || (g_app.active_channel_id[0] && strcmp(p->id, g_app.active_channel_id) == 0)) {
				ui_chat_render_embedded(sl->x_off, clip_top, clip_bot);
			} else {
				gpu_batch_rect(sl->x_off, clip_top, zmc.width, clip_bot - clip_top, bg_rgb, 1.0f);
				gpu_text_draw_str_centred("...", ZTD_FONT_LIGHT, 28.0,
					sl->x_off + zmc.width * 0.5, clip_top + (clip_bot - clip_top) * 0.45,
					sub_rgb, 0.7f);
			}
			sl->r0 = 0;
			sl->r1 = -1;
			gpu_batch_scissor_pop();
			continue;
		}
		draw_list_slice_bg_and_badges(snap, sl, clip_top, clip_bot, bg_rgb, fg_rgb);
		gpu_batch_scissor_pop();
	}

	for (int s = 0; s < n_slices; s++) {
		struct piv_slice *sl = &slices[s];
		const struct pivot_pane *p = &g_nav.panes[sl->pane_idx];
		if (pane_kind_is_chat(p->kind) || p->kind == PIVOT_SERVER_CHANNELS || sl->r1 < sl->r0) continue;
		double sx0 = fmax(0.0, sl->x_off);
		double sx1 = fmin((double)zmc.width, sl->x_off + (double)zmc.width);
		if (sx1 <= sx0 + 0.5) continue;
		gpu_batch_scissor_push(sx0, clip_top, sx1 - sx0, clip_bot - clip_top);
		if (sl->squish_on) gpu_batch_push_squish(clip_top, clip_bot, g_vscroll.squish);
		for (int row = sl->r0; row <= sl->r1; row++) {
			int vi = row - sl->r0;
			if (!sl->av_tex[vi]) continue;
			push_row_tilt_s(sl->tilt_on[vi], sl->x_off, sl->row_y[vi], PIV_ROW_H,
				sl->tilt_press[vi], sl->tilt_fx[vi], sl->tilt_fy[vi]);
			gpu_batch_avatar_quad(sl->av_tex[vi], sl->av_uv[vi][0], sl->av_uv[vi][1], sl->av_uv[vi][2], sl->av_uv[vi][3],
				sl->x_off + ZMC_MARGIN, sl->row_y[vi] + 10.0, 48.0, sl->av_cutout[vi], 1.0f);
			pop_row_tilt_s(sl->tilt_on[vi]);
		}
		if (sl->squish_on) gpu_batch_pop_transform();
		gpu_batch_scissor_pop();
	}

	for (int s = 0; s < n_slices; s++) {
		struct piv_slice *sl = &slices[s];
		const struct pivot_pane *p = &g_nav.panes[sl->pane_idx];
		if (pane_kind_is_chat(p->kind)) continue;
		double sx0 = fmax(0.0, sl->x_off);
		double sx1 = fmin((double)zmc.width, sl->x_off + (double)zmc.width);
		if (sx1 <= sx0 + 0.5) continue;
		gpu_batch_scissor_push(sx0, clip_top, sx1 - sx0, clip_bot - clip_top);

		if (p->kind == PIVOT_SERVER_CHANNELS) {
			if (!snap || sl->r1 < sl->r0) {
				gpu_text_draw_str("loading channels...", ZTD_FONT_REGULAR, 14.0,
					sl->x_off + ZMC_MARGIN, clip_top + 20.0, zmc.width - 2.0 * ZMC_MARGIN, true, sub_rgb, 1.0f);
				gpu_batch_scissor_pop();
				continue;
			}
			if (sl->squish_on) gpu_batch_push_squish(clip_top, clip_bot, g_vscroll.squish);
			for (int row = sl->r0; row <= sl->r1; row++) {
				int vi = row - sl->r0;
				const struct ztd_channel *c = &snap->gchans[row];
				double ry = sl->row_y[vi];
				double rh = sl->row_h[vi];
				double tx = sl->x_off + ZMC_MARGIN;
				double tw = zmc.width - 2.0 * ZMC_MARGIN;
				if (c->type == 4) {
					gpu_text_draw_str(c->name, ZTD_FONT_SEMIBOLD, 13.0, tx, ry + 14.0, tw, true, sub_rgb, 1.0f);
				} else {
					char lbl[140];
					if (c->type == 2) snprintf(lbl, sizeof(lbl), "%s", c->name);
					else snprintf(lbl, sizeof(lbl), "#%s", c->name);
					push_row_tilt_s(sl->tilt_on[vi], sl->x_off, ry, rh,
						sl->tilt_press[vi], sl->tilt_fx[vi], sl->tilt_fy[vi]);
					uint32_t title_rgb = (c->type == 2) ? sub_rgb : fg_rgb;
					if (c->topic[0]) {
						gpu_text_draw_str(lbl, ZTD_FONT_SEMILIGHT, 18.5, tx, ry + 7.0, tw, true, title_rgb, 1.0f);
						gpu_text_draw_str(c->topic, ZTD_FONT_REGULAR, 12.0, tx, ry + 32.0, tw, true, sub_rgb, 1.0f);
					} else if (c->type == 2) {
						gpu_text_draw_str(lbl, ZTD_FONT_SEMILIGHT, 18.5, tx, ry + 7.0, tw, true, title_rgb, 1.0f);
						gpu_text_draw_str("voice channel", ZTD_FONT_REGULAR, 12.0, tx, ry + 32.0, tw, true, sub_rgb, 1.0f);
					} else {
						gpu_text_draw_str(lbl, ZTD_FONT_SEMILIGHT, 18.5, tx, ry + 15.0, tw, true, title_rgb, 1.0f);
					}
					pop_row_tilt_s(sl->tilt_on[vi]);
				}
			}
			if (sl->squish_on) gpu_batch_pop_transform();
			gpu_batch_scissor_pop();
			continue;
		}

		if (!snap || sl->r1 < sl->r0) {
			gpu_batch_scissor_pop();
			continue;
		}
		if (sl->squish_on) gpu_batch_push_squish(clip_top, clip_bot, g_vscroll.squish);
		for (int row = sl->r0; row <= sl->r1; row++) {
			int vi = row - sl->r0;
			double row_y = sl->row_y[vi];
			double tx = sl->x_off + ZMC_MARGIN + 60.0;
			double tw_max = zmc.width - ZMC_MARGIN * 2.0 - 108.0;

			push_row_tilt_s(sl->tilt_on[vi], sl->x_off, row_y, PIV_ROW_H,
				sl->tilt_press[vi], sl->tilt_fx[vi], sl->tilt_fy[vi]);
			if (p->kind == PIVOT_MESSAGES && snap->dms) {
				const struct ztd_channel *c = &snap->dms[row];
				const char *title = c->name[0] ? c->name : (c->recipient_name[0] ? c->recipient_name : "Direct Message");
				const char *sub = c->last_msg_preview[0]
					? c->last_msg_preview
					: (c->type == 3 ? "group chat" : "direct message");
				gpu_text_draw_str(title, ZTD_FONT_SEMILIGHT, 19.0, tx, row_y + 12.0, tw_max, true, fg_rgb, 1.0f);
				gpu_text_draw_str(sub, ZTD_FONT_REGULAR, 12.5, tx, row_y + 38.0, tw_max, true, sub_rgb, 1.0f);
				if (c->last_message_id[0]) {
					char hhmm[16];
					format_msg_hhmm(NULL, c->last_message_id, hhmm, sizeof(hhmm));
					gpu_text_draw_str(hhmm, ZTD_FONT_REGULAR, 11.5, sl->x_off + zmc.width - ZMC_MARGIN - g_hhmm_w,
						row_y + 16.0, 0.0, false, sub_rgb, 1.0f);
				}
				if (sl->unread_bw[vi] > 0.0) {
					double bx = sl->x_off + zmc.width - ZMC_MARGIN - sl->unread_bw[vi];
					gpu_text_draw_str_centred(sl->unread_txt[vi], ZTD_FONT_SEMIBOLD, 11.0,
						bx + sl->unread_bw[vi] * 0.5, row_y + 38.0, 0xFFFFFFu, 1.0f);
				}
			} else if (p->kind == PIVOT_SERVERS && snap->guilds) {
				double gw = zmc.width - ZMC_MARGIN * 2.0 - 64.0;
				gpu_text_draw_str(snap->guilds[row].name, ZTD_FONT_SEMILIGHT, 19.0, tx, row_y + 20.0, gw, true, fg_rgb, 1.0f);
			} else if (p->kind == PIVOT_FRIENDS && snap->friends) {
				const struct ztd_user *u = &snap->friends[row];
				char name[96];
				display_name_pick(u->global_name, u->username, name, sizeof(name));
				double fw = zmc.width - ZMC_MARGIN * 2.0 - 64.0;
				const char *sub = u->last_msg_preview[0]
					? u->last_msg_preview
					: (u->custom_status[0] ? u->custom_status : (u->status[0] ? u->status : "offline"));
				gpu_text_draw_str(name, ZTD_FONT_SEMILIGHT, 19.0, tx, row_y + 12.0, fw, true, fg_rgb, 1.0f);
				gpu_text_draw_str(sub, ZTD_FONT_REGULAR, 12.5, tx, row_y + 38.0, fw, true, sub_rgb, 1.0f);
			}
			pop_row_tilt_s(sl->tilt_on[vi]);
		}
		for (int f = 0; f < sl->n_fb; f++) {
			const struct piv_fb_av *fb = &sl->fb_avs[f];
			push_row_tilt_s(fb->tilt_on, sl->x_off, fb->p_y, PIV_ROW_H, fb->tilt_press, fb->tilt_fx, fb->tilt_fy);
			gpu_text_draw_str_centred(fb->initial, ZTD_FONT_SEMIBOLD, 19.0, fb->cx, fb->cy - 11.0, 0xFFFFFFu, 1.0f);
			pop_row_tilt_s(fb->tilt_on);
		}
		if (sl->squish_on) gpu_batch_pop_transform();
		gpu_batch_scissor_pop();
	}
}

static void render_header(double live_pos, uint32_t fg_rgb) {
	ensure_label_metrics();
	int n = g_nav.count;
	if (n <= 0) return;

	double hh = piv_header_h();
	double lbl_sz = piv_lbl_size();
	double ly = zmc_landscape() ? 18.0 : 28.0;

	gpu_text_draw_str(ZEDCORD_APP_NAME, ZTD_FONT_SEMIBOLD, 12.0, ZMC_MARGIN, zmc_landscape() ? 4.0 : 9.0,
		zmc.width - 2.0 * ZMC_MARGIN, false, fg_rgb, 1.0f);

	int base_idx = mod_pos((int)floor(live_pos), n);
	double frac = live_pos - floor(live_pos);
	double span_step = g_lbl_w[base_idx] + PIV_LBL_GAP;
	double shift = g_lbl_x[base_idx] + frac * span_step;

	gpu_batch_scissor_push(0.0, 0.0, zmc.width, hh);
	for (int cyc = -1; cyc <= 2; cyc++) {
		for (int t = 0; t < n; t++) {
			double x = ZMC_MARGIN + cyc * g_lbl_cycle_w + g_lbl_x[t] - shift;
			if (x + g_lbl_w[t] <= 0.0 || x >= zmc.width) continue;
			double dist = fabs((double)t - live_pos);
			dist = fmod(dist, (double)n);
			if (dist > (double)n * 0.5) dist = (double)n - dist;
			double prox = fmax(0.0, 1.0 - dist);
			float alpha = (float)(0.36 + 0.64 * prox);
			gpu_text_draw_str(g_lbl_text[t], ZTD_FONT_LIGHT, lbl_sz, x, ly, 0.0, false, fg_rgb, alpha);
		}
	}
	gpu_batch_scissor_pop();
}

static int hit_header_pane(double x, double live_pos) {
	ensure_label_metrics();
	int n = g_nav.count;
	if (n <= 0) return -1;

	int base_idx = mod_pos((int)floor(live_pos), n);
	double frac = live_pos - floor(live_pos);
	double span_step = g_lbl_w[base_idx] + PIV_LBL_GAP;
	double shift = g_lbl_x[base_idx] + frac * span_step;

	for (int cyc = -1; cyc <= 2; cyc++) {
		for (int t = 0; t < n; t++) {
			double lx = ZMC_MARGIN + cyc * g_lbl_cycle_w + g_lbl_x[t] - shift;
			if (x >= lx - 6.0 && x <= lx + g_lbl_w[t] + 10.0) {
				return t;
			}
		}
	}
	return -1;
}

static void render_bottom_bar(const struct ztd_lists_snap *snap, uint32_t bg_rgb, uint32_t fg_rgb) {
	struct ui_bar_metrics bm;
	double usable_h = piv_usable_h();
	ui_bar_metrics(zmc.width, usable_h, &bm);
	struct piv_footer_layout fl;
	ui_pivot_footer_layout(zmc.width, usable_h, &fl);
	uint64_t now_us = platform_now_us();

	double shell_dy = 0.0;
	float shell_alpha = 1.0f;
	if (bottom_dock_active(&g_dock_anim)) {
		bottom_dock_shell_eval(&g_dock_anim, bm.bar_h, now_us, &shell_dy, &shell_alpha);
	}

	bool mnt_pressed = (g_footer_pressed_btn == 1);
	bool set_pressed = (g_footer_pressed_btn == 2);
	int unread = snap ? snap->mentions_unread : 0;

	gpu_batch_scissor_push(0.0, bm.bar_top, bm.bar_w, bm.bar_h);
	gpu_batch_rect(0.0, bm.bar_top + shell_dy, bm.bar_w, bm.bar_h, bm.bar_bg, shell_alpha);
	gpu_batch_rect(0.0, bm.bar_top + shell_dy, bm.bar_w, bm.divider_h, bm.divider_rgb, shell_alpha);

	double dy0 = 0.0, dy1 = 0.0, dy2 = 0.0;
	float a0 = 1.0f, a1 = 1.0f, a2 = 1.0f;
	if (bottom_dock_active(&g_dock_anim)) {
		bottom_dock_item_eval(&g_dock_anim, 0, 3, bm.bar_h, now_us, &dy0, &a0);
		bottom_dock_item_eval(&g_dock_anim, 1, 3, bm.bar_h, now_us, &dy1, &a1);
		bottom_dock_item_eval(&g_dock_anim, 2, 3, bm.bar_h, now_us, &dy2, &a2);
	}

	/* Mentions button (item 1) */
	gpu_batch_push_alpha(a1);
	wp81_circle_btn_draw(ICON_MENTIONS, fl.mnt_cx, fl.mnt_cy + dy1, 40.0, mnt_pressed, wp81_rgba(zmc.accent, 1.0f));
	if (unread > 0) {
		gpu_batch_sdf_circle(fl.mnt_cx + 13.0, fl.mnt_cy + dy1 - 13.0, 5.0, 0.0, zmc.accent, 1.0f);
	}
	gpu_batch_pop_alpha();

	/* Settings button (item 2) */
	gpu_batch_push_alpha(a2);
	wp81_circle_btn_draw(ICON_SETTINGS, fl.set_cx, fl.set_cy + dy2, 40.0, set_pressed, wp81_rgba(zmc.accent, 1.0f));
	gpu_batch_pop_alpha();

	/* User profile chip (item 0) */
	gpu_batch_push_alpha(a0);
	struct ztd_config cfg = config_snapshot();
	char name[96];
	display_name_pick(cfg.global_name, cfg.username, name, sizeof(name));
	const char *my_status = g_app.gateway_connected
		? (cfg.status[0] ? cfg.status : "online")
		: "offline";
	double av_y = bm.bar_top + 11.0 + dy0;
	float my_uv[4] = { 0, 0, 1, 1 };
	gpu_tex_t my_av = media_avatar_tex("avatars", cfg.user_id, cfg.avatar, my_uv);
	if (!my_av) {
		gpu_batch_sdf_circle(ZMC_MARGIN + 19.0, av_y + 19.0, 19.0, 0.0, zmc.accent, 1.0f);
	}
	gpu_batch_status_badge(my_status, ZMC_MARGIN, av_y, 38.0, bm.bar_bg);

	if (my_av) {
		gpu_batch_avatar_quad(my_av, my_uv[0], my_uv[1], my_uv[2], my_uv[3],
			ZMC_MARGIN, av_y, 38.0, true, 1.0f);
	}

	const char *st_line = g_app.gateway_connected
		? (cfg.custom_status[0] ? cfg.custom_status : (cfg.status[0] ? cfg.status : "online"))
		: (g_app.gateway_status[0] ? g_app.gateway_status : "connecting...");

	double text_max_w = fl.mnt_x - (ZMC_MARGIN + 48.0) - 6.0;
	if (text_max_w < 20.0) text_max_w = 20.0;
	gpu_text_draw_str(name, ZTD_FONT_SEMIBOLD, 14.5, ZMC_MARGIN + 48.0, bm.bar_top + 12.0 + dy0,
		text_max_w, true, fg_rgb, 1.0f);
	gpu_text_draw_str(st_line, ZTD_FONT_REGULAR, 11.5, ZMC_MARGIN + 48.0, bm.bar_top + 32.0 + dy0,
		text_max_w, true, 0x999999u, 1.0f);
	if (!my_av) {
		char init[8];
		pick_initial(name, init);
		gpu_text_draw_str_centred(init, ZTD_FONT_SEMIBOLD, 15.0, ZMC_MARGIN + 19.0, bm.bar_top + 21.0 + dy0, 0xFFFFFFu, 1.0f);
	}
	gpu_batch_pop_alpha();
	gpu_batch_scissor_pop();
}

static bool piv_ctx_menu_item_rect(int idx, double *x, double *y, double *w, double *h) {
	if (!g_menu_open || idx < 0 || idx >= g_menu_n_items) return false;
	if (x) *x = g_menu_x;
	if (y) *y = g_menu_y + (double)idx * g_menu_row_h;
	if (w) *w = g_menu_w;
	if (h) *h = g_menu_row_h;
	return true;
}

bool ui_pivot_has_context_menu(void) {
	return g_menu_open;
}

static void render_context_menu(uint32_t fg_rgb) {
	if (!g_menu_open || g_menu_n_items <= 0) return;
	uint64_t now_us = platform_now_us();
	double elapsed_ms = (double)(now_us - g_menu_start_us) / 1000.0;
	float deg = 0.0f, alpha = 1.0f;
	bool done = true;
	if (g_menu_anim) {
		wp81_swivel_eval(elapsed_ms, !g_menu_closing, &deg, &alpha, &done);
	} else if (g_menu_closing) {
		alpha = 0.0f;
	}

	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t card_bg = light ? 0xFFFFFFu : 0x1F1F1Fu;
	uint32_t bdr_rgb = light ? 0xB8B8B8u : 0x4A4A4Au;
	double menu_h = (double)g_menu_n_items * g_menu_row_h;

	gpu_batch_rect(0.0, 0.0, zmc.width, zmc.height, 0x000000u, 0.36f * alpha);

	gpu_batch_push_alpha(alpha);
	gpu_batch_push_swivel(g_menu_y, menu_h, (double)deg);
	gpu_batch_sdf_rect(g_menu_x, g_menu_y, g_menu_w, menu_h, 0.0, 0.0, card_bg, 1.0f);
	gpu_batch_sdf_rect(g_menu_x, g_menu_y, g_menu_w, menu_h, 0.0, 1.2, bdr_rgb, 1.0f);
	for (int i = 0; i < g_menu_n_items; i++) {
		double ix = 0.0, iy = 0.0, iw = 0.0, ih = 0.0;
		if (!piv_ctx_menu_item_rect(i, &ix, &iy, &iw, &ih)) continue;
		bool pressed = (i == g_menu_pressed_idx);
		if (pressed) {
			gpu_batch_rect(ix, iy, iw, ih, zmc.accent, 1.0f);
		} else if (i > 0) {
			gpu_batch_rect(ix + 12.0, iy, iw - 24.0, 1.0, bdr_rgb, 0.45f);
		}
		uint32_t text_rgb = pressed ? 0xFFFFFFu : fg_rgb;
		double ty = iy + (ih - 20.0) * 0.5;
		gpu_text_draw_str(g_menu_items[i].label, ZTD_FONT_SEMILIGHT, 17.5,
			ix + 16.0, ty, iw - 32.0, true, text_rgb, 1.0f);
	}
	gpu_batch_pop_transform();
	gpu_batch_pop_alpha();
}

static void close_context_menu(void) {
	if (!g_menu_open || g_menu_closing) return;
	g_menu_closing = true;
	g_menu_anim = true;
	g_menu_pressed_idx = -1;
	g_menu_down_outside = false;
	g_menu_start_us = platform_now_us();
	ztd_frame_sync();
}

static void open_context_menu_at(double x, double y, int pane_idx, const char *user_id,
	const char *ch_id, const char *title, const struct piv_menu_item *items, int n_items) {
	if (n_items <= 0) return;
	if (n_items > PIV_MENU_MAX_ITEMS) n_items = PIV_MENU_MAX_ITEMS;
	g_menu_open = true;
	g_menu_closing = false;
	g_menu_anim = true;
	g_menu_pressed_idx = -1;
	g_menu_down_outside = false;
	g_menu_start_us = platform_now_us();
	g_menu_n_items = n_items;
	memcpy(g_menu_items, items, (size_t)n_items * sizeof(items[0]));
	g_menu_pane_idx = pane_idx;
	snprintf(g_menu_user_id, sizeof(g_menu_user_id), "%s", user_id ? user_id : "");
	snprintf(g_menu_ch_id, sizeof(g_menu_ch_id), "%s", ch_id ? ch_id : "");
	g_menu_guild_id[0] = '\0';
	snprintf(g_menu_title, sizeof(g_menu_title), "%s", title ? title : "");

	struct ui_bar_metrics bm;
	ui_bar_metrics(zmc.width, piv_usable_h(), &bm);
	double safe_top = 12.0;
	double safe_bot = bm.bar_top - 8.0;
	double avail_h = safe_bot - safe_top;
	if (avail_h < 44.0) avail_h = 44.0;
	double row_h = PIV_MENU_ROW_H;
	if (row_h * (double)n_items > avail_h) {
		row_h = floor(avail_h / (double)n_items);
		if (row_h < 36.0) row_h = 36.0;
	}
	g_menu_row_h = row_h;

	g_menu_w = fmin(240.0, fmax(168.0, (double)zmc.width - 2.0 * ZMC_MARGIN));
	double mh = (double)n_items * g_menu_row_h;
	double mx = x - g_menu_w * 0.5;
	if (mx < ZMC_MARGIN) mx = ZMC_MARGIN;
	if (mx + g_menu_w > zmc.width - ZMC_MARGIN) mx = zmc.width - ZMC_MARGIN - g_menu_w;
	double max_y = safe_bot - mh;
	if (max_y < safe_top) max_y = safe_top;
	double my = y;
	if (my > max_y) my = y - mh;
	if (my > max_y) my = max_y;
	if (my < safe_top) my = safe_top;
	g_menu_x = mx;
	g_menu_y = my;
	ztd_frame_sync();
}

static void fire_long_press(uint64_t now_us) {
	g_lp_armed = false;
	touch_guard_fire_long_press(&g_tguard);
	wp81_tilt_release_all(now_us);
	set_snap_baseline(false);

	if (g_lp_is_header) {
		if (g_lp_pane_idx < 0 || g_lp_pane_idx >= g_nav.count) return;
		const struct pivot_pane *hp = &g_nav.panes[g_lp_pane_idx];
		if (!pivot_nav_is_dynamic(hp)) return;
		struct piv_menu_item items[2];
		int n_items = 0;
		if (hp->id[0]) {
			snprintf(items[n_items].label, sizeof(items[n_items].label), "Copy ID");
			items[n_items].act = PMENU_COPY_ID;
			n_items++;
		}
		snprintf(items[n_items].label, sizeof(items[n_items].label), "Close tab");
		items[n_items].act = PMENU_CLOSE_TAB;
		n_items++;
		zmc_haptic("hold");
		open_context_menu_at(g_lp_x, g_lp_y + 18.0, g_lp_pane_idx, "", hp->id, hp->title, items, n_items);
		return;
	}

	if (g_lp_pane_idx < 0 || g_lp_pane_idx >= g_nav.count) return;
	const struct pivot_pane *p = &g_nav.panes[g_lp_pane_idx];
	struct ztd_lists_snap *snap = async_snap_acquire_lists();
	if (!snap) return;

	char uid[32] = "";
	char cid[32] = "";
	char title[128] = "";
	if (p->kind == PIVOT_MESSAGES && snap->dms && g_lp_row >= 0 && g_lp_row < snap->n_dms) {
		const struct ztd_channel *c = &snap->dms[g_lp_row];
		snprintf(cid, sizeof(cid), "%s", c->id);
		snprintf(title, sizeof(title), "%s",
			c->name[0] ? c->name : (c->recipient_name[0] ? c->recipient_name : "Direct Message"));
		if (c->type == 1 && c->recipient_id[0]) {
			snprintf(uid, sizeof(uid), "%s", c->recipient_id);
		}
	} else if (p->kind == PIVOT_FRIENDS && snap->friends && g_lp_row >= 0 && g_lp_row < snap->n_friends) {
		const struct ztd_user *u = &snap->friends[g_lp_row];
		snprintf(uid, sizeof(uid), "%s", u->id);
		display_name_pick(u->global_name, u->username, title, sizeof(title));
		if (u->dm_channel_id[0]) {
			snprintf(cid, sizeof(cid), "%s", u->dm_channel_id);
		} else if (snap->dms) {
			for (int i = 0; i < snap->n_dms; i++) {
				if (strcmp(snap->dms[i].recipient_id, u->id) == 0) {
					snprintf(cid, sizeof(cid), "%s", snap->dms[i].id);
					break;
				}
			}
		}
	} else if (p->kind == PIVOT_SERVERS && snap->guilds && g_lp_row >= 0 && g_lp_row < snap->n_guilds) {
		const struct ztd_guild *g = &snap->guilds[g_lp_row];
		snprintf(cid, sizeof(cid), "%s", g->id);
		snprintf(title, sizeof(title), "%s", g->name);
	} else if (p->kind == PIVOT_SERVER_CHANNELS && snap->gchans && g_lp_row >= 0 && g_lp_row < snap->n_gchans) {
		const struct ztd_channel *c = &snap->gchans[g_lp_row];
		snprintf(cid, sizeof(cid), "%s", c->id);
		snprintf(title, sizeof(title), "%s", c->name);
	}
	async_snap_release_lists(snap);

	struct piv_menu_item items[PIV_MENU_MAX_ITEMS];
	int n_items = 0;
	if (uid[0] && (p->kind == PIVOT_MESSAGES || p->kind == PIVOT_FRIENDS)) {
		snprintf(items[n_items].label, sizeof(items[n_items].label), "View Profile");
		items[n_items].act = PMENU_VIEW_PROFILE;
		n_items++;
	}
	if ((cid[0] || uid[0]) && (p->kind == PIVOT_MESSAGES || p->kind == PIVOT_FRIENDS)) {
		snprintf(items[n_items].label, sizeof(items[n_items].label), "Message");
		items[n_items].act = PMENU_OPEN_CHAT;
		n_items++;
	}
	if (uid[0] || cid[0]) {
		snprintf(items[n_items].label, sizeof(items[n_items].label), "Copy ID");
		items[n_items].act = PMENU_COPY_ID;
		n_items++;
	}
	if (n_items > 0) {
		zmc_haptic("hold");
		open_context_menu_at(g_lp_x, g_lp_y, g_lp_pane_idx, uid, cid, title, items, n_items);
	}
}

void ui_pivot_render(void) {
	ensure_nav();
	struct ztd_lists_snap *snap = async_snap_acquire_lists();
	uint32_t bg_rgb = zmc_bg_color();
	uint32_t fg_rgb = zmc_fg_color();
	double clip_top = piv_header_h();
	bool active_chat = ui_pivot_active_is_chat();
	double usable_h = piv_usable_h();
	double comp_h = active_chat ? ui_chat_composer_overlay_h() : ZTD_BOTTOM_BAR_H;
	double clip_bot = usable_h - comp_h;
	double live_pos = (double)g_nav.active_idx - g_piv_offset / fmax(1.0, (double)zmc.width);

	if (clip_bot > clip_top && g_nav.count > 0) {
		struct piv_slice slices[2];
		int n_slices = 1;
		slices[0].pane_idx = g_nav.active_idx;
		slices[0].x_off = g_piv_offset;
		slices[0].is_primary = true;
		if (fabs(g_piv_offset) > 0.5 && g_nav.count > 1) {
			n_slices = 2;
			if (g_prev_neighbor_idx >= 0 && g_prev_neighbor_idx < g_nav.count &&
			    g_prev_neighbor_idx != g_nav.active_idx) {
				slices[1].pane_idx = g_prev_neighbor_idx;
				slices[1].x_off = (g_piv_offset > 0.0)
					? (g_piv_offset - zmc.width)
					: (g_piv_offset + zmc.width);
			} else if (g_piv_offset < 0.0) {
				slices[1].pane_idx = mod_pos(g_nav.active_idx + 1, g_nav.count);
				slices[1].x_off = g_piv_offset + zmc.width;
			} else {
				slices[1].pane_idx = mod_pos(g_nav.active_idx - 1, g_nav.count);
				slices[1].x_off = g_piv_offset - zmc.width;
			}
			slices[1].is_primary = false;
		}
		gpu_batch_scissor_push(0.0, clip_top, zmc.width, clip_bot - clip_top);
		draw_pane_slices(snap, slices, n_slices, clip_top, clip_bot, bg_rgb, fg_rgb);
		gpu_batch_scissor_pop();
	}

	render_header(live_pos, fg_rgb);
	enum bottom_dock_kind vis_dock = bottom_dock_visible_kind(&g_dock_anim);
	if (!bottom_dock_active(&g_dock_anim)) {
		vis_dock = active_chat ? DOCK_COMPOSER : DOCK_FOOTER;
	}
	if (vis_dock == DOCK_COMPOSER || vis_dock == DOCK_VOICE_REC) {
		ui_chat_render_composer_bar(usable_h);
	} else if (vis_dock == DOCK_FOOTER) {
		render_bottom_bar(snap, bg_rgb, fg_rgb);
	}
	render_context_menu(fg_rgb);
	if (!active_chat && g_piv_toast[0] && platform_now_ms() < g_piv_toast_until_ms) {
		double ty = clip_bot - 42.0;
		gpu_batch_sdf_rect(ZMC_MARGIN, ty, zmc.width - 2.0 * ZMC_MARGIN, 34.0, 0.0, 0.0, zmc.accent, 1.0f);
		gpu_text_draw_str(g_piv_toast, ZTD_FONT_SEMIBOLD, 12.0, ZMC_MARGIN + 10.0, ty + 9.0,
			zmc.width - 2.0 * ZMC_MARGIN - 20.0, true, 0xFFFFFFu, 1.0f);
	}
	if (snap) async_snap_release_lists(snap);
}

bool ui_pivot_wants_frame(void) {
	ensure_nav();
	if (ztd_nav_page() != GPU_PAGE_PIVOT || ui_boards_covers_screen()) return false;
	if (ui_pivot_active_is_chat() && ui_chat_wants_frame()) return true;
	return g_dragging ||
	       g_piv_snapping ||
	       g_vscroll.flinging ||
	       (!g_dragging && fabs(g_vscroll.squish) > 0.001) ||
	       wp81_tilt_any_active() ||
	       g_lp_armed ||
	       g_menu_anim ||
	       bottom_dock_active(&g_dock_anim);
}

void ui_pivot_step_frame(void) {
	ensure_nav();
	if (ztd_nav_page() != GPU_PAGE_PIVOT || ui_boards_covers_screen()) {
		g_piv_snapping = false;
		g_vscroll.flinging = false;
		g_lp_armed = false;
		set_snap_baseline(false);
		perf_mark_steady_scroll(false);
		return;
	}
	uint64_t now_us = platform_now_us();
	double dt_s = (g_step_us > 0 && now_us > g_step_us)
		? (double)(now_us - g_step_us) / 1000000.0
		: 0.016;
	if (dt_s < 0.001) dt_s = 0.001;
	else if (dt_s > 0.05) dt_s = 0.05;
	g_step_us = now_us;

	if (g_lp_armed && (now_us >= g_lp_start_us) &&
	    (now_us - g_lp_start_us >= PIV_LONG_PRESS_US)) {
		fire_long_press(now_us);
	}

	if (g_piv_snapping) {
		double t = (double)(now_us - g_piv_snap_start_us) / (WP81_PIVOT_SNAP_MS * 1000.0);
		if (t >= 1.0) {
			g_piv_snapping = false;
			int old_idx = g_nav.active_idx;
			enum pivot_pane_kind old_k = (old_idx >= 0 && old_idx < g_nav.count)
				? g_nav.panes[old_idx].kind : PIVOT_MESSAGES;
			if (g_piv_snap_step != 0 && g_nav.count > 0) {
				store_vscroll_to_active();
				g_nav.active_idx = mod_pos(g_nav.active_idx + g_piv_snap_step, g_nav.count);
				dismiss_chat_overlays_if_leaving_chat(old_k, g_nav.panes[g_nav.active_idx].kind);
				sync_active_pane_context(g_nav.active_idx, false);
				sync_dock_for_active(true);
			}
			g_piv_offset = 0.0;
			g_piv_snap_step = 0;
			g_prev_neighbor_idx = -1;
		} else {
			double e = wp81_quintic_out(t);
			g_piv_offset = g_piv_snap_from + (g_piv_snap_to - g_piv_snap_from) * e;
		}
	}
	bottom_dock_step(&g_dock_anim, now_us);

	const struct pivot_pane *active_p = pivot_nav_active(&g_nav);
	if (active_p && !pane_kind_is_chat(active_p->kind)) {
		if (g_vscroll.flinging || (!g_dragging && fabs(g_vscroll.squish) > 0.001)) {
			struct ztd_lists_snap *snap = async_snap_acquire_lists();
			g_vscroll.max_offset = max_scroll_for_pane(snap, active_p);
			async_snap_release_lists(snap);
			scroll_state_step(&g_vscroll, dt_s, dpi_scale_f());
			store_vscroll_to_active();
			if (!g_vscroll.flinging && !g_dragging) set_snap_baseline(false);
		}
	} else if (ui_pivot_active_is_chat()) {
		ui_chat_step_frame();
	}

	wp81_tilt_step(now_us);

	if (g_menu_anim) {
		double elapsed_ms = (double)(now_us - g_menu_start_us) / 1000.0;
		float deg = 0.0f, alpha = 1.0f;
		bool done = false;
		wp81_swivel_eval(elapsed_ms, !g_menu_closing, &deg, &alpha, &done);
		if (done) {
			g_menu_anim = false;
			if (g_menu_closing) {
				g_menu_open = false;
				g_menu_closing = false;
			}
		}
	}

	perf_mark_steady_scroll(g_vscroll.flinging || g_dragging || g_piv_snapping);
}

static void activate_list_row(int pane_idx, int row) {
	if (pane_idx < 0 || pane_idx >= g_nav.count || row < 0) return;
	struct ztd_lists_snap *snap = async_snap_acquire_lists();
	if (!snap) return;
	const struct pivot_pane *p = &g_nav.panes[pane_idx];

	if (p->kind == PIVOT_MESSAGES && row < snap->n_dms && snap->dms) {
		char cid[32], title[128];
		snprintf(cid, sizeof(cid), "%s", snap->dms[row].id);
		snprintf(title, sizeof(title), "%s",
			snap->dms[row].name[0] ? snap->dms[row].name : snap->dms[row].recipient_name);
		async_snap_release_lists(snap);
		zmc_haptic("click");
		ui_pivot_open_dm_pane(cid, title);
		return;
	}
	if (p->kind == PIVOT_SERVERS && row < snap->n_guilds && snap->guilds) {
		char gid[32], gname[128];
		snprintf(gid, sizeof(gid), "%s", snap->guilds[row].id);
		snprintf(gname, sizeof(gname), "%s", snap->guilds[row].name);
		async_snap_release_lists(snap);
		zmc_haptic("click");
		ui_pivot_open_server_pane(gid, gname);
		return;
	}
	if (p->kind == PIVOT_SERVER_CHANNELS && snap->gchans && row < snap->n_gchans) {
		const struct ztd_channel *c = &snap->gchans[row];
		if (c->type == 4 || c->type == 2) {
			async_snap_release_lists(snap);
			return;
		}
		char gid[32], gname[128], cid[32], ctitle[128];
		snprintf(gid, sizeof(gid), "%s", p->id);
		snprintf(gname, sizeof(gname), "%s", p->title);
		snprintf(cid, sizeof(cid), "%s", c->id);
		snprintf(ctitle, sizeof(ctitle), "%s", c->name);
		async_snap_release_lists(snap);
		zmc_haptic("click");
		ui_pivot_open_channel_pane(gid, gname, cid, ctitle);
		return;
	}
	if (p->kind == PIVOT_FRIENDS && row < snap->n_friends && snap->friends) {
		const struct ztd_user *u = &snap->friends[row];
		char dm_id[32] = "";
		char title[128] = "";
		display_name_pick(u->global_name, u->username, title, sizeof(title));
		if (u->dm_channel_id[0]) {
			snprintf(dm_id, sizeof(dm_id), "%s", u->dm_channel_id);
		} else if (snap->dms) {
			for (int i = 0; i < snap->n_dms; i++) {
				if (strcmp(snap->dms[i].recipient_id, u->id) == 0) {
					snprintf(dm_id, sizeof(dm_id), "%s", snap->dms[i].id);
					break;
				}
			}
		}
		async_snap_release_lists(snap);
		zmc_haptic("tap");
		if (dm_id[0]) ui_pivot_open_dm_pane(dm_id, title);
		return;
	}
	async_snap_release_lists(snap);
}

static int hit_menu_item(double x, double y) {
	for (int i = 0; i < g_menu_n_items; i++) {
		double ix = 0.0, iy = 0.0, iw = 0.0, ih = 0.0;
		if (piv_ctx_menu_item_rect(i, &ix, &iy, &iw, &ih)) {
			if (x >= ix && x <= ix + iw && y >= iy && y <= iy + ih) return i;
		}
	}
	return -1;
}

static bool handle_menu_touch(int phase, int id, double x, double y) {
	if (g_menu_closing) return true;
	if (phase == 0) {
		int hit = hit_menu_item(x, y);
		g_menu_pressed_idx = hit;
		g_menu_down_outside = (hit < 0);
		g_menu_down_x = x;
		g_menu_down_y = y;
		ztd_frame_sync();
		return true;
	}
	if (phase == 1) {
		if (g_menu_pressed_idx >= 0) {
			int hit = hit_menu_item(x, y);
			if (hit != g_menu_pressed_idx) {
				g_menu_pressed_idx = -1;
				ztd_frame_sync();
			}
		}
		return true;
	}
	if (phase == 3) {
		g_menu_pressed_idx = -1;
		g_menu_down_outside = false;
		ztd_frame_sync();
		return true;
	}
	/* phase == 2: use tracked coords so (0, 0) lifts never misfire */
	float lx = 0.0f, ly = 0.0f;
	double ux = x, uy = y;
	if (input_resampler_last_pos(ztd_global_resampler(), id, &lx, &ly)) {
		ux = (double)lx;
		uy = (double)ly;
	}
	int pressed = g_menu_pressed_idx;
	bool down_out = g_menu_down_outside;
	g_menu_pressed_idx = -1;
	g_menu_down_outside = false;

	int hit = hit_menu_item(ux, uy);
	double dist = hypot(ux - g_menu_down_x, uy - g_menu_down_y);
	if (pressed >= 0 && hit == pressed && pressed < g_menu_n_items && dist <= (double)INPUT_SLOP_DP + 16.0) {
		enum piv_menu_act act = g_menu_items[pressed].act;
		char uid[32], cid[32], gid[32], title[128], id_copy[32];
		int pidx = g_menu_pane_idx;
		snprintf(uid, sizeof(uid), "%s", g_menu_user_id);
		snprintf(cid, sizeof(cid), "%s", g_menu_ch_id);
		snprintf(gid, sizeof(gid), "%s", g_menu_guild_id);
		snprintf(title, sizeof(title), "%s", g_menu_title);
		snprintf(id_copy, sizeof(id_copy), "%s", uid[0] ? uid : (cid[0] ? cid : gid));
		close_context_menu();
		zmc_haptic("click");
		if (act == PMENU_VIEW_PROFILE && uid[0]) {
			ui_profile_card_open(uid, gid);
		} else if (act == PMENU_OPEN_CHAT) {
			if (cid[0]) ui_pivot_open_dm_pane(cid, title);
			else if (uid[0]) rest_open_dm_async(uid, title);
		} else if (act == PMENU_COPY_ID) {
			if (id_copy[0]) {
				platform_copy_text(id_copy);
				ui_chat_set_toast("copied ID");
				piv_set_toast("copied ID");
			}
		} else if (act == PMENU_CLOSE_TAB) {
			if (pidx >= 0 && pidx < g_nav.count) {
				const struct pivot_pane *old_p = pivot_nav_active(&g_nav);
				enum pivot_pane_kind old_k = old_p ? old_p->kind : PIVOT_MESSAGES;
				if (pivot_nav_close_pane(&g_nav, pidx)) {
					g_lbl_dirty = true;
					const struct pivot_pane *np = pivot_nav_active(&g_nav);
					if (np) dismiss_chat_overlays_if_leaving_chat(old_k, np->kind);
					sync_active_pane_context(g_nav.active_idx, true);
					sync_dock_for_active(true);
					g_piv_offset = 0.0;
					g_piv_snapping = false;
					g_prev_neighbor_idx = -1;
				}
			}
		}
		return true;
	}
	if (down_out && hit < 0) {
		close_context_menu();
	} else {
		ztd_frame_sync();
	}
	return true;
}

bool ui_pivot_touch(int phase, int id, double x, double y, uint32_t time) {
	ensure_nav();
	uint64_t now_us = platform_now_us();
	int64_t now_ns = input_mono_ns();
	float scale = dpi_scale_f();

	if (g_menu_open) {
		return handle_menu_touch(phase, id, x, y);
	}

	if (phase == 0) {
		g_touch_in_composer = false;
		g_composer_touch_id = -1;
		g_touch_in_bar = false;
		g_chat_touch_active = false;
	}

	bool active_chat = ui_pivot_active_is_chat();
	double usable_h = piv_usable_h();
	double clip_top = piv_header_h();
	struct ui_bar_metrics bm;
	ui_bar_metrics(zmc.width, usable_h, &bm);
	struct piv_footer_layout fl;
	ui_pivot_footer_layout(zmc.width, usable_h, &fl);
	double comp_h = active_chat ? ui_chat_composer_overlay_h() : ZTD_BOTTOM_BAR_H;
	double comp_top = usable_h - comp_h;
	double clip_bot = comp_top;

	if (bottom_dock_touch_locked(&g_dock_anim) && y >= comp_top && !g_touch_in_bar && !g_touch_in_composer) {
		return true;
	}

	double bcx = 0.0, bcy = 0.0, bcw = 0.0, bch = 0.0;
	bool in_banner_close = active_chat && ui_chat_banner_close_rect(usable_h, &bcx, &bcy, &bcw, &bch) &&
		(x >= bcx && x <= bcx + bcw && y >= bcy && y <= bcy + bch);
	if (phase == 0 && active_chat && (y >= comp_top || in_banner_close)) {
		bool r = ui_chat_touch_composer_bar(phase, id, x, y, time, usable_h);
		if (r && !ui_picker_is_open() && ztd_nav_page() == GPU_PAGE_PIVOT) {
			g_touch_in_composer = true;
			g_composer_touch_id = id;
		}
		return r;
	}
	if (g_touch_in_composer) {
		if (!active_chat || id != g_composer_touch_id) {
			g_touch_in_composer = false;
			g_composer_touch_id = -1;
		} else {
			bool r = ui_chat_touch_composer_bar(phase, id, x, y, time, usable_h);
			if (phase == 2 || phase == 3 || !r || ui_picker_is_open() || ztd_nav_page() != GPU_PAGE_PIVOT) {
				g_touch_in_composer = false;
				g_composer_touch_id = -1;
			}
			return r;
		}
	}

	if (phase == 0 && !active_chat && y >= fl.bar_y) {
		g_touch_in_bar = true;
		g_drag_id = id;
		if (x >= fl.mnt_x && x <= fl.mnt_x + fl.mnt_w && y >= fl.mnt_y && y <= fl.mnt_y + fl.mnt_h) {
			g_footer_pressed_btn = 1;
		} else if (x >= fl.set_x && x <= fl.set_x + fl.set_w && y >= fl.set_y && y <= fl.set_y + fl.set_h) {
			g_footer_pressed_btn = 2;
		} else {
			g_footer_pressed_btn = 0;
		}
		ztd_frame_sync();
		return true;
	}
	if (g_touch_in_bar) {
		if (id != g_drag_id) return true;
		if (phase == 1) {
			int cur = 0;
			if (x >= fl.mnt_x && x <= fl.mnt_x + fl.mnt_w && y >= fl.mnt_y && y <= fl.mnt_y + fl.mnt_h) cur = 1;
			else if (x >= fl.set_x && x <= fl.set_x + fl.set_w && y >= fl.set_y && y <= fl.set_y + fl.set_h) cur = 2;
			if (cur != g_footer_pressed_btn) {
				g_footer_pressed_btn = cur;
				ztd_frame_sync();
			}
			return true;
		}
		float lx = 0.0f, ly = 0.0f;
		double ux = x, uy = y;
		if (input_resampler_last_pos(ztd_global_resampler(), id, &lx, &ly)) {
			ux = (double)lx;
			uy = (double)ly;
		}
		int pressed = g_footer_pressed_btn;
		g_touch_in_bar = false;
		g_footer_pressed_btn = 0;
		if (phase == 2) {
			bool in_mnt = (ux >= fl.mnt_x && ux <= fl.mnt_x + fl.mnt_w && uy >= fl.mnt_y && uy <= fl.mnt_y + fl.mnt_h);
			bool in_set = (ux >= fl.set_x && ux <= fl.set_x + fl.set_w && uy >= fl.set_y && uy <= fl.set_y + fl.set_h);
			if (pressed == 2 && in_set) {
				zmc_haptic("tap");
				rest_fetch_my_profile_async();
				ztd_nav_go(GPU_PAGE_SETTINGS, 1);
			} else if (pressed == 1 && in_mnt) {
				zmc_haptic("tap");
				rest_fetch_mentions_async();
				async_db_mentions_mark_read();
				ztd_nav_go(GPU_PAGE_MENTIONS, 1);
			}
		}
		ztd_frame_sync();
		return true;
	}

	if (phase == 0) {
		if (g_piv_snapping) {
			g_piv_snapping = false;
			if (g_piv_snap_step != 0 && g_nav.count > 0 && fabs(g_piv_offset) > zmc.width * 0.5) {
				int old_idx = g_nav.active_idx;
				enum pivot_pane_kind old_k = g_nav.panes[old_idx].kind;
				store_vscroll_to_active();
				g_nav.active_idx = mod_pos(g_nav.active_idx + g_piv_snap_step, g_nav.count);
				dismiss_chat_overlays_if_leaving_chat(old_k, g_nav.panes[g_nav.active_idx].kind);
				sync_active_pane_context(g_nav.active_idx, false);
				g_piv_offset += (g_piv_snap_step > 0 ? (double)zmc.width : -(double)zmc.width);
			}
			g_piv_snap_step = 0;
			g_prev_neighbor_idx = -1;
		}

		active_chat = ui_pivot_active_is_chat();
		comp_h = active_chat ? ui_chat_composer_overlay_h() : ZTD_BOTTOM_BAR_H;
		clip_bot = usable_h - comp_h;

		scroll_state_down(&g_vscroll, id, (float)(x * scale), (float)(y * scale), scale);
		touch_guard_down(&g_tguard, id);

		g_dragging = true;
		media_set_touch_active(true);
		g_drag_id = id;
		g_drag_axis = 0;
		g_down_x = g_last_x = x;
		g_down_y = g_last_y = y;
		g_down_off = g_piv_offset;
		g_down_scroll = g_vscroll.offset;
		g_vel_x = 0.0;
		g_last_t = time;
		g_moved = false;
		g_lp_armed = false;
		g_chat_touch_active = false;
		set_snap_baseline(false);

		if (y < clip_top) {
			double live_pos = (double)g_nav.active_idx - g_piv_offset / fmax(1.0, (double)zmc.width);
			int hidx = hit_header_pane(x, live_pos);
			if (hidx >= 0 && pivot_nav_is_dynamic(&g_nav.panes[hidx])) {
				g_lp_armed = true;
				g_lp_id = id;
				g_lp_start_us = now_us;
				g_lp_is_header = true;
				g_lp_pane_idx = hidx;
				g_lp_row = -1;
				g_lp_x = x;
				g_lp_y = y;
			}
		} else if (active_chat && y < clip_bot) {
			g_chat_touch_active = true;
			ui_chat_touch_embedded(phase, id, x, y, time, clip_top, clip_bot);
		} else if (!active_chat && y >= clip_top && y < clip_bot && g_nav.count > 0) {
			const struct pivot_pane *p = &g_nav.panes[g_nav.active_idx];
			double ly = y - clip_top + g_vscroll.offset;
			struct ztd_lists_snap *snap = async_snap_acquire_lists();
			int row = -1;
			double row_y = clip_top;
			double row_h = PIV_ROW_H;
			bool interactive = false;
			if (p->kind == PIVOT_SERVER_CHANNELS) {
				row = gchan_hit_row(snap, ly);
				if (row >= 0 && snap && snap->gchans && snap->gchans[row].type != 4 && snap->gchans[row].type != 2) {
					interactive = true;
					double yy = 0.0;
					for (int i = 0; i < row; i++) yy += (snap->gchans[i].type == 4) ? PIV_GCHAN_CAT_H : PIV_GCHAN_ROW_H;
					row_y = clip_top + yy - g_vscroll.offset;
					row_h = PIV_GCHAN_ROW_H;
				}
			} else {
				int n = pane_item_count(snap, p);
				row = (int)(ly / PIV_ROW_H);
				if (row >= 0 && row < n) {
					interactive = true;
					row_y = clip_top + row * PIV_ROW_H - g_vscroll.offset;
				}
			}
			async_snap_release_lists(snap);
			if (interactive) {
				float fx = (float)fmax(0.0, fmin(1.0, x / fmax(1.0, (double)zmc.width)));
				float fy = (float)fmax(0.0, fmin(1.0, (y - row_y) / fmax(1.0, row_h)));
				wp81_tilt_begin(row_tilt_tag(g_nav.active_idx, row), 0.0f, (float)row_y,
					(float)zmc.width, (float)row_h, fx, fy, now_us);
				if (p->kind == PIVOT_MESSAGES || p->kind == PIVOT_FRIENDS ||
				    p->kind == PIVOT_SERVERS || p->kind == PIVOT_SERVER_CHANNELS) {
					g_lp_armed = true;
					g_lp_id = id;
					g_lp_start_us = now_us;
					g_lp_is_header = false;
					g_lp_pane_idx = g_nav.active_idx;
					g_lp_row = row;
					g_lp_x = x;
					g_lp_y = y;
				}
			}
		}

		perf_mark_steady_scroll(true);
		ztd_frame_sync();
		return true;
	}

	if (!g_dragging || id != g_drag_id) return true;

	if (phase == 1) {
		double dx = x - g_down_x;
		double dy = y - g_down_y;
		double step_dy = y - g_last_y;
		double dt_ms = (time > g_last_t) ? (double)(time - g_last_t) : 16.0;
		if (dt_ms < 4.0) dt_ms = 4.0;
		else if (dt_ms > 80.0) dt_ms = 80.0;

		if (touch_guard_is_consumed(&g_tguard, id)) {
			g_last_x = x;
			g_last_y = y;
			g_last_t = time;
			return true;
		}

		if (g_drag_axis == 0 && (fabs(dx) > INPUT_SLOP_DP || fabs(dy) > INPUT_SLOP_DP)) {
			g_moved = true;
			g_lp_armed = false;
			wp81_tilt_release_all(now_us);
			bool prefer_horiz = (fabs(dx) >= fabs(dy) * 0.9 || g_down_y < clip_top);
			g_drag_axis = prefer_horiz ? 1 : 2;
			if (g_drag_axis == 1 && g_chat_touch_active) {
				ui_chat_touch_embedded(3, id, x, y, time, clip_top, clip_bot);
				g_chat_touch_active = false;
				media_set_touch_active(true);
			}
		}

		if (g_drag_axis == 1) {
			set_snap_baseline(false);
			double iv = ((x - g_last_x) / dt_ms) * 1000.0;
			g_vel_x = g_vel_x * 0.35 + iv * 0.65;
			double off = g_down_off + dx;
			if (g_nav.count > 1) {
				while (off <= -(double)zmc.width) {
					store_vscroll_to_active();
					enum pivot_pane_kind old_k = g_nav.panes[g_nav.active_idx].kind;
					g_nav.active_idx = mod_pos(g_nav.active_idx + 1, g_nav.count);
					dismiss_chat_overlays_if_leaving_chat(old_k, g_nav.panes[g_nav.active_idx].kind);
					sync_active_pane_context(g_nav.active_idx, false);
					off += (double)zmc.width;
					g_down_off += (double)zmc.width;
				}
				while (off >= (double)zmc.width) {
					store_vscroll_to_active();
					enum pivot_pane_kind old_k = g_nav.panes[g_nav.active_idx].kind;
					g_nav.active_idx = mod_pos(g_nav.active_idx - 1, g_nav.count);
					dismiss_chat_overlays_if_leaving_chat(old_k, g_nav.panes[g_nav.active_idx].kind);
					sync_active_pane_context(g_nav.active_idx, false);
					off -= (double)zmc.width;
					g_down_off -= (double)zmc.width;
				}
			} else {
				off = 0.0;
			}
			g_piv_offset = off;
			ztd_frame_sync();
		} else if (g_drag_axis == 2) {
			if (active_chat && g_chat_touch_active) {
				set_snap_baseline(false);
				ui_chat_touch_embedded(phase, id, x, y, time, clip_top, clip_bot);
			} else if (!active_chat) {
				double dy_px = step_dy * scale;
				set_snap_baseline(fabs(dy_px) < 4.0);
				input_drag_trace_log(dt_ms, -dy_px, input_resampler_raw_count_and_reset(ztd_global_resampler()));

				double s = g_down_scroll - dy;
				struct ztd_lists_snap *snap = async_snap_acquire_lists();
				double ms = max_scroll_for_pane(snap, pivot_nav_active(&g_nav));
				async_snap_release_lists(snap);
				if (s < 0.0) {
					g_vscroll.squish = fmin(1.0, -s / 180.0);
					s = 0.0;
				} else if (s > ms) {
					g_vscroll.squish = fmax(-1.0, -(s - ms) / 180.0);
					s = ms;
				} else {
					g_vscroll.squish = 0.0;
				}
				g_vscroll.offset = s;
				store_vscroll_to_active();
				ztd_frame_sync();
			}
		} else if (active_chat && g_chat_touch_active) {
			ui_chat_touch_embedded(phase, id, x, y, time, clip_top, clip_bot);
		}

		g_last_x = x;
		g_last_y = y;
		g_last_t = time;
		return true;
	}

	g_dragging = false;
	media_set_touch_active(false);
	g_lp_armed = false;
	set_snap_baseline(false);
	wp81_tilt_release_all(now_us);

	if (touch_guard_handle_up_or_cancel(&g_tguard, id)) {
		if (g_chat_touch_active) {
			ui_chat_touch_embedded(3, id, x, y, time, clip_top, clip_bot);
			g_chat_touch_active = false;
		}
		perf_mark_steady_scroll(false);
		ztd_frame_sync();
		return true;
	}

	if (g_chat_touch_active) {
		ui_chat_touch_embedded(phase, id, x, y, time, clip_top, clip_bot);
		g_chat_touch_active = false;
		if (g_drag_axis != 1) {
			perf_mark_steady_scroll(false);
			ztd_frame_sync();
			return true;
		}
	}

	if (g_drag_axis == 1 && g_nav.count > 1) {
		double thr = zmc.width * 0.25;
		int step = 0;
		if (g_piv_offset < -thr || g_vel_x < -300.0) step = 1;
		else if (g_piv_offset > thr || g_vel_x > 300.0) step = -1;
		start_piv_snap(step);
		return true;
	}

	if (g_drag_axis == 2 && !active_chat) {
		float rel_v_dp = -input_resampler_release_velocity(ztd_global_resampler(), true, 1.0f);
		scroll_state_up(&g_vscroll, rel_v_dp, now_ns, scale);
		if (g_vscroll.flinging) {
			perf_mark_steady_scroll(true);
			ztd_frame_sync();
			return true;
		}
	}

	perf_mark_steady_scroll(false);
	ztd_frame_sync();

	if (phase == 2 && !g_moved) {
		if (g_down_y < clip_top) {
			double live_pos = (double)g_nav.active_idx - g_piv_offset / fmax(1.0, (double)zmc.width);
			int hidx = hit_header_pane(g_down_x, live_pos);
			if (hidx >= 0 && hidx != g_nav.active_idx) {
				int prev_idx = g_nav.active_idx;
				enum pivot_pane_kind prev_k = g_nav.panes[prev_idx].kind;
				int n = g_nav.count;
				int fwd = mod_pos(hidx - prev_idx, n);
				int bwd = mod_pos(prev_idx - hidx, n);
				store_vscroll_to_active();
				g_nav.active_idx = hidx;
				sync_active_pane_context(hidx, true);
				sync_dock_for_active(true);
				start_glide_to_active(prev_idx, prev_k, fwd <= bwd);
			}
			return true;
		}
		if (!active_chat && g_down_y >= clip_top && g_down_y < clip_bot) {
			const struct pivot_pane *p = &g_nav.panes[g_nav.active_idx];
			double ly = g_down_y - clip_top + g_vscroll.offset;
			int row = -1;
			if (p->kind == PIVOT_SERVER_CHANNELS) {
				struct ztd_lists_snap *snap = async_snap_acquire_lists();
				row = gchan_hit_row(snap, ly);
				async_snap_release_lists(snap);
			} else {
				row = (int)(ly / PIV_ROW_H);
			}
			if (row >= 0) activate_list_row(g_nav.active_idx, row);
		}
	}
	return true;
}

void ui_pivot_on_enter(void) {
	ensure_nav();
	reset_pivot_touch_state();
	g_lbl_dirty = true;
	ensure_label_metrics();
	set_snap_baseline(false);
	ztd_frame_sync();
}

void ui_pivot_on_leave(void) {
	g_vscroll.flinging = false;
	g_piv_snapping = false;
	g_dragging = false;
	media_set_touch_active(false);
	g_lp_armed = false;
	reset_pivot_touch_state();
	set_snap_baseline(false);
	wp81_tilt_release_all(platform_now_us());
	perf_mark_steady_scroll(false);
}

void ui_pivot_resized(void) {
	g_lbl_dirty = true;
	g_lbl_scale = 0;
	g_lbl_cycle_w = 0.0;
	ztd_frame_sync();
}

bool ui_pivot_back(void) {
	ensure_nav();
	reset_pivot_touch_state();
	if (g_menu_open) {
		close_context_menu();
		return true;
	}
	int prev_idx = g_nav.active_idx;
	enum pivot_pane_kind prev_k = (prev_idx >= 0 && prev_idx < g_nav.count)
		? g_nav.panes[prev_idx].kind : PIVOT_MESSAGES;

	store_vscroll_to_active();
	if (pivot_nav_back(&g_nav)) {
		sync_active_pane_context(g_nav.active_idx, true);
		sync_dock_for_active(true);
		start_glide_to_active(prev_idx, prev_k, false);
		return true;
	}
	int msg_idx = pivot_nav_find_pane(&g_nav, PIVOT_MESSAGES, NULL);
	if (msg_idx >= 0 && g_nav.active_idx != msg_idx) {
		g_nav.active_idx = msg_idx;
		sync_active_pane_context(msg_idx, true);
		sync_dock_for_active(true);
		start_glide_to_active(prev_idx, prev_k, false);
		return true;
	}
	return false;
}

void ui_pivot_wheel(double dy) {
	ensure_nav();
	struct ztd_lists_snap *snap = async_snap_acquire_lists();
	double ms = max_scroll_for_pane(snap, pivot_nav_active(&g_nav));
	async_snap_release_lists(snap);
	g_vscroll.flinging = false;
	g_vscroll.velocity = 0.0;
	g_vscroll.squish = 0.0;
	g_vscroll.squish_vel = 0.0;
	g_vscroll.offset += dy;
	if (g_vscroll.offset < 0.0) g_vscroll.offset = 0.0;
	if (g_vscroll.offset > ms) g_vscroll.offset = ms;
	store_vscroll_to_active();
}
