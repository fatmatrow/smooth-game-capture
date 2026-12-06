// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Smooth Game Capture
 *
 * Captures a game window (or a display) with Windows Graphics Capture, which
 * delivers every frame the game shows along with a timestamp, and resamples
 * that stream to OBS's output frame rate: the picture is taken to move
 * linearly from each game frame to the next, and that is averaged over
 *
 *   window = [T - delay - shutter * frame_interval,  T - delay)
 *
 * With a 360-degree shutter (100%) every game frame contributes according to
 * when it was on screen, so a 144/165/180/240 fps game, or an uncapped one
 * whose frame rate wanders, becomes evenly paced 60 fps with natural motion
 * blur instead of the judder you get from OBS picking whichever frame happens
 * to be newest at each tick. Frame times come from the WGC timestamps on a
 * fixed-refresh display, and from arrival times with VRR (see push_frame).
 *
 * Threading:
 *  - FrameArrived (WinRT worker thread) copies each frame into a slot texture
 *    and queues it. It holds the OBS graphics lock while doing so.
 *  - video_render (graphics thread, graphics lock held) integrates the queued
 *    frames for the current output window into a float accumulation texture.
 *  - video_tick (graphics thread, graphics lock NOT held) finds the target and
 *    starts/stops capture sessions.
 *  The frame store is only ever touched with the graphics lock held.
 */

#include <Windows.h>
#include <unknwn.h>
#include <inspectable.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dwmapi.h>
#include <Windows.Graphics.Capture.Interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>

#include <obs-module.h>
#include <util/platform.h>
#include <util/dstr.h>
#include <util/bmem.h>
#include <util/windows/window-helpers.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace wf = winrt::Windows::Foundation;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wdx = winrt::Windows::Graphics::DirectX;
namespace wd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

#define LOG_PREFIX "[smooth-game-capture] "

#define S_MODE "capture_mode"
#define S_WINDOW "window"
#define S_PRIORITY "priority"
#define S_MONITOR "monitor"
#define S_CLIENT_AREA "client_area"
#define S_CURSOR "cursor"
#define S_SHUTTER "shutter"
#define S_DELAY "delay_ms"
#define S_LINEAR "linear_blend"
#define S_CAPTURE_AUDIO "capture_audio"
#define S_AUDIO_SYNC "audio_sync"
#define S_AUDIO_OFFSET "audio_offset_ms"
#define S_AUDIO_SYNC_INFO "audio_sync_info"
#define S_INFO "info"

/* OBS's per-application audio capture (win-wasapi, Windows 10 2004+) */
static constexpr const char *AUDIO_SOURCE_TYPE = "wasapi_process_output_capture";

enum capture_mode { MODE_WINDOW = 0, MODE_DISPLAY = 1 };

static constexpr size_t MAX_SLOTS = 32;   /* frames kept in VRAM at most */
static constexpr int TEX_PER_PASS = 8;    /* must match blend.effect */
static constexpr int POOL_BUFFERS = 3;    /* WGC frame pool depth */
static constexpr float RETRY_SECONDS = 1.0f;
static constexpr float STATS_SECONDS = 10.0f;

static const char *tr(const char *key)
{
	return obs_module_text(key);
}

struct smooth_capture;
static void push_frame(smooth_capture *sc, ID3D11DeviceContext *ctx, ID3D11Texture2D *src, const D3D11_BOX &box,
		       uint64_t ts, uint64_t arrival);

/* ------------------------------------------------------------------------- */
/* Windows Graphics Capture session                                          */

struct wgc_session {
	smooth_capture *owner = nullptr;
	HWND window = nullptr;
	HMONITOR monitor = nullptr; /* display mode */
	bool client_area = false;

	wgc::GraphicsCaptureItem item{nullptr};
	wd3d::IDirect3DDevice device{nullptr};
	wgc::Direct3D11CaptureFramePool pool{nullptr};
	wgc::GraphicsCaptureSession session{nullptr};
	wgc::Direct3D11CaptureFramePool::FrameArrived_revoker frame_arrived;
	wgc::GraphicsCaptureItem::Closed_revoker closed;
	winrt::com_ptr<ID3D11DeviceContext> context;
	winrt::Windows::Graphics::SizeInt32 pool_size{};

	std::mutex cb_mutex; /* held for the whole FrameArrived callback */
	std::atomic<bool> stopping{false};
	std::atomic<bool> active{false};

	void on_frame_arrived(wgc::Direct3D11CaptureFramePool const &sender);
};

/* ------------------------------------------------------------------------- */
/* Source state                                                              */

struct frame_slot {
	gs_texture_t *tex = nullptr;
	uint64_t ts = 0;     /* ns, when it went on screen (same clock as os_gettime_ns()) */
	uint64_t wgc_ts = 0; /* the timestamp WGC gave it; ts differs for spread frames and with VRR */
};

struct contribution {
	int slot;
	double weight;
};

/* Measures GPU time of a stretch of commands with D3D11 timestamp queries,
 * read back a few frames later without stalling. Graphics lock held for
 * begin/end/poll and release. */
struct gpu_timer {
	static constexpr int N = 32;
	struct entry {
		ID3D11Query *disjoint = nullptr, *t0 = nullptr, *t1 = nullptr;
		bool busy = false;
	} e[N];
	int open = -1;
	std::atomic<uint64_t> total_ns{0}, count{0};

	void begin(ID3D11Device *dev, ID3D11DeviceContext *ctx)
	{
		open = -1;
		for (int i = 0; i < N; i++) {
			if (e[i].busy)
				continue;
			if (!e[i].disjoint) {
				const D3D11_QUERY_DESC dj{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
				const D3D11_QUERY_DESC ts{D3D11_QUERY_TIMESTAMP, 0};
				if (FAILED(dev->CreateQuery(&dj, &e[i].disjoint)) || FAILED(dev->CreateQuery(&ts, &e[i].t0)) ||
				    FAILED(dev->CreateQuery(&ts, &e[i].t1))) {
					release_entry(e[i]);
					return;
				}
			}
			ctx->Begin(e[i].disjoint);
			ctx->End(e[i].t0);
			open = i;
			return;
		}
	}
	void end(ID3D11DeviceContext *ctx)
	{
		if (open < 0)
			return;
		ctx->End(e[open].t1);
		ctx->End(e[open].disjoint);
		e[open].busy = true;
		open = -1;
	}
	void poll(ID3D11DeviceContext *ctx)
	{
		for (entry &x : e) {
			if (!x.busy)
				continue;
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
			UINT64 a = 0, b = 0;
			if (ctx->GetData(x.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
			    ctx->GetData(x.t0, &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
			    ctx->GetData(x.t1, &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
				continue;
			x.busy = false;
			if (!dj.Disjoint && dj.Frequency && b >= a) {
				total_ns += (uint64_t)((double)(b - a) * 1e9 / (double)dj.Frequency);
				count++;
			}
		}
	}
	static void release_entry(entry &x)
	{
		if (x.disjoint)
			x.disjoint->Release();
		if (x.t0)
			x.t0->Release();
		if (x.t1)
			x.t1->Release();
		x = entry{};
	}
	void release()
	{
		for (entry &x : e)
			release_entry(x);
		open = -1;
	}
};

struct smooth_capture {
	obs_source_t *source = nullptr;

	/* target settings: written by update (UI thread), read by tick */
	std::mutex settings_mutex;
	int mode = MODE_WINDOW;
	std::string wclass, title, exe;
	enum window_priority priority = WINDOW_PRIORITY_EXE;
	std::string monitor_id;
	bool client_area = true;
	bool cursor = true;
	std::string target_key;
	std::atomic<bool> target_changed{true};

	/* blend settings: read by the render thread */
	std::atomic<float> shutter{1.0f};
	std::atomic<uint64_t> delay_ns{16000000};
	std::atomic<bool> linear{true};

	/* game audio: a private wasapi_process_output_capture source rerouted into
	 * this one. The child is touched by update/destroy (UI) and tick (graphics). */
	std::mutex audio_mutex;
	obs_source_t *audio_child = nullptr;
	std::string audio_target_key;   /* window/priority from settings last given to the child */
	std::string audio_child_window; /* window string the child is using now */
	HWND audio_window = nullptr;    /* exact window the child was pointed at */
	std::atomic<bool> capture_audio{false};
	std::atomic<bool> audio_sync{true};
	std::atomic<int64_t> audio_extra_ns{0};
	std::atomic<uint64_t> audio_packets{0}; /* audio packets this source has output */

	/* Sync Offset management: update (UI) and tick (graphics) */
	std::mutex sync_mutex;
	bool sync_applied = false;
	int64_t applied_offset = 0;
	bool sync_priming = false; /* waiting for a packet to pass at 1 ns, see apply_audio_sync */
	uint64_t prime_packets = 0;

	/* capture lifecycle: graphics thread only */
	std::shared_ptr<wgc_session> sess;
	std::shared_ptr<wgc_session> zombie; /* parked after device loss */
	float retry_timer = RETRY_SECONDS;
	std::atomic<bool> flush_store{false};

	/* frame store: graphics lock held */
	std::vector<frame_slot> slots;
	std::vector<int> free_slots;
	std::deque<int> queue; /* ascending timestamps, not yet before any window */
	int held = -1;         /* frame on screen at the start of the last window */
	uint32_t frame_cx = 0, frame_cy = 0;
	uint64_t last_push_ts = 0; /* WGC timestamp of the newest frame */
	uint64_t prev_wgc_ts = 0;  /* the distinct WGC timestamp before that */
	size_t prev_after_used = 0; /* refreshes after prev_wgc_ts its frames took, see place_run */
	/* frame timing, see push_frame: timestamps, or with VRR arrival times */
	size_t run_len = 0;        /* frames so far with timestamp last_push_ts */
	uint64_t last_arrival = 0; /* when the newest frame arrived */
	double arrival_lead = 0.0; /* average timestamp minus arrival time of single frames, ns */
	double lead_var = 0.0;     /* and its variance, ns^2 */
	uint64_t lead_n = 0;       /* single frames seen */
	bool have_lead = false;
	double on_grid = 1.0;      /* share of timestamp steps that are whole refreshes (average) */
	bool vrr_timing = false;
	uint64_t last_win_end = 0;
	std::atomic<uint64_t> refresh_ns{0}; /* refresh period of the captured display, 0 = unknown */
	std::vector<contribution> contribs;

	/* output */
	gs_texrender_t *accum = nullptr;
	bool have_output = false;
	bool accum_linear = true;
	uint64_t last_frame_time = 0;
	std::atomic<uint32_t> out_cx{0}, out_cy{0};

	gs_effect_t *effect = nullptr;
	gs_eparam_t *p_tex[TEX_PER_PASS] = {};
	gs_eparam_t *p_weights_lo = nullptr;
	gs_eparam_t *p_weights_hi = nullptr;
	gs_eparam_t *p_num_frames = nullptr;

	/* stats */
	std::atomic<uint64_t> st_frames{0}, st_dropped{0}, st_late{0}, st_outputs{0}, st_blended{0}, st_shared{0},
		st_unshown{0}, st_arrival_timed{0}, st_waited{0};
	std::atomic<int64_t> st_offset_ns{0}; /* arrival time minus frame timestamp */
	std::atomic<uint64_t> st_offset_count{0};
	std::atomic<uint64_t> st_min_gap{UINT64_MAX}, st_max_gap{0}; /* time between game frames */
	gpu_timer gt_blend, gt_copy; /* graphics lock held */
	std::atomic<bool> ts_fallback{false};
	float stats_timer = 0.0f;
};

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */

template<typename T> static winrt::com_ptr<T> dxgi_from(wf::IInspectable const &object)
{
	auto access = object.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
	winrt::com_ptr<T> result;
	winrt::check_hresult(access->GetInterface(winrt::guid_of<T>(), result.put_void()));
	return result;
}

static bool property_present(const wchar_t *type, const wchar_t *prop)
{
	try {
		return wf::Metadata::ApiInformation::IsPropertyPresent(type, prop);
	} catch (...) {
		return false;
	}
}

/* Region of the captured window texture that is the client area. */
static bool get_client_box(HWND window, uint32_t width, uint32_t height, D3D11_BOX *box)
{
	RECT client{}, frame{};
	POINT upper_left{};

	if (IsIconic(window) || !GetClientRect(window, &client) || client.right <= 0 || client.bottom <= 0)
		return false;
	if (DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)) != S_OK)
		return false;
	if (!ClientToScreen(window, &upper_left))
		return false;

	const uint32_t left = upper_left.x > frame.left ? (uint32_t)(upper_left.x - frame.left) : 0;
	const uint32_t top = upper_left.y > frame.top ? (uint32_t)(upper_left.y - frame.top) : 0;
	if (left >= width || top >= height)
		return false;

	box->left = left;
	box->top = top;
	box->right = left + std::min(width - left, (uint32_t)client.right);
	box->bottom = top + std::min(height - top, (uint32_t)client.bottom);
	box->front = 0;
	box->back = 1;
	return true;
}

struct monitor_search {
	const char *device;
	HMONITOR found;
};

static BOOL CALLBACK find_monitor_cb(HMONITOR monitor, HDC, LPRECT, LPARAM param)
{
	auto *search = reinterpret_cast<monitor_search *>(param);
	MONITORINFOEXW mi = {};
	mi.cbSize = sizeof(mi);
	if (GetMonitorInfoW(monitor, &mi)) {
		char device[64];
		os_wcs_to_utf8(mi.szDevice, 0, device, sizeof(device));
		if (strcmp(device, search->device) == 0) {
			search->found = monitor;
			return FALSE;
		}
	}
	return TRUE;
}

static HMONITOR find_monitor(const std::string &device)
{
	if (device.empty())
		return MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
	monitor_search search{device.c_str(), nullptr};
	EnumDisplayMonitors(nullptr, nullptr, find_monitor_cb, reinterpret_cast<LPARAM>(&search));
	return search.found;
}

/* refresh period of the display a window or monitor is on, 0 if unknown */
static uint64_t refresh_period_ns(HWND window, HMONITOR monitor)
{
	if (window)
		monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
	MONITORINFOEXW mi = {};
	mi.cbSize = sizeof(mi);
	DEVMODEW dm = {};
	dm.dmSize = sizeof(dm);
	if (!monitor || !GetMonitorInfoW(monitor, &mi) ||
	    !EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) || dm.dmDisplayFrequency <= 1)
		return 0;
	return 1000000000ULL / dm.dmDisplayFrequency;
}

struct graphics_lock {
	graphics_lock() { obs_enter_graphics(); }
	~graphics_lock() { obs_leave_graphics(); }
	graphics_lock(const graphics_lock &) = delete;
	graphics_lock &operator=(const graphics_lock &) = delete;
};

/* ------------------------------------------------------------------------- */
/* Game audio                                                                */

static bool audio_capture_available()
{
	return obs_source_get_display_name(AUDIO_SOURCE_TYPE) != nullptr;
}

static void reroute_audio(obs_source_t *child, obs_source_t *target)
{
	proc_handler_t *ph = obs_source_get_proc_handler(child);
	calldata_t cd = {};
	calldata_set_ptr(&cd, "target", target);
	proc_handler_call(ph, "reroute_audio", &cd);
	calldata_free(&cd);
}

/* audio_mutex held */
static void destroy_audio_child(smooth_capture *sc)
{
	if (!sc->audio_child)
		return;
	reroute_audio(sc->audio_child, nullptr);
	obs_source_remove_active_child(sc->source, sc->audio_child);
	obs_source_release(sc->audio_child);
	sc->audio_child = nullptr;
	sc->audio_target_key.clear();
	sc->audio_child_window.clear();
	sc->audio_window = nullptr;
}

static void on_source_audio(void *param, obs_source_t *, const struct audio_data *, bool)
{
	static_cast<smooth_capture *>(param)->audio_packets.fetch_add(1, std::memory_order_relaxed);
}

/* Called from update. Same approach as OBS's Window/Game Capture "Capture Audio". */
static void setup_audio(smooth_capture *sc, bool enabled, const char *window, enum window_priority priority)
{
	std::lock_guard<std::mutex> lock(sc->audio_mutex);

	if (!enabled) {
		destroy_audio_child(sc);
		obs_source_set_audio_active(sc->source, false);
		return;
	}

	const std::string key = std::string(window ? window : "") + "|" + std::to_string((int)priority);
	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, "window", window ? window : "");
	obs_data_set_int(settings, "priority", priority);

	if (!sc->audio_child) {
		const std::string name = std::string(obs_source_get_name(sc->source)) + " (game audio)";
		sc->audio_child = obs_source_create_private(AUDIO_SOURCE_TYPE, name.c_str(), settings);
		if (sc->audio_child) {
			obs_source_add_active_child(sc->source, sc->audio_child);
			reroute_audio(sc->audio_child, sc->source);
			sc->audio_target_key = key;
			sc->audio_child_window = window ? window : "";
		}
	} else if (key != sc->audio_target_key) {
		obs_source_update(sc->audio_child, settings);
		sc->audio_target_key = key;
		sc->audio_child_window = window ? window : "";
		sc->audio_window = nullptr;
	}

	obs_data_release(settings);
	obs_source_set_audio_active(sc->source, sc->audio_child != nullptr);
}

static void encode_window_part(struct dstr *str)
{
	dstr_replace(str, "#", "#22");
	dstr_replace(str, ":", "#3A");
}

/* Make audio follow the exact window being captured (graphics thread). */
static void point_audio_at_window(smooth_capture *sc, HWND window)
{
	std::lock_guard<std::mutex> lock(sc->audio_mutex);
	if (!sc->audio_child || !window || sc->audio_window == window)
		return;

	struct dstr title = {}, wclass = {}, exe = {}, encoded = {};
	ms_get_window_title(&title, window);
	ms_get_window_class(&wclass, window);
	ms_get_window_exe(&exe, window);
	encode_window_part(&title);
	encode_window_part(&wclass);
	encode_window_part(&exe);
	dstr_printf(&encoded, "%s:%s:%s", title.array ? title.array : "", wclass.array ? wclass.array : "",
		    exe.array ? exe.array : "");

	/* Updating the child restarts its capture, and libobs smooths over short
	 * gaps by shifting the audio that follows, so only do it when the child
	 * would otherwise be looking for a different window. */
	if (sc->audio_child_window != encoded.array) {
		obs_data_t *settings = obs_data_create();
		obs_data_set_string(settings, "window", encoded.array);
		obs_data_set_int(settings, "priority", WINDOW_PRIORITY_CLASS);
		obs_source_update(sc->audio_child, settings);
		obs_data_release(settings);
		sc->audio_child_window = encoded.array;
	}
	sc->audio_window = window;

	dstr_free(&encoded);
	dstr_free(&exe);
	dstr_free(&wclass);
	dstr_free(&title);
}

/* How much later than real time the blended video is: the buffer delay plus
 * the centre of the blend window. */
static double auto_audio_offset_ms(double delay_ms, double shutter)
{
	const double interval_ms = (double)obs_get_frame_interval_ns() / 1e6;
	return delay_ms + interval_ms * std::clamp(shutter, 0.05, 1.0) / 2.0;
}

static void set_sync_offset(smooth_capture *sc, int64_t offset)
{
	obs_source_set_sync_offset(sc->source, offset);
	sc->applied_offset = offset;
	sc->sync_applied = true;
	blog(LOG_INFO, LOG_PREFIX "'%s': audio sync offset set to %lld ms", obs_source_get_name(sc->source),
	     (long long)(offset / 1000000));
}

/* Keeps this source's Sync Offset (Advanced Audio Properties) matched to the
 * video delay while the option is on. Called from update (so the very first
 * audio packet already gets it) and from every tick.
 *
 * libobs only re-places a source's audio for a new Sync Offset when the old
 * offset was non-zero: going from 0 to X while audio is flowing is ignored
 * until the next gap in the audio. So from 0 it steps through 1 ns first and
 * sets the real value once a packet has gone through at 1 ns. */
static void apply_audio_sync(smooth_capture *sc)
{
	std::lock_guard<std::mutex> lock(sc->sync_mutex);
	const bool want = sc->capture_audio && sc->audio_sync;

	if (want) {
		const double auto_ms = auto_audio_offset_ms((double)sc->delay_ns.load() / 1e6, sc->shutter.load());
		const int64_t target = (int64_t)std::llround(auto_ms + (double)sc->audio_extra_ns.load() / 1e6) *
				       1000000LL;

		if (sc->sync_priming) {
			if (sc->audio_packets.load() == sc->prime_packets)
				return;
			sc->sync_priming = false;
			set_sync_offset(sc, target);
			return;
		}
		if (sc->sync_applied && target == sc->applied_offset)
			return;

		if (target != 0 && obs_source_get_sync_offset(sc->source) == 0 && sc->audio_packets.load() != 0) {
			obs_source_set_sync_offset(sc->source, 1);
			sc->applied_offset = 1;
			sc->sync_applied = true;
			sc->sync_priming = true;
			sc->prime_packets = sc->audio_packets.load();
			return;
		}
		set_sync_offset(sc, target);

	} else if (sc->sync_applied) {
		/* only undo it if the user hasn't changed it since */
		if (obs_source_get_sync_offset(sc->source) == sc->applied_offset)
			obs_source_set_sync_offset(sc->source, 0);
		sc->sync_applied = false;
		sc->sync_priming = false;
	}
}

/* ------------------------------------------------------------------------- */
/* Frame store (graphics lock held)                                          */

static void reset_store(smooth_capture *sc, uint32_t cx, uint32_t cy)
{
	for (frame_slot &slot : sc->slots)
		gs_texture_destroy(slot.tex);
	sc->slots.clear();
	sc->free_slots.clear();
	sc->queue.clear();
	sc->held = -1;
	sc->frame_cx = cx;
	sc->frame_cy = cy;
	sc->last_push_ts = 0;
	sc->prev_wgc_ts = 0;
	sc->prev_after_used = 0;
	sc->run_len = 0;
	sc->last_arrival = 0;
	sc->have_lead = false;
	sc->lead_var = 0.0;
	sc->lead_n = 0;
	sc->on_grid = 1.0;
	sc->vrr_timing = false;
	sc->have_output = false;

	/* Report the size as soon as frames come in. Frames are only blended when
	 * the source is rendered, and OBS skips rendering a 0x0 source that is
	 * cropped in a scene or has a filter, so waiting for the first blend to set
	 * the size would mean it never renders. */
	if (cx && cy) {
		sc->out_cx = cx;
		sc->out_cy = cy;
	}
}

static void release_slot(smooth_capture *sc, int idx)
{
	if (idx >= 0)
		sc->free_slots.push_back(idx);
}

static int acquire_slot(smooth_capture *sc)
{
	if (!sc->free_slots.empty()) {
		const int idx = sc->free_slots.back();
		sc->free_slots.pop_back();
		return idx;
	}

	if (sc->slots.size() < MAX_SLOTS) {
		gs_texture_t *tex = gs_texture_create(sc->frame_cx, sc->frame_cy, GS_BGRA, 1, nullptr, 0);
		if (!tex)
			return -1;
		sc->slots.push_back({tex, 0});
		return (int)sc->slots.size() - 1;
	}

	/* Store is full (output not being rendered, or rendering stalled).
	 * Fold the oldest queued frame into "held" and reuse the old held slot. */
	if (sc->queue.empty())
		return -1;
	sc->st_dropped++;
	const int old_held = sc->held;
	sc->held = sc->queue.front();
	sc->queue.pop_front();
	if (old_held >= 0)
		return old_held;
	if (sc->queue.empty())
		return -1;
	const int idx = sc->queue.front();
	sc->queue.pop_front();
	return idx;
}

/* WGC sometimes hands over two or more different frames with the same
 * timestamp: display capture often does (in bursts, or for every pair of
 * frames), window capture does while anything else captures a display, and
 * now and then with uneven (VRR) pacing. Measured on a 180 Hz display, these
 * were consecutive game frames that were each on screen for a refresh, with
 * the timestamp belonging to the first and the next timestamp two refreshes
 * later. So the frames of such a run go into the refreshes the timestamps
 * skipped: after the shared timestamp first, then before it. If there are
 * fewer empty refreshes than frames, the newest extra ones are dropped: in
 * the cases measured, that frame came again a refresh later with its own
 * timestamp.
 *
 * next is the timestamp after the run, or 0 while it isn't known yet (then
 * room after the run is assumed; called again once it is known). Runs before
 * the next frame is pushed, so the run is at the back of the queue. Returns
 * how many refreshes after its timestamp the run took. */
static size_t place_run(smooth_capture *sc, uint64_t next)
{
	const uint64_t t0 = sc->last_push_ts;
	size_t first = sc->queue.size();
	while (first > 0 && sc->slots[sc->queue[first - 1]].wgc_ts == t0)
		first--;
	const size_t queued = sc->queue.size() - first;
	const bool held_in_run = first == 0 && sc->held >= 0 && sc->slots[sc->held].wgc_ts == t0;
	const size_t run = queued + (held_in_run ? 1 : 0); /* run index 0 may be the held frame */
	if (run < 2 || !queued)
		return 0;

	const uint64_t refresh = sc->refresh_ns.load();
	const double period = refresh ? (double)refresh : 1e9 / 60.0;
	auto empty_refreshes = [period](uint64_t gap) {
		return (size_t)std::max(0.0, std::round((double)gap / period) - 1.0);
	};
	const size_t n_after = next > t0 ? empty_refreshes(next - t0) : run - 1;
	/* refreshes before it, minus those the run before already filled */
	size_t n_before = sc->prev_wgc_ts && t0 > sc->prev_wgc_ts ? empty_refreshes(t0 - sc->prev_wgc_ts) : 0;
	n_before -= std::min(n_before, sc->prev_after_used);
	const size_t m_after = std::min(run - 1, n_after);
	const size_t m_before = std::min(run - 1 - m_after, n_before);
	const size_t unshown = run - 1 - m_after - m_before;
	const double step_after = next > t0 ? (double)(next - t0) / (double)(n_after + 1) : period;
	const double step_before =
		m_before ? (double)(t0 - sc->prev_wgc_ts) / (double)(n_before + sc->prev_after_used + 1) : 0.0;

	/* new times, oldest first; whatever moves stays after the frame before it */
	uint64_t floor = first > 0 ? sc->slots[sc->queue[first - 1]].ts : (sc->held >= 0 ? sc->slots[sc->held].ts : 0);
	std::vector<int> keep;
	for (size_t m = held_in_run ? 1 : 0; m < run; m++) {
		const int idx = sc->queue[first + m - (held_in_run ? 1 : 0)];
		if (m >= run - unshown) {
			release_slot(sc, idx);
			sc->st_unshown++;
			continue;
		}
		const double pos = (double)m - (double)m_before;
		const double t = (double)t0 + pos * (pos < 0.0 ? step_before : step_after);
		const uint64_t ts = std::max<uint64_t>((uint64_t)std::llround(std::max(t, 0.0)), floor + 1);
		sc->slots[idx].ts = ts;
		floor = ts;
		keep.push_back(idx);
	}
	sc->queue.erase(sc->queue.begin() + (std::ptrdiff_t)first, sc->queue.end());
	sc->queue.insert(sc->queue.end(), keep.begin(), keep.end());
	return m_after;
}

/* VRR timing: in a run of frames that share a timestamp, only the newest one
 * arrives on time; the earlier ones are handed over late, shortly before it.
 * So the earlier ones are spread evenly between the frame before the run and
 * the newest. A frame already folded into "held" stays where it is. */
static void spread_run_arrival(smooth_capture *sc)
{
	const uint64_t t0 = sc->last_push_ts;
	size_t first = sc->queue.size();
	while (first > 0 && sc->slots[sc->queue[first - 1]].wgc_ts == t0)
		first--;
	const size_t n = sc->queue.size() - first;
	if (n < 2)
		return;

	const uint64_t newest = sc->slots[sc->queue.back()].ts;
	const int before = first > 0 ? sc->queue[first - 1] : sc->held;
	const uint64_t refresh = sc->refresh_ns.load();
	const double step_guess = refresh ? (double)refresh : 1e9 / 60.0;
	const double from = before >= 0 ? (double)sc->slots[before].ts : (double)newest - (double)n * step_guess;
	const double step = ((double)newest - from) / (double)n;
	uint64_t floor = before >= 0 ? sc->slots[before].ts : 0;
	for (size_t m = 0; m + 1 < n; m++) {
		const uint64_t t = std::max<uint64_t>((uint64_t)std::llround(std::max(0.0, from + step * (double)(m + 1))),
						      floor + 1);
		sc->slots[sc->queue[first + m]].ts = t;
		floor = t;
	}
}

/* Fixed refresh: the timestamps are exact, every step between them is a whole
 * number of refreshes, and frames arrive a steady time before their timestamp
 * (0.2-0.6 ms RMS measured). With VRR (G-Sync/FreeSync) and the game below the
 * refresh rate, the timestamps are off by a few ms (1.7-3.8 ms RMS measured),
 * so steps land anywhere and the time between arrival and timestamp wanders
 * (about 2 ms RMS), while arrival times follow the game's presents to within
 * about 0.6 ms. Either sign means VRR. The steps alone miss a game running at
 * an exact fraction of the refresh rate (90 fps at 180 Hz). */
static void update_timing_mode(smooth_capture *sc, uint64_t step)
{
	const uint64_t refresh = sc->refresh_ns.load();
	if (!refresh) {
		sc->vrr_timing = false;
		return;
	}
	const double q = (double)step / (double)refresh;
	if (q <= 8.0) { /* a pause says nothing */
		const double whole = std::round(q);
		const bool on = whole >= 1.0 && fabs(q - whole) < 0.05;
		sc->on_grid += 0.05 * ((on ? 1.0 : 0.0) - sc->on_grid);
	}
	const double lead_spread = sc->lead_n >= 30 ? sqrt(sc->lead_var) : 0.0;
	if (sc->on_grid < 0.5 || lead_spread > 1.0e6)
		sc->vrr_timing = true;
	else if (sc->on_grid > 0.8 && lead_spread < 0.7e6)
		sc->vrr_timing = false;
}

static void push_frame(smooth_capture *sc, ID3D11DeviceContext *ctx, ID3D11Texture2D *src, const D3D11_BOX &box,
		       uint64_t ts, uint64_t arrival)
{
	const uint32_t cx = box.right - box.left;
	const uint32_t cy = box.bottom - box.top;
	if (!cx || !cy)
		return;

	if (cx != sc->frame_cx || cy != sc->frame_cy)
		reset_store(sc, cx, cy);

	const bool shared = ts == sc->last_push_ts && ts != 0;
	if (!shared && ts < sc->last_push_ts)
		return;
	if (!shared && sc->last_push_ts) {
		/* the frame before is final now */
		if (sc->run_len == 1) {
			/* running average (plain average over the first 50), with single
			 * odd frames capped at 3 ms so one can't flip the timing mode */
			const double lead = (double)(int64_t)(sc->last_push_ts - sc->last_arrival);
			sc->lead_n++;
			if (sc->have_lead) {
				const double a = std::max(0.02, 1.0 / (double)sc->lead_n);
				const double d = std::clamp(lead - sc->arrival_lead, -3.0e6, 3.0e6);
				sc->arrival_lead += a * d;
				sc->lead_var += a * (d * d - sc->lead_var);
			} else {
				sc->arrival_lead = lead;
			}
			sc->have_lead = true;
		}
		update_timing_mode(sc, ts - sc->last_push_ts);
		/* the next timestamp is known now */
		sc->prev_after_used = sc->vrr_timing ? 0 : place_run(sc, ts);
	}

	const int idx = acquire_slot(sc);
	if (idx < 0) {
		sc->st_dropped++;
		return;
	}

	auto *dst = static_cast<ID3D11Texture2D *>(gs_texture_get_obj(sc->slots[idx].tex));
	sc->gt_copy.begin(static_cast<ID3D11Device *>(gs_get_device_obj()), ctx);
	ctx->CopySubresourceRegion(dst, 0, 0, 0, 0, src, 0, &box);
	sc->gt_copy.end(ctx);

	/* With VRR: the arrival time, moved onto the timestamps' timeline (which is
	 * what the buffer delay and audio sync are measured against), and kept
	 * within a refresh or two of the timestamp in case of a stall. */
	uint64_t t = ts;
	if (sc->vrr_timing && sc->have_lead) {
		const uint64_t refresh = sc->refresh_ns.load();
		const double period = refresh ? (double)refresh : 1e9 / 60.0;
		const double est = std::clamp((double)arrival + sc->arrival_lead, (double)ts - 2.0 * period,
					      (double)ts + period);
		t = (uint64_t)std::llround(std::max(0.0, est));
		sc->st_arrival_timed++;
	}
	const int back = !sc->queue.empty() ? sc->queue.back() : sc->held;
	if (back >= 0 && t <= sc->slots[back].ts)
		t = sc->slots[back].ts + 1;
	sc->slots[idx].ts = t;
	sc->slots[idx].wgc_ts = ts;
	sc->queue.push_back(idx);
	sc->st_frames++;

	if (shared) {
		sc->st_shared++;
		sc->run_len++;
		if (sc->vrr_timing)
			spread_run_arrival(sc);
		else
			place_run(sc, 0);
	} else {
		sc->prev_wgc_ts = sc->last_push_ts;
		sc->last_push_ts = ts;
		sc->run_len = 1;
	}
	sc->last_arrival = arrival;
	if (sc->slots[idx].ts < sc->last_win_end)
		sc->st_late++;
}

/* ------------------------------------------------------------------------- */
/* FrameArrived                                                              */

void wgc_session::on_frame_arrived(wgc::Direct3D11CaptureFramePool const &sender)
{
	std::lock_guard<std::mutex> lock(cb_mutex);
	if (stopping)
		return;

	try {
		/* drain everything that is ready so a stall never leaves stale frames behind */
		for (;;) {
			wgc::Direct3D11CaptureFrame frame = sender.TryGetNextFrame();
			if (!frame)
				break;

			/* SystemRelativeTime is on the QPC clock (100 ns units) and is the time the
			 * frame is scheduled to be shown, so it is usually a vblank or two AHEAD
			 * of now. Only distrust it if it is wildly off. */
			const uint64_t now = os_gettime_ns();
			uint64_t ts = (uint64_t)frame.SystemRelativeTime().count() * 100ULL;
			const int64_t arrival_offset = (int64_t)(now - ts);
			if (ts == 0 || arrival_offset > 1000000000LL || arrival_offset < -1000000000LL) {
				ts = now;
				owner->ts_fallback = true;
			} else {
				owner->st_offset_ns += arrival_offset;
				owner->st_offset_count++;
			}

			const winrt::Windows::Graphics::SizeInt32 content = frame.ContentSize();
			winrt::com_ptr<ID3D11Texture2D> surface = dxgi_from<ID3D11Texture2D>(frame.Surface());
			D3D11_TEXTURE2D_DESC desc;
			surface->GetDesc(&desc);

			D3D11_BOX box{0, 0, 0, desc.Width, desc.Height, 1};
			if (content.Width > 0 && content.Height > 0) {
				box.right = std::min(desc.Width, (UINT)content.Width);
				box.bottom = std::min(desc.Height, (UINT)content.Height);
			}
			if (window && client_area) {
				D3D11_BOX client_box;
				if (get_client_box(window, box.right, box.bottom, &client_box))
					box = client_box;
			}

			{
				graphics_lock gl;
				if (!stopping)
					push_frame(owner, context.get(), surface.get(), box, ts, now);
			}

			frame.Close();

			if (content.Width != pool_size.Width || content.Height != pool_size.Height) {
				if (content.Width > 0 && content.Height > 0) {
					pool.Recreate(device, wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
						      POOL_BUFFERS, content);
					pool_size = content;
				}
			}
		}
	} catch (const winrt::hresult_error &err) {
		blog(LOG_WARNING, LOG_PREFIX "frame callback failed (0x%08X): %s", (uint32_t)err.code().value,
		     winrt::to_string(err.message()).c_str());
		active = false;
	} catch (...) {
		blog(LOG_WARNING, LOG_PREFIX "frame callback failed");
		active = false;
	}
}

/* Non-blocking: may be called with the graphics lock held. */
static void stop_session(wgc_session *s)
{
	s->stopping = true;
	s->active = false;
	s->frame_arrived.revoke();
	s->closed.revoke();
	try {
		if (s->pool)
			s->pool.Close();
	} catch (...) {
	}
	try {
		if (s->session)
			s->session.Close();
	} catch (...) {
	}
}

static void request_borderless_access()
{
	static std::once_flag once;
	std::call_once(once, [] {
		if (!property_present(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired"))
			return;
		try {
			auto op = wgc::GraphicsCaptureAccess::RequestAccessAsync(
				wgc::GraphicsCaptureAccessKind::Borderless);
			op.wait_for(std::chrono::seconds(2));
		} catch (...) {
		}
	});
}

static std::shared_ptr<wgc_session> start_session(smooth_capture *sc, HWND window, HMONITOR monitor, bool cursor,
						  bool client_area)
{
	request_borderless_access();

	auto s = std::make_shared<wgc_session>();
	s->owner = sc;
	s->window = window;
	s->monitor = window ? nullptr : monitor;
	s->client_area = window && client_area;
	sc->refresh_ns = refresh_period_ns(window, monitor);

	try {
		auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
		wgc::GraphicsCaptureItem item{nullptr};
		const winrt::guid iid = winrt::guid_of<wgc::IGraphicsCaptureItem>();
		HRESULT hr = window ? interop->CreateForWindow(window, iid, winrt::put_abi(item))
				    : interop->CreateForMonitor(monitor, iid, winrt::put_abi(item));
		winrt::check_hresult(hr);

		{
			graphics_lock gl;
			auto *d3d = static_cast<ID3D11Device *>(gs_get_device_obj());
			winrt::com_ptr<IDXGIDevice> dxgi;
			winrt::check_hresult(d3d->QueryInterface(IID_PPV_ARGS(dxgi.put())));
			winrt::com_ptr<::IInspectable> inspectable;
			winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), inspectable.put()));
			s->device = inspectable.as<wd3d::IDirect3DDevice>();
			d3d->GetImmediateContext(s->context.put());
		}

		s->item = item;
		s->pool_size = item.Size();
		s->pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
			s->device, wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, POOL_BUFFERS, s->pool_size);
		s->session = s->pool.CreateCaptureSession(item);

		try {
			s->session.IsBorderRequired(false);
		} catch (...) {
		}
		try {
			s->session.IsCursorCaptureEnabled(cursor);
		} catch (...) {
		}
		/* Ask for every frame; on some Windows builds WGC throttles otherwise. */
		if (property_present(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval")) {
			try {
				s->session.MinUpdateInterval(std::chrono::milliseconds(1));
			} catch (...) {
			}
		}

		std::weak_ptr<wgc_session> weak = s;
		s->frame_arrived = s->pool.FrameArrived(
			winrt::auto_revoke,
			[weak](wgc::Direct3D11CaptureFramePool const &sender, wf::IInspectable const &) {
				if (auto self = weak.lock())
					self->on_frame_arrived(sender);
			});
		s->closed = item.Closed(winrt::auto_revoke, [weak](wgc::GraphicsCaptureItem const &,
								   wf::IInspectable const &) {
			if (auto self = weak.lock())
				self->active = false;
		});

		s->active = true;
		s->session.StartCapture();
		return s;

	} catch (const winrt::hresult_error &err) {
		blog(LOG_WARNING, LOG_PREFIX "'%s': could not start capture (0x%08X): %s",
		     obs_source_get_name(sc->source), (uint32_t)err.code().value,
		     winrt::to_string(err.message()).c_str());
	} catch (...) {
		blog(LOG_WARNING, LOG_PREFIX "'%s': could not start capture", obs_source_get_name(sc->source));
	}

	stop_session(s.get());
	return nullptr;
}

/* Must NOT be called with the graphics lock held: waits for in-flight callbacks. */
static void stop_capture(smooth_capture *sc)
{
	if (sc->sess) {
		stop_session(sc->sess.get());
		{
			std::lock_guard<std::mutex> wait_for_callback(sc->sess->cb_mutex);
		}
		sc->sess.reset();

		graphics_lock gl;
		reset_store(sc, 0, 0);
		sc->out_cx = 0;
		sc->out_cy = 0;
	}
	sc->zombie.reset();
}

static void try_start(smooth_capture *sc)
{
	int mode;
	std::string wclass, title, exe, monitor_id;
	enum window_priority priority;
	bool cursor, client_area;
	{
		std::lock_guard<std::mutex> lock(sc->settings_mutex);
		mode = sc->mode;
		wclass = sc->wclass;
		title = sc->title;
		exe = sc->exe;
		priority = sc->priority;
		monitor_id = sc->monitor_id;
		cursor = sc->cursor;
		client_area = sc->client_area;
	}

	HWND window = nullptr;
	HMONITOR monitor = nullptr;
	if (mode == MODE_WINDOW) {
		if (wclass.empty() && title.empty() && exe.empty())
			return;
		window = ms_find_window_top_level(INCLUDE_MINIMIZED, priority, wclass.c_str(), title.c_str(),
						  exe.c_str());
		if (!window)
			return;
		point_audio_at_window(sc, window);
	} else {
		monitor = find_monitor(monitor_id);
		if (!monitor)
			return;
	}

	sc->sess = start_session(sc, window, monitor, cursor, client_area);
	if (sc->sess) {
		blog(LOG_INFO, LOG_PREFIX "'%s': capturing %s '%s'", obs_source_get_name(sc->source),
		     mode == MODE_WINDOW ? "window" : "display",
		     mode == MODE_WINDOW ? (exe.empty() ? title.c_str() : exe.c_str()) : monitor_id.c_str());
		sc->stats_timer = 0.0f;
	}
}

/* ------------------------------------------------------------------------- */
/* Blending (graphics lock held)                                             */

static void render_accum(smooth_capture *sc, const std::vector<contribution> &list)
{
	double total = 0.0;
	for (const contribution &c : list)
		total += c.weight;
	if (total <= 0.0 || !sc->effect)
		return;

	const bool linear = sc->linear;
	const uint32_t cx = sc->frame_cx;
	const uint32_t cy = sc->frame_cy;

	auto *dev = static_cast<ID3D11Device *>(gs_get_device_obj());
	winrt::com_ptr<ID3D11DeviceContext> ctx;
	dev->GetImmediateContext(ctx.put());
	sc->gt_blend.poll(ctx.get());
	sc->gt_copy.poll(ctx.get());

	gs_texrender_reset(sc->accum);
	if (!gs_texrender_begin(sc->accum, cx, cy))
		return;
	sc->gt_blend.begin(dev, ctx.get());

	struct vec4 clear_color;
	vec4_zero(&clear_color);
	gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);
	gs_ortho(0.0f, (float)cx, 0.0f, (float)cy, -100.0f, 100.0f);

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(false); /* float target: store values as computed */
	gs_blend_state_push();
	gs_enable_blending(true);
	gs_blend_function_separate(GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_ONE);

	for (size_t base = 0; base < list.size(); base += TEX_PER_PASS) {
		const size_t count = std::min<size_t>(TEX_PER_PASS, list.size() - base);
		float w[TEX_PER_PASS] = {};

		for (size_t i = 0; i < TEX_PER_PASS; i++) {
			/* unused inputs repeat the last frame with weight 0 so nothing is unbound */
			const contribution &c = list[base + std::min(i, count - 1)];
			gs_texture_t *tex = sc->slots[c.slot].tex;
			if (linear)
				gs_effect_set_texture_srgb(sc->p_tex[i], tex);
			else
				gs_effect_set_texture(sc->p_tex[i], tex);
			if (i < count)
				w[i] = (float)(c.weight / total);
		}

		struct vec4 lo, hi;
		vec4_set(&lo, w[0], w[1], w[2], w[3]);
		vec4_set(&hi, w[4], w[5], w[6], w[7]);
		gs_effect_set_vec4(sc->p_weights_lo, &lo);
		gs_effect_set_vec4(sc->p_weights_hi, &hi);
		gs_effect_set_int(sc->p_num_frames, (int)count);

		while (gs_effect_loop(sc->effect, "Draw"))
			gs_draw_sprite(sc->slots[list[base].slot].tex, 0, cx, cy);
	}

	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);
	sc->gt_blend.end(ctx.get());
	gs_texrender_end(sc->accum);

	sc->have_output = true;
	sc->accum_linear = linear;
	sc->out_cx = cx;
	sc->out_cy = cy;
	sc->st_outputs++;
	sc->st_blended += list.size();
}

static void process_frames(smooth_capture *sc, uint64_t frame_time)
{
	if (sc->flush_store.exchange(false)) {
		reset_store(sc, 0, 0);
		return;
	}

	const uint64_t interval = obs_get_frame_interval_ns();
	const uint64_t delay = sc->delay_ns;
	const float shutter = std::clamp(sc->shutter.load(), 0.05f, 1.0f);
	if (!interval || frame_time <= delay + interval)
		return;

	const uint64_t win_end = frame_time - delay;
	const uint64_t win_len = std::max<uint64_t>(1, (uint64_t)((double)interval * shutter));
	const uint64_t win_start = win_end - win_len;
	sc->last_win_end = win_end;

	/* the newest frame that started before the window is what was on screen at its start */
	while (!sc->queue.empty() && sc->slots[sc->queue.front()].ts <= win_start) {
		const int next = sc->queue.front();
		if (sc->held >= 0) {
			/* time between game frames, for the log */
			const uint64_t gap = sc->slots[next].ts - sc->slots[sc->held].ts;
			if (gap < 1000000000ULL) {
				if (gap < sc->st_min_gap)
					sc->st_min_gap = gap;
				if (gap > sc->st_max_gap)
					sc->st_max_gap = gap;
			}
		}
		release_slot(sc, sc->held);
		sc->held = next;
		sc->queue.pop_front();
	}

	/* Walk the window. Between two consecutive frames the picture is taken to
	 * move linearly from one to the next, and that is averaged over the window:
	 * for each stretch inside it, the later frame weighs in by how far along the
	 * stretch is. Holding each frame until the next instead (weight = time on
	 * screen) leaves uneven motion whenever the frame times don't divide the
	 * output interval evenly, which is the usual case for a game that isn't
	 * capped (measured with the bar moving 12 px per output frame at 80-120 fps
	 * with VRR: 1.3 px RMS held, 0.8 px interpolated with the same timing).
	 * Frames further apart than 3 output frames (a pause, or content below
	 * 20 fps) are held, not cross-faded. So is the last one while the frame
	 * after the window hasn't arrived yet (counted for the log: a larger buffer
	 * delay avoids it). */
	std::vector<contribution> &list = sc->contribs;
	list.clear();
	auto add = [&list](int slot, double w) {
		if (w <= 0.0)
			return;
		if (!list.empty() && list.back().slot == slot)
			list.back().weight += w;
		else
			list.push_back({slot, w});
	};
	const double a = (double)win_start, b = (double)win_end;
	const double max_lerp = 3.0 * (double)interval;
	int cur = sc->held;
	size_t q = 0;
	if (cur < 0 && !sc->queue.empty())
		cur = sc->queue[q++];
	while (cur >= 0) {
		const double t0 = (double)sc->slots[cur].ts;
		if (t0 >= b)
			break;
		const int next = q < sc->queue.size() ? sc->queue[q] : -1;
		const double t1 = next >= 0 ? (double)sc->slots[next].ts : b;
		const double s = std::max(a, t0), e = std::min(b, t1);
		if (e > s) {
			if (next >= 0 && t1 > t0 && t1 - t0 <= max_lerp) {
				const double later = (e - s) * ((s - t0) + (e - t0)) / (2.0 * (t1 - t0));
				add(cur, (e - s) - later);
				add(next, later);
			} else {
				add(cur, e - s);
				if (next < 0 && b - t0 <= max_lerp)
					sc->st_waited++;
			}
		}
		if (next < 0 || t1 >= b)
			break;
		cur = next;
		q++;
	}

	if (!list.empty())
		render_accum(sc, list); /* otherwise keep showing the previous output */
}

/* ------------------------------------------------------------------------- */
/* Device loss (graphics lock held)                                          */

static void on_device_loss_release(void *data)
{
	auto *sc = static_cast<smooth_capture *>(data);
	sc->gt_blend.release();
	sc->gt_copy.release();
	if (sc->sess) {
		stop_session(sc->sess.get());
		sc->zombie = std::move(sc->sess);
	}
	sc->flush_store = true;
}

static void on_device_loss_rebuild(void *, void *data)
{
	auto *sc = static_cast<smooth_capture *>(data);
	sc->retry_timer = RETRY_SECONDS;
}

/* ------------------------------------------------------------------------- */
/* obs_source_info callbacks                                                 */

static const char *sc_get_name(void *)
{
	return tr("SmoothGameCapture");
}

static void sc_update(void *data, obs_data_t *settings)
{
	auto *sc = static_cast<smooth_capture *>(data);

	const int mode = (int)obs_data_get_int(settings, S_MODE);
	const char *window = obs_data_get_string(settings, S_WINDOW);
	const char *monitor = obs_data_get_string(settings, S_MONITOR);
	const auto priority = (enum window_priority)obs_data_get_int(settings, S_PRIORITY);
	const bool client_area = obs_data_get_bool(settings, S_CLIENT_AREA);
	const bool cursor = obs_data_get_bool(settings, S_CURSOR);

	char *wclass = nullptr, *title = nullptr, *exe = nullptr;
	ms_build_window_strings(window, &wclass, &title, &exe);

	struct dstr key = {};
	dstr_printf(&key, "%d|%s|%d|%s|%d|%d", mode, window ? window : "", (int)priority, monitor ? monitor : "",
		    (int)client_area, (int)cursor);

	{
		std::lock_guard<std::mutex> lock(sc->settings_mutex);
		sc->mode = mode;
		sc->wclass = wclass ? wclass : "";
		sc->title = title ? title : "";
		sc->exe = exe ? exe : "";
		sc->priority = priority;
		sc->monitor_id = monitor ? monitor : "";
		sc->client_area = client_area;
		sc->cursor = cursor;
		if (sc->target_key != key.array) {
			sc->target_key = key.array;
			sc->target_changed = true;
		}
	}

	dstr_free(&key);
	bfree(wclass);
	bfree(title);
	bfree(exe);

	sc->shutter = (float)obs_data_get_int(settings, S_SHUTTER) / 100.0f;
	sc->delay_ns = (uint64_t)std::max<long long>(0, obs_data_get_int(settings, S_DELAY)) * 1000000ULL;
	sc->linear = obs_data_get_bool(settings, S_LINEAR);

	const bool capture_audio = mode == MODE_WINDOW && obs_data_get_bool(settings, S_CAPTURE_AUDIO) &&
				   audio_capture_available();
	sc->capture_audio = capture_audio;
	sc->audio_sync = obs_data_get_bool(settings, S_AUDIO_SYNC);
	sc->audio_extra_ns = obs_data_get_int(settings, S_AUDIO_OFFSET) * 1000000LL;
	apply_audio_sync(sc); /* before the child exists, so its first packet is already offset */
	setup_audio(sc, capture_audio, window, priority);
}

static void *sc_create(obs_data_t *settings, obs_source_t *source)
{
	auto *sc = new smooth_capture();
	sc->source = source;

	{
		graphics_lock gl;
		if (gs_get_device_type() != GS_DEVICE_DIRECT3D_11) {
			blog(LOG_WARNING, LOG_PREFIX "needs the Direct3D 11 renderer");
		} else {
			char *path = obs_module_file("blend.effect");
			char *errors = nullptr;
			sc->effect = gs_effect_create_from_file(path, &errors);
			if (!sc->effect)
				blog(LOG_ERROR, LOG_PREFIX "failed to load %s: %s", path ? path : "blend.effect",
				     errors ? errors : "(file not found)");
			bfree(errors);
			bfree(path);

			sc->accum = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);

			struct gs_device_loss callbacks = {};
			callbacks.device_loss_release = on_device_loss_release;
			callbacks.device_loss_rebuild = on_device_loss_rebuild;
			callbacks.data = sc;
			gs_register_loss_callbacks(&callbacks);
		}
	}

	if (sc->effect) {
		static const char *names[TEX_PER_PASS] = {"tex0", "tex1", "tex2", "tex3",
							  "tex4", "tex5", "tex6", "tex7"};
		for (int i = 0; i < TEX_PER_PASS; i++)
			sc->p_tex[i] = gs_effect_get_param_by_name(sc->effect, names[i]);
		sc->p_weights_lo = gs_effect_get_param_by_name(sc->effect, "weights_lo");
		sc->p_weights_hi = gs_effect_get_param_by_name(sc->effect, "weights_hi");
		sc->p_num_frames = gs_effect_get_param_by_name(sc->effect, "num_frames");
	}

	obs_source_add_audio_capture_callback(source, on_source_audio, sc);
	sc_update(sc, settings);
	return sc;
}

static void sc_destroy(void *data)
{
	auto *sc = static_cast<smooth_capture *>(data);

	obs_source_remove_audio_capture_callback(sc->source, on_source_audio, sc);
	{
		std::lock_guard<std::mutex> lock(sc->audio_mutex);
		destroy_audio_child(sc);
	}
	stop_capture(sc);

	{
		graphics_lock gl;
		if (sc->accum)
			gs_unregister_loss_callbacks(sc);
		sc->gt_blend.release();
		sc->gt_copy.release();
		reset_store(sc, 0, 0);
		gs_texrender_destroy(sc->accum);
		gs_effect_destroy(sc->effect);
	}

	delete sc;
}

static void log_stats(smooth_capture *sc)
{
	const uint64_t frames = sc->st_frames.exchange(0);
	const uint64_t outputs = sc->st_outputs.exchange(0);
	const uint64_t blended = sc->st_blended.exchange(0);
	const uint64_t dropped = sc->st_dropped.exchange(0);
	const uint64_t late = sc->st_late.exchange(0);
	const int64_t offset_ns = sc->st_offset_ns.exchange(0);
	const uint64_t offset_n = sc->st_offset_count.exchange(0);
	const uint64_t min_gap = sc->st_min_gap.exchange(UINT64_MAX);
	const uint64_t max_gap = sc->st_max_gap.exchange(0);
	const uint64_t shared = sc->st_shared.exchange(0);
	const uint64_t unshown = sc->st_unshown.exchange(0);
	const uint64_t arrival_timed = sc->st_arrival_timed.exchange(0);
	const uint64_t waited = sc->st_waited.exchange(0);

	/* the window may have moved to another display */
	if (sc->sess)
		sc->refresh_ns = refresh_period_ns(sc->sess->window, sc->sess->monitor);

	blog(LOG_INFO,
	     LOG_PREFIX "'%s': capture %.1f fps (frame times %.1f-%.1f ms, %llu shared a timestamp, %llu never shown, "
			"%.0f%% timed by arrival for VRR), %.2f frames blended per output frame, %llu waited for the next "
			"frame, %llu late, %llu dropped, frames arrive %+.1f ms vs. their timestamp%s",
	     obs_source_get_name(sc->source), (double)(frames - unshown) / sc->stats_timer,
	     max_gap ? (double)min_gap / 1e6 : 0.0, (double)max_gap / 1e6, (unsigned long long)shared,
	     (unsigned long long)unshown, frames ? 100.0 * (double)arrival_timed / (double)frames : 0.0,
	     outputs ? (double)blended / (double)outputs : 0.0, (unsigned long long)waited, (unsigned long long)late,
	     (unsigned long long)dropped, offset_n ? (double)offset_ns / (double)offset_n / 1e6 : 0.0,
	     sc->ts_fallback ? " (timestamps unusable, using arrival times)" : "");

	/* GPU cost, per output frame: the blend itself plus copying the frames in */
	const uint64_t blend_ns = sc->gt_blend.total_ns.exchange(0), blend_n = sc->gt_blend.count.exchange(0);
	const uint64_t copy_ns = sc->gt_copy.total_ns.exchange(0), copy_n = sc->gt_copy.count.exchange(0);
	if (blend_n) {
		const double blend_ms = (double)blend_ns / (double)blend_n / 1e6;
		const double copy_ms = (double)copy_ns / (double)blend_n / 1e6; /* all copies, per output frame */
		const double copies = (double)copy_n / (double)blend_n;
		const double total = blend_ms + copy_ms;
		const double interval_ms = (double)obs_get_frame_interval_ns() / 1e6;
		blog(LOG_INFO,
		     LOG_PREFIX "'%s': GPU time %.3f ms per output frame (%.1f%% of the frame time): blend %.3f ms, "
				"copying %.1f frames in %.3f ms",
		     obs_source_get_name(sc->source), total, interval_ms > 0.0 ? 100.0 * total / interval_ms : 0.0,
		     blend_ms, copies, copy_ms);
	}
}

static void sc_tick(void *data, float seconds)
{
	auto *sc = static_cast<smooth_capture *>(data);

	sc->zombie.reset();
	apply_audio_sync(sc);

	if (sc->target_changed.exchange(false)) {
		stop_capture(sc);
		sc->retry_timer = RETRY_SECONDS;
	}

	if (!obs_source_showing(sc->source)) {
		if (sc->sess)
			stop_capture(sc);
		sc->retry_timer = RETRY_SECONDS;
		return;
	}

	if (sc->sess) {
		const bool alive = sc->sess->active && (!sc->sess->window || IsWindow(sc->sess->window));
		if (!alive) {
			blog(LOG_INFO, LOG_PREFIX "'%s': capture target went away", obs_source_get_name(sc->source));
			stop_capture(sc);
			sc->retry_timer = 0.0f;
		}
	}

	if (!sc->sess && sc->effect) {
		sc->retry_timer += seconds;
		if (sc->retry_timer >= RETRY_SECONDS) {
			sc->retry_timer = 0.0f;
			try_start(sc);
		}
	}

	if (sc->sess) {
		sc->stats_timer += seconds;
		if (sc->stats_timer >= STATS_SECONDS) {
			log_stats(sc);
			sc->stats_timer = 0.0f;
		}
	}
}

static void sc_render(void *data, gs_effect_t *)
{
	auto *sc = static_cast<smooth_capture *>(data);
	if (!sc->accum)
		return;

	/* video_render can run several times per frame (program, preview, projectors) */
	const uint64_t frame_time = obs_get_video_frame_time();
	if (frame_time != sc->last_frame_time) {
		sc->last_frame_time = frame_time;
		process_frames(sc, frame_time);
	}

	if (!sc->have_output)
		return;
	gs_texture_t *tex = gs_texrender_get_texture(sc->accum);
	if (!tex)
		return;

	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(sc->accum_linear); /* linear values -> sRGB on write */
	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);

	gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), tex);
	while (gs_effect_loop(effect, "Draw"))
		gs_draw_sprite(tex, 0, 0, 0);

	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);
}

/* Lets libobs pass activation down to the audio child (and include it in the
 * audio tree). Without this the child only activates if audio was enabled
 * while this source was already active. */
static void sc_enum_active_sources(void *data, obs_source_enum_proc_t cb, void *param)
{
	auto *sc = static_cast<smooth_capture *>(data);
	obs_source_t *child;
	{
		std::lock_guard<std::mutex> lock(sc->audio_mutex);
		child = obs_source_get_ref(sc->audio_child);
	}
	if (child) {
		cb(sc->source, child, param);
		obs_source_release(child);
	}
}

static uint32_t sc_width(void *data)
{
	return static_cast<smooth_capture *>(data)->out_cx;
}

static uint32_t sc_height(void *data)
{
	return static_cast<smooth_capture *>(data)->out_cy;
}

static void sc_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, S_MODE, MODE_WINDOW);
	obs_data_set_default_int(settings, S_PRIORITY, WINDOW_PRIORITY_EXE);
	obs_data_set_default_bool(settings, S_CLIENT_AREA, true);
	obs_data_set_default_bool(settings, S_CURSOR, true);
	obs_data_set_default_int(settings, S_SHUTTER, 100);
	/* Interpolating needs the frame after the window, and WGC drops frames now
	 * and then: 16 ms covers a gap of two frames at 80+ fps. At 8 ms, an
	 * uncapped 75 fps game measured 1.26 px RMS uneven motion instead of 0.25. */
	obs_data_set_default_int(settings, S_DELAY, 16);
	obs_data_set_default_bool(settings, S_LINEAR, true);
	obs_data_set_default_bool(settings, S_CAPTURE_AUDIO, true);
	obs_data_set_default_bool(settings, S_AUDIO_SYNC, true);
	obs_data_set_default_int(settings, S_AUDIO_OFFSET, 0);
}

static void update_audio_sync_info(obs_properties_t *props, obs_data_t *settings)
{
	obs_property_t *info = obs_properties_get(props, S_AUDIO_SYNC_INFO);
	if (!info)
		return;

	if (!obs_data_get_bool(settings, S_AUDIO_SYNC)) {
		obs_property_set_description(info, tr("AudioSyncInfo.Off"));
		return;
	}

	const double auto_ms = auto_audio_offset_ms((double)obs_data_get_int(settings, S_DELAY),
						    (double)obs_data_get_int(settings, S_SHUTTER) / 100.0);
	const long long extra = obs_data_get_int(settings, S_AUDIO_OFFSET);
	struct dstr text = {};
	dstr_printf(&text, tr("AudioSyncInfo.On"), std::llround(auto_ms + (double)extra), std::llround(auto_ms),
		    extra);
	obs_property_set_description(info, text.array);
	dstr_free(&text);
}

/* shows/hides settings that depend on other settings and refreshes the sync readout */
static bool refresh_properties(obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	const bool window = obs_data_get_int(settings, S_MODE) == MODE_WINDOW;
	const bool audio_ok = window && audio_capture_available();
	const bool audio_on = audio_ok && obs_data_get_bool(settings, S_CAPTURE_AUDIO);
	const bool sync_on = audio_on && obs_data_get_bool(settings, S_AUDIO_SYNC);

	obs_property_set_visible(obs_properties_get(props, S_WINDOW), window);
	obs_property_set_visible(obs_properties_get(props, S_PRIORITY), window);
	obs_property_set_visible(obs_properties_get(props, S_CLIENT_AREA), window);
	obs_property_set_visible(obs_properties_get(props, S_MONITOR), !window);
	obs_property_set_visible(obs_properties_get(props, S_CAPTURE_AUDIO), audio_ok);
	obs_property_set_visible(obs_properties_get(props, S_AUDIO_SYNC), audio_on);
	obs_property_set_visible(obs_properties_get(props, S_AUDIO_OFFSET), sync_on);
	obs_property_set_visible(obs_properties_get(props, S_AUDIO_SYNC_INFO), audio_on);

	update_audio_sync_info(props, settings);
	return true;
}

static bool window_changed(obs_properties_t *props, obs_property_t *p, obs_data_t *settings)
{
	return ms_check_window_property_setting(props, p, settings, S_WINDOW, 0);
}

static BOOL CALLBACK add_monitor_cb(HMONITOR monitor, HDC, LPRECT, LPARAM param)
{
	auto *p = reinterpret_cast<obs_property_t *>(param);
	MONITORINFOEXW mi = {};
	mi.cbSize = sizeof(mi);
	if (!GetMonitorInfoW(monitor, &mi))
		return TRUE;

	char device[64];
	os_wcs_to_utf8(mi.szDevice, 0, device, sizeof(device));
	const char *short_name = strncmp(device, "\\\\.\\", 4) == 0 ? device + 4 : device;

	struct dstr label = {};
	dstr_printf(&label, "%s: %ldx%ld @ %ld,%ld%s", short_name, mi.rcMonitor.right - mi.rcMonitor.left,
		    mi.rcMonitor.bottom - mi.rcMonitor.top, mi.rcMonitor.left, mi.rcMonitor.top,
		    (mi.dwFlags & MONITORINFOF_PRIMARY) ? " (primary)" : "");
	obs_property_list_add_string(p, label.array, device);
	dstr_free(&label);
	return TRUE;
}

static obs_properties_t *sc_properties(void *)
{
	obs_properties_t *props = obs_properties_create();
	obs_property_t *p;

	p = obs_properties_add_list(props, S_MODE, tr("CaptureMode"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(p, tr("CaptureMode.Window"), MODE_WINDOW);
	obs_property_list_add_int(p, tr("CaptureMode.Display"), MODE_DISPLAY);
	obs_property_set_modified_callback(p, refresh_properties);

	p = obs_properties_add_list(props, S_WINDOW, tr("Window"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	ms_fill_window_list(p, EXCLUDE_MINIMIZED, nullptr);
	obs_property_set_modified_callback(p, window_changed);

	p = obs_properties_add_list(props, S_PRIORITY, tr("Priority"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(p, tr("Priority.Title"), WINDOW_PRIORITY_TITLE);
	obs_property_list_add_int(p, tr("Priority.Class"), WINDOW_PRIORITY_CLASS);
	obs_property_list_add_int(p, tr("Priority.Exe"), WINDOW_PRIORITY_EXE);

	p = obs_properties_add_list(props, S_MONITOR, tr("Monitor"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	EnumDisplayMonitors(nullptr, nullptr, add_monitor_cb, reinterpret_cast<LPARAM>(p));

	obs_properties_add_bool(props, S_CLIENT_AREA, tr("ClientArea"));
	obs_properties_add_bool(props, S_CURSOR, tr("Cursor"));

	p = obs_properties_add_int_slider(props, S_SHUTTER, tr("Shutter"), 10, 100, 5);
	obs_property_int_set_suffix(p, "%");
	obs_property_set_long_description(p, tr("Shutter.Description"));
	obs_property_set_modified_callback(p, refresh_properties);

	p = obs_properties_add_int_slider(props, S_DELAY, tr("Delay"), 0, 50, 1);
	obs_property_int_set_suffix(p, " ms");
	obs_property_set_long_description(p, tr("Delay.Description"));
	obs_property_set_modified_callback(p, refresh_properties);

	p = obs_properties_add_bool(props, S_LINEAR, tr("LinearBlend"));
	obs_property_set_long_description(p, tr("LinearBlend.Description"));

	p = obs_properties_add_bool(props, S_CAPTURE_AUDIO, tr("CaptureAudio"));
	obs_property_set_long_description(p, tr("CaptureAudio.Description"));
	obs_property_set_modified_callback(p, refresh_properties);

	p = obs_properties_add_bool(props, S_AUDIO_SYNC, tr("AudioSync"));
	obs_property_set_long_description(p, tr("AudioSync.Description"));
	obs_property_set_modified_callback(p, refresh_properties);

	p = obs_properties_add_int_slider(props, S_AUDIO_OFFSET, tr("AudioOffset"), -100, 300, 1);
	obs_property_int_set_suffix(p, " ms");
	obs_property_set_long_description(p, tr("AudioOffset.Description"));
	obs_property_set_modified_callback(p, refresh_properties);

	obs_properties_add_text(props, S_AUDIO_SYNC_INFO, "", OBS_TEXT_INFO);

	obs_properties_add_text(props, S_INFO, tr("Info"), OBS_TEXT_INFO);

	return props;
}

/* ------------------------------------------------------------------------- */

extern "C" bool smooth_capture_register(void)
{
	try {
		if (!wf::Metadata::ApiInformation::IsApiContractPresent(L"Windows.Foundation.UniversalApiContract",
									  8)) {
			blog(LOG_WARNING, LOG_PREFIX "Windows Graphics Capture is not available (needs Windows 10 1903+)");
			return false;
		}
	} catch (...) {
		blog(LOG_WARNING, LOG_PREFIX "could not query Windows Graphics Capture support");
		return false;
	}

	static obs_source_info info = {};
	info.id = "smooth_game_capture";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB |
			    OBS_SOURCE_DO_NOT_DUPLICATE;
	info.get_name = sc_get_name;
	info.create = sc_create;
	info.destroy = sc_destroy;
	info.update = sc_update;
	info.get_defaults = sc_defaults;
	info.get_properties = sc_properties;
	info.video_tick = sc_tick;
	info.video_render = sc_render;
	info.get_width = sc_width;
	info.get_height = sc_height;
	info.enum_active_sources = sc_enum_active_sources;
	info.icon_type = OBS_ICON_TYPE_GAME_CAPTURE;
	obs_register_source(&info);
	return true;
}
