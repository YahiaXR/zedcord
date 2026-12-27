#include "ztdiscord.h"
#include "perf.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <dirent.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PERF_MAX_SAMPLES 2048

struct perf_state {
	bool enabled;
	bool no_vsync;
	bool auto_mode;
	bool auto_done;
	bool in_frame;
	bool steady_scroll;
	bool scenario_active;
	bool prev_active_motion;

	uint64_t start_us;
	uint64_t frame_start_us;
	uint64_t last_frame_end_us;
	uint64_t last_rss_us;

	int frame_cairo_cnt;
	double frame_cairo_ms;
	int frame_upload_cnt;
	double frame_upload_ms;
	int frame_draw_calls;

	size_t gl_tex_bytes;
	size_t last_rss_kb;
	size_t last_anon_kb;
	size_t last_pss_kb;
	size_t last_swap_kb;
	int last_vma_11m;
	int last_noto_vma;
	int last_pango_thr;

	char scenario_name[48];
	uint64_t scenario_start_us;
	int sample_count;
	float frame_ms[PERF_MAX_SAMPLES];
	int total_frames;
	int missed_vsync;
	int total_cairo_cnt;
	int max_cairo_cnt;
	int steady_cairo_cnt;
	double total_cairo_ms;
	int total_upload_cnt;
	double total_upload_ms;
	int64_t total_draw_calls;
	size_t peak_gl_tex_bytes;
	size_t peak_rss_kb;
	size_t peak_anon_kb;
	size_t peak_pss_kb;
	size_t peak_swap_kb;

	int auto_stage;
	uint64_t auto_stage_us;
	int auto_sub;
	uint64_t auto_last_ev_us;
	char auto_chans[3][32];
	char auto_titles[3][128];
	int auto_n_chans;
	bool auto_ch_is_dm[3];
	char auto_guild_id[32];
	char auto_guild_name[128];
	bool auto_touch_down;
	double auto_touch_x;
	double auto_touch_y;
};

static struct perf_state g_perf;

static uint64_t mono_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static int cmp_float(const void *a, const void *b) {
	float fa = *(const float *)a;
	float fb = *(const float *)b;
	return (fa > fb) - (fa < fb);
}

static void sample_maps_and_threads(int *vma_11m_out, int *noto_vma_out, int *pango_thr_out) {
	int vma_11m = 0, noto_vma = 0, pango_thr = 0;

	FILE *f = fopen("/proc/self/maps", "r");
	if (f) {
		char line[512];
		while (fgets(line, sizeof(line), f)) {
			if (strstr(line, "NotoColorEmoji")) noto_vma++;
			unsigned long start = 0, end = 0;
			char perms[16] = "";
			if (sscanf(line, "%lx-%lx %15s", &start, &end, perms) == 3) {
				if (end > start && perms[3] == 'p') {
					unsigned long kb = (end - start) / 1024UL;
					if (kb >= 10240UL && kb <= 13312UL) {
						const char *slash = strchr(line, '/');
						if (!slash || strstr(line, "[anon")) vma_11m++;
					}
				}
			}
		}
		fclose(f);
	}

	DIR *d = opendir("/proc/self/task");
	if (d) {
		struct dirent *de;
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
			char path[128];
			snprintf(path, sizeof(path), "/proc/self/task/%.31s/comm", de->d_name);
			FILE *cf = fopen(path, "r");
			if (cf) {
				char comm[64] = "";
				if (fgets(comm, sizeof(comm), cf)) {
					if (strstr(comm, "pango") || strstr(comm, "fontcon")) pango_thr++;
				}
				fclose(cf);
			}
		}
		closedir(d);
	}

	if (vma_11m_out) *vma_11m_out = vma_11m;
	if (noto_vma_out) *noto_vma_out = noto_vma;
	if (pango_thr_out) *pango_thr_out = pango_thr;
}

void perf_init(void) {
	memset(&g_perf, 0, sizeof(g_perf));
	const char *p = getenv("ZTD_PERF");
	const char *nv = getenv("ZTD_BENCH_NO_VSYNC");
	const char *au = getenv("ZTD_PERF_AUTO");
	g_perf.enabled = (p && p[0] && strcmp(p, "0") != 0);
	g_perf.no_vsync = (nv && nv[0] && strcmp(nv, "0") != 0);
	g_perf.auto_mode = (au && au[0] && strcmp(au, "0") != 0);
	if (g_perf.auto_mode) g_perf.enabled = true;
	g_perf.start_us = mono_us();
	if (g_perf.enabled) {
		fprintf(stderr, "[ZTD_PERF] init enabled=1 no_vsync=%d auto=%d\n",
			g_perf.no_vsync ? 1 : 0, g_perf.auto_mode ? 1 : 0);
	}
}

bool perf_enabled(void) { return g_perf.enabled; }
bool perf_bench_no_vsync(void) { return g_perf.no_vsync; }
bool perf_auto_enabled(void) { return g_perf.auto_mode; }
bool perf_auto_active(void) { return g_perf.auto_mode && !g_perf.auto_done; }

void perf_sample_rss_kb(size_t *rss_kb, size_t *anon_kb, size_t *pss_kb) {
	uint64_t now = mono_us();
	if (g_perf.last_rss_us == 0 || now - g_perf.last_rss_us >= 250000ULL) {
		g_perf.last_rss_us = now;
		FILE *f = fopen("/proc/self/smaps_rollup", "r");
		if (f) {
			char line[128];
			size_t rss = 0, pss = 0, pss_anon = 0, swap = 0, rss_anon = 0;
			while (fgets(line, sizeof(line), f)) {
				unsigned long v = 0;
				if (strncmp(line, "Rss:", 4) == 0 && sscanf(line + 4, "%lu", &v) == 1) {
					rss = v;
				} else if (strncmp(line, "Pss:", 4) == 0 && sscanf(line + 4, "%lu", &v) == 1) {
					pss = v;
				} else if (strncmp(line, "Pss_Anon:", 9) == 0 && sscanf(line + 9, "%lu", &v) == 1) {
					pss_anon = v;
				} else if (strncmp(line, "RssAnon:", 8) == 0 && sscanf(line + 8, "%lu", &v) == 1) {
					rss_anon = v;
				} else if (strncmp(line, "Anonymous:", 10) == 0 && sscanf(line + 10, "%lu", &v) == 1 && v > rss_anon) {
					rss_anon = v;
				} else if (strncmp(line, "Swap:", 5) == 0 && sscanf(line + 5, "%lu", &v) == 1) {
					swap = v;
				}
			}
			fclose(f);
			if (rss > 0) g_perf.last_rss_kb = rss;
			if (pss > 0) g_perf.last_pss_kb = pss;
			g_perf.last_anon_kb = (pss_anon > 0) ? pss_anon : rss_anon;
			g_perf.last_swap_kb = swap;
		} else {
			f = fopen("/proc/self/statm", "r");
			if (f) {
				unsigned long size_pg = 0, res_pg = 0;
				if (fscanf(f, "%lu %lu", &size_pg, &res_pg) == 2) {
					g_perf.last_rss_kb = (size_t)res_pg * 4UL;
				}
				fclose(f);
			}
		}
		sample_maps_and_threads(&g_perf.last_vma_11m, &g_perf.last_noto_vma, &g_perf.last_pango_thr);
	}
	if (rss_kb) *rss_kb = g_perf.last_rss_kb;
	if (anon_kb) *anon_kb = g_perf.last_anon_kb;
	if (pss_kb) *pss_kb = g_perf.last_pss_kb;
}

void perf_frame_begin(void) {
	if (!g_perf.enabled) return;
	g_perf.in_frame = true;
	g_perf.frame_start_us = mono_us();
	g_perf.frame_cairo_cnt = 0;
	g_perf.frame_cairo_ms = 0.0;
	g_perf.frame_upload_cnt = 0;
	g_perf.frame_upload_ms = 0.0;
	g_perf.frame_draw_calls = 0;
	g_perf.steady_scroll = false;
}

void perf_add_cairo(double ms) {
	if (!g_perf.enabled) return;
	g_perf.frame_cairo_cnt++;
	g_perf.frame_cairo_ms += ms;
}

void perf_add_upload(double ms) {
	if (!g_perf.enabled) return;
	g_perf.frame_upload_cnt++;
	g_perf.frame_upload_ms += ms;
}

void perf_add_draw_calls(int n) {
	if (!g_perf.enabled || n <= 0) return;
	g_perf.frame_draw_calls += n;
}

void perf_set_gl_tex_bytes(size_t bytes) {
	g_perf.gl_tex_bytes = bytes;
	if (g_perf.scenario_active && bytes > g_perf.peak_gl_tex_bytes) {
		g_perf.peak_gl_tex_bytes = bytes;
	}
}

void perf_mark_steady_scroll(bool steady) {
	g_perf.steady_scroll = steady;
}

void perf_frame_end(bool active_motion) {
	if (!g_perf.enabled || !g_perf.in_frame) return;
	uint64_t end_us = mono_us();
	double cpu_ms = (double)(end_us - g_perf.frame_start_us) / 1000.0;
	double interval_ms = (g_perf.last_frame_end_us > 0)
		? (double)(end_us - g_perf.last_frame_end_us) / 1000.0 : 0.0;
	g_perf.last_frame_end_us = end_us;
	g_perf.in_frame = false;

	size_t rss = 0, anon = 0, pss = 0;
	perf_sample_rss_kb(&rss, &anon, &pss);

	if (!g_perf.scenario_active) return;

	if (g_perf.sample_count < PERF_MAX_SAMPLES) {
		g_perf.frame_ms[g_perf.sample_count++] = (float)cpu_ms;
	}
	g_perf.total_frames++;
	if (g_perf.prev_active_motion && active_motion && interval_ms > 20.0 && interval_ms < 250.0) {
		g_perf.missed_vsync++;
		static int spike_env = -1;
		if (spike_env < 0) {
			const char *se = getenv("ZTD_PERF_SPIKE");
			spike_env = (se && se[0] && strcmp(se, "0") != 0) ? 1 : 0;
		}
		if (spike_env) {
			fprintf(stderr, "[ZTD_SPIKE] scen=%s f=%d cpu=%.2fms intv=%.2fms up=%d(%.2fms) draws=%d noto=%d gltex=%.1fMB\n",
				g_perf.scenario_name, g_perf.total_frames, cpu_ms, interval_ms,
				g_perf.frame_upload_cnt, g_perf.frame_upload_ms, g_perf.frame_draw_calls,
				g_perf.last_noto_vma, (double)g_perf.gl_tex_bytes / (1024.0 * 1024.0));
		}
	}
	g_perf.prev_active_motion = active_motion;
	g_perf.total_cairo_cnt += g_perf.frame_cairo_cnt;
	if (g_perf.frame_cairo_cnt > g_perf.max_cairo_cnt) {
		g_perf.max_cairo_cnt = g_perf.frame_cairo_cnt;
	}
	if (g_perf.steady_scroll) {
		g_perf.steady_cairo_cnt += g_perf.frame_cairo_cnt;
	}
	g_perf.total_cairo_ms += g_perf.frame_cairo_ms;
	g_perf.total_upload_cnt += g_perf.frame_upload_cnt;
	g_perf.total_upload_ms += g_perf.frame_upload_ms;
	g_perf.total_draw_calls += g_perf.frame_draw_calls;
	if (g_perf.gl_tex_bytes > g_perf.peak_gl_tex_bytes) g_perf.peak_gl_tex_bytes = g_perf.gl_tex_bytes;
	if (rss > g_perf.peak_rss_kb) g_perf.peak_rss_kb = rss;
	if (anon > g_perf.peak_anon_kb) g_perf.peak_anon_kb = anon;
	if (pss > g_perf.peak_pss_kb) g_perf.peak_pss_kb = pss;
	if (g_perf.last_swap_kb > g_perf.peak_swap_kb) g_perf.peak_swap_kb = g_perf.last_swap_kb;
}

void perf_scenario_begin(const char *name) {
	if (!g_perf.enabled) return;
	g_perf.scenario_active = true;
	g_perf.prev_active_motion = false;
	g_perf.last_frame_end_us = 0;
	snprintf(g_perf.scenario_name, sizeof(g_perf.scenario_name), "%s", name ? name : "unnamed");
	g_perf.scenario_start_us = mono_us();
	g_perf.sample_count = 0;
	g_perf.total_frames = 0;
	g_perf.missed_vsync = 0;
	g_perf.total_cairo_cnt = 0;
	g_perf.max_cairo_cnt = 0;
	g_perf.steady_cairo_cnt = 0;
	g_perf.total_cairo_ms = 0.0;
	g_perf.total_upload_cnt = 0;
	g_perf.total_upload_ms = 0.0;
	g_perf.total_draw_calls = 0;
	g_perf.peak_gl_tex_bytes = g_perf.gl_tex_bytes;
	g_perf.peak_rss_kb = g_perf.last_rss_kb;
	g_perf.peak_anon_kb = g_perf.last_anon_kb;
	g_perf.peak_pss_kb = g_perf.last_pss_kb;
	g_perf.peak_swap_kb = g_perf.last_swap_kb;
}

static float pct_sorted(const float *arr, int n, double p) {
	if (n <= 0) return 0.0f;
	int idx = (int)floor((n - 1) * p);
	if (idx < 0) idx = 0;
	if (idx >= n) idx = n - 1;
	return arr[idx];
}

void perf_scenario_end(void) {
	if (!g_perf.enabled || !g_perf.scenario_active) return;
	g_perf.scenario_active = false;
	uint64_t end_us = mono_us();
	double elapsed_s = (double)(end_us - g_perf.scenario_start_us) / 1000000.0;
	if (elapsed_s < 0.001) elapsed_s = 0.001;
	int n = g_perf.sample_count;
	float p50 = 0, p95 = 0, p99 = 0, mx = 0;
	if (n > 0) {
		qsort(g_perf.frame_ms, (size_t)n, sizeof(float), cmp_float);
		p50 = pct_sorted(g_perf.frame_ms, n, 0.50);
		p95 = pct_sorted(g_perf.frame_ms, n, 0.95);
		p99 = pct_sorted(g_perf.frame_ms, n, 0.99);
		mx = g_perf.frame_ms[n - 1];
	}
	int f = g_perf.total_frames > 0 ? g_perf.total_frames : 1;
	double fps = (double)g_perf.total_frames / elapsed_s;
	sample_maps_and_threads(&g_perf.last_vma_11m, &g_perf.last_noto_vma, &g_perf.last_pango_thr);
	struct mallinfo2 mi = mallinfo2();
	fprintf(stderr,
		"[ZTD_PERF] %-14s frames=%3d fps=%5.1f cpu_ms(p50=%.2f p95=%.2f p99=%.2f max=%.2f) "
		"cairo=(avg=%.2f max=%d steady=%d %.2fms/f) up=(avg=%.2f %.2fms/f) draws=%.1f "
		"gltex=%.1fMB rss=%.1fMB anon=%.1fMB pss=%.1fMB swap=%.1fMB "
		"heap(u=%.1fMB h=%.1fMB f=%.1fMB) vma_11m=%d noto_vma=%d pango_thr=%d missed=%d\n",
		g_perf.scenario_name, g_perf.total_frames, fps,
		p50, p95, p99, mx,
		(double)g_perf.total_cairo_cnt / f, g_perf.max_cairo_cnt, g_perf.steady_cairo_cnt,
		g_perf.total_cairo_ms / f,
		(double)g_perf.total_upload_cnt / f, g_perf.total_upload_ms / f,
		(double)g_perf.total_draw_calls / f,
		(double)g_perf.peak_gl_tex_bytes / (1024.0 * 1024.0),
		(double)g_perf.peak_rss_kb / 1024.0,
		(double)g_perf.peak_anon_kb / 1024.0,
		(double)g_perf.peak_pss_kb / 1024.0,
		(double)g_perf.peak_swap_kb / 1024.0,
		(double)mi.uordblks / (1024.0 * 1024.0),
		(double)mi.hblkhd / (1024.0 * 1024.0),
		(double)mi.fordblks / (1024.0 * 1024.0),
		g_perf.last_vma_11m, g_perf.last_noto_vma, g_perf.last_pango_thr,
		g_perf.missed_vsync);
	fflush(stderr);
}

static void auto_pick_targets(void) {
	g_perf.auto_n_chans = 0;
	struct ztd_channel dms[32];
	int nd = store_get_dms(dms, 32);
	int best_idx = -1, best_msgs = -1;
	for (int i = 0; i < nd && i < 12; i++) {
		struct ztd_message tmp[40];
		int nm = store_get_messages(dms[i].id, tmp, 40);
		if (nm > best_msgs) {
			best_msgs = nm;
			best_idx = i;
		}
		if (g_perf.auto_n_chans < 3 && nm > 0) {
			snprintf(g_perf.auto_chans[g_perf.auto_n_chans], 32, "%.31s", dms[i].id);
			snprintf(g_perf.auto_titles[g_perf.auto_n_chans], 128, "%.127s",
				dms[i].recipient_name[0] ? dms[i].recipient_name : dms[i].name);
			g_perf.auto_ch_is_dm[g_perf.auto_n_chans] = true;
			g_perf.auto_n_chans++;
		}
	}
	if (best_idx >= 0 && g_perf.auto_n_chans > 0) {
		char cid[32], ct[128];
		snprintf(cid, sizeof(cid), "%s", dms[best_idx].id);
		snprintf(ct, sizeof(ct), "%s",
			dms[best_idx].recipient_name[0] ? dms[best_idx].recipient_name : dms[best_idx].name);
		snprintf(g_perf.auto_chans[0], 32, "%s", cid);
		snprintf(g_perf.auto_titles[0], 128, "%s", ct);
		g_perf.auto_ch_is_dm[0] = true;
	}
	struct ztd_guild guilds[16];
	int ng = store_get_guilds(guilds, 16);
	if (ng > 0) {
		snprintf(g_perf.auto_guild_id, 32, "%s", guilds[0].id);
		snprintf(g_perf.auto_guild_name, 128, "%s", guilds[0].name);
		struct ztd_channel gch[16];
		int nc = store_get_guild_channels(guilds[0].id, gch, 16);
		for (int i = 0; i < nc && g_perf.auto_n_chans < 3; i++) {
			if (gch[i].type == 0) {
				snprintf(g_perf.auto_chans[g_perf.auto_n_chans], 32, "%.31s", gch[i].id);
				snprintf(g_perf.auto_titles[g_perf.auto_n_chans], 128, "#%.126s", gch[i].name);
				g_perf.auto_ch_is_dm[g_perf.auto_n_chans] = false;
				g_perf.auto_n_chans++;
			}
		}
	}
	if (g_perf.auto_n_chans == 0 && nd > 0) {
		snprintf(g_perf.auto_chans[0], 32, "%s", dms[0].id);
		snprintf(g_perf.auto_titles[0], 128, "%s", dms[0].recipient_name[0] ? dms[0].recipient_name : "DM");
		g_perf.auto_ch_is_dm[0] = true;
		g_perf.auto_n_chans = 1;
	}
	fprintf(stderr, "[ZTD_PERF] auto targets chans=%d best_msgs=%d guild=%s\n",
		g_perf.auto_n_chans, best_msgs, g_perf.auto_guild_name);
}

static void auto_end_touch(uint32_t ms) {
	if (!g_perf.auto_touch_down) return;
	g_perf.auto_touch_down = false;
	enum ztd_gpu_page cur = ztd_nav_page();
	if (cur == GPU_PAGE_PIVOT && ui_pivot_active_is_chat()) {
		ui_chat_touch(2, 99, g_perf.auto_touch_x, g_perf.auto_touch_y, ms);
	} else if (ui_boards_covers_screen() || ui_boards_is_typing() || g_perf.auto_stage == 3) {
		ui_boards_touch(2, 99, g_perf.auto_touch_x, g_perf.auto_touch_y, ms);
	} else {
		ui_pivot_touch(2, 99, g_perf.auto_touch_x, g_perf.auto_touch_y, ms);
	}
}

const char *perf_scenario_name(void) {
	return g_perf.scenario_active ? g_perf.scenario_name : "";
}

void perf_auto_tick(void) {
	if (!g_perf.auto_mode || g_perf.auto_done) return;
	uint64_t now = mono_us();
	uint32_t ms = (uint32_t)(now / 1000ULL);
	double w = zmc.width > 0 ? zmc.width : 360.0;
	double h = zmc.height > 0 ? zmc.height : 800.0;
	enum ztd_gpu_page cur = ztd_nav_page();

	if (g_perf.auto_stage == 0) {
		if (cur == GPU_PAGE_LOGIN) {
			if (now - g_perf.start_us > 4000000ULL) {
				g_perf.auto_done = true;
				fprintf(stderr, "[ZTD_PERF] auto aborted: on login page\n");
				zmc_quit();
			}
			return;
		}
		if (g_perf.auto_stage_us == 0) g_perf.auto_stage_us = now;
		if (now - g_perf.auto_stage_us < 2500000ULL) return;
		auto_pick_targets();
		if (g_perf.auto_n_chans > 0) {
			ui_chat_open(g_perf.auto_chans[0], g_perf.auto_titles[0], g_perf.auto_ch_is_dm[0]);
		}
		g_perf.auto_stage = 1;
		g_perf.auto_stage_us = now;
		g_perf.auto_last_ev_us = 0;
		g_perf.auto_sub = 0;
		return;
	}

	uint64_t stage_elapsed = now - g_perf.auto_stage_us;

	if (g_perf.auto_stage == 1) {
		if (g_perf.auto_sub == 0) {
			if (cur == GPU_PAGE_PIVOT && ui_pivot_active_is_chat() && stage_elapsed >= 700000ULL) {
				g_perf.auto_sub = 1;
				g_perf.auto_stage_us = now;
				perf_scenario_begin("chat_scroll");
			} else if (stage_elapsed > 4000000ULL) {
				g_perf.auto_sub = 1;
				g_perf.auto_stage_us = now;
				perf_scenario_begin("chat_scroll");
			}
			return;
		}
		if (stage_elapsed > 2600000ULL) {
			auto_end_touch(ms);
			perf_scenario_end();
			ztd_nav_go(GPU_PAGE_PIVOT, -1);
			g_perf.auto_stage = 2;
			g_perf.auto_stage_us = now;
			g_perf.auto_last_ev_us = now;
			g_perf.auto_sub = 0;
			return;
		}
		int cyc = (int)(stage_elapsed / 450000ULL);
		int phase_ms = (int)((stage_elapsed % 450000ULL) / 1000ULL);
		double dir = (cyc % 2 == 0) ? 1.0 : -1.0;
		if (phase_ms < 200) {
			double t = (double)phase_ms / 200.0;
			double y = h * (0.50 + dir * 0.25 * (t - 0.5) * 2.0);
			if (!g_perf.auto_touch_down) {
				g_perf.auto_touch_down = true;
				g_perf.auto_touch_x = w * 0.5;
				g_perf.auto_touch_y = y;
				ui_chat_touch(0, 99, g_perf.auto_touch_x, y, ms);
			} else {
				g_perf.auto_touch_y = y;
				ui_chat_touch(1, 99, g_perf.auto_touch_x, y, ms);
			}
		} else if (g_perf.auto_touch_down) {
			auto_end_touch(ms);
		}
		return;
	}

	if (g_perf.auto_stage == 2) {
		if (g_perf.auto_sub == 0) {
			if (cur == GPU_PAGE_PIVOT && stage_elapsed >= 600000ULL) {
				g_perf.auto_sub = 1;
				g_perf.auto_stage_us = now;
				perf_scenario_begin("pivot_swipe");
			} else if (stage_elapsed > 3000000ULL) {
				g_perf.auto_sub = 1;
				g_perf.auto_stage_us = now;
				perf_scenario_begin("pivot_swipe");
			}
			return;
		}
		if (stage_elapsed > 2600000ULL) {
			auto_end_touch(ms);
			perf_scenario_end();
			if (g_perf.auto_n_chans > 0) {
				ui_chat_open(g_perf.auto_chans[0], g_perf.auto_titles[0], g_perf.auto_ch_is_dm[0]);
			}
			g_perf.auto_stage = 3;
			g_perf.auto_stage_us = now;
			g_perf.auto_sub = 0;
			return;
		}
		int phase_ms = (int)((stage_elapsed % 500000ULL) / 1000ULL);
		if (phase_ms < 220) {
			double t = (double)phase_ms / 220.0;
			double x = w * (0.82 - 0.64 * t);
			if (!g_perf.auto_touch_down) {
				g_perf.auto_touch_down = true;
				g_perf.auto_touch_x = x;
				g_perf.auto_touch_y = h * 0.50;
				ui_pivot_touch(0, 99, x, g_perf.auto_touch_y, ms);
			} else {
				g_perf.auto_touch_x = x;
				ui_pivot_touch(1, 99, x, g_perf.auto_touch_y, ms);
			}
		} else if (g_perf.auto_touch_down) {
			auto_end_touch(ms);
		}
		return;
	}

	if (g_perf.auto_stage == 3) {
		if (g_perf.auto_sub == 0) {
			if (cur == GPU_PAGE_PIVOT && ui_pivot_active_is_chat() && stage_elapsed > 600000ULL) {
				ui_boards_open_emoji_composer();
				g_perf.auto_sub = 1;
				g_perf.auto_stage_us = now;
			}
			return;
		}
		if (g_perf.auto_sub == 1) {
			if (stage_elapsed > 650000ULL) {
				g_perf.auto_sub = 2;
				g_perf.auto_stage_us = now;
				perf_scenario_begin("emoji_picker");
			}
			return;
		}
		if (stage_elapsed > 2600000ULL) {
			auto_end_touch(ms);
			ui_boards_back();
			perf_scenario_end();
			g_perf.auto_stage = 4;
			g_perf.auto_stage_us = now;
			g_perf.auto_sub = 0;
			g_perf.auto_last_ev_us = 0;
			perf_scenario_begin("turnstile");
			return;
		}
		int phase_ms = (int)((stage_elapsed % 420000ULL) / 1000ULL);
		int cyc = (int)(stage_elapsed / 420000ULL);
		double dir = (cyc % 2 == 0) ? -1.0 : 1.0;
		if (phase_ms < 200) {
			double t = (double)phase_ms / 200.0;
			double y = h * (0.62 + dir * 0.16 * (t - 0.5) * 2.0);
			if (!g_perf.auto_touch_down) {
				g_perf.auto_touch_down = true;
				g_perf.auto_touch_x = w * 0.5;
				g_perf.auto_touch_y = y;
				ui_boards_touch(0, 99, g_perf.auto_touch_x, y, ms);
			} else {
				g_perf.auto_touch_y = y;
				ui_boards_touch(1, 99, g_perf.auto_touch_x, y, ms);
			}
		} else if (g_perf.auto_touch_down) {
			auto_end_touch(ms);
		}
		return;
	}

	if (g_perf.auto_stage == 4) {
		static const enum ztd_gpu_page pages[] = {
			GPU_PAGE_PIVOT, GPU_PAGE_SETTINGS, GPU_PAGE_MENTIONS,
			GPU_PAGE_PIVOT, GPU_PAGE_MEMBERS, GPU_PAGE_PIVOT
		};
		if (stage_elapsed >= 2600000ULL) {
			perf_scenario_end();
			g_perf.auto_stage = 5;
			g_perf.auto_stage_us = now;
			g_perf.auto_sub = 0;
			g_perf.auto_last_ev_us = 0;
			perf_scenario_begin("chan_switch_gw");
			return;
		}
		if (!ztd_nav_in_transition()) {
			int idx = g_perf.auto_sub % 6;
			enum ztd_gpu_page target = pages[idx];
			if (idx == 3 && g_perf.auto_guild_id[0]) {
				ui_pivot_open_server_pane(g_perf.auto_guild_id, g_perf.auto_guild_name);
			}
			ztd_nav_go(target, (idx < 5) ? 1 : -1);
			g_perf.auto_sub++;
			g_perf.auto_last_ev_us = now;
		}
		return;
	}

	if (g_perf.auto_stage == 5) {
		if (stage_elapsed > 2400000ULL) {
			perf_scenario_end();
			g_perf.auto_stage = 6;
			g_perf.auto_stage_us = now;
			g_perf.auto_sub = 0;
			return;
		}
		if (g_perf.auto_n_chans > 0 && (g_perf.auto_last_ev_us == 0 || now - g_perf.auto_last_ev_us >= 600000ULL)) {
			int idx = g_perf.auto_sub % g_perf.auto_n_chans;
			ui_chat_open(g_perf.auto_chans[idx], g_perf.auto_titles[idx], g_perf.auto_ch_is_dm[idx]);
			g_perf.auto_sub++;
			g_perf.auto_last_ev_us = now;
		}
		return;
	}

	if (g_perf.auto_stage == 6) {
		if (g_perf.auto_sub == 0) {
			g_perf.auto_sub = 1;
			async_snap_trim_idle();
			store_trim_idle();
			media_trim_idle_pool();
			gpu_text_trim_idle();
			gpu_batch_trim_idle(GPU_IDLE_TEX_BUDGET_BYTES);
			malloc_trim(0);
			malloc_trim(0);
		}
		if (stage_elapsed > 2000000ULL) {
			size_t rss = 0, anon = 0, pss = 0;
			g_perf.last_rss_us = 0;
			perf_sample_rss_kb(&rss, &anon, &pss);
			struct mallinfo2 mi = mallinfo2();
			fprintf(stderr,
				"[ZTD_PERF] idle           rss=%.1fMB anon=%.1fMB pss=%.1fMB swap=%.1fMB "
				"gltex=%.1fMB heap(u=%.1fMB h=%.1fMB f=%.1fMB) vma_11m=%d noto_vma=%d pango_thr=%d\n",
				(double)rss / 1024.0, (double)anon / 1024.0, (double)pss / 1024.0,
				(double)g_perf.last_swap_kb / 1024.0,
				(double)g_perf.gl_tex_bytes / (1024.0 * 1024.0),
				(double)mi.uordblks / (1024.0 * 1024.0),
				(double)mi.hblkhd / (1024.0 * 1024.0),
				(double)mi.fordblks / (1024.0 * 1024.0),
				g_perf.last_vma_11m, g_perf.last_noto_vma, g_perf.last_pango_thr);
			fflush(stderr);
			const char *sl = getenv("ZTD_PERF_SLOW");
			if (sl && sl[0] && strcmp(sl, "0") != 0) {
				if (g_perf.auto_n_chans > 0) {
					ui_chat_open(g_perf.auto_chans[0], g_perf.auto_titles[0], g_perf.auto_ch_is_dm[0]);
				}
				g_perf.auto_stage = 7;
				g_perf.auto_stage_us = now;
				g_perf.auto_sub = 0;
				g_perf.auto_last_ev_us = 0;
				return;
			}
			const char *sk = getenv("ZTD_PERF_SOAK");
			if (sk && sk[0] && strcmp(sk, "0") != 0) {
				g_perf.auto_stage = 10;
				g_perf.auto_stage_us = now;
				g_perf.auto_sub = 0;
				g_perf.auto_last_ev_us = 0;
				return;
			}
			g_perf.auto_done = true;
			zmc_quit();
		}
		return;
	}

	/* Opt-in live slow-swipe benchmark (ZTD_PERF_SLOW=1): real zmc.app->touch pipeline at ~90 dp/s, 3 raw samples/VSync */
	if (g_perf.auto_stage == 7) {
		if (g_perf.auto_sub == 0) {
			if (stage_elapsed >= 600000ULL && zmc.app && zmc.app->touch) {
				g_perf.auto_sub = 1;
				g_perf.auto_stage_us = now;
				g_perf.auto_touch_down = false;
				perf_scenario_begin("slow_chat_drag");
			}
			return;
		}
		if (stage_elapsed > 3000000ULL) {
			if (g_perf.auto_touch_down && zmc.app && zmc.app->touch) {
				zmc.app->touch(2, 99, g_perf.auto_touch_x, g_perf.auto_touch_y, ms);
				g_perf.auto_touch_down = false;
			}
			perf_scenario_end();
			ztd_nav_go(GPU_PAGE_PIVOT, -1);
			g_perf.auto_stage = 8;
			g_perf.auto_stage_us = now;
			g_perf.auto_sub = 0;
			g_perf.auto_last_ev_us = 0;
			return;
		}
		if (zmc.app && zmc.app->touch) {
			double t_s = (double)stage_elapsed / 1000000.0;
			/* ~90 dp/s continuous slow vertical drag (reverses at 1.5s to stay inside scroll range) */
			double y = (t_s < 1.5) ? (h * 0.65 - 90.0 * t_s) : (h * 0.65 - 135.0 + 90.0 * (t_s - 1.5));
			if (!g_perf.auto_touch_down) {
				g_perf.auto_touch_down = true;
				g_perf.auto_touch_x = w * 0.5;
				g_perf.auto_touch_y = y;
				zmc.app->touch(0, 99, g_perf.auto_touch_x, y, ms);
			} else {
				/* Push 3 raw motion samples per VSync to prove VSync coalescing under real touch dispatch */
				for (int s = 1; s <= 3; s++) {
					double sy = g_perf.auto_touch_y + (y - g_perf.auto_touch_y) * ((double)s / 3.0);
					zmc.app->touch(1, 99, g_perf.auto_touch_x, sy, ms);
				}
				g_perf.auto_touch_y = y;
			}
		}
		return;
	}

	if (g_perf.auto_stage == 8) {
		if (g_perf.auto_sub == 0) {
			if (stage_elapsed >= 600000ULL && zmc.app && zmc.app->touch) {
				g_perf.auto_sub = 1;
				g_perf.auto_stage_us = now;
				g_perf.auto_touch_down = false;
				perf_scenario_begin("slow_pivot_drag");
			}
			return;
		}
		if (stage_elapsed > 3000000ULL) {
			if (g_perf.auto_touch_down && zmc.app && zmc.app->touch) {
				zmc.app->touch(2, 99, g_perf.auto_touch_x, g_perf.auto_touch_y, ms);
				g_perf.auto_touch_down = false;
			}
			perf_scenario_end();
			const char *sk = getenv("ZTD_PERF_SOAK");
			if (sk && sk[0] && strcmp(sk, "0") != 0) {
				g_perf.auto_stage = 10;
				g_perf.auto_stage_us = now;
				g_perf.auto_sub = 0;
				g_perf.auto_last_ev_us = 0;
				return;
			}
			g_perf.auto_done = true;
			zmc_quit();
			return;
		}
		if (zmc.app && zmc.app->touch) {
			double t_s = (double)stage_elapsed / 1000000.0;
			/* ~90 dp/s continuous slow horizontal drag across dual-pane Pivot (proves S1 freeze fix + scissor clipping) */
			double x = (t_s < 1.5) ? (w * 0.80 - 90.0 * t_s) : (w * 0.80 - 135.0 + 90.0 * (t_s - 1.5));
			if (!g_perf.auto_touch_down) {
				g_perf.auto_touch_down = true;
				g_perf.auto_touch_x = x;
				g_perf.auto_touch_y = h * 0.50;
				zmc.app->touch(0, 99, x, g_perf.auto_touch_y, ms);
			} else {
				for (int s = 1; s <= 3; s++) {
					double sx = g_perf.auto_touch_x + (x - g_perf.auto_touch_x) * ((double)s / 3.0);
					zmc.app->touch(1, 99, sx, g_perf.auto_touch_y, ms);
				}
				g_perf.auto_touch_x = x;
			}
		}
		return;
	}

	/* Opt-in heavy torture & soak suite (ZTD_PERF_SOAK=1) */
	if (g_perf.auto_stage >= 10) {
		int fd_cnt = 0;
		DIR *fdd = opendir("/proc/self/fd");
		if (fdd) {
			while (readdir(fdd)) fd_cnt++;
			closedir(fdd);
			if (fd_cnt >= 2) fd_cnt -= 2;
		}
		if (g_perf.auto_stage == 10) {
			/* Sticker/GIF/Emoji picker open/scroll/close 30+ cycles */
			if (g_perf.auto_sub == 0) {
				size_t rss = 0, anon = 0, pss = 0;
				g_perf.last_rss_us = 0;
				perf_sample_rss_kb(&rss, &anon, &pss);
				fprintf(stderr, "[ZTD_SOAK] start pss=%.1fMB rss=%.1fMB anon=%.1fMB swap=%.1fMB fds=%d\n",
					(double)pss / 1024.0, (double)rss / 1024.0, (double)anon / 1024.0,
					(double)g_perf.last_swap_kb / 1024.0, fd_cnt);
				fflush(stderr);
				if (g_perf.auto_n_chans > 0) {
					ui_chat_open(g_perf.auto_chans[0], g_perf.auto_titles[0], g_perf.auto_ch_is_dm[0]);
				}
				g_perf.auto_sub = 1;
				g_perf.auto_last_ev_us = now;
				return;
			}
			if (now - g_perf.auto_last_ev_us < 180000ULL) return;
			g_perf.auto_last_ev_us = now;
			int cyc = g_perf.auto_sub - 1;
			if (cyc >= 32) {
				ui_boards_back();
				g_perf.auto_stage = 11;
				g_perf.auto_stage_us = now;
				g_perf.auto_sub = 0;
				return;
			}
			int step = cyc % 4;
			if (step == 0) ui_boards_open_stickers(g_app.active_channel_id, "");
			else if (step == 1) {
				ui_boards_touch(0, 99, w * 0.5, h * 0.72, ms);
				ui_boards_touch(1, 99, w * 0.5, h * 0.42, ms + 40);
				ui_boards_touch(2, 99, w * 0.5, h * 0.42, ms + 80);
			} else if (step == 2) ui_boards_open_gifs(g_app.active_channel_id, "");
			else app_handle_back();
			g_perf.auto_sub++;
			return;
		}
		if (g_perf.auto_stage == 11) {
			/* Infinite chat scroll up torture + CopyID + banner clear */
			if (g_perf.auto_sub == 0) {
				platform_copy_text("1104052295974539305");
				ui_chat_clear_banners();
				fprintf(stderr, "[ZTD_SOAK] mid_pickers pss=%.1fMB rss=%.1fMB fds=%d\n",
					(double)g_perf.last_pss_kb / 1024.0, (double)g_perf.last_rss_kb / 1024.0, fd_cnt);
				fflush(stderr);
				g_perf.auto_sub = 1;
				g_perf.auto_last_ev_us = now;
				return;
			}
			if (now - g_perf.auto_last_ev_us < 220000ULL) return;
			g_perf.auto_last_ev_us = now;
			if (g_perf.auto_sub > 20) {
				g_perf.auto_stage = 12;
				g_perf.auto_stage_us = now;
				g_perf.auto_sub = 0;
				return;
			}
			/* Rapid upward drags to trigger paginated history fetches */
			ui_chat_touch(0, 99, w * 0.5, h * 0.30, ms);
			ui_chat_touch(1, 99, w * 0.5, h * 0.72, ms + 30);
			ui_chat_touch(2, 99, w * 0.5, h * 0.72, ms + 60);
			g_perf.auto_sub++;
			return;
		}
		if (g_perf.auto_stage == 12) {
			/* Full-screen media open & swipe-down dismiss 20+ cycles */
			if (now - g_perf.auto_last_ev_us < 220000ULL) return;
			g_perf.auto_last_ev_us = now;
			if (g_perf.auto_sub >= 40) {
				app_handle_back();
				g_perf.auto_stage = 13;
				g_perf.auto_stage_us = now;
				g_perf.auto_sub = 0;
				return;
			}
			if ((g_perf.auto_sub % 2) == 0) {
				ui_media_open_image("", "soak_test.png");
			} else {
				ui_media_touch(GPU_PAGE_MEDIA, 0, 99, w * 0.5, h * 0.40, ms);
				ui_media_touch(GPU_PAGE_MEDIA, 1, 99, w * 0.5, h * 0.72, ms + 40);
				ui_media_touch(GPU_PAGE_MEDIA, 2, 99, w * 0.5, h * 0.78, ms + 80);
			}
			g_perf.auto_sub++;
			return;
		}
		if (g_perf.auto_stage == 13) {
			/* Sustained idle/gateway settle + final leak report */
			if (stage_elapsed < 10000000ULL) return;
			async_snap_trim_idle();
			store_trim_idle();
			media_trim_idle_pool();
			gpu_text_trim_idle();
			gpu_batch_trim_idle(GPU_IDLE_TEX_BUDGET_BYTES);
			malloc_trim(0);
			size_t rss = 0, anon = 0, pss = 0;
			g_perf.last_rss_us = 0;
			perf_sample_rss_kb(&rss, &anon, &pss);
			fprintf(stderr, "[ZTD_SOAK] end pss=%.1fMB rss=%.1fMB anon=%.1fMB swap=%.1fMB fds=%d\n",
				(double)pss / 1024.0, (double)rss / 1024.0, (double)anon / 1024.0,
				(double)g_perf.last_swap_kb / 1024.0, fd_cnt);
			fflush(stderr);
			g_perf.auto_done = true;
			zmc_quit();
		}
	}
}

void perf_bench_gpu_headroom(void (*render_once)(void)) {
	if (!g_perf.no_vsync || !render_once) return;
	EGLDisplay dpy = eglGetCurrentDisplay();
	if (dpy != EGL_NO_DISPLAY) eglSwapInterval(dpy, 0);
	const int iters = 120;
	uint64_t t0 = mono_us();
	for (int i = 0; i < iters; i++) {
		render_once();
	}
	glFinish();
	uint64_t t1 = mono_us();
	double elapsed_ms = (double)(t1 - t0) / 1000.0;
	double fps = elapsed_ms > 0.01 ? (iters * 1000.0 / elapsed_ms) : 0.0;
	fprintf(stderr, "[ZTD_PERF] headroom       iters=%d total_ms=%.2f avg_ms=%.3f fps=%.1f\n",
		iters, elapsed_ms, elapsed_ms / iters, fps);
	fflush(stderr);
}
