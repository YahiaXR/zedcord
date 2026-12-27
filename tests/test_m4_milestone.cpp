#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <zlib.h>

extern "C" {
#include "../src/wp81_icons.h"
#include "../src/wp81_fa_atlas_data.h"
#include "../src/input_resampler.h"
#include "../src/async_snap.h"
#include "../src/ztdiscord.h"

/* Pure helpers from media.c */
bool media_gif_composite_frame(uint8_t *canvas_rgba, uint8_t *prev_rgba,
	int canvas_w, int canvas_h,
	const uint8_t *indices, const uint8_t *palette_rgb, int palette_n,
	int fx, int fy, int fw, int fh, int disposal, int trans_idx, uint32_t bg_rgba);
bool media_tex_needs_realloc(int alloc_w, int alloc_h, int alloc_fmt,
	int new_w, int new_h, int new_fmt);
uint64_t media_compute_frame_delay_ns(int64_t pts_delta_ms, double fallback_fps, bool is_gif);
bool media_set_touch_active(bool active);
bool media_is_touch_active(void);
}

static uint32_t px_at(const uint8_t *canvas, int cw, int x, int y) {
	uint32_t v = 0;
	memcpy(&v, canvas + ((size_t)y * (size_t)cw + (size_t)x) * 4u, 4);
	return v;
}

static void test_fa_atlas(void) {
	uLongf dst_len = WP81_FA_RAW_LEN;
	std::vector<uint8_t> raw(WP81_FA_RAW_LEN, 0);
	int zrc = uncompress(raw.data(), &dst_len, k_wp81_fa_atlas_zlib, WP81_FA_ZLIB_LEN);
	assert(zrc == Z_OK);
	assert(dst_len == WP81_FA_RAW_LEN);
	assert(WP81_FA_ZLIB_LEN <= 65536);

	for (int id = 0; id < ICON_COUNT; id++) {
		int col = id % WP81_FA_COLS;
		int row = id / WP81_FA_COLS;
		assert(row < WP81_FA_ROWS);
		int x0 = col * WP81_FA_CELL_PX;
		int y0 = row * WP81_FA_CELL_PX;
		int nonzero = 0;
		for (int y = 0; y < WP81_FA_CELL_PX; y++) {
			for (int x = 0; x < WP81_FA_CELL_PX; x++) {
				uint8_t a = raw[(size_t)(y0 + y) * WP81_FA_ATLAS_W + (size_t)(x0 + x)];
				if (x < 2 || y < 2 || x >= WP81_FA_CELL_PX - 2 || y >= WP81_FA_CELL_PX - 2) {
					assert(a == 0); /* zero border bleed */
				}
				if (a > 0) nonzero++;
			}
		}
		assert(nonzero > 20);
	}
	std::printf("[PASS] test_fa_atlas (zlib=%u raw=%u icons=%d)\n",
		(unsigned)WP81_FA_ZLIB_LEN, (unsigned)WP81_FA_RAW_LEN, (int)ICON_COUNT);
}

static void test_gif_compositor_all_disposals(void) {
	const int cw = 8, ch = 8;
	std::vector<uint8_t> canvas(cw * ch * 4, 0);
	std::vector<uint8_t> prev(cw * ch * 4, 0);
	const uint8_t pal[4 * 3] = {
		0xFF, 0x00, 0x00, /* 0: red */
		0x00, 0xFF, 0x00, /* 1: green */
		0x00, 0x00, 0xFF, /* 2: blue */
		0x00, 0x00, 0x00, /* 3: transparent */
	};
	const uint32_t RED = 0xFF0000FFu;
	const uint32_t GREEN = 0xFF00FF00u;
	const uint32_t BLUE = 0xFFFF0000u;
	const uint32_t BG = 0x00000000u;

	/* Frame 0: disposal=1 (keep), 4x4 red at (1,1) */
	std::vector<uint8_t> f0(16, 0);
	assert(media_gif_composite_frame(canvas.data(), prev.data(), cw, ch,
		f0.data(), pal, 4, 1, 1, 4, 4, 1, 3, BG));
	assert(px_at(canvas.data(), cw, 1, 1) == RED);
	assert(px_at(canvas.data(), cw, 4, 4) == RED);
	assert(px_at(canvas.data(), cw, 0, 0) == BG);
	/* Post disposal=1 -> no-op */
	assert(media_gif_composite_frame(canvas.data(), prev.data(), cw, ch,
		nullptr, pal, 4, 1, 1, 4, 4, 1, 3, BG));
	assert(px_at(canvas.data(), cw, 1, 1) == RED);

	/* Frame 1: disposal=2 (restore bg), 2x2 green at (2,2) with transparency */
	uint8_t f1[4] = { 1, 3, 3, 1 };
	assert(media_gif_composite_frame(canvas.data(), prev.data(), cw, ch,
		f1, pal, 4, 2, 2, 2, 2, 2, 3, BG));
	assert(px_at(canvas.data(), cw, 2, 2) == GREEN);
	assert(px_at(canvas.data(), cw, 3, 2) == RED); /* transparent kept underlying red */
	assert(px_at(canvas.data(), cw, 3, 3) == GREEN);
	/* Post disposal=2 -> clears (2,2,2,2) to BG while (1,1) stays RED */
	assert(media_gif_composite_frame(canvas.data(), prev.data(), cw, ch,
		nullptr, pal, 4, 2, 2, 2, 2, 2, 3, BG));
	assert(px_at(canvas.data(), cw, 2, 2) == BG);
	assert(px_at(canvas.data(), cw, 3, 3) == BG);
	assert(px_at(canvas.data(), cw, 1, 1) == RED);

	/* Frame 2: disposal=3 (restore previous), 2x2 blue at (1,1) */
	std::vector<uint8_t> f2(4, 2);
	assert(media_gif_composite_frame(canvas.data(), prev.data(), cw, ch,
		f2.data(), pal, 4, 1, 1, 2, 2, 3, 3, BG));
	assert(px_at(canvas.data(), cw, 1, 1) == BLUE);
	assert(px_at(canvas.data(), cw, 2, 2) == BLUE);
	/* Post disposal=3 -> restores exact pre-frame state: (1,1) RED, (2,2) BG */
	assert(media_gif_composite_frame(canvas.data(), prev.data(), cw, ch,
		nullptr, pal, 4, 1, 1, 2, 2, 3, 3, BG));
	assert(px_at(canvas.data(), cw, 1, 1) == RED);
	assert(px_at(canvas.data(), cw, 2, 2) == BG);

	/* Frame 3: disposal=0 (unspecified -> keep) + out-of-bounds clamping test */
	std::vector<uint8_t> f3(16, 2);
	assert(media_gif_composite_frame(canvas.data(), prev.data(), cw, ch,
		f3.data(), pal, 4, 6, 6, 4, 4, 0, -1, BG));
	assert(px_at(canvas.data(), cw, 6, 6) == BLUE);
	assert(px_at(canvas.data(), cw, 7, 7) == BLUE);
	assert(media_gif_composite_frame(canvas.data(), prev.data(), cw, ch,
		nullptr, pal, 4, 6, 6, 4, 4, 0, -1, BG));
	assert(px_at(canvas.data(), cw, 7, 7) == BLUE);

	/* Negative origin & completely OOB rect must not crash or corrupt */
	assert(media_gif_composite_frame(canvas.data(), prev.data(), cw, ch,
		f3.data(), pal, 4, -2, -2, 4, 4, 0, -1, BG));
	assert(px_at(canvas.data(), cw, 0, 0) == BLUE);
	assert(px_at(canvas.data(), cw, 1, 1) == BLUE);
	assert(media_gif_composite_frame(canvas.data(), prev.data(), cw, ch,
		f3.data(), pal, 4, 100, 100, 4, 4, 2, -1, BG));
	assert(media_gif_composite_frame(canvas.data(), prev.data(), cw, ch,
		nullptr, pal, 4, 100, 100, 4, 4, 2, -1, BG));

	std::printf("[PASS] test_gif_compositor_all_disposals\n");
}

static void test_tex_realloc_and_timing(void) {
	assert(media_tex_needs_realloc(0, 0, 1, 160, 120, 1));
	assert(media_tex_needs_realloc(160, 120, 1, 160, 90, 1));
	assert(media_tex_needs_realloc(160, 120, 1, 120, 120, 1));
	assert(media_tex_needs_realloc(160, 120, 1, 160, 120, 0));
	assert(!media_tex_needs_realloc(160, 120, 1, 160, 120, 1));

	/* GIF < 20ms clamps to 100ms */
	assert(media_compute_frame_delay_ns(10, 0.0, true) == 100000000ULL);
	assert(media_compute_frame_delay_ns(50, 0.0, true) == 50000000ULL);
	std::printf("[PASS] test_tex_realloc_and_timing\n");
}

static void test_slow_drag_resampler(void) {
	struct input_resampler r;
	input_resampler_init(&r);
	assert(!input_resampler_is_active(&r));

	const int64_t ns_ms = 1000000LL;
	int64_t t = 1000 * ns_ms;
	float y = 200.0f;
	input_resampler_push_down(&r, 0, 100.0f, y, t);
	assert(input_resampler_is_active(&r));

	/* Slow 90 dp/s drag (~1.5 dp per 16.67 ms VSync), 3 raw touch events per VSync */
	float prev_ry = y;
	for (int f = 1; f <= 30; f++) {
		for (int s = 1; s <= 3; s++) {
			t += 5555555LL;
			y += 0.5f;
			input_resampler_push_move(&r, 0, 100.0f, y, t);
		}
		int raw = input_resampler_raw_count_and_reset(&r);
		assert(raw == 3);
		float rx = 0, ry = 0, dx = 0, dy = 0;
		assert(input_resample_at(&r, t, &rx, &ry, &dx, &dy, 1.0f));
		if (f > 1) {
			/* Strictly monotonic, zero backward oscillation or overshoot */
			assert(ry >= prev_ry - 0.01f);
			assert(dy >= -0.01f && dy <= 2.5f);
		}
		assert(ry <= y + 0.05f); /* no extrapolation overshoot on slow drag */
		prev_ry = ry;
	}
	input_resampler_push_up(&r, 0, t + 2 * ns_ms);
	assert(!input_resampler_is_active(&r));
	float rv = input_resampler_release_velocity(&r, true, 1.0f);
	assert(rv > 40.0f && rv < 160.0f);

	std::printf("[PASS] test_slow_drag_resampler (release_vel=%.1f dp/s)\n", rv);
}

static void test_compact_msg_view_size(void) {
	/* Without inline atts[4]/stks[2]/reacts[12], ztd_msg_view should be far smaller than legacy ~10 KiB */
	std::printf("[INFO] sizeof(ztd_msg_view) = %zu bytes\n", sizeof(struct ztd_msg_view));
	assert(sizeof(struct ztd_msg_view) < 4096);
	struct ztd_msg_view mv;
	memset(&mv, 0, sizeof(mv));
	assert(mv.atts == nullptr && mv.stks == nullptr && mv.reacts == nullptr);
	mv.atts = (struct ztd_attachment *)calloc(1, sizeof(struct ztd_attachment));
	assert(mv.atts != nullptr);
	free(mv.atts);
	std::printf("[PASS] test_compact_msg_view_size\n");
}

int main(void) {
	test_fa_atlas();
	test_gif_compositor_all_disposals();
	test_tex_realloc_and_timing();
	test_slow_drag_resampler();
	test_compact_msg_view_size();
	std::printf("ALL M4 HOST TESTS PASSED\n");
	return 0;
}
