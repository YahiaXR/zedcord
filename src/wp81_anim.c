#include "wp81_anim.h"
#include "zrnboard.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef ZMC_TILT_DEG
#define ZMC_TILT_DEG 14.0
#endif
#ifndef ZMC_TILT_LIFT
#define ZMC_TILT_LIFT 40.0
#endif
#ifndef ZMC_PRESS_SINK
#define ZMC_PRESS_SINK 0.045
#endif
#ifndef ZMC_TILT_IN_MS
#define ZMC_TILT_IN_MS 90
#endif
#ifndef ZMC_TILT_OUT_MS
#define ZMC_TILT_OUT_MS 200
#endif

#define WP81_DEG_TO_RAD 0.01745329251994329576923690768489
#define WP81_SQUISH_OMEGA 18.0
#define WP81_SQUISH_MAX_DT 0.05
#define WP81_TURNSTILE_ALPHA_MS 60.0
#define WP81_JUMPLIST_GRID 5
#define WP81_JUMPLIST_MAX_DIAG 8
#define WP81_JUMPLIST_IN_STAGGER_MS 100.0
#define WP81_JUMPLIST_OUT_STAGGER_MS 80.0
#define WP81_JUMPLIST_FLIP_DEG 90.0
#define WP81_JUMPLIST_ALPHA_MS 40.0
#define WP81_JUMPLIST_TZ_DEPTH (-40.0)

static struct wp81_tilt_slot g_tilts[WP81_TILT_MAX_SLOTS];

static double clamp_d(double v, double lo, double hi) {
	return v < lo ? lo : (v > hi ? hi : v);
}

static float clamp_f(float v, float lo, float hi) {
	return v < lo ? lo : (v > hi ? hi : v);
}

static double elapsed_ms_since(uint64_t start_us, uint64_t now_us) {
	return now_us >= start_us ? (double)(now_us - start_us) / 1000.0 : 0.0;
}

double wp81_quintic_out(double t) {
	t = clamp_d(t, 0.0, 1.0);
	return 1.0 - pow(1.0 - t, 5.0);
}

double wp81_quartic_in(double t) {
	t = clamp_d(t, 0.0, 1.0);
	return t * t * t * t;
}

double wp81_overscroll_scale_y(double squish) {
	squish = clamp_d(squish, -1.0, 1.0);
	return 1.0 - fabs(squish) * 0.09;
}

void wp81_squish_step(double *squish, double *vel, double dt_s) {
	if (!squish || !vel)
		return;
	dt_s = clamp_d(dt_s, 0.0, WP81_SQUISH_MAX_DT);
	if (dt_s > 0.0) {
		double x0 = *squish;
		double v0 = *vel;
		double e = exp(-WP81_SQUISH_OMEGA * dt_s);
		double c = v0 + WP81_SQUISH_OMEGA * x0;
		*squish = (x0 + c * dt_s) * e;
		*vel = (v0 - c * WP81_SQUISH_OMEGA * dt_s) * e;
	}
	if (fabs(*squish) < 0.001 && fabs(*vel) < 0.005) {
		*squish = 0.0;
		*vel = 0.0;
	}
}

void wp81_project_quad(float x, float y, float w, float h,
	float ox, float oy, float rx_deg, float ry_deg,
	float tz, float sx, float sy,
	float viewport_w, float viewport_h,
	struct wp81_quad3d *out) {
	if (!out)
		return;

	float camera_z = 1.8f * (viewport_h > 1.0f ? viewport_h : 800.0f);
	float cx = viewport_w * 0.5f;
	float cy = viewport_h * 0.5f;

	double rx = (double)rx_deg * WP81_DEG_TO_RAD;
	double ry = (double)ry_deg * WP81_DEG_TO_RAD;
	double crx = cos(rx);
	double srx = sin(rx);
	double cry = cos(ry);
	double sry = sin(ry);

	float corners_x[4] = { x, x + w, x + w, x };
	float corners_y[4] = { y, y, y + h, y + h };

	for (int i = 0; i < 4; i++) {
		double lx = (double)(corners_x[i] - ox) * (double)sx;
		double ly = (double)(corners_y[i] - oy) * (double)sy;

		double y1 = ly * crx;
		double z1 = ly * srx;

		double x2 = lx * cry + z1 * sry;
		double z2 = -lx * sry + z1 * cry;

		float px = (float)(x2 + (double)ox);
		float py = (float)(y1 + (double)oy);
		float pz = (float)(z2 + (double)tz);

		float denom = camera_z - pz;
		if (denom < 10.0f)
			denom = 10.0f;
		float persp = camera_z / denom;

		out->x[i] = cx + (px - cx) * persp;
		out->y[i] = cy + (py - cy) * persp;
		out->z[i] = pz;
	}
}

void wp81_turnstile_start(struct wp81_turnstile *ts, int dir, uint64_t now_us) {
	if (!ts)
		return;
	ts->active = true;
	ts->dir = dir >= 0 ? 1 : -1;
	ts->start_us = now_us;
}

void wp81_turnstile_eval_page(const struct wp81_turnstile *ts, uint64_t now_us, int row_idx,
	bool *is_outgoing, float *deg_out, float *alpha_out, bool *done_out) {
	bool outgoing = false;
	float deg = 0.0f;
	float alpha = 1.0f;
	bool done = true;

	if (ts && ts->active) {
		double elapsed = elapsed_ms_since(ts->start_us, now_us);
		int dir = ts->dir >= 0 ? 1 : -1;

		if (elapsed < WP81_TURNSTILE_OUT_MS) {
			double e = wp81_quartic_in(elapsed / WP81_TURNSTILE_OUT_MS);
			outgoing = true;
			deg = (float)(dir > 0 ? -WP81_TURNSTILE_DEG * e : WP81_TURNSTILE_DEG * e);
			alpha = (float)(1.0 - e);
			done = false;
		} else {
			double r = row_idx > 0 ? (double)row_idx : 0.0;
			double d = fmin(WP81_TURNSTILE_STAGGER_CAP_MS, r * WP81_TURNSTILE_STAGGER_MS);
			double local = elapsed - WP81_TURNSTILE_OUT_MS - d;
			double start_deg = dir > 0 ? WP81_TURNSTILE_DEG : -WP81_TURNSTILE_DEG;

			outgoing = false;
			if (local <= 0.0) {
				deg = (float)start_deg;
				alpha = 0.0f;
			} else if (local < WP81_TURNSTILE_IN_MS) {
				double e = wp81_quintic_out(local / WP81_TURNSTILE_IN_MS);
				deg = (float)(start_deg * (1.0 - e));
				alpha = (float)fmin(1.0, local / WP81_TURNSTILE_ALPHA_MS);
			} else {
				deg = 0.0f;
				alpha = 1.0f;
			}
			done = elapsed >= (WP81_TURNSTILE_OUT_MS + WP81_TURNSTILE_IN_MS + WP81_TURNSTILE_STAGGER_CAP_MS);
		}
	}

	if (is_outgoing)
		*is_outgoing = outgoing;
	if (deg_out)
		*deg_out = deg;
	if (alpha_out)
		*alpha_out = alpha;
	if (done_out)
		*done_out = done;
}

static float tilt_eval_slot(const struct wp81_tilt_slot *s, uint64_t now_us) {
	double dur = s->pressed ? (double)ZMC_TILT_IN_MS : (double)ZMC_TILT_OUT_MS;
	double elapsed = elapsed_ms_since(s->start_us, now_us);
	double e = wp81_quintic_out(dur > 0.0 ? elapsed / dur : 1.0);
	return (float)((double)s->from + (double)(s->to - s->from) * e);
}

int wp81_tilt_begin(uint64_t tag, float x, float y, float w, float h, float fx, float fy, uint64_t now_us) {
	int idx = -1;
	int oldest_rel = -1;
	int oldest_any = 0;

	for (int i = 0; i < WP81_TILT_MAX_SLOTS; i++) {
		if (g_tilts[i].active && g_tilts[i].tag == tag) {
			idx = i;
			break;
		}
		if (!g_tilts[i].active && idx < 0)
			idx = i;
		if (g_tilts[i].active && !g_tilts[i].pressed) {
			if (oldest_rel < 0 || g_tilts[i].start_us < g_tilts[oldest_rel].start_us)
				oldest_rel = i;
		}
		if (g_tilts[i].start_us < g_tilts[oldest_any].start_us)
			oldest_any = i;
	}

	if (idx < 0)
		idx = oldest_rel >= 0 ? oldest_rel : oldest_any;

	float cur_val = 0.0f;
	if (g_tilts[idx].active && g_tilts[idx].tag == tag)
		cur_val = tilt_eval_slot(&g_tilts[idx], now_us);

	struct wp81_tilt_slot *s = &g_tilts[idx];
	s->active = true;
	s->pressed = true;
	s->tag = tag;
	s->x = x;
	s->y = y;
	s->w = w;
	s->h = h;
	s->fx = clamp_f(fx, 0.0f, 1.0f);
	s->fy = clamp_f(fy, 0.0f, 1.0f);
	s->from = cur_val;
	s->to = 1.0f;
	s->val = cur_val;
	s->start_us = now_us;
	return idx;
}

void wp81_tilt_release(uint64_t tag, uint64_t now_us) {
	for (int i = 0; i < WP81_TILT_MAX_SLOTS; i++) {
		struct wp81_tilt_slot *s = &g_tilts[i];
		if (s->active && s->pressed && s->tag == tag) {
			float cur_val = tilt_eval_slot(s, now_us);
			s->pressed = false;
			s->from = cur_val;
			s->to = 0.0f;
			s->val = cur_val;
			s->start_us = now_us;
		}
	}
}

void wp81_tilt_release_all(uint64_t now_us) {
	for (int i = 0; i < WP81_TILT_MAX_SLOTS; i++) {
		struct wp81_tilt_slot *s = &g_tilts[i];
		if (s->active && s->pressed) {
			float cur_val = tilt_eval_slot(s, now_us);
			s->pressed = false;
			s->from = cur_val;
			s->to = 0.0f;
			s->val = cur_val;
			s->start_us = now_us;
		}
	}
}

bool wp81_tilt_step(uint64_t now_us) {
	bool moving = false;
	for (int i = 0; i < WP81_TILT_MAX_SLOTS; i++) {
		struct wp81_tilt_slot *s = &g_tilts[i];
		if (!s->active)
			continue;

		s->val = tilt_eval_slot(s, now_us);
		if (!s->pressed && (double)s->val * ZMC_TILT_DEG < 0.05) {
			memset(s, 0, sizeof(*s));
			continue;
		}

		double dur = s->pressed ? (double)ZMC_TILT_IN_MS : (double)ZMC_TILT_OUT_MS;
		if (elapsed_ms_since(s->start_us, now_us) < dur || !s->pressed)
			moving = true;
	}
	return moving;
}

bool wp81_tilt_any_active(void) {
	for (int i = 0; i < WP81_TILT_MAX_SLOTS; i++) {
		if (g_tilts[i].active)
			return true;
	}
	return false;
}

bool wp81_tilt_query(uint64_t tag, float *press_out, float *fx_out, float *fy_out) {
	for (int i = 0; i < WP81_TILT_MAX_SLOTS; i++) {
		const struct wp81_tilt_slot *s = &g_tilts[i];
		if (s->active && s->tag == tag) {
			if (press_out)
				*press_out = s->val;
			if (fx_out)
				*fx_out = s->fx;
			if (fy_out)
				*fy_out = s->fy;
			return true;
		}
	}
	if (press_out)
		*press_out = 0.0f;
	return false;
}

void wp81_swivel_eval(double elapsed_ms, bool opening, float *deg_out, float *alpha_out, bool *done_out) {
	double dur = opening ? ZB_SWIVEL_IN_MS : ZB_SWIVEL_OUT_MS;
	double ms = elapsed_ms < 0.0 ? 0.0 : elapsed_ms;
	double t = clamp_d(dur > 0.0 ? ms / dur : 1.0, 0.0, 1.0);
	double e = zb_swivel_ease(t, opening ? 1 : 0);

	float deg;
	float alpha;
	if (opening) {
		deg = (float)(ZB_SWIVEL_IN_DEG * (1.0 - e));
		alpha = ms <= 0.0 ? 0.0f : (float)fmin(1.0, ms / 10.0);
	} else {
		deg = (float)(ZB_SWIVEL_OUT_DEG * e);
		alpha = ms >= dur ? 0.0f : (float)fmin(1.0, dur - ms);
	}

	if (deg_out)
		*deg_out = deg;
	if (alpha_out)
		*alpha_out = alpha;
	if (done_out)
		*done_out = ms >= dur;
}

void wp81_jumplist_open(struct wp81_jumplist *jl, uint64_t now_us) {
	if (!jl)
		return;
	jl->open = true;
	jl->closing = false;
	jl->animating = true;
	jl->start_us = now_us;
}

void wp81_jumplist_close(struct wp81_jumplist *jl, uint64_t now_us) {
	if (!jl)
		return;
	if (!jl->open && !jl->animating)
		return;
	if (jl->closing && jl->animating)
		return;
	jl->closing = true;
	jl->animating = true;
	jl->start_us = now_us;
}

bool wp81_jumplist_active(const struct wp81_jumplist *jl) {
	return jl && jl->animating;
}

bool wp81_jumplist_is_open_or_anim(const struct wp81_jumplist *jl) {
	return jl && (jl->open || jl->animating);
}

bool wp81_jumplist_step(struct wp81_jumplist *jl, uint64_t now_us) {
	if (!jl || !jl->animating)
		return false;

	double elapsed = elapsed_ms_since(jl->start_us, now_us);
	double dur = jl->closing ? WP81_JUMPLIST_OUT_MS : WP81_JUMPLIST_IN_MS;
	if (elapsed >= dur) {
		jl->animating = false;
		if (jl->closing) {
			jl->open = false;
			jl->closing = false;
		}
		return false;
	}
	return true;
}

void wp81_jumplist_cell_eval_grid(const struct wp81_jumplist *jl, int idx, int cols, int rows, uint64_t now_us,
	float *rx_deg_out, float *alpha_out, float *tz_out) {
	float rx = (float)WP81_JUMPLIST_FLIP_DEG;
	float alpha = 0.0f;
	float tz = 0.0f;

	if (jl) {
		if (!jl->animating) {
			if (jl->open) {
				rx = 0.0f;
				alpha = 1.0f;
			}
		} else {
			if (cols < 1) cols = 1;
			if (rows < 1) rows = 1;
			int total = cols * rows;
			if (idx < 0)
				idx = 0;
			else if (idx >= total)
				idx = total - 1;

			int row = idx / cols;
			int col = idx % cols;
			int diag = row + col;
			int max_diag = (rows - 1) + (cols - 1);
			if (max_diag < 1) max_diag = 1;
			double elapsed = elapsed_ms_since(jl->start_us, now_us);
			double max_delay = zb_delay(max_diag);
			if (max_delay <= 0.0) max_delay = 1.0;

			if (!jl->closing) {
				double delay = zb_delay(diag) * (WP81_JUMPLIST_IN_STAGGER_MS / max_delay);
				double cell_dur = WP81_JUMPLIST_IN_MS - WP81_JUMPLIST_IN_STAGGER_MS;
				double local = elapsed - delay;

				if (local <= 0.0) {
					rx = (float)(-WP81_JUMPLIST_FLIP_DEG);
					alpha = 0.0f;
					tz = (float)WP81_JUMPLIST_TZ_DEPTH;
				} else if (local < cell_dur) {
					double e = zb_rb_ease(local / cell_dur, 1);
					rx = (float)(-WP81_JUMPLIST_FLIP_DEG * (1.0 - e));
					alpha = (float)fmin(1.0, local / WP81_JUMPLIST_ALPHA_MS);
					tz = (float)(WP81_JUMPLIST_TZ_DEPTH * (1.0 - e));
				} else {
					rx = 0.0f;
					alpha = 1.0f;
					tz = 0.0f;
				}
			} else {
				int rev = max_diag - diag;
				double delay = zb_delay(rev) * (WP81_JUMPLIST_OUT_STAGGER_MS / max_delay);
				double cell_dur = WP81_JUMPLIST_OUT_MS - WP81_JUMPLIST_OUT_STAGGER_MS;
				double local = elapsed - delay;

				if (local <= 0.0) {
					rx = 0.0f;
					alpha = 1.0f;
					tz = 0.0f;
				} else if (local < cell_dur) {
					double e = zb_rb_ease(local / cell_dur, 0);
					rx = (float)(WP81_JUMPLIST_FLIP_DEG * e);
					alpha = (float)fmax(0.0, 1.0 - e);
					tz = (float)(WP81_JUMPLIST_TZ_DEPTH * e);
				} else {
					rx = (float)WP81_JUMPLIST_FLIP_DEG;
					alpha = 0.0f;
					tz = (float)WP81_JUMPLIST_TZ_DEPTH;
				}
			}
		}
	}

	if (rx_deg_out)
		*rx_deg_out = rx;
	if (alpha_out)
		*alpha_out = alpha;
	if (tz_out)
		*tz_out = tz;
}

void wp81_jumplist_cell_eval(const struct wp81_jumplist *jl, int cell_idx_0_to_24, uint64_t now_us,
	float *rx_deg_out, float *alpha_out, float *tz_out) {
	wp81_jumplist_cell_eval_grid(jl, cell_idx_0_to_24, WP81_JUMPLIST_GRID, WP81_JUMPLIST_GRID,
		now_us, rx_deg_out, alpha_out, tz_out);
}

void bottom_dock_init(struct bottom_dock_anim *d, enum bottom_dock_kind initial) {
	if (!d)
		return;
	memset(d, 0, sizeof(*d));
	d->current = initial;
	d->outgoing = DOCK_NONE;
	d->pending = initial;
	d->phase = 0;
	d->active = false;
	d->edge_anim = false;
}

void bottom_dock_transition(struct bottom_dock_anim *d, enum bottom_dock_kind target, uint64_t now_us) {
	if (!d)
		return;

	if (!d->active) {
		if (target == d->current)
			return;

		d->pending = target;
		d->start_us = now_us;
		d->active = true;

		if (d->current == DOCK_NONE && target != DOCK_NONE) {
			/* Edge slide-in from bottom */
			d->outgoing = DOCK_NONE;
			d->current = target;
			d->phase = 2;
			d->edge_anim = true;
		} else if (d->current != DOCK_NONE && target == DOCK_NONE) {
			/* Edge slide-out to bottom */
			d->outgoing = d->current;
			d->phase = 1;
			d->edge_anim = true;
		} else {
			/* Content swap: strictly sequential exit then enter */
			d->outgoing = d->current;
			d->phase = 1;
			d->edge_anim = false;
		}
		return;
	}

	if (d->phase == 1) {
		/* Rapid retarget mid-Phase 1: just update pending target. */
		d->pending = target;
		if (target == DOCK_NONE) {
			d->edge_anim = true;
		}
		return;
	}

	/* Phase 2 (enter): ignore if already entering target, else restart exit cleanly. */
	if (target == d->current)
		return;

	d->outgoing = d->current;
	d->pending = target;
	d->phase = 1;
	d->start_us = now_us;
	d->edge_anim = (target == DOCK_NONE);
	d->active = true;
}

bool bottom_dock_step(struct bottom_dock_anim *d, uint64_t now_us) {
	if (!d || !d->active)
		return false;

	double elapsed = elapsed_ms_since(d->start_us, now_us);

	if (d->phase == 1) {
		double dur = d->edge_anim ? WP81_DOCK_EDGE_OUT_MS : WP81_DOCK_EXIT_MS;
		if (elapsed >= dur) {
			d->outgoing = DOCK_NONE;
			if (d->pending == DOCK_NONE) {
				d->current = DOCK_NONE;
				d->phase = 0;
				d->active = false;
				d->edge_anim = false;
				return false;
			}
			/* Start Phase 2 strictly after Phase 1 clears (zero overlap). */
			d->current = d->pending;
			d->phase = 2;
			d->start_us = now_us;
			/* If we were hiding and retargeted mid-exit, slide the new shell back in. */
			if (d->edge_anim)
				d->edge_anim = true;
		}
		return true;
	}

	if (d->phase == 2) {
		double dur = d->edge_anim ? WP81_DOCK_EDGE_IN_MS : WP81_DOCK_ENTER_MS;
		if (elapsed >= dur) {
			d->phase = 0;
			d->active = false;
			d->edge_anim = false;
			d->outgoing = DOCK_NONE;
			d->pending = d->current;
			return false;
		}
		return true;
	}

	d->active = false;
	return false;
}

bool bottom_dock_active(const struct bottom_dock_anim *d) {
	return d && d->active;
}

enum bottom_dock_kind bottom_dock_visible_kind(const struct bottom_dock_anim *d) {
	if (!d)
		return DOCK_NONE;
	if (d->active && d->phase == 1)
		return d->outgoing;
	return d->current;
}

bool bottom_dock_touch_locked(const struct bottom_dock_anim *d) {
	return d && d->active && d->phase == 1;
}

void bottom_dock_shell_eval(const struct bottom_dock_anim *d, double bar_h, uint64_t now_us,
	double *shell_dy_out, float *shell_alpha_out) {
	double dy = 0.0;
	float alpha = 1.0f;

	if (d && d->active && d->edge_anim) {
		double elapsed = elapsed_ms_since(d->start_us, now_us);
		if (d->phase == 1) {
			double t = clamp_d(elapsed / WP81_DOCK_EDGE_OUT_MS, 0.0, 1.0);
			double e = wp81_quartic_in(t);
			dy = bar_h * e;
			alpha = (float)(1.0 - e);
		} else if (d->phase == 2) {
			double t = clamp_d(elapsed / WP81_DOCK_EDGE_IN_MS, 0.0, 1.0);
			double e = wp81_quintic_out(t);
			dy = bar_h * (1.0 - e);
			alpha = (float)e;
		}
	} else if (d && !d->active && d->current == DOCK_NONE) {
		dy = bar_h;
		alpha = 0.0f;
	}

	if (shell_dy_out)
		*shell_dy_out = dy;
	if (shell_alpha_out)
		*shell_alpha_out = alpha;
}

void bottom_dock_item_eval(const struct bottom_dock_anim *d, int item_idx, int item_count,
	double bar_h, uint64_t now_us, double *dy_out, float *alpha_out) {
	double dy = 0.0;
	float alpha = 1.0f;

	if (d && d->active && !d->edge_anim) {
		if (item_count < 1) item_count = 1;
		if (item_idx < 0) item_idx = 0;
		else if (item_idx >= item_count) item_idx = item_count - 1;

		double elapsed = elapsed_ms_since(d->start_us, now_us);

		if (d->phase == 1) {
			int rev = (item_count - 1) - item_idx;
			double delay = (double)rev * WP81_DOCK_EXIT_STAGGER_MS;
			double max_delay = (double)(item_count - 1) * WP81_DOCK_EXIT_STAGGER_MS;
			double item_dur = fmax(20.0, WP81_DOCK_EXIT_MS - max_delay);
			double local = elapsed - delay;
			double t = clamp_d(local / item_dur, 0.0, 1.0);
			double e = wp81_quartic_in(t);
			dy = bar_h * e;
			/* Alpha 1 -> 0 over last 40% of item window */
			double au = clamp_d((t - 0.60) / 0.40, 0.0, 1.0);
			alpha = (float)(1.0 - au);
		} else if (d->phase == 2) {
			double delay = (double)item_idx * WP81_DOCK_ENTER_STAGGER_MS;
			double max_delay = (double)(item_count - 1) * WP81_DOCK_ENTER_STAGGER_MS;
			double item_dur = fmax(20.0, WP81_DOCK_ENTER_MS - max_delay);
			double local = elapsed - delay;
			double t = clamp_d(local / item_dur, 0.0, 1.0);
			double e = wp81_quintic_out(t);
			dy = bar_h * (1.0 - e);
			/* Alpha 0 -> 1 over first 35% of item window */
			double au = clamp_d(t / 0.35, 0.0, 1.0);
			alpha = (float)au;
		}
	}

	if (dy_out)
		*dy_out = dy;
	if (alpha_out)
		*alpha_out = alpha;
}
