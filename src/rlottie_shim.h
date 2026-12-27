#ifndef ZTD_RLOTTIE_SHIM_H
#define ZTD_RLOTTIE_SHIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ztd_rlottie_handle ztd_rlottie_t;

void ztd_rlottie_disable_cache(void);
ztd_rlottie_t *ztd_rlottie_open_data(const char *json, const char *key);
bool ztd_rlottie_get_info(ztd_rlottie_t *h, size_t *w, size_t *h_out,
	size_t *total_frames, double *fps);
bool ztd_rlottie_render_bgra(ztd_rlottie_t *h, size_t frame, uint32_t *buf,
	size_t w, size_t h_px, size_t stride_bytes);
void ztd_rlottie_destroy(ztd_rlottie_t *h);

#ifdef __cplusplus
}
#endif

#endif
