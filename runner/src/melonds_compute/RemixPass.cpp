// SPDX-License-Identifier: GPL-3.0-or-later
#include "RemixPass.h"

#include "glad/glad.h"
#include "PipBlendState.h"

#include <cmath>
#include <cstdio>
#include <cstring>

namespace nds_remix_pass {
namespace {

constexpr const char* kVertex = R"GLSL(#version 430 core
layout(location=0) uniform uint topRowFirst;
out vec2 uv;
void main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);uv=topRowFirst!=0u?p:vec2(p.x,1.0-p.y);gl_Position=vec4(p*2.0-1.0,0.0,1.0);}
)GLSL";
// D24 stores raw/(2^24-1) after rounding, so this recovers the raw value.
constexpr const char* kDepthTexture = R"GLSL(#version 430 core
layout(binding=0) uniform sampler2D depth;
layout(location=2) uniform uint every;
layout(location=0) out uint word;
void main(){word=min(uint(round(texelFetch(depth,ivec2(gl_FragCoord.xy)*int(every),0).r*16777215.0)),16777215u);}
)GLSL";
constexpr const char* kDepthBuffer = R"GLSL(#version 430 core
layout(std430,binding=5) readonly buffer Result {uint value[];};
layout(location=1) uniform uvec2 size;
layout(location=2) uniform uint every;
layout(location=0) out uint word;
void main(){uvec2 p=uvec2(gl_FragCoord.xy)*every;word=min(value[size.x*size.y*2u+p.y*size.x+p.x],16777215u);}
)GLSL";
constexpr const char* kPicture = R"GLSL(#version 430 core
layout(binding=0) uniform sampler2D picture;
layout(binding=1) uniform sampler2D overlayBlack;
layout(binding=2) uniform sampler2D overlayWhite;
layout(location=1) uniform uint hasOverlay;
layout(location=2) uniform float opacity;
in vec2 uv;
layout(location=0) out vec4 outColor;
void main(){
    vec3 c=texture(picture,uv).rgb;
    if(hasOverlay!=0u){
        ivec2 size=textureSize(overlayBlack,0),p=ivec2(clamp(uv,vec2(0.0),vec2(0.999999))*vec2(size));
        vec3 b=texelFetch(overlayBlack,p,0).rgb,w=texelFetch(overlayWhite,p,0).rgb;
        c=b+c*clamp(w-b,vec3(0.0),vec3(1.0));
    }
    outColor=vec4(c,opacity);
}
)GLSL";

struct Texture {
    GLuint id = 0;
    int width = 0, height = 0;
};
Texture g_color, g_words, g_pictures[2], g_overlays[2];
GLuint g_native_depth = 0, g_upload = 0;
bool g_shown[2]{};
uint64_t g_serial[2]{};
// Color and words of a finished screen on their way to memory.
struct Readback {
    GLuint buffers[2]{};
    size_t bytes = 0;
    bool mapped = false;
};
Readback g_readbacks[2];
GLuint g_screen_fbo = 0, g_copy_fbo = 0, g_vao = 0;
GLuint g_depth_texture_program = 0, g_depth_buffer_program = 0, g_picture_program = 0;

// Everything the calls below touch, so the renderers and the presenter around
// them never notice.
struct SavedState {
    GLint draw = 0, read = 0, program = 0, array = 0, unit = 0, viewport[4]{}, pack = 0, unpack = 0;
    GLint storage = 0, textures[3]{}, packing[8]{};
    GLboolean masks[2][4]{};
    GLboolean caps[5]{};
    static constexpr GLenum kCaps[5] = {GL_BLEND, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST, GL_CULL_FACE};
    static constexpr GLenum kPacking[8] = {GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS,
        GL_PACK_SKIP_PIXELS, GL_UNPACK_ALIGNMENT, GL_UNPACK_ROW_LENGTH, GL_UNPACK_SKIP_ROWS, GL_UNPACK_SKIP_PIXELS};
    SavedState() {
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &array);
        glGetIntegerv(GL_VIEWPORT, viewport);
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack);
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack);
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 5, &storage);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
        for (int i = 0; i < 3; ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &textures[i]);
        }
        for (int i = 0; i < 8; ++i) {
            glGetIntegerv(kPacking[i], &packing[i]);
            glPixelStorei(kPacking[i], i % 4 == 0 ? 4 : 0);
        }
        for (int i = 0; i < 2; ++i) {
            glGetBooleani_v(GL_COLOR_WRITEMASK, i, masks[i]);
            glColorMaski(i, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        }
        for (int i = 0; i < 5; ++i) {
            caps[i] = glIsEnabled(kCaps[i]);
            glDisable(kCaps[i]);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
    ~SavedState() {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(draw));
        glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(read));
        glUseProgram(GLuint(program));
        glBindVertexArray(GLuint(array));
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, GLuint(pack));
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, GLuint(unpack));
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, GLuint(storage));
        for (int i = 0; i < 3; ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, GLuint(textures[i]));
        }
        glActiveTexture(GLenum(unit));
        for (int i = 0; i < 8; ++i) glPixelStorei(kPacking[i], packing[i]);
        for (int i = 0; i < 2; ++i)
            glColorMaski(i, masks[i][0], masks[i][1], masks[i][2], masks[i][3]);
        for (int i = 0; i < 5; ++i)
            if (caps[i]) glEnable(kCaps[i]);
    }
    SavedState(const SavedState&) = delete;
    SavedState& operator=(const SavedState&) = delete;
};

GLuint compile(GLenum type, const char* text) {
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &text, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok) return shader;
    char log[2048]{};
    glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
    std::fprintf(stderr, "[nds_remix] shader: %s\n", log);
    glDeleteShader(shader);
    return 0;
}

bool program(GLuint& out, const char* fragment) {
    if (out) return true;
    const GLuint v = compile(GL_VERTEX_SHADER, kVertex), f = compile(GL_FRAGMENT_SHADER, fragment);
    if (v && f) {
        out = glCreateProgram();
        glAttachShader(out, v);
        glAttachShader(out, f);
        glLinkProgram(out);
        GLint ok = 0;
        glGetProgramiv(out, GL_LINK_STATUS, &ok);
        if (!ok) {
            std::fprintf(stderr, "[nds_remix] shader link failed\n");
            glDeleteProgram(out);
            out = 0;
        }
    }
    if (v) glDeleteShader(v);
    if (f) glDeleteShader(f);
    return out != 0;
}

void bind(int unit, GLuint texture) {
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, texture);
}

void filter(GLenum minify, GLenum magnify) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GLint(minify));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GLint(magnify));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

// Leaves the texture bound to unit 0.
void size_texture(Texture& t, int width, int height, bool integer) {
    if (!t.id) glGenTextures(1, &t.id);
    bind(0, t.id);
    if (t.width == width && t.height == height) return;
    if (integer)
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, width, height, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, nullptr);
    else
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_BGRA, GL_UNSIGNED_BYTE, nullptr);
    filter(GL_NEAREST, GL_NEAREST);
    t.width = width;
    t.height = height;
}

// The caller owns `texture`; its size is whatever the texture says it is.
void size_words(GLuint& texture, int width, int height) {
    Texture t;
    t.id = texture;
    if (texture) {
        bind(0, texture);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &t.width);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &t.height);
    }
    size_texture(t, width, height, true);
    texture = t.id;
}

void triangle(GLuint use, bool top_row_first) {
    if (!g_vao) glGenVertexArrays(1, &g_vao);
    glUseProgram(use);
    glUniform1ui(0, top_row_first ? 1u : 0u);
    glBindVertexArray(g_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

bool attach_copy(GLuint texture) {
    if (!g_copy_fbo) glGenFramebuffers(1, &g_copy_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_copy_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

}  // namespace

bool copy_depth(const DepthSource& source, uint32_t* texture, int width, int height, int every) {
    if (width <= 0 || height <= 0 || every <= 0 || (!source.texture && !source.buffer)) return false;
    SavedState saved;
    GLuint& use = source.texture ? g_depth_texture_program : g_depth_buffer_program;
    if (!program(use, source.texture ? kDepthTexture : kDepthBuffer)) return false;
    size_words(*texture, width, height);
    if (!attach_copy(*texture)) return false;
    glViewport(0, 0, width, height);
    glUseProgram(use);
    glUniform1ui(2, GLuint(every));
    if (source.texture) {
        bind(0, source.texture);
    } else {
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, source.buffer);
        glUniform2ui(1, GLuint(width * every), GLuint(height * every));
    }
    triangle(use, true);
    return glGetError() == GL_NO_ERROR;
}

bool upload_words(uint32_t* texture, const uint32_t* words, int width, int height) {
    SavedState saved;
    size_words(*texture, width, height);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RED_INTEGER, GL_UNSIGNED_INT, words);
    return glGetError() == GL_NO_ERROR;
}

bool read_depth(const DepthSource& source, int width, int height, int every, std::vector<uint32_t>& out) {
    if (!copy_depth(source, &g_native_depth, width, height, every)) return false;
    SavedState saved;
    if (!attach_copy(g_native_depth)) return false;
    out.resize(size_t(width) * size_t(height));
    glReadPixels(0, 0, width, height, GL_RED_INTEGER, GL_UNSIGNED_INT, out.data());
    return glGetError() == GL_NO_ERROR;
}

std::string layer_shader(const char* fragment) {
    std::string text = fragment;
    const std::string version = "#version 430 core\n";
    text.insert(text.find(version) + version.size(), "#define NDS_REMIX_LAYERS 1\n");
    return text;
}

namespace {
void release(Readback& r) {
    if (!r.mapped) return;
    for (GLuint buffer : r.buffers) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer);
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    r.mapped = false;
}
}  // namespace

bool begin_screen(int width, int height) {
    if (width <= 0 || height <= 0) return false;
    if (!g_screen_fbo) glGenFramebuffers(1, &g_screen_fbo);
    glActiveTexture(GL_TEXTURE0);
    GLint bound = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    size_texture(g_color, width, height, false);
    size_texture(g_words, width, height, true);
    glBindTexture(GL_TEXTURE_2D, GLuint(bound));
    glBindFramebuffer(GL_FRAMEBUFFER, g_screen_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_color.id, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, g_words.id, 0);
    const GLenum outputs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    glDrawBuffers(2, outputs);
    glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glColorMaski(1, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glViewport(0, 0, width, height);
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

bool request_screen(int screen) {
    SavedState saved;
    Readback& r = g_readbacks[screen & 1];
    release(r);
    const int width = g_color.width, height = g_color.height;
    const size_t bytes = size_t(width) * size_t(height) * 4u;
    if (!r.buffers[0]) glGenBuffers(2, r.buffers);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_screen_fbo);
    for (int i = 0; i < 2; ++i) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, r.buffers[i]);
        if (r.bytes != bytes)
            glBufferData(GL_PIXEL_PACK_BUFFER, GLsizeiptr(bytes), nullptr, GL_STREAM_READ);
        glReadBuffer(GL_COLOR_ATTACHMENT0 + i);
        if (i == 0)
            glReadPixels(0, 0, width, height, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, nullptr);
        else
            glReadPixels(0, 0, width, height, GL_RED_INTEGER, GL_UNSIGNED_INT, nullptr);
    }
    glFlush();
    const bool ok = glGetError() == GL_NO_ERROR;
    r.bytes = ok ? bytes : 0;
    return ok;
}

bool finish_screen(int screen, const uint32_t*& pixels, const uint32_t*& words) {
    Readback& r = g_readbacks[screen & 1];
    if (!r.bytes || r.mapped) return false;
    GLint pack = 0;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack);
    const uint32_t* at[2]{};
    for (int i = 0; i < 2; ++i) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, r.buffers[i]);
        at[i] = static_cast<const uint32_t*>(glMapBufferRange(
            GL_PIXEL_PACK_BUFFER, 0, GLsizeiptr(r.bytes), GL_MAP_READ_BIT));
    }
    r.mapped = at[0] && at[1];
    for (int i = 0; i < 2 && !r.mapped; ++i)
        if (at[i]) {
            glBindBuffer(GL_PIXEL_PACK_BUFFER, r.buffers[i]);
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, GLuint(pack));
    pixels = at[0];
    words = at[1];
    return r.mapped;
}

namespace {
// Fill the bound texture. A remixed HD picture can be over 20 MB, and the
// driver copies client memory on the calling thread, so a large one goes
// through a buffer that several threads fill.
void upload_picture(const uint32_t* argb, int width, int height) {
    const size_t bytes = size_t(width) * size_t(height) * 4u;
    constexpr size_t kLarge = 4u << 20;
    if (bytes >= kLarge) {
        if (!g_upload) glGenBuffers(1, &g_upload);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, g_upload);
        glBufferData(GL_PIXEL_UNPACK_BUFFER, GLsizeiptr(bytes), nullptr, GL_STREAM_DRAW);
        auto* const to = static_cast<unsigned char*>(glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0,
            GLsizeiptr(bytes), GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT));
        if (to) {
            const auto* const from = reinterpret_cast<const unsigned char*>(argb);
            nds_remix::parallel(bytes, [&](size_t begin, size_t end) {
                std::memcpy(to + begin, from + begin, end - begin);
            });
            if (glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER)) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_BGRA,
                                GL_UNSIGNED_INT_8_8_8_8_REV, nullptr);
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                return;
            }
        }
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, argb);
}
}  // namespace

bool set_picture(int screen, const nds_remix::Picture& picture) {
    if (screen < 0 || screen > 1 || !picture.pixels || picture.width <= 0 || picture.height <= 0)
        return false;
    if (picture.serial && picture.serial == g_serial[screen]) {
        g_shown[screen] = true;
        return true;
    }
    SavedState saved;
    size_texture(g_pictures[screen], picture.width, picture.height, false);
    upload_picture(picture.pixels, picture.width, picture.height);
    g_shown[screen] = glGetError() == GL_NO_ERROR;
    g_serial[screen] = g_shown[screen] ? picture.serial : 0;
    return g_shown[screen];
}

bool has_picture(int screen) { return screen >= 0 && screen < 2 && g_shown[screen]; }

void clear_pictures() { g_shown[0] = g_shown[1] = false; }

bool draw_picture(int screen, const Placement& to) {
    if (!has_picture(screen) || to.width <= 0 || to.height <= 0) return false;
    SavedState saved;
    if (!program(g_picture_program, kPicture)) return false;
    const bool overlay = to.black && to.white && to.overlay_width > 0;
    if (overlay)
        for (int i = 0; i < 2; ++i) {
            size_texture(g_overlays[i], to.overlay_width, 192, false);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, to.overlay_width, 192, GL_BGRA,
                            GL_UNSIGNED_INT_8_8_8_8_REV, i ? to.white : to.black);
        }
    const Texture& picture = g_pictures[screen];
    if (overlay) {
        bind(1, g_overlays[0].id);
        bind(2, g_overlays[1].id);
    }
    bind(0, picture.id);
    // Shrinking averages, enlarging keeps the pixels crisp like the ordinary
    // presenter does. Plain linear covers up to 2:1; mipmaps take over beyond.
    if (picture.height > to.height * 2) {
        glGenerateMipmap(GL_TEXTURE_2D);
        filter(GL_LINEAR_MIPMAP_LINEAR, GL_NEAREST);
    } else {
        filter(GL_LINEAR, GL_NEAREST);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, to.framebuffer);
    if (to.shown > 0 && to.shown < to.overlay_width) {
        // Only the middle columns: the whole picture at that scale, cut to the rectangle.
        const int whole = int(std::lround(double(to.width) * to.overlay_width / to.shown));
        glEnable(GL_SCISSOR_TEST);
        glScissor(to.x, to.y, to.width, to.height);
        glViewport(to.x - (whole - to.width) / 2, to.y, whole, to.height);
    } else {
        glViewport(to.x, to.y, to.width, to.height);
    }
    glUseProgram(g_picture_program);
    glUniform1ui(1, overlay ? 1u : 0u);
    glUniform1f(2, to.opacity);
    {
        nds_survivor_present::PipBlendState blend(to.opacity < 1.0f);
        triangle(g_picture_program, to.top_row_first);
    }
    return glGetError() == GL_NO_ERROR;
}

void stop() {
    for (Texture* t : {&g_color, &g_words, &g_pictures[0], &g_pictures[1], &g_overlays[0], &g_overlays[1]}) {
        if (t->id) glDeleteTextures(1, &t->id);
        *t = {};
    }
    for (GLuint* fbo : {&g_screen_fbo, &g_copy_fbo}) {
        if (*fbo) glDeleteFramebuffers(1, fbo);
        *fbo = 0;
    }
    if (g_native_depth) glDeleteTextures(1, &g_native_depth);
    if (g_upload) glDeleteBuffers(1, &g_upload);
    for (Readback& r : g_readbacks) {
        release(r);
        if (r.buffers[0]) glDeleteBuffers(2, r.buffers);
        r = {};
    }
    g_serial[0] = g_serial[1] = 0;
    g_native_depth = g_upload = 0;
    if (g_vao) glDeleteVertexArrays(1, &g_vao);
    g_vao = 0;
    for (GLuint* p : {&g_depth_texture_program, &g_depth_buffer_program, &g_picture_program}) {
        if (*p) glDeleteProgram(*p);
        *p = 0;
    }
    clear_pictures();
}

}  // namespace nds_remix_pass
