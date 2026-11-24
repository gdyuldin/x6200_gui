/*
 * X6200 port layer.
 *
 * The application sources are shared with the X6100 firmware and speak the
 * x6100_control API.  On X6200 that API is provided by mapping it onto the
 * real x6200_control library here, so the shared code needs no per-board
 * #ifdefs.  Only the translation lives in this directory.
 */

#pragma once

#include <aether_radio/x6200_control/api.h>

#ifndef AETHER_X6100CTRL_API
#  define AETHER_X6100CTRL_API AETHER_X6200CTRL_API
#endif

#ifndef AETHER_X6100CTRL_NO_EXPORT
#  define AETHER_X6100CTRL_NO_EXPORT AETHER_X6200CTRL_NO_EXPORT
#endif
