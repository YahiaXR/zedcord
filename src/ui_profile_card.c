#include "ztdiscord.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define PC_DISMISS_MS 240.0
#define PC_DISMISS_DIST_DP 72.0
#define PC_DISMISS_VEL_DP 700.0
#define PC_AVATAR_SZ 64.0
#define PC_PAD_X 16.0
#define PC_BTN_TILT_TAG 0x50524F4643415244ULL
#define PC_BIO_FONT_SIZE 13.0
#define PC_BIO_WRAP_PAD 32.0

enum pc_drag_mode {
	PC_DRAG_NONE = 0,
	PC_DRAG_CARD = 1,
	PC_DRAG_BODY = 2,
};

struct pc_layout {
	double w;
	double usable_h;
	double card_h;
	double card_y;
	double banner_h;
	double body_top;
	double body_bot;
	double body_h;
	double action_h;
	double action_y;
	double btn_x;
	double btn_y;
	double btn_w;
	double btn_h;
	double copy_x;
	double copy_y;
	double copy_w;
	double copy_h;
	double close_cx;
	double close_cy;
	double close_hit_x;
	double close_hit_y;
	double close_hit_sz;
};

static bool g_open = false;
static bool g_opening = false;
static bool g_closing = false;
static bool g_animating = false;
static double g_anim_from_y = 0.0;
static double g_anim_to_y = 0.0;
static double g_anim_dur_ms = WP81_PIVOT_SNAP_MS;
static uint64_t g_anim_start_us = 0;

static double g_offset_y = 0.0;
static float g_vis_alpha = 0.0f;
static double g_last_usable_h = 800.0;
static uint64_t g_last_step_us = 0;

static char g_user_id[32];
static char g_guild_id[32];
static struct ztd_user_profile g_prof;
static uint64_t g_applied_fetched_ms = 0;
static uint64_t g_last_presence_rev = 0;

static char g_bio_cached_text[512];
static char g_bio_cached_gid[32];
static double g_bio_cached_wrap = 0.0;
static int g_bio_cached_scale = 0;
static struct text_span_list *g_bio_spans = NULL;
static struct ztd_shaped_run *g_bio_run = NULL;
static double g_bio_draw_x = 0.0;
static double g_bio_draw_y = 0.0;

static double g_body_scroll = 0.0;
static double g_body_max_scroll = 0.0;
static double g_body_vel = 0.0;
static bool g_body_flinging = false;

static struct input_resampler g_resampler;
static bool g_resampler_inited = false;
static bool g_touch_active = false;
static int g_touch_id = -1;
static bool g_dragging = false;
static enum pc_drag_mode g_drag_mode = PC_DRAG_NONE;
static double g_down_x = 0.0;
static double g_down_y = 0.0;
static double g_last_y = 0.0;
static bool g_down_in_scrim = false;
static bool g_down_in_header = false;
static bool g_down_in_body = false;
static bool g_down_in_btn = false;
static bool g_down_in_copy = false;
static bool g_down_in_close = false;
static bool g_btn_pressed = false;
static bool g_copy_pressed = false;
static bool g_close_pressed = false;
static char g_pc_toast[64];
static uint64_t g_pc_toast_until_ms = 0;

static double clamp_d(double v, double lo, double hi) {
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

static void free_bio_cache(void) {
	if (g_bio_run) {
		gpu_text_run_free(g_bio_run);
		g_bio_run = NULL;
	}
	if (g_bio_spans) {
		text_spans_free(g_bio_spans);
		g_bio_spans = NULL;
	}
	g_bio_cached_text[0] = '\0';
	g_bio_cached_gid[0] = '\0';
	g_bio_cached_wrap = 0.0;
	g_bio_cached_scale = 0;
}

static struct pc_layout compute_layout(double usable_h) {
	struct pc_layout l;
	l.w = zmc.width > 0 ? (double)zmc.width : 360.0;
	l.usable_h = usable_h > 0.0 ? usable_h : (zmc.height > 0 ? (double)zmc.height : 800.0);
	l.card_h = clamp_d(l.usable_h * 0.45, 290.0, 420.0);
	if (l.card_h > l.usable_h) l.card_h = l.usable_h;
	l.card_y = l.usable_h - l.card_h;
	l.banner_h = clamp_d(l.card_h * 0.24, 68.0, 92.0);
	l.body_top = l.banner_h + 38.0;
	l.action_h = 54.0;
	l.body_bot = l.card_h - l.action_h;
	if (l.body_bot < l.body_top + 40.0) l.body_bot = l.body_top + 40.0;
	l.body_h = l.body_bot - l.body_top;
	l.action_y = l.card_h - l.action_h;
	l.copy_w = 44.0;
	l.copy_h = 36.0;
	l.copy_x = l.w - PC_PAD_X - l.copy_w;
	l.copy_y = l.action_y + (l.action_h - l.copy_h) * 0.5;
	l.btn_w = l.w - PC_PAD_X * 2.0 - l.copy_w - 8.0;
	if (l.btn_w < 80.0) l.btn_w = 80.0;
	l.btn_h = 36.0;
	l.btn_x = PC_PAD_X;
	l.btn_y = l.action_y + (l.action_h - l.btn_h) * 0.5;
	l.close_hit_sz = 44.0;
	l.close_hit_x = l.w - l.close_hit_sz - 4.0;
	l.close_hit_y = 4.0;
	l.close_cx = l.close_hit_x + l.close_hit_sz * 0.5;
	l.close_cy = l.close_hit_y + l.close_hit_sz * 0.5;
	return l;
}

static void pick_display_name(const struct ztd_user_profile *p, char *out, size_t n) {
	if (!out || n == 0) return;
	if (p->nick[0]) {
		snprintf(out, n, "%s", p->nick);
	} else if (p->global_name[0]) {
		snprintf(out, n, "%s", p->global_name);
	} else if (p->username[0]) {
		snprintf(out, n, "%s", p->username);
	} else {
		snprintf(out, n, "Unknown");
	}
}

static void format_iso_date(const char *iso, char *out, size_t n) {
	static const char *const months[12] = {
		"Jan", "Feb", "Mar", "Apr", "May", "Jun",
		"Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
	};
	if (!out || n == 0) return;
	out[0] = '\0';
	if (!iso || !iso[0]) return;
	int y = 0, m = 0, d = 0;
	if (sscanf(iso, "%d-%d-%d", &y, &m, &d) == 3 && y > 1990 && m >= 1 && m <= 12 && d >= 1 && d <= 31) {
		snprintf(out, n, "%s %d, %d", months[m - 1], d, y);
	} else {
		snprintf(out, n, "%.10s", iso);
	}
}

static uint32_t blend_rgb(uint32_t bg, uint32_t fg, double t) {
	double r0 = (double)((bg >> 16) & 0xFFu);
	double g0 = (double)((bg >> 8) & 0xFFu);
	double b0 = (double)(bg & 0xFFu);
	double r1 = (double)((fg >> 16) & 0xFFu);
	double g1 = (double)((fg >> 8) & 0xFFu);
	double b1 = (double)(fg & 0xFFu);
	uint32_t r = (uint32_t)clamp_d(r0 + (r1 - r0) * t + 0.5, 0.0, 255.0);
	uint32_t g = (uint32_t)clamp_d(g0 + (g1 - g0) * t + 0.5, 0.0, 255.0);
	uint32_t b = (uint32_t)clamp_d(b0 + (b1 - b0) * t + 0.5, 0.0, 255.0);
	return (r << 16) | (g << 8) | b;
}

static bool resolve_span_user(const char *uid, char *out, size_t n, void *ud) {
	(void)ud;
	struct ztd_user u;
	if (!store_get_user(uid, &u)) return false;
	display_name_pick(u.global_name, u.username, out, n);
	return out[0] != '\0';
}

static bool resolve_span_channel(const char *cid, char *out, size_t n, void *ud) {
	(void)ud;
	return store_get_guild_channel_name(cid, out, n);
}

static void open_external_url(const char *url) {
	if (!url || !url[0]) return;
	if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) return;
	pid_t pid = fork();
	if (pid < 0) return;
	if (pid == 0) {
		pid_t grand = fork();
		if (grand == 0) {
			execlp("xdg-open", "xdg-open", url, (char *)NULL);
			_exit(127);
		}
		_exit(0);
	}
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

static void ensure_bio_shaped(double wrap_w) {
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	if (!g_prof.bio[0]) {
		free_bio_cache();
		return;
	}
	if (g_bio_run && g_bio_spans &&
	    strcmp(g_bio_cached_text, g_prof.bio) == 0 &&
	    strcmp(g_bio_cached_gid, g_guild_id) == 0 &&
	    fabs(g_bio_cached_wrap - wrap_w) < 0.5 &&
	    g_bio_cached_scale == scale) {
		return;
	}
	free_bio_cache();
	struct ztd_config cfg = config_snapshot();
	struct text_span_resolver res;
	memset(&res, 0, sizeof(res));
	res.self_user_id = cfg.user_id;
	res.guild_id = g_guild_id;
	res.resolve_user = resolve_span_user;
	res.resolve_channel = resolve_span_channel;
	g_bio_spans = text_spans_tokenize(g_prof.bio, &res);
	const char *disp = (g_bio_spans && g_bio_spans->display_text) ? g_bio_spans->display_text : g_prof.bio;
	g_bio_run = gpu_text_shape_wrapped(disp, ZTD_FONT_REGULAR, PC_BIO_FONT_SIZE, wrap_w, scale);
	if (g_bio_run && g_bio_spans) {
		gpu_text_compute_span_rects(g_bio_run, g_bio_spans, disp, wrap_w, ZTD_FONT_REGULAR, PC_BIO_FONT_SIZE);
	}
	snprintf(g_bio_cached_text, sizeof(g_bio_cached_text), "%s", g_prof.bio);
	snprintf(g_bio_cached_gid, sizeof(g_bio_cached_gid), "%s", g_guild_id);
	g_bio_cached_wrap = wrap_w;
	g_bio_cached_scale = scale;
}

static void merge_store_user(void) {
	struct ztd_user u;
	if (store_get_user(g_user_id, &u)) {
		if (!g_prof.username[0] && u.username[0])
			snprintf(g_prof.username, sizeof(g_prof.username), "%s", u.username);
		if (!g_prof.global_name[0] && u.global_name[0])
			snprintf(g_prof.global_name, sizeof(g_prof.global_name), "%s", u.global_name);
		if (!g_prof.avatar[0] && u.avatar[0])
			snprintf(g_prof.avatar, sizeof(g_prof.avatar), "%s", u.avatar);
		if (u.status[0])
			snprintf(g_prof.status, sizeof(g_prof.status), "%s", u.status);
		if (u.custom_status[0])
			snprintf(g_prof.custom_status, sizeof(g_prof.custom_status), "%s", u.custom_status);
	}
}

static void poll_hydration(void) {
	if (!g_open || !g_user_id[0]) return;
	struct ztd_user_profile cached;
	if (rest_get_cached_profile(g_user_id, g_guild_id, &cached)) {
		if (cached.fetched_ms != g_applied_fetched_ms || (cached.hydrated && !g_prof.hydrated)) {
			char prev_status[24];
			snprintf(prev_status, sizeof(prev_status), "%s", g_prof.status);
			char prev_custom[160];
			snprintf(prev_custom, sizeof(prev_custom), "%s", g_prof.custom_status);
			g_prof = cached;
			if (!g_prof.status[0] && prev_status[0])
				snprintf(g_prof.status, sizeof(g_prof.status), "%s", prev_status);
			if (!g_prof.custom_status[0] && prev_custom[0])
				snprintf(g_prof.custom_status, sizeof(g_prof.custom_status), "%s", prev_custom);
			g_applied_fetched_ms = cached.fetched_ms;
			merge_store_user();
			free_bio_cache();
			zmc_present();
		}
	}
	uint64_t prev_rev = store_presence_revision();
	if (prev_rev != g_last_presence_rev) {
		g_last_presence_rev = prev_rev;
		merge_store_user();
	}
}

static void start_anim(double from_y, double to_y, double dur_ms, bool opening, bool closing) {
	g_anim_from_y = from_y;
	g_anim_to_y = to_y;
	g_anim_dur_ms = dur_ms > 1.0 ? dur_ms : 1.0;
	g_anim_start_us = platform_now_us();
	g_last_step_us = g_anim_start_us;
	g_opening = opening;
	g_closing = closing;
	g_animating = true;
	g_offset_y = from_y;
	zmc_present();
}

static void start_dismiss(double target_y) {
	g_dragging = false;
	g_drag_mode = PC_DRAG_NONE;
	g_touch_active = false;
	g_touch_id = -1;
	g_btn_pressed = false;
	wp81_tilt_release(PC_BTN_TILT_TAG, platform_now_us());
	start_anim(g_offset_y, target_y, PC_DISMISS_MS, false, true);
}

static bool hit_msg_button(const struct pc_layout *l, double x, double y) {
	double top = l->card_y + g_offset_y + l->btn_y;
	return x >= l->btn_x && x <= l->btn_x + l->btn_w &&
	       y >= top && y <= top + l->btn_h;
}

static void draw_banner(const struct pc_layout *l, double cy, uint32_t acc_rgb) {
	uint32_t fallback = g_prof.has_accent ? (g_prof.accent_color & 0xFFFFFFu) : acc_rgb;
	gpu_batch_rect(0.0, cy, l->w, l->banner_h, fallback, 1.0f);

	if (g_prof.banner[0]) {
		char url[256];
		if (strncmp(g_prof.banner, "https://", 8) == 0 || strncmp(g_prof.banner, "http://", 7) == 0) {
			snprintf(url, sizeof(url), "%s", g_prof.banner);
		} else {
			snprintf(url, sizeof(url), "https://cdn.discordapp.com/banners/%s/%s.png?size=512",
				g_prof.user_id, g_prof.banner);
		}
		int bw = 0, bh = 0;
		gpu_tex_t tex = media_image_tex(url, 512, &bw, &bh);
		if (tex && bw > 0 && bh > 0) {
			double src_ar = (double)bw / (double)bh;
			double dst_ar = l->w / l->banner_h;
			double u0 = 0.0, v0 = 0.0, u1 = 1.0, v1 = 1.0;
			if (src_ar > dst_ar) {
				double crop = dst_ar / src_ar;
				u0 = 0.5 - crop * 0.5;
				u1 = 0.5 + crop * 0.5;
			} else {
				double crop = src_ar / dst_ar;
				v0 = 0.5 - crop * 0.5;
				v1 = 0.5 + crop * 0.5;
			}
			gpu_batch_quad(tex, u0, v0, u1, v1, 0.0, cy, l->w, l->banner_h, 1.0f);
		}
	}

	gpu_batch_rect(0.0, cy, l->w, 22.0, 0x000000u, 0.22f);
	gpu_batch_sdf_rect((l->w - 38.0) * 0.5, cy + 8.0, 38.0, 4.0, 2.0, 0.0, 0xFFFFFFu, 0.65f);
	gpu_batch_sdf_circle(l->close_cx, cy + l->close_cy, 17.0, 0.0, 0x000000u, 0.38f);
	wp81_circle_btn_draw(ICON_CLOSE, l->close_cx, cy + l->close_cy, 34.0, g_close_pressed, wp81_rgba(acc_rgb, 1.0f));
}

void ui_profile_card_open(const char *user_id, const char *guild_id) {
	if (!user_id || !user_id[0]) return;
	ztd_set_keyboard(false, 0);
	ui_picker_close();
	uint64_t now_us = platform_now_us();
	wp81_tilt_release_all(now_us);

	if (!g_resampler_inited) {
		input_resampler_init(&g_resampler);
		g_resampler_inited = true;
	} else {
		input_resampler_reset(&g_resampler);
	}

	free_bio_cache();
	memset(&g_prof, 0, sizeof(g_prof));
	snprintf(g_user_id, sizeof(g_user_id), "%.31s", user_id);
	snprintf(g_guild_id, sizeof(g_guild_id), "%.31s", (guild_id && guild_id[0]) ? guild_id : "");
	snprintf(g_prof.user_id, sizeof(g_prof.user_id), "%s", g_user_id);
	snprintf(g_prof.guild_id, sizeof(g_prof.guild_id), "%s", g_guild_id);
	g_applied_fetched_ms = 0;
	g_last_presence_rev = store_presence_revision();

	merge_store_user();
	struct ztd_config cfg = config_snapshot();
	if (strcmp(g_user_id, cfg.user_id) == 0) {
		if (!g_prof.username[0] && cfg.username[0])
			snprintf(g_prof.username, sizeof(g_prof.username), "%s", cfg.username);
		if (!g_prof.global_name[0] && cfg.global_name[0])
			snprintf(g_prof.global_name, sizeof(g_prof.global_name), "%s", cfg.global_name);
		if (!g_prof.avatar[0] && cfg.avatar[0])
			snprintf(g_prof.avatar, sizeof(g_prof.avatar), "%s", cfg.avatar);
		if (!g_prof.status[0] && cfg.status[0])
			snprintf(g_prof.status, sizeof(g_prof.status), "%s", cfg.status);
		if (!g_prof.custom_status[0] && cfg.custom_status[0])
			snprintf(g_prof.custom_status, sizeof(g_prof.custom_status), "%s", cfg.custom_status);
		if (!g_prof.bio[0] && cfg.bio[0])
			snprintf(g_prof.bio, sizeof(g_prof.bio), "%s", cfg.bio);
		if (!g_prof.pronouns[0] && cfg.pronouns[0])
			snprintf(g_prof.pronouns, sizeof(g_prof.pronouns), "%s", cfg.pronouns);
		if (!g_prof.clan_tag[0] && cfg.clan_tag[0])
			snprintf(g_prof.clan_tag, sizeof(g_prof.clan_tag), "%s", cfg.clan_tag);
	}

	struct ztd_user_profile cached;
	if (rest_get_cached_profile(g_user_id, g_guild_id, &cached)) {
		g_prof = cached;
		g_applied_fetched_ms = cached.fetched_ms;
		merge_store_user();
	}

	rest_fetch_user_profile_async(g_user_id, g_guild_id);

	g_body_scroll = 0.0;
	g_body_max_scroll = 0.0;
	g_body_vel = 0.0;
	g_body_flinging = false;
	g_touch_active = false;
	g_touch_id = -1;
	g_dragging = false;
	g_drag_mode = PC_DRAG_NONE;
	g_btn_pressed = false;
	g_copy_pressed = false;
	g_close_pressed = false;
	g_vis_alpha = 0.0f;

	double uh = ztd_usable_h();
	if (uh <= 0.0) uh = zmc.height > 0 ? (double)zmc.height : 800.0;
	g_last_usable_h = uh;
	struct pc_layout l = compute_layout(uh);

	g_open = true;
	start_anim(l.card_h + 24.0, 0.0, WP81_PIVOT_SNAP_MS, true, false);
	store_wake_ui();
}

void ui_profile_card_close(void) {
	if (!g_open) return;
	g_open = false;
	g_opening = false;
	g_closing = false;
	g_animating = false;
	g_dragging = false;
	g_touch_active = false;
	g_touch_id = -1;
	g_drag_mode = PC_DRAG_NONE;
	g_btn_pressed = false;
	g_body_flinging = false;
	g_body_vel = 0.0;
	g_offset_y = 0.0;
	g_vis_alpha = 0.0f;
	wp81_tilt_release(PC_BTN_TILT_TAG, platform_now_us());
	free_bio_cache();
	zmc_present();
}

bool ui_profile_card_is_open(void) {
	return g_open;
}

bool ui_profile_card_wants_frame(void) {
	return g_open && (g_animating || g_body_flinging || g_dragging || wp81_tilt_any_active());
}

void ui_profile_card_step_frame(void) {
	if (!g_open) return;
	uint64_t now_us = platform_now_us();
	double dt_s = g_last_step_us > 0 && now_us >= g_last_step_us
		? (double)(now_us - g_last_step_us) / 1000000.0
		: (1.0 / 60.0);
	g_last_step_us = now_us;
	dt_s = clamp_d(dt_s, 0.001, 0.05);

	wp81_tilt_step(now_us);
	poll_hydration();

	struct pc_layout l = compute_layout(g_last_usable_h);

	if (g_animating) {
		double elapsed_ms = now_us >= g_anim_start_us
			? (double)(now_us - g_anim_start_us) / 1000.0
			: 0.0;
		double t = clamp_d(elapsed_ms / g_anim_dur_ms, 0.0, 1.0);
		double e = wp81_quintic_out(t);
		g_offset_y = g_anim_from_y + (g_anim_to_y - g_anim_from_y) * e;
		if (g_opening) {
			g_vis_alpha = (float)e;
		} else if (g_closing) {
			g_vis_alpha = (float)(1.0 - e);
		} else {
			g_vis_alpha = 1.0f - (float)fmin(0.6, fabs(g_offset_y) / (l.card_h * 0.9));
		}
		if (t >= 1.0) {
			g_animating = false;
			g_offset_y = g_anim_to_y;
			if (g_closing) {
				ui_profile_card_close();
				return;
			}
			g_opening = false;
			g_vis_alpha = 1.0f;
		}
	} else if (g_dragging) {
		g_vis_alpha = 1.0f - (float)fmin(0.6, fabs(g_offset_y) / (l.card_h * 0.9));
	}

	if (g_body_flinging) {
		g_body_scroll += g_body_vel * dt_s;
		g_body_vel *= exp(-(double)INPUT_DECEL_K * dt_s);
		if (g_body_scroll < 0.0) {
			g_body_scroll = 0.0;
			g_body_vel = 0.0;
			g_body_flinging = false;
		} else if (g_body_scroll > g_body_max_scroll) {
			g_body_scroll = g_body_max_scroll;
			g_body_vel = 0.0;
			g_body_flinging = false;
		} else if (fabs(g_body_vel) < (double)INPUT_STOP_VEL_DP) {
			g_body_vel = 0.0;
			g_body_flinging = false;
		}
	}
}

void ui_profile_card_resized(void) {
	free_bio_cache();
	g_dragging = false;
	g_drag_mode = PC_DRAG_NONE;
	g_touch_active = false;
	g_touch_id = -1;
	g_btn_pressed = false;
	g_copy_pressed = false;
	g_close_pressed = false;
}

bool ui_profile_card_back(void) {
	if (!g_open) return false;
	if (g_closing) return true;
	struct pc_layout l = compute_layout(g_last_usable_h);
	start_dismiss(l.card_h + 40.0);
	return true;
}

void ui_profile_card_render(double usable_h) {
	if (!g_open) return;
	g_last_usable_h = usable_h > 0.0 ? usable_h : g_last_usable_h;
	poll_hydration();

	struct pc_layout l = compute_layout(g_last_usable_h);
	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t card_bg = light ? 0xF7F7F7u : 0x161616u;
	uint32_t fg_rgb = light ? 0x111111u : 0xFFFFFFu;
	uint32_t muted_rgb = light ? 0x5E5E5Eu : 0x9A9A9Au;
	uint32_t div_rgb = light ? 0xDCDCDCu : 0x2B2B2Bu;
	uint32_t acc_rgb = zmc.accent & 0xFFFFFFu;

	float vis = g_vis_alpha;
	if (vis < 0.0f) vis = 0.0f;
	if (vis > 1.0f) vis = 1.0f;

	gpu_batch_rect(0.0, 0.0, l.w, l.usable_h, 0x000000u, 0.55f * vis);

	double cy = l.card_y + g_offset_y;
	double swivel_deg = clamp_d((g_offset_y / l.card_h) * 14.0, -14.0, 14.0);

	gpu_batch_push_alpha(vis);
	if (fabs(swivel_deg) > 0.05) {
		gpu_batch_push_swivel(cy, l.card_h, swivel_deg);
	}

	gpu_batch_rect(0.0, cy, l.w, l.card_h, card_bg, 1.0f);
	gpu_batch_rect(0.0, cy, l.w, 1.0, div_rgb, 1.0f);

	draw_banner(&l, cy, acc_rgb);

	char dname[96];
	pick_display_name(&g_prof, dname, sizeof(dname));

	double av_x = PC_PAD_X;
	double av_y = cy + l.banner_h - PC_AVATAR_SZ * 0.5;
	gpu_batch_sdf_circle(av_x + PC_AVATAR_SZ * 0.5, av_y + PC_AVATAR_SZ * 0.5,
		PC_AVATAR_SZ * 0.5 + 3.0, 0.0, card_bg, 1.0f);
	ui_gpu_avatar("avatars", g_prof.user_id, g_prof.avatar, dname,
		av_x, av_y, PC_AVATAR_SZ,
		g_prof.status[0] ? g_prof.status : "offline", card_bg);

	double body_top_abs = cy + l.body_top;
	double body_w = l.w - PC_PAD_X * 2.0;
	gpu_batch_scissor_push(0.0, body_top_abs, l.w, l.body_h);

	double y = body_top_abs + 4.0 - g_body_scroll;
	double content_start_y = y;

	gpu_text_draw_str(dname, ZTD_FONT_SEMILIGHT, 22.0, PC_PAD_X, y, body_w, true, fg_rgb, 1.0f);
	y += 28.0;

	char handle_line[180];
	if (g_prof.username[0] && g_prof.pronouns[0]) {
		snprintf(handle_line, sizeof(handle_line), "@%s  •  %s", g_prof.username, g_prof.pronouns);
	} else if (g_prof.username[0]) {
		snprintf(handle_line, sizeof(handle_line), "@%s", g_prof.username);
	} else if (g_prof.pronouns[0]) {
		snprintf(handle_line, sizeof(handle_line), "%s", g_prof.pronouns);
	} else {
		handle_line[0] = '\0';
	}

	if (handle_line[0] || g_prof.clan_tag[0]) {
		double tag_reserve = 0.0;
		double tag_w = 0.0;
		if (g_prof.clan_tag[0]) {
			tag_w = gpu_text_measure_width(g_prof.clan_tag, ZTD_FONT_SEMIBOLD, 10.0) + 12.0;
			tag_reserve = tag_w + 8.0;
		}
		double hw = body_w - tag_reserve;
		if (handle_line[0] && hw > 20.0) {
			gpu_text_draw_str(handle_line, ZTD_FONT_REGULAR, 12.5, PC_PAD_X, y, hw, true, muted_rgb, 1.0f);
		}
		if (g_prof.clan_tag[0]) {
			double used_hw = handle_line[0] ? fmin(gpu_text_measure_width(handle_line, ZTD_FONT_REGULAR, 12.5), hw) : 0.0;
			double tx = PC_PAD_X + (used_hw > 0.0 ? used_hw + 8.0 : 0.0);
			uint32_t tag_bg = blend_rgb(card_bg, acc_rgb, 0.18);
			gpu_batch_sdf_rect(tx, y + 1.0, tag_w, 17.0, 3.0, 0.0, tag_bg, 1.0f);
			gpu_batch_sdf_rect(tx, y + 1.0, tag_w, 17.0, 3.0, 1.0, acc_rgb, 0.6f);
			gpu_text_draw_str(g_prof.clan_tag, ZTD_FONT_SEMIBOLD, 10.0, tx + 6.0, y + 2.5, tag_w - 10.0, false, acc_rgb, 1.0f);
		}
		y += 22.0;
	}

	if (g_prof.custom_status[0]) {
		gpu_text_draw_str(g_prof.custom_status, ZTD_FONT_REGULAR, 12.5, PC_PAD_X, y, body_w, true, acc_rgb, 1.0f);
		y += 20.0;
	}

	y += 4.0;
	gpu_batch_rect(PC_PAD_X, y, body_w, 1.0, div_rgb, 1.0f);
	y += 10.0;

	char created_str[48];
	format_snowflake_date(g_prof.user_id, created_str, sizeof(created_str));
	char joined_str[48];
	format_iso_date(g_prof.joined_at, joined_str, sizeof(joined_str));

	if (joined_str[0]) {
		double col_w = (body_w - 12.0) * 0.5;
		gpu_text_draw_str("MEMBER SINCE", ZTD_FONT_SEMIBOLD, 9.5, PC_PAD_X, y, col_w, true, muted_rgb, 1.0f);
		gpu_text_draw_str("SERVER JOINED", ZTD_FONT_SEMIBOLD, 9.5, PC_PAD_X + col_w + 12.0, y, col_w, true, muted_rgb, 1.0f);
		y += 14.0;
		gpu_text_draw_str(created_str, ZTD_FONT_REGULAR, 12.5, PC_PAD_X, y, col_w, true, fg_rgb, 1.0f);
		gpu_text_draw_str(joined_str, ZTD_FONT_REGULAR, 12.5, PC_PAD_X + col_w + 12.0, y, col_w, true, fg_rgb, 1.0f);
		y += 24.0;
	} else {
		gpu_text_draw_str("MEMBER SINCE", ZTD_FONT_SEMIBOLD, 9.5, PC_PAD_X, y, body_w, true, muted_rgb, 1.0f);
		y += 14.0;
		gpu_text_draw_str(created_str, ZTD_FONT_REGULAR, 12.5, PC_PAD_X, y, body_w, true, fg_rgb, 1.0f);
		y += 24.0;
	}

	if (g_prof.bio[0]) {
		gpu_text_draw_str("ABOUT ME", ZTD_FONT_SEMIBOLD, 9.5, PC_PAD_X, y, body_w, true, muted_rgb, 1.0f);
		y += 15.0;
		ensure_bio_shaped(body_w);
		g_bio_draw_x = PC_PAD_X;
		g_bio_draw_y = y;
		if (g_bio_run) {
			gpu_text_draw_spanned_ex(g_bio_run, g_bio_spans, PC_PAD_X, y, fg_rgb, acc_rgb, false, 0u, 1.0f);
			y += (double)g_bio_run->height_pt + 12.0;
		}
	} else {
		free_bio_cache();
	}

	if (g_prof.n_roles > 0) {
		gpu_text_draw_str("ROLES", ZTD_FONT_SEMIBOLD, 9.5, PC_PAD_X, y, body_w, true, muted_rgb, 1.0f);
		y += 16.0;
		double rx = PC_PAD_X;
		double row_h = 22.0;
		double gap = 6.0;
		for (int i = 0; i < g_prof.n_roles && i < 8; i++) {
			if (!g_prof.role_names[i][0]) continue;
			uint32_t rcol = g_prof.role_colors[i] ? (g_prof.role_colors[i] & 0xFFFFFFu) : muted_rgb;
			double tw = gpu_text_measure_width(g_prof.role_names[i], ZTD_FONT_SEMIBOLD, 11.0);
			double cw = fmin(body_w, tw + 24.0);
			if (rx > PC_PAD_X && rx + cw > PC_PAD_X + body_w) {
				rx = PC_PAD_X;
				y += row_h + 5.0;
			}
			uint32_t rbg = blend_rgb(card_bg, rcol, light ? 0.14 : 0.20);
			gpu_batch_sdf_rect(rx, y, cw, row_h, 3.0, 0.0, rbg, 1.0f);
			gpu_batch_sdf_circle(rx + 9.0, y + row_h * 0.5, 3.8, 0.0, rcol, 1.0f);
			gpu_text_draw_str(g_prof.role_names[i], ZTD_FONT_SEMIBOLD, 11.0,
				rx + 17.0, y + 3.5, cw - 22.0, true, fg_rgb, 1.0f);
			rx += cw + gap;
		}
		y += row_h + 12.0;
	}

	if (g_prof.hydrated) {
		char mut_line[96];
		snprintf(mut_line, sizeof(mut_line), "%d mutual server%s  •  %d mutual friend%s",
			g_prof.mutual_guilds, g_prof.mutual_guilds == 1 ? "" : "s",
			g_prof.mutual_friends, g_prof.mutual_friends == 1 ? "" : "s");
		gpu_text_draw_str(mut_line, ZTD_FONT_REGULAR, 11.5, PC_PAD_X, y, body_w, true, muted_rgb, 1.0f);
		y += 22.0;
	} else {
		gpu_text_draw_str("loading profile...", ZTD_FONT_REGULAR, 11.5, PC_PAD_X, y, body_w, true, muted_rgb, 0.8f);
		y += 20.0;
	}

	double total_content_h = (y - content_start_y) + 8.0;
	double new_max = total_content_h > l.body_h ? (total_content_h - l.body_h) : 0.0;
	g_body_max_scroll = new_max;
	if (g_body_scroll > g_body_max_scroll) g_body_scroll = g_body_max_scroll;
	if (g_body_scroll < 0.0) g_body_scroll = 0.0;

	gpu_batch_scissor_pop();

	double action_abs_y = cy + l.action_y;
	double btn_abs_y = cy + l.btn_y;
	gpu_batch_rect(0.0, action_abs_y, l.w, l.action_h, card_bg, 1.0f);
	gpu_batch_rect(0.0, action_abs_y, l.w, 1.0, div_rgb, 1.0f);

	float press = 0.0f, fx = 0.5f, fy = 0.5f;
	bool has_tilt = wp81_tilt_query(PC_BTN_TILT_TAG, &press, &fx, &fy);
	if (has_tilt && press > 0.001f) {
		gpu_batch_push_tilt(l.btn_x, btn_abs_y, l.btn_w, l.btn_h, press, fx, fy);
	}
	if (g_btn_pressed) {
		gpu_batch_rect(l.btn_x, btn_abs_y, l.btn_w, l.btn_h, acc_rgb, 1.0f);
		gpu_text_draw_str_centred("message", ZTD_FONT_SEMIBOLD, 14.5,
			l.btn_x + l.btn_w * 0.5, btn_abs_y + 8.5, 0xFFFFFFu, 1.0f);
	} else {
		gpu_batch_sdf_rect(l.btn_x, btn_abs_y, l.btn_w, l.btn_h, 0.0, 1.8, acc_rgb, 1.0f);
		gpu_text_draw_str_centred("message", ZTD_FONT_SEMIBOLD, 14.5,
			l.btn_x + l.btn_w * 0.5, btn_abs_y + 8.5, acc_rgb, 1.0f);
	}
	if (has_tilt && press > 0.001f) {
		gpu_batch_pop_transform();
	}

	double copy_abs_y = cy + l.copy_y;
	if (g_copy_pressed) {
		gpu_batch_rect(l.copy_x, copy_abs_y, l.copy_w, l.copy_h, acc_rgb, 1.0f);
		wp81_icon_draw(ICON_COPY, l.copy_x + l.copy_w * 0.5, copy_abs_y + l.copy_h * 0.5,
			20.0, wp81_rgba(0xFFFFFFu, 1.0f));
	} else {
		gpu_batch_sdf_rect(l.copy_x, copy_abs_y, l.copy_w, l.copy_h, 0.0, 1.8, acc_rgb, 1.0f);
		wp81_icon_draw(ICON_COPY, l.copy_x + l.copy_w * 0.5, copy_abs_y + l.copy_h * 0.5,
			20.0, wp81_rgba(acc_rgb, 1.0f));
	}

	uint64_t now_ms = platform_now_ms();
	if (g_pc_toast[0] && now_ms < g_pc_toast_until_ms) {
		double tw = fmin(l.w - 32.0, 160.0);
		double tx = (l.w - tw) * 0.5;
		double ty = cy - 42.0;
		if (ty < 12.0) ty = cy + 12.0;
		gpu_batch_sdf_rect(tx, ty, tw, 32.0, 0.0, 0.0, acc_rgb, 0.96f);
		gpu_text_draw_str_centred(g_pc_toast, ZTD_FONT_SEMIBOLD, 12.5,
			tx + tw * 0.5, ty + 7.5, 0xFFFFFFu, 1.0f);
	}

	if (fabs(swivel_deg) > 0.05) {
		gpu_batch_pop_transform();
	}
	gpu_batch_pop_alpha();
}

static bool hit_bio_url_and_open(double x, double y) {
	if (!g_bio_spans || !g_bio_spans->rects || !g_bio_spans->spans) return false;
	for (int i = 0; i < g_bio_spans->n_rects; i++) {
		const struct text_span_rect *rc = &g_bio_spans->rects[i];
		if (rc->kind != SPAN_URL && rc->kind != SPAN_MASKED_URL) continue;
		double rx = g_bio_draw_x + (double)rc->x;
		double ry = g_bio_draw_y + (double)rc->y;
		if (x >= rx - 4.0 && x <= rx + (double)rc->w + 4.0 &&
		    y >= ry - 4.0 && y <= ry + (double)rc->h + 4.0) {
			if (rc->span_idx < (uint16_t)g_bio_spans->n_spans) {
				const struct text_span *sp = &g_bio_spans->spans[rc->span_idx];
				if (sp->target[0]) {
					open_external_url(sp->target);
					return true;
				}
			}
		}
	}
	return false;
}

bool ui_profile_card_touch(int phase, int id, double x, double y, uint32_t time, double usable_h) {
	(void)time;
	if (!g_open) return false;
	g_last_usable_h = usable_h > 0.0 ? usable_h : g_last_usable_h;
	if (g_closing) return true;

	struct pc_layout l = compute_layout(g_last_usable_h);
	double cy = l.card_y + g_offset_y;
	int64_t now_ns = input_mono_ns();
	uint64_t now_us = platform_now_us();

	if (!g_resampler_inited) {
		input_resampler_init(&g_resampler);
		g_resampler_inited = true;
	}

	if (phase == 0) {
		g_body_flinging = false;
		g_body_vel = 0.0;
		g_touch_active = true;
		g_touch_id = id;
		g_down_x = x;
		g_down_y = y;
		g_last_y = y;
		g_drag_mode = PC_DRAG_NONE;
		g_dragging = false;

		g_down_in_scrim = (y < cy);
		g_down_in_close = !g_down_in_scrim &&
			(x >= l.close_hit_x && x <= l.close_hit_x + l.close_hit_sz &&
			 y >= cy + l.close_hit_y && y <= cy + l.close_hit_y + l.close_hit_sz);
		g_down_in_copy = !g_down_in_scrim &&
			(x >= l.copy_x && x <= l.copy_x + l.copy_w &&
			 y >= cy + l.copy_y && y <= cy + l.copy_y + l.copy_h);
		g_down_in_btn = !g_down_in_scrim && !g_down_in_copy && hit_msg_button(&l, x, y);
		g_down_in_header = !g_down_in_scrim && !g_down_in_close && (y < cy + l.body_top);
		g_down_in_body = !g_down_in_scrim && !g_down_in_header && !g_down_in_close && (y < cy + l.body_bot);

		input_resampler_push_down(&g_resampler, id, (float)x, (float)y, now_ns);
		if (g_down_in_close) {
			g_close_pressed = true;
		} else if (g_down_in_copy) {
			g_copy_pressed = true;
		} else if (g_down_in_btn) {
			g_btn_pressed = true;
			double fx = clamp_d((x - l.btn_x) / (l.btn_w > 1.0 ? l.btn_w : 1.0), 0.0, 1.0);
			double fy = clamp_d((y - (cy + l.btn_y)) / (l.btn_h > 1.0 ? l.btn_h : 1.0), 0.0, 1.0);
			wp81_tilt_begin(PC_BTN_TILT_TAG, (float)l.btn_x, (float)(cy + l.btn_y),
				(float)l.btn_w, (float)l.btn_h, (float)fx, (float)fy, now_us);
		}
		zmc_present();
		return true;
	}

	if (phase == 1) {
		if (!g_touch_active || id != g_touch_id) return true;
		double dy_total = y - g_down_y;
		double dx_total = x - g_down_x;
		double dy = y - g_last_y;
		g_last_y = y;

		input_resampler_push_move(&g_resampler, id, (float)x, (float)y, now_ns);

		if (g_drag_mode == PC_DRAG_NONE && (fabs(dy_total) > 8.0 || fabs(dx_total) > 8.0)) {
			g_close_pressed = false;
			g_copy_pressed = false;
			if (g_btn_pressed) {
				g_btn_pressed = false;
				wp81_tilt_release(PC_BTN_TILT_TAG, now_us);
			}
			if (g_down_in_scrim) {
				g_drag_mode = PC_DRAG_NONE;
			} else if (g_down_in_header || g_down_in_btn || g_down_in_copy) {
				g_drag_mode = PC_DRAG_CARD;
				g_animating = false;
				g_opening = false;
				g_dragging = true;
			} else if (g_down_in_body) {
				bool at_top = (g_body_scroll <= 0.5 && dy_total > 0.0);
				bool at_bot = (g_body_scroll >= g_body_max_scroll - 0.5 && dy_total < 0.0);
				if (g_body_max_scroll <= 1.0 || at_top || at_bot) {
					g_drag_mode = PC_DRAG_CARD;
					g_animating = false;
					g_opening = false;
					g_dragging = true;
				} else {
					g_drag_mode = PC_DRAG_BODY;
				}
			}
		}

		if (g_drag_mode == PC_DRAG_BODY) {
			g_body_scroll -= dy;
			if (g_body_scroll < 0.0) {
				double overflow = -g_body_scroll;
				g_body_scroll = 0.0;
				g_drag_mode = PC_DRAG_CARD;
				g_animating = false;
				g_opening = false;
				g_dragging = true;
				g_offset_y += overflow;
			} else if (g_body_scroll > g_body_max_scroll) {
				double overflow = g_body_scroll - g_body_max_scroll;
				g_body_scroll = g_body_max_scroll;
				g_drag_mode = PC_DRAG_CARD;
				g_animating = false;
				g_opening = false;
				g_dragging = true;
				g_offset_y -= overflow;
			}
		} else if (g_drag_mode == PC_DRAG_CARD) {
			g_offset_y += dy;
			g_vis_alpha = 1.0f - (float)fmin(0.6, fabs(g_offset_y) / (l.card_h * 0.9));
		}

		zmc_present();
		return true;
	}

	if (phase == 2 || phase == 3) {
		if (!g_touch_active || id != g_touch_id) return true;
		float rel_vy = 0.0f;
		if (phase == 2) {
			input_resampler_push_up(&g_resampler, id, now_ns);
			rel_vy = input_resampler_release_velocity(&g_resampler, true, 1.0f);
		} else {
			input_resampler_cancel(&g_resampler);
		}

		g_touch_active = false;
		g_touch_id = -1;
		bool was_btn = g_btn_pressed;
		bool was_copy = g_copy_pressed;
		bool was_close = g_close_pressed;
		g_btn_pressed = false;
		g_copy_pressed = false;
		g_close_pressed = false;
		wp81_tilt_release(PC_BTN_TILT_TAG, now_us);

		if (g_drag_mode == PC_DRAG_CARD) {
			g_dragging = false;
			if (phase == 2 && (fabs(g_offset_y) >= PC_DISMISS_DIST_DP || fabs((double)rel_vy) >= PC_DISMISS_VEL_DP)) {
				int dir = (fabs((double)rel_vy) >= PC_DISMISS_VEL_DP)
					? (rel_vy < 0.0f ? -1 : 1)
					: (g_offset_y < 0.0 ? -1 : 1);
				double target = dir < 0 ? (-l.card_h - 40.0) : (l.card_h + 40.0);
				start_dismiss(target);
			} else {
				start_anim(g_offset_y, 0.0, PC_DISMISS_MS, false, false);
			}
		} else if (g_drag_mode == PC_DRAG_BODY) {
			if (phase == 2 && fabs((double)rel_vy) > 40.0) {
				g_body_vel = clamp_d(-(double)rel_vy, -(double)INPUT_MAX_VEL_DP, (double)INPUT_MAX_VEL_DP);
				g_body_flinging = true;
			}
		} else if (phase == 2) {
			float lx = 0.0f, ly = 0.0f;
			double ux = x, uy = y;
			if (input_resampler_last_pos(ztd_global_resampler(), id, &lx, &ly)) {
				ux = (double)lx;
				uy = (double)ly;
			}
			bool hit_close = (ux >= l.close_hit_x && ux <= l.close_hit_x + l.close_hit_sz &&
			                  uy >= cy + l.close_hit_y && uy <= cy + l.close_hit_y + l.close_hit_sz);
			bool hit_copy = (ux >= l.copy_x && ux <= l.copy_x + l.copy_w &&
			                 uy >= cy + l.copy_y && uy <= cy + l.copy_y + l.copy_h);
			if (g_down_in_scrim || (was_close && hit_close)) {
				start_dismiss(l.card_h + 40.0);
			} else if (was_copy && hit_copy) {
				char id_copy[32];
				snprintf(id_copy, sizeof(id_copy), "%s", g_prof.user_id);
				if (id_copy[0]) {
					zmc_haptic("tap");
					platform_copy_text(id_copy);
					ui_chat_set_toast("copied ID");
					snprintf(g_pc_toast, sizeof(g_pc_toast), "copied ID");
					g_pc_toast_until_ms = platform_now_ms() + 2400ULL;
				}
			} else if (was_btn && hit_msg_button(&l, ux, uy)) {
				char dm_id[32] = "";
				char dname[96];
				pick_display_name(&g_prof, dname, sizeof(dname));
				bool found = store_find_user_dm(g_prof.user_id, dm_id, sizeof(dm_id)) && dm_id[0];
				ui_profile_card_close();
				if (found) {
					ui_pivot_open_dm_pane(dm_id, dname);
					ztd_nav_go(GPU_PAGE_PIVOT, -1);
				} else {
					rest_open_dm_async(g_prof.user_id, dname);
					ztd_nav_go(GPU_PAGE_PIVOT, -1);
				}
			} else if (g_down_in_body) {
				hit_bio_url_and_open(x, y);
			}
		}

		g_drag_mode = PC_DRAG_NONE;
		zmc_present();
		return true;
	}

	return true;
}
