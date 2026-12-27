#ifndef ZTD_FFMPEG_DYN_H
#define ZTD_FFMPEG_DYN_H

#include <stdbool.h>
#include <stdint.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

struct ztd_ffmpeg_api {
	/* libavformat */
	int (*avformat_open_input)(AVFormatContext **ps, const char *url,
		const AVInputFormat *fmt, AVDictionary **options);
	int (*avformat_find_stream_info)(AVFormatContext *ic, AVDictionary **options);
	void (*avformat_close_input)(AVFormatContext **s);
	int (*av_find_best_stream)(AVFormatContext *ic, enum AVMediaType type,
		int wanted_stream_nb, int related_stream, const AVCodec **decoder_ret, int flags);
	const AVInputFormat *(*av_find_input_format)(const char *short_name);
	int (*av_read_frame)(AVFormatContext *s, AVPacket *pkt);
	int (*av_seek_frame)(AVFormatContext *s, int stream_index, int64_t timestamp, int flags);

	/* libavcodec */
	const AVCodec *(*avcodec_find_decoder)(enum AVCodecID id);
	AVCodecContext *(*avcodec_alloc_context3)(const AVCodec *codec);
	int (*avcodec_parameters_to_context)(AVCodecContext *codec, const AVCodecParameters *par);
	int (*avcodec_open2)(AVCodecContext *avctx, const AVCodec *codec, AVDictionary **options);
	void (*avcodec_free_context)(AVCodecContext **avctx);
	void (*avcodec_flush_buffers)(AVCodecContext *avctx);
	int (*avcodec_send_packet)(AVCodecContext *avctx, const AVPacket *avpkt);
	int (*avcodec_receive_frame)(AVCodecContext *avctx, AVFrame *frame);
	AVPacket *(*av_packet_alloc)(void);
	void (*av_packet_free)(AVPacket **pkt);
	void (*av_packet_unref)(AVPacket *pkt);

	/* libavutil */
	AVFrame *(*av_frame_alloc)(void);
	void (*av_frame_free)(AVFrame **frame);
	void (*av_frame_unref)(AVFrame *frame);
	const AVPixFmtDescriptor *(*av_pix_fmt_desc_get)(enum AVPixelFormat pix_fmt);

	/* libswscale */
	struct SwsContext *(*sws_getContext)(int srcW, int srcH, enum AVPixelFormat srcFormat,
		int dstW, int dstH, enum AVPixelFormat dstFormat,
		int flags, SwsFilter *srcFilter, SwsFilter *dstFilter, const double *param);
	struct SwsContext *(*sws_getCachedContext)(struct SwsContext *context,
		int srcW, int srcH, enum AVPixelFormat srcFormat,
		int dstW, int dstH, enum AVPixelFormat dstFormat,
		int flags, SwsFilter *srcFilter, SwsFilter *dstFilter, const double *param);
	int (*sws_scale)(struct SwsContext *c, const uint8_t *const srcSlice[],
		const int srcStride[], int srcSliceY, int srcSliceH,
		uint8_t *const dst[], const int dstStride[]);
	void (*sws_freeContext)(struct SwsContext *swsContext);

	/* libswresample */
	int (*swr_alloc_set_opts2)(struct SwrContext **ps,
		const AVChannelLayout *out_ch_layout, enum AVSampleFormat out_sample_fmt, int out_sample_rate,
		const AVChannelLayout *in_ch_layout, enum AVSampleFormat in_sample_fmt, int in_sample_rate,
		int log_offset, void *log_ctx);
	int (*swr_init)(struct SwrContext *s);
	int (*swr_get_out_samples)(struct SwrContext *s, int in_samples);
	int (*swr_convert)(struct SwrContext *s, uint8_t *const *out, int out_count,
		const uint8_t *const *in, int in_count);
	void (*swr_free)(struct SwrContext **s);
};

bool ztd_ffmpeg_ensure_loaded(void);
bool ztd_ffmpeg_is_loaded(void);
const struct ztd_ffmpeg_api *ztd_ffmpeg_api(void);

#endif
