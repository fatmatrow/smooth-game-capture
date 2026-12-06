// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* Stand-in for the obsconfig.h that OBS generates at build time.
 * Plugins only need it to exist; these values match the Windows release build. */
#define OBS_DATA_PATH "../../data"
#define OBS_PLUGIN_PATH "../../obs-plugins/64bit"
#define OBS_PLUGIN_DESTINATION "obs-plugins/64bit"

#define OBS_RELEASE_CANDIDATE 0
#define OBS_BETA 0
