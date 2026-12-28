/* SPDX-License-Identifier: MIT
 * Public C99 ABI header for optional 2D runtime visual remix plugins.
 * Versioned via struct_size + abi_version for forward and backward compatibility.
 * Zero dependency on any remix implementation or UI toolkit; safe to include in
 * any 2D console recompiler host.
 *
 * Array stepping contract:
 *   Plugins iterating arrays passed to submit_sprites_2d() or submit_layers_2d()
 *   MUST step element-by-element using elem->struct_size (for example,
 *   stride = sprites[0].struct_size; item = (const uint8_t *)sprites + i * stride),
 *   NOT sizeof(RrmxAbiSprite2D) or sizeof(RrmxAbiLayer2D). This keeps future
 *   append-only fields binary-compatible with older plugins.
 */
#ifndef RECOMP_REMIX_ABI_H
#define RECOMP_REMIX_ABI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RRMX_ABI_VERSION 1u
#define RRMX_ABI_MODE_2D 1u
#define RRMX_ABI_MODE_3D 2u /* Reserved for dedicated 3D remix ABI */

#define RRMX_ABI_MAX_LAYERS 5u
#define RRMX_ABI_MAX_SPRITES 128u

#if defined(_WIN32)
#define RRMX_ABI_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define RRMX_ABI_EXPORT __attribute__((visibility("default")))
#else
#define RRMX_ABI_EXPORT
#endif

typedef struct RrmxAbiContext RrmxAbiContext;

typedef struct RrmxAbiResolvedAsset {
  char asset_id[128];
  char display_name[128];
  char layer_kind[32];
} RrmxAbiResolvedAsset;

typedef struct RrmxAbiLayer2D {
  uint32_t struct_size;
  uint8_t layer_id;   /* 0=BG1, 1=BG2, 2=BG3, 3=BG4, 4=OBJ */
  uint8_t z_plane;    /* 0=far BG, 1=mid BG, 2=near BG, 3=OBJ, 4=HUD */
  int16_t scroll_x;
  int16_t scroll_y;
  int width;
  int height;
  size_t stride_pixels;
  const uint32_t *pixels_argb; /* 0 = transparent, 0xFFRRGGBB = opaque */
} RrmxAbiLayer2D;

typedef struct RrmxAbiSprite2D {
  uint32_t struct_size;
  uint16_t tile_id;
  uint8_t palette_id;
  uint8_t priority;
  int16_t x;
  int16_t y;
  uint8_t w;
  uint8_t h;
  bool hflip;
  bool vflip;
  bool is_hud;
  /* Canonical unflipped FNV-1a hash of tile pixels so left-facing and
   * right-facing instances of the same sprite share an identical hash64. */
  uint64_t hash64;
  const uint32_t *pixels_argb; /* Optional w*h ARGB8888 thumbnail; 0 = transparent */
} RrmxAbiSprite2D;

typedef enum RrmxAbiInputKind {
  RRMX_ABI_INPUT_NONE = 0,
  RRMX_ABI_INPUT_KEY_DOWN = 1,
  RRMX_ABI_INPUT_KEY_UP = 2,
  RRMX_ABI_INPUT_TEXT = 3,
  RRMX_ABI_INPUT_MOUSE_MOVE = 4,
  RRMX_ABI_INPUT_MOUSE_DOWN = 5,
  RRMX_ABI_INPUT_MOUSE_UP = 6,
  RRMX_ABI_INPUT_MOUSE_WHEEL = 7,
} RrmxAbiInputKind;

typedef enum RrmxAbiInputMod {
  RRMX_ABI_MOD_SHIFT = 1u << 0,
  RRMX_ABI_MOD_CTRL = 1u << 1,
  RRMX_ABI_MOD_ALT = 1u << 2,
  RRMX_ABI_MOD_SUPER = 1u << 3,
} RrmxAbiInputMod;

typedef struct RrmxAbiInputEvent {
  uint32_t struct_size;
  uint32_t kind;      /* RrmxAbiInputKind */
  int32_t keycode;    /* Host keycode (e.g. SDL keycode) */
  uint32_t modifiers; /* Bitmask of RrmxAbiInputMod */
  bool repeat;
  float x;            /* Mouse X (window coordinates) or wheel X */
  float y;            /* Mouse Y (window coordinates) or wheel Y */
  uint8_t button;     /* 1=Left, 2=Middle, 3=Right */
  uint8_t clicks;
  char text[32];      /* UTF-8 text payload for RRMX_ABI_INPUT_TEXT */
} RrmxAbiInputEvent;

typedef struct RrmxAbiRect {
  int32_t x;
  int32_t y;
  int32_t width;
  int32_t height;
} RrmxAbiRect;

typedef bool (*RrmxAbiPixelResolver)(void *user, int px, int py, RrmxAbiResolvedAsset *out);
typedef size_t (*RrmxAbiCheckpointSaveFn)(void *user, void *buf, size_t capacity);
typedef bool (*RrmxAbiCheckpointLoadFn)(void *user, const void *buf, size_t size);
typedef bool (*RrmxAbiLuaEvalFn)(void *user, const char *code, char *out_buf, size_t out_cap,
                                 char *err_buf, size_t err_cap);
typedef bool (*RrmxAbiLuaHookAddFn)(void *user, const char *name, const char *phase,
                                    const char *code, char *id_buf, size_t id_cap,
                                    char *err_buf, size_t err_cap);
typedef bool (*RrmxAbiLuaHookRemoveFn)(void *user, const char *key);
typedef void (*RrmxAbiLuaResetFn)(void *user);
typedef bool (*RrmxAbiRamReadFn)(void *user, uint32_t addr, uint8_t *out, size_t len);
typedef bool (*RrmxAbiRamWriteFn)(void *user, uint32_t addr, const uint8_t *data, size_t len);

typedef bool (*RrmxAbiGetViewportFn)(void *user, RrmxAbiRect *out_rect);
typedef bool (*RrmxAbiClipboardGetFn)(void *user, char *out_buf, size_t out_cap);
typedef bool (*RrmxAbiClipboardSetFn)(void *user, const char *text);

typedef struct RrmxAbiGameplayHooks {
  uint32_t struct_size;
  uint8_t *ram_ptr; /* NULL when netplay is active */
  size_t ram_size;
  RrmxAbiCheckpointSaveFn checkpoint_save;
  RrmxAbiCheckpointLoadFn checkpoint_load; /* Rejects during netplay */
  RrmxAbiLuaEvalFn lua_eval;               /* NULL unless dev control enabled; rejects in netplay */
  RrmxAbiLuaHookAddFn lua_hook_add;        /* NULL unless dev control enabled; rejects in netplay */
  RrmxAbiLuaHookRemoveFn lua_hook_remove;  /* NULL unless dev control enabled; rejects in netplay */
  RrmxAbiLuaResetFn lua_reset;             /* NULL unless dev control enabled; rejects in netplay */
  void *user;
  /* Append-only guarded by struct_size. */
  RrmxAbiRamReadFn ram_read;
  RrmxAbiRamWriteFn ram_write;             /* Always returns false during netplay */
} RrmxAbiGameplayHooks;

/* Optional dev-only host callbacks (viewport query + clipboard). Always NULL in
 * standard player builds (SNESRECOMP_REMIX_DEV_CONTROL=OFF). */
typedef struct RrmxAbiHostHooks {
  uint32_t struct_size;
  RrmxAbiGetViewportFn get_viewport;
  RrmxAbiClipboardGetFn clipboard_get;
  RrmxAbiClipboardSetFn clipboard_set;
  void *user;
} RrmxAbiHostHooks;

typedef struct RrmxAbiConfig {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t mode;            /* RRMX_ABI_MODE_2D */
  const char *engine;       /* e.g. "snesrecomp", "nesrecomp", "gbarecomp" */
  const char *platform;     /* e.g. "snes", "nes", "gba" */
  const char *game_id;      /* Stable game identifier */
  const char *display_name; /* Human-readable title */
  uint16_t port;            /* 0 unless SNESRECOMP_REMIX_DEV_CONTROL=ON */
  const char *endpoint_file;/* NULL unless SNESRECOMP_REMIX_DEV_CONTROL=ON */
  const char *config_path;  /* Optional per-game .remix.json path */
  RrmxAbiPixelResolver resolver;
  void *resolver_user;
  const RrmxAbiGameplayHooks *gameplay; /* Nullable; pointer preserves config layout */
  /* Append-only fields guarded by struct_size. */
  bool allow_dev_control;               /* true only when built with SNESRECOMP_REMIX_DEV_CONTROL=ON */
  const RrmxAbiHostHooks *host;         /* Nullable; NULL unless allow_dev_control is true */
} RrmxAbiConfig;

typedef struct RrmxPluginV1 {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t supported_modes; /* Bitmask of RRMX_ABI_MODE_* */
  RrmxAbiContext *(*create_from_env)(const RrmxAbiConfig *cfg);
  void (*destroy)(RrmxAbiContext *ctx);
  void (*poll)(RrmxAbiContext *ctx, bool *paused_io);
  /* Plugins MUST iterate sprites and layers by element struct_size, not sizeof(). */
  void (*submit_sprites_2d)(RrmxAbiContext *ctx, const RrmxAbiSprite2D *sprites, size_t count);
  void (*submit_layers_2d)(RrmxAbiContext *ctx, const RrmxAbiLayer2D *layers, size_t count);
  bool (*on_frame_argb)(RrmxAbiContext *ctx, uint32_t *pixels, size_t stride_pixels,
                        int width, int height);
  bool (*get_hd_frame_argb)(const RrmxAbiContext *ctx, const uint32_t **out_pixels,
                            int *out_width, int *out_height, int *out_scale);
  bool (*has_active_overrides)(const RrmxAbiContext *ctx);
  /* Append-only optional nullable callbacks guarded by struct_size.
   * on_input_event is only invoked when SNESRECOMP_REMIX_DEV_CONTROL=ON. */
  bool (*on_input_event)(RrmxAbiContext *ctx, const RrmxAbiInputEvent *event);
  void (*set_netplay_active)(RrmxAbiContext *ctx, bool active);
} RrmxPluginV1;

/* Base v1 prefix size prior to append-only optional callbacks. */
#define RRMX_PLUGIN_V1_MIN_SIZE \
  (offsetof(RrmxPluginV1, has_active_overrides) + sizeof(bool (*)(const RrmxAbiContext *)))

/* Canonical exported symbol resolved via dlopen / LoadLibraryA. */
#define RRMX_ABI_ENTRYPOINT_NAME "recomp_remix_abi_get_v1"
typedef bool (*RrmxAbiGetV1Fn)(RrmxPluginV1 *out);

RRMX_ABI_EXPORT bool recomp_remix_abi_get_v1(RrmxPluginV1 *out);

#ifdef __cplusplus
}
#endif

#endif /* RECOMP_REMIX_ABI_H */
