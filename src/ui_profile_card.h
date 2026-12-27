#ifndef ZTD_UI_PROFILE_CARD_H
#define ZTD_UI_PROFILE_CARD_H

#include <stdbool.h>
#include <stdint.h>

struct ztd_user_profile {
	char user_id[32];
	char guild_id[32];
	char username[96];
	char global_name[96];
	char nick[96];
	char avatar[96];
	char banner[96];
	char status[24];
	char custom_status[160];
	char clan_tag[16];
	char pronouns[64];
	char bio[512];
	char joined_at[40];
	uint32_t accent_color;
	bool has_accent;
	int mutual_guilds;
	int mutual_friends;
	int n_roles;
	char role_names[8][48];
	uint32_t role_colors[8];
	bool hydrated;
	uint64_t fetched_ms;
};

void ui_profile_card_open(const char *user_id, const char *guild_id);
void ui_profile_card_close(void);
bool ui_profile_card_is_open(void);
void ui_profile_card_render(double usable_h);
bool ui_profile_card_touch(int phase, int id, double x, double y, uint32_t time, double usable_h);
bool ui_profile_card_back(void);
bool ui_profile_card_wants_frame(void);
void ui_profile_card_step_frame(void);
void ui_profile_card_resized(void);

#endif
