#pragma once

#include "sdkconfig.h"

// Board-specific lights, haptics and standby. Both boards use the same nose gestures.
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
enum { TOY_V7_CONTROLS = 1 };
#else
enum { TOY_V7_CONTROLS = 0 };
#endif
