#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "text_spans.h"
#include "ztdiscord.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define MD_MAX_DEPTH 8

struct str_buf {
	char *data;
	size_t len;
	size_t cap;
};

struct span_buf {
	struct text_span *data;
	int len;
	int cap;
};

struct blk_buf {
	struct md_block *data;
	int len;
	int cap;
};

struct parse_ctx {
	const struct text_span_resolver *res;
	struct str_buf db;
	struct span_buf spb;
	struct blk_buf blkb;
	int n_spoilers;
	int n_custom_emojis;
	bool has_non_emoji_text;
	bool is_ping;
};

static bool sb_reserve(struct str_buf *sb, size_t add) {
	if (add > SIZE_MAX - sb->len) return false;
	size_t need = sb->len + add;
	if (need <= sb->cap) return true;
	size_t ncap = sb->cap ? sb->cap : 64;
	while (ncap < need) {
		if (ncap > SIZE_MAX / 2) {
			ncap = need;
			break;
		}
		ncap *= 2;
	}
	char *nd = realloc(sb->data, ncap);
	if (!nd) return false;
	sb->data = nd;
	sb->cap = ncap;
	return true;
}

static bool sb_append(struct str_buf *sb, const char *s, size_t n) {
	if (!sb_reserve(sb, n + 1)) return false;
	if (n > 0 && s) memcpy(sb->data + sb->len, s, n);
	sb->len += n;
	sb->data[sb->len] = '\0';
	return true;
}

static bool sb_append_cstr(struct str_buf *sb, const char *s) {
	return s ? sb_append(sb, s, strlen(s)) : true;
}

static bool spb_push(struct span_buf *spb, const struct text_span *sp) {
	if (spb->len == spb->cap) {
		if (spb->cap > INT_MAX / 2) return false;
		int ncap = spb->cap ? spb->cap * 2 : 8;
		struct text_span *nd = realloc(spb->data, (size_t)ncap * sizeof(*nd));
		if (!nd) return false;
		spb->data = nd;
		spb->cap = ncap;
	}
	spb->data[spb->len++] = *sp;
	return true;
}

static bool blkb_push(struct blk_buf *blkb, const struct md_block *b) {
	if (blkb->len == blkb->cap) {
		if (blkb->cap > INT_MAX / 2) return false;
		int ncap = blkb->cap ? blkb->cap * 2 : 4;
		struct md_block *nd = realloc(blkb->data, (size_t)ncap * sizeof(*nd));
		if (!nd) return false;
		blkb->data = nd;
		blkb->cap = ncap;
	}
	blkb->data[blkb->len++] = *b;
	return true;
}

static void push_span_ex(struct parse_ctx *ctx, size_t start, size_t len,
			 enum span_kind kind, const char *target, size_t target_len,
			 bool has_color, uint32_t color_rgb,
			 uint8_t style_mask, uint8_t spoiler_idx,
			 uint8_t emoji_animated, uint8_t heading_level) {
	if (len == 0 && kind == SPAN_TEXT) return;
	if (start > UINT16_MAX || len > UINT16_MAX || start + len > UINT16_MAX) return;
	struct text_span sp;
	memset(&sp, 0, sizeof(sp));
	sp.start_byte = (uint16_t)start;
	sp.len_byte = (uint16_t)len;
	sp.kind = (uint8_t)kind;
	sp.has_color = has_color ? 1 : 0;
	sp.style_mask = style_mask;
	sp.spoiler_idx = spoiler_idx;
	sp.emoji_animated = emoji_animated;
	sp.heading_level = heading_level;
	sp.color_rgb = has_color ? (color_rgb & 0xFFFFFFu) : 0;
	if (target && target_len > 0) {
		size_t n = target_len < sizeof(sp.target) - 1 ? target_len : sizeof(sp.target) - 1;
		memcpy(sp.target, target, n);
		sp.target[n] = '\0';
	}
	spb_push(&ctx->spb, &sp);
}

static void emit_plain(struct parse_ctx *ctx, const char *s, size_t n,
		       uint8_t style_mask, uint8_t spoiler_idx, uint8_t heading_level) {
	if (n == 0) return;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if (!isspace(c)) {
			ctx->has_non_emoji_text = true;
			break;
		}
	}
	size_t start = ctx->db.len;
	/* Coalesce contiguous SPAN_TEXT with identical style/spoiler/heading. */
	if ((style_mask != 0 || heading_level != 0) && ctx->spb.len > 0) {
		struct text_span *prev = &ctx->spb.data[ctx->spb.len - 1];
		if (prev->kind == SPAN_TEXT &&
		    (size_t)prev->start_byte + (size_t)prev->len_byte == start &&
		    prev->style_mask == style_mask &&
		    prev->spoiler_idx == spoiler_idx &&
		    prev->heading_level == heading_level &&
		    (size_t)prev->len_byte + n <= UINT16_MAX) {
			sb_append(&ctx->db, s, n);
			prev->len_byte = (uint16_t)(ctx->db.len - prev->start_byte);
			return;
		}
	}
	sb_append(&ctx->db, s, n);
	if (style_mask != 0 || heading_level != 0) {
		push_span_ex(ctx, start, ctx->db.len - start, SPAN_TEXT,
			     NULL, 0, false, 0, style_mask, spoiler_idx, 0, heading_level);
	}
}

static void push_block(struct parse_ctx *ctx, enum md_block_kind kind, uint8_t level,
		       size_t start, size_t len, const char *lang, size_t lang_len) {
	if (start > UINT16_MAX || len > UINT16_MAX || start + len > UINT16_MAX) return;
	struct md_block b;
	memset(&b, 0, sizeof(b));
	b.kind = kind;
	b.level = level;
	b.start_byte = (uint16_t)start;
	b.len_byte = (uint16_t)len;
	if (lang && lang_len > 0) {
		size_t n = lang_len < sizeof(b.lang) - 1 ? lang_len : sizeof(b.lang) - 1;
		memcpy(b.lang, lang, n);
		b.lang[n] = '\0';
	}
	blkb_push(&ctx->blkb, &b);
}

static bool is_word_char(unsigned char c) {
	return isalnum(c) || c == '_';
}

static bool is_escape_char(char c) {
	return c == '*' || c == '_' || c == '~' || c == '`' || c == '|' ||
	       c == '\\' || c == '>' || c == '#' || c == '[' || c == '<' || c == ']';
}

static size_t http_scheme_len(const char *s, size_t avail) {
	if (avail >= 8 && strncasecmp(s, "https://", 8) == 0) return 8;
	if (avail >= 7 && strncasecmp(s, "http://", 7) == 0) return 7;
	return 0;
}

static bool has_excess_close(const char *s, size_t len, char open_c, char close_c) {
	int opens = 0, closes = 0;
	for (size_t i = 0; i < len; i++) {
		if (s[i] == open_c) opens++;
		else if (s[i] == close_c) closes++;
	}
	return closes > opens;
}

static bool match_masked_url(const char *s, size_t i, size_t end,
			     const char **label, size_t *label_len,
			     const char **url, size_t *url_len,
			     size_t *end_idx) {
	if (i >= end || s[i] != '[') return false;
	size_t ls = i + 1;
	size_t p = ls;
	while (p < end && s[p] != ']' && s[p] != '\n' && s[p] != '\r')
		p++;
	if (p >= end || s[p] != ']' || p == ls || p + 1 >= end || s[p + 1] != '(') return false;

	size_t us = p + 2;
	if (us >= end) return false;
	size_t slen = http_scheme_len(s + us, end - us);
	if (slen == 0) return false;

	size_t q = us;
	int depth = 0;
	while (q < end && !isspace((unsigned char)s[q]) && s[q] != '<' && s[q] != '>') {
		if (s[q] == '(') depth++;
		else if (s[q] == ')') {
			if (depth == 0) break;
			depth--;
		}
		q++;
	}
	if (q >= end || s[q] != ')' || q <= us + slen) return false;

	*label = s + ls;
	*label_len = p - ls;
	*url = s + us;
	*url_len = q - us;
	*end_idx = q + 1;
	return true;
}

static bool match_suppressed_url(const char *s, size_t i, size_t end, size_t *url_len, size_t *end_idx) {
	if (i >= end || s[i] != '<') return false;
	size_t us = i + 1;
	if (us >= end) return false;
	size_t slen = http_scheme_len(s + us, end - us);
	if (slen == 0) return false;
	size_t q = us;
	while (q < end && s[q] != '>' && !isspace((unsigned char)s[q]) && s[q] != '<')
		q++;
	if (q >= end || s[q] != '>' || q <= us + slen) return false;
	*url_len = q - us;
	*end_idx = q + 1;
	return true;
}

static bool match_bare_url(const char *s, size_t i, size_t end, size_t *url_len) {
	if (i > 0 && isalnum((unsigned char)s[i - 1])) return false;
	size_t slen = http_scheme_len(s + i, end - i);
	if (slen == 0) return false;

	size_t j = i;
	while (j < end && !isspace((unsigned char)s[j]) && s[j] != '<' && s[j] != '>')
		j++;

	while (j > i + slen) {
		char c = s[j - 1];
		if (c == '.' || c == ',' || c == '!' || c == '?' || c == ';' || c == ':') {
			j--;
		} else if (c == ')' && has_excess_close(s + i, j - i, '(', ')')) {
			j--;
		} else if (c == ']' && has_excess_close(s + i, j - i, '[', ']')) {
			j--;
		} else if (c == '}' && has_excess_close(s + i, j - i, '{', '}')) {
			j--;
		} else {
			break;
		}
	}

	if (j <= i + slen) return false;
	*url_len = j - i;
	return true;
}

static bool parse_snowflake_tag(const char *s, size_t start, size_t end, char *id_out, size_t *end_idx) {
	size_t p = start;
	while (p < end && isdigit((unsigned char)s[p])) p++;
	size_t n = p - start;
	if (n == 0 || n >= 32 || p >= end || s[p] != '>') return false;
	memcpy(id_out, s + start, n);
	id_out[n] = '\0';
	*end_idx = p + 1;
	return true;
}

static bool parse_custom_emoji_tag(const char *s, size_t i, size_t end,
				   bool *anim_out, char *name_out, size_t name_cap,
				   char *id_out, size_t *end_idx) {
	if (i + 5 >= end || s[i] != '<') return false;
	size_t p = i + 1;
	bool anim = false;
	if (s[p] == 'a') {
		anim = true;
		p++;
	}
	if (p >= end || s[p] != ':') return false;
	p++;
	size_t ns = p;
	while (p < end && (isalnum((unsigned char)s[p]) || s[p] == '_' || s[p] == '~'))
		p++;
	size_t nlen = p - ns;
	if (nlen == 0 || nlen >= 64 || p >= end || s[p] != ':') return false;
	p++;
	size_t ids = p;
	while (p < end && isdigit((unsigned char)s[p])) p++;
	size_t idlen = p - ids;
	if (idlen == 0 || idlen >= 32 || p >= end || s[p] != '>') return false;
	if (name_out && name_cap > 0) {
		size_t cpy = nlen < name_cap - 1 ? nlen : name_cap - 1;
		memcpy(name_out, s + ns, cpy);
		name_out[cpy] = '\0';
	}
	if (id_out) {
		memcpy(id_out, s + ids, idlen);
		id_out[idlen] = '\0';
	}
	if (anim_out) *anim_out = anim;
	*end_idx = p + 1;
	return true;
}

static void format_relative_ts(int64_t unix_sec, char *out, size_t out_n) {
	if (!out || out_n == 0) return;
	time_t now = time(NULL);
	int64_t diff = unix_sec - (int64_t)now;
	bool future = diff > 0;
	int64_t adiff = diff >= 0 ? diff : -diff;
	if (adiff < 45) {
		snprintf(out, out_n, "%s", future ? "in a few seconds" : "just now");
	} else if (adiff < 3600) {
		int64_t m = (adiff + 30) / 60;
		if (m < 1) m = 1;
		snprintf(out, out_n, future ? "in %lldm" : "%lldm ago", (long long)m);
	} else if (adiff < 86400) {
		int64_t h = (adiff + 1800) / 3600;
		if (h < 1) h = 1;
		snprintf(out, out_n, future ? "in %lldh" : "%lldh ago", (long long)h);
	} else if (adiff < 86400 * 30) {
		int64_t d = (adiff + 43200) / 86400;
		if (d < 1) d = 1;
		snprintf(out, out_n, future ? "in %lldd" : "%lldd ago", (long long)d);
	} else if (adiff < 86400 * 365) {
		int64_t mo = adiff / (86400 * 30);
		if (mo < 1) mo = 1;
		snprintf(out, out_n, future ? "in %lldmo" : "%lldmo ago", (long long)mo);
	} else {
		int64_t y = adiff / (86400 * 365);
		if (y < 1) y = 1;
		snprintf(out, out_n, future ? "in %lldy" : "%lldy ago", (long long)y);
	}
}

static bool parse_timestamp_tag(const char *s, size_t i, size_t end,
				char *fmt_out, size_t fmt_cap,
				char *raw_out, size_t raw_cap,
				size_t *end_idx) {
	if (i + 4 >= end || s[i] != '<' || s[i + 1] != 't' || s[i + 2] != ':') return false;
	size_t p = i + 3;
	size_t ts_start = p;
	if (p < end && s[p] == '-') p++;
	size_t digit_start = p;
	while (p < end && isdigit((unsigned char)s[p])) p++;
	if (p == digit_start || p - ts_start >= 20) return false;
	char numbuf[24];
	size_t nlen = p - ts_start;
	memcpy(numbuf, s + ts_start, nlen);
	numbuf[nlen] = '\0';
	errno = 0;
	long long unix_ll = strtoll(numbuf, NULL, 10);
	if (errno != 0) return false;

	char style = 'f';
	if (p < end && s[p] == ':') {
		p++;
		if (p >= end) return false;
		char c = s[p];
		if (c == 't' || c == 'T' || c == 'd' || c == 'D' || c == 'f' || c == 'F' || c == 'R') {
			style = c;
			p++;
		} else {
			return false;
		}
	}
	if (p >= end || s[p] != '>') return false;
	*end_idx = p + 1;

	if (raw_out && raw_cap > 0) {
		size_t rlen = *end_idx - i;
		if (rlen >= raw_cap) rlen = raw_cap - 1;
		memcpy(raw_out, s + i, rlen);
		raw_out[rlen] = '\0';
	}
	if (fmt_out && fmt_cap > 0) {
		if (style == 'R') {
			format_relative_ts((int64_t)unix_ll, fmt_out, fmt_cap);
		} else {
			time_t t = (time_t)unix_ll;
			struct tm tm_buf;
			if (!localtime_r(&t, &tm_buf)) {
				snprintf(fmt_out, fmt_cap, "%lld", unix_ll);
			} else {
				const char *pat = "%b %d, %Y %H:%M";
				switch (style) {
				case 't': pat = "%H:%M"; break;
				case 'T': pat = "%H:%M:%S"; break;
				case 'd': pat = "%Y-%m-%d"; break;
				case 'D': pat = "%b %d, %Y"; break;
				case 'f': pat = "%b %d, %Y %H:%M"; break;
				case 'F': pat = "%a, %b %d, %Y %H:%M"; break;
				default: break;
				}
				if (strftime(fmt_out, fmt_cap, pat, &tm_buf) == 0)
					snprintf(fmt_out, fmt_cap, "%lld", unix_ll);
			}
		}
	}
	return true;
}

static void append_prefixed_label(struct str_buf *db, char prefix,
				  const char *resolved, const char *fallback) {
	const char *s = (resolved && resolved[0] != '\0') ? resolved : fallback;
	if (s[0] != prefix) sb_append(db, &prefix, 1);
	sb_append(db, s, strlen(s));
}

static bool find_closing_delim(const char *s, size_t start, size_t end,
			       const char *delim, size_t dlen, bool word_boundary,
			       size_t *close_pos) {
	if (dlen == 0 || start >= end) return false;
	for (size_t p = start; p + dlen <= end; p++) {
		if (s[p] == '\\' && p + 1 < end && is_escape_char(s[p + 1])) {
			p++;
			continue;
		}
		if (memcmp(s + p, delim, dlen) == 0) {
			if (p == start) continue;
			if (dlen == 1 && isspace((unsigned char)s[p - 1])) continue;
			/* Avoid matching ** when searching for single *. */
			if (dlen == 1 && delim[0] == '*' &&
			    ((p + 1 < end && s[p + 1] == '*') || (p > start && s[p - 1] == '*')))
				continue;
			/* Avoid matching __ when searching for single _. */
			if (dlen == 1 && delim[0] == '_' &&
			    ((p + 1 < end && s[p + 1] == '_') || (p > start && s[p - 1] == '_')))
				continue;
			if (word_boundary && p + dlen < end && is_word_char((unsigned char)s[p + dlen]))
				continue;
			*close_pos = p;
			return true;
		}
	}
	return false;
}

static bool match_inline_code(const char *s, size_t i, size_t end,
			      size_t *cs_out, size_t *ce_out, size_t *next_out) {
	if (i >= end || s[i] != '`') return false;
	size_t tick_len = 0;
	while (i + tick_len < end && s[i + tick_len] == '`') tick_len++;
	/* Triple+ backtick with newline handled at block level; allow inline too if closed. */
	size_t p = i + tick_len;
	while (p < end) {
		if (s[p] == '`') {
			size_t run = 0;
			while (p + run < end && s[p + run] == '`') run++;
			if (run == tick_len) {
				size_t cs = i + tick_len;
				size_t ce = p;
				/* CommonMark: strip one space from each end if both are spaces and not all spaces. */
				if (ce - cs >= 2 && s[cs] == ' ' && s[ce - 1] == ' ') {
					bool all_sp = true;
					for (size_t k = cs; k < ce; k++) {
						if (s[k] != ' ') { all_sp = false; break; }
					}
					if (!all_sp) { cs++; ce--; }
				}
				*cs_out = cs;
				*ce_out = ce;
				*next_out = p + run;
				return true;
			}
			p += run;
			continue;
		}
		p++;
	}
	return false;
}

static bool range_only_ws(const char *s, size_t from, size_t to) {
	for (size_t k = from; k < to; k++) {
		if (!isspace((unsigned char)s[k])) return false;
	}
	return true;
}

static bool handle_fake_nitro_url(struct parse_ctx *ctx, const char *s, size_t start, size_t end,
	size_t match_i, size_t match_end, const char *url, size_t url_len,
	uint8_t style_mask, uint8_t spoiler_idx, uint8_t heading_level) {
	if (!g_app.fake_nitro.enabled || !g_app.fake_nitro.render_inline) return false;
	if (!url || url_len == 0 || url_len >= 512) return false;
	char url_buf[512];
	memcpy(url_buf, url, url_len);
	url_buf[url_len] = '\0';
	bool is_stk = false, anim = false;
	uint64_t eid = 0;
	int sz = 0;
	if (!fake_nitro_parse_media_url(url_buf, &is_stk, &eid, &anim, &sz)) return false;
	if (!is_stk) {
		char id_dec[32];
		snprintf(id_dec, sizeof(id_dec), "%llu", (unsigned long long)eid);
		size_t sp_start = ctx->db.len;
		sb_append_cstr(&ctx->db, ":e:");
		push_span_ex(ctx, sp_start, ctx->db.len - sp_start, SPAN_CUSTOM_EMOJI,
			     id_dec, strlen(id_dec), false, 0, style_mask, spoiler_idx,
			     anim ? 1 : 0, heading_level);
		ctx->n_custom_emojis++;
		return true;
	}
	if (ctx->db.len == 0 && range_only_ws(s, start, match_i) && range_only_ws(s, match_end, end)) {
		return true;
	}
	return false;
}

static void parse_inline(struct parse_ctx *ctx, const char *s, size_t start, size_t end,
			 uint8_t style_mask, uint8_t spoiler_idx, uint8_t heading_level, int depth) {
	size_t i = start;
	while (i < end) {
		/* Backslash escape */
		if (s[i] == '\\' && i + 1 < end && is_escape_char(s[i + 1])) {
			emit_plain(ctx, s + i + 1, 1, style_mask, spoiler_idx, heading_level);
			i += 2;
			continue;
		}

		/* Inline code: suppresses inner parsing */
		if (s[i] == '`') {
			size_t cs = 0, ce = 0, next = 0;
			if (match_inline_code(s, i, end, &cs, &ce, &next)) {
				ctx->has_non_emoji_text = true;
				size_t sp_start = ctx->db.len;
				sb_append(&ctx->db, s + cs, ce - cs);
				push_span_ex(ctx, sp_start, ctx->db.len - sp_start, SPAN_CODE_INLINE,
					     NULL, 0, false, 0,
					     (uint8_t)(style_mask | MD_STYLE_CODE), spoiler_idx, 0, heading_level);
				i = next;
				continue;
			}
		}

		/* Composable formatting markers (bounded recursion) */
		if (depth < MD_MAX_DEPTH) {
			size_t close = 0;
			/* ||spoiler|| */
			if (i + 2 < end && s[i] == '|' && s[i + 1] == '|' &&
			    find_closing_delim(s, i + 2, end, "||", 2, false, &close)) {
				uint8_t sidx = (uint8_t)(ctx->n_spoilers < 255 ? ctx->n_spoilers : 254);
				ctx->n_spoilers++;
				size_t sp_start = ctx->db.len;
				parse_inline(ctx, s, i + 2, close,
					     (uint8_t)(style_mask | MD_STYLE_SPOILER), sidx, heading_level, depth + 1);
				/* Ensure a SPAN_SPOILER envelope exists covering the whole spoiler. */
				if (ctx->db.len > sp_start) {
					ctx->has_non_emoji_text = true;
					push_span_ex(ctx, sp_start, ctx->db.len - sp_start, SPAN_SPOILER,
						     NULL, 0, false, 0,
						     (uint8_t)(style_mask | MD_STYLE_SPOILER), sidx, 0, heading_level);
				}
				i = close + 2;
				continue;
			}
			/* ***bold italic*** */
			if (i + 3 < end && memcmp(s + i, "***", 3) == 0 &&
			    !isspace((unsigned char)s[i + 3]) &&
			    find_closing_delim(s, i + 3, end, "***", 3, false, &close)) {
				parse_inline(ctx, s, i + 3, close,
					     (uint8_t)(style_mask | MD_STYLE_BOLD | MD_STYLE_ITALIC),
					     spoiler_idx, heading_level, depth + 1);
				i = close + 3;
				continue;
			}
			/* **bold** */
			if (i + 2 < end && s[i] == '*' && s[i + 1] == '*' &&
			    !isspace((unsigned char)s[i + 2]) &&
			    find_closing_delim(s, i + 2, end, "**", 2, false, &close)) {
				parse_inline(ctx, s, i + 2, close,
					     (uint8_t)(style_mask | MD_STYLE_BOLD),
					     spoiler_idx, heading_level, depth + 1);
				i = close + 2;
				continue;
			}
			/* __underline__ */
			if (i + 2 < end && s[i] == '_' && s[i + 1] == '_' &&
			    find_closing_delim(s, i + 2, end, "__", 2, false, &close)) {
				parse_inline(ctx, s, i + 2, close,
					     (uint8_t)(style_mask | MD_STYLE_UNDERLINE),
					     spoiler_idx, heading_level, depth + 1);
				i = close + 2;
				continue;
			}
			/* ~~strike~~ */
			if (i + 2 < end && s[i] == '~' && s[i + 1] == '~' &&
			    find_closing_delim(s, i + 2, end, "~~", 2, false, &close)) {
				parse_inline(ctx, s, i + 2, close,
					     (uint8_t)(style_mask | MD_STYLE_STRIKE),
					     spoiler_idx, heading_level, depth + 1);
				i = close + 2;
				continue;
			}
			/* *italic* */
			if (i + 1 < end && s[i] == '*' && s[i + 1] != '*' &&
			    !isspace((unsigned char)s[i + 1]) &&
			    find_closing_delim(s, i + 1, end, "*", 1, false, &close)) {
				parse_inline(ctx, s, i + 1, close,
					     (uint8_t)(style_mask | MD_STYLE_ITALIC),
					     spoiler_idx, heading_level, depth + 1);
				i = close + 1;
				continue;
			}
			/* _italic_ (respect word boundaries) */
			if (i + 1 < end && s[i] == '_' && s[i + 1] != '_' &&
			    !isspace((unsigned char)s[i + 1]) &&
			    (i == start || !is_word_char((unsigned char)s[i - 1])) &&
			    find_closing_delim(s, i + 1, end, "_", 1, true, &close)) {
				parse_inline(ctx, s, i + 1, close,
					     (uint8_t)(style_mask | MD_STYLE_ITALIC),
					     spoiler_idx, heading_level, depth + 1);
				i = close + 1;
				continue;
			}
		}

		/* Masked link [label](url) */
		const char *label = NULL, *url = NULL;
		size_t label_len = 0, url_len = 0, end_idx = 0;
		if (match_masked_url(s, i, end, &label, &label_len, &url, &url_len, &end_idx)) {
			if (handle_fake_nitro_url(ctx, s, start, end, i, end_idx, url, url_len,
						  style_mask, spoiler_idx, heading_level)) {
				i = end_idx;
				continue;
			}
			ctx->has_non_emoji_text = true;
			size_t sp_start = ctx->db.len;
			if (depth < MD_MAX_DEPTH) {
				parse_inline(ctx, label, 0, label_len, style_mask, spoiler_idx, heading_level, depth + 1);
			} else {
				sb_append(&ctx->db, label, label_len);
			}
			push_span_ex(ctx, sp_start, ctx->db.len - sp_start, SPAN_MASKED_URL,
				     url, url_len, false, 0, style_mask, spoiler_idx, 0, heading_level);
			i = end_idx;
			continue;
		}

		/* Suppressed-embed URL <https://...> */
		if (match_suppressed_url(s, i, end, &url_len, &end_idx)) {
			ctx->has_non_emoji_text = true;
			size_t sp_start = ctx->db.len;
			sb_append(&ctx->db, s + i + 1, url_len);
			push_span_ex(ctx, sp_start, ctx->db.len - sp_start, SPAN_URL,
				     s + i + 1, url_len, false, 0, style_mask, spoiler_idx, 0, heading_level);
			i = end_idx;
			continue;
		}

		/* Bare URL */
		if (match_bare_url(s, i, end, &url_len)) {
			if (handle_fake_nitro_url(ctx, s, start, end, i, i + url_len, s + i, url_len,
						  style_mask, spoiler_idx, heading_level)) {
				i += url_len;
				continue;
			}
			ctx->has_non_emoji_text = true;
			size_t sp_start = ctx->db.len;
			sb_append(&ctx->db, s + i, url_len);
			push_span_ex(ctx, sp_start, ctx->db.len - sp_start, SPAN_URL,
				     s + i, url_len, false, 0, style_mask, spoiler_idx, 0, heading_level);
			i += url_len;
			continue;
		}

		/* @everyone / @here */
		if (s[i] == '@' && (i == 0 || !is_word_char((unsigned char)s[i - 1]))) {
			if (i + 9 <= end && strncmp(s + i, "@everyone", 9) == 0 &&
			    (i + 9 == end || !is_word_char((unsigned char)s[i + 9]))) {
				ctx->has_non_emoji_text = true;
				size_t sp_start = ctx->db.len;
				sb_append(&ctx->db, "@everyone", 9);
				push_span_ex(ctx, sp_start, 9, SPAN_MENTION_EVERYONE,
					     NULL, 0, false, 0, style_mask, spoiler_idx, 0, heading_level);
				ctx->is_ping = true;
				i += 9;
				continue;
			}
			if (i + 5 <= end && strncmp(s + i, "@here", 5) == 0 &&
			    (i + 5 == end || !is_word_char((unsigned char)s[i + 5]))) {
				ctx->has_non_emoji_text = true;
				size_t sp_start = ctx->db.len;
				sb_append(&ctx->db, "@here", 5);
				push_span_ex(ctx, sp_start, 5, SPAN_MENTION_HERE,
					     NULL, 0, false, 0, style_mask, spoiler_idx, 0, heading_level);
				ctx->is_ping = true;
				i += 5;
				continue;
			}
		}

		/* Angle-bracket Discord tags */
		if (s[i] == '<' && i + 2 < end) {
			char id[32];
			/* Custom emoji <:name:id> or <a:name:id> */
			bool anim = false;
			char ename[64];
			if (parse_custom_emoji_tag(s, i, end, &anim, ename, sizeof(ename), id, &end_idx)) {
				char disp[72];
				snprintf(disp, sizeof(disp), ":%s:", ename);
				size_t sp_start = ctx->db.len;
				sb_append_cstr(&ctx->db, disp);
				push_span_ex(ctx, sp_start, ctx->db.len - sp_start, SPAN_CUSTOM_EMOJI,
					     id, strlen(id), false, 0, style_mask, spoiler_idx,
					     anim ? 1 : 0, heading_level);
				ctx->n_custom_emojis++;
				i = end_idx;
				continue;
			}

			/* Timestamp <t:UNIX[:style]> */
			char fmt[96], traw[48];
			if (parse_timestamp_tag(s, i, end, fmt, sizeof(fmt), traw, sizeof(traw), &end_idx)) {
				ctx->has_non_emoji_text = true;
				size_t sp_start = ctx->db.len;
				sb_append_cstr(&ctx->db, fmt);
				push_span_ex(ctx, sp_start, ctx->db.len - sp_start, SPAN_TIMESTAMP,
					     traw, strlen(traw), false, 0, style_mask, spoiler_idx, 0, heading_level);
				i = end_idx;
				continue;
			}

			/* Mentions <@uid>, <@!uid>, <@&rid>, <#cid> */
			if (s[i + 1] == '@') {
				if (s[i + 2] == '&') {
					if (parse_snowflake_tag(s, i + 3, end, id, &end_idx)) {
						char rname[128] = {0};
						uint32_t col = 0;
						bool ok = ctx->res && ctx->res->resolve_role &&
							  ctx->res->resolve_role(ctx->res->guild_id, id, rname,
										 sizeof(rname), &col, ctx->res->ud);
						ctx->has_non_emoji_text = true;
						size_t sp_start = ctx->db.len;
						append_prefixed_label(&ctx->db, '@', ok ? rname : NULL, "role");
						push_span_ex(ctx, sp_start, ctx->db.len - sp_start,
							     SPAN_MENTION_ROLE, id, strlen(id),
							     ok && col != 0, col,
							     style_mask, spoiler_idx, 0, heading_level);
						i = end_idx;
						continue;
					}
				} else {
					size_t id_pos = s[i + 2] == '!' ? i + 3 : i + 2;
					if (parse_snowflake_tag(s, id_pos, end, id, &end_idx)) {
						char uname[128] = {0};
						bool ok = ctx->res && ctx->res->resolve_user &&
							  ctx->res->resolve_user(id, uname, sizeof(uname), ctx->res->ud);
						if (ctx->res && ctx->res->self_user_id &&
						    strcmp(id, ctx->res->self_user_id) == 0)
							ctx->is_ping = true;
						ctx->has_non_emoji_text = true;
						size_t sp_start = ctx->db.len;
						append_prefixed_label(&ctx->db, '@', ok ? uname : NULL, "user");
						push_span_ex(ctx, sp_start, ctx->db.len - sp_start,
							     SPAN_MENTION_USER, id, strlen(id),
							     false, 0,
							     style_mask, spoiler_idx, 0, heading_level);
						i = end_idx;
						continue;
					}
				}
			} else if (s[i + 1] == '#') {
				if (parse_snowflake_tag(s, i + 2, end, id, &end_idx)) {
					char cname[128] = {0};
					bool ok = ctx->res && ctx->res->resolve_channel &&
						  ctx->res->resolve_channel(id, cname, sizeof(cname), ctx->res->ud);
					ctx->has_non_emoji_text = true;
					size_t sp_start = ctx->db.len;
					append_prefixed_label(&ctx->db, '#', ok ? cname : NULL, "channel");
					push_span_ex(ctx, sp_start, ctx->db.len - sp_start,
						     SPAN_MENTION_CHANNEL, id, strlen(id),
						     false, 0,
						     style_mask, spoiler_idx, 0, heading_level);
					i = end_idx;
					continue;
				}
			}
		}

		emit_plain(ctx, s + i, 1, style_mask, spoiler_idx, heading_level);
		i++;
	}
}

static bool is_list_line(const char *s, size_t ls, size_t le, size_t *prefix_len, bool *ordered) {
	size_t p = ls;
	while (p < le && (s[p] == ' ' || s[p] == '\t') && p - ls < 4) p++;
	if (p + 1 < le && (s[p] == '-' || s[p] == '*') && s[p + 1] == ' ') {
		*prefix_len = (p - ls) + 2;
		*ordered = false;
		return true;
	}
	size_t ds = p;
	while (p < le && isdigit((unsigned char)s[p]) && p - ds < 4) p++;
	if (p > ds && p + 1 < le && s[p] == '.' && s[p + 1] == ' ') {
		*prefix_len = (p - ls) + 2;
		*ordered = true;
		return true;
	}
	return false;
}

static bool is_invite_code_char(unsigned char c) {
	return isalnum(c) || c == '-' || c == '_';
}

static bool is_invite_trail_punct(char c) {
	return c == '.' || c == ',' || c == ';' || c == ':' || c == '!' || c == '?' ||
	       c == ')' || c == ']' || c == '}' || c == '>' || c == '"' || c == '\'';
}

int text_spans_extract_invites(const char *raw, char out_codes[3][32]) {
	if (!out_codes) return 0;
	for (int k = 0; k < 3; k++) out_codes[k][0] = '\0';
	if (!raw || !raw[0]) return 0;

	int found = 0;
	size_t len = strlen(raw);
	size_t i = 0;
	while (i < len && found < 3) {
		/* Must start at a boundary or after scheme/www. */
		size_t p = i;
		if (p + 8 <= len && strncasecmp(raw + p, "https://", 8) == 0) p += 8;
		else if (p + 7 <= len && strncasecmp(raw + p, "http://", 7) == 0) p += 7;
		if (p + 4 <= len && strncasecmp(raw + p, "www.", 4) == 0) p += 4;

		/* Avoid matching suffix of a word like "notdiscord.gg/abc". */
		if (p == i && i > 0 && (isalnum((unsigned char)raw[i - 1]) || raw[i - 1] == '-' || raw[i - 1] == '.')) {
			i++;
			continue;
		}

		size_t code_start = 0;
		if (p + 11 <= len && strncasecmp(raw + p, "discord.gg/", 11) == 0) {
			code_start = p + 11;
		} else if (p + 19 <= len && strncasecmp(raw + p, "discord.com/invite/", 19) == 0) {
			code_start = p + 19;
		} else if (p + 22 <= len && strncasecmp(raw + p, "discordapp.com/invite/", 22) == 0) {
			code_start = p + 22;
		} else {
			i++;
			continue;
		}

		size_t ce = code_start;
		while (ce < len && !isspace((unsigned char)raw[ce]) && raw[ce] != '/' &&
		       raw[ce] != '?' && raw[ce] != '#')
			ce++;
		while (ce > code_start && is_invite_trail_punct(raw[ce - 1]))
			ce--;

		size_t clen = ce - code_start;
		bool valid = (clen >= 1 && clen <= 31);
		for (size_t k = code_start; valid && k < ce; k++) {
			if (!is_invite_code_char((unsigned char)raw[k])) valid = false;
		}
		if (valid) {
			char code[32];
			memcpy(code, raw + code_start, clen);
			code[clen] = '\0';
			bool dup = false;
			for (int k = 0; k < found; k++) {
				if (strcmp(out_codes[k], code) == 0) { dup = true; break; }
			}
			if (!dup) {
				memcpy(out_codes[found], code, clen + 1);
				found++;
			}
		}
		i = ce > i ? ce : i + 1;
	}
	return found;
}

struct text_span_list *text_spans_tokenize(const char *raw, const struct text_span_resolver *res) {
	struct text_span_list *sl = calloc(1, sizeof(*sl));
	if (!sl) return NULL;
	if (!raw) raw = "";

	struct parse_ctx ctx;
	memset(&ctx, 0, sizeof(ctx));
	ctx.res = res;
	if (!sb_append(&ctx.db, "", 0)) {
		free(sl);
		return NULL;
	}

	size_t total = strlen(raw);
	size_t i = 0;
	bool first_block = true;
	bool in_multiline_quote = false;

	while (i < total) {
		if (!first_block) sb_append(&ctx.db, "\n", 1);
		first_block = false;

		/* Fenced code block ```lang\n...\n``` */
		if (i + 3 <= total && memcmp(raw + i, "```", 3) == 0 && !in_multiline_quote) {
			size_t lang_s = i + 3;
			size_t nl = lang_s;
			while (nl < total && raw[nl] != '\n' && raw[nl] != '`') nl++;
			if (nl < total && raw[nl] == '\n') {
				/* Trim whitespace around lang */
				size_t lang_e = nl;
				while (lang_s < lang_e && isspace((unsigned char)raw[lang_s])) lang_s++;
				while (lang_e > lang_s && isspace((unsigned char)raw[lang_e - 1])) lang_e--;

				size_t body_s = nl + 1;
				size_t close = body_s;
				bool found_close = false;
				while (close + 3 <= total) {
					if (memcmp(raw + close, "```", 3) == 0) {
						found_close = true;
						break;
					}
					close++;
				}
				size_t body_e = found_close ? close : total;
				/* Trim single trailing newline before closing ``` */
				if (found_close && body_e > body_s && raw[body_e - 1] == '\n') body_e--;

				ctx.has_non_emoji_text = true;
				size_t blk_start = ctx.db.len;
				sb_append(&ctx.db, raw + body_s, body_e - body_s);
				size_t blk_len = ctx.db.len - blk_start;
				push_block(&ctx, MD_BLK_CODE, 0, blk_start, blk_len, raw + lang_s, lang_e - lang_s);

				if (found_close) {
					i = close + 3;
					if (i < total && raw[i] == '\r') i++;
					if (i < total && raw[i] == '\n') i++;
				} else {
					i = total;
				}
				continue;
			}
		}

		/* Line boundaries */
		size_t ls = i;
		size_t le = i;
		while (le < total && raw[le] != '\n') le++;
		size_t next_i = (le < total) ? le + 1 : total;
		size_t line_end = (le > ls && raw[le - 1] == '\r') ? le - 1 : le;

		size_t blk_start = ctx.db.len;

		/* Multiline quote continuation */
		if (in_multiline_quote) {
			parse_inline(&ctx, raw, ls, line_end, 0, 0, 0, 0);
			push_block(&ctx, MD_BLK_QUOTE, 0, blk_start, ctx.db.len - blk_start, NULL, 0);
			i = next_i;
			continue;
		}

		/* >>> multiline blockquote */
		if (ls + 4 <= line_end && memcmp(raw + ls, ">>> ", 4) == 0) {
			in_multiline_quote = true;
			ctx.has_non_emoji_text = true;
			parse_inline(&ctx, raw, ls + 4, line_end, 0, 0, 0, 0);
			push_block(&ctx, MD_BLK_QUOTE, 0, blk_start, ctx.db.len - blk_start, NULL, 0);
			i = next_i;
			continue;
		}

		/* > single-line blockquote */
		if (ls + 2 <= line_end && raw[ls] == '>' && raw[ls + 1] == ' ') {
			ctx.has_non_emoji_text = true;
			parse_inline(&ctx, raw, ls + 2, line_end, 0, 0, 0, 0);
			push_block(&ctx, MD_BLK_QUOTE, 0, blk_start, ctx.db.len - blk_start, NULL, 0);
			i = next_i;
			continue;
		}

		/* -# subtext */
		if (ls + 3 <= line_end && raw[ls] == '-' && raw[ls + 1] == '#' && raw[ls + 2] == ' ') {
			ctx.has_non_emoji_text = true;
			parse_inline(&ctx, raw, ls + 3, line_end, MD_STYLE_SUBTEXT, 0, 0, 0);
			push_block(&ctx, MD_BLK_SUBTEXT, 0, blk_start, ctx.db.len - blk_start, NULL, 0);
			i = next_i;
			continue;
		}

		/* #, ##, ### headings */
		if (ls < line_end && raw[ls] == '#') {
			size_t h = 0;
			while (ls + h < line_end && raw[ls + h] == '#' && h < 4) h++;
			if (h >= 1 && h <= 3 && ls + h < line_end && raw[ls + h] == ' ') {
				ctx.has_non_emoji_text = true;
				parse_inline(&ctx, raw, ls + h + 1, line_end, 0, 0, (uint8_t)h, 0);
				push_block(&ctx, MD_BLK_HEADING, (uint8_t)h, blk_start, ctx.db.len - blk_start, NULL, 0);
				i = next_i;
				continue;
			}
		}

		/* Lists: - , * , 1. */
		size_t list_pfx = 0;
		bool ordered = false;
		if (is_list_line(raw, ls, line_end, &list_pfx, &ordered)) {
			ctx.has_non_emoji_text = true;
			if (!ordered) {
				sb_append_cstr(&ctx.db, "• ");
				parse_inline(&ctx, raw, ls + list_pfx, line_end, 0, 0, 0, 0);
			} else {
				/* Keep numeric prefix as written */
				parse_inline(&ctx, raw, ls, line_end, 0, 0, 0, 0);
			}
			push_block(&ctx, MD_BLK_LIST, ordered ? 1 : 0, blk_start, ctx.db.len - blk_start, NULL, 0);
			i = next_i;
			continue;
		}

		/* Default paragraph line */
		parse_inline(&ctx, raw, ls, line_end, 0, 0, 0, 0);
		i = next_i;
	}

	sl->display_text = ctx.db.data;
	sl->spans = ctx.spb.data;
	sl->n_spans = ctx.spb.len;
	sl->blocks = ctx.blkb.data;
	sl->n_blocks = ctx.blkb.len;
	sl->n_spoilers = ctx.n_spoilers;
	sl->n_custom_emojis = ctx.n_custom_emojis;
	sl->is_jumbo_emoji = (ctx.n_custom_emojis >= 1 && ctx.n_custom_emojis <= 3 &&
			      !ctx.has_non_emoji_text);
	sl->is_ping = ctx.is_ping;
	sl->n_invites = text_spans_extract_invites(raw, sl->invite_codes);
	return sl;
}

void text_spans_free(struct text_span_list *sl) {
	if (!sl) return;
	free(sl->display_text);
	free(sl->spans);
	free(sl->rects);
	free(sl->blocks);
	free(sl);
}

static void preview_push_char(char *out, size_t out_n, size_t *pos, char c, bool *last_sp) {
	if (*pos + 1 >= out_n) return;
	if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
		if (*pos == 0 || *last_sp) return;
		out[(*pos)++] = ' ';
		*last_sp = true;
	} else {
		out[(*pos)++] = c;
		*last_sp = false;
	}
}

static void preview_push_str(char *out, size_t out_n, size_t *pos, const char *s, size_t n, bool *last_sp) {
	for (size_t i = 0; i < n && *pos + 1 < out_n; i++)
		preview_push_char(out, out_n, pos, s[i], last_sp);
}

void text_spans_strip_preview(const char *raw, char *out, size_t out_n) {
	if (!out || out_n == 0) return;
	out[0] = '\0';
	if (!raw || !raw[0]) return;

	size_t len = strlen(raw);
	size_t i = 0, pos = 0;
	bool last_sp = true;
	bool at_line_start = true;

	while (i < len && pos + 1 < out_n) {
		char c = raw[i];
		if (c == '\n' || c == '\r') {
			preview_push_char(out, out_n, &pos, ' ', &last_sp);
			at_line_start = true;
			i++;
			continue;
		}
		if (at_line_start) {
			if (i + 4 <= len && memcmp(raw + i, ">>> ", 4) == 0) { i += 4; continue; }
			if (i + 2 <= len && raw[i] == '>' && raw[i + 1] == ' ') { i += 2; continue; }
			if (i + 3 <= len && memcmp(raw + i, "-# ", 3) == 0) { i += 3; continue; }
			if (raw[i] == '#') {
				size_t h = 0;
				while (i + h < len && raw[i + h] == '#' && h < 4) h++;
				if (h >= 1 && h <= 3 && i + h < len && raw[i + h] == ' ') {
					i += h + 1;
					continue;
				}
			}
			if (i + 3 <= len && memcmp(raw + i, "```", 3) == 0) {
				i += 3;
				while (i < len && raw[i] != '\n') i++;
				preview_push_str(out, out_n, &pos, "[code]", 6, &last_sp);
				size_t close = i;
				while (close + 3 <= len && memcmp(raw + close, "```", 3) != 0) close++;
				i = (close + 3 <= len) ? close + 3 : len;
				continue;
			}
			at_line_start = false;
		}

		/* Escaped char */
		if (c == '\\' && i + 1 < len && is_escape_char(raw[i + 1])) {
			preview_push_char(out, out_n, &pos, raw[i + 1], &last_sp);
			i += 2;
			continue;
		}

		/* Spoiler ||...|| -> [spoiler] */
		if (i + 2 < len && raw[i] == '|' && raw[i + 1] == '|') {
			size_t close = 0;
			if (find_closing_delim(raw, i + 2, len, "||", 2, false, &close)) {
				preview_push_str(out, out_n, &pos, "[spoiler]", 9, &last_sp);
				i = close + 2;
				continue;
			}
		}

		/* Masked link [label](url) -> label */
		const char *label = NULL, *url = NULL;
		size_t label_len = 0, url_len = 0, end_idx = 0;
		if (match_masked_url(raw, i, len, &label, &label_len, &url, &url_len, &end_idx)) {
			preview_push_str(out, out_n, &pos, label, label_len, &last_sp);
			i = end_idx;
			continue;
		}

		/* Suppressed URL <https://...> -> https://... */
		if (match_suppressed_url(raw, i, len, &url_len, &end_idx)) {
			preview_push_str(out, out_n, &pos, raw + i + 1, url_len, &last_sp);
			i = end_idx;
			continue;
		}

		/* Custom emoji <:name:id> -> :name: */
		char ename[64], eid[32];
		bool anim = false;
		if (parse_custom_emoji_tag(raw, i, len, &anim, ename, sizeof(ename), eid, &end_idx)) {
			preview_push_char(out, out_n, &pos, ':', &last_sp);
			preview_push_str(out, out_n, &pos, ename, strlen(ename), &last_sp);
			preview_push_char(out, out_n, &pos, ':', &last_sp);
			i = end_idx;
			continue;
		}

		/* Timestamp <t:UNIX[:style]> */
		char fmt[96];
		if (parse_timestamp_tag(raw, i, len, fmt, sizeof(fmt), NULL, 0, &end_idx)) {
			preview_push_str(out, out_n, &pos, fmt, strlen(fmt), &last_sp);
			i = end_idx;
			continue;
		}

		/* Strip formatting markers */
		if (i + 3 <= len && memcmp(raw + i, "***", 3) == 0) { i += 3; continue; }
		if (i + 2 <= len && (memcmp(raw + i, "**", 2) == 0 || memcmp(raw + i, "__", 2) == 0 ||
				     memcmp(raw + i, "~~", 2) == 0)) {
			i += 2;
			continue;
		}
		if (c == '*' || c == '`') { i++; continue; }
		if (c == '_' && (i == 0 || !is_word_char((unsigned char)raw[i - 1]) ||
				 i + 1 == len || !is_word_char((unsigned char)raw[i + 1]))) {
			i++;
			continue;
		}

		preview_push_char(out, out_n, &pos, c, &last_sp);
		i++;
	}

	while (pos > 0 && out[pos - 1] == ' ') pos--;
	out[pos] = '\0';
}
