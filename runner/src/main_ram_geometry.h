#pragma once

#include <cstdint>

// Fixed for all runner units in one build. The 16 MiB aperture can
// mirror a smaller power-of-two backing without a runtime mode test.
#ifndef NDS_MAIN_RAM_MIB
#define NDS_MAIN_RAM_MIB 4
#endif
static_assert(NDS_MAIN_RAM_MIB == 4 || NDS_MAIN_RAM_MIB == 16,
              "Choose a 4 or 16 MiB main RAM backing");
inline constexpr uint32_t kNdsMainRamBytes = NDS_MAIN_RAM_MIB * 1024u * 1024u;
inline constexpr uint32_t kNdsMainRamMask = kNdsMainRamBytes - 1u;
