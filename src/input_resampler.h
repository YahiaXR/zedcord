#ifndef ZTD_INPUT_RESAMPLER_H
#define ZTD_INPUT_RESAMPLER_H

#include <stdbool.h>
#include <stdint.h>

#define INPUT_RING_CAP 16
#define INPUT_TRACK_SLOTS 4
#define INPUT_SLOP_DP 10.0f
#define INPUT_STOP_VEL_DP 8.0f
#define INPUT_MAX_VEL_DP 9000.0f
#define INPUT_BRAKE_VEL_DP 40.0f
#define INPUT_DECEL_K 2.35f
#define INPUT_STACK_WINDOW_MS 350
#define INPUT_STACK_BOOST 0.65f

struct input_sample {
	float x, y;
	int64_t t_ns;
};

struct touch_point_track {
	int id;
	float x, y;
	bool active;
};

struct input_resampler {
	struct input_sample ring[INPUT_RING_CAP];
	struct touch_point_track tracks[INPUT_TRACK_SLOTS];
	int head;
	int count;
	int active_id;
	bool active;
	int64_t frame_period_ns;
	float prev_rx, prev_ry;
	bool has_prev;
	int raw_count_frame;
	bool trace_enabled;
};

enum scroll_axis {
	SCROLL_AXIS_NONE = 0,
	SCROLL_AXIS_VERT = 1,
	SCROLL_AXIS_HORIZ = 2,
};

struct scroll_state {
	double offset;
	double max_offset;
	double velocity;
	double squish;
	double squish_vel;
	bool dragging;
	bool flinging;
	bool braked;
	enum scroll_axis axis;
	int touch_id;
	float down_x, down_y;
	float last_x, last_y;
	int64_t last_fling_end_ns;
	double last_fling_vel;
};

struct touch_guard {
	int press_touch_id;
	int consumed_touch_id;
	bool long_press_fired;
};

int64_t input_mono_ns(void);

void input_resampler_init(struct input_resampler *r);
void input_resampler_reset(struct input_resampler *r);
void input_resampler_push_down(struct input_resampler *r, int id, float x, float y, int64_t now_ns);
void input_resampler_push_move(struct input_resampler *r, int id, float x, float y, int64_t now_ns);
void input_resampler_push_up(struct input_resampler *r, int id, int64_t now_ns);
void input_resampler_cancel(struct input_resampler *r);
bool input_resampler_last_pos(const struct input_resampler *r, int id, float *x_out, float *y_out);
bool input_resampler_is_active(const struct input_resampler *r);
int input_resampler_raw_count_and_reset(struct input_resampler *r);
void input_resampler_update_frame_period(struct input_resampler *r, int64_t dt_ns);
bool input_resample_at(struct input_resampler *r, int64_t now_ns,
	float *out_x, float *out_y, float *out_dx, float *out_dy, float dpi_scale);
float input_resampler_release_velocity(const struct input_resampler *r, bool vertical, float dpi_scale);
void input_drag_trace_log(double frame_dt_ms, double scroll_dy_px, int raw_touch_count);
bool input_drag_trace_enabled(void);

void scroll_state_init(struct scroll_state *s);
void scroll_state_down(struct scroll_state *s, int id, float x, float y, float dpi_scale);
enum scroll_axis scroll_state_move(struct scroll_state *s, float dx, float dy, float x, float y,
	float dpi_scale, bool allow_horiz);
void scroll_state_up(struct scroll_state *s, float release_vel, int64_t now_ns, float dpi_scale);
void scroll_state_cancel(struct scroll_state *s);
bool scroll_state_step(struct scroll_state *s, double dt_s, float dpi_scale);

void touch_guard_init(struct touch_guard *g);
void touch_guard_down(struct touch_guard *g, int id);
void touch_guard_fire_long_press(struct touch_guard *g);
bool touch_guard_is_consumed(const struct touch_guard *g, int id);
bool touch_guard_handle_up_or_cancel(struct touch_guard *g, int id);

#endif
