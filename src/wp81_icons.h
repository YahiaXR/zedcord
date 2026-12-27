#ifndef ZTD_WP81_ICONS_H
#define ZTD_WP81_ICONS_H

#include <stdbool.h>
#include <stdint.h>

enum Wp81IconId {
	ICON_SETTINGS = 0,
	ICON_MENTIONS,
	ICON_BACK,
	ICON_SEARCH,
	ICON_PLUS,
	ICON_EMOJI,
	ICON_MIC,
	ICON_SEND,
	ICON_PLAY,
	ICON_PAUSE,
	ICON_CLOSE,
	ICON_PIN,
	ICON_REPLY,
	ICON_EDIT,
	ICON_DELETE,
	ICON_COPY,
	ICON_CHECK,
	ICON_REFRESH,
	ICON_CALL_ACTIVE,
	ICON_CALL_MISSED,
	ICON_CALL_ENDED,
	ICON_FOLDER,
	ICON_FILE,
	ICON_AUDIO,
	ICON_VIDEO,
	ICON_IMAGE,
	ICON_STICKER,
	ICON_GIF,
	ICON_USER_PLUS,
	ICON_BOOST,
	ICON_COUNT
};

static inline uint32_t wp81_rgba(uint32_t rgb, float alpha) {
	if (alpha < 0.0f) alpha = 0.0f;
	if (alpha > 1.0f) alpha = 1.0f;
	uint32_t a = (uint32_t)(alpha * 255.0f + 0.5f) & 0xFFu;
	return ((rgb & 0xFFFFFFu) << 8) | a;
}

void wp81_icons_init(void);
void wp81_icons_shutdown(void);
bool wp81_icons_ready(void);
void wp81_icon_draw(enum Wp81IconId id, double cx, double cy, double size, uint32_t rgba);
void wp81_circle_btn_draw(enum Wp81IconId id, double cx, double cy, double diam, bool pressed, uint32_t accent_rgba);

#endif
