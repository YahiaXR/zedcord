#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "ztdiscord.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define EMBED_BAR_W 3.0
#define EMBED_PAD_L 10.0
#define EMBED_PAD_R 8.0
#define EMBED_PAD_T 8.0
#define EMBED_PAD_B 8.0
#define EMBED_CARD_GAP 4.0
#define EMBED_GRID_GAP 3.0
#define EMBED_MEDIA_MAX_H 260.0
#define EMBED_GRID_MAX_H 200.0
#define EMBED_THUMB_SZ 56.0
#define EMBED_FIELD_COL_GAP 8.0
#define EMBED_FIELD_ROW_GAP 6.0
#define EMBED_INLINE_MIN_INNER_W 210.0
#define EMBED_CARD_RADIUS 3.0
#define EMBED_MEDIA_RADIUS 4.0
#define EMBED_SIDE_PAD_SUM (EMBED_BAR_W + EMBED_PAD_L + EMBED_PAD_R)

bool ui_embed_is_gifv(const struct ztd_embed *e) {
	return e && strcmp(e->type, "gifv") == 0;
}

bool ui_embed_is_video(const struct ztd_embed *e) {
	return e && (strcmp(e->type, "video") == 0 || (e->video_url[0] != '\0' && !ui_embed_is_gifv(e)));
}

bool ui_embed_is_image(const struct ztd_embed *e) {
	return e && (strcmp(e->type, "image") == 0 ||
		(e->img_url[0] != '\0' && !ui_embed_is_gifv(e) && !ui_embed_is_video(e)));
}

static bool embed_has_strict_text(const struct ztd_embed *e) {
	return e->author_name[0] || e->title[0] ||
		e->description[0] || e->n_fields > 0 || e->footer_text[0];
}

static bool embed_has_text_content(const struct ztd_embed *e) {
	return e->provider_name[0] || embed_has_strict_text(e) || e->timestamp[0];
}

static bool embed_is_frameless_media(const struct ztd_embed *e) {
	if (!e) return false;
	if (ui_embed_is_gifv(e)) return true;
	if (ui_embed_is_image(e) && !embed_has_strict_text(e)) return true;
	return false;
}

static bool embed_is_standalone_media(const struct ztd_embed *e) {
	return e->is_frameless_media ||
		((ui_embed_is_gifv(e) || ui_embed_is_image(e)) && !embed_has_text_content(e));
}

static bool embed_wants_side_thumb(const struct ztd_embed *e) {
	return !ui_embed_is_gifv(e) && !ui_embed_is_video(e) && !ui_embed_is_image(e) &&
		e->thumb_url[0] != '\0' && e->img_url[0] == '\0';
}

static bool embed_has_full_media(const struct ztd_embed *e) {
	return (ui_embed_is_gifv(e) || ui_embed_is_image(e) || ui_embed_is_video(e)) &&
		(e->img_url[0] != '\0' || e->video_url[0] != '\0' || e->thumb_url[0] != '\0');
}

static int embed_image_group_len(const struct ztd_embed *embeds, int count, int start) {
	const struct ztd_embed *first = &embeds[start];
	if (!ui_embed_is_image(first) || first->url[0] == '\0') return 1;
	int g = 1;
	while (start + g < count && g < 4) {
		const struct ztd_embed *cur = &embeds[start + g];
		if (!ui_embed_is_image(cur) || embed_has_text_content(cur)) break;
		if (strcmp(cur->url, first->url) != 0) break;
		g++;
	}
	return g;
}

static void parse_media_obj(const struct jscan_val *obj, char *url_out, size_t url_cap, int *w_out, int *h_out) {
	const char *p = obj->ptr, *end = obj->ptr + obj->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	bool has_proxy = false;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "proxy_url") && v.type == 's') {
			size_t n = jscan_str_unescape(&v, url_out, url_cap);
			if (n > 0) has_proxy = true;
		} else if (jscan_key_eq(k, kl, "url") && v.type == 's' && !has_proxy) {
			jscan_str_unescape(&v, url_out, url_cap);
		} else if (jscan_key_eq(k, kl, "width") && w_out) {
			*w_out = (int)jscan_i64(&v, 0);
		} else if (jscan_key_eq(k, kl, "height") && h_out) {
			*h_out = (int)jscan_i64(&v, 0);
		}
	}
}

static void parse_author_obj(const struct jscan_val *obj, struct ztd_embed *e) {
	const char *p = obj->ptr, *end = obj->ptr + obj->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	bool has_proxy_icon = false;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "name") && v.type == 's') {
			jscan_str_unescape(&v, e->author_name, sizeof(e->author_name));
		} else if (jscan_key_eq(k, kl, "url") && v.type == 's') {
			jscan_str_unescape(&v, e->author_url, sizeof(e->author_url));
		} else if (jscan_key_eq(k, kl, "proxy_icon_url") && v.type == 's') {
			size_t n = jscan_str_unescape(&v, e->author_icon, sizeof(e->author_icon));
			if (n > 0) has_proxy_icon = true;
		} else if (jscan_key_eq(k, kl, "icon_url") && v.type == 's' && !has_proxy_icon) {
			jscan_str_unescape(&v, e->author_icon, sizeof(e->author_icon));
		}
	}
}

static void parse_footer_obj(const struct jscan_val *obj, struct ztd_embed *e) {
	const char *p = obj->ptr, *end = obj->ptr + obj->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	bool has_proxy_icon = false;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "text") && v.type == 's') {
			jscan_str_unescape(&v, e->footer_text, sizeof(e->footer_text));
		} else if (jscan_key_eq(k, kl, "proxy_icon_url") && v.type == 's') {
			size_t n = jscan_str_unescape(&v, e->footer_icon, sizeof(e->footer_icon));
			if (n > 0) has_proxy_icon = true;
		} else if (jscan_key_eq(k, kl, "icon_url") && v.type == 's' && !has_proxy_icon) {
			jscan_str_unescape(&v, e->footer_icon, sizeof(e->footer_icon));
		}
	}
}

static void parse_provider_obj(const struct jscan_val *obj, struct ztd_embed *e) {
	const char *p = obj->ptr, *end = obj->ptr + obj->len, *k = NULL;
	size_t kl = 0;
	struct jscan_val v;
	while (jscan_obj_next(&p, end, &k, &kl, &v)) {
		if (jscan_key_eq(k, kl, "name") && v.type == 's') {
			jscan_str_unescape(&v, e->provider_name, sizeof(e->provider_name));
		}
	}
}

static void parse_fields_arr(const struct jscan_val *arr, struct ztd_embed *e) {
	const char *cp = arr->ptr, *cend = arr->ptr + arr->len;
	struct jscan_val elem;
	int count = 0;
	while (count < ZTD_EMBED_MAX_FIELDS && jscan_arr_next(&cp, cend, &elem)) {
		if (elem.type == 'o') count++;
	}
	if (count <= 0) return;
	struct ztd_embed_field *fields = calloc((size_t)count, sizeof(*fields));
	if (!fields) return;

	const char *p = arr->ptr, *end = arr->ptr + arr->len;
	int nf = 0;
	while (nf < count && jscan_arr_next(&p, end, &elem)) {
		if (elem.type != 'o') continue;
		struct ztd_embed_field *f = &fields[nf++];
		const char *op = elem.ptr, *oend = elem.ptr + elem.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "name") && v.type == 's') {
				jscan_str_unescape(&v, f->name, sizeof(f->name));
			} else if (jscan_key_eq(k, kl, "value") && v.type == 's') {
				jscan_str_unescape(&v, f->value, sizeof(f->value));
			} else if (jscan_key_eq(k, kl, "inline") && v.type == 'b') {
				f->is_inline = jscan_bool(&v, false);
			}
		}
	}
	if (nf > 0) {
		e->fields = fields;
		e->n_fields = nf;
	} else {
		free(fields);
	}
}

int ui_embed_parse_json(const char *json, struct ztd_embed **out_embeds) {
	if (!out_embeds) return 0;
	*out_embeds = NULL;
	if (!json || !json[0]) return 0;

	const char *p = json, *end = json + strlen(json);
	p = jscan_ws(p, end);
	if (p >= end || *p != '[') return 0;

	const char *cp = p;
	struct jscan_val elem;
	int cap = 0;
	while (cap < ZTD_MSG_MAX_EMBEDS && jscan_arr_next(&cp, end, &elem)) {
		if (elem.type == 'o') cap++;
	}
	if (cap <= 0) return 0;

	struct ztd_embed *arr = calloc((size_t)cap, sizeof(*arr));
	if (!arr) return 0;

	int n = 0;
	while (n < cap && jscan_arr_next(&p, end, &elem)) {
		if (elem.type != 'o') continue;
		struct ztd_embed *e = &arr[n++];
		const char *op = elem.ptr, *oend = elem.ptr + elem.len, *k = NULL;
		size_t kl = 0;
		struct jscan_val v;
		while (jscan_obj_next(&op, oend, &k, &kl, &v)) {
			if (jscan_key_eq(k, kl, "type") && v.type == 's') {
				jscan_str_unescape(&v, e->type, sizeof(e->type));
			} else if (jscan_key_eq(k, kl, "color") && v.type == 'd') {
				e->color = (uint32_t)(jscan_i64(&v, 0) & 0xFFFFFF);
				e->has_color = true;
			} else if (jscan_key_eq(k, kl, "provider") && v.type == 'o') {
				parse_provider_obj(&v, e);
			} else if (jscan_key_eq(k, kl, "author") && v.type == 'o') {
				parse_author_obj(&v, e);
			} else if (jscan_key_eq(k, kl, "title") && v.type == 's') {
				jscan_str_unescape(&v, e->title, sizeof(e->title));
			} else if (jscan_key_eq(k, kl, "url") && v.type == 's') {
				jscan_str_unescape(&v, e->url, sizeof(e->url));
			} else if (jscan_key_eq(k, kl, "description") && v.type == 's') {
				jscan_str_unescape(&v, e->description, sizeof(e->description));
			} else if (jscan_key_eq(k, kl, "thumbnail") && v.type == 'o') {
				parse_media_obj(&v, e->thumb_url, sizeof(e->thumb_url), &e->thumb_w, &e->thumb_h);
			} else if (jscan_key_eq(k, kl, "image") && v.type == 'o') {
				parse_media_obj(&v, e->img_url, sizeof(e->img_url), &e->img_w, &e->img_h);
			} else if (jscan_key_eq(k, kl, "video") && v.type == 'o') {
				parse_media_obj(&v, e->video_url, sizeof(e->video_url), &e->video_w, &e->video_h);
			} else if (jscan_key_eq(k, kl, "footer") && v.type == 'o') {
				parse_footer_obj(&v, e);
			} else if (jscan_key_eq(k, kl, "timestamp") && v.type == 's') {
				jscan_str_unescape(&v, e->timestamp, sizeof(e->timestamp));
			} else if (jscan_key_eq(k, kl, "fields") && v.type == 'a') {
				parse_fields_arr(&v, e);
			}
		}
		e->is_frameless_media = embed_is_frameless_media(e);
	}

	if (n == 0) {
		free(arr);
		return 0;
	}
	*out_embeds = arr;
	return n;
}

static void embed_free_layout(struct ztd_embed *e) {
	if (e->desc_spans) {
		text_spans_free(e->desc_spans);
		e->desc_spans = NULL;
	}
	if (e->title_run) {
		gpu_text_run_free(e->title_run);
		e->title_run = NULL;
	}
	if (e->desc_run) {
		gpu_text_run_free(e->desc_run);
		e->desc_run = NULL;
	}
	if (e->fields) {
		for (int j = 0; j < e->n_fields; j++) {
			if (e->fields[j].name_run) {
				gpu_text_run_free(e->fields[j].name_run);
				e->fields[j].name_run = NULL;
			}
			if (e->fields[j].val_run) {
				gpu_text_run_free(e->fields[j].val_run);
				e->fields[j].val_run = NULL;
			}
		}
	}
}

void ui_embed_free_array(struct ztd_embed *embeds, int count) {
	if (!embeds) return;
	for (int i = 0; i < count; i++) {
		embed_free_layout(&embeds[i]);
		free(embeds[i].fields);
		embeds[i].fields = NULL;
		embeds[i].n_fields = 0;
	}
	free(embeds);
}

static bool url_eq_strip_slash(const char *a, size_t alen, const char *b) {
	if (!b || !b[0]) return false;
	size_t blen = strlen(b);
	while (alen > 0 && a[alen - 1] == '/') alen--;
	while (blen > 0 && b[blen - 1] == '/') blen--;
	return alen > 0 && alen == blen && memcmp(a, b, alen) == 0;
}

bool ui_embed_should_hide_content(const char *content, const struct ztd_embed *embeds, int count) {
	if (!content || !embeds || count <= 0) return false;
	const char *s = content;
	while (*s && isspace((unsigned char)*s)) s++;
	const char *e = s + strlen(s);
	while (e > s && isspace((unsigned char)e[-1])) e--;
	size_t len = (size_t)(e - s);
	if (len == 0) return false;
	for (size_t i = 0; i < len; i++) {
		if (isspace((unsigned char)s[i])) return false;
	}
	for (int i = 0; i < count; i++) {
		const struct ztd_embed *em = &embeds[i];
		if (!ui_embed_is_gifv(em) && !ui_embed_is_image(em)) continue;
		if (url_eq_strip_slash(s, len, em->url) ||
		    url_eq_strip_slash(s, len, em->img_url) ||
		    url_eq_strip_slash(s, len, em->video_url)) {
			return true;
		}
	}
	return false;
}

static void fit_aspect(int src_w, int src_h, double max_w, double max_h, double *out_w, double *out_h) {
	double ar = (src_w > 0 && src_h > 0) ? ((double)src_w / (double)src_h) : (16.0 / 9.0);
	if (ar < 0.25) ar = 0.25;
	if (ar > 4.0) ar = 4.0;
	double w = max_w;
	double h = w / ar;
	if (h > max_h) {
		h = max_h;
		w = h * ar;
	}
	if (w < 40.0 && max_w >= 40.0) w = 40.0;
	if (h < 32.0 && max_h >= 32.0) h = 32.0;
	*out_w = w;
	*out_h = h;
}

static void embed_media_dims(const struct ztd_embed *e, int *w_out, int *h_out) {
	int w = 0, h = 0;
	if (e->decoded_w > 0 && e->decoded_h > 0) {
		*w_out = e->decoded_w;
		*h_out = e->decoded_h;
		return;
	}
	if (ui_embed_is_gifv(e) || ui_embed_is_video(e)) {
		if (e->video_w > 0 && e->video_h > 0) { w = e->video_w; h = e->video_h; }
		else if (e->img_w > 0 && e->img_h > 0) { w = e->img_w; h = e->img_h; }
		else if (e->thumb_w > 0 && e->thumb_h > 0) { w = e->thumb_w; h = e->thumb_h; }
	} else {
		if (e->img_w > 0 && e->img_h > 0) { w = e->img_w; h = e->img_h; }
		else if (e->thumb_w > 0 && e->thumb_h > 0) { w = e->thumb_w; h = e->thumb_h; }
		else if (e->video_w > 0 && e->video_h > 0) { w = e->video_w; h = e->video_h; }
	}
	*w_out = w;
	*h_out = h;
}

static double layout_image_grid(struct ztd_embed *embeds, int start, int g, double base_x, double base_y, double avail_w) {
	double gap = EMBED_GRID_GAP;
	double half_w = (avail_w - gap) * 0.5;
	if (half_w < 24.0) half_w = 24.0;
	double grid_h;
	if (g == 2) {
		int sw = 0, sh = 0;
		embed_media_dims(&embeds[start], &sw, &sh);
		double tw = 0.0, th = 0.0;
		fit_aspect(sw, sh, half_w, 180.0, &tw, &th);
		grid_h = th < 90.0 ? 90.0 : th;
		embeds[start].media_x_off = base_x;
		embeds[start].media_y_off = base_y;
		embeds[start].media_w = half_w;
		embeds[start].media_h = grid_h;
		embeds[start + 1].media_x_off = base_x + half_w + gap;
		embeds[start + 1].media_y_off = base_y;
		embeds[start + 1].media_w = half_w;
		embeds[start + 1].media_h = grid_h;
	} else if (g == 3) {
		grid_h = fmin(EMBED_GRID_MAX_H, avail_w * 0.68);
		if (grid_h < 110.0) grid_h = 110.0;
		double half_h = (grid_h - gap) * 0.5;
		embeds[start].media_x_off = base_x;
		embeds[start].media_y_off = base_y;
		embeds[start].media_w = half_w;
		embeds[start].media_h = grid_h;
		embeds[start + 1].media_x_off = base_x + half_w + gap;
		embeds[start + 1].media_y_off = base_y;
		embeds[start + 1].media_w = half_w;
		embeds[start + 1].media_h = half_h;
		embeds[start + 2].media_x_off = base_x + half_w + gap;
		embeds[start + 2].media_y_off = base_y + half_h + gap;
		embeds[start + 2].media_w = half_w;
		embeds[start + 2].media_h = half_h;
	} else {
		grid_h = fmin(EMBED_GRID_MAX_H, avail_w * 0.72);
		if (grid_h < 120.0) grid_h = 120.0;
		double half_h = (grid_h - gap) * 0.5;
		for (int k = 0; k < 4; k++) {
			int col = k & 1;
			int row = k >> 1;
			embeds[start + k].media_x_off = base_x + (double)col * (half_w + gap);
			embeds[start + k].media_y_off = base_y + (double)row * (half_h + gap);
			embeds[start + k].media_w = half_w;
			embeds[start + k].media_h = half_h;
		}
	}
	return grid_h;
}

double ui_embed_layout_all(struct ztd_embed *embeds, int count, double max_w, int scale,
	const struct text_span_resolver *res) {
	if (!embeds || count <= 0) return 0.0;
	if (max_w < 80.0) max_w = 80.0;
	if (scale <= 0) scale = 1;

	for (int i = 0; i < count; i++) {
		embed_free_layout(&embeds[i]);
		embeds[i].card_w = 0.0;
		embeds[i].card_h = 0.0;
		embeds[i].media_w = 0.0;
		embeds[i].media_h = 0.0;
		embeds[i].media_x_off = 0.0;
		embeds[i].media_y_off = 0.0;
		embeds[i].thumb_draw_w = 0.0;
		embeds[i].thumb_draw_h = 0.0;
		embeds[i].title_y_off = 0.0;
		embeds[i].desc_y_off = 0.0;
		embeds[i].fields_y_off = 0.0;
		embeds[i].footer_y_off = 0.0;
		embeds[i].layout_max_w = max_w;
	}

	double inner_w = max_w - EMBED_SIDE_PAD_SUM;
	if (inner_w < 40.0) inner_w = 40.0;
	double total_h = 0.0;

	for (int i = 0; i < count; ) {
		struct ztd_embed *e = &embeds[i];
		int g = embed_image_group_len(embeds, count, i);
		bool has_next = (i + g < count);

		if (g >= 2 && !embed_has_text_content(e)) {
			double gh = layout_image_grid(embeds, i, g, 0.0, 0.0, max_w);
			e->card_w = max_w;
			e->card_h = gh;
			total_h += gh + (has_next ? EMBED_CARD_GAP : 0.0);
			i += g;
			continue;
		}

		if (g == 1 && embed_is_standalone_media(e)) {
			e->is_frameless_media = embed_is_frameless_media(e);
			int sw = 0, sh = 0;
			embed_media_dims(e, &sw, &sh);
			double mw = 0.0, mh = 0.0;
			if (e->is_frameless_media) {
				double ar = (sw > 0 && sh > 0) ? ((double)sw / (double)sh) : (16.0 / 9.0);
				if (ar < 0.25) ar = 0.25;
				if (ar > 4.0) ar = 4.0;
				mw = max_w;
				mh = mw / ar;
				if (mh > EMBED_MEDIA_MAX_H * 1.25) {
					mh = EMBED_MEDIA_MAX_H * 1.25;
				}
				if (mh < 36.0) mh = 36.0;
			} else {
				fit_aspect(sw, sh, max_w, EMBED_MEDIA_MAX_H, &mw, &mh);
			}
			e->media_x_off = 0.0;
			e->media_y_off = 0.0;
			e->media_w = mw;
			e->media_h = mh;
			e->card_w = mw;
			e->card_h = mh;
			total_h += mh + (has_next ? EMBED_CARD_GAP : 0.0);
			i += 1;
			continue;
		}

		bool side_thumb = embed_wants_side_thumb(e);
		if (side_thumb) {
			double tw = 0.0, th = 0.0;
			fit_aspect(e->thumb_w, e->thumb_h, EMBED_THUMB_SZ, EMBED_THUMB_SZ, &tw, &th);
			e->thumb_draw_w = tw;
			e->thumb_draw_h = th;
		}
		double text_w = side_thumb ? (inner_w - EMBED_THUMB_SZ - 8.0) : inner_w;
		if (text_w < 40.0) text_w = 40.0;

		double cur_y = EMBED_PAD_T;
		if (e->provider_name[0]) {
			cur_y += 15.0;
		}
		if (e->author_name[0]) {
			cur_y += (e->author_icon[0] ? 18.0 : 15.0) + 3.0;
		}
		e->title_y_off = cur_y;
		if (e->title[0]) {
			e->title_run = gpu_text_shape_wrapped(e->title, ZTD_FONT_SEMIBOLD, 13.5, text_w, scale);
			cur_y += (e->title_run ? (double)e->title_run->height_pt : 16.0) + 4.0;
		}
		e->desc_y_off = cur_y;
		if (e->description[0]) {
			e->desc_spans = text_spans_tokenize(e->description, res);
			const char *dtxt = (e->desc_spans && e->desc_spans->display_text) ?
				e->desc_spans->display_text : e->description;
			e->desc_run = gpu_text_shape_wrapped(dtxt, ZTD_FONT_REGULAR, 12.5, text_w, scale);
			if (e->desc_spans && e->desc_run) {
				gpu_text_compute_span_rects(e->desc_run, e->desc_spans, dtxt, text_w, ZTD_FONT_REGULAR, 12.5);
			}
			cur_y += (e->desc_run ? (double)e->desc_run->height_pt : 15.0) + 5.0;
		}
		if (side_thumb) {
			double thumb_bot = EMBED_PAD_T + e->thumb_draw_h + 4.0;
			if (cur_y < thumb_bot) cur_y = thumb_bot;
		}

		e->fields_y_off = cur_y;
		if (e->fields && e->n_fields > 0) {
			int fi = 0;
			while (fi < e->n_fields) {
				int ncols = 1;
				if (inner_w >= EMBED_INLINE_MIN_INNER_W && e->fields[fi].is_inline) {
					while (ncols < 3 && fi + ncols < e->n_fields && e->fields[fi + ncols].is_inline) {
						ncols++;
					}
				}
				double col_w = (ncols == 1) ? inner_w :
					(inner_w - EMBED_FIELD_COL_GAP * (double)(ncols - 1)) / (double)ncols;
				if (col_w < 36.0) col_w = 36.0;
				double row_h = 0.0;
				for (int c = 0; c < ncols; c++) {
					struct ztd_embed_field *f = &e->fields[fi + c];
					double fh = 0.0;
					if (f->name[0]) {
						f->name_run = gpu_text_shape_wrapped(f->name, ZTD_FONT_SEMIBOLD, 11.5, col_w, scale);
						fh += (f->name_run ? (double)f->name_run->height_pt : 14.0) + 2.0;
					}
					if (f->value[0]) {
						f->val_run = gpu_text_shape_wrapped(f->value, ZTD_FONT_REGULAR, 12.0, col_w, scale);
						fh += (f->val_run ? (double)f->val_run->height_pt : 15.0);
					}
					f->col_x = (double)c * (col_w + EMBED_FIELD_COL_GAP);
					f->col_y = cur_y - e->fields_y_off;
					f->col_w = col_w;
					f->col_h = fh;
					if (fh > row_h) row_h = fh;
				}
				cur_y += row_h + EMBED_FIELD_ROW_GAP;
				fi += ncols;
			}
		}

		if (g >= 2) {
			double gh = layout_image_grid(embeds, i, g, EMBED_BAR_W + EMBED_PAD_L, cur_y, inner_w);
			cur_y += gh + 6.0;
		} else if (embed_has_full_media(e)) {
			int sw = 0, sh = 0;
			embed_media_dims(e, &sw, &sh);
			double mw = 0.0, mh = 0.0;
			fit_aspect(sw, sh, inner_w, EMBED_MEDIA_MAX_H, &mw, &mh);
			e->media_x_off = floor(EMBED_BAR_W + EMBED_PAD_L + (inner_w - mw) * 0.5);
			e->media_y_off = cur_y;
			e->media_w = mw;
			e->media_h = mh;
			cur_y += mh + 6.0;
		}

		e->footer_y_off = cur_y;
		if (e->footer_text[0] || e->timestamp[0]) {
			cur_y += (e->footer_icon[0] ? 16.0 : 14.0) + 2.0;
		}

		cur_y += EMBED_PAD_B - 2.0;
		if (cur_y < 24.0) cur_y = 24.0;
		e->card_w = max_w;
		e->card_h = cur_y;
		total_h += cur_y + (has_next ? EMBED_CARD_GAP : 0.0);
		i += g;
	}

	return total_h;
}

static void format_embed_ts(const char *iso, char *out, size_t n) {
	if (!out || n == 0) return;
	out[0] = '\0';
	if (!iso || !iso[0]) return;
	int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
	if (sscanf(iso, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &hh, &mm, &ss) >= 5 && y >= 1970) {
		struct tm tm_utc;
		memset(&tm_utc, 0, sizeof(tm_utc));
		tm_utc.tm_year = y - 1900;
		tm_utc.tm_mon = mo - 1;
		tm_utc.tm_mday = d;
		tm_utc.tm_hour = hh;
		tm_utc.tm_min = mm;
		tm_utc.tm_sec = ss;
		time_t t = timegm(&tm_utc);
		if (t != (time_t)-1) {
			struct tm tm_loc;
			localtime_r(&t, &tm_loc);
			snprintf(out, n, "%04d-%02d-%02d %02d:%02d",
				tm_loc.tm_year + 1900, tm_loc.tm_mon + 1, tm_loc.tm_mday,
				tm_loc.tm_hour, tm_loc.tm_min);
			return;
		}
		snprintf(out, n, "%04d-%02d-%02d %02d:%02d", y, mo, d, hh, mm);
		return;
	}
	snprintf(out, n, "%.*s", (int)(n - 1), iso);
}

static void cover_crop_uv(int src_w, int src_h, double dst_w, double dst_h, float uv[4]) {
	if (src_w <= 0 || src_h <= 0 || dst_w <= 0.0 || dst_h <= 0.0) return;
	double sar = (double)src_w / (double)src_h;
	double dar = dst_w / dst_h;
	float u0 = uv[0], v0 = uv[1], u1 = uv[2], v1 = uv[3];
	float du = u1 - u0;
	float dv = v1 - v0;
	if (sar > dar) {
		float keep = (float)(dar / sar);
		float pad = (1.0f - keep) * 0.5f * du;
		uv[0] = u0 + pad;
		uv[2] = u1 - pad;
	} else if (sar < dar) {
		float keep = (float)(sar / dar);
		float pad = (1.0f - keep) * 0.5f * dv;
		uv[1] = v0 + pad;
		uv[3] = v1 - pad;
	}
}

static void embed_check_reconcile(const struct ztd_embed *e, int dec_w, int dec_h) {
	if (!e || dec_w <= 0 || dec_h <= 0) return;
	if (e->decoded_w == dec_w && e->decoded_h == dec_h) return;
	int lay_w = 0, lay_h = 0;
	if (ui_embed_is_gifv(e) || ui_embed_is_video(e)) {
		if (e->video_w > 0 && e->video_h > 0) { lay_w = e->video_w; lay_h = e->video_h; }
		else if (e->img_w > 0 && e->img_h > 0) { lay_w = e->img_w; lay_h = e->img_h; }
	} else {
		if (e->img_w > 0 && e->img_h > 0) { lay_w = e->img_w; lay_h = e->img_h; }
		else if (e->video_w > 0 && e->video_h > 0) { lay_w = e->video_w; lay_h = e->video_h; }
	}
	bool diff = false;
	if (lay_w <= 0 || lay_h <= 0) {
		diff = true;
	} else {
		double dar = (double)dec_w / (double)dec_h;
		double lar = (double)lay_w / (double)lay_h;
		if (fabs(dar - lar) / lar > 0.05) diff = true;
	}
	struct ztd_embed *mut = (struct ztd_embed *)e;
	mut->decoded_w = dec_w;
	mut->decoded_h = dec_h;
	if (diff && g_app.active_channel_id[0]) {
		async_snap_request_media_reconcile(g_app.active_channel_id);
	}
}

static void draw_embed_icon(const char *url, double ix, double iy, double sz) {
	if (!url || !url[0]) return;
	struct media_handle h = media_handle_image(url, 64);
	if (h.tex_id) {
		gpu_batch_avatar_quad(h.tex_id, 0.0, 0.0, 1.0, 1.0, ix, iy, sz, false, 1.0f);
	}
}

static void draw_play_button(double cx, double cy, double mw) {
	double br = mw < 120.0 ? 18.0 : 24.0;
	gpu_batch_sdf_circle(cx, cy, br, 0.0, 0x000000u, 0.62f);
	gpu_batch_sdf_circle(cx, cy, br, 2.0, 0xFFFFFFu, 0.95f);
	wp81_icon_draw(ICON_PLAY, cx, cy, br * 1.05, wp81_rgba(0xFFFFFFu, 0.96f));
}

static void draw_embed_media_box(const struct ztd_embed *e, double mx, double my, double mw, double mh,
	bool standalone, uint64_t now_ms, bool *has_anim_out) {
	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t ph_bg = light ? 0xDCDFE6u : 0x121212u;
	uint32_t ph_fg = light ? 0x666666u : 0x8E8E8Eu;
	double rad = e->is_frameless_media ? 0.0 : EMBED_MEDIA_RADIUS;
	gpu_batch_sdf_rect(mx, my, mw, mh, rad, 0.0, ph_bg, 1.0f);

	bool drawn = false;
	if (ui_embed_is_gifv(e)) {
		const char *poster = e->thumb_url[0] ? e->thumb_url : e->img_url;
		MediaHandle ph = media_request_poster(poster, e->video_url, MEDIA_KIND_GIFV, 360, 0);
		bool promoted = media_promote_animated(e->video_url, MEDIA_KIND_GIFV, 360);
		MediaHandle ah = { 0 };
		MediaHandle use = ph;
		bool using_anim = false;
		if (media_get_animated_handle(e->video_url, &ah) && ah.tex_id) {
			use = ah;
			using_anim = true;
		}
		if (use.tex_id) {
			float uv[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
			cover_crop_uv(use.tex_w, use.tex_h, mw, mh, uv);
			gpu_batch_quad_rounded(use.tex_id, uv[0], uv[1], uv[2], uv[3],
				mx, my, mw, mh, rad, 1.0f);
			embed_check_reconcile(e, use.tex_w, use.tex_h);
			drawn = true;
			if ((using_anim || promoted) && has_anim_out) {
				*has_anim_out = true;
			} else if (mw >= 48.0 && mh >= 28.0 && !e->is_frameless_media) {
				gpu_batch_sdf_rect(mx + 6.0, my + mh - 20.0, 28.0, 15.0, 2.5, 0.0, 0x000000u, 0.65f);
				gpu_text_draw_str("GIF", ZTD_FONT_SEMIBOLD, 9.5, mx + 11.0, my + mh - 18.0, 22.0, false, 0xFFFFFFu, 0.95f);
			}
		} else if (promoted && has_anim_out) {
			*has_anim_out = true;
		}
		if (!drawn) {
			gpu_text_draw_str_centred("GIF", ZTD_FONT_SEMIBOLD, 12.0, mx + mw * 0.5, my + mh * 0.5 - 7.0, ph_fg, 0.85f);
		}
	} else if (ui_embed_is_video(e)) {
		const char *poster = e->thumb_url[0] ? e->thumb_url : e->img_url;
		if (poster[0]) {
			struct media_handle h = media_handle_image(poster, 480);
			if (h.tex_id) {
				float uv[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
				cover_crop_uv(h.tex_w, h.tex_h, mw, mh, uv);
				gpu_batch_quad_rounded(h.tex_id, uv[0], uv[1], uv[2], uv[3],
					mx, my, mw, mh, rad, 1.0f);
				embed_check_reconcile(e, h.tex_w, h.tex_h);
			}
		}
		draw_play_button(mx + mw * 0.5, my + mh * 0.5, mw);
	} else {
		const char *src = e->img_url[0] ? e->img_url : e->thumb_url;
		if (src[0]) {
			struct media_handle h = media_handle_image(src, 480);
			if (h.tex_id) {
				float uv[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
				cover_crop_uv(h.tex_w, h.tex_h, mw, mh, uv);
				gpu_batch_quad_rounded(h.tex_id, uv[0], uv[1], uv[2], uv[3],
					mx, my, mw, mh, rad, 1.0f);
				embed_check_reconcile(e, h.tex_w, h.tex_h);
				drawn = true;
			}
		}
		if (!drawn && mh >= 30.0) {
			gpu_batch_sdf_rect(mx + mw * 0.5 - 10.0, my + mh * 0.5 - 8.0, 20.0, 16.0, 2.0, 1.5, ph_fg, 0.5f);
		}
	}

	if (standalone && !e->is_frameless_media) {
		uint32_t border = light ? 0x000000u : 0xFFFFFFu;
		gpu_batch_sdf_rect(mx, my, mw, mh, rad, 1.0, border, 0.12f);
	}
}

void ui_embed_render_all(const struct ztd_embed *embeds, int count, double x, double y, double max_w,
	bool outgoing_bubble, uint64_t now_ms, bool *has_anim_out) {
	if (has_anim_out) *has_anim_out = false;
	if (!embeds || count <= 0) return;

	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t accent = zmc.accent & 0xFFFFFFu;
	uint32_t card_bg = outgoing_bubble ? 0x000000u : (light ? 0xECEEF2u : 0x181818u);
	float card_alpha = outgoing_bubble ? 0.24f : 1.0f;
	uint32_t primary_rgb = outgoing_bubble ? 0xFFFFFFu : (light ? 0x111111u : 0xEFEFEFu);
	uint32_t muted_rgb = outgoing_bubble ? 0xE0E4F8u : (light ? 0x555555u : 0xA8A8A8u);
	uint32_t link_rgb = outgoing_bubble ? 0xFFFFFFu : accent;

	double cur_y = y;
	for (int i = 0; i < count; ) {
		const struct ztd_embed *e = &embeds[i];
		int g = embed_image_group_len(embeds, count, i);
		double cw = e->card_w > 0.0 ? e->card_w : max_w;
		double ch = e->card_h;
		if (ch <= 0.0) { i += g; continue; }

		if (g >= 2 && !embed_has_text_content(e)) {
			for (int k = 0; k < g; k++) {
				const struct ztd_embed *me = &embeds[i + k];
				draw_embed_media_box(me, x + me->media_x_off, cur_y + me->media_y_off,
					me->media_w, me->media_h, true, now_ms, has_anim_out);
			}
			cur_y += ch + (i + g < count ? EMBED_CARD_GAP : 0.0);
			i += g;
			continue;
		}

		if (g == 1 && embed_is_standalone_media(e)) {
			draw_embed_media_box(e, x + e->media_x_off, cur_y + e->media_y_off,
				e->media_w, e->media_h, true, now_ms, has_anim_out);
			cur_y += ch + (i + 1 < count ? EMBED_CARD_GAP : 0.0);
			i += 1;
			continue;
		}

		gpu_batch_sdf_rect(x, cur_y, cw, ch, EMBED_CARD_RADIUS, 0.0, card_bg, card_alpha);
		uint32_t bar_rgb = e->has_color ? (e->color & 0xFFFFFFu) : (outgoing_bubble ? 0xFFFFFFu : accent);
		gpu_batch_rect(x, cur_y, EMBED_BAR_W, ch, bar_rgb, outgoing_bubble && !e->has_color ? 0.85f : 1.0f);

		double tx = x + EMBED_BAR_W + EMBED_PAD_L;
		double inner_w = cw - EMBED_SIDE_PAD_SUM;
		if (inner_w < 40.0) inner_w = 40.0;
		bool side_thumb = embed_wants_side_thumb(e) && e->thumb_draw_w > 0.0 && e->thumb_draw_h > 0.0;
		double text_w = side_thumb ? (inner_w - EMBED_THUMB_SZ - 8.0) : inner_w;
		if (text_w < 40.0) text_w = 40.0;

		double ty = cur_y + EMBED_PAD_T;
		if (e->provider_name[0]) {
			gpu_text_draw_str(e->provider_name, ZTD_FONT_REGULAR, 10.5, tx, ty, text_w, true, muted_rgb, 0.92f);
			ty += 15.0;
		}
		if (e->author_name[0]) {
			double ax = tx;
			double aw = text_w;
			if (e->author_icon[0]) {
				draw_embed_icon(e->author_icon, tx, ty, 16.0);
				ax += 22.0;
				aw -= 22.0;
			}
			if (aw > 10.0) {
				gpu_text_draw_str(e->author_name, ZTD_FONT_SEMIBOLD, 11.5, ax,
					ty + (e->author_icon[0] ? 1.5 : 0.0), aw, true, primary_rgb, 0.98f);
			}
		}

		if (e->title[0] && e->title_run) {
			uint32_t tcol = e->url[0] ? link_rgb : primary_rgb;
			gpu_text_draw_run(e->title_run, tx, cur_y + e->title_y_off, tcol, 1.0f);
		}
		if (e->description[0] && e->desc_run) {
			gpu_text_draw_spanned_ex(e->desc_run, e->desc_spans, tx, cur_y + e->desc_y_off,
				primary_rgb, link_rgb, outgoing_bubble, 0u, 0.96f);
		}

		if (side_thumb) {
			double th_x = x + cw - EMBED_PAD_R - e->thumb_draw_w;
			double th_y = cur_y + EMBED_PAD_T;
			struct media_handle h = media_handle_image(e->thumb_url, 128);
			if (h.tex_id) {
				float uv[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
				cover_crop_uv(h.tex_w, h.tex_h, e->thumb_draw_w, e->thumb_draw_h, uv);
				gpu_batch_quad_rounded(h.tex_id, uv[0], uv[1], uv[2], uv[3],
					th_x, th_y, e->thumb_draw_w, e->thumb_draw_h, EMBED_MEDIA_RADIUS, 1.0f);
			} else {
				uint32_t ph_bg = light ? 0xDCDFE6u : 0x242424u;
				gpu_batch_sdf_rect(th_x, th_y, e->thumb_draw_w, e->thumb_draw_h, EMBED_MEDIA_RADIUS, 0.0, ph_bg, 1.0f);
			}
		}

		if (e->fields && e->n_fields > 0) {
			double fy0 = cur_y + e->fields_y_off;
			for (int fi = 0; fi < e->n_fields; fi++) {
				const struct ztd_embed_field *f = &e->fields[fi];
				double fx = tx + f->col_x;
				double fy = fy0 + f->col_y;
				if (f->name_run) {
					gpu_text_draw_run(f->name_run, fx, fy, primary_rgb, 1.0f);
					fy += (double)f->name_run->height_pt + 2.0;
				}
				if (f->val_run) {
					gpu_text_draw_run(f->val_run, fx, fy, muted_rgb, 0.96f);
				}
			}
		}

		if (g >= 2) {
			for (int k = 0; k < g; k++) {
				const struct ztd_embed *me = &embeds[i + k];
				draw_embed_media_box(me, x + me->media_x_off, cur_y + me->media_y_off,
					me->media_w, me->media_h, false, now_ms, has_anim_out);
			}
		} else if (e->media_w > 0.0 && e->media_h > 0.0) {
			draw_embed_media_box(e, x + e->media_x_off, cur_y + e->media_y_off,
				e->media_w, e->media_h, false, now_ms, has_anim_out);
		}

		if (e->footer_text[0] || e->timestamp[0]) {
			double fy = cur_y + e->footer_y_off;
			double fx = tx;
			double fw = inner_w;
			if (e->footer_icon[0]) {
				draw_embed_icon(e->footer_icon, tx, fy, 14.0);
				fx += 19.0;
				fw -= 19.0;
			}
			char ts_buf[48] = "";
			if (e->timestamp[0]) format_embed_ts(e->timestamp, ts_buf, sizeof(ts_buf));
			char foot[224];
			if (e->footer_text[0] && ts_buf[0]) {
				snprintf(foot, sizeof(foot), "%s \xE2\x80\xA2 %s", e->footer_text, ts_buf);
			} else if (e->footer_text[0]) {
				snprintf(foot, sizeof(foot), "%s", e->footer_text);
			} else {
				snprintf(foot, sizeof(foot), "%s", ts_buf);
			}
			if (fw > 10.0) {
				gpu_text_draw_str(foot, ZTD_FONT_REGULAR, 10.5, fx,
					fy + (e->footer_icon[0] ? 1.0 : 0.0), fw, true, muted_rgb, 0.88f);
			}
		}

		cur_y += ch + (i + g < count ? EMBED_CARD_GAP : 0.0);
		i += g;
	}
}

static void fill_media_url(const struct ztd_embed *e, char *out_url, size_t url_n) {
	if (!out_url || url_n == 0) return;
	const char *src = "";
	if (ui_embed_is_gifv(e) || ui_embed_is_video(e)) {
		if (e->video_url[0]) src = e->video_url;
		else if (e->img_url[0]) src = e->img_url;
		else if (e->url[0]) src = e->url;
		else if (e->thumb_url[0]) src = e->thumb_url;
	} else {
		if (e->img_url[0]) src = e->img_url;
		else if (e->thumb_url[0]) src = e->thumb_url;
		else if (e->url[0]) src = e->url;
	}
	snprintf(out_url, url_n, "%s", src);
}

static bool pt_in_rect(double px, double py, double rx, double ry, double rw, double rh) {
	return rw > 0.0 && rh > 0.0 && px >= rx && px <= rx + rw && py >= ry && py <= ry + rh;
}

bool ui_embed_hit_test(const struct ztd_embed *embeds, int count, double x, double y, double max_w,
	double tap_x, double tap_y, char *out_url, size_t url_n, int *out_media_idx, bool *out_is_video) {
	if (out_url && url_n > 0) out_url[0] = '\0';
	if (out_media_idx) *out_media_idx = -1;
	if (out_is_video) *out_is_video = false;
	if (!embeds || count <= 0) return false;

	double cur_y = y;
	for (int i = 0; i < count; ) {
		const struct ztd_embed *e = &embeds[i];
		int g = embed_image_group_len(embeds, count, i);
		double cw = e->card_w > 0.0 ? e->card_w : max_w;
		double ch = e->card_h;
		if (ch <= 0.0) { i += g; continue; }

		if (pt_in_rect(tap_x, tap_y, x, cur_y, cw, ch)) {
			if (g >= 2) {
				for (int k = 0; k < g; k++) {
					const struct ztd_embed *me = &embeds[i + k];
					if (pt_in_rect(tap_x, tap_y, x + me->media_x_off, cur_y + me->media_y_off,
							me->media_w, me->media_h)) {
						fill_media_url(me, out_url, url_n);
						if (out_media_idx) *out_media_idx = i + k;
						if (out_is_video) *out_is_video = ui_embed_is_video(me);
						return true;
					}
				}
			} else if (e->media_w > 0.0 && e->media_h > 0.0 &&
			           pt_in_rect(tap_x, tap_y, x + e->media_x_off, cur_y + e->media_y_off,
			                      e->media_w, e->media_h)) {
				fill_media_url(e, out_url, url_n);
				if (out_media_idx) *out_media_idx = i;
				if (out_is_video) *out_is_video = ui_embed_is_video(e);
				return true;
			}

			if (g == 1 && embed_is_standalone_media(e)) {
				return false;
			}

			double tx = x + EMBED_BAR_W + EMBED_PAD_L;
			double inner_w = cw - EMBED_SIDE_PAD_SUM;
			if (inner_w < 40.0) inner_w = 40.0;
			bool side_thumb = embed_wants_side_thumb(e) && e->thumb_draw_w > 0.0 && e->thumb_draw_h > 0.0;
			double text_w = side_thumb ? (inner_w - EMBED_THUMB_SZ - 8.0) : inner_w;
			if (text_w < 40.0) text_w = 40.0;

			if (side_thumb) {
				double th_x = x + cw - EMBED_PAD_R - e->thumb_draw_w;
				double th_y = cur_y + EMBED_PAD_T;
				if (pt_in_rect(tap_x, tap_y, th_x, th_y, e->thumb_draw_w, e->thumb_draw_h)) {
					if (out_url && url_n > 0) snprintf(out_url, url_n, "%s", e->thumb_url);
					if (out_media_idx) *out_media_idx = i;
					return true;
				}
			}

			double ty = cur_y + EMBED_PAD_T;
			if (e->provider_name[0]) ty += 15.0;
			if (e->author_name[0]) {
				double ah = e->author_icon[0] ? 18.0 : 15.0;
				if (e->author_url[0] && pt_in_rect(tap_x, tap_y, tx, ty, text_w, ah + 2.0)) {
					if (out_url && url_n > 0) snprintf(out_url, url_n, "%s", e->author_url);
					return true;
				}
			}

			if (e->title[0] && e->url[0] && e->title_run) {
				double th = (double)e->title_run->height_pt + 2.0;
				if (pt_in_rect(tap_x, tap_y, tx, cur_y + e->title_y_off, text_w, th)) {
					if (out_url && url_n > 0) snprintf(out_url, url_n, "%s", e->url);
					return true;
				}
			}

			if (e->desc_spans && e->desc_spans->rects && e->desc_spans->spans) {
				double dy0 = cur_y + e->desc_y_off;
				for (int ri = 0; ri < e->desc_spans->n_rects; ri++) {
					const struct text_span_rect *rc = &e->desc_spans->rects[ri];
					if (rc->kind != SPAN_URL && rc->kind != SPAN_MASKED_URL) continue;
					if ((int)rc->span_idx >= e->desc_spans->n_spans) continue;
					if (pt_in_rect(tap_x, tap_y, tx + (double)rc->x, dy0 + (double)rc->y,
							(double)rc->w, (double)rc->h)) {
						const struct text_span *sp = &e->desc_spans->spans[rc->span_idx];
						if (sp->target[0]) {
							if (out_url && url_n > 0) snprintf(out_url, url_n, "%s", sp->target);
							return true;
						}
					}
				}
			}
		}

		cur_y += ch + (i + g < count ? EMBED_CARD_GAP : 0.0);
		i += g;
	}
	return false;
}

#define INVITE_CARD_H 130.0
#define INVITE_CARD_GAP 6.0
#define INVITE_BTN_H 44.0

double ui_invite_cards_measure(int n_codes, double max_w) {
	(void)max_w;
	if (n_codes <= 0) return 0.0;
	if (n_codes > 3) n_codes = 3;
	return (double)n_codes * INVITE_CARD_H + (double)(n_codes - 1) * INVITE_CARD_GAP;
}

void ui_invite_card_layout(double x, double y, double max_w, struct invite_card_layout *out) {
	if (!out) return;
	double w = max_w > 120.0 ? max_w : 120.0;
	out->x = x;
	out->y = y;
	out->w = w;
	out->h = INVITE_CARD_H;
	out->icon_sz = 42.0;
	out->icon_x = x + 12.0;
	out->icon_y = y + 30.0;
	out->btn_x = x + 12.0;
	out->btn_y = y + INVITE_CARD_H - 10.0 - INVITE_BTN_H;
	out->btn_w = w - 24.0;
	out->btn_h = INVITE_BTN_H;
}

void ui_invite_cards_render(const char codes[3][32], int n_codes, double x, double y, double max_w,
	bool outgoing_bubble) {
	if (!codes || n_codes <= 0) return;
	if (n_codes > 3) n_codes = 3;

	bool light = (zmc.theme == ZMC_THEME_LIGHT);
	uint32_t accent = zmc.accent & 0xFFFFFFu;
	uint32_t card_bg = outgoing_bubble ? 0x000000u : (light ? 0xECEEF2u : 0x1A1A1Au);
	float card_alpha = outgoing_bubble ? 0.28f : 1.0f;
	uint32_t border_rgb = outgoing_bubble ? 0xFFFFFFu : (light ? 0xCCCCCCu : 0x333333u);
	uint32_t fg = outgoing_bubble ? 0xFFFFFFu : (light ? 0x111111u : 0xFFFFFFu);
	uint32_t muted = outgoing_bubble ? 0xE0E4F8u : (light ? 0x5A5A5Au : 0xA8A8A8u);

	for (int i = 0; i < n_codes; i++) {
		const char *code = codes[i];
		if (!code[0]) continue;
		struct invite_card_layout lo;
		ui_invite_card_layout(x, y + (double)i * (INVITE_CARD_H + INVITE_CARD_GAP), max_w, &lo);

		struct invite_card_data d;
		memset(&d, 0, sizeof(d));
		bool cached = rest_get_invite_cached(code, &d);
		if (!cached) {
			rest_fetch_invite_async(code);
			d.state = INVITE_LOADING;
		}

		gpu_batch_rect(lo.x, lo.y, lo.w, lo.h, card_bg, card_alpha);
		gpu_batch_sdf_rect(lo.x, lo.y, lo.w, lo.h, 0.0, 1.0, border_rgb, outgoing_bubble ? 0.25f : 0.6f);

		const char *hdr = "YOU'VE BEEN INVITED TO JOIN A SERVER";
		if (d.state == INVITE_INVALID) hdr = "INVALID INVITE";
		else if (d.is_group_dm) hdr = "YOU'VE BEEN INVITED TO JOIN A GROUP";
		gpu_text_draw_str(hdr, ZTD_FONT_SEMIBOLD, 9.0, lo.x + 12.0, lo.y + 10.0, lo.w - 24.0, true, muted, 0.92f);

		if (d.state == INVITE_INVALID) {
			gpu_text_draw_str("This invite may be expired, or you might not have permission to join.",
				ZTD_FONT_REGULAR, 11.5, lo.x + 12.0, lo.y + 34.0, lo.w - 24.0, true, fg, 0.85f);
		} else {
			if (d.guild_id[0] && d.guild_icon[0]) {
				char icon_url[256];
				snprintf(icon_url, sizeof(icon_url), "https://cdn.discordapp.com/icons/%s/%s.png?size=64",
					d.guild_id, d.guild_icon);
				struct media_handle h = media_handle_image(icon_url, 64);
				if (h.tex_id) {
					float uv[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
					cover_crop_uv(h.tex_w, h.tex_h, lo.icon_sz, lo.icon_sz, uv);
					gpu_batch_quad(h.tex_id, uv[0], uv[1], uv[2], uv[3], lo.icon_x, lo.icon_y, lo.icon_sz, lo.icon_sz, 1.0f);
				} else {
					gpu_batch_rect(lo.icon_x, lo.icon_y, lo.icon_sz, lo.icon_sz, accent, 1.0f);
				}
			} else {
				gpu_batch_rect(lo.icon_x, lo.icon_y, lo.icon_sz, lo.icon_sz, accent, 1.0f);
				char init_s[2] = { d.guild_name[0] ? (char)toupper((unsigned char)d.guild_name[0]) : '?', '\0' };
				gpu_text_draw_str_centred(init_s, ZTD_FONT_SEMIBOLD, 18.0,
					lo.icon_x + lo.icon_sz * 0.5, lo.icon_y + 10.0, 0xFFFFFFu, 1.0f);
			}

			double tx = lo.icon_x + lo.icon_sz + 10.0;
			double tw = lo.x + lo.w - 12.0 - tx;
			if (tw < 20.0) tw = 20.0;
			const char *title = d.guild_name[0] ? d.guild_name : (d.state == INVITE_LOADING ? "Loading invite..." : code);
			gpu_text_draw_str(title, ZTD_FONT_SEMIBOLD, 13.5, tx, lo.y + 29.0, tw, true, fg, 1.0f);

			if (d.channel_name[0]) {
				char ch_lbl[140];
				snprintf(ch_lbl, sizeof(ch_lbl), "#%s", d.channel_name);
				gpu_text_draw_str(ch_lbl, ZTD_FONT_REGULAR, 10.5, tx, lo.y + 46.0, tw, true, muted, 0.9f);
			}

			if (d.approx_members > 0 || d.approx_online > 0) {
				double cy = lo.y + 63.0;
				gpu_batch_sdf_circle(tx + 4.0, cy + 5.0, 3.5, 0.0, 0x3BA55Du, 1.0f);
				char online_buf[48];
				snprintf(online_buf, sizeof(online_buf), "%d online", d.approx_online);
				gpu_text_draw_str(online_buf, ZTD_FONT_REGULAR, 10.0, tx + 11.0, cy, 80.0, true, muted, 0.9f);
				double mem_x = tx + 11.0 + gpu_text_measure_width(online_buf, ZTD_FONT_REGULAR, 10.0) + 10.0;
				if (mem_x + 40.0 < lo.x + lo.w - 12.0) {
					gpu_batch_sdf_circle(mem_x + 4.0, cy + 5.0, 3.5, 0.0, 0x747F8Du, 1.0f);
					char mem_buf[48];
					snprintf(mem_buf, sizeof(mem_buf), "%d members", d.approx_members);
					gpu_text_draw_str(mem_buf, ZTD_FONT_REGULAR, 10.0, mem_x + 11.0, cy,
						lo.x + lo.w - 12.0 - (mem_x + 11.0), true, muted, 0.9f);
				}
			}
		}

		const char *btn_lbl = "Join";
		uint32_t btn_bg = accent;
		uint32_t btn_fg = 0xFFFFFFu;
		switch (d.state) {
		case INVITE_LOADING:
			btn_lbl = "Loading...";
			btn_bg = light ? 0xD0D0D0u : 0x2A2A2Au;
			btn_fg = muted;
			break;
		case INVITE_INVALID:
			btn_lbl = "Invalid";
			btn_bg = light ? 0xD0D0D0u : 0x2A2A2Au;
			btn_fg = muted;
			break;
		case INVITE_JOINING:
			btn_lbl = "Joining...";
			btn_bg = light ? 0xC8C8C8u : 0x303030u;
			btn_fg = muted;
			break;
		case INVITE_JOINED:
			btn_lbl = "Joined \xE2\x80\x94 Open";
			btn_bg = light ? 0xD4D4D4u : 0x2F2F2Fu;
			btn_fg = fg;
			break;
		case INVITE_CAPTCHA_REQUIRED:
			btn_lbl = "Open in browser";
			btn_bg = accent;
			btn_fg = 0xFFFFFFu;
			break;
		default:
			break;
		}
		gpu_batch_rect(lo.btn_x, lo.btn_y, lo.btn_w, lo.btn_h, btn_bg, 1.0f);
		gpu_text_draw_str_centred(btn_lbl, ZTD_FONT_SEMIBOLD, 13.0,
			lo.btn_x + lo.btn_w * 0.5, lo.btn_y + (lo.btn_h - 15.0) * 0.5, btn_fg, 1.0f);
	}
}

bool ui_invite_cards_hit_test(const char codes[3][32], int n_codes, double x, double y, double max_w,
	double tap_x, double tap_y, char *code_out, size_t code_n, bool *btn_hit_out) {
	if (code_out && code_n > 0) code_out[0] = '\0';
	if (btn_hit_out) *btn_hit_out = false;
	if (!codes || n_codes <= 0) return false;
	if (n_codes > 3) n_codes = 3;

	for (int i = 0; i < n_codes; i++) {
		if (!codes[i][0]) continue;
		struct invite_card_layout lo;
		ui_invite_card_layout(x, y + (double)i * (INVITE_CARD_H + INVITE_CARD_GAP), max_w, &lo);
		if (pt_in_rect(tap_x, tap_y, lo.x, lo.y, lo.w, lo.h)) {
			if (code_out && code_n > 0) snprintf(code_out, code_n, "%s", codes[i]);
			if (btn_hit_out) *btn_hit_out = pt_in_rect(tap_x, tap_y, lo.btn_x, lo.btn_y, lo.btn_w, lo.btn_h);
			return true;
		}
	}
	return false;
}
