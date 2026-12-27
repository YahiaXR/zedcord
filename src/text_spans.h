#ifndef ZTD_TEXT_SPANS_H
#define ZTD_TEXT_SPANS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MD_STYLE_BOLD      (1u << 0)
#define MD_STYLE_ITALIC    (1u << 1)
#define MD_STYLE_UNDERLINE (1u << 2)
#define MD_STYLE_STRIKE    (1u << 3)
#define MD_STYLE_CODE      (1u << 4)
#define MD_STYLE_SPOILER   (1u << 5)
#define MD_STYLE_SUBTEXT   (1u << 6)

enum span_kind {
	SPAN_TEXT = 0,
	SPAN_URL = 1,
	SPAN_MASKED_URL = 2,
	SPAN_MENTION_EVERYONE = 3,
	SPAN_MENTION_HERE = 4,
	SPAN_MENTION_USER = 5,
	SPAN_MENTION_ROLE = 6,
	SPAN_MENTION_CHANNEL = 7,
	SPAN_SPOILER = 8,
	SPAN_TIMESTAMP = 9,
	SPAN_CUSTOM_EMOJI = 10,
	SPAN_CODE_INLINE = 11,
};

enum md_block_kind {
	MD_BLK_PARA = 0,
	MD_BLK_CODE = 1,
	MD_BLK_QUOTE = 2,
	MD_BLK_HEADING = 3,
	MD_BLK_LIST = 4,
	MD_BLK_SUBTEXT = 5,
};

struct md_block {
	enum md_block_kind kind;
	uint8_t level;
	uint16_t start_byte;
	uint16_t len_byte;
	uint16_t _pad;
	char lang[32];
};

struct text_span {
	uint16_t start_byte;
	uint16_t len_byte;
	uint8_t kind;
	uint8_t has_color;
	uint8_t style_mask;
	uint8_t spoiler_idx;
	uint8_t emoji_animated;
	uint8_t heading_level;
	uint16_t _pad;
	uint32_t color_rgb;
	char target[256];
};

struct text_span_rect {
	float x, y, w, h;
	uint16_t span_idx;
	uint8_t kind;
	uint8_t _pad;
};

struct text_span_list {
	char *display_text;
	struct text_span *spans;
	int n_spans;
	struct text_span_rect *rects;
	int n_rects;
	struct md_block *blocks;
	int n_blocks;
	int n_spoilers;
	int n_custom_emojis;
	bool is_jumbo_emoji;
	int n_invites;
	char invite_codes[3][32];
	bool is_ping;
};

struct text_span_resolver {
	const char *self_user_id;
	const char *guild_id;
	bool (*resolve_user)(const char *uid, char *out, size_t n, void *ud);
	bool (*resolve_role)(const char *gid, const char *rid, char *out, size_t n, uint32_t *col_out, void *ud);
	bool (*resolve_channel)(const char *cid, char *out, size_t n, void *ud);
	void *ud;
};

struct text_span_list *text_spans_tokenize(const char *raw, const struct text_span_resolver *res);
void text_spans_free(struct text_span_list *sl);
void text_spans_strip_preview(const char *raw, char *out, size_t out_n);
int text_spans_extract_invites(const char *raw, char out_codes[3][32]);

#endif
