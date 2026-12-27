#ifndef ZTD_UI_FILE_PICKER_H
#define ZTD_UI_FILE_PICKER_H

#include <stdbool.h>
#include <stdint.h>

void ui_file_picker_open(void);
void ui_file_picker_render(void);
bool ui_file_picker_touch(int phase, int id, double x, double y, uint32_t time);
bool ui_file_picker_back(void);
void ui_file_picker_on_leave(void);
bool ui_file_picker_wants_frame(void);
void ui_file_picker_step_frame(void);
void ui_file_picker_resized(void);

#endif
