#ifndef ZTD_ASYNC_SNAP_H
#define ZTD_ASYNC_SNAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include "gpu_text.h"
#include "ui_embed.h"

#define ZTD_CHAT_WIN_INIT 60
#define ZTD_CHAT_WIN_STEP 60
#define ZTD_CHAT_WIN_MAX 2000
#define ZTD_CHAT_WIN_SLIDE 500
#define ZTD_MSG_MAX_ATTS 4
#define ZTD_MSG_MAX_STKS 2
#define ZTD_MSG_MAX_REACTS 12

struct ztd_attachment;
struct ztd_sticker;
struct ztd_reaction;
struct ztd_channel;
struct ztd_guild;
struct ztd_guild_role;
struct ztd_perm_overwrite;
struct ztd_user;

struct ztd_msg_view {
	char id[32];
	char channel_id[32];
	char author_id[32];
	char author_name[96];
	char author_avatar[96];
	char content[2048];
	char timestamp[40];
	char edited_at[40];
	char hhmm[16];
	char reply_to_id[32];
	char reply_author[96];
	char reply_preview[160];
	uint64_t snowflake;
	int flags;
	uint8_t msg_type;
	int64_t call_ended_epoch;
	uint8_t call_self_participated;
	char call_duration_str[24];
	uint8_t sys_icon_id;
	bool is_system_msg;
	int is_forwarded;
	char forward_ts[40];
	uint64_t content_hash;
	int n_atts;
	struct ztd_attachment *atts;
	int n_stks;
	struct ztd_sticker *stks;
	int n_reacts;
	struct ztd_reaction *reacts;
	struct ztd_shaped_run *meta_run;
	struct ztd_shaped_run *reply_run;
	struct ztd_shaped_run *body_run;
	struct text_span_list *body_spans;
	int n_embeds;
	struct ztd_embed *embeds;
	double embeds_h;
	int n_invites;
	char invite_codes[3][32];
	double invites_h;
	bool is_jumbo_emoji;
	bool hide_raw_content;
	bool is_ping;
	double bubble_w;
	double bubble_h;
	double content_h;
	double react_w[ZTD_MSG_MAX_REACTS];
	float sys_txt_w;
	float sys_ts_w;
	bool has_custom_emoji;
	double layout_h;
	int layout_w_key;
};

struct ztd_chat_snap {
	_Atomic int refcnt;
	char channel_id[32];
	uint64_t rev;
	uint64_t snap_seq;
	int count;
	bool has_older;
	bool has_newer;
	bool history_loading;
	bool history_reached_start;
	uint64_t oldest_snowflake;
	uint64_t newest_snowflake;
	char anchor_msg_id[32];
	double anchor_offset_y;
	double *y_top;
	double *y_bottom;
	double total_h;
	int layout_w_pt;
	int layout_scale;
	struct ztd_msg_view *msgs;
};

struct ztd_lists_snap {
	_Atomic int refcnt;
	uint64_t rev;
	uint64_t pres_rev;
	char guild_id[32];
	int n_dms;
	int n_guilds;
	int n_friends;
	int n_gchans;
	int mentions_unread;
	struct ztd_channel *dms;
	char (*dm_status)[16];
	struct ztd_guild *guilds;
	struct ztd_user *friends;
	struct ztd_channel *gchans;
};

void async_snap_init(void);
void async_snap_shutdown(void);
void async_snap_trim_idle(void);

void async_snap_set_active_channel(const char *channel_id, int viewport_w_pt, int scale);
void async_snap_set_active_guild(const char *guild_id);
void async_snap_request_older_messages(const char *channel_id, uint64_t before_snowflake);
void async_snap_request_newer_messages(const char *channel_id, uint64_t after_snowflake);
void async_snap_request_media_reconcile(const char *channel_id);

void async_snap_notify_lists_dirty(void);
void async_snap_notify_chat_dirty(const char *channel_id);
void async_snap_notify_presence_dirty(void);
void async_snap_publish_immediate(const char *channel_id_or_null);
void async_snap_notify_typing(const char *channel_id, const char *user_id, const char *username, uint64_t expires_ms);

struct ztd_lists_snap *async_snap_acquire_lists(void);
void async_snap_release_lists(struct ztd_lists_snap *s);
struct ztd_chat_snap *async_snap_acquire_chat(void);
void async_snap_release_chat(struct ztd_chat_snap *s);
uint64_t async_snap_revision(void);
bool async_snap_get_typing(const char *channel_id, char *out, size_t n);

void async_db_recent_emoji_bump(const char *key, const char *display, const char *emoji_id, int animated);
void async_db_channel_clear_unread(const char *channel_id);
void async_db_mentions_mark_read(void);
void async_config_save_deferred(void);

bool ztd_eval_channel_viewable(const char *self_id, const char *guild_id, const char *owner_id,
	const struct ztd_guild_role *roles, int n_roles,
	const char *const *self_role_ids, int n_self_roles,
	const struct ztd_perm_overwrite *ows, int n_ows,
	uint32_t channel_flags);

#endif
