#include "display_limits.h"
// Bridge between the runner and the vendored melonDS GPU3D device model.
// Owns the melonDS::NDS shim instance and implements the shim interfaces
// declared in runner/vendor/melonds/{NDS.h, GPU.h, Platform.h} in terms of
// the runner's own device models (io.cpp IRQ/DMA/stall, vram.cpp texture
// slots). The vendored translation units are unmodified melonDS 1.0rc.

#include "gpu3d.h"
#include "headroom.h"
#include "host_profile.h"
#include "cpu_render_handoff.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "io.h"
#include "gpu2d.h"
#include "gpu3d_survivors.h"
#include "scheduler.h"
#include "savestate.h"
#include "state.h"
#include "title_patches.h"
#include "vram.h"
#include "net/net_ring.h"
#include "emu_profile.h"

#include "NDS.h"
#include "GPU3D_Soft.h"
#if defined(NDS_MKDS_MODEL_HLE)
#include "hle_mkds_model.h"
#endif
#if defined(NDS_NATIVE_3D)
#include "native_3d.h"
#include "native_3d_raster.h"
#endif
#if defined(NDS_GX_COMMAND_CACHE)
#include "GPU3D_CommandBatch.h"
#endif
#if defined(NDS_HAVE_COMPUTE_RENDERER)
#if defined(NDS_USE_NATIVE_GL)
#include "GPU3D_OpenGL.h"
#include "melonds_compute/CaptureReference.h"
using NdsAcceleratedRenderer = melonDS::GLRenderer;
#else
#include "GPU3D_Compute.h"
using NdsAcceleratedRenderer = melonDS::ComputeRenderer;
#endif
#include "ComputeHost.h"
#include "melonds_compute/CpuSurvivorHost.h"
#if defined(NDS_ENABLE_VISUAL_REMIX)
#include "melonds_compute/RemixPass.h"
#endif
#endif

namespace {

melonDS::NDS g_nds;
uint64_t g_headroom_readback_bytes=0;
#if defined(NDS_NATIVE_3D)
nds_native_3d::Service g_native_3d;
void native_3d_irq() {
    if (g_native_3d.IRQAsserted()) nds_raise_irq(0, 1u << 21);
}
void native_3d_latch() {
    auto& g = g_nds.GPU.GPU3D;
    nds_native_3d_raster(g_native_3d.Display(), g, g.GetGuestWideProjection());
    nds_native_3d_latch_registers(g);
}
// The raster width belongs to the running host, never to a loaded state. The
// wide-projection flag follows the state: it describes the guest code restored
// with it, and the title patch derives it again at the next frame start.
void native_3d_resume_presentation() {
    auto& g = g_nds.GPU.GPU3D;
    const bool guest_wide = g_native_3d.GuestWideProjection();
    g.SetGuestWideProjection(guest_wide);
    const auto width = static_cast<uint16_t>(g.GetRenderWidth());
    if (g_native_3d.OutputWidth() == width) return;
    g_native_3d.SetPresentation(width, guest_wide);
    if (!g.RenderNumPolygons) return;
    // The device holds the displayed frame at the columns of the stored width.
    // Place it again with no render thread reading it. The latched registers
    // and the abort flag are part of the restored display and stay.
    auto* soft = dynamic_cast<melonDS::SoftRenderer*>(&g.GetCurrentRenderer());
    const bool threaded = soft && soft->IsThreaded();
    if (threaded) soft->SetThreaded(false, g_nds.GPU);
    const bool abort = g.AbortFrame;
    nds_native_3d_raster(g_native_3d.Display(), g, guest_wide);
    g.AbortFrame = abort;
    if (threaded) soft->SetThreaded(true, g_nds.GPU);
}
#endif
#if defined(NDS_USE_NATIVE_GL)
// Survives host renderer/HD-scale reconstruction; only guest reset/load or a
// new guest render job replaces it.
melonDS::CaptureReference g_capture_reference;
void latch_capture_reference() {
    if (g_nds.GPU.GPU3D.IsRendererAccelerated())
        g_capture_reference.Latch(g_nds.GPU);
    else
        g_capture_reference.Reset();
}
#endif
#if defined(NDS_GX_COMMAND_CACHE)
melonDS::CommandBatch::Cache g_command_cache;
#endif

std::atomic<int> g_log_budget{64};
bool g_soft_threaded = false;

// Last VRAM texture generation reflected into each flat view (0 = never
// refreshed; the live counter starts at 1).
uint64_t g_texture_flat_gen = 0;
uint64_t g_texpal_flat_gen = 0;

// ~7 frames of scheduler rounds at the 64-cycle rendezvous grid.
constexpr uint32_t kGxRunTraceSize = 65536;
NdsGxRunTraceEntry g_gx_run_trace[kGxRunTraceSize] = {};
uint64_t g_gx_run_trace_count = 0;

constexpr uint32_t kGxWriteTraceSize = 8192;
NdsGxWriteTraceEntry g_gx_write_trace[kGxWriteTraceSize] = {};
uint64_t g_gx_write_trace_count = 0;

NdsGpu3dProfile g_gpu3d_profile{};
using ProfileClock = std::chrono::steady_clock;
bool profiling();
void profile_add(uint64_t& dst, ProfileClock::time_point start);

bool pointer_in_array(const void* pointer, const void* begin,
                      size_t count, size_t element_size) {
    if (!pointer) return false;
    const uintptr_t value = reinterpret_cast<uintptr_t>(pointer);
    const uintptr_t first = reinterpret_cast<uintptr_t>(begin);
    const uintptr_t bytes = count * element_size;
    return value >= first && value < first + bytes &&
        ((value - first) % element_size) == 0u;
}

bool validate_gpu3d_device(const melonDS::GPU3D& gpu,
                           std::string* error) {
    auto fail = [&](const char* message) {
        if (error) *error = message;
        return false;
    };
    if (gpu.CurRAMBank > 1u || gpu.NumVertices > 6144u ||
        gpu.NumPolygons > 2048u || gpu.NumOpaquePolygons > gpu.NumPolygons ||
        gpu.RenderNumPolygons > 2048u)
        return fail("savestate GPU3D RAM state is invalid");
    if (gpu.ProjMatrixStackPointer < 0 ||
        gpu.ProjMatrixStackPointer > 1 ||
        gpu.PosMatrixStackPointer < 0 ||
        gpu.PosMatrixStackPointer > 63 ||
        gpu.TexMatrixStackPointer < 0 ||
        gpu.TexMatrixStackPointer > 1 ||
        gpu.MatrixMode > 3u || gpu.PolygonMode > 3u ||
        // VertexNum is the cumulative total since BEGIN, not an array index.
        // These two cursors index their buffers before the next increment.
        gpu.VertexNumInPoly >= std::size(gpu.TempVertexBuffer) ||
        gpu.ExecParamCount >= std::size(gpu.ExecParams) ||
        gpu.ParamCount > 32u || gpu.TotalParams > 32u)
        return fail("savestate GPU3D command state is invalid");
    const melonDS::Vertex* expected_vertex =
        &gpu.VertexRAM[gpu.CurRAMBank ? 6144u : 0u];
    const melonDS::Polygon* expected_polygon =
        &gpu.PolygonRAM[gpu.CurRAMBank ? 2048u : 0u];
    if (gpu.CurVertexRAM != expected_vertex ||
        gpu.CurPolygonRAM != expected_polygon)
        return fail("savestate GPU3D active RAM pointer is invalid");
    if (gpu.LastStripPolygon &&
        !pointer_in_array(gpu.LastStripPolygon, gpu.PolygonRAM, 4096u,
                          sizeof(gpu.PolygonRAM[0])))
        return fail("savestate GPU3D strip pointer is invalid");
    for (const melonDS::Polygon& polygon : gpu.PolygonRAM) {
        if (polygon.NumVertices > 10u)
            return fail("savestate GPU3D polygon vertex count is invalid");
        for (uint32_t i = 0; i < polygon.NumVertices; ++i) {
            if (!pointer_in_array(polygon.Vertices[i], gpu.VertexRAM, 12288u,
                                  sizeof(gpu.VertexRAM[0])))
                return fail("savestate GPU3D vertex pointer is invalid");
        }
    }
    for (uint32_t i = 0; i < gpu.RenderNumPolygons; ++i) {
        if (!pointer_in_array(gpu.RenderPolygonRAM[i], gpu.PolygonRAM, 4096u,
                              sizeof(gpu.PolygonRAM[0])))
            return fail("savestate GPU3D render pointer is invalid");
    }
    return true;
}

// Internal-resolution (HD) multiplier for the accelerated renderer. 12x of a
// 448-wide adaptive raster is 5376x2304. Render targets grow quadratically;
// larger scales are elective and the native/default scale remains unchanged.
constexpr uint8_t kMaxInternalScale = 12u;
uint8_t g_internal_scale = 1u;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
bool g_compute_rendered_frame = false;
bool g_compute_readback_pending = false;
bool g_compute_frame_ready = false;
bool g_compute_display_deferred = false;
bool g_compute_shader_setup_failed = false;
bool g_compute_runtime_failed = false;
constexpr uint32_t kComputeMaxWidth = kNdsMaxAdaptiveWidth;
uint32_t g_compute_zero_line[kComputeMaxWidth] = {};
uint32_t g_compute_frame[kComputeMaxWidth * 192u] = {};
uint32_t g_compute_attr_frame[kComputeMaxWidth * 192u] = {};
uint32_t g_compute_scrolled_line[kComputeMaxWidth] = {};
uint32_t g_compute_scrolled_attr_line[kComputeMaxWidth] = {};

// ── Native 3D readback (see compute_submit_readback) ────────────────────
// ARB_buffer_storage is core in GL 4.4; the host context floor is 4.3 and
// the vendored glad loader is generated with no extensions, so both the
// entry point and the flag values are declared here and resolved through
// the host context at renderer start.
#ifndef GL_MAP_PERSISTENT_BIT
#define GL_MAP_PERSISTENT_BIT 0x0040
#endif
#ifndef GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT
#define GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT 0x00004000
#endif
typedef void (APIENTRYP NdsGlBufferStorageProc)(GLenum, GLsizeiptr,
                                                const void*, GLbitfield);

// Readback destination. Non-zero only when persistent mapping is available;
// otherwise the renderer's own PBO plus glMapBuffer is used and these stay
// empty. g_compute_pbo_map is a permanent CPU view of g_compute_pbo.
GLuint g_compute_pbo = 0;
const uint32_t* g_compute_pbo_map = nullptr;
size_t g_compute_pbo_bytes = 0;
// Completion of the queued pack, in both readback modes.
GLsync g_compute_fence = nullptr;
// Emitted once at renderer start so a field diagnostics bundle says which
// readback path produced its numbers.
const char* g_compute_readback_mode = "glMapBuffer";

void clear_compute_gl_errors() {
    while (glGetError() != GL_NO_ERROR) {}
}

bool compute_gl_stage_failed(const char* stage) {
    bool failed = false;
    for (GLenum error = glGetError(); error != GL_NO_ERROR;
         error = glGetError()) {
        std::fprintf(stderr, "[gpu3d] compute %s GL error: 0x%04X\n",
                     stage, static_cast<unsigned>(error));
        failed = true;
    }
    return failed;
}

bool compute_readback_overlap() {
    static const bool enabled = [] {
        const char* value = std::getenv("NDS_COMPUTE_READBACK_OVERLAP");
        if (!value || !*value || std::strcmp(value, "1") == 0) return true;
        if (std::strcmp(value, "0") == 0) return false;
        std::fprintf(stderr,
            "[gpu3d] invalid NDS_COMPUTE_READBACK_OVERLAP "
            "(expected 0/1); using default 1\n");
        return true;
    }();
    return enabled;
}

// Both readback modes carry a fence; dropping it is always safe because a
// dropped fence only means the next consume has nothing to wait on, and a
// consume only runs while a readback is pending.
void compute_drop_fence() {
    if (!g_compute_fence) return;
    glDeleteSync(g_compute_fence);
    g_compute_fence = nullptr;
}

bool compute_gl_has_extension(const char* name) {
    GLint count = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &count);
    for (GLint i = 0; i < count; ++i) {
        const char* extension = reinterpret_cast<const char*>(
            glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
        if (extension && std::strcmp(extension, name) == 0) return true;
    }
    return false;
}

// Requires a current context; every caller either owns one or has never
// created the objects being released.
void compute_readback_shutdown() {
    compute_drop_fence();
    if (g_compute_pbo) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, g_compute_pbo);
        if (g_compute_pbo_map) glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glDeleteBuffers(1, &g_compute_pbo);
    }
    g_compute_pbo = 0;
    g_compute_pbo_map = nullptr;
    g_compute_pbo_bytes = 0;
    g_compute_readback_mode = "glMapBuffer";
}

// A persistently mapped pixel-pack buffer removes the per-frame
// glMapBuffer/glUnmapBuffer round trip from the emu thread entirely: the CPU
// view is established once here, and the only per-frame synchronisation left
// is an explicit fence wait on the pack itself. Auto-detected, never a user
// knob -- implementations without ARB_buffer_storage keep the renderer's own
// PBO and the original map path, which produces byte-identical pixels.
void compute_readback_init(uint32_t render_width) {
    compute_readback_shutdown();
    const size_t bytes =
        static_cast<size_t>(render_width) * 192u * sizeof(uint32_t);
    auto buffer_storage = reinterpret_cast<NdsGlBufferStorageProc>(
        compute_gl_has_extension("GL_ARB_buffer_storage")
            ? nds_compute_host_gl_proc("glBufferStorage")
            : nullptr);
    if (!buffer_storage) return;
    clear_compute_gl_errors();
    // No GL_MAP_COHERENT_BIT: coherent storage is the write-combined path
    // meant for CPU->GPU streaming, and this buffer is read by the CPU. The
    // explicit GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT at submit is what makes
    // the pack visible through the mapping.
    const GLbitfield flags = GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT;
    glGenBuffers(1, &g_compute_pbo);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, g_compute_pbo);
    buffer_storage(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(bytes),
                   nullptr, flags);
    void* mapped = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0,
                                    static_cast<GLsizeiptr>(bytes), flags);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    g_compute_pbo_map = static_cast<const uint32_t*>(mapped);
    g_compute_pbo_bytes = bytes;
    if (!mapped || compute_gl_stage_failed("persistent readback buffer")) {
        compute_readback_shutdown();
        return;
    }
    g_compute_readback_mode = "persistent map";
}

void compute_readback_failed(const char* stage) {
    g_compute_rendered_frame = false;
    g_compute_readback_pending = false;
    g_compute_frame_ready = false;
    g_compute_display_deferred = false;
    if (!g_compute_runtime_failed) {
        std::fprintf(stderr, "[gpu3d] compute frame %s failed\n", stage);
        g_compute_runtime_failed = true;
    }
    scheduler_terminal_halt_all("compute frame render/readback failure");
}

void compute_submit_readback() {
    if (nds_cpu_render_on_worker()) {
        nds_cpu_render_main([] { compute_submit_readback(); }); return;
    }
    if (!g_compute_rendered_frame || g_compute_readback_pending) return;
    const auto start = profiling() ? ProfileClock::now()
                                   : ProfileClock::time_point{};
    auto& renderer = g_nds.GPU.GPU3D.GetCurrentRenderer();
    // Order the compute shader's image stores before queuing the low-resolution
    // texture copy into its pixel-pack buffer.
    glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
    if (g_compute_pbo_map) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, g_compute_pbo);
        glBindTexture(GL_TEXTURE_2D, nds_gpu3d_compute_output_texture());
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE,
                      nullptr);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        // Persistent, non-coherent mapping: the pack's writes only become
        // visible through the CPU view once this barrier has retired, and
        // the fence below is what tells us it has.
        glMemoryBarrier(GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT);
    } else {
        renderer.PrepareCaptureFrame();
    }
    // KICK THE GPU. Everything above -- the whole compute dispatch chain
    // RenderFrame just queued as well as this pack -- is still sitting in the
    // driver's client-side command buffer, and nothing in the rest of the
    // frame forces a flush before the readback is consumed at the next frame
    // boundary. Without this the GPU did not start the frame until the
    // consumer's glMapBuffer flushed it, so the emu thread paid the entire
    // render latency synchronously and the "overlap" window overlapped
    // nothing. The fence is created before the flush so the flush submits it
    // too, and it gives the consumer something to wait on that is not the
    // buffer object itself.
    compute_drop_fence();
    g_compute_fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    g_compute_rendered_frame = false;
    const bool failed =
        compute_gl_stage_failed("frame render/readback submit");
    if (profiling()) {
        profile_add(g_gpu3d_profile.compute_submit_ns, start);
        profile_add(g_gpu3d_profile.compute_sync_ns, start);
        ++g_gpu3d_profile.compute_submit_calls;
    }
    if (failed) {
        if (profiling()) ++g_gpu3d_profile.compute_sync_calls;
        compute_readback_failed("render/readback submit");
        return;
    }
    g_compute_readback_pending = true;
    g_headroom_readback_bytes+=uint64_t(g_nds.GPU.GPU3D.GetRenderWidth())*192u*4u;
}

// Publish the native display job while CPU simulation can still overlap it.
// Readback used to provide this kick implicitly; GPU-only presentation must
// not leave the whole raster command chain buffered until the final swap.
void compute_publish_display_frame() {
    if (!g_compute_rendered_frame) return;
    if (nds_gpu2d_survivors_enabled()) {
        // CPU layer production never consumes ordinary 3D pixels. Submit
        // early, then read back only when capture or an explicit observer asks.
        g_compute_display_deferred = false;
        glFlush();
        return;
    }
    if (nds_gpu2d_requires_3d_readback()) {
        if (compute_readback_overlap())
            compute_submit_readback();
    } else {
        glFlush();
    }
}

void compute_finish_readback() {
    if (nds_cpu_render_on_worker()) {
        nds_cpu_render_main([] { compute_finish_readback(); }); return;
    }
    if (!g_compute_readback_pending) return;
    // ALWAYS-ON: the frame-latency trace reads this stall in every build, so
    // it cannot live behind NDS_PROFILE_GPU. One clock pair per frame is free
    // next to the fence wait it brackets.
    const auto readback_start = ProfileClock::now();
    const auto start = profiling() ? readback_start
                                   : ProfileClock::time_point{};
    const size_t frame_bytes =
        static_cast<size_t>(g_nds.GPU.GPU3D.GetRenderWidth()) *
        192u * sizeof(uint32_t);
    // The pack was flushed at submit, so whatever is left here is only the
    // portion of the GPU's frame that did not fit in the ~48 scanlines of
    // guest emulation plus the present that separate the two points.
    bool valid = true;
    const void* mapped = nullptr;
    if (g_compute_pbo_map) {
        if (g_compute_fence) {
            // GL_SYNC_FLUSH_COMMANDS_BIT is redundant after the submit-side
            // glFlush and costs nothing; it keeps this correct if a future
            // caller ever submits without flushing.
            constexpr GLuint64 kReadbackTimeoutNs = 5ull * 1000000000ull;
            const GLenum status = glClientWaitSync(
                g_compute_fence, GL_SYNC_FLUSH_COMMANDS_BIT,
                kReadbackTimeoutNs);
            if (status == GL_WAIT_FAILED || status == GL_TIMEOUT_EXPIRED)
                valid = false;
        }
        if (valid && frame_bytes <= g_compute_pbo_bytes)
            mapped = g_compute_pbo_map;
        else
            valid = false;
    } else {
        // PrepareCaptureFrame left the renderer's PBO bound.
        mapped = glMapBuffer(GL_PIXEL_PACK_BUFFER, GL_READ_ONLY);
        valid = mapped != nullptr;
    }
    if (mapped) {
        // Single streaming pass. The readback surface is up to 448x192x4 and
        // is walked once per frame on the emu thread, so splitting it into a
        // memcpy followed by an in-place rewrite cost an extra read and an
        // extra write of the whole frame for no benefit: the polygon id the
        // attribute plane needs is derived from the same word the colour
        // plane keeps.
        const uint32_t* const src = static_cast<const uint32_t*>(mapped);
        const size_t pixel_count = frame_bytes / sizeof(uint32_t);
        for (size_t i = 0; i < pixel_count; ++i) {
            const uint32_t packed = src[i];
            const uint32_t polygon_id =
                ((packed >> 6) & 0x03u) |
                (((packed >> 14) & 0x03u) << 2) |
                (((packed >> 22) & 0x03u) << 4);
            g_compute_attr_frame[i] = polygon_id << 24;
            g_compute_frame[i] = packed & 0xFF3F3F3Fu;
        }
        if (!g_compute_pbo_map &&
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER) != GL_TRUE) valid = false;
    }
    compute_drop_fence();
    g_compute_readback_pending = false;
    const bool failed = compute_gl_stage_failed("frame readback map");
    profile_add(g_gpu3d_profile.compute_readback_ns, readback_start);
    ++g_gpu3d_profile.compute_readback_calls;
    if (profiling()) {
        profile_add(g_gpu3d_profile.compute_map_ns, start);
        profile_add(g_gpu3d_profile.compute_sync_ns, start);
        ++g_gpu3d_profile.compute_map_calls;
        ++g_gpu3d_profile.compute_sync_calls;
    }
    if (!valid || failed) {
        compute_readback_failed("readback map");
        return;
    }
    g_compute_frame_ready = true;
    g_compute_display_deferred = false;
}

#if !defined(NDS_USE_NATIVE_GL)
// Private qualification selector. The normal shader/renderer path is retained
// until the complete native-capture/display job is qualified per game.
bool compute_native_capture_first() {
    static const bool enabled = [] {
        const char* value = std::getenv("NDS_COMPUTE_NATIVE_CAPTURE_FIRST");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

bool compute_native_capture_required() {
    return compute_readback_overlap() && nds_gpu2d_requires_3d_readback();
}

void compute_native_capture_ready() {
    g_compute_rendered_frame = true;
    compute_submit_readback();
}
#endif
#endif

bool profiling() {
    static const bool enabled = std::getenv("NDS_PROFILE_GPU") != nullptr;
    return enabled;
}

void profile_add(uint64_t& dst, ProfileClock::time_point start) {
    dst += static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            ProfileClock::now() - start).count());
}

}  // namespace

// ── melonDS::NDS shim methods ───────────────────────────────────────────

namespace melonDS {

// NDS::SetIRQ is shared by every melonDS::NDS instance in this build (the
// GPU3D bridge's own g_nds above, and the Wi-Fi bridge's g_bridge->nds in
// wifi_net.cpp) since the method body touches no instance state. That
// makes this the single, uniform call site every Wi-Fi IRQ assertion
// passes through regardless of which NDS object raised it (Wifi::SetIRQ ->
// NDS.SetIRQ(1, IRQ_Wifi), Wifi.cpp:384-390) -- recording it here, rather
// than as a patch inside vendored Wifi.cpp, needs no vendored-file change
// at all. IRQ_Wifi (melonDS's real IRQ bit 24, NDS.h) is ARM7-only by
// construction (Wifi never raises any other IRQ number), so cpu is always
// 1 here for this event; recorded as `aux` for completeness rather than
// assumed by a reader.
void NDS::SetIRQ(u32 cpu, u32 irq) {
    if (irq == IRQ_Wifi) {
        net_ring_push(NDS_NET_EVENT_WIFI_IRQ, /*direction=host->guest*/1,
                       0, 0, nullptr, nullptr, 0, 0, 0, 0, 0,
                       /*aux=*/cpu);
    }
    nds_raise_irq(static_cast<int>(cpu), 1u << irq);
}

void NDS::ClearIRQ(u32 cpu, u32 irq) { nds_clear_irq(static_cast<int>(cpu), 1u << irq); }

void NDS::CheckDMAs(u32 cpu, u32 mode) { nds_dma_trigger(static_cast<int>(cpu), mode); }

void NDS::GXFIFOStall() { nds_gxfifo_set_stall(true); }

void NDS::GXFIFOUnstall() { nds_gxfifo_set_stall(false); }

// ── melonDS::GPU flat-VRAM coherence ────────────────────────────────────
// The runner has no per-write dirty tracking on the texture slots, so the
// coherence pass refreshes the whole flat view from the live VRAM mapping
// and derives the renderer's "textures changed" input by comparing bytes.

bool GPU::MakeVRAMFlat_TextureCoherent(
    NonStupidBitField<512*1024/VRAMDirtyGranularity>& dirty) noexcept {
    if (FrozenTextureViews) return false;
    const uint64_t gen = nds_vram_texture_generation();
    if (gen == g_texture_flat_gen) return false;
    g_texture_flat_gen = gen;
    static u8 fresh[512*1024];
    nds_vram_copy_texture(fresh);
    bool changed = false;
    for (size_t offset = 0; offset < sizeof fresh;
         offset += VRAMDirtyGranularity) {
        if (std::memcmp(fresh + offset, VRAMFlat_Texture + offset,
                        VRAMDirtyGranularity) == 0)
            continue;
        dirty[static_cast<u32>(offset / VRAMDirtyGranularity)] = true;
        std::memcpy(VRAMFlat_Texture + offset, fresh + offset,
                    VRAMDirtyGranularity);
        changed = true;
    }
#if defined(NDS_CAPTURE_VIEW_REUSE)
    if (changed) ++TextureViewVersion;
#endif
    return changed;
}

bool GPU::MakeVRAMFlat_TexPalCoherent(
    NonStupidBitField<128*1024/VRAMDirtyGranularity>& dirty) noexcept {
    if (FrozenTextureViews) return false;
    const uint64_t gen = nds_vram_texture_generation();
    if (gen == g_texpal_flat_gen) return false;
    g_texpal_flat_gen = gen;
    static u8 fresh[128*1024];
    nds_vram_copy_texpal(fresh);
    bool changed = false;
    for (size_t offset = 0; offset < sizeof fresh;
         offset += VRAMDirtyGranularity) {
        if (std::memcmp(fresh + offset, VRAMFlat_TexPal + offset,
                        VRAMDirtyGranularity) == 0)
            continue;
        dirty[static_cast<u32>(offset / VRAMDirtyGranularity)] = true;
        std::memcpy(VRAMFlat_TexPal + offset, fresh + offset,
                    VRAMDirtyGranularity);
        changed = true;
    }
#if defined(NDS_CAPTURE_VIEW_REUSE)
    if (changed) ++TexPalViewVersion;
#endif
    return changed;
}

}  // namespace melonDS

// ── melonDS::Platform shim ──────────────────────────────────────────────
// Real primitives for the vendored renderer's optional host worker thread.
// The runner selects this through SoftRenderer's public API; serve-mode
// parity runs remain single-threaded unless explicitly forced.

namespace melonDS::Platform {

void Log(LogLevel level, const char* fmt, ...) {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    // OpenGLSupport reports a cache miss at Error level even on the normal
    // successful uncached path. Latch only its real compiler/linker failures
    // so the runner can reject an unusable forced compute backend.
    if (level == Error &&
        (std::strstr(fmt, "OpenGL: failed to compile") != nullptr ||
         std::strstr(fmt, "OpenGL: failed to link") != nullptr ||
         std::strstr(fmt, "OpenGL: Cannot") != nullptr))
        g_compute_shader_setup_failed = true;
#endif
    if (level == Debug) {
        int remaining = g_log_budget.load(std::memory_order_relaxed);
        do {
            if (remaining <= 0) return;
        } while (!g_log_budget.compare_exchange_weak(
            remaining, remaining - 1, std::memory_order_relaxed,
            std::memory_order_relaxed));
    }
    std::fprintf(stderr, "[gpu3d] ");
    va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
}

struct Thread {
    std::thread t;
};

Thread* Thread_Create(std::function<void()> func) {
    // Wrapped so the 3D worker registers itself with the always-on host
    // sampler; the same reason as the 2D pool (host_profile.h).
    return new Thread{std::thread([f = std::move(func)]() mutable {
        NdsHostProfThreadScope hostprof_scope(NDS_HOSTPROF_ROLE_RENDER);
        f();
    })};
}

void Thread_Free(Thread* thread) { delete thread; }

void Thread_Wait(Thread* thread) {
    if (thread && thread->t.joinable()) thread->t.join();
}

struct Semaphore {
    std::mutex m;
    std::condition_variable cv;
    int count = 0;
};

Semaphore* Semaphore_Create() { return new Semaphore(); }

void Semaphore_Free(Semaphore* sema) { delete sema; }

void Semaphore_Reset(Semaphore* sema) {
    std::lock_guard<std::mutex> lock(sema->m);
    sema->count = 0;
}

void Semaphore_Wait(Semaphore* sema) {
    std::unique_lock<std::mutex> lock(sema->m);
    sema->cv.wait(lock, [sema] { return sema->count > 0; });
    --sema->count;
}

void Semaphore_Post(Semaphore* sema, int count) {
    std::lock_guard<std::mutex> lock(sema->m);
    sema->count += count;
    sema->cv.notify_all();
}

}  // namespace melonDS::Platform

// ── Runner-facing bridge API ────────────────────────────────────────────

void nds_gpu3d_set_threaded(bool threaded) {
    g_soft_threaded = threaded;
    auto* renderer = dynamic_cast<melonDS::SoftRenderer*>(
        &g_nds.GPU.GPU3D.GetCurrentRenderer());
    if (renderer) renderer->SetThreaded(threaded, g_nds.GPU);
}

void nds_gpu3d_use_soft_renderer(bool threaded) {
    g_soft_threaded = threaded;
    auto* renderer = dynamic_cast<melonDS::SoftRenderer*>(
        &g_nds.GPU.GPU3D.GetCurrentRenderer());
    if (!renderer) {
        auto replacement = std::make_unique<melonDS::SoftRenderer>();
        renderer = replacement.get();
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        // Release the readback objects while the outgoing accelerated
        // renderer's context is still the current one.
        compute_readback_shutdown();
#endif
        g_nds.GPU.GPU3D.SetCurrentRenderer(std::move(replacement));
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        g_compute_rendered_frame = false;
        g_compute_readback_pending = false;
        g_compute_frame_ready = false;
        g_compute_display_deferred = false;
#endif
    }
    renderer->SetThreaded(threaded, g_nds.GPU);
}

void nds_gpu3d_restore_soft_renderer() {
    nds_gpu3d_use_soft_renderer(g_soft_threaded);
}

NdsGpu3dRendererPolicy nds_gpu3d_renderer_policy() {
    const char* const value = std::getenv("NDS_3D_RENDERER");
    if (!value || !*value || std::strcmp(value, "auto") == 0)
        return NdsGpu3dRendererPolicy::Auto;
    if (std::strcmp(value, "soft") == 0)
        return NdsGpu3dRendererPolicy::Soft;
    // Existing launchers persist "compute" for their generic OpenGL choice.
    // Keep that public setting compatible with the selected accelerated build;
    // diagnostics always report the actual compiled backend.
    if (std::strcmp(value, "compute") == 0 ||
        std::strcmp(value, nds_gpu3d_compiled_accelerated_backend()) == 0)
        return NdsGpu3dRendererPolicy::Compute;
    return NdsGpu3dRendererPolicy::Invalid;
}

const char* nds_gpu3d_renderer_policy_name(
        NdsGpu3dRendererPolicy policy) {
    switch (policy) {
        case NdsGpu3dRendererPolicy::Auto: return "auto";
        case NdsGpu3dRendererPolicy::Soft: return "soft";
        case NdsGpu3dRendererPolicy::Compute: return nds_gpu3d_compiled_accelerated_backend();
        default: return "invalid";
    }
}

bool nds_gpu3d_has_native_geometry() {
#if defined(NDS_NATIVE_3D)
    return true;
#else
    return false;
#endif
}

bool nds_gpu3d_renderer_prefers_compute() {
    const NdsGpu3dRendererPolicy policy = nds_gpu3d_renderer_policy();
    return policy != NdsGpu3dRendererPolicy::Soft &&
           policy != NdsGpu3dRendererPolicy::Invalid &&
           nds_gpu3d_compute_renderer_built();
}

bool nds_gpu3d_renderer_requires_compute() {
    return nds_gpu3d_renderer_policy() ==
           NdsGpu3dRendererPolicy::Compute;
}

bool nds_gpu3d_compute_renderer_built() {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    return true;
#else
    return false;
#endif
}

const char* nds_gpu3d_compiled_accelerated_backend() {
#if defined(NDS_USE_NATIVE_GL)
    return "native-gl";
#else
    return "compute";
#endif
}

bool nds_gpu3d_compute_runtime_failed() {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    return g_compute_runtime_failed;
#else
    return false;
#endif
}

uint32_t nds_gpu3d_compute_output_texture() {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    auto* renderer = dynamic_cast<NdsAcceleratedRenderer*>(
        &g_nds.GPU.GPU3D.GetCurrentRenderer());
    return renderer ? renderer->GetLowResTexture() : 0u;
#else
    return 0u;
#endif
}

bool nds_gpu3d_set_internal_scale(uint8_t scale) {
    if (scale < 1u || scale > kMaxInternalScale) return false;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    // The scale is baked into every compute shader and sizes every
    // framebuffer, so it cannot change under a live renderer.
    if (dynamic_cast<NdsAcceleratedRenderer*>(
            &g_nds.GPU.GPU3D.GetCurrentRenderer()) != nullptr)
        return false;
#endif
    g_internal_scale = scale;
    return true;
}

uint8_t nds_gpu3d_internal_scale() {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    auto* renderer = dynamic_cast<NdsAcceleratedRenderer*>(
        &g_nds.GPU.GPU3D.GetCurrentRenderer());
    // Report what is actually rendering, not what was requested, so a
    // presenter can never sample a hi-res surface that does not exist.
    if (renderer)
        return static_cast<uint8_t>(renderer->GetScaleFactor());
    return 1u;
#else
    return 1u;
#endif
}

bool nds_gpu3d_display_visible() {
    const auto& gpu=g_nds.GPU.GPU3D;
    return gpu.RenderingEnabled&&!gpu.AbortFrame;
}

uint32_t nds_gpu3d_compute_output_texture_hires() {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    auto* renderer = dynamic_cast<NdsAcceleratedRenderer*>(
        &g_nds.GPU.GPU3D.GetCurrentRenderer());
    if (!renderer || renderer->GetScaleFactor() <= 1) return 0u;
    return renderer->GetHiResTexture();
#else
    return 0u;
#endif
}

bool nds_gpu3d_use_compute_renderer() {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    std::fprintf(stderr,"[gpu3d] accelerated backend: %s\n", nds_gpu3d_compiled_accelerated_backend());
    g_compute_shader_setup_failed = false;
    g_compute_runtime_failed = false;
    clear_compute_gl_errors();
    const uint32_t render_width = g_nds.GPU.GPU3D.GetRenderWidth();
    // Native GL rasterization accepts every even width, including fixed16:9
    // (342). Only the compute renderer's coarse tile grid requires64 pixels.
#if defined(NDS_USE_NATIVE_GL)
    const bool aligned_width = (render_width & 1u) == 0u;
#else
    const bool aligned_width = (render_width % 64u) == 0u;
#endif
    if (render_width < 256u || render_width > kComputeMaxWidth ||
        !aligned_width) {
        std::fprintf(stderr,
                     "[gpu3d] compute render width %u is unsupported\n",
                     render_width);
        return false;
    }
    auto renderer = NdsAcceleratedRenderer::New();
    if (!renderer || compute_gl_stage_failed("initialization")) return false;
#if defined(NDS_USE_NATIVE_GL)
    const bool depth_barrier = renderer->SetTextureBarrier(
        reinterpret_cast<melonDS::GLRenderer::TextureBarrierProc>(
            nds_compute_host_gl_proc("glTextureBarrier")));
    std::fprintf(stderr, "[gpu3d] depth equality: %s\n",
                 depth_barrier ? "texture barrier" : "bounded image copy");
#endif
#if !defined(NDS_USE_NATIVE_GL)
    if (compute_native_capture_first()) {
        renderer->SetNativeCaptureCallbacks(compute_native_capture_required,
                                            compute_native_capture_ready);
        std::fprintf(stderr,
            "[gpu3d] native capture before enhanced display: private qualification\n");
    }
#endif
    // Width is a shader constant and determines every framebuffer/PBO
    // allocation. Establish it before settings allocate or compile anything.
    renderer->SetRenderWidth(render_width);
    // Internal-resolution scaling multiplies sample density only. The native
    // readback surface this bridge maps every frame is still RenderWidth x
    // 192 (the final pass point-samples it out of the scaled raster), so the
    // faithful 2D compositor and display capture see byte-identical input at
    // scale 1. Higher internal-resolution modes use melonDS's sub-native
    // vertex coordinates so the extra samples reduce polygon/texture wobble
    // rather than merely magnifying the native integer grid.
    renderer->SetRenderSettings(
        static_cast<int>(g_internal_scale), g_internal_scale > 1u);
    if (compute_gl_stage_failed("render settings")) return false;
    if (g_internal_scale > 1u)
        std::fprintf(stderr,
                     "[gpu3d] internal resolution %ux (%ux%u 3D raster)\n",
                     static_cast<unsigned>(g_internal_scale),
                     render_width * g_internal_scale,
                     192u * g_internal_scale);
    while (renderer->NeedsShaderCompile()) {
        int current = 0;
        int count = 0;
        renderer->ShaderCompileStep(current, count);
        std::fprintf(stderr, "[gpu3d] compute shader %d/%d\r",
                     current + 1, count);
        if (g_compute_shader_setup_failed ||
            compute_gl_stage_failed("shader setup")) {
            std::fprintf(stderr,
                         "[gpu3d] compute shader setup failed at %d/%d\n",
                         current + 1, count);
            return false;
        }
    }
    std::fprintf(stderr, "[gpu3d] %s shaders ready\n",
                 nds_gpu3d_compiled_accelerated_backend());
    std::fprintf(stderr, "[gpu3d] compute readback overlap: %s\n",
                 compute_readback_overlap() ? "on" : "off");
    g_nds.GPU.GPU3D.SetCurrentRenderer(std::move(renderer));
    compute_readback_init(render_width);
    std::fprintf(stderr, "[gpu3d] compute readback buffer: %s\n",
                 g_compute_readback_mode);
    g_compute_rendered_frame = false;
    g_compute_readback_pending = false;
    g_compute_frame_ready = false;
    g_compute_display_deferred = false;
    return true;
#else
    return false;
#endif
}

void nds_gpu3d_headroom_counters(NdsHeadroomGpuCounters& out) {
    out={};out.readback_bytes=g_headroom_readback_bytes;
#if defined(NDS_NATIVE_3D)
    const auto& c=g_native_3d.Counters();out.commands=c.commands;out.swaps=c.swaps;
#endif
}
bool nds_gpu3d_capture_copy_counts(uint64_t* texture, uint64_t* palette) {
#if defined(NDS_USE_NATIVE_GL)
    *texture = g_capture_reference.TextureBytesCopied();
    *palette = g_capture_reference.PaletteBytesCopied();
    return g_capture_reference.HasFrame();
#else
    *texture = *palette = 0;
    return false;
#endif
}

void nds_gpu3d_profile(NdsGpu3dProfile* out) {
    if (out) *out = g_gpu3d_profile;
}

void nds_gpu3d_debug_history_reset() {
    g_gx_run_trace_count = 0;
    g_gx_write_trace_count = 0;
    g_gpu3d_profile = {};
}

void nds_gpu3d_state(NdsGxStateSnapshot* out) {
    if (!out) return;
    auto& g3 = g_nds.GPU.GPU3D;
    *out = {
        g3.GeometryEnabled ? 1u : 0u,
        g3.RenderingEnabled ? 1u : 0u,
        g3.GXStat,
        g3.CycleCount,
        g3.CmdFIFO.Level(),
        g3.CmdPIPE.Level(),
        g3.NumPolygons,
        g3.NumVertices,
        g3.FlushRequest,
        g3.NumCommands,
        g3.CurCommand,
        g3.ParamCount,
        g3.TotalParams,
        {g3.Viewport[0], g3.Viewport[1], g3.Viewport[2], g3.Viewport[3],
         g3.Viewport[4], g3.Viewport[5]},
        g3.GetRenderWidth(),
        g3.GetGuestWideProjection() ? 1u : 0u,
    };
}

uint32_t nds_gpu3d_render_polygon_count() {
    return g_nds.GPU.GPU3D.RenderNumPolygons;
}

bool nds_gpu3d_render_polygon(uint32_t index,
                              NdsGpu3dPolygonSnapshot* out) {
    if (!out || index >= g_nds.GPU.GPU3D.RenderNumPolygons)
        return false;
    const melonDS::Polygon* const polygon =
        g_nds.GPU.GPU3D.RenderPolygonRAM[index];
    if (!polygon || polygon->NumVertices == 0u)
        return false;
    const ptrdiff_t absolute_index =
        polygon - g_nds.GPU.GPU3D.PolygonRAM;
    out->submission_index =
        static_cast<uint32_t>(absolute_index) & 0x7FFu;
    out->vertex_count = polygon->NumVertices;
    out->attr = polygon->Attr;
    out->tex_param = polygon->TexParam;
    out->tex_palette = polygon->TexPalette;
    out->min_x = 0x7FFFFFFF;
    out->max_x = -0x7FFFFFFF;
    out->min_y = 0x7FFFFFFF;
    out->max_y = -0x7FFFFFFF;
    out->min_z = 0xFFFFFFFFu;
    out->max_z = 0u;
    out->min_s = out->min_t = 0x7FFFFFFF;
    out->max_s = out->max_t = -0x7FFFFFFF;
    for (uint32_t vertex = 0; vertex < polygon->NumVertices; ++vertex) {
        const melonDS::Vertex& v = *polygon->Vertices[vertex];
        out->min_s = std::min<int32_t>(out->min_s, v.TexCoords[0]);
        out->max_s = std::max<int32_t>(out->max_s, v.TexCoords[0]);
        out->min_t = std::min<int32_t>(out->min_t, v.TexCoords[1]);
        out->max_t = std::max<int32_t>(out->max_t, v.TexCoords[1]);
        out->min_x = std::min(out->min_x,
                              polygon->Vertices[vertex]->FinalPosition[0]);
        out->max_x = std::max(out->max_x,
                              polygon->Vertices[vertex]->FinalPosition[0]);
        out->min_y = std::min(out->min_y,
                              polygon->Vertices[vertex]->FinalPosition[1]);
        out->max_y = std::max(out->max_y,
                              polygon->Vertices[vertex]->FinalPosition[1]);
        const uint32_t z =
            static_cast<uint32_t>(polygon->FinalZ[vertex]);
        out->min_z = std::min(out->min_z, z);
        out->max_z = std::max(out->max_z, z);
    }
    return true;
}

uint64_t nds_gpu3d_write_trace_count() { return g_gx_write_trace_count; }

bool nds_gpu3d_write_trace_get(uint64_t count, NdsGxWriteTraceEntry* out) {
    if (!out || count == 0) return false;
    const NdsGxWriteTraceEntry& e =
        g_gx_write_trace[(count - 1) % kGxWriteTraceSize];
    if (e.count != count) return false;
    *out = e;
    return true;
}

uint64_t nds_gpu3d_run_trace_count() { return g_gx_run_trace_count; }

bool nds_gpu3d_run_trace_get(uint64_t count, NdsGxRunTraceEntry* out) {
    if (!out || count == 0) return false;
    const NdsGxRunTraceEntry& e = g_gx_run_trace[(count - 1) % kGxRunTraceSize];
    if (e.count != count) return false;
    *out = e;
    return true;
}

bool gpu3d_savestate_export(NdsGpu3dSaveState* out, std::string* error) {
    if (!out) return false;
    // GPU3D::DoSavestate waits for the software render thread before walking
    // its pointer-rich geometry graph. The compute path has no CPU worker but
    // can have an asynchronous readback; finish it before taking the device
    // snapshot so no host command references state being replaced.
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    if (g_compute_readback_pending) compute_finish_readback();
    if (g_nds.GPU.GPU3D.IsRendererAccelerated()) glFinish();
#endif
    melonDS::Savestate state;
    if (state.Error) {
        if (error) *error = "failed to allocate GPU3D savestate buffer";
        return false;
    }
    g_nds.GPU.GPU3D.DoSavestate(&state);
    state.Finish();
    if (state.Error || state.Length() == 0u) {
        if (error) *error = "failed to serialize GPU3D device state";
        return false;
    }
    const uint8_t* begin = static_cast<const uint8_t*>(state.Buffer());
    out->device.assign(begin, begin + state.Length());
#if defined(NDS_NATIVE_3D)
    out->native_geometry = g_native_3d.Save();
#else
    out->native_geometry.clear();
#endif
    out->arm9_timestamp = g_nds.ARM9Timestamp;
    return true;
}

bool gpu3d_savestate_validate(const NdsGpu3dSaveState& in,
                              std::string* error) {
#if defined(NDS_NATIVE_3D)
    nds_native_3d::Service native;
    if (!native.Load(in.native_geometry, error)) return false;
#else
    if (!in.native_geometry.empty()) {
        if (error) *error = "native geometry state requires its matching build";
        return false;
    }
#endif
    if (in.device.size() < 32u || in.device.size() > 32u * 1024u * 1024u) {
        if (error) *error = "savestate GPU3D payload size is invalid";
        return false;
    }
    auto read_le32 = [&](size_t offset) {
        return static_cast<uint32_t>(in.device[offset]) |
            (static_cast<uint32_t>(in.device[offset + 1]) << 8u) |
            (static_cast<uint32_t>(in.device[offset + 2]) << 16u) |
            (static_cast<uint32_t>(in.device[offset + 3]) << 24u);
    };
    // This bridge writes exactly one version-12 vendored section. Pin that
    // ownership before invoking melonDS's generic section finder, whose
    // compatibility behavior otherwise permits unrelated/reordered sections.
    const uint16_t major = static_cast<uint16_t>(in.device[4]) |
        (static_cast<uint16_t>(in.device[5]) << 8u);
    const uint16_t minor = static_cast<uint16_t>(in.device[6]) |
        (static_cast<uint16_t>(in.device[7]) << 8u);
    if (std::memcmp(in.device.data(), "MELN", 4u) != 0 || major != 12u ||
        minor > 2u || read_le32(8u) != in.device.size() ||
        std::memcmp(in.device.data() + 16u, "GP3D", 4u) != 0 ||
        read_le32(20u) != in.device.size() - 16u) {
        if (error) *error = "savestate GPU3D section envelope is invalid";
        return false;
    }
    // Decode into a detached device first. This both validates the vendored
    // stream header/sections and reconstructs pointer indices without
    // touching the live renderer. The top-level section CRC rejects corrupt
    // bytes before this parser runs.
    auto candidate = std::make_unique<melonDS::NDS>();
    melonDS::Savestate state(const_cast<uint8_t*>(in.device.data()),
                             static_cast<melonDS::u32>(in.device.size()),
                             false);
    if (state.Error) {
        if (error) *error = "savestate GPU3D stream is invalid";
        return false;
    }
    candidate->GPU.GPU3D.DoSavestate(&state);
    if (state.Error) {
        if (error) *error = "savestate GPU3D section is corrupt";
        return false;
    }
    return validate_gpu3d_device(candidate->GPU.GPU3D, error);
}

bool gpu3d_savestate_import(const NdsGpu3dSaveState& in,
                            std::string* error) {
    if (!gpu3d_savestate_validate(in, error)) return false;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    nds_survivor_host_invalidate();
#endif
#if defined(NDS_MKDS_MODEL_HLE)
    mkds_model::clear_cache();
#endif
#if defined(NDS_USE_NATIVE_GL)
    g_capture_reference.Reset();
#endif
#if defined(NDS_GX_COMMAND_CACHE)
    g_command_cache.clear(); // restored RAM can reuse old generation numbers
#endif
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    if (g_compute_readback_pending) compute_finish_readback();
    if (g_nds.GPU.GPU3D.IsRendererAccelerated()) glFinish();
#endif
    melonDS::Savestate state(const_cast<uint8_t*>(in.device.data()),
                             static_cast<melonDS::u32>(in.device.size()),
                             false);
    g_nds.GPU.GPU3D.DoSavestate(&state);
    if (state.Error || !validate_gpu3d_device(g_nds.GPU.GPU3D, error)) {
        if (state.Error && error) *error = "failed to apply GPU3D device state";
        return false;
    }
    g_nds.ARM9Timestamp = in.arm9_timestamp;
#if defined(NDS_NATIVE_3D)
    if (!g_native_3d.Load(in.native_geometry, error)) return false;
    native_3d_resume_presentation();
#endif

    // Flat VRAM, texture cache entries, framebuffers and every GL object are
    // host products. Invalidate them and rebuild the current raster from the
    // restored render list; never persist handles, PBO fences, or pointers.
    g_texture_flat_gen = 0;
    g_texpal_flat_gen = 0;
    std::memset(g_nds.GPU.VRAMFlat_Texture, 0,
                sizeof g_nds.GPU.VRAMFlat_Texture);
    std::memset(g_nds.GPU.VRAMFlat_TexPal, 0,
                sizeof g_nds.GPU.VRAMFlat_TexPal);
    auto& gpu = g_nds.GPU.GPU3D;
    gpu.GetCurrentRenderer().Reset(g_nds.GPU);
    gpu.RenderFrameIdentical = false;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    g_compute_rendered_frame = false;
    g_compute_readback_pending = false;
    g_compute_frame_ready = false;
    g_compute_display_deferred = false;
    std::memset(g_compute_frame, 0, sizeof g_compute_frame);
    std::memset(g_compute_attr_frame, 0, sizeof g_compute_attr_frame);
#endif
    if (!gpu.AbortFrame) {
        gpu.GetCurrentRenderer().RenderFrame(g_nds.GPU);
#if defined(NDS_USE_NATIVE_GL)
        latch_capture_reference();
#endif
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        if (gpu.IsRendererAccelerated()) {
            // A native-first job may already own the pack/fence. Never submit
            // it again after completing that readback during restore.
            if (!g_compute_readback_pending) g_compute_rendered_frame = true;
            compute_submit_readback();
            compute_finish_readback();
            if (g_compute_runtime_failed) {
                if (error) *error =
                    "failed to rebuild compute renderer after savestate load";
                return false;
            }
        }
#endif
    }
    return true;
}

void nds_gpu3d_reset() {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    nds_survivor_host_invalidate();
#endif
#if defined(NDS_MKDS_MODEL_HLE)
    mkds_model::clear_cache();
#endif
#if defined(NDS_NATIVE_3D)
    g_native_3d.Reset();
    g_native_3d.SetPresentation(g_nds.GPU.GPU3D.GetRenderWidth(), g_nds.GPU.GPU3D.GetGuestWideProjection());
#endif
#if defined(NDS_USE_NATIVE_GL)
    g_capture_reference.Reset();
#endif
#if defined(NDS_GX_COMMAND_CACHE)
    g_command_cache.clear();
#endif
    g_nds.ARM9Timestamp = 0;
    g_nds.ARM9ClockShift = NDS_ARM9_CLOCK_SHIFT;
    g_nds.GPU.GPU3D.Reset();
#if defined(NDS_GX_COMMAND_CACHE)
    g_nds.GPU.GPU3D.NativeProjectionCache.enabled = true;
#endif
    // Match the retail/melonDS POWCNT1 reset value 0x820F.
    g_nds.GPU.GPU3D.SetEnabled(true, true);
    std::memset(g_nds.GPU.VRAMFlat_Texture, 0, sizeof g_nds.GPU.VRAMFlat_Texture);
    std::memset(g_nds.GPU.VRAMFlat_TexPal, 0, sizeof g_nds.GPU.VRAMFlat_TexPal);
    g_texture_flat_gen = 0;
    g_texpal_flat_gen = 0;
    std::memset(g_gx_run_trace, 0, sizeof g_gx_run_trace);
    g_gx_run_trace_count = 0;
    std::memset(g_gx_write_trace, 0, sizeof g_gx_write_trace);
    g_gx_write_trace_count = 0;
    g_gpu3d_profile = NdsGpu3dProfile{};
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    g_compute_rendered_frame = false;
    g_compute_readback_pending = false;
    g_compute_frame_ready = false;
    g_compute_display_deferred = false;
#endif
    nds_gxfifo_set_stall(false);
}

bool nds_gpu3d_reg_addr(uint32_t addr) {
    return (addr >= 0x04000060u && addr < 0x04000064u) ||
           (addr >= 0x04000320u && addr < 0x040006A4u);
}

#if defined(NDS_NATIVE_3D)
void nds_gpu3d_native_operation(uint8_t command, std::span<const uint32_t> parameters) {
    if (g_nds.GPU.GPU3D.GeometryEnabled) g_native_3d.Operation(command, parameters);
}
void nds_gpu3d_native_mesh(const nds_native_3d::Mesh& mesh) {
    if (g_nds.GPU.GPU3D.GeometryEnabled) g_native_3d.DrawMesh(mesh);
}
#endif

uint32_t nds_gpu3d_read(uint32_t addr, uint32_t width) {
#if defined(NDS_NATIVE_3D)
    if (addr >= 0x04000060u && addr < 0x04000064u) {
        const uint32_t value = (g_nds.GPU.GPU3D.Read32(0x04000060u) |
            g_native_3d.Read(0x04000060u)) >> ((addr & 3u) * 8);
        native_3d_irq();
        return width == 1 ? value & 255 : width == 2 ? value & 65535 : value;
    }
    if (addr >= 0x04000600u && addr < 0x040006A4u && addr != 0x04000610u) {
        NdsEmuScope region(NDS_EMU_GEOM);
        const uint32_t aligned = addr & ~3u;
        uint32_t value = g_native_3d.Read(aligned);
        native_3d_irq();
        value >>= (addr & 3u) * 8;
        return width == 1 ? value & 255 : width == 2 ? value & 65535 : value;
    }
#endif
    // melonDS ARM9Timestamp is live during ARM9.Execute, and GXSTAT reads
    // sync the engine to it (GPU3D::Read32 case 0x600 calls Run()). These
    // register accesses only ever come from the ARM9's own slice, where
    // g_runtime_cycles is that live timestamp. A stale value here makes the
    // engine's busy bit linger a round longer than melonDS and desyncs
    // guest poll loops (found via the gx_run/gx_write ring diff, SM64DS
    // 3D init at insn9=55.8M).
    g_nds.ARM9Timestamp = g_runtime_cycles;
    switch (width) {
        case 1:  return g_nds.GPU.GPU3D.Read8(addr);
        case 2:  return g_nds.GPU.GPU3D.Read16(addr);
        default: return g_nds.GPU.GPU3D.Read32(addr);
    }
}

void nds_gpu3d_write(uint32_t addr, uint32_t value, uint32_t width) {
    if (addr == 0x04000440u && width == 4u && value == 0u)
        nds_title_patches_projection_begin();
#if defined(NDS_NATIVE_3D)
    if (addr >= 0x04000060u && addr < 0x04000064u)
        g_native_3d.AcknowledgeDisplay(value << ((addr & 3u) * 8));
    if (addr >= 0x04000400u && addr < 0x04000600u) {
        if (g_nds.GPU.GPU3D.GeometryEnabled && width == 4u) {
            if (addr < 0x04000440u) g_native_3d.Packed(value);
            else g_native_3d.Direct(static_cast<uint8_t>((addr - 0x04000400u) / 4), value);
            if (addr >= 0x04000540u) {
                NdsEmuScope region(NDS_EMU_GEOM);
                g_native_3d.Flush(); native_3d_irq();
            }
        }
        return;
    }
    if ((addr & ~3u) == 0x04000600u) {
        const unsigned shift = (addr & 3u) * 8;
        const uint32_t mask = width == 4 ? ~0u : width == 2 ? 65535u : 255u;
        g_native_3d.AcknowledgeStatus(value << shift, mask << shift);
        g_native_3d.Flush(); native_3d_irq();
        return;
    }
#endif
    // Keep the engine's view of ARM9 time live for mid-slice writes too
    // (GXFIFO stall/IRQ/DMA decisions inside the vendored write paths).
    g_nds.ARM9Timestamp = g_runtime_cycles;
    auto& g3 = g_nds.GPU.GPU3D;
    ++g_gx_write_trace_count;
    NdsGxWriteTraceEntry& e =
        g_gx_write_trace[(g_gx_write_trace_count - 1) % kGxWriteTraceSize];
    e = {
        g_gx_write_trace_count, g_runtime_cycles, addr, value, width * 8u,
        g3.GeometryEnabled ? 1u : 0u, g3.GXStat, g3.CmdPIPE.Level(),
        0u, 0u,
    };
    switch (width) {
        case 1:  g3.Write8(addr, static_cast<melonDS::u8>(value)); break;
        case 2:  g3.Write16(addr, static_cast<melonDS::u16>(value)); break;
        default: g3.Write32(addr, value); break;
    }
    e.gxstat_after = g3.GXStat;
    e.pipe_after = g3.CmdPIPE.Level();
}

uint32_t nds_gpu3d_command_batch(uint32_t source, uint32_t words,
                               uint32_t offset, uint32_t count, bool stop_on_stall) {
#if defined(NDS_NATIVE_3D)
    if (g_nds.GPU.GPU3D.GeometryEnabled) {
        const uint8_t* data = g_busf_main.data + (source & g_busf_main.mask) + offset * 4u;
        // DMA ingress consumes one complete host job, with no FIFO request
        // quotas, command-cycle debt or repeated geometry-engine runs.
        g_native_3d.Job(std::span<const uint32_t>(reinterpret_cast<const uint32_t*>(data), count));
        NdsEmuScope region(NDS_EMU_GEOM);
        g_native_3d.Flush(); native_3d_irq();
    }
    return count;
#elif defined(NDS_GX_COMMAND_CACHE)
    using namespace melonDS::CommandBatch;
    if (!count) return 0;
    auto& gpu = g_nds.GPU.GPU3D;
    g_nds.ARM9Timestamp = g_runtime_cycles;
    if (!gpu.GeometryEnabled) return count;
    const uint32_t base = source & g_busf_main.mask;
    State live{gpu.CurCommand, gpu.NumCommands, gpu.ParamCount, gpu.TotalParams};
    const Word* cached = g_command_cache.get(base, words, offset, count,
        g_busf_main.data, g_busf_main.gen, live, gpu.CommandParamCounts());
    uint32_t consumed = 0;
    do {
        const uint32_t value = load(g_busf_main.data + base + (offset + consumed) * 4u);
        const Word decoded = cached ? cached[consumed] : decode(live, value, gpu.CommandParamCounts());
        gpu.WriteDecodedGXFIFO(value, decoded.commands.data(), decoded.count);
        live = decoded.after;
        ++consumed;
        if (stop_on_stall && nds_gxfifo_stalled()) break;
    } while (consumed < count);
    gpu.CurCommand = live.command; gpu.NumCommands = live.count;
    gpu.ParamCount = live.param; gpu.TotalParams = live.total;
    return consumed;
#else
    (void)source; (void)words; (void)offset; (void)count; (void)stop_on_stall;
    return 0;
#endif
}

const char* nds_gpu3d_command_batch_json() {
#if defined(NDS_NATIVE_3D)
    static char text[512];
    const auto& c = g_native_3d.Counters();
    std::snprintf(text, sizeof(text),
        "{\"service\":\"native-frame\",\"words\":%llu,\"commands\":%llu,\"jobs\":%llu,\"vertices\":%llu,\"polygons\":%llu,\"reads\":%llu,\"swaps\":%llu,\"overflows\":%llu,\"cache_hits\":%llu,\"cache_builds\":%llu,\"reused_words\":%llu,\"native_packets\":%llu}",
        (unsigned long long)c.input_words, (unsigned long long)c.commands,
        (unsigned long long)c.jobs, (unsigned long long)c.vertices,
        (unsigned long long)c.polygons, (unsigned long long)c.read_barriers,
        (unsigned long long)c.swaps, (unsigned long long)c.overflows,
        (unsigned long long)c.cache_hits, (unsigned long long)c.cache_builds,
        (unsigned long long)c.reused_words, (unsigned long long)c.native_packets);
    return text;
#elif defined(NDS_GX_COMMAND_CACHE)
    static char text[384];
    const auto c = g_command_cache.statistics;
    const auto p = g_nds.GPU.GPU3D.NativeProjectionCache.statistics;
    std::snprintf(text, sizeof(text),
        "{\"hits\":%llu,\"builds\":%llu,\"invalidations\":%llu,\"decoded_words\":%llu,\"reused_words\":%llu,\"projection_hits\":%llu,\"projection_misses\":%llu}",
        (unsigned long long)c.hits, (unsigned long long)c.builds,
        (unsigned long long)c.invalidations, (unsigned long long)c.decoded_words,
        (unsigned long long)c.reused_words,
        (unsigned long long)p.hits, (unsigned long long)p.misses);
    return text;
#else
    return "{}";
#endif
}

void nds_gpu3d_set_power(uint16_t powcnt1) {
    if (nds_cpu_render_on_worker()) {
        nds_cpu_render_main([=] { nds_gpu3d_set_power(powcnt1); }); return;
    }
    g_nds.GPU.GPU3D.SetEnabled((powcnt1 & (1u << 3)) != 0,
                               (powcnt1 & (1u << 2)) != 0);
}

void nds_gpu3d_run(unsigned long long arm9_cycles) {
#if defined(NDS_NATIVE_3D)
    // Geometry runs at actual observation/job boundaries, never in lockstep.
    (void)arm9_cycles;
#else
    g_nds.ARM9Timestamp = arm9_cycles;
    auto& g3 = g_nds.GPU.GPU3D;
    const uint32_t stat_before = g3.GXStat;
    const int32_t cc_before = g3.CycleCount;
    // CPU-SIDE GEOMETRY ENGINE. Called once per scheduler round (~600k/s), so
    // an unconditional region would cost two tick reads per round for a bucket
    // that is usually zero. Instead the predicate replicates GPU3D::Run's own
    // early-out (GPU3D.cpp:2407-2414) from the bridge, which is the same idea
    // as placing a region past a callee's early-out -- here the callee's guard
    // is not reachable from outside, so it is mirrored.
    //
    // EXACT, not round-sampled: a command drain is rare per round but does
    // per-vertex 64-bit matrix transforms, per-vertex lighting, backface
    // culling and Sutherland-Hodgman clipping when it fires
    // (ExecuteCommand -> SubmitVertex / SubmitPolygon / CalculateLighting),
    // which is precisely the heavy-tailed shape a round sampler mis-estimates.
    //
    // This bucket is why the module exists: MPH's dip frames correlate with
    // ARM9 dispatch volume, and geometry submission is what a busy game frame
    // does more of. It was previously inside scheduler_arm9_ns with no way to
    // separate it from guest instruction execution.
    const bool geometry_work =
        g3.GeometryEnabled && !g3.FlushRequest &&
        (!g3.CmdPIPE.IsEmpty() || (g3.GXStat & (1u << 27)) != 0u);
    {
    NdsEmuScopeIf emu_region(NDS_EMU_GEOM, geometry_work);
    g3.Run();
    }
    ++g_gx_run_trace_count;
    g_gx_run_trace[(g_gx_run_trace_count - 1) % kGxRunTraceSize] = {
        g_gx_run_trace_count, arm9_cycles,
        stat_before, g3.GXStat, cc_before, g3.CycleCount,
    };
#endif
}

int32_t nds_gpu3d_cycles_to_run() {
#if defined(NDS_NATIVE_3D)
    return 0;
#else
    return g_nds.GPU.GPU3D.CyclesToRunFor();
#endif
}

void nds_gpu3d_check_fifo_dma() {
#if defined(NDS_NATIVE_3D)
    nds_dma_trigger(0, 7u);
#else
    g_nds.GPU.GPU3D.CheckFIFODMA();
#endif
}

void nds_gpu3d_check_fifo_irq() {
#if defined(NDS_NATIVE_3D)
    g_native_3d.Flush();
    native_3d_irq();
#else
    g_nds.GPU.GPU3D.CheckFIFOIRQ();
#endif
}

void nds_gpu3d_vcount144() {
    if (nds_cpu_render_on_worker()) {
        nds_cpu_render_main([] { nds_gpu3d_vcount144(); }); return;
    }
    // 3D frame boundary reached from the display tick. EXACT: three calls a
    // frame, each potentially a full renderer barrier, so sampling them at
    // 1-in-N would be a lottery ticket on a ~1 ms cost.
    NdsEmuScope emu_region(NDS_EMU_GPU3D_FRAME);
    if (!profiling()) {
        g_nds.GPU.GPU3D.VCount144(g_nds.GPU);
        return;
    }
    const auto start = ProfileClock::now();
    g_nds.GPU.GPU3D.VCount144(g_nds.GPU);
    profile_add(g_gpu3d_profile.vcount144_ns, start);
    ++g_gpu3d_profile.vcount144_calls;
}

void nds_gpu3d_vblank() {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    // Pair the just-completed CPU rows with the image they observed, before
    // geometry swap and VCount215 can render the next 3D image over it.
    nds_survivor_host_capture();
#endif
#if defined(NDS_NATIVE_3D)
    NdsEmuScope region(NDS_EMU_GEOM);
    if (g_native_3d.VBlank()) native_3d_latch();
    native_3d_irq();
#else
    g_nds.GPU.GPU3D.VBlank();
#endif
}

#if defined(NDS_ENABLE_VISUAL_REMIX)
namespace {
bool g_depth_view = false;
nds_remix::DepthScale g_depth_scale{};
// Held for each screen the 3D engine can feed. A game that draws 3D on both
// screens draws them in turn, and the two scenes are not one that moves.
std::array<nds_remix::DepthScale, 2> g_depth_scales{};
std::vector<nds_remix::ClipSpan> g_depth_spans;
std::vector<uint32_t> g_depth_scrolled;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
std::vector<uint32_t> g_depth_native;
bool g_depth_native_ready = false;

nds_remix_pass::DepthSource depth_source(const NdsAcceleratedRenderer& renderer) {
#if defined(NDS_USE_NATIVE_GL)
    return {renderer.GetDepthTexture(), 0};
#else
    return {0, renderer.GetResultBuffer()};
#endif
}
#endif

// Called before a 3D frame is rendered, on the polygons it will show.
void update_depth_scale() {
    if (!g_depth_view) return;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    g_depth_native_ready = false;
#endif
    const auto& gpu = g_nds.GPU.GPU3D;
    g_depth_spans.clear();
    bool w_buffer = false;
    for (uint32_t i = 0; i < gpu.RenderNumPolygons; ++i) {
        const melonDS::Polygon* const polygon = gpu.RenderPolygonRAM[i];
        if (!polygon || !polygon->PerspectiveProjection || polygon->Degenerate) continue;
        nds_remix::ClipSpan span;
        for (uint32_t v = 0; v < polygon->NumVertices; ++v) {
            const int32_t z = polygon->Vertices[v]->Position[2];
            const int32_t w = polygon->Vertices[v]->Position[3];
            if (w <= 0) continue;
            if (!span.w0 || w < span.w0) { span.w0 = w; span.z0 = z; }
            if (w > span.w1) { span.w1 = w; span.z1 = z; }
        }
        if (!span.w0) continue;
        w_buffer = polygon->WBuffer;
        g_depth_spans.push_back(span);
    }
    if (g_depth_spans.empty()) { g_depth_scale = {}; return; }
    auto& held = g_depth_scales[(nds_powercontrol9() & 0x8000u) ? 0 : 1];
    const auto scale = nds_remix::fit_depth_scale(g_depth_spans, w_buffer);
    // Keep the scale steady while the projection stays the same: rounding in
    // the clip coordinates must not make a still picture breathe. A frame
    // whose polygons all face the camera squarely says nothing new either.
    if (scale.valid || held.w_buffer != w_buffer) held = nds_remix::settle(held, scale);
    g_depth_scale = held;
}
}  // namespace

void nds_gpu3d_set_depth_view(bool enabled) {
    g_depth_view = enabled;
    if (enabled) return;
    g_depth_scale = {};
    g_depth_scales = {};
}

const nds_remix::DepthScale& nds_gpu3d_depth_scale() { return g_depth_scale; }

const uint32_t* nds_gpu3d_wide_depth_line(int line) {
    auto& gpu = g_nds.GPU.GPU3D;
    if (!g_depth_view || gpu.AbortFrame) return nullptr;
    const int width = static_cast<int>(gpu.GetRenderWidth());
    const uint32_t* raw = nullptr;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    auto* const accelerated = dynamic_cast<NdsAcceleratedRenderer*>(&gpu.GetCurrentRenderer());
    if (accelerated && !(raw = accelerated->GetDepthLine(line))) {
        if (!g_depth_native_ready) {
            bool ok = false;
            const auto read = [&] {
                ok = nds_compute_host_make_current() &&
                     nds_remix_pass::read_depth(depth_source(*accelerated), width, 192,
                                                std::max(1, accelerated->GetScaleFactor()),
                                                g_depth_native);
            };
            if (nds_cpu_render_on_worker()) nds_cpu_render_main(read);
            else read();
            if (!ok) return nullptr;
            g_depth_native_ready = true;
        }
        raw = g_depth_native.data() + static_cast<size_t>(line) * width;
    }
#endif
    if (!raw) raw = gpu.GetCurrentRenderer().GetDepthLine(line);
    const int xpos = gpu.GetRenderXPos();
    if (!raw || xpos == 0) return raw;
    // The same scroll the color line got.
    g_depth_scrolled.assign(width, 0x00FFFFFFu);
    const int shift = xpos & 0x100 ? 512 - xpos : -xpos;
    for (int x = std::max(0, shift); x < std::min(width, width + shift); ++x)
        g_depth_scrolled[x] = raw[x - shift];
    return g_depth_scrolled.data();
}

bool nds_gpu3d_export_depth(uint32_t* texture, int* width, int* height) {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    auto& gpu = g_nds.GPU.GPU3D;
    auto* renderer = dynamic_cast<NdsAcceleratedRenderer*>(&gpu.GetCurrentRenderer());
    if (!renderer || !g_depth_view) return false;
    const int scale = std::max(1, renderer->GetScaleFactor());
    const int w = static_cast<int>(gpu.GetRenderWidth()), h = 192;
#if defined(NDS_USE_NATIVE_GL)
    if (!renderer->GetDepthTexture()) {
        const uint32_t* const first = renderer->GetDepthLine(0);
        if (!first) return false;
        std::vector<uint32_t> pixels(static_cast<size_t>(w) * h);
        for (int y = 0; y < h; ++y)
            std::copy_n(renderer->GetDepthLine(y), w, pixels.data() + static_cast<size_t>(y) * w);
        *width = w; *height = h;
        return nds_remix_pass::upload_words(texture, pixels.data(), w, h);
    }
#endif
    *width = w * scale; *height = h * scale;
    return nds_remix_pass::copy_depth(depth_source(*renderer), texture, *width, *height);
#else
    (void)texture; (void)width; (void)height;
    return false;
#endif
}
#endif

void nds_gpu3d_vcount215() {
    if (nds_cpu_render_on_worker()) {
        nds_cpu_render_main([] { nds_gpu3d_vcount215(); }); return;
    }
#if defined(NDS_ENABLE_VISUAL_REMIX)
    update_depth_scale();
#endif
    NdsHeadroomScope headroom_scope(NDS_HEADROOM_3D_KICK);
    // See nds_gpu3d_vcount144. The compute submit/sync/map buckets in
    // NdsGpu3dProfile are a breakdown of this region, not an addend to it.
    NdsEmuScope emu_region(NDS_EMU_GPU3D_FRAME);
    if (!profiling()) {
#if defined(NDS_NATIVE_3D)
        if (!g_nds.GPU.GPU3D.AbortFrame)
            g_nds.GPU.GPU3D.GetCurrentRenderer().RenderFrame(g_nds.GPU);
#else
        g_nds.GPU.GPU3D.VCount215(g_nds.GPU);
#endif
#if defined(NDS_USE_NATIVE_GL)
        latch_capture_reference();
#endif
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        if (g_nds.GPU.GPU3D.IsRendererAccelerated() &&
            !g_compute_readback_pending)
            g_compute_rendered_frame = true;
        compute_publish_display_frame();
#endif
        return;
    }
    const auto start = ProfileClock::now();
#if defined(NDS_NATIVE_3D)
    if (!g_nds.GPU.GPU3D.AbortFrame)
        g_nds.GPU.GPU3D.GetCurrentRenderer().RenderFrame(g_nds.GPU);
#else
    g_nds.GPU.GPU3D.VCount215(g_nds.GPU);
#endif
#if defined(NDS_USE_NATIVE_GL)
    latch_capture_reference();
#endif
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    if (g_nds.GPU.GPU3D.IsRendererAccelerated() &&
        !g_compute_readback_pending)
        g_compute_rendered_frame = true;
#endif
    profile_add(g_gpu3d_profile.vcount215_ns, start);
    ++g_gpu3d_profile.vcount215_calls;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    compute_publish_display_frame();
#endif
}

void nds_gpu3d_sync_display_frame() {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    if (!g_compute_display_deferred && !g_compute_readback_pending &&
        !g_compute_rendered_frame) return;
    if (nds_cpu_render_on_worker()) {
        nds_cpu_render_main([] { nds_gpu3d_sync_display_frame(); }); return;
    }
    if (!g_nds.GPU.GPU3D.IsRendererAccelerated()) return;
    if (g_compute_display_deferred) g_compute_rendered_frame = true;
    compute_submit_readback();
    compute_finish_readback();
#endif
}

const uint32_t* nds_gpu3d_capture_line(int line) {
#if defined(NDS_USE_NATIVE_GL)
    // Keep using the latched reference across a host-only fallback or HD
    // renderer rebuild. The new backend may not have drawn a frame yet.
    if (g_capture_reference.HasFrame())
        return g_capture_reference.GetLine(line,
            g_nds.GPU.GPU3D.GetRenderXPos(), g_nds.GPU.GPU3D.AbortFrame);
#endif
    return nds_gpu3d_line(line);
}

const uint32_t* nds_gpu3d_line(int line) {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    if (g_nds.GPU.GPU3D.IsRendererAccelerated()) {
        const uint32_t width = g_nds.GPU.GPU3D.GetRenderWidth();
        if (!g_compute_frame_ready || g_nds.GPU.GPU3D.AbortFrame)
            return g_compute_zero_line + (width - 256u) / 2u;
        const uint32_t* raw = &g_compute_frame[width * line];
        const uint16_t xpos = g_nds.GPU.GPU3D.GetRenderXPos();
        if (xpos == 0) return raw + (width - 256u) / 2u;
        if (xpos & 0x100u) {
            int i = 0;
            int shift = 512 - xpos;
            if (shift > static_cast<int>(width))
                shift = static_cast<int>(width);
            for (; i < shift; ++i) g_compute_scrolled_line[i] = 0;
            for (int j = 0; i < static_cast<int>(width); ++i, ++j)
                g_compute_scrolled_line[i] = raw[j];
        } else {
            int i = 0;
            int j = xpos;
            for (; j < static_cast<int>(width); ++i, ++j)
                g_compute_scrolled_line[i] = raw[j];
            for (; i < static_cast<int>(width); ++i)
                g_compute_scrolled_line[i] = 0;
        }
        return g_compute_scrolled_line + (width - 256u) / 2u;
    }
#endif
    if (!profiling()) {
        const uint32_t* result = g_nds.GPU.GPU3D.GetLine(line);
        return result + (g_nds.GPU.GPU3D.GetRenderWidth() - 256u) / 2u;
    }
    const auto start = ProfileClock::now();
    const uint32_t* result = g_nds.GPU.GPU3D.GetLine(line);
    profile_add(g_gpu3d_profile.getline_ns, start);
    ++g_gpu3d_profile.getline_calls;
    return result + (g_nds.GPU.GPU3D.GetRenderWidth() - 256u) / 2u;
}

bool nds_gpu3d_set_output_width(uint16_t width) {
    if (width < 256u || width > kNdsMaxAdaptiveWidth || (width & 1u)) return false;
    if (g_nds.GPU.GPU3D.IsRendererAccelerated() &&
        width != g_nds.GPU.GPU3D.GetRenderWidth())
        return false;
    g_nds.GPU.GPU3D.SetRenderWidth(width);
#if defined(NDS_NATIVE_3D)
    g_native_3d.SetPresentation(width, g_nds.GPU.GPU3D.GetGuestWideProjection());
#endif
    return true;
}

uint16_t nds_gpu3d_output_width() {
    return static_cast<uint16_t>(g_nds.GPU.GPU3D.GetRenderWidth());
}

uint16_t nds_gpu3d_projected_width() {
#if defined(NDS_NATIVE_3D)
    return static_cast<uint16_t>(std::min<uint32_t>(
        g_native_3d.Display().width, g_nds.GPU.GPU3D.GetRenderWidth()));
#else
    return nds_gpu3d_output_width();
#endif
}

void nds_gpu3d_set_guest_wide_projection(bool enabled) {
    g_nds.GPU.GPU3D.SetGuestWideProjection(enabled);
#if defined(NDS_NATIVE_3D)
    g_native_3d.SetPresentation(g_nds.GPU.GPU3D.GetRenderWidth(), enabled);
#endif
}

bool nds_gpu3d_guest_wide_projection() {
    return g_nds.GPU.GPU3D.GetGuestWideProjection();
}

bool nds_gpu3d_projection_has_perspective() {
    return g_nds.GPU.GPU3D.RenderFrameHasPerspectiveProjection();
}

const uint32_t* nds_gpu3d_wide_line(int line) {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    if (g_nds.GPU.GPU3D.IsRendererAccelerated()) {
        const uint32_t width = g_nds.GPU.GPU3D.GetRenderWidth();
        if (!g_compute_frame_ready || g_nds.GPU.GPU3D.AbortFrame)
            return g_compute_zero_line;
        const uint32_t* raw = &g_compute_frame[width * line];
        const uint16_t xpos = g_nds.GPU.GPU3D.GetRenderXPos();
        if (xpos == 0) return raw;
        if (xpos & 0x100u) {
            int i = 0;
            int shift = 512 - xpos;
            if (shift > static_cast<int>(width))
                shift = static_cast<int>(width);
            for (; i < shift; ++i) g_compute_scrolled_line[i] = 0;
            for (int j = 0; i < static_cast<int>(width); ++i, ++j)
                g_compute_scrolled_line[i] = raw[j];
        } else {
            int i = 0;
            int j = xpos;
            for (; j < static_cast<int>(width); ++i, ++j)
                g_compute_scrolled_line[i] = raw[j];
            for (; i < static_cast<int>(width); ++i)
                g_compute_scrolled_line[i] = 0;
        }
        return g_compute_scrolled_line;
    }
#endif
    return g_nds.GPU.GPU3D.GetLine(line);
}

const uint32_t* nds_gpu3d_wide_attr_line(int line) {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    if (g_nds.GPU.GPU3D.IsRendererAccelerated()) {
        const uint32_t width = g_nds.GPU.GPU3D.GetRenderWidth();
        if (!g_compute_frame_ready || g_nds.GPU.GPU3D.AbortFrame)
            return g_compute_zero_line;
        const uint32_t* raw = &g_compute_attr_frame[width * line];
        const uint16_t xpos = g_nds.GPU.GPU3D.GetRenderXPos();
        if (xpos == 0) return raw;
        if (xpos & 0x100u) {
            int i = 0;
            int shift = 512 - xpos;
            if (shift > static_cast<int>(width))
                shift = static_cast<int>(width);
            for (; i < shift; ++i) g_compute_scrolled_attr_line[i] = 0;
            for (int j = 0; i < static_cast<int>(width); ++i, ++j)
                g_compute_scrolled_attr_line[i] = raw[j];
        } else {
            int i = 0;
            int j = xpos;
            for (; j < static_cast<int>(width); ++i, ++j)
                g_compute_scrolled_attr_line[i] = raw[j];
            for (; i < static_cast<int>(width); ++i)
                g_compute_scrolled_attr_line[i] = 0;
        }
        return g_compute_scrolled_attr_line;
    }
#endif
    return g_nds.GPU.GPU3D.GetAttrLine(line);
}

void nds_gpu3d_set_render_xpos(uint16_t value) {
    g_nds.GPU.GPU3D.SetRenderXPos(value);
}

uint16_t nds_gpu3d_render_xpos() {
    return g_nds.GPU.GPU3D.GetRenderXPos();
}

void nds_gpu3d_start_frame() {
    // A no-op frame-start must not rendezvous before any CPU work can overlap
    // Swap. Only the actual renderer/readback operations require the GL owner.
    if (nds_cpu_render_on_worker() &&
        (g_nds.GPU.GPU3D.AbortFrame
#if defined(NDS_HAVE_COMPUTE_RENDERER)
         || g_compute_readback_pending || g_compute_rendered_frame
#endif
        )) {
        nds_cpu_render_main([] { nds_gpu3d_start_frame(); }); return;
    }
    // See nds_gpu3d_vcount144. This is where the compute renderer pays its
    // readback stall (compute_finish_readback), the single largest per-call
    // cost anywhere in the emu phase.
    NdsEmuScope emu_region(NDS_EMU_GPU3D_FRAME);
    if (g_nds.GPU.GPU3D.AbortFrame) {
        g_nds.GPU.GPU3D.RestartFrame(g_nds.GPU);
        g_nds.GPU.GPU3D.AbortFrame = false;
    }
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    if (g_nds.GPU.GPU3D.IsRendererAccelerated()) {
        // Reference mode reproduces the original immediate submit+map here.
        // Forced overlap queues at VCount215 and pays only any unfinished
        // portion of the copy at the next frame boundary.
        const bool same_frame = nds_gpu2d_requires_3d_readback();
        if (g_compute_readback_pending)
            compute_finish_readback();
        if (g_compute_rendered_frame) {
            if (same_frame)
                compute_submit_readback();
            else {
                // Keep the current GPU surface recoverable if later visible
                // scanlines acquire an unsupported direct-display consumer.
                g_compute_display_deferred = true;
                g_compute_rendered_frame = false;
            }
        }
        if (g_compute_readback_pending)
            compute_finish_readback();
    }
#endif
}
