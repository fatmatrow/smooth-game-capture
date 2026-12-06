// SPDX-License-Identifier: GPL-2.0-or-later
#include "reference-capture.h"

#include <unknwn.h>
#include <inspectable.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dwmapi.h>
#include <Windows.Graphics.Capture.Interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <mutex>

namespace wf = winrt::Windows::Foundation;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wdx = winrt::Windows::Graphics::DirectX;
namespace wd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

namespace {

struct ref_state {
	winrt::com_ptr<ID3D11Device> d3d;
	winrt::com_ptr<ID3D11DeviceContext> ctx;
	winrt::com_ptr<ID3D11Texture2D> staging;
	UINT staging_width = 0;
	wd3d::IDirect3DDevice device{nullptr};
	wgc::GraphicsCaptureItem item{nullptr};
	wgc::Direct3D11CaptureFramePool pool{nullptr};
	wgc::GraphicsCaptureSession session{nullptr};
	wgc::Direct3D11CaptureFramePool::FrameArrived_revoker frame_arrived;
	winrt::Windows::Graphics::SizeInt32 size{};
	HWND window = nullptr;
	bool monitor = false;
	POINT monitor_origin{}; /* top-left of the captured monitor in screen coordinates */

	std::mutex mutex;
	std::vector<ref_frame> frames;
	bool stopping = false;
};

constexpr int MAX_SLOTS = 2;
ref_state *g_refs[MAX_SLOTS] = {};

template<typename T> winrt::com_ptr<T> dxgi_from(wf::IInspectable const &object)
{
	auto access = object.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
	winrt::com_ptr<T> result;
	winrt::check_hresult(access->GetInterface(winrt::guid_of<T>(), result.put_void()));
	return result;
}

/* same as the plugin: the part of the window texture that is the client area */
bool get_client_box(HWND window, UINT width, UINT height, D3D11_BOX *box)
{
	RECT client{}, frame{};
	POINT upper_left{};
	if (!GetClientRect(window, &client) || client.right <= 0 || client.bottom <= 0 ||
	    DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)) != S_OK ||
	    !ClientToScreen(window, &upper_left))
		return false;
	const UINT left = upper_left.x > frame.left ? (UINT)(upper_left.x - frame.left) : 0;
	const UINT top = upper_left.y > frame.top ? (UINT)(upper_left.y - frame.top) : 0;
	if (left >= width || top >= height)
		return false;
	*box = {left, top, 0, left + std::min(width - left, (UINT)client.right),
		top + std::min(height - top, (UINT)client.bottom), 1};
	return true;
}

/* the window's client area in monitor texture coordinates */
bool get_window_box_on_monitor(HWND window, POINT origin, UINT width, UINT height, D3D11_BOX *box)
{
	RECT client{};
	POINT tl{};
	if (!GetClientRect(window, &client) || !ClientToScreen(window, &tl))
		return false;
	const LONG left = tl.x - origin.x, top = tl.y - origin.y;
	if (left < 0 || top < 0 || (UINT)left >= width || (UINT)top >= height)
		return false;
	*box = {(UINT)left, (UINT)top, 0, std::min(width, (UINT)(left + client.right)),
		std::min(height, (UINT)(top + client.bottom)), 1};
	return true;
}

uint64_t now_ns()
{
	LARGE_INTEGER f, c;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&c);
	return (uint64_t)c.QuadPart / (uint64_t)f.QuadPart * 1000000000ULL +
	       (uint64_t)c.QuadPart % (uint64_t)f.QuadPart * 1000000000ULL / (uint64_t)f.QuadPart;
}

void on_frame(ref_state *s, wgc::Direct3D11CaptureFramePool const &sender)
{
	std::lock_guard<std::mutex> lock(s->mutex);
	if (s->stopping)
		return;
	try {
		for (;;) {
			wgc::Direct3D11CaptureFrame frame = sender.TryGetNextFrame();
			if (!frame)
				break;

			const uint64_t arrival = now_ns();
			const uint64_t ts = (uint64_t)frame.SystemRelativeTime().count() * 100ULL;
			const auto content = frame.ContentSize();
			auto surface = dxgi_from<ID3D11Texture2D>(frame.Surface());
			D3D11_TEXTURE2D_DESC desc;
			surface->GetDesc(&desc);
			const UINT w = content.Width > 0 ? std::min(desc.Width, (UINT)content.Width) : desc.Width;
			const UINT h = content.Height > 0 ? std::min(desc.Height, (UINT)content.Height) : desc.Height;
			D3D11_BOX box{0, 0, 0, w, h, 1};
			if (s->monitor)
				get_window_box_on_monitor(s->window, s->monitor_origin, w, h, &box);
			else
				get_client_box(s->window, w, h, &box);

			/* read back the middle row of the client area */
			const UINT row_width = box.right - box.left;
			if (row_width != s->staging_width) {
				D3D11_TEXTURE2D_DESC sd = {};
				sd.Width = row_width;
				sd.Height = 1;
				sd.MipLevels = 1;
				sd.ArraySize = 1;
				sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
				sd.SampleDesc.Count = 1;
				sd.Usage = D3D11_USAGE_STAGING;
				sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				s->staging = nullptr;
				winrt::check_hresult(s->d3d->CreateTexture2D(&sd, nullptr, s->staging.put()));
				s->staging_width = row_width;
			}
			const UINT y = box.top + (box.bottom - box.top) / 2;
			const D3D11_BOX row{box.left, y, 0, box.right, y + 1, 1};
			s->ctx->CopySubresourceRegion(s->staging.get(), 0, 0, 0, 0, surface.get(), 0, &row);

			D3D11_MAPPED_SUBRESOURCE mapped;
			if (SUCCEEDED(s->ctx->Map(s->staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
				const uint8_t *p = static_cast<const uint8_t *>(mapped.pData);
				double sum = 0.0;
				int count = 0;
				for (UINT x = 0; x < row_width; x++) {
					if (p[x * 4 + 1] > 128) {
						sum += x;
						count++;
					}
				}
				s->ctx->Unmap(s->staging.get(), 0);
				s->frames.push_back({ts, count ? sum / count : -1.0, arrival, count});
			}

			frame.Close();
			if (content.Width != s->size.Width || content.Height != s->size.Height) {
				s->pool.Recreate(s->device, wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, content);
				s->size = content;
			}
		}
	} catch (...) {
	}
}

} // namespace

bool ref_capture_start(HWND window, bool monitor, int slot)
{
	if (slot < 0 || slot >= MAX_SLOTS || g_refs[slot])
		return false;
	try {
		winrt::init_apartment(winrt::apartment_type::multi_threaded);
	} catch (...) {
	}

	ref_state *s = new ref_state();
	s->window = window;
	s->monitor = monitor;
	HMONITOR hmon = MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY);
	MONITORINFO mi = {sizeof(mi)};
	GetMonitorInfoW(hmon, &mi);
	s->monitor_origin = {mi.rcMonitor.left, mi.rcMonitor.top};
	try {
		winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
						       D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
						       s->d3d.put(), nullptr, s->ctx.put()));
		auto dxgi = s->d3d.as<IDXGIDevice>();
		winrt::com_ptr<::IInspectable> inspectable;
		winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), inspectable.put()));
		s->device = inspectable.as<wd3d::IDirect3DDevice>();

		auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
		if (monitor)
			winrt::check_hresult(interop->CreateForMonitor(hmon, winrt::guid_of<wgc::IGraphicsCaptureItem>(),
								       winrt::put_abi(s->item)));
		else
			winrt::check_hresult(interop->CreateForWindow(window, winrt::guid_of<wgc::IGraphicsCaptureItem>(),
								      winrt::put_abi(s->item)));
		s->size = s->item.Size();
		s->pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
			s->device, wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, s->size);
		s->session = s->pool.CreateCaptureSession(s->item);
		try {
			s->session.IsBorderRequired(false);
		} catch (...) {
		}
		try {
			s->session.IsCursorCaptureEnabled(false);
		} catch (...) {
		}
		try {
			s->session.MinUpdateInterval(std::chrono::milliseconds(1));
		} catch (...) {
		}
		s->frame_arrived = s->pool.FrameArrived(
			winrt::auto_revoke,
			[s](wgc::Direct3D11CaptureFramePool const &sender, wf::IInspectable const &) { on_frame(s, sender); });
		s->session.StartCapture();
		g_refs[slot] = s;
		return true;
	} catch (const winrt::hresult_error &err) {
		fprintf(stderr, "reference capture failed: 0x%08X\n", (unsigned)err.code().value);
	} catch (...) {
		fprintf(stderr, "reference capture failed\n");
	}
	delete s;
	return false;
}

std::vector<ref_frame> ref_capture_stop(int slot)
{
	if (slot < 0 || slot >= MAX_SLOTS || !g_refs[slot])
		return {};
	ref_state *s = g_refs[slot];
	g_refs[slot] = nullptr;
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		s->stopping = true;
	}
	s->frame_arrived.revoke();
	try {
		s->pool.Close();
		s->session.Close();
	} catch (...) {
	}
	std::vector<ref_frame> frames;
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		frames = std::move(s->frames);
	}
	delete s;
	return frames;
}
