#ifndef ZEDCORD_PLATFORM_H
#define ZEDCORD_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ZEDCORD_APP_NAME "ZEDCORD"
#define ZEDCORD_VERSION_STR "v1.0.0 BETA"
#define ZEDCORD_SEMVER "1.0.0"
#define ZEDCORD_DEFAULT_GREY_ACCENT 0xFF767676U
#define ZEDCORD_DEFAULT_GREY_ACCENT_RGB 0x00767676U

typedef enum {
    PLAT_ZTOS = 0,
    PLAT_MOBILE_LINUX = 1,
    PLAT_DESKTOP_LINUX = 2
} ZedcordPlatformMode;

ZedcordPlatformMode zedcord_detect_platform(void);
void zedcord_reset_platform_cache(void);
const char *zedcord_platform_label(ZedcordPlatformMode m);
bool zedcord_is_ztos(ZedcordPlatformMode m);
void zedcord_migrate_legacy_dirs(void);
void platform_data_dir(char *out, size_t n);

#endif
