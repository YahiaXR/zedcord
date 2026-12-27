#ifndef ZTD_UI_PICKER_H
#define ZTD_UI_PICKER_H

#include <stdbool.h>
#include <stdint.h>

enum picker_mode {
	PICKER_MODE_EMOJI = 0,
	PICKER_MODE_STICKERS = 1,
	PICKER_MODE_GIFS = 2,
};

enum picker_emoji_sub {
	PICKER_EMOJI_RECENT = 0,
	PICKER_EMOJI_STANDARD = 1,
	PICKER_EMOJI_SERVER = 2,
};

void ui_picker_open_composer(void);
void ui_picker_open_react(const char *ch_id, const char *msg_id);
void ui_picker_open_stickers(const char *ch_id, const char *reply_id);
void ui_picker_open_gifs(const char *ch_id, const char *reply_id);
void ui_picker_close(void);
bool ui_picker_is_open(void);
double ui_picker_docked_height(double usable_h);
void ui_picker_render(double usable_h);
bool ui_picker_touch(int phase, int id, double x, double y, uint32_t time, double usable_h);
void ui_picker_text(const char *typed);
void ui_picker_preedit(const char *text, int cursor_begin, int cursor_end);
void ui_picker_delete_bytes(uint32_t before_bytes);
void ui_picker_set_dock_anim(const struct bottom_dock_anim *anim);
bool ui_picker_is_typing(void);
bool ui_picker_back(void);
bool ui_picker_wants_frame(void);
void ui_picker_step_frame(void);
void ui_picker_resized(void);

#endif
