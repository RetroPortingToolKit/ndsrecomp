/* SPDX-License-Identifier: MIT
 * Engine-level 2D runtime visual remix hook for ndsrecomp.
 * Zero-cost no-op when no remix plugin is enabled or loaded.
 */
#ifndef NDS_REMIX_H
#define NDS_REMIX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "recomp_remix_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

void nds_remix_init(const char* game_id, const char* display_name, bool enabled);
bool nds_remix_is_active(void);
void nds_remix_poll(bool* paused_io);
void nds_remix_set_netplay(bool active);
void nds_remix_on_screen(int screen, const uint32_t* pixels_argb, int width, int height);
bool nds_remix_get_hd_screen(int screen, const uint32_t** out_pixels, int* out_width, int* out_height);
void nds_remix_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* NDS_REMIX_H */
