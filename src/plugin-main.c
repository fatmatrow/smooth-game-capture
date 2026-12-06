// SPDX-License-Identifier: GPL-2.0-or-later
#include <obs-module.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("smooth-game-capture", "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Captures a high-frame-rate game window and blends it down to smooth output frames.";
}

extern bool smooth_capture_register(void);

bool obs_module_load(void)
{
	if (!smooth_capture_register())
		return false;

	blog(LOG_INFO, "[smooth-game-capture] loaded (version %s)", PLUGIN_VERSION);
	return true;
}
