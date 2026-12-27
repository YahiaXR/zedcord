#include "ztdiscord.h"
#include "ui_pivot_nav.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_REACT_USERS 64
#define MAX_MEMBERS 96
#define MAX_MENTIONS 64
#define RU_ROW_H 56.0
#define RU_HDR_H 56.0
#define SET_PFP_SZ 84.0
#define SEC_HDR_H 62.0
#define SEC_BACK_CX (ZMC_MARGIN + 18.0)
#define SEC_BACK_CY (SEC_HDR_H * 0.5)
#define SEC_BACK_HIT_W (ZMC_MARGIN + 48.0)

static bool sec_back_hit_contains(double x, double y) {
	return x >= 0.0 && x <= SEC_BACK_HIT_W && y >= 0.0 && y <= SEC_HDR_H;
}
#define MENTION_ROW_H 68.0
#define MEMBER_ROW_H 60.0

static bool g_ru_open = false;
static bool g_ru_closing = false;
static uint64_t g_ru_anim_us = 0;
static char g_ru_title[128];
static pthread_mutex_t g_ru_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ztd_reaction_user g_ru_buf[MAX_REACT_USERS];
static int g_ru_buf_n = 0;
static struct ztd_reaction_user g_ru_items[MAX_REACT_USERS];
static int g_ru_n = 0;
static bool g_ru_dirty = false;
static double g_ru_scroll = 0.0;
static double g_ru_max_scroll = 0.0;
static double g_ru_vel = 0.0;
static bool g_ru_flinging = false;
static uint64_t g_ru_fling_us = 0;
static bool g_ru_dragging = false;
static int g_ru_drag_id = -1;
static double g_ru_down_x = 0.0, g_ru_down_y = 0.0, g_ru_last_y = 0.0, g_ru_down_scroll = 0.0;
static uint64_t g_ru_last_us = 0;
static bool g_ru_moved = false;

static bool g_set_status_open = false;
static bool g_set_status_closing = false;
static uint64_t g_set_status_us = 0;
static bool g_set_edit_open = false;
static bool g_set_custom_open = false;
static int g_set_focus = 0;
static char g_edit_name[96];
static char g_edit_pronouns[64];
static char g_edit_bio[512];
static char g_edit_custom[160];
static char g_set_msg[128];
static double g_set_focus_bot = 0.0;

static double g_sec_scroll = 0.0, g_sec_max_scroll = 0.0, g_sec_vel = 0.0;
static bool g_sec_flinging = false;
static uint64_t g_sec_fling_us = 0;
static bool g_sec_dragging = false;
static int g_sec_drag_id = -1;
static double g_sec_down_x = 0.0, g_sec_down_y = 0.0, g_sec_last_y = 0.0, g_sec_down_scroll = 0.0;
static uint64_t g_sec_last_us = 0;
static uint64_t g_sec_down_us = 0;
static bool g_sec_moved = false;
static bool g_sec_hold_fired = false;
static int g_sec_press_row = -1;
static double g_sec_press_fx = 0.5, g_sec_press_fy = 0.5;
static double g_sec_press_from = 0.0, g_sec_press_to = 0.0, g_sec_press_val = 0.0;
static uint64_t g_sec_press_us = 0;
static double g_sec_last_usable_h = 0.0;

struct sec_hit {
	double x, y, w, h;
	int action;
	int arg;
};
static struct sec_hit g_set_hits[32];
static int g_n_set_hits = 0;

static struct ztd_mention *g_mentions_buf = NULL;
static int g_mentions_n = 0;

struct member_entry {
	char id[32];
	char name[96];
	char avatar[96];
	char status[16];
};
static struct member_entry g_members[MAX_MEMBERS];
static int g_n_members = 0;

static double boards_usable_h(void) {
	double h = ztd_usable_h();
	if (h <= 0.0) h = zmc.height > 0 ? (double)zmc.height : 800.0;
	return h;
}

void ui_boards_open_emoji_composer(void) {
	ui_picker_open_composer();
}

void ui_boards_open_emoji_react(const char *channel_id, const char *msg_id) {
	ui_picker_open_react(channel_id, msg_id);
}

void ui_boards_open_stickers(const char *channel_id, const char *reply_to_id) {
	ui_picker_open_stickers(channel_id, reply_to_id);
}

void ui_boards_open_gifs(const char *channel_id, const char *reply_to_id) {
	ui_picker_open_gifs(channel_id, reply_to_id);
}

struct ru_req {
	char ch[32];
	char mid[32];
	char enc[192];
	bool burst;
};

static void *ru_fetch_thread(void *arg) {
	struct ru_req *req = arg;
	struct ztd_reaction_user tmp[MAX_REACT_USERS];
	int n = rest_reaction_users(req->ch, req->mid, req->enc, req->burst, tmp, MAX_REACT_USERS);
	pthread_mutex_lock(&g_ru_lock);
	g_ru_buf_n = n > 0 ? n : 0;
	for (int i = 0; i < g_ru_buf_n; i++) g_ru_buf[i] = tmp[i];
	g_ru_dirty = true;
	pthread_mutex_unlock(&g_ru_lock);
	free(req);
	store_wake_ui();
	return NULL;
}

static void ru_sync(void) {
	pthread_mutex_lock(&g_ru_lock);
	if (g_ru_dirty) {
		g_ru_dirty = false;
		g_ru_n = g_ru_buf_n;
		for (int i = 0; i < g_ru_n; i++) g_ru_items[i] = g_ru_buf[i];
	}
	pthread_mutex_unlock(&g_ru_lock);
}

static void ru_close(void) {
	g_ru_flinging = false;
	g_ru_dragging = false;
	if (g_ru_open && !g_ru_closing) {
		g_ru_closing = true;
		g_ru_anim_us = platform_now_us();
		ztd_frame_sync();
		zmc_present();
		return;
	}
	g_ru_open = false;
	g_ru_closing = false;
	ztd_frame_sync();
	zmc_present();
}

void ui_boards_open_reaction_users(const char *channel_id, const char *msg_id, const struct ztd_reaction *r, bool burst) {
	if (!r) return;
	snprintf(g_ru_title, sizeof(g_ru_title), "%s %s", r->name, burst ? "super reactions" : "reactions");
	pthread_mutex_lock(&g_ru_lock);
	g_ru_buf_n = 0;
	g_ru_dirty = false;
	pthread_mutex_unlock(&g_ru_lock);
	g_ru_n = 0;
	g_ru_scroll = 0.0;
	g_ru_max_scroll = 0.0;
	g_ru_vel = 0.0;
	g_ru_flinging = false;
	g_ru_dragging = false;
	g_ru_open = true;
	g_ru_closing = false;
	g_ru_anim_us = platform_now_us();
	struct ru_req *req = calloc(1, sizeof(*req));
	if (req) {
		snprintf(req->ch, sizeof(req->ch), "%s", channel_id ? channel_id : "");
		snprintf(req->mid, sizeof(req->mid), "%s", msg_id ? msg_id : "");
		req->burst = burst;
		char raw[128];
		if (r->id[0]) snprintf(raw, sizeof(raw), "%s:%s", r->name, r->id);
		else snprintf(raw, sizeof(raw), "%s", r->name);
		rest_url_encode(raw, req->enc, sizeof(req->enc));
		pthread_t th;
		if (pthread_create(&th, NULL, ru_fetch_thread, req) == 0) pthread_detach(th);
		else free(req);
	}
	ztd_frame_sync();
	zmc_present();
}

static void render_ru_overlay(double usable_h) {
	if (!g_ru_open && !g_ru_closing) return;
	ru_sync();

	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = usable_h > 0.0 ? usable_h : 800.0;
	uint32_t bg = (zmc.theme == ZMC_THEME_LIGHT) ? 0xF5F5F5u : 0x0D0D0Du;
	uint32_t tile_bg = (zmc.theme == ZMC_THEME_LIGHT) ? 0xE6E6E6u : 0x242424u;
	uint32_t fg = zmc_fg_color();
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x9E9E9Eu;
	uint32_t close_bg = (zmc.theme == ZMC_THEME_LIGHT) ? 0xD8D8D8u : 0x383838u;

	double elapsed_ms = (double)(platform_now_us() - g_ru_anim_us) / 1000.0;
	float deg = 0.0f, alpha = 1.0f;
	bool done = false;
	wp81_swivel_eval(elapsed_ms, !g_ru_closing, &deg, &alpha, &done);

	gpu_batch_rect(0.0, 0.0, w, h, bg, alpha);
	gpu_batch_push_swivel(0.0, h, (double)deg * 0.65);
	gpu_batch_push_alpha(alpha);

	double cx = w - ZMC_MARGIN - 16.0, cy = 28.0;
	gpu_batch_rect(cx - 16.0, cy - 16.0, 32.0, 32.0, close_bg, 1.0f);
	if (wp81_icons_ready()) {
		wp81_icon_draw(ICON_CLOSE, cx, cy, 14.0, wp81_rgba(fg, 1.0f));
	} else {
		gpu_batch_sdf_line(cx - 6.0, cy - 6.0, cx + 6.0, cy + 6.0, 2.0, fg, 1.0f);
		gpu_batch_sdf_line(cx + 6.0, cy - 6.0, cx - 6.0, cy + 6.0, 2.0, fg, 1.0f);
	}
	gpu_text_draw_str(g_ru_title, ZTD_FONT_SEMILIGHT, 21.0, ZMC_MARGIN, 16.0,
		fmax(40.0, w - 2.0 * ZMC_MARGIN - 44.0), true, fg, 1.0f);

	double vh = fmax(0.0, h - RU_HDR_H - 12.0);
	g_ru_max_scroll = fmax(0.0, g_ru_n * RU_ROW_H - vh);
	if (g_ru_scroll > g_ru_max_scroll) g_ru_scroll = g_ru_max_scroll;
	if (g_ru_scroll < 0.0) g_ru_scroll = 0.0;

	if (g_ru_n == 0) {
		gpu_text_draw_str("Loading...", ZTD_FONT_SEMILIGHT, 16.0, ZMC_MARGIN, RU_HDR_H + 16.0,
			w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
	} else {
		gpu_batch_scissor_push(0.0, RU_HDR_H, w, vh);
		for (int i = 0; i < g_ru_n; i++) {
			double ry = RU_HDR_H + i * RU_ROW_H - g_ru_scroll;
			if (ry + RU_ROW_H < RU_HDR_H || ry > RU_HDR_H + vh) continue;
			const struct ztd_reaction_user *u = &g_ru_items[i];
			double av = RU_ROW_H - 12.0;
			gpu_batch_rect(ZMC_MARGIN, ry, w - 2.0 * ZMC_MARGIN, RU_ROW_H - 4.0, tile_bg, 1.0f);
			ui_gpu_avatar("avatars", u->id, u->avatar, u->name, ZMC_MARGIN + 6.0, ry + 4.0, av, NULL, tile_bg);
			gpu_text_draw_str(u->name, ZTD_FONT_SEMILIGHT, 16.0, ZMC_MARGIN + av + 16.0,
				ry + (RU_ROW_H - 4.0) * 0.5 - 10.0, w - 2.0 * ZMC_MARGIN - av - 24.0, true, fg, 1.0f);
		}
		gpu_batch_scissor_pop();
	}

	gpu_batch_pop_alpha();
	gpu_batch_pop_transform();
}

static bool ru_touch(int phase, int id, double x, double y, uint32_t time, double usable_h) {
	(void)time;
	if (!g_ru_open) return false;
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	uint64_t now_us = platform_now_us();

	if (phase == 0) {
		g_ru_flinging = false;
		g_ru_dragging = true;
		g_ru_drag_id = id;
		g_ru_down_x = x;
		g_ru_down_y = y;
		g_ru_last_y = y;
		g_ru_down_scroll = g_ru_scroll;
		g_ru_last_us = now_us;
		g_ru_vel = 0.0;
		g_ru_moved = false;
		return true;
	}
	if (!g_ru_dragging || id != g_ru_drag_id) return true;
	if (phase == 1) {
		double dy = y - g_ru_last_y;
		double dt_ms = (g_ru_last_us > 0 && now_us > g_ru_last_us) ? (double)(now_us - g_ru_last_us) / 1000.0 : 16.0;
		if (dt_ms < 4.0) dt_ms = 4.0;
		if (dt_ms > 80.0) dt_ms = 80.0;
		if (fabs(y - g_ru_down_y) > (double)INPUT_SLOP_DP || fabs(x - g_ru_down_x) > (double)INPUT_SLOP_DP) {
			g_ru_moved = true;
		}
		if (g_ru_moved && g_ru_down_y >= RU_HDR_H) {
			g_ru_scroll = g_ru_down_scroll - (y - g_ru_down_y);
			if (g_ru_scroll < 0.0) g_ru_scroll = 0.0;
			if (g_ru_scroll > g_ru_max_scroll) g_ru_scroll = g_ru_max_scroll;
			double iv = -(dy / dt_ms) * 1000.0;
			g_ru_vel = g_ru_vel * 0.4 + iv * 0.6;
			zmc_present();
		}
		g_ru_last_y = y;
		g_ru_last_us = now_us;
		return true;
	}
	g_ru_dragging = false;
	if (phase == 2 && !g_ru_moved) {
		if (g_ru_down_x >= w - ZMC_MARGIN - 40.0 && g_ru_down_y < RU_HDR_H) {
			zmc_haptic("tap");
			ru_close();
			return true;
		}
		if (g_ru_down_y >= RU_HDR_H && g_ru_down_y <= usable_h) {
			int idx = (int)((g_ru_down_y - RU_HDR_H + g_ru_scroll) / RU_ROW_H);
			if (idx >= 0 && idx < g_ru_n && g_ru_items[idx].id[0]) {
				zmc_haptic("tap");
				ui_profile_card_open(g_ru_items[idx].id, g_app.active_channel_is_dm ? "" : g_app.active_guild_id);
			}
		}
	} else if (phase == 2 && g_ru_moved && fabs(g_ru_vel) > (double)INPUT_BRAKE_VEL_DP) {
		g_ru_flinging = true;
		g_ru_fling_us = now_us;
	}
	ztd_frame_sync();
	return true;
}

bool ui_boards_covers_screen(void) {
	return g_ru_open;
}

void ui_boards_overlay(void) {
	double uh = boards_usable_h();
	if (ui_picker_is_open()) ui_picker_render(uh);
	if (g_ru_open || g_ru_closing) render_ru_overlay(uh);
	if (ui_profile_card_is_open()) ui_profile_card_render(uh);
}

bool ui_boards_touch(int phase, int id, double x, double y, uint32_t time) {
	double uh = boards_usable_h();
	if (ui_profile_card_is_open()) {
		if (ui_profile_card_touch(phase, id, x, y, time, uh)) return true;
	}
	if (g_ru_open) {
		return ru_touch(phase, id, x, y, time, uh);
	}
	if (ui_picker_is_open()) {
		if (ui_picker_touch(phase, id, x, y, time, uh)) return true;
	}
	return false;
}

bool ui_boards_is_typing(void) {
	return ui_picker_is_open() && ui_picker_is_typing();
}

void ui_boards_text(const char *typed) {
	if (ui_picker_is_open() && ui_picker_is_typing()) {
		ui_picker_text(typed);
	}
}

bool ui_boards_back(void) {
	if (ui_profile_card_back()) return true;
	if (g_ru_open) {
		ru_close();
		return true;
	}
	if (ui_picker_back()) return true;
	return false;
}

bool ui_boards_wants_frame(void) {
	if (ui_profile_card_wants_frame()) return true;
	if (ui_picker_wants_frame()) return true;
	if (g_ru_open || g_ru_closing) {
		if (g_ru_closing || g_ru_flinging) return true;
		double elapsed_ms = (double)(platform_now_us() - g_ru_anim_us) / 1000.0;
		float deg = 0.0f, alpha = 1.0f;
		bool done = false;
		wp81_swivel_eval(elapsed_ms, true, &deg, &alpha, &done);
		if (!done) return true;
	}
	return false;
}

void ui_boards_step_frame(void) {
	if (ui_profile_card_wants_frame()) ui_profile_card_step_frame();
	if (ui_picker_wants_frame()) ui_picker_step_frame();
	if (!g_ru_open && !g_ru_closing) return;

	uint64_t now_us = platform_now_us();
	if (g_ru_closing) {
		double elapsed_ms = (double)(now_us - g_ru_anim_us) / 1000.0;
		float deg = 0.0f, alpha = 1.0f;
		bool done = false;
		wp81_swivel_eval(elapsed_ms, false, &deg, &alpha, &done);
		if (done) {
			g_ru_closing = false;
			g_ru_open = false;
			ztd_frame_sync();
			zmc_present();
			return;
		}
	}
	if (g_ru_flinging) {
		double dt = (g_ru_fling_us > 0 && now_us > g_ru_fling_us) ? (double)(now_us - g_ru_fling_us) / 1e6 : 0.016;
		if (dt < 0.001) dt = 0.001;
		if (dt > 0.05) dt = 0.05;
		g_ru_fling_us = now_us;
		g_ru_scroll += g_ru_vel * dt;
		g_ru_vel *= (double)expf(-INPUT_DECEL_K * (float)dt);
		if (g_ru_scroll < 0.0) { g_ru_scroll = 0.0; g_ru_vel = 0.0; g_ru_flinging = false; }
		else if (g_ru_scroll > g_ru_max_scroll) { g_ru_scroll = g_ru_max_scroll; g_ru_vel = 0.0; g_ru_flinging = false; }
		else if (fabs(g_ru_vel) < (double)INPUT_STOP_VEL_DP) { g_ru_vel = 0.0; g_ru_flinging = false; }
	}
}

static void add_set_hit(double x, double y, double w, double h, int action, int arg) {
	if (g_n_set_hits >= 32) return;
	g_set_hits[g_n_set_hits++] = (struct sec_hit){ x, y, w, h, action, arg };
}

static void *patch_profile_thread(void *arg) {
	(void)arg;
	char err[128] = "";
	bool ok = rest_patch_me(g_edit_name, g_edit_bio, g_edit_pronouns, err, sizeof(err));
	snprintf(g_set_msg, sizeof(g_set_msg), "%s", ok ? "Profile saved." : (err[0] ? err : "Save failed"));
	store_wake_ui();
	return NULL;
}

struct status_job { char status[24]; char custom[160]; };
static void *patch_status_thread(void *arg) {
	struct status_job *j = arg;
	gateway_send_presence(j->status, j->custom);
	rest_patch_custom_status(j->status, j->custom);
	free(j);
	store_wake_ui();
	return NULL;
}

static void apply_status(const char *st, const char *custom) {
	struct ztd_config cfg = config_snapshot();
	snprintf(cfg.status, sizeof(cfg.status), "%s", st && st[0] ? st : "online");
	snprintf(cfg.custom_status, sizeof(cfg.custom_status), "%s", custom ? custom : "");
	config_set(&cfg);
	struct status_job *j = calloc(1, sizeof(*j));
	if (j) {
		snprintf(j->status, sizeof(j->status), "%s", cfg.status);
		snprintf(j->custom, sizeof(j->custom), "%s", cfg.custom_status);
		pthread_t th;
		if (pthread_create(&th, NULL, patch_status_thread, j) == 0) pthread_detach(th);
		else free(j);
	}
	zmc_present();
}

static void rebuild_members(void) {
	g_n_members = 0;
	struct ztd_chat_snap *snap = async_snap_acquire_chat();
	if (!snap || !snap->msgs) {
		async_snap_release_chat(snap);
		return;
	}
	for (int i = snap->count - 1; i >= 0 && g_n_members < MAX_MEMBERS; i--) {
		const struct ztd_msg_view *m = &snap->msgs[i];
		if (!m->author_id[0]) continue;
		bool dup = false;
		for (int j = 0; j < g_n_members; j++) {
			if (strcmp(g_members[j].id, m->author_id) == 0) { dup = true; break; }
		}
		if (dup) continue;
		struct member_entry *e = &g_members[g_n_members++];
		snprintf(e->id, sizeof(e->id), "%s", m->author_id);
		snprintf(e->name, sizeof(e->name), "%s", m->author_name[0] ? m->author_name : "User");
		snprintf(e->avatar, sizeof(e->avatar), "%s", m->author_avatar);
		struct ztd_user u;
		if (store_get_user(e->id, &u) && u.status[0]) snprintf(e->status, sizeof(e->status), "%s", u.status);
		else snprintf(e->status, sizeof(e->status), "offline");
	}
	async_snap_release_chat(snap);
}

static void draw_sec_header_icon(const char *title, enum Wp81IconId hdr_icon, double w, uint32_t bg, uint32_t fg) {
	gpu_batch_rect(0.0, 0.0, w, SEC_HDR_H, bg, 1.0f);
	if (wp81_icons_ready()) {
		wp81_icon_draw(ICON_BACK, SEC_BACK_CX, SEC_BACK_CY, 22.0, wp81_rgba(fg, 1.0f));
	} else {
		gpu_draw_wp81_back_arrow(SEC_BACK_CX, SEC_BACK_CY, 22.0, fg, false);
	}
	bool has_icon = (wp81_icons_ready() && hdr_icon >= 0 && hdr_icon < ICON_COUNT);
	double right_pad = has_icon ? 82.0 : 50.0;
	gpu_text_draw_str(title ? title : "", ZTD_FONT_LIGHT, 30.0, ZMC_MARGIN + 40.0, 12.0,
		fmax(40.0, w - ZMC_MARGIN - right_pad), true, fg, 1.0f);
	if (has_icon) {
		wp81_icon_draw(hdr_icon, w - ZMC_MARGIN - 14.0, SEC_BACK_CY, 20.0, wp81_rgba(fg, 0.72f));
	}
	uint32_t div = (zmc.theme == ZMC_THEME_LIGHT) ? 0xDCDCDCu : 0x262626u;
	gpu_batch_rect(0.0, SEC_HDR_H - 1.0, w, 1.0, div, 1.0f);
}

static void draw_sec_header(const char *title, double w, uint32_t bg, uint32_t fg) {
	enum Wp81IconId id = ICON_COUNT;
	if (title) {
		if (strcmp(title, "settings") == 0) id = ICON_SETTINGS;
		else if (strcmp(title, "mentions") == 0) id = ICON_MENTIONS;
	}
	draw_sec_header_icon(title, id, w, bg, fg);
}

static void draw_status_glyph_centered(const char *st, double cx, double cy, double r, uint32_t bg_rgb) {
	if (strcmp(st, "online") == 0) {
		gpu_batch_sdf_circle(cx, cy, r, 0.0, 0x23A55Au, 1.0f);
	} else if (strcmp(st, "idle") == 0) {
		gpu_batch_sdf_circle(cx, cy, r, 0.0, 0xF0B232u, 1.0f);
		gpu_batch_sdf_circle(cx - r * 0.36, cy - r * 0.36, r * 0.70, 0.0, bg_rgb, 1.0f);
	} else if (strcmp(st, "dnd") == 0) {
		double bw = r * 1.24;
		double bh = r * 0.42;
		if (bh < 1.8) bh = 1.8;
		gpu_batch_sdf_circle(cx, cy, r, 0.0, 0xF23F43u, 1.0f);
		gpu_batch_sdf_rect(cx - bw * 0.5, cy - bh * 0.5, bw, bh, bh * 0.5, 0.0, bg_rgb, 1.0f);
	} else {
		gpu_batch_sdf_circle(cx, cy, r, 0.0, 0x80848Eu, 1.0f);
		gpu_batch_sdf_circle(cx, cy, r * 0.52, 0.0, bg_rgb, 1.0f);
	}
}

static double draw_gpu_textbox(double y, double w, const char *caption, const char *val, bool focused, int action) {
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x999999u;
	uint32_t acc = zmc.accent & 0xFFFFFFu;
	uint32_t fg = zmc_fg_color();
	gpu_text_draw_str(caption, ZTD_FONT_SEMIBOLD, 11.0, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
	y += 18.0;
	double bw = w - 2.0 * ZMC_MARGIN;
	uint32_t bbg = focused ? 0xFFFFFFu : (zmc.theme == ZMC_THEME_LIGHT ? 0xEAEAEAu : 0x222222u);
	uint32_t bfg = focused ? 0x000000u : fg;
	gpu_batch_rect(ZMC_MARGIN, y, bw, 38.0, bbg, 1.0f);
	gpu_batch_sdf_rect(ZMC_MARGIN, y, bw, 38.0, 0.0, focused ? 2.0 : 1.0, focused ? acc : 0x666666u, 1.0f);
	gpu_text_draw_str(val[0] ? val : " ", ZTD_FONT_REGULAR, 14.5, ZMC_MARGIN + 10.0, y + 9.0, bw - 20.0, true, bfg, 1.0f);
	add_set_hit(ZMC_MARGIN, y, bw, 38.0, action, 0);
	if (focused) g_set_focus_bot = y + 38.0;
	return y + 48.0;
}

static double draw_gpu_field(double y, double w, const char *caption, const char *val) {
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x999999u;
	uint32_t fg = zmc_fg_color();
	gpu_text_draw_str(caption, ZTD_FONT_SEMIBOLD, 11.0, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
	y += 18.0;
	gpu_text_draw_str(val && val[0] ? val : "-", ZTD_FONT_SEMILIGHT, 16.0, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, fg, 1.0f);
	return y + 32.0;
}

static double draw_gpu_button(double x, double y, double bw, const char *label, int action, uint32_t fg) {
	gpu_batch_sdf_rect(x, y, bw, 38.0, 0.0, 1.8, fg, 1.0f);
	gpu_text_draw_str_centred(label, ZTD_FONT_SEMIBOLD, 13.5, x + bw * 0.5, y + 10.0, fg, 1.0f);
	add_set_hit(x, y, bw, 38.0, action, 0);
	return y + 46.0;
}

static double draw_wp81_toggle_switch(double y, double w, const char *label, bool on,
	int action, bool indented, uint32_t fg, uint32_t muted, uint32_t acc) {
	double x0 = indented ? (ZMC_MARGIN + 18.0) : ZMC_MARGIN;
	double sw = 52.0;
	double sh = 22.0;
	double sx = w - ZMC_MARGIN - sw;
	double sy = y + 8.0;
	double max_lbl_w = fmax(24.0, (sx - 12.0) - x0);

	gpu_text_draw_str(label, ZTD_FONT_SEMILIGHT, indented ? 15.5 : 17.5,
		x0, y, max_lbl_w, true, fg, 1.0f);
	gpu_text_draw_str(on ? "On" : "Off", ZTD_FONT_REGULAR, 12.5,
		x0, y + 22.0, max_lbl_w, true, on ? acc : muted, 1.0f);

	gpu_batch_sdf_rect(sx, sy, sw, sh, 0.0, 2.0, fg, 1.0f);
	if (on) {
		gpu_batch_rect(sx + 4.0, sy + 4.0, sw - 18.0, sh - 8.0, acc, 1.0f);
	}
	double tw = 11.0;
	double th = sh + 4.0;
	double tx = on ? (sx + sw - tw) : sx;
	double ty = sy - 2.0;
	gpu_batch_rect(tx, ty, tw, th, fg, 1.0f);

	add_set_hit(ZMC_MARGIN, y - 4.0, w - 2.0 * ZMC_MARGIN, 48.0, action, 0);
	return y + (indented ? 48.0 : 52.0);
}

static void render_settings_gpu(void) {
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double full_h = zmc.height > 0 ? (double)zmc.height : 800.0;
	double uh = boards_usable_h();
	uint32_t bg = zmc_bg_color();
	uint32_t fg = zmc_fg_color();
	uint32_t acc = zmc.accent & 0xFFFFFFu;
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x9E9E9Eu;

	g_n_set_hits = 0;
	g_set_focus_bot = 0.0;
	gpu_batch_rect(0.0, 0.0, w, full_h, bg, 1.0f);
	draw_sec_header("settings", w, bg, fg);

	struct ztd_config cfg = config_snapshot();
	char name[96];
	display_name_pick(cfg.global_name, cfg.username, name, sizeof(name));
	const char *status = g_app.gateway_connected ? (cfg.status[0] ? cfg.status : "online") : "offline";

	double vh = fmax(0.0, uh - SEC_HDR_H);
	gpu_batch_scissor_push(0.0, SEC_HDR_H, w, vh);

	double y = SEC_HDR_H + 20.0 - g_sec_scroll;
	double pfp_x = floor((w - SET_PFP_SZ) * 0.5);
	double pfp_y = y;

	ui_gpu_avatar("avatars", cfg.user_id, cfg.avatar, name, pfp_x, pfp_y, SET_PFP_SZ, status, bg);
	add_set_hit(pfp_x, pfp_y, SET_PFP_SZ, SET_PFP_SZ, ACT_SETTINGS_STATUS_OPEN, 0);

	double pen_cx = w - ZMC_MARGIN - 22.0;
	double pen_cy = pfp_y + SET_PFP_SZ * 0.5;
	if (wp81_icons_ready()) {
		wp81_circle_btn_draw(ICON_EDIT, pen_cx, pen_cy, 36.0, false, wp81_rgba(fg, 1.0f));
	} else {
		gpu_batch_sdf_circle(pen_cx, pen_cy, 17.0, 1.6, fg, 1.0f);
		gpu_batch_sdf_line(pen_cx - 6.0, pen_cy + 5.0, pen_cx + 5.0, pen_cy - 6.0, 2.6, fg, 1.0f);
		gpu_batch_sdf_tri(pen_cx - 7.5, pen_cy + 6.5, pen_cx - 7.0, pen_cy + 2.5, pen_cx - 3.5, pen_cy + 6.0, fg, 1.0f);
	}
	add_set_hit(pen_cx - 24.0, pen_cy - 24.0, 48.0, 48.0, ACT_SETTINGS_EDIT_PROFILE, 0);

	y = pfp_y + SET_PFP_SZ + 14.0;
	gpu_text_draw_str_centred(name, ZTD_FONT_SEMILIGHT, 24.0, w * 0.5, y, fg, 1.0f);
	y += 32.0;

	char subline[180];
	snprintf(subline, sizeof(subline), "@%s%s%s", cfg.username[0] ? cfg.username : "user",
		cfg.pronouns[0] ? " • " : "", cfg.pronouns[0] ? cfg.pronouns : "");
	gpu_text_draw_str_centred(subline, ZTD_FONT_REGULAR, 13.0, w * 0.5, y, muted, 1.0f);
	y += 22.0;

	if (cfg.clan_tag[0]) {
		double tag_w = gpu_text_measure_width(cfg.clan_tag, ZTD_FONT_SEMIBOLD, 10.5) + 14.0;
		double tag_x = (w - tag_w) * 0.5;
		gpu_batch_rect(tag_x, y, tag_w, 18.0, 0x383D4Cu, 1.0f);
		gpu_text_draw_str_centred(cfg.clan_tag, ZTD_FONT_SEMIBOLD, 10.5, w * 0.5, y + 2.0, 0xF0F0F5u, 1.0f);
		y += 24.0;
	}

	if (cfg.custom_status[0]) {
		gpu_text_draw_str_centred(cfg.custom_status, ZTD_FONT_REGULAR, 13.0, w * 0.5, y, acc, 1.0f);
		y += 24.0;
	}
	y += 10.0;
	double status_anchor_y = y;

	if (g_set_custom_open) {
		y = draw_gpu_textbox(y, w, "CUSTOM STATUS", g_edit_custom, g_set_focus == 4, ACT_SETTINGS_CUSTOM_STATUS_FIELD);
		double after = draw_gpu_button(ZMC_MARGIN, y, 120.0, "save", ACT_SETTINGS_CUSTOM_STATUS_SAVE, fg);
		draw_gpu_button(ZMC_MARGIN + 132.0, y, 120.0, "clear", ACT_SETTINGS_CUSTOM_STATUS_CLEAR, fg);
		y = after + 10.0;
	}

	if (g_set_edit_open) {
		y = draw_gpu_textbox(y, w, "DISPLAY NAME", g_edit_name, g_set_focus == 1, ACT_SETTINGS_FIELD_NAME);
		y = draw_gpu_textbox(y, w, "PRONOUNS", g_edit_pronouns, g_set_focus == 2, ACT_SETTINGS_FIELD_PRONOUNS);
		y = draw_gpu_textbox(y, w, "BIO", g_edit_bio, g_set_focus == 3, ACT_SETTINGS_FIELD_BIO);
		double after = draw_gpu_button(ZMC_MARGIN, y, 120.0, "save", ACT_SETTINGS_SAVE_PROFILE, fg);
		draw_gpu_button(ZMC_MARGIN + 132.0, y, 120.0, "cancel", ACT_SETTINGS_CANCEL_EDIT, fg);
		y = after + 10.0;
	}

	if (g_set_msg[0]) {
		gpu_text_draw_str(g_set_msg, ZTD_FONT_SEMIBOLD, 13.0, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, acc, 1.0f);
		y += 24.0;
	}

	y = draw_gpu_field(y, w, "BIO", cfg.bio[0] ? cfg.bio : "No bio set.");
	char joined[48];
	format_snowflake_date(cfg.user_id, joined, sizeof(joined));
	y = draw_gpu_field(y, w, "MEMBER SINCE", joined);
	y = draw_gpu_field(y, w, "GATEWAY", g_app.gateway_connected ? "connected" : (g_app.gateway_status[0] ? g_app.gateway_status : "connecting..."));
	y = draw_gpu_field(y, w, "VERSION", ZEDCORD_APP_NAME " " ZEDCORD_VERSION_STR);
	y = draw_gpu_field(y, w, "PLATFORM MODE", zedcord_platform_label(zedcord_detect_platform()));

	gpu_text_draw_str("THEME", ZTD_FONT_SEMIBOLD, 11.0, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
	y += 18.0;
	gpu_text_draw_str(zmc.theme == ZMC_THEME_LIGHT ? "light" : "dark", ZTD_FONT_SEMILIGHT, 18.0, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, acc, 1.0f);
	add_set_hit(ZMC_MARGIN, y - 18.0, w - 2.0 * ZMC_MARGIN, 50.0, ACT_TOGGLE_THEME, 0);
	y += 38.0;

	char acc_hex[24];
	snprintf(acc_hex, sizeof(acc_hex), "#%06X", acc);
	y = draw_gpu_field(y, w, "ACCENT", acc_hex);

	uint32_t div_col = (zmc.theme == ZMC_THEME_LIGHT) ? 0xD8D8D8u : 0x2A2A2Au;
	y += 4.0;
	gpu_batch_rect(ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, 1.0, div_col, 1.0f);
	y += 14.0;
	gpu_text_draw_str("FAKE NITRO", ZTD_FONT_SEMIBOLD, 11.0, ZMC_MARGIN, y, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
	y += 20.0;
	y = draw_wp81_toggle_switch(y, w, "fake nitro", g_app.fake_nitro.enabled,
		ACT_FN_TOGGLE_MASTER, false, fg, muted, acc);
	if (g_app.fake_nitro.enabled) {
		y = draw_wp81_toggle_switch(y, w, "fake emojis", g_app.fake_nitro.fake_emojis,
			ACT_FN_TOGGLE_EMOJIS, true, fg, muted, acc);
		y = draw_wp81_toggle_switch(y, w, "fake stickers", g_app.fake_nitro.fake_stickers,
			ACT_FN_TOGGLE_STICKERS, true, fg, muted, acc);
		y = draw_wp81_toggle_switch(y, w, "masked hyperlinks", g_app.fake_nitro.hyperlinks,
			ACT_FN_TOGGLE_HYPERLINKS, true, fg, muted, acc);
		y = draw_wp81_toggle_switch(y, w, "inline fake nitro rendering", g_app.fake_nitro.render_inline,
			ACT_FN_TOGGLE_INLINE, true, fg, muted, acc);
		double x0 = ZMC_MARGIN + 18.0;
		int esz = g_app.fake_nitro.emoji_size;
		if (esz != 32 && esz != 48 && esz != 64) esz = 48;
		char sz_buf[24];
		snprintf(sz_buf, sizeof(sz_buf), "%d px", esz);
		gpu_text_draw_str("emoji size", ZTD_FONT_SEMILIGHT, 15.5,
			x0, y, w - x0 - ZMC_MARGIN, true, fg, 1.0f);
		gpu_text_draw_str(sz_buf, ZTD_FONT_REGULAR, 12.5,
			x0, y + 22.0, w - x0 - ZMC_MARGIN, true, acc, 1.0f);
		add_set_hit(ZMC_MARGIN, y - 4.0, w - 2.0 * ZMC_MARGIN, 48.0, ACT_FN_CYCLE_SIZE, 0);
		y += 48.0;
	}

	y += 10.0;
	y = draw_gpu_button(ZMC_MARGIN, y, 160.0, "sign out", ACT_LOGOUT, fg);

	double content_h = (y + g_sec_scroll) - SEC_HDR_H + 40.0;
	g_sec_max_scroll = fmax(0.0, content_h - vh);
	if (g_sec_scroll > g_sec_max_scroll) g_sec_scroll = g_sec_max_scroll;
	if (g_set_focus != 0 && g_set_focus_bot > 0.0) {
		zmc_osk_box((int)g_set_focus_bot);
		if (g_sec_last_usable_h > 0.0 && uh < g_sec_last_usable_h - 1.0 && g_set_focus_bot > uh - 16.0) {
			g_sec_scroll = fmin(g_sec_max_scroll, g_sec_scroll + (g_set_focus_bot - (uh - 16.0)));
		}
	}
	g_sec_last_usable_h = uh;
	gpu_batch_scissor_pop();

	if (g_set_status_open || g_set_status_closing) {
		uint64_t now_us = platform_now_us();
		double elapsed_ms = (double)(now_us - g_set_status_us) / 1000.0;
		float deg = 0.0f, al = 1.0f;
		bool done = false;
		wp81_swivel_eval(elapsed_ms, !g_set_status_closing, &deg, &al, &done);

		double card_h = 224.0;
		double card_y = fmax(SEC_HDR_H + 8.0, fmin(uh - card_h - 12.0, status_anchor_y));
		uint32_t cbg = (zmc.theme == ZMC_THEME_LIGHT) ? 0xEBEBEBu : 0x1C1C1Cu;
		uint32_t bdr = (zmc.theme == ZMC_THEME_LIGHT) ? 0xC8C8C8u : 0x3A3A3Au;

		gpu_batch_rect(0.0, SEC_HDR_H, w, vh, 0x000000u, 0.45f * al);
		gpu_batch_push_swivel(card_y, card_h, (double)deg);
		gpu_batch_push_alpha(al);
		gpu_batch_rect(ZMC_MARGIN, card_y, w - 2.0 * ZMC_MARGIN, card_h, cbg, 1.0f);
		gpu_batch_sdf_rect(ZMC_MARGIN, card_y, w - 2.0 * ZMC_MARGIN, card_h, 0.0, 1.0, bdr, 1.0f);
		static const char *const st_keys[4] = { "online", "idle", "dnd", "invisible" };
		static const char *const st_labels[4] = { "Online", "Idle", "Do Not Disturb", "Invisible" };
		double sy = card_y + 8.0;
		for (int i = 0; i < 4; i++) {
			bool act = (strcmp(cfg.status, st_keys[i]) == 0);
			uint32_t row_bg = act ? acc : cbg;
			if (act) gpu_batch_rect(ZMC_MARGIN, sy, w - 2.0 * ZMC_MARGIN, 40.0, acc, 1.0f);
			draw_status_glyph_centered(strcmp(st_keys[i], "invisible") == 0 ? "offline" : st_keys[i],
				ZMC_MARGIN + 24.0, sy + 20.0, 6.5, row_bg);
			gpu_text_draw_str(st_labels[i], ZTD_FONT_SEMILIGHT, 17.0, ZMC_MARGIN + 46.0, sy + 9.0,
				w - 2.0 * ZMC_MARGIN - 54.0, true, act ? 0xFFFFFFu : fg, 1.0f);
			add_set_hit(ZMC_MARGIN, sy, w - 2.0 * ZMC_MARGIN, 40.0, ACT_SETTINGS_STATUS_SET, i);
			sy += 42.0;
		}
		gpu_batch_rect(ZMC_MARGIN + 10.0, sy + 4.0, w - 2.0 * ZMC_MARGIN - 20.0, 1.0, 0x404040u, 1.0f);
		gpu_text_draw_str("Set a custom Status", ZTD_FONT_SEMIBOLD, 15.0, ZMC_MARGIN + 16.0, sy + 16.0,
			w - 2.0 * ZMC_MARGIN - 24.0, true, acc, 1.0f);
		add_set_hit(ZMC_MARGIN, sy + 6.0, w - 2.0 * ZMC_MARGIN, 40.0, ACT_SETTINGS_CUSTOM_STATUS_OPEN, 0);
		gpu_batch_pop_alpha();
		gpu_batch_pop_transform();
	}
}

static void render_mentions_gpu(void) {
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	uint32_t bg = zmc_bg_color();
	uint32_t fg = zmc_fg_color();
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x8F8F8Fu;
	uint32_t acc = zmc.accent & 0xFFFFFFu;

	gpu_batch_rect(0.0, 0.0, w, h, bg, 1.0f);
	draw_sec_header("mentions", w, bg, fg);

	if (g_mentions_n == 0) {
		gpu_text_draw_str("No mentions yet.", ZTD_FONT_SEMILIGHT, 18.0, ZMC_MARGIN, SEC_HDR_H + 18.0, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
		return;
	}

	double vh = fmax(0.0, h - SEC_HDR_H);
	g_sec_max_scroll = fmax(0.0, g_mentions_n * MENTION_ROW_H + 24.0 - vh);
	if (g_sec_scroll > g_sec_max_scroll) g_sec_scroll = g_sec_max_scroll;

	gpu_batch_scissor_push(0.0, SEC_HDR_H, w, vh);
	int r0 = (int)floor(g_sec_scroll / MENTION_ROW_H);
	int r1 = (int)ceil((g_sec_scroll + vh) / MENTION_ROW_H);
	if (r0 < 0) r0 = 0;
	if (r1 >= g_mentions_n) r1 = g_mentions_n - 1;

	for (int i = r0; i <= r1; i++) {
		const struct ztd_mention *m = &g_mentions_buf[i];
		double ry = SEC_HDR_H + i * MENTION_ROW_H - g_sec_scroll;
		bool tilt = (g_sec_press_row == i && g_sec_press_val > 0.005);
		if (tilt) gpu_batch_push_tilt(ZMC_MARGIN, ry, w - 2.0 * ZMC_MARGIN, MENTION_ROW_H, g_sec_press_val, g_sec_press_fx, g_sec_press_fy);
		if (!m->read) gpu_batch_rect(ZMC_MARGIN, ry + 12.0, 4.0, MENTION_ROW_H - 24.0, acc, 1.0f);
		double tx = ZMC_MARGIN + 12.0;
		gpu_text_draw_str(m->author_name, ZTD_FONT_SEMIBOLD, 15.0, tx, ry + 10.0, w - tx - ZMC_MARGIN, true, fg, 1.0f);
		gpu_text_draw_str(m->content, ZTD_FONT_REGULAR, 13.0, tx, ry + 34.0, w - tx - ZMC_MARGIN, true, muted, 1.0f);
		gpu_batch_rect(ZMC_MARGIN, ry + MENTION_ROW_H - 1.0, w - 2.0 * ZMC_MARGIN, 1.0, 0x262626u, 1.0f);
		if (tilt) gpu_batch_pop_transform();
	}
	gpu_batch_scissor_pop();
}

static void render_members_gpu(void) {
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	uint32_t bg = zmc_bg_color();
	uint32_t fg = zmc_fg_color();
	uint32_t muted = (zmc.theme == ZMC_THEME_LIGHT) ? 0x666666u : 0x8F8F8Fu;

	gpu_batch_rect(0.0, 0.0, w, h, bg, 1.0f);
	draw_sec_header("members", w, bg, fg);

	double vh = fmax(0.0, h - SEC_HDR_H);
	double hdr_info_h = 58.0;
	g_sec_max_scroll = fmax(0.0, hdr_info_h + g_n_members * MEMBER_ROW_H + 24.0 - vh);
	if (g_sec_scroll > g_sec_max_scroll) g_sec_scroll = g_sec_max_scroll;

	gpu_batch_scissor_push(0.0, SEC_HDR_H, w, vh);
	double y0 = SEC_HDR_H + 10.0 - g_sec_scroll;
	gpu_text_draw_str(g_app.active_channel_title[0] ? g_app.active_channel_title : "channel",
		ZTD_FONT_SEMILIGHT, 19.0, ZMC_MARGIN, y0, w - 2.0 * ZMC_MARGIN, true, fg, 1.0f);
	gpu_text_draw_str(g_app.active_channel_is_dm ? "Direct Message" : "Channel",
		ZTD_FONT_REGULAR, 12.0, ZMC_MARGIN, y0 + 26.0, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);

	double list_y = y0 + hdr_info_h;
	for (int i = 0; i < g_n_members; i++) {
		double ry = list_y + i * MEMBER_ROW_H;
		if (ry + MEMBER_ROW_H < SEC_HDR_H || ry > h) continue;
		const struct member_entry *e = &g_members[i];
		const char *st = e->status[0] ? e->status : "offline";
		bool tilt = (g_sec_press_row == i && g_sec_press_val > 0.005);
		if (tilt) gpu_batch_push_tilt(ZMC_MARGIN, ry, w - 2.0 * ZMC_MARGIN, MEMBER_ROW_H, g_sec_press_val, g_sec_press_fx, g_sec_press_fy);
		ui_gpu_avatar("avatars", e->id, e->avatar, e->name, ZMC_MARGIN, ry + 8.0, 44.0, st, bg);
		gpu_text_draw_str(e->name, ZTD_FONT_SEMILIGHT, 17.5, ZMC_MARGIN + 56.0, ry + 18.0, w - ZMC_MARGIN - 68.0, true, fg, 1.0f);
		if (tilt) gpu_batch_pop_transform();
	}
	gpu_batch_scissor_pop();
}

void ui_secondary_render(enum ztd_gpu_page page) {
	if (page == GPU_PAGE_SETTINGS) render_settings_gpu();
	else if (page == GPU_PAGE_MENTIONS) render_mentions_gpu();
	else if (page == GPU_PAGE_MEMBERS) render_members_gpu();
}

static void activate_settings_hit(int action, int arg) {
	if (action == ACT_SETTINGS_STATUS_OPEN) {
		zmc_haptic("tap");
		if (g_set_status_open) {
			g_set_status_open = false;
			g_set_status_closing = true;
		} else {
			g_set_status_open = true;
			g_set_status_closing = false;
		}
		g_set_status_us = platform_now_us();
		g_set_edit_open = false;
		g_set_custom_open = false;
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
		ztd_frame_sync();
		zmc_present();
		return;
	}
	if (action == ACT_SETTINGS_STATUS_SET && arg >= 0 && arg < 4) {
		static const char *const st_keys[4] = { "online", "idle", "dnd", "invisible" };
		zmc_haptic("tap");
		struct ztd_config cfg = config_snapshot();
		g_set_status_open = false;
		g_set_status_closing = true;
		g_set_status_us = platform_now_us();
		if (g_sec_scroll > g_sec_max_scroll) g_sec_scroll = g_sec_max_scroll;
		apply_status(st_keys[arg], cfg.custom_status);
		ztd_frame_sync();
		return;
	}
	if (action == ACT_SETTINGS_CUSTOM_STATUS_OPEN) {
		zmc_haptic("tap");
		struct ztd_config cfg = config_snapshot();
		snprintf(g_edit_custom, sizeof(g_edit_custom), "%s", cfg.custom_status);
		g_set_status_open = false;
		g_set_status_closing = false;
		g_set_custom_open = true;
		g_set_edit_open = false;
		g_set_focus = 4;
		ztd_set_keyboard(true, (int)boards_usable_h());
		zmc_present();
		return;
	}
	if (action == ACT_SETTINGS_CUSTOM_STATUS_FIELD) {
		g_set_focus = 4;
		ztd_set_keyboard(true, (int)(g_set_focus_bot > 0.0 ? g_set_focus_bot : boards_usable_h()));
		zmc_present();
		return;
	}
	if (action == ACT_SETTINGS_CUSTOM_STATUS_SAVE) {
		zmc_haptic("tap");
		struct ztd_config cfg = config_snapshot();
		g_set_custom_open = false;
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
		apply_status(cfg.status[0] ? cfg.status : "online", g_edit_custom);
		return;
	}
	if (action == ACT_SETTINGS_CUSTOM_STATUS_CLEAR) {
		zmc_haptic("tap");
		struct ztd_config cfg = config_snapshot();
		g_edit_custom[0] = '\0';
		g_set_custom_open = false;
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
		apply_status(cfg.status[0] ? cfg.status : "online", "");
		return;
	}
	if (action == ACT_SETTINGS_EDIT_PROFILE) {
		zmc_haptic("tap");
		struct ztd_config cfg = config_snapshot();
		snprintf(g_edit_name, sizeof(g_edit_name), "%s", cfg.global_name);
		snprintf(g_edit_pronouns, sizeof(g_edit_pronouns), "%s", cfg.pronouns);
		snprintf(g_edit_bio, sizeof(g_edit_bio), "%s", cfg.bio);
		g_set_edit_open = !g_set_edit_open;
		g_set_status_open = false;
		g_set_status_closing = false;
		g_set_custom_open = false;
		g_set_focus = 0;
		g_set_msg[0] = '\0';
		ztd_set_keyboard(false, 0);
		zmc_present();
		return;
	}
	if (action == ACT_SETTINGS_FIELD_NAME) {
		g_set_focus = 1;
		ztd_set_keyboard(true, (int)(g_set_focus_bot > 0.0 ? g_set_focus_bot : 340.0));
		zmc_present();
		return;
	}
	if (action == ACT_SETTINGS_FIELD_PRONOUNS) {
		g_set_focus = 2;
		ztd_set_keyboard(true, (int)(g_set_focus_bot > 0.0 ? g_set_focus_bot : 400.0));
		zmc_present();
		return;
	}
	if (action == ACT_SETTINGS_FIELD_BIO) {
		g_set_focus = 3;
		ztd_set_keyboard(true, (int)(g_set_focus_bot > 0.0 ? g_set_focus_bot : 460.0));
		zmc_present();
		return;
	}
	if (action == ACT_SETTINGS_CANCEL_EDIT) {
		g_set_edit_open = false;
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
		zmc_present();
		return;
	}
	if (action == ACT_SETTINGS_SAVE_PROFILE) {
		zmc_haptic("tap");
		g_set_edit_open = false;
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
		snprintf(g_set_msg, sizeof(g_set_msg), "Saving...");
		pthread_t th;
		if (pthread_create(&th, NULL, patch_profile_thread, NULL) == 0) pthread_detach(th);
		zmc_present();
		return;
	}
	if (action == ACT_TOGGLE_THEME) {
		zmc_haptic("tap");
		struct ztd_config cfg = config_snapshot();
		if (zmc.theme == ZMC_THEME_LIGHT) {
			zmc.theme = ZMC_THEME_DARK;
			snprintf(cfg.theme, sizeof(cfg.theme), "dark");
		} else {
			zmc.theme = ZMC_THEME_LIGHT;
			snprintf(cfg.theme, sizeof(cfg.theme), "light");
		}
		zmc.page_solid = true;
		zmc.page_rgb = zmc_bg_color();
		config_set(&cfg);
		async_config_save_deferred();
		zmc_present();
		return;
	}
	if (action == ACT_FN_TOGGLE_MASTER) {
		g_app.fake_nitro.enabled = !g_app.fake_nitro.enabled;
		fake_nitro_save(NULL, &g_app.fake_nitro);
		async_snap_notify_chat_dirty(g_app.active_channel_id);
		zmc_haptic("tap");
		zmc_present();
		return;
	}
	if (action == ACT_FN_TOGGLE_EMOJIS) {
		g_app.fake_nitro.fake_emojis = !g_app.fake_nitro.fake_emojis;
		fake_nitro_save(NULL, &g_app.fake_nitro);
		zmc_haptic("tap");
		zmc_present();
		return;
	}
	if (action == ACT_FN_TOGGLE_STICKERS) {
		g_app.fake_nitro.fake_stickers = !g_app.fake_nitro.fake_stickers;
		fake_nitro_save(NULL, &g_app.fake_nitro);
		zmc_haptic("tap");
		zmc_present();
		return;
	}
	if (action == ACT_FN_TOGGLE_HYPERLINKS) {
		g_app.fake_nitro.hyperlinks = !g_app.fake_nitro.hyperlinks;
		fake_nitro_save(NULL, &g_app.fake_nitro);
		zmc_haptic("tap");
		zmc_present();
		return;
	}
	if (action == ACT_FN_TOGGLE_INLINE) {
		g_app.fake_nitro.render_inline = !g_app.fake_nitro.render_inline;
		fake_nitro_save(NULL, &g_app.fake_nitro);
		async_snap_notify_chat_dirty(g_app.active_channel_id);
		zmc_haptic("tap");
		zmc_present();
		return;
	}
	if (action == ACT_FN_CYCLE_SIZE) {
		if (g_app.fake_nitro.emoji_size == 32) g_app.fake_nitro.emoji_size = 48;
		else if (g_app.fake_nitro.emoji_size == 48) g_app.fake_nitro.emoji_size = 64;
		else g_app.fake_nitro.emoji_size = 32;
		fake_nitro_save(NULL, &g_app.fake_nitro);
		async_snap_notify_chat_dirty(g_app.active_channel_id);
		zmc_haptic("tap");
		zmc_present();
		return;
	}
	if (action == ACT_LOGOUT) {
		zmc_haptic("heavy");
		gateway_stop();
		struct ztd_config cfg = config_snapshot();
		config_clear_token(&cfg);
		store_clear_all();
		platform_clear_live_tile();
		auth_qr_start();
		ztd_nav_go(GPU_PAGE_LOGIN, -1);
	}
}

bool ui_secondary_touch(enum ztd_gpu_page page, int phase, int id, double x, double y, uint32_t time) {
	(void)time;
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	uint64_t now_us = platform_now_us();

	if (phase == 0) {
		g_sec_flinging = false;
		g_sec_dragging = true;
		g_sec_drag_id = id;
		g_sec_down_x = x;
		g_sec_down_y = y;
		g_sec_last_y = y;
		g_sec_down_scroll = g_sec_scroll;
		g_sec_last_us = now_us;
		g_sec_down_us = now_us;
		g_sec_vel = 0.0;
		g_sec_moved = false;
		g_sec_hold_fired = false;
		if (page == GPU_PAGE_MENTIONS && y >= SEC_HDR_H) {
			double rh = MENTION_ROW_H;
			int row = (int)((y - SEC_HDR_H + g_sec_scroll) / rh);
			if (row >= 0) {
				g_sec_press_row = row;
				g_sec_press_fx = fmax(0.0, fmin(1.0, x / fmax(1.0, w)));
				g_sec_press_fy = fmax(0.0, fmin(1.0, fmod(y - SEC_HDR_H + g_sec_scroll, rh) / rh));
				g_sec_press_from = g_sec_press_val;
				g_sec_press_to = 1.0;
				g_sec_press_us = now_us;
				ztd_frame_sync();
			}
		} else if (page == GPU_PAGE_MEMBERS && y >= SEC_HDR_H + 68.0) {
			double list_y = SEC_HDR_H + 68.0 - g_sec_scroll;
			int row = (int)((y - list_y) / MEMBER_ROW_H);
			if (row >= 0 && row < g_n_members) {
				g_sec_press_row = row;
				g_sec_press_fx = fmax(0.0, fmin(1.0, x / fmax(1.0, w)));
				g_sec_press_fy = fmax(0.0, fmin(1.0, fmod(y - list_y, MEMBER_ROW_H) / MEMBER_ROW_H));
				g_sec_press_from = g_sec_press_val;
				g_sec_press_to = 1.0;
				g_sec_press_us = now_us;
				ztd_frame_sync();
			}
		}
		return true;
	}
	if (!g_sec_dragging || id != g_sec_drag_id) return true;
	if (phase == 1) {
		double dy = y - g_sec_last_y;
		double dt_ms = (g_sec_last_us > 0 && now_us > g_sec_last_us) ? (double)(now_us - g_sec_last_us) / 1000.0 : 16.0;
		if (dt_ms < 4.0) dt_ms = 4.0;
		if (dt_ms > 80.0) dt_ms = 80.0;
		if (fabs(y - g_sec_down_y) > (double)INPUT_SLOP_DP || fabs(x - g_sec_down_x) > (double)INPUT_SLOP_DP) {
			g_sec_moved = true;
			wp81_tilt_release_all(now_us);
			if (g_sec_press_row >= 0) {
				g_sec_press_from = g_sec_press_val;
				g_sec_press_to = 0.0;
				g_sec_press_us = now_us;
			}
		}
		if (g_sec_moved && g_sec_down_y >= SEC_HDR_H && !(page == GPU_PAGE_SETTINGS && g_set_status_open)) {
			g_sec_scroll = g_sec_down_scroll - (y - g_sec_down_y);
			if (g_sec_scroll < 0.0) g_sec_scroll = 0.0;
			if (g_sec_scroll > g_sec_max_scroll) g_sec_scroll = g_sec_max_scroll;
			double iv = -(dy / dt_ms) * 1000.0;
			g_sec_vel = g_sec_vel * 0.4 + iv * 0.6;
			zmc_present();
		}
		g_sec_last_y = y;
		g_sec_last_us = now_us;
		return true;
	}
	g_sec_dragging = false;
	wp81_tilt_release_all(now_us);
	if (g_sec_press_row >= 0) {
		g_sec_press_from = g_sec_press_val;
		g_sec_press_to = 0.0;
		g_sec_press_us = now_us;
	}
	if (phase == 2 && !g_sec_moved && !g_sec_hold_fired) {
		double tx = g_sec_down_x, ty = g_sec_down_y;
		if (sec_back_hit_contains(tx, ty)) {
			zmc_haptic("tap");
			app_handle_back();
			return true;
		}
		if (page == GPU_PAGE_SETTINGS) {
			bool hit = false;
			for (int i = g_n_set_hits - 1; i >= 0; i--) {
				const struct sec_hit *ht = &g_set_hits[i];
				if (tx >= ht->x && tx <= ht->x + ht->w && ty >= ht->y && ty <= ht->y + ht->h) {
					if (g_set_status_open && ht->action != ACT_SETTINGS_STATUS_SET &&
					    ht->action != ACT_SETTINGS_CUSTOM_STATUS_OPEN && ht->action != ACT_SETTINGS_STATUS_OPEN) {
						continue;
					}
					activate_settings_hit(ht->action, ht->arg);
					hit = true;
					break;
				}
			}
			if (!hit && g_set_status_open) {
				g_set_status_open = false;
				g_set_status_closing = true;
				g_set_status_us = now_us;
				ztd_frame_sync();
			}
			return true;
		}
		if (page == GPU_PAGE_MENTIONS && ty >= SEC_HDR_H) {
			int idx = (int)((ty - SEC_HDR_H + g_sec_scroll) / MENTION_ROW_H);
			if (idx >= 0 && idx < g_mentions_n) {
				const char *cid = g_mentions_buf[idx].channel_id;
				const char *fallback_name = g_mentions_buf[idx].author_name;
				bool opened = false;
				zmc_haptic("click");
				struct ztd_lists_snap *snap = async_snap_acquire_lists();
				if (snap && snap->dms) {
					for (int i = 0; i < snap->n_dms; i++) {
						if (strcmp(snap->dms[i].id, cid) == 0) {
							char title[128];
							snprintf(title, sizeof(title), "%s", snap->dms[i].name[0] ? snap->dms[i].name : fallback_name);
							async_snap_release_lists(snap);
							ui_pivot_open_dm_pane(cid, title);
							opened = true;
							goto mention_opened;
						}
					}
				}
				if (snap && snap->gchans) {
					for (int i = 0; i < snap->n_gchans; i++) {
						if (strcmp(snap->gchans[i].id, cid) == 0) {
							char gid[32], gname[128] = "", cname[128];
							snprintf(gid, sizeof(gid), "%s", snap->gchans[i].guild_id);
							snprintf(cname, sizeof(cname), "%s", snap->gchans[i].name);
							if (snap->guilds) {
								for (int g = 0; g < snap->n_guilds; g++) {
									if (strcmp(snap->guilds[g].id, gid) == 0) {
										snprintf(gname, sizeof(gname), "%s", snap->guilds[g].name);
										break;
									}
								}
							}
							async_snap_release_lists(snap);
							ui_pivot_open_channel_pane(gid, gname, cid, cname);
							opened = true;
							goto mention_opened;
						}
					}
				}
				async_snap_release_lists(snap);
				if (!opened) {
					char cname[128] = "";
					if (store_get_guild_channel_name(cid, cname, sizeof(cname)) && cname[0]) {
						ui_pivot_open_channel_pane("", "", cid, cname);
					} else {
						ui_pivot_open_dm_pane(cid, fallback_name);
					}
				}
mention_opened:
				ztd_nav_go(GPU_PAGE_PIVOT, -1);
			}
			return true;
		}
		if (page == GPU_PAGE_MEMBERS && ty >= SEC_HDR_H + 68.0) {
			double list_y = SEC_HDR_H + 68.0 - g_sec_scroll;
			int idx = (int)((ty - list_y) / MEMBER_ROW_H);
			if (idx >= 0 && idx < g_n_members && g_members[idx].id[0]) {
				zmc_haptic("tap");
				ui_profile_card_open(g_members[idx].id, g_app.active_channel_is_dm ? "" : g_app.active_guild_id);
			}
			return true;
		}
	} else if (phase == 2 && g_sec_moved && fabs(g_sec_vel) > (double)INPUT_BRAKE_VEL_DP) {
		g_sec_flinging = true;
		g_sec_fling_us = now_us;
	}
	ztd_frame_sync();
	return true;
}

bool ui_secondary_is_typing(enum ztd_gpu_page page) {
	return page == GPU_PAGE_SETTINGS && g_set_focus != 0;
}

void ui_secondary_text(enum ztd_gpu_page page, const char *typed) {
	if (!ui_secondary_is_typing(page) || !typed) return;
	char *dst = NULL;
	size_t cap = 0;
	if (g_set_focus == 1) { dst = g_edit_name; cap = sizeof(g_edit_name); }
	else if (g_set_focus == 2) { dst = g_edit_pronouns; cap = sizeof(g_edit_pronouns); }
	else if (g_set_focus == 3) { dst = g_edit_bio; cap = sizeof(g_edit_bio); }
	else if (g_set_focus == 4) { dst = g_edit_custom; cap = sizeof(g_edit_custom); }
	if (!dst) return;
	size_t len = strlen(dst);
	if (strcmp(typed, "\b") == 0) {
		while (len > 0 && (dst[len - 1] & 0xC0) == 0x80) len--;
		if (len > 0) dst[len - 1] = '\0';
	} else if (strcmp(typed, "\n") == 0 || strcmp(typed, "\r") == 0) {
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
	} else if ((unsigned char)typed[0] >= 32 && len + strlen(typed) + 1 < cap) {
		strcat(dst, typed);
	}
	zmc_present();
}

bool ui_secondary_back(enum ztd_gpu_page page) {
	if (page == GPU_PAGE_SETTINGS) {
		if (g_set_focus != 0) {
			g_set_focus = 0;
			ztd_set_keyboard(false, 0);
			zmc_present();
			return true;
		}
		if (g_set_edit_open || g_set_custom_open || g_set_status_open) {
			g_set_edit_open = false;
			g_set_custom_open = false;
			if (g_set_status_open) {
				g_set_status_open = false;
				g_set_status_closing = true;
				g_set_status_us = platform_now_us();
			}
			ztd_frame_sync();
			zmc_present();
			return true;
		}
		ztd_nav_go(GPU_PAGE_PIVOT, -1);
		return true;
	}
	if (page == GPU_PAGE_MEMBERS) {
		ztd_nav_go(GPU_PAGE_PIVOT, -1);
		return true;
	}
	ztd_nav_go(GPU_PAGE_PIVOT, -1);
	return true;
}

void ui_secondary_on_enter(enum ztd_gpu_page page) {
	g_sec_scroll = 0.0;
	g_sec_vel = 0.0;
	g_sec_flinging = false;
	g_sec_dragging = false;
	g_sec_press_row = -1;
	g_sec_press_val = 0.0;
	g_sec_hold_fired = false;
	g_sec_last_usable_h = 0.0;
	if (page == GPU_PAGE_SETTINGS) {
		g_set_msg[0] = '\0';
		rest_fetch_my_profile_async();
	} else if (page == GPU_PAGE_MENTIONS) {
		if (!g_mentions_buf) g_mentions_buf = calloc(MAX_MENTIONS, sizeof(*g_mentions_buf));
		g_mentions_n = g_mentions_buf ? store_get_mentions(g_mentions_buf, MAX_MENTIONS) : 0;
		async_db_mentions_mark_read();
		rest_fetch_mentions_async();
	} else if (page == GPU_PAGE_MEMBERS) {
		rebuild_members();
	}
}

void ui_secondary_on_leave(enum ztd_gpu_page page) {
	if (page == GPU_PAGE_SETTINGS && g_set_focus != 0) {
		g_set_focus = 0;
		ztd_set_keyboard(false, 0);
	}
	g_sec_flinging = false;
	g_sec_dragging = false;
	g_sec_press_row = -1;
	g_sec_press_val = 0.0;
	wp81_tilt_release_all(platform_now_us());
}

bool ui_secondary_wants_frame(enum ztd_gpu_page page) {
	if (g_sec_flinging || g_sec_press_row >= 0 || wp81_tilt_any_active()) return true;
	if (page == GPU_PAGE_MEMBERS && g_sec_dragging && !g_sec_moved && !g_sec_hold_fired) return true;
	if (page == GPU_PAGE_SETTINGS && (g_set_status_open || g_set_status_closing)) {
		double elapsed_ms = (double)(platform_now_us() - g_set_status_us) / 1000.0;
		float deg = 0.0f, al = 1.0f;
		bool done = false;
		wp81_swivel_eval(elapsed_ms, !g_set_status_closing, &deg, &al, &done);
		return !done;
	}
	return false;
}

void ui_secondary_step_frame(enum ztd_gpu_page page) {
	uint64_t now_us = platform_now_us();
	if (page == GPU_PAGE_SETTINGS && g_set_status_closing) {
		double elapsed_ms = (double)(now_us - g_set_status_us) / 1000.0;
		float deg = 0.0f, al = 1.0f;
		bool done = false;
		wp81_swivel_eval(elapsed_ms, false, &deg, &al, &done);
		if (done) g_set_status_closing = false;
	}
	if (page == GPU_PAGE_MEMBERS && g_sec_dragging && !g_sec_moved && !g_sec_hold_fired &&
	    (now_us - g_sec_down_us) >= 500000ULL) {
		double list_y = SEC_HDR_H + 68.0 - g_sec_scroll;
		int idx = (int)((g_sec_down_y - list_y) / MEMBER_ROW_H);
		if (g_sec_down_y >= SEC_HDR_H + 68.0 && idx >= 0 && idx < g_n_members && g_members[idx].id[0]) {
			g_sec_hold_fired = true;
			wp81_tilt_release_all(now_us);
			g_sec_press_row = -1;
			g_sec_press_val = 0.0;
			zmc_haptic("heavy");
			ui_profile_card_open(g_members[idx].id, g_app.active_channel_is_dm ? "" : g_app.active_guild_id);
			return;
		}
	}
	if (g_sec_flinging) {
		double dt = (g_sec_fling_us > 0 && now_us > g_sec_fling_us)
			? (double)(now_us - g_sec_fling_us) / 1e6 : 0.016;
		if (dt < 0.001) dt = 0.001;
		if (dt > 0.05) dt = 0.05;
		g_sec_fling_us = now_us;
		g_sec_scroll += g_sec_vel * dt;
		g_sec_vel *= (double)expf(-INPUT_DECEL_K * (float)dt);
		if (g_sec_scroll < 0.0) { g_sec_scroll = 0.0; g_sec_vel = 0.0; g_sec_flinging = false; }
		else if (g_sec_scroll > g_sec_max_scroll) { g_sec_scroll = g_sec_max_scroll; g_sec_vel = 0.0; g_sec_flinging = false; }
		else if (fabs(g_sec_vel) < (double)INPUT_STOP_VEL_DP) { g_sec_vel = 0.0; g_sec_flinging = false; }
	}
	if (g_sec_press_row >= 0) {
		g_sec_press_val = ui_tilt_ease((double)g_sec_press_us / 1000.0,
			(double)now_us / 1000.0, g_sec_press_from, g_sec_press_to);
		if (fabs(g_sec_press_val - g_sec_press_to) <= 0.005 && g_sec_press_to == 0.0) {
			g_sec_press_row = -1;
			g_sec_press_val = 0.0;
		}
	}
	wp81_tilt_step(now_us);
}

void ui_boards_wheel(double dy) {
	if (g_ru_open) {
		g_ru_flinging = false;
		g_ru_vel = 0.0;
		g_ru_scroll += dy;
		if (g_ru_scroll < 0.0) g_ru_scroll = 0.0;
		if (g_ru_scroll > g_ru_max_scroll) g_ru_scroll = g_ru_max_scroll;
		return;
	}
	g_sec_flinging = false;
	g_sec_vel = 0.0;
	g_sec_scroll += dy;
	if (g_sec_scroll < 0.0) g_sec_scroll = 0.0;
	if (g_sec_scroll > g_sec_max_scroll) g_sec_scroll = g_sec_max_scroll;
}
