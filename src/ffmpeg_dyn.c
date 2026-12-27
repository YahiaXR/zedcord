#define _GNU_SOURCE
#include "ffmpeg_dyn.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

static pthread_mutex_t g_ff_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_ff_state = 0; /* 0 = unloaded, 1 = loaded, -1 = failed */
static struct ztd_ffmpeg_api g_ff_api;

static void *g_h_avutil = NULL;
static void *g_h_swscale = NULL;
static void *g_h_swresample = NULL;
static void *g_h_avcodec = NULL;
static void *g_h_avformat = NULL;

static void *open_first(const char *const *names) {
	for (size_t i = 0; names[i] != NULL; i++) {
		void *h = dlopen(names[i], RTLD_LAZY | RTLD_LOCAL);
		if (h) return h;
	}
	return NULL;
}

static void close_all_locked(void) {
	if (g_h_avformat) { dlclose(g_h_avformat); g_h_avformat = NULL; }
	if (g_h_avcodec) { dlclose(g_h_avcodec); g_h_avcodec = NULL; }
	if (g_h_swresample) { dlclose(g_h_swresample); g_h_swresample = NULL; }
	if (g_h_swscale) { dlclose(g_h_swscale); g_h_swscale = NULL; }
	if (g_h_avutil) { dlclose(g_h_avutil); g_h_avutil = NULL; }
	memset(&g_ff_api, 0, sizeof(g_ff_api));
}

static bool load_sym(void *handle, const char *name, void *dst_ptr) {
	void *sym = dlsym(handle, name);
	if (!sym) return false;
	memcpy(dst_ptr, &sym, sizeof(sym));
	return true;
}

#define LOAD_SYM(handle, field) \
	do { \
		if (!load_sym((handle), #field, &g_ff_api.field)) { \
			goto fail; \
		} \
	} while (0)

bool ztd_ffmpeg_ensure_loaded(void) {
	int state = atomic_load_explicit(&g_ff_state, memory_order_acquire);
	if (state == 1) return true;
	if (state < 0) return false;

	pthread_mutex_lock(&g_ff_lock);
	state = atomic_load_explicit(&g_ff_state, memory_order_relaxed);
	if (state != 0) {
		pthread_mutex_unlock(&g_ff_lock);
		return state == 1;
	}

	static const char *const avutil_names[] = {
		"libavutil.so.61", "libavutil.so.60", "libavutil.so.59",
		"libavutil.so.58", "libavutil.so.57", "libavutil.so", NULL
	};
	static const char *const swscale_names[] = {
		"libswscale.so.10", "libswscale.so.9", "libswscale.so.8",
		"libswscale.so.7", "libswscale.so", NULL
	};
	static const char *const swresample_names[] = {
		"libswresample.so.7", "libswresample.so.6", "libswresample.so.5",
		"libswresample.so.4", "libswresample.so", NULL
	};
	static const char *const avcodec_names[] = {
		"libavcodec.so.63", "libavcodec.so.62", "libavcodec.so.61",
		"libavcodec.so.60", "libavcodec.so.59", "libavcodec.so", NULL
	};
	static const char *const avformat_names[] = {
		"libavformat.so.63", "libavformat.so.62", "libavformat.so.61",
		"libavformat.so.60", "libavformat.so.59", "libavformat.so", NULL
	};

	memset(&g_ff_api, 0, sizeof(g_ff_api));

	/* Load in dependency order: avutil -> swscale/swresample -> avcodec -> avformat. */
	g_h_avutil = open_first(avutil_names);
	if (!g_h_avutil) goto fail;
	g_h_swscale = open_first(swscale_names);
	if (!g_h_swscale) goto fail;
	g_h_swresample = open_first(swresample_names);
	if (!g_h_swresample) goto fail;
	g_h_avcodec = open_first(avcodec_names);
	if (!g_h_avcodec) goto fail;
	g_h_avformat = open_first(avformat_names);
	if (!g_h_avformat) goto fail;

	/* libavformat (7) */
	LOAD_SYM(g_h_avformat, avformat_open_input);
	LOAD_SYM(g_h_avformat, avformat_find_stream_info);
	LOAD_SYM(g_h_avformat, avformat_close_input);
	LOAD_SYM(g_h_avformat, av_find_best_stream);
	LOAD_SYM(g_h_avformat, av_find_input_format);
	LOAD_SYM(g_h_avformat, av_read_frame);
	LOAD_SYM(g_h_avformat, av_seek_frame);

	/* libavcodec (11) */
	LOAD_SYM(g_h_avcodec, avcodec_find_decoder);
	LOAD_SYM(g_h_avcodec, avcodec_alloc_context3);
	LOAD_SYM(g_h_avcodec, avcodec_parameters_to_context);
	LOAD_SYM(g_h_avcodec, avcodec_open2);
	LOAD_SYM(g_h_avcodec, avcodec_free_context);
	LOAD_SYM(g_h_avcodec, avcodec_flush_buffers);
	LOAD_SYM(g_h_avcodec, avcodec_send_packet);
	LOAD_SYM(g_h_avcodec, avcodec_receive_frame);
	LOAD_SYM(g_h_avcodec, av_packet_alloc);
	LOAD_SYM(g_h_avcodec, av_packet_free);
	LOAD_SYM(g_h_avcodec, av_packet_unref);

	/* libavutil (4) */
	LOAD_SYM(g_h_avutil, av_frame_alloc);
	LOAD_SYM(g_h_avutil, av_frame_free);
	LOAD_SYM(g_h_avutil, av_frame_unref);
	LOAD_SYM(g_h_avutil, av_pix_fmt_desc_get);

	/* libswscale (4) */
	LOAD_SYM(g_h_swscale, sws_getContext);
	LOAD_SYM(g_h_swscale, sws_getCachedContext);
	LOAD_SYM(g_h_swscale, sws_scale);
	LOAD_SYM(g_h_swscale, sws_freeContext);

	/* libswresample (5) */
	LOAD_SYM(g_h_swresample, swr_alloc_set_opts2);
	LOAD_SYM(g_h_swresample, swr_init);
	LOAD_SYM(g_h_swresample, swr_get_out_samples);
	LOAD_SYM(g_h_swresample, swr_convert);
	LOAD_SYM(g_h_swresample, swr_free);

	atomic_store_explicit(&g_ff_state, 1, memory_order_release);
	pthread_mutex_unlock(&g_ff_lock);
	return true;

fail:
	close_all_locked();
	atomic_store_explicit(&g_ff_state, -1, memory_order_release);
	pthread_mutex_unlock(&g_ff_lock);
	return false;
}

#undef LOAD_SYM

bool ztd_ffmpeg_is_loaded(void) {
	return atomic_load_explicit(&g_ff_state, memory_order_acquire) == 1;
}

const struct ztd_ffmpeg_api *ztd_ffmpeg_api(void) {
	if (atomic_load_explicit(&g_ff_state, memory_order_acquire) != 1) return NULL;
	return &g_ff_api;
}
