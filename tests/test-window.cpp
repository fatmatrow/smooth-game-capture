// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Stand-in for a high-FPS game. Presents with vsync, so at the monitor's
 * refresh rate.
 *
 *   sgc-test-window.exe [seconds] [pixels_per_frame] [bar|flash]
 *   sgc-test-window.exe [seconds] [pixels_per_second] vrr <log file>
 *
 * bar:   a white bar moves a fixed number of pixels per frame. Blending N frames
 *        per output frame shows up as N evenly spaced bars.
 * flash: once per second one full-white frame is presented and, at the same
 *        moment, a short 1 kHz beep is queued for playback, like a game playing
 *        a sound on the frame something happens. Used to measure A/V sync.
 * vrr:   uneven frame pacing, like a game on a variable refresh rate display
 *        (G-Sync / FreeSync) whose frame times jump around. Presents without
 *        vsync after a random 6-14 ms per frame (fixed seed). On a VRR display
 *        each frame is shown as soon as it is presented; on a fixed-rate one at
 *        the next refresh. The bar moves at a constant speed in real time,
 *        bouncing between the edges, drawn where it belongs at the moment the
 *        frame is presented. Each frame's present time (ns, same clock as OBS)
 *        and bar position are written to the log file.
 *        Optional after the log file: <fps> for a steady frame rate instead, or
 *        <low fps> <high fps> for an uncapped game whose frame rate drifts
 *        between the two (slowly, as the scene changes) with a few % of
 *        frame-to-frame noise.
 */
#include <Windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static constexpr int WIDTH = 960;
static constexpr int HEIGHT = 540;
static constexpr int BAR_WIDTH = 6;

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_DESTROY) {
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

/* Shared-mode WASAPI stream kept ~10 ms ahead, like a game's audio engine. */
struct beeper {
	IAudioClient *client = nullptr;
	IAudioRenderClient *render = nullptr;
	UINT32 rate = 0, channels = 0, target_pad = 0, buffer_frames = 0;
	UINT32 beep_left = 0, phase = 0;

	bool init()
	{
		CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		IMMDeviceEnumerator *enumerator = nullptr;
		IMMDevice *device = nullptr;
		WAVEFORMATEX *format = nullptr;
		if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
					    IID_PPV_ARGS(&enumerator))) ||
		    FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) ||
		    FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)&client)) ||
		    FAILED(client->GetMixFormat(&format)))
			return false;
		if (format->wBitsPerSample != 32 ||
		    (format->wFormatTag != WAVE_FORMAT_IEEE_FLOAT && format->wFormatTag != WAVE_FORMAT_EXTENSIBLE))
			return false; /* shared-mode mix format is float32 in practice */
		rate = format->nSamplesPerSec;
		channels = format->nChannels;
		if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 300000, 0, format, nullptr)) ||
		    FAILED(client->GetBufferSize(&buffer_frames)) || FAILED(client->GetService(IID_PPV_ARGS(&render))))
			return false;
		target_pad = rate / 100;
		client->Start();
		return true;
	}

	void pump(bool start_beep)
	{
		if (!client)
			return;
		if (start_beep) {
			beep_left = rate * 30 / 1000;
			phase = 0;
		}
		UINT32 pad = 0;
		client->GetCurrentPadding(&pad);
		if (pad >= target_pad)
			return;
		const UINT32 n = target_pad - pad;
		BYTE *data = nullptr;
		if (FAILED(render->GetBuffer(n, &data)))
			return;
		float *out = reinterpret_cast<float *>(data);
		for (UINT32 i = 0; i < n; i++) {
			float v = 0.0f;
			if (beep_left) {
				v = 0.25f * sinf(6.2831853f * 1000.0f * (float)phase++ / (float)rate);
				beep_left--;
			}
			for (UINT32 c = 0; c < channels; c++)
				*out++ = v;
		}
		render->ReleaseBuffer(n, 0);
		written += n;
	}
	unsigned long long written = 0;
};

/* QPC to ns exactly as OBS's os_gettime_ns() does it */
static uint64_t qpc_to_ns(uint64_t count, uint64_t freq)
{
	return count / freq * 1000000000ULL + count % freq * 1000000000ULL / freq;
}

/* bar position bouncing between the window edges */
static LONG bounce(double pixels)
{
	const double span = WIDTH - BAR_WIDTH;
	const double p = fmod(pixels, 2.0 * span);
	return (LONG)lround(p < span ? p : 2.0 * span - p);
}

struct vrr_frame {
	uint64_t ns;
	LONG x;
};

/* fps_lo > 0: present at exactly that rate instead of random 6-14 ms; with
 * fps_hi > fps_lo, drift between the two like an uncapped game */
static int run_vrr(IDXGISwapChain1 *swap, ID3D11DeviceContext1 *ctx, ID3D11RenderTargetView *rtv, double seconds,
		   double speed, const char *log_path, double fps_lo, double fps_hi)
{
	HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

	LARGE_INTEGER freq, start, now;
	QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&start);
	const uint64_t start_ns = qpc_to_ns(start.QuadPart, freq.QuadPart);

	std::vector<vrr_frame> frames;
	uint32_t rng = 12345;
	uint64_t next_ns = start_ns, ns = start_ns;
	const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
	const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};

	for (;;) {
		MSG msg;
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT)
				return 0;
			DispatchMessageW(&msg);
		}

		QueryPerformanceCounter(&now);
		ns = qpc_to_ns(now.QuadPart, freq.QuadPart);
		if ((double)(ns - start_ns) / 1e9 >= seconds)
			break;
		if (ns < next_ns) {
			/* sleep until ~1 ms before the frame is due, then spin */
			const int64_t wait = (int64_t)(next_ns - ns) - 1000000;
			if (wait > 0 && timer) {
				LARGE_INTEGER due;
				due.QuadPart = -(wait / 100);
				SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
				WaitForSingleObject(timer, INFINITE);
			}
			continue;
		}

		const LONG x = bounce(speed * (double)(ns - start_ns) / 1e9);
		ctx->ClearRenderTargetView(rtv, black);
		const D3D11_RECT bar{x, 0, x + BAR_WIDTH, HEIGHT};
		ctx->ClearView(rtv, white, &bar, 1);
		swap->Present(0, 0);
		frames.push_back({ns, x});

		if (fps_lo > 0.0 && fps_hi > fps_lo) {
			/* uncapped: the frame rate drifts with the scene, plus frame-to-frame noise */
			const double t = (double)(next_ns - start_ns) / 1e9;
			const double drift = 0.6 * sin(2.0 * 3.14159265 * 0.23 * t + 1.3) +
					     0.4 * sin(2.0 * 3.14159265 * 0.61 * t + 4.1);
			const double fps = (fps_lo + fps_hi) / 2.0 + (fps_hi - fps_lo) / 2.0 * drift;
			rng = rng * 1664525u + 1013904223u;
			const double noise = ((double)(rng >> 8) / 16777216.0 - 0.5) * 0.08; /* +-4% */
			next_ns += (uint64_t)(1e9 / fps * (1.0 + noise));
		} else if (fps_lo > 0.0) {
			/* a steady frame rate, like a game capped by a limiter */
			next_ns = start_ns + (uint64_t)((double)frames.size() * 1e9 / fps_lo);
		} else {
			/* next frame in 6-14 ms, like a game whose frame time jumps around */
			rng = rng * 1664525u + 1013904223u;
			next_ns = ns + 6000000ULL + (uint64_t)((rng >> 8) % 8000000u);
		}
	}
	if (timer)
		CloseHandle(timer);

	FILE *f = fopen(log_path, "w");
	if (!f) {
		printf("test window: could not write %s\n", log_path);
		return 5;
	}
	/* header: motion start time and speed, so the true continuous motion can be recomputed */
	fprintf(f, "%llu %.6f\n", (unsigned long long)start_ns, speed);
	for (const vrr_frame &fr : frames)
		fprintf(f, "%llu %ld\n", (unsigned long long)fr.ns, fr.x);
	fclose(f);

	const double elapsed = (double)(ns - start_ns) / 1e9;
	printf("test window (vrr): %zu frames in %.2f s = %.1f fps\n", frames.size(), elapsed,
	       (double)frames.size() / elapsed);
	return 0;
}

int main(int argc, char **argv)
{
	const double seconds = argc > 1 ? atof(argv[1]) : 15.0;
	const int step = argc > 2 ? atoi(argv[2]) : 12;
	const bool flash_mode = argc > 3 && strcmp(argv[3], "flash") == 0;
	const bool vrr_mode = argc > 4 && strcmp(argv[3], "vrr") == 0;

	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	WNDCLASSW wc = {};
	wc.lpfnWndProc = wndproc;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"SGCTestWindow";
	RegisterClassW(&wc);

	RECT r{0, 0, WIDTH, HEIGHT};
	AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
	/* topmost, so tests that capture the whole display see it uncovered */
	HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"SGC Test Pattern", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
				    80, 80, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
	if (!hwnd)
		return 1;

	ID3D11Device *dev = nullptr;
	ID3D11DeviceContext *ctx = nullptr;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
				     nullptr, &ctx)))
		return 2;

	IDXGIFactory2 *factory = nullptr;
	CreateDXGIFactory1(IID_PPV_ARGS(&factory));
	DXGI_SWAP_CHAIN_DESC1 sd = {};
	sd.Width = WIDTH;
	sd.Height = HEIGHT;
	sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	sd.SampleDesc.Count = 1;
	sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	sd.BufferCount = 2;
	sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	IDXGISwapChain1 *swap = nullptr;
	if (FAILED(factory->CreateSwapChainForHwnd(dev, hwnd, &sd, nullptr, nullptr, &swap)))
		return 3;

	ID3D11Texture2D *back = nullptr;
	swap->GetBuffer(0, IID_PPV_ARGS(&back));
	ID3D11RenderTargetView *rtv = nullptr;
	dev->CreateRenderTargetView(back, nullptr, &rtv);
	ID3D11DeviceContext1 *ctx1 = nullptr;
	ctx->QueryInterface(IID_PPV_ARGS(&ctx1));

	if (vrr_mode)
		return run_vrr(swap, ctx1, rtv, seconds, atof(argv[2]), argv[4], argc > 5 ? atof(argv[5]) : 0.0,
			       argc > 6 ? atof(argv[6]) : 0.0);

	beeper audio;
	if (flash_mode && !audio.init())
		printf("test window: no audio output device, beeps disabled\n");

	LARGE_INTEGER freq, start, now;
	QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&start);
	double next_flash = 2.0;

	unsigned long long frame = 0, flashes = 0;
	bool running = true;
	while (running) {
		MSG msg;
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT)
				running = false;
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}

		QueryPerformanceCounter(&now);
		const double t = (double)(now.QuadPart - start.QuadPart) / (double)freq.QuadPart;
		if (t >= seconds)
			break;

		const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
		const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
		bool flash = false;

		if (flash_mode) {
			flash = t >= next_flash;
			if (flash) {
				next_flash += 1.0;
				flashes++;
			}
			ctx->ClearRenderTargetView(rtv, flash ? white : black);
		} else {
			ctx->ClearRenderTargetView(rtv, black);
			const LONG x = (LONG)((frame * step) % (WIDTH - BAR_WIDTH));
			const D3D11_RECT bar{x, 0, x + BAR_WIDTH, HEIGHT};
			ctx1->ClearView(rtv, white, &bar, 1);
		}

		swap->Present(1, 0);
		audio.pump(flash);
		frame++;
	}

	QueryPerformanceCounter(&now);
	const double elapsed = (double)(now.QuadPart - start.QuadPart) / (double)freq.QuadPart;
	printf("test window: %llu frames in %.2f s = %.1f fps", frame, elapsed, (double)frame / elapsed);
	if (flash_mode)
		printf(", %llu flashes, audio %s (%u Hz, %u ch, %llu frames written)", flashes,
		       audio.client ? "on" : "off", audio.rate, audio.channels, audio.written);
	printf("\n");
	return 0;
}
