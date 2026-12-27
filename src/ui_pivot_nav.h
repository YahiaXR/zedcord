#ifndef ZTD_UI_PIVOT_NAV_H
#define ZTD_UI_PIVOT_NAV_H

#include <stdbool.h>

#define PIVOT_MAX_DMS 5
#define PIVOT_MAX_PANES 10

enum pivot_pane_kind {
	PIVOT_MESSAGES = 0,
	PIVOT_DM = 1,
	PIVOT_SERVERS = 2,
	PIVOT_SERVER_CHANNELS = 3,
	PIVOT_SERVER_CHANNEL = 4,
	PIVOT_FRIENDS = 5,
};

struct pivot_pane {
	enum pivot_pane_kind kind;
	char id[32];
	char guild_id[32];
	char title[128];
	double scroll_y;
};

struct pivot_nav {
	struct pivot_pane panes[PIVOT_MAX_PANES];
	int count;
	int active_idx;
};

void pivot_nav_init(struct pivot_nav *nav);
int pivot_nav_open_dm(struct pivot_nav *nav, const char *ch_id, const char *title);
int pivot_nav_open_server(struct pivot_nav *nav, const char *guild_id, const char *guild_name);
int pivot_nav_open_channel(struct pivot_nav *nav, const char *guild_id, const char *guild_name,
	const char *ch_id, const char *ch_title);
bool pivot_nav_close_pane(struct pivot_nav *nav, int idx);
bool pivot_nav_back(struct pivot_nav *nav);
int pivot_nav_find_pane(const struct pivot_nav *nav, enum pivot_pane_kind kind, const char *id);
const struct pivot_pane *pivot_nav_active(const struct pivot_nav *nav);
bool pivot_nav_is_dynamic(const struct pivot_pane *p);

bool ui_pivot_active_is_chat(void);
void ui_pivot_open_dm_pane(const char *ch_id, const char *title);
void ui_pivot_open_server_pane(const char *guild_id, const char *guild_name);
void ui_pivot_open_channel_pane(const char *guild_id, const char *guild_name,
	const char *ch_id, const char *ch_title);

#endif
