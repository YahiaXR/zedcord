#ifndef ZTD_MEDIA_H
#define ZTD_MEDIA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gpu_batch.h"

struct ztd_sticker;
struct ztd_anim;

typedef enum {
	MEDIA_KIND_EMOJI = 0,
	MEDIA_KIND_STICKER = 1,
	MEDIA_KIND_GIF = 2,
	MEDIA_KIND_GIFV = 3,
	MEDIA_KIND_IMAGE = 4,
	MEDIA_KIND_LOTTIE = 5,
} MediaKind;

typedef struct media_handle {
	gpu_tex_t tex_id;
	int tex_w;
	int tex_h;
	uint32_t gen;
} MediaHandle;

struct media_gif_diag {
	int active_anims;
	uint64_t frames_presented;
	double avg_decode_ms;
	double avg_upload_ms;
	double avg_present_delta_ms;
	double avg_frame_delay_ms;
	double effective_fps;
};

/* Core lifecycle & GPU pump */
void media_init(void);
void media_shutdown(void);
void media_shutdown_gpu(void);
void media_gpu_pump_main_thread(void);
void media_gpu_pump_budgeted(uint32_t max_uploads, uint64_t max_ns);
void media_picker_set_scrolling(bool scrolling);
bool media_set_touch_active(bool active);
bool media_is_touch_active(void);
int media_viewport_max_px(void);
uint64_t media_revision(void);

/* Two-stage emoji-speed media pipeline */
MediaHandle media_request_poster(const char *poster_url, const char *fallback_anim_url,
	MediaKind kind, int max_px, int prio);
bool media_promote_animated(const char *anim_url, MediaKind kind, int max_px);
void media_demote_animated(const char *anim_url);
void media_demote_all_except(const char *const *keep_urls, int count);
bool media_get_animated_handle(const char *anim_url, MediaHandle *out);

/* Real-time dedicated animation scheduling & wakeup */
bool media_anim_has_ready_frame(void);
uint64_t media_next_anim_due_ns(void);
int media_anim_wake_fd(void);
void media_anim_drain_wake(void);
void media_get_gif_diag(struct media_gif_diag *out);

/* Pure testable helpers (GIF compositor, timing, texture realloc) */
struct ztd_gif_frame_op {
	int x, y, w, h;
	int canvas_w, canvas_h;
	int disposal;
	int trans_idx;
};
bool media_gif_composite_frame(uint8_t *canvas_rgba, uint8_t *prev_rgba,
	int canvas_w, int canvas_h,
	const uint8_t *indices, const uint8_t *palette_rgb, int palette_n,
	int fx, int fy, int fw, int fh, int disposal, int trans_idx, uint32_t bg_rgba);
bool media_tex_needs_realloc(int alloc_w, int alloc_h, int alloc_fmt,
	int new_w, int new_h, int new_fmt);
uint64_t media_compute_frame_delay_ns(int64_t pts_delta_ms, double fallback_fps, bool is_gif);

/* Avatars & legacy static/anim helpers (retained for full compatibility) */
gpu_tex_t media_avatar_tex(const char *kind, const char *id, const char *hash, float uv_out[4]);
void ui_gpu_avatar(const char *kind, const char *id, const char *hash, const char *name,
	double x, double y, double sz, const char *status_or_null, uint32_t bg_rgb);
struct media_handle media_handle_image(const char *url, int max_px);
struct media_handle media_handle_local_thumb(const char *path, int max_px);
bool media_handle_anim_tex(const char *url, int target_px, int max_frames,
	struct media_handle *h_out, struct ztd_anim *a_out, int priority);
bool media_handle_sticker_tex(const struct ztd_sticker *stk, int target_px,
	struct media_handle *h_out, struct ztd_anim *a_out, int priority);
bool media_handle_gifv_tex(const char *video_url, const char *poster_url, int max_px,
	struct media_handle *h_out, struct ztd_anim *a_out);
void media_cancel_offscreen_jobs(const char *const *keep_keys, int count);
gpu_tex_t media_image_tex(const char *url, int max_px, int *w_out, int *h_out);
gpu_tex_t media_local_thumb_tex(const char *path, int max_px, int *w_out, int *h_out);
bool media_anim_tex(const char *url, int target_px, int max_frames, struct ztd_anim *out);
bool media_anim_sticker_tex(const struct ztd_sticker *stk, int target_px, struct ztd_anim *out);
bool media_gifv_tex(const char *video_url, const char *poster_url, int max_px, struct ztd_anim *out);
bool media_anim_uv(const struct ztd_anim *a, uint64_t now_ms, float uv_out[4]);
void media_set_visible_anim_keys(const char *const *keys, int count);
void media_gallery_focus(const char *const *urls, int count, int active_idx);
bool media_download_to_cache(const char *url, char *path_out, size_t path_n);
bool media_save_to_downloads(const char *url_or_path, const char *filename, char *out_path, size_t out_n);
void media_save_to_downloads_async(const char *url_or_path, const char *filename, void (*cb)(bool ok, const char *out_path));
void media_evict_offscreen_anims(uint64_t active_frame_gen);
void media_trim_idle_pool(void);
void media_trim_idle(void);

#endif
