#include "ztdiscord.h"
#include "input_resampler.h"
#include "ffmpeg_dyn.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#define VID_AUD_CAP (48000u * 4u)
#define MEDIA_GALLERY_MAX 16
#define MEDIA_GAL_GUTTER 20.0
#define MEDIA_GAL_SNAP_MS 280.0
#define MEDIA_GAL_RESIST 0.35
#define MEDIA_GAL_FLICK_VEL 500.0
#define MEDIA_DISMISS_MS 220.0
#define MEDIA_DISMISS_DIST 110.0
#define MEDIA_DISMISS_VEL 700.0

struct vid_ctx {
	char url[512];
	_Atomic bool stop;
	_Atomic bool paused;
	_Atomic int64_t seek_to_ms;
	_Atomic bool has_new_frame;
	_Atomic int front_idx;
	_Atomic int buf_in_use;
	_Atomic int width;
	_Atomic int height;
	_Atomic int64_t pos_ms;
	_Atomic int64_t dur_ms;
	_Atomic unsigned rev;
	_Atomic int err_flag;
	char err[96];
	uint16_t *buf[2];
	int buf_stride[2];
	_Atomic int refs;

	struct pw_thread_loop *pw_loop;
	struct pw_stream *pw_stream;
	int16_t aud_ring[VID_AUD_CAP];
	_Atomic size_t aud_r;
	_Atomic size_t aud_w;
	_Atomic bool aud_flush;
};

static bool g_media_is_video = false;
static char g_media_url[512];
static char g_media_filename[160];
static struct media_gallery_item g_gallery[MEDIA_GALLERY_MAX];
static int g_gallery_count = 0;
static int g_gallery_idx = 0;
static double g_gal_offset_x = 0.0;
static bool g_gal_snapping = false;
static double g_gal_snap_from = 0.0;
static double g_gal_snap_to = 0.0;
static uint64_t g_gal_snap_start_us = 0;
static int g_gal_snap_target_idx = 0;
static double g_gal_vel_x = 0.0;
static bool g_gal_dragging = false;

static pthread_mutex_t g_save_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_save_filename[160];
static char g_save_status[256];
static uint64_t g_save_status_until = 0;

static double g_zoom = 1.0;
static double g_pan_x = 0.0, g_pan_y = 0.0;
static double g_drag_last_x = 0.0, g_drag_last_y = 0.0;
static bool g_dragging = false;
static bool g_touch_active = false;
static int g_touch_id = -1;
static double g_touch_down_x = 0.0, g_touch_down_y = 0.0;
static uint64_t g_touch_last_us = 0;
static bool g_touch_moved = false;
static int g_axis_lock = 0; /* 0 = none, 1 = horiz gallery, 2 = vert dismiss */
static bool g_dismiss_eligible = false;
static double g_dismiss_y = 0.0;
static double g_dismiss_start_y = 0.0;
static bool g_dismiss_anim = false;
static bool g_dismiss_closing = false;
static bool g_dismiss_done = false;
static bool g_exit_final_frame_drawn = false;
static bool g_ready_for_teardown = false;
static double g_dismiss_from = 0.0;
static double g_dismiss_to = 0.0;
static float g_dismiss_start_scale = 1.0f;
static float g_dismiss_start_alpha = 1.0f;
static float g_dismiss_start_chrome_alpha = 1.0f;
static double g_dismiss_start_vy = 0.0;
static double g_dismiss_anim_ms = MEDIA_DISMISS_MS;
static float g_dismiss_cur_scale = 1.0f;
static float g_dismiss_cur_alpha = 1.0f;
static float g_dismiss_cur_chrome_alpha = 1.0f;
static uint64_t g_dismiss_start_us = 0;
static struct input_resampler g_dismiss_resampler;
static bool g_dismiss_resampler_inited = false;
static bool g_save_pressed = false;
static bool g_play_pressed = false;
static uint64_t g_last_tap_ms = 0;
static bool g_img_dirty = false;

static struct vid_ctx *g_vid_ctx = NULL;
static gpu_tex_t g_vid_tex = 0;
static unsigned g_vid_tex_rev = 0;
static int g_vid_tex_w = 0, g_vid_tex_h = 0;

static void vid_ctx_unref(struct vid_ctx *ctx) {
	if (!ctx) return;
	if (atomic_fetch_sub_explicit(&ctx->refs, 1, memory_order_acq_rel) == 1) {
		for (int i = 0; i < 2; i++) {
			free(ctx->buf[i]);
			ctx->buf[i] = NULL;
			ctx->buf_stride[i] = 0;
		}
		free(ctx);
	}
}

static void on_vid_audio_process(void *ud) {
	struct vid_ctx *ctx = ud;
	if (!ctx || !ctx->pw_stream) return;
	struct pw_buffer *b = pw_stream_dequeue_buffer(ctx->pw_stream);
	if (!b) return;
	struct spa_buffer *buf = b->buffer;
	int16_t *dst = buf->datas[0].data;
	if (!dst) { pw_stream_queue_buffer(ctx->pw_stream, b); return; }
	uint32_t max_frames = buf->datas[0].maxsize / (sizeof(int16_t) * 2);
	uint32_t frames = max_frames > 1024 ? 1024 : max_frames;

	if (atomic_exchange_explicit(&ctx->aud_flush, false, memory_order_acq_rel)) {
		size_t w = atomic_load_explicit(&ctx->aud_w, memory_order_acquire);
		atomic_store_explicit(&ctx->aud_r, w, memory_order_release);
	}
	bool paused = atomic_load_explicit(&ctx->paused, memory_order_relaxed);
	size_t r = atomic_load_explicit(&ctx->aud_r, memory_order_relaxed);
	size_t w = atomic_load_explicit(&ctx->aud_w, memory_order_acquire);
	size_t avail = (w >= r) ? (w - r) : (VID_AUD_CAP - r + w);
	uint32_t n = frames * 2;
	if (paused || avail == 0) {
		memset(dst, 0, n * sizeof(int16_t));
	} else {
		for (uint32_t i = 0; i < n; i++) {
			if (avail > 0) {
				dst[i] = ctx->aud_ring[r];
				r = (r + 1) % VID_AUD_CAP;
				avail--;
			} else {
				dst[i] = 0;
			}
		}
		atomic_store_explicit(&ctx->aud_r, r, memory_order_release);
	}
	buf->datas[0].chunk->offset = 0;
	buf->datas[0].chunk->stride = sizeof(int16_t) * 2;
	buf->datas[0].chunk->size = frames * sizeof(int16_t) * 2;
	pw_stream_queue_buffer(ctx->pw_stream, b);
}

static const struct pw_stream_events g_vid_pw_events = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_vid_audio_process,
};

static bool vid_audio_start(struct vid_ctx *ctx) {
	pw_init(NULL, NULL);
	ctx->pw_loop = pw_thread_loop_new("ztd-vid-aud", NULL);
	if (!ctx->pw_loop) return false;
	pw_thread_loop_lock(ctx->pw_loop);
	ctx->pw_stream = pw_stream_new_simple(
		pw_thread_loop_get_loop(ctx->pw_loop),
		"ZEDCORD Video",
		pw_properties_new(
			PW_KEY_MEDIA_TYPE, "Audio",
			PW_KEY_MEDIA_CATEGORY, "Playback",
			PW_KEY_MEDIA_ROLE, "Movie",
			NULL),
		&g_vid_pw_events,
		ctx);
	if (!ctx->pw_stream) {
		pw_thread_loop_unlock(ctx->pw_loop);
		pw_thread_loop_destroy(ctx->pw_loop);
		ctx->pw_loop = NULL;
		return false;
	}
	uint8_t pod_buf[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
	const struct spa_pod *params[1];
	params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
		&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16, .rate = 48000, .channels = 2));
	pw_stream_connect(ctx->pw_stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
		PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
		params, 1);
	pw_thread_loop_start(ctx->pw_loop);
	pw_thread_loop_unlock(ctx->pw_loop);
	return true;
}

static void vid_audio_stop(struct vid_ctx *ctx) {
	if (!ctx->pw_loop) return;
	pw_thread_loop_stop(ctx->pw_loop);
	if (ctx->pw_stream) { pw_stream_destroy(ctx->pw_stream); ctx->pw_stream = NULL; }
	pw_thread_loop_destroy(ctx->pw_loop);
	ctx->pw_loop = NULL;
	atomic_store_explicit(&ctx->aud_r, 0, memory_order_release);
	atomic_store_explicit(&ctx->aud_w, 0, memory_order_release);
	atomic_store_explicit(&ctx->aud_flush, false, memory_order_release);
}

static void *video_decode_thread(void *arg) {
	struct vid_ctx *ctx = arg;
	char local_path[720];
	if (!media_download_to_cache(ctx->url, local_path, sizeof(local_path))) {
		snprintf(local_path, sizeof(local_path), "%s", ctx->url);
	}
	if (atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
		vid_ctx_unref(ctx);
		return NULL;
	}
	if (!ztd_ffmpeg_ensure_loaded()) {
		snprintf(ctx->err, sizeof(ctx->err), "Video decoder unavailable");
		atomic_store_explicit(&ctx->err_flag, 1, memory_order_release);
		store_wake_ui();
		vid_ctx_unref(ctx);
		return NULL;
	}
	const struct ztd_ffmpeg_api *ff = ztd_ffmpeg_api();
	AVFormatContext *fmt = NULL;
	if (ff->avformat_open_input(&fmt, local_path, NULL, NULL) < 0) {
		snprintf(ctx->err, sizeof(ctx->err), "Cannot open video");
		atomic_store_explicit(&ctx->err_flag, 1, memory_order_release);
		store_wake_ui();
		vid_ctx_unref(ctx);
		return NULL;
	}
	if (ff->avformat_find_stream_info(fmt, NULL) < 0) {
		ff->avformat_close_input(&fmt);
		vid_ctx_unref(ctx);
		return NULL;
	}
	int vidx = ff->av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	int aidx = ff->av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
	if (vidx < 0) {
		ff->avformat_close_input(&fmt);
		vid_ctx_unref(ctx);
		return NULL;
	}
	AVStream *vst = fmt->streams[vidx];
	const AVCodec *vc = ff->avcodec_find_decoder(vst->codecpar->codec_id);
	AVCodecContext *vctx = vc ? ff->avcodec_alloc_context3(vc) : NULL;
	if (!vctx) {
		ff->avformat_close_input(&fmt);
		vid_ctx_unref(ctx);
		return NULL;
	}
	ff->avcodec_parameters_to_context(vctx, vst->codecpar);
	vctx->thread_count = 1;
	if (ff->avcodec_open2(vctx, vc, NULL) < 0) {
		ff->avcodec_free_context(&vctx);
		ff->avformat_close_input(&fmt);
		vid_ctx_unref(ctx);
		return NULL;
	}

	AVCodecContext *actx = NULL;
	SwrContext *swr = NULL;
	if (aidx >= 0) {
		AVStream *ast = fmt->streams[aidx];
		const AVCodec *ac = ff->avcodec_find_decoder(ast->codecpar->codec_id);
		if (ac) {
			actx = ff->avcodec_alloc_context3(ac);
			ff->avcodec_parameters_to_context(actx, ast->codecpar);
			actx->thread_count = 1;
			if (ff->avcodec_open2(actx, ac, NULL) == 0) {
				AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
				ff->swr_alloc_set_opts2(&swr, &out_ch, AV_SAMPLE_FMT_S16, 48000,
					&actx->ch_layout, actx->sample_fmt, actx->sample_rate, 0, NULL);
				if (swr) ff->swr_init(swr);
				vid_audio_start(ctx);
			} else {
				ff->avcodec_free_context(&actx);
			}
		}
	}

	int max_px = media_viewport_max_px();
	int sw = vctx->width, sh = vctx->height;
	int dw = sw, dh = sh;
	if (dw > max_px || dh > max_px) {
		if (dw >= dh) { dh = (int)((int64_t)sh * max_px / sw); dw = max_px; }
		else { dw = (int)((int64_t)sw * max_px / sh); dh = max_px; }
	}
	if (dw < 16) dw = 16;
	if (dh < 16) dh = 16;
	if (dw & 1) dw &= ~1;

	struct SwsContext *sws = ff->sws_getContext(sw, sh, vctx->pix_fmt, dw, dh, AV_PIX_FMT_RGB565LE, SWS_BILINEAR, NULL, NULL, NULL);
	if (!sws) {
		vid_audio_stop(ctx);
		if (swr) ff->swr_free(&swr);
		if (actx) ff->avcodec_free_context(&actx);
		ff->avcodec_free_context(&vctx);
		ff->avformat_close_input(&fmt);
		vid_ctx_unref(ctx);
		return NULL;
	}
	int stride = dw * (int)sizeof(uint16_t);
	ctx->buf_stride[0] = stride;
	ctx->buf_stride[1] = stride;
	ctx->buf[0] = malloc((size_t)stride * (size_t)dh);
	ctx->buf[1] = malloc((size_t)stride * (size_t)dh);
	if (!ctx->buf[0] || !ctx->buf[1]) {
		ff->sws_freeContext(sws);
		vid_audio_stop(ctx);
		if (swr) ff->swr_free(&swr);
		if (actx) ff->avcodec_free_context(&actx);
		ff->avcodec_free_context(&vctx);
		ff->avformat_close_input(&fmt);
		vid_ctx_unref(ctx);
		return NULL;
	}
	atomic_store_explicit(&ctx->width, dw, memory_order_release);
	atomic_store_explicit(&ctx->height, dh, memory_order_release);
	if (fmt->duration > 0) {
		atomic_store_explicit(&ctx->dur_ms, (fmt->duration * 1000LL) / AV_TIME_BASE, memory_order_release);
	}

	AVPacket *pkt = ff->av_packet_alloc();
	AVFrame *frm = ff->av_frame_alloc();
	AVFrame *afrm = ff->av_frame_alloc();
	uint64_t clock_base_ms = platform_now_ms();
	double pts_base = 0.0;
	bool have_base = false;

	while (!atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
		int64_t seek_ms = atomic_exchange_explicit(&ctx->seek_to_ms, -1, memory_order_acq_rel);
		if (seek_ms >= 0) {
			ff->av_seek_frame(fmt, -1, (seek_ms * AV_TIME_BASE) / 1000LL, AVSEEK_FLAG_BACKWARD);
			ff->avcodec_flush_buffers(vctx);
			if (actx) ff->avcodec_flush_buffers(actx);
			atomic_store_explicit(&ctx->aud_flush, true, memory_order_release);
			have_base = false;
		}
		if (atomic_load_explicit(&ctx->paused, memory_order_acquire)) {
			usleep(20000);
			have_base = false;
			continue;
		}
		if (ff->av_read_frame(fmt, pkt) < 0) {
			ff->av_seek_frame(fmt, -1, 0, AVSEEK_FLAG_BACKWARD);
			ff->avcodec_flush_buffers(vctx);
			if (actx) ff->avcodec_flush_buffers(actx);
			have_base = false;
			continue;
		}
		if (pkt->stream_index == vidx && ff->avcodec_send_packet(vctx, pkt) == 0) {
			while (ff->avcodec_receive_frame(vctx, frm) == 0 &&
			       !atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
				double cur_pos = (double)atomic_load_explicit(&ctx->pos_ms, memory_order_relaxed) / 1000.0;
				double pts = (frm->best_effort_timestamp != AV_NOPTS_VALUE)
					? (double)frm->best_effort_timestamp * av_q2d(vst->time_base) : cur_pos + 0.033;
				if (!have_base) { clock_base_ms = platform_now_ms(); pts_base = pts; have_base = true; }
				double target_ms = (pts - pts_base) * 1000.0;
				double elapsed_ms = (double)(platform_now_ms() - clock_base_ms);
				if (target_ms > elapsed_ms + 2.0) {
					double wait_ms = fmin(100.0, target_ms - elapsed_ms);
					while (wait_ms > 0.0 && !atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
						double step = wait_ms > 10.0 ? 10.0 : wait_ms;
						usleep((useconds_t)(step * 1000.0));
						wait_ms -= step;
					}
				}
				if (atomic_load_explicit(&ctx->stop, memory_order_acquire)) break;
				int back = 1 - atomic_load_explicit(&ctx->front_idx, memory_order_relaxed);
				for (int tries = 0; tries < 20 && atomic_load_explicit(&ctx->buf_in_use, memory_order_acquire) == back; tries++) {
					usleep(1000);
				}
				if (atomic_load_explicit(&ctx->buf_in_use, memory_order_acquire) == back) continue;

				uint8_t *dstp[4] = { (uint8_t *)ctx->buf[back], NULL, NULL, NULL };
				int dsts[4] = { ctx->buf_stride[back], 0, 0, 0 };
				ff->sws_scale(sws, (const uint8_t *const *)frm->data, frm->linesize, 0, sh, dstp, dsts);

				atomic_store_explicit(&ctx->front_idx, back, memory_order_release);
				atomic_store_explicit(&ctx->pos_ms, (int64_t)(pts * 1000.0), memory_order_relaxed);
				atomic_fetch_add_explicit(&ctx->rev, 1, memory_order_release);
				atomic_store_explicit(&ctx->has_new_frame, true, memory_order_release);
				store_wake_ui();
			}
		} else if (actx && swr && pkt->stream_index == aidx && ff->avcodec_send_packet(actx, pkt) == 0) {
			while (ff->avcodec_receive_frame(actx, afrm) == 0 &&
			       !atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
				int out_samples = ff->swr_get_out_samples(swr, afrm->nb_samples);
				if (out_samples <= 0) continue;
				int16_t *abuf = malloc((size_t)out_samples * 2 * sizeof(int16_t));
				if (!abuf) continue;
				uint8_t *outp[1] = { (uint8_t *)abuf };
				int conv = ff->swr_convert(swr, outp, out_samples, (const uint8_t **)afrm->data, afrm->nb_samples);
				if (conv > 0) {
					size_t w = atomic_load_explicit(&ctx->aud_w, memory_order_relaxed);
					size_t r = atomic_load_explicit(&ctx->aud_r, memory_order_acquire);
					for (int i = 0; i < conv * 2; i++) {
						size_t nw = (w + 1) % VID_AUD_CAP;
						if (nw == r) break;
						ctx->aud_ring[w] = abuf[i];
						w = nw;
					}
					atomic_store_explicit(&ctx->aud_w, w, memory_order_release);
				}
				free(abuf);
			}
		}
		ff->av_packet_unref(pkt);
	}

	vid_audio_stop(ctx);
	ff->av_frame_free(&afrm);
	ff->av_frame_free(&frm);
	ff->av_packet_free(&pkt);
	ff->sws_freeContext(sws);
	if (swr) ff->swr_free(&swr);
	if (actx) ff->avcodec_free_context(&actx);
	ff->avcodec_free_context(&vctx);
	ff->avformat_close_input(&fmt);
	vid_ctx_unref(ctx);
	return NULL;
}

static void video_stop(void) {
	if (g_vid_ctx) {
		atomic_store_explicit(&g_vid_ctx->stop, true, memory_order_release);
		vid_ctx_unref(g_vid_ctx);
		g_vid_ctx = NULL;
	}
	if (g_vid_tex) {
		gpu_tex_free(g_vid_tex);
		g_vid_tex = 0;
	}
	g_vid_tex_rev = 0;
	g_vid_tex_w = g_vid_tex_h = 0;
}

static void gallery_focus_current(void) {
	if (g_gallery_count <= 0) {
		media_gallery_focus(NULL, 0, 0);
		return;
	}
	const char *urls[MEDIA_GALLERY_MAX];
	for (int i = 0; i < g_gallery_count; i++) urls[i] = g_gallery[i].url;
	media_gallery_focus(urls, g_gallery_count, g_gallery_idx);
}

static void vid_start(const char *url, double duration_secs) {
	video_stop();
	struct vid_ctx *ctx = calloc(1, sizeof(*ctx));
	if (!ctx) return;
	snprintf(ctx->url, sizeof(ctx->url), "%s", url ? url : "");
	atomic_init(&ctx->stop, false);
	atomic_init(&ctx->paused, false);
	atomic_init(&ctx->seek_to_ms, -1);
	atomic_init(&ctx->has_new_frame, false);
	atomic_init(&ctx->front_idx, 0);
	atomic_init(&ctx->buf_in_use, -1);
	atomic_init(&ctx->width, 0);
	atomic_init(&ctx->height, 0);
	atomic_init(&ctx->pos_ms, 0);
	atomic_init(&ctx->dur_ms, duration_secs > 0.0 ? (int64_t)(duration_secs * 1000.0) : 0);
	atomic_init(&ctx->rev, 0);
	atomic_init(&ctx->err_flag, 0);
	atomic_init(&ctx->refs, 2);
	atomic_init(&ctx->aud_r, 0);
	atomic_init(&ctx->aud_w, 0);
	atomic_init(&ctx->aud_flush, false);
	pthread_t th;
	if (pthread_create(&th, NULL, video_decode_thread, ctx) == 0) {
		pthread_detach(th);
		g_vid_ctx = ctx;
	} else {
		free(ctx);
	}
}

static void gallery_apply_active(bool start_video) {
	if (g_gallery_count <= 0 || g_gallery_idx < 0 || g_gallery_idx >= g_gallery_count) return;
	const struct media_gallery_item *it = &g_gallery[g_gallery_idx];
	g_media_is_video = it->is_video;
	snprintf(g_media_url, sizeof(g_media_url), "%s", it->url);
	snprintf(g_media_filename, sizeof(g_media_filename), "%s",
		it->filename[0] ? it->filename : (it->is_video ? "video.mp4" : "image.png"));
	g_zoom = 1.0;
	g_pan_x = 0.0;
	g_pan_y = 0.0;
	g_dragging = false;
	g_img_dirty = false;
	gallery_focus_current();
	if (it->is_video) {
		if (start_video) vid_start(it->url, it->duration_secs);
	} else {
		video_stop();
	}
}

static int gallery_display_idx(double w) {
	if (g_gallery_count <= 1) return 0;
	double stride = w + MEDIA_GAL_GUTTER;
	if (g_gal_snapping && g_gal_snap_target_idx != g_gallery_idx) {
		return g_gal_snap_target_idx;
	}
	if (g_gal_offset_x > stride * 0.5 && g_gallery_idx > 0) return g_gallery_idx - 1;
	if (g_gal_offset_x < -stride * 0.5 && g_gallery_idx < g_gallery_count - 1) return g_gallery_idx + 1;
	return g_gallery_idx;
}

static double gal_apply_resist(double cur, double raw_delta) {
	double next = cur + raw_delta;
	if (g_gallery_idx == 0 && next > 0.0) {
		next = (cur >= 0.0) ? (cur + raw_delta * MEDIA_GAL_RESIST) : ((raw_delta + cur) * MEDIA_GAL_RESIST);
	} else if (g_gallery_idx == g_gallery_count - 1 && next < 0.0) {
		next = (cur <= 0.0) ? (cur + raw_delta * MEDIA_GAL_RESIST) : ((raw_delta + cur) * MEDIA_GAL_RESIST);
	}
	return next;
}

static void media_img_pan_limits(const struct media_gallery_item *item, double w, double h,
                                 double *lim_x_out, double *lim_y_out) {
	double lim_x = 0.0, lim_y = 0.0;
	if (item && !item->is_video && g_zoom > 1.01) {
		int sw = 0, sh = 0;
		gpu_tex_t tex = media_image_tex(item->url, media_viewport_max_px(), &sw, &sh);
		if (tex && sw > 0 && sh > 0) {
			double fit = fmin(w / (double)sw, fmax(1.0, h - 120.0) / (double)sh);
			double dw = (double)sw * fit * g_zoom;
			double dh = (double)sh * fit * g_zoom;
			lim_x = fmax(0.0, (dw - w) * 0.5);
			lim_y = fmax(0.0, (dh - fmax(1.0, h - 130.0)) * 0.5);
		} else {
			lim_x = w * 0.75;
			lim_y = h * 0.75;
		}
	}
	if (lim_x_out) *lim_x_out = lim_x;
	if (lim_y_out) *lim_y_out = lim_y;
}

static void dismiss_compute_drag_visuals(double y, double h, float *scale_out, float *bg_alpha_out, float *chrome_alpha_out) {
	double frac = fmin(1.0, fabs(y) / fmax(1.0, h * 0.45));
	float bg_a = (float)(1.0 - frac * 0.85);
	if (bg_a < 0.15f) bg_a = 0.15f;
	float ch_a = (float)(1.0 - frac * 1.15);
	if (ch_a < 0.0f) ch_a = 0.0f;
	float sc = (float)(1.0 - frac * 0.12);
	if (sc < 0.88f) sc = 0.88f;
	if (scale_out) *scale_out = sc;
	if (bg_alpha_out) *bg_alpha_out = bg_a;
	if (chrome_alpha_out) *chrome_alpha_out = ch_a;
}

static double media_active_display_height(double w, double h) {
	if (g_gallery_count > 0 && g_gallery_idx >= 0 && g_gallery_idx < g_gallery_count) {
		const struct media_gallery_item *item = &g_gallery[g_gallery_idx];
		if (!item->is_video) {
			int sw = 0, sh = 0;
			gpu_tex_t tex = media_image_tex(item->url, media_viewport_max_px(), &sw, &sh);
			if (tex && sw > 0 && sh > 0) {
				double fit = fmin(w / (double)sw, fmax(1.0, h - 120.0) / (double)sh);
				return (double)sh * fit * g_zoom;
			}
		} else if (g_vid_ctx) {
			int vw = atomic_load_explicit(&g_vid_ctx->width, memory_order_relaxed);
			int vh = atomic_load_explicit(&g_vid_ctx->height, memory_order_relaxed);
			if (vw > 0 && vh > 0) {
				double fit = fmin(w / (double)vw, fmax(1.0, h - 140.0) / (double)vh);
				return (double)vh * fit;
			}
		}
	}
	return h;
}

static void media_start_dismiss_exit(double dir, double vy) {
	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	double media_h = media_active_display_height(w, h);
	if (g_dismiss_closing) return;
	if (dir == 0.0) dir = 1.0;
	dir = (dir > 0.0) ? 1.0 : -1.0;

	/* Capture exact continuous current visual state — never jump/reset on commit */
	g_dismiss_from = g_dismiss_y;
	if (g_dismiss_anim) {
		g_dismiss_start_scale = g_dismiss_cur_scale;
		g_dismiss_start_alpha = g_dismiss_cur_alpha;
		g_dismiss_start_chrome_alpha = g_dismiss_cur_chrome_alpha;
	} else {
		dismiss_compute_drag_visuals(g_dismiss_y, h,
			&g_dismiss_start_scale, &g_dismiss_start_alpha, &g_dismiss_start_chrome_alpha);
		g_dismiss_cur_scale = g_dismiss_start_scale;
		g_dismiss_cur_alpha = g_dismiss_start_alpha;
		g_dismiss_cur_chrome_alpha = g_dismiss_start_chrome_alpha;
	}
	g_dismiss_start_vy = vy;
	g_dismiss_to = dir * (h + media_h * 0.5);
	double rem_dist = fabs(g_dismiss_to - g_dismiss_from);
	double dur_ms = MEDIA_DISMISS_MS;
	if (fabs(vy) > MEDIA_DISMISS_VEL && rem_dist > 1.0) {
		double vel_ms = (rem_dist / fabs(vy)) * 1000.0 * 1.45;
		if (vel_ms < 140.0) vel_ms = 140.0;
		if (vel_ms < dur_ms) dur_ms = vel_ms;
	}
	g_dismiss_anim_ms = dur_ms;
	g_dismiss_start_us = platform_now_us();
	g_dismiss_anim = true;
	g_dismiss_closing = true;
	g_dismiss_done = false;
	g_exit_final_frame_drawn = false;
	g_ready_for_teardown = false;

	g_touch_active = false;
	g_touch_id = -1;
	g_axis_lock = 0;
	g_dismiss_eligible = false;
	g_dragging = false;
	g_gal_dragging = false;
	g_gal_snapping = false;
	g_save_pressed = false;
	g_play_pressed = false;
	ztd_frame_sync();
	zmc_present();
}

bool ui_media_needs_underlay(void) {
	return (fabs(g_dismiss_y) > 0.5) || g_dismiss_closing;
}

bool ui_media_is_exiting(void) {
	return g_dismiss_closing;
}

bool ui_media_ready_for_teardown(void) {
	return g_ready_for_teardown;
}

void ui_media_teardown(void) {
	video_stop();
	g_img_dirty = false;
	g_gal_offset_x = 0.0;
	g_gal_snapping = false;
	g_gal_dragging = false;
	g_gal_vel_x = 0.0;
	g_touch_active = false;
	g_touch_id = -1;
	g_touch_moved = false;
	g_axis_lock = 0;
	g_dismiss_eligible = false;
	g_dismiss_y = 0.0;
	g_dismiss_start_y = 0.0;
	g_dismiss_from = 0.0;
	g_dismiss_to = 0.0;
	g_dismiss_start_scale = 1.0f;
	g_dismiss_start_alpha = 1.0f;
	g_dismiss_start_chrome_alpha = 1.0f;
	g_dismiss_start_vy = 0.0;
	g_dismiss_cur_scale = 1.0f;
	g_dismiss_cur_alpha = 1.0f;
	g_dismiss_cur_chrome_alpha = 1.0f;
	g_dismiss_anim = false;
	g_dismiss_closing = false;
	g_dismiss_done = false;
	g_exit_final_frame_drawn = false;
	g_ready_for_teardown = false;
	g_save_pressed = false;
	g_play_pressed = false;
	g_dragging = false;
	g_gallery_count = 0;
	g_gallery_idx = 0;
	media_gallery_focus(NULL, 0, 0);
}

bool ui_media_wants_frame(enum ztd_gpu_page page) {
	if (page != GPU_PAGE_MEDIA) return false;
	if (g_dismiss_anim || g_gal_snapping) return true;
	if (g_dismiss_closing && !g_exit_final_frame_drawn) return true;
	if (!g_media_is_video) return g_img_dirty;
	if (!g_vid_ctx) return false;
	if (atomic_load_explicit(&g_vid_ctx->paused, memory_order_relaxed)) return false;
	return atomic_load_explicit(&g_vid_ctx->has_new_frame, memory_order_acquire);
}

void ui_media_step_frame(enum ztd_gpu_page page) {
	uint64_t now_us = platform_now_us();
	if (page != GPU_PAGE_MEDIA) return;
	if (g_dismiss_anim) {
		double elapsed_ms = (now_us > g_dismiss_start_us)
			? (double)(now_us - g_dismiss_start_us) / 1000.0 : 0.0;
		double dur = (g_dismiss_anim_ms > 1.0) ? g_dismiss_anim_ms : MEDIA_DISMISS_MS;
		double t = elapsed_ms / dur;
		if (t < 0.0) t = 0.0;
		if (t >= 1.0) {
			g_dismiss_anim = false;
			if (g_dismiss_closing) {
				g_dismiss_y = g_dismiss_to;
				g_dismiss_cur_scale = 0.86f;
				g_dismiss_cur_alpha = 0.0f;
				g_dismiss_cur_chrome_alpha = 0.0f;
				g_dismiss_done = true;
				/* Keep texture alive and underlay active until ui_media_render() draws this final frame */
			} else {
				g_dismiss_y = 0.0;
				g_dismiss_cur_scale = 1.0f;
				g_dismiss_cur_alpha = 1.0f;
				g_dismiss_cur_chrome_alpha = 1.0f;
				g_dismiss_done = false;
			}
		} else {
			double e = wp81_quintic_out(t);
			g_dismiss_y = g_dismiss_from + (g_dismiss_to - g_dismiss_from) * e;
			if (g_dismiss_closing) {
				g_dismiss_cur_scale = g_dismiss_start_scale + (0.86f - g_dismiss_start_scale) * (float)e;
				g_dismiss_cur_alpha = g_dismiss_start_alpha * (float)(1.0 - e);
				g_dismiss_cur_chrome_alpha = g_dismiss_start_chrome_alpha * (float)(1.0 - e);
			} else {
				g_dismiss_cur_scale = g_dismiss_start_scale + (1.0f - g_dismiss_start_scale) * (float)e;
				g_dismiss_cur_alpha = g_dismiss_start_alpha + (1.0f - g_dismiss_start_alpha) * (float)e;
				g_dismiss_cur_chrome_alpha = g_dismiss_start_chrome_alpha + (1.0f - g_dismiss_start_chrome_alpha) * (float)e;
			}
		}
		zmc_present();
		return;
	}
	if (g_dismiss_closing && !g_exit_final_frame_drawn) {
		zmc_present();
		return;
	}
	if (g_gal_snapping) {
		double elapsed_ms = (now_us > g_gal_snap_start_us)
			? (double)(now_us - g_gal_snap_start_us) / 1000.0 : 0.0;
		double t = elapsed_ms / MEDIA_GAL_SNAP_MS;
		if (t >= 1.0) {
			g_gal_snapping = false;
			g_gal_offset_x = 0.0;
			if (g_gal_snap_target_idx != g_gallery_idx &&
			    g_gal_snap_target_idx >= 0 && g_gal_snap_target_idx < g_gallery_count) {
				g_gallery_idx = g_gal_snap_target_idx;
				gallery_apply_active(true);
			}
		} else {
			if (t < 0.0) t = 0.0;
			double e = wp81_quintic_out(t);
			g_gal_offset_x = g_gal_snap_from + (g_gal_snap_to - g_gal_snap_from) * e;
		}
		zmc_present();
		return;
	}
	if (ui_media_wants_frame(page)) zmc_present();
}

void ui_media_open_gallery(const struct media_gallery_item *items, int count, int active_idx) {
	if (!items) return;
	if (count < 1) count = 1;
	if (count > MEDIA_GALLERY_MAX) count = MEDIA_GALLERY_MAX;
	if (active_idx < 0) active_idx = 0;
	if (active_idx >= count) active_idx = count - 1;

	video_stop();
	for (int i = 0; i < count; i++) {
		g_gallery[i] = items[i];
		if (!g_gallery[i].filename[0]) {
			snprintf(g_gallery[i].filename, sizeof(g_gallery[i].filename), "%s",
				g_gallery[i].is_video ? "video.mp4" : "image.png");
		}
	}
	g_gallery_count = count;
	g_gallery_idx = active_idx;
	g_gal_offset_x = 0.0;
	g_gal_snapping = false;
	g_gal_snap_from = 0.0;
	g_gal_snap_to = 0.0;
	g_gal_snap_target_idx = active_idx;
	g_gal_vel_x = 0.0;
	g_gal_dragging = false;
	g_touch_active = false;
	g_touch_id = -1;
	g_touch_moved = false;
	g_axis_lock = 0;
	g_dismiss_eligible = false;
	g_dismiss_y = 0.0;
	g_dismiss_start_y = 0.0;
	g_dismiss_from = 0.0;
	g_dismiss_to = 0.0;
	g_dismiss_start_scale = 1.0f;
	g_dismiss_start_alpha = 1.0f;
	g_dismiss_start_chrome_alpha = 1.0f;
	g_dismiss_start_vy = 0.0;
	g_dismiss_cur_scale = 1.0f;
	g_dismiss_cur_alpha = 1.0f;
	g_dismiss_cur_chrome_alpha = 1.0f;
	g_dismiss_anim = false;
	g_dismiss_closing = false;
	g_dismiss_done = false;
	g_exit_final_frame_drawn = false;
	g_ready_for_teardown = false;
	if (!g_dismiss_resampler_inited) {
		input_resampler_init(&g_dismiss_resampler);
		g_dismiss_resampler_inited = true;
	} else {
		input_resampler_reset(&g_dismiss_resampler);
	}
	g_save_pressed = false;
	g_play_pressed = false;
	g_zoom = 1.0;
	g_pan_x = g_pan_y = 0.0;
	g_dragging = false;
	g_img_dirty = false;
	g_last_tap_ms = 0;

	pthread_mutex_lock(&g_save_lock);
	g_save_status[0] = '\0';
	g_save_filename[0] = '\0';
	pthread_mutex_unlock(&g_save_lock);

	gallery_apply_active(true);
	ztd_nav_go(GPU_PAGE_MEDIA, 1);
}

void ui_media_open_image(const char *url, const char *filename) {
	struct media_gallery_item item;
	memset(&item, 0, sizeof(item));
	snprintf(item.url, sizeof(item.url), "%s", url ? url : "");
	snprintf(item.filename, sizeof(item.filename), "%s", filename && filename[0] ? filename : "image.png");
	item.is_video = false;
	item.duration_secs = 0.0;
	ui_media_open_gallery(&item, 1, 0);
}

void ui_media_open_video(const char *url, const char *filename, double duration_secs) {
	struct media_gallery_item item;
	memset(&item, 0, sizeof(item));
	snprintf(item.url, sizeof(item.url), "%s", url ? url : "");
	snprintf(item.filename, sizeof(item.filename), "%s", filename && filename[0] ? filename : "video.mp4");
	item.is_video = true;
	item.duration_secs = duration_secs;
	ui_media_open_gallery(&item, 1, 0);
}

static void on_save_done(bool ok, const char *out_path) {
	(void)out_path;
	pthread_mutex_lock(&g_save_lock);
	if (ok) snprintf(g_save_status, sizeof(g_save_status), "Saved to Downloads/%.159s",
		g_save_filename[0] ? g_save_filename : g_media_filename);
	else snprintf(g_save_status, sizeof(g_save_status), "Save failed");
	g_save_status_until = platform_now_ms() + 2600;
	pthread_mutex_unlock(&g_save_lock);
	store_wake_ui();
}

static void render_gallery_item(const struct media_gallery_item *item, double x_off, double w, double h,
                                double clip_y, double clip_h, bool is_active, uint32_t acc) {
	double sx0 = fmax(0.0, x_off);
	double sx1 = fmin(w, x_off + w);
	if (sx1 <= sx0) return;

	if (!item->is_video) {
		int sw = 0, sh = 0;
		gpu_tex_t tex = media_image_tex(item->url, media_viewport_max_px(), &sw, &sh);
		gpu_batch_scissor_push(sx0, clip_y, sx1 - sx0, clip_h);
		if (tex && sw > 0 && sh > 0) {
			double fit = fmin(w / (double)sw, fmax(1.0, h - 120.0) / (double)sh);
			double zoom = is_active ? g_zoom : 1.0;
			double px = is_active ? g_pan_x : 0.0;
			double py = is_active ? g_pan_y : 0.0;
			double dw = (double)sw * fit * zoom;
			double dh = (double)sh * fit * zoom;
			double dx = x_off + (w - dw) * 0.5 + px;
			double dy = (h - dh) * 0.5 + py;
			gpu_batch_quad(tex, 0.0, 0.0, 1.0, 1.0, dx, dy, dw, dh, 1.0f);
		} else {
			gpu_text_draw_str_centred("loading image...", ZTD_FONT_SEMILIGHT, 18.0,
				x_off + w * 0.5, h * 0.5 - 12.0, 0xB3B3B3u, 1.0f);
		}
		gpu_batch_scissor_pop();
		if (is_active) g_img_dirty = false;
		return;
	}

	if (!is_active) {
		double cx = x_off + w * 0.5;
		double cy = h * 0.5;
		gpu_batch_scissor_push(sx0, clip_y, sx1 - sx0, clip_h);
		gpu_draw_wp81_circle_button(cx, cy, 28.0, 0xFFFFFFu, false);
		gpu_batch_sdf_tri(cx - 7.0, cy - 11.0, cx - 7.0, cy + 11.0, cx + 11.0, cy, 0xFFFFFFu, 1.0f);
		gpu_batch_scissor_pop();
		return;
	}

	struct vid_ctx *ctx = g_vid_ctx;
	if (ctx && atomic_load_explicit(&ctx->err_flag, memory_order_acquire)) {
		gpu_batch_scissor_push(sx0, clip_y, sx1 - sx0, clip_h);
		gpu_text_draw_str_centred(ctx->err, ZTD_FONT_SEMILIGHT, 18.0, x_off + w * 0.5, h * 0.5 - 12.0, 0xFF6666u, 1.0f);
		gpu_batch_scissor_pop();
	} else if (!ctx || atomic_load_explicit(&ctx->rev, memory_order_acquire) == 0) {
		gpu_batch_scissor_push(sx0, clip_y, sx1 - sx0, clip_h);
		gpu_text_draw_str_centred("loading video...", ZTD_FONT_SEMILIGHT, 18.0, x_off + w * 0.5, h * 0.5 - 12.0, 0xB3B3B3u, 1.0f);
		gpu_batch_scissor_pop();
	} else {
		int vw = atomic_load_explicit(&ctx->width, memory_order_acquire);
		int vh = atomic_load_explicit(&ctx->height, memory_order_acquire);
		unsigned rev = atomic_load_explicit(&ctx->rev, memory_order_acquire);
		if (vw > 0 && vh > 0) {
			if (g_vid_tex && !gpu_tex_valid(g_vid_tex)) {
				g_vid_tex = 0;
				g_vid_tex_rev = 0;
			}
			if (!g_vid_tex || g_vid_tex_w != vw || g_vid_tex_h != vh) {
				if (g_vid_tex) gpu_tex_free(g_vid_tex);
				g_vid_tex = gpu_tex_create(vw, vh, GPU_FMT_RGB565);
				if (g_vid_tex) gpu_tex_pin(g_vid_tex, true);
				g_vid_tex_w = vw;
				g_vid_tex_h = vh;
				g_vid_tex_rev = 0;
			}
			if (g_vid_tex && rev != g_vid_tex_rev) {
				int front = atomic_load_explicit(&ctx->front_idx, memory_order_acquire);
				atomic_store_explicit(&ctx->buf_in_use, front, memory_order_release);
				int verify = atomic_load_explicit(&ctx->front_idx, memory_order_acquire);
				if (verify != front) {
					front = verify;
					atomic_store_explicit(&ctx->buf_in_use, front, memory_order_release);
				}
				uint16_t *px = ctx->buf[front];
				if (px && gpu_tex_upload_rgb565(g_vid_tex, vw, vh, px, ctx->buf_stride[front], true)) {
					g_vid_tex_rev = rev;
					atomic_store_explicit(&ctx->has_new_frame, false, memory_order_release);
				}
				atomic_store_explicit(&ctx->buf_in_use, -1, memory_order_release);
			}
			if (g_vid_tex) {
				double fit = fmin(w / (double)vw, fmax(1.0, h - 140.0) / (double)vh);
				double dw = (double)vw * fit, dh = (double)vh * fit;
				double dx = x_off + (w - dw) * 0.5, dy = (h - dh) * 0.5;
				gpu_batch_scissor_push(sx0, clip_y, sx1 - sx0, clip_h);
				gpu_batch_quad(g_vid_tex, 0.0, 0.0, 1.0, 1.0, dx, dy, dw, dh, 1.0f);
				gpu_batch_scissor_pop();
			}
			double pos_s = (double)atomic_load_explicit(&ctx->pos_ms, memory_order_relaxed) / 1000.0;
			double dur_s = (double)atomic_load_explicit(&ctx->dur_ms, memory_order_relaxed) / 1000.0;
			double bx = ZMC_MARGIN + 56.0;
			double bw = fmax(20.0, w - 2.0 * ZMC_MARGIN - 112.0);
			double by = h - 48.0;
			double pct = dur_s > 0.01 ? fmin(1.0, fmax(0.0, pos_s / dur_s)) : 0.0;
			gpu_batch_rect(bx, by, bw, 4.0, 0x595959u, 1.0f);
			gpu_batch_rect(bx, by, bw * pct, 4.0, acc, 1.0f);
			gpu_batch_sdf_circle(bx + bw * pct, by + 2.0, 6.0, 0.0, acc, 1.0f);
		}
	}
}

void ui_media_render(enum ztd_gpu_page page) {
	if (page != GPU_PAGE_MEDIA) return;

	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	uint32_t acc = zmc.accent & 0xFFFFFFu;

	float bg_alpha = 1.0f;
	float chrome_alpha = 1.0f;
	float media_scale = 1.0f;
	if (g_dismiss_closing || g_dismiss_anim) {
		media_scale = g_dismiss_cur_scale;
		bg_alpha = g_dismiss_cur_alpha;
		chrome_alpha = g_dismiss_cur_chrome_alpha;
	} else {
		dismiss_compute_drag_visuals(g_dismiss_y, h, &media_scale, &bg_alpha, &chrome_alpha);
		g_dismiss_cur_scale = media_scale;
		g_dismiss_cur_alpha = bg_alpha;
		g_dismiss_cur_chrome_alpha = chrome_alpha;
	}

	if (bg_alpha > 0.002f) {
		gpu_batch_rect(0.0, 0.0, w, h, 0x000000u, bg_alpha);
	}

	bool dismissing = (fabs(g_dismiss_y) > 0.5) || g_dismiss_closing;
	double clip_y = dismissing ? 0.0 : 56.0;
	double clip_h = dismissing ? h : fmax(0.0, h - 130.0);
	double stride = w + MEDIA_GAL_GUTTER;

	if (dismissing) {
		float cx = (float)(w * 0.5);
		float cy = (float)(h * 0.5);
		float m[16] = {
			media_scale, 0.0f, 0.0f, 0.0f,
			0.0f, media_scale, 0.0f, 0.0f,
			0.0f, 0.0f, 1.0f, 0.0f,
			cx * (1.0f - media_scale), cy * (1.0f - media_scale) + (float)g_dismiss_y, 0.0f, 1.0f,
		};
		gpu_batch_push_transform(m);
	}
	if (g_gallery_count > 0 && g_gallery_idx >= 0 && g_gallery_idx < g_gallery_count) {
		if (g_gal_offset_x > 0.5 && g_gallery_idx > 0) {
			render_gallery_item(&g_gallery[g_gallery_idx - 1], g_gal_offset_x - stride,
				w, h, clip_y, clip_h, false, acc);
		}
		render_gallery_item(&g_gallery[g_gallery_idx], g_gal_offset_x,
			w, h, clip_y, clip_h, true, acc);
		if (g_gal_offset_x < -0.5 && g_gallery_idx < g_gallery_count - 1) {
			render_gallery_item(&g_gallery[g_gallery_idx + 1], g_gal_offset_x + stride,
				w, h, clip_y, clip_h, false, acc);
		}
	}
	if (dismissing) {
		gpu_batch_pop_transform();
	}

	int disp_idx = (g_gallery_count > 0) ? gallery_display_idx(w) : 0;
	const char *disp_name = (g_gallery_count > 0) ? g_gallery[disp_idx].filename : g_media_filename;

	if (chrome_alpha > 0.01f) {
		gpu_batch_push_alpha(chrome_alpha);
		gpu_batch_rect(0.0, 0.0, w, 56.0, 0x000000u, 0.68f);
		gpu_draw_wp81_back_arrow(ZMC_MARGIN + 12.0, 28.0, 20.0, 0xFFFFFFu, false);

		double title_x = ZMC_MARGIN + 34.0;
		double right_lim = w - ZMC_MARGIN;
		if (g_gallery_count > 1) {
			char counter[32];
			snprintf(counter, sizeof(counter), "%d / %d", disp_idx + 1, g_gallery_count);
			double cw = gpu_text_measure_width(counter, ZTD_FONT_SEMILIGHT, 14.0);
			double cx = fmax(title_x + 40.0, right_lim - cw);
			gpu_text_draw_str(counter, ZTD_FONT_SEMILIGHT, 14.0, cx, 19.0, cw + 4.0, false, 0xCCCCCCu, 1.0f);
			right_lim = cx - 10.0;
		}
		gpu_text_draw_str(disp_name, ZTD_FONT_SEMILIGHT, 18.0, title_x, 16.0,
			fmax(20.0, right_lim - title_x), true, 0xFFFFFFu, 1.0f);

		char status[256];
		uint64_t until = 0;
		pthread_mutex_lock(&g_save_lock);
		snprintf(status, sizeof(status), "%s", g_save_status);
		until = g_save_status_until;
		pthread_mutex_unlock(&g_save_lock);
		if (status[0] && platform_now_ms() < until) {
			gpu_batch_rect(ZMC_MARGIN, h - 130.0, w - 2.0 * ZMC_MARGIN, 34.0, acc, 0.95f);
			gpu_text_draw_str_centred(status, ZTD_FONT_SEMIBOLD, 12.5, w * 0.5, h - 121.0, 0xFFFFFFu, 1.0f);
		}

		double sx = w - ZMC_MARGIN - 26.0;
		double sy = h - 46.0;
		uint32_t save_fg = g_save_pressed ? 0x000000u : 0xFFFFFFu;
		if (!g_save_pressed) gpu_batch_sdf_circle(sx, sy, 21.0, 0.0, 0x000000u, 0.72f);
		gpu_draw_wp81_circle_button(sx, sy, 22.0, 0xFFFFFFu, g_save_pressed);
		gpu_batch_sdf_line(sx, sy - 8.0, sx, sy + 4.0, 2.0, save_fg, 1.0f);
		gpu_batch_sdf_tri(sx - 6.0, sy + 1.0, sx + 6.0, sy + 1.0, sx, sy + 9.0, save_fg, 1.0f);

		if (g_media_is_video) {
			bool paused = g_vid_ctx ? atomic_load_explicit(&g_vid_ctx->paused, memory_order_relaxed) : false;
			double px = ZMC_MARGIN + 22.0;
			double py = sy;
			uint32_t play_fg = g_play_pressed ? 0x000000u : 0xFFFFFFu;
			if (!g_play_pressed) gpu_batch_sdf_circle(px, py, 21.0, 0.0, 0x000000u, 0.72f);
			gpu_draw_wp81_circle_button(px, py, 22.0, 0xFFFFFFu, g_play_pressed);
			if (paused) {
				gpu_batch_sdf_tri(px - 5.0, py - 8.0, px - 5.0, py + 8.0, px + 8.0, py, play_fg, 1.0f);
			} else {
				gpu_batch_rect(px - 6.0, py - 7.5, 4.0, 15.0, play_fg, 1.0f);
				gpu_batch_rect(px + 2.0, py - 7.5, 4.0, 15.0, play_fg, 1.0f);
			}
		}
		gpu_batch_pop_alpha();
	}

	if (g_dismiss_closing && g_dismiss_done && !g_exit_final_frame_drawn) {
		g_exit_final_frame_drawn = true;
		g_ready_for_teardown = true;
	}
}

bool ui_media_touch(enum ztd_gpu_page page, int phase, int id, double x, double y, uint32_t time) {
	(void)time;
	if (page != GPU_PAGE_MEDIA) return false;

	double w = zmc.width > 0 ? (double)zmc.width : 360.0;
	double h = zmc.height > 0 ? (double)zmc.height : 800.0;
	double stride = w + MEDIA_GAL_GUTTER;
	uint64_t now_us = platform_now_us();
	int64_t now_ns = input_mono_ns();

	double sx = w - ZMC_MARGIN - 26.0;
	double sy = h - 46.0;
	double px = ZMC_MARGIN + 22.0;

	if (phase == 0) {
		if (g_dismiss_closing) return true;
		if (y < 60.0 && x < 80.0) {
			zmc_haptic("tap");
			media_start_dismiss_exit(1.0, 0.0);
			return true;
		}
		if (y < 60.0 || y > h - 86.0) {
			if (y > h - 86.0) {
				if (fabs(x - sx) <= 30.0 && fabs(y - sy) <= 30.0) {
					g_save_pressed = true;
					g_touch_active = true;
					g_touch_id = id;
					g_touch_down_x = x;
					g_touch_down_y = y;
					g_touch_moved = false;
					g_dismiss_eligible = false;
					zmc_present();
					return true;
				}
				if (g_media_is_video) {
					if (fabs(x - px) <= 30.0 && fabs(y - sy) <= 30.0) {
						g_play_pressed = true;
						g_touch_active = true;
						g_touch_id = id;
						g_touch_down_x = x;
						g_touch_down_y = y;
						g_touch_moved = false;
						g_dismiss_eligible = false;
						zmc_present();
						return true;
					}
					double bx = ZMC_MARGIN + 56.0;
					double bw = fmax(20.0, w - 2.0 * ZMC_MARGIN - 112.0);
					if (g_vid_ctx && x >= bx && x <= bx + bw) {
						double dur_s = (double)atomic_load_explicit(&g_vid_ctx->dur_ms, memory_order_relaxed) / 1000.0;
						if (dur_s > 0.01) {
							int64_t ms = (int64_t)(((x - bx) / bw) * dur_s * 1000.0);
							atomic_store_explicit(&g_vid_ctx->seek_to_ms, ms, memory_order_release);
							zmc_present();
							return true;
						}
					}
				}
			}
			return true;
		}

		if (g_dismiss_anim && !g_dismiss_closing) {
			g_dismiss_anim = false;
		}
		if (g_gal_snapping) {
			if (g_gal_snap_target_idx != g_gallery_idx && fabs(g_gal_offset_x) > stride * 0.5) {
				int old_idx = g_gallery_idx;
				g_gallery_idx = g_gal_snap_target_idx;
				g_gal_offset_x += (g_gallery_idx > old_idx) ? stride : -stride;
				gallery_apply_active(true);
			}
			g_gal_snapping = false;
		}

		if (!g_dismiss_resampler_inited) {
			input_resampler_init(&g_dismiss_resampler);
			g_dismiss_resampler_inited = true;
		} else {
			input_resampler_reset(&g_dismiss_resampler);
		}
		input_resampler_push_down(&g_dismiss_resampler, id, (float)x, (float)y, now_ns);

		g_touch_active = true;
		g_touch_id = id;
		g_touch_down_x = x;
		g_touch_down_y = y;
		g_drag_last_x = x;
		g_drag_last_y = y;
		g_touch_last_us = now_us;
		g_touch_moved = false;
		g_axis_lock = 0;
		g_gal_vel_x = 0.0;
		g_gal_dragging = false;
		g_dragging = (!g_media_is_video && g_zoom > 1.01);
		g_dismiss_eligible = (!g_dragging && g_zoom <= 1.01 && !g_dismiss_closing);
		g_dismiss_start_y = g_dismiss_y;
		return true;
	}

	if (!g_touch_active || id != g_touch_id) return false;

	if (phase == 1) {
		if (g_save_pressed) {
			if (fabs(x - sx) > 34.0 || fabs(y - sy) > 34.0) {
				g_save_pressed = false;
				g_touch_moved = true;
				zmc_present();
			}
			return true;
		}
		if (g_play_pressed) {
			if (fabs(x - px) > 34.0 || fabs(y - sy) > 34.0) {
				g_play_pressed = false;
				g_touch_moved = true;
				zmc_present();
			}
			return true;
		}

		input_resampler_push_move(&g_dismiss_resampler, id, (float)x, (float)y, now_ns);

		double dx = x - g_drag_last_x;
		double dy = y - g_drag_last_y;
		double dt_s = (g_touch_last_us > 0 && now_us > g_touch_last_us)
			? (double)(now_us - g_touch_last_us) / 1e6 : 0.016;
		if (dt_s < 0.004) dt_s = 0.004;
		if (dt_s > 0.08) dt_s = 0.08;
		g_drag_last_x = x;
		g_drag_last_y = y;
		g_touch_last_us = now_us;

		double total_dx = x - g_touch_down_x;
		double total_dy = y - g_touch_down_y;
		if (!g_touch_moved && hypot(total_dx, total_dy) >= (double)INPUT_SLOP_DP) {
			g_touch_moved = true;
		}

		if (g_dragging && !g_media_is_video && g_zoom > 1.01) {
			const struct media_gallery_item *cur = (g_gallery_count > 0) ? &g_gallery[g_gallery_idx] : NULL;
			double lim_x = 0.0, lim_y = 0.0;
			media_img_pan_limits(cur, w, h, &lim_x, &lim_y);

			double new_pan_y = g_pan_y + dy;
			if (new_pan_y > lim_y) new_pan_y = lim_y;
			if (new_pan_y < -lim_y) new_pan_y = -lim_y;
			g_pan_y = new_pan_y;

			if (g_gal_dragging && fabs(g_gal_offset_x) > 0.0) {
				double next_off = gal_apply_resist(g_gal_offset_x, dx);
				if ((g_gal_offset_x > 0.0 && next_off <= 0.0) ||
				    (g_gal_offset_x < 0.0 && next_off >= 0.0)) {
					double rem = next_off;
					g_gal_offset_x = 0.0;
					g_gal_dragging = false;
					g_gal_vel_x = 0.0;
					g_pan_x = fmax(-lim_x, fmin(lim_x, g_pan_x + rem));
				} else {
					g_gal_offset_x = fmax(-stride, fmin(stride, next_off));
					double inst_vx = dx / dt_s;
					g_gal_vel_x = g_gal_vel_x * 0.35 + inst_vx * 0.65;
				}
			} else {
				double new_pan_x = g_pan_x + dx;
				if (new_pan_x > lim_x) {
					double rem = new_pan_x - lim_x;
					g_pan_x = lim_x;
					if (g_gallery_count > 1 && rem > 0.0) {
						g_gal_dragging = true;
						g_gal_offset_x = fmax(-stride, fmin(stride, gal_apply_resist(g_gal_offset_x, rem)));
						double inst_vx = dx / dt_s;
						g_gal_vel_x = g_gal_vel_x * 0.35 + inst_vx * 0.65;
					}
				} else if (new_pan_x < -lim_x) {
					double rem = new_pan_x + lim_x;
					g_pan_x = -lim_x;
					if (g_gallery_count > 1 && rem < 0.0) {
						g_gal_dragging = true;
						g_gal_offset_x = fmax(-stride, fmin(stride, gal_apply_resist(g_gal_offset_x, rem)));
						double inst_vx = dx / dt_s;
						g_gal_vel_x = g_gal_vel_x * 0.35 + inst_vx * 0.65;
					}
				} else {
					g_pan_x = new_pan_x;
				}
			}
			g_img_dirty = true;
			ztd_frame_sync();
			zmc_present();
			return true;
		}

		if (g_touch_moved && g_axis_lock == 0) {
			if (g_dismiss_eligible && fabs(total_dy) > fabs(total_dx)) {
				g_axis_lock = 2;
				g_gal_dragging = false;
			} else if (g_gallery_count > 1 && fabs(total_dx) >= fabs(total_dy)) {
				g_axis_lock = 1;
				g_gal_dragging = true;
			}
		}

		if (g_axis_lock == 2) {
			float rx = (float)x, ry = (float)y, rdx = 0.0f, rdy = 0.0f;
			if (!input_resample_at(&g_dismiss_resampler, now_ns, &rx, &ry, &rdx, &rdy, 1.0f)) {
				ry = (float)y;
			}
			g_dismiss_y = g_dismiss_start_y + ((double)ry - g_touch_down_y);
			g_img_dirty = true;
			ztd_frame_sync();
			zmc_present();
			return true;
		}

		if (g_axis_lock == 1 && g_gal_dragging) {
			g_gal_offset_x = fmax(-stride, fmin(stride, gal_apply_resist(g_gal_offset_x, dx)));
			double inst_vx = dx / dt_s;
			g_gal_vel_x = g_gal_vel_x * 0.35 + inst_vx * 0.65;
			g_img_dirty = true;
			ztd_frame_sync();
			zmc_present();
		}
		return true;
	}

	int prev_axis = g_axis_lock;
	g_axis_lock = 0;
	g_dismiss_eligible = false;
	g_touch_active = false;
	g_touch_id = -1;
	g_dragging = false;
	input_resampler_push_up(&g_dismiss_resampler, id, now_ns);

	if (g_save_pressed) {
		g_save_pressed = false;
		if (phase == 2 && fabs(x - sx) <= 34.0 && fabs(y - sy) <= 34.0) {
			const struct media_gallery_item *cur = (g_gallery_count > 0) ? &g_gallery[g_gallery_idx] : NULL;
			const char *save_url = cur ? cur->url : g_media_url;
			const char *save_name = (cur && cur->filename[0]) ? cur->filename : g_media_filename;
			pthread_mutex_lock(&g_save_lock);
			snprintf(g_save_filename, sizeof(g_save_filename), "%s", save_name);
			snprintf(g_save_status, sizeof(g_save_status), "Saving...");
			g_save_status_until = platform_now_ms() + 10000;
			pthread_mutex_unlock(&g_save_lock);
			media_save_to_downloads_async(save_url, save_name, on_save_done);
			zmc_haptic("tap");
		}
		zmc_present();
		return true;
	}

	if (g_play_pressed) {
		g_play_pressed = false;
		if (phase == 2 && g_media_is_video && g_vid_ctx &&
		    fabs(x - px) <= 34.0 && fabs(y - sy) <= 34.0) {
			bool paused = atomic_load_explicit(&g_vid_ctx->paused, memory_order_relaxed);
			atomic_store_explicit(&g_vid_ctx->paused, !paused, memory_order_release);
			zmc_haptic("tap");
			ztd_frame_sync();
		}
		zmc_present();
		return true;
	}

	if (prev_axis == 2) {
		float vy = input_resampler_release_velocity(&g_dismiss_resampler, true, 1.0f);
		bool commit_dist = fabs(g_dismiss_y) >= MEDIA_DISMISS_DIST;
		bool commit_vel = (fabs((double)vy) >= MEDIA_DISMISS_VEL) && (g_dismiss_y * (double)vy >= 0.0);
		if (phase == 2 && (commit_dist || commit_vel)) {
			double dir = (fabs(g_dismiss_y) >= 1.0) ? ((g_dismiss_y > 0.0) ? 1.0 : -1.0) : ((vy >= 0.0f) ? 1.0 : -1.0);
			media_start_dismiss_exit(dir, (double)vy);
		} else {
			g_dismiss_from = g_dismiss_y;
			dismiss_compute_drag_visuals(g_dismiss_y, h,
				&g_dismiss_start_scale, &g_dismiss_start_alpha, &g_dismiss_start_chrome_alpha);
			g_dismiss_cur_scale = g_dismiss_start_scale;
			g_dismiss_cur_alpha = g_dismiss_start_alpha;
			g_dismiss_cur_chrome_alpha = g_dismiss_start_chrome_alpha;
			g_dismiss_start_vy = (double)vy;
			g_dismiss_anim_ms = MEDIA_DISMISS_MS;
			g_dismiss_anim = true;
			g_dismiss_closing = false;
			g_dismiss_done = false;
			g_dismiss_to = 0.0;
			g_dismiss_start_us = now_us;
			ztd_frame_sync();
			zmc_present();
		}
		return true;
	}

	if (g_gal_dragging) {
		g_gal_dragging = false;
		int target = g_gallery_idx;
		if (g_gallery_count > 1 && phase == 2) {
			bool go_prev = (g_gal_offset_x > w * 0.25) ||
				(g_gal_vel_x > MEDIA_GAL_FLICK_VEL && g_gal_offset_x > 0.0);
			bool go_next = (g_gal_offset_x < -w * 0.25) ||
				(g_gal_vel_x < -MEDIA_GAL_FLICK_VEL && g_gal_offset_x < 0.0);
			if (go_prev && g_gallery_idx > 0) target = g_gallery_idx - 1;
			else if (go_next && g_gallery_idx < g_gallery_count - 1) target = g_gallery_idx + 1;
		}
		double snap_to = 0.0;
		if (target == g_gallery_idx - 1) snap_to = stride;
		else if (target == g_gallery_idx + 1) snap_to = -stride;

		g_gal_snapping = true;
		g_gal_snap_from = g_gal_offset_x;
		g_gal_snap_to = snap_to;
		g_gal_snap_start_us = now_us;
		g_gal_snap_target_idx = target;
		g_gal_vel_x = 0.0;
		ztd_frame_sync();
		zmc_present();
		return true;
	}

	if (phase == 2 && !g_touch_moved) {
		if (g_media_is_video) {
			if (g_vid_ctx) {
				bool paused = atomic_load_explicit(&g_vid_ctx->paused, memory_order_relaxed);
				atomic_store_explicit(&g_vid_ctx->paused, !paused, memory_order_release);
				ztd_frame_sync();
				zmc_present();
			}
			return true;
		}
		uint64_t now = platform_now_ms();
		if (now - g_last_tap_ms < 280) {
			g_zoom = (g_zoom < 1.5) ? 2.5 : 1.0;
			g_pan_x = g_pan_y = 0.0;
			g_gal_offset_x = 0.0;
			g_gal_snapping = false;
			g_last_tap_ms = 0;
			g_img_dirty = true;
			ztd_frame_sync();
			zmc_present();
			return true;
		}
		g_last_tap_ms = now;
	}
	return true;
}

void ui_media_resized(void) {}

bool ui_media_back(enum ztd_gpu_page page) {
	if (page == GPU_PAGE_MEDIA) {
		if (!g_dismiss_closing) {
			media_start_dismiss_exit(1.0, 0.0);
		}
		return true;
	}
	return false;
}

void ui_media_on_leave(enum ztd_gpu_page page) {
	if (page == GPU_PAGE_MEDIA) {
		ui_media_teardown();
	}
}
