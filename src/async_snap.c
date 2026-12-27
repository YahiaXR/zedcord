#include "ztdiscord.h"

#include <ctype.h>
#include <errno.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define MAX_LIST_ITEMS 512
#define MAX_TYPING 16
#define MAX_DB_OPS 128
#define COALESCE_MS 14
#define CONFIG_FLUSH_MS 30000

#define BUBBLE_PAD_X 12.0
#define BUBBLE_PAD_Y 8.0
#define AV_CHAT_SZ 32.0

enum db_op_kind {
	OP_NONE = 0,
	OP_RECENT_EMOJI,
	OP_CLEAR_UNREAD,
	OP_MENTIONS_READ,
};

struct db_op {
	int kind;
	char a[128];
	char b[64];
	char c[32];
	int animated;
};

static _Atomic(struct ztd_lists_snap *) g_pub_lists = NULL;
static _Atomic int g_lists_in_acquire = 0;

static _Atomic(struct ztd_chat_snap *) g_pub_chat = NULL;
static _Atomic int g_chat_in_acquire = 0;

static _Atomic uint64_t g_pub_rev = 0;
static uint64_t g_chat_seq = 0;

static pthread_mutex_t g_typing_wlock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_typing_seq = 0;
static struct ztd_typing g_typing[MAX_TYPING];

static pthread_mutex_t g_work_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_work_cond;
static bool g_work_cond_ready = false;
static bool g_started = false;
static bool g_stop = false;
static pthread_t g_worker;

static bool g_lists_dirty = false;
static bool g_presence_dirty = false;
static bool g_chat_dirty = false;
static bool g_chat_urgent = false;
static bool g_immediate = false;
static uint64_t g_dirty_since_ms = 0;

static char g_active_channel[32];
static int g_viewport_w_pt = 450;
static int g_viewport_scale = 1;
static char g_active_guild[32];
static bool g_has_older_req = false;
static char g_older_channel[32];
static uint64_t g_older_before_sf = 0;
static bool g_has_newer_req = false;
static char g_newer_channel[32];
static uint64_t g_newer_after_sf = 0;
static bool g_win_tail = true;
static uint64_t g_win_upper_sf = 0;
static int g_chat_limit = ZTD_CHAT_WIN_INIT;

static bool g_config_dirty = false;
static uint64_t g_config_due_ms = 0;

static struct db_op g_db_ops[MAX_DB_OPS];
static int g_op_head = 0;
static int g_op_tail = 0;
static int g_op_count = 0;

static void ensure_cond_locked(void) {
	if (g_work_cond_ready) return;
	pthread_condattr_t attr;
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&g_work_cond, &attr);
	pthread_condattr_destroy(&attr);
	g_work_cond_ready = true;
}

static uint64_t fnv1a_bytes(uint64_t h, const void *data, size_t len) {
	const unsigned char *p = data;
	for (size_t i = 0; i < len; i++) {
		h ^= (uint64_t)p[i];
		h *= 1099511628211ULL;
	}
	return h;
}

static uint64_t fnv1a_cstr(uint64_t h, const char *s, size_t cap) {
	if (s && cap > 0) h = fnv1a_bytes(h, s, strnlen(s, cap));
	h ^= 0xffULL;
	h *= 1099511628211ULL;
	return h;
}

static void *shrink_buf(void *src, size_t used_bytes) {
	if (!src || used_bytes == 0) { free(src); return NULL; }
	void *dst = malloc(used_bytes);
	if (!dst) return src;
	memcpy(dst, src, used_bytes);
	free(src);
	return dst;
}

static void free_lists_snap(struct ztd_lists_snap *s) {
	if (!s) return;
	free(s->dms);
	free(s->dm_status);
	free(s->guilds);
	free(s->friends);
	free(s->gchans);
	free(s);
}

static void free_chat_snap(struct ztd_chat_snap *s) {
	if (!s) return;
	if (s->msgs) {
		for (int i = 0; i < s->count; i++) {
			gpu_text_run_free(s->msgs[i].meta_run);
			gpu_text_run_free(s->msgs[i].reply_run);
			gpu_text_run_free(s->msgs[i].body_run);
			text_spans_free(s->msgs[i].body_spans);
			ui_embed_free_array(s->msgs[i].embeds, s->msgs[i].n_embeds);
			free(s->msgs[i].atts);
			free(s->msgs[i].stks);
			free(s->msgs[i].reacts);
		}
		free(s->msgs);
	}
	free(s->y_top);
	free(s->y_bottom);
	free(s);
}

struct ztd_lists_snap *async_snap_acquire_lists(void) {
	atomic_fetch_add_explicit(&g_lists_in_acquire, 1, memory_order_seq_cst);
	struct ztd_lists_snap *s = atomic_load_explicit(&g_pub_lists, memory_order_seq_cst);
	if (s) atomic_fetch_add_explicit(&s->refcnt, 1, memory_order_relaxed);
	atomic_fetch_sub_explicit(&g_lists_in_acquire, 1, memory_order_seq_cst);
	return s;
}

void async_snap_release_lists(struct ztd_lists_snap *s) {
	if (!s) return;
	if (atomic_fetch_sub_explicit(&s->refcnt, 1, memory_order_acq_rel) == 1) {
		free_lists_snap(s);
	}
}

struct ztd_chat_snap *async_snap_acquire_chat(void) {
	atomic_fetch_add_explicit(&g_chat_in_acquire, 1, memory_order_seq_cst);
	struct ztd_chat_snap *s = atomic_load_explicit(&g_pub_chat, memory_order_seq_cst);
	if (s) atomic_fetch_add_explicit(&s->refcnt, 1, memory_order_relaxed);
	atomic_fetch_sub_explicit(&g_chat_in_acquire, 1, memory_order_seq_cst);
	return s;
}

void async_snap_release_chat(struct ztd_chat_snap *s) {
	if (!s) return;
	if (atomic_fetch_sub_explicit(&s->refcnt, 1, memory_order_acq_rel) == 1) {
		free_chat_snap(s);
	}
}

static void publish_lists(struct ztd_lists_snap *next) {
	struct ztd_lists_snap *old = atomic_exchange_explicit(&g_pub_lists, next, memory_order_seq_cst);
	atomic_fetch_add_explicit(&g_pub_rev, 1, memory_order_release);
	if (old) {
		while (atomic_load_explicit(&g_lists_in_acquire, memory_order_seq_cst) > 0) {
			sched_yield();
		}
		async_snap_release_lists(old);
	}
}

static void publish_chat(struct ztd_chat_snap *next) {
	struct ztd_chat_snap *old = atomic_exchange_explicit(&g_pub_chat, next, memory_order_seq_cst);
	atomic_fetch_add_explicit(&g_pub_rev, 1, memory_order_release);
	if (old) {
		while (atomic_load_explicit(&g_chat_in_acquire, memory_order_seq_cst) > 0) {
			sched_yield();
		}
		async_snap_release_chat(old);
	}
}

uint64_t async_snap_revision(void) {
	return atomic_load_explicit(&g_pub_rev, memory_order_acquire);
}

void async_snap_notify_typing(const char *channel_id, const char *user_id, const char *username, uint64_t expires_ms) {
	if (!channel_id || !channel_id[0] || !user_id || !user_id[0]) return;
	uint64_t now = platform_now_ms();
	uint64_t exp = expires_ms > 0 ? expires_ms : (now + 8000);
	pthread_mutex_lock(&g_typing_wlock);
	uint64_t seq = atomic_load_explicit(&g_typing_seq, memory_order_relaxed);
	atomic_store_explicit(&g_typing_seq, seq + 1, memory_order_release);
	int slot = -1;
	uint64_t oldest = UINT64_MAX;
	int oldest_slot = 0;
	for (int i = 0; i < MAX_TYPING; i++) {
		if (strcmp(g_typing[i].channel_id, channel_id) == 0 && strcmp(g_typing[i].user_id, user_id) == 0) {
			slot = i;
			break;
		}
		if (slot < 0 && (!g_typing[i].channel_id[0] || g_typing[i].expires_ms <= now)) {
			slot = i;
		}
		if (g_typing[i].expires_ms < oldest) {
			oldest = g_typing[i].expires_ms;
			oldest_slot = i;
		}
	}
	if (slot < 0) slot = oldest_slot;
	snprintf(g_typing[slot].channel_id, sizeof(g_typing[slot].channel_id), "%.31s", channel_id);
	snprintf(g_typing[slot].user_id, sizeof(g_typing[slot].user_id), "%.31s", user_id);
	snprintf(g_typing[slot].username, sizeof(g_typing[slot].username), "%.95s", username && username[0] ? username : "Someone");
	g_typing[slot].expires_ms = exp;
	atomic_store_explicit(&g_typing_seq, seq + 2, memory_order_release);
	pthread_mutex_unlock(&g_typing_wlock);
}

bool async_snap_get_typing(const char *channel_id, char *out, size_t n) {
	if (!channel_id || !channel_id[0] || !out || n == 0) return false;
	uint64_t now = platform_now_ms();
	char names[2][96];
	int count = 0;
	bool ok = false;
	for (int attempt = 0; attempt < 4; attempt++) {
		uint64_t s1 = atomic_load_explicit(&g_typing_seq, memory_order_acquire);
		if (s1 & 1ULL) continue;
		count = 0;
		for (int i = 0; i < MAX_TYPING; i++) {
			if (g_typing[i].channel_id[0] && g_typing[i].expires_ms > now &&
			    strcmp(g_typing[i].channel_id, channel_id) == 0) {
				if (count < 2) {
					memcpy(names[count], g_typing[i].username, sizeof(names[count]));
					names[count][95] = '\0';
				}
				count++;
			}
		}
		uint64_t s2 = atomic_load_explicit(&g_typing_seq, memory_order_acquire);
		if (s1 == s2) {
			ok = true;
			break;
		}
	}
	if (!ok || count == 0) return false;
	if (count == 1) snprintf(out, n, "%s is typing...", names[0]);
	else if (count == 2) snprintf(out, n, "%s and %s are typing...", names[0], names[1]);
	else snprintf(out, n, "%d people are typing...", count);
	return true;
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

static bool parse_custom_emoji(const char *p, size_t *used_out) {
	if (p[0] != '<') return false;
	const char *s = p + 1;
	if (*s == 'a') s++;
	if (*s != ':') return false;
	s++;
	const char *n0 = s;
	while (*s && (isalnum((unsigned char)*s) || *s == '_')) s++;
	if (s == n0 || *s != ':') return false;
	s++;
	const char *i0 = s;
	while (*s && isdigit((unsigned char)*s)) s++;
	if ((s - i0) < 15 || *s != '>') return false;
	if (used_out) *used_out = (size_t)((s + 1) - p);
	return true;
}

static bool has_custom_emoji(const char *s) {
	if (!s) return false;
	for (const char *p = s; *p; p++) {
		if (*p == '<' && parse_custom_emoji(p, NULL)) return true;
	}
	return false;
}

static double rich_height_measure(const char *s, double max_w) {
	if (!s || !s[0]) return 0.0;
	double x = 0.0, y = 0.0, line_h = 21.0, em_sz = 20.0;
	const char *p = s;
	while (*p) {
		if (*p == '\n') { x = 0.0; y += line_h; p++; continue; }
		size_t used = 0;
		if (parse_custom_emoji(p, &used)) {
			if (x > 0.0 && x + em_sz + 2.0 > max_w) { x = 0.0; y += line_h; }
			x += em_sz + 2.0;
			p += used;
			continue;
		}
		const char *next = p;
		while (*next && *next != '\n' && *next != '<') {
			if (*next == ' ') { next++; break; }
			next++;
		}
		if (next == p && *next == '<') next++;
		size_t tlen = (size_t)(next - p);
		if (tlen >= 256) tlen = 255;
		char tok[256];
		memcpy(tok, p, tlen);
		tok[tlen] = '\0';
		double tw = gpu_text_measure_width(tok, ZTD_FONT_REGULAR, 14.5);
		if (x > 0.0 && x + tw > max_w) { x = 0.0; y += line_h; }
		x += tw;
		p += tlen;
	}
	return y + line_h;
}

static void trim_newlines(char *s) {
	if (!s) return;
	char *dst = s;
	bool prev_sp = true;
	for (const char *src = s; *src; src++) {
		char c = *src;
		if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
			if (!prev_sp) {
				*dst++ = ' ';
				prev_sp = true;
			}
		} else {
			*dst++ = c;
			prev_sp = false;
		}
	}
	if (dst > s && dst[-1] == ' ') dst--;
	*dst = '\0';
}

static bool resolve_user_cb(const char *uid, char *out, size_t n, void *ud) {
	(void)ud;
	if (!uid || !uid[0] || !out || n == 0) return false;
	struct ztd_user u;
	if (!store_get_user(uid, &u)) return false;
	display_name_pick(u.global_name, u.username, out, n);
	return out[0] != '\0';
}

static bool resolve_role_cb(const char *gid, const char *rid, char *out, size_t n, uint32_t *col_out, void *ud) {
	(void)gid;
	(void)rid;
	(void)out;
	(void)n;
	(void)col_out;
	(void)ud;
	return false;
}

static bool resolve_channel_cb(const char *cid, char *out, size_t n, void *ud) {
	(void)ud;
	if (!cid || !cid[0] || !out || n == 0) return false;
	return store_get_guild_channel_name(cid, out, n);
}

static int64_t parse_iso_epoch_utc(const char *iso) {
	if (!iso || strlen(iso) < 19) return 0;
	int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
	if (sscanf(iso, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &sec) != 6) return 0;
	struct tm tm;
	memset(&tm, 0, sizeof(tm));
	tm.tm_year = y - 1900;
	tm.tm_mon = mo - 1;
	tm.tm_mday = d;
	tm.tm_hour = h;
	tm.tm_min = mi;
	tm.tm_sec = sec;
	time_t t = timegm(&tm);
	return (t > 0) ? (int64_t)t : 0;
}

static bool json_user_id_in_array(const char *arr_json, const char *user_id) {
	if (!arr_json || !arr_json[0] || !user_id || !user_id[0]) return false;
	char q[40];
	snprintf(q, sizeof(q), "\"%s\"", user_id);
	return strstr(arr_json, q) != NULL;
}

static void format_call_duration(int64_t secs, char *out, size_t out_n) {
	if (!out || out_n == 0) return;
	out[0] = '\0';
	if (secs < 0) return;
	if (secs >= 3600) {
		int64_t h = secs / 3600;
		int64_t m = (secs % 3600) / 60;
		snprintf(out, out_n, "%lldh %lldm", (long long)h, (long long)m);
	} else if (secs >= 60) {
		int64_t m = secs / 60;
		int64_t s = secs % 60;
		if (s > 0) snprintf(out, out_n, "%lldm %llds", (long long)m, (long long)s);
		else snprintf(out, out_n, "%lldm", (long long)m);
	} else {
		snprintf(out, out_n, "%llds", (long long)secs);
	}
}

static void format_system_msg_view(struct ztd_msg_view *mv, const struct ztd_message *m, const char *self_id) {
	const char *author = m->author_name[0] ? m->author_name : "Someone";
	mv->msg_type = m->msg_type;
	mv->is_system_msg = false;
	mv->sys_icon_id = 0;
	mv->call_ended_epoch = 0;
	mv->call_self_participated = 0;
	mv->call_duration_str[0] = '\0';

	switch (m->msg_type) {
	case 1:
		mv->is_system_msg = true;
		mv->sys_icon_id = ICON_USER_PLUS;
		snprintf(mv->content, sizeof(mv->content), "%s added someone to the group", author);
		break;
	case 2:
		mv->is_system_msg = true;
		mv->sys_icon_id = ICON_USER_PLUS;
		snprintf(mv->content, sizeof(mv->content), "%s left or removed someone", author);
		break;
	case 3: {
		mv->is_system_msg = true;
		bool participated = (self_id && self_id[0] &&
			(strcmp(m->author_id, self_id) == 0 ||
			 json_user_id_in_array(m->call_participants_json, self_id)));
		mv->call_self_participated = participated ? 1 : 0;
		int64_t start_ep = parse_iso_epoch_utc(m->timestamp);
		int64_t end_ep = m->call_ended_ts[0] ? parse_iso_epoch_utc(m->call_ended_ts) : 0;
		mv->call_ended_epoch = end_ep;
		if (end_ep > 0 && start_ep > 0 && end_ep >= start_ep) {
			format_call_duration(end_ep - start_ep, mv->call_duration_str, sizeof(mv->call_duration_str));
		}
		if (end_ep > 0 && !participated) {
			mv->sys_icon_id = ICON_CALL_MISSED;
			if (mv->call_duration_str[0])
				snprintf(mv->content, sizeof(mv->content), "You missed a call from %s (%s)", author, mv->call_duration_str);
			else
				snprintf(mv->content, sizeof(mv->content), "You missed a call from %s", author);
		} else if (end_ep == 0) {
			mv->sys_icon_id = ICON_CALL_ACTIVE;
			snprintf(mv->content, sizeof(mv->content), "%s started a call", author);
		} else {
			mv->sys_icon_id = ICON_CALL_ENDED;
			if (mv->call_duration_str[0])
				snprintf(mv->content, sizeof(mv->content), "%s started a call that lasted %s", author, mv->call_duration_str);
			else
				snprintf(mv->content, sizeof(mv->content), "%s started a call", author);
		}
		break;
	}
	case 4:
		mv->is_system_msg = true;
		mv->sys_icon_id = ICON_EDIT;
		snprintf(mv->content, sizeof(mv->content), "%s changed the channel name", author);
		break;
	case 5:
		mv->is_system_msg = true;
		mv->sys_icon_id = ICON_IMAGE;
		snprintf(mv->content, sizeof(mv->content), "%s changed the channel icon", author);
		break;
	case 6:
		mv->is_system_msg = true;
		mv->sys_icon_id = ICON_PIN;
		snprintf(mv->content, sizeof(mv->content), "%s pinned a message", author);
		break;
	case 7:
		mv->is_system_msg = true;
		mv->sys_icon_id = ICON_USER_PLUS;
		snprintf(mv->content, sizeof(mv->content), "%s joined the server", author);
		break;
	case 8:
	case 9:
	case 10:
	case 11:
		mv->is_system_msg = true;
		mv->sys_icon_id = ICON_BOOST;
		snprintf(mv->content, sizeof(mv->content), "%s boosted the server", author);
		break;
	case 18:
		mv->is_system_msg = true;
		mv->sys_icon_id = ICON_REPLY;
		snprintf(mv->content, sizeof(mv->content), "%s started a thread", author);
		break;
	case 20:
		mv->sys_icon_id = ICON_CHECK;
		if (!m->content[0] && mv->n_atts == 0 && mv->n_embeds == 0 && mv->n_stks == 0) {
			mv->is_system_msg = true;
			snprintf(mv->content, sizeof(mv->content), "%s used a command", author);
		}
		break;
	default:
		break;
	}
}

static void shape_msg_view(struct ztd_msg_view *mv, const char *my_id, int vw, int scale, const struct text_span_resolver *res) {
	if (vw < 200) vw = 450;
	if (scale < 1) scale = 1;
	if (mv->is_system_msg) {
		mv->meta_run = NULL;
		mv->reply_run = NULL;
		mv->body_spans = NULL;
		mv->is_ping = false;
		mv->has_custom_emoji = false;
		mv->is_jumbo_emoji = false;
		mv->n_invites = 0;
		mv->invites_h = 0.0;
		mv->embeds_h = 0.0;
		double max_sys_w = fmax(120.0, (double)vw - 64.0);
		mv->body_run = gpu_text_shape_line(mv->content, ZTD_FONT_REGULAR, 12.5, max_sys_w, true, scale);
		mv->bubble_w = mv->body_run ? fmin((double)vw - 32.0, (double)mv->body_run->width_pt + 40.0) : 180.0;
		mv->bubble_h = 28.0;
		mv->content_h = 20.0;
		mv->sys_txt_w = mv->content[0] ? (float)gpu_text_measure_width(mv->content, ZTD_FONT_REGULAR, 12.5) : 0.0f;
		mv->sys_ts_w = mv->hhmm[0] ? (float)gpu_text_measure_width(mv->hhmm, ZTD_FONT_REGULAR, 10.5) : 0.0f;
		mv->layout_h = 34.0;
		mv->layout_w_key = vw;
		return;
	}
	bool mine = (my_id[0] && strcmp(my_id, mv->author_id) == 0);
	bool is_voice = (mv->flags & ZTD_MSG_FLAG_VOICE) != 0;
	double av_gutter = mine ? 0.0 : (AV_CHAT_SZ + 8.0);
	double max_w = fmin((double)vw - 2.0 * ZMC_MARGIN - av_gutter - 12.0, (double)vw * 0.76);
	if (max_w < 120.0) max_w = 120.0;

	const char *display_text = mv->content;
	mv->n_invites = 0;
	mv->invites_h = 0.0;
	mv->is_jumbo_emoji = false;
	for (int i = 0; i < 3; i++) mv->invite_codes[i][0] = '\0';
	if (mv->content[0] && !mv->hide_raw_content) {
		mv->body_spans = text_spans_tokenize(mv->content, res);
		mv->is_ping = mv->body_spans ? mv->body_spans->is_ping : false;
		if (mv->body_spans) {
			if (mv->body_spans->display_text) display_text = mv->body_spans->display_text;
			mv->is_jumbo_emoji = mv->body_spans->is_jumbo_emoji;
			mv->n_invites = mv->body_spans->n_invites;
			for (int i = 0; i < mv->n_invites && i < 3; i++) {
				snprintf(mv->invite_codes[i], sizeof(mv->invite_codes[i]), "%.31s",
					mv->body_spans->invite_codes[i]);
			}
		}
		mv->has_custom_emoji = (mv->body_spans && mv->body_spans->n_custom_emojis > 0) ||
				       has_custom_emoji(display_text);
		if (g_app.fake_nitro.enabled && g_app.fake_nitro.render_inline &&
		    mv->body_spans && mv->body_spans->n_custom_emojis > 0 && mv->n_embeds > 0 && mv->embeds) {
			int keep = 0;
			for (int ei = 0; ei < mv->n_embeds; ei++) {
				bool is_stk_u = false, is_stk_i = false;
				bool drop_u = mv->embeds[ei].url[0] &&
					      fake_nitro_parse_media_url(mv->embeds[ei].url, &is_stk_u, NULL, NULL, NULL) &&
					      !is_stk_u;
				bool drop_i = mv->embeds[ei].img_url[0] &&
					      fake_nitro_parse_media_url(mv->embeds[ei].img_url, &is_stk_i, NULL, NULL, NULL) &&
					      !is_stk_i;
				if (drop_u || drop_i) {
					free(mv->embeds[ei].fields);
					mv->embeds[ei].fields = NULL;
					mv->embeds[ei].n_fields = 0;
				} else {
					if (keep != ei) mv->embeds[keep] = mv->embeds[ei];
					keep++;
				}
			}
			mv->n_embeds = keep;
			if (mv->n_embeds == 0) {
				ui_embed_free_array(mv->embeds, 0);
				mv->embeds = NULL;
			}
		}
	} else {
		mv->body_spans = NULL;
		mv->is_ping = false;
		mv->has_custom_emoji = false;
		if (mv->content[0]) {
			mv->n_invites = text_spans_extract_invites(mv->content, mv->invite_codes);
		}
	}
	for (int i = 0; i < mv->n_invites && i < 3; i++) {
		if (!mv->invite_codes[i][0]) continue;
		struct invite_card_data icd;
		if (!rest_get_invite_cached(mv->invite_codes[i], &icd)) {
			rest_fetch_invite_async(mv->invite_codes[i]);
		}
	}

	char meta[160];
	snprintf(meta, sizeof(meta), "%s  %s%s", mv->author_name, mv->hhmm, mv->edited_at[0] ? " (edited)" : "");
	mv->meta_run = gpu_text_shape_line(meta, ZTD_FONT_SEMIBOLD, 11.5, max_w - BUBBLE_PAD_X * 2.0, true, scale);
	double meta_w = mv->meta_run ? (double)mv->meta_run->width_pt : gpu_text_measure_width(meta, ZTD_FONT_SEMIBOLD, 11.5);

	double bubble_w = fmin(max_w, meta_w + BUBBLE_PAD_X * 2.0 + 12.0);
	if (mv->content[0] && !mv->hide_raw_content) {
		double cw = gpu_text_measure_width(display_text, ZTD_FONT_REGULAR, 14.5) + BUBBLE_PAD_X * 2.0 + 10.0;
		if (cw > bubble_w) bubble_w = fmin(max_w, cw);
	}
	if (mv->is_forwarded) {
		double fw = gpu_text_measure_width("Forwarded", ZTD_FONT_SEMIBOLD, 11.0) + BUBBLE_PAD_X * 2.0 + 20.0;
		if (fw > bubble_w) bubble_w = fmin(max_w, fw);
	}
	if (mv->n_atts > 0 || mv->n_stks > 0) bubble_w = max_w;
	if (bubble_w < 120.0) bubble_w = 120.0;

	double embed_max_w = max_w - BUBBLE_PAD_X * 2.0;
	if (embed_max_w < 80.0) embed_max_w = 80.0;
	mv->invites_h = (mv->n_invites > 0) ? ui_invite_cards_measure(mv->n_invites, embed_max_w) : 0.0;
	if (mv->invites_h > 0.0) {
		double need_w = fmin(max_w, embed_max_w + BUBBLE_PAD_X * 2.0);
		if (need_w > bubble_w) bubble_w = need_w;
	}
	mv->embeds_h = (mv->n_embeds > 0) ? ui_embed_layout_all(mv->embeds, mv->n_embeds, embed_max_w, scale, res) : 0.0;
	if (mv->embeds_h > 0.0) {
		double max_card_w = 0.0;
		for (int i = 0; i < mv->n_embeds; i++) {
			if (mv->embeds[i].card_w > max_card_w) max_card_w = mv->embeds[i].card_w;
		}
		if (max_card_w > 0.0) {
			double need_w = fmin(max_w, max_card_w + BUBBLE_PAD_X * 2.0);
			if (need_w > bubble_w) bubble_w = need_w;
		}
	}

	double fwd_h = mv->is_forwarded ? 18.0 : 0.0;
	double reply_h = 0.0;
	if (mv->reply_preview[0]) {
		char reply_line[280];
		snprintf(reply_line, sizeof(reply_line), "> %s: %s",
			mv->reply_author[0] ? mv->reply_author : "reply", mv->reply_preview);
		mv->reply_run = gpu_text_shape_line(reply_line, ZTD_FONT_REGULAR, 11.5, bubble_w - BUBBLE_PAD_X * 2.0 - 8.0, true, scale);
		reply_h = 20.0;
	}

	double content_h = 0.0;
	if (mv->content[0] && !mv->hide_raw_content) {
		double inner_w = bubble_w - BUBBLE_PAD_X * 2.0;
		if (mv->is_jumbo_emoji && mv->body_spans && mv->body_spans->n_custom_emojis > 0) {
			mv->body_run = NULL;
			double jsz = (double)(g_app.fake_nitro.emoji_size > 0 ? g_app.fake_nitro.emoji_size : 48);
			if (jsz != 32.0 && jsz != 48.0 && jsz != 64.0) jsz = 48.0;
			content_h = fmax(36.0, jsz + 4.0);
		} else if (!mv->has_custom_emoji) {
			mv->body_run = gpu_text_shape_wrapped(display_text, ZTD_FONT_REGULAR, 14.5, inner_w, scale);
			if (mv->body_run && mv->body_spans) {
				gpu_text_compute_span_rects(mv->body_run, mv->body_spans, display_text, inner_w, ZTD_FONT_REGULAR, 14.5);
			}
			content_h = fmax(20.0, mv->body_run ? (double)mv->body_run->height_pt : 20.0);
		} else {
			mv->body_run = NULL;
			content_h = fmax(20.0, rich_height_measure(display_text, inner_w));
		}
	} else {
		mv->body_run = NULL;
	}

	double att_h = 0.0;
	double aw = bubble_w - BUBBLE_PAD_X * 2.0;
	for (int i = 0; mv->atts && i < mv->n_atts; i++) {
		const struct ztd_attachment *a = &mv->atts[i];
		if (is_voice) att_h += 54.0;
		else if (is_image_att(a) || is_video_att(a)) {
			double ah = 180.0;
			if (a->width > 0 && a->height > 0) {
				ah = fmin(260.0, fmax(90.0, aw * ((double)a->height / (double)a->width)));
			}
			att_h += ah + 8.0;
		} else {
			att_h += 50.0;
		}
	}
	double stk_h = mv->n_stks > 0 ? (double)mv->n_stks * (ZTD_STICKER_PX + 8.0) : 0.0;
	double embed_gap = (mv->embeds_h > 0.0 && (content_h > 0.0 || att_h > 0.0 || stk_h > 0.0)) ? 6.0 : 0.0;
	double invite_gap = (mv->invites_h > 0.0 && (content_h > 0.0 || att_h > 0.0 || stk_h > 0.0 || mv->embeds_h > 0.0)) ? 6.0 : 0.0;
	double bubble_h = BUBBLE_PAD_Y + 18.0 + fwd_h + reply_h + content_h + att_h + stk_h + embed_gap + mv->embeds_h + invite_gap + mv->invites_h + BUBBLE_PAD_Y;

	mv->bubble_w = bubble_w;
	mv->bubble_h = bubble_h;
	mv->content_h = content_h;

	double react_h = 0.0;
	if (mv->reacts && mv->n_reacts > 0) {
		double rx = 0.0, ry = bubble_h + 4.0;
		for (int i = 0; i < mv->n_reacts; i++) {
			const struct ztd_reaction *r = &mv->reacts[i];
			char plbl[96];
			if (r->id[0]) snprintf(plbl, sizeof(plbl), "   %d", r->count);
			else snprintf(plbl, sizeof(plbl), "%s %d", r->name, r->count);
			if (r->count_burst > 0) {
				char btmp[24];
				snprintf(btmp, sizeof(btmp), " \xe2\x98\x85%d", r->count_burst);
				size_t used = strlen(plbl);
				if (used + strlen(btmp) < sizeof(plbl)) memcpy(plbl + used, btmp, strlen(btmp) + 1);
			}
			double pw = fmax(42.0, gpu_text_measure_width(plbl, ZTD_FONT_SEMIBOLD, 11.5) + 16.0);
			mv->react_w[i] = pw;
			if (rx > 0.0 && rx + pw > bubble_w) { rx = 0.0; ry += 28.0; }
			rx += pw + 6.0;
		}
		react_h = (ry + 28.0) - bubble_h;
	}
	mv->layout_h = ceil(fmax(mine ? 0.0 : AV_CHAT_SZ + 4.0, bubble_h + react_h) + 8.0);
	mv->layout_w_key = vw;
}

static bool role_id_in_list(const char *role_id, const char *const *self_role_ids, int n_self_roles) {
	if (!role_id || !role_id[0] || !self_role_ids || n_self_roles <= 0) return false;
	for (int i = 0; i < n_self_roles; i++) {
		if (self_role_ids[i] && strcmp(role_id, self_role_ids[i]) == 0) return true;
	}
	return false;
}

bool ztd_eval_channel_viewable(const char *self_id, const char *guild_id, const char *owner_id,
	const struct ztd_guild_role *roles, int n_roles,
	const char *const *self_role_ids, int n_self_roles,
	const struct ztd_perm_overwrite *ows, int n_ows,
	uint32_t channel_flags) {
	(void)channel_flags;
	if (self_id && owner_id && self_id[0] && strcmp(self_id, owner_id) == 0) return true;

	uint64_t base = 0ULL;
	if (roles && n_roles > 0) {
		for (int i = 0; i < n_roles; i++) {
			if (guild_id && guild_id[0] && strcmp(roles[i].id, guild_id) == 0) {
				base |= roles[i].permissions;
			} else if (role_id_in_list(roles[i].id, self_role_ids, n_self_roles)) {
				base |= roles[i].permissions;
			}
		}
	}
	if ((base & (1ULL << 3)) != 0ULL) return true; /* ADMINISTRATOR */

	uint64_t p = base;
	if (ows && n_ows > 0) {
		/* (a) @everyone overwrite */
		if (guild_id && guild_id[0]) {
			for (int i = 0; i < n_ows; i++) {
				if (strcmp(ows[i].id, guild_id) == 0) {
					p = (p & ~ows[i].deny) | ows[i].allow;
				}
			}
		}
		/* (b) aggregate matching role overwrites */
		uint64_t r_deny = 0ULL, r_allow = 0ULL;
		for (int i = 0; i < n_ows; i++) {
			if (ows[i].type == 0 && (!guild_id || strcmp(ows[i].id, guild_id) != 0) &&
			    role_id_in_list(ows[i].id, self_role_ids, n_self_roles)) {
				r_deny |= ows[i].deny;
				r_allow |= ows[i].allow;
			}
		}
		p = (p & ~r_deny) | r_allow;
		/* (c) member overwrite */
		if (self_id && self_id[0]) {
			for (int i = 0; i < n_ows; i++) {
				if (ows[i].type == 1 && strcmp(ows[i].id, self_id) == 0) {
					p = (p & ~ows[i].deny) | ows[i].allow;
				}
			}
		}
	}
	return (p & (1ULL << 10)) != 0ULL; /* VIEW_CHANNEL */
}

static int parse_perm_overwrites_json(const char *json, struct ztd_perm_overwrite *out, int max) {
	if (!json || !json[0] || !out || max <= 0) return 0;
	const char *p = json, *end = json + strlen(json);
	p = jscan_ws(p, end);
	if (p >= end || *p != '[') return 0;
	struct jscan_val elem;
	int n = 0;
	while (n < max && jscan_arr_next(&p, end, &elem)) {
		if (elem.type != 'o') continue;
		struct ztd_perm_overwrite *ow = &out[n++];
		memset(ow, 0, sizeof(*ow));
		const char *op = elem.ptr, *oend = elem.ptr + elem.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "id")) {
				jscan_str_unescape(&v, ow->id, sizeof(ow->id));
			} else if (jscan_key_eq(k, kl, "type")) {
				ow->type = (int)jscan_i64(&v, 0);
			} else if (jscan_key_eq(k, kl, "allow")) {
				char buf[32] = "";
				if (v.type == 's') { jscan_str_unescape(&v, buf, sizeof(buf)); ow->allow = strtoull(buf, NULL, 10); }
				else ow->allow = (uint64_t)jscan_i64(&v, 0);
			} else if (jscan_key_eq(k, kl, "deny")) {
				char buf[32] = "";
				if (v.type == 's') { jscan_str_unescape(&v, buf, sizeof(buf)); ow->deny = strtoull(buf, NULL, 10); }
				else ow->deny = (uint64_t)jscan_i64(&v, 0);
			}
		}
	}
	return n;
}

static bool is_thread_type(int type) {
	return type == 10 || type == 11 || type == 12;
}

static struct ztd_lists_snap *build_lists_snap(const char *guild_id) {
	struct ztd_lists_snap *s = calloc(1, sizeof(*s));
	if (!s) return NULL;
	atomic_init(&s->refcnt, 1);
	s->rev = store_list_revision();
	s->pres_rev = store_presence_revision();
	if (guild_id && guild_id[0]) snprintf(s->guild_id, sizeof(s->guild_id), "%.31s", guild_id);

	struct ztd_channel *dms = calloc(MAX_LIST_ITEMS, sizeof(*dms));
	struct ztd_guild *guilds = calloc(MAX_LIST_ITEMS, sizeof(*guilds));
	struct ztd_user *friends = calloc(MAX_LIST_ITEMS, sizeof(*friends));
	struct ztd_channel *gchans = (guild_id && guild_id[0]) ? calloc(MAX_LIST_ITEMS, sizeof(*gchans)) : NULL;

	if (dms) {
		s->n_dms = store_get_dms(dms, MAX_LIST_ITEMS);
		if (s->n_dms > 0) {
			for (int i = 0; i < s->n_dms; i++) {
				trim_newlines(dms[i].last_msg_preview);
			}
			s->dms = shrink_buf(dms, (size_t)s->n_dms * sizeof(*dms));
			s->dm_status = calloc((size_t)s->n_dms, sizeof(*s->dm_status));
			if (s->dm_status) {
				for (int i = 0; i < s->n_dms; i++) {
					if (s->dms[i].recipient_id[0]) {
						struct ztd_user u;
						if (store_get_user(s->dms[i].recipient_id, &u) && u.status[0]) {
							snprintf(s->dm_status[i], 16, "%.15s", u.status);
						} else {
							snprintf(s->dm_status[i], 16, "offline");
						}
					} else {
						snprintf(s->dm_status[i], 16, "offline");
					}
				}
			}
		} else {
			free(dms);
		}
	}
	if (guilds) {
		s->n_guilds = store_get_guilds(guilds, MAX_LIST_ITEMS);
		if (s->n_guilds > 0) {
			s->guilds = shrink_buf(guilds, (size_t)s->n_guilds * sizeof(*guilds));
		} else {
			free(guilds);
		}
	}
	if (friends) {
		s->n_friends = store_get_friends(friends, MAX_LIST_ITEMS);
		if (s->n_friends > 0) {
			for (int i = 0; i < s->n_friends; i++) {
				trim_newlines(friends[i].last_msg_preview);
			}
			s->friends = shrink_buf(friends, (size_t)s->n_friends * sizeof(*friends));
		} else {
			free(friends);
		}
	}
	if (gchans) {
		int raw_n = store_get_guild_channels(guild_id, gchans, MAX_LIST_ITEMS);
		if (raw_n > 0) {
			struct ztd_config cfg = config_snapshot();
			struct ztd_guild g;
			memset(&g, 0, sizeof(g));
			store_get_guild(guild_id, &g);

			struct ztd_guild_role roles[256];
			int n_roles = store_get_guild_roles(guild_id, roles, 256);

			char self_role_buf[128][32];
			int n_self_roles = store_get_self_guild_roles(guild_id, self_role_buf, 128);
			const char *self_role_ptrs[128];
			for (int i = 0; i < n_self_roles; i++) self_role_ptrs[i] = self_role_buf[i];

			bool have_perms = (n_roles > 0 || g.owner_id[0]);
			bool *viewable = calloc((size_t)raw_n, sizeof(bool));
			struct ztd_perm_overwrite ows[64];
			char ow_buf[4096];

			if (viewable) {
				/* Pass 1: evaluate non-category, non-thread channels */
				for (int i = 0; i < raw_n; i++) {
					if (gchans[i].type == 4 || is_thread_type(gchans[i].type)) continue;
					if (!have_perms) {
						viewable[i] = true;
					} else {
						store_get_channel_overwrites(gchans[i].id, ow_buf, sizeof(ow_buf));
						int nows = parse_perm_overwrites_json(ow_buf, ows, 64);
						viewable[i] = ztd_eval_channel_viewable(
							cfg.user_id, guild_id, g.owner_id,
							roles, n_roles, self_role_ptrs, n_self_roles,
							ows, nows, gchans[i].flags);
					}
				}
				/* Pass 2: threads inherit parent VIEW_CHANNEL check */
				for (int i = 0; i < raw_n; i++) {
					if (!is_thread_type(gchans[i].type)) continue;
					if (!have_perms) { viewable[i] = true; continue; }
					int p_idx = -1;
					if (gchans[i].parent_id[0]) {
						for (int j = 0; j < raw_n; j++) {
							if (strcmp(gchans[j].id, gchans[i].parent_id) == 0) { p_idx = j; break; }
						}
					}
					if (p_idx >= 0) {
						viewable[i] = viewable[p_idx];
					} else {
						store_get_channel_overwrites(gchans[i].id, ow_buf, sizeof(ow_buf));
						int nows = parse_perm_overwrites_json(ow_buf, ows, 64);
						viewable[i] = ztd_eval_channel_viewable(
							cfg.user_id, guild_id, g.owner_id,
							roles, n_roles, self_role_ptrs, n_self_roles,
							ows, nows, gchans[i].flags);
					}
				}

				struct ztd_channel *filt = calloc((size_t)raw_n, sizeof(*filt));
				int fn = 0;
				if (filt) {
					bool has_cats = false;
					for (int i = 0; i < raw_n; i++) {
						if (gchans[i].type == 4) { has_cats = true; break; }
					}
					if (!has_cats) {
						for (int i = 0; i < raw_n; i++) {
							if (viewable[i]) filt[fn++] = gchans[i];
						}
					} else {
						/* Uncategorized channels first */
						for (int i = 0; i < raw_n; i++) {
							if (gchans[i].type == 4 || !viewable[i]) continue;
							bool has_parent_cat = false;
							if (gchans[i].parent_id[0]) {
								for (int j = 0; j < raw_n; j++) {
									if (gchans[j].type == 4 &&
									    strcmp(gchans[j].id, gchans[i].parent_id) == 0) {
										has_parent_cat = true;
										break;
									}
								}
							}
							if (!has_parent_cat) filt[fn++] = gchans[i];
						}
						/* Then each non-empty category followed by its viewable children */
						for (int c = 0; c < raw_n; c++) {
							if (gchans[c].type != 4) continue;
							int children = 0;
							for (int i = 0; i < raw_n; i++) {
								if (gchans[i].type != 4 && viewable[i] &&
								    strcmp(gchans[i].parent_id, gchans[c].id) == 0)
									children++;
							}
							if (children == 0) continue; /* prune empty category */
							filt[fn++] = gchans[c];
							for (int i = 0; i < raw_n; i++) {
								if (gchans[i].type != 4 && viewable[i] &&
								    strcmp(gchans[i].parent_id, gchans[c].id) == 0)
									filt[fn++] = gchans[i];
							}
						}
					}
					free(gchans);
					free(viewable);
					s->n_gchans = fn;
					if (fn > 0) s->gchans = shrink_buf(filt, (size_t)fn * sizeof(*filt));
					else free(filt);
				} else {
					free(viewable);
					s->n_gchans = raw_n;
					s->gchans = shrink_buf(gchans, (size_t)raw_n * sizeof(*gchans));
				}
			} else {
				s->n_gchans = raw_n;
				s->gchans = shrink_buf(gchans, (size_t)raw_n * sizeof(*gchans));
			}
		} else {
			free(gchans);
		}
	}
	s->mentions_unread = store_mentions_unread_count();
	return s;
}

static struct ztd_chat_snap *build_chat_snap(const char *channel_id, const char *guild_id, int limit,
	bool win_tail, uint64_t win_upper_sf, int vw, int scale) {
	struct ztd_chat_snap *s = calloc(1, sizeof(*s));
	if (!s) return NULL;
	atomic_init(&s->refcnt, 1);
	s->layout_w_pt = vw;
	s->layout_scale = scale > 0 ? scale : 1;
	s->snap_seq = ++g_chat_seq;
	s->anchor_msg_id[0] = '\0';
	s->anchor_offset_y = 0.0;
	if (!channel_id || !channel_id[0]) return s;
	snprintf(s->channel_id, sizeof(s->channel_id), "%.31s", channel_id);
	s->rev = store_chan_msg_revision(channel_id);
	s->history_loading = rest_channel_history_loading(channel_id);
	s->history_reached_start = rest_channel_history_reached_start(channel_id);

	if (limit < ZTD_CHAT_WIN_INIT) limit = ZTD_CHAT_WIN_INIT;
	if (limit > ZTD_CHAT_WIN_MAX) limit = ZTD_CHAT_WIN_MAX;
	int cap = limit + 1;
	struct ztd_message *raw = calloc((size_t)cap, sizeof(*raw));
	if (!raw) return s;
	uint64_t before_sf = (win_tail || win_upper_sf == 0 || win_upper_sf == UINT64_MAX) ? 0 : (win_upper_sf + 1);
	int got = store_get_messages_window(channel_id, before_sf, raw, cap);
	int start = 0;
	int count = got;
	bool db_has_older = false;
	if (got > limit) {
		db_has_older = true;
		start = got - limit;
		count = limit;
	}
	if (count > 0) {
		struct ztd_config cfg = config_snapshot();
		struct text_span_resolver res = {
			.self_user_id = cfg.user_id,
			.guild_id = guild_id ? guild_id : "",
			.resolve_user = resolve_user_cb,
			.resolve_role = resolve_role_cb,
			.resolve_channel = resolve_channel_cb,
			.ud = NULL,
		};
		s->msgs = calloc((size_t)count, sizeof(*s->msgs));
		s->y_top = calloc((size_t)count, sizeof(double));
		s->y_bottom = calloc((size_t)count, sizeof(double));
		if (s->msgs) {
			s->count = count;
			double y = 0.0;
			for (int i = 0; i < count; i++) {
				const struct ztd_message *m = &raw[start + i];
				struct ztd_msg_view *mv = &s->msgs[i];
				snprintf(mv->id, sizeof(mv->id), "%.31s", m->id);
				snprintf(mv->channel_id, sizeof(mv->channel_id), "%.31s", m->channel_id);
				snprintf(mv->author_id, sizeof(mv->author_id), "%.31s", m->author_id);
				snprintf(mv->author_name, sizeof(mv->author_name), "%.95s", m->author_name);
				snprintf(mv->author_avatar, sizeof(mv->author_avatar), "%.95s", m->author_avatar);
				snprintf(mv->content, sizeof(mv->content), "%s", m->content);
				snprintf(mv->timestamp, sizeof(mv->timestamp), "%.39s", m->timestamp);
				snprintf(mv->edited_at, sizeof(mv->edited_at), "%.39s", m->edited_at);
				format_msg_hhmm(m->timestamp, m->id, mv->hhmm, sizeof(mv->hhmm));
				snprintf(mv->reply_to_id, sizeof(mv->reply_to_id), "%.31s", m->reply_to_id);
				snprintf(mv->reply_author, sizeof(mv->reply_author), "%.95s", m->reply_author);
				snprintf(mv->reply_preview, sizeof(mv->reply_preview), "%.159s", m->reply_preview);
				mv->snowflake = m->snowflake ? m->snowflake : snowflake_to_u64(m->id);
				mv->flags = m->flags;
				mv->is_forwarded = m->is_forwarded;
				snprintf(mv->forward_ts, sizeof(mv->forward_ts), "%.39s", m->forward_ts);
				{
					struct ztd_attachment tmp_atts[ZTD_MSG_MAX_ATTS];
					int n_a = msg_parse_attachments(m->attachments_json, tmp_atts, ZTD_MSG_MAX_ATTS);
					if (n_a > 0) {
						mv->atts = malloc((size_t)n_a * sizeof(*mv->atts));
						if (mv->atts) {
							memcpy(mv->atts, tmp_atts, (size_t)n_a * sizeof(*mv->atts));
							mv->n_atts = n_a;
						}
					}
				}
				{
					struct ztd_sticker tmp_stks[ZTD_MSG_MAX_STKS];
					int n_s = msg_parse_stickers(m->stickers_json, tmp_stks, ZTD_MSG_MAX_STKS);
					if (n_s > 0) {
						mv->stks = malloc((size_t)n_s * sizeof(*mv->stks));
						if (mv->stks) {
							memcpy(mv->stks, tmp_stks, (size_t)n_s * sizeof(*mv->stks));
							mv->n_stks = n_s;
						}
					}
				}
				{
					struct ztd_reaction tmp_reacts[ZTD_MSG_MAX_REACTS];
					int n_r = msg_parse_reactions(m->reactions_json, tmp_reacts, ZTD_MSG_MAX_REACTS);
					if (n_r > 0) {
						mv->reacts = malloc((size_t)n_r * sizeof(*mv->reacts));
						if (mv->reacts) {
							memcpy(mv->reacts, tmp_reacts, (size_t)n_r * sizeof(*mv->reacts));
							mv->n_reacts = n_r;
						}
					}
				}
				mv->n_embeds = 0;
				mv->embeds = NULL;
				if (m->embeds_json[0] && strcmp(m->embeds_json, "[]") != 0) {
					int ne = ui_embed_parse_json(m->embeds_json, &mv->embeds);
					if (ne > 0 && mv->embeds) {
						mv->n_embeds = ne;
					} else {
						if (mv->embeds) ui_embed_free_array(mv->embeds, 0);
						mv->embeds = NULL;
						mv->n_embeds = 0;
					}
				}
				format_system_msg_view(mv, m, cfg.user_id);
				bool fn_inline = g_app.fake_nitro.enabled && g_app.fake_nitro.render_inline;
				bool fn_solo_emoji = false;
				if (fn_inline && !mv->is_system_msg) {
					const char *ts = m->content;
					while (*ts && isspace((unsigned char)*ts)) ts++;
					const char *te = ts + strlen(ts);
					while (te > ts && isspace((unsigned char)te[-1])) te--;
					size_t tlen = (size_t)(te - ts);
					bool has_ws = false;
					for (size_t ti = 0; ti < tlen; ti++) {
						if (isspace((unsigned char)ts[ti])) { has_ws = true; break; }
					}
					if (!has_ws && tlen > 0 && tlen < 512) {
						char trimmed[512];
						memcpy(trimmed, ts, tlen);
						trimmed[tlen] = '\0';
						bool is_stk = false, anim = false;
						uint64_t sid = 0;
						int sz = 0;
						if (fake_nitro_parse_media_url(trimmed, &is_stk, &sid, &anim, &sz)) {
							if (is_stk && mv->n_stks == 0) {
								mv->stks = calloc(1, sizeof(*mv->stks));
								if (mv->stks) {
									snprintf(mv->stks[0].id, sizeof(mv->stks[0].id), "%llu", (unsigned long long)sid);
									mv->stks[0].format_type = anim ? 4 : 1;
									mv->n_stks = 1;
									mv->hide_raw_content = true;
									if (mv->embeds) {
										ui_embed_free_array(mv->embeds, mv->n_embeds);
										mv->embeds = NULL;
										mv->n_embeds = 0;
									}
								}
							} else if (!is_stk) {
								fn_solo_emoji = true;
							}
						}
					}
				}
				if (!(mv->n_stks == 1 && mv->hide_raw_content)) {
					mv->hide_raw_content = (mv->is_system_msg || fn_solo_emoji) ? false : ui_embed_should_hide_content(m->content, mv->embeds, mv->n_embeds);
				}

				uint64_t h = 14695981039346656037ULL;
				h = fnv1a_cstr(h, m->id, sizeof(m->id));
				h = fnv1a_cstr(h, m->author_name, sizeof(m->author_name));
				h = fnv1a_cstr(h, m->author_avatar, sizeof(m->author_avatar));
				h = fnv1a_cstr(h, m->content, sizeof(m->content));
				h = fnv1a_cstr(h, m->edited_at, sizeof(m->edited_at));
				h = fnv1a_cstr(h, m->reply_preview, sizeof(m->reply_preview));
				h = fnv1a_bytes(h, &m->flags, sizeof(m->flags));
				h = fnv1a_bytes(h, &m->msg_type, sizeof(m->msg_type));
				h = fnv1a_cstr(h, m->call_ended_ts, sizeof(m->call_ended_ts));
				h = fnv1a_cstr(h, m->call_participants_json, sizeof(m->call_participants_json));
				h = fnv1a_bytes(h, &m->is_forwarded, sizeof(m->is_forwarded));
				h = fnv1a_cstr(h, m->forward_ts, sizeof(m->forward_ts));
				h = fnv1a_cstr(h, m->attachments_json, sizeof(m->attachments_json));
				h = fnv1a_cstr(h, m->stickers_json, sizeof(m->stickers_json));
				h = fnv1a_cstr(h, m->reactions_json, sizeof(m->reactions_json));
				h = fnv1a_cstr(h, m->embeds_json, sizeof(m->embeds_json));
				h = fnv1a_cstr(h, cfg.user_id, sizeof(cfg.user_id));
				h = fnv1a_bytes(h, &g_app.fake_nitro.enabled, sizeof(g_app.fake_nitro.enabled));
				h = fnv1a_bytes(h, &g_app.fake_nitro.render_inline, sizeof(g_app.fake_nitro.render_inline));
				h = fnv1a_bytes(h, &g_app.fake_nitro.emoji_size, sizeof(g_app.fake_nitro.emoji_size));
				mv->content_hash = h;

				shape_msg_view(mv, cfg.user_id, vw, s->layout_scale, &res);
				if (s->y_top && s->y_bottom) {
					s->y_top[i] = y;
					y += mv->layout_h;
					s->y_bottom[i] = y;
				}
			}
			s->total_h = y;
			s->oldest_snowflake = s->msgs[0].snowflake;
			s->newest_snowflake = s->msgs[count - 1].snowflake;
			if (!db_has_older && s->oldest_snowflake > 0) {
				db_has_older = (store_count_older_messages(channel_id, s->oldest_snowflake) > 0);
			}
			if (!win_tail && s->newest_snowflake > 0) {
				struct ztd_message probe;
				s->has_newer = (store_get_messages_after(channel_id, s->newest_snowflake, &probe, 1) > 0);
			}
		} else {
			free(s->y_top);
			free(s->y_bottom);
			s->y_top = NULL;
			s->y_bottom = NULL;
		}
	}
	s->has_older = db_has_older || (count > 0 && !s->history_reached_start);
	free(raw);
	if (cap >= 32) malloc_trim(0);
	return s;
}

static void drain_db_ops(struct db_op *ops, int count) {
	if (count <= 0) return;
	if (count > 1) store_begin_tx();
	for (int i = 0; i < count; i++) {
		if (ops[i].kind == OP_RECENT_EMOJI) {
			store_recent_emoji_bump(ops[i].a, ops[i].b, ops[i].c, ops[i].animated);
		} else if (ops[i].kind == OP_CLEAR_UNREAD) {
			store_channel_clear_unread(ops[i].a);
		} else if (ops[i].kind == OP_MENTIONS_READ) {
			store_mentions_mark_read();
		}
	}
	if (count > 1) store_commit_tx();
}

static struct timespec ms_to_timespec(uint64_t monotonic_ms) {
	struct timespec ts;
	ts.tv_sec = (time_t)(monotonic_ms / 1000ULL);
	ts.tv_nsec = (long)((monotonic_ms % 1000ULL) * 1000000ULL);
	return ts;
}

static void *snap_worker(void *arg) {
	(void)arg;
	struct db_op local_ops[MAX_DB_OPS];
	for (;;) {
		bool do_lists = false;
		bool do_chat = false;
		bool do_config = false;
		bool older_req = false;
		uint64_t older_before_sf = 0;
		bool newer_req = false;
		uint64_t newer_after_sf = 0;
		int n_ops = 0;
		char ch[32] = "";
		char gid[32] = "";
		int vw = 450;
		int sc = 1;
		int limit = ZTD_CHAT_WIN_INIT;
		bool win_tail = true;
		uint64_t win_upper_sf = 0;

		pthread_mutex_lock(&g_work_lock);
		for (;;) {
			if (g_stop) break;
			uint64_t now = platform_now_ms();
			bool has_snap_dirty = g_lists_dirty || g_presence_dirty || g_chat_dirty || g_has_older_req || g_has_newer_req;
			bool cfg_due = g_config_dirty && now >= g_config_due_ms;

			if (g_op_count > 0 || g_immediate || g_chat_urgent || cfg_due) break;
			if (has_snap_dirty) {
				uint64_t deadline = g_dirty_since_ms + COALESCE_MS;
				if (now >= deadline) break;
				struct timespec ts = ms_to_timespec(deadline);
				pthread_cond_timedwait(&g_work_cond, &g_work_lock, &ts);
				continue;
			}
			if (g_config_dirty) {
				struct timespec ts = ms_to_timespec(g_config_due_ms);
				pthread_cond_timedwait(&g_work_cond, &g_work_lock, &ts);
				continue;
			}
			pthread_cond_wait(&g_work_cond, &g_work_lock);
		}

		if (g_op_count > 0) {
			while (g_op_count > 0 && n_ops < MAX_DB_OPS) {
				local_ops[n_ops++] = g_db_ops[g_op_head];
				g_op_head = (g_op_head + 1) % MAX_DB_OPS;
				g_op_count--;
			}
		}

		if (g_stop) {
			pthread_mutex_unlock(&g_work_lock);
			if (n_ops > 0) drain_db_ops(local_ops, n_ops);
			break;
		}

		if (g_lists_dirty || g_presence_dirty) {
			do_lists = true;
			g_lists_dirty = false;
			g_presence_dirty = false;
			snprintf(gid, sizeof(gid), "%.31s", g_active_guild);
		}
		if (g_has_older_req) {
			g_has_older_req = false;
			if (strcmp(g_older_channel, g_active_channel) == 0) {
				older_req = true;
				older_before_sf = g_older_before_sf;
				do_chat = true;
			}
		}
		if (g_has_newer_req) {
			g_has_newer_req = false;
			if (strcmp(g_newer_channel, g_active_channel) == 0 && !g_win_tail) {
				newer_req = true;
				newer_after_sf = g_newer_after_sf;
				do_chat = true;
			}
		}
		if (g_chat_dirty || g_chat_urgent) {
			do_chat = true;
			g_chat_dirty = false;
			g_chat_urgent = false;
		}
		if (do_chat) {
			snprintf(ch, sizeof(ch), "%.31s", g_active_channel);
			snprintf(gid, sizeof(gid), "%.31s", g_active_guild);
			vw = g_viewport_w_pt;
			sc = g_viewport_scale;
			limit = g_chat_limit;
			win_tail = g_win_tail;
			win_upper_sf = g_win_upper_sf;
		}
		g_immediate = false;
		g_dirty_since_ms = 0;

		uint64_t now = platform_now_ms();
		if (g_config_dirty && now >= g_config_due_ms) {
			g_config_dirty = false;
			do_config = true;
		}
		pthread_mutex_unlock(&g_work_lock);

		if (n_ops > 0) drain_db_ops(local_ops, n_ops);

		if (older_req && ch[0]) {
			uint64_t bsf = older_before_sf;
			struct ztd_chat_snap *cur = async_snap_acquire_chat();
			if (bsf == 0 && cur && strcmp(cur->channel_id, ch) == 0) {
				bsf = cur->oldest_snowflake;
			}
			int older_in_db = (bsf > 0) ? store_count_older_messages(ch, bsf) : 0;
			if (older_in_db == 0 && bsf > 0 &&
			    !rest_channel_history_reached_start(ch) &&
			    !rest_channel_history_loading(ch)) {
				char oldest_id[32];
				snprintf(oldest_id, sizeof(oldest_id), "%llu", (unsigned long long)bsf);
				rest_fetch_messages_before_async(ch, oldest_id, 50);
			}
			pthread_mutex_lock(&g_work_lock);
			if (strcmp(ch, g_active_channel) == 0) {
				if (g_chat_limit < ZTD_CHAT_WIN_MAX) {
					g_chat_limit += ZTD_CHAT_WIN_STEP;
					if (g_chat_limit > ZTD_CHAT_WIN_MAX) g_chat_limit = ZTD_CHAT_WIN_MAX;
				} else if (older_in_db > 0 && cur && strcmp(cur->channel_id, ch) == 0 &&
				           cur->count > ZTD_CHAT_WIN_SLIDE) {
					int keep_last = cur->count - ZTD_CHAT_WIN_SLIDE - 1;
					g_win_upper_sf = cur->msgs[keep_last].snowflake;
					g_win_tail = false;
				}
				limit = g_chat_limit;
				win_tail = g_win_tail;
				win_upper_sf = g_win_upper_sf;
			}
			pthread_mutex_unlock(&g_work_lock);
			async_snap_release_chat(cur);
		}
		if (newer_req && ch[0] && newer_after_sf > 0) {
			struct ztd_message *nb = calloc(ZTD_CHAT_WIN_SLIDE + 1, sizeof(*nb));
			if (nb) {
				int ng = store_get_messages_after(ch, newer_after_sf, nb, ZTD_CHAT_WIN_SLIDE + 1);
				pthread_mutex_lock(&g_work_lock);
				if (strcmp(ch, g_active_channel) == 0) {
					if (ng <= ZTD_CHAT_WIN_SLIDE) {
						g_win_tail = true;
						g_win_upper_sf = 0;
					} else {
						g_win_upper_sf = nb[ZTD_CHAT_WIN_SLIDE - 1].snowflake;
						g_win_tail = false;
					}
					win_tail = g_win_tail;
					win_upper_sf = g_win_upper_sf;
				}
				pthread_mutex_unlock(&g_work_lock);
				free(nb);
			}
		}

		bool published = false;
		if (do_lists) {
			struct ztd_lists_snap *ls = build_lists_snap(gid);
			if (ls) {
				publish_lists(ls);
				published = true;
			}
		}
		if (do_chat && ch[0]) {
			struct ztd_chat_snap *cs = build_chat_snap(ch, gid, limit, win_tail, win_upper_sf, vw, sc);
			if (cs) {
				publish_chat(cs);
				published = true;
			}
		}
		if (do_config) config_flush_now();
		if (published) store_wake_ui();
	}

	return NULL;
}

void async_snap_init(void) {
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	if (g_started) {
		pthread_mutex_unlock(&g_work_lock);
		return;
	}
	g_stop = false;
	g_lists_dirty = true;
	g_dirty_since_ms = platform_now_ms();
	if (pthread_create(&g_worker, NULL, snap_worker, NULL) == 0) {
		g_started = true;
	}
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_shutdown(void) {
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	bool was_started = g_started;
	g_stop = true;
	pthread_cond_broadcast(&g_work_cond);
	pthread_mutex_unlock(&g_work_lock);

	if (was_started) {
		pthread_join(g_worker, NULL);
		pthread_mutex_lock(&g_work_lock);
		g_started = false;
		pthread_mutex_unlock(&g_work_lock);
	}

	struct db_op rem[MAX_DB_OPS];
	int n = 0;
	bool flush_cfg = false;
	pthread_mutex_lock(&g_work_lock);
	while (g_op_count > 0 && n < MAX_DB_OPS) {
		rem[n++] = g_db_ops[g_op_head];
		g_op_head = (g_op_head + 1) % MAX_DB_OPS;
		g_op_count--;
	}
	if (g_config_dirty) {
		g_config_dirty = false;
		flush_cfg = true;
	}
	pthread_mutex_unlock(&g_work_lock);

	if (n > 0) drain_db_ops(rem, n);
	if (flush_cfg) config_flush_now();

	publish_lists(NULL);
	publish_chat(NULL);
}

void async_snap_trim_idle(void) {
	char active_ch[32];
	pthread_mutex_lock(&g_work_lock);
	snprintf(active_ch, sizeof(active_ch), "%.31s", g_active_channel);
	pthread_mutex_unlock(&g_work_lock);

	struct ztd_chat_snap *cur = async_snap_acquire_chat();
	if (cur) {
		bool stale = (!active_ch[0] || strcmp(cur->channel_id, active_ch) != 0);
		if (stale) {
			struct ztd_chat_snap *expected = cur;
			if (atomic_compare_exchange_strong_explicit(&g_pub_chat, &expected, NULL,
					memory_order_seq_cst, memory_order_relaxed)) {
				async_snap_release_chat(cur);
			}
		}
		async_snap_release_chat(cur);
	}
	malloc_trim(0);
}

void async_snap_set_active_channel(const char *channel_id, int viewport_w_pt, int scale) {
	const char *cid = channel_id ? channel_id : "";
	int vw = viewport_w_pt > 0 ? viewport_w_pt : 450;
	int sc = scale > 0 ? scale : 1;
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	bool id_changed = (strcmp(g_active_channel, cid) != 0);
	bool changed = id_changed || (g_viewport_w_pt != vw) || (g_viewport_scale != sc);
	if (id_changed) {
		g_chat_limit = ZTD_CHAT_WIN_INIT;
		g_win_tail = true;
		g_win_upper_sf = 0;
		g_has_older_req = false;
		g_older_before_sf = 0;
		g_has_newer_req = false;
		g_newer_after_sf = 0;
	}
	snprintf(g_active_channel, sizeof(g_active_channel), "%.31s", cid);
	g_viewport_w_pt = vw;
	g_viewport_scale = sc;
	if (changed && cid[0]) {
		g_chat_dirty = true;
		g_chat_urgent = true;
		if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
		if (g_started) pthread_cond_signal(&g_work_cond);
	}
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_set_active_guild(const char *guild_id) {
	const char *gid = guild_id ? guild_id : "";
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	if (strcmp(g_active_guild, gid) != 0) {
		snprintf(g_active_guild, sizeof(g_active_guild), "%.31s", gid);
		g_lists_dirty = true;
		if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
		if (g_started) pthread_cond_signal(&g_work_cond);
	}
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_request_older_messages(const char *channel_id, uint64_t before_snowflake) {
	if (!channel_id || !channel_id[0]) return;
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	if (strcmp(channel_id, g_active_channel) == 0) {
		snprintf(g_older_channel, sizeof(g_older_channel), "%.31s", channel_id);
		g_older_before_sf = before_snowflake;
		g_has_older_req = true;
		g_chat_urgent = true;
		if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
		if (g_started) pthread_cond_signal(&g_work_cond);
	}
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_request_newer_messages(const char *channel_id, uint64_t after_snowflake) {
	if (!channel_id || !channel_id[0] || after_snowflake == 0) return;
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	if (strcmp(channel_id, g_active_channel) == 0 && !g_win_tail) {
		snprintf(g_newer_channel, sizeof(g_newer_channel), "%.31s", channel_id);
		g_newer_after_sf = after_snowflake;
		g_has_newer_req = true;
		g_chat_urgent = true;
		if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
		if (g_started) pthread_cond_signal(&g_work_cond);
	}
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_notify_lists_dirty(void) {
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	g_lists_dirty = true;
	if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
	if (g_started) pthread_cond_signal(&g_work_cond);
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_notify_chat_dirty(const char *channel_id) {
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	if (!g_active_channel[0]) {
		pthread_mutex_unlock(&g_work_lock);
		return;
	}
	if (!channel_id || !channel_id[0] || strcmp(channel_id, g_active_channel) == 0) {
		g_chat_dirty = true;
		if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
		if (g_started) pthread_cond_signal(&g_work_cond);
	}
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_request_media_reconcile(const char *channel_id) {
	async_snap_notify_chat_dirty(channel_id);
}

void async_snap_notify_presence_dirty(void) {
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	g_presence_dirty = true;
	if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
	if (g_started) pthread_cond_signal(&g_work_cond);
	pthread_mutex_unlock(&g_work_lock);
}

void async_snap_publish_immediate(const char *channel_id_or_null) {
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	g_immediate = true;
	if (!channel_id_or_null || channel_id_or_null[0] == '\0') {
		g_lists_dirty = true;
	} else {
		if (!g_active_channel[0]) {
			snprintf(g_active_channel, sizeof(g_active_channel), "%.31s", channel_id_or_null);
		}
		if (strcmp(g_active_channel, channel_id_or_null) == 0) {
			g_chat_dirty = true;
			g_chat_urgent = true;
		}
	}
	if (g_dirty_since_ms == 0) g_dirty_since_ms = platform_now_ms();
	if (g_started) pthread_cond_signal(&g_work_cond);
	pthread_mutex_unlock(&g_work_lock);
}

static void enqueue_db_op(int kind, const char *a, const char *b, const char *c, int animated) {
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	if (g_op_count >= MAX_DB_OPS) {
		g_op_head = (g_op_head + 1) % MAX_DB_OPS;
		g_op_count--;
	}
	struct db_op *op = &g_db_ops[g_op_tail];
	op->kind = kind;
	snprintf(op->a, sizeof(op->a), "%.127s", a ? a : "");
	snprintf(op->b, sizeof(op->b), "%.63s", b ? b : "");
	snprintf(op->c, sizeof(op->c), "%.31s", c ? c : "");
	op->animated = animated;
	g_op_tail = (g_op_tail + 1) % MAX_DB_OPS;
	g_op_count++;
	if (g_started) pthread_cond_signal(&g_work_cond);
	pthread_mutex_unlock(&g_work_lock);
}

void async_db_recent_emoji_bump(const char *key, const char *display, const char *emoji_id, int animated) {
	if (!key || !key[0]) return;
	enqueue_db_op(OP_RECENT_EMOJI, key, display, emoji_id, animated);
}

void async_db_channel_clear_unread(const char *channel_id) {
	if (!channel_id || !channel_id[0]) return;
	enqueue_db_op(OP_CLEAR_UNREAD, channel_id, NULL, NULL, 0);
}

void async_db_mentions_mark_read(void) {
	enqueue_db_op(OP_MENTIONS_READ, NULL, NULL, NULL, 0);
}

void async_config_save_deferred(void) {
	uint64_t now = platform_now_ms();
	pthread_mutex_lock(&g_work_lock);
	ensure_cond_locked();
	if (!g_config_dirty) {
		g_config_dirty = true;
		g_config_due_ms = now + CONFIG_FLUSH_MS;
		if (g_started) pthread_cond_signal(&g_work_cond);
	}
	pthread_mutex_unlock(&g_work_lock);
}
