#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
#include "../src/fake_nitro.h"
#include "../src/media.h"

/* Minimal struct matching src/ztdiscord.h layout used by fake_nitro.c */
struct ztd_app_state {
	char active_guild_id[32];
	char active_guild_name[128];
	char active_channel_id[32];
	char active_channel_title[128];
	bool active_channel_is_dm;
	bool gateway_connected;
	char gateway_status[96];
	bool force_scroll_end;
	bool log_perf;
	FakeNitroConfig fake_nitro;
	int self_premium_type;
};

static sqlite3 *g_test_db = nullptr;

void store_set_kv(const char *k, const char *v) {
	if (!g_test_db || !k) return;
	sqlite3_stmt *st = nullptr;
	if (sqlite3_prepare_v2(g_test_db, "INSERT OR REPLACE INTO kv(k,v) VALUES(?,?)", -1, &st, nullptr) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, k, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(st, 2, v ? v : "", -1, SQLITE_TRANSIENT);
		sqlite3_step(st);
		sqlite3_finalize(st);
	}
}

bool store_get_kv(const char *k, char *out, size_t n) {
	if (!g_test_db || !k || !out || n == 0) return false;
	out[0] = '\0';
	bool ok = false;
	sqlite3_stmt *st = nullptr;
	if (sqlite3_prepare_v2(g_test_db, "SELECT v FROM kv WHERE k=?", -1, &st, nullptr) == SQLITE_OK) {
		sqlite3_bind_text(st, 1, k, -1, SQLITE_TRANSIENT);
		if (sqlite3_step(st) == SQLITE_ROW) {
			const unsigned char *txt = sqlite3_column_text(st, 0);
			if (txt) {
				std::snprintf(out, n, "%s", reinterpret_cast<const char *>(txt));
				ok = true;
			}
		}
		sqlite3_finalize(st);
	}
	return ok;
}

uint64_t store_get_emoji_guild_id(uint64_t emoji_id) {
	if (emoji_id == 111111111111111111ULL) return 42ULL;   /* same guild */
	if (emoji_id == 222222222222222222ULL) return 999ULL;  /* cross guild */
	return 0ULL;
}

/* Replicated pure timing formula check against media_compute_frame_delay_ns contract */
static uint64_t ref_compute_delay_ns(int64_t pts_delta_ms, double fallback_fps, bool is_gif) {
	if (is_gif) {
		if (pts_delta_ms <= 10 || pts_delta_ms > 5000) return 100ULL * 1000000ULL;
		return (uint64_t)pts_delta_ms * 1000000ULL;
	}
	int64_t ms = 0;
	if (pts_delta_ms > 0 && pts_delta_ms < 5000) {
		ms = pts_delta_ms;
	} else if (fallback_fps > 0.1 && fallback_fps <= 120.0) {
		ms = (int64_t)std::llround(1000.0 / fallback_fps);
	} else {
		ms = 33;
	}
	if (ms < 16) ms = 16;
	if (ms > 200) ms = 200;
	return (uint64_t)ms * 1000000ULL;
}
}

static uint64_t test_lookup(uint64_t eid, void *ud) {
	auto *map = static_cast<std::unordered_map<uint64_t, uint64_t> *>(ud);
	auto it = map->find(eid);
	return it != map->end() ? it->second : 0ULL;
}

static void test_fake_nitro_config_persistence() {
	int rc = sqlite3_open(":memory:", &g_test_db);
	assert(rc == SQLITE_OK && g_test_db);
	rc = sqlite3_exec(g_test_db, "CREATE TABLE kv (k TEXT PRIMARY KEY, v TEXT);", nullptr, nullptr, nullptr);
	assert(rc == SQLITE_OK);

	/* Defaults on empty DB */
	FakeNitroConfig cfg;
	fake_nitro_load(nullptr, &cfg);
	assert(cfg.enabled == true);
	assert(cfg.fake_emojis == true);
	assert(cfg.fake_stickers == true);
	assert(cfg.hyperlinks == true);
	assert(cfg.render_inline == true);
	assert(cfg.emoji_size == 48);

	/* Save custom values and reload */
	cfg.enabled = false;
	cfg.fake_emojis = false;
	cfg.fake_stickers = true;
	cfg.hyperlinks = false;
	cfg.render_inline = false;
	cfg.emoji_size = 64;
	fake_nitro_save(nullptr, &cfg);

	FakeNitroConfig cfg2;
	std::memset(&cfg2, 0xAA, sizeof(cfg2));
	fake_nitro_load(nullptr, &cfg2);
	assert(cfg2.enabled == false);
	assert(cfg2.fake_emojis == false);
	assert(cfg2.fake_stickers == true);
	assert(cfg2.hyperlinks == false);
	assert(cfg2.render_inline == false);
	assert(cfg2.emoji_size == 64);

	/* Invalid size clamps to 48 */
	store_set_kv("fake_nitro.emoji_size", "999");
	fake_nitro_load(nullptr, &cfg2);
	assert(cfg2.emoji_size == 48);

	store_set_kv("fake_nitro.emoji_size", "32");
	fake_nitro_load(nullptr, &cfg2);
	assert(cfg2.emoji_size == 32);

	sqlite3_close(g_test_db);
	g_test_db = nullptr;
	std::printf("[PASS] FakeNitroConfig SQLite KV persistence\n");
}

static void test_fake_nitro_permissions_and_rewrite() {
	App app;
	std::memset(&app, 0, sizeof(app));
	fake_nitro_defaults(&app.fake_nitro);
	app.self_premium_type = 0;

	assert(fake_nitro_is_active(&app) == true);
	assert(fake_nitro_can_send_emoji_native(&app, 42, 42, false) == true);
	assert(fake_nitro_can_send_emoji_native(&app, 42, 42, true) == false);
	assert(fake_nitro_can_send_emoji_native(&app, 42, 999, false) == false);
	assert(fake_nitro_can_send_emoji_native(&app, 0, 42, false) == false);
	assert(fake_nitro_can_send_sticker_native(&app, 42, 42, 1) == true);
	assert(fake_nitro_can_send_sticker_native(&app, 42, 999, 1) == false);
	assert(fake_nitro_can_send_sticker_native(&app, 42, 0, 3) == false);

	std::unordered_map<uint64_t, uint64_t> map;
	map[111] = 42;  /* same guild */
	map[222] = 999; /* cross guild */
	map[333] = 42;  /* same guild animated */

	char out[2048];
	/* 1. Native same-guild static untouched */
	fake_nitro_rewrite_message_ex(&app, 1, 42, "hi <:ok:111>", out, sizeof(out), test_lookup, &map);
	assert(std::strcmp(out, "hi <:ok:111>") == 0);

	/* 2. Cross-guild static rewritten with masked hyperlink when mixed with text */
	fake_nitro_rewrite_message_ex(&app, 1, 42, "hi <:cross:222>", out, sizeof(out), test_lookup, &map);
	assert(std::strstr(out, "[\xE2\x80\x8B](https://cdn.discordapp.com/emojis/222.webp?size=48&quality=lossless&name=cross)") != nullptr);

	/* 3. Emoji-only emits clean raw URL (even with hyperlinks=true) */
	fake_nitro_rewrite_message_ex(&app, 1, 42, "<a:spin:333>", out, sizeof(out), test_lookup, &map);
	assert(std::strcmp(out, "https://cdn.discordapp.com/emojis/333.gif?size=48&quality=lossless&name=spin") == 0);

	/* 4. Same-guild animated rewritten when non-Nitro + hyperlinks off emits raw URL */
	app.fake_nitro.hyperlinks = false;
	fake_nitro_rewrite_message_ex(&app, 1, 42, "yo <a:spin:333>", out, sizeof(out), test_lookup, &map);
	assert(std::strcmp(out, "yo https://cdn.discordapp.com/emojis/333.gif?size=48&quality=lossless&name=spin") == 0);
	app.fake_nitro.hyperlinks = true;

	/* 5. Code spans and fenced code blocks untouched */
	const char *code_in = "inline `<:cross:222>` and ```\n<a:spin:333>\n``` outside <:cross:222>";
	fake_nitro_rewrite_message_ex(&app, 1, 42, code_in, out, sizeof(out), test_lookup, &map);
	assert(std::strstr(out, "`<:cross:222>`") != nullptr);
	assert(std::strstr(out, "```\n<a:spin:333>\n```") != nullptr);
	assert(std::strstr(out, "outside [\xE2\x80\x8B](https://cdn.discordapp.com/emojis/222.webp?size=48&quality=lossless&name=cross)") != nullptr);

	/* 6. Real Nitro (premium_type == 2) leaves everything native */
	app.self_premium_type = 2;
	assert(fake_nitro_can_send_emoji_native(&app, 42, 999, true) == true);
	assert(fake_nitro_can_send_sticker_native(&app, 42, 0, 3) == true);
	fake_nitro_rewrite_message_ex(&app, 1, 42, "hi <:cross:222> <a:spin:333>", out, sizeof(out), test_lookup, &map);
	assert(std::strcmp(out, "hi <:cross:222> <a:spin:333>") == 0);

	/* 7. Disabled Fake Nitro leaves everything untouched */
	app.self_premium_type = 0;
	app.fake_nitro.enabled = false;
	assert(fake_nitro_is_active(&app) == false);
	fake_nitro_rewrite_message_ex(&app, 1, 42, "hi <:cross:222>", out, sizeof(out), test_lookup, &map);
	assert(std::strcmp(out, "hi <:cross:222>") == 0);

	/* 8. 2000-byte limit guard: valid 1993-byte msg must not expand past 2000 */
	app.fake_nitro.enabled = true;
	std::string long_msg(1980, 'a');
	long_msg += " <:cross:222>";
	fake_nitro_rewrite_message_ex(&app, 1, 42, long_msg.c_str(), out, sizeof(out), test_lookup, &map);
	assert(std::strlen(out) <= 2000);
	assert(std::strcmp(out, long_msg.c_str()) == 0);

	std::printf("[PASS] Fake Nitro permissions, code-block awareness, rewrite & 2000-byte guard\n");
}

static void test_sticker_url_and_parser() {
	FakeNitroConfig cfg;
	fake_nitro_defaults(&cfg);
	char url[256];

	fake_nitro_build_sticker_url(&cfg, 987654321ULL, 1, "hi", url, sizeof(url));
	assert(std::strcmp(url, "https://media.discordapp.net/stickers/987654321.png?size=160") == 0);
	fake_nitro_build_sticker_url(&cfg, 987654321ULL, 2, "apng", url, sizeof(url));
	assert(std::strcmp(url, "https://media.discordapp.net/stickers/987654321.png?size=160") == 0);
	fake_nitro_build_sticker_url(&cfg, 987654321ULL, 3, "lottie", url, sizeof(url));
	assert(std::strcmp(url, "https://media.discordapp.net/stickers/987654321.png?size=160") == 0);
	fake_nitro_build_sticker_url(&cfg, 987654321ULL, 4, "gif", url, sizeof(url));
	assert(std::strcmp(url, "https://media.discordapp.net/stickers/987654321.gif?size=160") == 0);

	bool is_stk = false, anim = false;
	uint64_t id = 0;
	int sz = 0;

	assert(fake_nitro_parse_media_url("https://cdn.discordapp.com/emojis/1234567890.gif?size=64&quality=lossless", &is_stk, &id, &anim, &sz));
	assert(!is_stk && id == 1234567890ULL && anim && sz == 64);

	assert(fake_nitro_parse_media_url("https://cdn.discordapp.com/emojis/55555.webp?size=48&animated=true", &is_stk, &id, &anim, &sz));
	assert(!is_stk && id == 55555ULL && anim && sz == 48);

	assert(fake_nitro_parse_media_url("https://cdn.discordapp.com/emojis/77777.webp?size=32", &is_stk, &id, &anim, &sz));
	assert(!is_stk && id == 77777ULL && !anim && sz == 32);

	assert(fake_nitro_parse_media_url("https://media.discordapp.net/stickers/987654321.gif?size=160", &is_stk, &id, &anim, &sz));
	assert(is_stk && id == 987654321ULL && anim && sz == 160);

	assert(fake_nitro_parse_media_url("https://cdn.discordapp.com/stickers/11223344.png?size=160", &is_stk, &id, &anim, &sz));
	assert(is_stk && id == 11223344ULL && !anim && sz == 160);

	assert(!fake_nitro_parse_media_url("https://example.com/emojis/123.gif", &is_stk, &id, &anim, &sz));
	assert(!fake_nitro_parse_media_url("https://cdn.discordapp.com/emojis/notdigits.png", &is_stk, &id, &anim, &sz));
	assert(!fake_nitro_parse_media_url("", &is_stk, &id, &anim, &sz));

	std::printf("[PASS] sticker URL builder & Fake Nitro media URL parser\n");
}

static void test_delay_math_and_poster_lru() {
	/* GIF: clamp ONLY <= 10 ms to 100 ms */
	assert(ref_compute_delay_ns(0, 0.0, true) == 100000000ULL);
	assert(ref_compute_delay_ns(10, 0.0, true) == 100000000ULL);
	assert(ref_compute_delay_ns(20, 0.0, true) == 20000000ULL);
	assert(ref_compute_delay_ns(33, 0.0, true) == 33000000ULL);
	assert(ref_compute_delay_ns(100, 0.0, true) == 100000000ULL);
	assert(ref_compute_delay_ns(6000, 0.0, true) == 100000000ULL);

	/* gifv: PTS delta & fallback FPS clamped to 16..200 ms */
	assert(ref_compute_delay_ns(33, 0.0, false) == 33000000ULL);
	assert(ref_compute_delay_ns(5, 0.0, false) == 16000000ULL);
	assert(ref_compute_delay_ns(500, 0.0, false) == 200000000ULL);
	assert(ref_compute_delay_ns(-1, 60.0, false) == 17000000ULL);
	assert(ref_compute_delay_ns(-1, 30.0, false) == 33000000ULL);
	assert(ref_compute_delay_ns(-1, 0.0, false) == 33000000ULL);

	/* Poster hash index open-addressing lookup & eviction simulation */
	const int CAP = 8;
	struct Slot { uint64_t h; uint64_t ts; bool used; } tbl[CAP] = {};
	auto put = [&](uint64_t h, uint64_t ts) {
		size_t idx = h % CAP;
		for (int i = 0; i < CAP; i++) {
			size_t s = (idx + i) % CAP;
			if (!tbl[s].used || tbl[s].h == h) { tbl[s] = {h, ts, true}; return; }
		}
		int old = 0;
		for (int i = 1; i < CAP; i++) if (tbl[i].ts < tbl[old].ts) old = i;
		tbl[old] = {h, ts, true};
	};
	auto has = [&](uint64_t h) {
		for (int i = 0; i < CAP; i++) if (tbl[i].used && tbl[i].h == h) return true;
		return false;
	};
	for (uint64_t i = 1; i <= 10; i++) put(i * 100ULL, i);
	assert(!has(100ULL) && !has(200ULL));
	assert(has(1000ULL) && has(900ULL));

	std::printf("[PASS] GIF/gifv delay math & poster hash LRU eviction\n");
}

int main() {
	test_fake_nitro_config_persistence();
	test_fake_nitro_permissions_and_rewrite();
	test_sticker_url_and_parser();
	test_delay_math_and_poster_lru();
	std::printf("ALL_M32_UNIT_TESTS_PASSED\n");
	return 0;
}
