#define _POSIX_C_SOURCE 200809L

#include "input_resampler.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NS_PER_MS 1000000LL
#define NS_PER_S 1000000000LL
#define DEFAULT_FRAME_NS 16666667LL

static int g_trace_state = -1;

static float safe_dpi(float dpi_scale) {
	return dpi_scale < 0.5f ? 1.0f : dpi_scale;
}

static double clamp_d(double v, double lo, double hi) {
	return v < lo ? lo : (v > hi ? hi : v);
}

static int64_t clamp_i64(int64_t v, int64_t lo, int64_t hi) {
	return v < lo ? lo : (v > hi ? hi : v);
}

static bool read_trace_env(void) {
	const char *env = getenv("ZTD_DRAG_TRACE");
	return env != NULL && env[0] != '\0' && strcmp(env, "0") != 0;
}

static void ring_push(struct input_resampler *r, float x, float y, int64_t t_ns) {
	r->ring[r->head].x = x;
	r->ring[r->head].y = y;
	r->ring[r->head].t_ns = t_ns;
	r->head = (r->head + 1) % INPUT_RING_CAP;
	if (r->count < INPUT_RING_CAP)
		r->count++;
}

static struct input_sample ring_get(const struct input_resampler *r, int idx) {
	int pos = (r->head - r->count + idx + INPUT_RING_CAP) % INPUT_RING_CAP;
	return r->ring[pos];
}

int64_t input_mono_ns(void) {
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (int64_t)ts.tv_sec * NS_PER_S + (int64_t)ts.tv_nsec;
}

static void track_set(struct input_resampler *r, int id, float x, float y, bool active) {
	int free_idx = -1;
	for (int i = 0; i < INPUT_TRACK_SLOTS; i++) {
		if (r->tracks[i].id == id) {
			r->tracks[i].x = x;
			r->tracks[i].y = y;
			r->tracks[i].active = active;
			return;
		}
		if (free_idx < 0 && !r->tracks[i].active) free_idx = i;
	}
	int slot = (free_idx >= 0) ? free_idx : (id & (INPUT_TRACK_SLOTS - 1));
	r->tracks[slot].id = id;
	r->tracks[slot].x = x;
	r->tracks[slot].y = y;
	r->tracks[slot].active = active;
}

static void track_mark_inactive(struct input_resampler *r, int id) {
	for (int i = 0; i < INPUT_TRACK_SLOTS; i++) {
		if (r->tracks[i].id == id) {
			r->tracks[i].active = false;
			return;
		}
	}
}

void input_resampler_init(struct input_resampler *r) {
	if (!r)
		return;
	memset(r, 0, sizeof(*r));
	r->active_id = -1;
	for (int i = 0; i < INPUT_TRACK_SLOTS; i++) {
		r->tracks[i].id = -1;
		r->tracks[i].active = false;
	}
	r->frame_period_ns = DEFAULT_FRAME_NS;
	bool trace = read_trace_env();
	g_trace_state = trace ? 1 : 0;
	r->trace_enabled = trace;
}

void input_resampler_reset(struct input_resampler *r) {
	if (!r)
		return;
	r->head = 0;
	r->count = 0;
	r->active_id = -1;
	r->active = false;
	r->prev_rx = 0.0f;
	r->prev_ry = 0.0f;
	r->has_prev = false;
	r->raw_count_frame = 0;
}

void input_resampler_push_down(struct input_resampler *r, int id, float x, float y, int64_t now_ns) {
	if (!r)
		return;
	input_resampler_reset(r);
	r->active = true;
	r->active_id = id;
	track_set(r, id, x, y, true);
	ring_push(r, x, y, now_ns);
}

void input_resampler_push_move(struct input_resampler *r, int id, float x, float y, int64_t now_ns) {
	if (!r)
		return;
	track_set(r, id, x, y, true);
	if (!r->active || id != r->active_id)
		return;
	ring_push(r, x, y, now_ns);
	r->raw_count_frame++;
}

void input_resampler_push_up(struct input_resampler *r, int id, int64_t now_ns) {
	if (!r)
		return;
	track_mark_inactive(r, id);
	if (!r->active || id != r->active_id)
		return;
	if (r->count > 0) {
		struct input_sample last = ring_get(r, r->count - 1);
		if (now_ns > last.t_ns)
			ring_push(r, last.x, last.y, now_ns);
	}
	r->active = false;
	r->active_id = -1;
}

void input_resampler_cancel(struct input_resampler *r) {
	if (!r)
		return;
	for (int i = 0; i < INPUT_TRACK_SLOTS; i++)
		r->tracks[i].active = false;
	input_resampler_reset(r);
}

bool input_resampler_last_pos(const struct input_resampler *r, int id, float *x_out, float *y_out) {
	if (!r)
		return false;
	for (int i = 0; i < INPUT_TRACK_SLOTS; i++) {
		if (r->tracks[i].id == id) {
			if (x_out) *x_out = r->tracks[i].x;
			if (y_out) *y_out = r->tracks[i].y;
			return true;
		}
	}
	if (r->count > 0 && r->active_id == id) {
		struct input_sample last = ring_get(r, r->count - 1);
		if (x_out) *x_out = last.x;
		if (y_out) *y_out = last.y;
		return true;
	}
	return false;
}

bool input_resampler_is_active(const struct input_resampler *r) {
	return r && r->active;
}

int input_resampler_raw_count_and_reset(struct input_resampler *r) {
	if (!r)
		return 0;
	int c = r->raw_count_frame;
	r->raw_count_frame = 0;
	return c;
}

void input_resampler_update_frame_period(struct input_resampler *r, int64_t dt_ns) {
	if (!r)
		return;
	if (dt_ns < 2 * NS_PER_MS || dt_ns > 100 * NS_PER_MS)
		return;
	if (r->frame_period_ns <= 0)
		r->frame_period_ns = DEFAULT_FRAME_NS;
	double ema = 0.15 * (double)dt_ns + 0.85 * (double)r->frame_period_ns;
	r->frame_period_ns = clamp_i64((int64_t)llround(ema), 5 * NS_PER_MS, 34 * NS_PER_MS);
}

bool input_resample_at(struct input_resampler *r, int64_t now_ns,
	float *out_x, float *out_y, float *out_dx, float *out_dy, float dpi_scale) {
	if (!r || !r->active || r->count == 0)
		return false;

	float scale = safe_dpi(dpi_scale);
	int64_t fp = r->frame_period_ns > 0 ? r->frame_period_ns : DEFAULT_FRAME_NS;
	struct input_sample s0 = ring_get(r, 0);
	struct input_sample sn = ring_get(r, r->count - 1);

	double speed_dp = 0.0;
	double vx_px = 0.0, vy_px = 0.0;
	bool has_vel = false;
	for (int i = r->count - 2; i >= 0; i--) {
		struct input_sample cand = ring_get(r, i);
		if (sn.t_ns > cand.t_ns) {
			double dt_s = (double)(sn.t_ns - cand.t_ns) / 1e9;
			vx_px = (double)(sn.x - cand.x) / dt_s;
			vy_px = (double)(sn.y - cand.y) / dt_s;
			speed_dp = hypot(vx_px, vy_px) / (double)scale;
			has_vel = true;
			break;
		}
	}

	int64_t normal_lag_ns = clamp_i64((int64_t)(0.30 * (double)fp), 3 * NS_PER_MS, 6 * NS_PER_MS);
	int64_t slow_lag_ns = 2 * NS_PER_MS;
	int64_t lag_ns = normal_lag_ns;
	if (speed_dp < 150.0) {
		lag_ns = slow_lag_ns;
	} else if (speed_dp < 300.0) {
		double u = (speed_dp - 150.0) / 150.0;
		lag_ns = slow_lag_ns + (int64_t)llround(u * (double)(normal_lag_ns - slow_lag_ns));
	}
	int64_t t_target = now_ns - lag_ns;

	float rx = sn.x;
	float ry = sn.y;

	if (r->count == 1 || t_target <= s0.t_ns) {
		rx = s0.x;
		ry = s0.y;
	} else if (t_target <= sn.t_ns) {
		for (int i = r->count - 1; i > 0; i--) {
			struct input_sample b = ring_get(r, i);
			struct input_sample a = ring_get(r, i - 1);
			if (a.t_ns <= t_target) {
				int64_t dt = b.t_ns - a.t_ns;
				if (dt <= 0) {
					rx = b.x;
					ry = b.y;
				} else {
					double u = clamp_d((double)(t_target - a.t_ns) / (double)dt, 0.0, 1.0);
					rx = (float)((double)a.x + u * (double)(b.x - a.x));
					ry = (float)((double)a.y + u * (double)(b.y - a.y));
				}
				break;
			}
		}
	} else if (has_vel && speed_dp >= 150.0) {
		double max_extrap_ns = 0.5 * (double)fp;
		if (max_extrap_ns > 8.0 * (double)NS_PER_MS)
			max_extrap_ns = 8.0 * (double)NS_PER_MS;
		double extrap_ns = (double)(t_target - sn.t_ns);
		if (extrap_ns > max_extrap_ns)
			extrap_ns = max_extrap_ns;
		if (extrap_ns > 0.0) {
			double extrap_s = extrap_ns / 1e9;
			rx = (float)((double)sn.x + vx_px * extrap_s);
			ry = (float)((double)sn.y + vy_px * extrap_s);
		}
	}

	float dx = r->has_prev ? (rx - r->prev_rx) : 0.0f;
	float dy = r->has_prev ? (ry - r->prev_ry) : 0.0f;
	r->prev_rx = rx;
	r->prev_ry = ry;
	r->has_prev = true;
	r->raw_count_frame = 0;

	if (out_x)
		*out_x = rx;
	if (out_y)
		*out_y = ry;
	if (out_dx)
		*out_dx = dx;
	if (out_dy)
		*out_dy = dy;
	return true;
}

float input_resampler_release_velocity(const struct input_resampler *r, bool vertical, float dpi_scale) {
	if (!r || r->count < 2)
		return 0.0f;

	float scale = safe_dpi(dpi_scale);
	double max_vel = (double)INPUT_MAX_VEL_DP * (double)scale;
	int last_idx = r->count - 1;
	struct input_sample newest = ring_get(r, last_idx);

	int start_idx = last_idx;
	while (start_idx > 0 && newest.t_ns - ring_get(r, start_idx - 1).t_ns <= 90 * NS_PER_MS)
		start_idx--;

	int end_idx = last_idx;
	while (end_idx > start_idx) {
		struct input_sample cur = ring_get(r, end_idx);
		struct input_sample prev = ring_get(r, end_idx - 1);
		if (newest.t_ns - prev.t_ns > 12 * NS_PER_MS)
			break;
		double seg_dt = (double)(cur.t_ns - prev.t_ns) / 1e9;
		double d = vertical ? fabs((double)(cur.y - prev.y)) : fabs((double)(cur.x - prev.x));
		double seg_speed_dp = (seg_dt > 1e-6) ? (d / seg_dt) / (double)scale : 0.0;
		if (d < 0.5 * (double)scale || seg_speed_dp < 15.0)
			end_idx--;
		else
			break;
	}

	if (end_idx <= start_idx)
		return 0.0f;

	int64_t t_ref = ring_get(r, end_idx).t_ns;
	double sw = 0.0, st = 0.0, sy = 0.0;
	for (int i = start_idx; i <= end_idx; i++) {
		struct input_sample s = ring_get(r, i);
		double t = (double)(s.t_ns - t_ref) / 1e9;
		double v = vertical ? (double)s.y : (double)s.x;
		double w = exp(t / 0.045);
		sw += w;
		st += w * t;
		sy += w * v;
	}
	if (sw <= 0.0)
		return 0.0f;

	double t_mean = st / sw;
	double y_mean = sy / sw;
	double num = 0.0, den = 0.0;
	for (int i = start_idx; i <= end_idx; i++) {
		struct input_sample s = ring_get(r, i);
		double t = (double)(s.t_ns - t_ref) / 1e9;
		double v = vertical ? (double)s.y : (double)s.x;
		double w = exp(t / 0.045);
		double dt = t - t_mean;
		num += w * dt * (v - y_mean);
		den += w * dt * dt;
	}
	if (den <= 1e-12)
		return 0.0f;

	return (float)clamp_d(num / den, -max_vel, max_vel);
}

bool input_drag_trace_enabled(void) {
	if (g_trace_state < 0)
		g_trace_state = read_trace_env() ? 1 : 0;
	return g_trace_state != 0;
}

void input_drag_trace_log(double frame_dt_ms, double scroll_dy_px, int raw_touch_count) {
	if (!input_drag_trace_enabled())
		return;
	fprintf(stderr, "[ZTD_DRAG] dt=%.2fms dy=%.2fpx raw=%d\n", frame_dt_ms, scroll_dy_px, raw_touch_count);
}

void scroll_state_init(struct scroll_state *s) {
	if (!s)
		return;
	memset(s, 0, sizeof(*s));
	s->touch_id = -1;
	s->axis = SCROLL_AXIS_NONE;
}

void scroll_state_down(struct scroll_state *s, int id, float x, float y, float dpi_scale) {
	if (!s)
		return;
	float scale = safe_dpi(dpi_scale);
	s->touch_id = id;
	s->down_x = x;
	s->down_y = y;
	s->last_x = x;
	s->last_y = y;
	s->axis = SCROLL_AXIS_NONE;
	s->dragging = false;
	s->braked = false;
	if (fabs(s->velocity) > (double)INPUT_BRAKE_VEL_DP * (double)scale) {
		s->velocity = 0.0;
		s->flinging = false;
		s->braked = true;
	}
}

enum scroll_axis scroll_state_move(struct scroll_state *s, float dx, float dy, float x, float y,
	float dpi_scale, bool allow_horiz) {
	if (!s)
		return SCROLL_AXIS_NONE;
	float scale = safe_dpi(dpi_scale);
	s->last_x = x;
	s->last_y = y;
	if (s->axis == SCROLL_AXIS_NONE) {
		double dist = hypot((double)(x - s->down_x), (double)(y - s->down_y));
		if (dist > (double)INPUT_SLOP_DP * (double)scale) {
			if (!allow_horiz)
				s->axis = SCROLL_AXIS_VERT;
			else if (fabs((double)(x - s->down_x)) > fabs((double)(y - s->down_y)))
				s->axis = SCROLL_AXIS_HORIZ;
			else
				s->axis = SCROLL_AXIS_VERT;
			s->dragging = true;
			s->flinging = false;
			s->velocity = 0.0;
		}
	}
	return s->axis;
}

void scroll_state_up(struct scroll_state *s, float release_vel, int64_t now_ns, float dpi_scale) {
	if (!s)
		return;
	float scale = safe_dpi(dpi_scale);
	double stop_vel = (double)INPUT_STOP_VEL_DP * (double)scale;
	double max_vel = (double)INPUT_MAX_VEL_DP * (double)scale;
	double vel = (double)release_vel;

	s->dragging = false;
	s->axis = SCROLL_AXIS_NONE;
	s->touch_id = -1;

	if (fabs(vel) > stop_vel) {
		int64_t window_ns = (int64_t)INPUT_STACK_WINDOW_MS * NS_PER_MS;
		if (s->last_fling_end_ns > 0 && now_ns >= s->last_fling_end_ns &&
			(now_ns - s->last_fling_end_ns) <= window_ns) {
			if ((vel > 0.0 && s->last_fling_vel > 0.0) || (vel < 0.0 && s->last_fling_vel < 0.0))
				vel += (double)INPUT_STACK_BOOST * s->last_fling_vel;
		}
		vel = clamp_d(vel, -max_vel, max_vel);
		s->velocity = vel;
		s->flinging = true;
		s->last_fling_vel = vel;
		s->last_fling_end_ns = now_ns;
	} else {
		s->velocity = 0.0;
		s->flinging = false;
	}
}

void scroll_state_cancel(struct scroll_state *s) {
	if (!s)
		return;
	s->dragging = false;
	s->axis = SCROLL_AXIS_NONE;
	s->touch_id = -1;
	s->squish = 0.0;
	s->squish_vel = 0.0;
	s->braked = false;
}

bool scroll_state_step(struct scroll_state *s, double dt_s, float dpi_scale) {
	if (!s)
		return false;
	float scale = safe_dpi(dpi_scale);
	dt_s = clamp_d(dt_s, 0.0, 0.05);
	double stop_vel = (double)INPUT_STOP_VEL_DP * (double)scale;
	double max_off = s->max_offset > 0.0 ? s->max_offset : 0.0;

	if (s->flinging) {
		double k = (double)INPUT_DECEL_K;
		double e = exp(-k * dt_s);
		double v_new = s->velocity * e;
		double delta = (s->velocity / k) * (1.0 - e);
		s->offset += delta;
		s->velocity = v_new;

		if (s->offset < 0.0) {
			double impact = fabs(s->velocity) / (double)scale;
			s->offset = 0.0;
			if (impact > 0.0)
				s->squish_vel -= clamp_d(impact / 2000.0, 0.0, 1.0) * 4.0;
			s->velocity = 0.0;
			s->flinging = false;
			s->offset = round(s->offset * (double)scale) / (double)scale;
		} else if (s->offset > max_off) {
			double impact = fabs(s->velocity) / (double)scale;
			s->offset = max_off;
			if (impact > 0.0)
				s->squish_vel += clamp_d(impact / 2000.0, 0.0, 1.0) * 4.0;
			s->velocity = 0.0;
			s->flinging = false;
			s->offset = round(s->offset * (double)scale) / (double)scale;
		} else if (fabs(v_new) < stop_vel) {
			s->velocity = 0.0;
			s->flinging = false;
			s->offset = round(s->offset * (double)scale) / (double)scale;
		}
	}

	const double omega = 18.0;
	double rem = dt_s;
	while (rem > 0.0) {
		double h = rem > 0.008 ? 0.008 : rem;
		double acc = -omega * omega * s->squish - 2.0 * omega * s->squish_vel;
		s->squish_vel += acc * h;
		s->squish += s->squish_vel * h;
		rem -= h;
	}
	s->squish = clamp_d(s->squish, -1.0, 1.0);
	if (fabs(s->squish) <= 0.001 && fabs(s->squish_vel) <= 0.001) {
		s->squish = 0.0;
		s->squish_vel = 0.0;
	}

	return s->flinging || fabs(s->squish) > 0.001;
}

void touch_guard_init(struct touch_guard *g) {
	if (!g)
		return;
	g->press_touch_id = -1;
	g->consumed_touch_id = -1;
	g->long_press_fired = false;
}

void touch_guard_down(struct touch_guard *g, int id) {
	if (!g)
		return;
	g->press_touch_id = id;
	g->long_press_fired = false;
}

void touch_guard_fire_long_press(struct touch_guard *g) {
	if (!g)
		return;
	g->consumed_touch_id = g->press_touch_id;
	g->long_press_fired = true;
}

bool touch_guard_is_consumed(const struct touch_guard *g, int id) {
	if (!g)
		return false;
	return g->consumed_touch_id != -1 && g->consumed_touch_id == id;
}

bool touch_guard_handle_up_or_cancel(struct touch_guard *g, int id) {
	if (!g)
		return false;
	if (id < 0) {
		bool was_consumed = (g->consumed_touch_id != -1);
		g->press_touch_id = -1;
		g->consumed_touch_id = -1;
		g->long_press_fired = false;
		return was_consumed;
	}
	if (g->press_touch_id == id) {
		g->press_touch_id = -1;
		g->long_press_fired = false;
	}
	if (g->consumed_touch_id != -1 && g->consumed_touch_id == id) {
		g->consumed_touch_id = -1;
		return true;
	}
	return false;
}
