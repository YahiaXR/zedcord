#include "ztdiscord.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int sanitize_emoji_size(int sz) {
	if (sz == 32 || sz == 48 || sz == 64) return sz;
	return 48;
}

static void load_bool_kv(const char *key, bool *out) {
	char buf[16];
	if (store_get_kv(key, buf, sizeof(buf)) && buf[0]) {
		*out = (buf[0] != '0');
	}
}

void fake_nitro_defaults(FakeNitroConfig *cfg) {
	if (!cfg) return;
	cfg->enabled = true;
	cfg->fake_emojis = true;
	cfg->fake_stickers = true;
	cfg->hyperlinks = true;
	cfg->render_inline = true;
	cfg->emoji_size = 48;
}

void fake_nitro_load(Store *s, FakeNitroConfig *cfg) {
	(void)s;
	if (!cfg) return;
	fake_nitro_defaults(cfg);
	load_bool_kv("fake_nitro.enabled", &cfg->enabled);
	load_bool_kv("fake_nitro.fake_emojis", &cfg->fake_emojis);
	load_bool_kv("fake_nitro.fake_stickers", &cfg->fake_stickers);
	load_bool_kv("fake_nitro.hyperlinks", &cfg->hyperlinks);
	load_bool_kv("fake_nitro.render_inline", &cfg->render_inline);
	char buf[16];
	if (store_get_kv("fake_nitro.emoji_size", buf, sizeof(buf)) && buf[0]) {
		cfg->emoji_size = sanitize_emoji_size((int)strtol(buf, NULL, 10));
	}
}

void fake_nitro_save(Store *s, const FakeNitroConfig *cfg) {
	(void)s;
	if (!cfg) return;
	store_set_kv("fake_nitro.enabled", cfg->enabled ? "1" : "0");
	store_set_kv("fake_nitro.fake_emojis", cfg->fake_emojis ? "1" : "0");
	store_set_kv("fake_nitro.fake_stickers", cfg->fake_stickers ? "1" : "0");
	store_set_kv("fake_nitro.hyperlinks", cfg->hyperlinks ? "1" : "0");
	store_set_kv("fake_nitro.render_inline", cfg->render_inline ? "1" : "0");
	char sz_buf[16];
	snprintf(sz_buf, sizeof(sz_buf), "%d", sanitize_emoji_size(cfg->emoji_size));
	store_set_kv("fake_nitro.emoji_size", sz_buf);
}

bool fake_nitro_is_active(const App *app) {
	return app && app->fake_nitro.enabled;
}

bool fake_nitro_can_send_emoji_native(const App *app, uint64_t current_guild_id,
	uint64_t emoji_guild_id, bool animated) {
	if (app && app->self_premium_type >= 2) return true;
	if (!animated && current_guild_id != 0 && emoji_guild_id == current_guild_id) return true;
	return false;
}

bool fake_nitro_can_send_sticker_native(const App *app, uint64_t current_guild_id,
	uint64_t sticker_guild_id, int format_type) {
	(void)format_type;
	if (app && app->self_premium_type >= 2) return true;
	if (current_guild_id != 0 && sticker_guild_id == current_guild_id) return true;
	return false;
}

static uint64_t store_emoji_lookup(uint64_t emoji_id, void *ud) {
	(void)ud;
	return store_get_emoji_guild_id(emoji_id);
}

static size_t safe_utf8_prefix_len(const char *s, size_t max_bytes) {
	if (max_bytes == 0) return 0;
	size_t n = max_bytes;
	while (n > 0 && ((unsigned char)s[n] & 0xC0u) == 0x80u) {
		n--;
	}
	return n;
}

static void copy_safe_trunc(const char *in, char *out, size_t out_sz) {
	if (!out || out_sz == 0) return;
	if (!in) {
		out[0] = '\0';
		return;
	}
	size_t in_len = strlen(in);
	size_t cap = out_sz - 1;
	size_t n = (in_len <= cap) ? in_len : safe_utf8_prefix_len(in, cap);
	if (n > 0) memcpy(out, in, n);
	out[n] = '\0';
}

static bool is_emoji_name_char(unsigned char c) {
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
	       (c >= '0' && c <= '9') || c == '_';
}

static bool match_emoji_tag(const char *s, size_t len, size_t pos,
	bool *anim_out, char *name_out, size_t name_sz, uint64_t *id_out, size_t *end_out) {
	if (pos + 6 > len || s[pos] != '<') return false;
	size_t p = pos + 1;
	bool anim = false;
	if (s[p] == 'a' && p + 1 < len && s[p + 1] == ':') {
		anim = true;
		p += 2;
	} else if (s[p] == ':') {
		p += 1;
	} else {
		return false;
	}
	size_t name_start = p;
	while (p < len && is_emoji_name_char((unsigned char)s[p])) p++;
	size_t name_len = p - name_start;
	if (name_len < 1 || name_len > 63 || p >= len || s[p] != ':') return false;
	p++;
	size_t id_start = p;
	while (p < len && s[p] >= '0' && s[p] <= '9') p++;
	size_t id_len = p - id_start;
	if (id_len < 1 || id_len > 22 || p >= len || s[p] != '>') return false;
	uint64_t id = 0;
	for (size_t i = id_start; i < p; i++) {
		uint64_t d = (uint64_t)(s[i] - '0');
		if (id > (UINT64_MAX - d) / 10u) return false;
		id = id * 10u + d;
	}
	if (id == 0) return false;
	if (anim_out) *anim_out = anim;
	if (name_out && name_sz > 0) {
		size_t cn = (name_len < name_sz - 1) ? name_len : (name_sz - 1);
		memcpy(name_out, s + name_start, cn);
		name_out[cn] = '\0';
	}
	if (id_out) *id_out = id;
	if (end_out) *end_out = p + 1;
	return true;
}

static bool match_code_span_or_block(const char *s, size_t len, size_t pos, size_t *end_out) {
	if (pos >= len || s[pos] != '`') return false;
	size_t ticks = 0;
	while (pos + ticks < len && s[pos + ticks] == '`') ticks++;
	size_t p = pos + ticks;
	if (ticks >= 3) {
		while (p < len) {
			if (s[p] == '`') {
				size_t run = 0;
				while (p + run < len && s[p + run] == '`') run++;
				p += run;
				if (run >= ticks) {
					if (end_out) *end_out = p;
					return true;
				}
			} else {
				p++;
			}
		}
		if (end_out) *end_out = len;
		return true;
	}
	while (p < len) {
		if (s[p] == '`') {
			size_t run = 0;
			while (p + run < len && s[p + run] == '`') run++;
			p += run;
			if (run == ticks) {
				if (end_out) *end_out = p;
				return true;
			}
		} else {
			p++;
		}
	}
	return false;
}

static bool append_bytes_safe(char *out, size_t out_sz, size_t *out_len, const char *src, size_t n) {
	if (*out_len + n >= out_sz) return false;
	if (n > 0) memcpy(out + *out_len, src, n);
	*out_len += n;
	out[*out_len] = '\0';
	return true;
}

void fake_nitro_rewrite_message_ex(const App *app, uint64_t channel_id, uint64_t guild_id,
	const char *in_text, char *out_text, size_t out_sz,
	fake_nitro_emoji_guild_fn lookup_fn, void *ud) {
	(void)channel_id;
	if (!out_text || out_sz == 0) return;
	out_text[0] = '\0';
	if (!in_text) return;
	if (!app || !app->fake_nitro.enabled || !app->fake_nitro.fake_emojis) {
		copy_safe_trunc(in_text, out_text, out_sz);
		return;
	}

	size_t len = strlen(in_text);
	bool has_other_text = false;
	for (size_t i = 0; i < len; ) {
		size_t end_idx = 0;
		if (match_code_span_or_block(in_text, len, i, &end_idx)) {
			for (size_t j = i; j < end_idx; j++) {
				if (!isspace((unsigned char)in_text[j])) {
					has_other_text = true;
					break;
				}
			}
			i = end_idx;
			continue;
		}
		if (match_emoji_tag(in_text, len, i, NULL, NULL, 0, NULL, &end_idx)) {
			i = end_idx;
			continue;
		}
		if (!isspace((unsigned char)in_text[i])) {
			has_other_text = true;
		}
		i++;
	}

	int sz = sanitize_emoji_size(app->fake_nitro.emoji_size);
	size_t out_len = 0;
	for (size_t i = 0; i < len; ) {
		size_t end_idx = 0;
		if (match_code_span_or_block(in_text, len, i, &end_idx)) {
			size_t chunk = end_idx - i;
			if (!append_bytes_safe(out_text, out_sz, &out_len, in_text + i, chunk)) {
				size_t rem = (out_sz - 1) - out_len;
				size_t fit = safe_utf8_prefix_len(in_text + i, rem);
				append_bytes_safe(out_text, out_sz, &out_len, in_text + i, fit);
				break;
			}
			i = end_idx;
			continue;
		}

		bool anim = false;
		char ename[64];
		uint64_t eid = 0;
		if (match_emoji_tag(in_text, len, i, &anim, ename, sizeof(ename), &eid, &end_idx)) {
			uint64_t egid = lookup_fn ? lookup_fn(eid, ud) : 0;
			if (fake_nitro_can_send_emoji_native(app, guild_id, egid, anim)) {
				size_t raw_len = end_idx - i;
				if (!append_bytes_safe(out_text, out_sz, &out_len, in_text + i, raw_len)) break;
				i = end_idx;
				continue;
			}

			char url[256];
			int ulen = snprintf(url, sizeof(url),
				"https://cdn.discordapp.com/emojis/%llu.%s?size=%d&quality=lossless&name=%s",
				(unsigned long long)eid, anim ? "gif" : "webp", sz, ename);
			if (ulen < 0 || (size_t)ulen >= sizeof(url)) {
				size_t raw_len = end_idx - i;
				if (!append_bytes_safe(out_text, out_sz, &out_len, in_text + i, raw_len)) break;
				i = end_idx;
				continue;
			}

			bool need_space = (out_len > 0 && !isspace((unsigned char)out_text[out_len - 1]));
			char cand[320];
			bool emitted = false;
			if (app->fake_nitro.hyperlinks && has_other_text) {
				int clen = snprintf(cand, sizeof(cand), "%s[\xE2\x80\x8B](%s)",
					need_space ? " " : "", url);
				if (clen > 0 && (size_t)clen < sizeof(cand) &&
				    out_len + (size_t)clen <= 2000 &&
				    out_len + (size_t)clen < out_sz) {
					append_bytes_safe(out_text, out_sz, &out_len, cand, (size_t)clen);
					emitted = true;
				}
			}
			if (!emitted) {
				int clen = snprintf(cand, sizeof(cand), "%s%s", need_space ? " " : "", url);
				if (clen > 0 && (size_t)clen < sizeof(cand) &&
				    out_len + (size_t)clen <= 2000 &&
				    out_len + (size_t)clen < out_sz) {
					append_bytes_safe(out_text, out_sz, &out_len, cand, (size_t)clen);
					emitted = true;
				}
			}
			if (!emitted) {
				size_t raw_len = end_idx - i;
				if (!append_bytes_safe(out_text, out_sz, &out_len, in_text + i, raw_len)) break;
			}
			i = end_idx;
			continue;
		}

		unsigned char ch = (unsigned char)in_text[i];
		size_t seq = 1;
		if ((ch & 0xE0u) == 0xC0u) seq = 2;
		else if ((ch & 0xF0u) == 0xE0u) seq = 3;
		else if ((ch & 0xF8u) == 0xF0u) seq = 4;
		if (i + seq > len) seq = len - i;
		if (!append_bytes_safe(out_text, out_sz, &out_len, in_text + i, seq)) break;
		i += seq;
	}
}

void fake_nitro_rewrite_message(const App *app, uint64_t channel_id, uint64_t guild_id,
	const char *in_text, char *out_text, size_t out_sz) {
	fake_nitro_rewrite_message_ex(app, channel_id, guild_id, in_text, out_text, out_sz,
		store_emoji_lookup, NULL);
}

void fake_nitro_build_sticker_url(const FakeNitroConfig *cfg, uint64_t sticker_id,
	int format_type, const char *name, char *out_url, size_t out_sz) {
	(void)cfg;
	(void)name;
	if (!out_url || out_sz == 0) return;
	const char *ext = (format_type == 4) ? "gif" : "png";
	snprintf(out_url, out_sz, "https://media.discordapp.net/stickers/%llu.%s?size=160",
		(unsigned long long)sticker_id, ext);
}

static bool starts_with_lit(const char *s, const char *prefix, const char **rest) {
	size_t n = strlen(prefix);
	if (strncmp(s, prefix, n) != 0) return false;
	*rest = s + n;
	return true;
}

bool fake_nitro_parse_media_url(const char *url, bool *is_sticker, uint64_t *id_out,
	bool *animated_out, int *size_out) {
	if (!url || !url[0]) return false;
	const char *p = NULL;
	bool stk = false;
	if (starts_with_lit(url, "https://cdn.discordapp.com/emojis/", &p)) {
		stk = false;
	} else if (starts_with_lit(url, "https://media.discordapp.net/stickers/", &p) ||
		   starts_with_lit(url, "https://cdn.discordapp.com/stickers/", &p)) {
		stk = true;
	} else {
		return false;
	}

	const char *id_start = p;
	while (*p >= '0' && *p <= '9') p++;
	size_t id_len = (size_t)(p - id_start);
	if (id_len < 1 || id_len > 22 || *p != '.') return false;
	uint64_t id = 0;
	for (const char *d = id_start; d < p; d++) {
		uint64_t v = (uint64_t)(*d - '0');
		if (id > (UINT64_MAX - v) / 10u) return false;
		id = id * 10u + v;
	}
	if (id == 0) return false;

	p++;
	bool anim = false;
	if (starts_with_lit(p, "gif", &p)) {
		anim = true;
	} else if (starts_with_lit(p, "webp", &p)) {
		anim = false;
	} else if (starts_with_lit(p, "png", &p)) {
		anim = false;
	} else {
		return false;
	}

	int parsed_size = 0;
	if (*p == '?') {
		p++;
		while (*p && !isspace((unsigned char)*p) && *p != '>' && *p != ')') {
			const char *k = p;
			while (*p && *p != '=' && *p != '&' && !isspace((unsigned char)*p) && *p != '>' && *p != ')') p++;
			size_t klen = (size_t)(p - k);
			if (*p == '=') {
				p++;
				const char *val = p;
				while (*p && *p != '&' && !isspace((unsigned char)*p) && *p != '>' && *p != ')') p++;
				size_t vlen = (size_t)(p - val);
				if (klen == 8 && strncmp(k, "animated", 8) == 0 &&
				    vlen == 4 && strncmp(val, "true", 4) == 0) {
					anim = true;
				} else if (klen == 4 && strncmp(k, "size", 4) == 0 && vlen > 0) {
					int sv = 0;
					bool digits = true;
					for (size_t j = 0; j < vlen; j++) {
						if (val[j] < '0' || val[j] > '9') { digits = false; break; }
						if (sv < 100000) sv = sv * 10 + (val[j] - '0');
					}
					if (digits && sv > 0) parsed_size = sv;
				}
			}
			if (*p == '&') p++;
		}
	}
	if (*p != '\0' && !isspace((unsigned char)*p) && *p != '>' && *p != ')') {
		return false;
	}

	if (is_sticker) *is_sticker = stk;
	if (id_out) *id_out = id;
	if (animated_out) *animated_out = anim;
	if (size_out) *size_out = parsed_size;
	return true;
}
