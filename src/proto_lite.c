#include "proto_lite.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

static int b64_val(unsigned char c) {
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a' + 26;
	if (c >= '0' && c <= '9') return c - '0' + 52;
	if (c == '+' || c == '-') return 62;
	if (c == '/' || c == '_') return 63;
	return -1;
}

int proto_b64_decode(const char *b64, size_t b64_len, uint8_t *out, size_t out_cap) {
	if (!b64 || !out) return -1;

	size_t pos = 0;
	uint32_t acc = 0;
	int bits = 0;
	int qlen = 0;
	int pad_count = 0;

	for (size_t i = 0; i < b64_len; i++) {
		unsigned char c = (unsigned char)b64[i];
		if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v')
			continue;
		if (c == '=') {
			pad_count++;
			if (pad_count > 2) return -1;
			continue;
		}
		if (pad_count > 0) return -1;

		int v = b64_val(c);
		if (v < 0) return -1;

		acc = (acc << 6) | (uint32_t)v;
		bits += 6;
		qlen = (qlen + 1) & 3;
		if (bits >= 8) {
			bits -= 8;
			if (pos >= out_cap) return -1;
			out[pos++] = (uint8_t)((acc >> bits) & 0xFFu);
		}
	}

	if (qlen == 1) return -1;
	if (pad_count == 1 && qlen != 3) return -1;
	if (pad_count == 2 && qlen != 2) return -1;
	if (pos > (size_t)INT_MAX) return -1;
	return (int)pos;
}

static int read_varint(const uint8_t *buf, size_t end, size_t *pos, uint64_t *out) {
	if (*pos >= end) return 0;
	uint64_t val = 0;
	for (unsigned i = 0; i < 10; i++) {
		if (*pos >= end) return 0;
		uint8_t b = buf[(*pos)++];
		if (i == 9 && b > 1) return 0;
		val |= (uint64_t)(b & 0x7Fu) << (i * 7);
		if ((b & 0x80u) == 0) {
			*out = val;
			return 1;
		}
	}
	return 0;
}

static int read_fixed64(const uint8_t *buf, size_t end, size_t *pos, uint64_t *out) {
	if (*pos > end || end - *pos < 8) return 0;
	const uint8_t *p = buf + *pos;
	*out = (uint64_t)p[0] |
	       ((uint64_t)p[1] << 8) |
	       ((uint64_t)p[2] << 16) |
	       ((uint64_t)p[3] << 24) |
	       ((uint64_t)p[4] << 32) |
	       ((uint64_t)p[5] << 40) |
	       ((uint64_t)p[6] << 48) |
	       ((uint64_t)p[7] << 56);
	*pos += 8;
	return 1;
}

static int read_len_delim(const uint8_t *buf, size_t end, size_t *pos,
			  const uint8_t **sub, size_t *sub_len) {
	uint64_t len = 0;
	if (!read_varint(buf, end, pos, &len)) return 0;
	if (*pos > end || len > (uint64_t)(end - *pos)) return 0;
	*sub = buf + *pos;
	*sub_len = (size_t)len;
	*pos += (size_t)len;
	return 1;
}

static int skip_field(const uint8_t *buf, size_t end, size_t *pos, uint32_t wt) {
	uint64_t dummy = 0;
	const uint8_t *sub = NULL;
	size_t sub_len = 0;

	switch (wt) {
	case 0:
		return read_varint(buf, end, pos, &dummy);
	case 1:
		if (*pos > end || end - *pos < 8) return 0;
		*pos += 8;
		return 1;
	case 2:
		return read_len_delim(buf, end, pos, &sub, &sub_len);
	case 5:
		if (*pos > end || end - *pos < 4) return 0;
		*pos += 4;
		return 1;
	default:
		return 0;
	}
}

static int decode_b64_alloc(const char *b64, uint8_t **out_buf, size_t *out_len) {
	if (!b64 || !*b64) return 0;
	size_t len = strlen(b64);
	if (len > SIZE_MAX / 4) return 0;
	size_t cap = (len / 4) * 3 + 3;
	uint8_t *buf = malloc(cap);
	if (!buf) return 0;
	int n = proto_b64_decode(b64, len, buf, cap);
	if (n < 0) {
		free(buf);
		return 0;
	}
	*out_buf = buf;
	*out_len = (size_t)n;
	return 1;
}

static void append_unique_id(uint64_t *arr, int *count, int max_ids, uint64_t id) {
	if (id == 0 || *count >= max_ids) return;
	for (int i = 0; i < *count; i++) {
		if (arr[i] == id) return;
	}
	arr[(*count)++] = id;
}

static int parse_id_field(const uint8_t *buf, size_t end, size_t *pos, uint32_t wt,
			  uint64_t *out, int *count, int max_ids) {
	if (wt == 2) {
		const uint8_t *sub = NULL;
		size_t sub_len = 0;
		if (!read_len_delim(buf, end, pos, &sub, &sub_len)) return 0;
		size_t p = 0;
		while (sub_len - p >= 8) {
			uint64_t id = 0;
			if (!read_fixed64(sub, sub_len, &p, &id)) return 0;
			append_unique_id(out, count, max_ids, id);
		}
		return 1;
	}
	if (wt == 1) {
		uint64_t id = 0;
		if (!read_fixed64(buf, end, pos, &id)) return 0;
		append_unique_id(out, count, max_ids, id);
		return 1;
	}
	if (wt == 0) {
		uint64_t id = 0;
		if (!read_varint(buf, end, pos, &id)) return 0;
		append_unique_id(out, count, max_ids, id);
		return 1;
	}
	return skip_field(buf, end, pos, wt);
}

static void parse_guild_folder(const uint8_t *buf, size_t end,
			       uint64_t *out, int *count, int max_ids) {
	size_t pos = 0;
	while (pos < end) {
		uint64_t tag = 0;
		if (!read_varint(buf, end, &pos, &tag)) break;
		uint64_t field = tag >> 3;
		uint32_t wt = (uint32_t)(tag & 7u);
		if (field == 0) break;
		if (field == 1) {
			if (!parse_id_field(buf, end, &pos, wt, out, count, max_ids)) break;
		} else {
			if (!skip_field(buf, end, &pos, wt)) break;
		}
	}
}

static void parse_guild_folders(const uint8_t *buf, size_t end,
				uint64_t *out, int *n_out, int max_ids,
				uint64_t **positions, int *n_pos) {
	size_t pos = 0;
	while (pos < end) {
		uint64_t tag = 0;
		if (!read_varint(buf, end, &pos, &tag)) break;
		uint64_t field = tag >> 3;
		uint32_t wt = (uint32_t)(tag & 7u);
		if (field == 0) break;
		if (field == 1 && wt == 2) {
			const uint8_t *sub = NULL;
			size_t sub_len = 0;
			if (!read_len_delim(buf, end, &pos, &sub, &sub_len)) break;
			parse_guild_folder(sub, sub_len, out, n_out, max_ids);
		} else if (field == 2) {
			if (!*positions)
				*positions = malloc((size_t)max_ids * sizeof(uint64_t));
			if (*positions) {
				if (!parse_id_field(buf, end, &pos, wt, *positions, n_pos, max_ids))
					break;
			} else {
				if (!skip_field(buf, end, &pos, wt)) break;
			}
		} else {
			if (!skip_field(buf, end, &pos, wt)) break;
		}
	}
}

int proto_decode_guild_folders(const char *b64, uint64_t *out_guild_ids, int max_ids) {
	if (!b64 || !out_guild_ids || max_ids <= 0) return 0;

	uint8_t *buf = NULL;
	size_t len = 0;
	if (!decode_b64_alloc(b64, &buf, &len)) return 0;

	int n_out = 0;
	uint64_t *positions = NULL;
	int n_pos = 0;

	size_t pos = 0;
	while (pos < len) {
		uint64_t tag = 0;
		if (!read_varint(buf, len, &pos, &tag)) break;
		uint64_t field = tag >> 3;
		uint32_t wt = (uint32_t)(tag & 7u);
		if (field == 0) break;
		if (field == 14 && wt == 2) {
			const uint8_t *sub = NULL;
			size_t sub_len = 0;
			if (!read_len_delim(buf, len, &pos, &sub, &sub_len)) break;
			parse_guild_folders(sub, sub_len, out_guild_ids, &n_out, max_ids,
					    &positions, &n_pos);
		} else {
			if (!skip_field(buf, len, &pos, wt)) break;
		}
	}

	free(buf);
	if (n_out == 0 && n_pos > 0) {
		memcpy(out_guild_ids, positions, (size_t)n_pos * sizeof(uint64_t));
		n_out = n_pos;
	}
	free(positions);
	return n_out;
}

static void copy_proto_str(char *dst, size_t dst_cap, const uint8_t *src, size_t src_len) {
	if (!dst || dst_cap == 0) return;
	size_t n = src_len < dst_cap - 1 ? src_len : dst_cap - 1;
	if (n > 0) memcpy(dst, src, n);
	dst[n] = '\0';
}

static void parse_fav_gif_value(const uint8_t *buf, size_t end, struct proto_fav_gif *g) {
	size_t pos = 0;
	while (pos < end) {
		uint64_t tag = 0;
		if (!read_varint(buf, end, &pos, &tag)) break;
		uint64_t field = tag >> 3;
		uint32_t wt = (uint32_t)(tag & 7u);
		if (field == 0) break;

		if (field == 1 && wt == 0) {
			uint64_t v = 0;
			if (!read_varint(buf, end, &pos, &v)) break;
			g->format = (int)v;
		} else if (field == 2 && wt == 2) {
			const uint8_t *s = NULL;
			size_t slen = 0;
			if (!read_len_delim(buf, end, &pos, &s, &slen)) break;
			copy_proto_str(g->src, sizeof(g->src), s, slen);
		} else if (field == 3 && wt == 0) {
			uint64_t v = 0;
			if (!read_varint(buf, end, &pos, &v)) break;
			g->width = (int)v;
		} else if (field == 4 && wt == 0) {
			uint64_t v = 0;
			if (!read_varint(buf, end, &pos, &v)) break;
			g->height = (int)v;
		} else if (field == 5 && wt == 0) {
			uint64_t v = 0;
			if (!read_varint(buf, end, &pos, &v)) break;
			g->order = (uint32_t)v;
		} else {
			if (!skip_field(buf, end, &pos, wt)) break;
		}
	}
}

static int parse_fav_gif_entry(const uint8_t *buf, size_t end, struct proto_fav_gif *g) {
	memset(g, 0, sizeof(*g));
	size_t pos = 0;
	while (pos < end) {
		uint64_t tag = 0;
		if (!read_varint(buf, end, &pos, &tag)) break;
		uint64_t field = tag >> 3;
		uint32_t wt = (uint32_t)(tag & 7u);
		if (field == 0) break;

		if (field == 1 && wt == 2) {
			const uint8_t *s = NULL;
			size_t slen = 0;
			if (!read_len_delim(buf, end, &pos, &s, &slen)) break;
			copy_proto_str(g->url, sizeof(g->url), s, slen);
		} else if (field == 2 && wt == 2) {
			const uint8_t *sub = NULL;
			size_t sub_len = 0;
			if (!read_len_delim(buf, end, &pos, &sub, &sub_len)) break;
			parse_fav_gif_value(sub, sub_len, g);
		} else {
			if (!skip_field(buf, end, &pos, wt)) break;
		}
	}
	return g->url[0] != '\0';
}

struct fav_gif_vec {
	struct proto_fav_gif *data;
	size_t len;
	size_t cap;
};

static void fav_gif_vec_upsert(struct fav_gif_vec *v, const struct proto_fav_gif *entry) {
	for (size_t i = 0; i < v->len; i++) {
		if (strcmp(v->data[i].url, entry->url) == 0) {
			v->data[i] = *entry;
			return;
		}
	}
	if (v->len == v->cap) {
		if (v->cap >= 4096) return;
		size_t ncap = v->cap ? v->cap * 2 : 16;
		if (ncap > 4096) ncap = 4096;
		struct proto_fav_gif *nd = realloc(v->data, ncap * sizeof(*nd));
		if (!nd) return;
		v->data = nd;
		v->cap = ncap;
	}
	v->data[v->len++] = *entry;
}

static void parse_fav_gifs_msg(const uint8_t *buf, size_t end, struct fav_gif_vec *vec) {
	size_t pos = 0;
	while (pos < end) {
		uint64_t tag = 0;
		if (!read_varint(buf, end, &pos, &tag)) break;
		uint64_t field = tag >> 3;
		uint32_t wt = (uint32_t)(tag & 7u);
		if (field == 0) break;

		if (field == 1 && wt == 2) {
			const uint8_t *sub = NULL;
			size_t sub_len = 0;
			if (!read_len_delim(buf, end, &pos, &sub, &sub_len)) break;
			struct proto_fav_gif entry;
			if (parse_fav_gif_entry(sub, sub_len, &entry))
				fav_gif_vec_upsert(vec, &entry);
		} else {
			if (!skip_field(buf, end, &pos, wt)) break;
		}
	}
}

static int cmp_fav_gif(const void *pa, const void *pb) {
	const struct proto_fav_gif *a = (const struct proto_fav_gif *)pa;
	const struct proto_fav_gif *b = (const struct proto_fav_gif *)pb;
	if (a->order != b->order) return a->order > b->order ? -1 : 1;
	return strcmp(a->url, b->url);
}

int proto_decode_favorite_gifs(const char *b64, struct proto_fav_gif *out_gifs, int max_gifs) {
	if (!b64 || !out_gifs || max_gifs <= 0) return 0;

	uint8_t *buf = NULL;
	size_t len = 0;
	if (!decode_b64_alloc(b64, &buf, &len)) return 0;

	struct fav_gif_vec vec = {0};
	size_t pos = 0;
	while (pos < len) {
		uint64_t tag = 0;
		if (!read_varint(buf, len, &pos, &tag)) break;
		uint64_t field = tag >> 3;
		uint32_t wt = (uint32_t)(tag & 7u);
		if (field == 0) break;

		if (field == 2 && wt == 2) {
			const uint8_t *sub = NULL;
			size_t sub_len = 0;
			if (!read_len_delim(buf, len, &pos, &sub, &sub_len)) break;
			parse_fav_gifs_msg(sub, sub_len, &vec);
		} else {
			if (!skip_field(buf, len, &pos, wt)) break;
		}
	}

	free(buf);
	if (vec.len == 0) {
		free(vec.data);
		return 0;
	}

	qsort(vec.data, vec.len, sizeof(*vec.data), cmp_fav_gif);
	int n_out = vec.len < (size_t)max_gifs ? (int)vec.len : max_gifs;
	memcpy(out_gifs, vec.data, (size_t)n_out * sizeof(*out_gifs));
	free(vec.data);
	return n_out;
}
