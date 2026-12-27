#ifndef ZTD_FAKE_NITRO_H
#define ZTD_FAKE_NITRO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ztd_app_state App;
typedef struct ztd_store Store;

typedef struct {
	bool enabled;
	bool fake_emojis;
	bool fake_stickers;
	bool hyperlinks;
	bool render_inline;
	int emoji_size; /* 32, 48, or 64 */
} FakeNitroConfig;

typedef uint64_t (*fake_nitro_emoji_guild_fn)(uint64_t emoji_id, void *ud);

void fake_nitro_defaults(FakeNitroConfig *cfg);
void fake_nitro_load(Store *s, FakeNitroConfig *cfg);
void fake_nitro_save(Store *s, const FakeNitroConfig *cfg);
bool fake_nitro_is_active(const App *app);
bool fake_nitro_can_send_emoji_native(const App *app, uint64_t current_guild_id,
	uint64_t emoji_guild_id, bool animated);
bool fake_nitro_can_send_sticker_native(const App *app, uint64_t current_guild_id,
	uint64_t sticker_guild_id, int format_type);
void fake_nitro_rewrite_message_ex(const App *app, uint64_t channel_id, uint64_t guild_id,
	const char *in_text, char *out_text, size_t out_sz,
	fake_nitro_emoji_guild_fn lookup_fn, void *ud);
void fake_nitro_rewrite_message(const App *app, uint64_t channel_id, uint64_t guild_id,
	const char *in_text, char *out_text, size_t out_sz);
void fake_nitro_build_sticker_url(const FakeNitroConfig *cfg, uint64_t sticker_id,
	int format_type, const char *name, char *out_url, size_t out_sz);
bool fake_nitro_parse_media_url(const char *url, bool *is_sticker, uint64_t *id_out,
	bool *animated_out, int *size_out);

#endif
