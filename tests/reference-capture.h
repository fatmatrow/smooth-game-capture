// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
/*
 * Independent Windows Graphics Capture of the test window, used as ground
 * truth by the VRR test and by --probe: for every frame WGC delivers it
 * records the frame's timestamp, when it arrived and where the bar is. The
 * plugin can only blend frames WGC gives it, so its output is judged against
 * these.
 */
#include <Windows.h>
#include <cstdint>
#include <vector>

struct ref_frame {
	uint64_t ts;      /* ns, WGC SystemRelativeTime (same clock as os_gettime_ns) */
	double centre;    /* bar centre along the middle row of the client area, px */
	uint64_t arrival; /* ns, when FrameArrived handed it over */
	int lit;          /* bright pixels along that row: the bar's width, unless something covers it */
};

/* monitor = true captures the whole display the window is on (like the
 * plugin's "Entire display" mode) and reads the bar from the window's area.
 * Two captures can run at once in slots 0 and 1. */
bool ref_capture_start(HWND window, bool monitor = false, int slot = 0);
std::vector<ref_frame> ref_capture_stop(int slot = 0);
