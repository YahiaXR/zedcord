#include "ztdiscord.h"

#include <ctype.h>
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <curl/curl.h>

#define MAX_RL_BUCKETS 48
#define MAX_CH_STATES 64
#define MAX_PROFILE_CACHE 16
#define PROFILE_CACHE_TTL_MS (5ULL * 60ULL * 1000ULL)
#define REST_WORKERS 2
#define REST_QUEUE_CAP 64
#define API_BASE "https://discord.com/api/v10"

struct rl_route {
	char route[96];
	char bucket[96];
	uint64_t last_used;
};

struct rl_bucket {
	char bucket[96];
	int remaining;
	uint64_t reset_ms;
	uint64_t last_used;
};

struct mem_buf {
	char *data;
	size_t len;
	size_t cap;
};

struct ch_state_entry {
	char id[32];
	int state;
	char msg[160];
	uint64_t last_used;
};

struct rl_hdr_state {
	char bucket[96];
	int remaining;
	double reset_after;
	double retry_after;
	bool has_remaining;
	bool has_reset;
};

enum rest_job_kind {
	RJ_NONE = 0,
	RJ_BOOTSTRAP,
	RJ_MY_PROFILE,
	RJ_GUILD_CHANNELS,
	RJ_FORUM_THREADS,
	RJ_MESSAGES,
	RJ_MESSAGES_BEFORE,
	RJ_SEND,
	RJ_EDIT,
	RJ_DELETE,
	RJ_STICKER,
	RJ_REACTION,
	RJ_STICKER_REFRESH,
	RJ_FRECENCY,
	RJ_USER_PROFILE,
	RJ_HYDRATE_DMS,
	RJ_INVITE_FETCH,
	RJ_INVITE_ACCEPT,
	RJ_MENTIONS_FETCH,
	RJ_PIN_MSG,
	RJ_OPEN_DM,
};

struct rest_job {
	int kind;
	char ch[32];
	char mid[32];
	char val[ZTD_MAX_COMPOSER];
	char eid[32];
	int animated;
	bool burst;
	bool add;
};

static pthread_mutex_t g_cs_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ch_state_entry g_ch_states[MAX_CH_STATES];
static int g_n_ch_states = 0;

struct ch_history_entry {
	char id[32];
	bool loading;
	bool reached_start;
	uint64_t retry_after_ms;
	uint64_t last_used;
};

static pthread_mutex_t g_hist_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ch_history_entry g_hist_states[MAX_CH_STATES];
static int g_n_hist_states = 0;

static pthread_mutex_t g_rl_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rl_route g_routes[MAX_RL_BUCKETS];
static int g_n_routes = 0;
static struct rl_bucket g_buckets[MAX_RL_BUCKETS];
static int g_n_buckets = 0;
static _Atomic uint64_t g_lru_clock = 1;
static char g_super_props[1024];

static pthread_mutex_t g_share_locks[CURL_LOCK_DATA_LAST];
static CURLSH *g_curl_share = NULL;
static pthread_key_t g_tls_curl_key;
static pthread_once_t g_tls_once = PTHREAD_ONCE_INIT;

static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pool_cond = PTHREAD_COND_INITIALIZER;
static struct rest_job g_queue[REST_QUEUE_CAP];
static int g_q_head = 0;
static int g_q_tail = 0;
static int g_q_count = 0;
static struct rest_job g_active[REST_WORKERS];
static pthread_t g_workers[REST_WORKERS];
static bool g_pool_started = false;
static bool g_pool_stop = false;
static _Atomic bool g_stop_flag = false;

static _Atomic(struct ztd_sticker_snap *) g_sticker_snap = NULL;
static _Atomic int g_sticker_in_acq = 0;
static pthread_mutex_t g_sticker_pub_lock = PTHREAD_MUTEX_INITIALIZER;

static _Atomic(struct ztd_fav_gifs_snap *) g_fav_gifs_snap = NULL;
static _Atomic int g_fav_gifs_in_acq = 0;
static pthread_mutex_t g_fav_gifs_pub_lock = PTHREAD_MUTEX_INITIALIZER;

struct profile_cache_entry {
	bool used;
	uint64_t lru_tick;
	struct ztd_user_profile prof;
};

static pthread_mutex_t g_prof_lock = PTHREAD_MUTEX_INITIALIZER;
static struct profile_cache_entry g_prof_cache[MAX_PROFILE_CACHE];
static _Atomic bool g_hydrating_dms = false;

#define MAX_INVITE_CACHE 64

struct invite_cache_entry {
	bool used;
	bool in_flight;
	bool pending_jump;
	uint64_t lru_tick;
	struct invite_card_data data;
};

static pthread_mutex_t g_inv_lock = PTHREAD_MUTEX_INITIALIZER;
static struct invite_cache_entry g_inv_cache[MAX_INVITE_CACHE];

static bool enqueue_job(const struct rest_job *j);
static void rebuild_sticker_snap(void);
static void hydrate_dm_previews_run(void);
static void rest_fetch_invite_run(const char *code);
static void rest_accept_invite_run(const char *code);
static void rest_fetch_mentions_run(void);
static void rest_pin_message_run(const char *channel_id, const char *msg_id, bool pin);
static void rest_open_dm_run(const char *user_id, const char *display_name);

static size_t rjson_append_raw(char *dst, size_t cap, size_t pos, const char *lit) {
	size_t n = strlen(lit);
	if (pos >= cap || n >= cap - pos) return pos;
	memcpy(dst + pos, lit, n);
	pos += n;
	dst[pos] = '\0';
	return pos;
}

static size_t rjson_append_str(char *dst, size_t cap, size_t pos, const char *s) {
	if (pos + 2 >= cap) return pos;
	dst[pos++] = '"';
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p && pos + 8 < cap; p++) {
		unsigned char c = *p;
		if (c == '"' || c == '\\') { dst[pos++] = '\\'; dst[pos++] = (char)c; }
		else if (c == '\b') { dst[pos++] = '\\'; dst[pos++] = 'b'; }
		else if (c == '\f') { dst[pos++] = '\\'; dst[pos++] = 'f'; }
		else if (c == '\n') { dst[pos++] = '\\'; dst[pos++] = 'n'; }
		else if (c == '\r') { dst[pos++] = '\\'; dst[pos++] = 'r'; }
		else if (c == '\t') { dst[pos++] = '\\'; dst[pos++] = 't'; }
		else if (c < 0x20) pos += (size_t)snprintf(dst + pos, cap - pos, "\\u%04x", c);
		else dst[pos++] = (char)c;
	}
	if (pos + 1 < cap) dst[pos++] = '"';
	dst[pos] = '\0';
	return pos;
}

static void share_lock_cb(CURL *handle, curl_lock_data data, curl_lock_access access, void *userptr) {
	(void)handle; (void)access; (void)userptr;
	if ((int)data >= 0 && (int)data < CURL_LOCK_DATA_LAST) pthread_mutex_lock(&g_share_locks[data]);
}

static void share_unlock_cb(CURL *handle, curl_lock_data data, void *userptr) {
	(void)handle; (void)userptr;
	if ((int)data >= 0 && (int)data < CURL_LOCK_DATA_LAST) pthread_mutex_unlock(&g_share_locks[data]);
}

static void tls_curl_dtor(void *ptr) {
	if (ptr) curl_easy_cleanup((CURL *)ptr);
}

static void tls_key_init(void) {
	pthread_key_create(&g_tls_curl_key, tls_curl_dtor);
}

static CURL *get_thread_curl(void) {
	pthread_once(&g_tls_once, tls_key_init);
	CURL *c = pthread_getspecific(g_tls_curl_key);
	if (!c) {
		c = curl_easy_init();
		if (c) {
			curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
			pthread_setspecific(g_tls_curl_key, c);
		}
	}
	return c;
}

static void set_ch_state(const char *channel_id, int state, const char *msg) {
	if (!channel_id || !channel_id[0]) return;
	pthread_mutex_lock(&g_cs_lock);
	uint64_t tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed) + 1;
	int slot = -1;
	uint64_t oldest = UINT64_MAX;
	int oldest_slot = 0;
	for (int i = 0; i < g_n_ch_states; i++) {
		if (strcmp(g_ch_states[i].id, channel_id) == 0) { slot = i; break; }
		if (g_ch_states[i].last_used < oldest) { oldest = g_ch_states[i].last_used; oldest_slot = i; }
	}
	if (slot < 0) slot = (g_n_ch_states < MAX_CH_STATES) ? g_n_ch_states++ : oldest_slot;
	snprintf(g_ch_states[slot].id, sizeof(g_ch_states[slot].id), "%.31s", channel_id);
	g_ch_states[slot].state = state;
	g_ch_states[slot].last_used = tick;
	snprintf(g_ch_states[slot].msg, sizeof(g_ch_states[slot].msg), "%s", msg ? msg : "");
	pthread_mutex_unlock(&g_cs_lock);
}

int rest_get_channel_state(const char *channel_id, char *msg_out, size_t msg_n) {
	if (!channel_id || !channel_id[0]) return CH_STATE_UNKNOWN;
	int st = CH_STATE_UNKNOWN;
	pthread_mutex_lock(&g_cs_lock);
	for (int i = 0; i < g_n_ch_states; i++) {
		if (strcmp(g_ch_states[i].id, channel_id) == 0) {
			st = g_ch_states[i].state;
			g_ch_states[i].last_used = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed) + 1;
			if (msg_out && msg_n > 0) snprintf(msg_out, msg_n, "%s", g_ch_states[i].msg);
			break;
		}
	}
	pthread_mutex_unlock(&g_cs_lock);
	return st;
}

static size_t write_cb(void *ptr, size_t size, size_t nmemb, void *ud) {
	size_t add = size * nmemb;
	struct mem_buf *mb = ud;
	if (mb->len + add > 16u * 1024u * 1024u) return 0;
	if (mb->len + add + 1 > mb->cap) {
		size_t ncap = mb->cap ? mb->cap * 2 : 16384;
		while (ncap < mb->len + add + 1) ncap *= 2;
		if (ncap > 16u * 1024u * 1024u + 1) ncap = 16u * 1024u * 1024u + 1;
		char *np = realloc(mb->data, ncap);
		if (!np) return 0;
		mb->data = np;
		mb->cap = ncap;
	}
	memcpy(mb->data + mb->len, ptr, add);
	mb->len += add;
	mb->data[mb->len] = '\0';
	return add;
}

static size_t hdr_cb(char *buf, size_t size, size_t nitems, void *ud) {
	size_t total = size * nitems;
	struct rl_hdr_state *st = ud;
	if (total < 4 || total > 512) return total;
	char line[516];
	memcpy(line, buf, total);
	line[total] = '\0';
	line[strcspn(line, "\r\n")] = '\0';
	char *colon = strchr(line, ':');
	if (!colon) return total;
	*colon = '\0';
	char *val = colon + 1;
	while (*val == ' ' || *val == '\t') val++;
	if (strcasecmp(line, "x-ratelimit-bucket") == 0) {
		snprintf(st->bucket, sizeof(st->bucket), "%.95s", val);
	} else if (strcasecmp(line, "x-ratelimit-remaining") == 0) {
		st->remaining = atoi(val);
		st->has_remaining = true;
	} else if (strcasecmp(line, "x-ratelimit-reset-after") == 0) {
		st->reset_after = atof(val);
		st->has_reset = true;
	} else if (strcasecmp(line, "retry-after") == 0) {
		st->retry_after = atof(val);
	}
	return total;
}

static void rl_wait_route(const char *route) {
	uint64_t wait_ms = 0;
	uint64_t now = platform_now_ms();
	pthread_mutex_lock(&g_rl_lock);
	uint64_t tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed) + 1;
	const char *bname = NULL;
	for (int i = 0; i < g_n_routes; i++) {
		if (strcmp(g_routes[i].route, route) == 0) {
			g_routes[i].last_used = tick;
			bname = g_routes[i].bucket;
			break;
		}
	}
	if (bname) {
		for (int i = 0; i < g_n_buckets; i++) {
			if (strcmp(g_buckets[i].bucket, bname) == 0) {
				g_buckets[i].last_used = tick;
				if (g_buckets[i].remaining <= 0 && g_buckets[i].reset_ms > now) {
					wait_ms = g_buckets[i].reset_ms - now;
					if (wait_ms > 10000) wait_ms = 10000;
				} else if (g_buckets[i].remaining > 0) {
					g_buckets[i].remaining--;
				}
				break;
			}
		}
	}
	pthread_mutex_unlock(&g_rl_lock);
	if (wait_ms > 0) usleep((useconds_t)(wait_ms * 1000u));
}

static void rl_update_route(const char *route, const struct rl_hdr_state *st) {
	if (!st->bucket[0]) return;
	uint64_t now = platform_now_ms();
	pthread_mutex_lock(&g_rl_lock);
	uint64_t tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed) + 1;
	int ridx = -1;
	uint64_t r_oldest = UINT64_MAX;
	int r_evict = 0;
	for (int i = 0; i < g_n_routes; i++) {
		if (strcmp(g_routes[i].route, route) == 0) { ridx = i; break; }
		if (g_routes[i].last_used < r_oldest) { r_oldest = g_routes[i].last_used; r_evict = i; }
	}
	if (ridx < 0) ridx = (g_n_routes < MAX_RL_BUCKETS) ? g_n_routes++ : r_evict;
	snprintf(g_routes[ridx].route, sizeof(g_routes[ridx].route), "%.95s", route);
	snprintf(g_routes[ridx].bucket, sizeof(g_routes[ridx].bucket), "%.95s", st->bucket);
	g_routes[ridx].last_used = tick;

	int bidx = -1;
	uint64_t b_oldest = UINT64_MAX;
	int b_evict = 0;
	for (int i = 0; i < g_n_buckets; i++) {
		if (strcmp(g_buckets[i].bucket, st->bucket) == 0) { bidx = i; break; }
		if (g_buckets[i].last_used < b_oldest) { b_oldest = g_buckets[i].last_used; b_evict = i; }
	}
	if (bidx < 0) bidx = (g_n_buckets < MAX_RL_BUCKETS) ? g_n_buckets++ : b_evict;
	snprintf(g_buckets[bidx].bucket, sizeof(g_buckets[bidx].bucket), "%.95s", st->bucket);
	if (st->has_remaining) g_buckets[bidx].remaining = st->remaining;
	if (st->has_reset) g_buckets[bidx].reset_ms = now + (uint64_t)(st->reset_after * 1000.0) + 50;
	g_buckets[bidx].last_used = tick;
	pthread_mutex_unlock(&g_rl_lock);
}

static char *api_request_err(const char *method, const char *path, const char *route_key, const char *body,
	bool use_auth, long *code_out, size_t *len_out, char *err_out, size_t err_n) {
	struct ztd_config cfg = config_snapshot();
	if (use_auth && !cfg.token[0]) return NULL;
	char url[512];
	snprintf(url, sizeof(url), "%s%s", API_BASE, path);
	if (err_out && err_n > 0) err_out[0] = '\0';
	if (len_out) *len_out = 0;

	for (int attempt = 0; attempt < 4; attempt++) {
		rl_wait_route(route_key);
		CURL *c = get_thread_curl();
		if (!c) return NULL;
		curl_easy_reset(c);
		struct mem_buf mb = { NULL, 0, 0 };
		struct rl_hdr_state hdrs;
		memset(&hdrs, 0, sizeof(hdrs));
		struct curl_slist *list = NULL;
		list = curl_slist_append(list, "Accept: */*");
		list = curl_slist_append(list, "Accept-Language: en-US,en;q=0.9");
		list = curl_slist_append(list, "Origin: https://discord.com");
		list = curl_slist_append(list, "Referer: https://discord.com/channels/@me");
		if (g_super_props[0]) {
			char sp[1100];
			snprintf(sp, sizeof(sp), "X-Super-Properties: %s", g_super_props);
			list = curl_slist_append(list, sp);
		}
		if (use_auth && cfg.token[0]) {
			char auth[300];
			snprintf(auth, sizeof(auth), "Authorization: %s", cfg.token);
			list = curl_slist_append(list, auth);
		}
		if (body) list = curl_slist_append(list, "Content-Type: application/json");

		if (g_curl_share) curl_easy_setopt(c, CURLOPT_SHARE, g_curl_share);
		curl_easy_setopt(c, CURLOPT_URL, url);
		curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
		curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
		curl_easy_setopt(c, CURLOPT_USERAGENT, ZTD_WEB_UA);
		curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_cb);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, &mb);
		curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, hdr_cb);
		curl_easy_setopt(c, CURLOPT_HEADERDATA, &hdrs);
		curl_easy_setopt(c, CURLOPT_TIMEOUT, 25L);
		curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
		curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
		if (body) curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);

		CURLcode rc = curl_easy_perform(c);
		long code = 0;
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
		curl_slist_free_all(list);
		rl_update_route(route_key, &hdrs);
		if (code_out) *code_out = code;

		if (rc == CURLE_OK && code == 429) {
			double wait_s = hdrs.retry_after > 0 ? hdrs.retry_after : 1.0;
			if (mb.data && mb.len > 0) {
				const char *p = mb.data, *end = mb.data + mb.len, *k = NULL;
				size_t kl = 0;
				struct jscan_val v;
				while (jscan_obj_next(&p, end, &k, &kl, &v)) {
					if (jscan_key_eq(k, kl, "retry_after")) {
						double dv = jscan_f64(&v, 0.0);
						if (dv > 0.0) wait_s = dv;
					}
				}
			}
			fprintf(stderr, "[zedcord:rest] 429 %s %s retry_after=%.2fs\n", method, path, wait_s);
			free(mb.data);
			if (wait_s > 10.0) wait_s = 10.0;
			usleep((useconds_t)((wait_s + 0.15) * 1000000.0));
			continue;
		}
		if (rc != CURLE_OK || code < 200 || code >= 300) {
			const char *b = (mb.data && mb.data[0]) ? mb.data : curl_easy_strerror(rc);
			fprintf(stderr, "[zedcord:rest] %s %s -> HTTP %ld (rc=%d) body=%.300s\n", method, path, code, (int)rc, b ? b : "");
			if (err_out && err_n > 0) {
				if (code == 413 || (b && strstr(b, "40005"))) {
					snprintf(err_out, err_n, "File too large for Discord upload limit");
				} else {
					snprintf(err_out, err_n, "HTTP %ld: %.120s", code, b ? b : "error");
				}
			}
			free(mb.data);
			return NULL;
		}
		if (len_out) *len_out = mb.len;
		return mb.data ? mb.data : strdup("");
	}
	if (err_out && err_n > 0) snprintf(err_out, err_n, "Rate limited (429)");
	return NULL;
}

static char *api_request(const char *method, const char *path, const char *route_key, const char *body,
	bool use_auth, long *code_out, size_t *len_out) {
	return api_request_err(method, path, route_key, body, use_auth, code_out, len_out, NULL, 0);
}

static bool fetch_messages_before_impl(const char *channel_id, const char *oldest_msg_id, int limit, bool pre_locked_loading);

static bool job_dup_matches(const struct rest_job *a, const struct rest_job *b) {
	if (a->kind != b->kind) return false;
	if (a->kind == RJ_MESSAGES || a->kind == RJ_MESSAGES_BEFORE || a->kind == RJ_GUILD_CHANNELS)
		return strcmp(a->ch, b->ch) == 0;
	if (a->kind == RJ_FORUM_THREADS || a->kind == RJ_USER_PROFILE)
		return strcmp(a->ch, b->ch) == 0 && strcmp(a->mid, b->mid) == 0;
	if (a->kind == RJ_INVITE_FETCH || a->kind == RJ_INVITE_ACCEPT || a->kind == RJ_OPEN_DM)
		return strcmp(a->ch, b->ch) == 0;
	if (a->kind == RJ_BOOTSTRAP || a->kind == RJ_MY_PROFILE ||
	    a->kind == RJ_STICKER_REFRESH || a->kind == RJ_FRECENCY || a->kind == RJ_HYDRATE_DMS ||
	    a->kind == RJ_MENTIONS_FETCH)
		return true;
	return false;
}

static void execute_job(const struct rest_job *j) {
	switch (j->kind) {
	case RJ_BOOTSTRAP:
		rest_fetch_me();
		rest_fetch_my_profile();
		rest_fetch_dms();
		rest_fetch_guilds();
		rest_fetch_relationships();
		rest_fetch_sticker_packs();
		rest_fetch_frecency_settings();
		if (!perf_auto_active()) rest_hydrate_dm_previews_async();
		break;
	case RJ_MY_PROFILE:
		rest_fetch_my_profile();
		break;
	case RJ_GUILD_CHANNELS:
		rest_fetch_guild_channels(j->ch);
		break;
	case RJ_FORUM_THREADS:
		rest_fetch_forum_threads(j->ch, j->mid);
		break;
	case RJ_MESSAGES:
		rest_fetch_messages(j->ch, NULL, 50);
		break;
	case RJ_MESSAGES_BEFORE:
		fetch_messages_before_impl(j->ch, j->mid, j->animated > 0 ? j->animated : 50, true);
		break;
	case RJ_SEND:
		rest_send_message(j->ch, j->val, j->mid);
		break;
	case RJ_EDIT:
		rest_edit_message(j->ch, j->mid, j->val);
		break;
	case RJ_DELETE:
		rest_delete_message(j->ch, j->mid);
		break;
	case RJ_STICKER: {
		const char *sids[1] = { j->val };
		rest_send_message_ex(j->ch, "", j->mid, 0, NULL, 0, sids, 1);
		break;
	}
	case RJ_REACTION: {
		struct ztd_reaction r;
		memset(&r, 0, sizeof(r));
		snprintf(r.name, sizeof(r.name), "%.63s", j->val);
		snprintf(r.id, sizeof(r.id), "%.31s", j->eid);
		r.animated = j->animated;
		rest_reaction_toggle(j->ch, j->mid, &r, j->burst, j->add);
		break;
	}
	case RJ_STICKER_REFRESH:
		rebuild_sticker_snap();
		store_wake_ui();
		break;
	case RJ_FRECENCY:
		rest_fetch_frecency_settings();
		break;
	case RJ_USER_PROFILE:
		rest_fetch_user_profile(j->mid, j->ch, NULL);
		break;
	case RJ_HYDRATE_DMS:
		hydrate_dm_previews_run();
		break;
	case RJ_INVITE_FETCH:
		rest_fetch_invite_run(j->ch);
		break;
	case RJ_INVITE_ACCEPT:
		rest_accept_invite_run(j->ch);
		break;
	case RJ_MENTIONS_FETCH:
		rest_fetch_mentions_run();
		break;
	case RJ_PIN_MSG:
		rest_pin_message_run(j->ch, j->mid, j->add);
		break;
	case RJ_OPEN_DM:
		rest_open_dm_run(j->ch, j->val);
		break;
	default:
		break;
	}
}

static void *rest_worker(void *arg) {
	int idx = (int)(uintptr_t)arg;
	for (;;) {
		struct rest_job j;
		pthread_mutex_lock(&g_pool_lock);
		while (g_q_count == 0 && !g_pool_stop) pthread_cond_wait(&g_pool_cond, &g_pool_lock);
		if (g_pool_stop && g_q_count == 0) {
			g_active[idx].kind = RJ_NONE;
			pthread_mutex_unlock(&g_pool_lock);
			break;
		}
		j = g_queue[g_q_head];
		g_q_head = (g_q_head + 1) % REST_QUEUE_CAP;
		g_q_count--;
		g_active[idx] = j;
		pthread_mutex_unlock(&g_pool_lock);

		execute_job(&j);

		pthread_mutex_lock(&g_pool_lock);
		g_active[idx].kind = RJ_NONE;
		pthread_mutex_unlock(&g_pool_lock);
	}
	return NULL;
}

static bool enqueue_job(const struct rest_job *j) {
	pthread_mutex_lock(&g_pool_lock);
	if (g_pool_stop || !g_pool_started) {
		pthread_mutex_unlock(&g_pool_lock);
		return false;
	}
	if (j->kind == RJ_MESSAGES || j->kind == RJ_GUILD_CHANNELS ||
	    j->kind == RJ_FORUM_THREADS || j->kind == RJ_BOOTSTRAP || j->kind == RJ_MY_PROFILE ||
	    j->kind == RJ_STICKER_REFRESH || j->kind == RJ_FRECENCY ||
	    j->kind == RJ_USER_PROFILE || j->kind == RJ_HYDRATE_DMS) {
		for (int i = 0; i < REST_WORKERS; i++) {
			if (job_dup_matches(&g_active[i], j)) { pthread_mutex_unlock(&g_pool_lock); return false; }
		}
		for (int i = 0; i < g_q_count; i++) {
			int qidx = (g_q_head + i) % REST_QUEUE_CAP;
			if (job_dup_matches(&g_queue[qidx], j)) { pthread_mutex_unlock(&g_pool_lock); return false; }
		}
	}
	if (g_q_count >= REST_QUEUE_CAP) { pthread_mutex_unlock(&g_pool_lock); return false; }
	g_queue[g_q_tail] = *j;
	g_q_tail = (g_q_tail + 1) % REST_QUEUE_CAP;
	g_q_count++;
	pthread_cond_signal(&g_pool_cond);
	pthread_mutex_unlock(&g_pool_lock);
	return true;
}

static void free_sticker_snap(struct ztd_sticker_snap *s) {
	if (!s) return;
	free(s->items);
	free(s);
}

static void publish_sticker_snap(struct ztd_sticker_snap *next) {
	pthread_mutex_lock(&g_sticker_pub_lock);
	struct ztd_sticker_snap *old = atomic_exchange_explicit(&g_sticker_snap, next, memory_order_seq_cst);
	if (old) {
		while (atomic_load_explicit(&g_sticker_in_acq, memory_order_seq_cst) > 0) sched_yield();
		rest_release_stickers_snap(old);
	}
	pthread_mutex_unlock(&g_sticker_pub_lock);
}

static void free_fav_gifs_snap(struct ztd_fav_gifs_snap *s) {
	if (!s) return;
	free(s->items);
	free(s);
}

static void publish_fav_gifs_snap(struct ztd_fav_gifs_snap *next) {
	pthread_mutex_lock(&g_fav_gifs_pub_lock);
	struct ztd_fav_gifs_snap *old = atomic_exchange_explicit(&g_fav_gifs_snap, next, memory_order_seq_cst);
	if (old) {
		while (atomic_load_explicit(&g_fav_gifs_in_acq, memory_order_seq_cst) > 0) sched_yield();
		rest_release_fav_gifs_snap(old);
	}
	pthread_mutex_unlock(&g_fav_gifs_pub_lock);
}

void rest_init(void) {
	platform_build_super_properties(g_super_props, sizeof(g_super_props));
	pthread_mutex_lock(&g_pool_lock);
	if (g_pool_started) { pthread_mutex_unlock(&g_pool_lock); return; }
	for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) pthread_mutex_init(&g_share_locks[i], NULL);
	g_curl_share = curl_share_init();
	if (g_curl_share) {
		curl_share_setopt(g_curl_share, CURLSHOPT_LOCKFUNC, share_lock_cb);
		curl_share_setopt(g_curl_share, CURLSHOPT_UNLOCKFUNC, share_unlock_cb);
		curl_share_setopt(g_curl_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
		curl_share_setopt(g_curl_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
	}
	g_pool_stop = false;
	atomic_store_explicit(&g_stop_flag, false, memory_order_release);
	g_q_head = g_q_tail = g_q_count = 0;
	memset(g_active, 0, sizeof(g_active));
	g_pool_started = true;
	for (int i = 0; i < REST_WORKERS; i++) {
		pthread_create(&g_workers[i], NULL, rest_worker, (void *)(uintptr_t)i);
	}
	pthread_mutex_unlock(&g_pool_lock);
}

void rest_shutdown(void) {
	pthread_mutex_lock(&g_pool_lock);
	if (!g_pool_started) { pthread_mutex_unlock(&g_pool_lock); return; }
	g_pool_stop = true;
	atomic_store_explicit(&g_stop_flag, true, memory_order_release);
	g_q_head = g_q_tail = g_q_count = 0;
	pthread_cond_broadcast(&g_pool_cond);
	pthread_mutex_unlock(&g_pool_lock);

	for (int i = 0; i < REST_WORKERS; i++) pthread_join(g_workers[i], NULL);

	publish_sticker_snap(NULL);
	publish_fav_gifs_snap(NULL);

	pthread_mutex_lock(&g_pool_lock);
	g_pool_started = false;
	if (g_curl_share) {
		curl_share_cleanup(g_curl_share);
		g_curl_share = NULL;
	}
	for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) pthread_mutex_destroy(&g_share_locks[i]);
	pthread_mutex_unlock(&g_pool_lock);

	pthread_once(&g_tls_once, tls_key_init);
	CURL *c = pthread_getspecific(g_tls_curl_key);
	if (c) {
		curl_easy_cleanup(c);
		pthread_setspecific(g_tls_curl_key, NULL);
	}
}

static void parse_user_slice(const struct jscan_val *u, char *id, size_t id_n,
	char *uname, size_t un_n, char *gname, size_t gn_n, char *av, size_t av_n) {
	if (!u || u->type != 'o') return;
	const char *p = u->ptr, *end = u->ptr + u->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (id && jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, id, id_n);
		else if (uname && jscan_key_eq(k, kl, "username")) jscan_str_unescape(&v, uname, un_n);
		else if (gname && jscan_key_eq(k, kl, "global_name")) jscan_str_unescape(&v, gname, gn_n);
		else if (av && jscan_key_eq(k, kl, "avatar")) jscan_str_unescape(&v, av, av_n);
	}
}

static void parse_clan_tag_slice(const struct jscan_val *pg, char *tag, size_t tag_n, bool allow_empty) {
	if (!pg || pg->type != 'o') return;
	const char *p = pg->ptr, *end = pg->ptr + pg->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "tag")) {
			char tmp[32];
			jscan_str_unescape(&v, tmp, sizeof(tmp));
			if (allow_empty || tmp[0]) {
				if (tag_n > 0) snprintf(tag, tag_n, "%.*s", (int)(tag_n - 1), tmp);
			}
		}
	}
}

bool rest_remote_auth_login(const char *ticket, char *enc_token_out, size_t out_n) {
	if (!ticket || !ticket[0]) return false;
	char body[1024];
	size_t pos = 0;
	pos = rjson_append_raw(body, sizeof(body), pos, "{\"ticket\":");
	pos = rjson_append_str(body, sizeof(body), pos, ticket);
	pos = rjson_append_raw(body, sizeof(body), pos, "}");
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("POST", "/users/@me/remote-auth/login", "POST:/remote-auth/login", body, false, &code, &rlen);
	if (!resp) return false;
	bool ok = false;
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "encrypted_token")) {
			jscan_str_unescape(&v, enc_token_out, out_n);
			if (enc_token_out[0]) ok = true;
		}
	}
	free(resp);
	return ok;
}

bool rest_fetch_me(void) {
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/users/@me", "GET:/users/@me", NULL, true, &code, &rlen);
	if (!resp) return false;
	struct ztd_config cfg = config_snapshot();
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	bool saw_obj = false;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		saw_obj = true;
		if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, cfg.user_id, sizeof(cfg.user_id));
		else if (jscan_key_eq(k, kl, "username")) jscan_str_unescape(&v, cfg.username, sizeof(cfg.username));
		else if (jscan_key_eq(k, kl, "global_name")) jscan_str_unescape(&v, cfg.global_name, sizeof(cfg.global_name));
		else if (jscan_key_eq(k, kl, "avatar")) jscan_str_unescape(&v, cfg.avatar, sizeof(cfg.avatar));
		else if (jscan_key_eq(k, kl, "premium_type")) cfg.premium_type = (int)jscan_i64(&v, cfg.premium_type);
		else if (jscan_key_eq(k, kl, "bio")) {
			char bio[512];
			jscan_str_unescape(&v, bio, sizeof(bio));
			if (bio[0]) snprintf(cfg.bio, sizeof(cfg.bio), "%s", bio);
		} else if ((jscan_key_eq(k, kl, "primary_guild") || jscan_key_eq(k, kl, "clan")) && v.type == 'o') {
			parse_clan_tag_slice(&v, cfg.clan_tag, sizeof(cfg.clan_tag), false);
		}
	}
	free(resp);
	if (!saw_obj) return false;
	config_set(&cfg);
	async_config_save_deferred();
	struct ztd_user u;
	memset(&u, 0, sizeof(u));
	snprintf(u.id, sizeof(u.id), "%s", cfg.user_id);
	snprintf(u.username, sizeof(u.username), "%s", cfg.username);
	snprintf(u.global_name, sizeof(u.global_name), "%s", cfg.global_name);
	snprintf(u.avatar, sizeof(u.avatar), "%s", cfg.avatar);
	snprintf(u.status, sizeof(u.status), "%s", cfg.status[0] ? cfg.status : "online");
	store_upsert_user(&u);
	async_snap_notify_lists_dirty();
	store_wake_ui();
	return true;
}

bool rest_fetch_my_profile(void) {
	struct ztd_config cfg = config_snapshot();
	if (!cfg.user_id[0]) {
		if (!rest_fetch_me()) return false;
		cfg = config_snapshot();
	}
	if (!cfg.user_id[0]) return false;
	char path[160];
	snprintf(path, sizeof(path), "/users/%s/profile?with_mutual_guilds=false", cfg.user_id);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", path, "GET:/users/profile", NULL, true, &code, &rlen);
	if (!resp) return false;
	cfg = config_snapshot();
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	bool saw_obj = false;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		saw_obj = true;
		if (jscan_key_eq(k, kl, "user_profile") && v.type == 'o') {
			const char *up = v.ptr, *uend = v.ptr + v.len, *uk = NULL;
			size_t ukl = 0;
			struct jscan_val uv;
			while (jscan_obj_next(&up, uend, &uk, &ukl, &uv)) {
				if (jscan_key_eq(uk, ukl, "bio")) jscan_str_unescape(&uv, cfg.bio, sizeof(cfg.bio));
				else if (jscan_key_eq(uk, ukl, "pronouns")) jscan_str_unescape(&uv, cfg.pronouns, sizeof(cfg.pronouns));
			}
		} else if (jscan_key_eq(k, kl, "user") && v.type == 'o') {
			const char *up = v.ptr, *uend = v.ptr + v.len, *uk = NULL;
			size_t ukl = 0;
			struct jscan_val uv;
			while (jscan_obj_next(&up, uend, &uk, &ukl, &uv)) {
				if (jscan_key_eq(uk, ukl, "global_name")) {
					char gn[96];
					jscan_str_unescape(&uv, gn, sizeof(gn));
					if (gn[0]) snprintf(cfg.global_name, sizeof(cfg.global_name), "%s", gn);
				} else if ((jscan_key_eq(uk, ukl, "primary_guild") || jscan_key_eq(uk, ukl, "clan")) && uv.type == 'o') {
					parse_clan_tag_slice(&uv, cfg.clan_tag, sizeof(cfg.clan_tag), true);
				}
			}
		}
	}
	free(resp);
	if (!saw_obj) return false;
	config_set(&cfg);
	async_config_save_deferred();
	store_bump_revision();
	return true;
}

bool rest_patch_me(const char *global_name, const char *bio, const char *pronouns, char *err_out, size_t err_n) {
	if (err_out && err_n > 0) err_out[0] = '\0';
	bool ok = true;
	if (global_name) {
		char body[512];
		size_t pos = 0;
		pos = rjson_append_raw(body, sizeof(body), pos, "{\"global_name\":");
		pos = rjson_append_str(body, sizeof(body), pos, global_name);
		pos = rjson_append_raw(body, sizeof(body), pos, "}");
		long code = 0;
		char *resp = api_request_err("PATCH", "/users/@me", "PATCH:/users/@me", body, true, &code, NULL, err_out, err_n);
		if (resp) {
			free(resp);
			struct ztd_config cfg = config_snapshot();
			snprintf(cfg.global_name, sizeof(cfg.global_name), "%s", global_name);
			config_set(&cfg);
			async_config_save_deferred();
		} else ok = false;
	}
	if (bio || pronouns) {
		char body[2048];
		size_t pos = 0;
		pos = rjson_append_raw(body, sizeof(body), pos, "{");
		bool first = true;
		if (bio) {
			pos = rjson_append_raw(body, sizeof(body), pos, "\"bio\":");
			pos = rjson_append_str(body, sizeof(body), pos, bio);
			first = false;
		}
		if (pronouns) {
			if (!first) pos = rjson_append_raw(body, sizeof(body), pos, ",");
			pos = rjson_append_raw(body, sizeof(body), pos, "\"pronouns\":");
			pos = rjson_append_str(body, sizeof(body), pos, pronouns);
		}
		pos = rjson_append_raw(body, sizeof(body), pos, "}");
		long code = 0;
		char *resp = api_request_err("PATCH", "/users/@me/profile", "PATCH:/users/@me/profile", body, true, &code, NULL, err_out, err_n);
		if (resp) {
			free(resp);
			struct ztd_config cfg = config_snapshot();
			if (bio) snprintf(cfg.bio, sizeof(cfg.bio), "%s", bio);
			if (pronouns) snprintf(cfg.pronouns, sizeof(cfg.pronouns), "%s", pronouns);
			config_set(&cfg);
			async_config_save_deferred();
		} else ok = false;
	}
	store_bump_revision();
	return ok;
}

bool rest_patch_custom_status(const char *status, const char *custom_text) {
	char body[1024];
	size_t pos = 0;
	pos = rjson_append_raw(body, sizeof(body), pos, "{");
	bool first = true;
	if (status && status[0]) {
		pos = rjson_append_raw(body, sizeof(body), pos, "\"status\":");
		pos = rjson_append_str(body, sizeof(body), pos, status);
		first = false;
	}
	if (!first) pos = rjson_append_raw(body, sizeof(body), pos, ",");
	if (custom_text && custom_text[0]) {
		pos = rjson_append_raw(body, sizeof(body), pos, "\"custom_status\":{\"text\":");
		pos = rjson_append_str(body, sizeof(body), pos, custom_text);
		pos = rjson_append_raw(body, sizeof(body), pos, "}");
	} else {
		pos = rjson_append_raw(body, sizeof(body), pos, "\"custom_status\":null");
	}
	pos = rjson_append_raw(body, sizeof(body), pos, "}");
	long code = 0;
	char *resp = api_request("PATCH", "/users/@me/settings", "PATCH:/users/@me/settings", body, true, &code, NULL);
	if (resp) { free(resp); return true; }
	return false;
}

static void ingest_channel_slice(const struct jscan_val *ch, const char *guild_id) {
	if (!ch || ch->type != 'o') return;
	struct ztd_channel c;
	memset(&c, 0, sizeof(c));
	struct ztd_user r0_user;
	memset(&r0_user, 0, sizeof(r0_user));
	int recip_count = 0;

	char ow_json[4096];
	ow_json[0] = '\0';
	const char *p = ch->ptr, *end = ch->ptr + ch->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, c.id, sizeof(c.id));
		else if (jscan_key_eq(k, kl, "guild_id")) jscan_str_unescape(&v, c.guild_id, sizeof(c.guild_id));
		else if (jscan_key_eq(k, kl, "parent_id")) jscan_str_unescape(&v, c.parent_id, sizeof(c.parent_id));
		else if (jscan_key_eq(k, kl, "type")) c.type = (int)jscan_i64(&v, 0);
		else if (jscan_key_eq(k, kl, "name")) jscan_str_unescape(&v, c.name, sizeof(c.name));
		else if (jscan_key_eq(k, kl, "topic")) jscan_str_unescape(&v, c.topic, sizeof(c.topic));
		else if (jscan_key_eq(k, kl, "position")) c.position = (int)jscan_i64(&v, 0);
		else if (jscan_key_eq(k, kl, "flags")) c.flags = (uint32_t)jscan_i64(&v, 0);
		else if (jscan_key_eq(k, kl, "permission_overwrites") && v.type == 'a') {
			jscan_raw_copy(&v, ow_json, sizeof(ow_json));
		}
		else if (jscan_key_eq(k, kl, "last_message_id")) jscan_str_unescape(&v, c.last_message_id, sizeof(c.last_message_id));
		else if (jscan_key_eq(k, kl, "recipients") && v.type == 'a') {
			const char *rp = v.ptr, *rend = v.ptr + v.len;
			struct jscan_val r;
			while (jscan_arr_next(&rp, rend, &r)) {
				if (recip_count == 0 && r.type == 'o') {
					parse_user_slice(&r, r0_user.id, sizeof(r0_user.id), r0_user.username, sizeof(r0_user.username),
						r0_user.global_name, sizeof(r0_user.global_name), r0_user.avatar, sizeof(r0_user.avatar));
				}
				recip_count++;
			}
		}
	}
	if (!c.id[0]) return;
	if (!c.guild_id[0] && guild_id && guild_id[0]) snprintf(c.guild_id, sizeof(c.guild_id), "%s", guild_id);
	c.updated_at = (int64_t)snowflake_to_u64(c.last_message_id);
	if (recip_count > 0) {
		snprintf(c.recipient_id, sizeof(c.recipient_id), "%s", r0_user.id);
		display_name_pick(r0_user.global_name, r0_user.username, c.recipient_name, sizeof(c.recipient_name));
		snprintf(c.recipient_avatar, sizeof(c.recipient_avatar), "%s", r0_user.avatar);
		if (!c.name[0]) {
			if (recip_count == 1) snprintf(c.name, sizeof(c.name), "%s", c.recipient_name);
			else snprintf(c.name, sizeof(c.name), "%s +%d", c.recipient_name, recip_count - 1);
		}
		if (r0_user.id[0]) store_upsert_user(&r0_user);
	}
	store_upsert_channel(&c);
	if (ow_json[0]) store_set_channel_overwrites(c.id, c.flags, ow_json);
}

bool rest_fetch_dms(void) {
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/users/@me/channels", "GET:/users/@me/channels", NULL, true, &code, &rlen);
	if (!resp) return false;
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end || *p != '[') { free(resp); return false; }
	struct jscan_val ch;
	store_begin_tx();
	while (jscan_arr_next(&p, end, &ch)) ingest_channel_slice(&ch, "");
	store_commit_tx();
	free(resp);
	async_snap_notify_lists_dirty();
	store_wake_ui();
	return true;
}

bool rest_fetch_guilds(void) {
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/users/@me/guilds", "GET:/users/@me/guilds", NULL, true, &code, &rlen);
	if (!resp) return false;
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end || *p != '[') { free(resp); return false; }
	struct jscan_val jo;
	int pos = 0;
	store_begin_tx();
	while (jscan_arr_next(&p, end, &jo)) {
		if (jo.type != 'o') continue;
		struct ztd_guild g;
		memset(&g, 0, sizeof(g));
		g.position = pos++;
		const char *op = jo.ptr, *oend = jo.ptr + jo.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, g.id, sizeof(g.id));
			else if (jscan_key_eq(k, kl, "name")) jscan_str_unescape(&v, g.name, sizeof(g.name));
			else if (jscan_key_eq(k, kl, "icon")) jscan_str_unescape(&v, g.icon, sizeof(g.icon));
		}
		if (g.id[0]) store_upsert_guild(&g);
	}
	store_commit_tx();
	free(resp);
	async_snap_notify_lists_dirty();
	store_wake_ui();
	return true;
}

bool rest_fetch_guild_channels(const char *guild_id) {
	if (!guild_id || !guild_id[0]) return false;
	char path[128], route[96];
	snprintf(path, sizeof(path), "/guilds/%s/channels", guild_id);
	snprintf(route, sizeof(route), "GET:/guilds/%s/channels", guild_id);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", path, route, NULL, true, &code, &rlen);
	if (!resp) return false;
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end || *p != '[') { free(resp); return false; }
	struct jscan_val ch;
	store_begin_tx();
	while (jscan_arr_next(&p, end, &ch)) ingest_channel_slice(&ch, guild_id);
	store_commit_tx();
	free(resp);
	malloc_trim(0);
	async_snap_notify_lists_dirty();
	store_wake_ui();
	return true;
}

bool rest_fetch_relationships(void) {
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/users/@me/relationships", "GET:/users/@me/relationships", NULL, true, &code, &rlen);
	if (!resp) return false;
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end || *p != '[') { free(resp); return false; }
	struct jscan_val rel;
	store_begin_tx();
	while (jscan_arr_next(&p, end, &rel)) {
		if (rel.type != 'o') continue;
		int rtype = 0;
		struct jscan_val ju = {0};
		const char *op = rel.ptr, *oend = rel.ptr + rel.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "type")) rtype = (int)jscan_i64(&v, 0);
			else if (jscan_key_eq(k, kl, "user") && v.type == 'o') ju = v;
		}
		if (rtype != 1 || !ju.ptr) continue;
		struct ztd_user u;
		memset(&u, 0, sizeof(u));
		parse_user_slice(&ju, u.id, sizeof(u.id), u.username, sizeof(u.username),
			u.global_name, sizeof(u.global_name), u.avatar, sizeof(u.avatar));
		u.is_friend = 1;
		if (u.id[0]) store_upsert_user(&u);
	}
	store_commit_tx();
	free(resp);
	async_snap_notify_lists_dirty();
	store_wake_ui();
	return true;
}

static bool ingest_threads_resp(const char *resp, size_t rlen, const char *guild_id) {
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	bool any = false;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "threads") && v.type == 'a') {
			const char *ap = v.ptr, *aend = v.ptr + v.len;
			struct jscan_val ch;
			store_begin_tx();
			while (jscan_arr_next(&ap, aend, &ch)) ingest_channel_slice(&ch, guild_id);
			store_commit_tx();
			any = true;
		}
	}
	return any;
}

bool rest_fetch_forum_threads(const char *guild_id, const char *channel_id) {
	bool any = false;
	long code = 0;
	size_t rlen = 0;
	if (guild_id && guild_id[0]) {
		char path[128], route[96];
		snprintf(path, sizeof(path), "/guilds/%s/threads/active", guild_id);
		snprintf(route, sizeof(route), "GET:/guilds/%s/threads", guild_id);
		char *resp = api_request("GET", path, route, NULL, true, &code, &rlen);
		if (resp) {
			if (ingest_threads_resp(resp, rlen, guild_id)) any = true;
			free(resp);
		}
	}
	if (channel_id && channel_id[0]) {
		char path[160], route[96];
		snprintf(path, sizeof(path), "/channels/%s/threads/archived/public?limit=50", channel_id);
		snprintf(route, sizeof(route), "GET:/channels/%s/threads", channel_id);
		char *resp = api_request("GET", path, route, NULL, true, &code, &rlen);
		if (resp) {
			if (ingest_threads_resp(resp, rlen, guild_id)) any = true;
			free(resp);
		}
	}
	if (any) {
		async_snap_notify_lists_dirty();
		store_wake_ui();
	}
	return any;
}

static void compact_attachments_slice(const struct jscan_val *arr, char *out, size_t cap) {
	out[0] = '\0';
	if (!arr || arr->type != 'a' || cap < 4) return;
	const char *ap = arr->ptr, *aend = arr->ptr + arr->len;
	struct jscan_val elem;
	size_t pos = 0;
	out[pos++] = '[';
	out[pos] = '\0';
	int count = 0;
	while (count < 8 && jscan_arr_next(&ap, aend, &elem)) {
		if (elem.type != 'o') continue;
		char id[32] = "", fn[160] = "", ct[96] = "", url[512] = "", pu[512] = "", wf[512] = "";
		int64_t sz = 0;
		int w = 0, h = 0;
		double dur = 0.0;
		bool has_sz = false, has_w = false, has_h = false, has_dur = false;
		const char *op = elem.ptr, *oend = elem.ptr + elem.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, id, sizeof(id));
			else if (jscan_key_eq(k, kl, "filename")) jscan_str_unescape(&v, fn, sizeof(fn));
			else if (jscan_key_eq(k, kl, "content_type")) jscan_str_unescape(&v, ct, sizeof(ct));
			else if (jscan_key_eq(k, kl, "url")) jscan_str_unescape(&v, url, sizeof(url));
			else if (jscan_key_eq(k, kl, "proxy_url")) jscan_str_unescape(&v, pu, sizeof(pu));
			else if (jscan_key_eq(k, kl, "waveform")) jscan_str_unescape(&v, wf, sizeof(wf));
			else if (jscan_key_eq(k, kl, "size")) { sz = jscan_i64(&v, 0); has_sz = true; }
			else if (jscan_key_eq(k, kl, "width")) { w = (int)jscan_i64(&v, 0); has_w = true; }
			else if (jscan_key_eq(k, kl, "height")) { h = (int)jscan_i64(&v, 0); has_h = true; }
			else if (jscan_key_eq(k, kl, "duration_secs")) { dur = jscan_f64(&v, 0.0); has_dur = true; }
		}
		if (count > 0 && pos + 2 < cap) { out[pos++] = ','; out[pos] = '\0'; }
		size_t save = pos;
		pos = rjson_append_raw(out, cap, pos, "{\"id\":");
		pos = rjson_append_str(out, cap, pos, id);
		pos = rjson_append_raw(out, cap, pos, ",\"filename\":");
		pos = rjson_append_str(out, cap, pos, fn);
		if (ct[0]) {
			pos = rjson_append_raw(out, cap, pos, ",\"content_type\":");
			pos = rjson_append_str(out, cap, pos, ct);
		}
		pos = rjson_append_raw(out, cap, pos, ",\"url\":");
		pos = rjson_append_str(out, cap, pos, url);
		if (pu[0]) {
			pos = rjson_append_raw(out, cap, pos, ",\"proxy_url\":");
			pos = rjson_append_str(out, cap, pos, pu);
		}
		char nbuf[64];
		if (has_sz) { snprintf(nbuf, sizeof(nbuf), ",\"size\":%lld", (long long)sz); pos = rjson_append_raw(out, cap, pos, nbuf); }
		if (has_w) { snprintf(nbuf, sizeof(nbuf), ",\"width\":%d", w); pos = rjson_append_raw(out, cap, pos, nbuf); }
		if (has_h) { snprintf(nbuf, sizeof(nbuf), ",\"height\":%d", h); pos = rjson_append_raw(out, cap, pos, nbuf); }
		if (has_dur) { snprintf(nbuf, sizeof(nbuf), ",\"duration_secs\":%.3f", dur); pos = rjson_append_raw(out, cap, pos, nbuf); }
		if (wf[0]) {
			pos = rjson_append_raw(out, cap, pos, ",\"waveform\":");
			pos = rjson_append_str(out, cap, pos, wf);
		}
		if (pos + 2 >= cap) {
			pos = save;
			if (count > 0 && pos > 1 && out[pos - 1] == ',') pos--;
			out[pos] = '\0';
			break;
		}
		out[pos++] = '}';
		out[pos] = '\0';
		count++;
	}
	if (count == 0) { out[0] = '\0'; return; }
	if (pos + 1 < cap) { out[pos++] = ']'; out[pos] = '\0'; }
	else out[0] = '\0';
}

static size_t preview_append_char(char *dst, size_t cap, size_t pos, char c) {
	if (pos + 1 < cap) {
		dst[pos++] = c;
		dst[pos] = '\0';
	}
	return pos;
}

static size_t preview_append_str(char *dst, size_t cap, size_t pos, const char *s) {
	if (!s) return pos;
	while (*s && pos + 1 < cap) dst[pos++] = *s++;
	if (cap > 0) dst[pos < cap ? pos : cap - 1] = '\0';
	return pos;
}

static size_t collapse_single_line(const char *src, bool expand_mentions, char *out, size_t cap) {
	if (!out || cap == 0) return 0;
	out[0] = '\0';
	if (!src || !src[0]) return 0;
	size_t pos = 0;
	bool prev_sp = true;
	for (const char *p = src; *p && pos + 1 < cap; ) {
		if (expand_mentions && *p == '<') {
			const char *q = p + 1;
			char kind = 0;
			if (*q == '@') {
				q++;
				if (*q == '!') { q++; kind = 'u'; }
				else if (*q == '&') { q++; kind = 'r'; }
				else kind = 'u';
			} else if (*q == '#') {
				q++;
				kind = 'c';
			}
			if (kind) {
				const char *dstart = q;
				while (*q >= '0' && *q <= '9') q++;
				size_t dlen = (size_t)(q - dstart);
				if (dlen > 0 && dlen < 32 && *q == '>') {
					char id[32];
					memcpy(id, dstart, dlen);
					id[dlen] = '\0';
					if (kind == 'u') {
						struct ztd_user u;
						char name[96] = "";
						if (store_get_user(id, &u)) {
							display_name_pick(u.global_name, u.username, name, sizeof(name));
						}
						if (name[0]) {
							pos = preview_append_char(out, cap, pos, '@');
							pos = preview_append_str(out, cap, pos, name);
						} else {
							pos = preview_append_str(out, cap, pos, "@user");
						}
					} else if (kind == 'r') {
						pos = preview_append_str(out, cap, pos, "@role");
					} else {
						char cname[128] = "";
						if (store_get_guild_channel_name(id, cname, sizeof(cname)) && cname[0]) {
							pos = preview_append_char(out, cap, pos, '#');
							pos = preview_append_str(out, cap, pos, cname);
						} else {
							pos = preview_append_str(out, cap, pos, "#channel");
						}
					}
					prev_sp = false;
					p = q + 1;
					continue;
				}
			}
		}
		char c = *p++;
		if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
			if (!prev_sp) {
				pos = preview_append_char(out, cap, pos, ' ');
				prev_sp = true;
			}
		} else {
			pos = preview_append_char(out, cap, pos, c);
			prev_sp = false;
		}
	}
	while (pos > 0 && out[pos - 1] == ' ') pos--;
	out[pos] = '\0';
	return pos;
}

static bool json_arr_nonempty(const char *s) {
	if (!s || !s[0]) return false;
	const char *p = s;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
	if (*p != '[') return false;
	p++;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
	return *p != ']' && *p != '\0';
}

static bool filename_has_ext(const char *fn, const char *const *exts, int n) {
	if (!fn || !fn[0]) return false;
	const char *dot = strrchr(fn, '.');
	if (!dot || !dot[1]) return false;
	for (int i = 0; i < n; i++) {
		if (strcasecmp(dot, exts[i]) == 0) return true;
	}
	return false;
}

static void preview_from_embeds(const char *json, char *out, size_t cap) {
	out[0] = '\0';
	if (!json || !json[0]) return;
	const char *p = jscan_ws(json, json + strlen(json));
	const char *end = json + strlen(json);
	if (p >= end || *p != '[') return;
	struct jscan_val e0;
	if (!jscan_arr_next(&p, end, &e0) || e0.type != 'o') return;
	char type[32] = "", title[256] = "";
	const char *op = e0.ptr, *oend = e0.ptr + e0.len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "type")) jscan_str_unescape(&v, type, sizeof(type));
		else if (jscan_key_eq(k, kl, "title")) jscan_str_unescape(&v, title, sizeof(title));
	}
	if (strcmp(type, "gifv") == 0) {
		snprintf(out, cap, "GIF");
	} else if (title[0]) {
		collapse_single_line(title, false, out, cap);
		if (!out[0]) snprintf(out, cap, "Embed");
	} else {
		snprintf(out, cap, "Embed");
	}
}

static bool json_id_in_array_str(const char *arr_json, const char *id) {
	if (!arr_json || !arr_json[0] || !id || !id[0]) return false;
	char q[40];
	snprintf(q, sizeof(q), "\"%s\"", id);
	return strstr(arr_json, q) != NULL;
}

static void parse_call_obj(const struct jscan_val *obj, struct ztd_message *m, bool *has_ended, bool *has_parts) {
	if (has_ended) *has_ended = false;
	if (has_parts) *has_parts = false;
	if (!obj || obj->type != 'o' || !m) return;
	const char *cp = obj->ptr, *cend = obj->ptr + obj->len, *ck = NULL;
	size_t ckl = 0;
	struct jscan_val cv;
	while (jscan_obj_next(&cp, cend, &ck, &ckl, &cv)) {
		if (jscan_key_eq(ck, ckl, "ended_timestamp") && cv.type == 's') {
			jscan_str_unescape(&cv, m->call_ended_ts, sizeof(m->call_ended_ts));
			if (has_ended && m->call_ended_ts[0]) *has_ended = true;
		} else if (jscan_key_eq(ck, ckl, "participants") && cv.type == 'a') {
			jscan_raw_copy(&cv, m->call_participants_json, sizeof(m->call_participants_json));
			if (has_parts && m->call_participants_json[0]) *has_parts = true;
		}
	}
}

void format_msg_preview(const struct ztd_message *m, const char *self_id, bool is_group_dm, char *out, size_t out_n) {
	if (!out || out_n == 0) return;
	out[0] = '\0';
	if (!m) return;

	if (m->msg_type == 3) {
		bool ended = (m->call_ended_ts[0] != '\0' || m->call_ended_epoch > 0);
		bool participated = (self_id && self_id[0] &&
			(strcmp(m->author_id, self_id) == 0 ||
			 json_id_in_array_str(m->call_participants_json, self_id)));
		if (ended && !participated) snprintf(out, out_n, "Missed a call");
		else if (!ended) snprintf(out, out_n, "Started a call");
		else snprintf(out, out_n, "Call ended");
		return;
	}
	if (m->msg_type != 0 && !m->content[0]) {
		switch (m->msg_type) {
		case 1: snprintf(out, out_n, "Added someone to the group"); return;
		case 2: snprintf(out, out_n, "Left or removed someone"); return;
		case 4: snprintf(out, out_n, "Changed the channel name"); return;
		case 5: snprintf(out, out_n, "Changed the channel icon"); return;
		case 6: snprintf(out, out_n, "Pinned a message"); return;
		case 7: snprintf(out, out_n, "Joined the server"); return;
		case 8: case 9: case 10: case 11: snprintf(out, out_n, "Boosted the server"); return;
		case 18: snprintf(out, out_n, "Started a thread"); return;
		case 20: snprintf(out, out_n, "Used a command"); return;
		default: break;
		}
	}

	char prefix[128] = "";
	if (self_id && self_id[0] && strcmp(m->author_id, self_id) == 0) {
		snprintf(prefix, sizeof(prefix), "You: ");
	} else if (is_group_dm && m->author_name[0]) {
		char clean_author[96];
		collapse_single_line(m->author_name, false, clean_author, sizeof(clean_author));
		if (clean_author[0]) snprintf(prefix, sizeof(prefix), "%s: ", clean_author);
	}

	char body[256] = "";
	if (m->content[0]) {
		char expanded[512] = "";
		collapse_single_line(m->content, true, expanded, sizeof(expanded));
		text_spans_strip_preview(expanded, body, sizeof(body));
	}

	if (m->is_forwarded) {
		if (body[0]) {
			const char *inner = body;
			if (strncmp(inner, "[Forwarded] ", 12) == 0) inner += 12;
			else if (strcmp(inner, "[Forwarded message]") == 0) inner = "";
			char fbuf[256];
			if (inner[0] && strncmp(inner, "Forwarded:", 10) != 0 && strcmp(inner, "Forwarded message") != 0)
				snprintf(fbuf, sizeof(fbuf), "Forwarded: %s", inner);
			else if (inner[0])
				snprintf(fbuf, sizeof(fbuf), "%s", inner);
			else
				snprintf(fbuf, sizeof(fbuf), "Forwarded message");
			snprintf(body, sizeof(body), "%s", fbuf);
		} else {
			snprintf(body, sizeof(body), "Forwarded message");
		}
	} else if (!body[0]) {
		if (m->flags & ZTD_MSG_FLAG_VOICE) {
			snprintf(body, sizeof(body), "Voice message");
		} else if (json_arr_nonempty(m->stickers_json)) {
			snprintf(body, sizeof(body), "Sticker");
		} else if (json_arr_nonempty(m->attachments_json)) {
			static const char *const img_exts[] = { ".png", ".jpg", ".jpeg", ".gif", ".webp", ".avif" };
			static const char *const vid_exts[] = { ".mp4", ".mov", ".webm", ".mkv" };
			struct ztd_attachment atts[10];
			int n = msg_parse_attachments(m->attachments_json, atts, 10);
			int n_img = 0, n_vid = 0, n_other = 0;
			for (int i = 0; i < n; i++) {
				if (strncmp(atts[i].content_type, "image/", 6) == 0 ||
				    filename_has_ext(atts[i].filename, img_exts, 6)) n_img++;
				else if (strncmp(atts[i].content_type, "video/", 6) == 0 ||
				         filename_has_ext(atts[i].filename, vid_exts, 4)) n_vid++;
				else n_other++;
			}
			if (n <= 0) snprintf(body, sizeof(body), "Attachment");
			else if (n_img > 0 && n_vid == 0 && n_other == 0) {
				if (n_img == 1) snprintf(body, sizeof(body), "Photo");
				else snprintf(body, sizeof(body), "%d photos", n_img);
			} else if (n_vid > 0 && n_img == 0 && n_other == 0) {
				if (n_vid == 1) snprintf(body, sizeof(body), "Video");
				else snprintf(body, sizeof(body), "%d videos", n_vid);
			} else if (n_img > 1) {
				snprintf(body, sizeof(body), "%d photos", n_img);
			} else if (n_img == 1) {
				snprintf(body, sizeof(body), "Photo");
			} else if (n_vid > 0) {
				snprintf(body, sizeof(body), "Video");
			} else {
				snprintf(body, sizeof(body), "Attachment");
			}
		} else if (json_arr_nonempty(m->embeds_json)) {
			preview_from_embeds(m->embeds_json, body, sizeof(body));
		}
	}

	if (!body[0]) return;
	snprintf(out, out_n, "%s%s", prefix, body);
	out[out_n - 1] = '\0';
}

static void compact_embeds_slice(const struct jscan_val *arr, char *out, size_t cap) {
	out[0] = '\0';
	if (!arr || arr->type != 'a' || cap < 4) return;
	const char *ap = arr->ptr, *aend = arr->ptr + arr->len;
	struct jscan_val elem;
	size_t pos = 0;
	out[pos++] = '[';
	out[pos] = '\0';
	int count = 0;
	while (count < 10 && jscan_arr_next(&ap, aend, &elem)) {
		if (elem.type != 'o') continue;
		size_t need = (count > 0 ? 1 : 0) + elem.len + 2;
		if (pos + need > cap) break;
		if (count > 0) out[pos++] = ',';
		memcpy(out + pos, elem.ptr, elem.len);
		pos += elem.len;
		out[pos] = '\0';
		count++;
	}
	if (count == 0) { out[0] = '\0'; return; }
	if (pos + 1 < cap) { out[pos++] = ']'; out[pos] = '\0'; }
	else out[0] = '\0';
}

static void unpack_forwarded_msg(struct ztd_message *m, const struct jscan_val *msg_ref, const struct jscan_val *snaps) {
	if (msg_ref && msg_ref->type == 'o') {
		const char *rp = msg_ref->ptr, *rend = msg_ref->ptr + msg_ref->len, *rk = NULL;
		size_t rkl = 0;
		struct jscan_val rv;
		while (jscan_obj_next(&rp, rend, &rk, &rkl, &rv)) {
			if (jscan_key_eq(rk, rkl, "type") && jscan_i64(&rv, 0) == 1) {
				m->is_forwarded = 1;
				break;
			}
		}
	}
	if (!snaps || snaps->type != 'a') return;
	const char *p = snaps->ptr, *end = snaps->ptr + snaps->len;
	struct jscan_val s0;
	if (!jscan_arr_next(&p, end, &s0) || s0.type != 'o') return;
	const char *sp = s0.ptr, *send = s0.ptr + s0.len, *sk = NULL;
	size_t skl = 0;
	struct jscan_val sv;
	while (jscan_obj_next(&sp, send, &sk, &skl, &sv)) {
		if (!jscan_key_eq(sk, skl, "message") || sv.type != 'o') continue;
		m->is_forwarded = 1;
		const char *mp = sv.ptr, *mend = sv.ptr + sv.len, *mk = NULL;
		size_t mkl = 0;
		struct jscan_val mv;
		while (jscan_obj_next(&mp, mend, &mk, &mkl, &mv)) {
			if (jscan_key_eq(mk, mkl, "content") && !m->content[0]) {
				jscan_str_unescape(&mv, m->content, sizeof(m->content));
			} else if (jscan_key_eq(mk, mkl, "timestamp") && !m->forward_ts[0]) {
				jscan_str_unescape(&mv, m->forward_ts, sizeof(m->forward_ts));
			} else if (jscan_key_eq(mk, mkl, "flags")) {
				m->flags |= (int)jscan_i64(&mv, 0);
			} else if (jscan_key_eq(mk, mkl, "attachments") && mv.type == 'a' && !m->attachments_json[0]) {
				compact_attachments_slice(&mv, m->attachments_json, sizeof(m->attachments_json));
			} else if (jscan_key_eq(mk, mkl, "sticker_items") && mv.type == 'a' && !m->stickers_json[0]) {
				jscan_raw_copy(&mv, m->stickers_json, sizeof(m->stickers_json));
			} else if (jscan_key_eq(mk, mkl, "embeds") && mv.type == 'a' && !m->embeds_json[0]) {
				compact_embeds_slice(&mv, m->embeds_json, sizeof(m->embeds_json));
			}
		}
		break;
	}
}

static void extract_msg_fallback(const struct jscan_val *poll, const struct jscan_val *embeds,
	const struct jscan_val *comps, char *out, size_t n) {
	out[0] = '\0';
	if (poll && poll->type == 'o') {
		const char *op = poll->ptr, *oend = poll->ptr + poll->len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "question") && v.type == 'o') {
				const char *qp = v.ptr, *qend = v.ptr + v.len, *qk = NULL;
				size_t qkl = 0;
				struct jscan_val qv;
				while (jscan_obj_next(&qp, qend, &qk, &qkl, &qv)) {
					if (jscan_key_eq(qk, qkl, "text")) {
						char qt[512];
						jscan_str_unescape(&qv, qt, sizeof(qt));
						snprintf(out, n, "[Poll] %s", qt);
						return;
					}
				}
			}
		}
		snprintf(out, n, "[Poll]");
		return;
	}
	if (embeds && embeds->type == 'a') {
		const char *p = embeds->ptr, *end = embeds->ptr + embeds->len;
		struct jscan_val e0;
		if (jscan_arr_next(&p, end, &e0) && e0.type == 'o') {
			char t[256] = "", desc[1024] = "";
			const char *op = e0.ptr, *oend = e0.ptr + e0.len, *k = NULL;
			size_t kl = 0;
			struct jscan_val v;
			while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
				if (jscan_key_eq(k, kl, "title")) jscan_str_unescape(&v, t, sizeof(t));
				else if (jscan_key_eq(k, kl, "description")) jscan_str_unescape(&v, desc, sizeof(desc));
			}
			if (t[0] && desc[0]) snprintf(out, n, "%s\n%s", t, desc);
			else if (t[0]) snprintf(out, n, "%s", t);
			else if (desc[0]) snprintf(out, n, "%s", desc);
			else snprintf(out, n, "[Embed]");
			return;
		}
	}
	if (comps && comps->type == 'a') {
		const char *p = comps->ptr, *end = comps->ptr + comps->len;
		struct jscan_val c0;
		if (jscan_arr_next(&p, end, &c0)) snprintf(out, n, "[Interactive message]");
	}
}

static bool ingest_message_slice_out(const struct jscan_val *jm, char *id_out, size_t id_n, struct ztd_message *msg_out) {
	if (!jm || jm->type != 'o') return false;
	struct ztd_message m;
	memset(&m, 0, sizeof(m));
	struct jscan_val snaps = {0}, msg_ref = {0}, poll = {0}, embeds = {0}, comps = {0};
	const char *p = jm->ptr, *end = jm->ptr + jm->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, m.id, sizeof(m.id));
		else if (jscan_key_eq(k, kl, "channel_id")) jscan_str_unescape(&v, m.channel_id, sizeof(m.channel_id));
		else if (jscan_key_eq(k, kl, "content")) jscan_str_unescape(&v, m.content, sizeof(m.content));
		else if (jscan_key_eq(k, kl, "timestamp")) jscan_str_unescape(&v, m.timestamp, sizeof(m.timestamp));
		else if (jscan_key_eq(k, kl, "edited_timestamp")) jscan_str_unescape(&v, m.edited_at, sizeof(m.edited_at));
		else if (jscan_key_eq(k, kl, "type")) m.msg_type = (uint8_t)jscan_i64(&v, 0);
		else if (jscan_key_eq(k, kl, "call") && v.type == 'o') parse_call_obj(&v, &m, NULL, NULL);
		else if (jscan_key_eq(k, kl, "flags")) m.flags = (int)jscan_i64(&v, 0);
		else if (jscan_key_eq(k, kl, "author") && v.type == 'o') {
			char un[96] = "", gn[96] = "";
			parse_user_slice(&v, m.author_id, sizeof(m.author_id), un, sizeof(un), gn, sizeof(gn),
				m.author_avatar, sizeof(m.author_avatar));
			display_name_pick(gn, un, m.author_name, sizeof(m.author_name));
		} else if (jscan_key_eq(k, kl, "referenced_message") && v.type == 'o') {
			const char *rp = v.ptr, *rend = v.ptr + v.len, *rk = NULL;
			size_t rkl = 0;
			struct jscan_val rv;
			while (jscan_obj_next(&rp, rend, &rk, &rkl, &rv)) {
				if (jscan_key_eq(rk, rkl, "id")) jscan_str_unescape(&rv, m.reply_to_id, sizeof(m.reply_to_id));
				else if (jscan_key_eq(rk, rkl, "content")) jscan_str_unescape(&rv, m.reply_preview, sizeof(m.reply_preview));
				else if (jscan_key_eq(rk, rkl, "author") && rv.type == 'o') {
					char un[96] = "", gn[96] = "";
					parse_user_slice(&rv, NULL, 0, un, sizeof(un), gn, sizeof(gn), NULL, 0);
					display_name_pick(gn, un, m.reply_author, sizeof(m.reply_author));
				}
			}
		} else if (jscan_key_eq(k, kl, "message_reference") && v.type == 'o') {
			msg_ref = v;
		} else if (jscan_key_eq(k, kl, "attachments") && v.type == 'a') {
			compact_attachments_slice(&v, m.attachments_json, sizeof(m.attachments_json));
		} else if (jscan_key_eq(k, kl, "sticker_items") && v.type == 'a') {
			jscan_raw_copy(&v, m.stickers_json, sizeof(m.stickers_json));
		} else if (jscan_key_eq(k, kl, "reactions") && v.type == 'a') {
			jscan_raw_copy(&v, m.reactions_json, sizeof(m.reactions_json));
		} else if (jscan_key_eq(k, kl, "message_snapshots") && v.type == 'a') snaps = v;
		else if (jscan_key_eq(k, kl, "poll") && v.type == 'o') poll = v;
		else if (jscan_key_eq(k, kl, "embeds") && v.type == 'a') {
			embeds = v;
			compact_embeds_slice(&v, m.embeds_json, sizeof(m.embeds_json));
		} else if (jscan_key_eq(k, kl, "components") && v.type == 'a') comps = v;
	}
	if (!m.id[0] || !m.channel_id[0]) return false;
	unpack_forwarded_msg(&m, &msg_ref, &snaps);
	if (!m.content[0] && !m.is_forwarded && !m.attachments_json[0] && !m.stickers_json[0]) {
		extract_msg_fallback(&poll, m.embeds_json[0] ? NULL : &embeds, &comps, m.content, sizeof(m.content));
	}
	m.snowflake = snowflake_to_u64(m.id);
	store_upsert_message(&m);
	if (id_out && id_n > 0) snprintf(id_out, id_n, "%s", m.id);
	if (msg_out) *msg_out = m;
	return true;
}

static bool ingest_message_slice(const struct jscan_val *jm, char *id_out, size_t id_n) {
	return ingest_message_slice_out(jm, id_out, id_n, NULL);
}

bool rest_fetch_messages(const char *channel_id, const char *before_id, int limit) {
	if (!channel_id || !channel_id[0]) return false;
	if (limit <= 0 || limit > 100) limit = 50;
	set_ch_state(channel_id, CH_STATE_LOADING, "Loading messages...");
	char path[192], route[96], err[160];
	uint64_t bsf = (before_id && before_id[0]) ? snowflake_to_u64(before_id) : 0;
	if (bsf > 0) {
		snprintf(path, sizeof(path), "/channels/%s/messages?limit=%d&before=%llu", channel_id, limit, (unsigned long long)bsf);
	} else {
		snprintf(path, sizeof(path), "/channels/%s/messages?limit=%d", channel_id, limit);
	}
	snprintf(route, sizeof(route), "GET:/channels/%s/messages", channel_id);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request_err("GET", path, route, NULL, true, &code, &rlen, err, sizeof(err));
	if (!resp) {
		if (code == 403) set_ch_state(channel_id, CH_STATE_FORBIDDEN, "Missing Access (HTTP 403)");
		else set_ch_state(channel_id, CH_STATE_ERROR, err[0] ? err : "Failed to load messages");
		store_wake_ui();
		return false;
	}
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end || *p != '[') {
		free(resp);
		set_ch_state(channel_id, CH_STATE_ERROR, "Invalid message payload");
		store_wake_ui();
		return false;
	}
	int count = 0;
	struct ztd_message cur, newest;
	memset(&newest, 0, sizeof(newest));
	struct jscan_val jm;
	store_begin_tx();
	while (jscan_arr_next(&p, end, &jm)) {
		if (ingest_message_slice_out(&jm, NULL, 0, &cur)) {
			if (bsf == 0 && cur.snowflake >= newest.snowflake) newest = cur;
			count++;
		}
	}
	store_commit_tx();
	free(resp);
	if (bsf == 0 && newest.id[0]) {
		struct ztd_channel *dms = calloc(128, sizeof(*dms));
		if (dms) {
			int nd = store_get_dms(dms, 128);
			for (int i = 0; i < nd; i++) {
				if (strcmp(dms[i].id, channel_id) == 0) {
					struct ztd_config cfg = config_snapshot();
					char preview[160] = "";
					bool is_group_dm = (dms[i].type == 3);
					format_msg_preview(&newest, cfg.user_id, is_group_dm, preview, sizeof(preview));
					int64_t ts_ms = newest.snowflake > 0
						? (int64_t)((newest.snowflake >> 22) + 1420070400000ULL)
						: 0;
					store_update_channel_preview(channel_id, newest.author_id, preview, ts_ms, newest.id);
					break;
				}
			}
			free(dms);
		}
	}
	malloc_trim(0);
	set_ch_state(channel_id, count > 0 ? CH_STATE_OK : CH_STATE_EMPTY, count > 0 ? "" : "No messages in this channel.");
	async_snap_notify_chat_dirty(channel_id);
	store_wake_ui();
	return true;
}

static struct ch_history_entry *hist_find_or_alloc_locked(const char *channel_id) {
	uint64_t tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed) + 1;
	uint64_t oldest = UINT64_MAX;
	int oldest_slot = 0;
	for (int i = 0; i < g_n_hist_states; i++) {
		if (strcmp(g_hist_states[i].id, channel_id) == 0) {
			g_hist_states[i].last_used = tick;
			return &g_hist_states[i];
		}
		if (!g_hist_states[i].loading && g_hist_states[i].last_used < oldest) {
			oldest = g_hist_states[i].last_used;
			oldest_slot = i;
		}
	}
	int slot = (g_n_hist_states < MAX_CH_STATES) ? g_n_hist_states++ : oldest_slot;
	memset(&g_hist_states[slot], 0, sizeof(g_hist_states[slot]));
	snprintf(g_hist_states[slot].id, sizeof(g_hist_states[slot].id), "%.31s", channel_id);
	g_hist_states[slot].last_used = tick;
	return &g_hist_states[slot];
}

bool rest_channel_history_loading(const char *channel_id) {
	if (!channel_id || !channel_id[0]) return false;
	bool loading = false;
	pthread_mutex_lock(&g_hist_lock);
	for (int i = 0; i < g_n_hist_states; i++) {
		if (strcmp(g_hist_states[i].id, channel_id) == 0) {
			loading = g_hist_states[i].loading;
			break;
		}
	}
	pthread_mutex_unlock(&g_hist_lock);
	return loading;
}

bool rest_channel_history_reached_start(const char *channel_id) {
	if (!channel_id || !channel_id[0]) return false;
	bool reached = false;
	pthread_mutex_lock(&g_hist_lock);
	for (int i = 0; i < g_n_hist_states; i++) {
		if (strcmp(g_hist_states[i].id, channel_id) == 0) {
			reached = g_hist_states[i].reached_start;
			break;
		}
	}
	pthread_mutex_unlock(&g_hist_lock);
	return reached;
}

void rest_channel_history_reset(const char *channel_id) {
	if (!channel_id || !channel_id[0]) return;
	pthread_mutex_lock(&g_hist_lock);
	for (int i = 0; i < g_n_hist_states; i++) {
		if (strcmp(g_hist_states[i].id, channel_id) == 0) {
			g_hist_states[i].loading = false;
			g_hist_states[i].reached_start = false;
			g_hist_states[i].retry_after_ms = 0;
			break;
		}
	}
	pthread_mutex_unlock(&g_hist_lock);
}

static bool fetch_messages_before_impl(const char *channel_id, const char *oldest_msg_id, int limit, bool pre_locked_loading) {
	if (!channel_id || !channel_id[0] || !oldest_msg_id || !oldest_msg_id[0]) {
		if (pre_locked_loading && channel_id && channel_id[0]) {
			pthread_mutex_lock(&g_hist_lock);
			struct ch_history_entry *e = hist_find_or_alloc_locked(channel_id);
			e->loading = false;
			pthread_mutex_unlock(&g_hist_lock);
		}
		return false;
	}
	if (limit <= 0 || limit > 100) limit = 50;
	uint64_t bsf = snowflake_to_u64(oldest_msg_id);
	if (bsf == 0) {
		if (pre_locked_loading) {
			pthread_mutex_lock(&g_hist_lock);
			struct ch_history_entry *e = hist_find_or_alloc_locked(channel_id);
			e->loading = false;
			pthread_mutex_unlock(&g_hist_lock);
		}
		return false;
	}

	uint64_t now = platform_now_ms();
	pthread_mutex_lock(&g_hist_lock);
	struct ch_history_entry *e = hist_find_or_alloc_locked(channel_id);
	if ((!pre_locked_loading && e->loading) || e->reached_start || (e->retry_after_ms > 0 && now < e->retry_after_ms)) {
		if (pre_locked_loading) e->loading = false;
		pthread_mutex_unlock(&g_hist_lock);
		return false;
	}
	e->loading = true;
	pthread_mutex_unlock(&g_hist_lock);

	char path[192], route[96], err[160];
	snprintf(path, sizeof(path), "/channels/%s/messages?before=%llu&limit=%d",
		channel_id, (unsigned long long)bsf, limit);
	snprintf(route, sizeof(route), "GET:/channels/%s/messages", channel_id);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request_err("GET", path, route, NULL, true, &code, &rlen, err, sizeof(err));
	if (!resp) {
		pthread_mutex_lock(&g_hist_lock);
		e = hist_find_or_alloc_locked(channel_id);
		e->loading = false;
		if (code == 429) {
			/* Do NOT set reached_start on 429 */
			e->retry_after_ms = platform_now_ms() + 3000ULL;
		}
		pthread_mutex_unlock(&g_hist_lock);
		async_snap_notify_chat_dirty(channel_id);
		store_wake_ui();
		return false;
	}

	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end || *p != '[') {
		free(resp);
		pthread_mutex_lock(&g_hist_lock);
		e = hist_find_or_alloc_locked(channel_id);
		e->loading = false;
		pthread_mutex_unlock(&g_hist_lock);
		async_snap_notify_chat_dirty(channel_id);
		store_wake_ui();
		return false;
	}

	int raw_count = 0;
	struct jscan_val jm;
	store_begin_tx();
	while (jscan_arr_next(&p, end, &jm)) {
		raw_count++;
		ingest_message_slice_out(&jm, NULL, 0, NULL);
	}
	store_commit_tx();
	free(resp);

	pthread_mutex_lock(&g_hist_lock);
	e = hist_find_or_alloc_locked(channel_id);
	e->loading = false;
	e->retry_after_ms = 0;
	if (raw_count < limit) {
		e->reached_start = true;
	}
	pthread_mutex_unlock(&g_hist_lock);

	malloc_trim(0);
	async_snap_notify_chat_dirty(channel_id);
	store_wake_ui();
	return true;
}

bool rest_fetch_messages_before(const char *channel_id, const char *oldest_msg_id, int limit) {
	return fetch_messages_before_impl(channel_id, oldest_msg_id, limit, false);
}

void rest_fetch_messages_before_async(const char *channel_id, const char *oldest_msg_id, int limit) {
	if (!channel_id || !channel_id[0] || !oldest_msg_id || !oldest_msg_id[0]) return;
	if (limit <= 0 || limit > 100) limit = 50;
	uint64_t now = platform_now_ms();
	pthread_mutex_lock(&g_hist_lock);
	struct ch_history_entry *e = hist_find_or_alloc_locked(channel_id);
	if (e->loading || e->reached_start || (e->retry_after_ms > 0 && now < e->retry_after_ms)) {
		pthread_mutex_unlock(&g_hist_lock);
		return;
	}
	e->loading = true;
	pthread_mutex_unlock(&g_hist_lock);

	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = RJ_MESSAGES_BEFORE;
	snprintf(j.ch, sizeof(j.ch), "%.31s", channel_id);
	snprintf(j.mid, sizeof(j.mid), "%.31s", oldest_msg_id);
	j.animated = limit;
	if (!enqueue_job(&j)) {
		pthread_mutex_lock(&g_hist_lock);
		e = hist_find_or_alloc_locked(channel_id);
		e->loading = false;
		pthread_mutex_unlock(&g_hist_lock);
	}
}

bool rest_send_message(const char *channel_id, const char *content, const char *reply_to_id) {
	if (!channel_id || !channel_id[0] || !content || !content[0]) return false;
	char path[128], route[96], body[4096];
	snprintf(path, sizeof(path), "/channels/%s/messages", channel_id);
	snprintf(route, sizeof(route), "POST:/channels/%s/messages", channel_id);
	size_t pos = 0;
	pos = rjson_append_raw(body, sizeof(body), pos, "{\"content\":");
	pos = rjson_append_str(body, sizeof(body), pos, content);
	if (reply_to_id && reply_to_id[0]) {
		pos = rjson_append_raw(body, sizeof(body), pos, ",\"message_reference\":{\"message_id\":");
		pos = rjson_append_str(body, sizeof(body), pos, reply_to_id);
		pos = rjson_append_raw(body, sizeof(body), pos, "}");
	}
	pos = rjson_append_raw(body, sizeof(body), pos, "}");
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("POST", path, route, body, true, &code, &rlen);
	if (!resp) return false;
	struct jscan_val jm = { resp, rlen, 'o' };
	char mid[32] = "";
	store_begin_tx();
	if (ingest_message_slice(&jm, mid, sizeof(mid))) {
		store_channel_touch_message(channel_id, mid, 0, false);
	}
	store_commit_tx();
	free(resp);
	async_snap_notify_chat_dirty(channel_id);
	store_wake_ui();
	return true;
}

bool rest_edit_message(const char *channel_id, const char *msg_id, const char *content) {
	if (!channel_id || !msg_id || !content) return false;
	char path[160], route[96], body[4096];
	snprintf(path, sizeof(path), "/channels/%s/messages/%s", channel_id, msg_id);
	snprintf(route, sizeof(route), "PATCH:/channels/%s/messages", channel_id);
	size_t pos = 0;
	pos = rjson_append_raw(body, sizeof(body), pos, "{\"content\":");
	pos = rjson_append_str(body, sizeof(body), pos, content);
	pos = rjson_append_raw(body, sizeof(body), pos, "}");
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("PATCH", path, route, body, true, &code, &rlen);
	if (!resp) return false;
	struct jscan_val jm = { resp, rlen, 'o' };
	ingest_message_slice(&jm, NULL, 0);
	free(resp);
	async_snap_notify_chat_dirty(channel_id);
	store_wake_ui();
	return true;
}

bool rest_delete_message(const char *channel_id, const char *msg_id) {
	if (!channel_id || !msg_id) return false;
	char path[160], route[96];
	snprintf(path, sizeof(path), "/channels/%s/messages/%s", channel_id, msg_id);
	snprintf(route, sizeof(route), "DELETE:/channels/%s/messages", channel_id);
	long code = 0;
	char *resp = api_request("DELETE", path, route, NULL, true, &code, NULL);
	if (!resp) return false;
	free(resp);
	store_delete_message(channel_id, msg_id);
	async_snap_notify_chat_dirty(channel_id);
	store_wake_ui();
	return true;
}

void rest_bootstrap_async(void) {
	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = RJ_BOOTSTRAP;
	enqueue_job(&j);
}

static void enqueue_simple(int kind, const char *ch, const char *mid, const char *content) {
	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = kind;
	if (ch) snprintf(j.ch, sizeof(j.ch), "%.31s", ch);
	if (mid) snprintf(j.mid, sizeof(j.mid), "%.31s", mid);
	if (content) snprintf(j.val, sizeof(j.val), "%s", content);
	enqueue_job(&j);
}

void rest_fetch_my_profile_async(void) { enqueue_simple(RJ_MY_PROFILE, NULL, NULL, NULL); }
void rest_fetch_guild_channels_async(const char *guild_id) { enqueue_simple(RJ_GUILD_CHANNELS, guild_id, NULL, NULL); }
void rest_fetch_forum_threads_async(const char *guild_id, const char *channel_id) { enqueue_simple(RJ_FORUM_THREADS, guild_id, channel_id, NULL); }
void rest_fetch_messages_async(const char *channel_id) { enqueue_simple(RJ_MESSAGES, channel_id, NULL, NULL); }
void rest_send_async(const char *channel_id, const char *content, const char *reply_to_id) { enqueue_simple(RJ_SEND, channel_id, reply_to_id, content); }
void rest_edit_async(const char *channel_id, const char *msg_id, const char *content) { enqueue_simple(RJ_EDIT, channel_id, msg_id, content); }
void rest_delete_async(const char *channel_id, const char *msg_id) { enqueue_simple(RJ_DELETE, channel_id, msg_id, NULL); }

void rest_url_encode(const char *src, char *out, size_t out_n) {
	static const char hex[] = "0123456789ABCDEF";
	size_t pos = 0;
	for (const unsigned char *p = (const unsigned char *)(src ? src : ""); *p && pos + 4 < out_n; p++) {
		if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
		    (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
			out[pos++] = (char)*p;
		} else {
			out[pos++] = '%';
			out[pos++] = hex[*p >> 4];
			out[pos++] = hex[*p & 0x0F];
		}
	}
	out[pos] = '\0';
}

bool rest_send_message_ex(const char *channel_id, const char *content, const char *reply_to_id,
	int flags, const struct ztd_pending_upload *atts, int n_atts, const char *const *sticker_ids, int n_stickers) {
	if (!channel_id || !channel_id[0]) return false;
	char path[128], route[96];
	snprintf(path, sizeof(path), "/channels/%s/messages", channel_id);
	snprintf(route, sizeof(route), "POST:/channels/%s/messages", channel_id);
	size_t bcap = 4096 + (size_t)(n_atts > 0 ? n_atts : 0) * 1536;
	char *body = malloc(bcap);
	if (!body) return false;
	size_t pos = 0;
	pos = rjson_append_raw(body, bcap, pos, "{");
	bool first = true;
	if (content && content[0]) {
		pos = rjson_append_raw(body, bcap, pos, "\"content\":");
		pos = rjson_append_str(body, bcap, pos, content);
		first = false;
	} else if (!atts && !sticker_ids) {
		pos = rjson_append_raw(body, bcap, pos, "\"content\":\"\"");
		first = false;
	}
	if (flags) {
		char fb[32];
		if (!first) pos = rjson_append_raw(body, bcap, pos, ",");
		snprintf(fb, sizeof(fb), "\"flags\":%d", flags);
		pos = rjson_append_raw(body, bcap, pos, fb);
		first = false;
	}
	if (reply_to_id && reply_to_id[0]) {
		if (!first) pos = rjson_append_raw(body, bcap, pos, ",");
		pos = rjson_append_raw(body, bcap, pos, "\"message_reference\":{\"message_id\":");
		pos = rjson_append_str(body, bcap, pos, reply_to_id);
		pos = rjson_append_raw(body, bcap, pos, "}");
		first = false;
	}
	if (sticker_ids && n_stickers > 0) {
		if (!first) pos = rjson_append_raw(body, bcap, pos, ",");
		pos = rjson_append_raw(body, bcap, pos, "\"sticker_ids\":[");
		bool sf = true;
		for (int i = 0; i < n_stickers; i++) {
			if (!sticker_ids[i] || !sticker_ids[i][0]) continue;
			if (!sf) pos = rjson_append_raw(body, bcap, pos, ",");
			pos = rjson_append_str(body, bcap, pos, sticker_ids[i]);
			sf = false;
		}
		pos = rjson_append_raw(body, bcap, pos, "]");
		first = false;
	}
	if (atts && n_atts > 0) {
		if (!first) pos = rjson_append_raw(body, bcap, pos, ",");
		pos = rjson_append_raw(body, bcap, pos, "\"attachments\":[");
		for (int i = 0; i < n_atts; i++) {
			if (i > 0) pos = rjson_append_raw(body, bcap, pos, ",");
			char idbuf[32];
			snprintf(idbuf, sizeof(idbuf), "{\"id\":\"%d\",\"filename\":", i);
			pos = rjson_append_raw(body, bcap, pos, idbuf);
			pos = rjson_append_str(body, bcap, pos, atts[i].filename);
			pos = rjson_append_raw(body, bcap, pos, ",\"uploaded_filename\":");
			pos = rjson_append_str(body, bcap, pos, atts[i].uploaded_filename);
			if (atts[i].is_voice) {
				double dur = atts[i].duration_secs > 0.1 ? atts[i].duration_secs : 0.1;
				char dbuf[48];
				snprintf(dbuf, sizeof(dbuf), ",\"duration_secs\":%.3f,\"waveform\":", dur);
				pos = rjson_append_raw(body, bcap, pos, dbuf);
				pos = rjson_append_str(body, bcap, pos, atts[i].waveform_b64);
			}
			pos = rjson_append_raw(body, bcap, pos, "}");
		}
		pos = rjson_append_raw(body, bcap, pos, "]");
	}
	pos = rjson_append_raw(body, bcap, pos, "}");
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("POST", path, route, body, true, &code, &rlen);
	free(body);
	if (!resp) return false;
	struct jscan_val jm = { resp, rlen, 'o' };
	char mid[32] = "";
	store_begin_tx();
	if (ingest_message_slice(&jm, mid, sizeof(mid))) {
		store_channel_touch_message(channel_id, mid, 0, false);
	}
	store_commit_tx();
	free(resp);
	async_snap_notify_chat_dirty(channel_id);
	store_wake_ui();
	return true;
}

bool rest_reaction_toggle(const char *channel_id, const char *msg_id, const struct ztd_reaction *r, bool burst, bool add) {
	if (!channel_id || !msg_id || !r) return false;
	char raw[128], enc[384], path[512], route[96];
	if (r->id[0]) snprintf(raw, sizeof(raw), "%s:%s", r->name, r->id);
	else snprintf(raw, sizeof(raw), "%s", r->name);
	rest_url_encode(raw, enc, sizeof(enc));
	snprintf(path, sizeof(path), "/channels/%s/messages/%s/reactions/%s/@me?location=Message&type=%d",
		channel_id, msg_id, enc, burst ? 1 : 0);
	snprintf(route, sizeof(route), "REACT:/channels/%s/messages", channel_id);
	long code = 0;
	char *resp = api_request(add ? "PUT" : "DELETE", path, route, NULL, true, &code, NULL);
	if (!resp) {
		/* Revert optimistic local mutation on non-2xx failure */
		store_apply_reaction_delta(channel_id, msg_id, r->name, r->id, r->animated, burst, true, !add, false, -1, -1);
		async_snap_notify_chat_dirty(channel_id);
		store_wake_ui();
		return false;
	}
	free(resp);
	/* DO NOT mutate count on HTTP 2xx: optimistic update was already applied and Gateway confirms. */
	return true;
}

int rest_reaction_users(const char *channel_id, const char *msg_id, const char *emoji_enc, bool burst, struct ztd_reaction_user *out, int max) {
	if (!channel_id || !msg_id || !emoji_enc || !out || max <= 0) return 0;
	char path[512], route[96];
	snprintf(path, sizeof(path), "/channels/%s/messages/%s/reactions/%s?limit=50&type=%d",
		channel_id, msg_id, emoji_enc, burst ? 1 : 0);
	snprintf(route, sizeof(route), "GET:/channels/%s/reactions", channel_id);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", path, route, NULL, true, &code, &rlen);
	if (!resp) return 0;
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end || *p != '[') { free(resp); return 0; }
	struct jscan_val u;
	int n = 0;
	while (n < max && jscan_arr_next(&p, end, &u)) {
		if (u.type != 'o') continue;
		memset(&out[n], 0, sizeof(out[n]));
		char un[96] = "", gn[96] = "";
		parse_user_slice(&u, out[n].id, sizeof(out[n].id), un, sizeof(un), gn, sizeof(gn),
			out[n].avatar, sizeof(out[n].avatar));
		display_name_pick(gn, un, out[n].name, sizeof(out[n].name));
		n++;
	}
	free(resp);
	return n;
}

static void rebuild_sticker_snap(void) {
	struct ztd_sticker *tmp = calloc(512, sizeof(*tmp));
	if (!tmp) return;
	int n = store_get_stickers(NULL, tmp, 512);
	struct ztd_sticker_snap *s = calloc(1, sizeof(*s));
	if (!s) {
		free(tmp);
		return;
	}
	atomic_init(&s->refcnt, 1);
	if (n > 0) {
		s->items = calloc((size_t)n, sizeof(*s->items));
		if (s->items) {
			memcpy(s->items, tmp, (size_t)n * sizeof(*tmp));
			s->count = n;
		}
	}
	free(tmp);
	publish_sticker_snap(s);
}

struct ztd_sticker_snap *rest_acquire_stickers_snap(const char *guild_id) {
	(void)guild_id;
	atomic_fetch_add_explicit(&g_sticker_in_acq, 1, memory_order_seq_cst);
	struct ztd_sticker_snap *s = atomic_load_explicit(&g_sticker_snap, memory_order_seq_cst);
	if (s) atomic_fetch_add_explicit(&s->refcnt, 1, memory_order_relaxed);
	atomic_fetch_sub_explicit(&g_sticker_in_acq, 1, memory_order_seq_cst);
	if (!s) {
		struct rest_job j;
		memset(&j, 0, sizeof(j));
		j.kind = RJ_STICKER_REFRESH;
		enqueue_job(&j);
	}
	return s;
}

void rest_release_stickers_snap(struct ztd_sticker_snap *snap) {
	if (!snap) return;
	if (atomic_fetch_sub_explicit(&snap->refcnt, 1, memory_order_acq_rel) == 1) {
		free_sticker_snap(snap);
	}
}

static bool url_is_static_preview_hint(const char *u) {
	if (!u || !u[0]) return false;
	if (strstr(u, "preview") != NULL || strstr(u, "format=webp") != NULL) return true;
	const char *q = strchr(u, '?');
	size_t len = q ? (size_t)(q - u) : strlen(u);
	if (len >= 4 && strncasecmp(u + len - 4, ".gif", 4) == 0) return false;
	if (len >= 4 && strncasecmp(u + len - 4, ".mp4", 4) == 0) return false;
	if (len >= 5 && strncasecmp(u + len - 5, ".webm", 5) == 0) return false;
	return true;
}

static void derive_gif_poster_url(const char *src_url, const char *preview_hint, char *out, size_t out_n) {
	if (!out || out_n == 0) return;
	out[0] = '\0';
	if (preview_hint && url_is_static_preview_hint(preview_hint)) {
		snprintf(out, out_n, "%s", preview_hint);
		return;
	}
	if (src_url && src_url[0]) {
		bool is_discord_proxy = (strstr(src_url, "media.discordapp.net/") != NULL) ||
					(strstr(src_url, "images-ext-") != NULL && strstr(src_url, "discordapp.net") != NULL);
		if (is_discord_proxy) {
			if (strstr(src_url, "format=") != NULL) {
				if (strstr(src_url, "format=webp") != NULL) {
					snprintf(out, out_n, "%s", src_url);
				}
				return;
			}
			snprintf(out, out_n, "%s%sformat=webp&width=160&height=160",
				src_url, strchr(src_url, '?') ? "&" : "?");
		}
	}
}

void rest_publish_fav_gifs(const struct proto_fav_gif *gifs, int count) {
	if (!gifs || count < 0) count = 0;
	if (count > 256) count = 256;
	struct ztd_fav_gifs_snap *s = calloc(1, sizeof(*s));
	if (!s) return;
	atomic_init(&s->refcnt, 1);
	if (count > 0) {
		s->items = calloc((size_t)count, sizeof(*s->items));
		if (s->items) {
			int out_n = 0;
			for (int i = 0; i < count; i++) {
				const char *main_url = gifs[i].url[0] ? gifs[i].url : gifs[i].src;
				const char *prev_url = gifs[i].src[0] ? gifs[i].src : gifs[i].url;
				if (!main_url[0]) continue;
				snprintf(s->items[out_n].url, sizeof(s->items[out_n].url), "%s", main_url);
				snprintf(s->items[out_n].preview_url, sizeof(s->items[out_n].preview_url), "%s", prev_url);
				derive_gif_poster_url(prev_url, NULL, s->items[out_n].poster_url, sizeof(s->items[out_n].poster_url));
				if (!s->items[out_n].poster_url[0] && main_url != prev_url) {
					derive_gif_poster_url(main_url, NULL, s->items[out_n].poster_url, sizeof(s->items[out_n].poster_url));
				}
				s->items[out_n].width = gifs[i].width;
				s->items[out_n].height = gifs[i].height;
				out_n++;
			}
			s->count = out_n;
		}
	}
	publish_fav_gifs_snap(s);
	store_wake_ui();
}

struct ztd_fav_gifs_snap *rest_acquire_fav_gifs_snap(void) {
	atomic_fetch_add_explicit(&g_fav_gifs_in_acq, 1, memory_order_seq_cst);
	struct ztd_fav_gifs_snap *s = atomic_load_explicit(&g_fav_gifs_snap, memory_order_seq_cst);
	if (s) atomic_fetch_add_explicit(&s->refcnt, 1, memory_order_relaxed);
	atomic_fetch_sub_explicit(&g_fav_gifs_in_acq, 1, memory_order_seq_cst);
	return s;
}

void rest_release_fav_gifs_snap(struct ztd_fav_gifs_snap *snap) {
	if (!snap) return;
	if (atomic_fetch_sub_explicit(&snap->refcnt, 1, memory_order_acq_rel) == 1) {
		free_fav_gifs_snap(snap);
	}
}

bool rest_fetch_frecency_settings(void) {
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/users/@me/settings-proto/2", "GET:/users/@me/settings-proto/2", NULL, true, &code, &rlen);
	if (!resp) return false;
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	char *b64 = NULL;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "settings") && v.type == 's' && v.len > 0) {
			b64 = malloc(v.len + 1);
			if (b64) jscan_str_unescape(&v, b64, v.len + 1);
			break;
		}
	}
	free(resp);
	if (!b64) return false;
	struct proto_fav_gif *gifs = calloc(256, sizeof(*gifs));
	if (gifs) {
		int n = proto_decode_favorite_gifs(b64, gifs, 256);
		if (n >= 0) rest_publish_fav_gifs(gifs, n);
		free(gifs);
	}
	free(b64);
	malloc_trim(0);
	return true;
}

void rest_fetch_frecency_settings_async(void) {
	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = RJ_FRECENCY;
	enqueue_job(&j);
}

static void profile_cache_put(const struct ztd_user_profile *p) {
	pthread_mutex_lock(&g_prof_lock);
	uint64_t tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed) + 1;
	int slot = -1;
	int empty = -1;
	uint64_t oldest = UINT64_MAX;
	int oldest_slot = 0;
	for (int i = 0; i < MAX_PROFILE_CACHE; i++) {
		if (g_prof_cache[i].used) {
			if (strcmp(g_prof_cache[i].prof.user_id, p->user_id) == 0 &&
			    strcmp(g_prof_cache[i].prof.guild_id, p->guild_id) == 0) {
				slot = i;
				break;
			}
			if (g_prof_cache[i].lru_tick < oldest) {
				oldest = g_prof_cache[i].lru_tick;
				oldest_slot = i;
			}
		} else if (empty < 0) {
			empty = i;
		}
	}
	if (slot < 0) slot = (empty >= 0) ? empty : oldest_slot;
	g_prof_cache[slot].used = true;
	g_prof_cache[slot].lru_tick = tick;
	g_prof_cache[slot].prof = *p;
	pthread_mutex_unlock(&g_prof_lock);
}

bool rest_get_cached_profile(const char *user_id, const char *guild_id, struct ztd_user_profile *out) {
	if (!user_id || !user_id[0]) return false;
	const char *gid = (guild_id && guild_id[0]) ? guild_id : "";
	uint64_t now = platform_now_ms();
	bool hit = false;
	pthread_mutex_lock(&g_prof_lock);
	for (int i = 0; i < MAX_PROFILE_CACHE; i++) {
		if (!g_prof_cache[i].used) continue;
		if (strcmp(g_prof_cache[i].prof.user_id, user_id) == 0 &&
		    strcmp(g_prof_cache[i].prof.guild_id, gid) == 0) {
			if (now - g_prof_cache[i].prof.fetched_ms <= PROFILE_CACHE_TTL_MS) {
				g_prof_cache[i].lru_tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed) + 1;
				if (out) *out = g_prof_cache[i].prof;
				hit = true;
			}
			break;
		}
	}
	pthread_mutex_unlock(&g_prof_lock);
	return hit;
}

bool rest_fetch_user_profile(const char *user_id, const char *guild_id, struct ztd_user_profile *out) {
	if (!user_id || !user_id[0]) return false;
	const char *gid = (guild_id && guild_id[0]) ? guild_id : "";
	char path[256];
	if (gid[0]) {
		snprintf(path, sizeof(path),
			"/users/%s/profile?with_mutual_guilds=true&with_mutual_friends_count=true&guild_id=%s",
			user_id, gid);
	} else {
		snprintf(path, sizeof(path),
			"/users/%s/profile?with_mutual_guilds=true&with_mutual_friends_count=true",
			user_id);
	}
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", path, "GET:/users/profile", NULL, true, &code, &rlen);
	if (!resp) return false;

	struct ztd_user_profile prof;
	memset(&prof, 0, sizeof(prof));
	snprintf(prof.user_id, sizeof(prof.user_id), "%.31s", user_id);
	snprintf(prof.guild_id, sizeof(prof.guild_id), "%.31s", gid);

	struct ztd_user su;
	if (store_get_user(user_id, &su)) {
		snprintf(prof.status, sizeof(prof.status), "%s", su.status);
		snprintf(prof.custom_status, sizeof(prof.custom_status), "%s", su.custom_status);
	}

	char g_bio[512] = "", g_pronouns[64] = "", g_banner[96] = "";
	char gm_bio[512] = "", gm_pronouns[64] = "", gm_banner[96] = "";
	bool saw_obj = false;

	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		saw_obj = true;
		if (jscan_key_eq(k, kl, "user") && v.type == 'o') {
			const char *up = v.ptr, *uend = v.ptr + v.len, *uk = NULL;
			size_t ukl = 0;
			struct jscan_val uv;
			while (jscan_obj_next(&up, uend, &uk, &ukl, &uv)) {
				if (jscan_key_eq(uk, ukl, "username")) jscan_str_unescape(&uv, prof.username, sizeof(prof.username));
				else if (jscan_key_eq(uk, ukl, "global_name")) jscan_str_unescape(&uv, prof.global_name, sizeof(prof.global_name));
				else if (jscan_key_eq(uk, ukl, "avatar")) jscan_str_unescape(&uv, prof.avatar, sizeof(prof.avatar));
				else if (jscan_key_eq(uk, ukl, "banner")) jscan_str_unescape(&uv, prof.banner, sizeof(prof.banner));
				else if (jscan_key_eq(uk, ukl, "bio") && !g_bio[0]) jscan_str_unescape(&uv, g_bio, sizeof(g_bio));
				else if (jscan_key_eq(uk, ukl, "accent_color") && uv.type == 'n') {
					prof.accent_color = (uint32_t)jscan_i64(&uv, 0);
					prof.has_accent = true;
				} else if ((jscan_key_eq(uk, ukl, "primary_guild") || jscan_key_eq(uk, ukl, "clan")) && uv.type == 'o') {
					parse_clan_tag_slice(&uv, prof.clan_tag, sizeof(prof.clan_tag), true);
				}
			}
		} else if (jscan_key_eq(k, kl, "user_profile") && v.type == 'o') {
			const char *up = v.ptr, *uend = v.ptr + v.len, *uk = NULL;
			size_t ukl = 0;
			struct jscan_val uv;
			while (jscan_obj_next(&up, uend, &uk, &ukl, &uv)) {
				if (jscan_key_eq(uk, ukl, "bio")) jscan_str_unescape(&uv, g_bio, sizeof(g_bio));
				else if (jscan_key_eq(uk, ukl, "pronouns")) jscan_str_unescape(&uv, g_pronouns, sizeof(g_pronouns));
				else if (jscan_key_eq(uk, ukl, "banner")) jscan_str_unescape(&uv, g_banner, sizeof(g_banner));
				else if (jscan_key_eq(uk, ukl, "accent_color") && uv.type == 'n') {
					prof.accent_color = (uint32_t)jscan_i64(&uv, 0);
					prof.has_accent = true;
				}
			}
		} else if (jscan_key_eq(k, kl, "guild_member") && v.type == 'o') {
			const char *mp = v.ptr, *mend = v.ptr + v.len, *mk = NULL;
			size_t mkl = 0;
			struct jscan_val mv;
			while (jscan_obj_next(&mp, mend, &mk, &mkl, &mv)) {
				if (jscan_key_eq(mk, mkl, "joined_at")) jscan_str_unescape(&mv, prof.joined_at, sizeof(prof.joined_at));
				else if (jscan_key_eq(mk, mkl, "nick")) jscan_str_unescape(&mv, prof.nick, sizeof(prof.nick));
				else if (jscan_key_eq(mk, mkl, "roles") && mv.type == 'a') {
					const char *rp = mv.ptr, *rend = mv.ptr + mv.len;
					struct jscan_val rv;
					while (prof.n_roles < 8 && jscan_arr_next(&rp, rend, &rv)) {
						jscan_str_unescape(&rv, prof.role_names[prof.n_roles], sizeof(prof.role_names[0]));
						if (prof.role_names[prof.n_roles][0]) prof.n_roles++;
					}
				}
			}
		} else if (jscan_key_eq(k, kl, "guild_member_profile") && v.type == 'o') {
			const char *mp = v.ptr, *mend = v.ptr + v.len, *mk = NULL;
			size_t mkl = 0;
			struct jscan_val mv;
			while (jscan_obj_next(&mp, mend, &mk, &mkl, &mv)) {
				if (jscan_key_eq(mk, mkl, "bio")) jscan_str_unescape(&mv, gm_bio, sizeof(gm_bio));
				else if (jscan_key_eq(mk, mkl, "pronouns")) jscan_str_unescape(&mv, gm_pronouns, sizeof(gm_pronouns));
				else if (jscan_key_eq(mk, mkl, "banner")) jscan_str_unescape(&mv, gm_banner, sizeof(gm_banner));
			}
		} else if (jscan_key_eq(k, kl, "mutual_guilds") && v.type == 'a') {
			const char *gp = v.ptr, *gend = v.ptr + v.len;
			struct jscan_val go;
			while (jscan_arr_next(&gp, gend, &go)) prof.mutual_guilds++;
		} else if (jscan_key_eq(k, kl, "mutual_friends_count") && v.type == 'n') {
			prof.mutual_friends = (int)jscan_i64(&v, 0);
		}
	}
	free(resp);
	if (!saw_obj) return false;

	snprintf(prof.bio, sizeof(prof.bio), "%s", gm_bio[0] ? gm_bio : g_bio);
	snprintf(prof.pronouns, sizeof(prof.pronouns), "%s", gm_pronouns[0] ? gm_pronouns : g_pronouns);
	if (gm_banner[0]) snprintf(prof.banner, sizeof(prof.banner), "%s", gm_banner);
	else if (g_banner[0]) snprintf(prof.banner, sizeof(prof.banner), "%s", g_banner);

	prof.hydrated = true;
	prof.fetched_ms = platform_now_ms();
	profile_cache_put(&prof);
	if (out) *out = prof;
	store_wake_ui();
	return true;
}

void rest_fetch_user_profile_async(const char *user_id, const char *guild_id) {
	if (!user_id || !user_id[0]) return;
	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = RJ_USER_PROFILE;
	snprintf(j.mid, sizeof(j.mid), "%.31s", user_id);
	if (guild_id && guild_id[0]) snprintf(j.ch, sizeof(j.ch), "%.31s", guild_id);
	enqueue_job(&j);
}

static void hydrate_dm_previews_run(void) {
	struct ztd_channel *dms = calloc(12, sizeof(*dms));
	if (dms) {
		int n = store_get_dms(dms, 12);
		int fetched = 0;
		for (int i = 0; i < n; i++) {
			if (atomic_load_explicit(&g_stop_flag, memory_order_acquire)) break;
			if (dms[i].id[0] && dms[i].last_message_id[0] && !dms[i].last_msg_preview[0]) {
				if (fetched > 0) usleep(120000);
				if (atomic_load_explicit(&g_stop_flag, memory_order_acquire)) break;
				rest_fetch_messages(dms[i].id, NULL, 1);
				fetched++;
			}
		}
		free(dms);
	}
	malloc_trim(0);
	atomic_store_explicit(&g_hydrating_dms, false, memory_order_release);
}

void rest_hydrate_dm_previews_async(void) {
	bool expected = false;
	if (!atomic_compare_exchange_strong_explicit(&g_hydrating_dms, &expected, true,
		memory_order_acq_rel, memory_order_relaxed)) {
		return;
	}
	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = RJ_HYDRATE_DMS;
	if (!enqueue_job(&j)) {
		atomic_store_explicit(&g_hydrating_dms, false, memory_order_release);
	}
}

bool rest_fetch_sticker_packs(void) {
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/sticker-packs", "GET:/sticker-packs", NULL, true, &code, &rlen);
	if (!resp) return false;
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	store_begin_tx();
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "sticker_packs") && v.type == 'a') {
			const char *pp = v.ptr, *pend = v.ptr + v.len;
			struct jscan_val pack;
			while (jscan_arr_next(&pp, pend, &pack)) {
				if (pack.type != 'o') continue;
				const char *kp = pack.ptr, *kend = pack.ptr + pack.len, *pk = NULL;
				size_t pkl = 0;
				struct jscan_val pv;
				while (jscan_obj_next(&kp, kend, &pk, &pkl, &pv)) {
					if (jscan_key_eq(pk, pkl, "stickers") && pv.type == 'a') {
						const char *sp = pv.ptr, *send = pv.ptr + pv.len;
						struct jscan_val so;
						while (jscan_arr_next(&sp, send, &so)) {
							if (so.type != 'o') continue;
							struct ztd_sticker s;
							memset(&s, 0, sizeof(s));
							s.format_type = 1;
							const char *sop = so.ptr, *soend = so.ptr + so.len, *sk = NULL;
							size_t skl = 0;
							struct jscan_val sv;
							while (jscan_obj_next(&sop, soend, &sk, &skl, &sv)) {
								if (jscan_key_eq(sk, skl, "id")) jscan_str_unescape(&sv, s.id, sizeof(s.id));
								else if (jscan_key_eq(sk, skl, "name")) jscan_str_unescape(&sv, s.name, sizeof(s.name));
								else if (jscan_key_eq(sk, skl, "description")) jscan_str_unescape(&sv, s.description, sizeof(s.description));
								else if (jscan_key_eq(sk, skl, "format_type")) s.format_type = (int)jscan_i64(&sv, 1);
							}
							if (s.id[0]) store_upsert_sticker(&s);
						}
					}
				}
			}
		}
	}
	store_commit_tx();
	free(resp);
	rebuild_sticker_snap();
	return true;
}

static void parse_tenor_media_fmt(const struct jscan_val *obj, char *url_out, size_t url_n, int *w_out, int *h_out) {
	if (!obj || obj->type != 'o') return;
	const char *p = obj->ptr, *end = obj->ptr + obj->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "url") && v.type == 's') {
			jscan_str_unescape(&v, url_out, url_n);
		} else if (jscan_key_eq(k, kl, "dims") && v.type == 'a' && w_out && h_out) {
			const char *ap = v.ptr, *aend = v.ptr + v.len;
			struct jscan_val dv;
			if (jscan_arr_next(&ap, aend, &dv)) *w_out = (int)jscan_i64(&dv, *w_out);
			if (jscan_arr_next(&ap, aend, &dv)) *h_out = (int)jscan_i64(&dv, *h_out);
		}
	}
}

static int parse_gif_array(const struct jscan_val *arr, struct ztd_gif_item *out, int max, int n) {
	if (!arr || arr->type != 'a') return n;
	const char *p = arr->ptr, *end = arr->ptr + arr->len;
	struct jscan_val o;
	while (n < max && jscan_arr_next(&p, end, &o)) {
		if (o.type != 'o') continue;
		struct ztd_gif_item *g = &out[n];
		memset(g, 0, sizeof(*g));
		char src[512] = "", gif_src[512] = "", itemurl[512] = "";
		char preview_hint[512] = "", mf_prev[512] = "", mf_anim[512] = "";
		int mf_w = 0, mf_h = 0;
		const char *op = o.ptr, *oend = o.ptr + o.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "title")) jscan_str_unescape(&v, g->title, sizeof(g->title));
			else if (jscan_key_eq(k, kl, "url")) jscan_str_unescape(&v, g->url, sizeof(g->url));
			else if (jscan_key_eq(k, kl, "itemurl")) jscan_str_unescape(&v, itemurl, sizeof(itemurl));
			else if (jscan_key_eq(k, kl, "src")) jscan_str_unescape(&v, src, sizeof(src));
			else if (jscan_key_eq(k, kl, "gif_src")) jscan_str_unescape(&v, gif_src, sizeof(gif_src));
			else if (jscan_key_eq(k, kl, "preview") ||
				 jscan_key_eq(k, kl, "tinygifpreview") ||
				 jscan_key_eq(k, kl, "nanogifpreview") ||
				 jscan_key_eq(k, kl, "gifpreview")) {
				if (!preview_hint[0]) jscan_str_unescape(&v, preview_hint, sizeof(preview_hint));
			} else if (jscan_key_eq(k, kl, "width")) g->width = (int)jscan_i64(&v, 0);
			else if (jscan_key_eq(k, kl, "height")) g->height = (int)jscan_i64(&v, 0);
			else if (jscan_key_eq(k, kl, "media_formats") && v.type == 'o') {
				const char *mp = v.ptr, *mend = v.ptr + v.len, *mk = NULL;
				size_t mkl = 0;
				struct jscan_val mv;
				while (jscan_obj_next(&mp, mend, &mk, &mkl, &mv)) {
					if (jscan_key_eq(mk, mkl, "tinygifpreview") ||
					    jscan_key_eq(mk, mkl, "nanogifpreview") ||
					    jscan_key_eq(mk, mkl, "gifpreview")) {
						if (!mf_prev[0]) parse_tenor_media_fmt(&mv, mf_prev, sizeof(mf_prev), NULL, NULL);
					} else if (jscan_key_eq(mk, mkl, "nanomp4") ||
						   jscan_key_eq(mk, mkl, "tinymp4") ||
						   jscan_key_eq(mk, mkl, "tinygif")) {
						if (!mf_anim[0]) parse_tenor_media_fmt(&mv, mf_anim, sizeof(mf_anim), &mf_w, &mf_h);
					}
				}
			}
		}
		if (!g->url[0]) {
			const char *canon = itemurl[0] ? itemurl : (gif_src[0] ? gif_src : (mf_anim[0] ? mf_anim : src));
			snprintf(g->url, sizeof(g->url), "%s", canon);
		}
		if (g->width <= 0 && mf_w > 0) g->width = mf_w;
		if (g->height <= 0 && mf_h > 0) g->height = mf_h;
		const char *anim_src = mf_anim[0] ? mf_anim : (src[0] ? src : (gif_src[0] ? gif_src : g->url));
		snprintf(g->preview_url, sizeof(g->preview_url), "%s", anim_src);
		const char *hint = preview_hint[0] ? preview_hint : mf_prev;
		derive_gif_poster_url(g->preview_url, hint[0] ? hint : NULL, g->poster_url, sizeof(g->poster_url));
		if (!g->poster_url[0] && g->url[0]) {
			derive_gif_poster_url(g->url, NULL, g->poster_url, sizeof(g->poster_url));
		}
		if (g->url[0]) n++;
	}
	return n;
}

static int parse_gif_list(const char *resp, size_t rlen, struct ztd_gif_item *out, int max) {
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p >= end) return 0;
	if (*p == '[') {
		struct jscan_val arr = { p, (size_t)(end - p), 'a' };
		return parse_gif_array(&arr, out, max, 0);
	}
	if (*p != '{') return 0;
	int n = 0;
	struct jscan_val cats = {0};
	const char *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if ((jscan_key_eq(k, kl, "gifs") || jscan_key_eq(k, kl, "items") || jscan_key_eq(k, kl, "results")) && v.type == 'a') {
			if (n == 0) n = parse_gif_array(&v, out, max, n);
		} else if (jscan_key_eq(k, kl, "categories") && v.type == 'a') {
			cats = v;
		}
	}
	if (n < max && cats.ptr) {
		const char *cp = cats.ptr, *cend = cats.ptr + cats.len;
		struct jscan_val o;
		while (n < max && jscan_arr_next(&cp, cend, &o)) {
			if (o.type != 'o') continue;
			struct ztd_gif_item *g = &out[n];
			memset(g, 0, sizeof(*g));
			char src[512] = "";
			const char *op = o.ptr, *oend = o.ptr + o.len, *ok = NULL;
			size_t okl = 0;
			struct jscan_val ov;
			while (jscan_obj_next(&op, oend, &ok, &okl, &ov)) {
				if (jscan_key_eq(ok, okl, "name")) jscan_str_unescape(&ov, g->title, sizeof(g->title));
				else if (jscan_key_eq(ok, okl, "src")) jscan_str_unescape(&ov, src, sizeof(src));
			}
			snprintf(g->url, sizeof(g->url), "%s", src);
			snprintf(g->preview_url, sizeof(g->preview_url), "%s", src);
			if (g->url[0]) n++;
		}
	}
	return n;
}

int rest_fetch_gifs_trending(struct ztd_gif_item *out, int max) {
	if (!out || max <= 0) return 0;
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/gifs/trending?provider=tenor&media_format=gif&locale=en-US", "GET:/gifs/trending", NULL, true, &code, &rlen);
	if (!resp) return 0;
	int n = parse_gif_list(resp, rlen, out, max);
	free(resp);
	return n;
}

int rest_fetch_gifs_search(const char *query, struct ztd_gif_item *out, int max) {
	if (!query || !query[0] || !out || max <= 0) return 0;
	char enc[256], path[384];
	rest_url_encode(query, enc, sizeof(enc));
	snprintf(path, sizeof(path), "/gifs/search?q=%s&provider=tenor&media_format=gif&locale=en-US", enc);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", path, "GET:/gifs/search", NULL, true, &code, &rlen);
	if (!resp) return 0;
	int n = parse_gif_list(resp, rlen, out, max);
	free(resp);
	return n;
}

struct put_ctx {
	FILE *f;
	int idx;
	void (*cb)(int idx, double pct);
};

static size_t put_read_cb(char *buf, size_t size, size_t nmemb, void *ud) {
	struct put_ctx *ctx = ud;
	return fread(buf, size, nmemb, ctx->f);
}

static int put_xfer_cb(void *ud, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
	(void)dltotal; (void)dlnow;
	struct put_ctx *ctx = ud;
	if (ctx->cb && ultotal > 0) ctx->cb(ctx->idx, (double)ulnow / (double)ultotal);
	return 0;
}

bool rest_upload_attachments_and_send(const char *channel_id, const char *content, const char *reply_to_id,
	int flags, struct ztd_pending_upload *atts, int n_atts, void (*progress_cb)(int idx, double pct), char *err_out, size_t err_n) {
	if (err_out && err_n > 0) err_out[0] = '\0';
	if (!channel_id || !channel_id[0] || !atts || n_atts <= 0) return false;
	size_t bcap = 256 + (size_t)n_atts * 384;
	char *req = malloc(bcap);
	if (!req) return false;
	size_t pos = 0;
	pos = rjson_append_raw(req, bcap, pos, "{\"files\":[");
	for (int i = 0; i < n_atts; i++) {
		if (i > 0) pos = rjson_append_raw(req, bcap, pos, ",");
		char h[48];
		snprintf(h, sizeof(h), "{\"id\":%d,\"filename\":", i);
		pos = rjson_append_raw(req, bcap, pos, h);
		pos = rjson_append_str(req, bcap, pos, atts[i].filename);
		snprintf(h, sizeof(h), ",\"file_size\":%lld,\"is_clip\":false}", (long long)atts[i].size);
		pos = rjson_append_raw(req, bcap, pos, h);
	}
	pos = rjson_append_raw(req, bcap, pos, "]}");
	char path[128], route[96];
	snprintf(path, sizeof(path), "/channels/%s/attachments", channel_id);
	snprintf(route, sizeof(route), "POST:/channels/%s/attachments", channel_id);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request_err("POST", path, route, req, true, &code, &rlen, err_out, err_n);
	free(req);
	if (!resp) return false;

	int got_slots = 0;
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "attachments") && v.type == 'a') {
			const char *ap = v.ptr, *aend = v.ptr + v.len;
			struct jscan_val ao;
			while (got_slots < n_atts && jscan_arr_next(&ap, aend, &ao)) {
				if (ao.type != 'o') continue;
				const char *op = ao.ptr, *oend = ao.ptr + ao.len, *ak = NULL;
				size_t akl = 0;
				struct jscan_val av;
				while (jscan_obj_next(&op, oend, &ak, &akl, &av)) {
					if (jscan_key_eq(ak, akl, "upload_url")) jscan_str_unescape(&av, atts[got_slots].upload_url, sizeof(atts[got_slots].upload_url));
					else if (jscan_key_eq(ak, akl, "upload_filename")) jscan_str_unescape(&av, atts[got_slots].uploaded_filename, sizeof(atts[got_slots].uploaded_filename));
				}
				got_slots++;
			}
		}
	}
	free(resp);
	if (got_slots < n_atts) {
		if (err_out && err_n > 0) snprintf(err_out, err_n, "No upload slots returned");
		return false;
	}

	for (int i = 0; i < n_atts; i++) {
		FILE *f = fopen(atts[i].local_path, "rb");
		if (!f) {
			if (err_out && err_n > 0) snprintf(err_out, err_n, "Cannot open file");
			return false;
		}
		CURL *c = get_thread_curl();
		if (!c) { fclose(f); return false; }
		curl_easy_reset(c);
		struct put_ctx ctx = { f, i, progress_cb };
		struct mem_buf mb = { NULL, 0, 0 };
		struct curl_slist *hdr = NULL;
		char ct[160];
		snprintf(ct, sizeof(ct), "Content-Type: %s", atts[i].content_type[0] ? atts[i].content_type : "application/octet-stream");
		hdr = curl_slist_append(hdr, ct);
		if (g_curl_share) curl_easy_setopt(c, CURLOPT_SHARE, g_curl_share);
		curl_easy_setopt(c, CURLOPT_URL, atts[i].upload_url);
		curl_easy_setopt(c, CURLOPT_UPLOAD, 1L);
		curl_easy_setopt(c, CURLOPT_READFUNCTION, put_read_cb);
		curl_easy_setopt(c, CURLOPT_READDATA, &ctx);
		curl_easy_setopt(c, CURLOPT_INFILESIZE_LARGE, (curl_off_t)atts[i].size);
		curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_cb);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, &mb);
		curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
		curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, put_xfer_cb);
		curl_easy_setopt(c, CURLOPT_XFERINFODATA, &ctx);
		curl_easy_setopt(c, CURLOPT_TIMEOUT, 180L);
		curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
		CURLcode rc = curl_easy_perform(c);
		long hcode = 0;
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &hcode);
		curl_slist_free_all(hdr);
		fclose(f);
		if (rc != CURLE_OK || hcode < 200 || hcode >= 300) {
			fprintf(stderr, "[zedcord:upload] PUT %s -> HTTP %ld (rc=%d) body=%.300s\n",
				atts[i].filename, hcode, (int)rc, mb.data ? mb.data : curl_easy_strerror(rc));
			if (err_out && err_n > 0) {
				if (hcode == 413 || (mb.data && strstr(mb.data, "40005")))
					snprintf(err_out, err_n, "File too large for Discord upload limit");
				else
					snprintf(err_out, err_n, "Upload PUT HTTP %ld", hcode);
			}
			free(mb.data);
			return false;
		}
		free(mb.data);
		if (progress_cb) progress_cb(i, 1.0);
	}
	bool sent = rest_send_message_ex(channel_id, content, reply_to_id, flags, atts, n_atts, NULL, 0);
	if (!sent && err_out && err_n > 0 && !err_out[0]) snprintf(err_out, err_n, "Message send failed");
	return sent;
}

void rest_send_sticker_async(const char *channel_id, const char *sticker_id, const char *reply_to_id) {
	enqueue_simple(RJ_STICKER, channel_id, reply_to_id, sticker_id);
}

void rest_reaction_async(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id, int animated, bool burst, bool add) {
	if (!channel_id || !msg_id) return;
	/* Apply optimistic local mutation once; rest_reaction_toggle reverts on failure. */
	store_apply_reaction_delta(channel_id, msg_id, emoji_name, emoji_id, animated, burst, true, add, false, -1, -1);
	async_snap_notify_chat_dirty(channel_id);
	store_wake_ui();
	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = RJ_REACTION;
	snprintf(j.ch, sizeof(j.ch), "%.31s", channel_id);
	snprintf(j.mid, sizeof(j.mid), "%.31s", msg_id);
	snprintf(j.val, sizeof(j.val), "%.63s", emoji_name ? emoji_name : "");
	snprintf(j.eid, sizeof(j.eid), "%.31s", emoji_id ? emoji_id : "");
	j.animated = animated;
	j.burst = burst;
	j.add = add;
	enqueue_job(&j);
}

static int invite_cache_find_locked(const char *code) {
	if (!code || !code[0]) return -1;
	for (int i = 0; i < MAX_INVITE_CACHE; i++) {
		if (g_inv_cache[i].used && strcmp(g_inv_cache[i].data.code, code) == 0) return i;
	}
	return -1;
}

static int invite_cache_alloc_locked(const char *code) {
	int idx = invite_cache_find_locked(code);
	if (idx >= 0) return idx;
	int victim = -1;
	uint64_t oldest = UINT64_MAX;
	for (int i = 0; i < MAX_INVITE_CACHE; i++) {
		if (!g_inv_cache[i].used) { victim = i; break; }
		if (!g_inv_cache[i].in_flight && g_inv_cache[i].lru_tick < oldest) {
			oldest = g_inv_cache[i].lru_tick;
			victim = i;
		}
	}
	if (victim < 0) victim = 0;
	memset(&g_inv_cache[victim], 0, sizeof(g_inv_cache[victim]));
	g_inv_cache[victim].used = true;
	snprintf(g_inv_cache[victim].data.code, sizeof(g_inv_cache[victim].data.code), "%.31s", code);
	return victim;
}

bool rest_get_invite_cached(const char *code, struct invite_card_data *out) {
	if (!code || !code[0]) return false;
	bool found = false;
	pthread_mutex_lock(&g_inv_lock);
	int idx = invite_cache_find_locked(code);
	if (idx >= 0) {
		g_inv_cache[idx].lru_tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed);
		if (out) *out = g_inv_cache[idx].data;
		found = true;
	}
	pthread_mutex_unlock(&g_inv_lock);
	return found;
}

void rest_fetch_invite_async(const char *code) {
	if (!code || !code[0]) return;
	bool need = false;
	pthread_mutex_lock(&g_inv_lock);
	int idx = invite_cache_find_locked(code);
	if (idx < 0) {
		idx = invite_cache_alloc_locked(code);
		g_inv_cache[idx].data.state = INVITE_LOADING;
		g_inv_cache[idx].data.updated_ms = platform_now_ms();
		g_inv_cache[idx].in_flight = true;
		g_inv_cache[idx].lru_tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed);
		need = true;
	} else if (!g_inv_cache[idx].in_flight && g_inv_cache[idx].data.state == INVITE_LOADING) {
		g_inv_cache[idx].in_flight = true;
		need = true;
	}
	pthread_mutex_unlock(&g_inv_lock);
	if (!need) return;
	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = RJ_INVITE_FETCH;
	snprintf(j.ch, sizeof(j.ch), "%.31s", code);
	enqueue_job(&j);
}

static void rest_fetch_invite_run(const char *code) {
	if (!code || !code[0]) return;
	char enc[96], path[256], err[192] = "";
	rest_url_encode(code, enc, sizeof(enc));
	snprintf(path, sizeof(path), "/invites/%s?with_counts=true&with_expiration=true", enc);
	long http = 0;
	size_t rlen = 0;
	char *resp = api_request_err("GET", path, "GET:/invites", NULL, true, &http, &rlen, err, sizeof(err));

	struct invite_card_data d;
	memset(&d, 0, sizeof(d));
	snprintf(d.code, sizeof(d.code), "%.31s", code);
	d.updated_ms = platform_now_ms();

	if (!resp) {
		(void)http;
		(void)err;
		d.state = INVITE_INVALID;
		pthread_mutex_lock(&g_inv_lock);
		int idx = invite_cache_alloc_locked(code);
		g_inv_cache[idx].data = d;
		g_inv_cache[idx].in_flight = false;
		g_inv_cache[idx].lru_tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed);
		pthread_mutex_unlock(&g_inv_lock);
		async_snap_notify_chat_dirty(NULL);
		store_wake_ui();
		return;
	}

	int ch_type = 0;
	const char *p = resp, *end = resp + rlen, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "guild") && v.type == 'o') {
			const char *gp = v.ptr, *gend = v.ptr + v.len, *gk = NULL;
			size_t gkl = 0;
			struct jscan_val gv;
			while (jscan_obj_next(&gp, gend, &gk, &gkl, &gv)) {
				if (jscan_key_eq(gk, gkl, "id")) jscan_str_unescape(&gv, d.guild_id, sizeof(d.guild_id));
				else if (jscan_key_eq(gk, gkl, "name")) jscan_str_unescape(&gv, d.guild_name, sizeof(d.guild_name));
				else if (jscan_key_eq(gk, gkl, "icon")) jscan_str_unescape(&gv, d.guild_icon, sizeof(d.guild_icon));
			}
		} else if (jscan_key_eq(k, kl, "channel") && v.type == 'o') {
			const char *cp = v.ptr, *cend = v.ptr + v.len, *ck = NULL;
			size_t ckl = 0;
			struct jscan_val cv;
			while (jscan_obj_next(&cp, cend, &ck, &ckl, &cv)) {
				if (jscan_key_eq(ck, ckl, "id")) jscan_str_unescape(&cv, d.channel_id, sizeof(d.channel_id));
				else if (jscan_key_eq(ck, ckl, "name")) jscan_str_unescape(&cv, d.channel_name, sizeof(d.channel_name));
				else if (jscan_key_eq(ck, ckl, "type")) ch_type = (int)jscan_i64(&cv, 0);
			}
		} else if (jscan_key_eq(k, kl, "approximate_presence_count")) {
			d.approx_online = (int)jscan_i64(&v, 0);
		} else if (jscan_key_eq(k, kl, "approximate_member_count")) {
			d.approx_members = (int)jscan_i64(&v, 0);
		}
	}
	free(resp);
	d.is_group_dm = (!d.guild_id[0] && ch_type == 3);
	d.state = INVITE_VALID;

	pthread_mutex_lock(&g_inv_lock);
	int idx = invite_cache_alloc_locked(code);
	/* Don't clobber INVITE_JOINED if user already joined while fetch was running */
	if (g_inv_cache[idx].data.state == INVITE_JOINED) d.state = INVITE_JOINED;
	g_inv_cache[idx].data = d;
	g_inv_cache[idx].in_flight = false;
	g_inv_cache[idx].lru_tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed);
	pthread_mutex_unlock(&g_inv_lock);
	async_snap_notify_chat_dirty(NULL);
	store_wake_ui();
}

void rest_accept_invite_async(const char *code) {
	if (!code || !code[0]) return;
	pthread_mutex_lock(&g_inv_lock);
	int idx = invite_cache_alloc_locked(code);
	g_inv_cache[idx].data.state = INVITE_JOINING;
	g_inv_cache[idx].data.updated_ms = platform_now_ms();
	g_inv_cache[idx].in_flight = true;
	g_inv_cache[idx].lru_tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed);
	pthread_mutex_unlock(&g_inv_lock);
	store_wake_ui();

	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = RJ_INVITE_ACCEPT;
	snprintf(j.ch, sizeof(j.ch), "%.31s", code);
	enqueue_job(&j);
}

static void rest_accept_invite_run(const char *code) {
	if (!code || !code[0]) return;
	char enc[96], path[160], err[256] = "";
	rest_url_encode(code, enc, sizeof(enc));
	snprintf(path, sizeof(path), "/invites/%s", enc);
	long http = 0;
	size_t rlen = 0;
	char *resp = api_request_err("POST", path, "POST:/invites", "{}", true, &http, &rlen, err, sizeof(err));

	pthread_mutex_lock(&g_inv_lock);
	int idx = invite_cache_alloc_locked(code);
	g_inv_cache[idx].in_flight = false;
	g_inv_cache[idx].data.updated_ms = platform_now_ms();
	g_inv_cache[idx].lru_tick = atomic_fetch_add_explicit(&g_lru_clock, 1, memory_order_relaxed);

	if (resp) {
		const char *p = resp, *end = resp + rlen, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&p, end, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "guild") && v.type == 'o') {
				const char *gp = v.ptr, *gend = v.ptr + v.len, *gk = NULL;
				size_t gkl = 0;
				struct jscan_val gv;
				while (jscan_obj_next(&gp, gend, &gk, &gkl, &gv)) {
					if (jscan_key_eq(gk, gkl, "id"))
						jscan_str_unescape(&gv, g_inv_cache[idx].data.guild_id, sizeof(g_inv_cache[idx].data.guild_id));
					else if (jscan_key_eq(gk, gkl, "name"))
						jscan_str_unescape(&gv, g_inv_cache[idx].data.guild_name, sizeof(g_inv_cache[idx].data.guild_name));
					else if (jscan_key_eq(gk, gkl, "icon"))
						jscan_str_unescape(&gv, g_inv_cache[idx].data.guild_icon, sizeof(g_inv_cache[idx].data.guild_icon));
				}
			}
		}
		free(resp);
		g_inv_cache[idx].data.state = INVITE_JOINED;
		g_inv_cache[idx].pending_jump = true;
	} else if (http == 400 && strstr(err, "captcha_key") != NULL) {
		g_inv_cache[idx].data.state = INVITE_CAPTCHA_REQUIRED;
	} else if (http == 404 || strstr(err, "10006") != NULL) {
		g_inv_cache[idx].data.state = INVITE_INVALID;
	} else {
		g_inv_cache[idx].data.state = INVITE_VALID;
	}
	pthread_mutex_unlock(&g_inv_lock);
	async_snap_notify_lists_dirty();
	store_wake_ui();
}

void rest_notify_guild_joined(const char *guild_id) {
	if (!guild_id || !guild_id[0]) return;
	bool matched = false;
	pthread_mutex_lock(&g_inv_lock);
	for (int i = 0; i < MAX_INVITE_CACHE; i++) {
		if (!g_inv_cache[i].used) continue;
		if (g_inv_cache[i].data.guild_id[0] &&
		    strcmp(g_inv_cache[i].data.guild_id, guild_id) == 0) {
			g_inv_cache[i].data.state = INVITE_JOINED;
			if (g_inv_cache[i].pending_jump) {
				g_inv_cache[i].pending_jump = false;
				matched = true;
			}
		}
	}
	pthread_mutex_unlock(&g_inv_lock);
	if (matched) {
		async_snap_notify_lists_dirty();
		store_wake_ui();
	}
}

void rest_fetch_mentions_async(void) {
	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = RJ_MENTIONS_FETCH;
	enqueue_job(&j);
}

static void rest_fetch_mentions_run(void) {
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("GET", "/users/@me/mentions?limit=25&roles=true&everyone=true",
				 "GET:/users/@me/mentions", NULL, true, &code, &rlen);
	if (!resp) return;
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p < end && *p == '[') {
		store_begin_tx();
		struct jscan_val elem;
		while (jscan_arr_next(&p, end, &elem)) {
			if (elem.type != 'o') continue;
			struct ztd_mention mt;
			memset(&mt, 0, sizeof(mt));
			char raw_content[512] = "";
			const char *op = elem.ptr, *oend = elem.ptr + elem.len, *k = NULL;
			size_t kl = 0;
			struct jscan_val v;
			while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
				if (jscan_key_eq(k, kl, "id")) jscan_str_unescape(&v, mt.id, sizeof(mt.id));
				else if (jscan_key_eq(k, kl, "channel_id")) jscan_str_unescape(&v, mt.channel_id, sizeof(mt.channel_id));
				else if (jscan_key_eq(k, kl, "content")) jscan_str_unescape(&v, raw_content, sizeof(raw_content));
				else if (jscan_key_eq(k, kl, "timestamp")) jscan_str_unescape(&v, mt.timestamp, sizeof(mt.timestamp));
				else if (jscan_key_eq(k, kl, "author") && v.type == 'o') {
					char un[96] = "", gn[96] = "";
					parse_user_slice(&v, NULL, 0, un, sizeof(un), gn, sizeof(gn), NULL, 0);
					display_name_pick(gn, un, mt.author_name, sizeof(mt.author_name));
				}
			}
			if (raw_content[0]) text_spans_strip_preview(raw_content, mt.content, sizeof(mt.content));
			if (mt.id[0]) store_upsert_mention(&mt);
		}
		store_commit_tx();
		store_wake_ui();
	}
	free(resp);
}

void rest_pin_message_async(const char *channel_id, const char *msg_id, bool pin) {
	if (!channel_id || !channel_id[0] || !msg_id || !msg_id[0]) return;
	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = RJ_PIN_MSG;
	snprintf(j.ch, sizeof(j.ch), "%.31s", channel_id);
	snprintf(j.mid, sizeof(j.mid), "%.31s", msg_id);
	j.add = pin;
	enqueue_job(&j);
}

static void rest_pin_message_run(const char *channel_id, const char *msg_id, bool pin) {
	if (!channel_id || !channel_id[0] || !msg_id || !msg_id[0]) return;
	char path[160], route[96];
	snprintf(path, sizeof(path), "/channels/%s/pins/%s", channel_id, msg_id);
	snprintf(route, sizeof(route), "PIN:/channels/%s/pins", channel_id);
	long code = 0;
	char *resp = api_request(pin ? "PUT" : "DELETE", path, route, NULL, true, &code, NULL);
	if (resp) {
		free(resp);
		async_snap_notify_chat_dirty(channel_id);
		store_wake_ui();
	}
}

void rest_open_dm_async(const char *user_id, const char *display_name) {
	if (!user_id || !user_id[0]) return;
	struct rest_job j;
	memset(&j, 0, sizeof(j));
	j.kind = RJ_OPEN_DM;
	snprintf(j.ch, sizeof(j.ch), "%.31s", user_id);
	snprintf(j.val, sizeof(j.val), "%.95s", display_name ? display_name : "");
	enqueue_job(&j);
}

static void rest_open_dm_run(const char *user_id, const char *display_name) {
	if (!user_id || !user_id[0]) return;
	char body[96];
	snprintf(body, sizeof(body), "{\"recipient_id\":\"%.31s\"}", user_id);
	long code = 0;
	size_t rlen = 0;
	char *resp = api_request("POST", "/users/@me/channels", "POST:/users/@me/channels", body, true, &code, &rlen);
	if (!resp) return;
	const char *p = jscan_ws(resp, resp + rlen), *end = resp + rlen;
	if (p < end && *p == '{') {
		struct jscan_val ch = { p, (size_t)(end - p), 'o' };
		ingest_channel_slice(&ch, "");
		(void)display_name;
		async_snap_notify_lists_dirty();
		store_wake_ui();
	}
	free(resp);
}
