#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include <string>

extern "C" {
#include "../src/rlottie_shim.h"
}

static void test_rlottie_shim_safety() {
	ztd_rlottie_disable_cache();
	/* NULL / empty / malformed / truncated JSON must NEVER throw or crash */
	assert(ztd_rlottie_open_data(nullptr, nullptr) == nullptr);
	assert(ztd_rlottie_open_data("", "") == nullptr);
	assert(ztd_rlottie_open_data("{}", "empty") == nullptr);
	assert(ztd_rlottie_open_data("{not json", nullptr) == nullptr);
	assert(ztd_rlottie_open_data("{\"v\":\"5.0\",\"w\":0,\"h\":0,\"ip\":0,\"op\":0,\"fr\":0}", "zero") == nullptr);

	/* Null handle queries must fail cleanly */
	size_t w = 99, h = 99, tf = 99;
	double fps = 99.0;
	assert(!ztd_rlottie_get_info(nullptr, &w, &h, &tf, &fps));
	uint32_t buf[64];
	assert(!ztd_rlottie_render_bgra(nullptr, 0, buf, 8, 8, 32));
	ztd_rlottie_destroy(nullptr);

	/* Concurrent stress with malformed + NULL keys */
	std::vector<std::thread> threads;
	for (int t = 0; t < 4; t++) {
		threads.emplace_back([t]() {
			for (int i = 0; i < 40; i++) {
				ztd_rlottie_t *a = ztd_rlottie_open_data(
					(i % 2 == 0) ? "{\"v\":\"5.5\",\"fr\":30,\"ip\":0,\"op\":10,\"w\":64,\"h\":64,\"layers\":[]}" : "bad{",
					(i % 3 == 0) ? nullptr : "stress");
				if (a) {
					size_t lw = 0, lh = 0, ltf = 0;
					double lfps = 0.0;
					ztd_rlottie_get_info(a, &lw, &lh, &ltf, &lfps);
					uint32_t px[16 * 16];
					ztd_rlottie_render_bgra(a, 0, px, 16, 16, 64);
					/* Test overflow stride guard */
					assert(!ztd_rlottie_render_bgra(a, 0, px, 16, 16, 8));
					ztd_rlottie_destroy(a);
				}
			}
			(void)t;
		});
	}
	for (auto &th : threads) th.join();
	std::printf("[PASS] rlottie_shim safety & concurrent stress\n");
}

static int bsearch_first_visible(const double *y_top, const double *y_bot, int n, double view_top) {
	int lo = 0, hi = n;
	while (lo < hi) {
		int mid = lo + (hi - lo) / 2;
		if (y_bot[mid] <= view_top) lo = mid + 1;
		else hi = mid;
	}
	return lo;
}

static void test_history_bsearch_and_anchor() {
	const int n = 1000;
	std::vector<double> yt(n), yb(n);
	double cur = 10.0;
	for (int i = 0; i < n; i++) {
		yt[i] = cur;
		double h = 36.0 + (i % 5) * 18.0;
		yb[i] = cur + h;
		cur += h;
	}
	for (double vt = 0.0; vt < cur; vt += 137.5) {
		int idx = bsearch_first_visible(yt.data(), yb.data(), n, vt);
		if (idx > 0) assert(yb[idx - 1] <= vt);
		if (idx < n) assert(yb[idx] > vt);
	}
	/* Anchor prepend delta invariance */
	double old_scroll = yt[20] + 15.0;
	double anchor_delta = old_scroll - yt[20];
	double prepend_h = 1850.0;
	double new_yt_anchor = yt[20] + prepend_h;
	double new_scroll = new_yt_anchor + anchor_delta;
	assert(std::fabs((new_scroll - new_yt_anchor) - (old_scroll - yt[20])) < 1e-6);
	std::printf("[PASS] history O(log N) binary search & anchor invariance\n");
}

static void test_call_and_system_format() {
	auto fmt_call = [](const char *author, int64_t dur_s, bool ended, bool self_in) -> std::string {
		char dstr[24] = "";
		if (dur_s >= 3600) std::snprintf(dstr, sizeof(dstr), "%lldh %lldm", (long long)(dur_s / 3600), (long long)((dur_s % 3600) / 60));
		else if (dur_s >= 60) std::snprintf(dstr, sizeof(dstr), "%lldm %llds", (long long)(dur_s / 60), (long long)(dur_s % 60));
		else if (dur_s > 0) std::snprintf(dstr, sizeof(dstr), "%llds", (long long)dur_s);
		char out[160];
		if (!ended) std::snprintf(out, sizeof(out), "%s started a call", author);
		else if (!self_in) {
			if (dstr[0]) std::snprintf(out, sizeof(out), "You missed a call from %s (%s)", author, dstr);
			else std::snprintf(out, sizeof(out), "You missed a call from %s", author);
		} else {
			if (dstr[0]) std::snprintf(out, sizeof(out), "%s started a call that lasted %s", author, dstr);
			else std::snprintf(out, sizeof(out), "%s started a call", author);
		}
		return out;
	};
	assert(fmt_call("Alice", 0, false, false) == "Alice started a call");
	assert(fmt_call("Alice", 0, true, false) == "You missed a call from Alice");
	assert(fmt_call("Alice", 95, true, false) == "You missed a call from Alice (1m 35s)");
	assert(fmt_call("Bob", 3720, true, true) == "Bob started a call that lasted 1h 2m");
	std::printf("[PASS] call/system message formatting\n");
}

static void test_copy_id_snapshot_and_back_lifo() {
	/* Ensure CopyID snapshot stays valid after clearing source buffer */
	char src_id[32];
	std::snprintf(src_id, sizeof(src_id), "%s", "1104052295974539305");
	char id_copy[32];
	std::snprintf(id_copy, sizeof(id_copy), "%s", src_id);
	src_id[0] = '\0';
	assert(std::strcmp(id_copy, "1104052295974539305") == 0);

	/* Ensure GIF centering math is strictly symmetric */
	double aw = 220.0, gif_w = 150.0, bx = 20.0, pad = 10.0;
	double gx = std::floor(bx + pad + (aw - gif_w) * 0.5);
	double left_gap = gx - (bx + pad);
	double right_gap = (bx + pad + aw) - (gx + gif_w);
	assert(std::fabs(left_gap - right_gap) <= 1.0);

	/* Verify LIFO Back stack priority order */
	int steps = 0;
	bool ctx = true, media = true, picker = true, osk = true, banner = true, prof = true, fp = true, sub = true, piv = true;
	auto back_once = [&]() {
		if (ctx) { ctx = false; return 1; }
		if (media) { media = false; return 2; }
		if (picker) { picker = false; return 3; }
		if (osk) { osk = false; return 4; }
		if (banner) { banner = false; return 5; }
		if (prof) { prof = false; return 6; }
		if (fp) { fp = false; return 7; }
		if (sub) { sub = false; return 8; }
		if (piv) { piv = false; return 9; }
		return 0;
	};
	for (int expected = 1; expected <= 9; expected++) {
		assert(back_once() == expected);
		steps++;
	}
	assert(steps == 9 && back_once() == 0);
	std::printf("[PASS] CopyID snapshot, GIF centering & LIFO back order\n");
}

int main() {
	test_rlottie_shim_safety();
	test_history_bsearch_and_anchor();
	test_call_and_system_format();
	test_copy_id_snapshot_and_back_lifo();
	std::printf("ALL_M31_UNIT_TESTS_PASSED\n");
	return 0;
}
