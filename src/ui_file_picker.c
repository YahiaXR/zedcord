#define _POSIX_C_SOURCE 200809L

#include "ztdiscord.h"
#include "ui_file_picker.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define FP_HDR_H 62.0
#define FP_ROOTS_H 38.0
#define FP_PATH_H 24.0
#define FP_ROW_H 60.0
#define FP_TILE_SZ 44.0
#define FP_MAX_ROOTS 32

struct fp_entry {
	char name[256];
	char path[PATH_MAX];
	int64_t size;
	bool is_dir;
	bool is_parent;
	bool is_image;
	uint8_t kind; /* 0=file, 1=dir, 2=parent, 3=img, 4=vid, 5=aud, 6=doc, 7=arc */
};

struct fp_root {
	char label[48];
	char path[PATH_MAX];
	double w;
};

struct fp_scan_job {
	uint32_t gen;
	char dir[PATH_MAX];
	bool show_hidden;
};

static pthread_mutex_t g_fp_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint32_t g_fp_gen = 0;
static _Atomic bool g_fp_loading = false;
static _Atomic bool g_fp_dirty = false;

/* Protected by g_fp_lock (published by worker, swapped on main thread) */
static struct fp_entry *g_pub_entries = NULL;
static size_t g_pub_count = 0;
static uint32_t g_pub_gen = 0;
static char g_pub_err[192];

/* Main thread state */
static char g_fp_dir[PATH_MAX] = "";
static char g_fp_err[192] = "";
static struct fp_entry *g_fp_entries = NULL;
static size_t g_fp_count = 0;
static bool g_fp_show_hidden = false;

static struct fp_root g_fp_roots[FP_MAX_ROOTS];
static int g_fp_n_roots = 0;
static double g_roots_scroll_x = 0.0;
static double g_roots_max_scroll_x = 0.0;
static double g_roots_total_w = 0.0;

static double g_fp_scroll = 0.0;
static double g_fp_max_scroll = 0.0;
static double g_fp_vel = 0.0;
static bool g_fp_flinging = false;
static uint64_t g_fp_fling_us = 0;

static bool g_fp_dragging = false;
static bool g_fp_drag_roots = false;
static int g_fp_drag_id = -1;
static double g_fp_down_x = 0.0;
static double g_fp_down_y = 0.0;
static double g_fp_last_y = 0.0;
static double g_fp_last_x = 0.0;
static double g_fp_down_scroll = 0.0;
static double g_fp_down_roots_scroll = 0.0;
static uint64_t g_fp_last_us = 0;
static bool g_fp_moved = false;

static int g_fp_press_row = -1;
static double g_fp_press_fx = 0.5;
static double g_fp_press_fy = 0.5;
static double g_fp_press_val = 0.0;
static double g_fp_press_from = 0.0;
static double g_fp_press_to = 0.0;
static uint64_t g_fp_press_us = 0;

static double fp_list_top(void) {
	return FP_HDR_H + FP_ROOTS_H + 8.0 + FP_PATH_H + (g_fp_err[0] ? 22.0 : 0.0);
}

static bool has_ext_ci(const char *name, const char *ext) {
	size_t nl = strlen(name);
	size_t el = strlen(ext);
	if (nl < el) return false;
	return strcasecmp(name + nl - el, ext) == 0;
}

static bool is_image_name(const char *name) {
	return has_ext_ci(name, ".png") ||
	       has_ext_ci(name, ".jpg") ||
	       has_ext_ci(name, ".jpeg") ||
	       has_ext_ci(name, ".webp") ||
	       has_ext_ci(name, ".gif") ||
	       has_ext_ci(name, ".bmp");
}

static uint8_t classify_file_kind(const char *name) {
	if (is_image_name(name)) return 3;
	if (has_ext_ci(name, ".mp4") || has_ext_ci(name, ".mkv") || has_ext_ci(name, ".webm") ||
	    has_ext_ci(name, ".mov") || has_ext_ci(name, ".avi") || has_ext_ci(name, ".3gp")) return 4;
	if (has_ext_ci(name, ".mp3") || has_ext_ci(name, ".ogg") || has_ext_ci(name, ".opus") ||
	    has_ext_ci(name, ".flac") || has_ext_ci(name, ".wav") || has_ext_ci(name, ".m4a") ||
	    has_ext_ci(name, ".aac")) return 5;
	if (has_ext_ci(name, ".pdf") || has_ext_ci(name, ".txt") || has_ext_ci(name, ".md") ||
	    has_ext_ci(name, ".log") || has_ext_ci(name, ".json") || has_ext_ci(name, ".csv") ||
	    has_ext_ci(name, ".doc") || has_ext_ci(name, ".docx")) return 6;
	if (has_ext_ci(name, ".zip") || has_ext_ci(name, ".tar") || has_ext_ci(name, ".gz") ||
	    has_ext_ci(name, ".xz") || has_ext_ci(name, ".7z") || has_ext_ci(name, ".rar") ||
	    has_ext_ci(name, ".bz2") || has_ext_ci(name, ".zst")) return 7;
	return 0;
}

static bool fp_back_hit_contains(double x, double y) {
	return x >= 0.0 && x <= (ZMC_MARGIN + 48.0) && y >= 0.0 && y <= FP_HDR_H;
}

static enum Wp81IconId kind_icon(uint8_t kind) {
	switch (kind) {
	case 1: return ICON_FOLDER;
	case 2: return ICON_BACK;
	case 3: return ICON_IMAGE;
	case 4: return ICON_VIDEO;
	case 5: return ICON_AUDIO;
	default: return ICON_FILE;
	}
}

static const char *kind_label(uint8_t kind) {
	switch (kind) {
	case 1: return "DIR";
	case 2: return "UP";
	case 3: return "IMG";
	case 4: return "VID";
	case 5: return "AUD";
	case 6: return "DOC";
	case 7: return "ZIP";
	default: return "FILE";
	}
}

static int fp_entry_cmp(const void *a, const void *b) {
	const struct fp_entry *ea = (const struct fp_entry *)a;
	const struct fp_entry *eb = (const struct fp_entry *)b;
	if (ea->is_parent != eb->is_parent) return ea->is_parent ? -1 : 1;
	if (ea->is_dir != eb->is_dir) return ea->is_dir ? -1 : 1;
	return strcasecmp(ea->name, eb->name);
}

static void unescape_mount_path(const char *src, char *dst, size_t dst_n) {
	size_t si = 0, di = 0;
	while (src[si] && di + 1 < dst_n) {
		if (src[si] == '\\' &&
		    src[si + 1] >= '0' && src[si + 1] <= '7' &&
		    src[si + 2] >= '0' && src[si + 2] <= '7' &&
		    src[si + 3] >= '0' && src[si + 3] <= '7') {
			unsigned int val = (unsigned int)((src[si + 1] - '0') * 64 +
			                                  (src[si + 2] - '0') * 8 +
			                                  (src[si + 3] - '0'));
			dst[di++] = (char)val;
			si += 4;
		} else {
			dst[di++] = src[si++];
		}
	}
	dst[di] = '\0';
}

static void add_root(const char *label, const char *path) {
	if (!label || !label[0] || !path || !path[0]) return;
	if (g_fp_n_roots >= FP_MAX_ROOTS) return;
	if (access(path, R_OK | X_OK) != 0) return;

	struct stat st;
	if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return;

	for (int i = 0; i < g_fp_n_roots; i++) {
		if (strcmp(g_fp_roots[i].path, path) == 0) return;
	}

	struct fp_root *r = &g_fp_roots[g_fp_n_roots++];
	snprintf(r->label, sizeof(r->label), "%s", label);
	snprintf(r->path, sizeof(r->path), "%s", path);
	double tw = gpu_text_measure_width(r->label, ZTD_FONT_SEMIBOLD, 12.0);
	r->w = fmax(48.0, tw + 22.0);
}

static void build_roots(void) {
	g_fp_n_roots = 0;
	const char *home = getenv("HOME");
	if (home && home[0]) {
		char sub[PATH_MAX];
		add_root("Home", home);
		snprintf(sub, sizeof(sub), "%s/Downloads", home);
		add_root("Downloads", sub);
		snprintf(sub, sizeof(sub), "%s/Pictures", home);
		add_root("Pictures", sub);
		snprintf(sub, sizeof(sub), "%s/Videos", home);
		add_root("Videos", sub);
		snprintf(sub, sizeof(sub), "%s/Documents", home);
		add_root("Documents", sub);
	}
	add_root("/", "/");

	FILE *mf = fopen("/proc/mounts", "r");
	if (mf) {
		char line[1024];
		while (fgets(line, sizeof(line), mf) && g_fp_n_roots < FP_MAX_ROOTS) {
			char dev[256], raw_mp[512];
			if (sscanf(line, "%255s %511s", dev, raw_mp) != 2) continue;
			char mp[PATH_MAX];
			unescape_mount_path(raw_mp, mp, sizeof(mp));
			if (strncmp(mp, "/run/media/", 11) == 0 ||
			    strncmp(mp, "/media/", 7) == 0 ||
			    strncmp(mp, "/mnt/", 5) == 0 ||
			    strncmp(mp, "/storage/", 9) == 0) {
				const char *base = strrchr(mp, '/');
				const char *lbl = (base && base[1]) ? (base + 1) : mp;
				add_root(lbl, mp);
			}
		}
		fclose(mf);
	}

	double total = ZMC_MARGIN;
	for (int i = 0; i < g_fp_n_roots; i++) {
		total += g_fp_roots[i].w + 6.0;
	}
	g_roots_total_w = total + ZMC_MARGIN;
}

static bool parent_dir_of(const char *dir, char *out, size_t out_n) {
	if (!dir || !dir[0] || strcmp(dir, "/") == 0) {
		snprintf(out, out_n, "/");
		return false;
	}
	char tmp[PATH_MAX];
	snprintf(tmp, sizeof(tmp), "%s", dir);
	size_t len = strlen(tmp);
	while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
	char *slash = strrchr(tmp, '/');
	if (!slash || slash == tmp) {
		snprintf(out, out_n, "/");
		return true;
	}
	*slash = '\0';
	snprintf(out, out_n, "%s", tmp);
	return true;
}

static void *fp_scan_thread(void *arg) {
	struct fp_scan_job *job = (struct fp_scan_job *)arg;
	struct fp_entry *arr = NULL;
	size_t count = 0;
	size_t cap = 0;
	char err[192] = "";

	DIR *d = opendir(job->dir);
	if (!d) {
		snprintf(err, sizeof(err), "Cannot open directory: %s", strerror(errno));
	} else {
		/* Synthetic ".." entry when not at root */
		if (strcmp(job->dir, "/") != 0) {
			cap = 64;
			arr = malloc(cap * sizeof(*arr));
			if (arr) {
				struct fp_entry *pe = &arr[count++];
				memset(pe, 0, sizeof(*pe));
				snprintf(pe->name, sizeof(pe->name), "..");
				parent_dir_of(job->dir, pe->path, sizeof(pe->path));
				pe->is_dir = true;
				pe->is_parent = true;
				pe->kind = 2;
			}
		}

		struct dirent *de;
		while ((de = readdir(d)) != NULL) {
			if (atomic_load_explicit(&g_fp_gen, memory_order_relaxed) != job->gen) {
				break;
			}
			const char *nm = de->d_name;
			if (strcmp(nm, ".") == 0 || strcmp(nm, "..") == 0) continue;
			if (!job->show_hidden && nm[0] == '.') continue;

			char full[PATH_MAX];
			int n;
			if (strcmp(job->dir, "/") == 0) {
				n = snprintf(full, sizeof(full), "/%s", nm);
			} else {
				n = snprintf(full, sizeof(full), "%s/%s", job->dir, nm);
			}
			if (n < 0 || (size_t)n >= sizeof(full)) continue;

			bool is_dir = false;
			bool is_reg = false;
			int64_t fsize = 0;
			struct stat st;
			bool have_stat = false;

			/* Mandatory stat() fallback whenever d_type is DT_UNKNOWN or DT_LNK. */
			if (de->d_type == DT_DIR) {
				is_dir = true;
			} else if (de->d_type == DT_REG) {
				is_reg = true;
				if (stat(full, &st) == 0) {
					fsize = (int64_t)st.st_size;
					have_stat = true;
				}
			} else if (de->d_type == DT_UNKNOWN || de->d_type == DT_LNK) {
				if (stat(full, &st) == 0) {
					have_stat = true;
					is_dir = S_ISDIR(st.st_mode);
					is_reg = S_ISREG(st.st_mode);
					if (is_reg) fsize = (int64_t)st.st_size;
				} else {
					continue;
				}
			} else {
				continue;
			}

			if (!is_dir && !is_reg) {
				if (!have_stat && stat(full, &st) == 0) {
					is_dir = S_ISDIR(st.st_mode);
					is_reg = S_ISREG(st.st_mode);
					if (is_reg) fsize = (int64_t)st.st_size;
				}
				if (!is_dir && !is_reg) continue;
			}

			if (count >= cap) {
				size_t new_cap = cap ? cap * 2 : 64;
				struct fp_entry *tmp = realloc(arr, new_cap * sizeof(*arr));
				if (!tmp) break;
				arr = tmp;
				cap = new_cap;
			}

			struct fp_entry *e = &arr[count++];
			memset(e, 0, sizeof(*e));
			snprintf(e->name, sizeof(e->name), "%s", nm);
			snprintf(e->path, sizeof(e->path), "%s", full);
			e->is_dir = is_dir;
			e->is_parent = false;
			e->size = fsize;
			if (is_dir) {
				e->kind = 1;
			} else {
				e->is_image = is_image_name(nm);
				e->kind = classify_file_kind(nm);
			}
		}
		closedir(d);
	}

	if (atomic_load_explicit(&g_fp_gen, memory_order_relaxed) == job->gen) {
		if (arr && count > 1) {
			qsort(arr, count, sizeof(*arr), fp_entry_cmp);
		}
		pthread_mutex_lock(&g_fp_lock);
		if (atomic_load_explicit(&g_fp_gen, memory_order_relaxed) == job->gen) {
			free(g_pub_entries);
			g_pub_entries = arr;
			g_pub_count = count;
			g_pub_gen = job->gen;
			snprintf(g_pub_err, sizeof(g_pub_err), "%s", err);
			arr = NULL;
			atomic_store_explicit(&g_fp_dirty, true, memory_order_release);
			atomic_store_explicit(&g_fp_loading, false, memory_order_release);
		}
		pthread_mutex_unlock(&g_fp_lock);
		zmc_present();
	}

	free(arr);
	free(job);
	return NULL;
}

static void start_scan(const char *dir) {
	if (!dir || !dir[0]) dir = "/";
	if (strcmp(g_fp_dir, dir) != 0) {
		snprintf(g_fp_dir, sizeof(g_fp_dir), "%s", dir);
	}
	g_fp_scroll = 0.0;
	g_fp_max_scroll = 0.0;
	g_fp_vel = 0.0;
	g_fp_flinging = false;
	g_fp_press_row = -1;
	g_fp_press_val = 0.0;
	g_fp_err[0] = '\0';

	uint32_t gen = atomic_fetch_add_explicit(&g_fp_gen, 1, memory_order_relaxed) + 1;
	atomic_store_explicit(&g_fp_loading, true, memory_order_release);

	struct fp_scan_job *job = malloc(sizeof(*job));
	if (!job) {
		atomic_store_explicit(&g_fp_loading, false, memory_order_release);
		snprintf(g_fp_err, sizeof(g_fp_err), "Out of memory");
		return;
	}
	job->gen = gen;
	snprintf(job->dir, sizeof(job->dir), "%s", g_fp_dir);
	job->show_hidden = g_fp_show_hidden;

	pthread_t th;
	if (pthread_create(&th, NULL, fp_scan_thread, job) == 0) {
		pthread_detach(th);
	} else {
		free(job);
		atomic_store_explicit(&g_fp_loading, false, memory_order_release);
		snprintf(g_fp_err, sizeof(g_fp_err), "Failed to scan directory");
	}
	ztd_frame_sync();
	zmc_present();
}

static void sync_published_entries(void) {
	if (!atomic_load_explicit(&g_fp_dirty, memory_order_acquire)) return;
	pthread_mutex_lock(&g_fp_lock);
	if (atomic_load_explicit(&g_fp_dirty, memory_order_relaxed)) {
		uint32_t cur = atomic_load_explicit(&g_fp_gen, memory_order_relaxed);
		if (g_pub_gen == cur) {
			free(g_fp_entries);
			g_fp_entries = g_pub_entries;
			g_fp_count = g_pub_count;
			g_pub_entries = NULL;
			g_pub_count = 0;
			snprintf(g_fp_err, sizeof(g_fp_err), "%s", g_pub_err);
		}
		atomic_store_explicit(&g_fp_dirty, false, memory_order_release);
	}
	pthread_mutex_unlock(&g_fp_lock);
}

void ui_file_picker_open(void) {
	ztd_set_keyboard(false, 0);
	ui_picker_close();
	build_roots();
	g_roots_scroll_x = 0.0;

	char start_dir[PATH_MAX] = "/";
	const char *home = getenv("HOME");
	if (home && home[0] && access(home, R_OK | X_OK) == 0) {
		snprintf(start_dir, sizeof(start_dir), "%s", home);
	}
	free(g_fp_entries);
	g_fp_entries = NULL;
	g_fp_count = 0;

	start_scan(start_dir);
	ztd_nav_go(GPU_PAGE_FILE_PICKER, 1);
}

void ui_file_picker_render(void) {
	sync_published_entries();

	uint32_t bg = zmc_bg_color();
	uint32_t fg = zmc_fg_color();
	uint32_t acc = zmc.accent & 0xFFFFFFu;
	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t pill_bg = light ? 0xE2E2E2u : 0x242424u;
	uint32_t tile_bg = light ? 0xD8D8D8u : 0x1F1F1Fu;
	uint32_t dir_bg = light ? 0xCCCCCCu : 0x333333u;
	uint32_t div_rgb = light ? 0xD0D0D0u : 0x262626u;
	uint32_t muted = light ? 0x666666u : 0x8F8F8Fu;

	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;

	gpu_batch_rect(0.0, 0.0, w, h, bg, 1.0f);

	/* Header: WP8.1 Back arrow, title, dotfiles toggle (.*), cancel (×) */
	double back_cx = ZMC_MARGIN + 18.0;
	double back_cy = FP_HDR_H * 0.5;
	if (wp81_icons_ready()) {
		wp81_icon_draw(ICON_BACK, back_cx, back_cy, 22.0, wp81_rgba(fg, 1.0f));
	} else {
		gpu_draw_wp81_back_arrow(back_cx, back_cy, 20.0, fg, false);
	}
	gpu_text_draw_str("files", ZTD_FONT_LIGHT, 30.0, ZMC_MARGIN + 40.0, 11.0, w - 160.0, true, fg, 1.0f);

	double cancel_x = w - ZMC_MARGIN - 38.0;
	double dot_x = cancel_x - 44.0;
	double btn_y = 14.0;
	gpu_batch_rect(dot_x, btn_y, 38.0, 34.0, g_fp_show_hidden ? acc : pill_bg, 1.0f);
	gpu_text_draw_str_centred(".*", ZTD_FONT_SEMIBOLD, 13.0, dot_x + 19.0, btn_y + 8.0,
		g_fp_show_hidden ? 0xFFFFFFu : fg, 1.0f);

	gpu_batch_rect(cancel_x, btn_y, 38.0, 34.0, pill_bg, 1.0f);
	if (wp81_icons_ready()) {
		wp81_icon_draw(ICON_CLOSE, cancel_x + 19.0, btn_y + 17.0, 14.0, wp81_rgba(fg, 1.0f));
	} else {
		gpu_text_draw_str_centred("×", ZTD_FONT_SEMIBOLD, 16.0, cancel_x + 19.0, btn_y + 6.0, fg, 1.0f);
	}

	/* Horizontally scrollable quick-jump storage root strip */
	g_roots_max_scroll_x = fmax(0.0, g_roots_total_w - w);
	if (g_roots_scroll_x < 0.0) g_roots_scroll_x = 0.0;
	if (g_roots_scroll_x > g_roots_max_scroll_x) g_roots_scroll_x = g_roots_max_scroll_x;

	double ry_strip = FP_HDR_H;
	gpu_batch_scissor_push(0.0, ry_strip, w, FP_ROOTS_H);
	double qx = ZMC_MARGIN - g_roots_scroll_x;
	for (int i = 0; i < g_fp_n_roots; i++) {
		const struct fp_root *r = &g_fp_roots[i];
		if (qx + r->w >= 0.0 && qx <= w) {
			bool active = (strcmp(g_fp_dir, r->path) == 0);
			gpu_batch_rect(qx, ry_strip + 2.0, r->w, 32.0, active ? acc : pill_bg, 1.0f);
			gpu_text_draw_str_centred(r->label, ZTD_FONT_SEMIBOLD, 12.0,
				qx + r->w * 0.5, ry_strip + 10.0, active ? 0xFFFFFFu : fg, 1.0f);
		}
		qx += r->w + 6.0;
	}
	gpu_batch_scissor_pop();

	/* Current path breadcrumb */
	double py = FP_HDR_H + FP_ROOTS_H + 8.0;
	gpu_text_draw_str(g_fp_dir[0] ? g_fp_dir : "/", ZTD_FONT_REGULAR, 11.5,
		ZMC_MARGIN, py, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
	gpu_batch_rect(ZMC_MARGIN, py + FP_PATH_H - 2.0, w - 2.0 * ZMC_MARGIN, 1.0, div_rgb, 1.0f);

	if (g_fp_err[0]) {
		gpu_text_draw_str(g_fp_err, ZTD_FONT_REGULAR, 12.0,
			ZMC_MARGIN, py + FP_PATH_H + 2.0, w - 2.0 * ZMC_MARGIN, true, acc, 1.0f);
	}

	double list_top = fp_list_top();
	double vh = fmax(0.0, h - list_top);
	double total_h = (double)g_fp_count * FP_ROW_H + 24.0;
	g_fp_max_scroll = fmax(0.0, total_h - vh);
	if (g_fp_scroll > g_fp_max_scroll) g_fp_scroll = g_fp_max_scroll;
	if (g_fp_scroll < 0.0) g_fp_scroll = 0.0;

	if (g_fp_count == 0) {
		bool loading = atomic_load_explicit(&g_fp_loading, memory_order_relaxed);
		const char *msg = loading ? "Reading directory..." : "Empty folder.";
		gpu_text_draw_str(msg, ZTD_FONT_SEMILIGHT, 16.0,
			ZMC_MARGIN, list_top + 18.0, w - 2.0 * ZMC_MARGIN, true, muted, 1.0f);
		return;
	}

	if (vh <= 0.0) return;

	gpu_batch_scissor_push(0.0, list_top, w, vh);
	int r0 = (int)floor(g_fp_scroll / FP_ROW_H);
	int r1 = (int)ceil((g_fp_scroll + vh) / FP_ROW_H);
	if (r0 < 0) r0 = 0;
	if (r1 >= (int)g_fp_count) r1 = (int)g_fp_count - 1;

	for (int i = r0; i <= r1; i++) {
		const struct fp_entry *e = &g_fp_entries[i];
		double ry = list_top + (double)i * FP_ROW_H - g_fp_scroll;
		bool tilt = (g_fp_press_row == i && g_fp_press_val > 0.005);
		if (tilt) {
			gpu_batch_push_tilt(ZMC_MARGIN, ry, w - 2.0 * ZMC_MARGIN, FP_ROW_H,
				g_fp_press_val, g_fp_press_fx, g_fp_press_fy);
		}

		double tx = ZMC_MARGIN;
		double ty = ry + (FP_ROW_H - FP_TILE_SZ) * 0.5;
		bool drew_thumb = false;

		if (e->is_image) {
			struct media_handle mh = media_handle_local_thumb(e->path, 96);
			if (mh.tex_id && mh.tex_w > 0 && mh.tex_h > 0) {
				double scale_fit = fmin(FP_TILE_SZ / (double)mh.tex_w, FP_TILE_SZ / (double)mh.tex_h);
				double dw = (double)mh.tex_w * scale_fit;
				double dh = (double)mh.tex_h * scale_fit;
				gpu_batch_quad(mh.tex_id, 0.0, 0.0, 1.0, 1.0,
					tx + (FP_TILE_SZ - dw) * 0.5, ty + (FP_TILE_SZ - dh) * 0.5, dw, dh, 1.0f);
				drew_thumb = true;
			}
		}

		if (!drew_thumb) {
			uint32_t box_rgb = (e->is_dir || e->is_parent) ? dir_bg : tile_bg;
			gpu_batch_rect(tx, ty, FP_TILE_SZ, FP_TILE_SZ, box_rgb, 1.0f);
			if (e->kind == 3 || e->kind == 4 || e->kind == 5) {
				gpu_batch_rect(tx, ty + FP_TILE_SZ - 3.0, FP_TILE_SZ, 3.0, acc, 0.85f);
			}
			if (wp81_icons_ready()) {
				wp81_icon_draw(kind_icon(e->kind), tx + FP_TILE_SZ * 0.5, ty + FP_TILE_SZ * 0.5,
					FP_TILE_SZ * 0.52, wp81_rgba(fg, 0.92f));
			} else {
				gpu_text_draw_str_centred(kind_label(e->kind), ZTD_FONT_SEMIBOLD, 10.0,
					tx + FP_TILE_SZ * 0.5, ty + 15.0, fg, 1.0f);
			}
		}

		double text_x = tx + FP_TILE_SZ + 12.0;
		double text_w = fmax(20.0, w - text_x - ZMC_MARGIN);
		gpu_text_draw_str(e->name, ZTD_FONT_SEMILIGHT, 16.0, text_x, ry + 9.0, text_w, true, fg, 1.0f);

		char sub[64];
		if (e->is_parent) {
			snprintf(sub, sizeof(sub), "parent folder");
		} else if (e->is_dir) {
			snprintf(sub, sizeof(sub), "folder");
		} else {
			format_bytes(e->size, sub, sizeof(sub));
		}
		gpu_text_draw_str(sub, ZTD_FONT_REGULAR, 11.5, text_x, ry + 33.0, text_w, true, muted, 1.0f);
		gpu_batch_rect(text_x, ry + FP_ROW_H - 1.0, text_w, 1.0, div_rgb, 0.5f);

		if (tilt) gpu_batch_pop_transform();
	}
	gpu_batch_scissor_pop();
}

static bool hit_root_chip(double x, double y, char *path_out, size_t path_n) {
	if (y < FP_HDR_H || y > FP_HDR_H + FP_ROOTS_H) return false;
	double qx = ZMC_MARGIN - g_roots_scroll_x;
	for (int i = 0; i < g_fp_n_roots; i++) {
		const struct fp_root *r = &g_fp_roots[i];
		if (x >= qx && x <= qx + r->w) {
			snprintf(path_out, path_n, "%s", r->path);
			return true;
		}
		qx += r->w + 6.0;
	}
	return false;
}

bool ui_file_picker_touch(int phase, int id, double x, double y, uint32_t time) {
	(void)time;
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	uint64_t now_us = platform_now_us();

	if (phase == 0) {
		g_fp_flinging = false;
		g_fp_dragging = true;
		g_fp_drag_id = id;
		g_fp_down_x = x;
		g_fp_down_y = y;
		g_fp_last_x = x;
		g_fp_last_y = y;
		g_fp_down_scroll = g_fp_scroll;
		g_fp_down_roots_scroll = g_roots_scroll_x;
		g_fp_last_us = now_us;
		g_fp_vel = 0.0;
		g_fp_moved = false;
		g_fp_drag_roots = (y >= FP_HDR_H && y <= FP_HDR_H + FP_ROOTS_H);

		double list_top = fp_list_top();
		if (!g_fp_drag_roots && y >= list_top) {
			int row = (int)((y - list_top + g_fp_scroll) / FP_ROW_H);
			if (row >= 0 && row < (int)g_fp_count) {
				g_fp_press_row = row;
				g_fp_press_fx = fmax(0.0, fmin(1.0, x / fmax(1.0, w)));
				g_fp_press_fy = fmax(0.0, fmin(1.0, fmod(y - list_top + g_fp_scroll, FP_ROW_H) / FP_ROW_H));
				g_fp_press_from = g_fp_press_val;
				g_fp_press_to = 1.0;
				g_fp_press_us = now_us;
				ztd_frame_sync();
			}
		}
		return true;
	}

	if (!g_fp_dragging || id != g_fp_drag_id) return true;

	if (phase == 1) {
		double dx = x - g_fp_down_x;
		double dy = y - g_fp_down_y;
		double step_dy = y - g_fp_last_y;
		double dt_ms = (g_fp_last_us > 0 && now_us > g_fp_last_us) ? (double)(now_us - g_fp_last_us) / 1000.0 : 16.0;
		if (dt_ms < 4.0) dt_ms = 4.0;
		if (dt_ms > 80.0) dt_ms = 80.0;

		if (fabs(dx) > (double)INPUT_SLOP_DP || fabs(dy) > (double)INPUT_SLOP_DP) {
			g_fp_moved = true;
			if (g_fp_press_row >= 0) {
				g_fp_press_from = g_fp_press_val;
				g_fp_press_to = 0.0;
				g_fp_press_us = now_us;
			}
		}

		if (g_fp_moved) {
			if (g_fp_drag_roots) {
				g_roots_scroll_x = g_fp_down_roots_scroll - dx;
				if (g_roots_scroll_x < 0.0) g_roots_scroll_x = 0.0;
				if (g_roots_scroll_x > g_roots_max_scroll_x) g_roots_scroll_x = g_roots_max_scroll_x;
				zmc_present();
			} else if (g_fp_down_y >= fp_list_top()) {
				g_fp_scroll = g_fp_down_scroll - dy;
				if (g_fp_scroll < 0.0) g_fp_scroll = 0.0;
				if (g_fp_scroll > g_fp_max_scroll) g_fp_scroll = g_fp_max_scroll;
				double iv = -(step_dy / dt_ms) * 1000.0;
				g_fp_vel = g_fp_vel * 0.4 + iv * 0.6;
				zmc_present();
			}
		}
		g_fp_last_x = x;
		g_fp_last_y = y;
		g_fp_last_us = now_us;
		return true;
	}

	g_fp_dragging = false;
	if (g_fp_press_row >= 0) {
		g_fp_press_from = g_fp_press_val;
		g_fp_press_to = 0.0;
		g_fp_press_us = now_us;
	}

	if (phase == 2 && !g_fp_moved) {
		double tx = g_fp_down_x;
		double ty = g_fp_down_y;

		if (ty < FP_HDR_H) {
			double cancel_x = w - ZMC_MARGIN - 38.0;
			double dot_x = cancel_x - 44.0;
			if (fp_back_hit_contains(tx, ty)) {
				zmc_haptic("tap");
				app_handle_back();
				return true;
			}
			if (tx >= cancel_x - 4.0) {
				zmc_haptic("tap");
				ztd_nav_go(GPU_PAGE_PIVOT, -1);
				return true;
			}
			if (tx >= dot_x - 4.0 && tx < cancel_x - 4.0) {
				zmc_haptic("tap");
				g_fp_show_hidden = !g_fp_show_hidden;
				start_scan(g_fp_dir);
				return true;
			}
			return true;
		}

		char target_root[PATH_MAX];
		if (hit_root_chip(tx, ty, target_root, sizeof(target_root))) {
			zmc_haptic("tap");
			start_scan(target_root);
			return true;
		}

		double list_top = fp_list_top();
		if (ty >= list_top) {
			int idx = (int)((ty - list_top + g_fp_scroll) / FP_ROW_H);
			if (idx >= 0 && idx < (int)g_fp_count) {
				const struct fp_entry *e = &g_fp_entries[idx];
				if (e->is_dir || e->is_parent) {
					char next_dir[PATH_MAX];
					snprintf(next_dir, sizeof(next_dir), "%s", e->path);
					zmc_haptic("tap");
					start_scan(next_dir);
				} else {
					char selected[PATH_MAX];
					snprintf(selected, sizeof(selected), "%s", e->path);
					zmc_haptic("click");
					ui_chat_add_attachment(selected);
					ztd_nav_go(GPU_PAGE_PIVOT, -1);
				}
				return true;
			}
		}
	} else if (phase == 2 && g_fp_moved && !g_fp_drag_roots && fabs(g_fp_vel) > (double)INPUT_BRAKE_VEL_DP) {
		g_fp_flinging = true;
		g_fp_fling_us = now_us;
	}

	ztd_frame_sync();
	return true;
}

bool ui_file_picker_back(void) {
	if (g_fp_dir[0] && strcmp(g_fp_dir, "/") != 0) {
		char parent[PATH_MAX];
		if (parent_dir_of(g_fp_dir, parent, sizeof(parent))) {
			start_scan(parent);
			return true;
		}
	}
	ztd_nav_go(GPU_PAGE_PIVOT, -1);
	return true;
}

void ui_file_picker_on_leave(void) {
	atomic_fetch_add_explicit(&g_fp_gen, 1, memory_order_relaxed);
	atomic_store_explicit(&g_fp_loading, false, memory_order_release);
	g_fp_dragging = false;
	g_fp_flinging = false;
	g_fp_press_row = -1;
	g_fp_press_val = 0.0;
}

bool ui_file_picker_wants_frame(void) {
	return g_fp_flinging || g_fp_press_row >= 0;
}

void ui_file_picker_step_frame(void) {
	uint64_t now_us = platform_now_us();
	if (g_fp_flinging) {
		double dt = (g_fp_fling_us > 0 && now_us > g_fp_fling_us)
			? (double)(now_us - g_fp_fling_us) / 1e6 : 0.016;
		if (dt < 0.001) dt = 0.001;
		if (dt > 0.05) dt = 0.05;
		g_fp_fling_us = now_us;
		g_fp_scroll += g_fp_vel * dt;
		g_fp_vel *= (double)expf(-INPUT_DECEL_K * (float)dt);
		if (g_fp_scroll < 0.0) { g_fp_scroll = 0.0; g_fp_vel = 0.0; g_fp_flinging = false; }
		else if (g_fp_scroll > g_fp_max_scroll) { g_fp_scroll = g_fp_max_scroll; g_fp_vel = 0.0; g_fp_flinging = false; }
		else if (fabs(g_fp_vel) < (double)INPUT_STOP_VEL_DP) { g_fp_vel = 0.0; g_fp_flinging = false; }
	}
	if (g_fp_press_row >= 0) {
		g_fp_press_val = ui_tilt_ease((double)g_fp_press_us / 1000.0,
			(double)now_us / 1000.0, g_fp_press_from, g_fp_press_to);
		if (fabs(g_fp_press_val - g_fp_press_to) <= 0.005 && g_fp_press_to == 0.0) {
			g_fp_press_row = -1;
			g_fp_press_val = 0.0;
		}
	}
}

void ui_file_picker_resized(void) {
	build_roots();
}
