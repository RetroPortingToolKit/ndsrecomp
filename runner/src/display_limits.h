#pragma once

// ARM-immediate-aligned DS raster width for 32:9 at the original 192-line height.
// All presentation buffers share this capacity; guest hardware stays 256x192.
inline constexpr unsigned kNdsMaxAdaptiveWidth = 684;
