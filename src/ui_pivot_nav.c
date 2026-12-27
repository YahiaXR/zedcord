#include "ui_pivot_nav.h"

#include <stdio.h>
#include <string.h>

static void copy_str(char *dst, size_t dst_n, const char *src) {
	if (!dst || dst_n == 0) return;
	snprintf(dst, dst_n, "%s", src ? src : "");
}

static void insert_at(struct pivot_nav *nav, int idx, const struct pivot_pane *p) {
	if (!nav || !p || nav->count >= PIVOT_MAX_PANES) return;
	if (idx < 0) idx = 0;
	if (idx > nav->count) idx = nav->count;
	if (idx < nav->count) {
		memmove(&nav->panes[idx + 1], &nav->panes[idx],
			(size_t)(nav->count - idx) * sizeof(nav->panes[0]));
	}
	nav->panes[idx] = *p;
	nav->count++;
}

static void remove_at(struct pivot_nav *nav, int idx) {
	if (!nav || idx < 0 || idx >= nav->count) return;
	if (idx + 1 < nav->count) {
		memmove(&nav->panes[idx], &nav->panes[idx + 1],
			(size_t)(nav->count - idx - 1) * sizeof(nav->panes[0]));
	}
	nav->count--;
	memset(&nav->panes[nav->count], 0, sizeof(nav->panes[0]));
}

static void evict_oldest_dm(struct pivot_nav *nav) {
	int last_dm = -1;
	for (int i = 0; i < nav->count; i++) {
		if (nav->panes[i].kind == PIVOT_DM) last_dm = i;
	}
	if (last_dm >= 0) remove_at(nav, last_dm);
}

static int count_dms(const struct pivot_nav *nav) {
	int n = 0;
	for (int i = 0; i < nav->count; i++) {
		if (nav->panes[i].kind == PIVOT_DM) n++;
	}
	return n;
}

static void remove_all_server_channels(struct pivot_nav *nav) {
	for (int i = nav->count - 1; i >= 0; i--) {
		if (nav->panes[i].kind == PIVOT_SERVER_CHANNEL) remove_at(nav, i);
	}
}

void pivot_nav_init(struct pivot_nav *nav) {
	if (!nav) return;
	memset(nav, 0, sizeof(*nav));
	nav->panes[0].kind = PIVOT_MESSAGES;
	copy_str(nav->panes[0].title, sizeof(nav->panes[0].title), "messages");
	nav->panes[1].kind = PIVOT_SERVERS;
	copy_str(nav->panes[1].title, sizeof(nav->panes[1].title), "servers");
	nav->panes[2].kind = PIVOT_FRIENDS;
	copy_str(nav->panes[2].title, sizeof(nav->panes[2].title), "friends");
	nav->count = 3;
	nav->active_idx = 0;
}

bool pivot_nav_is_dynamic(const struct pivot_pane *p) {
	if (!p) return false;
	return p->kind == PIVOT_DM ||
	       p->kind == PIVOT_SERVER_CHANNELS ||
	       p->kind == PIVOT_SERVER_CHANNEL;
}

const struct pivot_pane *pivot_nav_active(const struct pivot_nav *nav) {
	if (!nav || nav->count <= 0) return NULL;
	int idx = nav->active_idx;
	if (idx < 0) idx = 0;
	if (idx >= nav->count) idx = nav->count - 1;
	return &nav->panes[idx];
}

int pivot_nav_find_pane(const struct pivot_nav *nav, enum pivot_pane_kind kind, const char *id) {
	if (!nav) return -1;
	bool match_id = (id && id[0] != '\0');
	for (int i = 0; i < nav->count; i++) {
		if (nav->panes[i].kind != kind) continue;
		if (!match_id || strcmp(nav->panes[i].id, id) == 0) return i;
	}
	return -1;
}

int pivot_nav_open_dm(struct pivot_nav *nav, const char *ch_id, const char *title) {
	if (!nav || !ch_id || !ch_id[0]) return nav ? nav->active_idx : 0;
	if (nav->count < 3) pivot_nav_init(nav);

	int existing = pivot_nav_find_pane(nav, PIVOT_DM, ch_id);
	struct pivot_pane pane;
	memset(&pane, 0, sizeof(pane));

	if (existing >= 0) {
		pane = nav->panes[existing];
		if (title && title[0]) copy_str(pane.title, sizeof(pane.title), title);
		remove_at(nav, existing);
	} else {
		while (count_dms(nav) >= PIVOT_MAX_DMS) evict_oldest_dm(nav);
		if (nav->count >= PIVOT_MAX_PANES) evict_oldest_dm(nav);
		pane.kind = PIVOT_DM;
		copy_str(pane.id, sizeof(pane.id), ch_id);
		copy_str(pane.title, sizeof(pane.title), (title && title[0]) ? title : "dm");
	}

	int msg_idx = pivot_nav_find_pane(nav, PIVOT_MESSAGES, NULL);
	int ins_idx = msg_idx >= 0 ? msg_idx + 1 : 0;
	insert_at(nav, ins_idx, &pane);
	nav->active_idx = ins_idx;
	return ins_idx;
}

int pivot_nav_open_server(struct pivot_nav *nav, const char *guild_id, const char *guild_name) {
	if (!nav || !guild_id || !guild_id[0]) return nav ? nav->active_idx : 0;
	if (nav->count < 3) pivot_nav_init(nav);

	int srv_idx = pivot_nav_find_pane(nav, PIVOT_SERVER_CHANNELS, NULL);
	if (srv_idx >= 0) {
		if (strcmp(nav->panes[srv_idx].id, guild_id) == 0) {
			if (guild_name && guild_name[0]) {
				copy_str(nav->panes[srv_idx].title, sizeof(nav->panes[srv_idx].title), guild_name);
			}
			nav->active_idx = srv_idx;
			return srv_idx;
		}
		remove_all_server_channels(nav);
		srv_idx = pivot_nav_find_pane(nav, PIVOT_SERVER_CHANNELS, NULL);
		if (srv_idx >= 0) {
			memset(&nav->panes[srv_idx], 0, sizeof(nav->panes[srv_idx]));
			nav->panes[srv_idx].kind = PIVOT_SERVER_CHANNELS;
			copy_str(nav->panes[srv_idx].id, sizeof(nav->panes[srv_idx].id), guild_id);
			copy_str(nav->panes[srv_idx].guild_id, sizeof(nav->panes[srv_idx].guild_id), guild_id);
			copy_str(nav->panes[srv_idx].title, sizeof(nav->panes[srv_idx].title),
				(guild_name && guild_name[0]) ? guild_name : "server");
			nav->active_idx = srv_idx;
			return srv_idx;
		}
	}

	remove_all_server_channels(nav);
	while (nav->count >= PIVOT_MAX_PANES && count_dms(nav) > 0) evict_oldest_dm(nav);

	struct pivot_pane pane;
	memset(&pane, 0, sizeof(pane));
	pane.kind = PIVOT_SERVER_CHANNELS;
	copy_str(pane.id, sizeof(pane.id), guild_id);
	copy_str(pane.guild_id, sizeof(pane.guild_id), guild_id);
	copy_str(pane.title, sizeof(pane.title), (guild_name && guild_name[0]) ? guild_name : "server");

	int servers_idx = pivot_nav_find_pane(nav, PIVOT_SERVERS, NULL);
	int ins_idx = servers_idx >= 0 ? servers_idx + 1 : (nav->count > 0 ? nav->count - 1 : 0);
	insert_at(nav, ins_idx, &pane);
	nav->active_idx = ins_idx;
	return ins_idx;
}

int pivot_nav_open_channel(struct pivot_nav *nav, const char *guild_id, const char *guild_name,
	const char *ch_id, const char *ch_title) {
	if (!nav || !ch_id || !ch_id[0]) return nav ? nav->active_idx : 0;
	if (nav->count < 3) pivot_nav_init(nav);

	int srv_idx = -1;
	if (guild_id && guild_id[0]) {
		srv_idx = pivot_nav_open_server(nav, guild_id, guild_name);
	} else {
		srv_idx = pivot_nav_find_pane(nav, PIVOT_SERVER_CHANNELS, NULL);
	}

	int ch_idx = pivot_nav_find_pane(nav, PIVOT_SERVER_CHANNEL, NULL);
	if (ch_idx >= 0) {
		if (strcmp(nav->panes[ch_idx].id, ch_id) == 0) {
			if (guild_id && guild_id[0]) {
				copy_str(nav->panes[ch_idx].guild_id, sizeof(nav->panes[ch_idx].guild_id), guild_id);
			}
			if (ch_title && ch_title[0]) {
				copy_str(nav->panes[ch_idx].title, sizeof(nav->panes[ch_idx].title), ch_title);
			}
			nav->active_idx = ch_idx;
			return ch_idx;
		}
		remove_at(nav, ch_idx);
		srv_idx = (guild_id && guild_id[0])
			? pivot_nav_find_pane(nav, PIVOT_SERVER_CHANNELS, guild_id)
			: pivot_nav_find_pane(nav, PIVOT_SERVER_CHANNELS, NULL);
	}

	while (nav->count >= PIVOT_MAX_PANES && count_dms(nav) > 0) evict_oldest_dm(nav);

	struct pivot_pane pane;
	memset(&pane, 0, sizeof(pane));
	pane.kind = PIVOT_SERVER_CHANNEL;
	copy_str(pane.id, sizeof(pane.id), ch_id);
	copy_str(pane.guild_id, sizeof(pane.guild_id), guild_id ? guild_id : "");
	copy_str(pane.title, sizeof(pane.title), (ch_title && ch_title[0]) ? ch_title : "channel");

	int ins_idx;
	if (srv_idx >= 0) {
		ins_idx = srv_idx + 1;
	} else {
		int servers_idx = pivot_nav_find_pane(nav, PIVOT_SERVERS, NULL);
		ins_idx = servers_idx >= 0 ? servers_idx + 1 : (nav->count > 0 ? nav->count - 1 : 0);
	}
	insert_at(nav, ins_idx, &pane);
	nav->active_idx = ins_idx;
	return ins_idx;
}

bool pivot_nav_close_pane(struct pivot_nav *nav, int idx) {
	if (!nav || idx < 0 || idx >= nav->count) return false;
	if (!pivot_nav_is_dynamic(&nav->panes[idx])) return false;

	enum pivot_pane_kind closed_kind = nav->panes[idx].kind;
	char closed_guild[32];
	copy_str(closed_guild, sizeof(closed_guild), nav->panes[idx].guild_id);

	remove_at(nav, idx);
	if (nav->active_idx > idx) nav->active_idx--;

	if (closed_kind == PIVOT_SERVER_CHANNELS && closed_guild[0]) {
		for (int i = nav->count - 1; i >= 0; i--) {
			if (nav->panes[i].kind == PIVOT_SERVER_CHANNEL &&
			    strcmp(nav->panes[i].guild_id, closed_guild) == 0) {
				remove_at(nav, i);
				if (nav->active_idx > i) nav->active_idx--;
			}
		}
	}

	if (nav->count <= 0) {
		nav->active_idx = 0;
	} else if (nav->active_idx >= nav->count) {
		nav->active_idx = nav->count - 1;
	} else if (nav->active_idx < 0) {
		nav->active_idx = 0;
	}
	return true;
}

bool pivot_nav_back(struct pivot_nav *nav) {
	const struct pivot_pane *p = pivot_nav_active(nav);
	if (!p) return false;

	int target = -1;
	if (p->kind == PIVOT_SERVER_CHANNEL) {
		target = pivot_nav_find_pane(nav, PIVOT_SERVER_CHANNELS, p->guild_id);
		if (target < 0) target = pivot_nav_find_pane(nav, PIVOT_SERVER_CHANNELS, NULL);
		if (target < 0) target = pivot_nav_find_pane(nav, PIVOT_SERVERS, NULL);
		if (target < 0) target = pivot_nav_find_pane(nav, PIVOT_MESSAGES, NULL);
	} else if (p->kind == PIVOT_SERVER_CHANNELS) {
		target = pivot_nav_find_pane(nav, PIVOT_SERVERS, NULL);
		if (target < 0) target = pivot_nav_find_pane(nav, PIVOT_MESSAGES, NULL);
	} else if (p->kind == PIVOT_DM) {
		target = pivot_nav_find_pane(nav, PIVOT_MESSAGES, NULL);
	} else {
		return false;
	}

	if (target < 0 || target == nav->active_idx) return false;
	nav->active_idx = target;
	return true;
}
