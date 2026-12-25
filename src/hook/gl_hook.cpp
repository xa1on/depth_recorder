#include "gl_hook.h"
#include "slot_ring.h"
#include "fps_overlay_font.h"

#include <MinHook.h>
#include <windows.h>
#include <GL/gl.h>

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dr {

// Defined in dllmain.cpp
extern SharedConfigView g_config_view;
extern IpcRing g_ipc_ring;

namespace {

// OpenGL types & constants beyond GL 1.1
using GLchar = char;
using GLsizeiptr = ptrdiff_t;
using GLintptr = ptrdiff_t;

constexpr GLenum kGL_BGRA = 0x80E1;
constexpr GLenum kGL_RED = 0x1903;
constexpr GLenum kGL_R8 = 0x8229;
constexpr GLenum kGL_RGBA8 = 0x8058;
constexpr GLenum kGL_DEPTH_COMPONENT24 = 0x81A6;
constexpr GLenum kGL_CLAMP_TO_EDGE = 0x812F;
constexpr GLenum kGL_TEXTURE_COMPARE_MODE = 0x884C;
constexpr GLenum kGL_TEXTURE0 = 0x84C0;
constexpr GLenum kGL_TEXTURE1 = 0x84C1;
constexpr GLenum kGL_ACTIVE_TEXTURE = 0x84E0;
constexpr GLenum kGL_FRAMEBUFFER = 0x8D40;
constexpr GLenum kGL_READ_FRAMEBUFFER = 0x8CA8;
constexpr GLenum kGL_DRAW_FRAMEBUFFER = 0x8CA9;
constexpr GLenum kGL_DRAW_FRAMEBUFFER_BINDING = 0x8CA6;
constexpr GLenum kGL_READ_FRAMEBUFFER_BINDING = 0x8CAA;
constexpr GLenum kGL_COLOR_ATTACHMENT0 = 0x8CE0;
constexpr GLenum kGL_DEPTH_ATTACHMENT = 0x8D00;
constexpr GLenum kGL_DEPTH_STENCIL_ATTACHMENT = 0x821A;
constexpr GLenum kGL_FRAMEBUFFER_COMPLETE = 0x8CD5;
constexpr GLenum kGL_PIXEL_PACK_BUFFER = 0x88EB;
constexpr GLenum kGL_PIXEL_PACK_BUFFER_BINDING = 0x88ED;
constexpr GLenum kGL_STREAM_READ = 0x88E1;
constexpr GLenum kGL_READ_ONLY = 0x88B8;
constexpr GLenum kGL_FRAGMENT_SHADER = 0x8B30;
constexpr GLenum kGL_VERTEX_SHADER = 0x8B31;
constexpr GLenum kGL_COMPILE_STATUS = 0x8B81;
constexpr GLenum kGL_LINK_STATUS = 0x8B82;
constexpr GLenum kGL_CURRENT_PROGRAM = 0x8B8D;
constexpr GLenum kGL_VERTEX_ARRAY_BINDING = 0x85B5;
constexpr GLenum kGL_BLEND_SRC_RGB = 0x80C9;
constexpr GLenum kGL_BLEND_DST_RGB = 0x80C8;
constexpr GLenum kGL_BLEND_SRC_ALPHA = 0x80CB;
constexpr GLenum kGL_BLEND_DST_ALPHA = 0x80CA;
constexpr GLenum kGL_TEXTURE_WIDTH = 0x1000;
constexpr GLenum kGL_TEXTURE_HEIGHT = 0x1001;
constexpr GLenum kGL_TEXTURE_2D_MULTISAMPLE = 0x9100;
constexpr GLenum kGL_TEXTURE_BINDING_2D_MULTISAMPLE = 0x9104;
constexpr GLenum kGL_PACK_ROW_LENGTH = 0x0D02;
constexpr GLenum kGL_PACK_SKIP_ROWS = 0x0D03;
constexpr GLenum kGL_PACK_SKIP_PIXELS = 0x0D04;
constexpr GLenum kGL_SYNC_GPU_COMMANDS_COMPLETE = 0x9117;
constexpr GLenum kGL_TIMEOUT_EXPIRED = 0x911B;
constexpr GLenum kGL_WAIT_FAILED = 0x911D;

constexpr uint32_t kPboSlots = 3;
constexpr uintptr_t kDefaultFboDepthKey = 0xFFFFFFFFULL;

// GL extension function pointer types
using PFN_wglSwapBuffers = BOOL(WINAPI*)(HDC);
using PFN_wglGetProcAddress = PROC(WINAPI*)(LPCSTR);
using PFN_glClear = void(APIENTRY*)(GLbitfield);
using PFN_glViewport = void(APIENTRY*)(GLint, GLint, GLsizei, GLsizei);
using PFN_glDrawArrays = void(APIENTRY*)(GLenum, GLint, GLsizei);
using PFN_glDrawElements = void(APIENTRY*)(GLenum, GLsizei, GLenum, const void*);
using PFN_glEnd = void(APIENTRY*)();

using PFN_glBindFramebuffer = void(APIENTRY*)(GLenum, GLuint);
using PFN_glFramebufferTexture2D = void(APIENTRY*)(GLenum, GLenum, GLenum, GLuint, GLint);
using PFN_glDrawArraysInstanced = void(APIENTRY*)(GLenum, GLint, GLsizei, GLsizei);
using PFN_glDrawElementsInstanced = void(APIENTRY*)(GLenum, GLsizei, GLenum, const void*, GLsizei);

using PFN_glGenFramebuffers = void(APIENTRY*)(GLsizei, GLuint*);
using PFN_glDeleteFramebuffers = void(APIENTRY*)(GLsizei, const GLuint*);
using PFN_glCheckFramebufferStatus = GLenum(APIENTRY*)(GLenum);
using PFN_glGenBuffers = void(APIENTRY*)(GLsizei, GLuint*);
using PFN_glDeleteBuffers = void(APIENTRY*)(GLsizei, const GLuint*);
using PFN_glBindBuffer = void(APIENTRY*)(GLenum, GLuint);
using PFN_glBufferData = void(APIENTRY*)(GLenum, GLsizeiptr, const void*, GLenum);
using PFN_glFenceSync = void*(APIENTRY*)(GLenum, GLbitfield);
using PFN_glClientWaitSync = GLenum(APIENTRY*)(void*, GLbitfield, uint64_t);
using PFN_glDeleteSync = void(APIENTRY*)(void*);
using PFN_glMapBuffer = void*(APIENTRY*)(GLenum, GLenum);
using PFN_glUnmapBuffer = GLboolean(APIENTRY*)(GLenum);
using PFN_glCreateShader = GLuint(APIENTRY*)(GLenum);
using PFN_glShaderSource = void(APIENTRY*)(GLuint, GLsizei, const GLchar* const*, const GLint*);
using PFN_glCompileShader = void(APIENTRY*)(GLuint);
using PFN_glGetShaderiv = void(APIENTRY*)(GLuint, GLenum, GLint*);
using PFN_glDeleteShader = void(APIENTRY*)(GLuint);
using PFN_glCreateProgram = GLuint(APIENTRY*)();
using PFN_glAttachShader = void(APIENTRY*)(GLuint, GLuint);
using PFN_glLinkProgram = void(APIENTRY*)(GLuint);
using PFN_glGetProgramiv = void(APIENTRY*)(GLuint, GLenum, GLint*);
using PFN_glDeleteProgram = void(APIENTRY*)(GLuint);
using PFN_glUseProgram = void(APIENTRY*)(GLuint);
using PFN_glGetUniformLocation = GLint(APIENTRY*)(GLuint, const GLchar*);
using PFN_glUniform1i = void(APIENTRY*)(GLint, GLint);
using PFN_glUniform1f = void(APIENTRY*)(GLint, GLfloat);
using PFN_glUniform2f = void(APIENTRY*)(GLint, GLfloat, GLfloat);
using PFN_glUniform4f = void(APIENTRY*)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
using PFN_glActiveTexture = void(APIENTRY*)(GLenum);
using PFN_glGenVertexArrays = void(APIENTRY*)(GLsizei, GLuint*);
using PFN_glDeleteVertexArrays = void(APIENTRY*)(GLsizei, const GLuint*);
using PFN_glBindVertexArray = void(APIENTRY*)(GLuint);
using PFN_glBlendFuncSeparate = void(APIENTRY*)(GLenum, GLenum, GLenum, GLenum);

// Hooked originals
PFN_wglSwapBuffers oWglSwapBuffers = nullptr;
PFN_wglGetProcAddress oWglGetProcAddress = nullptr;
PFN_glClear oGlClear = nullptr;
PFN_glViewport oGlViewport = nullptr;
PFN_glDrawArrays oGlDrawArrays = nullptr;
PFN_glDrawElements oGlDrawElements = nullptr;
PFN_glEnd oGlEnd = nullptr;

PFN_glBindFramebuffer oGlBindFramebuffer[2]{};
PFN_glFramebufferTexture2D oGlFramebufferTexture2D[2]{};
PFN_glDrawArraysInstanced oGlDrawArraysInstanced[2]{};
PFN_glDrawElementsInstanced oGlDrawElementsInstanced[2]{};

thread_local bool g_in_gl_hook = false;

struct GlInternalScope {
    bool prev;
    GlInternalScope() : prev(g_in_gl_hook) { g_in_gl_hook = true; }
    ~GlInternalScope() { g_in_gl_hook = prev; }
    GlInternalScope(const GlInternalScope&) = delete;
    GlInternalScope& operator=(const GlInternalScope&) = delete;
};

// Internal GL dispatch table
struct GlDispatch {
    bool loaded = false;
    PFN_glGenFramebuffers GenFramebuffers = nullptr;
    PFN_glDeleteFramebuffers DeleteFramebuffers = nullptr;
    PFN_glBindFramebuffer BindFramebuffer = nullptr;
    PFN_glFramebufferTexture2D FramebufferTexture2D = nullptr;
    PFN_glCheckFramebufferStatus CheckFramebufferStatus = nullptr;
    PFN_glGenBuffers GenBuffers = nullptr;
    PFN_glDeleteBuffers DeleteBuffers = nullptr;
    PFN_glBindBuffer BindBuffer = nullptr;
    PFN_glBufferData BufferData = nullptr;
    PFN_glFenceSync FenceSync = nullptr;
    PFN_glClientWaitSync ClientWaitSync = nullptr;
    PFN_glDeleteSync DeleteSync = nullptr;
    PFN_glMapBuffer MapBuffer = nullptr;
    PFN_glUnmapBuffer UnmapBuffer = nullptr;
    PFN_glCreateShader CreateShader = nullptr;
    PFN_glShaderSource ShaderSource = nullptr;
    PFN_glCompileShader CompileShader = nullptr;
    PFN_glGetShaderiv GetShaderiv = nullptr;
    PFN_glDeleteShader DeleteShader = nullptr;
    PFN_glCreateProgram CreateProgram = nullptr;
    PFN_glAttachShader AttachShader = nullptr;
    PFN_glLinkProgram LinkProgram = nullptr;
    PFN_glGetProgramiv GetProgramiv = nullptr;
    PFN_glDeleteProgram DeleteProgram = nullptr;
    PFN_glUseProgram UseProgram = nullptr;
    PFN_glGetUniformLocation GetUniformLocation = nullptr;
    PFN_glUniform1i Uniform1i = nullptr;
    PFN_glUniform1f Uniform1f = nullptr;
    PFN_glUniform2f Uniform2f = nullptr;
    PFN_glUniform4f Uniform4f = nullptr;
    PFN_glActiveTexture ActiveTexture = nullptr;
    PFN_glGenVertexArrays GenVertexArrays = nullptr;
    PFN_glDeleteVertexArrays DeleteVertexArrays = nullptr;
    PFN_glBindVertexArray BindVertexArray = nullptr;
    PFN_glBlendFuncSeparate BlendFuncSeparate = nullptr;
};

struct FboDepthInfo {
    GLuint tex = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    bool multisampled = false;
};

struct DepthProg {
    GLuint prog = 0;
    GLint depth_tex = -1;
    GLint post_depth_tex = -1;
    GLint mode = -1;
    GLint linearize = -1;
    GLint reversed_z = -1;
    GLint z_near = -1;
    GLint z_far = -1;
    GLint source_scale = -1;
    GLint source_offset = -1;
    GLint composite_post_clear = -1;
    GLint clear_depth = -1;
};

struct GlState {
    bool initialized = false;
    bool hooks_installed = false;
    HGLRC hglrc = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t frame_idx = 0;
    int64_t qpc_freq = 0;
    int64_t last_qpc = 0;
    double smoothed_fps = 0.0;
    DepthSelection depth_sel;

    GLuint dummy_vao = 0;

    // Depth conversion pipeline
    DepthProg depth_2d;
    DepthProg depth_msaa;

    GLuint depth_conv_fbo = 0;
    GLuint out_gray_tex = 0;
    GLuint out_rgba_tex = 0;
    GLuint default_depth_tex = 0;

    // Clear snapshot
    GLuint clear_snap_tex = 0;
    uint32_t clear_snap_w = 0;
    uint32_t clear_snap_h = 0;
    uintptr_t clear_snap_key = 0;
    bool clear_snap_valid_this_frame = false;
    float observed_clear_depth = std::numeric_limits<float>::quiet_NaN();

    // 3-slot PBO ring
    GLuint color_pbo[kPboSlots]{};
    GLuint depth_pbo[kPboSlots]{};
    uint32_t depth_pbo_bpp[kPboSlots]{};
    void* slot_fence[kPboSlots]{};
    CaptureSlotTracker<kPboSlots> slots;
    CaptureCadence cadence;

    // FPS overlay resources
    GLuint overlay_prog = 0;
    GLint loc_overlay_rect = -1;
    GLint loc_overlay_tex = -1;
    GLuint font_tex = 0;
    uint32_t font_w = 0;
    uint32_t font_h = 0;
    OverlayBitmapCache overlay_cache;

    // FBO & viewport tracking
    GLuint current_draw_fbo = 0;
    DepthRegion render_region{};
    std::unordered_map<GLuint, FboDepthInfo> fbo_depths;

    DepthHeuristic heuristic;
};

std::recursive_mutex g_mutex;
std::unordered_set<void*> g_hooked_gl_procs;
std::atomic<bool> g_gl_capture_active{false};
std::atomic<bool> g_gl_cleaned_up{true};
std::atomic<uint32_t> g_pending_draws{0};
GlDispatch g_gl_fn;
GlState g_gl;

template <typename T>
bool load_proc(T& fn, const char* name) {
    PROC p = oWglGetProcAddress ? oWglGetProcAddress(name) : wglGetProcAddress(name);
    if (!p) return false;
    fn = reinterpret_cast<T>(p);
    return true;
}

bool load_gl_dispatch() {
    if (g_gl_fn.loaded) return true;
    bool ok = true;
    ok &= load_proc(g_gl_fn.GenFramebuffers, "glGenFramebuffers");
    ok &= load_proc(g_gl_fn.DeleteFramebuffers, "glDeleteFramebuffers");
    ok &= load_proc(g_gl_fn.BindFramebuffer, "glBindFramebuffer");
    ok &= load_proc(g_gl_fn.FramebufferTexture2D, "glFramebufferTexture2D");
    ok &= load_proc(g_gl_fn.CheckFramebufferStatus, "glCheckFramebufferStatus");
    ok &= load_proc(g_gl_fn.GenBuffers, "glGenBuffers");
    ok &= load_proc(g_gl_fn.DeleteBuffers, "glDeleteBuffers");
    ok &= load_proc(g_gl_fn.BindBuffer, "glBindBuffer");
    ok &= load_proc(g_gl_fn.BufferData, "glBufferData");
    ok &= load_proc(g_gl_fn.FenceSync, "glFenceSync");
    ok &= load_proc(g_gl_fn.ClientWaitSync, "glClientWaitSync");
    ok &= load_proc(g_gl_fn.DeleteSync, "glDeleteSync");
    ok &= load_proc(g_gl_fn.MapBuffer, "glMapBuffer");
    ok &= load_proc(g_gl_fn.UnmapBuffer, "glUnmapBuffer");
    ok &= load_proc(g_gl_fn.CreateShader, "glCreateShader");
    ok &= load_proc(g_gl_fn.ShaderSource, "glShaderSource");
    ok &= load_proc(g_gl_fn.CompileShader, "glCompileShader");
    ok &= load_proc(g_gl_fn.GetShaderiv, "glGetShaderiv");
    ok &= load_proc(g_gl_fn.DeleteShader, "glDeleteShader");
    ok &= load_proc(g_gl_fn.CreateProgram, "glCreateProgram");
    ok &= load_proc(g_gl_fn.AttachShader, "glAttachShader");
    ok &= load_proc(g_gl_fn.LinkProgram, "glLinkProgram");
    ok &= load_proc(g_gl_fn.GetProgramiv, "glGetProgramiv");
    ok &= load_proc(g_gl_fn.DeleteProgram, "glDeleteProgram");
    ok &= load_proc(g_gl_fn.UseProgram, "glUseProgram");
    ok &= load_proc(g_gl_fn.GetUniformLocation, "glGetUniformLocation");
    ok &= load_proc(g_gl_fn.Uniform1i, "glUniform1i");
    ok &= load_proc(g_gl_fn.Uniform1f, "glUniform1f");
    ok &= load_proc(g_gl_fn.Uniform2f, "glUniform2f");
    ok &= load_proc(g_gl_fn.Uniform4f, "glUniform4f");
    ok &= load_proc(g_gl_fn.ActiveTexture, "glActiveTexture");
    ok &= load_proc(g_gl_fn.GenVertexArrays, "glGenVertexArrays");
    ok &= load_proc(g_gl_fn.DeleteVertexArrays, "glDeleteVertexArrays");
    ok &= load_proc(g_gl_fn.BindVertexArray, "glBindVertexArray");
    ok &= load_proc(g_gl_fn.BlendFuncSeparate, "glBlendFuncSeparate");
    g_gl_fn.loaded = ok;
    return ok;
}

GLuint compile_shader(GLenum type, const char* src) {
    GLuint s = g_gl_fn.CreateShader(type);
    g_gl_fn.ShaderSource(s, 1, &src, nullptr);
    g_gl_fn.CompileShader(s);
    GLint status = 0;
    g_gl_fn.GetShaderiv(s, kGL_COMPILE_STATUS, &status);
    if (!status) {
        g_gl_fn.DeleteShader(s);
        return 0;
    }
    return s;
}

GLuint link_program(const char* vs_src, const char* fs_src) {
    GLuint vs = compile_shader(kGL_VERTEX_SHADER, vs_src);
    GLuint fs = compile_shader(kGL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        if (vs) g_gl_fn.DeleteShader(vs);
        if (fs) g_gl_fn.DeleteShader(fs);
        return 0;
    }
    GLuint prog = g_gl_fn.CreateProgram();
    g_gl_fn.AttachShader(prog, vs);
    g_gl_fn.AttachShader(prog, fs);
    g_gl_fn.LinkProgram(prog);
    g_gl_fn.DeleteShader(vs);
    g_gl_fn.DeleteShader(fs);
    GLint status = 0;
    g_gl_fn.GetProgramiv(prog, kGL_LINK_STATUS, &status);
    if (!status) {
        g_gl_fn.DeleteProgram(prog);
        return 0;
    }
    return prog;
}

const char* kFullscreenVS = R"(#version 330 core
out vec2 vUV;
void main() {
    vec2 pos = vec2((gl_VertexID == 1) ? 3.0 : -1.0,
                    (gl_VertexID == 2) ? 3.0 : -1.0);
    // Flip Y on GPU so depth PBO readback is already top-down (flat memcpy, no CPU row flip).
    vUV = vec2(0.5 * (pos.x + 1.0), 1.0 - 0.5 * (pos.y + 1.0));
    gl_Position = vec4(pos, 0.0, 1.0);
}
)";

const char* kDepthConvertFS_2D = R"(#version 330 core
uniform sampler2D uDepthTex;
uniform sampler2D uPostDepthTex;
#define FETCH_DEPTH(coord) texelFetch(uDepthTex, coord, 0).r
#define FETCH_POST(coord) texelFetch(uPostDepthTex, coord, 0).r
#define DEPTH_SIZE() textureSize(uDepthTex, 0)
)";

const char* kDepthConvertFS_MSAA = R"(#version 330 core
uniform sampler2DMS uDepthTex;
uniform sampler2DMS uPostDepthTex;
#define FETCH_DEPTH(coord) texelFetch(uDepthTex, coord, 0).r
#define FETCH_POST(coord) texelFetch(uPostDepthTex, coord, 0).r
#define DEPTH_SIZE() textureSize(uDepthTex)
)";

const char* kDepthConvertFS_Body = R"(
in vec2 vUV;
uniform int uMode;
uniform int uLinearize;
uniform int uReversedZ;
uniform float uZNear;
uniform float uZFar;
uniform vec2 uSourceScale;
uniform vec2 uSourceOffset;
uniform int uCompositePostClear;
uniform float uClearDepth;
layout(location = 0) out vec4 oColor;

float LinearizeDepth(float d) {
    d = clamp(d, 0.0, 1.0);
    if (uReversedZ != 0) d = 1.0 - d;
    float denom = uZFar - d * (uZFar - uZNear);
    if (denom <= 1e-6) return 1.0;
    float z_view = (uZNear * uZFar) / denom;
    return clamp((z_view - uZNear) / max(uZFar - uZNear, 1e-6), 0.0, 1.0);
}

void main() {
    ivec2 sz = DEPTH_SIZE();
    vec2 uv = clamp(vUV * uSourceScale + uSourceOffset, vec2(0.0), vec2(0.999999));
    ivec2 coord = clamp(ivec2(uv * vec2(sz)), ivec2(0), sz - ivec2(1));
    float d_unclamped = FETCH_DEPTH(coord);
    bool from_post_clear = false;
    if (uCompositePostClear != 0) {
        float d_post = FETCH_POST(coord);
        if (abs(d_post - uClearDepth) > 1e-6) {
            ivec2 mx = max(sz - ivec2(1), ivec2(0));
            float c0 = FETCH_POST(ivec2(0, 0));
            float c1 = FETCH_POST(ivec2(mx.x, 0));
            float c2 = FETCH_POST(ivec2(0, mx.y));
            float c3 = FETCH_POST(ivec2(mx.x, mx.y));
            bool is_fullscreen_flat =
                (abs(c0 - uClearDepth) > 1e-6) &&
                (abs(c0 - c1) <= 1e-6) && (abs(c0 - c2) <= 1e-6) && (abs(c0 - c3) <= 1e-6);
            if (!is_fullscreen_flat) {
                d_unclamped = d_post;
                from_post_clear = true;
            }
        }
    }
    if (uMode == 3) {
        uint bits = floatBitsToUint(d_unclamped);
        if (from_post_clear) bits |= 0x80000000u;
        float r = float( bits        & 0xFFu) / 255.0;
        float g = float((bits >>  8) & 0xFFu) / 255.0;
        float b = float((bits >> 16) & 0xFFu) / 255.0;
        float a = float((bits >> 24) & 0xFFu) / 255.0;
        oColor = vec4(r, g, b, a);
        return;
    }
    float d_raw = clamp(d_unclamped, 0.0, 1.0);
    if (uMode == 0) {
        float d = (uLinearize != 0) ? LinearizeDepth(d_raw) : d_raw;
        oColor = vec4(d, 0.0, 0.0, 1.0);
        return;
    }
    if (uMode == 1) {
        float d = (uLinearize != 0) ? LinearizeDepth(d_raw) : d_raw;
        float theta = 6.28318530718 * 8.0 * d;
        float g = 0.5 + 0.5 * cos(theta);
        float b = 0.5 + 0.5 * sin(theta);
        oColor = vec4(d, g, b, 1.0);
        return;
    }
    uint u24 = uint(clamp(round(d_raw * 16777215.0), 0.0, 16777215.0));
    float r = float((u24 >> 16) & 0xFFu) / 255.0;
    float g = float((u24 >> 8) & 0xFFu) / 255.0;
    float b = float(u24 & 0xFFu) / 255.0;
    oColor = vec4(r, g, b, 1.0);
}
)";

DepthProg build_depth_prog(const char* header) {
    DepthProg dp{};
    std::string fs = std::string(header) + kDepthConvertFS_Body;
    dp.prog = link_program(kFullscreenVS, fs.c_str());
    if (dp.prog) {
        dp.depth_tex = g_gl_fn.GetUniformLocation(dp.prog, "uDepthTex");
        dp.post_depth_tex = g_gl_fn.GetUniformLocation(dp.prog, "uPostDepthTex");
        dp.mode = g_gl_fn.GetUniformLocation(dp.prog, "uMode");
        dp.linearize = g_gl_fn.GetUniformLocation(dp.prog, "uLinearize");
        dp.reversed_z = g_gl_fn.GetUniformLocation(dp.prog, "uReversedZ");
        dp.z_near = g_gl_fn.GetUniformLocation(dp.prog, "uZNear");
        dp.z_far = g_gl_fn.GetUniformLocation(dp.prog, "uZFar");
        dp.source_scale = g_gl_fn.GetUniformLocation(dp.prog, "uSourceScale");
        dp.source_offset = g_gl_fn.GetUniformLocation(dp.prog, "uSourceOffset");
        dp.composite_post_clear = g_gl_fn.GetUniformLocation(dp.prog, "uCompositePostClear");
        dp.clear_depth = g_gl_fn.GetUniformLocation(dp.prog, "uClearDepth");
    }
    return dp;
}

const char* kOverlayVS = R"(#version 330 core
uniform vec4 uRect; // xy = min_ndc, zw = max_ndc
out vec2 vUV;
void main() {
    vec2 corners[6] = vec2[6](
        vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(0.0, 1.0),
        vec2(1.0, 0.0), vec2(1.0, 1.0), vec2(0.0, 1.0)
    );
    vec2 c = corners[gl_VertexID];
    gl_Position = vec4(mix(uRect.x, uRect.z, c.x),
                       mix(uRect.w, uRect.y, c.y), 0.0, 1.0);
    vUV = c;
}
)";

const char* kOverlayFS = R"(#version 330 core
uniform sampler2D uFontTex;
in vec2 vUV;
out vec4 oColor;
void main() {
    oColor = texture(uFontTex, vUV);
}
)";

// RAII helper to save and restore OpenGL state touched by hook passes
struct GlStateGuard {
    GlInternalScope internal_scope;
    GLint draw_fbo = 0;
    GLint read_fbo = 0;
    GLint prog = 0;
    GLint vao = 0;
    GLint active_tex = 0;
    GLint tex2d = 0;
    GLint tex2d_1 = 0;
    GLint pbo = 0;
    GLint pack_align = 4;
    GLint pack_row_length = 0;
    GLint pack_skip_rows = 0;
    GLint pack_skip_pixels = 0;
    GLint unpack_align = 4;
    GLint read_buf = GL_BACK;
    GLint vp[4]{};
    GLboolean scissor = GL_FALSE;
    GLboolean depth_test = GL_FALSE;
    GLboolean depth_mask = GL_TRUE;
    GLboolean cull_face = GL_FALSE;
    GLboolean blend = GL_FALSE;
    GLint blend_src_rgb = GL_ONE, blend_dst_rgb = GL_ZERO;
    GLint blend_src_a = GL_ONE, blend_dst_a = GL_ZERO;

    GlStateGuard() {
        glGetIntegerv(kGL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
        glGetIntegerv(kGL_READ_FRAMEBUFFER_BINDING, &read_fbo);
        glGetIntegerv(kGL_CURRENT_PROGRAM, &prog);
        glGetIntegerv(kGL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(kGL_ACTIVE_TEXTURE, &active_tex);
        g_gl_fn.ActiveTexture(kGL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex2d);
        g_gl_fn.ActiveTexture(kGL_TEXTURE1);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex2d_1);
        g_gl_fn.ActiveTexture(kGL_TEXTURE0);
        glGetIntegerv(kGL_PIXEL_PACK_BUFFER_BINDING, &pbo);
        glGetIntegerv(GL_PACK_ALIGNMENT, &pack_align);
        glGetIntegerv(kGL_PACK_ROW_LENGTH, &pack_row_length);
        glGetIntegerv(kGL_PACK_SKIP_ROWS, &pack_skip_rows);
        glGetIntegerv(kGL_PACK_SKIP_PIXELS, &pack_skip_pixels);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpack_align);
        glGetIntegerv(GL_READ_BUFFER, &read_buf);
        glGetIntegerv(GL_VIEWPORT, vp);
        scissor = glIsEnabled(GL_SCISSOR_TEST);
        depth_test = glIsEnabled(GL_DEPTH_TEST);
        glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
        cull_face = glIsEnabled(GL_CULL_FACE);
        blend = glIsEnabled(GL_BLEND);
        glGetIntegerv(kGL_BLEND_SRC_RGB, &blend_src_rgb);
        glGetIntegerv(kGL_BLEND_DST_RGB, &blend_dst_rgb);
        glGetIntegerv(kGL_BLEND_SRC_ALPHA, &blend_src_a);
        glGetIntegerv(kGL_BLEND_DST_ALPHA, &blend_dst_a);
    }

    ~GlStateGuard() {
        g_gl_fn.BindFramebuffer(kGL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw_fbo));
        g_gl_fn.BindFramebuffer(kGL_READ_FRAMEBUFFER, static_cast<GLuint>(read_fbo));
        g_gl_fn.UseProgram(static_cast<GLuint>(prog));
        g_gl_fn.BindVertexArray(static_cast<GLuint>(vao));
        g_gl_fn.ActiveTexture(kGL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(tex2d_1));
        g_gl_fn.ActiveTexture(kGL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(tex2d));
        g_gl_fn.ActiveTexture(static_cast<GLenum>(active_tex));
        g_gl_fn.BindBuffer(kGL_PIXEL_PACK_BUFFER, static_cast<GLuint>(pbo));
        glPixelStorei(GL_PACK_ALIGNMENT, pack_align);
        glPixelStorei(kGL_PACK_ROW_LENGTH, pack_row_length);
        glPixelStorei(kGL_PACK_SKIP_ROWS, pack_skip_rows);
        glPixelStorei(kGL_PACK_SKIP_PIXELS, pack_skip_pixels);
        glPixelStorei(GL_UNPACK_ALIGNMENT, unpack_align);
        glReadBuffer(static_cast<GLenum>(read_buf));
        glViewport(vp[0], vp[1], vp[2], vp[3]);
        if (scissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
        if (depth_test) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
        glDepthMask(depth_mask);
        if (cull_face) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
        if (blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
        g_gl_fn.BlendFuncSeparate(static_cast<GLenum>(blend_src_rgb), static_cast<GLenum>(blend_dst_rgb),
                                  static_cast<GLenum>(blend_src_a), static_cast<GLenum>(blend_dst_a));
    }
};

void release_size_dependent() {
    if (!g_gl_fn.loaded || !g_gl.hglrc || wglGetCurrentContext() != g_gl.hglrc) return;
    GlInternalScope internal_scope;
    g_gl.slots.reset_all();
    for (uint32_t i = 0; i < kPboSlots; ++i) {
        if (g_gl.color_pbo[i]) { g_gl_fn.DeleteBuffers(1, &g_gl.color_pbo[i]); g_gl.color_pbo[i] = 0; }
        if (g_gl.depth_pbo[i]) { g_gl_fn.DeleteBuffers(1, &g_gl.depth_pbo[i]); g_gl.depth_pbo[i] = 0; }
        g_gl.depth_pbo_bpp[i] = 0;
        if (g_gl.slot_fence[i]) g_gl_fn.DeleteSync(g_gl.slot_fence[i]);
        g_gl.slot_fence[i] = nullptr;
    }
    auto del_tex = [](GLuint& t) {
        if (t) { glDeleteTextures(1, &t); t = 0; }
    };
    del_tex(g_gl.out_gray_tex);
    del_tex(g_gl.out_rgba_tex);
    del_tex(g_gl.default_depth_tex);
    del_tex(g_gl.clear_snap_tex);
    g_gl.clear_snap_w = 0;
    g_gl.clear_snap_h = 0;
    g_gl.width = 0;
    g_gl.height = 0;
}

void cleanup_gl_context_objects() {
    release_size_dependent();
    if (g_gl_fn.loaded && g_gl.hglrc && wglGetCurrentContext() == g_gl.hglrc) {
        GlInternalScope internal_scope;
        if (g_gl.depth_conv_fbo) { g_gl_fn.DeleteFramebuffers(1, &g_gl.depth_conv_fbo); g_gl.depth_conv_fbo = 0; }
        if (g_gl.dummy_vao) { g_gl_fn.DeleteVertexArrays(1, &g_gl.dummy_vao); g_gl.dummy_vao = 0; }
        if (g_gl.depth_2d.prog) { g_gl_fn.DeleteProgram(g_gl.depth_2d.prog); g_gl.depth_2d.prog = 0; }
        if (g_gl.depth_msaa.prog) { g_gl_fn.DeleteProgram(g_gl.depth_msaa.prog); g_gl.depth_msaa.prog = 0; }
        if (g_gl.overlay_prog) { g_gl_fn.DeleteProgram(g_gl.overlay_prog); g_gl.overlay_prog = 0; }
        if (g_gl.font_tex) { glDeleteTextures(1, &g_gl.font_tex); g_gl.font_tex = 0; }
    }
    g_gl.initialized = false;
    g_gl_cleaned_up.store(true, std::memory_order_release);
}

GLuint create_tex2d(uint32_t w, uint32_t h, GLenum internal_fmt, GLenum fmt, GLenum type) {
    GLuint t = 0;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, kGL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, kGL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(internal_fmt),
                 static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, fmt, type, nullptr);
    return t;
}

bool ensure_pipeline(HDC hdc) {
    HGLRC ctx = wglGetCurrentContext();
    if (!ctx) return false;
    if (!load_gl_dispatch()) return false;
    if (g_gl.initialized && g_gl.hglrc != ctx) {
        const bool hooks = g_gl.hooks_installed;
        g_gl = GlState{};
        g_gl.hooks_installed = hooks;
        g_pending_draws.store(0, std::memory_order_relaxed);
    }

    if (!g_gl.initialized) {
        GlInternalScope internal_scope;
        g_gl.hglrc = ctx;
        g_gl.qpc_freq = qpc_frequency();

        g_gl_fn.GenVertexArrays(1, &g_gl.dummy_vao);
        g_gl_fn.GenFramebuffers(1, &g_gl.depth_conv_fbo);

        g_gl.depth_2d = build_depth_prog(kDepthConvertFS_2D);
        g_gl.depth_msaa = build_depth_prog(kDepthConvertFS_MSAA);

        g_gl.overlay_prog = link_program(kOverlayVS, kOverlayFS);
        if (g_gl.overlay_prog) {
            g_gl.loc_overlay_rect = g_gl_fn.GetUniformLocation(g_gl.overlay_prog, "uRect");
            g_gl.loc_overlay_tex = g_gl_fn.GetUniformLocation(g_gl.overlay_prog, "uFontTex");
        }

        g_gl.initialized = true;
        g_gl_cleaned_up.store(false, std::memory_order_release);
    }

    HWND hwnd = WindowFromDC(hdc);
    if (!hwnd) return false;
    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return false;
    const uint32_t w = static_cast<uint32_t>(rc.right - rc.left);
    const uint32_t h = static_cast<uint32_t>(rc.bottom - rc.top);
    if (w == 0 || h == 0) return false;

    if (g_gl.width != w || g_gl.height != h) {
        GlStateGuard guard;
        release_size_dependent();
        g_gl.width = w;
        g_gl.height = h;

        g_gl.out_gray_tex = create_tex2d(w, h, kGL_R8, kGL_RED, GL_UNSIGNED_BYTE);
        g_gl.out_rgba_tex = create_tex2d(w, h, kGL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE);
        g_gl.default_depth_tex = create_tex2d(w, h, kGL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT);

        const GLsizeiptr color_bytes = static_cast<GLsizeiptr>(w) * h * 4;
        g_gl_fn.GenBuffers(kPboSlots, g_gl.color_pbo);
        for (uint32_t i = 0; i < kPboSlots; ++i) {
            g_gl_fn.BindBuffer(kGL_PIXEL_PACK_BUFFER, g_gl.color_pbo[i]);
            g_gl_fn.BufferData(kGL_PIXEL_PACK_BUFFER, color_bytes, nullptr, kGL_STREAM_READ);
        }
        g_gl_fn.BindBuffer(kGL_PIXEL_PACK_BUFFER, 0);
    }
    return true;
}

void ensure_depth_pbo(uint32_t slot, uint32_t bpp) {
    if (g_gl.depth_pbo[slot] && g_gl.depth_pbo_bpp[slot] == bpp) return;
    if (g_gl.depth_pbo[slot]) {
        g_gl_fn.DeleteBuffers(1, &g_gl.depth_pbo[slot]);
        g_gl.depth_pbo[slot] = 0;
    }
    g_gl_fn.GenBuffers(1, &g_gl.depth_pbo[slot]);
    g_gl_fn.BindBuffer(kGL_PIXEL_PACK_BUFFER, g_gl.depth_pbo[slot]);
    const GLsizeiptr bytes = static_cast<GLsizeiptr>(g_gl.width) * g_gl.height * bpp;
    g_gl_fn.BufferData(kGL_PIXEL_PACK_BUFFER, bytes, nullptr, kGL_STREAM_READ);
    g_gl_fn.BindBuffer(kGL_PIXEL_PACK_BUFFER, 0);
    g_gl.depth_pbo_bpp[slot] = bpp;
}

bool copy_pbo_to(GLuint pbo, uint32_t w, uint32_t h, uint32_t bpp, uint8_t* dst, bool flip_vertical) {
    g_gl_fn.BindBuffer(kGL_PIXEL_PACK_BUFFER, pbo);
    const auto* src = static_cast<const uint8_t*>(g_gl_fn.MapBuffer(kGL_PIXEL_PACK_BUFFER, kGL_READ_ONLY));
    if (src) {
        const size_t row_bytes = static_cast<size_t>(w) * bpp;
        if (!flip_vertical) {
            std::memcpy(dst, src, row_bytes * h);
        } else {
            for (uint32_t y = 0; y < h; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * row_bytes,
                            src + static_cast<size_t>(h - 1 - y) * row_bytes, row_bytes);
            }
        }
        const bool valid = g_gl_fn.UnmapBuffer(kGL_PIXEL_PACK_BUFFER) == GL_TRUE;
        g_gl_fn.BindBuffer(kGL_PIXEL_PACK_BUFFER, 0);
        return valid;
    }
    g_gl_fn.BindBuffer(kGL_PIXEL_PACK_BUFFER, 0);
    return false;
}

void draw_fps_overlay(double fps, double rec_fps, bool recording, RecordingActivity activity,
                      int64_t now_qpc, int64_t qpc_freq, OverlayCorner corner) {
    if (!g_gl.overlay_prog || g_gl.width == 0 || g_gl.height == 0) return;

    const bool text_changed = g_gl.overlay_cache.update(fps, rec_fps, recording, activity, now_qpc, qpc_freq);
    const uint32_t bw = g_gl.overlay_cache.bw;
    const uint32_t bh = g_gl.overlay_cache.bh;

    const bool recreated = (!g_gl.font_tex || g_gl.font_w != bw || g_gl.font_h != bh);
    if (recreated) {
        if (g_gl.font_tex) glDeleteTextures(1, &g_gl.font_tex);
        g_gl.font_tex = create_tex2d(bw, bh, kGL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE);
        g_gl.font_w = bw;
        g_gl.font_h = bh;
    }
    g_gl_fn.ActiveTexture(kGL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_gl.font_tex);
    if (text_changed || recreated) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(bw), static_cast<GLsizei>(bh),
                        GL_RGBA, GL_UNSIGNED_BYTE, g_gl.overlay_cache.rgba.data());
    }

    float ndc_rect[4]{};
    compute_overlay_ndc_rect(bw, bh, g_gl.width, g_gl.height, corner, ndc_rect);

    g_gl_fn.BindFramebuffer(kGL_DRAW_FRAMEBUFFER, 0);
    glViewport(0, 0, static_cast<GLsizei>(g_gl.width), static_cast<GLsizei>(g_gl.height));
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    g_gl_fn.BlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);

    g_gl_fn.UseProgram(g_gl.overlay_prog);
    g_gl_fn.Uniform4f(g_gl.loc_overlay_rect, ndc_rect[0], ndc_rect[1], ndc_rect[2], ndc_rect[3]);
    g_gl_fn.Uniform1i(g_gl.loc_overlay_tex, 0);
    g_gl_fn.BindVertexArray(g_gl.dummy_vao);
    glDrawArrays(GL_TRIANGLES, 0, 6);
}

void flush_pending_slots(SharedConfig* cfg, LONG generation) {
    while (true) {
        const uint32_t read_slot = g_gl.slots.pick_oldest_pending(generation);
        if (read_slot >= kPboSlots) break;
        const GLenum wait = g_gl_fn.ClientWaitSync(g_gl.slot_fence[read_slot], 0, 0);
        if (wait == kGL_TIMEOUT_EXPIRED) break;
        if (wait == kGL_WAIT_FAILED) {
            g_gl_fn.DeleteSync(g_gl.slot_fence[read_slot]);
            g_gl.slot_fence[read_slot] = nullptr;
            g_gl.slots.slots[read_slot].pending = false;
            continue;
        }

        const auto& meta = g_gl.slots.slots[read_slot];
        const bool has_color = meta.has_color && g_gl.color_pbo[read_slot];
        const bool has_depth = meta.has_depth && g_gl.depth_pbo[read_slot];
        const bool published = g_gl.slots.try_publish_slot(
            read_slot, g_ipc_ring, cfg, g_gl.frame_idx, g_gl.qpc_freq, g_gl.width, g_gl.height,
            [&](uint8_t* dst) -> bool {
                return has_color && copy_pbo_to(g_gl.color_pbo[read_slot], g_gl.width, g_gl.height, 4, dst, true);
            },
            [&](uint8_t* dst) -> bool {
                return has_depth && copy_pbo_to(g_gl.depth_pbo[read_slot], g_gl.width, g_gl.height,
                                                g_gl.depth_pbo_bpp[read_slot], dst, false);
            });
        if (!published) break;
        g_gl_fn.DeleteSync(g_gl.slot_fence[read_slot]);
        g_gl.slot_fence[read_slot] = nullptr;
    }
}

void capture_frame(SharedConfig* cfg, uint32_t write_slot, int64_t now_qpc, bool preview_only, LONG generation) {
    if (write_slot >= kPboSlots) return;

    const bool want_depth = (cfg && cfg->depth_enabled != 0);
    const uint32_t mode = cfg ? static_cast<uint32_t>(cfg->depth_mode) : static_cast<uint32_t>(DepthMode::Rgb24Lossless);
    bool captured_depth = false;
    uint32_t depth_bpp = 0;
    uint32_t depth_src_w = 0, depth_src_h = 0;
    uint32_t capture_flags = kCaptureFlagNone;

    DepthCandidate cand{};
    const bool has_cand = select_depth_candidate(g_gl.heuristic.ranked_candidates(), cfg, g_gl.depth_sel, cand);

    if (want_depth && has_cand && g_gl.depth_conv_fbo) {
        GLuint depth_tex = 0;
        GLuint post_tex = 0;
        bool multisampled = false;
        bool using_clear_snap = false;
        depth_src_w = cand.width;
        depth_src_h = cand.height;
        if (cand.width != g_gl.width || cand.height != g_gl.height) capture_flags |= kCaptureFlagResMismatch;
        if (g_gl.clear_snap_valid_this_frame && g_gl.clear_snap_key == cand.key &&
            g_gl.clear_snap_tex && g_gl.heuristic.prefer_clear_snap(cand.key)) {
            depth_tex = g_gl.clear_snap_tex;
            using_clear_snap = true;
            capture_flags |= kCaptureFlagClearSnapUsed;
            if (g_gl.heuristic.draws_after_clear(cand.key) > 0 && std::isfinite(g_gl.observed_clear_depth)) {
                if (cand.key == kDefaultFboDepthKey) {
                    g_gl_fn.BindFramebuffer(kGL_READ_FRAMEBUFFER, 0);
                    glBindTexture(GL_TEXTURE_2D, g_gl.default_depth_tex);
                    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                                        static_cast<GLsizei>(g_gl.width), static_cast<GLsizei>(g_gl.height));
                    post_tex = g_gl.default_depth_tex;
                } else {
                    bool post_msaa = false;
                    for (const auto& [fbo_id, info] : g_gl.fbo_depths) {
                        if (info.tex == static_cast<GLuint>(cand.key)) { post_msaa = info.multisampled; break; }
                    }
                    if (!post_msaa) post_tex = static_cast<GLuint>(cand.key);
                }
            }
        } else if (cand.key == kDefaultFboDepthKey) {
            g_gl_fn.BindFramebuffer(kGL_READ_FRAMEBUFFER, 0);
            glBindTexture(GL_TEXTURE_2D, g_gl.default_depth_tex);
            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                                static_cast<GLsizei>(g_gl.width), static_cast<GLsizei>(g_gl.height));
            depth_tex = g_gl.default_depth_tex;
        } else {
            depth_tex = static_cast<GLuint>(cand.key);
            for (const auto& [fbo_id, info] : g_gl.fbo_depths) {
                if (info.tex == depth_tex) {
                    multisampled = info.multisampled;
                    break;
                }
            }
        }
        if (multisampled) capture_flags |= kCaptureFlagMsaaDepth;

        const DepthProg& dp = (multisampled && g_gl.depth_msaa.prog) ? g_gl.depth_msaa : g_gl.depth_2d;
        if (depth_tex != 0 && dp.prog) {
            depth_bpp = (mode == static_cast<uint32_t>(DepthMode::Gray8)) ? 1 : 4;
            const GLuint out_tex = (depth_bpp == 1) ? g_gl.out_gray_tex : g_gl.out_rgba_tex;

            g_gl_fn.BindFramebuffer(kGL_DRAW_FRAMEBUFFER, g_gl.depth_conv_fbo);
            g_gl_fn.FramebufferTexture2D(kGL_DRAW_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out_tex, 0);
            if (g_gl_fn.CheckFramebufferStatus(kGL_DRAW_FRAMEBUFFER) == kGL_FRAMEBUFFER_COMPLETE) {
                const GLenum tex_target = multisampled ? kGL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D;
                g_gl_fn.ActiveTexture(kGL_TEXTURE0);
                glBindTexture(tex_target, depth_tex);
                GLint prev_cmp = GL_NONE, prev_min = GL_NEAREST, prev_mag = GL_NEAREST;
                if (!multisampled) {
                    glGetTexParameteriv(GL_TEXTURE_2D, kGL_TEXTURE_COMPARE_MODE, &prev_cmp);
                    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &prev_min);
                    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &prev_mag);
                    glTexParameteri(GL_TEXTURE_2D, kGL_TEXTURE_COMPARE_MODE, GL_NONE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                }
                const bool composite_post = using_clear_snap && (post_tex != 0) && !multisampled;
                const GLuint bound_post = composite_post ? post_tex : depth_tex;
                g_gl_fn.ActiveTexture(kGL_TEXTURE1);
                glBindTexture(tex_target, bound_post);
                GLint prev_post_cmp = GL_NONE, prev_post_min = GL_NEAREST, prev_post_mag = GL_NEAREST;
                if (composite_post && post_tex != depth_tex) {
                    glGetTexParameteriv(GL_TEXTURE_2D, kGL_TEXTURE_COMPARE_MODE, &prev_post_cmp);
                    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &prev_post_min);
                    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &prev_post_mag);
                    glTexParameteri(GL_TEXTURE_2D, kGL_TEXTURE_COMPARE_MODE, GL_NONE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                }
                glViewport(0, 0, static_cast<GLsizei>(g_gl.width), static_cast<GLsizei>(g_gl.height));
                glDisable(GL_SCISSOR_TEST);
                glDisable(GL_DEPTH_TEST);
                glDisable(GL_CULL_FACE);
                glDisable(GL_BLEND);

                const auto p = make_depth_convert_params(g_gl.width, g_gl.height, cand.width, cand.height, mode, cfg, &cand.region,
                                                         composite_post, g_gl.observed_clear_depth);
                const float uv_scale_x = cand.width ? (p.source_scale_x * static_cast<float>(g_gl.width) / static_cast<float>(cand.width)) : 1.0f;
                const float uv_scale_y = cand.height ? (p.source_scale_y * static_cast<float>(g_gl.height) / static_cast<float>(cand.height)) : 1.0f;
                const float uv_off_x = cand.width ? (p.source_left / static_cast<float>(cand.width)) : 0.0f;
                const float uv_off_y = cand.height ? (p.source_top / static_cast<float>(cand.height)) : 0.0f;

                g_gl_fn.UseProgram(dp.prog);
                g_gl_fn.Uniform1i(dp.depth_tex, 0);
                if (dp.post_depth_tex >= 0) g_gl_fn.Uniform1i(dp.post_depth_tex, 1);
                g_gl_fn.Uniform1i(dp.mode, static_cast<GLint>(mode));
                g_gl_fn.Uniform1i(dp.linearize, static_cast<GLint>(p.linearize));
                g_gl_fn.Uniform1i(dp.reversed_z, static_cast<GLint>(p.reversed_z));
                g_gl_fn.Uniform1f(dp.z_near, p.z_near);
                g_gl_fn.Uniform1f(dp.z_far, p.z_far);
                g_gl_fn.Uniform2f(dp.source_scale, uv_scale_x, uv_scale_y);
                g_gl_fn.Uniform2f(dp.source_offset, uv_off_x, uv_off_y);
                if (dp.composite_post_clear >= 0) g_gl_fn.Uniform1i(dp.composite_post_clear, static_cast<GLint>(p.composite_post_clear));
                if (dp.clear_depth >= 0) g_gl_fn.Uniform1f(dp.clear_depth, p.clear_depth);

                g_gl_fn.BindVertexArray(g_gl.dummy_vao);
                glDrawArrays(GL_TRIANGLES, 0, 3);

                if (composite_post && post_tex != depth_tex) {
                    g_gl_fn.ActiveTexture(kGL_TEXTURE1);
                    glTexParameteri(GL_TEXTURE_2D, kGL_TEXTURE_COMPARE_MODE, prev_post_cmp);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, prev_post_min);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, prev_post_mag);
                }
                if (!multisampled) {
                    g_gl_fn.ActiveTexture(kGL_TEXTURE0);
                    glTexParameteri(GL_TEXTURE_2D, kGL_TEXTURE_COMPARE_MODE, prev_cmp);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, prev_min);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, prev_mag);
                }
                ensure_depth_pbo(write_slot, depth_bpp);
                g_gl_fn.BindFramebuffer(kGL_READ_FRAMEBUFFER, g_gl.depth_conv_fbo);
                glReadBuffer(kGL_COLOR_ATTACHMENT0);
                glPixelStorei(GL_PACK_ALIGNMENT, 1);
                glPixelStorei(kGL_PACK_ROW_LENGTH, 0);
                glPixelStorei(kGL_PACK_SKIP_ROWS, 0);
                glPixelStorei(kGL_PACK_SKIP_PIXELS, 0);
                g_gl_fn.BindBuffer(kGL_PIXEL_PACK_BUFFER, g_gl.depth_pbo[write_slot]);
                glReadPixels(0, 0, static_cast<GLsizei>(g_gl.width), static_cast<GLsizei>(g_gl.height),
                             (depth_bpp == 1) ? kGL_RED : GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                g_gl_fn.BindBuffer(kGL_PIXEL_PACK_BUFFER, 0);
                captured_depth = true;
            }
        }
    }

    if (want_depth && !captured_depth) return;
    const bool capture_color = !preview_only || (cfg->preview_pair_generation != generation);
    if (capture_color) {
        // Bind default framebuffer (FBO 0) BEFORE querying GL_DOUBLEBUFFER; querying while
        // depth_conv_fbo is bound returns GL_FALSE and wrongly selects GL_FRONT (1 frame stale + overlay).
        g_gl_fn.BindFramebuffer(kGL_DRAW_FRAMEBUFFER, 0);
        g_gl_fn.BindFramebuffer(kGL_READ_FRAMEBUFFER, 0);
        GLboolean dbl = GL_FALSE;
        glGetBooleanv(GL_DOUBLEBUFFER, &dbl);
        glReadBuffer(dbl ? GL_BACK : GL_FRONT);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glPixelStorei(kGL_PACK_ROW_LENGTH, 0);
        glPixelStorei(kGL_PACK_SKIP_ROWS, 0);
        glPixelStorei(kGL_PACK_SKIP_PIXELS, 0);
        g_gl_fn.BindBuffer(kGL_PIXEL_PACK_BUFFER, g_gl.color_pbo[write_slot]);
        glReadPixels(0, 0, static_cast<GLsizei>(g_gl.width), static_cast<GLsizei>(g_gl.height),
                     kGL_BGRA, GL_UNSIGNED_BYTE, nullptr);
        g_gl_fn.BindBuffer(kGL_PIXEL_PACK_BUFFER, 0);
    }

    if (g_gl.slot_fence[write_slot]) {
        g_gl_fn.DeleteSync(g_gl.slot_fence[write_slot]);
        g_gl.slot_fence[write_slot] = nullptr;
    }
    g_gl.slot_fence[write_slot] = g_gl_fn.FenceSync(kGL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (g_gl.slot_fence[write_slot]) {
        g_gl.slots.mark_queued(write_slot, now_qpc, generation, preview_only, mode,
                               capture_color, captured_depth, depth_bpp, false,
                               g_gl.frame_idx, depth_src_w, depth_src_h, 0,
                               g_gl.observed_clear_depth, capture_flags);
    }
}

void flush_pending_draws_locked() {
    const uint32_t count = g_pending_draws.exchange(0, std::memory_order_acq_rel);
    if (count == 0 || g_gl.width == 0 || g_gl.height == 0) {
        return;
    }
    if (g_gl.current_draw_fbo == 0) {
        g_gl.heuristic.record_draws(kDefaultFboDepthKey, count, g_gl.width, g_gl.height, g_gl.width, g_gl.height);
        g_gl.heuristic.set_region(kDefaultFboDepthKey, g_gl.render_region);
    } else {
        auto it = g_gl.fbo_depths.find(g_gl.current_draw_fbo);
        if (it != g_gl.fbo_depths.end() && it->second.tex != 0) {
            const uintptr_t key = static_cast<uintptr_t>(it->second.tex);
            g_gl.heuristic.record_draws(key, count, it->second.width, it->second.height, g_gl.width, g_gl.height);
            g_gl.heuristic.set_region(key, g_gl.render_region);
        }
    }
}

void record_active_draw() {
    if (g_in_gl_hook ||
        !g_gl_capture_active.load(std::memory_order_relaxed) ||
        unload_requested().load(std::memory_order_relaxed)) {
        return;
    }
    // Batch draw counts on the active FBO; flushed on FBO/viewport/clear/swap boundaries.
    if (g_pending_draws.load(std::memory_order_relaxed) < 100000) {
        g_pending_draws.fetch_add(1, std::memory_order_relaxed);
    }
}

// Hook implementations
BOOL WINAPI hkWglSwapBuffers(HDC hdc) {
    DetourScope detour;
    if (unload_requested().load(std::memory_order_acquire)) {
        std::lock_guard lock(g_mutex);
        g_gl_capture_active.store(false, std::memory_order_release);
        if (g_gl.initialized && wglGetCurrentContext() == g_gl.hglrc) {
            cleanup_gl_context_objects();
        }
        return oWglSwapBuffers(hdc);
    }
    {
        std::lock_guard lock(g_mutex);
        flush_pending_draws_locked();
        ensure_ipc_connected(g_config_view, g_ipc_ring);
        SharedConfig* cfg = g_config_view.get();
        const LONG generation = cfg ? cfg->capture_generation : -1;
        HWND hwnd = WindowFromDC(hdc);
        RECT rc{};
        const bool rect_ok = hwnd && GetClientRect(hwnd, &rc);
        const uint32_t w = rect_ok ? static_cast<uint32_t>(rc.right - rc.left) : 0;
        const uint32_t h = rect_ok ? static_cast<uint32_t>(rc.bottom - rc.top) : 0;
        const bool selected = cfg &&
            register_and_is_selected_swapchain(cfg, reinterpret_cast<uint64_t>(hwnd ? hwnd : reinterpret_cast<HWND>(hdc)), w, h, hwnd);
        const bool capture_or_overlay = selected &&
            (cfg->recording || cfg->preview_enabled || cfg->overlay_enabled);
        g_gl_capture_active.store(capture_or_overlay, std::memory_order_release);
        if (capture_or_overlay && ensure_pipeline(hdc)) {
            int64_t now_qpc = 0;
            const double fps = tick_fps_and_telemetry(cfg, 2, g_gl.last_qpc, g_gl.qpc_freq,
                                                      g_gl.smoothed_fps, g_gl.depth_sel, now_qpc);

            const bool ipc_active = (cfg && (cfg->recording != 0 || cfg->preview_enabled != 0) && g_ipc_ring.event_handle() != nullptr);
            const bool has_pending = ipc_active && (g_gl.slots.pick_oldest_pending(generation) < kPboSlots);
            if (!ipc_active) g_gl.slots.reset_all();

            // Drain completed PBOs before acquiring a free slot so back-to-back captures can reuse slots immediately.
            std::optional<GlStateGuard> guard;
            if (has_pending) {
                guard.emplace();
                flush_pending_slots(cfg, generation);
            }

            const uint32_t write_slot = g_gl.slots.acquire_free_slot();
            const auto decision = decide_capture(cfg, g_ipc_ring, write_slot < kPboSlots, now_qpc, g_gl.qpc_freq, g_gl.cadence);
            const bool draw_overlay = (cfg && cfg->overlay_enabled != 0);

            if (decision.capture_now() || draw_overlay) {
                if (!guard) guard.emplace();
                if (decision.capture_now()) {
                    capture_frame(cfg, write_slot, now_qpc, decision.is_preview, generation);
                }
                if (draw_overlay) {
                    const double rec_fps = static_cast<double>(cfg->actual_rec_fps_x10) / 10.0;
                    draw_fps_overlay(fps, rec_fps, cfg->recording != 0, recording_activity(cfg), now_qpc, g_gl.qpc_freq,
                                     static_cast<OverlayCorner>(cfg->overlay_corner));
                }
            }

            g_gl.frame_idx++;
            g_gl.heuristic.end_frame_prune();
            g_gl.heuristic.begin_frame(g_gl.frame_idx);
            g_gl.clear_snap_valid_this_frame = false;
        }
    }
    return oWglSwapBuffers(hdc);
}

template <size_t V>
void APIENTRY hkGlBindFramebuffer(GLenum target, GLuint framebuffer) {
    DetourScope detour;
    if (!g_in_gl_hook &&
        !unload_requested().load(std::memory_order_acquire) &&
        (target == kGL_FRAMEBUFFER || target == kGL_DRAW_FRAMEBUFFER)) {
        std::lock_guard lock(g_mutex);
        flush_pending_draws_locked();
        g_gl.current_draw_fbo = framebuffer;
    }
    oGlBindFramebuffer[V](target, framebuffer);
}

template <size_t V>
void APIENTRY hkGlFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level) {
    DetourScope detour;
    oGlFramebufferTexture2D[V](target, attachment, textarget, texture, level);
    if (!g_in_gl_hook &&
        !unload_requested().load(std::memory_order_acquire) &&
        (target == kGL_FRAMEBUFFER || target == kGL_DRAW_FRAMEBUFFER) &&
        (attachment == kGL_DEPTH_ATTACHMENT || attachment == kGL_DEPTH_STENCIL_ATTACHMENT)) {
        std::lock_guard lock(g_mutex);
        if (texture == 0) {
            g_gl.fbo_depths.erase(g_gl.current_draw_fbo);
        } else {
            GlInternalScope internal_scope;
            const bool msaa = (textarget == kGL_TEXTURE_2D_MULTISAMPLE);
            const GLenum bind_target = msaa ? kGL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D;
            const GLenum binding_enum = msaa ? kGL_TEXTURE_BINDING_2D_MULTISAMPLE : GL_TEXTURE_BINDING_2D;
            GLint tw = 0, th = 0, prev_tex = 0;
            glGetIntegerv(binding_enum, &prev_tex);
            glBindTexture(bind_target, texture);
            glGetTexLevelParameteriv(bind_target, level, kGL_TEXTURE_WIDTH, &tw);
            glGetTexLevelParameteriv(bind_target, level, kGL_TEXTURE_HEIGHT, &th);
            glBindTexture(bind_target, static_cast<GLuint>(prev_tex));
            g_gl.fbo_depths[g_gl.current_draw_fbo] = {texture, static_cast<uint32_t>(tw), static_cast<uint32_t>(th), msaa};
        }
    }
}

void APIENTRY hkGlViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    DetourScope detour;
    if (!g_in_gl_hook &&
        !unload_requested().load(std::memory_order_acquire) &&
        g_gl_capture_active.load(std::memory_order_relaxed)) {
        std::lock_guard lock(g_mutex);
        flush_pending_draws_locked();
        g_gl.render_region = {static_cast<float>(x), static_cast<float>(y),
                              static_cast<float>(width), static_cast<float>(height)};
    }
    oGlViewport(x, y, width, height);
}

void APIENTRY hkGlClear(GLbitfield mask) {
    DetourScope detour;
    if (!g_in_gl_hook &&
        !unload_requested().load(std::memory_order_acquire) &&
        (mask & GL_DEPTH_BUFFER_BIT) && g_gl_capture_active.load(std::memory_order_relaxed) && g_gl.width > 0) {
        std::lock_guard lock(g_mutex);
        flush_pending_draws_locked();
        uintptr_t key = 0;
        uint32_t w = 0, h = 0;
        if (g_gl.current_draw_fbo == 0) {
            key = kDefaultFboDepthKey;
            w = g_gl.width;
            h = g_gl.height;
        } else {
            auto it = g_gl.fbo_depths.find(g_gl.current_draw_fbo);
            if (it != g_gl.fbo_depths.end() && it->second.tex != 0) {
                key = static_cast<uintptr_t>(it->second.tex);
                w = it->second.width;
                h = it->second.height;
            }
        }
        if (key != 0) {
            SharedConfig* cfg = g_config_view.get();
            const bool want_depth = (cfg && cfg->depth_enabled != 0);
            if (want_depth) {
                const auto ranked = g_gl.heuristic.ranked_candidates();
                const uint64_t target_key = active_depth_key_for_clear(ranked, g_gl.depth_sel);
                if (target_key == key || target_key == 0) {
                    GLfloat clear_d = 1.0f;
                    glGetFloatv(GL_DEPTH_CLEAR_VALUE, &clear_d);
                    g_gl.observed_clear_depth = clear_d;
                    write_observed_clear_depth(cfg, clear_d);
                }
                if (target_key == key && g_gl.heuristic.should_snapshot_before_clear(key, 1) && g_gl_fn.loaded) {
                    GlInternalScope internal_scope;
                    if (g_gl.clear_snap_tex && (g_gl.clear_snap_w != w || g_gl.clear_snap_h != h)) {
                        glDeleteTextures(1, &g_gl.clear_snap_tex);
                        g_gl.clear_snap_tex = 0;
                        g_gl.clear_snap_valid_this_frame = false;
                    }
                    if (!g_gl.clear_snap_tex) {
                        g_gl.clear_snap_tex = create_tex2d(w, h, kGL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT);
                        g_gl.clear_snap_w = w;
                        g_gl.clear_snap_h = h;
                    }
                    if (g_gl.clear_snap_tex) {
                        GLint prev_read = 0, prev_tex = 0;
                        glGetIntegerv(kGL_READ_FRAMEBUFFER_BINDING, &prev_read);
                        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
                        g_gl_fn.BindFramebuffer(kGL_READ_FRAMEBUFFER, g_gl.current_draw_fbo);
                        glBindTexture(GL_TEXTURE_2D, g_gl.clear_snap_tex);
                        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
                        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex));
                        g_gl_fn.BindFramebuffer(kGL_READ_FRAMEBUFFER, static_cast<GLuint>(prev_read));
                        g_gl.clear_snap_key = key;
                        g_gl.clear_snap_valid_this_frame = true;
                    }
                }
            }
            g_gl.heuristic.record_clear(key, w, h, g_gl.width, g_gl.height);
        }
    }
    oGlClear(mask);
}

void APIENTRY hkGlDrawArrays(GLenum mode, GLint first, GLsizei count) {
    DetourScope detour;
    record_active_draw();
    oGlDrawArrays(mode, first, count);
}

void APIENTRY hkGlDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    DetourScope detour;
    record_active_draw();
    oGlDrawElements(mode, count, type, indices);
}

void APIENTRY hkGlEnd() {
    DetourScope detour;
    record_active_draw();
    oGlEnd();
}

template <size_t V>
void APIENTRY hkGlDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei instancecount) {
    DetourScope detour;
    record_active_draw();
    oGlDrawArraysInstanced[V](mode, first, count, instancecount);
}

template <size_t V>
void APIENTRY hkGlDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei instancecount) {
    DetourScope detour;
    record_active_draw();
    oGlDrawElementsInstanced[V](mode, count, type, indices, instancecount);
}

template <typename Pfn>
void install_gl_ext_hook(PROC real, void* detour, Pfn& orig_slot) {
    if (!real) return;
    std::lock_guard lifecycle_lock(hook_lifecycle_mutex());
    if (unload_requested().load(std::memory_order_acquire)) return;
    std::lock_guard lock(g_mutex);
    void* target = reinterpret_cast<void*>(real);
    if (orig_slot || g_hooked_gl_procs.contains(target)) return;
    if (MH_CreateHook(target, detour, reinterpret_cast<void**>(&orig_slot)) == MH_OK) {
        if (MH_EnableHook(target) == MH_OK) {
            g_hooked_gl_procs.insert(target);
        } else {
            orig_slot = nullptr;
        }
    }
}

PROC WINAPI hkWglGetProcAddress(LPCSTR name) {
    DetourScope detour;
    PROC real = oWglGetProcAddress(name);
    if (!real || !name || unload_requested().load(std::memory_order_acquire)) return real;

    // Hook the driver's real function pointer via MinHook and return `real` to the app
    // so unloading depth_hook.dll never leaves dangling pointers inside the target process.
    if (std::strcmp(name, "glBindFramebuffer") == 0) {
        install_gl_ext_hook(real, reinterpret_cast<void*>(&hkGlBindFramebuffer<0>), oGlBindFramebuffer[0]);
    } else if (std::strcmp(name, "glBindFramebufferEXT") == 0) {
        install_gl_ext_hook(real, reinterpret_cast<void*>(&hkGlBindFramebuffer<1>), oGlBindFramebuffer[1]);
    } else if (std::strcmp(name, "glFramebufferTexture2D") == 0) {
        install_gl_ext_hook(real, reinterpret_cast<void*>(&hkGlFramebufferTexture2D<0>), oGlFramebufferTexture2D[0]);
    } else if (std::strcmp(name, "glFramebufferTexture2DEXT") == 0) {
        install_gl_ext_hook(real, reinterpret_cast<void*>(&hkGlFramebufferTexture2D<1>), oGlFramebufferTexture2D[1]);
    } else if (std::strcmp(name, "glDrawArraysInstanced") == 0) {
        install_gl_ext_hook(real, reinterpret_cast<void*>(&hkGlDrawArraysInstanced<0>), oGlDrawArraysInstanced[0]);
    } else if (std::strcmp(name, "glDrawArraysInstancedARB") == 0) {
        install_gl_ext_hook(real, reinterpret_cast<void*>(&hkGlDrawArraysInstanced<1>), oGlDrawArraysInstanced[1]);
    } else if (std::strcmp(name, "glDrawElementsInstanced") == 0) {
        install_gl_ext_hook(real, reinterpret_cast<void*>(&hkGlDrawElementsInstanced<0>), oGlDrawElementsInstanced[0]);
    } else if (std::strcmp(name, "glDrawElementsInstancedARB") == 0) {
        install_gl_ext_hook(real, reinterpret_cast<void*>(&hkGlDrawElementsInstanced<1>), oGlDrawElementsInstanced[1]);
    }
    return real;
}

} // namespace

bool install_gl_hooks() {
    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    if (!gl) return false;

    std::lock_guard lifecycle_lock(hook_lifecycle_mutex());
    if (unload_requested().load(std::memory_order_acquire)) return false;

    auto hook_export = [&](const char* name, void* detour, void** orig) {
        if (FARPROC proc = GetProcAddress(gl, name)) {
            MH_CreateHook(reinterpret_cast<void*>(proc), detour, orig);
        }
    };

    hook_export("wglSwapBuffers", reinterpret_cast<void*>(&hkWglSwapBuffers), reinterpret_cast<void**>(&oWglSwapBuffers));
    hook_export("wglGetProcAddress", reinterpret_cast<void*>(&hkWglGetProcAddress), reinterpret_cast<void**>(&oWglGetProcAddress));
    hook_export("glClear", reinterpret_cast<void*>(&hkGlClear), reinterpret_cast<void**>(&oGlClear));
    hook_export("glViewport", reinterpret_cast<void*>(&hkGlViewport), reinterpret_cast<void**>(&oGlViewport));
    hook_export("glDrawArrays", reinterpret_cast<void*>(&hkGlDrawArrays), reinterpret_cast<void**>(&oGlDrawArrays));
    hook_export("glDrawElements", reinterpret_cast<void*>(&hkGlDrawElements), reinterpret_cast<void**>(&oGlDrawElements));
    hook_export("glEnd", reinterpret_cast<void*>(&hkGlEnd), reinterpret_cast<void**>(&oGlEnd));

    g_gl.hooks_installed = (MH_EnableHook(MH_ALL_HOOKS) == MH_OK);
    return g_gl.hooks_installed;
}

bool gl_cleanup_finished() {
    return g_gl_cleaned_up.load(std::memory_order_acquire);
}

void remove_gl_hooks() {
    std::lock_guard lock(g_mutex);
    g_gl_capture_active.store(false, std::memory_order_release);
    g_pending_draws.store(0, std::memory_order_relaxed);
    cleanup_gl_context_objects();
    g_hooked_gl_procs.clear();
    g_gl = GlState{};
}

} // namespace dr
