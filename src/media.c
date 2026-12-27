#include "ztdiscord.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <math.h>
#include <png.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <jpeglib.h>

#include <curl/curl.h>
#include <webp/decode.h>
#include <webp/demux.h>
#include "ffmpeg_dyn.h"
#include <stdatomic.h>
#include <time.h>
#include "rlottie_shim.h"

#define MAX_AVATAR_CACHE 256
#define MAX_IMG_CACHE 48
#define MAX_ANIM_CACHE 24
#define MAX_THUMB_CACHE 48
#define MAX_JOB_QUEUE 192
#define MAX_VISIBLE_ANIM_KEYS 64
#define SOFT_ANIM_BUDGET ((MAX_ANIM_CACHE * 3) / 4)
#define MAX_LOTTIE_JSON_BYTES (2u * 1024u * 1024u)
#define MAX_CPU_MEDIA_BYTES (4u * 1024u * 1024u)
#define MAX_ANIM_ATLAS_BYTES (2u * 1024u * 1024u)
#define MAX_MEDIA_DISK_BYTES (48ULL * 1024ULL * 1024ULL)
#define MAX_AVATAR_DISK_BYTES (30ULL * 1024ULL * 1024ULL)
#define MAX_AVATAR_PX 64
#define MAX_EMOJI_PX 64
#define MAX_ATLAS_DIM 2048
#define MAX_STATIC_DIM 4096
#define MAX_STICKER_DIM 160
#define MAX_INLINE_ANIM_DIM 480
#define MEDIA_WORKERS 2
#define MEDIA_CURLM_MAX 10
#define MEDIA_DL_QUEUE_MAX 128
#define MEDIA_DISK_PRUNE_EVERY_WRITES 24
#define MAX_STICKER_DECODES 3
#define MAX_GPU_OP_QUEUE 256
#define MAX_NEG_CACHE 64
#define NEG_CACHE_TTL_MS (5ULL * 60ULL * 1000ULL)
#define MAX_LIVE_ANIMS 8
#define POSTER_IDX_SIZE 2048
#define POSTER_FILE_MAGIC 0x5044545Au
#define MAX_POSTER_DISK_BYTES (64ULL * 1024ULL * 1024ULL)

#define AV_ATLAS_W 1024
#define AV_ATLAS_H 512
#define AV_ATLAS_SLOT_PX 64
#define AV_ATLAS_COLS (AV_ATLAS_W / AV_ATLAS_SLOT_PX)
#define AV_ATLAS_ROWS (AV_ATLAS_H / AV_ATLAS_SLOT_PX)
#define AV_ATLAS_SLOTS (AV_ATLAS_COLS * AV_ATLAS_ROWS)

struct ztd_raw_buf {
	uint8_t *pixels;
	int w, h;
	int stride;
	int fmt; /* GPU_FMT_RGB565 or GPU_FMT_RGBA8 */
	size_t bytes;
};

enum media_job_kind {
	JOB_AVATAR = 1,
	JOB_IMAGE,
	JOB_ANIM,
	JOB_STICKER_ANIM,
	JOB_LOCAL_THUMB,
	JOB_POSTER_LOAD,
	JOB_POSTER_EXTRACT,
	JOB_ANIM_DL_ONLY,
};

struct avatar_entry {
	char key[160];
	struct ztd_raw_buf raw;
	uint64_t last_used;
	bool pending;
	bool failed;
};

struct av_atlas_slot {
	char key[160];
	uint64_t last_used;
	uint64_t used_frame;
	bool used;
};

struct img_entry {
	char key[544];
	char url[512];
	char path[720];
	int max_px;
	struct ztd_raw_buf raw;
	gpu_tex_t tex;
	int tex_w;
	int tex_h;
	uint32_t gen;
	uint64_t last_used;
	uint64_t frame_gen;
	bool pending;
	bool uploading;
	bool failed;
};

struct anim_entry {
	char key[544];
	struct ztd_raw_buf raw;
	struct ztd_anim anim;
	uint32_t gen;
	uint64_t last_used;
	uint64_t frame_gen;
	int offscreen_misses;
	bool pending;
	bool uploading;
	bool failed;
};

struct media_job {
	enum media_job_kind kind;
	char a[160];
	char b[512];
	char c[96];
	char key[544];
	char fallback_url[512];
	MediaKind media_kind;
	int target_px;
	int max_frames;
	int format_type;
	int priority; /* lower = higher priority (closer to viewport center) */
};

enum gpu_op_kind {
	GPU_OP_FREE_TEX = 1,
	GPU_OP_UPLOAD_IMG,
	GPU_OP_UPLOAD_THUMB,
	GPU_OP_UPLOAD_ANIM,
};

struct media_gpu_op {
	enum gpu_op_kind kind;
	gpu_tex_t tex;
	char key[544];
	uint32_t expected_gen;
	uint64_t frame_gen;
	struct ztd_raw_buf raw;
	struct ztd_anim anim;
};

struct worker_scratch {
	struct SwsContext *sws;
	AVPacket *pkt;
	AVFrame *frm;
	uint32_t *lottie_buf;
	size_t lottie_cap;
};

struct dl_req {
	char url[640];
	char dst[768];
	char fallback_url[640];
	int priority;
	struct media_job job;
};

struct dl_active {
	CURL *easy;
	FILE *fp;
	char url[640];
	char dst[768];
	char tmp[832];
	char fallback_url[640];
	bool tried_fallback;
	struct media_job job;
	bool used;
};

struct poster_disk_hdr {
	uint32_t magic;
	uint16_t w;
	uint16_t h;
	uint16_t fmt;
	uint16_t pad;
	uint32_t byte_len;
};

struct poster_idx_entry {
	uint64_t key_hash;
	uint64_t last_used_ms;
	bool used;
};

enum live_dec_kind {
	LIVE_DEC_NONE = 0,
	LIVE_DEC_FFMPEG = 1,
	LIVE_DEC_WEBP = 2,
	LIVE_DEC_LOTTIE = 3,
	LIVE_DEC_GIF = 4,
};

struct gif_anim_dec;

struct live_anim_slot {
	char anim_url[512];
	char disk_path[720];
	MediaKind kind;
	int max_px;
	uint64_t slot_gen;
	bool promoted;
	bool downloading;
	bool download_failed;
	bool is_eof_err;
	bool is_single_frame;
	bool ready[2];
	struct ztd_raw_buf buf[2];
	uint64_t delay_ns[2];
	double decode_ms[2];
	int write_idx;
	int read_idx;
	int in_flight_idx;
	int uploading_idx;
	int fw, fh, fmt;
	gpu_tex_t tex;
	int tex_w, tex_h, tex_fmt;
	uint32_t gen;
	bool has_presented;
	uint64_t next_due_ns;
	uint64_t cur_delay_ns;
	uint64_t last_present_ns;
	uint64_t last_touch_ms;
	int64_t last_pts_ms;
};

struct live_anim_dec {
	uint64_t bound_slot_gen;
	enum live_dec_kind dec_kind;
	bool open_failed;
	bool is_single_frame;
	bool force_rgba;
	int target_px;
	int64_t last_pts_ms;
	int frames_in_cycle;
	/* FFmpeg state */
	AVFormatContext *av_fmt;
	AVCodecContext *av_ctx;
	int av_vidx;
	struct SwsContext *av_sws;
	AVPacket *av_pkt;
	AVFrame *av_frm;
	double av_tb;
	double av_fallback_fps;
	bool av_is_gif;
	/* Pure-C GIF state */
	struct gif_anim_dec *gif;
	/* WebP state */
	WebPAnimDecoder *webp_dec;
	uint8_t *webp_data;
	size_t webp_len;
	int webp_prev_ts_ms;
	uint32_t webp_frame_count;
	/* Lottie state */
	ztd_rlottie_t *lottie_h;
	char *lottie_json;
	size_t lottie_total;
	size_t lottie_cur_frame;
	double lottie_fps;
	uint32_t *lottie_scratch;
	size_t lottie_scratch_cap;
};

struct neg_cache_entry {
	uint64_t url_hash;
	uint64_t expire_ms;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_dl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_dl_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_rlottie_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_gpu_q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_anim_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_anim_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_poster_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_diag_lock = PTHREAD_MUTEX_INITIALIZER;
static struct media_gpu_op g_gpu_q[MAX_GPU_OP_QUEUE];
static int g_gpu_q_head = 0, g_gpu_q_tail = 0, g_gpu_q_count = 0;

static struct live_anim_slot g_live_anims[MAX_LIVE_ANIMS];
static struct live_anim_dec g_live_decs[MAX_LIVE_ANIMS];
static pthread_t g_anim_thread;
static bool g_anim_running = false;
static _Atomic bool g_anim_stop = false;
static uint64_t g_live_slot_gen_seq = 1;
static int g_anim_wake_efd = -1;

static struct poster_idx_entry g_poster_idx[POSTER_IDX_SIZE];
static bool g_poster_idx_inited = false;
static _Atomic uint32_t g_poster_writes_since_prune = 0;

static bool g_gif_diag = false;
static uint64_t g_diag_window_start_ns = 0;
static uint64_t g_diag_frames = 0;
static uint64_t g_diag_total_frames = 0;
static double g_diag_sum_decode_ms = 0.0;
static double g_diag_sum_upload_ms = 0.0;
static double g_diag_sum_present_delta_ms = 0.0;
static double g_diag_sum_frame_delay_ms = 0.0;
static double g_diag_last_avg_decode_ms = 0.0;
static double g_diag_last_avg_upload_ms = 0.0;
static double g_diag_last_avg_present_delta_ms = 0.0;
static double g_diag_last_avg_frame_delay_ms = 0.0;
static double g_diag_last_fps = 0.0;

static struct dl_req g_dl_q[MEDIA_DL_QUEUE_MAX];
static int g_dl_q_count = 0;
static struct dl_active g_dl_active[MEDIA_CURLM_MAX];
static bool g_dl_running = false;
static pthread_t g_dl_thread;
static _Atomic uint32_t g_disk_writes_since_prune = 0;
static _Atomic bool g_picker_scrolling = false;
static _Atomic bool g_touch_active = false;
static _Atomic bool g_dl_trim_req = false;

static struct neg_cache_entry g_neg_cache[MAX_NEG_CACHE];
static int g_neg_next = 0;
static _Atomic int g_sticker_decodes_active = 0;
static _Atomic uint32_t g_media_gen_seq = 1;

static struct avatar_entry g_avatars[MAX_AVATAR_CACHE];
static int g_n_avatars = 0;
static struct img_entry g_imgs[MAX_IMG_CACHE];
static int g_n_imgs = 0;
static struct anim_entry g_anims[MAX_ANIM_CACHE];
static int g_n_anims = 0;
static struct img_entry g_thumbs[MAX_THUMB_CACHE];
static int g_n_thumbs = 0;
static char g_vis_anim_keys[MAX_VISIBLE_ANIM_KEYS][544];
static int g_n_vis_anim_keys = 0;

static gpu_tex_t g_av_atlas_tex = 0;
static struct av_atlas_slot g_av_slots[AV_ATLAS_SLOTS];
static uint64_t g_av_tick = 1;

static struct media_job g_queue[MAX_JOB_QUEUE];
static int g_q_count = 0;
static bool g_running = false;
static _Atomic bool g_stop = false;
static pthread_t g_workers[MEDIA_WORKERS];
static uint64_t g_rev = 1;
static uint64_t g_tick = 1;
static uint64_t g_frame_gen = 0;
static size_t g_mem_bytes = 0;
static uint64_t g_last_prune_ms = 0;
static int64_t g_anim_epoch_ns = 0;

static int64_t media_mono_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static uint64_t media_mono_ms(void) {
	return (uint64_t)(media_mono_ns() / 1000000LL);
}

static void anim_signal_wake(void) {
	int efd = g_anim_wake_efd;
	if (efd < 0) return;
	uint64_t one = 1;
	ssize_t n;
	do {
		n = write(efd, &one, sizeof(one));
	} while (n < 0 && errno == EINTR);
}

int media_anim_wake_fd(void) {
	return g_anim_wake_efd;
}

void media_anim_drain_wake(void) {
	int efd = g_anim_wake_efd;
	if (efd < 0) return;
	uint64_t val = 0;
	while (read(efd, &val, sizeof(val)) > 0) {}
}

uint64_t media_compute_frame_delay_ns(int64_t pts_delta_ms, double fallback_fps, bool is_gif) {
	if (is_gif) {
		if (pts_delta_ms <= 10 || pts_delta_ms > 5000) {
			return 100ULL * 1000000ULL;
		}
		return (uint64_t)pts_delta_ms * 1000000ULL;
	}
	int64_t ms = 0;
	if (pts_delta_ms > 0 && pts_delta_ms < 5000) {
		ms = pts_delta_ms;
	} else if (fallback_fps > 0.1 && fallback_fps <= 120.0) {
		ms = (int64_t)llround(1000.0 / fallback_fps);
	} else {
		return 33ULL * 1000000ULL;
	}
	if (ms < 16) ms = 16;
	if (ms > 200) ms = 200;
	return (uint64_t)ms * 1000000ULL;
}

bool media_tex_needs_realloc(int alloc_w, int alloc_h, int alloc_fmt,
	int new_w, int new_h, int new_fmt) {
	return alloc_w <= 0 || alloc_h <= 0 ||
	       alloc_w != new_w || alloc_h != new_h || alloc_fmt != new_fmt;
}

bool media_gif_composite_frame(uint8_t *canvas_rgba, uint8_t *prev_rgba,
	int canvas_w, int canvas_h,
	const uint8_t *indices, const uint8_t *palette_rgb, int palette_n,
	int fx, int fy, int fw, int fh, int disposal, int trans_idx, uint32_t bg_rgba) {
	if (!canvas_rgba || canvas_w <= 0 || canvas_h <= 0) return false;
	if (canvas_w > 16384 || canvas_h > 16384) return false;

	int64_t x0 = fx;
	int64_t y0 = fy;
	int64_t x1 = (int64_t)fx + (int64_t)fw;
	int64_t y1 = (int64_t)fy + (int64_t)fh;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > canvas_w) x1 = canvas_w;
	if (y1 > canvas_h) y1 = canvas_h;
	if (fw <= 0 || fh <= 0 || x0 >= x1 || y0 >= y1) return true;

	size_t stride = (size_t)canvas_w * 4u;

	if (!indices) {
		/* Post-frame disposal step for clamped rect [x0,x1) x [y0,y1). */
		if (disposal == 2) {
			for (int64_t y = y0; y < y1; y++) {
				uint32_t *row = (uint32_t *)(canvas_rgba + (size_t)y * stride);
				for (int64_t x = x0; x < x1; x++) {
					row[x] = bg_rgba;
				}
			}
		} else if (disposal == 3 && prev_rgba) {
			size_t copy_bytes = (size_t)(x1 - x0) * 4u;
			for (int64_t y = y0; y < y1; y++) {
				size_t off = (size_t)y * stride + (size_t)x0 * 4u;
				memcpy(canvas_rgba + off, prev_rgba + off, copy_bytes);
			}
		}
		return true;
	}

	if (!palette_rgb || palette_n <= 0) return false;

	/* Snapshot before drawing when this frame uses restore-to-previous (disposal == 3). */
	if (disposal == 3 && prev_rgba) {
		size_t copy_bytes = (size_t)(x1 - x0) * 4u;
		for (int64_t y = y0; y < y1; y++) {
			size_t off = (size_t)y * stride + (size_t)x0 * 4u;
			memcpy(prev_rgba + off, canvas_rgba + off, copy_bytes);
		}
	}

	for (int64_t y = y0; y < y1; y++) {
		int64_t sy = y - (int64_t)fy;
		const uint8_t *srow = indices + (size_t)sy * (size_t)fw;
		uint8_t *drow = canvas_rgba + (size_t)y * stride;
		for (int64_t x = x0; x < x1; x++) {
			int64_t sx = x - (int64_t)fx;
			uint8_t idx = srow[sx];
			if ((trans_idx >= 0 && (int)idx == trans_idx) || (int)idx >= palette_n) continue;
			size_t p = (size_t)idx * 3u;
			uint8_t *dp = drow + (size_t)x * 4u;
			dp[0] = palette_rgb[p + 0];
			dp[1] = palette_rgb[p + 1];
			dp[2] = palette_rgb[p + 2];
			dp[3] = 255u;
		}
	}
	return true;
}

bool media_set_touch_active(bool active) {
	bool prev = atomic_exchange_explicit(&g_touch_active, active, memory_order_acq_rel);
	if (prev && !active) {
		pthread_mutex_lock(&g_lock);
		pthread_cond_broadcast(&g_cond);
		pthread_mutex_unlock(&g_lock);
		store_wake_ui();
	}
	return prev;
}

bool media_is_touch_active(void) {
	return atomic_load_explicit(&g_touch_active, memory_order_acquire);
}

static void anim_dl_complete(const char *url, const char *dst, bool ok) {
	if (!url || !url[0]) return;
	bool woke = false;
	pthread_mutex_lock(&g_anim_lock);
	for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
		struct live_anim_slot *s = &g_live_anims[i];
		if (!s->anim_url[0]) continue;
		if (strcmp(s->anim_url, url) == 0) {
			s->downloading = false;
			if (ok && dst && dst[0]) {
				snprintf(s->disk_path, sizeof(s->disk_path), "%s", dst);
				s->download_failed = false;
				if (s->promoted) woke = true;
			} else if (!ok) {
				s->download_failed = true;
			}
		}
	}
	if (woke) pthread_cond_signal(&g_anim_cond);
	pthread_mutex_unlock(&g_anim_lock);
	if (woke) anim_signal_wake();
}

static bool gpu_queue_push(const struct media_gpu_op *op) {
	bool ok = false;
	pthread_mutex_lock(&g_gpu_q_lock);
	if (g_gpu_q_count < MAX_GPU_OP_QUEUE) {
		g_gpu_q[g_gpu_q_tail] = *op;
		g_gpu_q_tail = (g_gpu_q_tail + 1) % MAX_GPU_OP_QUEUE;
		g_gpu_q_count++;
		ok = true;
	}
	pthread_mutex_unlock(&g_gpu_q_lock);
	return ok;
}

static void gpu_queue_free_tex(gpu_tex_t tex) {
	if (!tex) return;
	struct media_gpu_op op;
	memset(&op, 0, sizeof(op));
	op.kind = GPU_OP_FREE_TEX;
	op.tex = tex;
	if (!gpu_queue_push(&op)) {
		/* Queue full: caller is normally on main EGL thread */
		gpu_tex_free(tex);
	}
}

static uint64_t fnv1a64(const char *s);
static bool anim_key_matches_visible_locked(const char *entry_key);

static bool neg_cache_has(const char *url) {
	if (!url || !url[0]) return false;
	uint64_t h = fnv1a64(url);
	uint64_t now = platform_now_ms();
	bool hit = false;
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < MAX_NEG_CACHE; i++) {
		if (g_neg_cache[i].url_hash == h && g_neg_cache[i].expire_ms > now) {
			hit = true;
			break;
		}
	}
	pthread_mutex_unlock(&g_lock);
	return hit;
}

static void neg_cache_add(const char *url) {
	if (!url || !url[0]) return;
	uint64_t h = fnv1a64(url);
	uint64_t exp = platform_now_ms() + NEG_CACHE_TTL_MS;
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < MAX_NEG_CACHE; i++) {
		if (g_neg_cache[i].url_hash == h) {
			g_neg_cache[i].expire_ms = exp;
			pthread_mutex_unlock(&g_lock);
			return;
		}
	}
	g_neg_cache[g_neg_next].url_hash = h;
	g_neg_cache[g_neg_next].expire_ms = exp;
	g_neg_next = (g_neg_next + 1) % MAX_NEG_CACHE;
	pthread_mutex_unlock(&g_lock);
}

static inline uint16_t pack_rgb565(uint32_t r, uint32_t g, uint32_t b) {
	return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static inline uint32_t pack_rgba8(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
	return (a << 24) | (b << 16) | (g << 8) | r;
}

static bool raw_buf_alloc(struct ztd_raw_buf *b, int w, int h, int fmt) {
	memset(b, 0, sizeof(*b));
	if (w <= 0 || h <= 0 || w > MAX_STATIC_DIM || h > MAX_STATIC_DIM) return false;
	uint64_t wh = (uint64_t)w * (uint64_t)h;
	if (wh == 0 || wh > (uint64_t)MAX_STATIC_DIM * (uint64_t)MAX_STATIC_DIM) return false;
	if (wh > UINT64_MAX / 4ULL) return false;
	int bpp = (fmt == GPU_FMT_RGB565) ? 2 : 4;
	uint64_t stride64 = (((uint64_t)w * (uint64_t)bpp) + 3ULL) & ~3ULL;
	if (stride64 == 0 || stride64 > (uint64_t)INT_MAX || stride64 > SIZE_MAX / (size_t)h) return false;
	size_t stride = (size_t)stride64;
	size_t bytes = stride * (size_t)h;
	if (bytes == 0 || bytes > 16u * 1024u * 1024u) return false;
	uint8_t *px = calloc(1, bytes);
	if (!px) return false;
	b->pixels = px;
	b->w = w;
	b->h = h;
	b->stride = (int)stride;
	b->fmt = fmt;
	b->bytes = bytes;
	return true;
}

static void raw_buf_free(struct ztd_raw_buf *b) {
	if (!b) return;
	free(b->pixels);
	memset(b, 0, sizeof(*b));
}

static void sub_mem_locked(size_t b) {
	if (b >= g_mem_bytes) g_mem_bytes = 0;
	else g_mem_bytes -= b;
}

static bool evict_cpu_one_locked(bool include_avatars) {
	int best_kind = 0, best_idx = -1;
	uint64_t best_t = UINT64_MAX;
	for (int i = 0; i < g_n_imgs; i++) {
		if (g_imgs[i].raw.pixels && g_imgs[i].last_used < best_t) {
			best_t = g_imgs[i].last_used; best_kind = 1; best_idx = i;
		}
	}
	for (int i = 0; i < g_n_anims; i++) {
		if (g_anims[i].raw.pixels && g_anims[i].last_used < best_t) {
			best_t = g_anims[i].last_used; best_kind = 2; best_idx = i;
		}
	}
	for (int i = 0; i < g_n_thumbs; i++) {
		if (g_thumbs[i].raw.pixels && g_thumbs[i].last_used < best_t) {
			best_t = g_thumbs[i].last_used; best_kind = 3; best_idx = i;
		}
	}
	if (include_avatars) {
		for (int i = 0; i < g_n_avatars; i++) {
			if (g_avatars[i].raw.pixels && g_avatars[i].last_used < best_t) {
				best_t = g_avatars[i].last_used; best_kind = 4; best_idx = i;
			}
		}
	}
	if (best_idx < 0) return false;
	if (best_kind == 1) {
		sub_mem_locked(g_imgs[best_idx].raw.bytes);
		raw_buf_free(&g_imgs[best_idx].raw);
		if (!g_imgs[best_idx].tex) g_imgs[best_idx].key[0] = '\0';
	} else if (best_kind == 2) {
		sub_mem_locked(g_anims[best_idx].raw.bytes);
		raw_buf_free(&g_anims[best_idx].raw);
		if (!g_anims[best_idx].anim.tex) {
			memset(&g_anims[best_idx].anim, 0, sizeof(g_anims[best_idx].anim));
			g_anims[best_idx].key[0] = '\0';
		}
	} else if (best_kind == 3) {
		sub_mem_locked(g_thumbs[best_idx].raw.bytes);
		raw_buf_free(&g_thumbs[best_idx].raw);
		if (!g_thumbs[best_idx].tex) g_thumbs[best_idx].key[0] = '\0';
	} else if (best_kind == 4) {
		sub_mem_locked(g_avatars[best_idx].raw.bytes);
		raw_buf_free(&g_avatars[best_idx].raw);
		g_avatars[best_idx].key[0] = '\0';
	}
	return true;
}

static void evict_mem_locked(size_t need) {
	while (g_mem_bytes + need > MAX_CPU_MEDIA_BYTES) {
		if (!evict_cpu_one_locked(false)) break;
	}
	while (g_mem_bytes + need > MAX_CPU_MEDIA_BYTES) {
		if (!evict_cpu_one_locked(true)) break;
	}
}

int media_viewport_max_px(void) {
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	int px = zmc.width * scale;
	if (px <= 0) px = 720;
	if (px > 1080) px = 1080;
	return px;
}

static uint64_t fnv1a64(const char *s) {
	uint64_t h = 14695981039346656037ULL;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		h ^= *p;
		h *= 1099511628211ULL;
	}
	return h;
}

static void url_ext(const char *url, char *out, size_t n) {
	const char *q = strchr(url, '?');
	size_t len = q ? (size_t)(q - url) : strlen(url);
	const char *dot = NULL;
	for (size_t i = len; i > 0; i--) {
		if (url[i - 1] == '.') { dot = url + i - 1; break; }
		if (url[i - 1] == '/') break;
	}
	if (dot) {
		size_t elen = (size_t)((url + len) - dot);
		if (elen > 1 && elen <= 6) {
			if (elen >= n) elen = n - 1;
			memcpy(out, dot, elen);
			out[elen] = '\0';
			return;
		}
	}
	snprintf(out, n, ".bin");
}

static void cache_path_for_url(const char *url, char *out, size_t n) {
	char dir[480], ext[12];
	platform_media_dir(dir, sizeof(dir));
	url_ext(url, ext, sizeof(ext));
	snprintf(out, n, "%s/%016llx%s", dir, (unsigned long long)fnv1a64(url), ext);
}

static size_t file_write_cb(void *ptr, size_t size, size_t nmemb, void *ud) {
	return fwrite(ptr, size, nmemb, (FILE *)ud);
}

static bool download_file_curl(CURL *shared, const char *url, const char *dst) {
	if (!url || !url[0] || !dst || !dst[0]) return false;
	if (neg_cache_has(url)) return false;
	char tmp[800];
	int tn = snprintf(tmp, sizeof(tmp), "%s.%lu.part", dst, (unsigned long)pthread_self());
	if (tn < 0 || (size_t)tn >= sizeof(tmp)) return false;
	FILE *f = fopen(tmp, "wb");
	if (!f) return false;
	CURL *c = shared ? shared : curl_easy_init();
	if (!c) { fclose(f); unlink(tmp); return false; }
	if (shared) curl_easy_reset(c);
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, file_write_cb);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 8L);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 4L);
	curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
	curl_easy_setopt(c, CURLOPT_MAXCONNECTS, 3L);
#ifdef CURL_HTTP_VERSION_2TLS
	curl_easy_setopt(c, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
#endif
	curl_easy_setopt(c, CURLOPT_USERAGENT, ZTD_WEB_UA);
	CURLcode rc = curl_easy_perform(c);
	long code = 0;
	curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
	if (!shared) curl_easy_cleanup(c);
	bool wr_ok = (fflush(f) == 0 && !ferror(f));
	if (fclose(f) != 0) wr_ok = false;
	struct stat st;
	bool has_body = (stat(tmp, &st) == 0 && st.st_size > 0);
	if (rc != CURLE_OK || code != 200 || !wr_ok || !has_body) {
		unlink(tmp);
		if (code == 404 || code == 410) neg_cache_add(url);
		return false;
	}
	if (rename(tmp, dst) != 0) { unlink(tmp); return false; }
	return true;
}

static bool download_to_cache_curl(CURL *shared, const char *url, char *path_out, size_t path_n) {
	if (!url || !url[0]) return false;
	char dst[720];
	cache_path_for_url(url, dst, sizeof(dst));
	struct stat st;
	if (stat(dst, &st) == 0 && st.st_size > 0) {
		if (path_out) snprintf(path_out, path_n, "%s", dst);
		return true;
	}
	if (!download_file_curl(shared, url, dst)) return false;
	if (path_out) snprintf(path_out, path_n, "%s", dst);
	return true;
}

bool media_download_to_cache(const char *url, char *path_out, size_t path_n) {
	return download_to_cache_curl(NULL, url, path_out, path_n);
}

struct disk_file {
	char path[1024];
	time_t mtime;
	off_t size;
};

static int cmp_disk_file(const void *a, const void *b) {
	const struct disk_file *fa = a, *fb = b;
	if (fa->mtime < fb->mtime) return -1;
	if (fa->mtime > fb->mtime) return 1;
	return 0;
}

static void prune_dir_limit(const char *dir, unsigned long long max_bytes) {
	DIR *d = opendir(dir);
	if (!d) return;
	int cap = 128, n = 0;
	struct disk_file *files = malloc((size_t)cap * sizeof(*files));
	if (!files) { closedir(d); return; }
	unsigned long long total = 0;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.' || strstr(de->d_name, ".part")) continue;
		char p[1024];
		int pn = snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
		if (pn < 0 || (size_t)pn >= sizeof(p)) continue;
		struct stat st;
		if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
		if (n >= cap) {
			cap *= 2;
			struct disk_file *nf = realloc(files, (size_t)cap * sizeof(*files));
			if (!nf) break;
			files = nf;
		}
		memcpy(files[n].path, p, (size_t)pn + 1);
		files[n].mtime = st.st_mtime;
		files[n].size = st.st_size;
		total += (unsigned long long)st.st_size;
		n++;
	}
	closedir(d);
	if (total > max_bytes && n > 0) {
		qsort(files, (size_t)n, sizeof(*files), cmp_disk_file);
		unsigned long long target = (max_bytes * 3ULL) / 4ULL;
		for (int i = 0; i < n && total > target; i++) {
			unlink(files[i].path);
			total -= (unsigned long long)files[i].size;
		}
	}
	free(files);
}

static void prune_disk_cache_force(void) {
	char mdir[512], adir[512];
	platform_media_dir(mdir, sizeof(mdir));
	platform_avatar_dir(adir, sizeof(adir));
	prune_dir_limit(mdir, MAX_MEDIA_DISK_BYTES);
	prune_dir_limit(adir, MAX_AVATAR_DISK_BYTES);
	atomic_store_explicit(&g_disk_writes_since_prune, 0u, memory_order_release);
}

static void prune_disk_cache(void) {
	uint64_t now = platform_now_ms();
	pthread_mutex_lock(&g_lock);
	if (now - g_last_prune_ms < 15000) {
		pthread_mutex_unlock(&g_lock);
		return;
	}
	g_last_prune_ms = now;
	pthread_mutex_unlock(&g_lock);
	prune_disk_cache_force();
}

static void disk_note_write_and_maybe_prune(void) {
	uint32_t w = atomic_fetch_add_explicit(&g_disk_writes_since_prune, 1u, memory_order_acq_rel) + 1u;
	if (w >= MEDIA_DISK_PRUNE_EVERY_WRITES) {
		prune_disk_cache();
	}
}

static uint8_t *read_all_file(const char *path, size_t *len_out) {
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	if (sz <= 0 || sz > 24 * 1024 * 1024) { fclose(f); return NULL; }
	fseek(f, 0, SEEK_SET);
	uint8_t *buf = malloc((size_t)sz + 1);
	if (!buf) { fclose(f); return NULL; }
	size_t n = fread(buf, 1, (size_t)sz, f);
	fclose(f);
	if (n == 0) { free(buf); return NULL; }
	buf[n] = '\0';
	*len_out = n;
	return buf;
}

static bool is_custom_emoji_url(const char *url) {
	return url && strstr(url, "/emojis/") != NULL;
}

static bool cache_file_exists(const char *path) {
	if (!path || !path[0]) return false;
	struct stat st;
	return (stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0);
}

static void calc_fit_dims(int sw, int sh, int max_px, bool even_w, int *dw_out, int *dh_out) {
	if (sw <= 0 || sh <= 0) {
		*dw_out = 1;
		*dh_out = 1;
		return;
	}
	int dw = sw, dh = sh;
	if (max_px > 0 && (dw > max_px || dh > max_px)) {
		if (dw >= dh) { dh = (int)((int64_t)sh * max_px / sw); dw = max_px; }
		else { dw = (int)((int64_t)sw * max_px / sh); dh = max_px; }
	}
	if (dw < 1) dw = 1;
	if (dh < 1) dh = 1;
	if (even_w && dw > 1 && (dw & 1)) dw &= ~1;
	*dw_out = dw;
	*dh_out = dh;
}

struct ztd_jpeg_err {
	struct jpeg_error_mgr pub;
	jmp_buf jmp;
};

static void ztd_jpeg_error_exit(j_common_ptr cinfo) {
	struct ztd_jpeg_err *err = (struct ztd_jpeg_err *)cinfo->err;
	longjmp(err->jmp, 1);
}

static void scale_rgb_row_to_565(const uint8_t *srow, int sw, int ch, uint16_t *drow, int dw) {
	if (!srow || !drow || sw <= 0 || dw <= 0 || ch <= 0) return;
	for (int x = 0; x < dw; x++) {
		int sx = (int)((int64_t)x * sw / dw);
		if (sx >= sw) sx = sw - 1;
		const uint8_t *p = srow + (size_t)sx * (size_t)ch;
		uint32_t r = p[0], g = ch >= 3 ? p[1] : p[0], b = ch >= 3 ? p[2] : p[0];
		drow[x] = pack_rgb565(r, g, b);
	}
}

static void scale_rgb_row_to_rgba8(const uint8_t *srow, int sw, int ch, uint32_t *drow, int dw) {
	if (!srow || !drow || sw <= 0 || dw <= 0 || ch <= 0) return;
	for (int x = 0; x < dw; x++) {
		int sx = (int)((int64_t)x * sw / dw);
		if (sx >= sw) sx = sw - 1;
		const uint8_t *p = srow + (size_t)sx * (size_t)ch;
		uint32_t r = p[0], g = ch >= 3 ? p[1] : p[0], b = ch >= 3 ? p[2] : p[0];
		uint32_t a = ch >= 4 ? p[3] : 255u;
		drow[x] = pack_rgba8(r, g, b, a);
	}
}

static bool decode_jpeg_raw(const char *path, int max_px, struct ztd_raw_buf *out) {
	memset(out, 0, sizeof(*out));
	FILE *volatile f = fopen(path, "rb");
	if (!f) return false;
	struct jpeg_decompress_struct cinfo;
	struct ztd_jpeg_err jerr;
	uint8_t *volatile rowbuf = NULL;
	volatile bool started = false;
	struct ztd_raw_buf rb_out;
	memset(&rb_out, 0, sizeof(rb_out));

	cinfo.err = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit = ztd_jpeg_error_exit;
	if (setjmp(jerr.jmp)) {
		if (started) jpeg_abort_decompress(&cinfo);
		jpeg_destroy_decompress(&cinfo);
		free(rowbuf);
		raw_buf_free(&rb_out);
		fclose(f);
		return false;
	}
	jpeg_create_decompress(&cinfo);
	jpeg_stdio_src(&cinfo, f);
	if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
		jpeg_destroy_decompress(&cinfo);
		fclose(f);
		return false;
	}
	if (cinfo.image_width == 0 || cinfo.image_height == 0 ||
	    cinfo.image_width > 16384u || cinfo.image_height > 16384u) {
		jpeg_destroy_decompress(&cinfo);
		fclose(f);
		return false;
	}
	int max_src = cinfo.image_width > cinfo.image_height ? (int)cinfo.image_width : (int)cinfo.image_height;
	int denom = 1;
	if (max_px > 0) {
		if (max_src >= max_px * 8) denom = 8;
		else if (max_src >= max_px * 4) denom = 4;
		else if (max_src >= max_px * 2) denom = 2;
	}
	cinfo.scale_num = 1;
	cinfo.scale_denom = (unsigned int)denom;
	cinfo.out_color_space = JCS_RGB;
	jpeg_start_decompress(&cinfo);
	started = true;

	int sw = (int)cinfo.output_width;
	int sh = (int)cinfo.output_height;
	int ch = cinfo.output_components;
	int dw = 0, dh = 0;
	calc_fit_dims(sw, sh, max_px, true, &dw, &dh);
	if (sw <= 0 || sh <= 0 || ch <= 0 || ch > 4 || sw > MAX_STATIC_DIM || sh > MAX_STATIC_DIM ||
	    (size_t)sw > SIZE_MAX / (size_t)ch ||
	    !raw_buf_alloc(&rb_out, dw, dh, GPU_FMT_RGB565)) {
		jpeg_abort_decompress(&cinfo);
		jpeg_destroy_decompress(&cinfo);
		fclose(f);
		return false;
	}
	rowbuf = malloc((size_t)sw * (size_t)ch);
	if (!rowbuf) {
		jpeg_abort_decompress(&cinfo);
		jpeg_destroy_decompress(&cinfo);
		raw_buf_free(&rb_out);
		fclose(f);
		return false;
	}
	int next_dy = 0;
	while ((int)cinfo.output_scanline < sh && next_dy < dh) {
		int cur_y = (int)cinfo.output_scanline;
		JSAMPROW rp = rowbuf;
		JDIMENSION got = jpeg_read_scanlines(&cinfo, &rp, 1);
		if (got == 0) break;
		while (next_dy < dh && (int)((int64_t)next_dy * sh / dh) == cur_y) {
			scale_rgb_row_to_565(rowbuf, sw, ch, (uint16_t *)(rb_out.pixels + next_dy * rb_out.stride), dw);
			next_dy++;
		}
	}
	if (next_dy == 0) {
		jpeg_abort_decompress(&cinfo);
		jpeg_destroy_decompress(&cinfo);
		free(rowbuf);
		raw_buf_free(&rb_out);
		fclose(f);
		return false;
	}
	if ((int)cinfo.output_scanline >= sh) jpeg_finish_decompress(&cinfo);
	else jpeg_abort_decompress(&cinfo);
	jpeg_destroy_decompress(&cinfo);
	free(rowbuf);
	fclose(f);
	*out = rb_out;
	return true;
}

static bool decode_png_raw(const char *path, int max_px, bool force_rgba, struct ztd_raw_buf *out) {
	memset(out, 0, sizeof(*out));
	FILE *volatile f = fopen(path, "rb");
	if (!f) return false;
	uint8_t sig[8];
	if (fread(sig, 1, 8, f) != 8 || png_sig_cmp(sig, 0, 8) != 0) { fclose(f); return false; }
	png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
	if (!png) { fclose(f); return false; }
	png_infop info = png_create_info_struct(png);
	if (!info) { png_destroy_read_struct(&png, NULL, NULL); fclose(f); return false; }

	uint8_t *volatile rowbuf = NULL;
	uint8_t *volatile fullbuf = NULL;
	png_bytep *volatile rows = NULL;
	struct ztd_raw_buf rb_out;
	memset(&rb_out, 0, sizeof(rb_out));

	if (setjmp(png_jmpbuf(png))) {
		png_destroy_read_struct(&png, &info, NULL);
		free(rows);
		free(fullbuf);
		free(rowbuf);
		raw_buf_free(&rb_out);
		fclose(f);
		return false;
	}

	png_init_io(png, f);
	png_set_sig_bytes(png, 8);
	png_read_info(png, info);

	png_uint_32 pw = 0, ph = 0;
	int bit_depth = 0, color_type = 0, interlace = 0;
	png_get_IHDR(png, info, &pw, &ph, &bit_depth, &color_type, &interlace, NULL, NULL);
	if (pw == 0 || ph == 0 || pw > MAX_STATIC_DIM || ph > MAX_STATIC_DIM) {
		png_destroy_read_struct(&png, &info, NULL);
		fclose(f);
		return false;
	}
	bool has_alpha = ((color_type & PNG_COLOR_MASK_ALPHA) != 0) || (png_get_valid(png, info, PNG_INFO_tRNS) != 0);
	bool use_rgba = force_rgba || has_alpha;

	if (bit_depth == 16) png_set_strip_16(png);
	if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
	if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
	if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
	if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
	if (use_rgba && !(color_type & PNG_COLOR_MASK_ALPHA) && !png_get_valid(png, info, PNG_INFO_tRNS)) {
		png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
	}
	int passes = (interlace != PNG_INTERLACE_NONE) ? png_set_interlace_handling(png) : 1;
	png_read_update_info(png, info);

	size_t rb = png_get_rowbytes(png, info);
	int ch = (int)png_get_channels(png, info);
	int sw = (int)pw, sh = (int)ph;
	if (rb == 0 || ch <= 0 || ch > 4 || rb < (size_t)sw * (size_t)ch) {
		png_destroy_read_struct(&png, &info, NULL);
		fclose(f);
		return false;
	}
	int dw = 0, dh = 0;
	calc_fit_dims(sw, sh, max_px, !use_rgba, &dw, &dh);

	if (!raw_buf_alloc(&rb_out, dw, dh, use_rgba ? GPU_FMT_RGBA8 : GPU_FMT_RGB565)) {
		png_destroy_read_struct(&png, &info, NULL);
		fclose(f);
		return false;
	}

	if (passes == 1) {
		rowbuf = malloc(rb);
		if (!rowbuf) longjmp(png_jmpbuf(png), 1);
		int next_dy = 0;
		for (int y = 0; y < sh; y++) {
			png_read_row(png, rowbuf, NULL);
			while (next_dy < dh && (int)((int64_t)next_dy * sh / dh) == y) {
				if (use_rgba) scale_rgb_row_to_rgba8(rowbuf, sw, ch, (uint32_t *)(rb_out.pixels + next_dy * rb_out.stride), dw);
				else scale_rgb_row_to_565(rowbuf, sw, ch, (uint16_t *)(rb_out.pixels + next_dy * rb_out.stride), dw);
				next_dy++;
			}
		}
		free(rowbuf);
		rowbuf = NULL;
	} else {
		if ((uint64_t)sw * (uint64_t)sh > 4096ULL * 4096ULL || rb > 65536u || rb > SIZE_MAX / (size_t)sh) longjmp(png_jmpbuf(png), 1);
		fullbuf = malloc(rb * (size_t)sh);
		rows = malloc(sizeof(png_bytep) * (size_t)sh);
		if (!fullbuf || !rows) longjmp(png_jmpbuf(png), 1);
		for (int y = 0; y < sh; y++) rows[y] = fullbuf + (size_t)y * rb;
		png_read_image(png, rows);
		for (int dy = 0; dy < dh; dy++) {
			int sy = (int)((int64_t)dy * sh / dh);
			if (use_rgba) scale_rgb_row_to_rgba8(rows[sy], sw, ch, (uint32_t *)(rb_out.pixels + dy * rb_out.stride), dw);
			else scale_rgb_row_to_565(rows[sy], sw, ch, (uint16_t *)(rb_out.pixels + dy * rb_out.stride), dw);
		}
		free(rows); rows = NULL;
		free(fullbuf); fullbuf = NULL;
	}
	png_destroy_read_struct(&png, &info, NULL);
	fclose(f);
	*out = rb_out;
	return true;
}

static bool decode_static_webp_raw(const char *path, int max_px, bool force_rgba, struct ztd_raw_buf *out) {
	memset(out, 0, sizeof(*out));
	size_t len = 0;
	uint8_t *buf = read_all_file(path, &len);
	if (!buf || len < 12) { free(buf); return false; }
	WebPDecoderConfig cfg;
	if (!WebPInitDecoderConfig(&cfg) ||
	    WebPGetFeatures(buf, len, &cfg.input) != VP8_STATUS_OK ||
	    cfg.input.width <= 0 || cfg.input.height <= 0 ||
	    cfg.input.width > MAX_STATIC_DIM || cfg.input.height > MAX_STATIC_DIM) {
		free(buf);
		return false;
	}
	bool use_rgba = force_rgba || (cfg.input.has_alpha != 0);
	int dw = 0, dh = 0;
	calc_fit_dims(cfg.input.width, cfg.input.height, max_px, !use_rgba, &dw, &dh);
	cfg.options.use_scaling = 1;
	cfg.options.scaled_width = dw;
	cfg.options.scaled_height = dh;

	if (!raw_buf_alloc(out, dw, dh, use_rgba ? GPU_FMT_RGBA8 : GPU_FMT_RGB565)) {
		free(buf);
		return false;
	}
	if (use_rgba) {
		cfg.output.colorspace = MODE_RGBA;
		cfg.output.u.RGBA.rgba = out->pixels;
		cfg.output.u.RGBA.stride = out->stride;
		cfg.output.u.RGBA.size = out->bytes;
		cfg.output.is_external_memory = 1;
		VP8StatusCode st = WebPDecode(buf, len, &cfg);
		WebPFreeDecBuffer(&cfg.output);
		free(buf);
		if (st != VP8_STATUS_OK) { raw_buf_free(out); return false; }
	} else {
		if ((size_t)dw > SIZE_MAX / 3u) { raw_buf_free(out); free(buf); return false; }
		size_t rstride = (size_t)dw * 3u;
		if (rstride > SIZE_MAX / (size_t)dh) { raw_buf_free(out); free(buf); return false; }
		uint8_t *rgb = malloc(rstride * (size_t)dh);
		if (!rgb) { raw_buf_free(out); free(buf); return false; }
		cfg.output.colorspace = MODE_RGB;
		cfg.output.u.RGBA.rgba = rgb;
		cfg.output.u.RGBA.stride = (int)rstride;
		cfg.output.u.RGBA.size = rstride * (size_t)dh;
		cfg.output.is_external_memory = 1;
		VP8StatusCode st = WebPDecode(buf, len, &cfg);
		WebPFreeDecBuffer(&cfg.output);
		free(buf);
		if (st != VP8_STATUS_OK) { free(rgb); raw_buf_free(out); return false; }
		for (int y = 0; y < dh; y++) {
			scale_rgb_row_to_565(rgb + (size_t)y * rstride, dw, 3, (uint16_t *)(out->pixels + y * out->stride), dw);
		}
		free(rgb);
	}
	return true;
}

static bool decode_gif_frame0_raw(const char *path, int max_px, struct ztd_raw_buf *out);

static bool decode_single_ffmpeg_raw(const char *path, int max_px, bool force_rgba,
	struct worker_scratch *sc, struct ztd_raw_buf *out) {
	memset(out, 0, sizeof(*out));
	if (!ztd_ffmpeg_ensure_loaded()) return false;
	const struct ztd_ffmpeg_api *ff = ztd_ffmpeg_api();
	if (!ff) return false;
	AVFormatContext *fmt = NULL;
	if (ff->avformat_open_input(&fmt, path, NULL, NULL) < 0) return false;
	if (ff->avformat_find_stream_info(fmt, NULL) < 0) { ff->avformat_close_input(&fmt); return false; }
	int vidx = ff->av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	if (vidx < 0) { ff->avformat_close_input(&fmt); return false; }
	AVStream *st = fmt->streams[vidx];
	const AVCodec *codec = ff->avcodec_find_decoder(st->codecpar->codec_id);
	AVCodecContext *ctx = codec ? ff->avcodec_alloc_context3(codec) : NULL;
	if (!ctx) { ff->avformat_close_input(&fmt); return false; }
	ff->avcodec_parameters_to_context(ctx, st->codecpar);
	ctx->thread_count = 1;
	if (ff->avcodec_open2(ctx, codec, NULL) < 0) {
		ff->avcodec_free_context(&ctx);
		ff->avformat_close_input(&fmt);
		return false;
	}
	AVPacket *pkt = (sc && sc->pkt) ? sc->pkt : ff->av_packet_alloc();
	AVFrame *frm = (sc && sc->frm) ? sc->frm : ff->av_frame_alloc();
	if (sc && !sc->pkt && pkt) sc->pkt = pkt;
	if (sc && !sc->frm && frm) sc->frm = frm;
	bool own_pkt = (!sc || pkt != sc->pkt);
	bool own_frm = (!sc || frm != sc->frm);
	bool ok = false;
	bool got = false;
	if (pkt && frm) {
		while (ff->av_read_frame(fmt, pkt) >= 0 && !got) {
			if (pkt->stream_index == vidx && ff->avcodec_send_packet(ctx, pkt) == 0) {
				if (ff->avcodec_receive_frame(ctx, frm) == 0) got = true;
			}
			ff->av_packet_unref(pkt);
		}
		if (!got) {
			ff->avcodec_send_packet(ctx, NULL);
			if (ff->avcodec_receive_frame(ctx, frm) == 0) got = true;
		}
	}
	if (got && ctx->width > 0 && ctx->height > 0 &&
	    ctx->width <= MAX_STATIC_DIM && ctx->height <= MAX_STATIC_DIM &&
	    frm->data[0] != NULL && frm->linesize[0] != 0) {
		const AVPixFmtDescriptor *desc = ff->av_pix_fmt_desc_get(ctx->pix_fmt);
		bool has_alpha = desc && ((desc->flags & AV_PIX_FMT_FLAG_ALPHA) || (desc->flags & AV_PIX_FMT_FLAG_PAL));
		bool use_rgba = force_rgba || has_alpha;
		int dw = 0, dh = 0;
		calc_fit_dims(ctx->width, ctx->height, max_px, !use_rgba, &dw, &dh);
		enum AVPixelFormat dst_pf = use_rgba ? AV_PIX_FMT_RGBA : AV_PIX_FMT_RGB565LE;
		struct SwsContext *sws = ff->sws_getCachedContext(sc ? sc->sws : NULL,
			ctx->width, ctx->height, ctx->pix_fmt,
			dw, dh, dst_pf, SWS_BILINEAR, NULL, NULL, NULL);
		if (sc && sws) sc->sws = sws;
		if (sws && raw_buf_alloc(out, dw, dh, use_rgba ? GPU_FMT_RGBA8 : GPU_FMT_RGB565)) {
			uint8_t *dstp[4] = { out->pixels, NULL, NULL, NULL };
			int dsts[4] = { out->stride, 0, 0, 0 };
			ff->sws_scale(sws, (const uint8_t *const *)frm->data, frm->linesize, 0, ctx->height, dstp, dsts);
			ok = true;
		}
		if (!sc && sws) ff->sws_freeContext(sws);
	}
	if (frm) ff->av_frame_unref(frm);
	if (pkt) ff->av_packet_unref(pkt);
	if (own_frm) ff->av_frame_free(&frm);
	if (own_pkt) ff->av_packet_free(&pkt);
	ff->avcodec_free_context(&ctx);
	ff->avformat_close_input(&fmt);
	return ok;
}

static bool decode_image_raw_sc(const char *path, int max_px, bool force_rgba,
	struct worker_scratch *sc, struct ztd_raw_buf *out) {
	FILE *f = fopen(path, "rb");
	if (!f) return false;
	uint8_t hdr[12];
	size_t n = fread(hdr, 1, sizeof(hdr), f);
	fclose(f);
	if (n >= 3 && hdr[0] == 0xFF && hdr[1] == 0xD8 && hdr[2] == 0xFF) {
		if (!force_rgba) return decode_jpeg_raw(path, max_px, out);
		struct ztd_raw_buf tmp;
		if (!decode_jpeg_raw(path, max_px, &tmp)) return false;
		if (!raw_buf_alloc(out, tmp.w, tmp.h, GPU_FMT_RGBA8)) { raw_buf_free(&tmp); return false; }
		for (int y = 0; y < tmp.h; y++) {
			const uint16_t *sr = (const uint16_t *)(tmp.pixels + y * tmp.stride);
			uint32_t *dr = (uint32_t *)(out->pixels + y * out->stride);
			for (int x = 0; x < tmp.w; x++) {
				uint16_t p = sr[x];
				uint32_t r = ((p >> 11) & 0x1Fu) * 255u / 31u;
				uint32_t g = ((p >> 5) & 0x3Fu) * 255u / 63u;
				uint32_t b = (p & 0x1Fu) * 255u / 31u;
				dr[x] = pack_rgba8(r, g, b, 255u);
			}
		}
		raw_buf_free(&tmp);
		return true;
	}
	if (n >= 8 && hdr[0] == 0x89 && hdr[1] == 0x50 && hdr[2] == 0x4E && hdr[3] == 0x47 &&
	    hdr[4] == 0x0D && hdr[5] == 0x0A && hdr[6] == 0x1A && hdr[7] == 0x0A) {
		return decode_png_raw(path, max_px, force_rgba, out);
	}
	if (n >= 12 && memcmp(hdr, "RIFF", 4) == 0 && memcmp(hdr + 8, "WEBP", 4) == 0) {
		return decode_static_webp_raw(path, max_px, force_rgba, out);
	}
	if (n >= 6 && (memcmp(hdr, "GIF87a", 6) == 0 || memcmp(hdr, "GIF89a", 6) == 0)) {
		return decode_gif_frame0_raw(path, max_px, out);
	}
	if (decode_single_ffmpeg_raw(path, max_px, force_rgba, sc, out)) return true;
	return decode_static_webp_raw(path, max_px, force_rgba, out);
}

static bool decode_avatar_raw_sc(const char *path, struct worker_scratch *sc, struct ztd_raw_buf *out) {
	struct ztd_raw_buf src;
	if (!decode_image_raw_sc(path, 128, true, sc, &src)) return false;
	if (src.w == AV_ATLAS_SLOT_PX && src.h == AV_ATLAS_SLOT_PX && src.fmt == GPU_FMT_RGBA8) {
		*out = src;
		return true;
	}
	if (!raw_buf_alloc(out, AV_ATLAS_SLOT_PX, AV_ATLAS_SLOT_PX, GPU_FMT_RGBA8)) {
		raw_buf_free(&src);
		return false;
	}
	int side = src.w < src.h ? src.w : src.h;
	int ox = (src.w - side) / 2;
	int oy = (src.h - side) / 2;
	for (int dy = 0; dy < AV_ATLAS_SLOT_PX; dy++) {
		int sy = oy + (int)((int64_t)dy * side / AV_ATLAS_SLOT_PX);
		const uint32_t *srow = (const uint32_t *)(src.pixels + sy * src.stride);
		uint32_t *drow = (uint32_t *)(out->pixels + dy * out->stride);
		for (int dx = 0; dx < AV_ATLAS_SLOT_PX; dx++) {
			int sx = ox + (int)((int64_t)dx * side / AV_ATLAS_SLOT_PX);
			drow[dx] = srow[sx];
		}
	}
	raw_buf_free(&src);
	return true;
}

static size_t estimate_atlas_bytes(int fw, int fh, int n_frames, int bpp, int *cols_out, int *rows_out) {
	int cols = (int)ceil(sqrt((double)n_frames));
	if (cols < 1) cols = 1;
	while (cols * fw > MAX_ATLAS_DIM && cols > 1) cols--;
	int rows = (n_frames + cols - 1) / cols;
	size_t stride = ((size_t)cols * (size_t)fw * (size_t)bpp + 3u) & ~3u;
	if (cols_out) *cols_out = cols;
	if (rows_out) *rows_out = rows;
	return stride * (size_t)(rows * fh);
}

static bool anim_atlas_alloc_fmt(struct ztd_raw_buf *raw, struct ztd_anim *a, int fw, int fh, int n_frames, int fmt) {
	if (fw <= 0 || fh <= 0 || n_frames <= 0) return false;
	if (n_frames > 64) n_frames = 64;
	int bpp = (fmt == GPU_FMT_RGB565) ? 2 : 4;
	if (fmt == GPU_FMT_RGB565 && fw > 1 && (fw & 1)) fw &= ~1;
	int cols = 1, rows = 1;
	for (;;) {
		size_t bytes = estimate_atlas_bytes(fw, fh, n_frames, bpp, &cols, &rows);
		if (cols * fw <= MAX_ATLAS_DIM && rows * fh <= MAX_ATLAS_DIM && bytes <= MAX_ANIM_ATLAS_BYTES) break;
		if (fw > 64 || fh > 64) {
			double scale = sqrt((double)MAX_ANIM_ATLAS_BYTES / (double)(bytes > 0 ? bytes : 1));
			if (scale > 0.9) scale = 0.85;
			int nfw = (int)fmax(16, floor(fw * scale));
			int nfh = (int)fmax(16, floor(fh * scale));
			if (fmt == GPU_FMT_RGB565 && nfw > 1 && (nfw & 1)) nfw &= ~1;
			if (nfw < fw || nfh < fh) { fw = nfw; fh = nfh; continue; }
		}
		if (n_frames > 4) {
			n_frames = (n_frames * 3) / 4;
			if (n_frames < 1) n_frames = 1;
			continue;
		}
		if (fw <= 16 || fh <= 16) return false;
		fw = (fw > 32) ? (fw * 3) / 4 : 16;
		fh = (fh > 32) ? (fh * 3) / 4 : 16;
		if (fmt == GPU_FMT_RGB565 && fw > 1 && (fw & 1)) fw &= ~1;
	}
	if (!raw_buf_alloc(raw, cols * fw, rows * fh, fmt)) return false;
	a->tex = 0;
	a->w = raw->w;
	a->h = raw->h;
	a->frame_w = fw;
	a->frame_h = fh;
	a->cols = cols;
	a->rows = rows;
	a->n_frames = n_frames;
	a->total_ms = 0;
	return true;
}

static bool decode_anim_webp_raw(const char *path, int target_px, int max_frames, struct ztd_raw_buf *raw_out, struct ztd_anim *out) {
	size_t len = 0;
	uint8_t *buf = read_all_file(path, &len);
	if (!buf) return false;
	WebPData data = { buf, len };
	WebPAnimDecoderOptions opt;
	WebPAnimDecoderOptionsInit(&opt);
	opt.color_mode = MODE_RGBA;
	WebPAnimDecoder *dec = WebPAnimDecoderNew(&data, &opt);
	if (!dec) { free(buf); return false; }
	WebPAnimInfo info;
	if (!WebPAnimDecoderGetInfo(dec, &info) ||
	    info.canvas_width == 0 || info.canvas_height == 0 ||
	    info.canvas_width > MAX_STATIC_DIM || info.canvas_height > MAX_STATIC_DIM ||
	    info.frame_count == 0) {
		WebPAnimDecoderDelete(dec);
		free(buf);
		return false;
	}
	int sw = (int)info.canvas_width, sh = (int)info.canvas_height;
	int fw = 0, fh = 0;
	calc_fit_dims(sw, sh, target_px, false, &fw, &fh);
	if (max_frames <= 0 || max_frames > 24) max_frames = 24;
	int total = (int)info.frame_count;
	int step = (total > max_frames) ? (total + max_frames - 1) / max_frames : 1;
	int take = (total + step - 1) / step;
	if (take > max_frames) take = max_frames;

	memset(raw_out, 0, sizeof(*raw_out));
	memset(out, 0, sizeof(*out));
	if (!anim_atlas_alloc_fmt(raw_out, out, fw, fh, take, GPU_FMT_RGBA8)) {
		WebPAnimDecoderDelete(dec);
		free(buf);
		return false;
	}
	if (out->n_frames < take) {
		take = out->n_frames;
		step = (total > take) ? (total + take - 1) / take : 1;
	}
	uint32_t *adst = (uint32_t *)raw_out->pixels;
	int astride = raw_out->stride / 4;
	int idx = 0, out_idx = 0, prev_ts = 0;
	while (WebPAnimDecoderHasMoreFrames(dec) && out_idx < take) {
		uint8_t *rgba = NULL;
		int ts = 0;
		if (!WebPAnimDecoderGetNext(dec, &rgba, &ts) || !rgba) break;
		int dur = ts - prev_ts;
		prev_ts = ts;
		if (dur <= 10) dur = 100;
		if (idx % step == 0) {
			int cx = (out_idx % out->cols) * out->frame_w;
			int cy = (out_idx / out->cols) * out->frame_h;
			if (cx >= 0 && cy >= 0 && cx + out->frame_w <= raw_out->w && cy + out->frame_h <= raw_out->h) {
				uint32_t *fdst = adst + cy * astride + cx;
				const uint32_t *src32 = (const uint32_t *)rgba;
				for (int y = 0; y < out->frame_h; y++) {
					int sy = (int)((int64_t)y * sh / out->frame_h);
					if (sy < 0) sy = 0;
					if (sy >= sh) sy = sh - 1;
					const uint32_t *srow = src32 + sy * sw;
					uint32_t *drow = fdst + y * astride;
					for (int x = 0; x < out->frame_w; x++) {
						int sx = (int)((int64_t)x * sw / out->frame_w);
						if (sx < 0) sx = 0;
						if (sx >= sw) sx = sw - 1;
						drow[x] = srow[sx];
					}
				}
				out->frame_ms[out_idx] = dur * step;
				out->total_ms += out->frame_ms[out_idx];
				out_idx++;
			}
		}
		idx++;
	}
	out->n_frames = out_idx;
	WebPAnimDecoderDelete(dec);
	free(buf);
	if (out_idx <= 0) {
		raw_buf_free(raw_out);
		memset(out, 0, sizeof(*out));
		return false;
	}
	return true;
}

static const AVInputFormat *detect_ffmpeg_format(const struct ztd_ffmpeg_api *ff, const char *path) {
	if (!ff) return NULL;
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	unsigned char hdr[16];
	size_t n = fread(hdr, 1, sizeof(hdr), f);
	fclose(f);
	if (n >= 8 && hdr[0] == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' && hdr[3] == 'G')
		return ff->av_find_input_format("apng");
	if (n >= 4 && hdr[0] == 0x1A && hdr[1] == 0x45 && hdr[2] == 0xDF && hdr[3] == 0xA3)
		return ff->av_find_input_format("matroska,webm");
	if (n >= 8 && memcmp(hdr + 4, "ftyp", 4) == 0)
		return ff->av_find_input_format("mov,mp4,m4a,3gp,3g2,mj2");
	return NULL;
}

static void scale_rgba8_to_dst(const uint8_t *src, int sw, int sh,
	uint8_t *dst, int dst_stride, int dw, int dh) {
	if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
	if (sw == dw && sh == dh) {
		size_t row_bytes = (size_t)dw * 4u;
		for (int y = 0; y < dh; y++) {
			memcpy(dst + (size_t)y * (size_t)dst_stride,
				src + (size_t)y * row_bytes, row_bytes);
		}
		return;
	}
	int src_stride = sw * 4;
	for (int y = 0; y < dh; y++) {
		int sy_fp = (int)(((int64_t)y * ((int64_t)sh << 8)) / dh);
		int sy0 = sy_fp >> 8;
		int sy1 = sy0 + 1;
		if (sy0 >= sh) sy0 = sh - 1;
		if (sy1 >= sh) sy1 = sh - 1;
		uint32_t wy = (uint32_t)(sy_fp & 0xFF);
		uint32_t iwy = 256u - wy;
		const uint8_t *r0 = src + (size_t)sy0 * (size_t)src_stride;
		const uint8_t *r1 = src + (size_t)sy1 * (size_t)src_stride;
		uint8_t *dr = dst + (size_t)y * (size_t)dst_stride;
		for (int x = 0; x < dw; x++) {
			int sx_fp = (int)(((int64_t)x * ((int64_t)sw << 8)) / dw);
			int sx0 = sx_fp >> 8;
			int sx1 = sx0 + 1;
			if (sx0 >= sw) sx0 = sw - 1;
			if (sx1 >= sw) sx1 = sw - 1;
			uint32_t wx = (uint32_t)(sx_fp & 0xFF);
			uint32_t iwx = 256u - wx;
			const uint8_t *p00 = r0 + sx0 * 4;
			const uint8_t *p10 = r0 + sx1 * 4;
			const uint8_t *p01 = r1 + sx0 * 4;
			const uint8_t *p11 = r1 + sx1 * 4;
			uint32_t w00 = iwx * iwy;
			uint32_t w10 = wx * iwy;
			uint32_t w01 = iwx * wy;
			uint32_t w11 = wx * wy;
			uint8_t *dp = dr + x * 4;
			for (int c = 0; c < 4; c++) {
				dp[c] = (uint8_t)((p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11 + 32768u) >> 16);
			}
		}
	}
}

struct gif_anim_dec {
	uint8_t *data;
	size_t len;
	size_t pos;
	size_t first_block_pos;
	int canvas_w;
	int canvas_h;
	uint8_t gct[256 * 3];
	int gct_n;
	bool has_gct;
	int bg_index;
	uint32_t bg_rgba;
	uint8_t *canvas_rgba;
	uint8_t *prev_rgba;
	uint8_t *idx_buf;
	size_t idx_cap;
	uint8_t *interlace_buf;
	size_t interlace_cap;
	uint8_t *lzw_buf;
	size_t lzw_cap;
	uint16_t lzw_prefix[4096];
	uint8_t lzw_suffix[4096];
	uint8_t lzw_stack[4096];
	bool have_prev_frame;
	int prev_disposal;
	int prev_fx, prev_fy, prev_fw, prev_fh;
	uint32_t prev_bg_rgba;
	int frames_in_cycle;
	bool is_single_frame;
};

static inline uint16_t gif_le16(const uint8_t *p) {
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void gif_dec_free(struct gif_anim_dec *g) {
	if (!g) return;
	free(g->data);
	free(g->canvas_rgba);
	free(g->prev_rgba);
	free(g->idx_buf);
	free(g->interlace_buf);
	free(g->lzw_buf);
	free(g);
}

static void gif_skip_subblocks(const uint8_t *data, size_t len, size_t *pos) {
	while (*pos < len) {
		uint8_t sz = data[(*pos)++];
		if (sz == 0) break;
		if ((size_t)sz > len - *pos) {
			*pos = len;
			break;
		}
		*pos += sz;
	}
}

static struct gif_anim_dec *gif_dec_open_buf(uint8_t *buf, size_t len) {
	if (!buf || len < 14) return NULL;
	if (memcmp(buf, "GIF87a", 6) != 0 && memcmp(buf, "GIF89a", 6) != 0) return NULL;
	int cw = (int)gif_le16(buf + 6);
	int ch = (int)gif_le16(buf + 8);
	if (cw <= 0 || ch <= 0 || cw > MAX_STATIC_DIM || ch > MAX_STATIC_DIM) return NULL;
	if ((uint64_t)cw * (uint64_t)ch > (uint64_t)MAX_STATIC_DIM * 2048ULL) return NULL;

	uint8_t packed = buf[10];
	uint8_t bg_idx = buf[11];
	bool has_gct = (packed & 0x80u) != 0;
	int gct_n = has_gct ? (1 << ((packed & 0x07u) + 1u)) : 0;
	size_t pos = 13;
	if (has_gct) {
		size_t gct_bytes = (size_t)gct_n * 3u;
		if (gct_bytes > len - pos) return NULL;
		pos += gct_bytes;
	}

	struct gif_anim_dec *g = calloc(1, sizeof(*g));
	if (!g) return NULL;
	g->data = buf;
	g->len = len;
	g->pos = pos;
	g->first_block_pos = pos;
	g->canvas_w = cw;
	g->canvas_h = ch;
	g->has_gct = has_gct;
	g->gct_n = gct_n;
	g->bg_index = (int)bg_idx;
	if (has_gct) {
		memcpy(g->gct, buf + 13, (size_t)gct_n * 3u);
		if (g->bg_index >= 0 && g->bg_index < gct_n) {
			const uint8_t *bc = g->gct + (size_t)g->bg_index * 3u;
			g->bg_rgba = pack_rgba8(bc[0], bc[1], bc[2], 255u);
		}
	}
	size_t canvas_bytes = (size_t)cw * (size_t)ch * 4u;
	g->canvas_rgba = calloc(1, canvas_bytes);
	if (!g->canvas_rgba) {
		g->data = NULL; /* caller owns buf on failure */
		gif_dec_free(g);
		return NULL;
	}
	return g;
}

static struct gif_anim_dec *gif_dec_open_file(const char *path) {
	size_t len = 0;
	uint8_t *buf = read_all_file(path, &len);
	if (!buf) return NULL;
	struct gif_anim_dec *g = gif_dec_open_buf(buf, len);
	if (!g) {
		free(buf);
		return NULL;
	}
	return g;
}

static bool gif_lzw_decode(struct gif_anim_dec *g, int min_code_size,
	const uint8_t *stream, size_t stream_len, uint8_t *out, size_t out_n) {
	if (min_code_size < 1 || min_code_size > 8) return false;
	uint16_t clear_code = (uint16_t)(1u << min_code_size);
	uint16_t eoi_code = (uint16_t)(clear_code + 1u);
	uint16_t next_code = (uint16_t)(eoi_code + 1u);
	int code_size = min_code_size + 1;
	uint32_t code_mask = (1u << code_size) - 1u;

	for (uint16_t i = 0; i < clear_code; i++) {
		g->lzw_prefix[i] = 0;
		g->lzw_suffix[i] = (uint8_t)i;
	}

	size_t byte_pos = 0;
	uint32_t bit_buf = 0;
	int bit_cnt = 0;
	size_t out_pos = 0;
	int prev_code = -1;
	uint8_t first_char = 0;

	memset(out, 0, out_n);

	for (;;) {
		while (bit_cnt < code_size) {
			if (byte_pos >= stream_len) return out_pos > 0;
			bit_buf |= ((uint32_t)stream[byte_pos++]) << bit_cnt;
			bit_cnt += 8;
		}
		uint16_t code = (uint16_t)(bit_buf & code_mask);
		bit_buf >>= code_size;
		bit_cnt -= code_size;

		if (code == clear_code) {
			code_size = min_code_size + 1;
			code_mask = (1u << code_size) - 1u;
			next_code = (uint16_t)(eoi_code + 1u);
			prev_code = -1;
			continue;
		}
		if (code == eoi_code) {
			break;
		}
		if (code > next_code) {
			break;
		}

		int top = 0;
		uint16_t cur = code;
		if (code == next_code) {
			if (prev_code < 0) break;
			g->lzw_stack[top++] = first_char;
			cur = (uint16_t)prev_code;
		}

		while (cur >= clear_code) {
			if (cur >= 4096 || top >= 4095) return out_pos > 0;
			g->lzw_stack[top++] = g->lzw_suffix[cur];
			cur = g->lzw_prefix[cur];
		}
		first_char = (uint8_t)cur;
		g->lzw_stack[top++] = first_char;

		for (int i = top - 1; i >= 0 && out_pos < out_n; i--) {
			out[out_pos++] = g->lzw_stack[i];
		}

		if (prev_code >= 0 && next_code < 4096) {
			g->lzw_prefix[next_code] = (uint16_t)prev_code;
			g->lzw_suffix[next_code] = first_char;
			next_code++;
			if (next_code == (uint16_t)(1u << code_size) && code_size < 12) {
				code_size++;
				code_mask = (1u << code_size) - 1u;
			}
		}
		prev_code = (int)code;
		if (out_pos >= out_n) break;
	}
	return true;
}

static bool gif_dec_next_frame(struct gif_anim_dec *g, bool allow_wrap, uint64_t *delay_ns_out) {
	if (!g || !g->data || !g->canvas_rgba) return false;

	if (g->have_prev_frame) {
		media_gif_composite_frame(g->canvas_rgba, g->prev_rgba,
			g->canvas_w, g->canvas_h, NULL, NULL, 0,
			g->prev_fx, g->prev_fy, g->prev_fw, g->prev_fh,
			g->prev_disposal, -1, g->prev_bg_rgba);
		g->have_prev_frame = false;
	}

	int disposal = 0;
	int trans_idx = -1;
	int64_t delay_ms = 100;
	int wraps = 0;

	for (;;) {
		if (g->pos >= g->len) {
			if (!allow_wrap || wraps >= 1 || g->frames_in_cycle == 0) return false;
			if (g->frames_in_cycle == 1) g->is_single_frame = true;
			g->frames_in_cycle = 0;
			g->pos = g->first_block_pos;
			memset(g->canvas_rgba, 0, (size_t)g->canvas_w * (size_t)g->canvas_h * 4u);
			if (g->prev_rgba) memset(g->prev_rgba, 0, (size_t)g->canvas_w * (size_t)g->canvas_h * 4u);
			g->have_prev_frame = false;
			disposal = 0; trans_idx = -1; delay_ms = 100;
			wraps++;
			continue;
		}
		uint8_t intro = g->data[g->pos++];
		if (intro == 0x3B) { /* Trailer */
			if (!allow_wrap || wraps >= 1 || g->frames_in_cycle == 0) return false;
			if (g->frames_in_cycle == 1) g->is_single_frame = true;
			g->frames_in_cycle = 0;
			g->pos = g->first_block_pos;
			memset(g->canvas_rgba, 0, (size_t)g->canvas_w * (size_t)g->canvas_h * 4u);
			if (g->prev_rgba) memset(g->prev_rgba, 0, (size_t)g->canvas_w * (size_t)g->canvas_h * 4u);
			g->have_prev_frame = false;
			disposal = 0; trans_idx = -1; delay_ms = 100;
			wraps++;
			continue;
		}
		if (intro == 0x21) { /* Extension */
			if (g->pos >= g->len) return false;
			uint8_t label = g->data[g->pos++];
			if (label == 0xF9 && g->pos < g->len) {
				uint8_t blk_sz = g->data[g->pos++];
				if (blk_sz >= 4 && blk_sz <= g->len - g->pos) {
					const uint8_t *ext = g->data + g->pos;
					disposal = (int)((ext[0] >> 2) & 0x07u);
					if (disposal > 3) disposal = 0;
					uint16_t d_cs = gif_le16(ext + 1);
					delay_ms = (int64_t)d_cs * 10;
					trans_idx = (ext[0] & 0x01u) ? (int)ext[3] : -1;
					g->pos += blk_sz;
				} else if (blk_sz <= g->len - g->pos) {
					g->pos += blk_sz;
				} else {
					g->pos = g->len;
				}
			}
			gif_skip_subblocks(g->data, g->len, &g->pos);
			continue;
		}
		if (intro != 0x2C) { /* Unknown byte */
			continue;
		}
		/* Image Descriptor (9 bytes) */
		if (g->len - g->pos < 9) return false;
		const uint8_t *id = g->data + g->pos;
		g->pos += 9;
		int fx = (int)gif_le16(id + 0);
		int fy = (int)gif_le16(id + 2);
		int fw = (int)gif_le16(id + 4);
		int fh = (int)gif_le16(id + 6);
		uint8_t ipacked = id[8];
		bool interlaced = (ipacked & 0x40u) != 0;
		bool has_lct = (ipacked & 0x80u) != 0;

		const uint8_t *pal = g->has_gct ? g->gct : NULL;
		int pal_n = g->has_gct ? g->gct_n : 0;
		if (has_lct) {
			int lct_n = 1 << ((ipacked & 0x07u) + 1u);
			size_t lct_bytes = (size_t)lct_n * 3u;
			if (lct_bytes > g->len - g->pos) return false;
			pal = g->data + g->pos;
			pal_n = lct_n;
			g->pos += lct_bytes;
		}
		if (g->pos >= g->len) return false;
		int min_code_size = (int)g->data[g->pos++];

		/* Gather LZW data sub-blocks into reusable buffer. */
		size_t scan = g->pos;
		size_t total_lzw = 0;
		while (scan < g->len) {
			uint8_t sz = g->data[scan++];
			if (sz == 0) break;
			if ((size_t)sz > g->len - scan) { scan = g->len; break; }
			total_lzw += sz;
			scan += sz;
		}
		if (total_lzw > g->lzw_cap) {
			uint8_t *nb = realloc(g->lzw_buf, total_lzw);
			if (!nb) return false;
			g->lzw_buf = nb;
			g->lzw_cap = total_lzw;
		}
		size_t dst_off = 0;
		while (g->pos < g->len) {
			uint8_t sz = g->data[g->pos++];
			if (sz == 0) break;
			if ((size_t)sz > g->len - g->pos) sz = (uint8_t)(g->len - g->pos);
			if (total_lzw > 0 && dst_off + sz <= g->lzw_cap) {
				memcpy(g->lzw_buf + dst_off, g->data + g->pos, sz);
				dst_off += sz;
			}
			g->pos += sz;
		}

		if (fw <= 0 || fh <= 0 || fw > MAX_STATIC_DIM || fh > MAX_STATIC_DIM) continue;
		size_t npix = (size_t)fw * (size_t)fh;
		if (npix > (size_t)MAX_STATIC_DIM * 2048u) return false;
		if (npix > g->idx_cap) {
			uint8_t *nb = realloc(g->idx_buf, npix);
			if (!nb) return false;
			g->idx_buf = nb;
			g->idx_cap = npix;
		}
		if (!gif_lzw_decode(g, min_code_size, g->lzw_buf, dst_off, g->idx_buf, npix)) {
			return false;
		}

		const uint8_t *src_indices = g->idx_buf;
		if (interlaced) {
			if (npix > g->interlace_cap) {
				uint8_t *nb = realloc(g->interlace_buf, npix);
				if (!nb) return false;
				g->interlace_buf = nb;
				g->interlace_cap = npix;
			}
			static const int starts[4] = { 0, 4, 2, 1 };
			static const int steps[4] = { 8, 8, 4, 2 };
			int srow = 0;
			for (int pass = 0; pass < 4; pass++) {
				for (int dy = starts[pass]; dy < fh && srow < fh; dy += steps[pass], srow++) {
					memcpy(g->interlace_buf + (size_t)dy * (size_t)fw,
						g->idx_buf + (size_t)srow * (size_t)fw, (size_t)fw);
				}
			}
			src_indices = g->interlace_buf;
		}

		if (disposal == 3 && !g->prev_rgba) {
			g->prev_rgba = calloc(1, (size_t)g->canvas_w * (size_t)g->canvas_h * 4u);
		}
		uint32_t frame_bg = (trans_idx >= 0) ? 0u : g->bg_rgba;
		if (pal && pal_n > 0) {
			media_gif_composite_frame(g->canvas_rgba, g->prev_rgba,
				g->canvas_w, g->canvas_h, src_indices, pal, pal_n,
				fx, fy, fw, fh, disposal, trans_idx, frame_bg);
		}
		g->have_prev_frame = true;
		g->prev_disposal = disposal;
		g->prev_fx = fx;
		g->prev_fy = fy;
		g->prev_fw = fw;
		g->prev_fh = fh;
		g->prev_bg_rgba = frame_bg;
		g->frames_in_cycle++;

		if (delay_ms < 20 || delay_ms > 5000) delay_ms = 100;
		if (delay_ns_out) *delay_ns_out = (uint64_t)delay_ms * 1000000ULL;
		return true;
	}
}

static int gif_count_frames_fast(const uint8_t *data, size_t len, size_t start_pos) {
	size_t pos = start_pos;
	int count = 0;
	while (pos < len) {
		uint8_t b = data[pos++];
		if (b == 0x3B) break;
		if (b == 0x21) {
			if (pos >= len) break;
			pos++;
			gif_skip_subblocks(data, len, &pos);
		} else if (b == 0x2C) {
			if (len - pos < 9) break;
			uint8_t ipacked = data[pos + 8];
			pos += 9;
			if (ipacked & 0x80u) {
				size_t lct_bytes = (size_t)(1 << ((ipacked & 0x07u) + 1u)) * 3u;
				if (lct_bytes > len - pos) break;
				pos += lct_bytes;
			}
			if (pos >= len) break;
			pos++; /* LZW min code size */
			gif_skip_subblocks(data, len, &pos);
			count++;
			if (count >= 4096) break;
		}
	}
	return count;
}

static bool decode_gif_frame0_raw(const char *path, int max_px, struct ztd_raw_buf *out) {
	memset(out, 0, sizeof(*out));
	struct gif_anim_dec *g = gif_dec_open_file(path);
	if (!g) return false;
	uint64_t delay_ns = 0;
	bool ok = gif_dec_next_frame(g, false, &delay_ns);
	if (ok) {
		int dw = 0, dh = 0;
		calc_fit_dims(g->canvas_w, g->canvas_h, max_px, false, &dw, &dh);
		if (dw > 0 && dh > 0 && raw_buf_alloc(out, dw, dh, GPU_FMT_RGBA8)) {
			scale_rgba8_to_dst(g->canvas_rgba, g->canvas_w, g->canvas_h,
				out->pixels, out->stride, dw, dh);
		} else {
			ok = false;
		}
	}
	gif_dec_free(g);
	return ok;
}

static bool decode_anim_gif_raw(const char *path, int target_px, int max_frames,
	struct ztd_raw_buf *raw_out, struct ztd_anim *out) {
	memset(raw_out, 0, sizeof(*raw_out));
	memset(out, 0, sizeof(*out));
	struct gif_anim_dec *g = gif_dec_open_file(path);
	if (!g) return false;
	if (target_px <= 0 || target_px > MAX_INLINE_ANIM_DIM) target_px = MAX_INLINE_ANIM_DIM;
	if (max_frames <= 0 || max_frames > 24) max_frames = 24;

	int total = gif_count_frames_fast(g->data, g->len, g->first_block_pos);
	int take = max_frames;
	if (total > 0 && total < take) take = total;
	if (take < 1) take = 1;
	int step = (total > take) ? ((total + take - 1) / take) : 1;

	int fw = 0, fh = 0;
	calc_fit_dims(g->canvas_w, g->canvas_h, target_px, false, &fw, &fh);
	if (!anim_atlas_alloc_fmt(raw_out, out, fw, fh, take, GPU_FMT_RGBA8)) {
		gif_dec_free(g);
		return false;
	}
	take = out->n_frames;

	int idx = 0, out_idx = 0;
	int accum_ms = 0;
	uint64_t delay_ns = 0;
	while (out_idx < take && gif_dec_next_frame(g, false, &delay_ns)) {
		int fd_ms = (int)(delay_ns / 1000000ULL);
		if (fd_ms < 20) fd_ms = 100;
		accum_ms += fd_ms;
		if (idx % step == 0) {
			int cx = (out_idx % out->cols) * out->frame_w;
			int cy = (out_idx / out->cols) * out->frame_h;
			if (cx >= 0 && cy >= 0 && cx + out->frame_w <= raw_out->w && cy + out->frame_h <= raw_out->h) {
				uint8_t *cell = raw_out->pixels + (size_t)cy * (size_t)raw_out->stride + (size_t)cx * 4u;
				scale_rgba8_to_dst(g->canvas_rgba, g->canvas_w, g->canvas_h,
					cell, raw_out->stride, out->frame_w, out->frame_h);
				out->frame_ms[out_idx] = accum_ms;
				out->total_ms += accum_ms;
				accum_ms = 0;
				out_idx++;
			}
		}
		idx++;
	}
	gif_dec_free(g);
	if (out_idx <= 0) {
		raw_buf_free(raw_out);
		memset(out, 0, sizeof(*out));
		return false;
	}
	out->n_frames = out_idx;
	return true;
}

static bool decode_anim_ffmpeg_raw(const char *path, int target_px, int max_frames,
	struct worker_scratch *sc, struct ztd_raw_buf *raw_out, struct ztd_anim *out) {
	if (!ztd_ffmpeg_ensure_loaded()) return false;
	const struct ztd_ffmpeg_api *ff = ztd_ffmpeg_api();
	if (!ff) return false;
	const AVInputFormat *ifmt = detect_ffmpeg_format(ff, path);
	if (!ifmt) return false;
	AVFormatContext *fmt = NULL;
	if (ff->avformat_open_input(&fmt, path, ifmt, NULL) < 0) return false;
	if (ff->avformat_find_stream_info(fmt, NULL) < 0) { ff->avformat_close_input(&fmt); return false; }
	int vidx = ff->av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	if (vidx < 0) { ff->avformat_close_input(&fmt); return false; }
	AVStream *st = fmt->streams[vidx];
	const AVCodec *codec = ff->avcodec_find_decoder(st->codecpar->codec_id);
	if (!codec) { ff->avformat_close_input(&fmt); return false; }
	AVCodecContext *ctx = ff->avcodec_alloc_context3(codec);
	if (!ctx) { ff->avformat_close_input(&fmt); return false; }
	ff->avcodec_parameters_to_context(ctx, st->codecpar);
	ctx->thread_count = 1;
	if (ff->avcodec_open2(ctx, codec, NULL) < 0) {
		ff->avcodec_free_context(&ctx);
		ff->avformat_close_input(&fmt);
		return false;
	}
	int sw = ctx->width, sh = ctx->height;
	if (sw <= 0 || sh <= 0 || sw > MAX_STATIC_DIM || sh > MAX_STATIC_DIM) {
		ff->avcodec_free_context(&ctx);
		ff->avformat_close_input(&fmt);
		return false;
	}
	bool is_gif = (ifmt->name && strstr(ifmt->name, "gif") != NULL);
	const AVPixFmtDescriptor *desc = ff->av_pix_fmt_desc_get(ctx->pix_fmt);
	bool has_alpha = desc && ((desc->flags & AV_PIX_FMT_FLAG_ALPHA) || (desc->flags & AV_PIX_FMT_FLAG_PAL));
	int rfmt = has_alpha ? GPU_FMT_RGBA8 : GPU_FMT_RGB565;
	enum AVPixelFormat dst_pf = has_alpha ? AV_PIX_FMT_RGBA : AV_PIX_FMT_RGB565LE;
	int bpp = has_alpha ? 4 : 2;

	if (target_px <= 0 || target_px > MAX_INLINE_ANIM_DIM) target_px = MAX_INLINE_ANIM_DIM;
	int fw = 0, fh = 0;
	calc_fit_dims(sw, sh, target_px, !has_alpha, &fw, &fh);
	if (max_frames <= 0 || max_frames > 24) max_frames = 24;

	int64_t est_total = st->nb_frames;
	double r_fps = (st->r_frame_rate.num > 0 && st->r_frame_rate.den > 0) ? av_q2d(st->r_frame_rate) : 0.0;
	if (est_total <= 0 && fmt->duration > 0) {
		double secs = (double)fmt->duration / AV_TIME_BASE;
		double fps = (st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0) ? av_q2d(st->avg_frame_rate) : r_fps;
		if (fps > 0.1 && fps < 120.0) est_total = (int64_t)(secs * fps);
	}
	int fallback_ms = (r_fps > 0.1 && r_fps < 120.0) ? (int)lround(1000.0 / r_fps) : 100;
	if (fallback_ms <= 10) fallback_ms = 100;
	int take = max_frames;
	if (est_total > 0 && est_total < take) take = (int)est_total;
	if (take < 1) take = 1;

	memset(raw_out, 0, sizeof(*raw_out));
	memset(out, 0, sizeof(*out));
	if (!anim_atlas_alloc_fmt(raw_out, out, fw, fh, take, rfmt)) {
		ff->avcodec_free_context(&ctx);
		ff->avformat_close_input(&fmt);
		return false;
	}
	take = out->n_frames;
	int step = (est_total > take) ? (int)((est_total + take - 1) / take) : 1;

	struct SwsContext *sws = ff->sws_getCachedContext(sc ? sc->sws : NULL,
		sw, sh, ctx->pix_fmt,
		out->frame_w, out->frame_h, dst_pf, SWS_FAST_BILINEAR, NULL, NULL, NULL);
	if (sc && sws) sc->sws = sws;
	if (!sws) {
		raw_buf_free(raw_out);
		memset(out, 0, sizeof(*out));
		ff->avcodec_free_context(&ctx);
		ff->avformat_close_input(&fmt);
		return false;
	}

	AVPacket *pkt = (sc && sc->pkt) ? sc->pkt : ff->av_packet_alloc();
	AVFrame *frm = (sc && sc->frm) ? sc->frm : ff->av_frame_alloc();
	if (sc && !sc->pkt && pkt) sc->pkt = pkt;
	if (sc && !sc->frm && frm) sc->frm = frm;
	bool own_pkt = (!sc || pkt != sc->pkt);
	bool own_frm = (!sc || frm != sc->frm);
	if (!pkt || !frm) {
		if (own_frm) ff->av_frame_free(&frm);
		if (own_pkt) ff->av_packet_free(&pkt);
		if (!sc) ff->sws_freeContext(sws);
		raw_buf_free(raw_out);
		memset(out, 0, sizeof(*out));
		ff->avcodec_free_context(&ctx);
		ff->avformat_close_input(&fmt);
		return false;
	}
	double tb = (st->time_base.den > 0) ? av_q2d(st->time_base) : 0.0;
	int64_t last_ms = -1, last_taken_ms = -1;
	int idx = 0, out_idx = 0;

	for (int attempt = 0; attempt < 2 && out_idx == 0; attempt++) {
		if (attempt > 0) {
			if (ff->av_seek_frame(fmt, vidx, 0, AVSEEK_FLAG_BACKWARD) < 0) break;
			ff->avcodec_flush_buffers(ctx);
			last_ms = -1;
			last_taken_ms = -1;
			idx = 0;
		}
		while (ff->av_read_frame(fmt, pkt) >= 0 && out_idx < take) {
			if (pkt->stream_index == vidx) {
				int sret = ff->avcodec_send_packet(ctx, pkt);
				if (sret == 0 || sret == AVERROR(EAGAIN)) {
					while (ff->avcodec_receive_frame(ctx, frm) == 0 && out_idx < take) {
						if (!frm->data[0] || frm->linesize[0] == 0) continue;
						int64_t cur_ms = -1;
						int dur = is_gif ? 100 : fallback_ms;
						if (frm->best_effort_timestamp != AV_NOPTS_VALUE && tb > 0.0) {
							cur_ms = (int64_t)llround((double)frm->best_effort_timestamp * tb * 1000.0);
							if (last_ms >= 0 && cur_ms > last_ms && cur_ms - last_ms < 5000) dur = (int)(cur_ms - last_ms);
							last_ms = cur_ms;
						}
						if (idx % step == 0) {
							int cx = (out_idx % out->cols) * out->frame_w;
							int cy = (out_idx / out->cols) * out->frame_h;
							if (cx >= 0 && cy >= 0 && cx + out->frame_w <= raw_out->w && cy + out->frame_h <= raw_out->h) {
								uint8_t *cell = raw_out->pixels + cy * raw_out->stride + cx * bpp;
								uint8_t *dstp[4] = { cell, NULL, NULL, NULL };
								int dsts[4] = { raw_out->stride, 0, 0, 0 };
								ff->sws_scale(sws, (const uint8_t *const *)frm->data, frm->linesize, 0, sh, dstp, dsts);
								int fd = dur * step;
								if (cur_ms >= 0 && last_taken_ms >= 0 && cur_ms > last_taken_ms && cur_ms - last_taken_ms < 5000) {
									fd = (int)(cur_ms - last_taken_ms);
								}
								if (cur_ms >= 0) last_taken_ms = cur_ms;
								if (fd <= 10) fd = 100;
								out->frame_ms[out_idx] = fd;
								out->total_ms += fd;
								out_idx++;
							}
						}
						idx++;
					}
				}
			}
			ff->av_packet_unref(pkt);
		}
		if (out_idx < take) {
			ff->avcodec_send_packet(ctx, NULL);
			while (ff->avcodec_receive_frame(ctx, frm) == 0 && out_idx < take) {
				if (!frm->data[0] || frm->linesize[0] == 0) continue;
				int64_t cur_ms = -1;
				int dur = is_gif ? 100 : fallback_ms;
				if (frm->best_effort_timestamp != AV_NOPTS_VALUE && tb > 0.0) {
					cur_ms = (int64_t)llround((double)frm->best_effort_timestamp * tb * 1000.0);
					if (last_ms >= 0 && cur_ms > last_ms && cur_ms - last_ms < 5000) dur = (int)(cur_ms - last_ms);
					last_ms = cur_ms;
				}
				if (idx % step == 0) {
					int cx = (out_idx % out->cols) * out->frame_w;
					int cy = (out_idx / out->cols) * out->frame_h;
					if (cx >= 0 && cy >= 0 && cx + out->frame_w <= raw_out->w && cy + out->frame_h <= raw_out->h) {
						uint8_t *cell = raw_out->pixels + cy * raw_out->stride + cx * bpp;
						uint8_t *dstp[4] = { cell, NULL, NULL, NULL };
						int dsts[4] = { raw_out->stride, 0, 0, 0 };
						ff->sws_scale(sws, (const uint8_t *const *)frm->data, frm->linesize, 0, sh, dstp, dsts);
						int fd = dur * step;
						if (cur_ms >= 0 && last_taken_ms >= 0 && cur_ms > last_taken_ms && cur_ms - last_taken_ms < 5000) {
							fd = (int)(cur_ms - last_taken_ms);
						}
						if (cur_ms >= 0) last_taken_ms = cur_ms;
						if (fd <= 10) fd = 100;
						out->frame_ms[out_idx] = fd;
						out->total_ms += fd;
						out_idx++;
					}
				}
				idx++;
			}
		}
	}
	ff->av_frame_unref(frm);
	ff->av_packet_unref(pkt);
	if (own_frm) ff->av_frame_free(&frm);
	if (own_pkt) ff->av_packet_free(&pkt);
	if (!sc) ff->sws_freeContext(sws);
	ff->avcodec_free_context(&ctx);
	ff->avformat_close_input(&fmt);

	if (out_idx <= 0) {
		raw_buf_free(raw_out);
		memset(out, 0, sizeof(*out));
		return false;
	}
	out->n_frames = out_idx;
	return true;
}

static bool file_read_head(const char *path, uint8_t *buf, size_t cap, size_t *len_out) {
	if (!path || !buf || cap == 0) return false;
	FILE *f = fopen(path, "rb");
	if (!f) return false;
	size_t n = fread(buf, 1, cap, f);
	fclose(f);
	if (len_out) *len_out = n;
	return n > 0;
}

static bool is_png_magic(const uint8_t *hdr, size_t n) {
	return n >= 8 && hdr[0] == 0x89 && hdr[1] == 0x50 && hdr[2] == 0x4E && hdr[3] == 0x47 &&
	       hdr[4] == 0x0D && hdr[5] == 0x0A && hdr[6] == 0x1A && hdr[7] == 0x0A;
}

static bool is_webp_magic(const uint8_t *hdr, size_t n) {
	return n >= 12 && memcmp(hdr, "RIFF", 4) == 0 && memcmp(hdr + 8, "WEBP", 4) == 0;
}

static bool is_gif_magic(const uint8_t *hdr, size_t n) {
	return n >= 6 && (memcmp(hdr, "GIF87a", 6) == 0 || memcmp(hdr, "GIF89a", 6) == 0);
}

static bool is_ascii_ws(unsigned char c) {
	return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

static bool is_json_obj_file(const char *path) {
	if (!path) return false;
	FILE *f = fopen(path, "rb");
	if (!f) return false;
	uint8_t buf[256];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
		for (size_t i = 0; i < n; i++) {
			if (!is_ascii_ws(buf[i])) {
				fclose(f);
				return buf[i] == '{';
			}
		}
	}
	fclose(f);
	return false;
}

static bool file_is_webp_magic(const char *path) {
	uint8_t hdr[12];
	size_t n = 0;
	return file_read_head(path, hdr, sizeof(hdr), &n) && is_webp_magic(hdr, n);
}

static bool file_matches_sticker_magic(const char *path, int format_type) {
	if (format_type == 3) return is_json_obj_file(path);
	uint8_t hdr[12];
	size_t n = 0;
	if (!file_read_head(path, hdr, sizeof(hdr), &n)) return false;
	if (format_type == 1 || format_type == 2) return is_png_magic(hdr, n) || is_webp_magic(hdr, n);
	if (format_type == 4) return is_gif_magic(hdr, n);
	return false;
}

static bool decode_anim_lottie_raw(const char *path, int target_px, int max_frames,
	struct worker_scratch *sc, struct ztd_raw_buf *raw_out, struct ztd_anim *out) {
	if (!path || !raw_out || !out) return false;
	FILE *f = fopen(path, "rb");
	if (!f) return false;
	struct stat st;
	if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_size <= 0 || (uint64_t)st.st_size > MAX_LOTTIE_JSON_BYTES) {
		fclose(f);
		return false;
	}
	size_t sz = (size_t)st.st_size;
	char *buf = malloc(sz + 1u);
	if (!buf) {
		fclose(f);
		return false;
	}
	size_t rd = fread(buf, 1, sz, f);
	bool rerr = ferror(f) != 0;
	fclose(f);
	if (rerr || rd != sz) {
		free(buf);
		return false;
	}
	buf[rd] = '\0';

	const char *start = buf;
	while (*start && is_ascii_ws((unsigned char)*start)) start++;
	if (*start != '{') {
		free(buf);
		return false;
	}

	pthread_mutex_lock(&g_rlottie_lock);
	ztd_rlottie_t *anim = ztd_rlottie_open_data(start, path);
	if (!anim) {
		pthread_mutex_unlock(&g_rlottie_lock);
		free(buf);
		return false;
	}
	size_t lw = 0, lh = 0, total = 0;
	double fps = 0.0;
	bool info_ok = ztd_rlottie_get_info(anim, &lw, &lh, &total, &fps);
	pthread_mutex_unlock(&g_rlottie_lock);

	if (!info_ok || lw == 0 || lh == 0 || total == 0 || !isfinite(fps) || fps <= 0.0) {
		pthread_mutex_lock(&g_rlottie_lock);
		ztd_rlottie_destroy(anim);
		pthread_mutex_unlock(&g_rlottie_lock);
		free(buf);
		return false;
	}
	if (target_px <= 0) target_px = ZTD_STICKER_PX;
	if (target_px < 16) target_px = 16;
	if (target_px > MAX_STICKER_DIM) target_px = MAX_STICKER_DIM;
	if (max_frames <= 0 || max_frames > 24) max_frames = 24;

	int fw = 0, fh = 0;
	calc_fit_dims((int)(lw > MAX_STATIC_DIM ? MAX_STATIC_DIM : lw),
		(int)(lh > MAX_STATIC_DIM ? MAX_STATIC_DIM : lh), target_px, false, &fw, &fh);
	if (fw <= 0 || fh <= 0 || fw > MAX_STICKER_DIM || fh > MAX_STICKER_DIM) {
		pthread_mutex_lock(&g_rlottie_lock);
		ztd_rlottie_destroy(anim);
		pthread_mutex_unlock(&g_rlottie_lock);
		free(buf);
		return false;
	}

	int total_i = total > (size_t)INT_MAX ? INT_MAX : (int)total;
	int step = (total_i > max_frames) ? (total_i + max_frames - 1) / max_frames : 1;
	int take = (total_i + step - 1) / step;
	if (take > max_frames) take = max_frames;

	memset(raw_out, 0, sizeof(*raw_out));
	memset(out, 0, sizeof(*out));
	if (!anim_atlas_alloc_fmt(raw_out, out, fw, fh, take, GPU_FMT_RGBA8) ||
	    out->frame_w <= 0 || out->frame_h <= 0 || out->cols <= 0 || out->rows <= 0 ||
	    out->n_frames <= 0 || out->n_frames > 64) {
		raw_buf_free(raw_out);
		memset(out, 0, sizeof(*out));
		pthread_mutex_lock(&g_rlottie_lock);
		ztd_rlottie_destroy(anim);
		pthread_mutex_unlock(&g_rlottie_lock);
		free(buf);
		return false;
	}
	if (out->n_frames < take) {
		take = out->n_frames;
		step = (total_i > take) ? (total_i + take - 1) / take : 1;
	}
	int fms = (int)((1000.0 / fps) * step);
	if (fms <= 10) fms = 100;
	uint32_t *adst = (uint32_t *)raw_out->pixels;
	int astride = raw_out->stride / 4;
	if (out->frame_w <= 0 || out->frame_h <= 0 ||
	    (size_t)out->frame_w > SIZE_MAX / 4u ||
	    (size_t)out->frame_w > SIZE_MAX / (size_t)out->frame_h) {
		raw_buf_free(raw_out);
		memset(out, 0, sizeof(*out));
		pthread_mutex_lock(&g_rlottie_lock);
		ztd_rlottie_destroy(anim);
		pthread_mutex_unlock(&g_rlottie_lock);
		free(buf);
		return false;
	}
	size_t frame_px = (size_t)out->frame_w * (size_t)out->frame_h;
	uint32_t *tmp = NULL;
	bool own_tmp = false;
	if (sc) {
		if (frame_px > sc->lottie_cap) {
			uint32_t *nb = realloc(sc->lottie_buf, frame_px * sizeof(uint32_t));
			if (nb) {
				sc->lottie_buf = nb;
				sc->lottie_cap = frame_px;
			}
		}
		if (sc->lottie_buf && frame_px <= sc->lottie_cap) tmp = sc->lottie_buf;
	}
	if (!tmp) {
		tmp = calloc(frame_px, sizeof(uint32_t));
		own_tmp = true;
	}
	if (!tmp) {
		raw_buf_free(raw_out);
		memset(out, 0, sizeof(*out));
		pthread_mutex_lock(&g_rlottie_lock);
		ztd_rlottie_destroy(anim);
		pthread_mutex_unlock(&g_rlottie_lock);
		free(buf);
		return false;
	}
	for (int i = 0; i < take; i++) {
		int cx = (i % out->cols) * out->frame_w;
		int cy = (i / out->cols) * out->frame_h;
		if (cx < 0 || cy < 0 || cx + out->frame_w > raw_out->w || cy + out->frame_h > raw_out->h) {
			take = i;
			break;
		}
		size_t fidx = (size_t)i * (size_t)step;
		if (fidx >= total) fidx = total - 1;
		memset(tmp, 0, frame_px * sizeof(uint32_t));
		pthread_mutex_lock(&g_rlottie_lock);
		bool rok = ztd_rlottie_render_bgra(anim, fidx, tmp, (size_t)out->frame_w, (size_t)out->frame_h, (size_t)out->frame_w * 4u);
		pthread_mutex_unlock(&g_rlottie_lock);
		if (!rok) {
			if (i == 0) { take = 0; break; }
			take = i;
			break;
		}
		for (int y = 0; y < out->frame_h; y++) {
			const uint32_t *sr = tmp + y * out->frame_w;
			uint32_t *dr = adst + (cy + y) * astride + cx;
			for (int x = 0; x < out->frame_w; x++) {
				uint32_t p = sr[x];
				uint32_t a = (p >> 24) & 0xFFu;
				uint32_t r = (p >> 16) & 0xFFu;
				uint32_t g = (p >> 8) & 0xFFu;
				uint32_t b = p & 0xFFu;
				if (a > 0u && a < 255u) {
					r = (r * 255u + (a >> 1)) / a; if (r > 255u) r = 255u;
					g = (g * 255u + (a >> 1)) / a; if (g > 255u) g = 255u;
					b = (b * 255u + (a >> 1)) / a; if (b > 255u) b = 255u;
				}
				dr[x] = pack_rgba8(r, g, b, a);
			}
		}
		out->frame_ms[i] = fms;
		out->total_ms += fms;
	}
	if (own_tmp) free(tmp);
	pthread_mutex_lock(&g_rlottie_lock);
	ztd_rlottie_destroy(anim);
	pthread_mutex_unlock(&g_rlottie_lock);
	free(buf);
	if (take <= 0) {
		raw_buf_free(raw_out);
		memset(out, 0, sizeof(*out));
		return false;
	}
	out->n_frames = take;
	return true;
}

static bool decode_anim_file_raw(const char *path, int format_type, int target_px, int max_frames,
	struct worker_scratch *sc, struct ztd_raw_buf *raw_out, struct ztd_anim *out) {
	if (format_type != 0) {
		if (!file_matches_sticker_magic(path, format_type)) return false;
		if (target_px <= 0 || target_px > MAX_STICKER_DIM) target_px = MAX_STICKER_DIM;
	} else if (target_px <= 0 || target_px > MAX_INLINE_ANIM_DIM) {
		target_px = MAX_INLINE_ANIM_DIM;
	}
	if (format_type == 3) {
		return decode_anim_lottie_raw(path, target_px, max_frames, sc, raw_out, out);
	}
	if (format_type == 1) {
		if (!decode_image_raw_sc(path, target_px, false, sc, raw_out)) return false;
		memset(out, 0, sizeof(*out));
		out->w = out->frame_w = raw_out->w;
		out->h = out->frame_h = raw_out->h;
		out->cols = out->rows = out->n_frames = 1;
		out->frame_ms[0] = 1000;
		out->total_ms = 1000;
		return true;
	}
	if (format_type != 4 && file_is_webp_magic(path) &&
	    decode_anim_webp_raw(path, target_px, max_frames, raw_out, out)) return true;
	{
		uint8_t hdr[12];
		size_t hn = 0;
		if (file_read_head(path, hdr, sizeof(hdr), &hn) && is_gif_magic(hdr, hn)) {
			if (decode_anim_gif_raw(path, target_px, max_frames, raw_out, out)) return true;
			return false;
		}
	}
	if (decode_anim_ffmpeg_raw(path, target_px, max_frames, sc, raw_out, out)) return true;
	if (!decode_image_raw_sc(path, target_px, false, sc, raw_out)) return false;
	memset(out, 0, sizeof(*out));
	out->w = out->frame_w = raw_out->w;
	out->h = out->frame_h = raw_out->h;
	out->cols = out->rows = out->n_frames = 1;
	out->frame_ms[0] = 1000;
	out->total_ms = 1000;
	return true;
}

static bool enqueue_job_locked(const struct media_job *j) {
	for (int i = 0; i < g_q_count; i++) {
		if (strcmp(g_queue[i].key, j->key) == 0) {
			if (j->priority < g_queue[i].priority) g_queue[i].priority = j->priority;
			return true;
		}
	}
	if (g_q_count >= MAX_JOB_QUEUE) return false;
	g_queue[g_q_count++] = *j;
	pthread_cond_signal(&g_cond);
	return true;
}

static bool dequeue_best_job_locked(struct media_job *out) {
	if (g_q_count <= 0) return false;
	int best = -1;
	int best_prio = INT_MAX;
	int stk_active = atomic_load_explicit(&g_sticker_decodes_active, memory_order_relaxed);
	bool scrolling = atomic_load_explicit(&g_picker_scrolling, memory_order_relaxed);
	for (int i = 0; i < g_q_count; i++) {
		const struct media_job *jb = &g_queue[i];
		if (jb->kind == JOB_STICKER_ANIM && stk_active >= MAX_STICKER_DECODES) continue;
		if (scrolling && !g_stop &&
		    (jb->kind == JOB_ANIM || jb->kind == JOB_STICKER_ANIM) &&
		    jb->format_type != 1 && jb->max_frames > 1) {
			continue;
		}
		if (jb->priority < best_prio) {
			best_prio = jb->priority;
			best = i;
		}
	}
	if (best < 0) return false;
	*out = g_queue[best];
	g_q_count--;
	if (best < g_q_count) {
		g_queue[best] = g_queue[g_q_count];
	}
	return true;
}

static bool job_matches_keep_keys(const struct media_job *jb, const char *const *keep_keys, int count) {
	if (jb->kind == JOB_AVATAR || jb->kind == JOB_LOCAL_THUMB) return true;
	if (!keep_keys || count <= 0) return false;
	const char *tail = NULL;
	const char *c1 = strchr(jb->key, ':');
	if (c1) {
		const char *c2 = strchr(c1 + 1, ':');
		if (c2 && c2[1]) tail = c2 + 1;
	}
	for (int k = 0; k < count; k++) {
		if (!keep_keys[k] || !keep_keys[k][0]) continue;
		if (strcmp(jb->key, keep_keys[k]) == 0 ||
		    (tail && strcmp(tail, keep_keys[k]) == 0) ||
		    strcmp(jb->b, keep_keys[k]) == 0) {
			return true;
		}
	}
	return false;
}

static void mark_job_slot_pending_false_locked(const struct media_job *jb) {
	if (jb->kind == JOB_IMAGE || jb->kind == JOB_POSTER_LOAD || jb->kind == JOB_POSTER_EXTRACT) {
		for (int j = 0; j < g_n_imgs; j++) {
			if (strcmp(g_imgs[j].key, jb->key) == 0) {
				g_imgs[j].pending = false;
				break;
			}
		}
	} else if (jb->kind == JOB_ANIM || jb->kind == JOB_STICKER_ANIM) {
		for (int j = 0; j < g_n_anims; j++) {
			if (strcmp(g_anims[j].key, jb->key) == 0) {
				g_anims[j].pending = false;
				break;
			}
		}
	} else if (jb->kind == JOB_AVATAR) {
		for (int j = 0; j < g_n_avatars; j++) {
			if (strcmp(g_avatars[j].key, jb->key) == 0) {
				g_avatars[j].pending = false;
				break;
			}
		}
	}
}

static void mark_job_slot_failed(const struct media_job *jb) {
	if (jb->kind == JOB_ANIM_DL_ONLY) {
		anim_dl_complete(jb->b, NULL, false);
		return;
	}
	pthread_mutex_lock(&g_lock);
	if (jb->kind == JOB_IMAGE || jb->kind == JOB_POSTER_LOAD || jb->kind == JOB_POSTER_EXTRACT) {
		for (int j = 0; j < g_n_imgs; j++) {
			if (strcmp(g_imgs[j].key, jb->key) == 0) {
				g_imgs[j].pending = false;
				g_imgs[j].failed = true;
				break;
			}
		}
	} else if (jb->kind == JOB_ANIM || jb->kind == JOB_STICKER_ANIM) {
		for (int j = 0; j < g_n_anims; j++) {
			if (strcmp(g_anims[j].key, jb->key) == 0) {
				g_anims[j].pending = false;
				g_anims[j].failed = true;
				break;
			}
		}
	} else if (jb->kind == JOB_AVATAR) {
		for (int j = 0; j < g_n_avatars; j++) {
			if (strcmp(g_avatars[j].key, jb->key) == 0) {
				g_avatars[j].pending = false;
				g_avatars[j].failed = true;
				break;
			}
		}
	}
	pthread_mutex_unlock(&g_lock);
	store_wake_ui();
}

static bool dl_enqueue_with_fallback(const char *url, const char *dst, const char *fallback_url,
	int priority, const struct media_job *job) {
	if (!url || !url[0] || !dst || !dst[0] || !job) return false;
	bool ok = false;
	pthread_mutex_lock(&g_dl_lock);
	if (!g_dl_running) {
		pthread_mutex_unlock(&g_dl_lock);
		if (job->kind == JOB_ANIM_DL_ONLY) return false;
		pthread_mutex_lock(&g_lock);
		ok = enqueue_job_locked(job);
		pthread_mutex_unlock(&g_lock);
		return ok;
	}
	for (int i = 0; i < g_dl_q_count; i++) {
		if (strcmp(g_dl_q[i].job.key, job->key) == 0 && g_dl_q[i].job.kind == job->kind) {
			if (priority < g_dl_q[i].priority) {
				g_dl_q[i].priority = priority;
				g_dl_q[i].job.priority = priority;
			}
			if (fallback_url && fallback_url[0] && !g_dl_q[i].fallback_url[0]) {
				snprintf(g_dl_q[i].fallback_url, sizeof(g_dl_q[i].fallback_url), "%s", fallback_url);
			}
			pthread_mutex_unlock(&g_dl_lock);
			return true;
		}
	}
	if (g_dl_q_count < MEDIA_DL_QUEUE_MAX) {
		struct dl_req *r = &g_dl_q[g_dl_q_count++];
		memset(r, 0, sizeof(*r));
		snprintf(r->url, sizeof(r->url), "%s", url);
		snprintf(r->dst, sizeof(r->dst), "%s", dst);
		if (fallback_url && fallback_url[0]) {
			snprintf(r->fallback_url, sizeof(r->fallback_url), "%s", fallback_url);
		}
		r->priority = priority;
		r->job = *job;
		pthread_cond_signal(&g_dl_cond);
		ok = true;
	}
	pthread_mutex_unlock(&g_dl_lock);
	return ok;
}

static bool dl_enqueue(const char *url, const char *dst, int priority, const struct media_job *job) {
	return dl_enqueue_with_fallback(url, dst, NULL, priority, job);
}

static bool dl_active_has_dst_locked(const char *dst) {
	for (int i = 0; i < MEDIA_CURLM_MAX; i++) {
		if (g_dl_active[i].used && strcmp(g_dl_active[i].dst, dst) == 0) return true;
	}
	return false;
}

static bool dl_pop_best_nondup_locked(struct dl_req *out) {
	int best = -1;
	int best_prio = INT_MAX;
	for (int i = 0; i < g_dl_q_count; i++) {
		if (dl_active_has_dst_locked(g_dl_q[i].dst)) continue;
		if (g_dl_q[i].priority < best_prio) {
			best_prio = g_dl_q[i].priority;
			best = i;
		}
	}
	if (best < 0) return false;
	*out = g_dl_q[best];
	g_dl_q_count--;
	if (best < g_dl_q_count) {
		g_dl_q[best] = g_dl_q[g_dl_q_count];
	}
	return true;
}

static int dl_find_free_slot_locked(void) {
	for (int i = 0; i < MEDIA_CURLM_MAX; i++) {
		if (!g_dl_active[i].used) return i;
	}
	return -1;
}

static void *dl_thread_main(void *arg) {
	(void)arg;
	CURLM *multi = curl_multi_init();
	if (!multi) {
		pthread_mutex_lock(&g_dl_lock);
		g_dl_running = false;
		pthread_mutex_unlock(&g_dl_lock);
		return NULL;
	}
#ifdef CURLPIPE_MULTIPLEX
	curl_multi_setopt(multi, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX);
#endif
	curl_multi_setopt(multi, CURLMOPT_MAX_TOTAL_CONNECTIONS, (long)MEDIA_CURLM_MAX);
	curl_multi_setopt(multi, CURLMOPT_MAX_HOST_CONNECTIONS, 6L);
	curl_multi_setopt(multi, CURLMOPT_MAXCONNECTS, 6L);

	int active_count = 0;
	for (;;) {
		struct dl_req to_start[MEDIA_CURLM_MAX];
		int n_start = 0;
		bool stopping = false;

		pthread_mutex_lock(&g_dl_lock);
		while (active_count == 0 && !g_stop) {
			struct dl_req probe;
			if (dl_pop_best_nondup_locked(&probe)) {
				to_start[n_start++] = probe;
				break;
			}
			/* Idle: flush pending disk pruning outside lock */
			if (atomic_load_explicit(&g_disk_writes_since_prune, memory_order_relaxed) > 0) {
				pthread_mutex_unlock(&g_dl_lock);
				prune_disk_cache();
				pthread_mutex_lock(&g_dl_lock);
				if (g_dl_q_count > 0 || g_stop) continue;
			}
			/* Idle: recreate CURLM handle when trim requested to drop cached TLS/HTTP2 heap */
			if (atomic_exchange_explicit(&g_dl_trim_req, false, memory_order_acq_rel)) {
				pthread_mutex_unlock(&g_dl_lock);
				curl_multi_cleanup(multi);
				multi = curl_multi_init();
				if (multi) {
#ifdef CURLPIPE_MULTIPLEX
					curl_multi_setopt(multi, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX);
#endif
					curl_multi_setopt(multi, CURLMOPT_MAX_TOTAL_CONNECTIONS, (long)MEDIA_CURLM_MAX);
					curl_multi_setopt(multi, CURLMOPT_MAX_HOST_CONNECTIONS, 6L);
					curl_multi_setopt(multi, CURLMOPT_MAXCONNECTS, 6L);
				}
				malloc_trim(0);
				if (!multi) {
					pthread_mutex_lock(&g_dl_lock);
					g_dl_running = false;
					pthread_mutex_unlock(&g_dl_lock);
					return NULL;
				}
				pthread_mutex_lock(&g_dl_lock);
				if (g_dl_q_count > 0 || g_stop) continue;
			}
			pthread_cond_wait(&g_dl_cond, &g_dl_lock);
		}
		stopping = g_stop;
		while (!stopping && (active_count + n_start) < MEDIA_CURLM_MAX && n_start < MEDIA_CURLM_MAX) {
			struct dl_req probe;
			if (!dl_pop_best_nondup_locked(&probe)) break;
			to_start[n_start++] = probe;
		}
		if (stopping && active_count == 0 && n_start == 0) {
			pthread_mutex_unlock(&g_dl_lock);
			break;
		}
		pthread_mutex_unlock(&g_dl_lock);

		for (int i = 0; i < n_start; i++) {
			struct dl_req *r = &to_start[i];
			if (cache_file_exists(r->dst)) {
				if (r->job.kind == JOB_ANIM_DL_ONLY) {
					anim_dl_complete(r->url, r->dst, true);
				} else {
					pthread_mutex_lock(&g_lock);
					bool okq = enqueue_job_locked(&r->job);
					if (!okq) mark_job_slot_pending_false_locked(&r->job);
					pthread_mutex_unlock(&g_lock);
				}
				continue;
			}
			if (neg_cache_has(r->url)) {
				if (r->fallback_url[0] && strcmp(r->fallback_url, r->url) != 0 && !neg_cache_has(r->fallback_url)) {
					char fb_dst[768];
					cache_path_for_url(r->fallback_url, fb_dst, sizeof(fb_dst));
					struct media_job fb_job = r->job;
					snprintf(fb_job.b, sizeof(fb_job.b), "%s", r->fallback_url);
					fb_job.fallback_url[0] = '\0';
					if (cache_file_exists(fb_dst)) {
						if (fb_job.kind == JOB_ANIM_DL_ONLY) {
							anim_dl_complete(r->fallback_url, fb_dst, true);
						} else {
							pthread_mutex_lock(&g_lock);
							bool okq = enqueue_job_locked(&fb_job);
							if (!okq) mark_job_slot_pending_false_locked(&fb_job);
							pthread_mutex_unlock(&g_lock);
						}
					} else {
						dl_enqueue_with_fallback(r->fallback_url, fb_dst, NULL, r->priority, &fb_job);
					}
					continue;
				}
				mark_job_slot_failed(&r->job);
				continue;
			}
			pthread_mutex_lock(&g_dl_lock);
			int slot = dl_find_free_slot_locked();
			if (slot < 0) {
				if (g_dl_q_count < MEDIA_DL_QUEUE_MAX) g_dl_q[g_dl_q_count++] = *r;
				pthread_mutex_unlock(&g_dl_lock);
				continue;
			}
			struct dl_active *a = &g_dl_active[slot];
			memset(a, 0, sizeof(*a));
			snprintf(a->url, sizeof(a->url), "%s", r->url);
			snprintf(a->dst, sizeof(a->dst), "%s", r->dst);
			if (r->fallback_url[0]) {
				snprintf(a->fallback_url, sizeof(a->fallback_url), "%s", r->fallback_url);
			}
			int tn = snprintf(a->tmp, sizeof(a->tmp), "%s.dl.%d.part", r->dst, slot);
			if (tn < 0 || (size_t)tn >= sizeof(a->tmp)) {
				pthread_mutex_unlock(&g_dl_lock);
				mark_job_slot_failed(&r->job);
				continue;
			}
			a->job = r->job;
			a->used = true;
			pthread_mutex_unlock(&g_dl_lock);

			FILE *fp = fopen(a->tmp, "wb");
			CURL *easy = fp ? curl_easy_init() : NULL;
			if (!fp || !easy) {
				if (fp) fclose(fp);
				unlink(a->tmp);
				if (easy) curl_easy_cleanup(easy);
				pthread_mutex_lock(&g_dl_lock);
				a->used = false;
				pthread_mutex_unlock(&g_dl_lock);
				mark_job_slot_failed(&r->job);
				continue;
			}
			a->fp = fp;
			a->easy = easy;
			curl_easy_setopt(easy, CURLOPT_URL, a->url);
			curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, file_write_cb);
			curl_easy_setopt(easy, CURLOPT_WRITEDATA, fp);
			curl_easy_setopt(easy, CURLOPT_PRIVATE, a);
			curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
			curl_easy_setopt(easy, CURLOPT_TIMEOUT, 10L);
			curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, 4L);
			curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
			curl_easy_setopt(easy, CURLOPT_TCP_KEEPALIVE, 1L);
#ifdef CURL_HTTP_VERSION_2TLS
			curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
#endif
#ifdef CURLOPT_PIPEWAIT
			curl_easy_setopt(easy, CURLOPT_PIPEWAIT, 1L);
#endif
			curl_easy_setopt(easy, CURLOPT_USERAGENT, ZTD_WEB_UA);
			if (curl_multi_add_handle(multi, easy) == CURLM_OK) {
				active_count++;
			} else {
				curl_easy_cleanup(easy);
				fclose(fp);
				unlink(a->tmp);
				pthread_mutex_lock(&g_dl_lock);
				a->used = false;
				a->fp = NULL;
				a->easy = NULL;
				pthread_mutex_unlock(&g_dl_lock);
				mark_job_slot_failed(&r->job);
			}
		}

		if (active_count > 0) {
			int still = 0;
			curl_multi_perform(multi, &still);
			int msgs = 0;
			CURLMsg *msg;
			while ((msg = curl_multi_info_read(multi, &msgs)) != NULL) {
				if (msg->msg != CURLMSG_DONE) continue;
				CURL *easy = msg->easy_handle;
				CURLcode rc = msg->data.result;
				struct dl_active *a = NULL;
				curl_easy_getinfo(easy, CURLINFO_PRIVATE, &a);
				long code = 0;
				curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
				curl_multi_remove_handle(multi, easy);
				curl_easy_cleanup(easy);
				active_count--;
				if (!a) continue;

				bool wr_ok = (fflush(a->fp) == 0 && !ferror(a->fp));
				if (fclose(a->fp) != 0) wr_ok = false;
				a->fp = NULL;
				a->easy = NULL;

				struct stat st;
				bool has_body = (stat(a->tmp, &st) == 0 && st.st_size > 0);
				bool dl_ok = (rc == CURLE_OK && code == 200 && wr_ok && has_body);
				if (dl_ok && rename(a->tmp, a->dst) == 0) {
					struct media_job done_job = a->job;
					char done_url[640], done_dst[768];
					snprintf(done_url, sizeof(done_url), "%s", a->url);
					snprintf(done_dst, sizeof(done_dst), "%s", a->dst);
					pthread_mutex_lock(&g_dl_lock);
					a->used = false;
					pthread_mutex_unlock(&g_dl_lock);

					if (done_job.kind == JOB_ANIM_DL_ONLY) {
						anim_dl_complete(done_url, done_dst, true);
					} else {
						pthread_mutex_lock(&g_lock);
						bool okq = enqueue_job_locked(&done_job);
						if (!okq) mark_job_slot_pending_false_locked(&done_job);
						pthread_mutex_unlock(&g_lock);
					}
					disk_note_write_and_maybe_prune();
				} else {
					unlink(a->tmp);
					if (code == 404 || code == 410 || code == 415) neg_cache_add(a->url);
					struct media_job fail_job = a->job;
					char fb_url[640];
					fb_url[0] = '\0';
					bool try_fb = (!a->tried_fallback && a->fallback_url[0] &&
						strcmp(a->fallback_url, a->url) != 0 &&
						(code == 415 || code == 404 || code == 410 || code == 0));
					if (try_fb) snprintf(fb_url, sizeof(fb_url), "%s", a->fallback_url);
					pthread_mutex_lock(&g_dl_lock);
					a->used = false;
					pthread_mutex_unlock(&g_dl_lock);
					if (try_fb && !neg_cache_has(fb_url)) {
						char fb_dst[768];
						cache_path_for_url(fb_url, fb_dst, sizeof(fb_dst));
						snprintf(fail_job.b, sizeof(fail_job.b), "%s", fb_url);
						fail_job.fallback_url[0] = '\0';
						if (cache_file_exists(fb_dst)) {
							if (fail_job.kind == JOB_ANIM_DL_ONLY) {
								anim_dl_complete(fb_url, fb_dst, true);
							} else {
								pthread_mutex_lock(&g_lock);
								bool okq = enqueue_job_locked(&fail_job);
								if (!okq) mark_job_slot_pending_false_locked(&fail_job);
								pthread_mutex_unlock(&g_lock);
							}
						} else if (!dl_enqueue_with_fallback(fb_url, fb_dst, NULL, fail_job.priority, &fail_job)) {
							mark_job_slot_failed(&fail_job);
						}
					} else {
						mark_job_slot_failed(&fail_job);
					}
				}
			}
			if (active_count > 0 && !g_stop) {
				curl_multi_poll(multi, NULL, 0, 25, NULL);
			}
		}
	}

	/* Cleanup any remaining active handles on shutdown */
	for (int i = 0; i < MEDIA_CURLM_MAX; i++) {
		if (g_dl_active[i].used) {
			if (g_dl_active[i].easy) {
				curl_multi_remove_handle(multi, g_dl_active[i].easy);
				curl_easy_cleanup(g_dl_active[i].easy);
				g_dl_active[i].easy = NULL;
			}
			if (g_dl_active[i].fp) {
				fclose(g_dl_active[i].fp);
				g_dl_active[i].fp = NULL;
			}
			if (g_dl_active[i].tmp[0]) unlink(g_dl_active[i].tmp);
			g_dl_active[i].used = false;
		}
	}
	curl_multi_cleanup(multi);
	return NULL;
}

void media_cancel_offscreen_jobs(const char *const *keep_keys, int count) {
	struct media_job dropped_dl[MEDIA_DL_QUEUE_MAX];
	int n_dropped = 0;

	pthread_mutex_lock(&g_dl_lock);
	int dw = 0;
	for (int i = 0; i < g_dl_q_count; i++) {
		if (job_matches_keep_keys(&g_dl_q[i].job, keep_keys, count)) {
			g_dl_q[dw++] = g_dl_q[i];
		} else if (n_dropped < MEDIA_DL_QUEUE_MAX) {
			dropped_dl[n_dropped++] = g_dl_q[i].job;
		}
	}
	g_dl_q_count = dw;
	pthread_mutex_unlock(&g_dl_lock);

	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < n_dropped; i++) {
		if (dropped_dl[i].kind != JOB_ANIM_DL_ONLY) {
			mark_job_slot_pending_false_locked(&dropped_dl[i]);
		}
	}
	int w = 0;
	for (int i = 0; i < g_q_count; i++) {
		if (job_matches_keep_keys(&g_queue[i], keep_keys, count)) {
			g_queue[w++] = g_queue[i];
		} else {
			mark_job_slot_pending_false_locked(&g_queue[i]);
		}
	}
	g_q_count = w;
	pthread_mutex_unlock(&g_lock);

	for (int i = 0; i < n_dropped; i++) {
		if (dropped_dl[i].kind == JOB_ANIM_DL_ONLY) {
			pthread_mutex_lock(&g_anim_lock);
			for (int j = 0; j < MAX_LIVE_ANIMS; j++) {
				if (g_live_anims[j].anim_url[0] &&
				    strcmp(g_live_anims[j].anim_url, dropped_dl[i].b) == 0) {
					g_live_anims[j].downloading = false;
				}
			}
			pthread_mutex_unlock(&g_anim_lock);
		}
	}
}

static int poster_max_px_for_kind(MediaKind kind, int max_px) {
	if (max_px <= 0) {
		switch (kind) {
		case MEDIA_KIND_EMOJI: max_px = 64; break;
		case MEDIA_KIND_STICKER:
		case MEDIA_KIND_LOTTIE: max_px = 160; break;
		case MEDIA_KIND_GIF:
		case MEDIA_KIND_GIFV: max_px = 360; break;
		default: max_px = media_viewport_max_px(); break;
		}
	}
	if (max_px < 16) max_px = 16;
	if (kind == MEDIA_KIND_EMOJI && max_px > 64) max_px = 64;
	if ((kind == MEDIA_KIND_STICKER || kind == MEDIA_KIND_LOTTIE) && max_px > 160) max_px = 160;
	if (max_px > MAX_STATIC_DIM) max_px = MAX_STATIC_DIM;
	return max_px;
}

static int live_anim_max_px_for_kind(MediaKind kind, int max_px) {
	if (max_px <= 0) {
		switch (kind) {
		case MEDIA_KIND_EMOJI: max_px = 64; break;
		case MEDIA_KIND_STICKER:
		case MEDIA_KIND_LOTTIE: max_px = 160; break;
		default: max_px = 360; break;
		}
	}
	if (max_px < 16) max_px = 16;
	switch (kind) {
	case MEDIA_KIND_EMOJI: if (max_px > 64) max_px = 64; break;
	case MEDIA_KIND_STICKER:
	case MEDIA_KIND_LOTTIE: if (max_px > 160) max_px = 160; break;
	default: if (max_px > 360) max_px = 360; break;
	}
	return max_px;
}

static void poster_path_for_hash(uint64_t hash, char *out, size_t n) {
	char dir[512];
	platform_poster_dir(dir, sizeof(dir));
	snprintf(out, n, "%s/%016llx.ztdp", dir, (unsigned long long)hash);
}

static void poster_idx_insert_locked(uint64_t hash, uint64_t last_used_ms) {
	if (hash == 0) hash = 1;
	size_t idx = (size_t)(hash & (POSTER_IDX_SIZE - 1u));
	size_t oldest_idx = idx;
	uint64_t oldest_ms = UINT64_MAX;
	for (size_t probe = 0; probe < 16u; probe++) {
		size_t cur = (idx + probe) & (POSTER_IDX_SIZE - 1u);
		if (!g_poster_idx[cur].used || g_poster_idx[cur].key_hash == hash) {
			g_poster_idx[cur].key_hash = hash;
			g_poster_idx[cur].last_used_ms = last_used_ms;
			g_poster_idx[cur].used = true;
			return;
		}
		if (g_poster_idx[cur].last_used_ms < oldest_ms) {
			oldest_ms = g_poster_idx[cur].last_used_ms;
			oldest_idx = cur;
		}
	}
	g_poster_idx[oldest_idx].key_hash = hash;
	g_poster_idx[oldest_idx].last_used_ms = last_used_ms;
	g_poster_idx[oldest_idx].used = true;
}

static void poster_idx_init_if_needed(void) {
	pthread_mutex_lock(&g_poster_lock);
	if (g_poster_idx_inited) {
		pthread_mutex_unlock(&g_poster_lock);
		return;
	}
	g_poster_idx_inited = true;
	pthread_mutex_unlock(&g_poster_lock);

	char dir[512];
	platform_poster_dir(dir, sizeof(dir));
	DIR *d = opendir(dir);
	if (!d) return;
	struct dirent *de;
	uint64_t now_ms = media_mono_ms();
	pthread_mutex_lock(&g_poster_lock);
	while ((de = readdir(d)) != NULL) {
		size_t len = strlen(de->d_name);
		if (len != 21 || strcmp(de->d_name + 16, ".ztdp") != 0) continue;
		char *endp = NULL;
		unsigned long long h = strtoull(de->d_name, &endp, 16);
		if (endp == de->d_name + 16 && h != 0) {
			poster_idx_insert_locked((uint64_t)h, now_ms);
		}
	}
	pthread_mutex_unlock(&g_poster_lock);
	closedir(d);
}

static bool poster_idx_has(uint64_t hash) {
	poster_idx_init_if_needed();
	if (hash == 0) hash = 1;
	uint64_t now_ms = media_mono_ms();
	bool hit = false;
	pthread_mutex_lock(&g_poster_lock);
	size_t idx = (size_t)(hash & (POSTER_IDX_SIZE - 1u));
	for (size_t probe = 0; probe < 16u; probe++) {
		size_t cur = (idx + probe) & (POSTER_IDX_SIZE - 1u);
		if (!g_poster_idx[cur].used) break;
		if (g_poster_idx[cur].key_hash == hash) {
			g_poster_idx[cur].last_used_ms = now_ms;
			hit = true;
			break;
		}
	}
	pthread_mutex_unlock(&g_poster_lock);
	return hit;
}

static void poster_idx_remove(uint64_t hash) {
	if (hash == 0) hash = 1;
	pthread_mutex_lock(&g_poster_lock);
	size_t idx = (size_t)(hash & (POSTER_IDX_SIZE - 1u));
	for (size_t probe = 0; probe < 16u; probe++) {
		size_t cur = (idx + probe) & (POSTER_IDX_SIZE - 1u);
		if (!g_poster_idx[cur].used) break;
		if (g_poster_idx[cur].key_hash == hash) {
			g_poster_idx[cur].key_hash = 0;
			g_poster_idx[cur].last_used_ms = 0;
			g_poster_idx[cur].used = false;
			break;
		}
	}
	pthread_mutex_unlock(&g_poster_lock);
}

static void poster_idx_put(uint64_t hash) {
	poster_idx_init_if_needed();
	uint64_t now_ms = media_mono_ms();
	pthread_mutex_lock(&g_poster_lock);
	poster_idx_insert_locked(hash, now_ms);
	pthread_mutex_unlock(&g_poster_lock);
}

static bool poster_save_disk(uint64_t hash, const struct ztd_raw_buf *raw) {
	if (!raw || !raw->pixels || raw->w <= 0 || raw->h <= 0 || raw->w > 1024 || raw->h > 1024) return false;
	if (raw->fmt != GPU_FMT_RGB565 && raw->fmt != GPU_FMT_RGBA8) return false;
	int bpp = (raw->fmt == GPU_FMT_RGB565) ? 2 : 4;
	size_t expect_stride = (size_t)raw->w * (size_t)bpp;
	if ((size_t)raw->stride < expect_stride) return false;
	size_t tight_bytes = expect_stride * (size_t)raw->h;
	if (tight_bytes == 0 || tight_bytes > 4u * 1024u * 1024u) return false;

	char dst[768], tmp[832];
	poster_path_for_hash(hash, dst, sizeof(dst));
	int tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", dst, (long)getpid());
	if (tn < 0 || (size_t)tn >= sizeof(tmp)) return false;

	FILE *f = fopen(tmp, "wb");
	if (!f) return false;
	struct poster_disk_hdr hdr;
	hdr.magic = POSTER_FILE_MAGIC;
	hdr.w = (uint16_t)raw->w;
	hdr.h = (uint16_t)raw->h;
	hdr.fmt = (uint16_t)raw->fmt;
	hdr.pad = 0;
	hdr.byte_len = (uint32_t)tight_bytes;
	bool ok = (fwrite(&hdr, sizeof(hdr), 1, f) == 1);
	if (ok) {
		if ((size_t)raw->stride == expect_stride) {
			ok = (fwrite(raw->pixels, 1, tight_bytes, f) == tight_bytes);
		} else {
			for (int y = 0; y < raw->h && ok; y++) {
				ok = (fwrite(raw->pixels + (size_t)y * (size_t)raw->stride, 1, expect_stride, f) == expect_stride);
			}
		}
	}
	if (ok && (fflush(f) != 0 || ferror(f))) ok = false;
	if (fclose(f) != 0) ok = false;
	if (!ok || rename(tmp, dst) != 0) {
		unlink(tmp);
		return false;
	}
	poster_idx_put(hash);
	uint32_t wcnt = atomic_fetch_add_explicit(&g_poster_writes_since_prune, 1, memory_order_relaxed) + 1u;
	if (wcnt >= 48u) {
		atomic_store_explicit(&g_poster_writes_since_prune, 0, memory_order_relaxed);
		char dir[512];
		platform_poster_dir(dir, sizeof(dir));
		prune_dir_limit(dir, MAX_POSTER_DISK_BYTES);
	}
	return true;
}

static bool poster_load_disk(uint64_t hash, struct ztd_raw_buf *out) {
	memset(out, 0, sizeof(*out));
	char path[768];
	poster_path_for_hash(hash, path, sizeof(path));
	FILE *f = fopen(path, "rb");
	if (!f) {
		poster_idx_remove(hash);
		return false;
	}
	struct poster_disk_hdr hdr;
	if (fread(&hdr, sizeof(hdr), 1, f) != 1 ||
	    hdr.magic != POSTER_FILE_MAGIC ||
	    hdr.w == 0 || hdr.h == 0 || hdr.w > 1024 || hdr.h > 1024 ||
	    (hdr.fmt != GPU_FMT_RGB565 && hdr.fmt != GPU_FMT_RGBA8)) {
		fclose(f);
		unlink(path);
		poster_idx_remove(hash);
		return false;
	}
	int bpp = (hdr.fmt == GPU_FMT_RGB565) ? 2 : 4;
	size_t expect = (size_t)hdr.w * (size_t)hdr.h * (size_t)bpp;
	if (hdr.byte_len != expect || !raw_buf_alloc(out, (int)hdr.w, (int)hdr.h, (int)hdr.fmt)) {
		fclose(f);
		if (hdr.byte_len != expect) {
			unlink(path);
			poster_idx_remove(hash);
		}
		return false;
	}
	size_t rd = fread(out->pixels, 1, expect, f);
	bool err = ferror(f) != 0;
	fclose(f);
	if (err || rd != expect) {
		raw_buf_free(out);
		unlink(path);
		poster_idx_remove(hash);
		return false;
	}
	utimensat(AT_FDCWD, path, NULL, 0);
	return true;
}

static bool decode_lottie_frame0_raw(const char *path, int max_px,
	struct worker_scratch *sc, struct ztd_raw_buf *out) {
	memset(out, 0, sizeof(*out));
	size_t sz = 0;
	FILE *f = fopen(path, "rb");
	if (!f) return false;
	struct stat st;
	if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_size <= 0 || (uint64_t)st.st_size > MAX_LOTTIE_JSON_BYTES) {
		fclose(f);
		return false;
	}
	sz = (size_t)st.st_size;
	char *json = malloc(sz + 1u);
	if (!json) { fclose(f); return false; }
	size_t rd = fread(json, 1, sz, f);
	bool rerr = ferror(f) != 0;
	fclose(f);
	if (rerr || rd != sz) { free(json); return false; }
	json[rd] = '\0';

	pthread_mutex_lock(&g_rlottie_lock);
	ztd_rlottie_t *h = ztd_rlottie_open_data(json, path);
	size_t lw = 0, lh = 0, total = 0;
	double fps = 0.0;
	bool info_ok = h && ztd_rlottie_get_info(h, &lw, &lh, &total, &fps);
	if (!info_ok) {
		if (h) ztd_rlottie_destroy(h);
		pthread_mutex_unlock(&g_rlottie_lock);
		free(json);
		return false;
	}
	if (max_px <= 0 || max_px > MAX_STICKER_DIM) max_px = MAX_STICKER_DIM;
	int fw = 0, fh = 0;
	calc_fit_dims((int)(lw > MAX_STATIC_DIM ? MAX_STATIC_DIM : lw),
		(int)(lh > MAX_STATIC_DIM ? MAX_STATIC_DIM : lh), max_px, false, &fw, &fh);
	if (fw <= 0 || fh <= 0 || fw > MAX_STICKER_DIM || fh > MAX_STICKER_DIM ||
	    !raw_buf_alloc(out, fw, fh, GPU_FMT_RGBA8)) {
		ztd_rlottie_destroy(h);
		pthread_mutex_unlock(&g_rlottie_lock);
		free(json);
		return false;
	}
	size_t frame_px = (size_t)fw * (size_t)fh;
	uint32_t *tmp = NULL;
	bool own_tmp = false;
	if (sc && sc->lottie_buf && frame_px <= sc->lottie_cap) {
		tmp = sc->lottie_buf;
	} else {
		tmp = calloc(frame_px, sizeof(uint32_t));
		own_tmp = true;
	}
	bool rok = false;
	if (tmp) {
		memset(tmp, 0, frame_px * sizeof(uint32_t));
		rok = ztd_rlottie_render_bgra(h, 0, tmp, (size_t)fw, (size_t)fh, (size_t)fw * 4u);
	}
	ztd_rlottie_destroy(h);
	pthread_mutex_unlock(&g_rlottie_lock);
	free(json);
	if (!rok) {
		if (own_tmp) free(tmp);
		raw_buf_free(out);
		return false;
	}
	for (int y = 0; y < fh; y++) {
		const uint32_t *sr = tmp + (size_t)y * (size_t)fw;
		uint32_t *dr = (uint32_t *)(out->pixels + (size_t)y * (size_t)out->stride);
		for (int x = 0; x < fw; x++) {
			uint32_t p = sr[x];
			uint32_t a = (p >> 24) & 0xFFu;
			uint32_t r = (p >> 16) & 0xFFu;
			uint32_t g = (p >> 8) & 0xFFu;
			uint32_t b = p & 0xFFu;
			if (a > 0u && a < 255u) {
				r = (r * 255u + (a >> 1)) / a; if (r > 255u) r = 255u;
				g = (g * 255u + (a >> 1)) / a; if (g > 255u) g = 255u;
				b = (b * 255u + (a >> 1)) / a; if (b > 255u) b = 255u;
			}
			dr[x] = pack_rgba8(r, g, b, a);
		}
	}
	if (own_tmp) free(tmp);
	return true;
}

static bool decode_webp_frame0_raw(const char *path, int max_px, struct ztd_raw_buf *out) {
	memset(out, 0, sizeof(*out));
	if (decode_static_webp_raw(path, max_px, false, out)) return true;
	size_t len = 0;
	uint8_t *buf = read_all_file(path, &len);
	if (!buf) return false;
	WebPData data = { buf, len };
	WebPAnimDecoderOptions opt;
	WebPAnimDecoderOptionsInit(&opt);
	opt.color_mode = MODE_RGBA;
	WebPAnimDecoder *dec = WebPAnimDecoderNew(&data, &opt);
	if (!dec) { free(buf); return false; }
	WebPAnimInfo info;
	bool ok = false;
	if (WebPAnimDecoderGetInfo(dec, &info) &&
	    info.canvas_width > 0 && info.canvas_height > 0 &&
	    info.canvas_width <= MAX_STATIC_DIM && info.canvas_height <= MAX_STATIC_DIM) {
		uint8_t *rgba = NULL;
		int ts = 0;
		if (WebPAnimDecoderGetNext(dec, &rgba, &ts) && rgba) {
			int sw = (int)info.canvas_width, sh = (int)info.canvas_height;
			int fw = 0, fh = 0;
			calc_fit_dims(sw, sh, max_px, false, &fw, &fh);
			if (fw > 0 && fh > 0 && raw_buf_alloc(out, fw, fh, GPU_FMT_RGBA8)) {
				const uint32_t *src32 = (const uint32_t *)rgba;
				for (int y = 0; y < fh; y++) {
					int sy = (int)((int64_t)y * sh / fh);
					if (sy >= sh) sy = sh - 1;
					const uint32_t *sr = src32 + (size_t)sy * (size_t)sw;
					uint32_t *dr = (uint32_t *)(out->pixels + (size_t)y * (size_t)out->stride);
					for (int x = 0; x < fw; x++) {
						int sx = (int)((int64_t)x * sw / fw);
						if (sx >= sw) sx = sw - 1;
						dr[x] = sr[sx];
					}
				}
				ok = true;
			}
		}
	}
	WebPAnimDecoderDelete(dec);
	free(buf);
	return ok;
}

static bool decode_poster_frame0_raw(const char *path, MediaKind kind, int max_px,
	struct worker_scratch *sc, struct ztd_raw_buf *out) {
	if (kind == MEDIA_KIND_LOTTIE || is_json_obj_file(path)) {
		return decode_lottie_frame0_raw(path, max_px, sc, out);
	}
	uint8_t hdr[12];
	size_t n = 0;
	if (file_read_head(path, hdr, sizeof(hdr), &n) && is_webp_magic(hdr, n)) {
		return decode_webp_frame0_raw(path, max_px, out);
	}
	if (n >= 6 && is_gif_magic(hdr, n)) {
		return decode_gif_frame0_raw(path, max_px, out);
	}
	bool force_rgba = (kind == MEDIA_KIND_EMOJI || kind == MEDIA_KIND_STICKER);
	return decode_image_raw_sc(path, max_px, force_rgba, sc, out);
}

static void live_dec_close(struct live_anim_dec *d) {
	if (!d) return;
	if (d->gif) {
		gif_dec_free(d->gif);
		d->gif = NULL;
	}
	if (d->av_sws || d->av_frm || d->av_pkt || d->av_ctx || d->av_fmt) {
		const struct ztd_ffmpeg_api *ff = ztd_ffmpeg_api();
		if (ff) {
			if (d->av_sws) { ff->sws_freeContext(d->av_sws); }
			if (d->av_frm) { ff->av_frame_free(&d->av_frm); }
			if (d->av_pkt) { ff->av_packet_free(&d->av_pkt); }
			if (d->av_ctx) { ff->avcodec_free_context(&d->av_ctx); }
			if (d->av_fmt) { ff->avformat_close_input(&d->av_fmt); }
		}
		d->av_sws = NULL;
		d->av_frm = NULL;
		d->av_pkt = NULL;
		d->av_ctx = NULL;
		d->av_fmt = NULL;
	}
	if (d->webp_dec) { WebPAnimDecoderDelete(d->webp_dec); d->webp_dec = NULL; }
	free(d->webp_data); d->webp_data = NULL; d->webp_len = 0;
	if (d->lottie_h) {
		pthread_mutex_lock(&g_rlottie_lock);
		ztd_rlottie_destroy(d->lottie_h);
		pthread_mutex_unlock(&g_rlottie_lock);
		d->lottie_h = NULL;
	}
	free(d->lottie_json); d->lottie_json = NULL;
	free(d->lottie_scratch); d->lottie_scratch = NULL; d->lottie_scratch_cap = 0;
	d->dec_kind = LIVE_DEC_NONE;
	d->open_failed = false;
	d->is_single_frame = false;
	d->bound_slot_gen = 0;
	d->last_pts_ms = -1;
	d->frames_in_cycle = 0;
	d->webp_prev_ts_ms = 0;
	d->webp_frame_count = 0;
	d->lottie_total = 0;
	d->lottie_cur_frame = 0;
	d->lottie_fps = 0.0;
	d->av_vidx = -1;
	d->av_tb = 0.0;
	d->av_fallback_fps = 0.0;
	d->av_is_gif = false;
}

static bool live_dec_open(struct live_anim_dec *d, const char *path, MediaKind kind, int max_px, uint64_t slot_gen) {
	live_dec_close(d);
	d->bound_slot_gen = slot_gen;
	d->target_px = live_anim_max_px_for_kind(kind, max_px);
	d->last_pts_ms = -1;
	d->force_rgba = (kind == MEDIA_KIND_EMOJI || kind == MEDIA_KIND_STICKER || kind == MEDIA_KIND_LOTTIE);

	if (kind == MEDIA_KIND_LOTTIE || is_json_obj_file(path)) {
		FILE *f = fopen(path, "rb");
		if (!f) { d->open_failed = true; return false; }
		struct stat st;
		if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) ||
		    st.st_size <= 0 || (uint64_t)st.st_size > MAX_LOTTIE_JSON_BYTES) {
			fclose(f);
			d->open_failed = true;
			return false;
		}
		size_t sz = (size_t)st.st_size;
		char *json = malloc(sz + 1u);
		if (!json) { fclose(f); d->open_failed = true; return false; }
		size_t rd = fread(json, 1, sz, f);
		bool rerr = ferror(f) != 0;
		fclose(f);
		if (rerr || rd != sz) { free(json); d->open_failed = true; return false; }
		json[rd] = '\0';

		pthread_mutex_lock(&g_rlottie_lock);
		ztd_rlottie_t *h = ztd_rlottie_open_data(json, path);
		size_t lw = 0, lh = 0, total = 0;
		double fps = 0.0;
		bool ok = h && ztd_rlottie_get_info(h, &lw, &lh, &total, &fps);
		if (!ok) {
			if (h) ztd_rlottie_destroy(h);
			pthread_mutex_unlock(&g_rlottie_lock);
			free(json);
			d->open_failed = true;
			return false;
		}
		pthread_mutex_unlock(&g_rlottie_lock);
		d->lottie_h = h;
		d->lottie_json = json;
		d->lottie_total = total;
		d->lottie_cur_frame = 0;
		d->lottie_fps = fps;
		d->dec_kind = LIVE_DEC_LOTTIE;
		if (d->target_px > MAX_STICKER_DIM) d->target_px = MAX_STICKER_DIM;
		return true;
	}

	uint8_t hdr[12];
	size_t hn = 0;
	if (file_read_head(path, hdr, sizeof(hdr), &hn) && is_webp_magic(hdr, hn)) {
		size_t len = 0;
		uint8_t *buf = read_all_file(path, &len);
		if (!buf) { d->open_failed = true; return false; }
		WebPData data = { buf, len };
		WebPAnimDecoderOptions opt;
		WebPAnimDecoderOptionsInit(&opt);
		opt.color_mode = MODE_RGBA;
		WebPAnimDecoder *dec = WebPAnimDecoderNew(&data, &opt);
		WebPAnimInfo info;
		if (!dec || !WebPAnimDecoderGetInfo(dec, &info) ||
		    info.canvas_width == 0 || info.canvas_height == 0 ||
		    info.canvas_width > MAX_STATIC_DIM || info.canvas_height > MAX_STATIC_DIM ||
		    info.frame_count == 0) {
			if (dec) WebPAnimDecoderDelete(dec);
			free(buf);
			d->open_failed = true;
			return false;
		}
		d->webp_dec = dec;
		d->webp_data = buf;
		d->webp_len = len;
		d->webp_prev_ts_ms = 0;
		d->webp_frame_count = info.frame_count;
		d->dec_kind = LIVE_DEC_WEBP;
		return true;
	}

	if (file_read_head(path, hdr, sizeof(hdr), &hn) && is_gif_magic(hdr, hn)) {
		struct gif_anim_dec *g = gif_dec_open_file(path);
		if (!g) { d->open_failed = true; return false; }
		d->gif = g;
		d->dec_kind = LIVE_DEC_GIF;
		return true;
	}

	if (!ztd_ffmpeg_ensure_loaded()) {
		d->open_failed = true;
		return false;
	}
	const struct ztd_ffmpeg_api *ff = ztd_ffmpeg_api();
	if (!ff) {
		d->open_failed = true;
		return false;
	}

	const AVInputFormat *ifmt = detect_ffmpeg_format(ff, path);
	AVFormatContext *fmt = NULL;
	if (ff->avformat_open_input(&fmt, path, ifmt, NULL) < 0) {
		if (!ifmt || ff->avformat_open_input(&fmt, path, NULL, NULL) < 0) {
			d->open_failed = true;
			return false;
		}
	}
	if (ff->avformat_find_stream_info(fmt, NULL) < 0) {
		ff->avformat_close_input(&fmt);
		d->open_failed = true;
		return false;
	}
	int vidx = ff->av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	if (vidx < 0) {
		ff->avformat_close_input(&fmt);
		d->open_failed = true;
		return false;
	}
	AVStream *st = fmt->streams[vidx];
	const AVCodec *codec = ff->avcodec_find_decoder(st->codecpar->codec_id);
	AVCodecContext *ctx = codec ? ff->avcodec_alloc_context3(codec) : NULL;
	if (!ctx) {
		ff->avformat_close_input(&fmt);
		d->open_failed = true;
		return false;
	}
	ff->avcodec_parameters_to_context(ctx, st->codecpar);
	ctx->thread_count = 1;
	if (ff->avcodec_open2(ctx, codec, NULL) < 0) {
		ff->avcodec_free_context(&ctx);
		ff->avformat_close_input(&fmt);
		d->open_failed = true;
		return false;
	}
	d->av_fmt = fmt;
	d->av_ctx = ctx;
	d->av_vidx = vidx;
	d->av_pkt = ff->av_packet_alloc();
	d->av_frm = ff->av_frame_alloc();
	if (!d->av_pkt || !d->av_frm) {
		live_dec_close(d);
		d->open_failed = true;
		return false;
	}
	double tb = av_q2d(st->time_base);
	d->av_tb = (isfinite(tb) && tb > 0.0) ? tb : (1.0 / 1000.0);
	double fps = av_q2d(st->avg_frame_rate);
	if (!isfinite(fps) || fps <= 0.1 || fps > 120.0) {
		fps = av_q2d(st->r_frame_rate);
	}
	d->av_fallback_fps = (isfinite(fps) && fps > 0.1 && fps <= 120.0) ? fps : 0.0;
	d->av_is_gif = (fmt->iformat && fmt->iformat->name && strcmp(fmt->iformat->name, "gif") == 0) ||
		(ifmt && ifmt->name && strcmp(ifmt->name, "gif") == 0);
	d->dec_kind = LIVE_DEC_FFMPEG;
	return true;
}

static bool live_buf_ensure(struct ztd_raw_buf *b, int w, int h, int fmt) {
	if (b->pixels && b->w == w && b->h == h && b->fmt == fmt) return true;
	raw_buf_free(b);
	return raw_buf_alloc(b, w, h, fmt);
}

static bool live_dec_next_frame(struct live_anim_dec *d, struct ztd_raw_buf *work_buf,
	bool skip_scale, uint64_t *delay_ns_out) {
	if (!d || d->open_failed || d->dec_kind == LIVE_DEC_NONE) return false;

	if (d->dec_kind == LIVE_DEC_LOTTIE) {
		size_t lw = 0, lh = 0, total = 0;
		double fps = 0.0;
		pthread_mutex_lock(&g_rlottie_lock);
		bool info_ok = d->lottie_h && ztd_rlottie_get_info(d->lottie_h, &lw, &lh, &total, &fps);
		if (!info_ok || lw == 0 || lh == 0 || total == 0) {
			pthread_mutex_unlock(&g_rlottie_lock);
			return false;
		}
		int fw = 0, fh = 0;
		calc_fit_dims((int)(lw > MAX_STATIC_DIM ? MAX_STATIC_DIM : lw),
			(int)(lh > MAX_STATIC_DIM ? MAX_STATIC_DIM : lh), d->target_px, false, &fw, &fh);
		if (fw <= 0 || fh <= 0 || fw > MAX_STICKER_DIM || fh > MAX_STICKER_DIM) {
			pthread_mutex_unlock(&g_rlottie_lock);
			return false;
		}
		size_t fidx = d->lottie_cur_frame;
		if (fidx >= total) fidx = 0;
		d->lottie_cur_frame = (fidx + 1u) % total;
		if (total <= 1) d->is_single_frame = true;
		if (!skip_scale) {
			size_t frame_px = (size_t)fw * (size_t)fh;
			if (frame_px > d->lottie_scratch_cap) {
				uint32_t *nb = realloc(d->lottie_scratch, frame_px * sizeof(uint32_t));
				if (!nb) {
					pthread_mutex_unlock(&g_rlottie_lock);
					return false;
				}
				d->lottie_scratch = nb;
				d->lottie_scratch_cap = frame_px;
			}
			memset(d->lottie_scratch, 0, frame_px * sizeof(uint32_t));
			bool rok = ztd_rlottie_render_bgra(d->lottie_h, fidx, d->lottie_scratch,
				(size_t)fw, (size_t)fh, (size_t)fw * 4u);
			pthread_mutex_unlock(&g_rlottie_lock);
			if (!rok || !live_buf_ensure(work_buf, fw, fh, GPU_FMT_RGBA8)) return false;
			for (int y = 0; y < fh; y++) {
				const uint32_t *sr = d->lottie_scratch + (size_t)y * (size_t)fw;
				uint32_t *dr = (uint32_t *)(work_buf->pixels + (size_t)y * (size_t)work_buf->stride);
				for (int x = 0; x < fw; x++) {
					uint32_t p = sr[x];
					uint32_t a = (p >> 24) & 0xFFu;
					uint32_t r = (p >> 16) & 0xFFu;
					uint32_t g = (p >> 8) & 0xFFu;
					uint32_t b = p & 0xFFu;
					if (a > 0u && a < 255u) {
						r = (r * 255u + (a >> 1)) / a; if (r > 255u) r = 255u;
						g = (g * 255u + (a >> 1)) / a; if (g > 255u) g = 255u;
						b = (b * 255u + (a >> 1)) / a; if (b > 255u) b = 255u;
					}
					dr[x] = pack_rgba8(r, g, b, a);
				}
			}
		} else {
			pthread_mutex_unlock(&g_rlottie_lock);
		}
		if (delay_ns_out) *delay_ns_out = media_compute_frame_delay_ns(-1, fps, false);
		return true;
	}

	if (d->dec_kind == LIVE_DEC_WEBP) {
		if (!WebPAnimDecoderHasMoreFrames(d->webp_dec)) {
			WebPAnimDecoderReset(d->webp_dec);
			d->webp_prev_ts_ms = 0;
			d->last_pts_ms = -1;
		}
		uint8_t *rgba = NULL;
		int ts_ms = 0;
		if (!WebPAnimDecoderGetNext(d->webp_dec, &rgba, &ts_ms) || !rgba) {
			WebPAnimDecoderReset(d->webp_dec);
			d->webp_prev_ts_ms = 0;
			if (!WebPAnimDecoderGetNext(d->webp_dec, &rgba, &ts_ms) || !rgba) return false;
		}
		if (d->webp_frame_count <= 1) d->is_single_frame = true;
		int64_t delta_ms = (ts_ms >= d->webp_prev_ts_ms) ? (int64_t)(ts_ms - d->webp_prev_ts_ms) : -1;
		d->webp_prev_ts_ms = ts_ms;
		if (!skip_scale) {
			WebPAnimInfo info;
			if (!WebPAnimDecoderGetInfo(d->webp_dec, &info)) return false;
			int sw = (int)info.canvas_width, sh = (int)info.canvas_height;
			int fw = 0, fh = 0;
			calc_fit_dims(sw, sh, d->target_px, false, &fw, &fh);
			if (fw <= 0 || fh <= 0 || !live_buf_ensure(work_buf, fw, fh, GPU_FMT_RGBA8)) return false;
			const uint32_t *src32 = (const uint32_t *)rgba;
			for (int y = 0; y < fh; y++) {
				int sy = (int)((int64_t)y * sh / fh);
				if (sy >= sh) sy = sh - 1;
				const uint32_t *sr = src32 + (size_t)sy * (size_t)sw;
				uint32_t *dr = (uint32_t *)(work_buf->pixels + (size_t)y * (size_t)work_buf->stride);
				for (int x = 0; x < fw; x++) {
					int sx = (int)((int64_t)x * sw / fw);
					if (sx >= sw) sx = sw - 1;
					dr[x] = sr[sx];
				}
			}
		}
		if (delay_ns_out) *delay_ns_out = media_compute_frame_delay_ns(delta_ms, 0.0, true);
		return true;
	}

	if (d->dec_kind == LIVE_DEC_GIF) {
		if (!d->gif) return false;
		uint64_t delay_ns = 100ULL * 1000000ULL;
		if (!gif_dec_next_frame(d->gif, true, &delay_ns)) return false;
		if (d->gif->is_single_frame) d->is_single_frame = true;
		if (!skip_scale) {
			int dw = 0, dh = 0;
			calc_fit_dims(d->gif->canvas_w, d->gif->canvas_h, d->target_px, false, &dw, &dh);
			if (dw <= 0 || dh <= 0 || !live_buf_ensure(work_buf, dw, dh, GPU_FMT_RGBA8)) return false;
			scale_rgba8_to_dst(d->gif->canvas_rgba, d->gif->canvas_w, d->gif->canvas_h,
				work_buf->pixels, work_buf->stride, dw, dh);
		}
		if (delay_ns_out) *delay_ns_out = delay_ns;
		return true;
	}

	if (d->dec_kind == LIVE_DEC_FFMPEG) {
		const struct ztd_ffmpeg_api *ff = ztd_ffmpeg_api();
		if (!ff || !d->av_ctx || !d->av_fmt || !d->av_pkt || !d->av_frm) return false;
		bool sent_flush = false;
		int eof_wraps = 0;
		for (int guard = 0; guard < 256; guard++) {
			int r = ff->avcodec_receive_frame(d->av_ctx, d->av_frm);
			if (r == 0) {
				d->frames_in_cycle++;
				int64_t ts = (d->av_frm->best_effort_timestamp != AV_NOPTS_VALUE)
					? d->av_frm->best_effort_timestamp : d->av_frm->pts;
				int64_t pts_ms = (ts != AV_NOPTS_VALUE)
					? (int64_t)llround((double)ts * d->av_tb * 1000.0) : -1;
				int64_t delta_ms = -1;
				if (d->last_pts_ms >= 0 && pts_ms >= 0 && pts_ms >= d->last_pts_ms) {
					delta_ms = pts_ms - d->last_pts_ms;
				}
#if LIBAVUTIL_VERSION_MAJOR >= 58
				if (delta_ms < 0 && d->av_frm->duration > 0) {
					delta_ms = (int64_t)llround((double)d->av_frm->duration * d->av_tb * 1000.0);
				}
#endif
				if (pts_ms >= 0) d->last_pts_ms = pts_ms;

				bool ok = true;
				if (!skip_scale) {
					if (d->av_ctx->width <= 0 || d->av_ctx->height <= 0 ||
					    d->av_ctx->width > MAX_STATIC_DIM || d->av_ctx->height > MAX_STATIC_DIM ||
					    !d->av_frm->data[0] || d->av_frm->linesize[0] == 0) {
						ok = false;
					} else {
						const AVPixFmtDescriptor *desc = ff->av_pix_fmt_desc_get(d->av_ctx->pix_fmt);
						bool has_alpha = desc && ((desc->flags & AV_PIX_FMT_FLAG_ALPHA) || (desc->flags & AV_PIX_FMT_FLAG_PAL));
						bool use_rgba = d->force_rgba || has_alpha;
						int dw = 0, dh = 0;
						calc_fit_dims(d->av_ctx->width, d->av_ctx->height, d->target_px, !use_rgba, &dw, &dh);
						int gfmt = use_rgba ? GPU_FMT_RGBA8 : GPU_FMT_RGB565;
						enum AVPixelFormat dst_pf = use_rgba ? AV_PIX_FMT_RGBA : AV_PIX_FMT_RGB565LE;
						d->av_sws = ff->sws_getCachedContext(d->av_sws,
							d->av_ctx->width, d->av_ctx->height, d->av_ctx->pix_fmt,
							dw, dh, dst_pf, SWS_BILINEAR, NULL, NULL, NULL);
						if (!d->av_sws || !live_buf_ensure(work_buf, dw, dh, gfmt)) {
							ok = false;
						} else {
							uint8_t *dstp[4] = { work_buf->pixels, NULL, NULL, NULL };
							int dsts[4] = { work_buf->stride, 0, 0, 0 };
							ff->sws_scale(d->av_sws, (const uint8_t *const *)d->av_frm->data,
								d->av_frm->linesize, 0, d->av_ctx->height, dstp, dsts);
						}
					}
				}
				ff->av_frame_unref(d->av_frm);
				if (!ok) return false;
				if (delay_ns_out) {
					*delay_ns_out = media_compute_frame_delay_ns(delta_ms, d->av_fallback_fps, d->av_is_gif);
				}
				return true;
			} else if (r == AVERROR(EAGAIN)) {
				int pr = ff->av_read_frame(d->av_fmt, d->av_pkt);
				if (pr >= 0) {
					if (d->av_pkt->stream_index == d->av_vidx) {
						ff->avcodec_send_packet(d->av_ctx, d->av_pkt);
					}
					ff->av_packet_unref(d->av_pkt);
				} else if (!sent_flush) {
					ff->avcodec_send_packet(d->av_ctx, NULL);
					sent_flush = true;
				} else {
					/* Wrap cleanly on EOF */
					if (eof_wraps >= 1) return false;
					if (d->frames_in_cycle == 1) d->is_single_frame = true;
					eof_wraps++;
					d->frames_in_cycle = 0;
					ff->av_seek_frame(d->av_fmt, d->av_vidx, 0, AVSEEK_FLAG_BACKWARD);
					ff->avcodec_flush_buffers(d->av_ctx);
					d->last_pts_ms = -1;
					sent_flush = false;
				}
			} else if (r == AVERROR_EOF) {
				if (eof_wraps >= 1) return false;
				if (d->frames_in_cycle == 1) d->is_single_frame = true;
				eof_wraps++;
				d->frames_in_cycle = 0;
				ff->av_seek_frame(d->av_fmt, d->av_vidx, 0, AVSEEK_FLAG_BACKWARD);
				ff->avcodec_flush_buffers(d->av_ctx);
				d->last_pts_ms = -1;
				sent_flush = false;
			} else {
				return false;
			}
		}
		return false;
	}
	return false;
}

static void *anim_thread_main(void *arg) {
	(void)arg;
	for (;;) {
		int pick = -1;
		uint64_t pick_gen = 0;
		char pick_path[720];
		MediaKind pick_kind = MEDIA_KIND_GIF;
		int pick_max_px = 360;
		int pick_widx = 0;
		struct ztd_raw_buf work_buf;
		memset(&work_buf, 0, sizeof(work_buf));
		bool catchup = false;

		gpu_tex_t retire_tex[MAX_LIVE_ANIMS];
		int n_retire_tex = 0;
		struct ztd_raw_buf retire_bufs[MAX_LIVE_ANIMS * 2];
		int n_retire_bufs = 0;

		bool snap_promoted[MAX_LIVE_ANIMS];
		uint64_t snap_gen[MAX_LIVE_ANIMS];

		uint64_t now_ns = (uint64_t)media_mono_ns();

		pthread_mutex_lock(&g_anim_lock);
		if (atomic_load_explicit(&g_anim_stop, memory_order_acquire)) {
			pthread_mutex_unlock(&g_anim_lock);
			break;
		}
		for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
			struct live_anim_slot *s = &g_live_anims[i];
			snap_promoted[i] = s->promoted;
			snap_gen[i] = s->slot_gen;
			if (!s->promoted) {
				/* Keep last presented texture & has_presented alive to avoid blank flashes on demote.
				 * Only release staging buffers and close the decoder; slot reuse/trim frees s->tex. */
				s->next_due_ns = 0;
				s->cur_delay_ns = 0;
				s->last_present_ns = 0;
				s->ready[0] = s->ready[1] = false;
				for (int b = 0; b < 2; b++) {
					if (s->in_flight_idx != b && s->uploading_idx != b && s->buf[b].pixels) {
						retire_bufs[n_retire_bufs++] = s->buf[b];
						memset(&s->buf[b], 0, sizeof(s->buf[b]));
					}
				}
				s->write_idx = s->read_idx = 0;
			}
		}

		/* Pick highest-priority promoted slot that needs a decoded frame */
		uint64_t best_due = UINT64_MAX;
		for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
			struct live_anim_slot *s = &g_live_anims[i];
			if (!s->promoted || !s->anim_url[0] || !s->disk_path[0]) continue;
			if (s->downloading || s->download_failed || s->is_eof_err) continue;
			if (s->is_single_frame && s->has_presented) continue;
			int wi = s->write_idx & 1;
			if (s->ready[wi]) continue;
			if (s->in_flight_idx >= 0) continue;
			if (s->uploading_idx == wi) continue;
			if (g_live_decs[i].bound_slot_gen == s->slot_gen && g_live_decs[i].open_failed) continue;
			if (g_live_decs[i].bound_slot_gen == s->slot_gen && g_live_decs[i].is_single_frame && s->has_presented) continue;
			uint64_t due = s->has_presented ? s->next_due_ns : 0;
			if (pick < 0 || due < best_due) {
				pick = i;
				best_due = due;
			}
		}

		if (pick >= 0) {
			struct live_anim_slot *s = &g_live_anims[pick];
			pick_gen = s->slot_gen;
			snprintf(pick_path, sizeof(pick_path), "%s", s->disk_path);
			pick_kind = s->kind;
			pick_max_px = s->max_px;
			pick_widx = s->write_idx & 1;
			work_buf = s->buf[pick_widx];
			memset(&s->buf[pick_widx], 0, sizeof(s->buf[pick_widx]));
			s->in_flight_idx = pick_widx;
			if (s->has_presented && s->cur_delay_ns > 0 && now_ns > s->next_due_ns + 2ULL * s->cur_delay_ns) {
				catchup = true;
			}
		} else {
			/* Close idle decoders before sleeping if nothing to do */
			bool need_close = false;
			for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
				if (g_live_decs[i].dec_kind != LIVE_DEC_NONE &&
				    (!snap_promoted[i] || g_live_decs[i].bound_slot_gen != snap_gen[i])) {
					need_close = true;
					break;
				}
			}
			if (!need_close && n_retire_tex == 0 && n_retire_bufs == 0 &&
			    !atomic_load_explicit(&g_anim_stop, memory_order_acquire)) {
				pthread_cond_wait(&g_anim_cond, &g_anim_lock);
			}
			pthread_mutex_unlock(&g_anim_lock);
			for (int i = 0; i < n_retire_tex; i++) gpu_queue_free_tex(retire_tex[i]);
			for (int i = 0; i < n_retire_bufs; i++) raw_buf_free(&retire_bufs[i]);
			for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
				if (g_live_decs[i].dec_kind != LIVE_DEC_NONE &&
				    (!snap_promoted[i] || g_live_decs[i].bound_slot_gen != snap_gen[i])) {
					live_dec_close(&g_live_decs[i]);
				}
			}
			continue;
		}
		pthread_mutex_unlock(&g_anim_lock);

		/* Free retired textures/buffers & stale decoders outside lock */
		for (int i = 0; i < n_retire_tex; i++) gpu_queue_free_tex(retire_tex[i]);
		for (int i = 0; i < n_retire_bufs; i++) raw_buf_free(&retire_bufs[i]);
		for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
			if (i != pick && g_live_decs[i].dec_kind != LIVE_DEC_NONE &&
			    (!snap_promoted[i] || g_live_decs[i].bound_slot_gen != snap_gen[i])) {
				live_dec_close(&g_live_decs[i]);
			}
		}

		struct live_anim_dec *dec = &g_live_decs[pick];
		bool ok = true;
		if (dec->dec_kind == LIVE_DEC_NONE || dec->bound_slot_gen != pick_gen) {
			ok = live_dec_open(dec, pick_path, pick_kind, pick_max_px, pick_gen);
		}
		uint64_t t0_ns = (uint64_t)media_mono_ns();
		uint64_t delay_ns = 100ULL * 1000000ULL;
		if (ok) {
			if (catchup && !dec->is_single_frame) {
				/* Skip up to 4 stale frames without scaling to lock back to 1.0x real time */
				for (int skip = 0; skip < 4; skip++) {
					uint64_t skip_d = 0;
					if (!live_dec_next_frame(dec, &work_buf, true, &skip_d)) break;
				}
			}
			ok = live_dec_next_frame(dec, &work_buf, false, &delay_ns);
		}
		double dec_ms = (double)((uint64_t)media_mono_ns() - t0_ns) / 1000000.0;
		bool single = dec->is_single_frame;

		bool signal_ui = false;
		pthread_mutex_lock(&g_anim_lock);
		struct live_anim_slot *s = &g_live_anims[pick];
		if (s->slot_gen == pick_gen) {
			s->in_flight_idx = -1;
			if (ok && s->promoted && work_buf.pixels) {
				s->buf[pick_widx] = work_buf;
				memset(&work_buf, 0, sizeof(work_buf));
				s->delay_ns[pick_widx] = delay_ns;
				s->decode_ms[pick_widx] = dec_ms;
				s->ready[pick_widx] = true;
				s->write_idx = (pick_widx + 1) & 1;
				s->fw = s->buf[pick_widx].w;
				s->fh = s->buf[pick_widx].h;
				s->fmt = s->buf[pick_widx].fmt;
				s->is_single_frame = single;
				signal_ui = true;
			} else if (!ok) {
				s->is_eof_err = true;
			}
		}
		pthread_mutex_unlock(&g_anim_lock);
		raw_buf_free(&work_buf);
		if (signal_ui) {
			anim_signal_wake();
			store_wake_ui();
		}
	}

	for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
		live_dec_close(&g_live_decs[i]);
	}
	return NULL;
}

static void utf8_first_initial(const char *s, char out[8]) {
	if (!s || !s[0]) { out[0] = '#'; out[1] = '\0'; return; }
	unsigned char c = (unsigned char)s[0];
	size_t n = 1;
	if ((c & 0xE0) == 0xC0) n = 2;
	else if ((c & 0xF0) == 0xE0) n = 3;
	else if ((c & 0xF8) == 0xF0) n = 4;
	size_t i = 0;
	for (; i < n && s[i]; i++) out[i] = s[i];
	out[i] = '\0';
	if (i == 1 && out[0] >= 'a' && out[0] <= 'z') out[0] -= 32;
}

static void *worker_main(void *arg) {
	(void)arg;
	CURL *curl = curl_easy_init();
	struct worker_scratch sc;
	memset(&sc, 0, sizeof(sc));
	char av_dir[512];
	platform_avatar_dir(av_dir, sizeof(av_dir));
	for (;;) {
		struct media_job job;
		pthread_mutex_lock(&g_lock);
		for (;;) {
			if (g_stop && g_q_count == 0) {
				pthread_mutex_unlock(&g_lock);
				goto worker_exit;
			}
			if (dequeue_best_job_locked(&job)) {
				if (job.kind == JOB_STICKER_ANIM) {
					atomic_fetch_add_explicit(&g_sticker_decodes_active, 1, memory_order_acq_rel);
				}
				break;
			}
			if (g_stop) {
				pthread_mutex_unlock(&g_lock);
				goto worker_exit;
			}
			pthread_cond_wait(&g_cond, &g_lock);
		}
		pthread_mutex_unlock(&g_lock);

		if (job.kind == JOB_AVATAR) {
			char path[1024];
			int pn = snprintf(path, sizeof(path), "%s/%s_%s_%s.png", av_dir, job.a, job.b, job.c);
			bool ok = (pn > 0 && (size_t)pn < sizeof(path) && access(path, R_OK) == 0);
			if (!ok && pn > 0 && (size_t)pn < sizeof(path)) {
				char url[800];
				int un = snprintf(url, sizeof(url), "https://cdn.discordapp.com/%s/%s/%s.png?size=64", job.a, job.b, job.c);
				if (un > 0 && (size_t)un < sizeof(url)) {
					ok = download_file_curl(curl, url, path);
					if (ok) disk_note_write_and_maybe_prune();
				}
			}
			struct ztd_raw_buf raw;
			memset(&raw, 0, sizeof(raw));
			bool dec = ok && decode_avatar_raw_sc(path, &sc, &raw);
			pthread_mutex_lock(&g_lock);
			if (dec) evict_mem_locked(raw.bytes);
			for (int i = 0; i < g_n_avatars; i++) {
				if (strcmp(g_avatars[i].key, job.key) == 0) {
					g_avatars[i].pending = false;
					if (dec) {
						sub_mem_locked(g_avatars[i].raw.bytes);
						raw_buf_free(&g_avatars[i].raw);
						g_avatars[i].raw = raw;
						g_avatars[i].last_used = g_tick++;
						g_avatars[i].failed = false;
						g_mem_bytes += raw.bytes;
						g_rev++;
						memset(&raw, 0, sizeof(raw));
					} else g_avatars[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			raw_buf_free(&raw);
		} else if (job.kind == JOB_IMAGE) {
			char path[720];
			cache_path_for_url(job.b, path, sizeof(path));
			bool ok = cache_file_exists(path);
			if (!ok) {
				ok = download_to_cache_curl(curl, job.b, path, sizeof(path));
				if (ok) disk_note_write_and_maybe_prune();
			} else {
				utimensat(AT_FDCWD, path, NULL, 0);
			}
			struct ztd_raw_buf raw;
			memset(&raw, 0, sizeof(raw));
			bool dec = ok && decode_image_raw_sc(path, job.target_px, false, &sc, &raw);
			pthread_mutex_lock(&g_lock);
			if (dec) evict_mem_locked(raw.bytes);
			for (int i = 0; i < g_n_imgs; i++) {
				if (strcmp(g_imgs[i].key, job.key) == 0) {
					g_imgs[i].pending = false;
					snprintf(g_imgs[i].path, sizeof(g_imgs[i].path), "%s", ok ? path : "");
					if (dec) {
						sub_mem_locked(g_imgs[i].raw.bytes);
						raw_buf_free(&g_imgs[i].raw);
						g_imgs[i].raw = raw;
						g_imgs[i].last_used = g_tick++;
						g_imgs[i].failed = false;
						g_mem_bytes += raw.bytes;
						g_rev++;
						memset(&raw, 0, sizeof(raw));
					} else g_imgs[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			raw_buf_free(&raw);
		} else if (job.kind == JOB_ANIM || job.kind == JOB_STICKER_ANIM) {
			char path[720];
			cache_path_for_url(job.b, path, sizeof(path));
			bool ok = cache_file_exists(path);
			if (!ok) {
				ok = download_to_cache_curl(curl, job.b, path, sizeof(path));
				if (ok) disk_note_write_and_maybe_prune();
			} else {
				utimensat(AT_FDCWD, path, NULL, 0);
			}
			struct ztd_raw_buf raw;
			struct ztd_anim a;
			memset(&raw, 0, sizeof(raw));
			memset(&a, 0, sizeof(a));
			bool dec = ok && decode_anim_file_raw(path, job.format_type, job.target_px, job.max_frames, &sc, &raw, &a);
			pthread_mutex_lock(&g_lock);
			if (dec) evict_mem_locked(raw.bytes);
			for (int i = 0; i < g_n_anims; i++) {
				if (strcmp(g_anims[i].key, job.key) == 0) {
					g_anims[i].pending = false;
					if (dec && !g_anims[i].uploading && !g_anims[i].anim.tex) {
						sub_mem_locked(g_anims[i].raw.bytes);
						raw_buf_free(&g_anims[i].raw);
						g_anims[i].raw = raw;
						g_anims[i].anim = a;
						g_anims[i].last_used = g_tick++;
						g_anims[i].frame_gen = g_frame_gen;
						g_anims[i].offscreen_misses = 0;
						g_anims[i].failed = false;
						g_mem_bytes += raw.bytes;
						g_rev++;
						memset(&raw, 0, sizeof(raw));
					} else if (!dec) g_anims[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			raw_buf_free(&raw);
			if (job.kind == JOB_STICKER_ANIM) {
				atomic_fetch_sub_explicit(&g_sticker_decodes_active, 1, memory_order_acq_rel);
				pthread_mutex_lock(&g_lock);
				pthread_cond_signal(&g_cond);
				pthread_mutex_unlock(&g_lock);
			}
		} else if (job.kind == JOB_POSTER_LOAD) {
			uint64_t phash = fnv1a64(job.key);
			struct ztd_raw_buf raw;
			memset(&raw, 0, sizeof(raw));
			bool dec = poster_load_disk(phash, &raw);
			if (!dec && job.b[0]) {
				char path[720];
				cache_path_for_url(job.b, path, sizeof(path));
				if (cache_file_exists(path)) {
					dec = decode_poster_frame0_raw(path, job.media_kind, job.target_px, &sc, &raw);
					if (dec) poster_save_disk(phash, &raw);
				}
			}
			pthread_mutex_lock(&g_lock);
			if (dec) evict_mem_locked(raw.bytes);
			for (int i = 0; i < g_n_imgs; i++) {
				if (strcmp(g_imgs[i].key, job.key) == 0) {
					g_imgs[i].pending = false;
					if (dec) {
						sub_mem_locked(g_imgs[i].raw.bytes);
						raw_buf_free(&g_imgs[i].raw);
						g_imgs[i].raw = raw;
						g_imgs[i].last_used = g_tick++;
						g_imgs[i].failed = false;
						g_mem_bytes += raw.bytes;
						g_rev++;
						memset(&raw, 0, sizeof(raw));
					} else g_imgs[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			raw_buf_free(&raw);
		} else if (job.kind == JOB_POSTER_EXTRACT) {
			char path[720];
			cache_path_for_url(job.b, path, sizeof(path));
			bool ok = cache_file_exists(path);
			if (!ok) {
				ok = download_to_cache_curl(curl, job.b, path, sizeof(path));
				if (ok) disk_note_write_and_maybe_prune();
			} else {
				utimensat(AT_FDCWD, path, NULL, 0);
			}
			struct ztd_raw_buf raw;
			memset(&raw, 0, sizeof(raw));
			bool dec = ok && decode_poster_frame0_raw(path, job.media_kind, job.target_px, &sc, &raw);
			if (dec) {
				poster_save_disk(fnv1a64(job.key), &raw);
			}
			pthread_mutex_lock(&g_lock);
			if (dec) evict_mem_locked(raw.bytes);
			for (int i = 0; i < g_n_imgs; i++) {
				if (strcmp(g_imgs[i].key, job.key) == 0) {
					g_imgs[i].pending = false;
					snprintf(g_imgs[i].path, sizeof(g_imgs[i].path), "%s", ok ? path : "");
					if (dec) {
						sub_mem_locked(g_imgs[i].raw.bytes);
						raw_buf_free(&g_imgs[i].raw);
						g_imgs[i].raw = raw;
						g_imgs[i].last_used = g_tick++;
						g_imgs[i].failed = false;
						g_mem_bytes += raw.bytes;
						g_rev++;
						memset(&raw, 0, sizeof(raw));
					} else g_imgs[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			raw_buf_free(&raw);
		} else if (job.kind == JOB_LOCAL_THUMB) {
			struct ztd_raw_buf raw;
			memset(&raw, 0, sizeof(raw));
			bool dec = decode_image_raw_sc(job.b, job.target_px, false, &sc, &raw);
			pthread_mutex_lock(&g_lock);
			if (dec) evict_mem_locked(raw.bytes);
			for (int i = 0; i < g_n_thumbs; i++) {
				if (strcmp(g_thumbs[i].key, job.key) == 0) {
					g_thumbs[i].pending = false;
					if (dec) {
						sub_mem_locked(g_thumbs[i].raw.bytes);
						raw_buf_free(&g_thumbs[i].raw);
						g_thumbs[i].raw = raw;
						g_thumbs[i].last_used = g_tick++;
						g_thumbs[i].failed = false;
						g_mem_bytes += raw.bytes;
						g_rev++;
						memset(&raw, 0, sizeof(raw));
					} else g_thumbs[i].failed = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			raw_buf_free(&raw);
		}
		store_wake_ui();
	}
worker_exit:
	if (sc.sws || sc.frm || sc.pkt) {
		const struct ztd_ffmpeg_api *ff = ztd_ffmpeg_api();
		if (ff) {
			if (sc.sws) ff->sws_freeContext(sc.sws);
			if (sc.frm) ff->av_frame_free(&sc.frm);
			if (sc.pkt) ff->av_packet_free(&sc.pkt);
		}
	}
	free(sc.lottie_buf);
	if (curl) curl_easy_cleanup(curl);
	return NULL;
}

void media_init(void) {
	const char *diag_env = getenv("ZTD_GIF_DIAG");
	g_gif_diag = (diag_env && diag_env[0] && strcmp(diag_env, "0") != 0);
	if (g_anim_wake_efd < 0) {
		g_anim_wake_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	}

	pthread_mutex_lock(&g_rlottie_lock);
	ztd_rlottie_disable_cache();
	pthread_mutex_unlock(&g_rlottie_lock);
	pthread_mutex_lock(&g_lock);
	if (g_anim_epoch_ns == 0) g_anim_epoch_ns = media_mono_ns();
	if (!g_running) {
		atomic_store_explicit(&g_stop, false, memory_order_release);
		g_running = true;
		for (int i = 0; i < MEDIA_WORKERS; i++) {
			if (pthread_create(&g_workers[i], NULL, worker_main, NULL) != 0) {
				if (i == 0) g_running = false;
			}
		}
	}
	pthread_mutex_unlock(&g_lock);

	pthread_mutex_lock(&g_dl_lock);
	if (!g_dl_running) {
		g_dl_running = true;
		if (pthread_create(&g_dl_thread, NULL, dl_thread_main, NULL) != 0) {
			g_dl_running = false;
		}
	}
	pthread_mutex_unlock(&g_dl_lock);

	pthread_mutex_lock(&g_anim_lock);
	if (!g_anim_running) {
		for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
			g_live_anims[i].in_flight_idx = -1;
			g_live_anims[i].uploading_idx = -1;
		}
		atomic_store_explicit(&g_anim_stop, false, memory_order_release);
		g_anim_running = true;
		if (pthread_create(&g_anim_thread, NULL, anim_thread_main, NULL) != 0) {
			g_anim_running = false;
		}
	}
	pthread_mutex_unlock(&g_anim_lock);
}

void media_picker_set_scrolling(bool scrolling) {
	bool prev = atomic_exchange_explicit(&g_picker_scrolling, scrolling, memory_order_acq_rel);
	if (prev && !scrolling) {
		pthread_mutex_lock(&g_lock);
		pthread_cond_broadcast(&g_cond);
		pthread_mutex_unlock(&g_lock);
		store_wake_ui();
	}
}

static bool key_matches_vis_snapshot(const char *entry_key, const char vis_keys[MAX_VISIBLE_ANIM_KEYS][544], int n_vis) {
	if (!entry_key || !entry_key[0] || n_vis <= 0) return false;
	const char *tail = NULL;
	const char *c1 = strchr(entry_key, ':');
	if (c1) {
		const char *c2 = strchr(c1 + 1, ':');
		if (c2 && c2[1]) tail = c2 + 1;
	}
	for (int i = 0; i < n_vis; i++) {
		if (strcmp(entry_key, vis_keys[i]) == 0) return true;
		if (tail && strcmp(tail, vis_keys[i]) == 0) return true;
	}
	return false;
}

static int gpu_op_priority_tier(const struct media_gpu_op *op,
	const char vis_keys[MAX_VISIBLE_ANIM_KEYS][544], int n_vis, uint64_t cur_frame_gen) {
	if (n_vis > 0 && key_matches_vis_snapshot(op->key, vis_keys, n_vis)) return 0;
	if (op->frame_gen > 0 && op->frame_gen + 1u >= cur_frame_gen) return 1;
	return 2;
}

static void gpu_q_remove_at_locked(int off) {
	if (off < 0 || off >= g_gpu_q_count) return;
	for (int i = off; i < g_gpu_q_count - 1; i++) {
		int dst = (g_gpu_q_head + i) % MAX_GPU_OP_QUEUE;
		int src = (g_gpu_q_head + i + 1) % MAX_GPU_OP_QUEUE;
		g_gpu_q[dst] = g_gpu_q[src];
	}
	g_gpu_q_tail = (g_gpu_q_tail - 1 + MAX_GPU_OP_QUEUE) % MAX_GPU_OP_QUEUE;
	g_gpu_q_count--;
}

void media_gpu_pump_budgeted(uint32_t max_uploads, uint64_t max_ns) {
	uint64_t start_ns = (uint64_t)media_mono_ns();

	/* Phase 1: Always drain ALL GPU_OP_FREE_TEX ops first so deletes never stall */
	for (;;) {
		gpu_tex_t free_tex = 0;
		bool found = false;
		pthread_mutex_lock(&g_gpu_q_lock);
		for (int i = 0; i < g_gpu_q_count; i++) {
			int idx = (g_gpu_q_head + i) % MAX_GPU_OP_QUEUE;
			if (g_gpu_q[idx].kind == GPU_OP_FREE_TEX) {
				free_tex = g_gpu_q[idx].tex;
				gpu_q_remove_at_locked(i);
				found = true;
				break;
			}
		}
		pthread_mutex_unlock(&g_gpu_q_lock);
		if (!found) break;
		if (free_tex) gpu_tex_free(free_tex);
	}

	/* Phase 2: Priority Animated GPU Upload Lane (always BEFORE static uploads) */
	{
		uint64_t now_ns = (uint64_t)media_mono_ns();
		int active_anims = 0;
		for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
			struct ztd_raw_buf up_buf;
			memset(&up_buf, 0, sizeof(up_buf));
			uint64_t up_slot_gen = 0;
			uint64_t up_delay_ns = 0;
			double up_dec_ms = 0.0;
			int consumed_idx = -1;
			gpu_tex_t existing = 0;
			int ew = 0, eh = 0, efmt = 0;
			bool prev_presented = false;
			uint64_t prev_present_ns = 0;
			uint64_t prev_due_ns = 0;

			pthread_mutex_lock(&g_anim_lock);
			struct live_anim_slot *s = &g_live_anims[i];
			if (s->promoted && s->anim_url[0]) {
				active_anims++;
				int ri = s->read_idx & 1;
				bool due = (!s->tex || !s->has_presented || now_ns >= s->next_due_ns);
				if (s->ready[ri] && s->buf[ri].pixels && s->in_flight_idx != ri && s->uploading_idx < 0 && due) {
					up_buf = s->buf[ri];
					memset(&s->buf[ri], 0, sizeof(s->buf[ri]));
					s->ready[ri] = false;
					s->uploading_idx = ri;
					consumed_idx = ri;
					s->read_idx = (ri + 1) & 1;
					up_slot_gen = s->slot_gen;
					up_delay_ns = s->delay_ns[ri] > 0 ? s->delay_ns[ri] : (100ULL * 1000000ULL);
					up_dec_ms = s->decode_ms[ri];
					existing = s->tex;
					ew = s->tex_w;
					eh = s->tex_h;
					efmt = s->tex_fmt;
					prev_presented = s->has_presented;
					prev_present_ns = s->last_present_ns;
					prev_due_ns = s->next_due_ns;
				}
			}
			pthread_mutex_unlock(&g_anim_lock);

			if (consumed_idx < 0 || !up_buf.pixels) continue;

			uint64_t up_t0 = (uint64_t)media_mono_ns();
			gpu_tex_t t = 0;
			bool reused = false;
			int aw = ew, ah = eh, afmt = efmt;
			bool has_alloc = existing && gpu_tex_valid(existing) &&
				gpu_tex_get_alloc_info(existing, &aw, &ah, &afmt);
			if (has_alloc && !media_tex_needs_realloc(aw, ah, afmt, up_buf.w, up_buf.h, up_buf.fmt)) {
				t = existing;
				reused = true;
			} else {
				t = gpu_tex_create(up_buf.w, up_buf.h, up_buf.fmt);
			}
			/* force=true bypasses static upload budget & performs in-place glTexSubImage2D */
			bool ok = t && gpu_tex_upload_pixels(t, up_buf.w, up_buf.h, up_buf.fmt,
				up_buf.pixels, up_buf.stride, true);
			double up_ms = (double)((uint64_t)media_mono_ns() - up_t0) / 1000000.0;
			int fw = up_buf.w, fh = up_buf.h, ffmt = up_buf.fmt;
			uint64_t post_ns = (uint64_t)media_mono_ns();

			gpu_tex_t evict_old = 0;
			bool stored = false;
			pthread_mutex_lock(&g_anim_lock);
			s = &g_live_anims[i];
			if (s->uploading_idx == consumed_idx) s->uploading_idx = -1;
			if (s->slot_gen == up_slot_gen && s->promoted) {
				/* Return buffer to pool for zero-malloc reuse */
				if (!s->buf[consumed_idx].pixels && s->in_flight_idx != consumed_idx) {
					s->buf[consumed_idx] = up_buf;
					memset(&up_buf, 0, sizeof(up_buf));
				} else if (!s->buf[consumed_idx ^ 1].pixels && s->in_flight_idx != (consumed_idx ^ 1)) {
					s->buf[consumed_idx ^ 1] = up_buf;
					memset(&up_buf, 0, sizeof(up_buf));
				}
				if (ok) {
					if (!reused) evict_old = s->tex;
					s->tex = t;
					s->tex_w = fw;
					s->tex_h = fh;
					s->tex_fmt = ffmt;
					s->fw = fw;
					s->fh = fh;
					s->fmt = ffmt;
					s->gen = atomic_fetch_add_explicit(&g_media_gen_seq, 1, memory_order_acq_rel) + 1u;
					s->cur_delay_ns = up_delay_ns;
					if (prev_presented && prev_due_ns > 0 && post_ns <= prev_due_ns + 2ULL * up_delay_ns) {
						uint64_t next = prev_due_ns + up_delay_ns;
						if (next < post_ns + 4000000ULL) next = post_ns + up_delay_ns;
						s->next_due_ns = next;
					} else {
						s->next_due_ns = post_ns + up_delay_ns;
					}
					s->last_present_ns = post_ns;
					s->has_presented = true;
					stored = true;
				}
				pthread_cond_signal(&g_anim_cond);
			}
			pthread_mutex_unlock(&g_anim_lock);
			raw_buf_free(&up_buf);
			if (evict_old && evict_old != t) gpu_tex_free(evict_old);
			if (!reused && t && (!ok || !stored)) gpu_tex_free(t);

			if (ok && stored) {
				pthread_mutex_lock(&g_lock);
				g_rev++;
				pthread_mutex_unlock(&g_lock);

				pthread_mutex_lock(&g_diag_lock);
				if (g_diag_window_start_ns == 0) g_diag_window_start_ns = post_ns;
				g_diag_frames++;
				g_diag_total_frames++;
				g_diag_sum_decode_ms += up_dec_ms;
				g_diag_sum_upload_ms += up_ms;
				g_diag_sum_frame_delay_ms += (double)up_delay_ns / 1000000.0;
				if (prev_presented && prev_present_ns > 0 && post_ns >= prev_present_ns) {
					g_diag_sum_present_delta_ms += (double)(post_ns - prev_present_ns) / 1000000.0;
				}
				pthread_mutex_unlock(&g_diag_lock);
			}
		}

		/* Roll ZTD_GIF_DIAG 1-second window */
		uint64_t diag_now = (uint64_t)media_mono_ns();
		pthread_mutex_lock(&g_diag_lock);
		if (g_diag_window_start_ns == 0) g_diag_window_start_ns = diag_now;
		uint64_t dt_ns = (diag_now >= g_diag_window_start_ns) ? (diag_now - g_diag_window_start_ns) : 0;
		if (dt_ns >= 1000000000ULL) {
			double secs = (double)dt_ns / 1000000000.0;
			uint64_t f = g_diag_frames;
			double fps = (secs > 0.0) ? (double)f / secs : 0.0;
			double avg_dec = f ? (g_diag_sum_decode_ms / (double)f) : 0.0;
			double avg_up = f ? (g_diag_sum_upload_ms / (double)f) : 0.0;
			double avg_pd = f ? (g_diag_sum_present_delta_ms / (double)f) : 0.0;
			double avg_fd = f ? (g_diag_sum_frame_delay_ms / (double)f) : 0.0;
			g_diag_last_fps = fps;
			g_diag_last_avg_decode_ms = avg_dec;
			g_diag_last_avg_upload_ms = avg_up;
			g_diag_last_avg_present_delta_ms = avg_pd;
			g_diag_last_avg_frame_delay_ms = avg_fd;
			g_diag_window_start_ns = diag_now;
			g_diag_frames = 0;
			g_diag_sum_decode_ms = 0.0;
			g_diag_sum_upload_ms = 0.0;
			g_diag_sum_present_delta_ms = 0.0;
			g_diag_sum_frame_delay_ms = 0.0;
			bool print_diag = g_gif_diag && (active_anims > 0 || f > 0);
			pthread_mutex_unlock(&g_diag_lock);
			if (print_diag) {
				fprintf(stderr, "[ZTD_GIF_DIAG] active_anims=%d frames=%llu fps=%.1f present_delta_ms=%.1f frame_delay_ms=%.1f decode_ms=%.2f upload_ms=%.2f\n",
					active_anims, (unsigned long long)f, fps, avg_pd, avg_fd, avg_dec, avg_up);
			}
		} else {
			pthread_mutex_unlock(&g_diag_lock);
		}
	}

	if (max_uploads == 0) return;

	/* Snapshot visibility keys & frame_gen without holding g_gpu_q_lock */
	char vis_keys[MAX_VISIBLE_ANIM_KEYS][544];
	int n_vis = 0;
	uint64_t cur_frame_gen = 0;
	pthread_mutex_lock(&g_lock);
	n_vis = g_n_vis_anim_keys;
	if (n_vis > 0) memcpy(vis_keys, g_vis_anim_keys, (size_t)n_vis * sizeof(vis_keys[0]));
	cur_frame_gen = g_frame_gen;
	pthread_mutex_unlock(&g_lock);

	uint32_t uploads_done = 0;
	while (uploads_done < max_uploads && gpu_batch_can_upload()) {
		if (max_ns > 0 && ((uint64_t)media_mono_ns() - start_ns) >= max_ns) break;

		struct media_gpu_op op;
		bool have = false;
		pthread_mutex_lock(&g_gpu_q_lock);
		if (g_gpu_q_count > 0) {
			int best_off = -1;
			int best_tier = 99;
			for (int i = 0; i < g_gpu_q_count; i++) {
				int idx = (g_gpu_q_head + i) % MAX_GPU_OP_QUEUE;
				if (g_gpu_q[idx].kind == GPU_OP_FREE_TEX) {
					best_off = i;
					break;
				}
				int tier = gpu_op_priority_tier(&g_gpu_q[idx], vis_keys, n_vis, cur_frame_gen);
				if (tier < best_tier) {
					best_tier = tier;
					best_off = i;
					if (best_tier == 0) break;
				}
			}
			if (best_off >= 0) {
				int idx = (g_gpu_q_head + best_off) % MAX_GPU_OP_QUEUE;
				op = g_gpu_q[idx];
				gpu_q_remove_at_locked(best_off);
				have = true;
			}
		}
		pthread_mutex_unlock(&g_gpu_q_lock);
		if (!have) break;

		if (op.kind == GPU_OP_FREE_TEX) {
			if (op.tex) gpu_tex_free(op.tex);
			continue;
		}
		if (!op.raw.pixels || op.raw.w <= 0 || op.raw.h <= 0 ||
		    op.raw.w > MAX_STATIC_DIM || op.raw.h > MAX_STATIC_DIM || op.raw.stride <= 0) {
			raw_buf_free(&op.raw);
			continue;
		}

		if (op.kind == GPU_OP_UPLOAD_IMG || op.kind == GPU_OP_UPLOAD_THUMB) {
			struct img_entry *arr = (op.kind == GPU_OP_UPLOAD_IMG) ? g_imgs : g_thumbs;
			int *cnt = (op.kind == GPU_OP_UPLOAD_IMG) ? &g_n_imgs : &g_n_thumbs;
			gpu_tex_t existing = 0;
			int ew = 0, eh = 0;
			bool valid_slot = false;
			pthread_mutex_lock(&g_lock);
			for (int i = 0; i < *cnt; i++) {
				if (strcmp(arr[i].key, op.key) == 0 && arr[i].uploading &&
				    (op.expected_gen == 0 || arr[i].gen == op.expected_gen)) {
					existing = arr[i].tex;
					ew = arr[i].tex_w;
					eh = arr[i].tex_h;
					valid_slot = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);

			if (!valid_slot) {
				/* Slot evicted or replaced: cleanly drop stale GPU upload */
				raw_buf_free(&op.raw);
				continue;
			}

			gpu_tex_t t = 0;
			bool reused = false;
			int aw = ew, ah = eh, afmt = -1;
			bool has_alloc = existing && gpu_tex_valid(existing) &&
				gpu_tex_get_alloc_info(existing, &aw, &ah, &afmt);
			if (has_alloc && !media_tex_needs_realloc(aw, ah, afmt, op.raw.w, op.raw.h, op.raw.fmt)) {
				t = existing;
				reused = true;
			} else {
				t = gpu_tex_create(op.raw.w, op.raw.h, op.raw.fmt);
			}
			bool ok = t && gpu_tex_upload_pixels(t, op.raw.w, op.raw.h, op.raw.fmt,
				op.raw.pixels, op.raw.stride, false);
			int rw = op.raw.w, rh = op.raw.h;
			raw_buf_free(&op.raw);
			uploads_done++;

			gpu_tex_t evict_old = 0;
			bool stored = false;
			pthread_mutex_lock(&g_lock);
			for (int i = 0; i < *cnt; i++) {
				if (strcmp(arr[i].key, op.key) == 0 && arr[i].uploading &&
				    (op.expected_gen == 0 || arr[i].gen == op.expected_gen)) {
					if (ok) {
						if (!reused) evict_old = arr[i].tex;
						arr[i].tex = t;
						arr[i].tex_w = rw;
						arr[i].tex_h = rh;
						arr[i].gen = atomic_fetch_add_explicit(&g_media_gen_seq, 1, memory_order_acq_rel) + 1u;
						arr[i].last_used = g_tick++;
						arr[i].frame_gen = g_frame_gen;
						g_rev++;
						stored = true;
					}
					arr[i].uploading = false;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			if (evict_old && evict_old != t) gpu_tex_free(evict_old);
			if (!reused && t && (!ok || !stored)) gpu_tex_free(t);
		} else if (op.kind == GPU_OP_UPLOAD_ANIM) {
			gpu_tex_t existing = 0;
			int ew = 0, eh = 0;
			bool valid_slot = false;
			pthread_mutex_lock(&g_lock);
			for (int i = 0; i < g_n_anims; i++) {
				if (strcmp(g_anims[i].key, op.key) == 0 && g_anims[i].uploading &&
				    (op.expected_gen == 0 || g_anims[i].gen == op.expected_gen)) {
					existing = g_anims[i].anim.tex;
					ew = g_anims[i].anim.w;
					eh = g_anims[i].anim.h;
					valid_slot = true;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);

			if (!valid_slot) {
				/* Slot evicted or replaced: cleanly drop stale GPU upload */
				raw_buf_free(&op.raw);
				continue;
			}

			gpu_tex_t t = 0;
			bool reused = false;
			int aw = ew, ah = eh, afmt = -1;
			bool has_alloc = existing && gpu_tex_valid(existing) &&
				gpu_tex_get_alloc_info(existing, &aw, &ah, &afmt);
			if (has_alloc && !media_tex_needs_realloc(aw, ah, afmt, op.raw.w, op.raw.h, op.raw.fmt)) {
				t = existing;
				reused = true;
			} else {
				t = gpu_tex_create(op.raw.w, op.raw.h, op.raw.fmt);
			}
			bool ok = t && gpu_tex_upload_pixels(t, op.raw.w, op.raw.h, op.raw.fmt,
				op.raw.pixels, op.raw.stride, false);
			raw_buf_free(&op.raw);
			uploads_done++;

			gpu_tex_t evict_old = 0;
			bool stored = false;
			if (ok) op.anim.tex = t;
			pthread_mutex_lock(&g_lock);
			for (int i = 0; i < g_n_anims; i++) {
				if (strcmp(g_anims[i].key, op.key) == 0 && g_anims[i].uploading &&
				    (op.expected_gen == 0 || g_anims[i].gen == op.expected_gen)) {
					if (ok) {
						if (!reused) evict_old = g_anims[i].anim.tex;
						g_anims[i].anim = op.anim;
						g_anims[i].gen = atomic_fetch_add_explicit(&g_media_gen_seq, 1, memory_order_acq_rel) + 1u;
						g_anims[i].last_used = g_tick++;
						g_anims[i].frame_gen = g_frame_gen;
						g_anims[i].offscreen_misses = 0;
						g_rev++;
						stored = true;
					}
					g_anims[i].uploading = false;
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			if (evict_old && evict_old != t) gpu_tex_free(evict_old);
			if (!reused && t && (!ok || !stored)) gpu_tex_free(t);
		} else {
			raw_buf_free(&op.raw);
		}
	}
}

void media_gpu_pump_main_thread(void) {
	media_gpu_pump_budgeted(3, 2500000ULL);
}

bool media_anim_has_ready_frame(void) {
	uint64_t now_ns = (uint64_t)media_mono_ns();
	bool ready = false;
	pthread_mutex_lock(&g_anim_lock);
	for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
		const struct live_anim_slot *s = &g_live_anims[i];
		if (!s->promoted || !s->anim_url[0]) continue;
		int ri = s->read_idx & 1;
		if (s->ready[ri] && s->buf[ri].pixels &&
		    (!s->tex || !s->has_presented || now_ns >= s->next_due_ns)) {
			ready = true;
			break;
		}
	}
	pthread_mutex_unlock(&g_anim_lock);
	return ready;
}

uint64_t media_next_anim_due_ns(void) {
	uint64_t now_ns = (uint64_t)media_mono_ns();
	uint64_t min_due = UINT64_MAX;

	/* Check dedicated live streaming animation lane first */
	pthread_mutex_lock(&g_anim_lock);
	for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
		const struct live_anim_slot *s = &g_live_anims[i];
		if (!s->promoted || !s->anim_url[0] || s->download_failed || s->is_eof_err) continue;
		if (s->is_single_frame && s->has_presented) continue;
		int ri = s->read_idx & 1;
		if (s->ready[ri] && s->buf[ri].pixels) {
			if (!s->tex || !s->has_presented || now_ns >= s->next_due_ns) {
				pthread_mutex_unlock(&g_anim_lock);
				return 0;
			}
			if (s->next_due_ns < min_due) min_due = s->next_due_ns;
		} else if (s->has_presented && s->next_due_ns > 0) {
			if (s->next_due_ns < min_due) min_due = s->next_due_ns;
		}
	}
	pthread_mutex_unlock(&g_anim_lock);

	/* Also check legacy visible multi-frame spritesheets */
	pthread_mutex_lock(&g_lock);
	if (g_anim_epoch_ns == 0) g_anim_epoch_ns = (int64_t)now_ns;
	int64_t elapsed_ms = ((int64_t)now_ns >= g_anim_epoch_ns)
		? ((int64_t)now_ns - g_anim_epoch_ns) / 1000000LL : 0;
	for (int i = 0; i < g_n_anims; i++) {
		const struct anim_entry *e = &g_anims[i];
		if (!e->key[0] || !e->anim.tex) continue;
		if (e->anim.n_frames <= 1 || e->anim.total_ms <= 0) continue;
		if (g_n_vis_anim_keys > 0 && !anim_key_matches_visible_locked(e->key)) continue;
		int nf = e->anim.n_frames > 64 ? 64 : e->anim.n_frames;
		int total = 0;
		for (int f = 0; f < nf; f++) {
			total += (e->anim.frame_ms[f] > 10) ? e->anim.frame_ms[f] : 100;
		}
		if (total <= 0) continue;
		int t = (int)(elapsed_ms % (int64_t)total);
		int acc = 0;
		int rem_ms = total;
		for (int f = 0; f < nf; f++) {
			int fd = e->anim.frame_ms[f] > 10 ? e->anim.frame_ms[f] : 100;
			acc += fd;
			if (t < acc) {
				rem_ms = acc - t;
				break;
			}
		}
		if (rem_ms < 8) rem_ms = 8;
		uint64_t due = now_ns + (uint64_t)rem_ms * 1000000ULL;
		if (due < min_due) min_due = due;
	}
	pthread_mutex_unlock(&g_lock);
	return min_due;
}

void media_get_gif_diag(struct media_gif_diag *out) {
	if (!out) return;
	memset(out, 0, sizeof(*out));
	int active = 0;
	pthread_mutex_lock(&g_anim_lock);
	for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
		if (g_live_anims[i].promoted && g_live_anims[i].anim_url[0]) active++;
	}
	pthread_mutex_unlock(&g_anim_lock);
	pthread_mutex_lock(&g_diag_lock);
	out->active_anims = active;
	out->frames_presented = g_diag_total_frames;
	out->avg_decode_ms = g_diag_last_avg_decode_ms;
	out->avg_upload_ms = g_diag_last_avg_upload_ms;
	out->avg_present_delta_ms = g_diag_last_avg_present_delta_ms;
	out->avg_frame_delay_ms = g_diag_last_avg_frame_delay_ms;
	out->effective_fps = g_diag_last_fps;
	pthread_mutex_unlock(&g_diag_lock);
}

MediaHandle media_request_poster(const char *poster_url, const char *fallback_anim_url,
	MediaKind kind, int max_px, int prio) {
	MediaHandle h;
	memset(&h, 0, sizeof(h));
	const char *primary = (poster_url && poster_url[0]) ? poster_url : NULL;
	const char *fallback = (fallback_anim_url && fallback_anim_url[0]) ? fallback_anim_url : NULL;
	const char *key_url = primary ? primary : fallback;
	if (!key_url || !key_url[0]) return h;

	int target_px = poster_max_px_for_kind(kind, max_px);
	char key[544];
	snprintf(key, sizeof(key), "poster:%d:%s", target_px, key_url);
	uint64_t poster_hash = fnv1a64(key);

	struct ztd_raw_buf upload_raw;
	memset(&upload_raw, 0, sizeof(upload_raw));
	bool do_upload = false;
	uint32_t upload_gen = 0;
	uint64_t upload_frame_gen = 0;

	bool need_dl = false;
	char dl_url[640], dl_fb[640], dl_dst[768];
	dl_url[0] = dl_fb[0] = dl_dst[0] = '\0';
	struct media_job pending_dl;
	memset(&pending_dl, 0, sizeof(pending_dl));

	pthread_mutex_lock(&g_lock);
	int free_slot = -1;
	int found = -1;
	for (int i = 0; i < g_n_imgs; i++) {
		if (!g_imgs[i].key[0]) { if (free_slot < 0) free_slot = i; continue; }
		if (strcmp(g_imgs[i].key, key) == 0) { found = i; break; }
	}
	if (found >= 0) {
		g_imgs[found].last_used = g_tick++;
		g_imgs[found].frame_gen = g_frame_gen;
		if (g_imgs[found].tex) {
			if (gpu_tex_valid(g_imgs[found].tex)) {
				h.tex_id = g_imgs[found].tex;
				h.tex_w = g_imgs[found].tex_w;
				h.tex_h = g_imgs[found].tex_h;
				h.gen = g_imgs[found].gen;
				pthread_mutex_unlock(&g_lock);
				gpu_tex_touch(h.tex_id);
				return h;
			}
			g_imgs[found].tex = 0;
			g_imgs[found].tex_w = g_imgs[found].tex_h = 0;
			if (!g_imgs[found].pending && !g_imgs[found].raw.pixels && !g_imgs[found].failed) {
				pthread_mutex_unlock(&g_lock);
				bool disk_poster = poster_idx_has(poster_hash);
				struct media_job j;
				memset(&j, 0, sizeof(j));
				j.media_kind = kind;
				j.target_px = target_px;
				j.priority = prio;
				snprintf(j.key, sizeof(j.key), "%s", key);
				snprintf(j.b, sizeof(j.b), "%s", key_url);
				if (primary && fallback) snprintf(j.fallback_url, sizeof(j.fallback_url), "%s", fallback);
				if (disk_poster) {
					j.kind = JOB_POSTER_LOAD;
					pthread_mutex_lock(&g_lock);
					for (int i = 0; i < g_n_imgs; i++) {
						if (strcmp(g_imgs[i].key, key) == 0 && !g_imgs[i].pending && !g_imgs[i].tex) {
							if (enqueue_job_locked(&j)) g_imgs[i].pending = true;
							break;
						}
					}
					pthread_mutex_unlock(&g_lock);
				} else {
					cache_path_for_url(key_url, dl_dst, sizeof(dl_dst));
					j.kind = JOB_POSTER_EXTRACT;
					if (cache_file_exists(dl_dst)) {
						pthread_mutex_lock(&g_lock);
						for (int i = 0; i < g_n_imgs; i++) {
							if (strcmp(g_imgs[i].key, key) == 0 && !g_imgs[i].pending && !g_imgs[i].tex) {
								if (enqueue_job_locked(&j)) g_imgs[i].pending = true;
								break;
							}
						}
						pthread_mutex_unlock(&g_lock);
					} else {
						pthread_mutex_lock(&g_lock);
						for (int i = 0; i < g_n_imgs; i++) {
							if (strcmp(g_imgs[i].key, key) == 0 && !g_imgs[i].pending && !g_imgs[i].tex) {
								g_imgs[i].pending = true;
								need_dl = true;
								pending_dl = j;
								snprintf(dl_url, sizeof(dl_url), "%s", key_url);
								if (primary && fallback) snprintf(dl_fb, sizeof(dl_fb), "%s", fallback);
								break;
							}
						}
						pthread_mutex_unlock(&g_lock);
						if (need_dl && !dl_enqueue_with_fallback(dl_url, dl_dst, dl_fb[0] ? dl_fb : NULL, prio, &pending_dl)) {
							pthread_mutex_lock(&g_lock);
							mark_job_slot_pending_false_locked(&pending_dl);
							pthread_mutex_unlock(&g_lock);
						}
					}
				}
				return h;
			}
		} else if (!ztd_nav_in_transition() && g_imgs[found].raw.pixels && !g_imgs[found].uploading) {
			upload_raw = g_imgs[found].raw;
			sub_mem_locked(upload_raw.bytes);
			memset(&g_imgs[found].raw, 0, sizeof(g_imgs[found].raw));
			g_imgs[found].uploading = true;
			upload_gen = g_imgs[found].gen;
			upload_frame_gen = g_imgs[found].frame_gen;
			do_upload = true;
		}
		pthread_mutex_unlock(&g_lock);
	} else {
		pthread_mutex_unlock(&g_lock);
		bool disk_poster = poster_idx_has(poster_hash);
		bool src_on_disk = false;
		if (!disk_poster) {
			cache_path_for_url(key_url, dl_dst, sizeof(dl_dst));
			src_on_disk = cache_file_exists(dl_dst);
		}
		gpu_tex_t evict_tex = 0;
		pthread_mutex_lock(&g_lock);
		/* Re-check in case another call raced */
		int recheck = -1;
		for (int i = 0; i < g_n_imgs; i++) {
			if (!g_imgs[i].key[0]) { if (free_slot < 0) free_slot = i; continue; }
			if (strcmp(g_imgs[i].key, key) == 0) { recheck = i; break; }
		}
		if (recheck < 0) {
			int slot = free_slot;
			if (slot < 0 && g_n_imgs < MAX_IMG_CACHE) slot = g_n_imgs++;
			if (slot < 0) {
				uint64_t best_t = UINT64_MAX;
				for (int i = 0; i < g_n_imgs; i++) {
					if (!g_imgs[i].pending && !g_imgs[i].uploading && g_imgs[i].last_used < best_t) {
						best_t = g_imgs[i].last_used;
						slot = i;
					}
				}
			}
			if (slot >= 0) {
				struct media_job j;
				memset(&j, 0, sizeof(j));
				j.media_kind = kind;
				j.target_px = target_px;
				j.priority = prio;
				snprintf(j.key, sizeof(j.key), "%s", key);
				snprintf(j.b, sizeof(j.b), "%s", key_url);
				if (primary && fallback) snprintf(j.fallback_url, sizeof(j.fallback_url), "%s", fallback);
				bool queued = false;
				if (disk_poster) {
					j.kind = JOB_POSTER_LOAD;
					queued = enqueue_job_locked(&j);
				} else if (src_on_disk) {
					j.kind = JOB_POSTER_EXTRACT;
					queued = enqueue_job_locked(&j);
				} else {
					j.kind = JOB_POSTER_EXTRACT;
					pending_dl = j;
					snprintf(dl_url, sizeof(dl_url), "%s", key_url);
					if (primary && fallback) snprintf(dl_fb, sizeof(dl_fb), "%s", fallback);
					need_dl = true;
					queued = true;
				}
				if (queued) {
					if (g_imgs[slot].raw.pixels) {
						sub_mem_locked(g_imgs[slot].raw.bytes);
						raw_buf_free(&g_imgs[slot].raw);
					}
					evict_tex = g_imgs[slot].tex;
					memset(&g_imgs[slot], 0, sizeof(g_imgs[slot]));
					snprintf(g_imgs[slot].key, sizeof(g_imgs[slot].key), "%s", key);
					snprintf(g_imgs[slot].url, sizeof(g_imgs[slot].url), "%s", key_url);
					g_imgs[slot].max_px = target_px;
					g_imgs[slot].gen = atomic_fetch_add_explicit(&g_media_gen_seq, 1, memory_order_acq_rel) + 1u;
					g_imgs[slot].pending = true;
					g_imgs[slot].last_used = g_tick++;
					g_imgs[slot].frame_gen = g_frame_gen;
				}
			}
		}
		pthread_mutex_unlock(&g_lock);
		if (evict_tex) gpu_queue_free_tex(evict_tex);
		if (need_dl && !dl_enqueue_with_fallback(dl_url, dl_dst, dl_fb[0] ? dl_fb : NULL, prio, &pending_dl)) {
			pthread_mutex_lock(&g_lock);
			mark_job_slot_pending_false_locked(&pending_dl);
			pthread_mutex_unlock(&g_lock);
		}
		return h;
	}

	if (do_upload) {
		struct media_gpu_op op;
		memset(&op, 0, sizeof(op));
		op.kind = GPU_OP_UPLOAD_IMG;
		snprintf(op.key, sizeof(op.key), "%s", key);
		op.expected_gen = upload_gen;
		op.frame_gen = upload_frame_gen;
		op.raw = upload_raw;
		if (!gpu_queue_push(&op)) {
			pthread_mutex_lock(&g_lock);
			for (int i = 0; i < g_n_imgs; i++) {
				if (strcmp(g_imgs[i].key, key) == 0 && g_imgs[i].gen == upload_gen) {
					g_imgs[i].raw = upload_raw;
					g_mem_bytes += upload_raw.bytes;
					g_imgs[i].uploading = false;
					memset(&upload_raw, 0, sizeof(upload_raw));
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			raw_buf_free(&upload_raw);
		}
	}
	return h;
}

bool media_promote_animated(const char *anim_url, MediaKind kind, int max_px) {
	if (!anim_url || !anim_url[0]) return false;
	int target_px = live_anim_max_px_for_kind(kind, max_px);
	uint64_t now_ms = media_mono_ms();

	char dst[768];
	cache_path_for_url(anim_url, dst, sizeof(dst));
	bool on_disk = cache_file_exists(dst);

	bool need_dl = false;
	bool ready_tex = false;
	gpu_tex_t evict_tex = 0;
	struct ztd_raw_buf retire_bufs[2];
	memset(retire_bufs, 0, sizeof(retire_bufs));
	int n_retire = 0;

	pthread_mutex_lock(&g_anim_lock);
	int found = -1;
	int free_slot = -1;
	for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
		if (!g_live_anims[i].anim_url[0]) {
			if (free_slot < 0) free_slot = i;
			continue;
		}
		if (strcmp(g_live_anims[i].anim_url, anim_url) == 0) {
			found = i;
			break;
		}
	}
	if (found >= 0) {
		struct live_anim_slot *s = &g_live_anims[found];
		s->promoted = true;
		s->last_touch_ms = now_ms;
		if (on_disk && !s->disk_path[0]) {
			snprintf(s->disk_path, sizeof(s->disk_path), "%s", dst);
			s->downloading = false;
			s->download_failed = false;
		} else if (!on_disk && !s->disk_path[0] && !s->downloading && !s->download_failed) {
			s->downloading = true;
			need_dl = true;
		}
		ready_tex = (s->tex != 0 && s->has_presented);
		pthread_cond_signal(&g_anim_cond);
		pthread_mutex_unlock(&g_anim_lock);
		if (need_dl) {
			struct media_job dj;
			memset(&dj, 0, sizeof(dj));
			dj.kind = JOB_ANIM_DL_ONLY;
			dj.media_kind = kind;
			dj.target_px = target_px;
			dj.priority = 0;
			snprintf(dj.b, sizeof(dj.b), "%s", anim_url);
			snprintf(dj.key, sizeof(dj.key), "animdl:%s", anim_url);
			if (!dl_enqueue_with_fallback(anim_url, dst, NULL, 0, &dj)) {
				anim_dl_complete(anim_url, NULL, false);
			}
		}
		return ready_tex;
	}

	int slot = free_slot;
	if (slot < 0) {
		uint64_t best_t = UINT64_MAX;
		for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
			if (!g_live_anims[i].promoted && g_live_anims[i].last_touch_ms < best_t) {
				best_t = g_live_anims[i].last_touch_ms;
				slot = i;
			}
		}
	}
	if (slot < 0) {
		uint64_t best_t = UINT64_MAX;
		for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
			if (g_live_anims[i].last_touch_ms < best_t) {
				best_t = g_live_anims[i].last_touch_ms;
				slot = i;
			}
		}
	}
	if (slot >= 0) {
		struct live_anim_slot *s = &g_live_anims[slot];
		evict_tex = s->tex;
		for (int b = 0; b < 2; b++) {
			if (s->in_flight_idx != b && s->uploading_idx != b && s->buf[b].pixels) {
				retire_bufs[n_retire++] = s->buf[b];
			}
		}
		memset(s, 0, sizeof(*s));
		snprintf(s->anim_url, sizeof(s->anim_url), "%s", anim_url);
		s->kind = kind;
		s->max_px = target_px;
		s->slot_gen = ++g_live_slot_gen_seq;
		s->promoted = true;
		s->in_flight_idx = -1;
		s->uploading_idx = -1;
		s->last_touch_ms = now_ms;
		if (on_disk) {
			snprintf(s->disk_path, sizeof(s->disk_path), "%s", dst);
		} else {
			s->downloading = true;
			need_dl = true;
		}
		pthread_cond_signal(&g_anim_cond);
	}
	pthread_mutex_unlock(&g_anim_lock);

	if (evict_tex) gpu_queue_free_tex(evict_tex);
	for (int i = 0; i < n_retire; i++) raw_buf_free(&retire_bufs[i]);
	if (need_dl) {
		struct media_job dj;
		memset(&dj, 0, sizeof(dj));
		dj.kind = JOB_ANIM_DL_ONLY;
		dj.media_kind = kind;
		dj.target_px = target_px;
		dj.priority = 0;
		snprintf(dj.b, sizeof(dj.b), "%s", anim_url);
		snprintf(dj.key, sizeof(dj.key), "animdl:%s", anim_url);
		if (!dl_enqueue_with_fallback(anim_url, dst, NULL, 0, &dj)) {
			anim_dl_complete(anim_url, NULL, false);
		}
	}
	return false;
}

void media_demote_animated(const char *anim_url) {
	if (!anim_url || !anim_url[0]) return;
	bool changed = false;
	pthread_mutex_lock(&g_anim_lock);
	for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
		if (g_live_anims[i].promoted && strcmp(g_live_anims[i].anim_url, anim_url) == 0) {
			g_live_anims[i].promoted = false;
			changed = true;
		}
	}
	if (changed) pthread_cond_signal(&g_anim_cond);
	pthread_mutex_unlock(&g_anim_lock);
}

void media_demote_all_except(const char *const *keep_urls, int count) {
	bool changed = false;
	pthread_mutex_lock(&g_anim_lock);
	for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
		struct live_anim_slot *s = &g_live_anims[i];
		if (!s->promoted || !s->anim_url[0]) continue;
		bool keep = false;
		if (keep_urls && count > 0) {
			for (int k = 0; k < count; k++) {
				if (keep_urls[k] && keep_urls[k][0] && strcmp(s->anim_url, keep_urls[k]) == 0) {
					keep = true;
					break;
				}
			}
		}
		if (!keep) {
			s->promoted = false;
			changed = true;
		}
	}
	if (changed) pthread_cond_signal(&g_anim_cond);
	pthread_mutex_unlock(&g_anim_lock);
}

bool media_get_animated_handle(const char *anim_url, MediaHandle *out) {
	if (!anim_url || !anim_url[0] || !out) return false;
	memset(out, 0, sizeof(*out));
	gpu_tex_t tex = 0;
	int fw = 0, fh = 0;
	uint32_t gen = 0;
	uint64_t now_ms = media_mono_ms();
	pthread_mutex_lock(&g_anim_lock);
	for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
		struct live_anim_slot *s = &g_live_anims[i];
		if (s->anim_url[0] && strcmp(s->anim_url, anim_url) == 0 && s->tex && s->has_presented) {
			tex = s->tex;
			fw = s->tex_w;
			fh = s->tex_h;
			gen = s->gen;
			s->last_touch_ms = now_ms;
			break;
		}
	}
	pthread_mutex_unlock(&g_anim_lock);
	if (!tex || !gpu_tex_valid(tex)) return false;
	gpu_tex_touch(tex);
	out->tex_id = tex;
	out->tex_w = fw;
	out->tex_h = fh;
	out->gen = gen;
	return true;
}

void media_shutdown_gpu(void) {
	gpu_tex_t to_free[MAX_IMG_CACHE + MAX_THUMB_CACHE + MAX_ANIM_CACHE + MAX_LIVE_ANIMS + 1];
	int nf = 0;

	pthread_mutex_lock(&g_anim_lock);
	for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
		if (g_live_anims[i].tex) {
			to_free[nf++] = g_live_anims[i].tex;
			g_live_anims[i].tex = 0;
			g_live_anims[i].tex_w = g_live_anims[i].tex_h = g_live_anims[i].tex_fmt = 0;
			g_live_anims[i].has_presented = false;
		}
	}
	pthread_mutex_unlock(&g_anim_lock);

	pthread_mutex_lock(&g_lock);
	if (g_av_atlas_tex) {
		to_free[nf++] = g_av_atlas_tex;
		g_av_atlas_tex = 0;
	}
	memset(g_av_slots, 0, sizeof(g_av_slots));
	for (int i = 0; i < g_n_imgs; i++) {
		if (g_imgs[i].tex) { to_free[nf++] = g_imgs[i].tex; g_imgs[i].tex = 0; g_imgs[i].tex_w = g_imgs[i].tex_h = 0; }
	}
	for (int i = 0; i < g_n_thumbs; i++) {
		if (g_thumbs[i].tex) { to_free[nf++] = g_thumbs[i].tex; g_thumbs[i].tex = 0; g_thumbs[i].tex_w = g_thumbs[i].tex_h = 0; }
	}
	for (int i = 0; i < g_n_anims; i++) {
		if (g_anims[i].anim.tex) { to_free[nf++] = g_anims[i].anim.tex; g_anims[i].anim.tex = 0; }
	}
	pthread_mutex_unlock(&g_lock);

	for (int i = 0; i < nf; i++) gpu_queue_free_tex(to_free[i]);
	media_gpu_pump_budgeted(0, 0);
}

void media_shutdown(void) {
	pthread_mutex_lock(&g_anim_lock);
	atomic_store_explicit(&g_anim_stop, true, memory_order_release);
	bool anim_run = g_anim_running;
	g_anim_running = false;
	pthread_cond_broadcast(&g_anim_cond);
	pthread_mutex_unlock(&g_anim_lock);

	pthread_mutex_lock(&g_lock);
	atomic_store_explicit(&g_stop, true, memory_order_release);
	pthread_cond_broadcast(&g_cond);
	bool run = g_running;
	g_running = false;
	pthread_mutex_unlock(&g_lock);

	pthread_mutex_lock(&g_dl_lock);
	bool dl_run = g_dl_running;
	g_dl_running = false;
	g_dl_q_count = 0;
	pthread_cond_broadcast(&g_dl_cond);
	pthread_mutex_unlock(&g_dl_lock);

	if (anim_run) {
		pthread_join(g_anim_thread, NULL);
	}
	if (dl_run) {
		pthread_join(g_dl_thread, NULL);
	}
	if (run) {
		for (int i = 0; i < MEDIA_WORKERS; i++) pthread_join(g_workers[i], NULL);
	}
	media_shutdown_gpu();
	pthread_mutex_lock(&g_anim_lock);
	for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
		raw_buf_free(&g_live_anims[i].buf[0]);
		raw_buf_free(&g_live_anims[i].buf[1]);
	}
	memset(g_live_anims, 0, sizeof(g_live_anims));
	pthread_mutex_unlock(&g_anim_lock);
	if (g_anim_wake_efd >= 0) {
		close(g_anim_wake_efd);
		g_anim_wake_efd = -1;
	}
	pthread_mutex_lock(&g_gpu_q_lock);
	while (g_gpu_q_count > 0) {
		struct media_gpu_op op = g_gpu_q[g_gpu_q_head];
		g_gpu_q_head = (g_gpu_q_head + 1) % MAX_GPU_OP_QUEUE;
		g_gpu_q_count--;
		if (op.kind == GPU_OP_FREE_TEX && op.tex) gpu_tex_free(op.tex);
		raw_buf_free(&op.raw);
	}
	pthread_mutex_unlock(&g_gpu_q_lock);
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < g_n_avatars; i++) raw_buf_free(&g_avatars[i].raw);
	for (int i = 0; i < g_n_imgs; i++) raw_buf_free(&g_imgs[i].raw);
	for (int i = 0; i < g_n_anims; i++) raw_buf_free(&g_anims[i].raw);
	for (int i = 0; i < g_n_thumbs; i++) raw_buf_free(&g_thumbs[i].raw);
	memset(g_avatars, 0, sizeof(g_avatars));
	memset(g_imgs, 0, sizeof(g_imgs));
	memset(g_anims, 0, sizeof(g_anims));
	memset(g_thumbs, 0, sizeof(g_thumbs));
	g_n_avatars = g_n_imgs = g_n_anims = g_n_thumbs = 0;
	g_n_vis_anim_keys = 0;
	memset(g_vis_anim_keys, 0, sizeof(g_vis_anim_keys));
	g_mem_bytes = 0;
	pthread_mutex_unlock(&g_lock);
	malloc_trim(0);
}

static bool anim_key_matches_visible_locked(const char *entry_key) {
	if (!entry_key || !entry_key[0] || g_n_vis_anim_keys <= 0) return false;
	const char *tail = NULL;
	const char *c1 = strchr(entry_key, ':');
	if (c1) {
		const char *c2 = strchr(c1 + 1, ':');
		if (c2 && c2[1]) tail = c2 + 1;
	}
	for (int i = 0; i < g_n_vis_anim_keys; i++) {
		if (strcmp(entry_key, g_vis_anim_keys[i]) == 0) return true;
		if (tail && strcmp(tail, g_vis_anim_keys[i]) == 0) return true;
	}
	return false;
}

void media_set_visible_anim_keys(const char *const *keys, int count) {
	gpu_tex_t to_free[MAX_ANIM_CACHE];
	int nf = 0;
	bool freed_cpu = false;

	pthread_mutex_lock(&g_lock);
	g_n_vis_anim_keys = 0;
	if (keys && count > 0) {
		for (int i = 0; i < count && g_n_vis_anim_keys < MAX_VISIBLE_ANIM_KEYS; i++) {
			if (!keys[i] || !keys[i][0]) continue;
			snprintf(g_vis_anim_keys[g_n_vis_anim_keys], sizeof(g_vis_anim_keys[0]), "%s", keys[i]);
			g_n_vis_anim_keys++;
		}
	}
	int active = 0;
	for (int i = 0; i < g_n_anims; i++) {
		if (!g_anims[i].key[0]) continue;
		if (anim_key_matches_visible_locked(g_anims[i].key)) {
			g_anims[i].offscreen_misses = 0;
			g_anims[i].frame_gen = g_frame_gen;
		} else {
			g_anims[i].offscreen_misses++;
		}
		if (g_anims[i].raw.pixels || g_anims[i].anim.tex) active++;
	}
	for (int i = 0; i < g_n_anims; i++) {
		if (g_anims[i].pending || g_anims[i].uploading) continue;
		if (!(g_anims[i].raw.pixels || g_anims[i].anim.tex)) continue;
		if (g_anims[i].offscreen_misses > 1) {
			if (g_anims[i].raw.pixels) {
				sub_mem_locked(g_anims[i].raw.bytes);
				raw_buf_free(&g_anims[i].raw);
				freed_cpu = true;
			}
			if (g_anims[i].anim.tex && nf < MAX_ANIM_CACHE) {
				to_free[nf++] = g_anims[i].anim.tex;
				g_anims[i].anim.tex = 0;
			}
			memset(&g_anims[i].anim, 0, sizeof(g_anims[i].anim));
			g_anims[i].offscreen_misses = 0;
			g_anims[i].failed = false;
			g_anims[i].key[0] = '\0';
			active--;
		}
	}
	while (active > SOFT_ANIM_BUDGET) {
		int victim = -1;
		uint64_t best_t = UINT64_MAX;
		for (int i = 0; i < g_n_anims; i++) {
			if (g_anims[i].pending || g_anims[i].uploading) continue;
			if (!(g_anims[i].raw.pixels || g_anims[i].anim.tex)) continue;
			if (g_anims[i].offscreen_misses < 1) continue;
			if (g_anims[i].last_used < best_t) {
				best_t = g_anims[i].last_used;
				victim = i;
			}
		}
		if (victim < 0) break;
		if (g_anims[victim].raw.pixels) {
			sub_mem_locked(g_anims[victim].raw.bytes);
			raw_buf_free(&g_anims[victim].raw);
			freed_cpu = true;
		}
		if (g_anims[victim].anim.tex && nf < MAX_ANIM_CACHE) {
			to_free[nf++] = g_anims[victim].anim.tex;
			g_anims[victim].anim.tex = 0;
		}
		memset(&g_anims[victim].anim, 0, sizeof(g_anims[victim].anim));
		g_anims[victim].offscreen_misses = 0;
		g_anims[victim].failed = false;
		g_anims[victim].key[0] = '\0';
		active--;
	}
	pthread_mutex_unlock(&g_lock);
	for (int i = 0; i < nf; i++) gpu_tex_free(to_free[i]);
	if (freed_cpu) malloc_trim(0);
}

void media_evict_offscreen_anims(uint64_t active_frame_gen) {
	gpu_tex_t to_free[MAX_ANIM_CACHE];
	int nf = 0;
	bool freed_cpu = false;
	pthread_mutex_lock(&g_lock);
	uint64_t prev = g_frame_gen;
	for (int i = 0; i < g_n_anims; i++) {
		if (g_anims[i].pending || g_anims[i].uploading) continue;
		if (!(g_anims[i].raw.pixels || g_anims[i].anim.tex)) continue;
		bool vis = (g_n_vis_anim_keys > 0) && anim_key_matches_visible_locked(g_anims[i].key);
		bool evict = vis ? false : (g_anims[i].frame_gen < prev || (g_n_vis_anim_keys > 0 && g_anims[i].offscreen_misses > 1));
		if (evict) {
			if (g_anims[i].raw.pixels) {
				sub_mem_locked(g_anims[i].raw.bytes);
				raw_buf_free(&g_anims[i].raw);
				freed_cpu = true;
			}
			if (g_anims[i].anim.tex && nf < MAX_ANIM_CACHE) {
				to_free[nf++] = g_anims[i].anim.tex;
				g_anims[i].anim.tex = 0;
			}
			memset(&g_anims[i].anim, 0, sizeof(g_anims[i].anim));
			g_anims[i].offscreen_misses = 0;
			g_anims[i].failed = false;
			g_anims[i].key[0] = '\0';
		}
	}
	g_frame_gen = active_frame_gen;
	pthread_mutex_unlock(&g_lock);
	for (int i = 0; i < nf; i++) gpu_tex_free(to_free[i]);
	if (freed_cpu) malloc_trim(0);
}

void media_trim_idle_pool(void) {
	gpu_tex_t to_free[MAX_IMG_CACHE + MAX_THUMB_CACHE + MAX_ANIM_CACHE + MAX_LIVE_ANIMS];
	int nf = 0;
	struct ztd_raw_buf live_bufs[MAX_LIVE_ANIMS * 2];
	int n_live_bufs = 0;
	bool freed_cpu = false;
	bool wake_anim = false;

	/* Release non-visible live_anim_slot textures/buffers and trigger idle decoder close.
	 * Disk poster cache is kept completely intact for instant reopen. */
	pthread_mutex_lock(&g_anim_lock);
	for (int i = 0; i < MAX_LIVE_ANIMS; i++) {
		struct live_anim_slot *s = &g_live_anims[i];
		if (s->promoted) continue;
		if (s->in_flight_idx >= 0 || s->uploading_idx >= 0) continue;
		if (s->tex) {
			to_free[nf++] = s->tex;
			s->tex = 0;
			s->tex_w = s->tex_h = s->tex_fmt = 0;
			s->has_presented = false;
		}
		s->ready[0] = s->ready[1] = false;
		for (int b = 0; b < 2; b++) {
			if (s->buf[b].pixels) {
				live_bufs[n_live_bufs++] = s->buf[b];
				memset(&s->buf[b], 0, sizeof(s->buf[b]));
				freed_cpu = true;
			}
		}
		if (s->slot_gen != 0) {
			s->slot_gen = ++g_live_slot_gen_seq;
			wake_anim = true;
		}
		if (!g_anim_running && g_live_decs[i].dec_kind != LIVE_DEC_NONE) {
			live_dec_close(&g_live_decs[i]);
		}
	}
	if (wake_anim) pthread_cond_signal(&g_anim_cond);
	pthread_mutex_unlock(&g_anim_lock);

	pthread_mutex_lock(&g_lock);
	uint64_t cur_gen = g_frame_gen;
	for (int i = 0; i < g_n_avatars; i++) {
		if (g_avatars[i].raw.pixels) {
			sub_mem_locked(g_avatars[i].raw.bytes);
			raw_buf_free(&g_avatars[i].raw);
			if (!g_avatars[i].pending) g_avatars[i].key[0] = '\0';
			freed_cpu = true;
		}
	}
	for (int i = 0; i < g_n_imgs; i++) {
		if (g_imgs[i].raw.pixels) {
			sub_mem_locked(g_imgs[i].raw.bytes);
			raw_buf_free(&g_imgs[i].raw);
			freed_cpu = true;
		}
		bool vis = (cur_gen > 0 && g_imgs[i].frame_gen >= cur_gen);
		if (!vis && g_imgs[i].tex && !g_imgs[i].uploading) {
			to_free[nf++] = g_imgs[i].tex;
			g_imgs[i].tex = 0;
			g_imgs[i].tex_w = g_imgs[i].tex_h = 0;
		}
		if (!g_imgs[i].tex && !g_imgs[i].pending && !g_imgs[i].uploading && !g_imgs[i].failed) {
			g_imgs[i].key[0] = '\0';
		}
	}
	for (int i = 0; i < g_n_thumbs; i++) {
		if (g_thumbs[i].raw.pixels) {
			sub_mem_locked(g_thumbs[i].raw.bytes);
			raw_buf_free(&g_thumbs[i].raw);
			freed_cpu = true;
		}
		bool vis = (cur_gen > 0 && g_thumbs[i].frame_gen >= cur_gen);
		if (!vis && g_thumbs[i].tex && !g_thumbs[i].uploading) {
			to_free[nf++] = g_thumbs[i].tex;
			g_thumbs[i].tex = 0;
			g_thumbs[i].tex_w = g_thumbs[i].tex_h = 0;
		}
		if (!g_thumbs[i].tex && !g_thumbs[i].pending && !g_thumbs[i].uploading && !g_thumbs[i].failed) {
			g_thumbs[i].key[0] = '\0';
		}
	}
	for (int i = 0; i < g_n_anims; i++) {
		if (g_anims[i].raw.pixels) {
			sub_mem_locked(g_anims[i].raw.bytes);
			raw_buf_free(&g_anims[i].raw);
			freed_cpu = true;
		}
		bool vis = (g_n_vis_anim_keys > 0 && anim_key_matches_visible_locked(g_anims[i].key)) ||
		           (cur_gen > 0 && g_anims[i].frame_gen >= cur_gen);
		if (!vis && g_anims[i].anim.tex && !g_anims[i].uploading) {
			to_free[nf++] = g_anims[i].anim.tex;
			g_anims[i].anim.tex = 0;
			memset(&g_anims[i].anim, 0, sizeof(g_anims[i].anim));
		}
		if (!g_anims[i].anim.tex && !g_anims[i].pending && !g_anims[i].uploading && !g_anims[i].failed) {
			g_anims[i].offscreen_misses = 0;
			g_anims[i].key[0] = '\0';
		}
	}
	pthread_mutex_unlock(&g_lock);

	for (int i = 0; i < n_live_bufs; i++) raw_buf_free(&live_bufs[i]);
	for (int i = 0; i < nf; i++) gpu_tex_free(to_free[i]);
	if (freed_cpu) malloc_trim(0);
}

void media_trim_idle(void) {
	media_trim_idle_pool();
	memset(g_neg_cache, 0, sizeof(g_neg_cache));
	atomic_store_explicit(&g_dl_trim_req, true, memory_order_release);
	pthread_mutex_lock(&g_dl_lock);
	pthread_cond_broadcast(&g_dl_cond);
	pthread_mutex_unlock(&g_dl_lock);
	media_gpu_pump_main_thread();
	gpu_batch_trim_idle(4u * 1024u * 1024u);
	malloc_trim(0);
}

static void fill_avatar_uv(int slot, float uv_out[4]) {
	int sx = (slot % AV_ATLAS_COLS) * AV_ATLAS_SLOT_PX;
	int sy = (slot / AV_ATLAS_COLS) * AV_ATLAS_SLOT_PX;
	uv_out[0] = ((float)sx + 0.5f) / (float)AV_ATLAS_W;
	uv_out[1] = ((float)sy + 0.5f) / (float)AV_ATLAS_H;
	uv_out[2] = ((float)(sx + AV_ATLAS_SLOT_PX) - 0.5f) / (float)AV_ATLAS_W;
	uv_out[3] = ((float)(sy + AV_ATLAS_SLOT_PX) - 0.5f) / (float)AV_ATLAS_H;
}

gpu_tex_t media_avatar_tex(const char *kind, const char *id, const char *hash, float uv_out[4]) {
	if (!kind || !id || !id[0] || !hash || !hash[0]) return 0;
	char key[160];
	snprintf(key, sizeof(key), "%s:%s:%s", kind, id, hash);

	if (g_av_atlas_tex && gpu_tex_valid(g_av_atlas_tex)) {
		for (int i = 0; i < AV_ATLAS_SLOTS; i++) {
			if (g_av_slots[i].used && strcmp(g_av_slots[i].key, key) == 0) {
				g_av_slots[i].last_used = ++g_av_tick;
				g_av_slots[i].used_frame = g_frame_gen;
				if (uv_out) fill_avatar_uv(i, uv_out);
				return g_av_atlas_tex;
			}
		}
	} else if (g_av_atlas_tex) {
		g_av_atlas_tex = 0;
		memset(g_av_slots, 0, sizeof(g_av_slots));
	}

	struct ztd_raw_buf upload_raw;
	memset(&upload_raw, 0, sizeof(upload_raw));
	bool do_upload = false;

	struct media_job pending_dl;
	char dl_url[640], dl_dst[768];
	bool need_dl = false;
	bool on_disk = false;
	dl_url[0] = '\0';
	dl_dst[0] = '\0';
	{
		char av_dir[512];
		platform_avatar_dir(av_dir, sizeof(av_dir));
		int pn = snprintf(dl_dst, sizeof(dl_dst), "%s/%s_%s_%s.png", av_dir, kind, id, hash);
		on_disk = (pn > 0 && (size_t)pn < sizeof(dl_dst) && cache_file_exists(dl_dst));
		if (!on_disk) snprintf(dl_url, sizeof(dl_url), "https://cdn.discordapp.com/%s/%s/%s.png?size=64", kind, id, hash);
	}

	pthread_mutex_lock(&g_lock);
	int free_slot = -1;
	int found = -1;
	for (int i = 0; i < g_n_avatars; i++) {
		if (!g_avatars[i].key[0]) { if (free_slot < 0) free_slot = i; continue; }
		if (strcmp(g_avatars[i].key, key) == 0) { found = i; break; }
	}
	if (found >= 0) {
		g_avatars[found].last_used = g_tick++;
		if (g_avatars[found].raw.pixels && gpu_batch_can_upload()) {
			upload_raw = g_avatars[found].raw;
			sub_mem_locked(upload_raw.bytes);
			memset(&g_avatars[found], 0, sizeof(g_avatars[found]));
			do_upload = true;
		}
		pthread_mutex_unlock(&g_lock);
	} else {
		int slot = free_slot;
		if (slot < 0 && g_n_avatars < MAX_AVATAR_CACHE) slot = g_n_avatars++;
		if (slot < 0) {
			uint64_t best_t = UINT64_MAX;
			for (int i = 0; i < g_n_avatars; i++) {
				if (!g_avatars[i].pending && g_avatars[i].last_used < best_t) {
					best_t = g_avatars[i].last_used;
					slot = i;
				}
			}
		}
		if (slot >= 0) {
			struct media_job j;
			memset(&j, 0, sizeof(j));
			j.kind = JOB_AVATAR;
			snprintf(j.a, sizeof(j.a), "%s", kind);
			snprintf(j.b, sizeof(j.b), "%s", id);
			snprintf(j.c, sizeof(j.c), "%s", hash);
			snprintf(j.key, sizeof(j.key), "%s", key);
			bool queued = false;
			if (on_disk) {
				queued = enqueue_job_locked(&j);
			} else {
				pending_dl = j;
				need_dl = true;
				queued = true;
			}
			if (queued) {
				if (g_avatars[slot].raw.pixels) {
					sub_mem_locked(g_avatars[slot].raw.bytes);
					raw_buf_free(&g_avatars[slot].raw);
				}
				memset(&g_avatars[slot], 0, sizeof(g_avatars[slot]));
				snprintf(g_avatars[slot].key, sizeof(g_avatars[slot].key), "%s", key);
				g_avatars[slot].pending = true;
				g_avatars[slot].last_used = g_tick++;
			}
		}
		pthread_mutex_unlock(&g_lock);
		if (need_dl && !dl_enqueue(dl_url, dl_dst, 20, &pending_dl)) {
			pthread_mutex_lock(&g_lock);
			mark_job_slot_pending_false_locked(&pending_dl);
			pthread_mutex_unlock(&g_lock);
		}
		return 0;
	}

	if (!do_upload) return 0;

	if (!g_av_atlas_tex) {
		g_av_atlas_tex = gpu_tex_create(AV_ATLAS_W, AV_ATLAS_H, GPU_FMT_RGBA8);
		if (g_av_atlas_tex) gpu_tex_pin(g_av_atlas_tex, true);
	}
	if (!g_av_atlas_tex) {
		raw_buf_free(&upload_raw);
		return 0;
	}

	int slot = -1;
	uint64_t oldest = UINT64_MAX;
	int oldest_slot = -1;
	for (int i = 0; i < AV_ATLAS_SLOTS; i++) {
		if (!g_av_slots[i].used) { slot = i; break; }
		if (g_av_slots[i].used_frame != g_frame_gen && g_av_slots[i].last_used < oldest) {
			oldest = g_av_slots[i].last_used;
			oldest_slot = i;
		}
	}
	if (slot < 0) slot = oldest_slot;
	if (slot < 0) {
		raw_buf_free(&upload_raw);
		return 0;
	}

	int sx = (slot % AV_ATLAS_COLS) * AV_ATLAS_SLOT_PX;
	int sy = (slot / AV_ATLAS_COLS) * AV_ATLAS_SLOT_PX;
	bool ok = gpu_tex_upload_subrect_noflush(g_av_atlas_tex, sx, sy,
		AV_ATLAS_SLOT_PX, AV_ATLAS_SLOT_PX, GPU_FMT_RGBA8, upload_raw.pixels, upload_raw.stride, false);
	raw_buf_free(&upload_raw);
	if (!ok) return 0;

	snprintf(g_av_slots[slot].key, sizeof(g_av_slots[slot].key), "%s", key);
	g_av_slots[slot].last_used = ++g_av_tick;
	g_av_slots[slot].used_frame = g_frame_gen;
	g_av_slots[slot].used = true;
	if (uv_out) fill_avatar_uv(slot, uv_out);
	return g_av_atlas_tex;
}

void ui_gpu_avatar(const char *kind, const char *id, const char *hash, const char *name,
	double x, double y, double sz, const char *status_or_null, uint32_t bg_rgb) {
	float uv[4];
	gpu_tex_t tex = media_avatar_tex(kind, id, hash, uv);
	if (tex) {
		gpu_batch_avatar_quad(tex, uv[0], uv[1], uv[2], uv[3], x, y, sz, status_or_null != NULL, 1.0f);
	} else {
		gpu_batch_sdf_circle(x + sz * 0.5, y + sz * 0.5, sz * 0.5, 0.0, zmc.accent, 1.0f);
		char init[8];
		utf8_first_initial(name, init);
		gpu_text_draw_str_centred(init, ZTD_FONT_SEMILIGHT, sz * 0.44, x + sz * 0.5, y + sz * 0.23, 0xFFFFFFu, 1.0f);
	}
	if (status_or_null && status_or_null[0]) {
		gpu_batch_status_badge(status_or_null, x, y, sz, bg_rgb);
	}
}

static struct media_handle img_cache_handle(struct img_entry *arr, int *count, int cap, enum media_job_kind kind,
	const char *key, const char *path_or_url, int max_px, int priority) {
	struct media_handle h;
	memset(&h, 0, sizeof(h));
	struct ztd_raw_buf upload_raw;
	memset(&upload_raw, 0, sizeof(upload_raw));
	bool do_upload = false;
	uint32_t upload_gen = 0;
	uint64_t upload_frame_gen = 0;

	char dl_dst[768];
	dl_dst[0] = '\0';
	bool on_disk = true;
	if (kind != JOB_LOCAL_THUMB) {
		cache_path_for_url(path_or_url, dl_dst, sizeof(dl_dst));
		on_disk = cache_file_exists(dl_dst);
	}
	struct media_job pending_dl;
	bool need_dl = false;

	pthread_mutex_lock(&g_lock);
	int free_slot = -1;
	int found = -1;
	for (int i = 0; i < *count; i++) {
		if (!arr[i].key[0]) { if (free_slot < 0) free_slot = i; continue; }
		if (strcmp(arr[i].key, key) == 0) { found = i; break; }
	}
	if (found >= 0) {
		arr[found].last_used = g_tick++;
		arr[found].frame_gen = g_frame_gen;
		if (arr[found].tex) {
			if (gpu_tex_valid(arr[found].tex)) {
				h.tex_id = arr[found].tex;
				h.tex_w = arr[found].tex_w;
				h.tex_h = arr[found].tex_h;
				h.gen = arr[found].gen;
				pthread_mutex_unlock(&g_lock);
				gpu_tex_touch(h.tex_id);
				return h;
			}
			arr[found].tex = 0;
			arr[found].tex_w = arr[found].tex_h = 0;
			if (!arr[found].pending && !arr[found].raw.pixels && !arr[found].failed) {
				struct media_job j;
				memset(&j, 0, sizeof(j));
				j.kind = kind;
				snprintf(j.b, sizeof(j.b), "%s", path_or_url);
				snprintf(j.key, sizeof(j.key), "%s", key);
				j.target_px = max_px;
				j.priority = priority;
				if (on_disk) {
					if (enqueue_job_locked(&j)) arr[found].pending = true;
				} else {
					pending_dl = j;
					need_dl = true;
					arr[found].pending = true;
				}
			}
		} else if (!ztd_nav_in_transition() && arr[found].raw.pixels && !arr[found].uploading) {
			upload_raw = arr[found].raw;
			sub_mem_locked(upload_raw.bytes);
			memset(&arr[found].raw, 0, sizeof(arr[found].raw));
			arr[found].uploading = true;
			upload_gen = arr[found].gen;
			upload_frame_gen = arr[found].frame_gen;
			do_upload = true;
		}
		pthread_mutex_unlock(&g_lock);
		if (need_dl && !dl_enqueue(path_or_url, dl_dst, priority, &pending_dl)) {
			pthread_mutex_lock(&g_lock);
			mark_job_slot_pending_false_locked(&pending_dl);
			pthread_mutex_unlock(&g_lock);
		}
	} else {
		int slot = free_slot;
		if (slot < 0 && *count < cap) slot = (*count)++;
		if (slot < 0) {
			uint64_t best_t = UINT64_MAX;
			for (int i = 0; i < *count; i++) {
				if (!arr[i].pending && !arr[i].uploading && arr[i].last_used < best_t) {
					best_t = arr[i].last_used;
					slot = i;
				}
			}
		}
		gpu_tex_t evict_tex = 0;
		if (slot >= 0) {
			struct media_job j;
			memset(&j, 0, sizeof(j));
			j.kind = kind;
			snprintf(j.b, sizeof(j.b), "%s", path_or_url);
			snprintf(j.key, sizeof(j.key), "%s", key);
			j.target_px = max_px;
			j.priority = priority;
			bool queued = false;
			if (on_disk) {
				queued = enqueue_job_locked(&j);
			} else {
				pending_dl = j;
				need_dl = true;
				queued = true;
			}
			if (queued) {
				if (arr[slot].raw.pixels) {
					sub_mem_locked(arr[slot].raw.bytes);
					raw_buf_free(&arr[slot].raw);
				}
				evict_tex = arr[slot].tex;
				memset(&arr[slot], 0, sizeof(arr[slot]));
				snprintf(arr[slot].key, sizeof(arr[slot].key), "%s", key);
				snprintf(arr[slot].url, sizeof(arr[slot].url), "%s", path_or_url);
				arr[slot].max_px = max_px;
				arr[slot].gen = atomic_fetch_add_explicit(&g_media_gen_seq, 1, memory_order_acq_rel) + 1u;
				arr[slot].pending = true;
				arr[slot].last_used = g_tick++;
				arr[slot].frame_gen = g_frame_gen;
			}
		}
		pthread_mutex_unlock(&g_lock);
		if (evict_tex) gpu_queue_free_tex(evict_tex);
		if (need_dl && !dl_enqueue(path_or_url, dl_dst, priority, &pending_dl)) {
			pthread_mutex_lock(&g_lock);
			mark_job_slot_pending_false_locked(&pending_dl);
			pthread_mutex_unlock(&g_lock);
		}
		return h;
	}

	if (do_upload) {
		struct media_gpu_op op;
		memset(&op, 0, sizeof(op));
		op.kind = (kind == JOB_LOCAL_THUMB) ? GPU_OP_UPLOAD_THUMB : GPU_OP_UPLOAD_IMG;
		snprintf(op.key, sizeof(op.key), "%s", key);
		op.expected_gen = upload_gen;
		op.frame_gen = upload_frame_gen;
		op.raw = upload_raw;
		if (!gpu_queue_push(&op)) {
			pthread_mutex_lock(&g_lock);
			for (int i = 0; i < *count; i++) {
				if (strcmp(arr[i].key, key) == 0 && arr[i].gen == upload_gen) {
					arr[i].raw = upload_raw;
					g_mem_bytes += upload_raw.bytes;
					arr[i].uploading = false;
					memset(&upload_raw, 0, sizeof(upload_raw));
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			raw_buf_free(&upload_raw);
		}
	}
	return h;
}

struct media_handle media_handle_image(const char *url, int max_px) {
	struct media_handle h;
	memset(&h, 0, sizeof(h));
	if (!url || !url[0]) return h;
	int cap = media_viewport_max_px();
	if (cap > MAX_STATIC_DIM) cap = MAX_STATIC_DIM;
	if (max_px <= 0 || max_px > cap) max_px = cap;
	if (is_custom_emoji_url(url) && max_px > MAX_EMOJI_PX) max_px = MAX_EMOJI_PX;
	char key[544];
	snprintf(key, sizeof(key), "%d:%s", max_px, url);
	return img_cache_handle(g_imgs, &g_n_imgs, MAX_IMG_CACHE, JOB_IMAGE, key, url, max_px, 10);
}

struct media_handle media_handle_local_thumb(const char *path, int max_px) {
	struct media_handle h;
	memset(&h, 0, sizeof(h));
	if (!path || !path[0]) return h;
	if (max_px <= 0) max_px = 96;
	if (max_px > MAX_STATIC_DIM) max_px = MAX_STATIC_DIM;
	char key[544];
	snprintf(key, sizeof(key), "t:%d:%s", max_px, path);
	return img_cache_handle(g_thumbs, &g_n_thumbs, MAX_THUMB_CACHE, JOB_LOCAL_THUMB, key, path, max_px, 5);
}

gpu_tex_t media_image_tex(const char *url, int max_px, int *w_out, int *h_out) {
	struct media_handle h = media_handle_image(url, max_px);
	if (h.tex_id) {
		if (w_out) *w_out = h.tex_w;
		if (h_out) *h_out = h.tex_h;
	}
	return h.tex_id;
}

gpu_tex_t media_local_thumb_tex(const char *path, int max_px, int *w_out, int *h_out) {
	struct media_handle h = media_handle_local_thumb(path, max_px);
	if (h.tex_id) {
		if (w_out) *w_out = h.tex_w;
		if (h_out) *h_out = h.tex_h;
	}
	return h.tex_id;
}

void media_gallery_focus(const char *const *urls, int count, int active_idx) {
	if (!urls || count <= 0) return;
	if (active_idx < 0) active_idx = 0;
	if (active_idx >= count) active_idx = count - 1;
	int full_px = media_viewport_max_px();
	int lo = active_idx - 1;
	int hi = active_idx + 1;

	gpu_tex_t to_free[MAX_IMG_CACHE + 3];
	int nf = 0;
	bool freed_cpu = false;

	int order[3] = { active_idx, active_idx + 1, active_idx - 1 };
	char dsts[3][768];
	bool on_disk[3] = { false, false, false };
	struct media_job pending_dl[3];
	int n_pending_dl = 0;
	int dl_idx[3] = { 0, 0, 0 };
	for (int k = 0; k < 3; k++) {
		dsts[k][0] = '\0';
		int idx = order[k];
		if (idx < 0 || idx >= count || !urls[idx] || !urls[idx][0]) continue;
		cache_path_for_url(urls[idx], dsts[k], sizeof(dsts[k]));
		on_disk[k] = cache_file_exists(dsts[k]);
	}

	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < count; i++) {
		if (i >= lo && i <= hi) continue;
		const char *u = urls[i];
		if (!u || !u[0]) continue;
		bool in_win = false;
		for (int w = lo; w <= hi; w++) {
			if (w < 0 || w >= count || !urls[w] || !urls[w][0]) continue;
			if (strcmp(u, urls[w]) == 0) { in_win = true; break; }
		}
		if (in_win) continue;
		for (int j = 0; j < g_n_imgs; j++) {
			if (!g_imgs[j].key[0] || g_imgs[j].uploading) continue;
			if (strcmp(g_imgs[j].url, u) != 0) continue;
			if (g_imgs[j].max_px < full_px && g_imgs[j].tex_w <= 480 && g_imgs[j].tex_h <= 480) continue;
			if (g_imgs[j].raw.pixels) {
				sub_mem_locked(g_imgs[j].raw.bytes);
				raw_buf_free(&g_imgs[j].raw);
				freed_cpu = true;
			}
			if (g_imgs[j].tex && nf < MAX_IMG_CACHE + 3) {
				to_free[nf++] = g_imgs[j].tex;
				g_imgs[j].tex = 0;
				g_imgs[j].tex_w = g_imgs[j].tex_h = 0;
			}
			if (!g_imgs[j].pending) {
				g_imgs[j].failed = false;
				g_imgs[j].key[0] = '\0';
				g_imgs[j].url[0] = '\0';
				g_imgs[j].max_px = 0;
				g_imgs[j].gen = 0;
			}
		}
	}

	for (int k = 0; k < 3; k++) {
		int idx = order[k];
		if (idx < 0 || idx >= count) continue;
		const char *u = urls[idx];
		if (!u || !u[0]) continue;
		char key[544];
		snprintf(key, sizeof(key), "%d:%s", full_px, u);
		int free_slot = -1;
		int found = -1;
		for (int j = 0; j < g_n_imgs; j++) {
			if (!g_imgs[j].key[0]) { if (free_slot < 0) free_slot = j; continue; }
			if (strcmp(g_imgs[j].key, key) == 0) { found = j; break; }
		}
		if (found >= 0) {
			g_imgs[found].last_used = g_tick++;
			g_imgs[found].frame_gen = g_frame_gen;
			if (!g_imgs[found].tex && !g_imgs[found].raw.pixels && !g_imgs[found].pending && !g_imgs[found].failed) {
				struct media_job jb;
				memset(&jb, 0, sizeof(jb));
				jb.kind = JOB_IMAGE;
				snprintf(jb.b, sizeof(jb.b), "%s", u);
				snprintf(jb.key, sizeof(jb.key), "%s", key);
				jb.target_px = full_px;
				jb.priority = k;
				if (on_disk[k]) {
					if (enqueue_job_locked(&jb)) g_imgs[found].pending = true;
				} else if (n_pending_dl < 3) {
					pending_dl[n_pending_dl] = jb;
					dl_idx[n_pending_dl] = k;
					n_pending_dl++;
					g_imgs[found].pending = true;
				}
			}
			continue;
		}
		int slot = free_slot;
		if (slot < 0 && g_n_imgs < MAX_IMG_CACHE) slot = g_n_imgs++;
		if (slot < 0) {
			uint64_t best_t = UINT64_MAX;
			for (int j = 0; j < g_n_imgs; j++) {
				if (g_imgs[j].pending || g_imgs[j].uploading) continue;
				bool protect = false;
				for (int w = lo; w <= hi; w++) {
					if (w < 0 || w >= count || !urls[w] || !urls[w][0]) continue;
					if (strcmp(g_imgs[j].url, urls[w]) == 0 && g_imgs[j].max_px >= full_px) { protect = true; break; }
				}
				if (protect) continue;
				if (g_imgs[j].last_used < best_t) {
					best_t = g_imgs[j].last_used;
					slot = j;
				}
			}
		}
		if (slot >= 0) {
			struct media_job jb;
			memset(&jb, 0, sizeof(jb));
			jb.kind = JOB_IMAGE;
			snprintf(jb.b, sizeof(jb.b), "%s", u);
			snprintf(jb.key, sizeof(jb.key), "%s", key);
			jb.target_px = full_px;
			jb.priority = k;
			bool queued = false;
			if (on_disk[k]) {
				queued = enqueue_job_locked(&jb);
			} else if (n_pending_dl < 3) {
				pending_dl[n_pending_dl] = jb;
				dl_idx[n_pending_dl] = k;
				n_pending_dl++;
				queued = true;
			}
			if (queued) {
				if (g_imgs[slot].raw.pixels) {
					sub_mem_locked(g_imgs[slot].raw.bytes);
					raw_buf_free(&g_imgs[slot].raw);
					freed_cpu = true;
				}
				if (g_imgs[slot].tex && nf < MAX_IMG_CACHE + 3) {
					to_free[nf++] = g_imgs[slot].tex;
				}
				memset(&g_imgs[slot], 0, sizeof(g_imgs[slot]));
				snprintf(g_imgs[slot].key, sizeof(g_imgs[slot].key), "%s", key);
				snprintf(g_imgs[slot].url, sizeof(g_imgs[slot].url), "%s", u);
				g_imgs[slot].max_px = full_px;
				g_imgs[slot].gen = atomic_fetch_add_explicit(&g_media_gen_seq, 1, memory_order_acq_rel) + 1u;
				g_imgs[slot].pending = true;
				g_imgs[slot].last_used = g_tick++;
				g_imgs[slot].frame_gen = g_frame_gen;
			}
		}
	}
	pthread_mutex_unlock(&g_lock);
	for (int i = 0; i < n_pending_dl; i++) {
		int k = dl_idx[i];
		if (!dl_enqueue(pending_dl[i].b, dsts[k], pending_dl[i].priority, &pending_dl[i])) {
			pthread_mutex_lock(&g_lock);
			mark_job_slot_pending_false_locked(&pending_dl[i]);
			pthread_mutex_unlock(&g_lock);
		}
	}
	for (int i = 0; i < nf; i++) gpu_tex_free(to_free[i]);
	if (freed_cpu) malloc_trim(0);
}

static bool anim_lookup_handle(const char *key, const char *url, int format_type, int target_px, int max_frames,
	int priority, struct media_handle *h_out, struct ztd_anim *a_out) {
	if (h_out) memset(h_out, 0, sizeof(*h_out));
	if (a_out) memset(a_out, 0, sizeof(*a_out));
	struct ztd_raw_buf upload_raw;
	memset(&upload_raw, 0, sizeof(upload_raw));
	struct ztd_anim meta;
	memset(&meta, 0, sizeof(meta));
	bool do_upload = false;
	uint32_t upload_gen = 0;
	uint64_t upload_frame_gen = 0;

	char dl_dst[768];
	cache_path_for_url(url, dl_dst, sizeof(dl_dst));
	bool on_disk = cache_file_exists(dl_dst);
	struct media_job pending_dl;
	bool need_dl = false;

	pthread_mutex_lock(&g_lock);
	int free_slot = -1;
	int found = -1;
	for (int i = 0; i < g_n_anims; i++) {
		if (!g_anims[i].key[0]) { if (free_slot < 0) free_slot = i; continue; }
		if (strcmp(g_anims[i].key, key) == 0) { found = i; break; }
	}
	if (found >= 0) {
		g_anims[found].last_used = g_tick++;
		g_anims[found].frame_gen = g_frame_gen;
		g_anims[found].offscreen_misses = 0;
		if (g_anims[found].anim.tex) {
			if (gpu_tex_valid(g_anims[found].anim.tex)) {
				meta = g_anims[found].anim;
				uint32_t gen = g_anims[found].gen;
				pthread_mutex_unlock(&g_lock);
				gpu_tex_touch(meta.tex);
				if (h_out) {
					h_out->tex_id = meta.tex;
					h_out->tex_w = meta.frame_w > 0 ? meta.frame_w : meta.w;
					h_out->tex_h = meta.frame_h > 0 ? meta.frame_h : meta.h;
					h_out->gen = gen;
				}
				if (a_out) *a_out = meta;
				return true;
			}
			g_anims[found].anim.tex = 0;
			if (!g_anims[found].pending && !g_anims[found].uploading && !g_anims[found].raw.pixels && !g_anims[found].failed) {
				struct media_job j;
				memset(&j, 0, sizeof(j));
				j.kind = format_type ? JOB_STICKER_ANIM : JOB_ANIM;
				snprintf(j.b, sizeof(j.b), "%s", url);
				snprintf(j.key, sizeof(j.key), "%s", key);
				j.format_type = format_type;
				j.target_px = target_px;
				j.max_frames = max_frames;
				j.priority = priority;
				if (on_disk) {
					if (enqueue_job_locked(&j)) g_anims[found].pending = true;
				} else {
					pending_dl = j;
					need_dl = true;
					g_anims[found].pending = true;
				}
			}
		} else if (!ztd_nav_in_transition() && g_anims[found].raw.pixels && !g_anims[found].uploading) {
			upload_raw = g_anims[found].raw;
			meta = g_anims[found].anim;
			sub_mem_locked(upload_raw.bytes);
			memset(&g_anims[found].raw, 0, sizeof(g_anims[found].raw));
			g_anims[found].uploading = true;
			upload_gen = g_anims[found].gen;
			upload_frame_gen = g_anims[found].frame_gen;
			do_upload = true;
		}
		pthread_mutex_unlock(&g_lock);
		if (need_dl && !dl_enqueue(url, dl_dst, priority, &pending_dl)) {
			pthread_mutex_lock(&g_lock);
			mark_job_slot_pending_false_locked(&pending_dl);
			pthread_mutex_unlock(&g_lock);
		}
	} else {
		int slot = free_slot;
		if (slot < 0 && g_n_anims < MAX_ANIM_CACHE) slot = g_n_anims++;
		if (slot < 0) {
			uint64_t best_t = UINT64_MAX;
			for (int i = 0; i < g_n_anims; i++) {
				if (!g_anims[i].pending && !g_anims[i].uploading && g_anims[i].last_used < best_t) {
					best_t = g_anims[i].last_used;
					slot = i;
				}
			}
		}
		gpu_tex_t evict_tex = 0;
		if (slot >= 0) {
			struct media_job j;
			memset(&j, 0, sizeof(j));
			j.kind = format_type ? JOB_STICKER_ANIM : JOB_ANIM;
			snprintf(j.b, sizeof(j.b), "%s", url);
			snprintf(j.key, sizeof(j.key), "%s", key);
			j.format_type = format_type;
			j.target_px = target_px;
			j.max_frames = max_frames;
			j.priority = priority;
			bool queued = false;
			if (on_disk) {
				queued = enqueue_job_locked(&j);
			} else {
				pending_dl = j;
				need_dl = true;
				queued = true;
			}
			if (queued) {
				if (g_anims[slot].raw.pixels) {
					sub_mem_locked(g_anims[slot].raw.bytes);
					raw_buf_free(&g_anims[slot].raw);
				}
				evict_tex = g_anims[slot].anim.tex;
				memset(&g_anims[slot], 0, sizeof(g_anims[slot]));
				snprintf(g_anims[slot].key, sizeof(g_anims[slot].key), "%s", key);
				g_anims[slot].gen = atomic_fetch_add_explicit(&g_media_gen_seq, 1, memory_order_acq_rel) + 1u;
				g_anims[slot].pending = true;
				g_anims[slot].last_used = g_tick++;
				g_anims[slot].frame_gen = g_frame_gen;
			}
		}
		pthread_mutex_unlock(&g_lock);
		if (evict_tex) gpu_queue_free_tex(evict_tex);
		if (need_dl && !dl_enqueue(url, dl_dst, priority, &pending_dl)) {
			pthread_mutex_lock(&g_lock);
			mark_job_slot_pending_false_locked(&pending_dl);
			pthread_mutex_unlock(&g_lock);
		}
		return false;
	}

	if (do_upload) {
		struct media_gpu_op op;
		memset(&op, 0, sizeof(op));
		op.kind = GPU_OP_UPLOAD_ANIM;
		snprintf(op.key, sizeof(op.key), "%s", key);
		op.expected_gen = upload_gen;
		op.frame_gen = upload_frame_gen;
		op.raw = upload_raw;
		op.anim = meta;
		if (!gpu_queue_push(&op)) {
			pthread_mutex_lock(&g_lock);
			for (int i = 0; i < g_n_anims; i++) {
				if (strcmp(g_anims[i].key, key) == 0 && g_anims[i].gen == upload_gen) {
					g_anims[i].raw = upload_raw;
					g_mem_bytes += upload_raw.bytes;
					g_anims[i].uploading = false;
					memset(&upload_raw, 0, sizeof(upload_raw));
					break;
				}
			}
			pthread_mutex_unlock(&g_lock);
			raw_buf_free(&upload_raw);
		}
	}
	return false;
}

bool media_handle_anim_tex(const char *url, int target_px, int max_frames,
	struct media_handle *h_out, struct ztd_anim *a_out, int priority) {
	if (!url || !url[0]) return false;
	if (target_px <= 0) target_px = MAX_STICKER_DIM;
	if (target_px > MAX_INLINE_ANIM_DIM) target_px = MAX_INLINE_ANIM_DIM;
	if (is_custom_emoji_url(url) && target_px > MAX_EMOJI_PX) target_px = MAX_EMOJI_PX;
	if (max_frames <= 0) max_frames = 20;
	char key[544];
	snprintf(key, sizeof(key), "a:%d:%s", target_px, url);
	return anim_lookup_handle(key, url, 0, target_px, max_frames, priority, h_out, a_out);
}

bool media_anim_tex(const char *url, int target_px, int max_frames, struct ztd_anim *out) {
	return media_handle_anim_tex(url, target_px, max_frames, NULL, out, 10);
}

static void sticker_url_and_key(const struct ztd_sticker *stk, int target_px, char url[256], char key[544]) {
	if (stk->format_type == 3) {
		snprintf(url, 256, "https://cdn.discordapp.com/stickers/%s.json", stk->id);
	} else if (stk->format_type == 4) {
		snprintf(url, 256, "https://media.discordapp.net/stickers/%s.gif?size=160", stk->id);
	} else {
		snprintf(url, 256, "https://media.discordapp.net/stickers/%s.png?size=160", stk->id);
	}
	snprintf(key, 544, "s%d:%d:%s", stk->format_type, target_px, stk->id);
}

bool media_handle_sticker_tex(const struct ztd_sticker *stk, int target_px,
	struct media_handle *h_out, struct ztd_anim *a_out, int priority) {
	if (!stk || !stk->id[0] || stk->format_type < 1 || stk->format_type > 4) return false;
	if (target_px <= 0 || target_px > MAX_STICKER_DIM) target_px = MAX_STICKER_DIM;
	char url[256], key[544];
	sticker_url_and_key(stk, target_px, url, key);
	return anim_lookup_handle(key, url, stk->format_type, target_px, 24, priority, h_out, a_out);
}

bool media_anim_sticker_tex(const struct ztd_sticker *stk, int target_px, struct ztd_anim *out) {
	return media_handle_sticker_tex(stk, target_px, NULL, out, 10);
}

struct gifv_seen_slot {
	char url[256];
	uint64_t first_ms;
	uint64_t last_ms;
};
static struct gifv_seen_slot g_gifv_seen[16];
static int g_gifv_seen_next = 0;

static bool gifv_settled_for_video(const char *video_url) {
	uint64_t now = platform_now_ms();
	for (int i = 0; i < 16; i++) {
		if (g_gifv_seen[i].url[0] && strncmp(g_gifv_seen[i].url, video_url, sizeof(g_gifv_seen[i].url) - 1) == 0) {
			if (now > g_gifv_seen[i].last_ms + 200ULL) {
				g_gifv_seen[i].first_ms = now;
				g_gifv_seen[i].last_ms = now;
				return false;
			}
			g_gifv_seen[i].last_ms = now;
			return (now >= g_gifv_seen[i].first_ms && (now - g_gifv_seen[i].first_ms) >= 120ULL);
		}
	}
	int slot = g_gifv_seen_next;
	g_gifv_seen_next = (g_gifv_seen_next + 1) & 15;
	snprintf(g_gifv_seen[slot].url, sizeof(g_gifv_seen[slot].url), "%.255s", video_url);
	g_gifv_seen[slot].first_ms = now;
	g_gifv_seen[slot].last_ms = now;
	return false;
}

bool media_handle_gifv_tex(const char *video_url, const char *poster_url, int max_px,
	struct media_handle *h_out, struct ztd_anim *a_out) {
	if (h_out) memset(h_out, 0, sizeof(*h_out));
	if (a_out) memset(a_out, 0, sizeof(*a_out));
	if (max_px < 64) max_px = 64;
	if (max_px > MAX_INLINE_ANIM_DIM) max_px = MAX_INLINE_ANIM_DIM;
	bool has_poster = (poster_url && poster_url[0]);
	if (video_url && video_url[0] && (!has_poster || gifv_settled_for_video(video_url))) {
		if (media_handle_anim_tex(video_url, max_px, 24, h_out, a_out, 8)) return true;
	}
	if (has_poster) {
		struct media_handle ph = media_handle_image(poster_url, max_px);
		if (ph.tex_id && ph.tex_w > 0 && ph.tex_h > 0) {
			if (h_out) *h_out = ph;
			if (a_out) {
				a_out->tex = ph.tex_id;
				a_out->w = a_out->frame_w = ph.tex_w;
				a_out->h = a_out->frame_h = ph.tex_h;
				a_out->cols = a_out->rows = a_out->n_frames = 1;
				a_out->frame_ms[0] = 1000;
				a_out->total_ms = 1000;
			}
			return true;
		}
	}
	return false;
}

bool media_gifv_tex(const char *video_url, const char *poster_url, int max_px, struct ztd_anim *out) {
	return media_handle_gifv_tex(video_url, poster_url, max_px, NULL, out);
}

bool media_anim_uv(const struct ztd_anim *a, uint64_t now_ms, float uv_out[4]) {
	if (!a || !a->tex || !uv_out || a->w <= 0 || a->h <= 0 ||
	    a->n_frames <= 0 || a->frame_w <= 0 || a->frame_h <= 0 || a->cols <= 0 || a->rows <= 0) return false;
	int nf = a->n_frames > 64 ? 64 : a->n_frames;
	int idx = 0;
	if (nf > 1) {
		int total = 0;
		for (int i = 0; i < nf; i++) {
			total += (a->frame_ms[i] > 10) ? a->frame_ms[i] : 100;
		}
		if (total > 0) {
			int t = (int)(now_ms % (uint64_t)total);
			int acc = 0;
			for (int i = 0; i < nf; i++) {
				int fd = (a->frame_ms[i] > 10) ? a->frame_ms[i] : 100;
				acc += fd;
				if (t < acc) { idx = i; break; }
			}
		}
	}
	int col = idx % a->cols;
	int row = idx / a->cols;
	if (row >= a->rows) row = a->rows - 1;
	float x0 = (float)(col * a->frame_w);
	float y0 = (float)(row * a->frame_h);
	float x1 = x0 + (float)a->frame_w;
	float y1 = y0 + (float)a->frame_h;
	if (a->cols > 1 || a->rows > 1) {
		x0 += 0.5f; y0 += 0.5f;
		x1 -= 0.5f; y1 -= 0.5f;
	}
	uv_out[0] = x0 / (float)a->w;
	uv_out[1] = y0 / (float)a->h;
	uv_out[2] = x1 / (float)a->w;
	uv_out[3] = y1 / (float)a->h;
	return true;
}

bool media_save_to_downloads(const char *url_or_path, const char *filename, char *out_path, size_t out_n) {
	if (!url_or_path || !url_or_path[0]) return false;
	char src_path[720];
	if (strncmp(url_or_path, "http://", 7) == 0 || strncmp(url_or_path, "https://", 8) == 0) {
		if (!media_download_to_cache(url_or_path, src_path, sizeof(src_path))) return false;
	} else {
		snprintf(src_path, sizeof(src_path), "%s", url_or_path);
	}
	char base[160];
	if (filename && filename[0]) {
		const char *sl = strrchr(filename, '/');
		snprintf(base, sizeof(base), "%s", sl ? sl + 1 : filename);
	} else {
		snprintf(base, sizeof(base), "discord_%llu.bin", (unsigned long long)platform_now_ms());
	}
	for (char *p = base; *p; p++) {
		if (*p == '/' || *p == '\\' || (unsigned char)*p < 32) *p = '_';
	}
	char ddir[512];
	platform_downloads_dir(ddir, sizeof(ddir));
	char dst[768];
	snprintf(dst, sizeof(dst), "%s/%s", ddir, base);

	FILE *in = fopen(src_path, "rb");
	if (!in) return false;
	FILE *out = fopen(dst, "wb");
	if (!out) { fclose(in); return false; }
	uint8_t buf[32768];
	size_t n;
	bool ok = true;
	while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
		if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
	}
	fclose(in);
	fclose(out);
	if (!ok) { unlink(dst); return false; }
	if (out_path) snprintf(out_path, out_n, "%s", dst);
	return true;
}

struct save_async_req {
	char url_or_path[720];
	char filename[160];
	void (*cb)(bool ok, const char *out_path);
};

static void *save_async_thread(void *arg) {
	struct save_async_req *req = arg;
	char out_path[768];
	out_path[0] = '\0';
	bool ok = media_save_to_downloads(req->url_or_path, req->filename, out_path, sizeof(out_path));
	if (req->cb) req->cb(ok, ok ? out_path : "");
	free(req);
	return NULL;
}

void media_save_to_downloads_async(const char *url_or_path, const char *filename, void (*cb)(bool ok, const char *out_path)) {
	if (!url_or_path || !url_or_path[0]) {
		if (cb) cb(false, "");
		return;
	}
	struct save_async_req *req = calloc(1, sizeof(*req));
	if (!req) {
		if (cb) cb(false, "");
		return;
	}
	snprintf(req->url_or_path, sizeof(req->url_or_path), "%s", url_or_path);
	snprintf(req->filename, sizeof(req->filename), "%s", filename ? filename : "");
	req->cb = cb;
	pthread_t th;
	if (pthread_create(&th, NULL, save_async_thread, req) == 0) {
		pthread_detach(th);
	} else {
		free(req);
		if (cb) cb(false, "");
	}
}

uint64_t media_revision(void) {
	pthread_mutex_lock(&g_lock);
	uint64_t r = g_rev;
	pthread_mutex_unlock(&g_lock);
	return r;
}
