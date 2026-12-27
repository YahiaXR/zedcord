#include "ztdiscord.h"
#include "perf.h"
#include "zrnmetrorender.h"

#include <execinfo.h>
#include <fcntl.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <curl/curl.h>

struct ztd_app_state g_app;
static int g_wake_pipe[2] = { -1, -1 };
static int g_anim_timer_fd = -1;
static uint64_t g_anim_armed_due_ns = UINT64_MAX;

#define CRASH_LOG_PATH "/tmp/zedcord_crash.log"
#define CRASH_LOG_PREV_PATH "/tmp/zedcord_crash.log.prev"

static char g_crash_pane[64] = "init";
static char g_crash_chan[40] = "";
static char g_crash_gw[64] = "";

static enum ztd_gpu_page g_nav_page = GPU_PAGE_LOGIN;
static enum ztd_gpu_page g_nav_from = GPU_PAGE_LOGIN;
static int g_nav_dir = 1;
static bool g_nav_anim = false;
static struct wp81_turnstile g_nav_ts;

static enum active_text_target g_text_target = TEXT_NONE;

static struct input_resampler g_resampler;
static bool g_resampler_inited = false;
static int64_t g_last_frame_ns = 0;

static bool g_osk_shown = false;
static int g_osk_bottom_pt = 0;
static int g_last_vp_w = 0;
static int g_last_vp_h = 0;
static double g_last_usable_h = 0.0;

static bool g_master_loop = false;
static uint64_t g_idle_since_us = 0;
static bool g_idle_trimmed = false;
static bool g_was_picker_or_media = false;
static uint64_t g_post_close_idle_us = 0;
static bool g_post_close_trimmed = false;
static bool g_gl_inited = false;

struct pending_touch {
	bool valid;
	int id;
	double x, y;
	uint32_t time;
};
static struct pending_touch g_pending_touch;
static bool g_touch_owned = false;
static int g_touch_owner_id = -1;

static uint64_t g_last_list_rev = 0;
static uint64_t g_last_msg_rev = 0;
static uint64_t g_last_media_rev = 0;
static uint64_t g_last_pres_rev = 0;
static uint64_t g_last_snap_rev = 0;
static bool g_last_gw_conn = false;

static enum ztd_gpu_page g_bench_page = GPU_PAGE_PIVOT;
static bool g_bench_done_chat = false;
static bool g_bench_done_piv = false;
static bool g_bench_done_emo = false;

static bool is_secondary_page(enum ztd_gpu_page p) {
	return p == GPU_PAGE_SETTINGS || p == GPU_PAGE_MENTIONS || p == GPU_PAGE_MEMBERS;
}

static bool is_media_page(enum ztd_gpu_page p) {
	return p == GPU_PAGE_MEDIA || p == GPU_PAGE_FILE_PICKER;
}

enum ztd_gpu_page ztd_nav_page(void) {
	return g_nav_page;
}

bool ztd_nav_in_transition(void) {
	return g_nav_anim;
}

void ztd_set_text_target(enum active_text_target target) {
	g_text_target = target;
}

enum active_text_target ztd_get_text_target(void) {
	return g_text_target;
}

static enum active_text_target resolve_text_target(void) {
	if (ui_picker_is_typing() || g_text_target == TEXT_PICKER_SEARCH) {
		if (ui_picker_is_open() && ui_picker_is_typing()) return TEXT_PICKER_SEARCH;
	}
	if (ui_boards_is_typing()) return TEXT_PICKER_SEARCH;
	if (is_secondary_page(g_nav_page) && ui_secondary_is_typing(g_nav_page)) {
		return TEXT_SETTINGS_FIELD;
	}
	if (g_nav_page == GPU_PAGE_PIVOT && ui_pivot_active_is_chat() && ui_chat_is_typing()) {
		return TEXT_CHAT_COMPOSER;
	}
	if (g_text_target == TEXT_CHAT_COMPOSER && g_nav_page == GPU_PAGE_PIVOT && ui_pivot_active_is_chat()) {
		return TEXT_CHAT_COMPOSER;
	}
	if (g_text_target == TEXT_LOGIN_FIELD && g_nav_page == GPU_PAGE_LOGIN) {
		return TEXT_LOGIN_FIELD;
	}
	return TEXT_NONE;
}

void ztd_crash_set_context(const char *pane_kind, const char *channel_id, const char *last_gw_event) {
	if (pane_kind) {
		size_t n = strnlen(pane_kind, sizeof(g_crash_pane) - 1);
		memcpy(g_crash_pane, pane_kind, n);
		g_crash_pane[n] = '\0';
	}
	if (channel_id) {
		size_t n = strnlen(channel_id, sizeof(g_crash_chan) - 1);
		memcpy(g_crash_chan, channel_id, n);
		g_crash_chan[n] = '\0';
	}
	if (last_gw_event) {
		size_t n = strnlen(last_gw_event, sizeof(g_crash_gw) - 1);
		memcpy(g_crash_gw, last_gw_event, n);
		g_crash_gw[n] = '\0';
	}
}

struct input_resampler *ztd_global_resampler(void) {
	if (!g_resampler_inited) {
		input_resampler_init(&g_resampler);
		g_resampler_inited = true;
	}
	return &g_resampler;
}

double ztd_usable_h(void) {
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	if (g_osk_shown && g_osk_bottom_pt > 0 && (double)g_osk_bottom_pt < h) {
		return fmax(160.0, (double)g_osk_bottom_pt);
	}
	return h;
}

void ztd_set_keyboard(bool show, int osk_bottom_pt) {
	zmc.page_solid = true;
	zmc.page_rgb = zmc_bg_color();
	g_osk_shown = show;
	g_osk_bottom_pt = show ? osk_bottom_pt : 0;
	if (show) zmc_osk_box(osk_bottom_pt);
	zmc_keyboard(show);
}

void ztd_nav_go(enum ztd_gpu_page page, int dir) {
	if (page != GPU_PAGE_LOGIN && page != GPU_PAGE_PIVOT &&
	    !is_secondary_page(page) && !is_media_page(page)) {
		page = GPU_PAGE_PIVOT;
	}
	if (page == g_nav_page && !g_nav_anim) return;

	enum ztd_gpu_page old_page = g_nav_page;
	if (old_page == GPU_PAGE_LOGIN) {
		ui_login_leave();
	} else if (old_page == GPU_PAGE_PIVOT) {
		if (page != GPU_PAGE_MEMBERS && page != GPU_PAGE_FILE_PICKER && page != GPU_PAGE_MEDIA) {
			ui_pivot_on_leave();
		}
	} else if (is_secondary_page(old_page)) {
		ui_secondary_on_leave(old_page);
	} else if (old_page == GPU_PAGE_MEDIA) {
		ui_media_on_leave(old_page);
	} else if (old_page == GPU_PAGE_FILE_PICKER) {
		ui_file_picker_on_leave();
	}

	if (page == GPU_PAGE_PIVOT) {
		ui_pivot_on_enter();
		ztd_crash_set_context("pivot", g_app.active_channel_id, NULL);
	} else if (is_secondary_page(page)) {
		ui_secondary_on_enter(page);
		ztd_crash_set_context(page == GPU_PAGE_SETTINGS ? "settings" :
			(page == GPU_PAGE_MENTIONS ? "mentions" : "members"),
			g_app.active_channel_id, NULL);
	} else if (page == GPU_PAGE_MEDIA) {
		ztd_crash_set_context("media", g_app.active_channel_id, NULL);
	} else if (page == GPU_PAGE_FILE_PICKER) {
		ztd_crash_set_context("file_picker", g_app.active_channel_id, NULL);
	} else if (page == GPU_PAGE_LOGIN) {
		ztd_crash_set_context("login", "", NULL);
	}

	g_nav_from = old_page;
	g_nav_page = page;
	g_nav_dir = (dir >= 0) ? 1 : -1;
	g_nav_anim = true;
	wp81_turnstile_start(&g_nav_ts, g_nav_dir, platform_now_us());
	wp81_tilt_release_all(platform_now_us());

	g_touch_owned = false;
	g_touch_owner_id = -1;
	g_pending_touch.valid = false;
	g_idle_trimmed = false;
	g_idle_since_us = 0;

	ztd_frame_sync();
	zmc_present();
}

void ztd_nav_close_media_immediate(void) {
	if (g_nav_page != GPU_PAGE_MEDIA && !ui_media_is_exiting()) return;
	ui_media_teardown();
	g_nav_from = GPU_PAGE_PIVOT;
	g_nav_page = GPU_PAGE_PIVOT;
	g_nav_anim = false;
	g_nav_ts.active = false;
	g_touch_owned = false;
	g_touch_owner_id = -1;
	g_pending_touch.valid = false;
	g_idle_trimmed = false;
	g_idle_since_us = 0;
	ui_pivot_on_enter();
	ztd_crash_set_context("pivot", g_app.active_channel_id, NULL);
	ztd_frame_sync();
	zmc_present();
}

static void write_str_fd(int fd, const char *s) {
	if (!s) return;
	size_t n = 0;
	while (n < 256 && s[n]) n++;
	if (n > 0) (void)!write(fd, s, n);
}

static void write_u64_dec_fd(int fd, uint64_t v) {
	char buf[24];
	int i = 0;
	if (v == 0) {
		buf[i++] = '0';
	} else {
		char tmp[24];
		int k = 0;
		while (v > 0 && k < 24) {
			tmp[k++] = (char)('0' + (v % 10));
			v /= 10;
		}
		while (k > 0) buf[i++] = tmp[--k];
	}
	(void)!write(fd, buf, (size_t)i);
}

static void write_i64_dec_fd(int fd, int64_t v) {
	if (v < 0) {
		(void)!write(fd, "-", 1);
		write_u64_dec_fd(fd, (uint64_t)(-(v + 1)) + 1ULL);
	} else {
		write_u64_dec_fd(fd, (uint64_t)v);
	}
}

static void write_ptr_hex_fd(int fd, const void *p) {
	static const char hex[] = "0123456789abcdef";
	uintptr_t v = (uintptr_t)p;
	char buf[20];
	buf[0] = '0';
	buf[1] = 'x';
	int i = 2;
	bool started = false;
	for (int s = (int)(sizeof(uintptr_t) * 8) - 4; s >= 0; s -= 4) {
		unsigned d = (unsigned)((v >> s) & 0xFu);
		if (d || started || s == 0) {
			started = true;
			buf[i++] = hex[d];
		}
	}
	(void)!write(fd, buf, (size_t)i);
}

static void crash_handler(int sig, siginfo_t *info, void *uctx) {
	(void)uctx;
	(void)rename(CRASH_LOG_PATH, CRASH_LOG_PREV_PATH);
	int fd = open(CRASH_LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0) {
		char tname[32];
		tname[0] = '\0';
#ifdef _GNU_SOURCE
		(void)pthread_getname_np(pthread_self(), tname, sizeof(tname));
#endif
		write_str_fd(fd, "sig=");
		write_i64_dec_fd(fd, (int64_t)sig);
		write_str_fd(fd, " code=");
		write_i64_dec_fd(fd, info ? (int64_t)info->si_code : 0);
		write_str_fd(fd, " addr=");
		write_ptr_hex_fd(fd, info ? info->si_addr : NULL);
		write_str_fd(fd, " thread=");
		write_str_fd(fd, tname[0] ? tname : "?");
		write_str_fd(fd, " page=");
		write_i64_dec_fd(fd, (int64_t)g_nav_page);
		write_str_fd(fd, " pane=");
		write_str_fd(fd, g_crash_pane);
		write_str_fd(fd, " chan=");
		write_str_fd(fd, g_crash_chan);
		write_str_fd(fd, " last_gw=");
		write_str_fd(fd, g_crash_gw);
		write_str_fd(fd, "\n");
		void *bt[48];
		int frames = backtrace(bt, 48);
		backtrace_symbols_fd(bt, frames, fd);
		close(fd);
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static bool dispatch_touch(int phase, int id, double x, double y, uint32_t time) {
	if (g_nav_page == GPU_PAGE_MEDIA) return ui_media_touch(g_nav_page, phase, id, x, y, time);
	if (g_nav_page == GPU_PAGE_FILE_PICKER) return ui_file_picker_touch(phase, id, x, y, time);
	if (ui_profile_card_is_open()) {
		if (ui_profile_card_touch(phase, id, x, y, time, ztd_usable_h())) return true;
	}
	if (g_nav_page == GPU_PAGE_PIVOT && (ui_pivot_has_context_menu() || ui_chat_has_context_menu())) {
		return ui_pivot_touch(phase, id, x, y, time);
	}
	if (ui_boards_touch(phase, id, x, y, time)) return true;
	if (g_nav_page == GPU_PAGE_LOGIN) return ui_login_touch(phase, id, x, y, time);
	if (g_nav_page == GPU_PAGE_PIVOT) return ui_pivot_touch(phase, id, x, y, time);
	if (is_secondary_page(g_nav_page)) return ui_secondary_touch(g_nav_page, phase, id, x, y, time);
	return false;
}

static void flush_pending_touch(void) {
	if (!g_pending_touch.valid) return;
	struct pending_touch pt = g_pending_touch;
	g_pending_touch.valid = false;
	struct input_resampler *ir = ztd_global_resampler();
	float rx = (float)pt.x, ry = (float)pt.y, dx = 0.0f, dy = 0.0f;
	if (input_resampler_is_active(ir) &&
	    input_resample_at(ir, input_mono_ns(), &rx, &ry, &dx, &dy, 1.0f)) {
		pt.x = (double)rx;
		pt.y = (double)ry;
	}
	(void)dispatch_touch(1, pt.id, pt.x, pt.y, pt.time);
}

static void draw_page(enum ztd_gpu_page p) {
	if (p == GPU_PAGE_LOGIN) ui_login_render();
	else if (p == GPU_PAGE_PIVOT) ui_pivot_render();
	else if (is_secondary_page(p)) ui_secondary_render(p);
	else if (p == GPU_PAGE_MEDIA) ui_media_render(p);
	else if (p == GPU_PAGE_FILE_PICKER) ui_file_picker_render();
}

static void master_frame_step(void) {
	flush_pending_touch();
	(void)wp81_tilt_step(platform_now_us());
	if (ui_boards_wants_frame()) ui_boards_step_frame();
	if (g_nav_page == GPU_PAGE_LOGIN && ui_login_wants_frame()) ui_login_step_frame();
	else if (g_nav_page == GPU_PAGE_PIVOT && ui_pivot_wants_frame()) ui_pivot_step_frame();
	else if (is_secondary_page(g_nav_page) && ui_secondary_wants_frame(g_nav_page)) ui_secondary_step_frame(g_nav_page);
	else if (g_nav_page == GPU_PAGE_MEDIA && ui_media_wants_frame(g_nav_page)) ui_media_step_frame(g_nav_page);
	else if (g_nav_page == GPU_PAGE_FILE_PICKER && ui_file_picker_wants_frame()) ui_file_picker_step_frame();
	if (perf_auto_active()) perf_auto_tick();
	ztd_frame_sync();
	if (!zmc.frame && (g_master_loop || zmc.dirty)) zmc_present();
}

static void sync_anim_timer(uint64_t next_due_ns, uint64_t now_ns) {
	if (g_anim_timer_fd < 0) return;
	bool want_timer = (next_due_ns != UINT64_MAX && next_due_ns > 0 && next_due_ns > now_ns + 20000000ULL);
	if (!want_timer) {
		if (g_anim_armed_due_ns != UINT64_MAX) {
			struct itimerspec disarm;
			memset(&disarm, 0, sizeof(disarm));
			timerfd_settime(g_anim_timer_fd, 0, &disarm, NULL);
			g_anim_armed_due_ns = UINT64_MAX;
		}
		return;
	}
	/* Avoid redundant syscalls if already armed within 1 ms of target */
	if (g_anim_armed_due_ns != UINT64_MAX) {
		uint64_t diff = (next_due_ns > g_anim_armed_due_ns)
			? (next_due_ns - g_anim_armed_due_ns)
			: (g_anim_armed_due_ns - next_due_ns);
		if (diff < 1000000ULL) return;
	}
	struct itimerspec spec;
	memset(&spec, 0, sizeof(spec));
	spec.it_value.tv_sec = (time_t)(next_due_ns / 1000000000ULL);
	spec.it_value.tv_nsec = (long)(next_due_ns % 1000000000ULL);
	if (timerfd_settime(g_anim_timer_fd, TFD_TIMER_ABSTIME, &spec, NULL) == 0) {
		g_anim_armed_due_ns = next_due_ns;
	}
}

void ztd_frame_sync(void) {
	uint64_t now_ns = (uint64_t)input_mono_ns();
	uint64_t next_due = media_next_anim_due_ns();
	bool anim_ready = media_anim_has_ready_frame();
	bool anim_due = anim_ready || (next_due == 0) ||
	                (next_due != UINT64_MAX && next_due <= now_ns + 20000000ULL);
	sync_anim_timer(anim_ready ? 0 : next_due, now_ns);
	bool want = g_nav_anim || g_touch_owned || g_pending_touch.valid ||
	            wp81_tilt_any_active() || ui_login_wants_frame() || ui_pivot_wants_frame() ||
	            ui_chat_wants_frame() || ui_boards_wants_frame() ||
	            ui_secondary_wants_frame(g_nav_page) ||
	            (g_nav_page == GPU_PAGE_MEDIA && ui_media_wants_frame(g_nav_page)) ||
	            (g_nav_page == GPU_PAGE_FILE_PICKER && ui_file_picker_wants_frame()) ||
	            audio_msg_any_playing() || anim_due || perf_auto_active();
	if (want) {
		g_idle_trimmed = false;
		g_idle_since_us = 0;
		if (!g_master_loop) {
			g_master_loop = true;
			zmc_on_frame(master_frame_step);
		}
	} else if (g_master_loop) {
		g_master_loop = false;
		zmc_on_frame(NULL);
		g_idle_since_us = platform_now_us();
	}
}

static void anim_wake_ready(int fd, void *data) {
	(void)fd;
	(void)data;
	media_anim_drain_wake();
	uint64_t now_ns = (uint64_t)input_mono_ns();
	uint64_t next_due = media_next_anim_due_ns();
	bool due_now = media_anim_has_ready_frame() || (next_due == 0) ||
	               (next_due != UINT64_MAX && next_due <= now_ns);
	ztd_frame_sync();
	if (due_now) {
		zmc_present();
	}
}

static void anim_timer_ready(int fd, void *data) {
	(void)data;
	uint64_t ticks = 0;
	while (read(fd, &ticks, sizeof(ticks)) > 0) {}
	g_anim_armed_due_ns = UINT64_MAX;
	uint64_t now_ns = (uint64_t)input_mono_ns();
	uint64_t next_due = media_next_anim_due_ns();
	bool due_now = media_anim_has_ready_frame() || (next_due == 0) ||
	               (next_due != UINT64_MAX && next_due <= now_ns + 2000000ULL);
	ztd_frame_sync();
	if (due_now) {
		zmc_present();
	}
}

static void perf_timer_tick(void) {
	if (!g_master_loop && perf_auto_active()) {
		perf_auto_tick();
		ztd_frame_sync();
	}
}

static void idle_trim_tick(void) {
	if (perf_auto_active()) {
		perf_auto_tick();
		ztd_frame_sync();
		return;
	}
	bool in_pm = ui_picker_is_open() || (g_nav_page == GPU_PAGE_MEDIA);
	if (in_pm) {
		g_was_picker_or_media = true;
		g_post_close_idle_us = 0;
		g_post_close_trimmed = false;
	} else if (g_was_picker_or_media && g_post_close_idle_us == 0 && !g_master_loop) {
		g_post_close_idle_us = platform_now_us();
	}
	if (!g_master_loop) {
		uint64_t next_due = media_next_anim_due_ns();
		uint64_t now_ns = (uint64_t)input_mono_ns();
		if (media_anim_has_ready_frame() || next_due == 0 ||
		    (next_due != UINT64_MAX && next_due <= now_ns + 20000000ULL)) {
			ztd_frame_sync();
			zmc_present();
			return;
		}
		if (next_due != UINT64_MAX) {
			sync_anim_timer(next_due, now_ns);
		}
		if (audio_msg_any_playing()) {
			ztd_frame_sync();
			zmc_present();
			return;
		}
	}
	if (g_master_loop || g_touch_owned) return;
	uint64_t now_us = platform_now_us();
	if (!g_idle_trimmed) {
		if (g_idle_since_us == 0) {
			g_idle_since_us = now_us;
			return;
		}
		if (now_us - g_idle_since_us >= 8000000ULL) {
			g_idle_trimmed = true;
			async_snap_trim_idle();
			store_trim_idle();
			media_trim_idle_pool();
			gpu_text_trim_idle();
			gpu_batch_trim_idle(GPU_IDLE_TEX_BUDGET_BYTES);
			malloc_trim(0);
		}
	}
	if (g_was_picker_or_media && !g_post_close_trimmed && !in_pm && g_post_close_idle_us > 0) {
		if (now_us - g_post_close_idle_us >= 8000000ULL) {
			g_post_close_trimmed = true;
			g_was_picker_or_media = false;
			g_post_close_idle_us = 0;
			media_trim_idle_pool();
			async_snap_trim_idle();
			store_trim_idle();
			malloc_trim(0);
		}
	}
}

static void pipe_ready(int fd, void *data) {
	(void)data;
	char buf[128];
	while (read(fd, buf, sizeof(buf)) > 0) {}

	char tok[256];
	if (g_nav_page == GPU_PAGE_LOGIN && auth_qr_poll_done(tok, sizeof(tok))) {
		ui_login_leave();
		auth_qr_stop();
		gateway_start();
		rest_bootstrap_async();
		ztd_nav_go(GPU_PAGE_PIVOT, 1);
		return;
	}

	if (g_nav_page == GPU_PAGE_LOGIN) {
		zmc_present();
		return;
	}

	bool gw = gateway_is_connected();
	if (gw != g_last_gw_conn) {
		g_last_gw_conn = gw;
	}

	bool in_chat = (g_nav_page == GPU_PAGE_PIVOT && ui_pivot_active_is_chat());
	static char g_last_chan_id[32];
	if (strcmp(g_last_chan_id, g_app.active_channel_id) != 0) {
		snprintf(g_last_chan_id, sizeof(g_last_chan_id), "%.31s", g_app.active_channel_id);
		g_last_msg_rev = (in_chat && g_app.active_channel_id[0])
			? store_chan_msg_revision(g_app.active_channel_id) : 0;
	}

	uint64_t lr = store_list_revision();
	uint64_t mr = (in_chat && g_app.active_channel_id[0])
		? store_chan_msg_revision(g_app.active_channel_id) : g_last_msg_rev;
	uint64_t medr = media_revision();
	uint64_t pr = store_presence_revision();
	uint64_t sr = async_snap_revision();

	bool list_chg = (lr != g_last_list_rev);
	bool msg_chg = in_chat && (mr != g_last_msg_rev);
	bool med_chg = (medr != g_last_media_rev);
	bool pres_chg = (pr != g_last_pres_rev);
	bool snap_chg = (sr != g_last_snap_rev);
	g_last_list_rev = lr;
	g_last_msg_rev = mr;
	g_last_media_rev = medr;
	g_last_pres_rev = pr;
	g_last_snap_rev = sr;

	if (list_chg) async_snap_notify_lists_dirty();
	if (pres_chg) async_snap_notify_presence_dirty();
	if (msg_chg && g_app.active_channel_id[0]) async_snap_notify_chat_dirty(g_app.active_channel_id);

	static uint64_t last_bg_wake = 0;
	static uint64_t last_pres_wake = 0;
	uint64_t now = platform_now_ms();
	bool urgent = list_chg || msg_chg || snap_chg || media_anim_has_ready_frame();
	if (!urgent) {
		uint64_t med_gap = ui_picker_is_open() ? 16 : 33;
		if (med_chg && now - last_bg_wake >= med_gap) {
			last_bg_wake = now;
		} else if (pres_chg && !in_chat && now - last_pres_wake >= 2000) {
			last_pres_wake = now;
		} else {
			return;
		}
	} else {
		last_bg_wake = now;
	}

	if (list_chg || msg_chg || med_chg || (pres_chg && !in_chat) || snap_chg) {
		zmc_present();
	}
	ztd_frame_sync();
}

static double render(cairo_t *cr, int page) {
	(void)cr;
	(void)page;
	zmc.page_solid = true;
	zmc.page_rgb = zmc_bg_color();
	return zmc.height;
}

static void on_text(const char *typed) {
	if (!typed || !typed[0]) return;
	enum active_text_target tgt = resolve_text_target();
	if (tgt == TEXT_PICKER_SEARCH) {
		if (ui_picker_is_open() && ui_picker_is_typing()) ui_picker_text(typed);
		else ui_boards_text(typed);
	} else if (tgt == TEXT_SETTINGS_FIELD) {
		ui_secondary_text(g_nav_page, typed);
	} else if (tgt == TEXT_CHAT_COMPOSER) {
		if (strcmp(typed, "\n") == 0) ui_chat_flush_preedit();
		ui_chat_text(typed);
	}
	ztd_frame_sync();
	zmc_present();
}

static void on_preedit(const char *text, int cursor_begin, int cursor_end) {
	enum active_text_target tgt = resolve_text_target();
	if (tgt == TEXT_PICKER_SEARCH && ui_picker_is_open()) {
		ui_picker_preedit(text ? text : "", cursor_begin, cursor_end);
	} else if (tgt == TEXT_CHAT_COMPOSER) {
		ui_chat_preedit(text ? text : "", cursor_begin, cursor_end);
	}
	ztd_frame_sync();
	zmc_present();
}

static void on_delete_bytes(uint32_t before_bytes) {
	if (before_bytes == 0) return;
	enum active_text_target tgt = resolve_text_target();
	if (tgt == TEXT_PICKER_SEARCH && ui_picker_is_open()) {
		ui_picker_delete_bytes(before_bytes);
	} else if (tgt == TEXT_CHAT_COMPOSER) {
		ui_chat_delete_bytes(before_bytes);
	} else if (tgt == TEXT_SETTINGS_FIELD) {
		ui_secondary_text(g_nav_page, "\b");
	}
	ztd_frame_sync();
	zmc_present();
}

static void bench_render_current(void) {
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	gpu_batch_begin_frame(zmc.width, zmc.height, scale, true, zmc_bg_color());
	if (!ui_boards_covers_screen()) draw_page(g_bench_page);
	ui_boards_overlay();
	gpu_batch_end_frame();
}

static void overlay(int page) {
	(void)page;
	int scale = zmc.scale > 0 ? zmc.scale : 1;
	if (!g_gl_inited) {
		g_gl_inited = true;
		gpu_batch_init();
		gpu_text_init(scale);
		wp81_icons_init();
		gpu_text_prewarm_common();
		malloc_trim(0);
		gpu_batch_set_no_vsync(true);
	}
	if (!g_nav_anim) media_gpu_pump_budgeted(4, 2500000ULL);
	int64_t frame_ns = input_mono_ns();
	if (g_last_frame_ns > 0) {
		input_resampler_update_frame_period(ztd_global_resampler(), frame_ns - g_last_frame_ns);
	}
	g_last_frame_ns = frame_ns;
	double cur_usable = ztd_usable_h();
	if (zmc.width != g_last_vp_w || zmc.height != g_last_vp_h || fabs(cur_usable - g_last_usable_h) > 0.5) {
		g_last_vp_w = zmc.width;
		g_last_vp_h = zmc.height;
		g_last_usable_h = cur_usable;
		ui_pivot_resized();
		ui_chat_resized();
		ui_media_resized();
		ui_file_picker_resized();
		ui_picker_resized();
		ui_profile_card_resized();
		if (g_osk_shown && g_osk_bottom_pt > 0) zmc_osk_box(g_osk_bottom_pt);
	}
	gpu_text_set_scale(scale);
	zmc.page_solid = true;
	zmc.page_rgb = zmc_bg_color();

	flush_pending_touch();
	perf_frame_begin();
	gpu_batch_begin_frame(zmc.width, zmc.height, scale, true, zmc_bg_color());

	if (g_nav_anim) {
		bool is_out = false, done = false;
		float deg = 0.0f, al = 1.0f;
		wp81_turnstile_eval_page(&g_nav_ts, platform_now_us(), 0, &is_out, &deg, &al, &done);
		if (done) {
			g_nav_anim = false;
			g_nav_ts.active = false;
			draw_page(g_nav_page);
		} else {
			double hinge_x = (double)(WP81_TURNSTILE_HINGE_FRAC * (float)(zmc.width > 0 ? zmc.width : 360));
			gpu_batch_push_turnstile(hinge_x, (double)deg, 0.0, 0.0);
			gpu_batch_push_alpha(al);
			draw_page(is_out ? g_nav_from : g_nav_page);
			gpu_batch_pop_alpha();
			gpu_batch_pop_transform();
		}
	} else if (g_nav_page == GPU_PAGE_MEDIA && ui_media_needs_underlay()) {
		ui_pivot_render();
		gpu_batch_scissor_reset();
		ui_media_render(GPU_PAGE_MEDIA);
	} else if (!ui_boards_covers_screen()) {
		draw_page(g_nav_page);
	}

	if (!is_media_page(g_nav_page)) ui_boards_overlay();
	gpu_batch_end_frame();

	if (g_nav_page == GPU_PAGE_MEDIA && ui_media_ready_for_teardown()) {
		ztd_nav_close_media_immediate();
		perf_frame_end(false);
		return;
	}
	bool active_motion = g_nav_anim || wp81_tilt_any_active() || ui_chat_wants_frame() || ui_pivot_wants_frame() ||
	                     ui_boards_wants_frame() || ui_secondary_wants_frame(g_nav_page) ||
	                     (g_nav_page == GPU_PAGE_MEDIA && ui_media_wants_frame(g_nav_page)) ||
	                     (g_nav_page == GPU_PAGE_FILE_PICKER && ui_file_picker_wants_frame()) ||
	                     audio_msg_any_playing();
	perf_frame_end(active_motion);

	if (perf_bench_no_vsync() && perf_auto_active()) {
		const char *sn = perf_scenario_name();
		if (sn[0] && ((!g_bench_done_chat && strcmp(sn, "chat_scroll") == 0) ||
		              (!g_bench_done_piv && strcmp(sn, "pivot_swipe") == 0) ||
		              (!g_bench_done_emo && strcmp(sn, "emoji_picker") == 0))) {
			if (strcmp(sn, "chat_scroll") == 0) g_bench_done_chat = true;
			else if (strcmp(sn, "pivot_swipe") == 0) g_bench_done_piv = true;
			else g_bench_done_emo = true;
			g_bench_page = g_nav_page;
			fprintf(stderr, "[ZTD_PERF] headroom_label %s\n", sn);
			perf_bench_gpu_headroom(bench_render_current);
		}
	}
	ztd_frame_sync();
}

static bool on_touch(int phase, int id, double x, double y, uint32_t time) {
	struct input_resampler *ir = ztd_global_resampler();
	int64_t now_ns = input_mono_ns();
	g_idle_trimmed = false;
	g_idle_since_us = 0;
	if (phase == 0) {
		input_resampler_push_down(ir, id, (float)x, (float)y, now_ns);
		flush_pending_touch();
		bool owned = dispatch_touch(0, id, x, y, time);
		if (owned) {
			g_touch_owned = true;
			g_touch_owner_id = id;
			media_set_touch_active(true);
		}
		ztd_frame_sync();
		return owned;
	}
	if (phase == 1) {
		input_resampler_push_move(ir, id, (float)x, (float)y, now_ns);
		if (!g_touch_owned || id != g_touch_owner_id) {
			return dispatch_touch(1, id, x, y, time);
		}
		if (g_pending_touch.valid && g_pending_touch.id != id) flush_pending_touch();
		g_pending_touch.id = id;
		g_pending_touch.x = x;
		g_pending_touch.y = y;
		g_pending_touch.time = time;
		g_pending_touch.valid = true;
		ztd_frame_sync();
		return true;
	}
	float lx = (float)x, ly = (float)y;
	if (input_resampler_last_pos(ir, id, &lx, &ly)) {
		x = (double)lx;
		y = (double)ly;
	}
	if (phase == 3) {
		input_resampler_cancel(ir);
		wp81_tilt_release_all(platform_now_us());
	} else {
		input_resampler_push_up(ir, id, now_ns);
	}
	flush_pending_touch();
	bool res = dispatch_touch(phase, id, x, y, time);
	if (id == g_touch_owner_id || phase == 3) {
		g_touch_owned = false;
		g_touch_owner_id = -1;
		media_set_touch_active(false);
	}
	ztd_frame_sync();
	return res;
}

static void on_resized(void) {
	g_last_vp_w = zmc.width;
	g_last_vp_h = zmc.height;
	g_last_usable_h = ztd_usable_h();
	ui_pivot_resized();
	ui_chat_resized();
	ui_media_resized();
	ui_file_picker_resized();
	ui_picker_resized();
	ui_profile_card_resized();
	if (g_osk_shown && g_osk_bottom_pt > 0) zmc_osk_box(g_osk_bottom_pt);
	ztd_frame_sync();
}

bool app_handle_back(void) {
	wp81_tilt_release_all(platform_now_us());
	/* 1. Context menu open -> dismiss */
	if (g_nav_page == GPU_PAGE_PIVOT && (ui_pivot_has_context_menu() || ui_chat_has_context_menu())) {
		if (ui_chat_has_context_menu() && ui_chat_back()) return true;
		if (ui_pivot_back()) return true;
	}
	/* 2. Full-screen media viewer open -> trigger smooth WP8.1 exit animation */
	if (g_nav_page == GPU_PAGE_MEDIA) return ui_media_back(g_nav_page);
	/* 3. Docked Emoji/Sticker/GIF picker open -> close picker */
	if (ui_picker_is_open() || ui_boards_back()) {
		if (ui_picker_is_open()) {
			ui_picker_close();
			ztd_frame_sync();
			zmc_present();
		}
		return true;
	}
	/* 4. OSK active -> dismiss OSK */
	if (g_osk_shown) {
		ztd_set_keyboard(false, 0);
		if (g_nav_page == GPU_PAGE_PIVOT && ui_pivot_active_is_chat() && ui_chat_is_typing()) {
			ui_chat_back();
		}
		ztd_frame_sync();
		zmc_present();
		return true;
	}
	/* 5. Edit/Reply banner active -> cancel edit/reply & clear banner */
	if (g_nav_page == GPU_PAGE_PIVOT && ui_pivot_active_is_chat() && ui_chat_has_active_banner()) {
		ui_chat_clear_banners();
		ztd_frame_sync();
		zmc_present();
		return true;
	}
	/* 6. Profile card open -> dismiss profile card */
	if (ui_profile_card_is_open()) return ui_profile_card_back();
	/* 7. File picker open -> navigate up parent dir or close */
	if (g_nav_page == GPU_PAGE_FILE_PICKER) return ui_file_picker_back();
	if (g_nav_page == GPU_PAGE_LOGIN) return false;
	/* 8. Sub-screen open (Settings / Mentions / Members) -> Turnstile pop back */
	if (is_secondary_page(g_nav_page)) return ui_secondary_back(g_nav_page);
	/* 9. Dynamic Pivot pane -> slide back to parent pane */
	if (g_nav_page == GPU_PAGE_PIVOT) {
		if (ui_pivot_back()) return true;
		return false;
	}
	ztd_nav_go(GPU_PAGE_PIVOT, -1);
	return true;
}

static bool on_back(void) {
	return app_handle_back();
}

static void on_wheel(double dy, double x, double y) {
	(void)x;
	(void)y;
	if (g_nav_page == GPU_PAGE_PIVOT) {
		if (ui_boards_covers_screen()) ui_boards_wheel(dy);
		else if (ui_pivot_active_is_chat()) ui_chat_wheel(dy);
		else ui_pivot_wheel(dy);
	} else if (is_secondary_page(g_nav_page)) {
		ui_boards_wheel(dy);
	}
	ztd_frame_sync();
	zmc_present();
}

static struct zmc_app app = {
	.app_id = "zedcord",
	.title = ZEDCORD_APP_NAME,
	.caps = ZEDCORD_APP_NAME,
	.render = render,
	.back = on_back,
	.text = on_text,
	.preedit = on_preedit,
	.delete_bytes = on_delete_bytes,
	.overlay = overlay,
	.touch = on_touch,
	.resized = on_resized,
	.fixed = true,
	.theme_managed = true,
	.wheel = on_wheel,
	.overlay_above_header = true,
};

int main(int argc, char **argv) {
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-V") == 0) {
			printf("%s %s\n", ZEDCORD_APP_NAME, ZEDCORD_VERSION_STR);
			return 0;
		}
		if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			printf("%s %s\nUsage: %s [--version] [--accent NAME|#RRGGBB] [--light|--dark] [--render PAGE OUT.png]\n",
				ZEDCORD_APP_NAME, ZEDCORD_VERSION_STR, argv[0]);
			return 0;
		}
	}

	signal(SIGPIPE, SIG_IGN);
	mallopt(M_ARENA_MAX, 2);
	mallopt(M_MMAP_THRESHOLD, 65536);
	mallopt(M_TRIM_THRESHOLD, 131072);

	curl_global_init(CURL_GLOBAL_DEFAULT);
	memset(&g_app, 0, sizeof(g_app));
	perf_init();
	const char *pf = getenv("ZTMETRO_PERFLOG");
	g_app.log_perf = (pf && strcmp(pf, "0") != 0);

	zedcord_migrate_legacy_dirs();
	struct ztd_config cfg;
	bool has_token = config_load(&cfg);
	platform_apply_theme_from_config(&cfg);

	bool render_req = false;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--accent") == 0 && i + 1 < argc) {
			setenv("ZEDCORD_ACCENT", argv[++i], 1);
			platform_apply_theme_from_config(&cfg);
		} else if (strcmp(argv[i], "--light") == 0) {
			setenv("ZEDCORD_THEME", "light", 1);
			platform_apply_theme_from_config(&cfg);
		} else if (strcmp(argv[i], "--dark") == 0) {
			setenv("ZEDCORD_THEME", "dark", 1);
			platform_apply_theme_from_config(&cfg);
		} else if (strcmp(argv[i], "--render") == 0 && i + 2 < argc) {
			i += 2;
			render_req = true;
		}
	}

	if (render_req) {
		curl_global_cleanup();
		return 1;
	}

	if (pipe2(g_wake_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
		g_wake_pipe[0] = g_wake_pipe[1] = -1;
	}
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = crash_handler;
	sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGABRT, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGFPE, &sa, NULL);

	store_init(g_wake_pipe[1]);
	fake_nitro_load(NULL, &g_app.fake_nitro);
	g_app.self_premium_type = cfg.premium_type;
	async_snap_init();
	media_init();
	audio_msg_init();
	rest_init();

	if (g_wake_pipe[0] >= 0) zmc_watch_fd(g_wake_pipe[0], pipe_ready, NULL);
	if (media_anim_wake_fd() >= 0) zmc_watch_fd(media_anim_wake_fd(), anim_wake_ready, NULL);
	g_anim_timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	if (g_anim_timer_fd >= 0) zmc_watch_fd(g_anim_timer_fd, anim_timer_ready, NULL);

	if (has_token) {
		g_nav_page = GPU_PAGE_PIVOT;
		g_nav_from = GPU_PAGE_PIVOT;
		ztd_crash_set_context("pivot", "", "startup");
		gateway_start();
		rest_bootstrap_async();
	} else {
		g_nav_page = GPU_PAGE_LOGIN;
		g_nav_from = GPU_PAGE_LOGIN;
		ztd_crash_set_context("login", "", "startup");
		auth_qr_start();
	}

	if (perf_auto_active()) zmc_every(16, perf_timer_tick);
	else zmc_every(500, idle_trim_tick);

	ZedcordPlatformMode plat = zedcord_detect_platform();
	app.app_id = zedcord_is_ztos(plat) ? "ztos.zedcord" : "zedcord";

	if (g_app.log_perf) {
		fprintf(stderr, "[zedcord] start page=%d platform=%s ztos=%d accent=#%06X theme=%s\n",
			(int)g_nav_page, zedcord_platform_label(plat), zedcord_is_ztos(plat) ? 1 : 0,
			zmc.accent & 0xFFFFFFu, zmc.theme == ZMC_THEME_LIGHT ? "light" : "dark");
	}

	zmc.page_solid = true;
	zmc.page_rgb = zmc_bg_color();
	int rc = zmc_run(&app, 0);

	if (g_anim_timer_fd >= 0) { close(g_anim_timer_fd); g_anim_timer_fd = -1; }
	auth_qr_stop();
	gateway_stop();
	audio_msg_shutdown();
	rest_shutdown();
	async_snap_shutdown();
	media_shutdown();
	media_shutdown_gpu();
	wp81_icons_shutdown();
	gpu_text_shutdown();
	gpu_batch_shutdown();
	store_close();
	curl_global_cleanup();
	return rc;
}
