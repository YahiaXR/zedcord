#ifndef ZTD_UI_EMBED_H
#define ZTD_UI_EMBED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ZTD_MSG_MAX_EMBEDS 10
#define ZTD_EMBED_MAX_FIELDS 12

struct ztd_shaped_run;
struct text_span_list;
struct text_span_resolver;

enum invite_state {
	INVITE_LOADING = 0,
	INVITE_VALID = 1,
	INVITE_INVALID = 2,
	INVITE_JOINING = 3,
	INVITE_JOINED = 4,
	INVITE_CAPTCHA_REQUIRED = 5,
};

struct invite_card_data {
	char code[32];
	enum invite_state state;
	bool is_group_dm;
	char guild_id[32];
	char guild_name[128];
	char guild_icon[96];
	char channel_id[32];
	char channel_name[128];
	int approx_online;
	int approx_members;
	uint64_t updated_ms;
};

struct invite_card_layout {
	double x, y, w, h;
	double icon_x, icon_y, icon_sz;
	double btn_x, btn_y, btn_w, btn_h;
};

struct ztd_embed_field {
	char name[128];
	char value[512];
	bool is_inline;
	double col_x, col_y, col_w, col_h;
	struct ztd_shaped_run *name_run;
	struct ztd_shaped_run *val_run;
};

struct ztd_embed {
	char type[24];
	uint32_t color;
	bool has_color;
	bool is_frameless_media;
	char provider_name[96];
	char author_name[96];
	char author_url[256];
	char author_icon[256];
	char title[256];
	char url[512];
	char description[2048];
	char thumb_url[512];
	int thumb_w, thumb_h;
	char img_url[512];
	int img_w, img_h;
	char video_url[512];
	int video_w, video_h;
	int decoded_w, decoded_h;
	char footer_text[160];
	char footer_icon[256];
	char timestamp[40];
	int n_fields;
	struct ztd_embed_field *fields;
	double card_w, card_h;
	double media_w, media_h;
	double media_x_off, media_y_off;
	double thumb_draw_w, thumb_draw_h;
	double title_y_off, desc_y_off, fields_y_off, footer_y_off;
	double layout_max_w;
	struct text_span_list *desc_spans;
	struct ztd_shaped_run *title_run;
	struct ztd_shaped_run *desc_run;
};

int ui_embed_parse_json(const char *json, struct ztd_embed **out_embeds);
void ui_embed_free_array(struct ztd_embed *embeds, int count);
double ui_embed_layout_all(struct ztd_embed *embeds, int count, double max_w, int scale,
	const struct text_span_resolver *res);
bool ui_embed_should_hide_content(const char *content, const struct ztd_embed *embeds, int count);
void ui_embed_render_all(const struct ztd_embed *embeds, int count, double x, double y, double max_w,
	bool outgoing_bubble, uint64_t now_ms, bool *has_anim_out);
bool ui_embed_hit_test(const struct ztd_embed *embeds, int count, double x, double y, double max_w,
	double tap_x, double tap_y, char *out_url, size_t url_n, int *out_media_idx, bool *out_is_video);
bool ui_embed_is_gifv(const struct ztd_embed *e);
bool ui_embed_is_video(const struct ztd_embed *e);
bool ui_embed_is_image(const struct ztd_embed *e);

double ui_invite_cards_measure(int n_codes, double max_w);
void ui_invite_card_layout(double x, double y, double max_w, struct invite_card_layout *out);
void ui_invite_cards_render(const char codes[3][32], int n_codes, double x, double y, double max_w,
	bool outgoing_bubble);
bool ui_invite_cards_hit_test(const char codes[3][32], int n_codes, double x, double y, double max_w,
	double tap_x, double tap_y, char *code_out, size_t code_n, bool *btn_hit_out);

#endif
