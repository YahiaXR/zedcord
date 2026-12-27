#include "rlottie_shim.h"

#ifdef HAVE_RLOTTIE
#include <rlottie_capi.h>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <mutex>
#include <new>

static std::mutex g_rlottie_shim_mtx;

struct ztd_rlottie_handle {
	Lottie_Animation *anim;
};

static bool is_ascii_ws_ch(unsigned char c) {
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

extern "C" void ztd_rlottie_disable_cache(void) {
	std::lock_guard<std::mutex> lk(g_rlottie_shim_mtx);
	try {
		lottie_configure_model_cache_size(0);
	} catch (...) {
	}
}

extern "C" ztd_rlottie_t *ztd_rlottie_open_data(const char *json, const char *key) {
	if (!json || !json[0]) return NULL;
	const char *p = json;
	while (*p && is_ascii_ws_ch(static_cast<unsigned char>(*p))) p++;
	if (*p != '{') return NULL;
	std::lock_guard<std::mutex> lk(g_rlottie_shim_mtx);
	try {
		Lottie_Animation *anim = lottie_animation_from_data(p, (key && key[0]) ? key : "", "");
		if (!anim) return NULL;
		ztd_rlottie_t *h = new (std::nothrow) ztd_rlottie_handle();
		if (!h) {
			lottie_animation_destroy(anim);
			return NULL;
		}
		h->anim = anim;
		return h;
	} catch (...) {
		return NULL;
	}
}

extern "C" bool ztd_rlottie_get_info(ztd_rlottie_t *h, size_t *w, size_t *h_out,
	size_t *total_frames, double *fps) {
	if (w) *w = 0;
	if (h_out) *h_out = 0;
	if (total_frames) *total_frames = 0;
	if (fps) *fps = 0.0;
	if (!h || !h->anim) return false;
	std::lock_guard<std::mutex> lk(g_rlottie_shim_mtx);
	try {
		size_t lw = 0, lh = 0;
		lottie_animation_get_size(h->anim, &lw, &lh);
		size_t total = lottie_animation_get_totalframe(h->anim);
		double rate = lottie_animation_get_framerate(h->anim);
		if (w) *w = lw;
		if (h_out) *h_out = lh;
		if (total_frames) *total_frames = total;
		if (fps) *fps = rate;
		return (lw > 0 && lh > 0 && total > 0 && std::isfinite(rate) && rate > 0.0);
	} catch (...) {
		return false;
	}
}

extern "C" bool ztd_rlottie_render_bgra(ztd_rlottie_t *h, size_t frame, uint32_t *buf,
	size_t w, size_t h_px, size_t stride_bytes) {
	if (!h || !h->anim || !buf) return false;
	if (w < 1 || w > 160 || h_px < 1 || h_px > 160) return false;
	if (w > (std::numeric_limits<size_t>::max() / 4u)) return false;
	size_t min_stride = w * 4u;
	if (stride_bytes < min_stride) return false;
	if (h_px > (std::numeric_limits<size_t>::max() / stride_bytes)) return false;
	std::lock_guard<std::mutex> lk(g_rlottie_shim_mtx);
	try {
		size_t total = lottie_animation_get_totalframe(h->anim);
		if (total == 0) return false;
		if (frame >= total) frame = total - 1;
		lottie_animation_render(h->anim, frame, buf, w, h_px, stride_bytes);
		return true;
	} catch (...) {
		return false;
	}
}

extern "C" void ztd_rlottie_destroy(ztd_rlottie_t *h) {
	if (!h) return;
	{
		std::lock_guard<std::mutex> lk(g_rlottie_shim_mtx);
		try {
			if (h->anim) {
				lottie_animation_destroy(h->anim);
				h->anim = NULL;
			}
		} catch (...) {
		}
	}
	delete h;
}

#else

extern "C" void ztd_rlottie_disable_cache(void) {}

extern "C" ztd_rlottie_t *ztd_rlottie_open_data(const char *json, const char *key) {
	(void)json;
	(void)key;
	return NULL;
}

extern "C" bool ztd_rlottie_get_info(ztd_rlottie_t *h, size_t *w, size_t *h_out,
	size_t *total_frames, double *fps) {
	(void)h;
	if (w) *w = 0;
	if (h_out) *h_out = 0;
	if (total_frames) *total_frames = 0;
	if (fps) *fps = 0.0;
	return false;
}

extern "C" bool ztd_rlottie_render_bgra(ztd_rlottie_t *h, size_t frame, uint32_t *buf,
	size_t w, size_t h_px, size_t stride_bytes) {
	(void)h;
	(void)frame;
	(void)buf;
	(void)w;
	(void)h_px;
	(void)stride_bytes;
	return false;
}

extern "C" void ztd_rlottie_destroy(ztd_rlottie_t *h) {
	(void)h;
}

#endif
