// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Headless end-to-end test: runs libobs from the installed OBS (Direct3D 11,
 * 60 fps), loads the plugin and captures sgc-test-window.exe with it.
 *
 * Must run with the OBS bin\64bit folder as the working directory so libobs
 * finds libobs-d3d11.dll and ../../data/libobs.
 *
 *   sgc-harness.exe <plugin.dll> <plugin data dir> <test-window.exe> <out.bmp>
 *                   [--seconds N] [--delay MS] [--capture window|display]
 *                   [--av on|off|toggle] [--audio-extra MS] [--buffering MS]
 *                   [--vrr on] [--shutter PERCENT] [--fps N|LO-HI] [--bench SECONDS]
 *                   [--probe window|display|both]
 *
 * Default (blend test): the window moves a bar 12 px per frame at the refresh
 * rate. Checks that each output frame holds as many game frames as fit in its
 * blend window and that the bar moves the same distance every output frame;
 * one output frame is saved to out.bmp and its bars are printed. With
 * --capture display the plugin captures the whole primary display and the
 * test window (kept on top) is cropped out of it in a scene.
 *
 * --probe window|display|both: no OBS; prints what WGC itself delivers for the
 * test window (timestamps, arrival times, and how many game frames each
 * capture advanced). "both" runs a window and a display capture at once and
 * compares the timestamps they give the same game frame.
 *
 * --av on|off (sync test): the window flashes white and beeps at the same
 * moment once per second. Game audio capture is enabled with the plugin's
 * audio sync on or off, and the time between each flash in the OBS video
 * output and its beep in the OBS audio output is printed.
 *
 * --av toggle: same, but audio sync starts off and is turned on halfway
 * through, and how far that moved the audio is printed. Comparing within one
 * run avoids the few ms of run-to-run variation in where libobs places the
 * start of a source's audio.
 *
 * --vrr on [--shutter PERCENT] (variable refresh test): the window presents
 * after a random 6-14 ms per frame with a bar moving at constant speed, like a
 * game on a G-Sync/FreeSync display. A second, independent WGC capture of the
 * window records every frame WGC delivers (timestamp, arrival time and bar
 * position). Each output frame is compared with the plugin's method (frame
 * timing and interpolation, modelled separately here) applied to those frames,
 * and the motion's unevenness is compared with what a normal capture (newest
 * frame at each output tick), the previous version (timestamps, frames held)
 * and exact frame times (the game's own present times) give. --fps N presents
 * at a steady N fps instead; --fps LO-HI wanders between the two like an
 * uncapped game. With --probe, --vrr on runs the window that way too.
 *
 * --bench SECONDS (overhead): OBS at the primary display's resolution, the test
 * window updating the display every refresh. Measures OBS idle, OBS's Display
 * Capture (WGC), this plugin capturing the display, and idle again: process
 * CPU, GPU 3D engine utilization, VRAM and render thread time. Then creates and
 * destroys the source 5 times to check VRAM does not grow.
 */
#include <Windows.h>
#include <dxgi1_4.h>
#include <pdh.h>
#include <obs.h>
#include <obs-module.h>
#include <util/base.h>
#include <util/platform.h>

#include "reference-capture.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

static constexpr uint32_t OUT_W = 960;
static constexpr uint32_t OUT_H = 540;
static constexpr uint32_t SAMPLE_RATE = 48000;

static std::mutex g_mutex;
static std::vector<uint8_t> g_frame;
static std::atomic<uint32_t> g_frames{0};
static uint32_t g_save_at = 0;

struct frame_level {
	uint64_t ts;
	double level; /* mean linear brightness, 0..1 */
};
static std::vector<frame_level> g_levels;
static std::vector<uint64_t> g_onsets;
static uint64_t g_last_loud = 0;
static std::atomic<uint64_t> g_audio_blocks{0};
static float g_audio_peak = 0.0f;
static uint64_t g_toggle_ts = 0;     /* toggle mode: when audio sync was turned on */
static int64_t g_toggle_expect = 0; /* the Sync Offset the plugin set */

static void log_handler(int level, const char *format, va_list args, void *)
{
	if (level > LOG_INFO)
		return;
	char buf[4096];
	vsnprintf(buf, sizeof(buf), format, args);
	printf("%s%s\n", level <= LOG_WARNING ? "!! " : "", buf);
	fflush(stdout);
}

static double srgb_to_linear(uint8_t v)
{
	const double c = v / 255.0;
	return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

/* VRR test: brightness-weighted bar centre of each output frame */
struct bar_sample {
	uint64_t ts;
	double centre; /* px */
	double mass;   /* sum of linear brightness along the row; 6 = one full bar */
};
static bool g_vrr = false;
static std::vector<bar_sample> g_bars;

/* blend test: separate bars along the middle row, i.e. game frames per output frame */
static bool g_count_bars = false;
static double g_bar_runs = 0.0;
static uint32_t g_bar_frames = 0;

/* refresh period of the display a window is on (primary display if none) */
static double refresh_period_ns(HWND window)
{
	HMONITOR mon = window ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST)
			      : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
	MONITORINFOEXW mi = {};
	mi.cbSize = sizeof(mi);
	DEVMODEW dm = {};
	dm.dmSize = sizeof(dm);
	if (GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
	    dm.dmDisplayFrequency > 1)
		return 1e9 / dm.dmDisplayFrequency;
	return 1e9 / 60.0;
}

/* Same reading of frames that share a WGC timestamp as the plugin's (written
 * separately on purpose): they go into the refreshes the timestamps skipped,
 * after the shared timestamp first, then before it; if there are fewer empty
 * refreshes than frames, the newest extra ones are removed. Returns how many
 * were removed. */
static size_t place_shared_timestamps(std::vector<ref_frame> &f, double period)
{
	struct run_info {
		size_t first, count;
		uint64_t t;
	};
	std::vector<run_info> runs;
	for (size_t i = 0; i < f.size();) {
		size_t j = i;
		while (j + 1 < f.size() && f[j + 1].ts == f[i].ts)
			j++;
		runs.push_back({i, j - i + 1, f[i].ts});
		i = j + 1;
	}
	auto empty_refreshes = [period](double gap) { return (size_t)std::max(0.0, std::round(gap / period) - 1.0); };

	std::vector<bool> unshown(f.size(), false);
	size_t prev_after = 0, removed = 0;
	for (size_t r = 0; r < runs.size(); r++) {
		const run_info &run = runs[r];
		size_t used_after = 0;
		if (run.count > 1) {
			const double gap_after = r + 1 < runs.size() ? (double)(runs[r + 1].t - run.t) : period * run.count;
			const double gap_before = r > 0 ? (double)(run.t - runs[r - 1].t) : 0.0;
			const size_t n_after = empty_refreshes(gap_after);
			const size_t e_before = r > 0 ? empty_refreshes(gap_before) : 0;
			const size_t n_before = e_before - std::min(e_before, prev_after);
			const size_t m_after = std::min(run.count - 1, n_after);
			const size_t m_before = std::min(run.count - 1 - m_after, n_before);
			const size_t drop = run.count - 1 - m_after - m_before;
			for (size_t m = 0; m < run.count; m++) {
				if (m >= run.count - drop) {
					unshown[run.first + m] = true;
					removed++;
					continue;
				}
				const double pos = (double)m - (double)m_before;
				const double step = pos < 0.0 ? gap_before / (double)(e_before + 1)
							      : gap_after / (double)(n_after + 1);
				f[run.first + m].ts = (uint64_t)std::llround((double)run.t + pos * step);
			}
			used_after = m_after;
		}
		prev_after = used_after;
	}
	size_t w = 0;
	for (size_t i = 0; i < f.size(); i++)
		if (!unshown[i])
			f[w++] = f[i];
	f.resize(w);
	return removed;
}

/* The plugin's frame timing, written separately on purpose, replayed over every
 * frame WGC delivered. Fixed refresh: timestamps, with runs that share one
 * placed as above. VRR (timestamp steps mostly not whole refreshes): arrival
 * times shifted by the average timestamp-minus-arrival of single frames, and
 * the earlier frames of a run spread evenly between the frame before it and
 * its newest. Frames come back in order with their times (centre < 0 for
 * frames with no room). arrival_timed counts frames timed by arrival. */
static std::vector<ref_frame> model_plugin_timing(std::vector<ref_frame> f, double period, size_t *arrival_timed,
						  size_t *no_room)
{
	struct run_info {
		size_t first, count;
		uint64_t t;
	};
	std::vector<run_info> runs;
	for (size_t i = 0; i < f.size();) {
		size_t j = i;
		while (j + 1 < f.size() && f[j + 1].ts == f[i].ts)
			j++;
		runs.push_back({i, j - i + 1, f[i].ts});
		i = j + 1;
	}
	std::vector<double> t(f.size(), 0.0);
	std::vector<bool> gone(f.size(), false);
	auto empty_refreshes = [period](double gap) { return (size_t)std::max(0.0, std::round(gap / period) - 1.0); };
	/* time of the newest kept frame before index i */
	auto before = [&](size_t i) -> double {
		while (i-- > 0)
			if (!gone[i])
				return t[i];
		return -1.0;
	};
	/* fixed refresh: members [0, k) of run r into the skipped refreshes; next = 0 if unknown */
	size_t prev_after = 0;
	auto fill = [&](size_t r, size_t k, uint64_t next) -> size_t {
		const run_info &run = runs[r];
		if (k < 2)
			return 0;
		const double gap_after = next ? (double)(next - run.t) : 0.0;
		const double gap_before = r > 0 ? (double)(run.t - runs[r - 1].t) : 0.0;
		const size_t n_after = next ? empty_refreshes(gap_after) : k - 1;
		size_t n_before = r > 0 ? empty_refreshes(gap_before) : 0;
		n_before -= std::min(n_before, prev_after);
		const size_t m_after = std::min(k - 1, n_after);
		const size_t m_before = std::min(k - 1 - m_after, n_before);
		const size_t drop = k - 1 - m_after - m_before;
		double floor = before(run.first);
		for (size_t m = 0; m < k; m++) {
			const size_t i = run.first + m;
			if (m >= k - drop) {
				gone[i] = true;
				continue;
			}
			const double pos = (double)m - (double)m_before;
			const double step = pos < 0.0 ? gap_before / (double)(n_before + prev_after + 1)
						      : (next ? gap_after / (double)(n_after + 1) : period);
			t[i] = std::max((double)run.t + pos * step, floor + 1.0);
			floor = t[i];
		}
		return m_after;
	};

	double on_grid = 1.0, lead = 0.0, lead_var = 0.0;
	size_t lead_n = 0;
	bool vrr = false, have_lead = false;
	for (size_t r = 0; r < runs.size(); r++) {
		const run_info &run = runs[r];
		if (r > 0) {
			const run_info &prev = runs[r - 1];
			if (prev.count == 1) {
				/* timestamp minus arrival: steady with fixed refresh, wanders with VRR */
				const double l = (double)(int64_t)(prev.t - f[prev.first].arrival);
				lead_n++;
				if (have_lead) {
					/* plain average to begin with; odd frames capped at 3 ms */
					const double a = std::max(0.02, 1.0 / (double)lead_n);
					const double d = std::clamp(l - lead, -3.0e6, 3.0e6);
					lead += a * d;
					lead_var += a * (d * d - lead_var);
				} else {
					lead = l;
				}
				have_lead = true;
			}
			/* steps between timestamps: whole refreshes with fixed refresh */
			const double q = (double)(run.t - prev.t) / period;
			if (q <= 8.0) {
				const double whole = std::round(q);
				on_grid += 0.05 * ((whole >= 1.0 && fabs(q - whole) < 0.05 ? 1.0 : 0.0) - on_grid);
			}
			const double spread = lead_n >= 30 ? sqrt(lead_var) : 0.0;
			if (on_grid < 0.5 || spread > 1.0e6)
				vrr = true;
			else if (on_grid > 0.8 && spread < 0.7e6)
				vrr = false;
			prev_after = vrr ? 0 : fill(r - 1, prev.count, run.t);
		}
		for (size_t m = 0; m < run.count; m++) {
			const size_t i = run.first + m;
			double ti = (double)run.t;
			if (vrr && have_lead) {
				ti = std::clamp((double)f[i].arrival + lead, (double)run.t - 2.0 * period,
						(double)run.t + period);
				if (arrival_timed)
					(*arrival_timed)++;
			}
			const double b = before(i);
			t[i] = b >= 0.0 ? std::max(ti, b + 1.0) : ti;
			if (m == 0)
				continue;
			if (!vrr) {
				fill(r, m + 1, 0);
				continue;
			}
			const double newest = t[i];
			const double b0 = before(run.first);
			const double from = b0 >= 0.0 ? b0 : newest - (double)(m + 1) * period;
			const double step = (newest - from) / (double)(m + 1);
			double floor = b0;
			for (size_t k = 0; k < m; k++) {
				t[run.first + k] = std::max(from + step * (double)(k + 1), floor + 1.0);
				floor = t[run.first + k];
			}
		}
	}

	size_t removed = 0;
	for (size_t i = 0; i < f.size(); i++) {
		f[i].ts = (uint64_t)std::llround(std::max(0.0, t[i]));
		if (gone[i]) {
			f[i].centre = -1.0;
			removed++;
		}
	}
	if (no_room)
		*no_room = removed;
	return f;
}

/* blend test: brightness-weighted bar position of each output frame */
struct blend_sample {
	uint64_t ts;
	double centre; /* px, linear-light weighted */
	bool valid;    /* false while the bars wrap around from the right edge to the left */
};
static std::vector<blend_sample> g_blend_samples;

static void raw_video(void *, struct video_data *frame)
{
	const uint32_t n = ++g_frames;

	if (g_vrr) {
		double mass = 0.0, moment = 0.0;
		for (uint32_t y : {OUT_H / 4, OUT_H / 2, OUT_H * 3 / 4}) {
			const uint8_t *row = frame->data[0] + (size_t)y * frame->linesize[0];
			for (uint32_t x = 0; x < OUT_W; x++) {
				const double l = srgb_to_linear(row[x * 4]);
				mass += l;
				moment += l * x;
			}
		}
		std::lock_guard<std::mutex> lock(g_mutex);
		g_bars.push_back({frame->timestamp, mass > 0.0 ? moment / mass : 0.0, mass / 3.0});
		return;
	}

	double sum = 0.0;
	int count = 0;
	for (uint32_t y = 4; y < OUT_H; y += 16) {
		const uint8_t *row = frame->data[0] + (size_t)y * frame->linesize[0];
		for (uint32_t x = 4; x < OUT_W; x += 16, count++)
			sum += srgb_to_linear(row[x * 4]);
	}

	std::lock_guard<std::mutex> lock(g_mutex);
	g_levels.push_back({frame->timestamp, sum / count});
	if (g_count_bars && n > 90) { /* skip the first 1.5 s */
		const uint8_t *row = frame->data[0] + (size_t)(OUT_H / 2) * frame->linesize[0];
		int runs = 0;
		bool lit_before = false, lit_left = false, lit_right = false;
		double mass = 0.0, moment = 0.0;
		for (uint32_t x = 0; x < OUT_W; x++) {
			const bool lit = row[x * 4] > 8;
			if (lit && !lit_before)
				runs++;
			lit_before = lit;
			if (lit && x < 120)
				lit_left = true;
			if (lit && x > OUT_W - 120)
				lit_right = true;
			const double l = srgb_to_linear(row[x * 4]);
			mass += l;
			moment += l * x;
		}
		g_bar_runs += runs;
		g_bar_frames++;
		g_blend_samples.push_back(
			{frame->timestamp, mass > 0.0 ? moment / mass : 0.0, mass > 0.0 && !(lit_left && lit_right)});
	}
	if (n == g_save_at) {
		g_frame.resize((size_t)OUT_W * OUT_H * 4);
		for (uint32_t y = 0; y < OUT_H; y++)
			memcpy(&g_frame[(size_t)y * OUT_W * 4], frame->data[0] + (size_t)y * frame->linesize[0],
			       OUT_W * 4);
	}
}

static void raw_audio(void *, size_t, struct audio_data *data)
{
	g_audio_blocks++;
	const float *samples = reinterpret_cast<const float *>(data->data[0]);
	std::lock_guard<std::mutex> lock(g_mutex);
	for (uint32_t i = 0; i < data->frames; i++) {
		g_audio_peak = std::max(g_audio_peak, fabsf(samples[i]));
		if (fabsf(samples[i]) < 0.02f)
			continue;
		const uint64_t t = data->timestamp + (uint64_t)i * 1000000000ULL / SAMPLE_RATE;
		if (t - g_last_loud > 300000000ULL)
			g_onsets.push_back(t);
		g_last_loud = t;
	}
}

static std::atomic<uint64_t> g_src_blocks{0};
static float g_src_peak = 0.0f;

/* audio arriving at the plugin's source, before mixing */
static void source_audio(void *, obs_source_t *, const struct audio_data *data, bool)
{
	g_src_blocks++;
	const float *samples = reinterpret_cast<const float *>(data->data[0]);
	std::lock_guard<std::mutex> lock(g_mutex);
	for (uint32_t i = 0; i < data->frames; i++)
		g_src_peak = std::max(g_src_peak, fabsf(samples[i]));
}

static bool write_bmp(const char *path, const std::vector<uint8_t> &rgba)
{
	FILE *f = fopen(path, "wb");
	if (!f)
		return false;
	const uint32_t row = OUT_W * 3, pad = (4 - row % 4) % 4, size = (row + pad) * OUT_H;
	BITMAPFILEHEADER fh = {};
	BITMAPINFOHEADER ih = {};
	fh.bfType = 0x4D42;
	fh.bfOffBits = sizeof(fh) + sizeof(ih);
	fh.bfSize = fh.bfOffBits + size;
	ih.biSize = sizeof(ih);
	ih.biWidth = OUT_W;
	ih.biHeight = -(LONG)OUT_H;
	ih.biPlanes = 1;
	ih.biBitCount = 24;
	ih.biSizeImage = size;
	fwrite(&fh, sizeof(fh), 1, f);
	fwrite(&ih, sizeof(ih), 1, f);
	const uint8_t zeros[3] = {};
	for (uint32_t y = 0; y < OUT_H; y++) {
		for (uint32_t x = 0; x < OUT_W; x++) {
			const uint8_t *p = &rgba[((size_t)y * OUT_W + x) * 4];
			const uint8_t bgr[3] = {p[2], p[1], p[0]};
			fwrite(bgr, 3, 1, f);
		}
		fwrite(zeros, pad, 1, f);
	}
	fclose(f);
	return true;
}

/* print each run of non-black pixels along the middle row */
static void print_profile(const std::vector<uint8_t> &rgba)
{
	const uint32_t y = OUT_H / 2;
	printf("middle-row bars (x range: peak value):\n");
	int bars = 0;
	for (uint32_t x = 0; x < OUT_W;) {
		if (rgba[((size_t)y * OUT_W + x) * 4] <= 8) {
			x++;
			continue;
		}
		uint32_t end = x;
		uint8_t peak = 0;
		while (end < OUT_W && rgba[((size_t)y * OUT_W + end) * 4] > 8) {
			peak = std::max(peak, rgba[((size_t)y * OUT_W + end) * 4]);
			end++;
		}
		printf("  %4u-%4u: %3u\n", x, end - 1, peak);
		bars++;
		x = end;
	}
	printf("  %d bar(s)\n", bars);
}

/* pair each flash in the video output with the beep in the audio output */
static int print_av_sync()
{
	std::vector<double> flashes; /* brightness-weighted centre time of each flash, ns */
	double weight = 0.0, weighted_ts = 0.0;
	for (const frame_level &f : g_levels) {
		if (f.level > 0.02) {
			weight += f.level;
			weighted_ts += f.level * (double)f.ts;
		} else if (weight > 0.0) {
			flashes.push_back(weighted_ts / weight);
			weight = weighted_ts = 0.0;
		}
	}

	printf("video flashes: %zu, audio beeps: %zu, audio blocks: %llu, audio peak: %.3f\n", flashes.size(),
	       g_onsets.size(), (unsigned long long)g_audio_blocks.load(), g_audio_peak);

	/* in toggle mode, events before the switch and from 1 s after it are reported separately */
	std::vector<double> offsets[2];
	for (double v : flashes) {
		double best = 1e18;
		for (uint64_t a : g_onsets) {
			const double d = ((double)a - v) / 1e6;
			if (fabs(d) < fabs(best))
				best = d;
		}
		if (fabs(best) >= 300.0)
			continue;
		if (!g_toggle_ts)
			offsets[0].push_back(best);
		else if (v < (double)g_toggle_ts)
			offsets[0].push_back(best);
		else if (v > (double)g_toggle_ts + 1e9)
			offsets[1].push_back(best);
	}

	double means[2] = {};
	for (int part = 0; part < (g_toggle_ts ? 2 : 1); part++) {
		const std::vector<double> &o = offsets[part];
		if (o.empty()) {
			printf("no flash/beep pairs found%s\n", g_toggle_ts ? (part ? " after the switch" : " before the switch") : "");
			return 1;
		}
		double mean = 0.0;
		for (double x : o)
			mean += x;
		mean /= (double)o.size();
		double var = 0.0;
		for (double x : o)
			var += (x - mean) * (x - mean);
		const auto [lo, hi] = std::minmax_element(o.begin(), o.end());
		printf("%sbeep minus flash: mean %+.1f ms, spread %.1f ms (min %+.1f, max %+.1f) over %zu events\n",
		       g_toggle_ts ? (part ? "sync on:  " : "sync off: ") : "", mean, sqrt(var / (double)o.size()), *lo,
		       *hi, o.size());
		means[part] = mean;
	}
	printf("  (positive = audio after video, negative = audio ahead of video)\n");
	if (g_toggle_ts) {
		const double moved = means[1] - means[0];
		const double expected = (double)g_toggle_expect / 1e6;
		const bool ok = fabs(moved - expected) <= 5.0;
		printf("turning sync on moved the audio by %+.1f ms (expected %+.0f ms): %s\n", moved, expected,
		       ok ? "PASS" : "FAIL");
		return ok ? 0 : 1;
	}
	return 0;
}

/* ------------------------------------------------------------------------- */
/* VRR test analysis                                                         */

/* a frame as Windows Graphics Capture delivered it (from the reference capture) */
struct shown_frame {
	double t; /* ns, WGC timestamp: on screen from t until the next frame's t */
	double x;   /* bar centre, px */
	double arr = 0.0; /* when it arrived (VRR model: frames not there yet can't be blended) */
};

static std::vector<ref_frame> g_ref_frames;
static double g_refresh_ns = 1e9 / 60.0; /* of the test window's display */

static double rms(const std::vector<double> &v)
{
	double s = 0.0;
	for (double x : v)
		s += x * x;
	return v.empty() ? 0.0 : sqrt(s / (double)v.size());
}

static int print_vrr(const char *log_path, double delay_ns, double shutter)
{
	/* what the game presented (the test window's log) */
	FILE *f = fopen(log_path, "r");
	if (!f) {
		printf("no frame log from the test window\n");
		return 1;
	}
	unsigned long long start_u = 0, t_u = 0;
	double speed = 0.0;
	long x_l = 0;
	std::vector<shown_frame> presented;
	if (fscanf(f, "%llu %lf", &start_u, &speed) == 2) {
		while (fscanf(f, "%llu %ld", &t_u, &x_l) == 2)
			presented.push_back({(double)t_u, (double)x_l});
	}
	fclose(f);

	/* what Windows Graphics Capture delivered, timed the way the plugin times it */
	const std::vector<ref_frame> &captured = g_ref_frames;
	size_t shared = 0;
	for (size_t i = 1; i < captured.size(); i++)
		if (captured[i].ts == captured[i - 1].ts)
			shared++;
	size_t arrival_timed = 0, never_shown = 0;
	const std::vector<ref_frame> timed = model_plugin_timing(captured, g_refresh_ns, &arrival_timed, &never_shown);
	std::vector<shown_frame> shown;
	for (const ref_frame &r : timed)
		if (r.centre >= 0.0)
			shown.push_back({(double)r.ts, r.centre, (double)r.arrival});

	/* for comparison: the previous version (timestamps only, each frame held
	 * until the next), and each captured frame at the game's own present time
	 * (found by bar position), which is the best any timing could do */
	std::vector<shown_frame> shown_old, shown_true;
	{
		std::vector<ref_frame> old = captured;
		place_shared_timestamps(old, g_refresh_ns);
		for (const ref_frame &r : old)
			if (r.centre >= 0.0)
				shown_old.push_back({(double)r.ts, r.centre});
	}
	double true_off = 0.0;
	{
		size_t j = 0, n = 0;
		for (size_t i = 0; i < captured.size(); i++) {
			const ref_frame &r = captured[i];
			if (r.centre < 0.0 || timed[i].centre < 0.0)
				continue;
			while (j + 1 < presented.size() && presented[j + 1].t <= (double)r.ts)
				j++;
			for (size_t q = j + 1; q-- > 0;) {
				if (presented[q].t < (double)r.ts - 80e6)
					break;
				if (fabs(presented[q].x + 2.5 - r.centre) <= 1.5) {
					if (shown_true.empty() || presented[q].t > shown_true.back().t) {
						shown_true.push_back({presented[q].t, r.centre});
						true_off += (double)timed[i].ts - presented[q].t;
						n++;
					}
					break;
				}
			}
		}
		true_off = n ? true_off / (double)n : 0.0;
	}

	if (presented.size() < 100 || shown.size() < 100 || shown_true.size() < 100) {
		printf("too few frames: %zu presented, %zu captured, %zu matched to a present\n", presented.size(),
		       shown.size(), shown_true.size());
		return 1;
	}

	auto describe = [](const char *what, const std::vector<shown_frame> &v) {
		double dmin = 1e18, dmax = 0.0;
		for (size_t i = 1; i < v.size(); i++) {
			dmin = std::min(dmin, v[i].t - v[i - 1].t);
			dmax = std::max(dmax, v[i].t - v[i - 1].t);
		}
		const double mean = (v.back().t - v.front().t) / (double)(v.size() - 1);
		printf("%s %zu frames, %.1f fps, frame times %.1f to %.1f ms\n", what, v.size(), 1e9 / mean, dmin / 1e6,
		       dmax / 1e6);
		return 1e9 / mean;
	};
	const double game_fps = describe("game presented:            ", presented);
	const double cap_fps = describe("Windows Graphics Capture got:", shown);
	if (cap_fps < game_fps * 0.97)
		printf("  %.0f%% of the game's frames never reached the capture (not shown, or dropped by Windows)\n",
		       100.0 * (1.0 - cap_fps / game_fps));
	printf("  %zu of them shared a timestamp with the frame before; %zu had no room, so were never on screen\n",
	       shared, never_shown);
	printf("  %.0f%% timed by arrival (variable refresh detected), the rest by timestamp\n",
	       100.0 * (double)arrival_timed / (double)std::max<size_t>(1, captured.size()));

	const double interval = 1e9 / 60.0;
	const double win_len = interval * std::clamp(shutter, 0.05, 1.0);
	const double max_lerp = 3.0 * interval; /* as the plugin: further apart, frames are held */

	std::vector<bar_sample> out;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		for (const bar_sample &b : g_bars)
			if (b.mass > 3.0 && (double)b.ts > shown.front().t + 1e9 && (double)b.ts < shown.back().t - 0.5e9)
				out.push_back(b);
	}
	if (out.size() < 100) {
		printf("too few usable output frames (%zu)\n", out.size());
		return 1;
	}

	/* the blend of frames v (times shifted by off) over [a, b): with lerp, the
	 * picture moves linearly from each frame to the next, as in the plugin;
	 * without, each frame is held until the next. Frames that arrived after
	 * avail (when the output frame was made) are left out. */
	auto blend = [&](const std::vector<shown_frame> &v, double a, double b, double off, bool lerp,
			 double avail = INFINITY) -> double {
		auto it = std::upper_bound(v.begin(), v.end(), a - off,
					   [](double val, const shown_frame &s) { return val < s.t; });
		if (it == v.begin() || it == v.end())
			return NAN;
		double sum = 0.0, w = 0.0;
		for (size_t i = (size_t)(it - v.begin()) - 1; i < v.size(); i++) {
			const double t0 = v[i].t + off;
			if (t0 >= b || v[i].arr > avail)
				break;
			const bool has_next = i + 1 < v.size() && v[i + 1].arr <= avail;
			const double t1 = has_next ? v[i + 1].t + off : b;
			const double s = std::max(a, t0), e = std::min(b, t1);
			if (e <= s)
				continue;
			if (lerp && has_next && t1 - t0 <= max_lerp) {
				const double later = (e - s) * ((s - t0) + (e - t0)) / (2.0 * (t1 - t0));
				sum += ((e - s) - later) * v[i].x + later * v[i + 1].x;
			} else {
				sum += (e - s) * v[i].x;
			}
			w += e - s;
		}
		return w > 0.0 ? sum / w : NAN;
	};
	/* the frame on screen at b, as a normal capture shows at each output tick */
	auto newest = [](const std::vector<shown_frame> &v, double b) -> double {
		auto it = std::upper_bound(v.begin(), v.end(), b,
					   [](double val, const shown_frame &s) { return val < s.t; });
		return it == v.begin() || it == v.end() ? NAN : (it - 1)->x;
	};

	/* The model uses the same frame times as the plugin, so the right offset is
	 * 0. Fit it anyway (it also checks the buffer delay is applied as intended). */
	double best_off = 0.0, best_rms = 1e18;
	for (double off = -20e6; off <= 20e6; off += 0.05e6) {
		double se = 0.0;
		size_t n = 0;
		for (const bar_sample &b : out) {
			const double e = (double)b.ts - delay_ns;
			const double v = blend(shown, e - win_len, e, off, true, (double)b.ts);
			if (std::isnan(v))
				continue;
			se += (b.centre - v) * (b.centre - v);
			n++;
		}
		if (n > out.size() / 2 && sqrt(se / (double)n) < best_rms) {
			best_rms = sqrt(se / (double)n);
			best_off = off;
		}
	}

	/* Unevenness: the bar moves at a constant speed, so every output frame should
	 * move it by speed/60. Pairs near the edges, where it bounces, are skipped. */
	const double step = speed / 60.0;
	auto inside = [](double x) { return x > 50.0 && x < OUT_W - 50.0; };
	std::vector<double> err, j_out, j_ideal, j_newest, j_old, j_true;
	double max_err = 0.0;
	double p_out = NAN, p_ideal = NAN, p_newest = NAN, p_old = NAN, p_true = NAN;
	uint64_t prev_ts = 0;
	for (const bar_sample &b : out) {
		const double e = (double)b.ts - delay_ns;
		const double ideal = blend(shown, e - win_len, e, best_off, true, (double)b.ts);
		const double nw = newest(shown_old, e - best_off);
		const double old = blend(shown_old, e - win_len, e, best_off, false);
		const double tr = blend(shown_true, e - win_len, e, best_off + true_off, true);
		if (std::isnan(ideal) || std::isnan(nw) || std::isnan(old) || std::isnan(tr)) {
			prev_ts = 0;
			continue;
		}
		err.push_back(b.centre - ideal);
		max_err = std::max(max_err, fabs(b.centre - ideal));
		if (prev_ts && (double)(b.ts - prev_ts) < interval * 1.5 && inside(b.centre) && inside(p_out) &&
		    inside(ideal) && inside(p_ideal) && inside(nw) && inside(p_newest) && inside(old) && inside(p_old) &&
		    inside(tr) && inside(p_true)) {
			j_out.push_back(fabs(b.centre - p_out) - step);
			j_ideal.push_back(fabs(ideal - p_ideal) - step);
			j_newest.push_back(fabs(nw - p_newest) - step);
			j_old.push_back(fabs(old - p_old) - step);
			j_true.push_back(fabs(tr - p_true) - step);
		}
		prev_ts = b.ts;
		p_out = b.centre;
		p_ideal = ideal;
		p_newest = nw;
		p_old = old;
		p_true = tr;
	}

	const double err_rms = rms(err), jo = rms(j_out), ji = rms(j_ideal), jn = rms(j_newest);
	printf("this source vs. its method applied to the captured frames: RMS error %.2f px, max %.2f px over %zu output "
	       "frames (timing fit %+.1f ms)\n",
	       err_rms, max_err, err.size(), best_off / 1e6);
	printf("uneven motion (RMS deviation from an even %.1f px per output frame):\n", step);
	printf("  this source: %.2f px   its method: %.2f px   newest frame only, like a normal capture: %.2f px\n", jo, ji,
	       jn);
	printf("  previous version (timestamps, each frame held): %.2f px   best possible (each frame at the game's own "
	       "present time): %.2f px\n",
	       rms(j_old), rms(j_true));

	/* The plugin can only blend the frames WGC delivers, so it is held to its
	 * method applied to those, and must clearly beat a normal capture. */
	const bool ok = err_rms <= 0.5 && jo <= ji + 0.25 && jo < 0.75 * jn;
	printf("VRR test: %s (needs RMS error <= 0.5 px, unevenness within 0.25 px of the method's and under 75%% of a "
	       "normal capture's)\n",
	       ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}

/* ------------------------------------------------------------------------- */
/* Benchmark                                                                 */

static uint64_t process_cpu_ns()
{
	FILETIME created, exited, kernel, user;
	GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
	auto ns = [](FILETIME f) { return (((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime) * 100ULL; };
	return ns(kernel) + ns(user);
}

/* this process's use of dedicated video memory on adapter 0 (the one OBS uses here) */
static double process_vram_mb()
{
	double mb = -1.0;
	IDXGIFactory1 *factory = nullptr;
	IDXGIAdapter1 *adapter = nullptr;
	IDXGIAdapter3 *adapter3 = nullptr;
	if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapters1(0, &adapter)) &&
	    SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(&adapter3)))) {
		DXGI_QUERY_VIDEO_MEMORY_INFO info;
		if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
			mb = (double)info.CurrentUsage / 1048576.0;
	}
	if (adapter3)
		adapter3->Release();
	if (adapter)
		adapter->Release();
	if (factory)
		factory->Release();
	return mb;
}

/* Windows' per-process GPU 3D engine utilization (what Task Manager shows) */
struct gpu_counter {
	PDH_HQUERY query = nullptr;
	PDH_HCOUNTER counter = nullptr;

	bool open()
	{
		wchar_t path[128];
		swprintf(path, 128, L"\\GPU Engine(pid_%lu_*engtype_3D)\\Utilization Percentage", GetCurrentProcessId());
		return PdhOpenQueryW(nullptr, 0, &query) == ERROR_SUCCESS &&
		       PdhAddEnglishCounterW(query, path, 0, &counter) == ERROR_SUCCESS;
	}
	void sample() { PdhCollectQueryData(query); }
	double value() /* average between the last two samples, summed over engines */
	{
		DWORD size = 0, count = 0;
		PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &size, &count, nullptr);
		std::vector<uint8_t> buf(size);
		auto *items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(buf.data());
		if (!size || PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &size, &count, items) != ERROR_SUCCESS)
			return -1.0;
		double sum = 0.0;
		for (DWORD i = 0; i < count; i++)
			if (items[i].FmtValue.CStatus == ERROR_SUCCESS)
				sum += items[i].FmtValue.doubleValue;
		return sum;
	}
};

struct phase_result {
	std::string name;
	double cpu = 0, gpu = 0, vram = 0, render_ms = 0;
	uint32_t lagged = 0;
};

static obs_source_t *create_obs_display_capture()
{
	/* OBS's own Display Capture on the primary monitor, using Windows Graphics
	 * Capture like this plugin does */
	obs_properties_t *props = obs_get_source_properties("monitor_capture");
	if (!props)
		return nullptr;
	std::string id;
	obs_property_t *list = obs_properties_get(props, "monitor_id");
	for (size_t i = 0; list && i < obs_property_list_item_count(list); i++) {
		const char *name = obs_property_list_item_name(list, i);
		const char *value = obs_property_list_item_string(list, i);
		if (id.empty() || (name && strstr(name, "Primary") && value))
			id = value ? value : "";
	}
	obs_properties_destroy(props);
	if (id.empty())
		return nullptr;

	obs_data_t *s = obs_data_create();
	obs_data_set_string(s, "monitor_id", id.c_str());
	obs_data_set_int(s, "method", 2); /* WGC */
	obs_data_set_bool(s, "capture_cursor", false);
	obs_source_t *src = obs_source_create("monitor_capture", "OBS Display Capture", s, nullptr);
	obs_data_release(s);
	return src;
}

static int run_bench(int phase_seconds, uint32_t cx, uint32_t cy)
{
	gpu_counter gpu;
	if (!gpu.open())
		printf("(GPU utilization counter unavailable)\n");

	auto run_phase = [&](const char *name, obs_source_t *src) {
		printf("--- %s\n", name);
		fflush(stdout);
		obs_set_output_source(0, src);
		Sleep(3000);
		const uint32_t lag0 = obs_get_lagged_frames();
		const uint64_t cpu0 = process_cpu_ns(), wall0 = os_gettime_ns();
		gpu.sample();
		Sleep(phase_seconds * 1000);
		gpu.sample();
		phase_result r;
		r.name = name;
		r.cpu = 100.0 * (double)(process_cpu_ns() - cpu0) / (double)(os_gettime_ns() - wall0);
		r.gpu = gpu.value();
		r.vram = process_vram_mb();
		r.render_ms = (double)obs_get_average_frame_time_ns() / 1e6;
		r.lagged = obs_get_lagged_frames() - lag0;
		obs_set_output_source(0, nullptr);
		Sleep(500);
		return r;
	};

	std::vector<phase_result> results;
	Sleep(3000); /* let OBS finish starting up before measuring anything */
	results.push_back(run_phase("OBS idle (empty scene)", nullptr));

	if (obs_source_t *obs_cap = create_obs_display_capture()) {
		results.push_back(run_phase("OBS Display Capture (WGC)", obs_cap));
		obs_source_release(obs_cap);
	} else {
		printf("(OBS Display Capture not available, skipping that comparison)\n");
	}

	obs_data_t *s = obs_data_create();
	obs_data_set_int(s, "capture_mode", 1); /* entire display: primary monitor */
	obs_data_set_bool(s, "cursor", false);
	obs_data_set_bool(s, "capture_audio", false);
	obs_source_t *ours = obs_source_create("smooth_game_capture", "Smooth Game Capture", s, nullptr);
	obs_data_release(s);
	if (!ours) {
		printf("could not create the plugin's source\n");
		return 1;
	}
	results.push_back(run_phase("Smooth Game Capture (display)", ours));
	obs_source_release(ours);
	results.push_back(run_phase("OBS idle again", nullptr));

	/* Freed GPU memory is often kept by the driver for reuse, so VRAM after a
	 * source is gone says little. Create and destroy the source repeatedly
	 * instead: a leak keeps growing, a cache levels off. */
	std::vector<double> cycles;
	for (int i = 0; i < 5; i++) {
		obs_data_t *cs = obs_data_create();
		obs_data_set_int(cs, "capture_mode", 1);
		obs_data_set_bool(cs, "cursor", false);
		obs_data_set_bool(cs, "capture_audio", false);
		obs_source_t *src = obs_source_create("smooth_game_capture", "leak check", cs, nullptr);
		obs_data_release(cs);
		obs_set_output_source(0, src);
		Sleep(2500);
		obs_set_output_source(0, nullptr);
		obs_source_release(src);
		Sleep(1500);
		cycles.push_back(process_vram_mb());
	}
	printf("VRAM after creating, showing and destroying the source 5 times:");
	for (double mb : cycles)
		printf(" %.0f", mb);
	printf(" MB\n");

	printf("\nOBS at %ux%u, 60 fps; capturing the primary display while a test window updates it every refresh.\n",
	       cx, cy);
	printf("CPU is %% of one core for the whole process; GPU is this process's 3D engine utilization.\n\n");
	printf("%-32s %8s %8s %10s %14s %7s\n", "", "CPU", "GPU", "VRAM", "render thread", "lagged");
	for (const phase_result &r : results)
		printf("%-32s %7.1f%% %7.1f%% %7.0f MB %11.2f ms %7u\n", r.name.c_str(), r.cpu, r.gpu, r.vram, r.render_ms,
		       r.lagged);
	return 0;
}

/* ------------------------------------------------------------------------- */
/* Probe: what WGC delivers, frame by frame                                  */

/* The bar test window moves the bar 12 px per presented frame (wrapping at
 * 954), so the bar position says how many game frames apart two captures are. */
static int game_frames_between(double a, double b)
{
	double d = b - a;
	if (d < -6.0)
		d += 954.0;
	return (int)lround(d / 12.0);
}

static int run_probe(HWND window, bool display, int seconds)
{
	if (!ref_capture_start(window, display)) {
		printf("could not start the probe capture\n");
		return 1;
	}
	Sleep(seconds * 1000);
	std::vector<ref_frame> f = ref_capture_stop();
	std::vector<ref_frame> v;
	for (const ref_frame &r : f)
		if (r.centre >= 0.0)
			v.push_back(r);
	if (v.size() < 50) {
		printf("only %zu frames with the bar visible\n", v.size());
		return 1;
	}

	char path[MAX_PATH + 32] = {};
	GetTempPathA(MAX_PATH, path);
	strcat(path, display ? "sgc-probe-display.txt" : "sgc-probe-window.txt");
	if (FILE *out = fopen(path, "w")) {
		fprintf(out, "ts_ns arrival_ns centre\n");
		for (const ref_frame &r : v)
			fprintf(out, "%llu %llu %.1f\n", (unsigned long long)r.ts, (unsigned long long)r.arrival, r.centre);
		fclose(out);
	}

	const double span = (double)(v.back().arrival - v.front().arrival) / 1e9;
	size_t same_ts = 0;
	int steps_all[6] = {}, steps_dup[6] = {}, steps_after_dup[6] = {};
	double dup_arrival_gap = 0.0;
	for (size_t i = 1; i < v.size(); i++) {
		const int s = std::clamp(game_frames_between(v[i - 1].centre, v[i].centre), 0, 5);
		steps_all[s]++;
		if (v[i].ts == v[i - 1].ts) {
			same_ts++;
			steps_dup[s]++;
			dup_arrival_gap += (double)(v[i].arrival - v[i - 1].arrival) / 1e6;
		} else if (i >= 2 && v[i - 1].ts == v[i - 2].ts) {
			steps_after_dup[s]++;
		}
	}

	const size_t odd = (size_t)std::count_if(v.begin(), v.end(), [](const ref_frame &r) { return r.lit < 5 || r.lit > 7; });
	printf("%s capture: %zu frames in %.1f s (%.1f fps), %zu with the same timestamp as the one before, %zu where "
	       "the bar row doesn't look like one 6 px bar (covered?)\n",
	       display ? "display" : "window", v.size(), span, (double)v.size() / span, same_ts, odd);
	printf("game frames advanced between consecutive captures (0 = same content again):\n");
	printf("  all:                        0:%d 1:%d 2:%d 3:%d 4:%d 5+:%d\n", steps_all[0], steps_all[1],
	       steps_all[2], steps_all[3], steps_all[4], steps_all[5]);
	if (same_ts) {
		printf("  2nd of a same-timestamp pair: 0:%d 1:%d 2:%d 3:%d 4:%d 5+:%d (arrives %.2f ms after the 1st)\n",
		       steps_dup[0], steps_dup[1], steps_dup[2], steps_dup[3], steps_dup[4], steps_dup[5],
		       dup_arrival_gap / (double)same_ts);
		printf("  frame after a pair:           0:%d 1:%d 2:%d 3:%d 4:%d 5+:%d\n", steps_after_dup[0],
		       steps_after_dup[1], steps_after_dup[2], steps_after_dup[3], steps_after_dup[4],
		       steps_after_dup[5]);
	}
	printf("first 24 frames: timestamp step / arrival step (ms), game frames advanced\n");
	for (size_t i = 1; i < std::min<size_t>(v.size(), 25); i++)
		printf("  %+7.2f / %+7.2f  %d%s\n", (double)(v[i].ts - v[i - 1].ts) / 1e6,
		       (double)(int64_t)(v[i].arrival - v[i - 1].arrival) / 1e6,
		       game_frames_between(v[i - 1].centre, v[i].centre), v[i].ts == v[i - 1].ts ? "  <- same ts" : "");
	printf("(saved to %s)\n", path);
	return 0;
}

/* Window and display captured at the same time. The window capture gives every
 * game frame its own display time, so matching bar positions shows which real
 * time each frame of a display-capture same-timestamp pair belongs to. */
static int run_probe_both(HWND window, int seconds)
{
	if (!ref_capture_start(window, false, 0) || !ref_capture_start(window, true, 1)) {
		ref_capture_stop(0);
		ref_capture_stop(1);
		printf("could not start the probe captures\n");
		return 1;
	}
	Sleep(seconds * 1000);
	std::vector<ref_frame> mon = ref_capture_stop(1), win = ref_capture_stop(0);
	auto keep_visible = [](std::vector<ref_frame> &f) {
		f.erase(std::remove_if(f.begin(), f.end(), [](const ref_frame &r) { return r.centre < 0.0; }), f.end());
	};
	keep_visible(mon);
	keep_visible(win);
	if (mon.size() < 50 || win.size() < 50) {
		printf("too few frames: display %zu, window %zu\n", mon.size(), win.size());
		return 1;
	}

	size_t win_same = 0;
	double win_lat = 0.0;
	for (size_t i = 0; i < win.size(); i++) {
		win_lat += (double)((int64_t)win[i].arrival - (int64_t)win[i].ts) / 1e6;
		if (i && win[i].ts == win[i - 1].ts)
			win_same++;
	}
	printf("window capture: %zu frames, %zu with the same timestamp as the one before, arrives %.2f ms after its "
	       "timestamp on average\n",
	       win.size(), win_same, win_lat / (double)win.size());

	/* role 0 = single frame, 1 = first of a same-timestamp pair, 2 = second */
	const char *names[3] = {"single frames", "1st of a pair ", "2nd of a pair "};
	double off_sum[3] = {}, off_min[3] = {1e9, 1e9, 1e9}, off_max[3] = {-1e9, -1e9, -1e9}, lat_sum[3] = {};
	int n[3] = {}, unmatched = 0;
	for (size_t i = 0; i < mon.size(); i++) {
		int role = 0;
		if (i + 1 < mon.size() && mon[i + 1].ts == mon[i].ts)
			role = 1;
		else if (i > 0 && mon[i - 1].ts == mon[i].ts)
			role = 2;
		int64_t best = INT64_MAX;
		for (const ref_frame &w : win) {
			if (fabs(w.centre - mon[i].centre) > 3.0)
				continue;
			const int64_t d = (int64_t)mon[i].ts - (int64_t)w.ts;
			if (llabs(d) < llabs(best))
				best = d;
		}
		if (best == INT64_MAX || llabs(best) > 40000000) {
			unmatched++;
			continue;
		}
		const double off = (double)best / 1e6;
		off_sum[role] += off;
		off_min[role] = std::min(off_min[role], off);
		off_max[role] = std::max(off_max[role], off);
		lat_sum[role] += (double)((int64_t)mon[i].arrival - (int64_t)mon[i].ts) / 1e6;
		n[role]++;
	}
	printf("display capture: %zu frames (%d not found in the window capture)\n", mon.size(), unmatched);
	printf("display timestamp minus window timestamp of the same game frame:\n");
	for (int r = 0; r < 3; r++)
		if (n[r])
			printf("  %s %4d: %+6.2f ms (%+.2f to %+.2f), arrives %.2f ms after its timestamp\n", names[r], n[r],
			       off_sum[r] / n[r], off_min[r], off_max[r], lat_sum[r] / n[r]);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 5) {
		fprintf(stderr,
			"usage: %s <plugin.dll> <data dir> <test-window.exe> <out.bmp> [--seconds N] [--delay MS]\n"
			"       [--av on|off|toggle] [--audio-extra MS] [--buffering MS]\n"
			"       [--vrr on] [--shutter PERCENT] [--bench SECONDS_PER_PHASE]\n"
			"  toggle: starts with audio sync off and turns it on halfway through\n"
			"  vrr:    uneven game frame times, checks the blend against the ideal\n"
			"  bench:  CPU/GPU/VRAM of OBS idle vs. OBS Display Capture vs. this plugin\n",
			argv[0]);
		return 2;
	}
	const char *plugin = argv[1];
	const char *data_dir = argv[2];
	const char *window_exe = argv[3];
	const char *out_bmp = argv[4];
	int seconds = 13;
	int delay_ms = -1;
	int av = -1; /* -1 = blend test, 0/1 = sync test with audio sync off/on, 2 = toggle */
	int audio_extra_ms = 0;
	int buffering_ms = 0;
	int shutter_pct = 100;
	int bench_seconds = 0;
	int probe = -1; /* 0 = window, 1 = display, 2 = both at once */
	bool display_capture = false;
	double vrr_fps = 0.0, vrr_fps_hi = 0.0; /* VRR test: steady (or drifting) game frame rate */
	for (int i = 5; i + 1 < argc; i += 2) {
		if (strcmp(argv[i], "--seconds") == 0)
			seconds = atoi(argv[i + 1]);
		else if (strcmp(argv[i], "--delay") == 0)
			delay_ms = atoi(argv[i + 1]);
		else if (strcmp(argv[i], "--av") == 0)
			av = strcmp(argv[i + 1], "on") == 0 ? 1 : strcmp(argv[i + 1], "toggle") == 0 ? 2 : 0;
		else if (strcmp(argv[i], "--audio-extra") == 0)
			audio_extra_ms = atoi(argv[i + 1]);
		else if (strcmp(argv[i], "--buffering") == 0)
			buffering_ms = atoi(argv[i + 1]);
		else if (strcmp(argv[i], "--vrr") == 0)
			g_vrr = strcmp(argv[i + 1], "on") == 0;
		else if (strcmp(argv[i], "--shutter") == 0)
			shutter_pct = atoi(argv[i + 1]);
		else if (strcmp(argv[i], "--bench") == 0)
			bench_seconds = atoi(argv[i + 1]);
		else if (strcmp(argv[i], "--probe") == 0)
			probe = strcmp(argv[i + 1], "display") == 0 ? 1 : strcmp(argv[i + 1], "both") == 0 ? 2 : 0;
		else if (strcmp(argv[i], "--capture") == 0)
			display_capture = strcmp(argv[i + 1], "display") == 0;
		else if (strcmp(argv[i], "--fps") == 0) {
			/* N, or LOW-HIGH for an uncapped game drifting between the two */
			vrr_fps = atof(argv[i + 1]);
			if (const char *dash = strchr(argv[i + 1], '-'))
				vrr_fps_hi = atof(dash + 1);
		}
	}
	if (probe >= 0)
		av = -1; /* --vrr on still applies: the window then runs like an uncapped game */
	if (bench_seconds > 0) {
		g_vrr = false;
		av = -1;
		seconds = 4 * (bench_seconds + 4) + 35; /* test window runs through all phases */
	}
	if (g_vrr)
		av = -1;
	if (av >= 0)
		display_capture = false;
	g_count_bars = !g_vrr && av < 0 && bench_seconds <= 0 && probe < 0;
	char vrr_log[MAX_PATH + 32] = {};
	GetTempPathA(MAX_PATH, vrr_log);
	strcat(vrr_log, "sgc-vrr-frames.txt");
	if (g_vrr)
		DeleteFileA(vrr_log);
	g_save_at = (uint32_t)(seconds * 60 / 2);

	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	base_set_log_handler(log_handler, nullptr);

	/* libobs loads libobs-d3d11 / libobs-winrt with the default DLL search dirs,
	 * which don't include the working directory (OBS's bin\64bit). */
	wchar_t cwd[MAX_PATH];
	GetCurrentDirectoryW(MAX_PATH, cwd);
	AddDllDirectory(cwd);

	/* start the fake game */
	std::string cmd = std::string("\"") + window_exe + "\" " + std::to_string(seconds + 4);
	if (g_vrr) {
		cmd += std::string(" 720 vrr \"") + vrr_log + "\"";
		if (vrr_fps > 0.0)
			cmd += " " + std::to_string(vrr_fps);
		if (vrr_fps_hi > vrr_fps)
			cmd += " " + std::to_string(vrr_fps_hi);
	}
	else
		cmd += av >= 0 ? " 12 flash" : " 12 bar";
	STARTUPINFOA si = {sizeof(si)};
	PROCESS_INFORMATION pi = {};
	if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
		fprintf(stderr, "could not start %s\n", window_exe);
		return 1;
	}
	Sleep(1500);
	const HWND test_window = FindWindowW(L"SGCTestWindow", nullptr);
	g_refresh_ns = refresh_period_ns(test_window);

	if (probe >= 0) {
		/* no OBS needed: just look at what WGC delivers */
		HWND window = FindWindowW(L"SGCTestWindow", nullptr);
		const int probe_seconds = std::max(2, seconds - 2);
		const int rc = !window      ? 1
			       : probe == 2 ? run_probe_both(window, probe_seconds)
					    : run_probe(window, probe == 1, probe_seconds);
		if (g_vrr) /* let it write its frame log (sgc-vrr-frames.txt) on exit */
			WaitForSingleObject(pi.hProcess, 15000);
		TerminateProcess(pi.hProcess, 0);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		return rc;
	}

	if (!obs_startup("en-US", nullptr, nullptr)) {
		fprintf(stderr, "obs_startup failed\n");
		return 1;
	}

	/* --buffering MS: OBS's fixed audio buffering ("low latency audio buffering
	 * mode" off, buffer fixed up front), so source timestamps are always honoured */
	obs_audio_info2 oai = {};
	oai.samples_per_sec = SAMPLE_RATE;
	oai.speakers = SPEAKERS_STEREO;
	oai.max_buffering_ms = buffering_ms > 0 ? (uint32_t)buffering_ms : 0;
	oai.fixed_buffering = buffering_ms > 0;
	if (!obs_reset_audio2(&oai)) {
		fprintf(stderr, "obs_reset_audio failed\n");
		return 1;
	}

	/* the benchmark captures the whole primary display, so the canvas matches it */
	const uint32_t canvas_w = bench_seconds > 0 ? (uint32_t)GetSystemMetrics(SM_CXSCREEN) : OUT_W;
	const uint32_t canvas_h = bench_seconds > 0 ? (uint32_t)GetSystemMetrics(SM_CYSCREEN) : OUT_H;

	obs_video_info ovi = {};
	ovi.graphics_module = "libobs-d3d11";
	ovi.fps_num = 60;
	ovi.fps_den = 1;
	ovi.base_width = ovi.output_width = canvas_w;
	ovi.base_height = ovi.output_height = canvas_h;
	ovi.output_format = VIDEO_FORMAT_RGBA;
	ovi.adapter = 0;
	ovi.gpu_conversion = true;
	ovi.colorspace = VIDEO_CS_709;
	ovi.range = VIDEO_RANGE_FULL;
	ovi.scale_type = OBS_SCALE_BICUBIC;
	if (obs_reset_video(&ovi) != OBS_VIDEO_SUCCESS) {
		fprintf(stderr, "obs_reset_video failed\n");
		return 1;
	}

	if (av >= 0) {
		/* OBS's per-application audio capture lives in the win-wasapi core plugin */
		obs_module_t *wasapi = nullptr;
		if (obs_open_module(&wasapi, "../../core/win-wasapi/win-wasapi.dll", "../../core/win-wasapi/data") !=
			    MODULE_SUCCESS ||
		    !obs_init_module(wasapi)) {
			fprintf(stderr, "could not load win-wasapi\n");
			return 1;
		}
	}

	if (bench_seconds > 0) {
		/* OBS's own Display Capture, for comparison */
		obs_module_t *wincap = nullptr;
		if (obs_open_module(&wincap, "../../core/win-capture/win-capture.dll", "../../core/win-capture/data") !=
			    MODULE_SUCCESS ||
		    !obs_init_module(wincap))
			printf("(could not load win-capture)\n");
	}

	obs_module_t *module = nullptr;
	if (obs_open_module(&module, plugin, data_dir) != MODULE_SUCCESS || !obs_init_module(module)) {
		fprintf(stderr, "could not load %s\n", plugin);
		return 1;
	}

	if (bench_seconds > 0) {
		const int rc = run_bench(bench_seconds, canvas_w, canvas_h);
		obs_shutdown();
		TerminateProcess(pi.hProcess, 0);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		return rc;
	}

	obs_data_t *settings = obs_data_create();
	obs_data_set_int(settings, "capture_mode", display_capture ? 1 : 0); /* display: the primary one */
	obs_data_set_string(settings, "window", "SGC Test Pattern:SGCTestWindow:sgc-test-window.exe");
	obs_data_set_int(settings, "priority", 1);
	obs_data_set_bool(settings, "cursor", false);
	obs_data_set_bool(settings, "capture_audio", av >= 0);
	obs_data_set_bool(settings, "audio_sync", av == 1);
	obs_data_set_int(settings, "audio_offset_ms", audio_extra_ms);
	if (delay_ms >= 0)
		obs_data_set_int(settings, "delay_ms", delay_ms);
	obs_data_set_int(settings, "shutter", shutter_pct);
	obs_source_t *source = obs_source_create("smooth_game_capture", "test capture", settings, nullptr);
	obs_data_release(settings);
	if (!source) {
		fprintf(stderr, "could not create source\n");
		return 1;
	}

	/* Display capture: show only the test window's part of the display, cropped
	 * out in a scene, so the output looks the same as with window capture. */
	obs_scene_t *scene = nullptr;
	if (display_capture) {
		const HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
		MONITORINFO mi = {sizeof(mi)};
		RECT client{};
		POINT tl{};
		if (!test_window || MonitorFromWindow(test_window, MONITOR_DEFAULTTONEAREST) != primary ||
		    !GetMonitorInfoW(primary, &mi) || !GetClientRect(test_window, &client) ||
		    !ClientToScreen(test_window, &tl)) {
			fprintf(stderr, "the test window must be on the primary display\n");
			return 1;
		}
		obs_sceneitem_crop crop = {};
		crop.left = tl.x - mi.rcMonitor.left;
		crop.top = tl.y - mi.rcMonitor.top;
		crop.right = (mi.rcMonitor.right - mi.rcMonitor.left) - crop.left - client.right;
		crop.bottom = (mi.rcMonitor.bottom - mi.rcMonitor.top) - crop.top - client.bottom;
		scene = obs_scene_create_private("display test");
		obs_sceneitem_set_crop(obs_scene_add(scene, source), &crop);
		obs_set_output_source(0, obs_scene_get_source(scene));
		printf("capturing the whole display, cropped to the test window at %d,%d\n", crop.left, crop.top);
	} else {
		obs_set_output_source(0, source);
	}
	obs_add_raw_video_callback(nullptr, raw_video, nullptr);
	if (g_vrr) {
		/* the reference captures the same way as the plugin, so both get the same kind of frames */
		HWND window = FindWindowW(L"SGCTestWindow", nullptr);
		if (!window || !ref_capture_start(window, display_capture)) {
			fprintf(stderr, "could not start the reference capture\n");
			return 1;
		}
	}
	if (av >= 0) {
		obs_add_raw_audio_callback(0, nullptr, raw_audio, nullptr);
		obs_source_add_audio_capture_callback(source, source_audio, nullptr);
	}

	if (av == 2) {
		Sleep(seconds * 1000 / 2);
		obs_data_t *on = obs_data_create();
		obs_data_set_bool(on, "audio_sync", true);
		g_toggle_ts = os_gettime_ns();
		obs_source_update(source, on);
		obs_data_release(on);
		Sleep(500);
		g_toggle_expect = obs_source_get_sync_offset(source);
		Sleep(seconds * 1000 - seconds * 1000 / 2 - 500);
	} else {
		Sleep(seconds * 1000);
	}

	if (av >= 0) {
		obs_source_remove_audio_capture_callback(source, source_audio, nullptr);
		obs_remove_raw_audio_callback(0, raw_audio, nullptr);
		printf("audio reaching the source: %llu blocks, peak %.3f\n", (unsigned long long)g_src_blocks.load(),
		       g_src_peak);
	}
	if (g_vrr) {
		g_ref_frames = ref_capture_stop();
		/* keep what WGC delivered next to the game's log, for digging into failures */
		std::string path = std::string(vrr_log) + ".captured.txt";
		if (FILE *cf = fopen(path.c_str(), "w")) {
			for (const ref_frame &r : g_ref_frames)
				fprintf(cf, "%llu %.1f %llu\n", (unsigned long long)r.ts, r.centre,
					(unsigned long long)r.arrival);
			fclose(cf);
		}
	}
	obs_remove_raw_video_callback(raw_video, nullptr);
	printf("source size: %ux%u, output frames: %u, audio active: %s, sync offset: %lld ms\n",
	       obs_source_get_width(source), obs_source_get_height(source), g_frames.load(),
	       obs_source_audio_active(source) ? "yes" : "no",
	       (long long)(obs_source_get_sync_offset(source) / 1000000));
	obs_set_output_source(0, nullptr);
	if (scene)
		obs_scene_release(scene);
	obs_source_release(source);
	obs_shutdown();

	WaitForSingleObject(pi.hProcess, 10000);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);

	if (g_vrr)
		return print_vrr(vrr_log, (delay_ms >= 0 ? delay_ms : 16) * 1e6, shutter_pct / 100.0); /* plugin default */

	std::lock_guard<std::mutex> lock(g_mutex);
	if (av >= 0)
		return print_av_sync();

	if (g_frame.empty()) {
		fprintf(stderr, "no frame captured\n");
		return 1;
	}
	print_profile(g_frame);
	if (!write_bmp(out_bmp, g_frame))
		return 1;
	printf("saved %s\n", out_bmp);

	/* The game runs at the refresh rate, so a 1/60 s blend window overlaps
	 * interval / refresh period + 1 of its frames on average (partly at the
	 * ends). Dropping frames, e.g. one of each pair sharing a timestamp,
	 * shows up as fewer. */
	const double interval = 1e9 / 60.0 * std::clamp(shutter_pct / 100.0, 0.05, 1.0);
	const double expected = interval / g_refresh_ns + 1.0;
	const double mean = g_bar_frames ? g_bar_runs / g_bar_frames : 0.0;

	/* The bar moves the same distance every game frame and the game runs at a
	 * steady rate, so with every frame at the right time the blended bar
	 * position moves the same distance every output frame. Frames at wrong
	 * times (or missing) make that uneven. */
	std::vector<double> steps;
	for (size_t i = 1; i < g_blend_samples.size(); i++) {
		const blend_sample &a = g_blend_samples[i - 1], &b = g_blend_samples[i];
		const double d = b.centre - a.centre;
		if (a.valid && b.valid && (double)(b.ts - a.ts) < 1.5e9 / 60.0 && d > 0.0 && d < 200.0)
			steps.push_back(d);
	}
	double step_mean = 0.0, step_rms = 0.0;
	for (double d : steps)
		step_mean += d;
	step_mean = steps.empty() ? 0.0 : step_mean / (double)steps.size();
	for (double d : steps)
		step_rms += (d - step_mean) * (d - step_mean);
	step_rms = steps.empty() ? 1e9 : sqrt(step_rms / (double)steps.size());

	const bool frames_ok = g_bar_frames > 60 && mean >= 0.85 * expected;
	const bool motion_ok = steps.size() > 60 && step_rms <= 1.0;
	printf("%s blend test: %.2f game frames per output frame (expected about %.2f at %.0f Hz); bar moves %.2f px "
	       "per output frame, unevenness %.2f px RMS over %zu steps: %s\n",
	       display_capture ? "display" : "window", mean, expected, 1e9 / g_refresh_ns, step_mean, step_rms,
	       steps.size(), frames_ok && motion_ok ? "PASS" : "FAIL");
	printf("  (needs at least 85%% of the expected frames, and unevenness <= 1 px)\n");
	return frames_ok && motion_ok ? 0 : 1;
}
