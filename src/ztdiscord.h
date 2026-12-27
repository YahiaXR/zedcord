#ifndef ZTDISCORD_H
#define ZTDISCORD_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include "zedcord_platform.h"
#include "zrnmetrocore.h"
#include "perf.h"
#include "gpu_batch.h"
#include "gpu_text.h"
#include "input_resampler.h"
#include "wp81_anim.h"
#include "proto_lite.h"
#include "text_spans.h"
#include "ui_bar_metrics.h"
#include "ui_file_picker.h"
#include "ui_pivot_nav.h"
#include "ui_embed.h"
#include "ui_picker.h"
#include "ui_profile_card.h"
#include "wp81_icons.h"
#include "media.h"
#include "fake_nitro.h"

#define ZTD_BOTTOM_BAR_H 60.0
#define ZTD_COMPOSER_H 61.0
#define ZTD_CHAT_HDR_H 60.0
#define ZTD_MAX_MSG_TEXT 2048
#define ZTD_MAX_COMPOSER 1024
#define ZTD_MAX_PENDING_UPLOADS 10
#define ZTD_MSG_FLAG_VOICE (1 << 13)
#define ZTD_STICKER_PX 160

#define ZTD_WEB_UA "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"

enum ztd_gpu_page {
	GPU_PAGE_LOGIN = 0,
	GPU_PAGE_PIVOT = 1,
	GPU_PAGE_SETTINGS = 4,
	GPU_PAGE_MENTIONS = 5,
	GPU_PAGE_MEMBERS = 6,
	GPU_PAGE_MEDIA = 7,
	GPU_PAGE_FILE_PICKER = 8,
};

enum active_text_target {
	TEXT_NONE = 0,
	TEXT_CHAT_COMPOSER = 1,
	TEXT_PICKER_SEARCH = 2,
	TEXT_SETTINGS_FIELD = 3,
	TEXT_LOGIN_FIELD = 4,
};

struct ztd_guild_role {
	char id[32];
	uint64_t permissions;
	int position;
};

struct ztd_perm_overwrite {
	char id[32];
	int type; /* 0 = role, 1 = member */
	uint64_t allow;
	uint64_t deny;
};

enum ztd_action {
	ACT_NONE = 0,
	ACT_OPEN_DM,
	ACT_OPEN_GUILD,
	ACT_OPEN_CHANNEL,
	ACT_OPEN_FRIEND,
	ACT_OPEN_MENTION,
	ACT_OPEN_MENTIONS_PAGE,
	ACT_OPEN_SETTINGS_PAGE,
	ACT_OPEN_MEMBERS_PAGE,
	ACT_CHAT_BACK,
	ACT_QR_REFRESH,
	ACT_MSG_ROW,
	ACT_MENU_PICK,
	ACT_MENU_CANCEL,
	ACT_COMPOSER_FOCUS,
	ACT_COMPOSER_SEND,
	ACT_REPLY_CANCEL,
	ACT_TOGGLE_THEME,
	ACT_LOGOUT,
	ACT_SETTINGS_EDIT_PROFILE,
	ACT_SETTINGS_SAVE_PROFILE,
	ACT_SETTINGS_CANCEL_EDIT,
	ACT_SETTINGS_FIELD_NAME,
	ACT_SETTINGS_FIELD_PRONOUNS,
	ACT_SETTINGS_FIELD_BIO,
	ACT_SETTINGS_STATUS_OPEN,
	ACT_SETTINGS_STATUS_SET,
	ACT_SETTINGS_CUSTOM_STATUS_OPEN,
	ACT_SETTINGS_CUSTOM_STATUS_SAVE,
	ACT_SETTINGS_CUSTOM_STATUS_CLEAR,
	ACT_SETTINGS_CUSTOM_STATUS_FIELD,
	ACT_REACT_PILL,
	ACT_REACT_BOARD_CELL,
	ACT_ATT_OPEN,
	ACT_VOICE_TOGGLE,
	ACT_FILE_ENTRY,
	ACT_FILE_DIR_JUMP,
	ACT_FILE_CONFIRM,
	ACT_FILE_CANCEL,
	ACT_BOARD_CELL,
	ACT_BOARD_TAB,
	ACT_MEDIA_SAVE,
	ACT_MEDIA_BACK,
	ACT_MEDIA_PLAYPAUSE,
	ACT_FN_TOGGLE_MASTER,
	ACT_FN_TOGGLE_EMOJIS,
	ACT_FN_TOGGLE_STICKERS,
	ACT_FN_TOGGLE_HYPERLINKS,
	ACT_FN_TOGGLE_INLINE,
	ACT_FN_CYCLE_SIZE,
};

struct ztd_config {
	char token[256];
	char user_id[32];
	char username[96];
	char global_name[96];
	char avatar[96];
	char status[24];
	char custom_status[160];
	char bio[512];
	char pronouns[64];
	char clan_tag[16];
	char accent[32];
	char theme[16];
	char session_id[128];
	char resume_url[256];
	int64_t seq;
	int premium_type;
};

struct ztd_guild {
	char id[32];
	char name[128];
	char icon[96];
	char owner_id[32];
	int position;
	int64_t joined_at_ms;
	int sort_order;
};

struct ztd_channel {
	char id[32];
	char guild_id[32];
	char parent_id[32];
	int type;
	char name[128];
	char topic[256];
	char last_message_id[32];
	char last_msg_preview[160];
	char last_msg_author_id[32];
	int64_t last_msg_ts;
	char recipient_id[32];
	char recipient_name[96];
	char recipient_avatar[96];
	int position;
	int unread_count;
	uint32_t flags;
	int64_t updated_at;
};

struct ztd_user {
	char id[32];
	char username[96];
	char global_name[96];
	char avatar[96];
	char status[24];
	char custom_status[160];
	char dm_channel_id[32];
	char last_msg_preview[160];
	char last_msg_author_id[32];
	int64_t last_msg_ts;
	int is_friend;
};

struct ztd_reaction {
	char key[128];
	char name[64];
	char id[32];
	int animated;
	int count;
	int count_normal;
	int count_burst;
	int me;
	int me_burst;
};

struct ztd_attachment {
	char id[32];
	char filename[160];
	char content_type[96];
	char url[512];
	char proxy_url[512];
	int64_t size;
	int width;
	int height;
	double duration_secs;
	char waveform_b64[512];
};

struct ztd_sticker {
	char id[32];
	char guild_id[32];
	char name[96];
	char description[160];
	int format_type;
};

struct ztd_emoji {
	char id[32];
	char guild_id[32];
	char name[64];
	int animated;
};

struct ztd_recent_emoji {
	char key[128];
	char display[64];
	char emoji_id[32];
	int animated;
	int64_t last_used;
};

struct ztd_sticker_snap {
	_Atomic int refcnt;
	int count;
	struct ztd_sticker *items;
};

struct ztd_fav_gifs_snap {
	_Atomic int refcnt;
	int count;
	struct ztd_gif_item *items;
};

struct media_gallery_item {
	char url[512];
	char filename[160];
	bool is_video;
	double duration_secs;
};

struct ztd_gif_item {
	char title[128];
	char url[512];
	char preview_url[512];
	char poster_url[512];
	int width;
	int height;
};

struct ztd_reaction_user {
	char id[32];
	char name[96];
	char avatar[96];
};

struct ztd_pending_upload {
	char local_path[512];
	char filename[160];
	char content_type[96];
	int64_t size;
	double progress;
	bool uploading;
	bool failed;
	bool is_voice;
	double duration_secs;
	char waveform_b64[512];
	char upload_url[1024];
	char uploaded_filename[256];
};

struct ztd_message {
	char id[32];
	char channel_id[32];
	char author_id[32];
	char author_name[96];
	char author_avatar[96];
	char content[ZTD_MAX_MSG_TEXT];
	char timestamp[40];
	char edited_at[40];
	char reply_to_id[32];
	char reply_author[96];
	char reply_preview[160];
	uint64_t snowflake;
	int flags;
	uint8_t msg_type;
	int64_t call_ended_epoch;
	uint8_t call_self_participated;
	char call_duration_str[24];
	char call_ended_ts[40];
	char call_participants_json[512];
	int is_forwarded;
	char forward_ts[40];
	char attachments_json[8192];
	char stickers_json[1024];
	char reactions_json[4096];
	char embeds_json[4096];
};

struct ztd_mention {
	char id[32];
	char channel_id[32];
	char author_name[96];
	char content[256];
	char timestamp[40];
	int read;
};

struct ztd_anim {
	gpu_tex_t tex;
	int w;
	int h;
	int frame_w;
	int frame_h;
	int cols;
	int rows;
	int n_frames;
	int frame_ms[64];
	int total_ms;
};

enum ztd_auth_state {
	AUTH_IDLE = 0,
	AUTH_CONNECTING,
	AUTH_QR_READY,
	AUTH_SCANNED,
	AUTH_EXCHANGING,
	AUTH_DONE,
	AUTH_CANCELLED,
	AUTH_ERROR,
};

struct ztd_auth_snap {
	enum ztd_auth_state state;
	char url[256];
	char fingerprint[128];
	bool fingerprint_verified;
	char status[128];
	char preview_id[32];
	char preview_name[96];
	char preview_avatar[96];
	int qr_width;
	uint8_t qr_data[177 * 177];
};

struct ztd_typing {
	char channel_id[32];
	char user_id[32];
	char username[96];
	uint64_t expires_ms;
};

enum ztd_chan_state {
	CH_STATE_UNKNOWN = 0,
	CH_STATE_LOADING,
	CH_STATE_OK,
	CH_STATE_EMPTY,
	CH_STATE_FORBIDDEN,
	CH_STATE_ERROR,
};

struct ztd_app_state {
	char active_guild_id[32];
	char active_guild_name[128];
	char active_channel_id[32];
	char active_channel_title[128];
	bool active_channel_is_dm;
	bool gateway_connected;
	char gateway_status[96];
	bool force_scroll_end;
	bool log_perf;
	FakeNitroConfig fake_nitro;
	int self_premium_type;
};

extern struct ztd_app_state g_app;

struct jscan_val {
	const char *ptr;
	size_t len;
	char type;
};

const char *jscan_ws(const char *p, const char *end);
const char *jscan_skip(const char *p, const char *end);
bool jscan_obj_next(const char **p, const char *end, const char **key_out, size_t *klen_out, struct jscan_val *val_out);
bool jscan_arr_next(const char **p, const char *end, struct jscan_val *val_out);
size_t jscan_str_unescape(const struct jscan_val *v, char *out, size_t cap);
int64_t jscan_i64(const struct jscan_val *v, int64_t def);
double jscan_f64(const struct jscan_val *v, double def);
bool jscan_bool(const struct jscan_val *v, bool def);
size_t jscan_raw_copy(const struct jscan_val *v, char *out, size_t cap);
static inline bool jscan_key_eq(const char *k, size_t klen, const char *lit) {
	size_t n = 0;
	while (lit[n]) n++;
	if (klen != n) return false;
	for (size_t i = 0; i < n; i++) if (k[i] != lit[i]) return false;
	return true;
}

int platform_ensure_dir(const char *path, unsigned mode);
void platform_config_path(char *out, size_t n);
void platform_cache_dir(char *out, size_t n);
void platform_db_path(char *out, size_t n);
void platform_avatar_dir(char *out, size_t n);
void platform_media_dir(char *out, size_t n);
void platform_poster_dir(char *out, size_t n);
void platform_downloads_dir(char *out, size_t n);
bool platform_ztos_live_tiles_enabled(void);
void platform_apply_theme_from_config(const struct ztd_config *cfg);
uint32_t platform_parse_accent(const char *val);
void platform_notify(const char *title, const char *body, int unread_count);
void platform_clear_live_tile(void);
uint64_t platform_now_ms(void);
uint64_t platform_now_us(void);
int64_t platform_wall_ms(void);
void platform_copy_text(const char *text);
void platform_build_super_properties(char *out, size_t n);

bool platform_b64_encode(const uint8_t *in, size_t len, char *out, size_t out_n);
bool platform_b64url_encode_nopad(const uint8_t *in, size_t len, char *out, size_t out_n);
int platform_b64_decode(const char *in, uint8_t *out, size_t out_cap);
bool platform_sha256(const uint8_t *in, size_t len, uint8_t out[32]);

bool config_load(struct ztd_config *cfg);
bool config_save(const struct ztd_config *cfg);
void config_flush_now(void);
void config_clear_token(struct ztd_config *cfg);
struct ztd_config config_snapshot(void);
void config_set(const struct ztd_config *cfg);

int store_init(int wake_fd);
void store_close(void);
void store_wake_ui(void);
void store_begin_tx(void);
void store_commit_tx(void);
uint64_t store_revision(void);
uint64_t store_list_revision(void);
uint64_t store_msg_revision(void);
uint64_t store_chan_msg_revision(const char *channel_id);
uint64_t store_presence_revision(void);
void store_bump_revision(void);
void store_set_kv(const char *k, const char *v);
bool store_get_kv(const char *k, char *out, size_t n);

void store_upsert_guild(const struct ztd_guild *g);
void store_upsert_guild_order(const char *guild_id, int64_t joined_at_ms, int sort_order);
void store_apply_guild_folders(const uint64_t *ordered_ids, int count);
bool store_get_guild(const char *guild_id, struct ztd_guild *out);
void store_upsert_guild_role(const char *guild_id, const struct ztd_guild_role *role);
void store_delete_guild_role(const char *guild_id, const char *role_id);
void store_clear_guild_roles(const char *guild_id);
int store_get_guild_roles(const char *guild_id, struct ztd_guild_role *out, int max);
void store_set_self_guild_roles(const char *guild_id, const char *const *role_ids, int count);
int store_get_self_guild_roles(const char *guild_id, char out[][32], int max);
void store_upsert_channel(const struct ztd_channel *c);
void store_set_channel_overwrites(const char *channel_id, uint32_t flags, const char *ow_json);
bool store_get_channel_overwrites(const char *channel_id, char *out, size_t cap);
void store_delete_channel(const char *channel_id);
void store_trim_idle(void);
void store_checkpoint_passive_if_due(void);
int store_count_older_messages(const char *channel_id, uint64_t before_sf);
int store_get_messages_after(const char *channel_id, uint64_t after_sf, struct ztd_message *out, int max);
void store_upsert_user(const struct ztd_user *u);
void store_upsert_message(const struct ztd_message *m);
void store_update_message_content(const char *channel_id, const char *msg_id, const char *content, const char *edited_at);
void store_update_message_call(const char *channel_id, const char *msg_id, const char *call_ended_ts, const char *call_participants_json);
void store_merge_message_embeds(const char *msg_id, const char *channel_id, const char *embeds_json, const char *content_opt, const char *edited_at_opt);
void store_update_channel_preview(const char *channel_id, const char *author_id, const char *preview_text, int64_t ts_ms, const char *msg_id);
void store_recompute_channel_preview(const char *channel_id);
bool store_find_user_dm(const char *user_id, char *ch_id_out, size_t n);
bool store_get_guild_channel_name(const char *channel_id, char *out, size_t n);
void store_delete_message(const char *channel_id, const char *msg_id);
void store_upsert_mention(const struct ztd_mention *mt);
void store_channel_touch_message(const char *channel_id, const char *msg_id, int64_t ts, bool inc_unread);
void store_channel_clear_unread(const char *channel_id);
void store_mentions_mark_read(void);
int store_mentions_unread_count(void);

void store_upsert_emoji(const struct ztd_emoji *e);
void store_clear_guild_emojis(const char *guild_id);
int store_get_guild_emojis(const char *guild_id, struct ztd_emoji *out, int max);
int store_get_all_emojis(struct ztd_emoji *out, int max);
uint64_t store_get_emoji_guild_id(uint64_t emoji_id);
void store_upsert_sticker(const struct ztd_sticker *s);
void store_clear_guild_stickers(const char *guild_id);
int store_get_stickers(const char *guild_id, struct ztd_sticker *out, int max);
void store_recent_emoji_bump(const char *key, const char *display, const char *emoji_id, int animated);
int store_get_recent_emojis(struct ztd_recent_emoji *out, int max);

void store_normalize_emoji_key(const char *emoji_name, const char *emoji_id, char *out, size_t out_n);
bool store_apply_reaction_delta(const char *channel_id, const char *msg_id,
	const char *emoji_name, const char *emoji_id, int animated,
	bool burst, bool is_me, bool add, bool from_gateway,
	int count_normal_opt, int count_burst_opt);
void store_reaction_add(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id, int animated, bool burst, bool is_me);
void store_reaction_remove(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id, bool burst, bool is_me);
void store_reaction_remove_all(const char *channel_id, const char *msg_id);
void store_reaction_remove_emoji(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id);
int64_t store_upload_limit_bytes(void);

int store_get_dms(struct ztd_channel *out, int max);
int store_get_guilds(struct ztd_guild *out, int max);
int store_get_guild_channels(const char *guild_id, struct ztd_channel *out, int max);
int store_get_friends(struct ztd_user *out, int max);
int store_get_messages(const char *channel_id, struct ztd_message *out, int max);
int store_get_messages_window(const char *channel_id, uint64_t before_sf, struct ztd_message *out, int max);
int store_get_mentions(struct ztd_mention *out, int max);
bool store_get_user(const char *id, struct ztd_user *out);
void store_set_typing(const char *channel_id, const char *user_id, const char *username);
bool store_get_typing(const char *channel_id, char *out, size_t n);
void store_clear_all(void);

int msg_parse_attachments(const char *json, struct ztd_attachment *out, int max);
int msg_parse_stickers(const char *json, struct ztd_sticker *out, int max);
int msg_parse_reactions(const char *json, struct ztd_reaction *out, int max);

uint64_t snowflake_to_u64(const char *id);
void format_msg_hhmm(const char *iso, const char *snowflake_id, char *out, size_t n);
void format_snowflake_date(const char *snowflake_id, char *out, size_t n);
void format_bytes(int64_t bytes, char *out, size_t n);
void display_name_pick(const char *global_name, const char *username, char *out, size_t n);

void auth_qr_start(void);
void auth_qr_stop(void);
void auth_qr_restart(void);
struct ztd_auth_snap auth_qr_snapshot(void);
void auth_qr_snapshot_into(struct ztd_auth_snap *out);
bool auth_qr_poll_done(char *token_out, size_t n);

void rest_init(void);
void rest_shutdown(void);
void rest_url_encode(const char *src, char *out, size_t out_n);
bool rest_remote_auth_login(const char *ticket, char *enc_token_out, size_t out_n);
bool rest_fetch_me(void);
bool rest_fetch_my_profile(void);
bool rest_patch_me(const char *global_name, const char *bio, const char *pronouns, char *err_out, size_t err_n);
bool rest_patch_custom_status(const char *status, const char *custom_text);
bool rest_fetch_dms(void);
bool rest_fetch_guilds(void);
bool rest_fetch_guild_channels(const char *guild_id);
bool rest_fetch_forum_threads(const char *guild_id, const char *channel_id);
bool rest_fetch_relationships(void);
bool rest_fetch_messages(const char *channel_id, const char *before_id, int limit);
bool rest_fetch_messages_before(const char *channel_id, const char *oldest_msg_id, int limit);
void rest_fetch_messages_before_async(const char *channel_id, const char *oldest_msg_id, int limit);
bool rest_channel_history_loading(const char *channel_id);
bool rest_channel_history_reached_start(const char *channel_id);
void rest_channel_history_reset(const char *channel_id);
int rest_get_channel_state(const char *channel_id, char *msg_out, size_t msg_n);
bool rest_send_message(const char *channel_id, const char *content, const char *reply_to_id);
bool rest_send_message_ex(const char *channel_id, const char *content, const char *reply_to_id,
	int flags, const struct ztd_pending_upload *atts, int n_atts, const char *const *sticker_ids, int n_stickers);
bool rest_edit_message(const char *channel_id, const char *msg_id, const char *content);
bool rest_delete_message(const char *channel_id, const char *msg_id);
bool rest_reaction_toggle(const char *channel_id, const char *msg_id, const struct ztd_reaction *r, bool burst, bool add);
int rest_reaction_users(const char *channel_id, const char *msg_id, const char *emoji_enc, bool burst, struct ztd_reaction_user *out, int max);
bool rest_fetch_sticker_packs(void);
struct ztd_sticker_snap *rest_acquire_stickers_snap(const char *guild_id);
void rest_release_stickers_snap(struct ztd_sticker_snap *snap);
bool rest_fetch_frecency_settings(void);
void rest_fetch_frecency_settings_async(void);
void rest_publish_fav_gifs(const struct proto_fav_gif *gifs, int count);
struct ztd_fav_gifs_snap *rest_acquire_fav_gifs_snap(void);
void rest_release_fav_gifs_snap(struct ztd_fav_gifs_snap *snap);
bool rest_fetch_user_profile(const char *user_id, const char *guild_id, struct ztd_user_profile *out);
void rest_fetch_user_profile_async(const char *user_id, const char *guild_id);
bool rest_get_cached_profile(const char *user_id, const char *guild_id, struct ztd_user_profile *out);
void rest_hydrate_dm_previews_async(void);
void format_msg_preview(const struct ztd_message *m, const char *self_id, bool is_group_dm, char *out, size_t out_n);
int rest_fetch_gifs_trending(struct ztd_gif_item *out, int max);
int rest_fetch_gifs_search(const char *query, struct ztd_gif_item *out, int max);
bool rest_upload_attachments_and_send(const char *channel_id, const char *content, const char *reply_to_id,
	int flags, struct ztd_pending_upload *atts, int n_atts, void (*progress_cb)(int idx, double pct), char *err_out, size_t err_n);

void rest_bootstrap_async(void);
void rest_fetch_my_profile_async(void);
void rest_fetch_guild_channels_async(const char *guild_id);
void rest_fetch_forum_threads_async(const char *guild_id, const char *channel_id);
void rest_fetch_messages_async(const char *channel_id);
void rest_send_async(const char *channel_id, const char *content, const char *reply_to_id);
void rest_send_sticker_async(const char *channel_id, const char *sticker_id, const char *reply_to_id);
void rest_edit_async(const char *channel_id, const char *msg_id, const char *content);
void rest_delete_async(const char *channel_id, const char *msg_id);
void rest_reaction_async(const char *channel_id, const char *msg_id, const char *emoji_name, const char *emoji_id, int animated, bool burst, bool add);
void rest_fetch_invite_async(const char *code);
void rest_accept_invite_async(const char *code);
bool rest_get_invite_cached(const char *code, struct invite_card_data *out);
void rest_notify_guild_joined(const char *guild_id);
void rest_fetch_mentions_async(void);
void rest_pin_message_async(const char *channel_id, const char *msg_id, bool pin);
void rest_open_dm_async(const char *user_id, const char *display_name);

void gateway_start(void);
void gateway_stop(void);
bool gateway_is_connected(void);
void gateway_send_presence(const char *status, const char *custom_text);

void ztd_frame_sync(void);
void ztd_nav_go(enum ztd_gpu_page page, int dir);
void ztd_nav_close_media_immediate(void);
bool app_handle_back(void);
enum ztd_gpu_page ztd_nav_page(void);
bool ztd_nav_in_transition(void);
void ztd_pivot_set_tab(int tab);
int ztd_pivot_get_tab(void);
void ztd_set_keyboard(bool show, int osk_bottom_pt);
void ztd_set_text_target(enum active_text_target target);
enum active_text_target ztd_get_text_target(void);
void ztd_crash_set_context(const char *pane_kind, const char *channel_id, const char *last_gw_event);
double ztd_usable_h(void);
struct input_resampler *ztd_global_resampler(void);

void ui_login_render(void);
bool ui_login_touch(int phase, int id, double x, double y, uint32_t time);
void ui_login_leave(void);
bool ui_login_wants_frame(void);
void ui_login_step_frame(void);

void ui_pivot_render(void);
bool ui_pivot_touch(int phase, int id, double x, double y, uint32_t time);
void ui_pivot_resized(void);
void ui_pivot_on_enter(void);
void ui_pivot_on_leave(void);
bool ui_pivot_back(void);
bool ui_pivot_has_context_menu(void);
bool ui_pivot_wants_frame(void);
void ui_pivot_wheel(double dy);
void ui_pivot_step_frame(void);

void ui_chat_open(const char *channel_id, const char *title, bool is_dm);
void ui_chat_render(void);
void ui_chat_render_embedded(double x_off, double top_y, double bottom_y);
void ui_chat_render_composer_bar(double usable_h);
bool ui_chat_touch(int phase, int id, double x, double y, uint32_t time);
bool ui_chat_touch_embedded(int phase, int id, double x, double y, uint32_t time, double top_y, double bottom_y);
bool ui_chat_touch_composer_bar(int phase, int id, double x, double y, uint32_t time, double usable_h);
void ui_chat_text(const char *typed);
void ui_chat_preedit(const char *text, int cursor_begin, int cursor_end);
void ui_chat_delete_bytes(uint32_t before_bytes);
void ui_chat_flush_preedit(void);
void ui_chat_set_dock_anim(const struct bottom_dock_anim *anim);
bool ui_chat_has_context_menu(void);
bool ui_chat_has_active_banner(void);
void ui_chat_clear_banners(void);
void ui_chat_on_message_deleted(const char *channel_id, const char *msg_id);
double ui_chat_composer_overlay_h(void);
bool ui_chat_banner_close_rect(double usable_h, double *x, double *y, double *w, double *h);
bool ui_chat_is_typing(void);
void ui_chat_resized(void);
bool ui_chat_back(void);
void ui_chat_insert_text(const char *s);
void ui_chat_add_attachment(const char *local_path);
void ui_chat_submit_voice(const char *ogg_path, double duration_secs, const char *waveform_b64);
void ui_chat_upload_progress(int idx, double pct);
void ui_chat_set_toast(const char *msg);
void ui_chat_on_enter(void);
void ui_chat_on_leave(void);
bool ui_chat_wants_frame(void);
void ui_chat_wheel(double dy);
void ui_chat_step_frame(void);

void ui_boards_open_emoji_composer(void);
void ui_boards_open_emoji_react(const char *channel_id, const char *msg_id);
void ui_boards_open_stickers(const char *channel_id, const char *reply_to_id);
void ui_boards_open_gifs(const char *channel_id, const char *reply_to_id);
void ui_boards_open_reaction_users(const char *channel_id, const char *msg_id, const struct ztd_reaction *r, bool burst);
void ui_boards_overlay(void);
bool ui_boards_touch(int phase, int id, double x, double y, uint32_t time);
void ui_boards_text(const char *typed);
bool ui_boards_is_typing(void);
bool ui_boards_back(void);
bool ui_boards_covers_screen(void);
bool ui_boards_wants_frame(void);
void ui_boards_wheel(double dy);
void ui_boards_step_frame(void);

void ui_secondary_render(enum ztd_gpu_page page);
bool ui_secondary_touch(enum ztd_gpu_page page, int phase, int id, double x, double y, uint32_t time);
void ui_secondary_text(enum ztd_gpu_page page, const char *typed);
bool ui_secondary_is_typing(enum ztd_gpu_page page);
bool ui_secondary_back(enum ztd_gpu_page page);
void ui_secondary_on_enter(enum ztd_gpu_page page);
void ui_secondary_on_leave(enum ztd_gpu_page page);
bool ui_secondary_wants_frame(enum ztd_gpu_page page);
void ui_secondary_step_frame(enum ztd_gpu_page page);

void ui_media_open_image(const char *url, const char *filename);
void ui_media_open_video(const char *url, const char *filename, double duration_secs);
void ui_media_open_gallery(const struct media_gallery_item *items, int count, int active_idx);
bool ui_media_needs_underlay(void);
bool ui_media_is_exiting(void);
bool ui_media_ready_for_teardown(void);
void ui_media_teardown(void);
void ui_media_render(enum ztd_gpu_page page);
bool ui_media_touch(enum ztd_gpu_page page, int phase, int id, double x, double y, uint32_t time);
void ui_media_resized(void);
bool ui_media_back(enum ztd_gpu_page page);
void ui_media_on_leave(enum ztd_gpu_page page);
bool ui_media_wants_frame(enum ztd_gpu_page page);
void ui_media_step_frame(enum ztd_gpu_page page);

void audio_msg_init(void);
void audio_msg_shutdown(void);
bool audio_msg_toggle_play(const char *url, const char *msg_id);
void audio_msg_stop_play(void);
bool audio_msg_is_playing(const char *msg_id, double *pos_out, double *dur_out);
bool audio_msg_seek(const char *msg_id, double frac);
bool audio_msg_any_playing(void);
bool audio_msg_rec_start(void);
bool audio_msg_rec_is_active(double *elapsed_out);
bool audio_msg_rec_stop_and_encode(char *ogg_path_out, size_t path_n, double *dur_out, char *waveform_b64_out, size_t wf_n);
void audio_msg_rec_stop_async(void (*cb)(bool ok, const char *ogg_path, double dur, const char *wf_b64));
void audio_msg_rec_cancel(void);
int audio_msg_decode_waveform(const char *b64, uint8_t out[256]);

#include "async_snap.h"

#endif
