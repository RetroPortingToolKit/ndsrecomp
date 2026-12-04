#pragma once

#include <cstddef>

// Shared by the picker, runner and original-firmware loader.
inline constexpr bool nds_firmware_image_size_valid(std::size_t bytes) {
    return bytes == 128u * 1024u || bytes == 256u * 1024u;
}
inline constexpr const char* kNdsFirmwareImageSizeMessage =
    "expected a 128 or 256 KiB Nintendo DS firmware dump";
