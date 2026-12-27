#include "ztdiscord.h"
#include "ztlivetile.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <dbus/dbus.h>
#include <openssl/evp.h>

static pthread_mutex_t g_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_cfg_io_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ztd_config g_cfg;

static pthread_mutex_t g_dir_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_dir_cache[8][512];
static int g_dir_cache_n = 0;

static _Atomic int g_platform_cached = -1;

static bool xdg_base_dir(const char *env_name, const char *fallback_rel, char *out, size_t n) {
	const char *xdg = getenv(env_name);
	if (xdg && xdg[0]) {
		int w = snprintf(out, n, "%s", xdg);
		return w > 0 && (size_t)w < n;
	}
	const char *home = getenv("HOME");
	const char *base = (home && home[0]) ? home : "/tmp";
	int w = snprintf(out, n, "%s/%s", base, fallback_rel);
	return w > 0 && (size_t)w < n;
}

static bool str_contains_any_ci(const char *hay, const char *const *needles, size_t n) {
	if (!hay || !hay[0]) return false;
	for (size_t i = 0; i < n; i++) {
		if (strcasestr(hay, needles[i]) != NULL) return true;
	}
	return false;
}

static bool file_contains_any_ci(const char *path, const char *const *needles, size_t n) {
	FILE *f = fopen(path, "r");
	if (!f) return false;
	char line[512];
	bool found = false;
	while (fgets(line, sizeof(line), f)) {
		if (str_contains_any_ci(line, needles, n)) {
			found = true;
			break;
		}
	}
	fclose(f);
	return found;
}

void zedcord_reset_platform_cache(void) {
	atomic_store_explicit(&g_platform_cached, -1, memory_order_relaxed);
}

ZedcordPlatformMode zedcord_detect_platform(void) {
	int cached = atomic_load_explicit(&g_platform_cached, memory_order_relaxed);
	if (cached >= 0) return (ZedcordPlatformMode)cached;

	ZedcordPlatformMode mode = PLAT_DESKTOP_LINUX;
	const char *override = getenv("ZEDCORD_PLATFORM");
	if (override && override[0]) {
		if (strcasecmp(override, "ztos") == 0) {
			mode = PLAT_ZTOS;
			goto done;
		}
		if (strcasecmp(override, "mobile") == 0) {
			mode = PLAT_MOBILE_LINUX;
			goto done;
		}
		if (strcasecmp(override, "desktop") == 0) {
			mode = PLAT_DESKTOP_LINUX;
			goto done;
		}
	}

	/* Detect ztOS */
	bool is_ztos = false;
	if (access("/etc/ztos-release", F_OK) == 0 ||
	    access("/etc/ztos/target", F_OK) == 0 ||
	    access("/usr/local/bin/ztmetro", X_OK) == 0) {
		is_ztos = true;
	}
	if (!is_ztos) {
		const char *rt = getenv("XDG_RUNTIME_DIR");
		if (rt && rt[0]) {
			char path[512];
			int w = snprintf(path, sizeof(path), "%s/ztmetro.ctl", rt);
			if (w > 0 && (size_t)w < sizeof(path) && access(path, W_OK) == 0) is_ztos = true;
		}
	}
	if (!is_ztos) {
		const char *home = getenv("HOME");
		if (home && home[0]) {
			char path[512];
			int w = snprintf(path, sizeof(path), "%s/.config/ztmetro/config", home);
			if (w > 0 && (size_t)w < sizeof(path) && access(path, F_OK) == 0) is_ztos = true;
		}
	}
	if (!is_ztos) {
		const char *style = getenv("ZTRF_SHELL_STYLE");
		const char *scale = getenv("ZTMETRO_SCALE");
		const char *sess = getenv("ZTOS_SESSION");
		const char *tiles = getenv("ZTOS_LIVE_TILES");
		if ((style && style[0]) ||
		    (scale && scale[0]) ||
		    (sess && sess[0]) ||
		    (tiles && tiles[0] && strcmp(tiles, "0") != 0)) {
			is_ztos = true;
		}
	}
	if (is_ztos) {
		mode = PLAT_ZTOS;
		goto done;
	}

	/* Detect Mobile Linux */
	static const char *const mobile_desktops[] = {
		"phosh", "plasma-mobile", "plasmamobile", "sxmo", "lomiri"
	};
	static const char *const mobile_distros[] = {
		"postmarketos", "mobian", "ubports", "droidian"
	};
	const char *phosh_ver = getenv("PHOSH_VERSION");
	const char *sxmo_wm = getenv("SXMO_WM");
	if (str_contains_any_ci(getenv("XDG_CURRENT_DESKTOP"), mobile_desktops, sizeof(mobile_desktops) / sizeof(mobile_desktops[0])) ||
	    str_contains_any_ci(getenv("DESKTOP_SESSION"), mobile_desktops, sizeof(mobile_desktops) / sizeof(mobile_desktops[0])) ||
	    (phosh_ver && phosh_ver[0]) ||
	    (sxmo_wm && sxmo_wm[0]) ||
	    file_contains_any_ci("/etc/os-release", mobile_distros, sizeof(mobile_distros) / sizeof(mobile_distros[0]))) {
		mode = PLAT_MOBILE_LINUX;
		goto done;
	}

done:
	atomic_store_explicit(&g_platform_cached, (int)mode, memory_order_relaxed);
	return mode;
}

const char *zedcord_platform_label(ZedcordPlatformMode m) {
	switch (m) {
	case PLAT_ZTOS: return "ztOS";
	case PLAT_MOBILE_LINUX: return "Mobile Linux";
	case PLAT_DESKTOP_LINUX:
	default: return "Desktop Linux";
	}
}

bool zedcord_is_ztos(ZedcordPlatformMode m) {
	return m == PLAT_ZTOS;
}

static int copy_file_mode(const char *src, const char *dst, mode_t mode) {
	int sfd = open(src, O_RDONLY | O_NOFOLLOW);
	if (sfd < 0) return -1;
	int dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, mode & 0777);
	if (dfd < 0) {
		close(sfd);
		return -1;
	}
	uint8_t buf[16384];
	int rc = 0;
	for (;;) {
		ssize_t nr = read(sfd, buf, sizeof(buf));
		if (nr == 0) break;
		if (nr < 0) {
			if (errno == EINTR) continue;
			rc = -1;
			break;
		}
		ssize_t off = 0;
		while (off < nr) {
			ssize_t nw = write(dfd, buf + off, (size_t)(nr - off));
			if (nw < 0) {
				if (errno == EINTR) continue;
				rc = -1;
				break;
			}
			off += nw;
		}
		if (rc < 0) break;
	}
	if (rc == 0 && fchmod(dfd, mode & 0777) != 0) rc = -1;
	if (close(dfd) != 0) rc = -1;
	close(sfd);
	return rc;
}

static void remove_tree_rec(const char *path) {
	struct stat st;
	if (lstat(path, &st) != 0) return;
	if (!S_ISDIR(st.st_mode)) {
		unlink(path);
		return;
	}
	DIR *d = opendir(path);
	if (d) {
		struct dirent *ent;
		while ((ent = readdir(d)) != NULL) {
			if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
			char child[1024];
			int w = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
			if (w > 0 && (size_t)w < sizeof(child)) remove_tree_rec(child);
		}
		closedir(d);
	}
	rmdir(path);
}

static int copy_tree_rec(const char *src, const char *dst) {
	DIR *d = opendir(src);
	if (!d) return -1;
	int rc = 0;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
		if (strcmp(ent->d_name, "crash.log") == 0) continue;
		char sc[1024], dc[1024];
		int sw = snprintf(sc, sizeof(sc), "%s/%s", src, ent->d_name);
		int dw = snprintf(dc, sizeof(dc), "%s/%s", dst, ent->d_name);
		if (sw <= 0 || (size_t)sw >= sizeof(sc) || dw <= 0 || (size_t)dw >= sizeof(dc)) {
			rc = -1;
			break;
		}
		struct stat st;
		if (lstat(sc, &st) != 0) {
			rc = -1;
			break;
		}
		if (S_ISDIR(st.st_mode)) {
			if (mkdir(dc, 0700) != 0) {
				rc = -1;
				break;
			}
			if (copy_tree_rec(sc, dc) != 0) {
				rc = -1;
				break;
			}
		} else if (S_ISREG(st.st_mode)) {
			if (copy_file_mode(sc, dc, st.st_mode) != 0) {
				rc = -1;
				break;
			}
		}
		/* Skip symlinks, FIFOs, sockets, and device nodes */
	}
	closedir(d);
	return rc;
}

static void migrate_one_base(const char *base) {
	if (!base || !base[0]) return;
	char src[768], dst[768], tmp[832];
	int sw = snprintf(src, sizeof(src), "%s/ztdiscord", base);
	int dw = snprintf(dst, sizeof(dst), "%s/zedcord", base);
	int tw = snprintf(tmp, sizeof(tmp), "%s/zedcord.migrating.%ld", base, (long)getpid());
	if (sw <= 0 || (size_t)sw >= sizeof(src) ||
	    dw <= 0 || (size_t)dw >= sizeof(dst) ||
	    tw <= 0 || (size_t)tw >= sizeof(tmp)) {
		return;
	}
	struct stat st;
	if (stat(dst, &st) == 0) return; /* never clobber existing zedcord dir */
	if (lstat(src, &st) != 0 || !S_ISDIR(st.st_mode)) return;
	remove_tree_rec(tmp);
	if (mkdir(tmp, 0700) != 0) return;
	if (copy_tree_rec(src, tmp) == 0) {
		if (rename(tmp, dst) != 0) remove_tree_rec(tmp);
	} else {
		remove_tree_rec(tmp);
	}
}

void zedcord_migrate_legacy_dirs(void) {
	static const struct {
		const char *env_name;
		const char *fallback_rel;
	} bases[3] = {
		{ "XDG_CONFIG_HOME", ".config" },
		{ "XDG_CACHE_HOME", ".cache" },
		{ "XDG_DATA_HOME", ".local/share" },
	};
	for (size_t i = 0; i < 3; i++) {
		char base[512];
		if (xdg_base_dir(bases[i].env_name, bases[i].fallback_rel, base, sizeof(base))) {
			migrate_one_base(base);
		}
	}
}

int platform_ensure_dir(const char *path, unsigned mode) {
	if (!path || !path[0]) return -1;
	size_t len = strlen(path);
	if (len >= 512) return -1;
	pthread_mutex_lock(&g_dir_lock);
	for (int i = 0; i < g_dir_cache_n; i++) {
		if (strcmp(g_dir_cache[i], path) == 0) {
			pthread_mutex_unlock(&g_dir_lock);
			return 0;
		}
	}
	pthread_mutex_unlock(&g_dir_lock);
	char tmp[512];
	memcpy(tmp, path, len + 1);
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
			*p = '/';
		}
	}
	if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
	pthread_mutex_lock(&g_dir_lock);
	bool found = false;
	for (int i = 0; i < g_dir_cache_n; i++) {
		if (strcmp(g_dir_cache[i], path) == 0) { found = true; break; }
	}
	if (!found && g_dir_cache_n < 8) {
		memcpy(g_dir_cache[g_dir_cache_n], path, len + 1);
		g_dir_cache_n++;
	}
	pthread_mutex_unlock(&g_dir_lock);
	return 0;
}

void platform_config_path(char *out, size_t n) {
	char base[440], dir[480];
	xdg_base_dir("XDG_CONFIG_HOME", ".config", base, sizeof(base));
	snprintf(dir, sizeof(dir), "%s/zedcord", base);
	platform_ensure_dir(dir, 0700);
	snprintf(out, n, "%s/config", dir);
}

void platform_cache_dir(char *out, size_t n) {
	char base[440];
	xdg_base_dir("XDG_CACHE_HOME", ".cache", base, sizeof(base));
	snprintf(out, n, "%s/zedcord", base);
	platform_ensure_dir(out, 0700);
}

void platform_data_dir(char *out, size_t n) {
	char base[440];
	xdg_base_dir("XDG_DATA_HOME", ".local/share", base, sizeof(base));
	snprintf(out, n, "%s/zedcord", base);
	platform_ensure_dir(out, 0700);
}

void platform_db_path(char *out, size_t n) {
	char dir[480];
	platform_cache_dir(dir, sizeof(dir));
	snprintf(out, n, "%s/store.db", dir);
}

void platform_avatar_dir(char *out, size_t n) {
	char dir[440];
	platform_cache_dir(dir, sizeof(dir));
	snprintf(out, n, "%s/avatars", dir);
	platform_ensure_dir(out, 0700);
}

void platform_media_dir(char *out, size_t n) {
	char dir[440];
	platform_cache_dir(dir, sizeof(dir));
	snprintf(out, n, "%s/media", dir);
	platform_ensure_dir(out, 0700);
}

void platform_poster_dir(char *out, size_t n) {
	char dir[440];
	platform_cache_dir(dir, sizeof(dir));
	snprintf(out, n, "%s/posters", dir);
	platform_ensure_dir(out, 0700);
}

void platform_downloads_dir(char *out, size_t n) {
	const char *home = getenv("HOME");
	snprintf(out, n, "%s/Downloads", home && home[0] ? home : "/tmp");
	platform_ensure_dir(out, 0755);
}

bool platform_ztos_live_tiles_enabled(void) {
	if (!zedcord_is_ztos(zedcord_detect_platform())) return false;
	const char *env = getenv("ZTOS_LIVE_TILES");
	if (env && env[0] && strcmp(env, "0") == 0) return false;
	return true;
}

uint32_t platform_parse_accent(const char *val) {
	if (!val || !val[0]) return ZEDCORD_DEFAULT_GREY_ACCENT_RGB;
	if (val[0] == '#') val++;
	if (strcasecmp(val, "grey") == 0 || strcasecmp(val, "gray") == 0) return ZEDCORD_DEFAULT_GREY_ACCENT_RGB;
	if (strcasecmp(val, "blurple") == 0) return 0x5865F2;
	if (strcasecmp(val, "blue") == 0) return 0x0078D7;
	if (strcasecmp(val, "cyan") == 0) return 0x1BA1E2;
	if (strcasecmp(val, "teal") == 0) return 0x00ABA9;
	if (strcasecmp(val, "green") == 0) return 0x60A917;
	if (strcasecmp(val, "orange") == 0) return 0xFA6800;
	if (strcasecmp(val, "red") == 0) return 0xE51400;
	if (strcasecmp(val, "pink") == 0) return 0xF472D0;
	if (strcasecmp(val, "purple") == 0) return 0x6A00FF;
	char *end = NULL;
	unsigned long v = strtoul(val, &end, 16);
	if (end && end != val) return (uint32_t)(v & 0xFFFFFFu);
	return ZEDCORD_DEFAULT_GREY_ACCENT_RGB;
}

void platform_apply_theme_from_config(const struct ztd_config *cfg) {
	const char *env_accent = getenv("ZEDCORD_ACCENT");
	if (!env_accent || !env_accent[0]) env_accent = getenv("ZTDISCORD_ACCENT");
	const char *env_theme = getenv("ZEDCORD_THEME");
	if (!env_theme || !env_theme[0]) env_theme = getenv("ZTDISCORD_THEME");

	if (zedcord_is_ztos(zedcord_detect_platform())) {
		zmc.accent = zmc_config_accent();
		zmc_config_style();
		zmc_config_theme();
		if (env_accent && env_accent[0]) zmc.accent = platform_parse_accent(env_accent);
		if (env_theme && env_theme[0]) {
			zmc.theme = (strcasecmp(env_theme, "light") == 0) ? ZMC_THEME_LIGHT : ZMC_THEME_DARK;
		}
		return;
	}

	zmc.style = ZMC_STYLE_METRO;
	if (env_accent && env_accent[0]) zmc.accent = platform_parse_accent(env_accent);
	else if (cfg && cfg->accent[0]) zmc.accent = platform_parse_accent(cfg->accent);
	else zmc.accent = ZEDCORD_DEFAULT_GREY_ACCENT_RGB;

	if (env_theme && env_theme[0]) {
		zmc.theme = (strcasecmp(env_theme, "light") == 0) ? ZMC_THEME_LIGHT : ZMC_THEME_DARK;
	} else if (cfg && strcasecmp(cfg->theme, "light") == 0) {
		zmc.theme = ZMC_THEME_LIGHT;
	} else {
		zmc.theme = ZMC_THEME_DARK;
	}
}

static void dbus_send_notification(const char *title, const char *body) {
	DBusError err;
	dbus_error_init(&err);
	DBusConnection *conn = dbus_bus_get(DBUS_BUS_SESSION, &err);
	if (!conn || dbus_error_is_set(&err)) {
		if (conn) dbus_connection_unref(conn);
		if (dbus_error_is_set(&err)) dbus_error_free(&err);
		return;
	}
	DBusMessage *msg = dbus_message_new_method_call(
		"org.freedesktop.Notifications",
		"/org/freedesktop/Notifications",
		"org.freedesktop.Notifications",
		"Notify");
	if (!msg) {
		dbus_connection_unref(conn);
		return;
	}
	const char *app_name = ZEDCORD_APP_NAME;
	const char *icon = "zedcord";
	dbus_uint32_t replaces_id = 0;
	dbus_int32_t timeout = 4000;
	DBusMessageIter args, actions, hints;
	dbus_message_iter_init_append(msg, &args);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &app_name);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_UINT32, &replaces_id);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &icon);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &title);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &body);
	dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "s", &actions);
	dbus_message_iter_close_container(&args, &actions);
	dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &hints);
	dbus_message_iter_close_container(&args, &hints);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_INT32, &timeout);
	dbus_connection_send(conn, msg, NULL);
	dbus_connection_flush(conn);
	dbus_message_unref(msg);
	dbus_connection_unref(conn);
}

void platform_notify(const char *title, const char *body, int unread_count) {
	if (!title) title = ZEDCORD_APP_NAME;
	if (!body) body = "";
	if (platform_ztos_live_tiles_enabled()) {
		char count_buf[16];
		snprintf(count_buf, sizeof(count_buf), "%d", unread_count > 0 ? unread_count : 0);
		struct zt_live_tile t = {
			.title = ZEDCORD_APP_NAME,
			.value = unread_count > 0 ? count_buf : "",
			.sub = title,
			.lines = { body, NULL, NULL },
			.anim = "flip",
			.count = unread_count,
			.progress = -1,
		};
		zt_live_tile_write("zedcord", &t);
	} else {
		dbus_send_notification(title, body);
	}
}

void platform_clear_live_tile(void) {
	if (platform_ztos_live_tiles_enabled()) zt_live_tile_clear("zedcord");
}

uint64_t platform_now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

uint64_t platform_now_ms(void) {
	return platform_now_us() / 1000ULL;
}

int64_t platform_wall_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

void platform_copy_text(const char *text) {
	if (!text || !text[0]) return;
	(void)zmc_clipboard_set_text(text);
}

bool platform_b64_encode(const uint8_t *in, size_t len, char *out, size_t out_n) {
	size_t need = 4 * ((len + 2) / 3) + 1;
	if (!out || out_n < need) return false;
	int n = EVP_EncodeBlock((unsigned char *)out, in, (int)len);
	if (n < 0) return false;
	out[n] = '\0';
	return true;
}

bool platform_b64url_encode_nopad(const uint8_t *in, size_t len, char *out, size_t out_n) {
	if (!platform_b64_encode(in, len, out, out_n)) return false;
	size_t n = strlen(out);
	while (n > 0 && out[n - 1] == '=') out[--n] = '\0';
	for (size_t i = 0; i < n; i++) {
		if (out[i] == '+') out[i] = '-';
		else if (out[i] == '/') out[i] = '_';
	}
	return true;
}

int platform_b64_decode(const char *in, uint8_t *out, size_t out_cap) {
	if (!in || !out) return -1;
	size_t len = strlen(in);
	size_t padded_len = (len + 3) & ~(size_t)3;
	char stack_tmp[2056];
	char *tmp = (padded_len + 1 <= sizeof(stack_tmp)) ? stack_tmp : malloc(padded_len + 1);
	if (!tmp) return -1;
	for (size_t i = 0; i < len; i++) {
		char c = in[i];
		if (c == '-') c = '+';
		else if (c == '_') c = '/';
		tmp[i] = c;
	}
	for (size_t i = len; i < padded_len; i++) tmp[i] = '=';
	tmp[padded_len] = '\0';
	size_t pad = 0;
	if (padded_len >= 1 && tmp[padded_len - 1] == '=') pad++;
	if (padded_len >= 2 && tmp[padded_len - 2] == '=') pad++;
	size_t max_out = (padded_len / 4) * 3;
	if (out_cap < max_out) {
		if (tmp != stack_tmp) free(tmp);
		return -1;
	}
	int n = EVP_DecodeBlock(out, (const unsigned char *)tmp, (int)padded_len);
	if (tmp != stack_tmp) free(tmp);
	if (n < 0) return -1;
	n -= (int)pad;
	return n >= 0 ? n : -1;
}

bool platform_sha256(const uint8_t *in, size_t len, uint8_t out[32]) {
	unsigned int olen = 0;
	return EVP_Digest(in, len, out, &olen, EVP_sha256(), NULL) == 1 && olen == 32;
}

void platform_build_super_properties(char *out, size_t n) {
	const char *json =
		"{\"os\":\"Linux\",\"browser\":\"Chrome\",\"device\":\"\","
		"\"system_locale\":\"en-US\",\"browser_user_agent\":\"" ZTD_WEB_UA "\","
		"\"browser_version\":\"131.0.0.0\",\"os_version\":\"\","
		"\"referrer\":\"\",\"referring_domain\":\"\","
		"\"referrer_current\":\"\",\"referring_domain_current\":\"\","
		"\"release_channel\":\"stable\",\"client_build_number\":358000,"
		"\"client_event_source\":null}";
	platform_b64_encode((const uint8_t *)json, strlen(json), out, n);
}

static void unescape_cfg_val(const char *src, char *out, size_t n) {
	size_t j = 0;
	for (size_t i = 0; src[i] && j + 1 < n; i++) {
		if (src[i] == '\\' && src[i + 1] == 'n') { out[j++] = '\n'; i++; }
		else if (src[i] == '\\' && src[i + 1] == '\\') { out[j++] = '\\'; i++; }
		else out[j++] = src[i];
	}
	out[j] = '\0';
}

static void write_escaped_cfg(FILE *f, const char *key, const char *val) {
	fprintf(f, "%s=", key);
	for (const char *p = val; *p; p++) {
		if (*p == '\n') fputs("\\n", f);
		else if (*p == '\\') fputs("\\\\", f);
		else if (*p != '\r') fputc(*p, f);
	}
	fputc('\n', f);
}

bool config_load(struct ztd_config *cfg) {
	char path[544];
	platform_config_path(path, sizeof(path));
	struct ztd_config tmp;
	memset(&tmp, 0, sizeof(tmp));
	snprintf(tmp.status, sizeof(tmp.status), "online");
	FILE *f = fopen(path, "r");
	if (!f) {
		pthread_mutex_lock(&g_cfg_lock);
		g_cfg = tmp;
		pthread_mutex_unlock(&g_cfg_lock);
		if (cfg) *cfg = tmp;
		return false;
	}
	char line[1024];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (strncmp(line, "token=", 6) == 0) snprintf(tmp.token, sizeof(tmp.token), "%.255s", line + 6);
		else if (strncmp(line, "user_id=", 8) == 0) snprintf(tmp.user_id, sizeof(tmp.user_id), "%.31s", line + 8);
		else if (strncmp(line, "username=", 9) == 0) snprintf(tmp.username, sizeof(tmp.username), "%.95s", line + 9);
		else if (strncmp(line, "global_name=", 12) == 0) snprintf(tmp.global_name, sizeof(tmp.global_name), "%.95s", line + 12);
		else if (strncmp(line, "avatar=", 7) == 0) snprintf(tmp.avatar, sizeof(tmp.avatar), "%.95s", line + 7);
		else if (strncmp(line, "status=", 7) == 0) snprintf(tmp.status, sizeof(tmp.status), "%.23s", line + 7);
		else if (strncmp(line, "custom_status=", 14) == 0) unescape_cfg_val(line + 14, tmp.custom_status, sizeof(tmp.custom_status));
		else if (strncmp(line, "bio=", 4) == 0) unescape_cfg_val(line + 4, tmp.bio, sizeof(tmp.bio));
		else if (strncmp(line, "pronouns=", 9) == 0) unescape_cfg_val(line + 9, tmp.pronouns, sizeof(tmp.pronouns));
		else if (strncmp(line, "clan_tag=", 9) == 0) snprintf(tmp.clan_tag, sizeof(tmp.clan_tag), "%.15s", line + 9);
		else if (strncmp(line, "accent=", 7) == 0) snprintf(tmp.accent, sizeof(tmp.accent), "%.31s", line + 7);
		else if (strncmp(line, "theme=", 6) == 0) snprintf(tmp.theme, sizeof(tmp.theme), "%.15s", line + 6);
		else if (strncmp(line, "session_id=", 11) == 0) snprintf(tmp.session_id, sizeof(tmp.session_id), "%.127s", line + 11);
		else if (strncmp(line, "resume_url=", 11) == 0) snprintf(tmp.resume_url, sizeof(tmp.resume_url), "%.255s", line + 11);
		else if (strncmp(line, "seq=", 4) == 0) tmp.seq = strtoll(line + 4, NULL, 10);
		else if (strncmp(line, "premium_type=", 13) == 0) tmp.premium_type = atoi(line + 13);
	}
	fclose(f);
	pthread_mutex_lock(&g_cfg_lock);
	g_cfg = tmp;
	pthread_mutex_unlock(&g_cfg_lock);
	g_app.self_premium_type = tmp.premium_type;
	if (cfg) *cfg = tmp;
	return tmp.token[0] != '\0';
}

static bool config_write_disk_locked(const struct ztd_config *cfg) {
	char path[544], tmp_path[608];
	platform_config_path(path, sizeof(path));
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d.%lu", path, (int)getpid(), (unsigned long)pthread_self());
	int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) return false;
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		unlink(tmp_path);
		return false;
	}
	if (cfg->token[0]) fprintf(f, "token=%s\n", cfg->token);
	if (cfg->user_id[0]) fprintf(f, "user_id=%s\n", cfg->user_id);
	if (cfg->username[0]) fprintf(f, "username=%s\n", cfg->username);
	if (cfg->global_name[0]) fprintf(f, "global_name=%s\n", cfg->global_name);
	if (cfg->avatar[0]) fprintf(f, "avatar=%s\n", cfg->avatar);
	if (cfg->status[0]) fprintf(f, "status=%s\n", cfg->status);
	if (cfg->custom_status[0]) write_escaped_cfg(f, "custom_status", cfg->custom_status);
	if (cfg->bio[0]) write_escaped_cfg(f, "bio", cfg->bio);
	if (cfg->pronouns[0]) write_escaped_cfg(f, "pronouns", cfg->pronouns);
	if (cfg->clan_tag[0]) fprintf(f, "clan_tag=%s\n", cfg->clan_tag);
	if (cfg->accent[0]) fprintf(f, "accent=%s\n", cfg->accent);
	if (cfg->theme[0]) fprintf(f, "theme=%s\n", cfg->theme);
	if (cfg->session_id[0]) fprintf(f, "session_id=%s\n", cfg->session_id);
	if (cfg->resume_url[0]) fprintf(f, "resume_url=%s\n", cfg->resume_url);
	if (cfg->seq > 0) fprintf(f, "seq=%lld\n", (long long)cfg->seq);
	if (cfg->premium_type > 0) fprintf(f, "premium_type=%d\n", cfg->premium_type);
	fflush(f);
	fsync(fileno(f));
	fclose(f);
	chmod(tmp_path, 0600);
	if (rename(tmp_path, path) != 0) {
		unlink(tmp_path);
		return false;
	}
	return true;
}

bool config_save(const struct ztd_config *cfg) {
	if (!cfg) return false;
	pthread_mutex_lock(&g_cfg_io_lock);
	pthread_mutex_lock(&g_cfg_lock);
	g_cfg = *cfg;
	struct ztd_config snap = g_cfg;
	pthread_mutex_unlock(&g_cfg_lock);
	bool ok = config_write_disk_locked(&snap);
	pthread_mutex_unlock(&g_cfg_io_lock);
	return ok;
}

void config_flush_now(void) {
	pthread_mutex_lock(&g_cfg_io_lock);
	pthread_mutex_lock(&g_cfg_lock);
	struct ztd_config snap = g_cfg;
	pthread_mutex_unlock(&g_cfg_lock);
	(void)config_write_disk_locked(&snap);
	pthread_mutex_unlock(&g_cfg_io_lock);
}

void config_clear_token(struct ztd_config *cfg) {
	memset(cfg->token, 0, sizeof(cfg->token));
	memset(cfg->user_id, 0, sizeof(cfg->user_id));
	memset(cfg->username, 0, sizeof(cfg->username));
	memset(cfg->global_name, 0, sizeof(cfg->global_name));
	memset(cfg->avatar, 0, sizeof(cfg->avatar));
	memset(cfg->custom_status, 0, sizeof(cfg->custom_status));
	memset(cfg->bio, 0, sizeof(cfg->bio));
	memset(cfg->pronouns, 0, sizeof(cfg->pronouns));
	memset(cfg->clan_tag, 0, sizeof(cfg->clan_tag));
	memset(cfg->session_id, 0, sizeof(cfg->session_id));
	memset(cfg->resume_url, 0, sizeof(cfg->resume_url));
	cfg->seq = 0;
	cfg->premium_type = 0;
	config_save(cfg);
}

struct ztd_config config_snapshot(void) {
	pthread_mutex_lock(&g_cfg_lock);
	struct ztd_config copy = g_cfg;
	pthread_mutex_unlock(&g_cfg_lock);
	return copy;
}

void config_set(const struct ztd_config *cfg) {
	if (!cfg) return;
	pthread_mutex_lock(&g_cfg_lock);
	g_cfg = *cfg;
	pthread_mutex_unlock(&g_cfg_lock);
	g_app.self_premium_type = cfg->premium_type;
	async_config_save_deferred();
}
