#include "ztdiscord.h"

#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define BUBBLE_PAD_X 12.0
#define BUBBLE_PAD_Y 8.0
#define AV_CHAT_SZ 32.0
#define MAX_VIS_MSGS 64
#define MAX_MEDIA_QUADS 128
#define MAX_INLINE_TOKENS 128
#define MAX_FB_AVATARS 64
#define MAX_VOICE_BARS 2048
#define MAX_TEXT_OVERLAYS 512
#define MAX_VIS_ANIM_KEYS 128
#define MENU_ITEM_H 48.0

struct att_hit {
	double x, y, w, h;
	int att_idx;
	bool is_video;
	bool is_image;
};

struct react_hit {
	double x, y, w, h;
	int react_idx;
};

struct voice_hit {
	double x, y, w, h;
	char msg_id[32];
	char url[512];
};

struct msg_geom {
	bool mine;
	bool is_voice;
	bool is_system;
	double bx, bw, bh, row_h;
	double av_x, av_y;
	double meta_y, fwd_y, fwd_bar_bot, reply_y, content_y, content_h;
	double embed_x, embeds_y, embed_w, embeds_h;
	double invite_x, invites_y, invite_w, invites_h;
	struct att_hit atts[ZTD_MSG_MAX_ATTS];
	double att_y[ZTD_MSG_MAX_ATTS];
	double att_w[ZTD_MSG_MAX_ATTS];
	double att_h[ZTD_MSG_MAX_ATTS];
	bool att_is_voice[ZTD_MSG_MAX_ATTS];
	bool att_is_media[ZTD_MSG_MAX_ATTS];
	bool att_is_vid[ZTD_MSG_MAX_ATTS];
	int n_atts;
	double stk_y[ZTD_MSG_MAX_STKS];
	int n_stks;
	struct react_hit reacts[ZTD_MSG_MAX_REACTS];
	int n_reacts;
	struct voice_hit voices[2];
	int n_voices;
};

struct vis_entry {
	int idx;
	double raw_y0;
	double raw_h;
	bool pressed;
	struct msg_geom g;
};

struct media_quad_item {
	gpu_tex_t tex;
	float u0, v0, u1, v1;
	double x, y, w, h;
	double radius;
	bool pressed;
	double p_bx, p_y, p_bw, p_bh;
	bool is_vid_overlay;
};

struct fb_avatar_item {
	double cx, cy, r;
	uint32_t bg_rgb;
	char initial[8];
	bool pressed;
	double p_bx, p_y, p_bw, p_bh;
};

struct inline_text_item {
	char text[256];
	double x, y;
	uint32_t rgb;
	bool pressed;
	double p_bx, p_y, p_bw, p_bh;
};

struct voice_bar_item {
	double x, y, w, h;
	uint32_t rgb;
	float alpha;
	bool pressed;
	double p_bx, p_y, p_bw, p_bh;
};

struct text_overlay_item {
	char text[168];
	int font_id;
	double size_pt;
	double x, y, max_w;
	bool centred;
	uint32_t rgb;
	float alpha;
	bool pressed;
	double p_bx, p_y, p_bw, p_bh;
};

struct comp_layout {
	double row_y;
	double plus_x, plus_w;
	double box_x, box_w;
	double emo_x, emo_w;
	double send_x, send_w;
	double btn_y, btn_h;
};

static char g_loaded_ch[32];
static uint64_t g_last_snap_seq = 0;
static uint64_t g_last_older_req = 0;
static uint64_t g_last_newer_req = 0;
static bool g_history_loading = false;
static int g_layout_w = 0, g_layout_scale = 0, g_layout_theme = -1;
static uint32_t g_layout_accent = 0;
static uint64_t g_frame_gen = 1;

static int g_n_rows = 0;
static int g_row_cap = 0;
static double *g_row_y = NULL;
static double *g_row_h = NULL;
static char (*g_row_id)[32] = NULL;
static double g_total_h = 0;

static bool ensure_row_cap(int need) {
	if (need <= g_row_cap) return true;
	int cap = g_row_cap > 0 ? g_row_cap : 128;
	while (cap < need) cap *= 2;
	double *ny = realloc(g_row_y, (size_t)cap * sizeof(double));
	double *nh = realloc(g_row_h, (size_t)cap * sizeof(double));
	char (*ni)[32] = realloc(g_row_id, (size_t)cap * sizeof(*g_row_id));
	if (!ny || !nh || !ni) {
		if (ny) g_row_y = ny;
		if (nh) g_row_h = nh;
		if (ni) g_row_id = ni;
		return false;
	}
	g_row_y = ny;
	g_row_h = nh;
	g_row_id = ni;
	g_row_cap = cap;
	return true;
}

static void free_row_arrays(void) {
	free(g_row_y);
	free(g_row_h);
	free(g_row_id);
	g_row_y = NULL;
	g_row_h = NULL;
	g_row_id = NULL;
	g_row_cap = 0;
	g_n_rows = 0;
	g_total_h = 0.0;
}

static int row_lower_bound(double y) {
	int lo = 0, hi = g_n_rows;
	while (lo < hi) {
		int mid = lo + (hi - lo) / 2;
		if (g_row_y[mid] + g_row_h[mid] <= y) lo = mid + 1;
		else hi = mid;
	}
	return lo;
}

static int row_at_y(double y) {
	if (g_n_rows <= 0) return -1;
	int idx = row_lower_bound(y);
	if (idx >= 0 && idx < g_n_rows) {
		if (y >= g_row_y[idx] && y <= g_row_y[idx] + g_row_h[idx]) return idx;
	}
	return -1;
}

static double g_scroll = 0;
static double g_vel_y = 0;
static bool g_flinging = false;
static uint64_t g_fling_us = 0;
static bool g_dragging = false;
static int g_drag_id = -1;
static double g_down_x = 0, g_down_y = 0, g_last_y = 0, g_down_scroll = 0;
static uint32_t g_last_t = 0;
static uint64_t g_last_move_us = 0;
static uint64_t g_down_us = 0;
static bool g_moved = false;
static bool g_hold_fired = false;
static double g_last_drag_dy = 0.0;
static int64_t g_chat_last_drag_ns = 0;
static double g_last_usable_h = 0.0;
static double g_last_top_y = ZTD_CHAT_HDR_H;
static double g_last_bot_y = 700.0;
static struct touch_guard g_chat_guard = { -1, -1, false };

static int g_press_msg = -1;
static double g_press_fx = 0.5, g_press_fy = 0.5;
static double g_press_from = 0.0, g_press_to = 0.0, g_press_val = 0.0;
static uint64_t g_press_start_us = 0;

static double g_chat_squish = 0.0;
static double g_chat_squish_vel = 0.0;
static uint64_t g_chat_squish_us = 0;

static bool g_voice_touch_active = false;
static int g_voice_touch_id = -1;
static uint64_t g_voice_down_us = 0;
static char g_playing_voice_id[32];
static int g_voice_pulse_bar = -1;
static uint64_t g_voice_pulse_start_us = 0;

static char g_composer[ZTD_MAX_COMPOSER];
static char g_preedit[512];
static int g_preedit_cur_begin = 0;
static int g_preedit_cur_end = 0;
static bool g_composer_focused = false;
static char g_reply_id[32];
static char g_reply_author[96];
static char g_edit_id[32];
static bool g_banner_close_down = false;
static int g_banner_close_id = -1;
static bool g_banner_close_is_upload = false;
static const struct bottom_dock_anim *g_dock_anim = NULL;

#define DEL_RING_CAP 16
struct del_banner_entry {
	char channel_id[32];
	char msg_id[32];
};
static pthread_mutex_t g_del_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic bool g_del_pending = false;
static struct del_banner_entry g_del_ring[DEL_RING_CAP];
static int g_del_head = 0;
static int g_del_count = 0;

static void drain_deleted_banners(void) {
	if (!atomic_load_explicit(&g_del_pending, memory_order_acquire)) return;
	struct del_banner_entry local[DEL_RING_CAP];
	int n = 0;
	pthread_mutex_lock(&g_del_lock);
	while (g_del_count > 0 && n < DEL_RING_CAP) {
		int idx = (g_del_head - g_del_count + DEL_RING_CAP) % DEL_RING_CAP;
		local[n++] = g_del_ring[idx];
		g_del_count--;
	}
	atomic_store_explicit(&g_del_pending, false, memory_order_release);
	pthread_mutex_unlock(&g_del_lock);
	bool cleared = false;
	for (int i = 0; i < n; i++) {
		const char *mid = local[i].msg_id;
		const char *cid = local[i].channel_id;
		if (!mid[0]) continue;
		if (cid[0] && g_app.active_channel_id[0] && strcmp(cid, g_app.active_channel_id) != 0) continue;
		if (g_edit_id[0] && strcmp(g_edit_id, mid) == 0) {
			g_edit_id[0] = '\0';
			g_composer[0] = '\0';
			g_preedit[0] = '\0';
			g_preedit_cur_begin = g_preedit_cur_end = 0;
			cleared = true;
		}
		if (g_reply_id[0] && strcmp(g_reply_id, mid) == 0) {
			g_reply_id[0] = '\0';
			g_reply_author[0] = '\0';
			cleared = true;
		}
	}
	if (cleared) ztd_frame_sync();
}

void ui_chat_on_message_deleted(const char *channel_id, const char *msg_id) {
	if (!msg_id || !msg_id[0]) return;
	pthread_mutex_lock(&g_del_lock);
	struct del_banner_entry *e = &g_del_ring[g_del_head];
	snprintf(e->channel_id, sizeof(e->channel_id), "%s", channel_id ? channel_id : "");
	snprintf(e->msg_id, sizeof(e->msg_id), "%s", msg_id);
	g_del_head = (g_del_head + 1) % DEL_RING_CAP;
	if (g_del_count < DEL_RING_CAP) g_del_count++;
	atomic_store_explicit(&g_del_pending, true, memory_order_release);
	pthread_mutex_unlock(&g_del_lock);
	store_wake_ui();
}

bool ui_chat_has_active_banner(void) {
	drain_deleted_banners();
	return g_reply_id[0] != '\0' || g_edit_id[0] != '\0';
}

void ui_chat_clear_banners(void) {
	bool was_edit = (g_edit_id[0] != '\0');
	bool any = (g_reply_id[0] != '\0' || was_edit);
	g_reply_id[0] = '\0';
	g_reply_author[0] = '\0';
	g_edit_id[0] = '\0';
	if (was_edit) {
		g_composer[0] = '\0';
		g_preedit[0] = '\0';
		g_preedit_cur_begin = 0;
		g_preedit_cur_end = 0;
	}
	g_banner_close_down = false;
	g_banner_close_id = -1;
	if (any) ztd_frame_sync();
}

struct spoiler_state {
	char msg_id[32];
	uint32_t mask;
};
static struct spoiler_state g_spoilers[32];
static int g_spoiler_next = 0;

struct react_cooldown {
	char msg_id[32];
	char key[64];
	uint64_t until_ms;
};
static struct react_cooldown g_react_cd[16];
static int g_react_cd_next = 0;

enum chat_menu_act {
	CMENU_REPLY = 1,
	CMENU_COPY = 2,
	CMENU_REACT = 3,
	CMENU_EDIT = 4,
	CMENU_DELETE = 5,
	CMENU_PIN = 6,
	CMENU_PROFILE = 7,
	CMENU_COPY_ID = 8,
};

struct chat_menu_item {
	char label[32];
	enum chat_menu_act act;
	bool danger;
};

static uint32_t spoiler_mask_for_msg(const char *msg_id) {
	if (!msg_id || !msg_id[0]) return 0u;
	for (int i = 0; i < 32; i++) {
		if (g_spoilers[i].msg_id[0] && strcmp(g_spoilers[i].msg_id, msg_id) == 0) {
			return g_spoilers[i].mask;
		}
	}
	return 0u;
}

static void spoiler_toggle_msg(const char *msg_id, uint8_t spoiler_idx) {
	if (!msg_id || !msg_id[0] || spoiler_idx >= 32) return;
	for (int i = 0; i < 32; i++) {
		if (g_spoilers[i].msg_id[0] && strcmp(g_spoilers[i].msg_id, msg_id) == 0) {
			g_spoilers[i].mask ^= (1u << spoiler_idx);
			return;
		}
	}
	int slot = g_spoiler_next++ & 31;
	snprintf(g_spoilers[slot].msg_id, sizeof(g_spoilers[slot].msg_id), "%s", msg_id);
	g_spoilers[slot].mask = (1u << spoiler_idx);
}

static bool react_cooldown_check_and_lock(const char *msg_id, const char *key, uint64_t now_ms) {
	for (int i = 0; i < 16; i++) {
		if (g_react_cd[i].msg_id[0] &&
		    strcmp(g_react_cd[i].msg_id, msg_id) == 0 &&
		    strcmp(g_react_cd[i].key, key) == 0) {
			if (now_ms < g_react_cd[i].until_ms) return false;
			g_react_cd[i].until_ms = now_ms + 450ULL;
			return true;
		}
	}
	int slot = g_react_cd_next++ & 15;
	snprintf(g_react_cd[slot].msg_id, sizeof(g_react_cd[slot].msg_id), "%s", msg_id);
	snprintf(g_react_cd[slot].key, sizeof(g_react_cd[slot].key), "%s", key);
	g_react_cd[slot].until_ms = now_ms + 450ULL;
	return true;
}

static bool str_has_non_ws(const char *s) {
	if (!s) return false;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') return true;
	}
	return false;
}

static bool composer_has_non_ws(void) {
	return str_has_non_ws(g_composer) || str_has_non_ws(g_preedit);
}

static void set_composer_focused(bool focused) {
	g_composer_focused = focused;
	ztd_set_text_target(focused ? TEXT_CHAT_COMPOSER : TEXT_NONE);
}

static pthread_mutex_t g_up_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ztd_pending_upload g_uploads[ZTD_MAX_PENDING_UPLOADS];
static int g_n_uploads = 0;
static bool g_uploading = false;
static char g_upload_status[96];

static pthread_mutex_t g_toast_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_toast[160];
static uint64_t g_toast_until_ms = 0;

static bool g_menu_open = false;
static double g_menu_x = 0.0, g_menu_y = 200.0, g_menu_w = 260.0, g_menu_row_h = MENU_ITEM_H;
static int g_menu_n_items = 0;
static struct chat_menu_item g_menu_items[8];
static int g_menu_pressed_idx = -1;
static bool g_menu_down_outside = false;
static double g_menu_down_x = 0.0, g_menu_down_y = 0.0;
static bool g_menu_mine = false;
static bool g_menu_pinned = false;
static char g_menu_ch_id[32];
static char g_menu_guild_id[32];
static char g_menu_msg_id[32];
static char g_menu_author_id[32];
static char g_menu_author[96];
static char g_menu_content[ZTD_MAX_MSG_TEXT];

static bool g_has_visible_anim = false;
static uint64_t g_perf_start_ms = 0;
static uint64_t g_perf_frames = 0;

static struct vis_entry g_vis[MAX_VIS_MSGS];
static struct media_quad_item g_mquads[MAX_MEDIA_QUADS];
static struct inline_text_item g_itexts[MAX_INLINE_TOKENS];
static struct fb_avatar_item g_fb_avs[MAX_FB_AVATARS];
static struct voice_bar_item g_vbars[MAX_VOICE_BARS];
static struct text_overlay_item g_tovs[MAX_TEXT_OVERLAYS];
static char g_vis_key_buf[MAX_VIS_ANIM_KEYS][512];
static char g_prom_url_buf[MAX_VIS_ANIM_KEYS][512];

static const uint32_t k_av_palette[8] = {
	0x5865F2u, 0x3BA55Du, 0xFAA61Au, 0xED4245u,
	0xEB459Eu, 0x1ABC9Cu, 0x9B59B6u, 0x3498DBu
};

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

static bool is_image_att(const struct ztd_attachment *a) {
	if (strncmp(a->content_type, "image/", 6) == 0) return true;
	const char *dot = strrchr(a->filename, '.');
	if (!dot) return false;
	return strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".jpg") == 0 ||
	       strcasecmp(dot, ".jpeg") == 0 || strcasecmp(dot, ".webp") == 0 ||
	       strcasecmp(dot, ".gif") == 0;
}

static bool is_video_att(const struct ztd_attachment *a) {
	if (strncmp(a->content_type, "video/", 6) == 0) return true;
	const char *dot = strrchr(a->filename, '.');
	if (!dot) return false;
	return strcasecmp(dot, ".mp4") == 0 || strcasecmp(dot, ".webm") == 0 ||
	       strcasecmp(dot, ".mov") == 0 || strcasecmp(dot, ".mkv") == 0;
}

static bool is_gif_url(const char *s) {
	if (!s || !s[0]) return false;
	const char *q = strchr(s, '?');
	size_t len = q ? (size_t)(q - s) : strlen(s);
	return len >= 4 && strncasecmp(s + len - 4, ".gif", 4) == 0;
}

static const char *guess_mime(const char *path) {
	const char *dot = strrchr(path, '.');
	if (!dot) return "application/octet-stream";
	if (strcasecmp(dot, ".png") == 0) return "image/png";
	if (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0) return "image/jpeg";
	if (strcasecmp(dot, ".webp") == 0) return "image/webp";
	if (strcasecmp(dot, ".gif") == 0) return "image/gif";
	if (strcasecmp(dot, ".mp4") == 0) return "video/mp4";
	if (strcasecmp(dot, ".webm") == 0) return "video/webm";
	if (strcasecmp(dot, ".ogg") == 0 || strcasecmp(dot, ".opus") == 0) return "audio/ogg";
	if (strcasecmp(dot, ".mp3") == 0) return "audio/mpeg";
	if (strcasecmp(dot, ".pdf") == 0) return "application/pdf";
	if (strcasecmp(dot, ".txt") == 0) return "text/plain";
	return "application/octet-stream";
}

void ui_chat_set_toast(const char *msg) {
	pthread_mutex_lock(&g_toast_lock);
	snprintf(g_toast, sizeof(g_toast), "%s", msg ? msg : "");
	g_toast_until_ms = platform_now_ms() + 3000;
	pthread_mutex_unlock(&g_toast_lock);
	store_wake_ui();
}

static void on_download_done(bool ok, const char *out_path) {
	(void)out_path;
	ui_chat_set_toast(ok ? "Saved to Downloads" : "Download failed");
}

static void open_url_safe(const char *url) {
	if (!url || !url[0]) return;
	if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) return;
	pid_t pid = fork();
	if (pid == 0) {
		pid_t grand = fork();
		if (grand == 0) {
			setsid();
			int devnull = open("/dev/null", O_RDWR);
			if (devnull >= 0) {
				dup2(devnull, 0);
				dup2(devnull, 1);
				dup2(devnull, 2);
				if (devnull > 2) close(devnull);
			}
			char *const argv[] = { "xdg-open", (char *)url, NULL };
			execvp("xdg-open", argv);
			_exit(127);
		}
		_exit(0);
	} else if (pid > 0) {
		int status = 0;
		(void)waitpid(pid, &status, 0);
	}
}

static void push_vis_key(const char **vis_keys, int *n_keys, const char *key) {
	if (!key || !key[0] || *n_keys >= MAX_VIS_ANIM_KEYS) return;
	for (int i = 0; i < *n_keys; i++) {
		if (strcmp(vis_keys[i], key) == 0) return;
	}
	snprintf(g_vis_key_buf[*n_keys], sizeof(g_vis_key_buf[0]), "%s", key);
	vis_keys[*n_keys] = g_vis_key_buf[*n_keys];
	(*n_keys)++;
}

static void push_prom_url(const char **prom_urls, int *n_prom, const char *url) {
	if (!url || !url[0] || *n_prom >= MAX_VIS_ANIM_KEYS) return;
	for (int i = 0; i < *n_prom; i++) {
		if (strcmp(prom_urls[i], url) == 0) return;
	}
	snprintf(g_prom_url_buf[*n_prom], sizeof(g_prom_url_buf[0]), "%s", url);
	prom_urls[*n_prom] = g_prom_url_buf[*n_prom];
	(*n_prom)++;
}

static void build_chat_poster_url(const char *src_url, char *out, size_t out_n, int px) {
	if (!out || out_n == 0) return;
	out[0] = '\0';
	if (!src_url || !src_url[0]) return;
	bool is_proxy = (strstr(src_url, "media.discordapp.net/") != NULL) ||
			(strstr(src_url, "images-ext-") != NULL && strstr(src_url, "discordapp.net") != NULL);
	if (!is_proxy || strstr(src_url, "format=") != NULL) return;
	snprintf(out, out_n, "%s%sformat=webp&width=%d&height=%d",
		src_url, strchr(src_url, '?') ? "&" : "?", px, px);
}

static gpu_tex_t resolve_emoji_tex(const char *eid, bool anim,
	const char **vis_keys, int *n_vis_keys, const char **prom_urls, int *n_prom) {
	if (!eid || !eid[0]) return 0;
	char static_url[256], anim_url[256];
	snprintf(static_url, sizeof(static_url), "https://cdn.discordapp.com/emojis/%s.webp?size=64", eid);
	snprintf(anim_url, sizeof(anim_url), "https://cdn.discordapp.com/emojis/%s.gif?size=64", eid);
	MediaHandle ph = media_request_poster(static_url, anim ? anim_url : static_url, MEDIA_KIND_EMOJI, 64, 0);
	if (anim) {
		push_vis_key(vis_keys, n_vis_keys, anim_url);
		bool allow_anim = !g_dragging && !g_flinging && !media_is_touch_active();
		bool prom = allow_anim ? media_promote_animated(anim_url, MEDIA_KIND_EMOJI, 64) : false;
		push_prom_url(prom_urls, n_prom, anim_url);
		MediaHandle ah = { 0 };
		if (media_get_animated_handle(anim_url, &ah) && ah.tex_id) {
			g_has_visible_anim = true;
			return ah.tex_id;
		}
		if (prom) g_has_visible_anim = true;
	}
	return ph.tex_id;
}

static void format_forward_label(const struct ztd_msg_view *m, char *out, size_t n) {
	if (m->forward_ts[0]) {
		char hhmm[16] = "";
		format_msg_hhmm(m->forward_ts, NULL, hhmm, sizeof(hhmm));
		if (strlen(m->forward_ts) >= 10 && m->forward_ts[4] == '-' && m->forward_ts[7] == '-') {
			if (hhmm[0]) {
				snprintf(out, n, "Forwarded \xe2\x80\xa2 %.10s %s", m->forward_ts, hhmm);
				return;
			}
			snprintf(out, n, "Forwarded \xe2\x80\xa2 %.10s", m->forward_ts);
			return;
		}
		if (hhmm[0]) {
			snprintf(out, n, "Forwarded \xe2\x80\xa2 %s", hhmm);
			return;
		}
	}
	snprintf(out, n, "Forwarded");
}

static void open_message_gallery(const struct ztd_msg_view *m, int tap_att_idx, int tap_embed_idx) {
	if (!m) return;
	struct media_gallery_item items[16];
	int count = 0;
	int tapped_idx = 0;
	for (int i = 0; m->atts && i < m->n_atts && i < ZTD_MSG_MAX_ATTS && count < 16; i++) {
		const struct ztd_attachment *a = &m->atts[i];
		bool img = is_image_att(a);
		bool vid = is_video_att(a);
		if (!img && !vid) continue;
		if (i == tap_att_idx) tapped_idx = count;
		struct media_gallery_item *it = &items[count++];
		memset(it, 0, sizeof(*it));
		snprintf(it->url, sizeof(it->url), "%s", a->url);
		snprintf(it->filename, sizeof(it->filename), "%s", a->filename[0] ? a->filename : (vid ? "video.mp4" : "image.png"));
		it->is_video = vid;
		it->duration_secs = a->duration_secs;
	}
	for (int i = 0; i < m->n_embeds && count < 16; i++) {
		const struct ztd_embed *e = &m->embeds[i];
		bool gifv = ui_embed_is_gifv(e);
		bool vid = ui_embed_is_video(e);
		bool img = ui_embed_is_image(e);
		if (!gifv && !vid && !img) continue;
		if (i == tap_embed_idx) tapped_idx = count;
		struct media_gallery_item *it = &items[count++];
		memset(it, 0, sizeof(*it));
		const char *u = (gifv || vid)
			? (e->video_url[0] ? e->video_url : e->img_url)
			: (e->img_url[0] ? e->img_url : e->thumb_url);
		snprintf(it->url, sizeof(it->url), "%s", u);
		snprintf(it->filename, sizeof(it->filename), "%.159s", e->title[0] ? e->title : ((gifv || vid) ? "video.mp4" : "image.png"));
		it->is_video = (gifv || vid);
		it->duration_secs = 0.0;
	}
	if (count > 0) ui_media_open_gallery(items, count, tapped_idx);
}

static void on_voice_encoded(bool ok, const char *ogg_path, double dur, const char *wf_b64) {
	if (ok && ogg_path && ogg_path[0]) {
		ui_chat_submit_voice(ogg_path, dur, wf_b64);
	} else {
		ui_chat_set_toast("Voice too short");
	}
	ztd_frame_sync();
}

static bool parse_custom_emoji(const char *p, bool *anim_out, char *name_out, size_t name_n, char *id_out, size_t id_n, size_t *consumed) {
	if (p[0] != '<') return false;
	const char *q = p + 1;
	bool anim = false;
	if (*q == 'a' && q[1] == ':') { anim = true; q += 2; }
	else if (*q == ':') { q++; }
	else return false;
	const char *c2 = strchr(q, ':');
	if (!c2 || c2 == q || (size_t)(c2 - q) >= name_n) return false;
	const char *gt = strchr(c2 + 1, '>');
	if (!gt || gt <= c2 + 1 || (size_t)(gt - (c2 + 1)) >= id_n) return false;
	for (const char *d = c2 + 1; d < gt; d++) {
		if (!isdigit((unsigned char)*d)) return false;
	}
	size_t nl = (size_t)(c2 - q);
	size_t il = (size_t)(gt - (c2 + 1));
	memcpy(name_out, q, nl);
	name_out[nl] = '\0';
	memcpy(id_out, c2 + 1, il);
	id_out[il] = '\0';
	*anim_out = anim;
	*consumed = (size_t)(gt - p + 1);
	return true;
}

static double composer_overlay_h(void) {
	drain_deleted_banners();
	double h = ZTD_COMPOSER_H;
	if (g_reply_id[0] || g_edit_id[0]) h += 28.0;
	pthread_mutex_lock(&g_up_lock);
	int nu = g_n_uploads;
	bool up = g_uploading;
	pthread_mutex_unlock(&g_up_lock);
	if (nu > 0 || up) h += 30.0;
	char typ[128];
	if (async_snap_get_typing(g_app.active_channel_id, typ, sizeof(typ))) h += 20.0;
	return h;
}

double ui_chat_composer_overlay_h(void) {
	return composer_overlay_h();
}

static struct comp_layout comp_rects(double row_y) {
	struct comp_layout l;
	struct ui_bar_metrics bm;
	ui_bar_metrics(zmc.width, row_y + ZTD_COMPOSER_H, &bm);
	double gap = bm.gap;
	double btn_w = bm.btn_size;
	l.row_y = row_y;
	l.btn_h = bm.btn_size;
	l.btn_y = row_y + bm.pad_y;
	l.plus_x = bm.pad_x;
	l.plus_w = btn_w;
	l.send_w = btn_w;
	l.send_x = bm.bar_w - bm.pad_x - btn_w;
	l.emo_w = btn_w;
	l.emo_x = l.send_x - gap - btn_w;
	l.box_x = l.plus_x + l.plus_w + gap;
	l.box_w = l.emo_x - gap - l.box_x;
	if (l.box_w < 60.0) l.box_w = 60.0;
	return l;
}

static double chat_effective_bottom(double usable_h) {
	double h = usable_h > 0.0 ? usable_h : ztd_usable_h();
	if (h <= 0.0) h = zmc.height > 0 ? (double)zmc.height : 800.0;
	if (ui_picker_is_open()) {
		double ph = ui_picker_docked_height(h);
		if (ph > 0.0 && h > ph) h -= ph;
	}
	return h;
}

bool ui_chat_banner_close_rect(double usable_h, double *x, double *y, double *w, double *h) {
	drain_deleted_banners();
	bool has_mode = (g_edit_id[0] != '\0' || g_reply_id[0] != '\0');
	if (!has_mode) return false;
	double eff_bot = chat_effective_bottom(usable_h);
	double mode_y = eff_bot - ZTD_COMPOSER_H - 28.0;
	double rw = 48.0;
	double rh = 44.0;
	double rx = (double)zmc.width - rw;
	if (rx < 0.0) rx = 0.0;
	/* Extend upward so the >=44dp target never overlaps the composer send button row below. */
	double ry = (mode_y + 28.0) - rh;
	if (x) *x = rx;
	if (y) *y = ry;
	if (w) *w = rw;
	if (h) *h = rh;
	return true;
}

static double max_chat_scroll_for(double top_y, double bottom_y) {
	double vh = bottom_y - top_y;
	if (vh < 1.0) vh = 1.0;
	double ms = g_total_h - vh;
	return ms > 0.0 ? ms : 0.0;
}

static double max_chat_scroll(void) {
	if (g_last_bot_y > g_last_top_y + 1.0) {
		return max_chat_scroll_for(g_last_top_y, g_last_bot_y);
	}
	double bot = chat_effective_bottom(0.0) - composer_overlay_h();
	return max_chat_scroll_for(ZTD_CHAT_HDR_H, bot);
}

static void sync_usable_h_anchor(double top_y, double bottom_y) {
	if (g_last_usable_h > 0.0 && fabs(bottom_y - g_last_usable_h) > 0.5) {
		double prev_ms = max_chat_scroll_for(g_last_top_y, g_last_usable_h);
		bool near_bottom = (prev_ms - g_scroll < 80.0);
		double new_ms = max_chat_scroll_for(top_y, bottom_y);
		if (near_bottom) {
			g_scroll += (g_last_usable_h - bottom_y);
		}
		if (g_scroll > new_ms) g_scroll = new_ms;
		if (g_scroll < 0.0) g_scroll = 0.0;
	}
	g_last_usable_h = bottom_y;
	g_last_top_y = top_y;
	g_last_bot_y = bottom_y;
}

static void format_react_label(const struct ztd_reaction *r, char *out, size_t n) {
	if (r->id[0]) snprintf(out, n, "   %d", r->count);
	else snprintf(out, n, "%s %d", r->name, r->count);
	if (r->count_burst > 0) {
		char btmp[24];
		snprintf(btmp, sizeof(btmp), " ★%d", r->count_burst);
		size_t cur = strlen(out);
		if (cur + 1 < n) strncat(out, btmp, n - cur - 1);
	}
}

static double measure_custom_emoji_height(const char *s, double max_w) {
	if (!s || !s[0]) return 0.0;
	double line_h = 20.0;
	double x = 0.0, y = 0.0;
	const char *p = s;
	char tok[256];
	while (*p) {
		if (*p == '\n') {
			x = 0.0;
			y += line_h;
			p++;
			continue;
		}
		bool anim = false;
		char ename[64], eid[32];
		size_t cons = 0;
		if (parse_custom_emoji(p, &anim, ename, sizeof(ename), eid, sizeof(eid), &cons)) {
			if (x > 0.0 && x + 20.0 > max_w) {
				x = 0.0;
				y += line_h;
			}
			x += 20.0;
			p += cons;
			continue;
		}
		size_t tl = 0;
		while (p[tl] && p[tl] != '\n' && p[tl] != '<' && p[tl] != ' ' && tl < sizeof(tok) - 1) tl++;
		if (tl == 0) {
			if (*p == ' ') {
				while (p[tl] == ' ' && tl < sizeof(tok) - 1) tl++;
			} else {
				tok[0] = *p++;
				tok[1] = '\0';
				double tw = gpu_text_measure_width(tok, ZTD_FONT_REGULAR, 14.5);
				if (x > 0.0 && x + tw > max_w) { x = 0.0; y += line_h; }
				x += tw;
				continue;
			}
		}
		memcpy(tok, p, tl);
		tok[tl] = '\0';
		double tw = gpu_text_measure_width(tok, ZTD_FONT_REGULAR, 14.5);
		if (x > 0.0 && x + tw > max_w && tok[0] != ' ') {
			x = 0.0;
			y += line_h;
		}
		x += tw;
		p += tl;
	}
	return fmax(20.0, y + line_h);
}

static void compute_msg_geom(const struct ztd_msg_view *m, const char *my_id, struct msg_geom *g) {
	memset(g, 0, sizeof(*g));
	if (m->is_system_msg) {
		g->is_system = true;
		g->bx = ZMC_MARGIN;
		g->bw = fmax(80.0, (double)zmc.width - 2.0 * ZMC_MARGIN);
		double text_w = fmax(60.0, g->bw - 84.0);
		double est_h = 34.0;
		if (m->content[0]) {
			double tw = (m->sys_txt_w > 0.0f) ? (double)m->sys_txt_w : gpu_text_measure_width(m->content, ZTD_FONT_REGULAR, 12.5);
			double lines = ceil(tw / text_w);
			if (lines > 1.0) est_h = fmax(34.0, lines * 17.0 + 16.0);
		}
		double rh = (m->layout_w_key == zmc.width && m->layout_h > 10.0) ? m->layout_h : ceil(est_h);
		g->bh = rh;
		g->row_h = rh;
		return;
	}
	g->mine = (my_id[0] && strcmp(my_id, m->author_id) == 0);
	g->is_voice = (m->flags & ZTD_MSG_FLAG_VOICE) != 0;

	double av_gutter = g->mine ? 0.0 : (AV_CHAT_SZ + 8.0);
	double max_w = fmin(zmc.width - 2.0 * ZMC_MARGIN - av_gutter - 12.0, zmc.width * 0.76);
	if (max_w < 120.0) max_w = 120.0;

	bool show_body = (m->content[0] && !m->hide_raw_content);
	const char *display_text = (m->body_spans && m->body_spans->display_text) ? m->body_spans->display_text : m->content;
	bool gif_only_frameless = (!show_body && m->n_atts == 0 && m->n_stks == 0 &&
	                           m->n_invites == 0 && !m->is_forwarded && !m->reply_preview[0] &&
	                           m->n_embeds == 1 && m->embeds && m->embeds[0].is_frameless_media &&
	                           m->embeds[0].card_w > 0.0 && m->embeds[0].card_h > 0.0);

	double bw = m->bubble_w;
	double bh = m->bubble_h;
	double content_h = show_body ? m->content_h : 0.0;

	if (gif_only_frameless) {
		double gif_w = m->embeds[0].card_w;
		bw = fmin(max_w, fmax(96.0, gif_w + BUBBLE_PAD_X * 2.0));
		content_h = 0.0;
	} else if (m->layout_w_key != zmc.width || bw <= 0.0 || bh <= 0.0) {
		char meta[140];
		snprintf(meta, sizeof(meta), "%s  %s%s", m->author_name, m->hhmm, m->edited_at[0] ? " (edited)" : "");
		double meta_w = gpu_text_measure_width(meta, ZTD_FONT_SEMIBOLD, 11.5);
		bw = fmin(max_w, meta_w + BUBBLE_PAD_X * 2.0 + 12.0);
		if (show_body) {
			if (m->body_run && m->body_run->width_pt > 0.0f) {
				double cw = m->body_run->width_pt + BUBBLE_PAD_X * 2.0 + 10.0;
				if (cw > bw) bw = fmin(max_w, cw);
			} else {
				double cw = gpu_text_measure_width(display_text, ZTD_FONT_REGULAR, 14.5) + BUBBLE_PAD_X * 2.0 + 10.0;
				if (cw > bw) bw = fmin(max_w, cw);
			}
		}
		if (m->is_forwarded) {
			char flbl[80];
			format_forward_label(m, flbl, sizeof(flbl));
			double fw = gpu_text_measure_width(flbl, ZTD_FONT_SEMIBOLD, 10.5) + BUBBLE_PAD_X * 2.0 + 16.0;
			if (fw > bw) bw = fmin(max_w, fw);
		}
		if (m->n_atts > 0 || m->n_stks > 0) bw = max_w;
		if (m->n_embeds > 0) {
			double max_cw = 0.0;
			for (int i = 0; i < m->n_embeds; i++) {
				if (m->embeds[i].card_w > max_cw) max_cw = m->embeds[i].card_w;
			}
			if (max_cw > 0.0) {
				double need_w = fmin(max_w, max_cw + BUBBLE_PAD_X * 2.0);
				if (need_w > bw) bw = need_w;
			}
		}
		if (bw < 120.0) bw = 120.0;

		if (show_body) {
			if (!m->has_custom_emoji && m->body_run && m->body_run->height_pt > 0.0f) {
				content_h = fmax(20.0, m->body_run->height_pt);
			} else if (m->has_custom_emoji) {
				content_h = measure_custom_emoji_height(display_text, bw - BUBBLE_PAD_X * 2.0);
			} else {
				double est = ceil(gpu_text_measure_width(display_text, ZTD_FONT_REGULAR, 14.5) / fmax(40.0, bw - BUBBLE_PAD_X * 2.0));
				content_h = fmax(20.0, est * 20.0);
			}
		} else {
			content_h = 0.0;
		}
	}

	double bx = g->mine ? (zmc.width - ZMC_MARGIN - bw) : (ZMC_MARGIN + av_gutter);
	g->av_x = ZMC_MARGIN;
	g->av_y = 2.0;
	double ty = BUBBLE_PAD_Y;
	g->meta_y = ty;
	ty += 18.0;
	if (m->is_forwarded) {
		g->fwd_y = ty;
		ty += 18.0;
	}
	if (m->reply_preview[0]) {
		g->reply_y = ty;
		ty += 20.0;
	}
	g->content_y = ty;
	g->content_h = content_h;
	ty += content_h;

	double aw = bw - BUBBLE_PAD_X * 2.0;
	double ax = bx + BUBBLE_PAD_X;
	for (int i = 0; m->atts && i < m->n_atts && i < ZTD_MSG_MAX_ATTS; i++) {
		const struct ztd_attachment *a = &m->atts[i];
		g->att_y[i] = ty;
		g->att_w[i] = aw;
		if (g->is_voice) {
			double vh = 46.0;
			g->att_is_voice[i] = true;
			g->att_h[i] = vh;
			if (g->n_voices < 2) {
				struct voice_hit *vhit = &g->voices[g->n_voices++];
				vhit->x = ax;
				vhit->y = ty;
				vhit->w = aw;
				vhit->h = vh;
				snprintf(vhit->msg_id, sizeof(vhit->msg_id), "%s", m->id);
				snprintf(vhit->url, sizeof(vhit->url), "%s", a->url);
			}
			ty += 54.0;
		} else if (is_image_att(a) || is_video_att(a)) {
			double ah = 180.0;
			if (a->width > 0 && a->height > 0) {
				ah = fmin(260.0, fmax(90.0, aw * ((double)a->height / (double)a->width)));
			}
			bool vid = is_video_att(a);
			g->att_is_media[i] = true;
			g->att_is_vid[i] = vid;
			g->att_h[i] = ah;
			struct att_hit *ahp = &g->atts[g->n_atts++];
			ahp->x = ax;
			ahp->y = ty;
			ahp->w = aw;
			ahp->h = ah;
			ahp->att_idx = i;
			ahp->is_video = vid;
			ahp->is_image = !vid;
			ty += ah + 8.0;
		} else {
			g->att_h[i] = 42.0;
			struct att_hit *ahp = &g->atts[g->n_atts++];
			ahp->x = ax;
			ahp->y = ty;
			ahp->w = aw;
			ahp->h = 42.0;
			ahp->att_idx = i;
			ahp->is_video = false;
			ahp->is_image = false;
			ty += 50.0;
		}
	}

	for (int i = 0; m->stks && i < m->n_stks && i < ZTD_MSG_MAX_STKS; i++) {
		g->stk_y[i] = ty;
		g->n_stks++;
		ty += ZTD_STICKER_PX + 8.0;
	}

	double emb_h = m->embeds_h;
	if (m->n_embeds > 0 && emb_h <= 0.0) {
		for (int i = 0; i < m->n_embeds; i++) {
			emb_h += m->embeds[i].card_h;
			if (i + 1 < m->n_embeds) emb_h += 6.0;
		}
	}
	if (emb_h > 0.0) {
		bool all_frameless = true;
		for (int i = 0; i < m->n_embeds; i++) {
			if (!m->embeds[i].is_frameless_media) { all_frameless = false; break; }
		}
		if (g->content_h > 0.0 || m->n_atts > 0 || m->n_stks > 0) ty += 6.0;
		double inner_x = all_frameless ? bx : ax;
		double inner_w = all_frameless ? bw : aw;
		if (gif_only_frameless) {
			double gif_w = m->embeds[0].card_w;
			if (gif_w > aw) gif_w = aw;
			g->embed_x = floor(bx + (bw - gif_w) * 0.5);
			g->embed_w = gif_w;
		} else if (m->n_embeds == 1 && m->embeds && m->embeds[0].card_w > 0.0 && m->embeds[0].card_w < inner_w) {
			g->embed_x = floor(inner_x + (inner_w - m->embeds[0].card_w) * 0.5);
			g->embed_w = m->embeds[0].card_w;
		} else {
			g->embed_x = inner_x;
			g->embed_w = inner_w;
		}
		g->embeds_y = ty;
		g->embeds_h = emb_h;
		ty += emb_h;
	}

	g->invites_h = 0.0;
	if (m->n_invites > 0) {
		double inv_h = (m->invites_h > 0.0) ? m->invites_h : ui_invite_cards_measure(m->n_invites, aw);
		if (inv_h > 0.0) {
			if (g->content_h > 0.0 || m->n_atts > 0 || m->n_stks > 0 || emb_h > 0.0) ty += 6.0;
			g->invite_x = ax;
			g->invite_w = aw;
			g->invites_y = ty;
			g->invites_h = inv_h;
			ty += inv_h;
		}
	}

	if (m->is_forwarded) {
		g->fwd_bar_bot = fmax(g->fwd_y + 16.0, ty - 2.0);
	}

	ty += gif_only_frameless ? BUBBLE_PAD_X : BUBBLE_PAD_Y;
	if (gif_only_frameless || bh <= 0.0 || m->layout_w_key != zmc.width) bh = ty;

	double react_h = 0.0;
	if (m->reacts && m->n_reacts > 0) {
		double rx = bx, ry = bh + 4.0;
		for (int i = 0; i < m->n_reacts && i < ZTD_MSG_MAX_REACTS; i++) {
			const struct ztd_reaction *r = &m->reacts[i];
			double pw = m->react_w[i];
			if (pw <= 1.0) {
				char plbl[80];
				format_react_label(r, plbl, sizeof(plbl));
				pw = fmax(42.0, gpu_text_measure_width(plbl, ZTD_FONT_SEMIBOLD, 11.5) + 16.0);
			}
			if (rx > bx && rx + pw > bx + bw) {
				rx = bx;
				ry += 28.0;
			}
			struct react_hit *rh = &g->reacts[g->n_reacts++];
			rh->x = rx;
			rh->y = ry;
			rh->w = pw;
			rh->h = 24.0;
			rh->react_idx = i;
			rx += pw + 6.0;
		}
		react_h = (ry + 28.0) - bh;
	}

	g->bx = bx;
	g->bw = bw;
	g->bh = bh;
	g->row_h = (m->layout_w_key == zmc.width && m->layout_h > 10.0)
		? m->layout_h
		: ceil(fmax(g->mine ? 0.0 : AV_CHAT_SZ + 4.0, bh + react_h) + 8.0);
}

static void sync_layout_from_snap(const struct ztd_chat_snap *snap, const char *my_id) {
	if (!snap) {
		g_n_rows = 0;
		g_total_h = 0.0;
		g_history_loading = false;
		return;
	}
	g_history_loading = snap->history_loading;
	bool ch_changed = (strcmp(g_loaded_ch, snap->channel_id) != 0);
	bool geom_changed = (g_layout_w != zmc.width || g_layout_scale != zmc.scale ||
	                     g_layout_theme != zmc.theme || g_layout_accent != zmc.accent);
	if (!ch_changed && !geom_changed && snap->snap_seq == g_last_snap_seq && g_n_rows == snap->count) {
		return;
	}

	double prev_max = max_chat_scroll();
	bool was_bottom = (g_scroll >= prev_max - 48.0);
	char anchor_id[32] = "";
	double anchor_delta = 0.0;
	if (!ch_changed && !g_app.force_scroll_end && !was_bottom && g_n_rows > 0) {
		int ai = row_lower_bound(g_scroll);
		if (ai >= 0 && ai < g_n_rows) {
			snprintf(anchor_id, sizeof(anchor_id), "%s", g_row_id[ai]);
			anchor_delta = g_scroll - g_row_y[ai];
		}
	} else if (!ch_changed && !g_app.force_scroll_end && !was_bottom && snap->anchor_msg_id[0]) {
		snprintf(anchor_id, sizeof(anchor_id), "%s", snap->anchor_msg_id);
		anchor_delta = snap->anchor_offset_y;
	}

	snprintf(g_loaded_ch, sizeof(g_loaded_ch), "%s", snap->channel_id);
	g_last_snap_seq = snap->snap_seq;
	g_layout_w = zmc.width;
	g_layout_scale = zmc.scale;
	g_layout_theme = zmc.theme;
	g_layout_accent = zmc.accent;

	int n = snap->count;
	if (n < 0) n = 0;
	if (!ensure_row_cap(n)) n = g_row_cap;
	bool use_snap_y = (snap->y_top && snap->y_bottom && snap->layout_w_pt == zmc.width &&
	                   snap->total_h > 0.0 && n == snap->count);
	double y = 10.0;
	for (int i = 0; i < n; i++) {
		const struct ztd_msg_view *m = &snap->msgs[i];
		if (use_snap_y && !m->is_system_msg) {
			g_row_y[i] = snap->y_top[i];
			g_row_h[i] = fmax(10.0, snap->y_bottom[i] - snap->y_top[i]);
			y = snap->y_bottom[i];
		} else if (use_snap_y && m->is_system_msg) {
			double h = fmax(34.0, snap->y_bottom[i] - snap->y_top[i]);
			g_row_y[i] = snap->y_top[i];
			g_row_h[i] = h;
			y = fmax(y, g_row_y[i] + h);
		} else {
			double h = m->layout_h;
			if (m->layout_w_key != zmc.width || h <= 10.0 || m->is_system_msg) {
				struct msg_geom g;
				compute_msg_geom(m, my_id, &g);
				h = g.row_h;
			}
			g_row_y[i] = y;
			g_row_h[i] = h;
			y += h;
		}
		snprintf(g_row_id[i], sizeof(g_row_id[i]), "%s", m->id);
	}
	g_n_rows = n;
	g_total_h = use_snap_y ? snap->total_h : (y + 10.0);

	double ms = max_chat_scroll();
	if (g_app.force_scroll_end || ch_changed || was_bottom) {
		g_app.force_scroll_end = false;
		g_scroll = ms;
	} else if (anchor_id[0]) {
		bool found = false;
		for (int i = 0; i < g_n_rows; i++) {
			if (strcmp(g_row_id[i], anchor_id) == 0) {
				double new_scroll = g_row_y[i] + anchor_delta;
				if (new_scroll < 0.0) new_scroll = 0.0;
				if (new_scroll > ms) new_scroll = ms;
				if (g_dragging) g_down_scroll += (new_scroll - g_scroll);
				g_scroll = new_scroll;
				found = true;
				break;
			}
		}
		if (!found && g_scroll > ms) g_scroll = ms;
	} else if (g_scroll > ms) {
		g_scroll = ms;
	}
}

static bool chat_page_active(void) {
	return ztd_nav_page() == GPU_PAGE_PIVOT && ui_pivot_active_is_chat();
}

bool ui_chat_wants_frame(void) {
	if (!chat_page_active() || ui_boards_covers_screen() || g_menu_open) return false;
	if (g_flinging || g_dragging || g_history_loading ||
	    fabs(g_chat_squish) > 0.002 || g_press_msg >= 0 || wp81_tilt_any_active() || g_has_visible_anim) {
		return true;
	}
	if (g_dock_anim && bottom_dock_active(g_dock_anim)) return true;
	double rec_sec = 0.0;
	if (audio_msg_rec_is_active(&rec_sec)) return true;
	if (g_playing_voice_id[0]) {
		double pos = 0.0, dur = 0.0;
		if (audio_msg_is_playing(g_playing_voice_id, &pos, &dur)) return true;
		g_playing_voice_id[0] = '\0';
		g_voice_pulse_bar = -1;
	}
	pthread_mutex_lock(&g_toast_lock);
	bool toast_on = (g_toast[0] && platform_now_ms() < g_toast_until_ms);
	pthread_mutex_unlock(&g_toast_lock);
	return toast_on;
}

void ui_chat_set_dock_anim(const struct bottom_dock_anim *anim) {
	g_dock_anim = anim;
}

bool ui_chat_has_context_menu(void) {
	return g_menu_open;
}

static bool ctx_menu_item_rect(int idx, double *x, double *y, double *w, double *h) {
	if (!g_menu_open || idx < 0 || idx >= g_menu_n_items) return false;
	if (x) *x = g_menu_x;
	if (y) *y = g_menu_y + (double)idx * g_menu_row_h;
	if (w) *w = g_menu_w;
	if (h) *h = g_menu_row_h;
	return true;
}

static void open_context_menu(int msg_idx, double touch_y) {
	struct ztd_config cfg = config_snapshot();
	struct ztd_chat_snap *snap = async_snap_acquire_chat();
	if (!snap || msg_idx < 0 || msg_idx >= snap->count) {
		if (snap) async_snap_release_chat(snap);
		return;
	}
	const struct ztd_msg_view *m = &snap->msgs[msg_idx];
	g_menu_open = true;
	g_menu_pressed_idx = -1;
	g_menu_down_outside = false;
	g_menu_mine = (cfg.user_id[0] && strcmp(cfg.user_id, m->author_id) == 0);
	g_menu_pinned = (m->flags & (1 << 5)) != 0;
	snprintf(g_menu_ch_id, sizeof(g_menu_ch_id), "%s", m->channel_id[0] ? m->channel_id : g_app.active_channel_id);
	snprintf(g_menu_guild_id, sizeof(g_menu_guild_id), "%s", g_app.active_channel_is_dm ? "" : g_app.active_guild_id);
	snprintf(g_menu_msg_id, sizeof(g_menu_msg_id), "%s", m->id);
	snprintf(g_menu_author_id, sizeof(g_menu_author_id), "%s", m->author_id);
	snprintf(g_menu_author, sizeof(g_menu_author), "%s", m->author_name);
	snprintf(g_menu_content, sizeof(g_menu_content), "%s", m->content);
	async_snap_release_chat(snap);

	int n = 0;
	snprintf(g_menu_items[n].label, sizeof(g_menu_items[n].label), "Reply");
	g_menu_items[n].act = CMENU_REPLY; g_menu_items[n].danger = false; n++;
	snprintf(g_menu_items[n].label, sizeof(g_menu_items[n].label), "Copy");
	g_menu_items[n].act = CMENU_COPY; g_menu_items[n].danger = false; n++;
	snprintf(g_menu_items[n].label, sizeof(g_menu_items[n].label), "React");
	g_menu_items[n].act = CMENU_REACT; g_menu_items[n].danger = false; n++;
	if (g_menu_mine) {
		snprintf(g_menu_items[n].label, sizeof(g_menu_items[n].label), "Edit");
		g_menu_items[n].act = CMENU_EDIT; g_menu_items[n].danger = false; n++;
		snprintf(g_menu_items[n].label, sizeof(g_menu_items[n].label), "Delete");
		g_menu_items[n].act = CMENU_DELETE; g_menu_items[n].danger = true; n++;
	}
	snprintf(g_menu_items[n].label, sizeof(g_menu_items[n].label), "%s", g_menu_pinned ? "Unpin" : "Pin");
	g_menu_items[n].act = CMENU_PIN; g_menu_items[n].danger = false; n++;
	snprintf(g_menu_items[n].label, sizeof(g_menu_items[n].label), "View Profile");
	g_menu_items[n].act = CMENU_PROFILE; g_menu_items[n].danger = false; n++;
	snprintf(g_menu_items[n].label, sizeof(g_menu_items[n].label), "Copy ID");
	g_menu_items[n].act = CMENU_COPY_ID; g_menu_items[n].danger = false; n++;
	g_menu_n_items = n;

	touch_guard_fire_long_press(&g_chat_guard);
	wp81_tilt_release_all(platform_now_us());
	g_press_msg = -1;
	g_press_val = 0.0;
	g_press_to = 0.0;

	/* [#22] Clamp strictly above the message box / bottom bar */
	struct ui_bar_metrics bm;
	ui_bar_metrics(zmc.width, chat_effective_bottom(0.0), &bm);
	double safe_top = ZTD_CHAT_HDR_H + 8.0;
	double safe_bot = bm.bar_top - 8.0;
	double avail_h = safe_bot - safe_top;
	if (avail_h < 44.0) avail_h = 44.0;
	double row_h = MENU_ITEM_H;
	if (row_h * (double)n > avail_h) {
		row_h = floor(avail_h / (double)n);
		if (row_h < 32.0) row_h = 32.0;
	}
	g_menu_row_h = row_h;
	double ph = (double)n * g_menu_row_h;
	g_menu_w = fmin(280.0, fmax(180.0, (double)zmc.width - 2.0 * ZMC_MARGIN));
	g_menu_x = (zmc.width - g_menu_w) * 0.5;
	double max_y = safe_bot - ph;
	if (max_y < safe_top) max_y = safe_top;
	double py = touch_y - 30.0;
	if (py > max_y) py = touch_y - ph;
	if (py > max_y) py = max_y;
	if (py < safe_top) py = safe_top;
	g_menu_y = py;
	ztd_frame_sync();
}

void ui_chat_step_frame(void) {
	drain_deleted_banners();
	if (!chat_page_active() || ui_boards_covers_screen() || g_menu_open) {
		g_flinging = false;
		return;
	}
	uint64_t now_us = platform_now_us();
	uint64_t now_ms = now_us / 1000ULL;
	if (g_perf_start_ms == 0) g_perf_start_ms = now_ms;
	g_perf_frames++;
	if (g_app.log_perf && now_ms - g_perf_start_ms >= 2000) {
		double fps = (double)g_perf_frames * 1000.0 / (double)(now_ms - g_perf_start_ms);
		fprintf(stderr, "[zedcord:perf] chat fps=%.1f\n", fps);
		g_perf_start_ms = now_ms;
		g_perf_frames = 0;
	}
	if (g_dragging && !g_moved && !g_hold_fired && (now_us - g_down_us) >= 500000ULL) {
		double chat_y = g_down_y - g_last_top_y + g_scroll;
		struct ztd_config cfg = config_snapshot();
		struct ztd_chat_snap *snap = async_snap_acquire_chat();
		if (snap && strcmp(snap->channel_id, g_app.active_channel_id) == 0) {
			int i = row_at_y(chat_y);
			if (i >= 0 && i < snap->count) {
				double ry0 = g_row_y[i];
				struct msg_geom g;
				compute_msg_geom(&snap->msgs[i], cfg.user_id, &g);
				for (int r = 0; r < g.n_reacts; r++) {
					double ry = ry0 + g.reacts[r].y;
					if (g_down_x >= g.reacts[r].x && g_down_x <= g.reacts[r].x + g.reacts[r].w &&
					    chat_y >= ry && chat_y <= ry + g.reacts[r].h) {
						int ri = g.reacts[r].react_idx;
						if (!snap->msgs[i].reacts || ri < 0 || ri >= snap->msgs[i].n_reacts) continue;
						char mid[32];
						struct ztd_reaction rr = snap->msgs[i].reacts[ri];
						snprintf(mid, sizeof(mid), "%s", snap->msgs[i].id);
						async_snap_release_chat(snap);
						g_hold_fired = true;
						touch_guard_fire_long_press(&g_chat_guard);
						wp81_tilt_release_all(now_us);
						g_press_msg = -1;
						g_press_val = 0.0;
						zmc_haptic("heavy");
						ui_boards_open_reaction_users(g_app.active_channel_id, mid, &rr,
							rr.count_burst > 0 && rr.count_normal == 0);
						return;
					}
				}
				bool on_avatar = (!g.is_system && !g.mine && g_down_x >= g.av_x && g_down_x <= g.av_x + AV_CHAT_SZ &&
				                  chat_y >= ry0 + g.av_y && chat_y <= ry0 + g.av_y + AV_CHAT_SZ);
				bool on_bubble = (g_down_x >= g.bx && g_down_x <= g.bx + g.bw &&
				                  chat_y >= ry0 && chat_y <= ry0 + g.bh);
				if (on_avatar || on_bubble) {
					async_snap_release_chat(snap);
					g_hold_fired = true;
					zmc_haptic("heavy");
					open_context_menu(i, g_down_y);
					return;
				}
			}
		}
		if (snap) async_snap_release_chat(snap);
	}
	if (g_flinging) {
		double dt = (g_fling_us > 0 && now_us > g_fling_us) ? (double)(now_us - g_fling_us) / 1e6 : 0.016;
		if (dt < 0.001) dt = 0.001;
		if (dt > 0.05) dt = 0.05;
		g_fling_us = now_us;
		g_scroll += g_vel_y * dt;
		double ms = max_chat_scroll();
		if (g_scroll < 0.0) {
			g_chat_squish = fmin(0.85, g_chat_squish + fabs(g_vel_y) / 2600.0);
			g_scroll = 0.0;
			g_vel_y = 0.0;
			g_flinging = false;
			g_chat_squish_us = now_us;
		} else if (g_scroll > ms) {
			g_chat_squish = fmax(-0.85, g_chat_squish - fabs(g_vel_y) / 2600.0);
			g_scroll = ms;
			g_vel_y = 0.0;
			g_flinging = false;
			g_chat_squish_us = now_us;
		} else {
			g_vel_y *= (double)expf(-INPUT_DECEL_K * (float)dt);
			if (fabs(g_vel_y) < (double)INPUT_STOP_VEL_DP) {
				g_vel_y = 0.0;
				g_flinging = false;
			}
		}
	}
	if (!g_dragging && !g_flinging) {
		double sc = zmc.scale > 0 ? (double)zmc.scale : 1.0;
		g_scroll = floor(g_scroll * sc + 0.5) / sc;
	}
	if (!g_dragging && fabs(g_chat_squish) > 0.002) {
		double dt = (g_chat_squish_us > 0 && now_us > g_chat_squish_us) ? (double)(now_us - g_chat_squish_us) / 1e6 : 0.016;
		if (dt < 0.001) dt = 0.001;
		if (dt > 0.05) dt = 0.05;
		g_chat_squish_us = now_us;
		double acc = -120.0 * g_chat_squish - 14.0 * g_chat_squish_vel;
		g_chat_squish_vel += acc * dt;
		g_chat_squish += g_chat_squish_vel * dt;
		if (fabs(g_chat_squish) < 0.003 && fabs(g_chat_squish_vel) < 0.02) {
			g_chat_squish = 0.0;
			g_chat_squish_vel = 0.0;
		}
	}
	if (g_press_msg >= 0) {
		g_press_val = ui_tilt_ease((double)g_press_start_us / 1000.0, (double)now_us / 1000.0, g_press_from, g_press_to);
		if (fabs(g_press_val - g_press_to) <= 0.005 && g_press_to == 0.0) {
			g_press_msg = -1;
			g_press_val = 0.0;
		}
	}
	wp81_tilt_step(now_us);
}

void ui_chat_open(const char *channel_id, const char *title, bool is_dm) {
	if (!channel_id || !channel_id[0]) return;
	ui_chat_clear_banners();
	g_menu_open = false;
	set_composer_focused(false);
	g_voice_touch_active = false;
	g_flinging = false;
	g_vel_y = 0.0;
	g_loaded_ch[0] = '\0';
	g_last_snap_seq = 0;
	g_last_older_req = 0;
	g_last_newer_req = 0;
	g_history_loading = false;
	g_last_usable_h = 0.0;
	free_row_arrays();
	g_app.force_scroll_end = true;
	touch_guard_init(&g_chat_guard);
	wp81_tilt_release_all(platform_now_us());
	if (is_dm) {
		ui_pivot_open_dm_pane(channel_id, title);
	} else {
		ui_pivot_open_channel_pane(g_app.active_guild_id, g_app.active_guild_name, channel_id, title);
	}
}

void ui_chat_on_enter(void) {
	touch_guard_init(&g_chat_guard);
	ztd_frame_sync();
}

void ui_chat_on_leave(void) {
	g_flinging = false;
	g_dragging = false;
	media_set_touch_active(false);
	g_voice_touch_active = false;
	g_has_visible_anim = false;
	g_menu_open = false;
	g_press_msg = -1;
	g_press_val = 0.0;
	wp81_tilt_release_all(platform_now_us());
	media_set_visible_anim_keys(NULL, 0);
	media_demote_all_except(NULL, 0);
	ui_picker_close();
	if (g_composer_focused) {
		set_composer_focused(false);
		ztd_set_keyboard(false, 0);
	}
	async_snap_set_active_channel("", zmc.width, zmc.scale > 0 ? zmc.scale : 1);
	ztd_frame_sync();
}

void ui_chat_insert_text(const char *s) {
	if (!s || !s[0]) return;
	size_t len = strlen(g_composer);
	size_t add = strlen(s);
	if (len + add + 1 < sizeof(g_composer)) {
		memcpy(g_composer + len, s, add + 1);
		ztd_frame_sync();
	}
}

void ui_chat_add_attachment(const char *local_path) {
	if (!local_path || !local_path[0]) return;
	struct stat st;
	if (stat(local_path, &st) != 0 || !S_ISREG(st.st_mode)) return;
	if (st.st_size > store_upload_limit_bytes()) {
		ui_chat_set_toast("File exceeds upload limit");
		return;
	}
	pthread_mutex_lock(&g_up_lock);
	if (g_n_uploads < ZTD_MAX_PENDING_UPLOADS) {
		struct ztd_pending_upload *u = &g_uploads[g_n_uploads++];
		memset(u, 0, sizeof(*u));
		snprintf(u->local_path, sizeof(u->local_path), "%s", local_path);
		const char *sl = strrchr(local_path, '/');
		snprintf(u->filename, sizeof(u->filename), "%s", sl ? sl + 1 : local_path);
		snprintf(u->content_type, sizeof(u->content_type), "%s", guess_mime(local_path));
		u->size = st.st_size;
	}
	pthread_mutex_unlock(&g_up_lock);
	ztd_frame_sync();
}

void ui_chat_upload_progress(int idx, double pct) {
	pthread_mutex_lock(&g_up_lock);
	if (idx >= 0 && idx < g_n_uploads) g_uploads[idx].progress = pct;
	snprintf(g_upload_status, sizeof(g_upload_status), "Uploading %d%%", (int)(pct * 100.0));
	pthread_mutex_unlock(&g_up_lock);
	store_wake_ui();
}

struct upload_job {
	char ch[32];
	char reply[32];
	char content[ZTD_MAX_COMPOSER];
	int flags;
	struct ztd_pending_upload atts[ZTD_MAX_PENDING_UPLOADS];
	int n_atts;
};

static void *upload_thread(void *arg) {
	struct upload_job *j = arg;
	char err[160] = "";
	bool ok = rest_upload_attachments_and_send(j->ch, j->content, j->reply, j->flags, j->atts, j->n_atts, ui_chat_upload_progress, err, sizeof(err));
	pthread_mutex_lock(&g_up_lock);
	g_uploading = false;
	g_upload_status[0] = '\0';
	if (ok) g_n_uploads = 0;
	pthread_mutex_unlock(&g_up_lock);
	if (!ok) {
		char tbuf[160];
		snprintf(tbuf, sizeof(tbuf), "Upload failed: %.140s", err[0] ? err : "network error");
		ui_chat_set_toast(tbuf);
	}
	for (int i = 0; i < j->n_atts; i++) {
		if (j->atts[i].is_voice) unlink(j->atts[i].local_path);
	}
	free(j);
	store_wake_ui();
	return NULL;
}

void ui_chat_submit_voice(const char *ogg_path, double duration_secs, const char *waveform_b64) {
	if (!ogg_path || !ogg_path[0] || !g_app.active_channel_id[0]) return;
	struct stat st;
	if (stat(ogg_path, &st) != 0) return;
	struct upload_job *j = calloc(1, sizeof(*j));
	if (!j) return;
	snprintf(j->ch, sizeof(j->ch), "%s", g_app.active_channel_id);
	snprintf(j->reply, sizeof(j->reply), "%s", g_reply_id);
	j->flags = ZTD_MSG_FLAG_VOICE;
	j->n_atts = 1;
	snprintf(j->atts[0].local_path, sizeof(j->atts[0].local_path), "%s", ogg_path);
	snprintf(j->atts[0].filename, sizeof(j->atts[0].filename), "voice-message.ogg");
	snprintf(j->atts[0].content_type, sizeof(j->atts[0].content_type), "audio/ogg");
	j->atts[0].size = st.st_size;
	j->atts[0].is_voice = true;
	j->atts[0].duration_secs = duration_secs;
	snprintf(j->atts[0].waveform_b64, sizeof(j->atts[0].waveform_b64), "%s", waveform_b64 ? waveform_b64 : "");
	pthread_mutex_lock(&g_up_lock);
	g_uploading = true;
	snprintf(g_upload_status, sizeof(g_upload_status), "Sending voice...");
	pthread_mutex_unlock(&g_up_lock);
	g_reply_id[0] = g_reply_author[0] = '\0';
	pthread_t th;
	if (pthread_create(&th, NULL, upload_thread, j) == 0) pthread_detach(th);
	else {
		free(j);
		pthread_mutex_lock(&g_up_lock);
		g_uploading = false;
		pthread_mutex_unlock(&g_up_lock);
	}
	ztd_frame_sync();
}

static void push_tilt_if(bool on, double bx, double y, double bw, double bh) {
	if (on) gpu_batch_push_tilt(bx, y, bw, bh, g_press_val, g_press_fx, g_press_fy);
}

static void pop_tilt_if(bool on) {
	if (on) gpu_batch_pop_transform();
}

static void emit_plain_inline_range(const char *s, size_t len, double x0, double y0, double max_w,
	double *xp, double *yp, uint32_t text_rgb, bool pressed, double p_bx, double p_y, double p_bw, double p_bh,
	int *n_itexts) {
	double line_h = 20.0;
	char tok[256];
	size_t i = 0;
	while (i < len) {
		if (s[i] == '\n') {
			*xp = 0.0;
			*yp += line_h;
			i++;
			continue;
		}
		size_t tl = 0;
		if (s[i] == ' ') {
			while (i + tl < len && s[i + tl] == ' ' && tl < sizeof(tok) - 1) tl++;
		} else {
			while (i + tl < len && s[i + tl] != '\n' && s[i + tl] != ' ' && tl < sizeof(tok) - 1) tl++;
		}
		if (tl == 0) { i++; continue; }
		memcpy(tok, s + i, tl);
		tok[tl] = '\0';
		double tw = gpu_text_measure_width(tok, ZTD_FONT_REGULAR, 14.5);
		if (*xp > 0.0 && *xp + tw > max_w && tok[0] != ' ') {
			*xp = 0.0;
			*yp += line_h;
		}
		if (*n_itexts < MAX_INLINE_TOKENS && (tok[0] != ' ' || *xp > 0.0)) {
			struct inline_text_item *it = &g_itexts[(*n_itexts)++];
			snprintf(it->text, sizeof(it->text), "%s", tok);
			it->x = x0 + *xp; it->y = y0 + *yp; it->rgb = text_rgb;
			it->pressed = pressed;
			it->p_bx = p_bx; it->p_y = p_y; it->p_bw = p_bw; it->p_bh = p_bh;
		}
		*xp += tw;
		i += tl;
	}
}

static void collect_spanned_emoji_content(const struct text_span_list *sl, const char *display_text,
	bool is_jumbo, double x0, double y0, double max_w,
	uint32_t text_rgb, bool pressed, double p_bx, double p_y, double p_bw, double p_bh,
	int *n_itexts, int *n_mquads, const char **vis_keys, int *n_vis_keys,
	const char **prom_urls, int *n_prom) {
	if (!sl || !sl->spans || sl->n_spans <= 0) return;
	if (is_jumbo) {
		double jsz = (double)(g_app.fake_nitro.emoji_size > 0 ? g_app.fake_nitro.emoji_size : 48);
		if (jsz != 32.0 && jsz != 48.0 && jsz != 64.0) jsz = 48.0;
		double x = 0.0;
		for (int si = 0; si < sl->n_spans; si++) {
			const struct text_span *sp = &sl->spans[si];
			if (sp->kind != SPAN_CUSTOM_EMOJI) continue;
			gpu_tex_t tex = resolve_emoji_tex(sp->target, sp->emoji_animated != 0,
				vis_keys, n_vis_keys, prom_urls, n_prom);
			if (tex && *n_mquads < MAX_MEDIA_QUADS) {
				struct media_quad_item *mq = &g_mquads[(*n_mquads)++];
				mq->tex = tex;
				mq->u0 = 0.0f; mq->v0 = 0.0f; mq->u1 = 1.0f; mq->v1 = 1.0f;
				mq->x = x0 + x; mq->y = y0 + 2.0; mq->w = jsz; mq->h = jsz;
				mq->radius = 0.0;
				mq->pressed = pressed;
				mq->p_bx = p_bx; mq->p_y = p_y; mq->p_bw = p_bw; mq->p_bh = p_bh;
				mq->is_vid_overlay = false;
			}
			x += jsz + 6.0;
		}
		return;
	}
	const char *dt = display_text ? display_text : "";
	size_t dt_len = strlen(dt);
	size_t pos = 0;
	double x = 0.0, y = 0.0, line_h = 20.0;
	for (int si = 0; si < sl->n_spans; si++) {
		const struct text_span *sp = &sl->spans[si];
		if (sp->kind != SPAN_CUSTOM_EMOJI) continue;
		size_t st = sp->start_byte;
		size_t ln = sp->len_byte;
		if (st > dt_len) continue;
		if (st > pos) {
			emit_plain_inline_range(dt + pos, st - pos, x0, y0, max_w, &x, &y,
				text_rgb, pressed, p_bx, p_y, p_bw, p_bh, n_itexts);
		}
		if (x > 0.0 && x + 20.0 > max_w) {
			x = 0.0;
			y += line_h;
		}
		gpu_tex_t tex = resolve_emoji_tex(sp->target, sp->emoji_animated != 0,
			vis_keys, n_vis_keys, prom_urls, n_prom);
		if (tex && *n_mquads < MAX_MEDIA_QUADS) {
			struct media_quad_item *mq = &g_mquads[(*n_mquads)++];
			mq->tex = tex;
			mq->u0 = 0.0f; mq->v0 = 0.0f; mq->u1 = 1.0f; mq->v1 = 1.0f;
			mq->x = x0 + x; mq->y = y0 + y + 1.0; mq->w = 18.0; mq->h = 18.0;
			mq->radius = 0.0;
			mq->pressed = pressed;
			mq->p_bx = p_bx; mq->p_y = p_y; mq->p_bw = p_bw; mq->p_bh = p_bh;
			mq->is_vid_overlay = false;
		}
		x += 20.0;
		pos = (st + ln <= dt_len) ? (st + ln) : dt_len;
	}
	if (pos < dt_len) {
		emit_plain_inline_range(dt + pos, dt_len - pos, x0, y0, max_w, &x, &y,
			text_rgb, pressed, p_bx, p_y, p_bw, p_bh, n_itexts);
	}
}

static void collect_custom_emoji_content(const char *text, double x0, double y0, double max_w,
	uint32_t text_rgb, bool pressed, double p_bx, double p_y, double p_bw, double p_bh,
	uint64_t now_ms, int *n_itexts, int *n_mquads, const char **vis_keys, int *n_vis_keys,
	const char **prom_urls, int *n_prom) {
	(void)now_ms;
	double line_h = 20.0;
	double x = 0.0, y = 0.0;
	const char *p = text ? text : "";
	char tok[256];
	while (*p) {
		if (*p == '\n') {
			x = 0.0;
			y += line_h;
			p++;
			continue;
		}
		bool anim = false;
		char ename[64], eid[32];
		size_t cons = 0;
		if (parse_custom_emoji(p, &anim, ename, sizeof(ename), eid, sizeof(eid), &cons)) {
			if (x > 0.0 && x + 20.0 > max_w) {
				x = 0.0;
				y += line_h;
			}
			if (*n_mquads < MAX_MEDIA_QUADS) {
				gpu_tex_t tex = resolve_emoji_tex(eid, anim, vis_keys, n_vis_keys, prom_urls, n_prom);
				if (tex) {
					struct media_quad_item *mq = &g_mquads[(*n_mquads)++];
					mq->tex = tex;
					mq->u0 = 0.0f; mq->v0 = 0.0f; mq->u1 = 1.0f; mq->v1 = 1.0f;
					mq->x = x0 + x; mq->y = y0 + y + 1.0; mq->w = 18.0; mq->h = 18.0;
					mq->radius = 0.0;
					mq->pressed = pressed;
					mq->p_bx = p_bx; mq->p_y = p_y; mq->p_bw = p_bw; mq->p_bh = p_bh;
					mq->is_vid_overlay = false;
				}
			}
			x += 20.0;
			p += cons;
			continue;
		}
		size_t tl = 0;
		while (p[tl] && p[tl] != '\n' && p[tl] != '<' && p[tl] != ' ' && tl < sizeof(tok) - 1) tl++;
		if (tl == 0) {
			if (*p == ' ') {
				while (p[tl] == ' ' && tl < sizeof(tok) - 1) tl++;
			} else {
				tok[0] = *p++;
				tok[1] = '\0';
				double tw = gpu_text_measure_width(tok, ZTD_FONT_REGULAR, 14.5);
				if (x > 0.0 && x + tw > max_w) { x = 0.0; y += line_h; }
				if (*n_itexts < MAX_INLINE_TOKENS) {
					struct inline_text_item *it = &g_itexts[(*n_itexts)++];
					snprintf(it->text, sizeof(it->text), "%s", tok);
					it->x = x0 + x; it->y = y0 + y; it->rgb = text_rgb;
					it->pressed = pressed;
					it->p_bx = p_bx; it->p_y = p_y; it->p_bw = p_bw; it->p_bh = p_bh;
				}
				x += tw;
				continue;
			}
		}
		memcpy(tok, p, tl);
		tok[tl] = '\0';
		double tw = gpu_text_measure_width(tok, ZTD_FONT_REGULAR, 14.5);
		if (x > 0.0 && x + tw > max_w && tok[0] != ' ') {
			x = 0.0;
			y += line_h;
		}
		if (*n_itexts < MAX_INLINE_TOKENS && (tok[0] != ' ' || x > 0.0)) {
			struct inline_text_item *it = &g_itexts[(*n_itexts)++];
			snprintf(it->text, sizeof(it->text), "%s", tok);
			it->x = x0 + x; it->y = y0 + y; it->rgb = text_rgb;
			it->pressed = pressed;
			it->p_bx = p_bx; it->p_y = p_y; it->p_bw = p_bw; it->p_bh = p_bh;
		}
		x += tw;
		p += tl;
	}
}

static void push_tov(int *n, const char *text, int font_id, double size_pt,
	double x, double y, double max_w, bool centred, uint32_t rgb, float alpha,
	bool pressed, double p_bx, double p_y, double p_bw, double p_bh) {
	if (*n >= MAX_TEXT_OVERLAYS || !text || !text[0]) return;
	struct text_overlay_item *t = &g_tovs[(*n)++];
	snprintf(t->text, sizeof(t->text), "%s", text);
	t->font_id = font_id;
	t->size_pt = size_pt;
	t->x = x;
	t->y = y;
	t->max_w = max_w;
	t->centred = centred;
	t->rgb = rgb;
	t->alpha = alpha;
	t->pressed = pressed;
	t->p_bx = p_bx; t->p_y = p_y; t->p_bw = p_bw; t->p_bh = p_bh;
}

static void render_context_menu(uint32_t bg_rgb, uint32_t fg_rgb) {
	if (!g_menu_open || g_menu_n_items <= 0) return;
	double px = g_menu_x;
	double pw = g_menu_w;
	double ph = (double)g_menu_n_items * g_menu_row_h;
	double py = g_menu_y;
	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t panel_bg = light ? 0xF5F5F5u : 0x1F1F1Fu;
	uint32_t border_rgb = light ? 0xCCCCCCu : 0x3A3A3Au;

	gpu_batch_rect(0.0, 0.0, zmc.width, zmc.height, 0x000000u, 0.62f);
	gpu_batch_sdf_rect(px, py, pw, ph, 0.0, 0.0, panel_bg, 1.0f);
	gpu_batch_sdf_rect(px, py, pw, ph, 0.0, 1.0, border_rgb, 1.0f);
	for (int i = 0; i < g_menu_n_items; i++) {
		double ix = 0.0, iy = 0.0, iw = 0.0, ih = 0.0;
		if (!ctx_menu_item_rect(i, &ix, &iy, &iw, &ih)) continue;
		bool pressed = (i == g_menu_pressed_idx);
		if (pressed) {
			gpu_batch_rect(ix, iy, iw, ih, g_menu_items[i].danger ? 0xED4245u : zmc.accent, 1.0f);
		} else if (i > 0) {
			gpu_batch_rect(ix + 12.0, iy, iw - 24.0, 1.0, border_rgb, 0.6f);
		}
		uint32_t rgb = pressed ? 0xFFFFFFu : (g_menu_items[i].danger ? 0xED4245u : fg_rgb);
		double ty = iy + (ih - 20.0) * 0.5;
		gpu_text_draw_str(g_menu_items[i].label, ZTD_FONT_SEMILIGHT, 18.0, ix + 16.0, ty,
			iw - 32.0, true, rgb, 1.0f);
	}
	(void)bg_rgb;
}

static void render_chat_header(uint32_t bg_rgb, uint32_t fg_rgb) {
	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t div_rgb = light ? 0xCCCCCCu : 0x383838u;
	gpu_batch_rect(0.0, 0.0, zmc.width, ZTD_CHAT_HDR_H, bg_rgb, 1.0f);
	gpu_batch_rect(0.0, ZTD_CHAT_HDR_H - 1.0, zmc.width, 1.0, div_rgb, 1.0f);

	wp81_circle_btn_draw(ICON_BACK, ZMC_MARGIN + 18.0, ZTD_CHAT_HDR_H * 0.5, 38.0, false, wp81_rgba(zmc.accent, 1.0f));

	double mx = zmc.width - ZMC_MARGIN - 20.0, my = ZTD_CHAT_HDR_H * 0.5;
	wp81_circle_btn_draw(ICON_USER_PLUS, mx, my, 38.0, false, wp81_rgba(zmc.accent, 1.0f));

	gpu_text_draw_str(g_app.active_channel_title[0] ? g_app.active_channel_title : "chat",
		ZTD_FONT_SEMILIGHT, 24.0, ZMC_MARGIN + 44.0, 14.0, zmc.width - ZMC_MARGIN * 2.0 - 96.0, true, fg_rgb, 1.0f);
}

void ui_chat_render_composer_bar(double usable_h) {
	drain_deleted_banners();
	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t fg_rgb = zmc_fg_color();
	uint32_t strip_up_bg = light ? 0xE2E2E2u : 0x242424u;
	uint32_t strip_mode_bg = light ? 0xD9D9D9u : 0x292929u;

	char typing[128] = "";
	async_snap_get_typing(g_app.active_channel_id, typing, sizeof(typing));
	char mode[128] = "";
	if (g_edit_id[0]) snprintf(mode, sizeof(mode), "Editing message");
	else if (g_reply_id[0]) snprintf(mode, sizeof(mode), "Replying to %s", g_reply_author);

	pthread_mutex_lock(&g_up_lock);
	int n_up = g_n_uploads;
	char up_str[96];
	snprintf(up_str, sizeof(up_str), "%s", g_upload_status);
	pthread_mutex_unlock(&g_up_lock);

	double rec_sec = 0.0;
	bool rec_on = audio_msg_rec_is_active(&rec_sec);

	uint64_t now_us = platform_now_us();
	uint64_t now_ms = now_us / 1000ULL;
	pthread_mutex_lock(&g_toast_lock);
	char toast_txt[160] = "";
	if (g_toast[0] && now_ms < g_toast_until_ms) snprintf(toast_txt, sizeof(toast_txt), "%s", g_toast);
	pthread_mutex_unlock(&g_toast_lock);

	double ch = composer_overlay_h();
	double eff_bot = chat_effective_bottom(usable_h);
	struct ui_bar_metrics bm;
	ui_bar_metrics(zmc.width, eff_bot, &bm);
	double clip_bot = eff_bot - ch;
	double comp_y0 = clip_bot;
	double y = comp_y0;

	if (typing[0]) y += 20.0;
	double up_y = y;
	if (n_up > 0 || up_str[0]) y += 30.0;
	double mode_y = y;
	if (mode[0]) y += 28.0;
	struct comp_layout cl = comp_rects(y);

	bool dock_anim_on = (g_dock_anim && bottom_dock_active(g_dock_anim));
	double shell_dy = 0.0;
	float shell_alpha = 1.0f;
	if (dock_anim_on) {
		bottom_dock_shell_eval(g_dock_anim, bm.bar_h, now_us, &shell_dy, &shell_alpha);
	}
	double dy0 = 0.0, dy1 = 0.0, dy2 = 0.0, dy3 = 0.0;
	float a0 = 1.0f, a1 = 1.0f, a2 = 1.0f, a3 = 1.0f;
	if (dock_anim_on) {
		bottom_dock_item_eval(g_dock_anim, 0, 4, bm.bar_h, now_us, &dy0, &a0);
		bottom_dock_item_eval(g_dock_anim, 1, 4, bm.bar_h, now_us, &dy1, &a1);
		bottom_dock_item_eval(g_dock_anim, 2, 4, bm.bar_h, now_us, &dy2, &a2);
		bottom_dock_item_eval(g_dock_anim, 3, 4, bm.bar_h, now_us, &dy3, &a3);
	}

	gpu_batch_scissor_push(0.0, comp_y0, bm.bar_w, ch);
	gpu_batch_rect(0.0, comp_y0 + shell_dy, bm.bar_w, ch, bm.bar_bg, shell_alpha);
	gpu_batch_rect(0.0, comp_y0 + shell_dy, bm.bar_w, bm.divider_h, bm.divider_rgb, shell_alpha);

	if (n_up > 0 || up_str[0]) gpu_batch_rect(0.0, up_y + shell_dy, bm.bar_w, 30.0, strip_up_bg, shell_alpha);
	if (mode[0]) gpu_batch_rect(0.0, mode_y + shell_dy, bm.bar_w, 28.0, strip_mode_bg, shell_alpha);

	/* [+] flat borderless Metro square */
	gpu_batch_push_alpha(a0);
	gpu_batch_rect(cl.plus_x, cl.btn_y + dy0, cl.plus_w, cl.btn_h, bm.btn_bg, 1.0f);
	wp81_icon_draw(ICON_PLUS, cl.plus_x + cl.plus_w * 0.5, cl.btn_y + dy0 + cl.btn_h * 0.5,
		22.0, wp81_rgba(bm.btn_fg, 1.0f));
	gpu_batch_pop_alpha();

	/* Text box + emoji square */
	if (rec_on) {
		gpu_batch_push_alpha(a1);
		gpu_batch_rect(cl.box_x, cl.btn_y + dy1, cl.box_w + bm.gap + cl.emo_w, cl.btn_h, 0xB82424u, 1.0f);
		gpu_batch_sdf_circle(cl.box_x + 15.0, cl.btn_y + dy1 + cl.btn_h * 0.5, 4.5, 0.0, 0xFFFFFFu, 1.0f);
		char rbuf[80];
		snprintf(rbuf, sizeof(rbuf), "%d:%02d  tap to cancel", (int)rec_sec / 60, (int)rec_sec % 60);
		gpu_text_draw_str(rbuf, ZTD_FONT_SEMIBOLD, 12.5, cl.box_x + 26.0, cl.btn_y + dy1 + 12.0,
			cl.box_w + cl.emo_w - 28.0, true, 0xFFFFFFu, 1.0f);
		gpu_batch_pop_alpha();
	} else {
		uint32_t box_bdr = g_composer_focused ? bm.input_focus_border : bm.input_border;
		double bdr_w = g_composer_focused ? 2.0 : 1.0;
		gpu_batch_push_alpha(a1);
		gpu_batch_rect(cl.box_x, cl.btn_y + dy1, cl.box_w, cl.btn_h, bm.input_bg, 1.0f);
		gpu_batch_sdf_rect(cl.box_x, cl.btn_y + dy1, cl.box_w, cl.btn_h, 0.0, bdr_w, box_bdr, 1.0f);

		double tx = cl.box_x + 10.0;
		double tw = cl.box_w - 20.0;
		double ty = cl.btn_y + dy1 + (cl.btn_h - 19.0) * 0.5;
		if (g_composer[0] || g_preedit[0]) {
			if (g_composer[0]) {
				gpu_text_draw_str(g_composer, ZTD_FONT_REGULAR, 14.5, tx, ty, tw, false, bm.input_fg, 1.0f);
				double cw = gpu_text_measure_width(g_composer, ZTD_FONT_REGULAR, 14.5);
				tx += cw;
				tw -= cw;
			}
			if (g_preedit[0] && tw > 4.0) {
				double pw = gpu_text_measure_width(g_preedit, ZTD_FONT_REGULAR, 14.5);
				gpu_text_draw_str(g_preedit, ZTD_FONT_REGULAR, 14.5, tx, ty, tw, false, bm.input_fg, 0.92f);
				double ul_w = fmin(pw, tw);
				gpu_batch_rect(tx, ty + 18.0, ul_w, 1.5, bm.input_focus_border, 0.9f);
				double caret_x = tx + ul_w;
				if (g_preedit_cur_begin >= 0 && g_preedit_cur_begin < (int)strlen(g_preedit)) {
					char tmp[512];
					int ncpy = g_preedit_cur_begin;
					if (ncpy > 511) ncpy = 511;
					memcpy(tmp, g_preedit, (size_t)ncpy);
					tmp[ncpy] = '\0';
					caret_x = tx + fmin(gpu_text_measure_width(tmp, ZTD_FONT_REGULAR, 14.5), tw);
				}
				gpu_batch_rect(caret_x, ty + 1.0, 1.5, 17.0, bm.input_focus_border, 1.0f);
			}
		} else {
			gpu_text_draw_str("message...", ZTD_FONT_REGULAR, 14.5, tx, ty, tw, false, bm.placeholder_fg, 1.0f);
		}
		gpu_batch_pop_alpha();

		/* Emoji flat borderless Metro square */
		bool pick_on = ui_picker_is_open();
		uint32_t emo_bg = pick_on ? bm.btn_active_bg : bm.btn_bg;
		uint32_t emo_fg = pick_on ? bm.btn_active_fg : bm.btn_fg;
		gpu_batch_push_alpha(a2);
		gpu_batch_rect(cl.emo_x, cl.btn_y + dy2, cl.emo_w, cl.btn_h, emo_bg, 1.0f);
		double ex = cl.emo_x + cl.emo_w * 0.5;
		double ey = cl.btn_y + dy2 + cl.btn_h * 0.5;
		wp81_icon_draw(ICON_EMOJI, ex, ey, 22.0, wp81_rgba(emo_fg, 1.0f));
		gpu_batch_pop_alpha();
	}

	/* Send / Mic flat borderless Metro square */
	bool show_send = (composer_has_non_ws() || n_up > 0 || rec_on);
	uint32_t send_bg = rec_on ? 0xD93333u : (show_send ? bm.btn_active_bg : bm.btn_bg);
	uint32_t send_fg = (rec_on || show_send) ? bm.btn_active_fg : bm.btn_fg;
	gpu_batch_push_alpha(a3);
	gpu_batch_rect(cl.send_x, cl.btn_y + dy3, cl.send_w, cl.btn_h, send_bg, 1.0f);
	double sx = cl.send_x + cl.send_w * 0.5;
	double sy = cl.btn_y + dy3 + cl.btn_h * 0.5;
	wp81_icon_draw(show_send ? ICON_SEND : ICON_MIC, sx, sy, 22.0, wp81_rgba(send_fg, 1.0f));
	gpu_batch_pop_alpha();

	if (typing[0]) {
		gpu_text_draw_str(typing, ZTD_FONT_REGULAR, 11.5, ZMC_MARGIN, comp_y0 + 3.0 + shell_dy, zmc.width - 2.0 * ZMC_MARGIN, true, zmc.accent, shell_alpha);
	}
	if (n_up > 0 || up_str[0]) {
		char ubuf[128];
		if (up_str[0]) snprintf(ubuf, sizeof(ubuf), "%s", up_str);
		else snprintf(ubuf, sizeof(ubuf), "%d attachment(s) ready", n_up);
		gpu_text_draw_str(ubuf, ZTD_FONT_SEMIBOLD, 11.5, ZMC_MARGIN, up_y + 7.0 + shell_dy, zmc.width - 64.0, true, zmc.accent, shell_alpha);
		wp81_icon_draw(ICON_CLOSE, zmc.width - ZMC_MARGIN - 12.0, up_y + 15.0 + shell_dy, 15.0, wp81_rgba(fg_rgb, shell_alpha * 0.90f));
	}
	if (mode[0]) {
		gpu_text_draw_str(mode, ZTD_FONT_SEMIBOLD, 12.0, ZMC_MARGIN, mode_y + 6.0 + shell_dy, zmc.width - 64.0, true, fg_rgb, shell_alpha);
		wp81_icon_draw(ICON_CLOSE, zmc.width - ZMC_MARGIN - 12.0, mode_y + 14.0 + shell_dy, 15.0, wp81_rgba(fg_rgb, shell_alpha * 0.92f));
	}
	gpu_batch_scissor_pop();

	if (toast_txt[0]) {
		gpu_batch_sdf_rect(ZMC_MARGIN, clip_bot - 42.0, zmc.width - 2.0 * ZMC_MARGIN, 34.0, 0.0, 0.0, zmc.accent, 1.0f);
		gpu_text_draw_str(toast_txt, ZTD_FONT_SEMIBOLD, 12.0, ZMC_MARGIN + 10.0, clip_bot - 33.0,
			zmc.width - 2.0 * ZMC_MARGIN - 20.0, true, 0xFFFFFFu, 1.0f);
	}

	if (g_composer_focused) {
		zmc_osk_box((int)eff_bot);
	}
}

static void render_messages_region(double x_off, double top_y, double bottom_y) {
	double clip_top = top_y;
	double clip_bot = bottom_y;
	if (clip_bot < clip_top) clip_bot = clip_top;

	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t fg_rgb = zmc_fg_color();
	uint32_t other_bubble = light ? 0xE6E6E6u : 0x292929u;
	uint32_t other_meta = light ? 0x555555u : 0xA8A8A8u;
	uint32_t other_reply = 0x8F8F8Fu;
	uint32_t other_pill = light ? 0xE0E0E0u : 0x242424u;
	uint32_t card_bg = light ? 0xD0D0D0u : 0x1E1E1Eu;

	struct ztd_config cfg = config_snapshot();
	struct ztd_chat_snap *snap = async_snap_acquire_chat();
	if (snap && strcmp(snap->channel_id, g_app.active_channel_id) != 0) {
		async_snap_release_chat(snap);
		snap = NULL;
	}
	sync_usable_h_anchor(clip_top, clip_bot);
	sync_layout_from_snap(snap, cfg.user_id);

	double vh = fmax(1.0, clip_bot - clip_top);
	double ms_cur = max_chat_scroll_for(clip_top, clip_bot);
	bool want_older = (!g_dragging && g_scroll < 2.0 * vh) || (g_dragging && g_scroll <= 1.0);
	bool want_newer = (!g_dragging && (ms_cur - g_scroll) < 2.0 * vh) || (g_dragging && g_scroll >= ms_cur - 1.0);
	if (snap && snap->has_older && !snap->history_loading && !snap->history_reached_start &&
	    snap->oldest_snowflake > 0 && want_older &&
	    g_last_older_req != snap->oldest_snowflake) {
		g_last_older_req = snap->oldest_snowflake;
		async_snap_request_older_messages(snap->channel_id, snap->oldest_snowflake);
	}
	if (snap && snap->has_newer && !snap->history_loading &&
	    snap->newest_snowflake > 0 && want_newer &&
	    g_last_newer_req != snap->newest_snowflake) {
		g_last_newer_req = snap->newest_snowflake;
		async_snap_request_newer_messages(snap->channel_id, snap->newest_snowflake);
	}

	uint64_t now_ms = platform_now_ms();
	g_frame_gen++;
	g_has_visible_anim = false;
	bool moving = (g_flinging || g_dragging);
	bool allow_anim_promote = (!g_dragging && !g_flinging && !media_is_touch_active());
	perf_mark_steady_scroll(moving);

	bool do_tx = (fabs(x_off) > 0.01);
	if (do_tx) gpu_batch_push_translate(x_off, 0.0, 0.0);

	if (!snap || g_n_rows == 0) {
		media_set_visible_anim_keys(NULL, 0);
		media_demote_all_except(NULL, 0);
		char errmsg[160] = "";
		int cst = rest_get_channel_state(g_app.active_channel_id, errmsg, sizeof(errmsg));
		const char *label = "Loading messages...";
		if (cst == CH_STATE_FORBIDDEN) label = "Missing Access (HTTP 403)";
		else if (cst == CH_STATE_ERROR) label = errmsg[0] ? errmsg : "Failed to load messages";
		else if (cst == CH_STATE_EMPTY) label = "No messages in this channel.";
		double cy = clip_top + (clip_bot - clip_top) * 0.40;
		gpu_text_draw_str_centred(label, ZTD_FONT_SEMILIGHT, 17.0, zmc.width * 0.5, cy, 0xA6A6A6u, 1.0f);
		if (do_tx) gpu_batch_pop_transform();
		if (snap) async_snap_release_chat(snap);
		return;
	}

	const char *vis_keys[MAX_VIS_ANIM_KEYS];
	int n_vis_keys = 0;
	const char *prom_urls[MAX_VIS_ANIM_KEYS];
	int n_prom = 0;

	double voice_pos = 0.0, voice_dur = 0.0;
	bool voice_active = g_playing_voice_id[0] && audio_msg_is_playing(g_playing_voice_id, &voice_pos, &voice_dur);
	if (!voice_active) g_playing_voice_id[0] = '\0';

	int n_vis = 0;
	int n_mquads = 0;
	int n_itexts = 0;
	int n_fb_avs = 0;
	int n_vbars = 0;
	int n_tovs = 0;

	int first_vis = row_lower_bound(g_scroll);
	for (int i = first_vis; i < g_n_rows && i < snap->count && n_vis < MAX_VIS_MSGS; i++) {
		double raw_y0 = clip_top + g_row_y[i] - g_scroll;
		double raw_h = g_row_h[i];
		if (raw_y0 >= clip_bot) break;
		if (raw_y0 + raw_h <= clip_top) continue;
		struct vis_entry *ve = &g_vis[n_vis++];
		ve->idx = i;
		ve->raw_y0 = raw_y0;
		ve->raw_h = raw_h;
		ve->pressed = (g_press_msg == i && g_press_val > 0.005);
		compute_msg_geom(&snap->msgs[i], cfg.user_id, &ve->g);
	}

	bool squish_on = (fabs(g_chat_squish) > 0.002);
	gpu_batch_scissor_push(x_off, clip_top, zmc.width, fmax(0.0, clip_bot - clip_top));
	if (squish_on) gpu_batch_push_squish(clip_top, clip_bot, g_chat_squish);

	bool slow_drag_snap = (g_dragging && fabs(g_last_drag_dy) < 4.0);
	if (slow_drag_snap) gpu_text_set_snap_baseline_y(true);

	for (int v = 0; v < n_vis; v++) {
		const struct vis_entry *ve = &g_vis[v];
		const struct ztd_msg_view *m = &snap->msgs[ve->idx];
		const struct msg_geom *g = &ve->g;
		double y0 = ve->raw_y0;
		bool pr = ve->pressed;

		if (g->is_system) {
			enum Wp81IconId ic = (m->sys_icon_id < ICON_COUNT) ? (enum Wp81IconId)m->sys_icon_id : ICON_PIN;
			uint32_t ic_rgb = other_meta;
			if (ic == ICON_CALL_MISSED) ic_rgb = 0xE51400u;
			else if (ic == ICON_CALL_ACTIVE) ic_rgb = 0x339933u;
			else if (ic == ICON_CALL_ENDED) ic_rgb = other_meta;
			else if (ic == ICON_BOOST || ic == ICON_USER_PLUS) ic_rgb = zmc.accent;
			double cy = y0 + g->bh * 0.5;
			double txt_w = m->content[0] ? ((m->sys_txt_w > 0.0f) ? (double)m->sys_txt_w : gpu_text_measure_width(m->content, ZTD_FONT_REGULAR, 12.5)) : 0.0;
			double ts_w = m->hhmm[0] ? ((m->sys_ts_w > 0.0f) ? (double)m->sys_ts_w : gpu_text_measure_width(m->hhmm, ZTD_FONT_REGULAR, 10.5)) : 0.0;
			double total_w = 24.0 + txt_w + (ts_w > 0.0 ? ts_w + 8.0 : 0.0);
			double max_row_w = fmax(80.0, (double)zmc.width - 2.0 * ZMC_MARGIN);
			if (total_w <= max_row_w) {
				double sx = ((double)zmc.width - total_w) * 0.5;
				wp81_icon_draw(ic, sx + 9.0, cy, 17.0, wp81_rgba(ic_rgb, 0.95f));
				if (m->content[0]) {
					gpu_text_draw_str(m->content, ZTD_FONT_REGULAR, 12.5, sx + 24.0, cy - 8.0,
						txt_w + 2.0, false, (ic == ICON_CALL_MISSED) ? fg_rgb : other_meta, 0.95f);
				}
				if (m->hhmm[0]) {
					gpu_text_draw_str(m->hhmm, ZTD_FONT_REGULAR, 10.5, sx + 24.0 + txt_w + 8.0, cy - 6.5,
						ts_w + 2.0, false, other_meta, 0.72f);
				}
			} else {
				wp81_icon_draw(ic, ZMC_MARGIN + 9.0, cy, 17.0, wp81_rgba(ic_rgb, 0.95f));
				double avail_tw = fmax(60.0, max_row_w - 26.0 - (ts_w > 0.0 ? ts_w + 8.0 : 0.0));
				if (m->content[0]) {
					gpu_text_draw_str_wrapped(m->content, ZTD_FONT_REGULAR, 12.5, ZMC_MARGIN + 24.0, y0 + 8.0,
						avail_tw, (ic == ICON_CALL_MISSED) ? fg_rgb : other_meta, 0.95f);
				}
				if (m->hhmm[0]) {
					gpu_text_draw_str(m->hhmm, ZTD_FONT_REGULAR, 10.5, (double)zmc.width - ZMC_MARGIN - ts_w,
						cy - 6.5, ts_w + 2.0, false, other_meta, 0.72f);
				}
			}
			continue;
		}

		push_tilt_if(pr, g->bx, y0, g->bw, g->bh);

		uint32_t b_rgb = g->mine ? zmc.accent : other_bubble;
		gpu_batch_sdf_rect(g->bx, y0, g->bw, g->bh, 0.0, 0.0, b_rgb, 1.0f);
		if (!g->mine && m->is_ping) {
			gpu_batch_sdf_rect(g->bx, y0, g->bw, g->bh, 0.0, 0.0, zmc.accent, 0.12f);
			gpu_batch_sdf_rect(g->bx, y0, 3.0, g->bh, 0.0, 0.0, zmc.accent, 1.0f);
		}

		if (m->is_forwarded) {
			gpu_batch_sdf_rect(g->bx + BUBBLE_PAD_X - 6.0, y0 + g->fwd_y, 3.0,
				fmax(14.0, g->fwd_bar_bot - g->fwd_y), 0.0, 0.0,
				g->mine ? 0xFFFFFFu : zmc.accent, g->mine ? 0.85f : 0.95f);
		}

		if (m->reply_preview[0]) {
			gpu_batch_sdf_rect(g->bx + BUBBLE_PAD_X - 5.0, y0 + g->reply_y + 2.0, 2.5, 13.0, 0.0, 0.0,
				g->mine ? 0xFFFFFFu : zmc.accent, g->mine ? 0.65f : 0.90f);
		}

		double ax = g->bx + BUBBLE_PAD_X;
		for (int a_i = 0; m->atts && a_i < m->n_atts && a_i < ZTD_MSG_MAX_ATTS; a_i++) {
			const struct ztd_attachment *a = &m->atts[a_i];
			double ay = y0 + g->att_y[a_i];
			double aw = g->att_w[a_i];
			double ah = g->att_h[a_i];
			if (g->att_is_voice[a_i]) {
				gpu_batch_sdf_rect(ax, ay, aw, ah, 0.0, 0.0, 0x000000u, 0.25f);
				gpu_batch_sdf_circle(ax + 22.0, ay + ah * 0.5, 15.0, 0.0, 0xFFFFFFu, 1.0f);
				double cur_pos = 0.0, cur_dur = a->duration_secs;
				bool is_cur = audio_msg_is_playing(m->id, &cur_pos, &cur_dur) && cur_dur > 0.01;
				double pct = is_cur ? fmax(0.0, fmin(1.0, cur_pos / cur_dur)) : 0.0;
				uint32_t btn_fg = g->mine ? zmc.accent : (zmc.accent & 0xFFFFFFu);
				wp81_icon_draw(is_cur ? ICON_PAUSE : ICON_PLAY, ax + 22.0, ay + ah * 0.5,
					16.0, wp81_rgba(btn_fg, 1.0f));
				uint8_t wf[256];
				audio_msg_decode_waveform(a->waveform_b64, wf);
				double wx = ax + 46.0, ww = aw - 94.0;
				int bars = 36;
				double bar_step = ww / bars;
				double playhead_f = pct * (double)bars;
				int active_bar = is_cur ? (int)floor(playhead_f) : -1;
				if (is_cur && active_bar != g_voice_pulse_bar) {
					g_voice_pulse_bar = active_bar;
					g_voice_pulse_start_us = platform_now_us();
				}
				double pulse_t = 1.0;
				if (is_cur && g_voice_pulse_start_us > 0) {
					pulse_t = (double)(platform_now_us() - g_voice_pulse_start_us) / 180000.0;
					if (pulse_t > 1.0) pulse_t = 1.0;
				}
				double pulse_e = (pulse_t < 1.0) ? (1.0 - wp81_quintic_out(pulse_t)) : 0.0;
				uint32_t lit_rgb = g->mine ? 0xFFFFFFu : zmc.accent;
				uint32_t unlit_rgb = g->mine ? 0xFFFFFFu : (light ? 0x222222u : 0xFFFFFFu);
				float unlit_alpha = g->mine ? 0.38f : 0.32f;
				for (int b = 0; b < bars && n_vbars < MAX_VOICE_BARS; b++) {
					int widx = (b * 256) / bars;
					double amp = fmax(0.12, (double)wf[widx] / 255.0);
					double scale_y = (is_cur && b == active_bar) ? (1.0 + 0.18 * pulse_e) : 1.0;
					double bh = amp * 28.0 * scale_y;
					double bx0 = wx + b * bar_step;
					double bw0 = fmax(1.5, bar_step - 1.5);
					double by0 = ay + ah * 0.5 - bh * 0.5;
					if (is_cur && b == active_bar) {
						double sub = fmax(0.0, fmin(1.0, playhead_f - (double)b));
						struct voice_bar_item *vb_bg = &g_vbars[n_vbars++];
						vb_bg->x = bx0; vb_bg->y = by0; vb_bg->w = bw0; vb_bg->h = bh;
						vb_bg->rgb = unlit_rgb; vb_bg->alpha = unlit_alpha;
						vb_bg->pressed = pr;
						vb_bg->p_bx = g->bx; vb_bg->p_y = y0; vb_bg->p_bw = g->bw; vb_bg->p_bh = g->bh;
						if (sub > 0.02 && n_vbars < MAX_VOICE_BARS) {
							struct voice_bar_item *vb_fg = &g_vbars[n_vbars++];
							vb_fg->x = bx0; vb_fg->y = by0; vb_fg->w = bw0 * sub; vb_fg->h = bh;
							vb_fg->rgb = lit_rgb; vb_fg->alpha = 1.0f;
							vb_fg->pressed = pr;
							vb_fg->p_bx = g->bx; vb_fg->p_y = y0; vb_fg->p_bw = g->bw; vb_fg->p_bh = g->bh;
						}
					} else {
						bool lit = is_cur && (b < active_bar);
						struct voice_bar_item *vb = &g_vbars[n_vbars++];
						vb->x = bx0; vb->y = by0; vb->w = bw0; vb->h = bh;
						vb->rgb = lit ? lit_rgb : unlit_rgb;
						vb->alpha = lit ? 1.0f : unlit_alpha;
						vb->pressed = pr;
						vb->p_bx = g->bx; vb->p_y = y0; vb->p_bw = g->bw; vb->p_bh = g->bh;
					}
				}
				if (is_cur) {
					gpu_batch_rect(wx, ay + ah - 2.0, ww * pct, 2.0, lit_rgb, 1.0f);
				}
				char dbuf[16];
				int dsec = is_cur ? (int)cur_pos : (int)a->duration_secs;
				snprintf(dbuf, sizeof(dbuf), "%d:%02d", dsec / 60, dsec % 60);
				push_tov(&n_tovs, dbuf, ZTD_FONT_SEMIBOLD, 11.0, ax + aw - 40.0, ay + ah * 0.5 - 7.0,
					38.0, false, 0xFFFFFFu, 1.0f, pr, g->bx, y0, g->bw, g->bh);
			} else if (g->att_is_media[a_i]) {
				gpu_tex_t tex = 0;
				float uv[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
				bool vid = g->att_is_vid[a_i];
				int src_w = 0, src_h = 0;
				if (!vid && is_gif_url(a->url)) {
					const char *gurl = a->proxy_url[0] ? a->proxy_url : a->url;
					char poster[560];
					build_chat_poster_url(gurl, poster, sizeof(poster), 320);
					MediaHandle ph = media_request_poster(poster, gurl, MEDIA_KIND_GIF, 320, 0);
					int anim_px = (int)fmin(media_viewport_max_px(), 360);
					bool prom = allow_anim_promote ? media_promote_animated(gurl, MEDIA_KIND_GIF, anim_px) : false;
					push_prom_url(prom_urls, &n_prom, gurl);
					push_vis_key(vis_keys, &n_vis_keys, gurl);
					MediaHandle ah = { 0 };
					MediaHandle use = ph;
					if (media_get_animated_handle(gurl, &ah) && ah.tex_id) {
						use = ah;
						g_has_visible_anim = true;
					} else if (prom) {
						g_has_visible_anim = true;
					}
					tex = use.tex_id;
					src_w = use.tex_w;
					src_h = use.tex_h;
				} else {
					const char *img_url = vid ? (a->proxy_url[0] ? a->proxy_url : a->url) : a->url;
					struct media_handle mh = media_handle_image(img_url, media_viewport_max_px());
					tex = mh.tex_id;
					src_w = mh.tex_w;
					src_h = mh.tex_h;
				}
				if (tex && src_w > 0 && src_h > 0 && aw > 0.0 && ah > 0.0) {
					double sar = (double)src_w / (double)src_h;
					double dar = aw / ah;
					float du = uv[2] - uv[0], dv = uv[3] - uv[1];
					if (sar > dar) {
						float pad = (1.0f - (float)(dar / sar)) * 0.5f * du;
						uv[0] += pad; uv[2] -= pad;
					} else if (sar < dar) {
						float pad = (1.0f - (float)(sar / dar)) * 0.5f * dv;
						uv[1] += pad; uv[3] -= pad;
					}
				}
				if (tex && n_mquads < MAX_MEDIA_QUADS) {
					struct media_quad_item *mq = &g_mquads[n_mquads++];
					mq->tex = tex;
					mq->u0 = uv[0]; mq->v0 = uv[1]; mq->u1 = uv[2]; mq->v1 = uv[3];
					mq->x = ax; mq->y = ay; mq->w = aw; mq->h = ah;
					mq->radius = 4.0;
					mq->pressed = pr;
					mq->p_bx = g->bx; mq->p_y = y0; mq->p_bw = g->bw; mq->p_bh = g->bh;
					mq->is_vid_overlay = vid;
				} else {
					gpu_batch_sdf_rect(ax, ay, aw, ah, 0.0, 0.0, 0x000000u, 0.30f);
					push_tov(&n_tovs, vid ? "▶ VIDEO" : "loading...", ZTD_FONT_SEMIBOLD, 13.0,
						ax + aw * 0.5, ay + ah * 0.5 - 8.0, aw, true, 0xFFFFFFu, 1.0f,
						pr, g->bx, y0, g->bw, g->bh);
				}
			} else {
				gpu_batch_sdf_rect(ax, ay, aw, ah, 0.0, 0.0, card_bg, 0.85f);
				char sz[32];
				format_bytes(a->size, sz, sizeof(sz));
				push_tov(&n_tovs, a->filename, ZTD_FONT_SEMIBOLD, 12.5, ax + 10.0, ay + 6.0,
					aw - 20.0, false, g->mine ? 0xFFFFFFu : fg_rgb, 1.0f, pr, g->bx, y0, g->bw, g->bh);
				push_tov(&n_tovs, sz, ZTD_FONT_REGULAR, 10.5, ax + 10.0, ay + 23.0,
					aw - 20.0, false, g->mine ? 0xEAEAEAu : other_meta, 0.85f, pr, g->bx, y0, g->bw, g->bh);
			}
		}

		for (int s_i = 0; m->stks && s_i < g->n_stks && s_i < ZTD_MSG_MAX_STKS; s_i++) {
			const struct ztd_sticker *stk = &m->stks[s_i];
			double sx = g->bx + BUBBLE_PAD_X;
			double sy = y0 + g->stk_y[s_i];
			gpu_tex_t tex = 0;
			float uv[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
			MediaHandle ah = { 0 };
			if (stk->format_type == 1 || stk->format_type == 2) {
				char poster[256], fallback[256];
				snprintf(poster, sizeof(poster), "https://media.discordapp.net/stickers/%.31s.webp?size=160&passthrough=false", stk->id);
				snprintf(fallback, sizeof(fallback), "https://media.discordapp.net/stickers/%.31s.png?size=160", stk->id);
				MediaHandle ph = media_request_poster(poster, fallback, MEDIA_KIND_STICKER, 160, 0);
				MediaHandle use = ph;
				if (stk->format_type == 2) {
					push_vis_key(vis_keys, &n_vis_keys, stk->id);
					bool prom = allow_anim_promote ? media_promote_animated(fallback, MEDIA_KIND_STICKER, 160) : false;
					push_prom_url(prom_urls, &n_prom, fallback);
					if (media_get_animated_handle(fallback, &ah) && ah.tex_id) {
						use = ah;
						g_has_visible_anim = true;
					} else if (prom) {
						g_has_visible_anim = true;
					}
				}
				tex = use.tex_id;
			} else if (stk->format_type == 4) {
				char anim_url[256];
				snprintf(anim_url, sizeof(anim_url), "https://media.discordapp.net/stickers/%.31s.gif?size=160", stk->id);
				MediaHandle ph = media_request_poster("", anim_url, MEDIA_KIND_GIF, 160, 0);
				push_vis_key(vis_keys, &n_vis_keys, stk->id);
				bool prom = allow_anim_promote ? media_promote_animated(anim_url, MEDIA_KIND_GIF, 160) : false;
				push_prom_url(prom_urls, &n_prom, anim_url);
				MediaHandle use = ph;
				if (media_get_animated_handle(anim_url, &ah) && ah.tex_id) {
					use = ah;
					g_has_visible_anim = true;
				} else if (prom) {
					g_has_visible_anim = true;
				}
				tex = use.tex_id;
			} else if (stk->format_type == 3) {
				char anim_url[256];
				snprintf(anim_url, sizeof(anim_url), "https://cdn.discordapp.com/stickers/%.31s.json", stk->id);
				MediaHandle ph = media_request_poster("", anim_url, MEDIA_KIND_LOTTIE, 160, 0);
				push_vis_key(vis_keys, &n_vis_keys, stk->id);
				bool prom = allow_anim_promote ? media_promote_animated(anim_url, MEDIA_KIND_LOTTIE, 160) : false;
				push_prom_url(prom_urls, &n_prom, anim_url);
				MediaHandle use = ph;
				if (media_get_animated_handle(anim_url, &ah) && ah.tex_id) {
					use = ah;
					g_has_visible_anim = true;
				} else if (prom) {
					g_has_visible_anim = true;
				}
				tex = use.tex_id;
			}
			if (tex && n_mquads < MAX_MEDIA_QUADS) {
				struct media_quad_item *mq = &g_mquads[n_mquads++];
				mq->tex = tex;
				mq->u0 = uv[0]; mq->v0 = uv[1]; mq->u1 = uv[2]; mq->v1 = uv[3];
				mq->x = sx; mq->y = sy; mq->w = ZTD_STICKER_PX; mq->h = ZTD_STICKER_PX;
				mq->radius = 0.0;
				mq->pressed = pr;
				mq->p_bx = g->bx; mq->p_y = y0; mq->p_bw = g->bw; mq->p_bh = g->bh;
				mq->is_vid_overlay = false;
			}
		}

		for (int e_i = 0; e_i < m->n_embeds; e_i++) {
			const struct ztd_embed *e = &m->embeds[e_i];
			if (ui_embed_is_gifv(e) && e->video_url[0]) {
				push_vis_key(vis_keys, &n_vis_keys, e->video_url);
				push_prom_url(prom_urls, &n_prom, e->video_url);
			} else if (e->img_url[0] && is_gif_url(e->img_url)) {
				push_vis_key(vis_keys, &n_vis_keys, e->img_url);
				push_prom_url(prom_urls, &n_prom, e->img_url);
			}
		}

		for (int r_i = 0; m->reacts && r_i < g->n_reacts; r_i++) {
			const struct react_hit *rh = &g->reacts[r_i];
			if (rh->react_idx < 0 || rh->react_idx >= m->n_reacts) continue;
			const struct ztd_reaction *r = &m->reacts[rh->react_idx];
			double ry = y0 + rh->y;
			bool mine_r = (r->me || r->me_burst);
			uint32_t pill_bg = mine_r ? zmc.accent : other_pill;
			uint32_t pill_bdr = (r->count_burst > 0) ? 0xFFB82Eu : (mine_r ? 0xFFFFFFu : 0x595959u);
			double pill_bw = (mine_r || r->count_burst > 0) ? 1.5 : 1.0;
			gpu_batch_sdf_rect(rh->x, ry, rh->w, rh->h, 0.0, 0.0, pill_bg, 1.0f);
			gpu_batch_sdf_rect(rh->x, ry, rh->w, rh->h, 0.0, pill_bw, pill_bdr, 1.0f);
			if (r->id[0] && n_mquads < MAX_MEDIA_QUADS) {
				gpu_tex_t tex = resolve_emoji_tex(r->id, r->animated != 0,
					vis_keys, &n_vis_keys, prom_urls, &n_prom);
				if (tex) {
					struct media_quad_item *mq = &g_mquads[n_mquads++];
					mq->tex = tex;
					mq->u0 = 0.0f; mq->v0 = 0.0f; mq->u1 = 1.0f; mq->v1 = 1.0f;
					mq->x = rh->x + 5.0; mq->y = ry + 4.0; mq->w = 16.0; mq->h = 16.0;
					mq->radius = 0.0;
					mq->pressed = pr;
					mq->p_bx = g->bx; mq->p_y = y0; mq->p_bw = g->bw; mq->p_bh = g->bh;
					mq->is_vid_overlay = false;
				}
			}
		}

		if (m->n_embeds > 0 && g->embeds_h > 0.0) {
			bool emb_anim = false;
			ui_embed_render_all(m->embeds, m->n_embeds, g->embed_x, y0 + g->embeds_y,
				g->embed_w, g->mine, now_ms, &emb_anim);
			if (emb_anim) g_has_visible_anim = true;
		}

		if (m->n_invites > 0 && g->invites_h > 0.0) {
			ui_invite_cards_render(m->invite_codes, m->n_invites, g->invite_x, y0 + g->invites_y,
				g->invite_w, g->mine);
		}

		pop_tilt_if(pr);
	}

	for (int b = 0; b < n_vbars; b++) {
		const struct voice_bar_item *vb = &g_vbars[b];
		push_tilt_if(vb->pressed, vb->p_bx, vb->p_y, vb->p_bw, vb->p_bh);
		gpu_batch_rect(vb->x, vb->y, vb->w, vb->h, vb->rgb, vb->alpha);
		pop_tilt_if(vb->pressed);
	}

	gpu_tex_t av_tex[MAX_VIS_MSGS];
	float av_uv[MAX_VIS_MSGS][4];
	memset(av_tex, 0, sizeof(av_tex));
	for (int v = 0; v < n_vis; v++) {
		const struct vis_entry *ve = &g_vis[v];
		const struct ztd_msg_view *m = &snap->msgs[ve->idx];
		const struct msg_geom *g = &ve->g;
		if (g->is_system || g->mine) continue;
		av_tex[v] = media_avatar_tex("avatars", m->author_id, m->author_avatar, av_uv[v]);
		if (!av_tex[v] && n_fb_avs < MAX_FB_AVATARS) {
			struct fb_avatar_item *fb = &g_fb_avs[n_fb_avs++];
			fb->cx = g->av_x + AV_CHAT_SZ * 0.5;
			fb->cy = ve->raw_y0 + g->av_y + AV_CHAT_SZ * 0.5;
			fb->r = AV_CHAT_SZ * 0.5;
			fb->bg_rgb = hash_av_color(m->author_name);
			pick_initial(m->author_name, fb->initial);
			fb->pressed = ve->pressed;
			fb->p_bx = g->bx; fb->p_y = ve->raw_y0; fb->p_bw = g->bw; fb->p_bh = g->bh;
			push_tilt_if(fb->pressed, fb->p_bx, fb->p_y, fb->p_bw, fb->p_bh);
			gpu_batch_sdf_circle(fb->cx, fb->cy, fb->r, 0.0, fb->bg_rgb, 1.0f);
			pop_tilt_if(fb->pressed);
		}
	}

	for (int v = 0; v < n_vis; v++) {
		const struct vis_entry *ve = &g_vis[v];
		const struct msg_geom *g = &ve->g;
		if (g->is_system || g->mine || !av_tex[v]) continue;
		push_tilt_if(ve->pressed, g->bx, ve->raw_y0, g->bw, g->bh);
		gpu_batch_avatar_quad(av_tex[v], av_uv[v][0], av_uv[v][1], av_uv[v][2], av_uv[v][3],
			g->av_x, ve->raw_y0 + g->av_y, AV_CHAT_SZ, false, 1.0f);
		pop_tilt_if(ve->pressed);
	}

	for (int v = 0; v < n_vis; v++) {
		const struct vis_entry *ve = &g_vis[v];
		const struct ztd_msg_view *m = &snap->msgs[ve->idx];
		const struct msg_geom *g = &ve->g;
		double y0 = ve->raw_y0;
		bool pr = ve->pressed;
		if (g->is_system) continue;
		uint32_t meta_rgb = g->mine ? 0xFFFFFFu : other_meta;
		float meta_alpha = g->mine ? 0.86f : 1.0f;
		uint32_t reply_rgb = g->mine ? 0xFFFFFFu : other_reply;
		float reply_alpha = g->mine ? 0.74f : 1.0f;
		uint32_t body_rgb = g->mine ? 0xFFFFFFu : fg_rgb;
		bool show_body = (m->content[0] && !m->hide_raw_content);
		const char *display_text = (m->body_spans && m->body_spans->display_text) ? m->body_spans->display_text : m->content;

		push_tilt_if(pr, g->bx, y0, g->bw, g->bh);
		if (m->meta_run) {
			gpu_text_draw_run_pass(m->meta_run, g->bx + BUBBLE_PAD_X, y0 + g->meta_y, meta_rgb, meta_alpha, 0);
		} else {
			char meta[140];
			snprintf(meta, sizeof(meta), "%s  %s%s", m->author_name, m->hhmm, m->edited_at[0] ? " (edited)" : "");
			gpu_text_draw_str(meta, ZTD_FONT_SEMIBOLD, 11.5, g->bx + BUBBLE_PAD_X, y0 + g->meta_y,
				g->bw - BUBBLE_PAD_X * 2.0, true, meta_rgb, meta_alpha);
		}
		if (m->is_forwarded) {
			char flbl[80];
			format_forward_label(m, flbl, sizeof(flbl));
			gpu_text_draw_str(flbl, ZTD_FONT_SEMIBOLD, 10.5, g->bx + BUBBLE_PAD_X, y0 + g->fwd_y,
				g->bw - BUBBLE_PAD_X * 2.0, true, g->mine ? 0xFFFFFFu : other_meta, g->mine ? 0.88f : 0.90f);
		}
		if (m->reply_preview[0]) {
			if (m->reply_run) {
				gpu_text_draw_run_pass(m->reply_run, g->bx + BUBBLE_PAD_X, y0 + g->reply_y, reply_rgb, reply_alpha, 0);
			} else {
				char rp[280];
				snprintf(rp, sizeof(rp), "↳ %s: %s", m->reply_author[0] ? m->reply_author : "reply", m->reply_preview);
				gpu_text_draw_str(rp, ZTD_FONT_REGULAR, 11.0, g->bx + BUBBLE_PAD_X, y0 + g->reply_y,
					g->bw - BUBBLE_PAD_X * 2.0, true, reply_rgb, reply_alpha);
			}
		}
		if (show_body) {
			if (!m->has_custom_emoji && m->body_run) {
				if (m->body_spans && m->body_spans->blocks && m->body_spans->n_blocks > 0) {
					double bx_txt = g->bx + BUBBLE_PAD_X;
					double by_txt = y0 + g->content_y;
					for (int bi = 0; bi < m->body_spans->n_blocks; bi++) {
						const struct md_block *blk = &m->body_spans->blocks[bi];
						if (blk->kind == MD_BLK_QUOTE) {
							gpu_batch_rect(bx_txt - 6.0, by_txt, 3.0, fmax(14.0, (double)m->body_run->line_h_pt),
								g->mine ? 0xFFFFFFu : 0x7A828Eu, g->mine ? 0.55f : 0.75f);
						} else if (blk->kind == MD_BLK_CODE && blk->lang[0]) {
							gpu_text_draw_str(blk->lang, ZTD_FONT_MONO, 9.5, bx_txt, by_txt - 11.0,
								g->bw - BUBBLE_PAD_X * 2.0, true, g->mine ? 0xEAEAEAu : other_meta, 0.85f);
						}
					}
				}
				gpu_text_draw_spanned_ex(m->body_run, m->body_spans,
					g->bx + BUBBLE_PAD_X, y0 + g->content_y, body_rgb, zmc.accent, g->mine,
					spoiler_mask_for_msg(m->id), 1.0f);
			} else if (m->has_custom_emoji && m->body_spans && m->body_spans->n_custom_emojis > 0) {
				collect_spanned_emoji_content(m->body_spans, display_text, m->is_jumbo_emoji,
					g->bx + BUBBLE_PAD_X, y0 + g->content_y, g->bw - BUBBLE_PAD_X * 2.0,
					body_rgb, pr, g->bx, y0, g->bw, g->bh, &n_itexts, &n_mquads,
					vis_keys, &n_vis_keys, prom_urls, &n_prom);
			} else if (m->has_custom_emoji) {
				collect_custom_emoji_content(display_text, g->bx + BUBBLE_PAD_X, y0 + g->content_y, g->bw - BUBBLE_PAD_X * 2.0,
					body_rgb, pr, g->bx, y0, g->bw, g->bh, now_ms, &n_itexts, &n_mquads,
					vis_keys, &n_vis_keys, prom_urls, &n_prom);
			} else {
				gpu_text_draw_str_wrapped(display_text, ZTD_FONT_REGULAR, 14.5, g->bx + BUBBLE_PAD_X,
					y0 + g->content_y, g->bw - BUBBLE_PAD_X * 2.0, body_rgb, 1.0f);
			}
		}
		for (int r_i = 0; m->reacts && r_i < g->n_reacts; r_i++) {
			const struct react_hit *rh = &g->reacts[r_i];
			if (rh->react_idx < 0 || rh->react_idx >= m->n_reacts) continue;
			const struct ztd_reaction *r = &m->reacts[rh->react_idx];
			char plbl[80];
			snprintf(plbl, sizeof(plbl), "%d", r->count);
			if (r->count_burst > 0) {
				char btmp[24];
				snprintf(btmp, sizeof(btmp), " ★%d", r->count_burst);
				size_t cur = strlen(plbl);
				if (cur + 1 < sizeof(plbl)) strncat(plbl, btmp, sizeof(plbl) - cur - 1);
			}
			bool mine_r = (r->me || r->me_burst);
			gpu_text_draw_str(plbl, ZTD_FONT_SEMIBOLD, 11.5, rh->x + 24.0, y0 + rh->y + 4.0,
				fmax(10.0, rh->w - 28.0), false, mine_r ? 0xFFFFFFu : fg_rgb, 1.0f);
		}
		pop_tilt_if(pr);
	}

	for (int i = 0; i < n_itexts; i++) {
		const struct inline_text_item *it = &g_itexts[i];
		push_tilt_if(it->pressed, it->p_bx, it->p_y, it->p_bw, it->p_bh);
		gpu_text_draw_str(it->text, ZTD_FONT_REGULAR, 14.5, it->x, it->y, 0.0, false, it->rgb, 1.0f);
		pop_tilt_if(it->pressed);
	}

	for (int i = 0; i < n_tovs; i++) {
		const struct text_overlay_item *t = &g_tovs[i];
		push_tilt_if(t->pressed, t->p_bx, t->p_y, t->p_bw, t->p_bh);
		if (t->centred) {
			gpu_text_draw_str_centred(t->text, t->font_id, t->size_pt, t->x, t->y, t->rgb, t->alpha);
		} else {
			gpu_text_draw_str(t->text, t->font_id, t->size_pt, t->x, t->y, t->max_w, true, t->rgb, t->alpha);
		}
		pop_tilt_if(t->pressed);
	}

	for (int f = 0; f < n_fb_avs; f++) {
		const struct fb_avatar_item *fb = &g_fb_avs[f];
		push_tilt_if(fb->pressed, fb->p_bx, fb->p_y, fb->p_bw, fb->p_bh);
		gpu_text_draw_str_centred(fb->initial, ZTD_FONT_SEMIBOLD, 14.0, fb->cx, fb->cy - 8.5, 0xFFFFFFu, 1.0f);
		pop_tilt_if(fb->pressed);
	}

	for (int v = 0; v < n_vis; v++) {
		const struct vis_entry *ve = &g_vis[v];
		const struct ztd_msg_view *m = &snap->msgs[ve->idx];
		const struct msg_geom *g = &ve->g;
		double y0 = ve->raw_y0;
		bool pr = ve->pressed;

		if (g->is_system) continue;
		push_tilt_if(pr, g->bx, y0, g->bw, g->bh);
		if (m->meta_run && m->meta_run->has_color) {
			gpu_text_draw_run_pass(m->meta_run, g->bx + BUBBLE_PAD_X, y0 + g->meta_y, 0xFFFFFFu, 1.0f, 1);
		}
		if (m->reply_preview[0] && m->reply_run && m->reply_run->has_color) {
			gpu_text_draw_run_pass(m->reply_run, g->bx + BUBBLE_PAD_X, y0 + g->reply_y, 0xFFFFFFu, 1.0f, 1);
		}
		for (int r_i = 0; m->reacts && r_i < g->n_reacts; r_i++) {
			const struct react_hit *rh = &g->reacts[r_i];
			if (rh->react_idx < 0 || rh->react_idx >= m->n_reacts) continue;
			const struct ztd_reaction *r = &m->reacts[rh->react_idx];
			if (!r->id[0] && r->name[0]) {
				gpu_text_draw_emoji(r->name, rh->x + 12.0, y0 + rh->y + 12.0, 15.0, 1.0f);
			}
		}
		pop_tilt_if(pr);
	}

	for (int q = 0; q < n_mquads; q++) {
		const struct media_quad_item *mq = &g_mquads[q];
		push_tilt_if(mq->pressed, mq->p_bx, mq->p_y, mq->p_bw, mq->p_bh);
		if (mq->radius > 0.0) {
			gpu_batch_quad_rounded(mq->tex, mq->u0, mq->v0, mq->u1, mq->v1, mq->x, mq->y, mq->w, mq->h, mq->radius, 1.0f);
		} else {
			gpu_batch_quad(mq->tex, mq->u0, mq->v0, mq->u1, mq->v1, mq->x, mq->y, mq->w, mq->h, 1.0f);
		}
		if (mq->is_vid_overlay) {
			double cx = mq->x + mq->w * 0.5;
			double cy = mq->y + mq->h * 0.5;
			gpu_batch_sdf_circle(cx, cy, 22.0, 0.0, 0x000000u, 0.58f);
			wp81_icon_draw(ICON_PLAY, cx, cy, 24.0, wp81_rgba(0xFFFFFFu, 0.98f));
		}
		pop_tilt_if(mq->pressed);
	}

	if (snap->history_loading) {
		double phase_s = (double)(now_ms % 1800ULL) / 1800.0;
		for (int d = 0; d < 5; d++) {
			double t = phase_s - (double)d * 0.09;
			if (t < 0.0) t = 0.0;
			if (t > 1.0) t = 1.0;
			double eased = (t < 0.5) ? (2.0 * t * t) : (1.0 - 2.0 * (1.0 - t) * (1.0 - t));
			double dx = (double)zmc.width * (0.10 + 0.80 * eased);
			float alpha = (float)(t > 0.0 && t < 1.0 ? 0.92 : 0.20);
			gpu_batch_sdf_circle(dx, clip_top + 6.0, 2.5, 0.0, zmc.accent, alpha);
		}
	}

	if (slow_drag_snap) gpu_text_set_snap_baseline_y(false);
	if (squish_on) gpu_batch_pop_transform();
	gpu_batch_scissor_pop();
	if (do_tx) gpu_batch_pop_transform();

	media_set_visible_anim_keys(vis_keys, n_vis_keys);
	media_demote_all_except(prom_urls, n_prom);
	async_snap_release_chat(snap);
}

void ui_chat_render_embedded(double x_off, double top_y, double bottom_y) {
	render_messages_region(x_off, top_y, bottom_y);
	if (fabs(x_off) < 1.0) {
		render_context_menu(zmc_bg_color(), zmc_fg_color());
	}
}

void ui_chat_render(void) {
	double usable_h = ztd_usable_h();
	double eff_bot = chat_effective_bottom(usable_h);
	double ch = composer_overlay_h();
	double clip_top = ZTD_CHAT_HDR_H;
	double clip_bot = eff_bot - ch;
	uint32_t bg_rgb = zmc_bg_color();
	uint32_t fg_rgb = zmc_fg_color();

	render_messages_region(0.0, clip_top, clip_bot);
	render_chat_header(bg_rgb, fg_rgb);
	ui_chat_render_composer_bar(usable_h);
	render_context_menu(bg_rgb, fg_rgb);
}

static void finish_voice_and_send(void) {
	audio_msg_rec_stop_async(on_voice_encoded);
	ztd_frame_sync();
}

static void submit_composer(void) {
	if (!g_app.active_channel_id[0]) return;
	double rec_sec = 0.0;
	if (audio_msg_rec_is_active(&rec_sec)) {
		finish_voice_and_send();
		return;
	}
	ui_chat_flush_preedit();

	pthread_mutex_lock(&g_up_lock);
	int n_up = g_n_uploads;
	bool busy = g_uploading;
	pthread_mutex_unlock(&g_up_lock);
	if (busy) return;

	if (n_up > 0) {
		char rewritten[ZTD_MAX_COMPOSER];
		const char *send_text = g_composer;
		if (fake_nitro_is_active(&g_app) && g_app.fake_nitro.fake_emojis && g_composer[0]) {
			fake_nitro_rewrite_message(&g_app,
				snowflake_to_u64(g_app.active_channel_id),
				snowflake_to_u64(g_app.active_guild_id),
				g_composer, rewritten, sizeof(rewritten));
			send_text = rewritten;
		}
		struct upload_job *j = calloc(1, sizeof(*j));
		if (!j) return;
		snprintf(j->ch, sizeof(j->ch), "%s", g_app.active_channel_id);
		snprintf(j->reply, sizeof(j->reply), "%s", g_reply_id);
		snprintf(j->content, sizeof(j->content), "%s", send_text);
		pthread_mutex_lock(&g_up_lock);
		j->n_atts = g_n_uploads;
		for (int i = 0; i < g_n_uploads; i++) j->atts[i] = g_uploads[i];
		g_uploading = true;
		snprintf(g_upload_status, sizeof(g_upload_status), "Uploading...");
		pthread_mutex_unlock(&g_up_lock);
		g_composer[0] = g_preedit[0] = g_reply_id[0] = g_reply_author[0] = '\0';
		g_preedit_cur_begin = g_preedit_cur_end = 0;
		g_app.force_scroll_end = true;
		pthread_t th;
		if (pthread_create(&th, NULL, upload_thread, j) == 0) pthread_detach(th);
		else free(j);
		async_snap_publish_immediate(g_app.active_channel_id);
		ztd_frame_sync();
		return;
	}

	if (!str_has_non_ws(g_composer)) return;

	char rewritten[ZTD_MAX_COMPOSER];
	const char *send_text = g_composer;
	if (fake_nitro_is_active(&g_app) && g_app.fake_nitro.fake_emojis) {
		fake_nitro_rewrite_message(&g_app,
			snowflake_to_u64(g_app.active_channel_id),
			snowflake_to_u64(g_app.active_guild_id),
			g_composer, rewritten, sizeof(rewritten));
		send_text = rewritten;
	}

	if (g_edit_id[0]) {
		rest_edit_async(g_app.active_channel_id, g_edit_id, send_text);
		g_edit_id[0] = '\0';
	} else {
		rest_send_async(g_app.active_channel_id, send_text, g_reply_id);
		g_reply_id[0] = g_reply_author[0] = '\0';
	}
	g_composer[0] = g_preedit[0] = '\0';
	g_preedit_cur_begin = g_preedit_cur_end = 0;
	g_app.force_scroll_end = true;
	async_snap_publish_immediate(g_app.active_channel_id);
	ztd_frame_sync();
}

static bool handle_chat_tap(double x, double y, double top_y) {
	double chat_y = y - top_y + g_scroll;
	struct ztd_config cfg = config_snapshot();
	struct ztd_chat_snap *snap = async_snap_acquire_chat();
	if (snap && strcmp(snap->channel_id, g_app.active_channel_id) == 0) {
		int i = row_at_y(chat_y);
		if (i >= 0 && i < snap->count) {
			double ry0 = g_row_y[i];
			const struct ztd_msg_view *m = &snap->msgs[i];
			struct msg_geom g;
			compute_msg_geom(m, cfg.user_id, &g);

			if (!g.is_system && !g.mine && x >= g.av_x && x <= g.av_x + AV_CHAT_SZ &&
			    chat_y >= ry0 + g.av_y && chat_y <= ry0 + g.av_y + AV_CHAT_SZ && m->author_id[0]) {
				char uid[32];
				snprintf(uid, sizeof(uid), "%s", m->author_id);
				async_snap_release_chat(snap);
				zmc_haptic("tap");
				ui_profile_card_open(uid, g_app.active_channel_is_dm ? "" : g_app.active_guild_id);
				return true;
			}

			if (m->body_spans && m->body_spans->rects && m->body_spans->n_rects > 0 && !m->hide_raw_content) {
				for (int ri = 0; ri < m->body_spans->n_rects; ri++) {
					const struct text_span_rect *rc = &m->body_spans->rects[ri];
					if (rc->kind != SPAN_SPOILER && rc->kind != SPAN_URL && rc->kind != SPAN_MASKED_URL) continue;
					double rx0 = g.bx + BUBBLE_PAD_X + (double)rc->x;
					double ry_s = ry0 + g.content_y + (double)rc->y;
					if (x >= rx0 && x <= rx0 + (double)rc->w &&
					    chat_y >= ry_s && chat_y <= ry_s + (double)rc->h) {
						if ((int)rc->span_idx < m->body_spans->n_spans) {
							if (rc->kind == SPAN_SPOILER) {
								uint8_t sidx = m->body_spans->spans[rc->span_idx].spoiler_idx;
								char mid[32];
								snprintf(mid, sizeof(mid), "%s", m->id);
								async_snap_release_chat(snap);
								spoiler_toggle_msg(mid, sidx);
								zmc_haptic("tap");
								ztd_frame_sync();
								return true;
							}
							char url[256];
							snprintf(url, sizeof(url), "%s", m->body_spans->spans[rc->span_idx].target);
							async_snap_release_chat(snap);
							zmc_haptic("tap");
							open_url_safe(url);
							return true;
						}
					}
				}
			}

			for (int v = 0; v < g.n_voices; v++) {
				double vy = ry0 + g.voices[v].y;
				if (x >= g.voices[v].x && x <= g.voices[v].x + g.voices[v].w &&
				    chat_y >= vy && chat_y <= vy + g.voices[v].h) {
					double wx = g.voices[v].x + 46.0;
					double ww = g.voices[v].w - 94.0;
					if (ww > 24.0 && x >= wx && x <= wx + ww) {
						double p = 0.0, d = 0.0;
						if (audio_msg_is_playing(g.voices[v].msg_id, &p, &d)) {
							double frac = fmax(0.0, fmin(1.0, (x - wx) / ww));
							audio_msg_seek(g.voices[v].msg_id, frac);
							async_snap_release_chat(snap);
							ztd_frame_sync();
							return true;
						}
					}
					bool playing = audio_msg_toggle_play(g.voices[v].url, g.voices[v].msg_id);
					if (playing) {
						snprintf(g_playing_voice_id, sizeof(g_playing_voice_id), "%s", g.voices[v].msg_id);
						g_voice_pulse_bar = -1;
					} else {
						g_playing_voice_id[0] = '\0';
						g_voice_pulse_bar = -1;
					}
					async_snap_release_chat(snap);
					ztd_frame_sync();
					return true;
				}
			}

			for (int a = 0; a < g.n_atts; a++) {
				double ay = ry0 + g.atts[a].y;
				if (x >= g.atts[a].x && x <= g.atts[a].x + g.atts[a].w &&
				    chat_y >= ay && chat_y <= ay + g.atts[a].h) {
					struct att_hit ah = g.atts[a];
					if (!m->atts || ah.att_idx < 0 || ah.att_idx >= m->n_atts) {
						async_snap_release_chat(snap);
						return true;
					}
					struct ztd_attachment att = m->atts[ah.att_idx];
					if (ah.is_video) {
						async_snap_release_chat(snap);
						ui_media_open_video(att.url, att.filename, att.duration_secs);
					} else if (ah.is_image) {
						open_message_gallery(m, ah.att_idx, -1);
						async_snap_release_chat(snap);
					} else {
						async_snap_release_chat(snap);
						media_save_to_downloads_async(att.url, att.filename, on_download_done);
					}
					return true;
				}
			}

			if (m->n_embeds > 0 && g.embeds_h > 0.0) {
				char eurl[512] = "";
				int media_idx = -1;
				bool is_vid = false;
				if (ui_embed_hit_test(m->embeds, m->n_embeds, g.embed_x, ry0 + g.embeds_y,
				                      g.embed_w, x, chat_y, eurl, sizeof(eurl), &media_idx, &is_vid)) {
					if (media_idx >= 0 && media_idx < m->n_embeds) {
						const struct ztd_embed *e = &m->embeds[media_idx];
						if (is_vid && !ui_embed_is_gifv(e)) {
							char vurl[512], vname[160];
							snprintf(vurl, sizeof(vurl), "%s", e->video_url[0] ? e->video_url : eurl);
							snprintf(vname, sizeof(vname), "%.159s", e->title[0] ? e->title : "video.mp4");
							async_snap_release_chat(snap);
							ui_media_open_video(vurl, vname, 0.0);
						} else {
							open_message_gallery(m, -1, media_idx);
							async_snap_release_chat(snap);
						}
						return true;
					}
					if (eurl[0]) {
						async_snap_release_chat(snap);
						zmc_haptic("tap");
						open_url_safe(eurl);
						return true;
					}
				}
			}

			if (m->n_invites > 0 && g.invites_h > 0.0) {
				char inv_code[32] = "";
				bool btn_hit = false;
				if (ui_invite_cards_hit_test(m->invite_codes, m->n_invites, g.invite_x, ry0 + g.invites_y,
				                             g.invite_w, x, chat_y, inv_code, sizeof(inv_code), &btn_hit)) {
					async_snap_release_chat(snap);
					if (btn_hit && inv_code[0]) {
						struct invite_card_data d;
						memset(&d, 0, sizeof(d));
						bool cached = rest_get_invite_cached(inv_code, &d);
						zmc_haptic("tap");
						if (cached && d.state == INVITE_JOINED && d.guild_id[0]) {
							ui_pivot_open_server_pane(d.guild_id, d.guild_name);
						} else if (cached && d.state == INVITE_CAPTCHA_REQUIRED) {
							char iurl[96];
							snprintf(iurl, sizeof(iurl), "https://discord.gg/%s", inv_code);
							open_url_safe(iurl);
						} else if (cached && d.state == INVITE_VALID) {
							rest_accept_invite_async(inv_code);
						} else if (!cached) {
							rest_fetch_invite_async(inv_code);
						}
					}
					ztd_frame_sync();
					return true;
				}
			}

			for (int r = 0; r < g.n_reacts; r++) {
				double ry = ry0 + g.reacts[r].y;
				if (x >= g.reacts[r].x && x <= g.reacts[r].x + g.reacts[r].w &&
				    chat_y >= ry && chat_y <= ry + g.reacts[r].h) {
					struct react_hit rh = g.reacts[r];
					if (!m->reacts || rh.react_idx < 0 || rh.react_idx >= m->n_reacts) {
						async_snap_release_chat(snap);
						return true;
					}
					struct ztd_reaction rr = m->reacts[rh.react_idx];
					char mid[32];
					snprintf(mid, sizeof(mid), "%s", m->id);
					char rkey[64];
					snprintf(rkey, sizeof(rkey), "%s:%s", rr.id[0] ? rr.id : rr.name, rr.animated ? "a" : "s");
					async_snap_release_chat(snap);
					if (react_cooldown_check_and_lock(mid, rkey, platform_now_ms())) {
						rest_reaction_async(g_app.active_channel_id, mid,
							rr.name, rr.id, rr.animated, false, !rr.me);
						zmc_haptic("tap");
					}
					return true;
				}
			}
		}
	}
	if (snap) async_snap_release_chat(snap);
	if (g_composer_focused) {
		set_composer_focused(false);
		ztd_set_keyboard(false, 0);
		ztd_frame_sync();
		return true;
	}
	return false;
}

static int chat_hit_menu_item(double x, double y) {
	for (int i = 0; i < g_menu_n_items; i++) {
		double ix = 0.0, iy = 0.0, iw = 0.0, ih = 0.0;
		if (ctx_menu_item_rect(i, &ix, &iy, &iw, &ih)) {
			if (x >= ix && x <= ix + iw && y >= iy && y <= iy + ih) return i;
		}
	}
	return -1;
}

static void handle_menu_pick(int idx) {
	if (idx < 0 || idx >= g_menu_n_items) { g_menu_open = false; return; }
	enum chat_menu_act act = g_menu_items[idx].act;
	bool pinned = g_menu_pinned;
	char ch_id[32], gid[32], mid[32], author_id[32], author[96], content[ZTD_MAX_MSG_TEXT], id_copy[32];
	snprintf(ch_id, sizeof(ch_id), "%s", g_menu_ch_id[0] ? g_menu_ch_id : g_app.active_channel_id);
	snprintf(gid, sizeof(gid), "%s", g_menu_guild_id);
	snprintf(mid, sizeof(mid), "%s", g_menu_msg_id);
	snprintf(author_id, sizeof(author_id), "%s", g_menu_author_id);
	snprintf(author, sizeof(author), "%s", g_menu_author);
	snprintf(content, sizeof(content), "%s", g_menu_content);
	snprintf(id_copy, sizeof(id_copy), "%s", mid);
	g_menu_open = false;
	g_menu_pressed_idx = -1;
	g_menu_down_outside = false;

	if (act == CMENU_REPLY) {
		snprintf(g_reply_id, sizeof(g_reply_id), "%s", mid);
		snprintf(g_reply_author, sizeof(g_reply_author), "%s", author);
		g_edit_id[0] = '\0';
		ui_picker_close();
		set_composer_focused(true);
		ztd_set_keyboard(true, (int)chat_effective_bottom(0.0));
	} else if (act == CMENU_REACT) {
		ui_picker_open_react(ch_id, mid);
	} else if (act == CMENU_EDIT) {
		snprintf(g_edit_id, sizeof(g_edit_id), "%s", mid);
		snprintf(g_composer, sizeof(g_composer), "%.1023s", content);
		g_preedit[0] = '\0';
		g_reply_id[0] = g_reply_author[0] = '\0';
		ui_picker_close();
		set_composer_focused(true);
		ztd_set_keyboard(true, (int)chat_effective_bottom(0.0));
	} else if (act == CMENU_DELETE) {
		rest_delete_async(ch_id, mid);
	} else if (act == CMENU_COPY) {
		platform_copy_text(content);
		ui_chat_set_toast("Copied");
	} else if (act == CMENU_PIN) {
		rest_pin_message_async(ch_id, mid, !pinned);
		ui_chat_set_toast(pinned ? "Unpinned" : "Pinned");
	} else if (act == CMENU_PROFILE) {
		if (author_id[0]) {
			ui_profile_card_open(author_id, gid);
		}
	} else if (act == CMENU_COPY_ID) {
		if (id_copy[0]) {
			platform_copy_text(id_copy);
			ui_chat_set_toast("copied ID");
		}
	}
	ztd_frame_sync();
}

static bool handle_menu_touch(int phase, int id, double x, double y) {
	if (touch_guard_is_consumed(&g_chat_guard, id)) {
		if (phase == 2 || phase == 3) touch_guard_handle_up_or_cancel(&g_chat_guard, id);
		return true;
	}
	if (phase == 0) {
		int hit = chat_hit_menu_item(x, y);
		g_menu_pressed_idx = hit;
		g_menu_down_outside = (hit < 0);
		g_menu_down_x = x;
		g_menu_down_y = y;
		ztd_frame_sync();
		return true;
	}
	if (phase == 1) {
		if (g_menu_pressed_idx >= 0 && chat_hit_menu_item(x, y) != g_menu_pressed_idx) {
			g_menu_pressed_idx = -1;
			ztd_frame_sync();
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

	int hit = chat_hit_menu_item(ux, uy);
	double dist = hypot(ux - g_menu_down_x, uy - g_menu_down_y);
	if (pressed >= 0 && hit == pressed && dist <= (double)INPUT_SLOP_DP + 16.0) {
		zmc_haptic("tap");
		handle_menu_pick(pressed);
		return true;
	}
	if (down_out && hit < 0) {
		g_menu_open = false;
	}
	ztd_frame_sync();
	return true;
}

bool ui_chat_touch_composer_bar(int phase, int id, double x, double y, uint32_t time, double usable_h) {
	(void)time;
	drain_deleted_banners();
	if (g_dock_anim && bottom_dock_touch_locked(g_dock_anim)) return true;
	if (g_banner_close_down && id == g_banner_close_id) {
		if (phase == 1) return true;
		bool is_up = g_banner_close_is_upload;
		g_banner_close_down = false;
		g_banner_close_id = -1;
		g_banner_close_is_upload = false;
		if (phase == 2) {
			float lx = 0.0f, ly = 0.0f;
			double ux = x, uy = y;
			if (input_resampler_last_pos(ztd_global_resampler(), id, &lx, &ly)) {
				ux = (double)lx;
				uy = (double)ly;
			}
			double bx = 0.0, by = 0.0, bw = 0.0, bh = 0.0;
			bool in_close = false;
			if (!is_up && ui_chat_banner_close_rect(usable_h, &bx, &by, &bw, &bh)) {
				in_close = (ux >= bx - 8.0 && ux <= bx + bw + 8.0 && uy >= by - 8.0 && uy <= by + bh + 8.0);
			} else if (is_up) {
				in_close = (ux >= zmc.width - 60.0);
			}
			if (in_close) {
				zmc_haptic("tap");
				if (is_up) {
					pthread_mutex_lock(&g_up_lock);
					if (!g_uploading && g_n_uploads > 0) g_n_uploads = 0;
					pthread_mutex_unlock(&g_up_lock);
				} else {
					ui_chat_clear_banners();
				}
				ztd_frame_sync();
			}
		}
		return true;
	}
	if (g_voice_touch_active && id == g_voice_touch_id) {
		if (phase == 1) return true;
		g_voice_touch_active = false;
		uint64_t held_ms = (platform_now_us() - g_voice_down_us) / 1000ULL;
		if (phase == 3) {
			audio_msg_rec_cancel();
			ui_chat_set_toast("Recording cancelled");
			ztd_frame_sync();
		} else if (held_ms >= 280) {
			finish_voice_and_send();
		}
		return true;
	}
	if (phase != 0) return false;

	double eff_bot = chat_effective_bottom(usable_h);
	double ch = composer_overlay_h();
	double y0 = eff_bot - ch;
	double bx = 0.0, by = 0.0, bw = 0.0, bh = 0.0;
	if (ui_chat_banner_close_rect(usable_h, &bx, &by, &bw, &bh) &&
	    x >= bx && x <= bx + bw && y >= by && y <= by + bh) {
		g_banner_close_down = true;
		g_banner_close_id = id;
		g_banner_close_is_upload = false;
		return true;
	}
	if (y < y0 || y > eff_bot) return false;

	double row_top = eff_bot - ZTD_COMPOSER_H;
	if (y < row_top) {
		bool has_mode = (g_edit_id[0] != '\0' || g_reply_id[0] != '\0');
		if (x >= zmc.width - 52.0) {
			g_banner_close_down = true;
			g_banner_close_id = id;
			g_banner_close_is_upload = !has_mode || (y < row_top - 28.0);
		}
		return true;
	}
	struct comp_layout cl = comp_rects(row_top);
	if (x >= cl.plus_x - 4.0 && x <= cl.plus_x + cl.plus_w + 3.0) {
		zmc_haptic("tap");
		ui_picker_close();
		ui_file_picker_open();
		return true;
	}
	if (x >= cl.send_x - 3.0 && x <= cl.send_x + cl.send_w + 6.0) {
		double rec_sec = 0.0;
		pthread_mutex_lock(&g_up_lock);
		int n_up = g_n_uploads;
		pthread_mutex_unlock(&g_up_lock);
		if (audio_msg_rec_is_active(&rec_sec) || composer_has_non_ws() || n_up > 0) {
			zmc_haptic("tap");
			submit_composer();
			return true;
		}
		zmc_haptic("tap");
		if (audio_msg_rec_start()) {
			g_voice_touch_active = true;
			g_voice_touch_id = id;
			g_voice_down_us = platform_now_us();
		} else {
			ui_chat_set_toast("Mic unavailable");
		}
		ztd_frame_sync();
		return true;
	}
	double rec_sec = 0.0;
	if (audio_msg_rec_is_active(&rec_sec)) {
		if (x >= cl.box_x && x <= cl.emo_x + cl.emo_w + 4.0) {
			zmc_haptic("tap");
			audio_msg_rec_cancel();
			ui_chat_set_toast("Recording cancelled");
			ztd_frame_sync();
		}
		return true;
	}
	if (x >= cl.emo_x - 3.0 && x <= cl.emo_x + cl.emo_w + 3.0) {
		zmc_haptic("tap");
		if (ui_picker_is_open()) {
			ui_picker_close();
		} else {
			if (g_composer_focused) {
				set_composer_focused(false);
				ztd_set_keyboard(false, 0);
			}
			ui_picker_open_composer();
		}
		ztd_frame_sync();
		return true;
	}
	zmc_haptic("tap");
	ui_picker_close();
	set_composer_focused(true);
	ztd_set_keyboard(true, (int)eff_bot);
	ztd_frame_sync();
	return true;
}

bool ui_chat_touch_embedded(int phase, int id, double x, double y, uint32_t time, double top_y, double bottom_y) {
	if (g_menu_open) return handle_menu_touch(phase, id, x, y);
	if (touch_guard_is_consumed(&g_chat_guard, id)) {
		if (phase == 2 || phase == 3) touch_guard_handle_up_or_cancel(&g_chat_guard, id);
		return true;
	}

	if (phase == 0) {
		if (y < top_y || y > bottom_y) return false;
		touch_guard_down(&g_chat_guard, id);
		uint64_t now_us = platform_now_us();
		g_last_top_y = top_y;
		g_last_bot_y = bottom_y;
		g_flinging = false;
		g_dragging = true;
		media_set_touch_active(true);
		g_drag_id = id;
		g_down_x = x; g_down_y = y; g_last_y = y;
		g_down_scroll = g_scroll;
		g_last_t = time;
		g_last_move_us = now_us;
		g_down_us = now_us;
		g_vel_y = 0.0;
		g_last_drag_dy = 0.0;
		g_chat_last_drag_ns = input_mono_ns();
		g_chat_squish = 0.0;
		g_chat_squish_vel = 0.0;
		g_moved = false;
		g_hold_fired = false;

		double chat_y = y - top_y + g_scroll;
		struct ztd_config cfg = config_snapshot();
		struct ztd_chat_snap *snap = async_snap_acquire_chat();
		int hi = row_at_y(chat_y);
		if (hi >= 0) {
			double bx = ZMC_MARGIN;
			double bw = zmc.width - 2.0 * ZMC_MARGIN;
			if (snap && strcmp(snap->channel_id, g_app.active_channel_id) == 0 && hi < snap->count) {
				struct msg_geom g;
				compute_msg_geom(&snap->msgs[hi], cfg.user_id, &g);
				bx = g.bx;
				bw = g.bw;
			}
			g_press_msg = hi;
			g_press_fx = fmax(0.0, fmin(1.0, (x - bx) / fmax(1.0, bw)));
			g_press_fy = fmax(0.0, fmin(1.0, (chat_y - g_row_y[hi]) / fmax(1.0, g_row_h[hi])));
			g_press_from = g_press_val;
			g_press_to = 1.0;
			g_press_start_us = now_us;
		}
		if (snap) async_snap_release_chat(snap);
		ztd_frame_sync();
		return true;
	}

	if (!g_dragging || id != g_drag_id) return false;
	if (phase == 1) {
		uint64_t now_us = platform_now_us();
		int64_t now_ns = input_mono_ns();
		if (fabs(y - g_down_y) > (double)INPUT_SLOP_DP || fabs(x - g_down_x) > (double)INPUT_SLOP_DP) {
			g_moved = true;
			wp81_tilt_release_all(now_us);
			if (g_press_msg >= 0) {
				g_press_from = g_press_val;
				g_press_to = 0.0;
				g_press_start_us = now_us;
			}
		}
		if (g_moved) {
			double prev_scroll = g_scroll;
			g_scroll += (g_last_y - y);
			double ms = max_chat_scroll_for(top_y, bottom_y);
			if (g_scroll < 0.0) { g_chat_squish = fmin(1.0, -g_scroll / 180.0); g_scroll = 0.0; }
			else if (g_scroll > ms) { g_chat_squish = fmax(-1.0, -(g_scroll - ms) / 180.0); g_scroll = ms; }
			else { g_chat_squish = 0.0; }
			g_last_drag_dy = g_scroll - prev_scroll;
			double frame_dt_ms = (g_chat_last_drag_ns > 0)
				? (double)(now_ns - g_chat_last_drag_ns) / 1e6
				: 16.67;
			input_drag_trace_log(frame_dt_ms, g_last_drag_dy,
				input_resampler_raw_count_and_reset(ztd_global_resampler()));
			g_chat_last_drag_ns = now_ns;
		}
		g_last_y = y;
		g_last_t = time;
		g_last_move_us = now_us;
		ztd_frame_sync();
		return true;
	}
	uint64_t now_us = platform_now_us();
	g_dragging = false;
	media_set_touch_active(false);
	g_last_drag_dy = 0.0;
	if (phase == 2) {
		g_vel_y = -(double)input_resampler_release_velocity(ztd_global_resampler(), true, 1.0f);
	}
	touch_guard_handle_up_or_cancel(&g_chat_guard, id);
	wp81_tilt_release_all(now_us);
	if (g_press_msg >= 0) {
		g_press_from = g_press_val;
		g_press_to = 0.0;
		g_press_start_us = now_us;
	}
	if (fabs(g_chat_squish) > 0.002) {
		g_chat_squish_us = now_us;
		g_chat_squish_vel = 0.0;
	}
	if (phase == 2 && !g_moved && !g_hold_fired) {
		handle_chat_tap(g_down_x, g_down_y, top_y);
	} else if (phase == 2 && g_moved && fabs(g_vel_y) > (double)INPUT_BRAKE_VEL_DP) {
		g_flinging = true;
		g_fling_us = now_us;
	}
	ztd_frame_sync();
	return true;
}

bool ui_chat_touch(int phase, int id, double x, double y, uint32_t time) {
	if (g_menu_open) return handle_menu_touch(phase, id, x, y);
	if (g_voice_touch_active && id == g_voice_touch_id) {
		return ui_chat_touch_composer_bar(phase, id, x, y, time, ztd_usable_h());
	}
	double usable_h = ztd_usable_h();
	double eff_bot = chat_effective_bottom(usable_h);
	double ch = composer_overlay_h();
	double bot_y = eff_bot - ch;

	if (phase == 0) {
		if (y <= ZTD_CHAT_HDR_H) {
			if (x <= 58.0) { zmc_haptic("tap"); ui_chat_back(); return true; }
			if (x >= zmc.width - 60.0) { zmc_haptic("tap"); ztd_nav_go(GPU_PAGE_MEMBERS, 1); return true; }
			return true;
		}
		if (y >= bot_y) {
			return ui_chat_touch_composer_bar(phase, id, x, y, time, usable_h);
		}
	}
	return ui_chat_touch_embedded(phase, id, x, y, time, ZTD_CHAT_HDR_H, bot_y);
}

bool ui_chat_is_typing(void) {
	return g_composer_focused;
}

void ui_chat_preedit(const char *text, int cursor_begin, int cursor_end) {
	if (!g_composer_focused) return;
	snprintf(g_preedit, sizeof(g_preedit), "%s", text ? text : "");
	g_preedit_cur_begin = cursor_begin;
	g_preedit_cur_end = cursor_end;
	ztd_frame_sync();
}

void ui_chat_delete_bytes(uint32_t before_bytes) {
	if (!g_composer_focused || before_bytes == 0) return;
	size_t len = strlen(g_composer);
	if (len == 0) return;
	size_t cut = (before_bytes >= len) ? 0 : (len - before_bytes);
	/* Clamp back to a UTF-8 character boundary */
	while (cut > 0 && ((unsigned char)g_composer[cut] & 0xC0) == 0x80) cut--;
	g_composer[cut] = '\0';
	ztd_frame_sync();
}

void ui_chat_flush_preedit(void) {
	if (!g_preedit[0]) return;
	size_t len = strlen(g_composer);
	size_t add = strlen(g_preedit);
	if (len + add + 1 <= sizeof(g_composer)) {
		memcpy(g_composer + len, g_preedit, add + 1);
	}
	g_preedit[0] = '\0';
	g_preedit_cur_begin = g_preedit_cur_end = 0;
}

void ui_chat_text(const char *typed) {
	if (!g_composer_focused || !typed) return;
	size_t len = strlen(g_composer);
	if (strcmp(typed, "\b") == 0) {
		while (len > 0 && ((unsigned char)g_composer[len - 1] & 0xC0) == 0x80) len--;
		if (len > 0) g_composer[len - 1] = '\0';
		ztd_frame_sync();
	} else if (strcmp(typed, "\n") == 0 || strcmp(typed, "\r") == 0) {
		submit_composer();
	} else if ((unsigned char)typed[0] >= 32) {
		size_t add = strlen(typed);
		if (len + add + 1 < sizeof(g_composer)) {
			memcpy(g_composer + len, typed, add + 1);
			ztd_frame_sync();
		}
	}
}

bool ui_chat_back(void) {
	if (g_menu_open) {
		g_menu_open = false;
		g_menu_pressed_idx = -1;
		ztd_frame_sync();
		return true;
	}
	if (ui_picker_is_open()) {
		ui_picker_close();
		ztd_frame_sync();
		return true;
	}
	if (g_composer_focused) {
		set_composer_focused(false);
		ztd_set_keyboard(false, 0);
		ztd_frame_sync();
		return true;
	}
	if (ui_chat_has_active_banner()) {
		ui_chat_clear_banners();
		return true;
	}
	g_flinging = false;
	g_dragging = false;
	wp81_tilt_release_all(platform_now_us());
	media_set_visible_anim_keys(NULL, 0);
	media_demote_all_except(NULL, 0);
	audio_msg_stop_play();
	audio_msg_rec_cancel();
	g_playing_voice_id[0] = '\0';
	g_app.active_channel_id[0] = '\0';
	ztd_frame_sync();
	ztd_nav_go(GPU_PAGE_PIVOT, -1);
	return true;
}

void ui_chat_resized(void) {
	g_layout_w = 0;
	if (g_app.active_channel_id[0]) {
		async_snap_set_active_channel(g_app.active_channel_id, zmc.width, zmc.scale > 0 ? zmc.scale : 1);
	}
	ztd_frame_sync();
}

void ui_chat_wheel(double dy) {
	double ms = max_chat_scroll();
	g_flinging = false;
	g_vel_y = 0.0;
	g_chat_squish = 0.0;
	g_chat_squish_vel = 0.0;
	g_scroll += dy;
	if (g_scroll < 0.0) g_scroll = 0.0;
	if (g_scroll > ms) g_scroll = ms;
}
