#pragma once

#include "sdkconfig.h"

// Keep the wired development board and its existing hardware checks on the legacy controls.
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
enum { TOY_V7_CONTROLS = 1 };
#else
enum { TOY_V7_CONTROLS = 0 };
#endif
