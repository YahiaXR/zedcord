#ifndef ZTD_PROTO_LITE_H
#define ZTD_PROTO_LITE_H

#include <stddef.h>
#include <stdint.h>

struct proto_fav_gif {
	char url[512];
	char src[512];
	int format;
	int width;
	int height;
	uint32_t order;
};

int proto_b64_decode(const char *b64, size_t b64_len, uint8_t *out, size_t out_cap);
int proto_decode_guild_folders(const char *b64, uint64_t *out_guild_ids, int max_ids);
int proto_decode_favorite_gifs(const char *b64, struct proto_fav_gif *out_gifs, int max_gifs);

#endif
