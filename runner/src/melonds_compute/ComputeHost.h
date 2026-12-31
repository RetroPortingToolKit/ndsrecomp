// Host-context owner for the opt-in melonDS compute renderer.
// GPL-3.0-or-later; see THIRD_PARTY_ATTRIBUTION.md.
#pragma once
#include <cstdint>
#include <functional>
#include <vector>
#include "../gpu2d.h"
namespace nds_survivors {struct Frame;}

struct SDL_Window;
struct NdsGpu2dDirectFrame;

struct NdsComputePresentTicks {
    unsigned long long upload = 0;
    unsigned long long draw = 0;
    unsigned long long swap = 0;
    bool diagnostic = false;
    unsigned long long setup = 0;
    unsigned long long error = 0;
};

// Borrowed pointers refer to an OWNED frontend packet, not reusable device
// surfaces. Texture objects belong to the main GL owner and cannot be replaced
// by another producer request until this presentation has finished.
struct NdsComputePresentationFrame {
    const nds_survivors::Frame* survivors{};
    NdsGpu2dDirectFrame direct{};
    NdsGpu2dHdFrame hd{};
    uint32_t hires_texture{};
    uint32_t native_texture{};
    uint8_t scale{1};
    bool has_direct{}, has_hd{};
};

#if defined(NDS_ENABLE_VISUAL_REMIX)
#include "../nds_remix.h"
// Called with the finished top screen at the internal resolution, or with no
// pixels when the caller already holds it. Returns the picture to present.
using NdsComputeRemix = std::function<nds_remix::Picture(const nds_remix::Picture&)>;
void nds_compute_host_remix_next(NdsComputeRemix remix);
#endif

bool nds_compute_host_start(SDL_Window* presentation_window = nullptr);
bool nds_compute_host_make_current();
void nds_compute_host_note_presented_width(uint16_t width);
bool nds_compute_host_has_visible_context();
// Observer only: the actual last swapped top-window image, in top-down
// 0xFFRRGGBB order. Does not re-render or advance emulation. Never used by
// ordinary presentation, capture hardware or performance measurements.
bool nds_compute_host_read_presented(std::vector<uint32_t>& pixels,
                                      unsigned& width, unsigned& height);
#if NDS_STANDARD_REVIEW
// Review capture includes the full client canvas, including layout/letterbox.
bool nds_compute_host_read_presented_window(std::vector<uint32_t>& pixels,
                                             unsigned& width,unsigned& height);
#endif
bool nds_compute_host_present_top(const unsigned int* fallback_pixels,
                                  unsigned short fallback_width,
                                  const NdsGpu2dDirectFrame* direct_frame,
                                  NdsComputePresentTicks* ticks,
                                  unsigned antialiasing = 0,
                                  const NdsComputePresentationFrame* owned = nullptr);
void nds_compute_host_stop();
bool nds_compute_host_active();

// Resolve a GL entry point through the host context. The vendored glad
// loader is generated for GL 4.3 core with no extensions, so anything the
// runner wants that only exists as an ARB extension at that level (notably
// ARB_buffer_storage's glBufferStorage, used for the persistently mapped
// 3D readback buffer) has to come from here rather than from glad. Returns
// nullptr when no context has been created or the driver lacks the entry.
typedef void (*NdsGlProc)(void);
NdsGlProc nds_compute_host_gl_proc(const char* name);

// GL identification strings, captured once when the context comes up. These
// were previously only printed to stderr, which meant a field diagnostics
// bundle could not say which GPU/driver produced it -- the single most
// load-bearing fact when a performance report arrives from a machine nobody
// has access to. Empty strings until a context has been created.
const char* nds_compute_host_gl_renderer();
const char* nds_compute_host_gl_vendor();
const char* nds_compute_host_gl_version();
