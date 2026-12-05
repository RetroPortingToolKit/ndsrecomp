#pragma once

#include <cstddef>

// Runner and original-firmware loader accept these structural sizes. The
// optional launcher's verified retail-dump preset has a narrower identity.
inline constexpr bool nds_firmware_image_size_valid(std::size_t bytes) {
    return bytes == 128u * 1024u || bytes == 256u * 1024u;
}
inline constexpr const char* kNdsFirmwareImageSizeMessage =
    "expected a 128 or 256 KiB Nintendo DS firmware dump";
