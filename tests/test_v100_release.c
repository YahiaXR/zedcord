#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../src/ztdiscord.h"

/* Minimal stubs for zrnmetrocore symbols referenced by platform.c */
struct zmc_state zmc;
struct ztd_app_state g_app;

static uint32_t g_mock_ztos_accent = 0x00ABA9u;
static int g_mock_style_calls = 0;
static int g_mock_theme_calls = 0;
static int g_mock_accent_calls = 0;

uint32_t zmc_config_accent(void) {
	g_mock_accent_calls++;
	return g_mock_ztos_accent;
}

void zmc_config_style(void) {
	g_mock_style_calls++;
}

void zmc_config_theme(void) {
	g_mock_theme_calls++;
	zmc.theme = ZMC_THEME_DARK;
}

bool zmc_clipboard_set_text(const char *text) {
	(void)text;
	return true;
}

void async_config_save_deferred(void) {}

static void write_file_str(const char *path, const char *content) {
	FILE *f = fopen(path, "w");
	assert(f != NULL);
	fputs(content, f);
	fclose(f);
}

static void read_file_str(const char *path, char *buf, size_t cap) {
	FILE *f = fopen(path, "r");
	assert(f != NULL);
	size_t n = fread(buf, 1, cap - 1, f);
	buf[n] = '\0';
	fclose(f);
}

static void test_platform_labels_and_modes(void) {
	assert(strcmp(ZEDCORD_APP_NAME, "ZEDCORD") == 0);
	assert(strcmp(ZEDCORD_VERSION_STR, "v1.0.0 BETA") == 0);
	assert(strcmp(zedcord_platform_label(PLAT_ZTOS), "ztOS") == 0);
	assert(strcmp(zedcord_platform_label(PLAT_MOBILE_LINUX), "Mobile Linux") == 0);
	assert(strcmp(zedcord_platform_label(PLAT_DESKTOP_LINUX), "Desktop Linux") == 0);
	assert(zedcord_is_ztos(PLAT_ZTOS) == true);
	assert(zedcord_is_ztos(PLAT_MOBILE_LINUX) == false);
	assert(zedcord_is_ztos(PLAT_DESKTOP_LINUX) == false);
	assert(ZEDCORD_DEFAULT_GREY_ACCENT == 0xFF767676U);
	assert(ZEDCORD_DEFAULT_GREY_ACCENT_RGB == 0x00767676U);
	printf("[PASS] test_platform_labels_and_modes\n");
}

static void test_accent_and_live_tile_gating(void) {
	struct ztd_config cfg;
	memset(&cfg, 0, sizeof(cfg));

	unsetenv("ZEDCORD_ACCENT");
	unsetenv("ZTDISCORD_ACCENT");
	unsetenv("ZEDCORD_THEME");
	unsetenv("ZTDISCORD_THEME");
	unsetenv("ZTOS_LIVE_TILES");

	/* Desktop Linux: no live tiles, Metro Grey #767676 default */
	setenv("ZEDCORD_PLATFORM", "desktop", 1);
	zedcord_reset_platform_cache();
	assert(zedcord_detect_platform() == PLAT_DESKTOP_LINUX);
	assert(strcmp(zedcord_platform_label(zedcord_detect_platform()), "Desktop Linux") == 0);
	assert(!platform_ztos_live_tiles_enabled());
	zmc.accent = 0x123456u;
	g_mock_accent_calls = g_mock_style_calls = g_mock_theme_calls = 0;
	platform_apply_theme_from_config(&cfg);
	assert(zmc.accent == 0x767676u);
	assert(zmc.theme == ZMC_THEME_DARK);
	assert(g_mock_accent_calls == 0 && g_mock_style_calls == 0 && g_mock_theme_calls == 0);

	/* Mobile Linux: no live tiles, Metro Grey #767676 default */
	setenv("ZEDCORD_PLATFORM", "mobile", 1);
	zedcord_reset_platform_cache();
	assert(zedcord_detect_platform() == PLAT_MOBILE_LINUX);
	assert(strcmp(zedcord_platform_label(zedcord_detect_platform()), "Mobile Linux") == 0);
	assert(!platform_ztos_live_tiles_enabled());
	zmc.accent = 0x123456u;
	platform_apply_theme_from_config(&cfg);
	assert(zmc.accent == 0x767676u);

	/* User override respected on non-ztOS */
	snprintf(cfg.accent, sizeof(cfg.accent), "#E51400");
	platform_apply_theme_from_config(&cfg);
	assert(zmc.accent == 0xE51400u);
	cfg.accent[0] = '\0';

	/* Named grey / gray parsing */
	assert(platform_parse_accent("grey") == 0x767676u);
	assert(platform_parse_accent("gray") == 0x767676u);
	assert(platform_parse_accent("") == 0x767676u);

	/* ztOS: live tiles ON, reads ztOS system accent */
	setenv("ZEDCORD_PLATFORM", "ztos", 1);
	zedcord_reset_platform_cache();
	assert(zedcord_detect_platform() == PLAT_ZTOS);
	assert(strcmp(zedcord_platform_label(zedcord_detect_platform()), "ztOS") == 0);
	assert(platform_ztos_live_tiles_enabled());
	g_mock_ztos_accent = 0x00ABA9u;
	g_mock_accent_calls = g_mock_style_calls = g_mock_theme_calls = 0;
	platform_apply_theme_from_config(&cfg);
	assert(zmc.accent == 0x00ABA9u);
	assert(g_mock_accent_calls == 1 && g_mock_style_calls == 1 && g_mock_theme_calls == 1);

	/* ZTOS_LIVE_TILES=0 disables live tiles even on ztOS */
	setenv("ZTOS_LIVE_TILES", "0", 1);
	assert(!platform_ztos_live_tiles_enabled());
	unsetenv("ZTOS_LIVE_TILES");

	unsetenv("ZEDCORD_PLATFORM");
	zedcord_reset_platform_cache();
	printf("[PASS] test_accent_and_live_tile_gating\n");
}

static void test_legacy_migration(void) {
	char tmpl[] = "/tmp/zedcord_mig_XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char cfg_home[512], cache_home[512], data_home[512];
	snprintf(cfg_home, sizeof(cfg_home), "%s/cfg", root);
	snprintf(cache_home, sizeof(cache_home), "%s/cache", root);
	snprintf(data_home, sizeof(data_home), "%s/data", root);
	setenv("HOME", root, 1);
	setenv("XDG_CONFIG_HOME", cfg_home, 1);
	setenv("XDG_CACHE_HOME", cache_home, 1);
	setenv("XDG_DATA_HOME", data_home, 1);

	char p[640];
	snprintf(p, sizeof(p), "%s/ztdiscord", cfg_home);
	assert(platform_ensure_dir(p, 0700) == 0);
	snprintf(p, sizeof(p), "%s/ztdiscord/config", cfg_home);
	write_file_str(p, "token=legacy-tok\nusername=tester\n");

	snprintf(p, sizeof(p), "%s/ztdiscord/posters", cache_home);
	assert(platform_ensure_dir(p, 0700) == 0);
	snprintf(p, sizeof(p), "%s/ztdiscord/store.db", cache_home);
	write_file_str(p, "SQLITE_DATA");
	snprintf(p, sizeof(p), "%s/ztdiscord/posters/p1.bin", cache_home);
	write_file_str(p, "POSTER_DATA");
	snprintf(p, sizeof(p), "%s/ztdiscord/crash.log", cache_home);
	write_file_str(p, "OLD_CRASH");

	snprintf(p, sizeof(p), "%s/ztdiscord", data_home);
	assert(platform_ensure_dir(p, 0700) == 0);
	snprintf(p, sizeof(p), "%s/ztdiscord/extra.txt", data_home);
	write_file_str(p, "EXTRA");

	zedcord_migrate_legacy_dirs();

	char buf[128];
	snprintf(p, sizeof(p), "%s/zedcord/config", cfg_home);
	read_file_str(p, buf, sizeof(buf));
	assert(strstr(buf, "token=legacy-tok") != NULL);

	snprintf(p, sizeof(p), "%s/zedcord/store.db", cache_home);
	read_file_str(p, buf, sizeof(buf));
	assert(strcmp(buf, "SQLITE_DATA") == 0);

	snprintf(p, sizeof(p), "%s/zedcord/posters/p1.bin", cache_home);
	read_file_str(p, buf, sizeof(buf));
	assert(strcmp(buf, "POSTER_DATA") == 0);

	/* crash.log must be skipped */
	snprintf(p, sizeof(p), "%s/zedcord/crash.log", cache_home);
	assert(access(p, F_OK) != 0);

	snprintf(p, sizeof(p), "%s/zedcord/extra.txt", data_home);
	read_file_str(p, buf, sizeof(buf));
	assert(strcmp(buf, "EXTRA") == 0);

	/* Second run must NOT clobber existing zedcord config */
	snprintf(p, sizeof(p), "%s/zedcord/config", cfg_home);
	write_file_str(p, "token=new-tok\n");
	zedcord_migrate_legacy_dirs();
	read_file_str(p, buf, sizeof(buf));
	assert(strstr(buf, "token=new-tok") != NULL);

	char rm_cmd[640];
	snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", root);
	assert(system(rm_cmd) == 0);
	printf("[PASS] test_legacy_migration\n");
}

int main(void) {
	test_platform_labels_and_modes();
	test_accent_and_live_tile_gating();
	test_legacy_migration();
	printf("ALL V1.0.0 BETA RELEASE TESTS PASSED\n");
	return 0;
}
