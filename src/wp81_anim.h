#ifndef ZTD_WP81_ANIM_H
#define ZTD_WP81_ANIM_H

#include <stdbool.h>
#include <stdint.h>

#define WP81_TILT_MAX_SLOTS 8
#define WP81_TURNSTILE_OUT_MS 130.0
#define WP81_TURNSTILE_IN_MS 280.0
#define WP81_TURNSTILE_STAGGER_MS 28.0
#define WP81_TURNSTILE_STAGGER_CAP_MS 120.0
#define WP81_TURNSTILE_DEG 80.0
#define WP81_TURNSTILE_HINGE_FRAC (-0.10f)
#define WP81_PIVOT_SNAP_MS 300.0
#define WP81_JUMPLIST_CELLS 35
#define WP81_JUMPLIST_IN_MS 320.0
#define WP81_JUMPLIST_OUT_MS 240.0

#define WP81_DOCK_EXIT_MS 120.0
#define WP81_DOCK_ENTER_MS 230.0
#define WP81_DOCK_EXIT_STAGGER_MS 14.0
#define WP81_DOCK_ENTER_STAGGER_MS 16.0
#define WP81_DOCK_EDGE_OUT_MS 180.0
#define WP81_DOCK_EDGE_IN_MS 220.0

struct wp81_quad3d {
	float x[4];
	float y[4];
	float z[4];
};

struct wp81_turnstile {
	bool active;
	int dir;
	uint64_t start_us;
};

struct wp81_tilt_slot {
	bool active;
	bool pressed;
	uint64_t tag;
	float x, y, w, h;
	float fx, fy;
	float from, to, val;
	uint64_t start_us;
};

struct wp81_jumplist {
	bool open;
	bool closing;
	bool animating;
	uint64_t start_us;
};

enum bottom_dock_kind {
	DOCK_NONE = 0,
	DOCK_FOOTER = 1,
	DOCK_COMPOSER = 2,
	DOCK_PICKER_SEARCH = 3,
	DOCK_VOICE_REC = 4,
};

struct bottom_dock_anim {
	enum bottom_dock_kind current;
	enum bottom_dock_kind outgoing;
	enum bottom_dock_kind pending;
	uint64_t start_us;
	int phase; /* 0 = idle, 1 = exit, 2 = enter */
	bool active;
	bool edge_anim;
};

double wp81_quintic_out(double t);
double wp81_quartic_in(double t);
double wp81_overscroll_scale_y(double squish);
void wp81_squish_step(double *squish, double *vel, double dt_s);

void wp81_project_quad(float x, float y, float w, float h,
	float ox, float oy, float rx_deg, float ry_deg,
	float tz, float sx, float sy,
	float viewport_w, float viewport_h,
	struct wp81_quad3d *out);

void wp81_turnstile_start(struct wp81_turnstile *ts, int dir, uint64_t now_us);
void wp81_turnstile_eval_page(const struct wp81_turnstile *ts, uint64_t now_us, int row_idx,
	bool *is_outgoing, float *deg_out, float *alpha_out, bool *done_out);

int wp81_tilt_begin(uint64_t tag, float x, float y, float w, float h, float fx, float fy, uint64_t now_us);
void wp81_tilt_release(uint64_t tag, uint64_t now_us);
void wp81_tilt_release_all(uint64_t now_us);
bool wp81_tilt_step(uint64_t now_us);
bool wp81_tilt_any_active(void);
bool wp81_tilt_query(uint64_t tag, float *press_out, float *fx_out, float *fy_out);

void wp81_swivel_eval(double elapsed_ms, bool opening, float *deg_out, float *alpha_out, bool *done_out);

void wp81_jumplist_open(struct wp81_jumplist *jl, uint64_t now_us);
void wp81_jumplist_close(struct wp81_jumplist *jl, uint64_t now_us);
bool wp81_jumplist_active(const struct wp81_jumplist *jl);
bool wp81_jumplist_is_open_or_anim(const struct wp81_jumplist *jl);
bool wp81_jumplist_step(struct wp81_jumplist *jl, uint64_t now_us);
void wp81_jumplist_cell_eval(const struct wp81_jumplist *jl, int cell_idx_0_to_24, uint64_t now_us,
	float *rx_deg_out, float *alpha_out, float *tz_out);
void wp81_jumplist_cell_eval_grid(const struct wp81_jumplist *jl, int idx, int cols, int rows, uint64_t now_us,
	float *rx_deg_out, float *alpha_out, float *tz_out);

void bottom_dock_init(struct bottom_dock_anim *d, enum bottom_dock_kind initial);
void bottom_dock_transition(struct bottom_dock_anim *d, enum bottom_dock_kind target, uint64_t now_us);
bool bottom_dock_step(struct bottom_dock_anim *d, uint64_t now_us);
bool bottom_dock_active(const struct bottom_dock_anim *d);
enum bottom_dock_kind bottom_dock_visible_kind(const struct bottom_dock_anim *d);
bool bottom_dock_touch_locked(const struct bottom_dock_anim *d);
void bottom_dock_shell_eval(const struct bottom_dock_anim *d, double bar_h, uint64_t now_us,
	double *shell_dy_out, float *shell_alpha_out);
void bottom_dock_item_eval(const struct bottom_dock_anim *d, int item_idx, int item_count,
	double bar_h, uint64_t now_us, double *dy_out, float *alpha_out);

#endif
