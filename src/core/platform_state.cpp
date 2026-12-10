// The platform state alone (no dependency): linked by the DLL and by the host-side tests
// (tools/test_frame_limiter.cpp) that compile frame_limiter.cpp without the rest.
#include "core/platform.h"

namespace patches {

PlatformInfo     g_platform   = {};
MacProfileConfig g_mac_config = { /* wait_margin_us */ 400, /* updater */ false };

}  // namespace patches
