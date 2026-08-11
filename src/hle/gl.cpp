#include "cpu.h"
#include "dispatch.h"
#include <SDL2/SDL.h>
// SDL_opengl.h pulls in <windows.h> in the right order on MSVC (so GL/gl.h's
// WINGDIAPI/APIENTRY are defined) and bundles SDL_opengl_glext.h, which supplies
// the GL 2.0+/glext typedefs and tokens we resolve via SDL_GL_GetProcAddress.
#include <SDL2/SDL_opengl.h>
#include <algorithm>
#include <functional>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

// GL ES 2.0 -> host desktop GL (compatibility profile from SDL). The binary's GL
// symbols are suffixed `_2` (e.g. glClear_2); we strip the suffix, resolve the
// host fn via SDL_GL_GetProcAddress, and marshal args from guest regs.
//
// Two ES->desktop gaps handled here:
//  * Mali binary shaders -> we force the GLSL-source path (GL_SHADER_COMPILER=1,
//    NUM_SHADER_BINARY_FORMATS=0) and translate glShaderSource from guest memory.
//  * Client-side vertex arrays (guest pointers) -> recorded at
//    glVertexAttribPointer and copied guest->host at glDrawElements/glDrawArrays.

namespace {

SDL_Window* g_window = nullptr;
void fit_window(GLint x, GLint y, GLsizei w, GLsizei h); // defined in the ES1 section

// ---- host GL entry points (resolved lazily) ----
template <class F>
F host(const char* name) {
    static std::map<std::string, void*> cache;
    auto it = cache.find(name);
    if (it != cache.end()) {
        return (F)it->second;
    }
    void* p = SDL_GL_GetProcAddress(name);
    cache[name] = p;
    return (F)p;
}

// ---- client vertex-attrib array state (for deferred translation) ----
struct AttribArray {
    bool enabled = false;
    uint32_t guest_ptr = 0;
    GLint size = 4;
    GLenum type = GL_FLOAT;
    GLboolean norm = GL_FALSE;
    GLsizei stride = 0;
};
std::map<GLuint, AttribArray> g_attribs;

uint32_t type_size(GLenum t) {
    switch (t) {
    case GL_FLOAT: return 4;
    case GL_UNSIGNED_BYTE:
    case GL_BYTE: return 1;
    case GL_UNSIGNED_SHORT:
    case GL_SHORT: return 2;
    default: return 4;
    }
}

// Host GL objects for client-array translation. WSLg/D3D12 gives a core-profile
// context, where client-side arrays are illegal -- so we upload guest arrays into
// real VBOs bound under a VAO and draw with buffer offsets.
GLuint g_vao = 0, g_ebo = 0;
std::map<GLuint, GLuint> g_vbo; // per attrib-location VBO

typedef void (*genfn)(GLsizei, GLuint*);
typedef void (*bindfn)(GLenum, GLuint);
typedef void (*datafn)(GLenum, GLsizeiptr, const void*, GLenum);
void ensure_vao() {
    if (!g_vao) {
        host<void (*)(GLsizei, GLuint*)>("glGenVertexArrays")(1, &g_vao);
    }
    host<void (*)(GLuint)>("glBindVertexArray")(g_vao);
}

// ============================ GL handlers ============================
void gl_clearcolor(Cpu& c) { glClearColor(c.argf32(0), c.argf32(1), c.argf32(2), c.argf32(3)); }
void gl_clear(Cpu& c) { glClear(c.arg32(0)); }
void gl_viewport(Cpu& c) {
    GLint x = c.arg32(0), y = c.arg32(1);
    GLsizei w = c.arg32(2), h = c.arg32(3);
    fit_window(x, y, w, h);
    glViewport(x, y, w, h);
}
void gl_enable(Cpu& c) { glEnable(c.arg32(0)); }
void gl_disable(Cpu& c) { glDisable(c.arg32(0)); }
void gl_finish(Cpu&) { glFinish(); }
void gl_geterror(Cpu& c) { c.set_ret32(glGetError()); }

// Force the GLSL-source shader path (Mali binary shaders don't exist on desktop).
void gl_getbooleanv(Cpu& c) {
    GLenum pn = c.arg32(0);
    uint32_t out = c.arg32(1);
    uint8_t v = (pn == GL_SHADER_COMPILER) ? 1 : 0;
    c.write_mem(out, &v, 1);
}
// Number of values glGetIntegerv writes for a pname (most are 1; some are 2/4).
int getiv_count(GLenum pn) {
    switch (pn) {
    case 0x0BA2:
    case 0x0C10: return 4; // VIEWPORT, SCISSOR_BOX
    case 0x0D3A:
    case 0x0B12:
    case 0x846D:
    case 0x846E: return 2; // MAX_VIEWPORT_DIMS, ranges
    default: return 1;
    }
}
void getiv_into_guest(Cpu& c, GLenum pn, uint32_t out) {
    // glGetIntegerv writes a pname-dependent number of GLints into the caller's
    // buffer. getiv_count() is only how many we forward to the *guest*; the host
    // driver writes as many as the pname implies regardless. Most pnames write
    // <=4, but GL_COMPRESSED_TEXTURE_FORMATS writes GL_NUM_COMPRESSED_TEXTURE_
    // FORMATS entries (20+ on desktop GL) -- so size the scratch buffer to what
    // the driver will actually write, or it smashes the stack (MSVC /GS fastfail
    // on Windows; silent corruption elsewhere).
    auto host_getiv = host<void (*)(GLenum, GLint*)>("glGetIntegerv");
    size_t cap = 16;
    if (pn == 0x86A3 /*GL_COMPRESSED_TEXTURE_FORMATS*/) {
        GLint nf = 0;
        host_getiv(0x86A2 /*GL_NUM_COMPRESSED_TEXTURE_FORMATS*/, &nf);
        if (nf > (GLint)cap) {
            cap = (size_t)nf;
        }
    }
    std::vector<GLint> v(cap, 0);
    host_getiv(pn, v.data());
    int n = getiv_count(pn);
    for (int i = 0; i < n; i++) {
        c.write_u32(out + i * 4, (uint32_t)v[i]);
    }
}
void gl_getintegerv(Cpu& c) {
    GLenum pn = c.arg32(0);
    uint32_t out = c.arg32(1);
    if (pn == 0x8DF9 /*GL_NUM_SHADER_BINARY_FORMATS*/) {
        c.write_u32(out, 0);
        return;
    }
    getiv_into_guest(c, pn, out);
}

void gl_createshader(Cpu& c) { c.set_ret32(host<GLuint (*)(GLenum)>("glCreateShader")(c.arg32(0))); }
void gl_createprogram(Cpu& c) { c.set_ret32(host<GLuint (*)()>("glCreateProgram")()); }
void gl_attachshader(Cpu& c) { host<void (*)(GLuint, GLuint)>("glAttachShader")(c.arg32(0), c.arg32(1)); }
void gl_compileshader(Cpu& c) {
    GLuint sh = c.arg32(0);
    host<void (*)(GLuint)>("glCompileShader")(sh);
    GLint ok = 0;
    host<void (*)(GLuint, GLenum, GLint*)>("glGetShaderiv")(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {0};
        host<void (*)(GLuint, GLsizei, GLsizei*, char*)>("glGetShaderInfoLog")(sh, 512, nullptr, log);
        printf("[gl] SHADER COMPILE FAILED: %s\n", log);
    }
}
void gl_linkprogram(Cpu& c) {
    GLuint p = c.arg32(0);
    host<void (*)(GLuint)>("glLinkProgram")(p);
    GLint ok = 0;
    host<void (*)(GLuint, GLenum, GLint*)>("glGetProgramiv")(p, GL_LINK_STATUS, &ok);
    printf("[gl] link program %u: %s\n", p, ok ? "OK" : "FAILED");
    if (!ok) {
        char log[512] = {0};
        host<void (*)(GLuint, GLsizei, GLsizei*, char*)>("glGetProgramInfoLog")(p, 512, nullptr, log);
        printf("[gl]   %s\n", log);
    }
}
void gl_useprogram(Cpu& c) { host<void (*)(GLuint)>("glUseProgram")(c.arg32(0)); }

// glShaderSource(shader, count, const char** strings, const int* lengths)
void gl_shadersource(Cpu& c) {
    GLuint sh = c.arg32(0);
    GLsizei count = c.arg32(1);
    uint32_t strs = c.arg32(2);
    std::vector<std::string> src;
    std::vector<const char*> ptrs;
    for (int i = 0; i < count; i++) {
        src.push_back(c.read_cstr(c.read_u32(strs + i * 4), 1 << 16));
    }
    for (auto& s : src) {
        ptrs.push_back(s.c_str());
    }
    host<void (*)(GLuint, GLsizei, const char**, const GLint*)>("glShaderSource")(sh, count, ptrs.data(), nullptr);
}
void gl_getshaderiv(Cpu& c) {
    GLint v = 0;
    host<void (*)(GLuint, GLenum, GLint*)>("glGetShaderiv")(c.arg32(0), c.arg32(1), &v);
    c.write_u32(c.arg32(2), v);
}
void gl_getprogramiv(Cpu& c) {
    GLint v = 0;
    host<void (*)(GLuint, GLenum, GLint*)>("glGetProgramiv")(c.arg32(0), c.arg32(1), &v);
    c.write_u32(c.arg32(2), v);
}
void gl_getattriblocation(Cpu& c) {
    std::string n = c.read_cstr(c.arg32(1));
    GLint l = host<GLint (*)(GLuint, const char*)>("glGetAttribLocation")(c.arg32(0), n.c_str());
    printf("[gl] attribLoc(\"%s\")=%d\n", n.c_str(), l);
    c.set_ret32(l);
}
void gl_getuniformlocation(Cpu& c) {
    std::string n = c.read_cstr(c.arg32(1));
    GLint l = host<GLint (*)(GLuint, const char*)>("glGetUniformLocation")(c.arg32(0), n.c_str());
    printf("[gl] uniformLoc(\"%s\")=%d\n", n.c_str(), l);
    c.set_ret32(l);
}
void gl_bindattriblocation(Cpu& c) {
    std::string n = c.read_cstr(c.arg32(2));
    host<void (*)(GLuint, GLuint, const char*)>("glBindAttribLocation")(c.arg32(0), c.arg32(1), n.c_str());
}

// Defer enable to draw time (needs the VAO bound); just track state here.
void gl_enablevattrib(Cpu& c) { g_attribs[c.arg32(0)].enabled = true; }
void gl_disablevattrib(Cpu& c) { g_attribs[c.arg32(0)].enabled = false; }

// glVertexAttribPointer(idx,size,type,norm,stride,ptr): record guest ptr; bind at draw.
void gl_vattribpointer(Cpu& c) {
    AttribArray a;
    a.size = c.arg32(1);
    a.type = c.arg32(2);
    a.norm = c.arg32(3);
    a.stride = c.arg32(4);
    a.guest_ptr = c.arg32(5);
    GLuint idx = c.arg32(0);
    a.enabled = g_attribs[idx].enabled;
    g_attribs[idx] = a;
}
// glUniformMatrix4fv(loc,count,transpose,value): copy 16*count floats from guest.
void gl_uniformmatrix4fv(Cpu& c) {
    GLint loc = c.arg32(0);
    GLsizei n = c.arg32(1);
    GLboolean t = c.arg32(2);
    std::vector<float> m(16 * n);
    c.read_mem(c.arg32(3), m.data(), 16 * 4 * n);
    host<void (*)(GLint, GLsizei, GLboolean, const GLfloat*)>("glUniformMatrix4fv")(loc, n, t, m.data());
    static bool once = false;
    if (!once && n) {
        once = true;
        printf("[gl] MVP loc=%d: [%.2f %.2f %.2f %.2f / %.2f %.2f %.2f %.2f / %.2f %.2f %.2f %.2f / %.2f %.2f %.2f %.2f]\n",
               loc, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
    }
}

// Upload each enabled attrib's guest array into its VBO and wire it up.
void bind_client_arrays(Cpu& c, uint32_t vert_count) {
    for (auto& [idx, a] : g_attribs) {
        if (!a.enabled || !a.guest_ptr) {
            continue;
        }
        uint32_t stride = a.stride ? a.stride : a.size * type_size(a.type);
        std::vector<uint8_t> data(stride * vert_count);
        c.read_mem(a.guest_ptr, data.data(), data.size());
        GLuint& vbo = g_vbo[idx];
        if (!vbo) {
            host<genfn>("glGenBuffers")(1, &vbo);
        }
        host<bindfn>("glBindBuffer")(GL_ARRAY_BUFFER, vbo);
        host<datafn>("glBufferData")(GL_ARRAY_BUFFER, data.size(), data.data(), GL_STREAM_DRAW);
        host<void (*)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*)>("glVertexAttribPointer")(idx, a.size, a.type, a.norm, a.stride, (const void*)0);
        host<void (*)(GLuint)>("glEnableVertexAttribArray")(idx);
    }
}
// glDrawElements(mode,count,type,indices): upload indices+verts to VBOs, draw.
void gl_drawelements(Cpu& c) {
    GLenum mode = c.arg32(0);
    GLsizei count = c.arg32(1);
    GLenum type = c.arg32(2);
    uint32_t iptr = c.arg32(3);
    uint32_t isz = type_size(type);
    std::vector<uint8_t> idx(count * isz);
    c.read_mem(iptr, idx.data(), count * isz);
    uint32_t maxi = 0;
    for (int i = 0; i < count; i++) {
        uint32_t v = (isz == 1) ? idx[i] : (isz == 2) ? ((uint16_t*)idx.data())[i]
                                                      : ((uint32_t*)idx.data())[i];
        if (v > maxi) {
            maxi = v;
        }
    }
    ensure_vao();
    bind_client_arrays(c, maxi + 1);
    if (!g_ebo) {
        host<genfn>("glGenBuffers")(1, &g_ebo);
    }
    host<bindfn>("glBindBuffer")(GL_ELEMENT_ARRAY_BUFFER, g_ebo);
    host<datafn>("glBufferData")(GL_ELEMENT_ARRAY_BUFFER, idx.size(), idx.data(), GL_STREAM_DRAW);
    host<void (*)(GLenum, GLsizei, GLenum, const void*)>("glDrawElements")(mode, count, type, (const void*)0);
    static bool once = false;
    if (!once) {
        once = true;
        printf("[gl] first draw: mode=%u count=%d verts=%u err=0x%x\n", mode, count, maxi + 1, glGetError());
    }
}
void gl_drawarrays(Cpu& c) {
    GLenum mode = c.arg32(0);
    GLint first = c.arg32(1);
    GLsizei count = c.arg32(2);
    ensure_vao();
    bind_client_arrays(c, first + count);
    host<void (*)(GLenum, GLint, GLsizei)>("glDrawArrays")(mode, first, count);
}

// ============================ GL ES 1.x fixed-function ============================
// FruitNinja uses the fixed pipeline (glFoo_1). Desktop compat profile supports
// it natively, so forward 1:1; client arrays + texture data translate from guest.
struct FFArray {
    bool enabled = false;
    uint32_t ptr = 0; // client pointer (guest addr) OR byte offset into `vbo`
    GLint size = 4;
    GLenum type = GL_FLOAT;
    GLsizei stride = 0;
    GLuint vbo = 0; // guest's GL_ARRAY_BUFFER bound when the pointer was set (0 = client array)
};
FFArray g_ff_vertex, g_ff_color, g_ff_texcoord, g_ff_normal;
GLuint g_ff_vbo[4] = {0, 0, 0, 0};

// state forwards
void g1_clear(Cpu& c) { glClear(c.arg32(0)); }
void g1_clearcolor(Cpu& c) { glClearColor(c.argf32(0), c.argf32(1), c.argf32(2), c.argf32(3)); }
void g1_cleardepthf(Cpu& c) { glClearDepth(c.argf32(0)); }
void g1_enable(Cpu& c) { glEnable(c.arg32(0)); }
void g1_disable(Cpu& c) { glDisable(c.arg32(0)); }
void g1_depthfunc(Cpu& c) { glDepthFunc(c.arg32(0)); }
void g1_depthmask(Cpu& c) { glDepthMask(c.arg32(0)); }
void g1_cullface(Cpu& c) { glCullFace(c.arg32(0)); }
void g1_blendfunc(Cpu& c) { glBlendFunc(c.arg32(0), c.arg32(1)); }
void g1_shademodel(Cpu& c) { glShadeModel(c.arg32(0)); }
// Fit the window to the game's first full-surface viewport, so orientation +
// resolution follow the binary. FruitNinja's InitGL reads portrait bounds
// (480x800) but swaps them into glViewport(0,0,800,480) -> landscape; GlesCube
// uses glViewport(0,0,480,800) -> portrait. We size the window to whatever the
// binary actually sets, so both come out upright with no extra rotation.
bool g_window_fit = false;
void fit_window(GLint x, GLint y, GLsizei w, GLsizei h) {
    if (g_window_fit || !g_window || x || y || w < 64 || h < 64) {
        return;
    }
    g_window_fit = true;
    int cw, ch;
    SDL_GetWindowSize(g_window, &cw, &ch);
    if (w != cw || h != ch) {
        SDL_SetWindowSize(g_window, w, h);
        printf("[gl] window -> %dx%d\n", w, h);
    }
}
void g1_viewport(Cpu& c) {
    GLint x = c.arg32(0), y = c.arg32(1);
    GLsizei w = c.arg32(2), h = c.arg32(3);
    fit_window(x, y, w, h);
    glViewport(x, y, w, h);
}
void g1_finish(Cpu&) { glFinish(); }
void g1_flush(Cpu&) { glFlush(); }
void g1_color4ub(Cpu& c) { glColor4ub(c.arg32(0), c.arg32(1), c.arg32(2), c.arg32(3)); }
// matrix
void g1_matrixmode(Cpu& c) { glMatrixMode(c.arg32(0)); }
void g1_loadidentity(Cpu&) { glLoadIdentity(); }
void g1_pushmatrix(Cpu&) { glPushMatrix(); }
void g1_popmatrix(Cpu&) { glPopMatrix(); }
void g1_frustumf(Cpu& c) { glFrustum(c.argf32(0), c.argf32(1), c.argf32(2), c.argf32(3), c.argf32(4), c.argf32(5)); }
void g1_orthof(Cpu& c) { glOrtho(c.argf32(0), c.argf32(1), c.argf32(2), c.argf32(3), c.argf32(4), c.argf32(5)); }
void g1_translatef(Cpu& c) { glTranslatef(c.argf32(0), c.argf32(1), c.argf32(2)); }
void g1_rotatef(Cpu& c) { glRotatef(c.argf32(0), c.argf32(1), c.argf32(2), c.argf32(3)); }
void g1_scalef(Cpu& c) { glScalef(c.argf32(0), c.argf32(1), c.argf32(2)); }
void g1_loadmatrixf(Cpu& c) {
    float m[16];
    c.read_mem(c.arg32(0), m, 64);
    glLoadMatrixf(m);
}
void g1_multmatrixf(Cpu& c) {
    float m[16];
    c.read_mem(c.arg32(0), m, 64);
    glMultMatrixf(m);
}
// textures
void g1_activetexture(Cpu& c) { host<void (*)(GLenum)>("glActiveTexture")(c.arg32(0)); }
void g1_clientactivetexture(Cpu& c) { host<void (*)(GLenum)>("glClientActiveTexture")(c.arg32(0)); }
void g1_bindtexture(Cpu& c) { glBindTexture(c.arg32(0), c.arg32(1)); }
void g1_texparameteri(Cpu& c) { glTexParameteri(c.arg32(0), c.arg32(1), c.arg32(2)); }
void g1_texenvi(Cpu& c) { glTexEnvi(c.arg32(0), c.arg32(1), c.arg32(2)); }
void g1_gentextures(Cpu& c) {
    GLsizei n = c.arg32(0);
    std::vector<GLuint> ids(n);
    glGenTextures(n, ids.data());
    for (int i = 0; i < n; i++) {
        c.write_u32(c.arg32(1) + i * 4, ids[i]);
    }
}
void g1_deletetextures(Cpu& c) {
    GLsizei n = c.arg32(0);
    std::vector<GLuint> ids(n);
    for (int i = 0; i < n; i++) {
        ids[i] = c.read_u32(c.arg32(1) + i * 4);
    }
    glDeleteTextures(n, ids.data());
}
uint32_t pixel_bytes(GLenum fmt, GLenum type) {
    // Packed 16-bit types are a single 2-byte value PER PIXEL (not per channel).
    switch (type) {
    case GL_UNSIGNED_SHORT_5_6_5:
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1:
        return 2;
    default:
        break;
    }
    // Unpacked: one byte per channel (GL_UNSIGNED_BYTE).
    int ch = (fmt == GL_RGBA) ? 4 : (fmt == GL_RGB)           ? 3
                                : (fmt == GL_LUMINANCE_ALPHA) ? 2
                                                              : 1;
    return ch;
}
void g1_teximage2d(Cpu& c) {
    GLenum tgt = c.arg32(0);
    GLint lvl = c.arg32(1), ifmt = c.arg32(2);
    GLsizei w = c.arg32(3), h = c.arg32(4);
    GLint bd = c.arg32(5);
    GLenum fmt = c.arg32(6), type = c.arg32(7);
    uint32_t px = c.arg32(8);
    std::vector<uint8_t> data;
    const void* p = nullptr;
    if (px) {
        data.resize(w * h * pixel_bytes(fmt, type));
        c.read_mem(px, data.data(), data.size());
        p = data.data();
    }
    glTexImage2D(tgt, lvl, ifmt, w, h, bd, fmt, type, p);
}
void g1_texsubimage2d(Cpu& c) {
    GLenum tgt = c.arg32(0);
    GLint lvl = c.arg32(1), x = c.arg32(2), y = c.arg32(3);
    GLsizei w = c.arg32(4), h = c.arg32(5);
    GLenum fmt = c.arg32(6), type = c.arg32(7);
    uint32_t px = c.arg32(8);
    std::vector<uint8_t> data;
    const void* p = nullptr;
    if (px) {
        data.resize(w * h * pixel_bytes(fmt, type));
        c.read_mem(px, data.data(), data.size());
        p = data.data();
    }
    glTexSubImage2D(tgt, lvl, x, y, w, h, fmt, type, p);
}
void g1_pixelstorei(Cpu& c) { glPixelStorei(c.arg32(0), c.arg32(1)); }
void g1_geterror(Cpu& c) {
    GLenum e = glGetError();
    static int logged = 0;
    if (e && logged < 8) {
        logged++;
        printf("[gl] glGetError -> 0x%x\n", e);
    }
    c.set_ret32(e);
}
// GL_OES_framebuffer_object -> desktop ARB/core FBOs. The OES tokens share the
// EXT/core values, so the arguments pass straight through. Older drivers only
// export the EXT names, so fall back to those.
template <class F>
F fbo(const char* core, const char* ext) {
    F f = host<F>(core);
    return f ? f : host<F>(ext);
}
void g1_bindframebuffer(Cpu& c) {
    fbo<bindfn>("glBindFramebuffer", "glBindFramebufferEXT")(c.arg32(0), c.arg32(1));
}
void g1_genframebuffers(Cpu& c) {
    GLsizei n = c.arg32(0);
    std::vector<GLuint> ids(n);
    fbo<genfn>("glGenFramebuffers", "glGenFramebuffersEXT")(n, ids.data());
    for (int i = 0; i < n; i++) {
        c.write_u32(c.arg32(1) + i * 4, ids[i]);
    }
}
void g1_deleteframebuffers(Cpu& c) {
    GLsizei n = c.arg32(0);
    std::vector<GLuint> ids(n);
    for (int i = 0; i < n; i++) {
        ids[i] = c.read_u32(c.arg32(1) + i * 4);
    }
    fbo<void (*)(GLsizei, const GLuint*)>("glDeleteFramebuffers", "glDeleteFramebuffersEXT")(n, ids.data());
}
void g1_framebuffertexture2d(Cpu& c) {
    fbo<void (*)(GLenum, GLenum, GLenum, GLuint, GLint)>("glFramebufferTexture2D",
                                                         "glFramebufferTexture2DEXT")(
        c.arg32(0), c.arg32(1), c.arg32(2), c.arg32(3), c.arg32(4));
}
void g1_checkframebufferstatus(Cpu& c) {
    c.set_ret32(fbo<GLenum (*)(GLenum)>("glCheckFramebufferStatus",
                                        "glCheckFramebufferStatusEXT")(c.arg32(0)));
}
// buffers
void g1_bindbuffer(Cpu& c) { host<bindfn>("glBindBuffer")(c.arg32(0), c.arg32(1)); }
void g1_genbuffers(Cpu& c) {
    GLsizei n = c.arg32(0);
    std::vector<GLuint> ids(n);
    host<genfn>("glGenBuffers")(n, ids.data());
    for (int i = 0; i < n; i++) {
        c.write_u32(c.arg32(1) + i * 4, ids[i]);
    }
}
void g1_bufferdata(Cpu& c) {
    GLenum t = c.arg32(0);
    GLsizeiptr sz = c.arg32(1);
    uint32_t d = c.arg32(2);
    GLenum u = c.arg32(3);
    std::vector<uint8_t> b(sz);
    if (d) {
        c.read_mem(d, b.data(), sz);
    }
    host<datafn>("glBufferData")(t, sz, d ? b.data() : nullptr, u);
}
// client arrays
void g1_enableclientstate(Cpu& c) {
    GLenum a = c.arg32(0);
    if (a == GL_VERTEX_ARRAY) {
        g_ff_vertex.enabled = true;
    } else if (a == GL_COLOR_ARRAY) {
        g_ff_color.enabled = true;
    } else if (a == GL_TEXTURE_COORD_ARRAY) {
        g_ff_texcoord.enabled = true;
    } else if (a == GL_NORMAL_ARRAY) {
        g_ff_normal.enabled = true;
    }
}
void g1_disableclientstate(Cpu& c) {
    GLenum a = c.arg32(0);
    if (a == GL_VERTEX_ARRAY) {
        g_ff_vertex.enabled = false;
    } else if (a == GL_COLOR_ARRAY) {
        g_ff_color.enabled = false;
    } else if (a == GL_TEXTURE_COORD_ARRAY) {
        g_ff_texcoord.enabled = false;
    } else if (a == GL_NORMAL_ARRAY) {
        g_ff_normal.enabled = false;
    }
}
GLuint cur_array_buffer() {
    GLint b = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &b);
    return (GLuint)b;
}
void g1_vertexpointer(Cpu& c) { g_ff_vertex = {g_ff_vertex.enabled, c.arg32(3), (GLint)c.arg32(0), c.arg32(1), (GLsizei)c.arg32(2), cur_array_buffer()}; }
void g1_colorpointer(Cpu& c) { g_ff_color = {g_ff_color.enabled, c.arg32(3), (GLint)c.arg32(0), c.arg32(1), (GLsizei)c.arg32(2), cur_array_buffer()}; }
void g1_texcoordpointer(Cpu& c) { g_ff_texcoord = {g_ff_texcoord.enabled, c.arg32(3), (GLint)c.arg32(0), c.arg32(1), (GLsizei)c.arg32(2), cur_array_buffer()}; }
void g1_normalpointer(Cpu& c) { g_ff_normal = {g_ff_normal.enabled, c.arg32(2), 3, c.arg32(0), (GLsizei)c.arg32(1), cur_array_buffer()}; }
// set(a, off): enable the client state and point at byte offset `off` into the
// currently-bound GL_ARRAY_BUFFER (0 for our translated client-array VBO).
void ff_bind(Cpu& c, FFArray& a, int slot, void (*set)(FFArray&, GLuint), uint32_t vcount) {
    if (!a.enabled) {
        return;
    }
    if (a.vbo) {
        // Server-side VBO (FruitNinja's models): the guest already uploaded the
        // data to this buffer (mirrored host-side via glBufferData); `a.ptr` is a
        // byte offset into it. Bind it and point straight at the offset.
        host<bindfn>("glBindBuffer")(GL_ARRAY_BUFFER, a.vbo);
        set(a, a.ptr);
        return;
    }
    if (!a.ptr) {
        return;
    }
    // Client array (guest pointer): copy guest memory into our scratch VBO.
    uint32_t stride = a.stride ? a.stride : a.size * type_size(a.type);
    std::vector<uint8_t> d(stride * vcount);
    c.read_mem(a.ptr, d.data(), d.size());
    if (!g_ff_vbo[slot]) {
        host<genfn>("glGenBuffers")(1, &g_ff_vbo[slot]);
    }
    host<bindfn>("glBindBuffer")(GL_ARRAY_BUFFER, g_ff_vbo[slot]);
    host<datafn>("glBufferData")(GL_ARRAY_BUFFER, d.size(), d.data(), GL_STREAM_DRAW);
    set(a, 0);
}
void ff_bind_all(Cpu& c, uint32_t vcount) {
    if (g_ff_vertex.enabled && (g_ff_vertex.vbo || g_ff_vertex.ptr)) {
        ff_bind(
            c, g_ff_vertex, 0, [](FFArray& a, GLuint off) {glEnableClientState(GL_VERTEX_ARRAY);glVertexPointer(a.size,a.type,a.stride,(const void*)(uintptr_t)off); }, vcount);
    } else {
        glDisableClientState(GL_VERTEX_ARRAY);
    }
    if (g_ff_color.enabled && (g_ff_color.vbo || g_ff_color.ptr)) {
        ff_bind(
            c, g_ff_color, 1, [](FFArray& a, GLuint off) {glEnableClientState(GL_COLOR_ARRAY);glColorPointer(a.size,a.type,a.stride,(const void*)(uintptr_t)off); }, vcount);
    } else {
        glDisableClientState(GL_COLOR_ARRAY);
    }
    if (g_ff_texcoord.enabled && (g_ff_texcoord.vbo || g_ff_texcoord.ptr)) {
        ff_bind(
            c, g_ff_texcoord, 2, [](FFArray& a, GLuint off) {glEnableClientState(GL_TEXTURE_COORD_ARRAY);glTexCoordPointer(a.size,a.type,a.stride,(const void*)(uintptr_t)off); }, vcount);
    } else {
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    }
    if (g_ff_normal.enabled && (g_ff_normal.vbo || g_ff_normal.ptr)) {
        ff_bind(
            c, g_ff_normal, 3, [](FFArray& a, GLuint off) {glEnableClientState(GL_NORMAL_ARRAY);glNormalPointer(a.type,a.stride,(const void*)(uintptr_t)off); }, vcount);
    } else {
        glDisableClientState(GL_NORMAL_ARRAY);
    }
}
void g1_drawarrays(Cpu& c) {
    GLenum m = c.arg32(0);
    GLint f = c.arg32(1);
    GLsizei n = c.arg32(2);
    static int dbg = getenv("BADA_GLDBG") ? 3 : 0;
    if (dbg) {
        dbg--;
        GLint tex = 0, vp[4] = {0, 0, 0, 0};
        GLfloat mv[16], pr[16], col[4];
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
        glGetIntegerv(GL_VIEWPORT, vp);
        glGetFloatv(GL_MODELVIEW_MATRIX, mv);
        glGetFloatv(GL_PROJECTION_MATRIX, pr);
        glGetFloatv(GL_CURRENT_COLOR, col);
        printf("[gldbg] draw mode=0x%x first=%d count=%d tex=%d tex2d=%d blend=%d depth=%d\n",
               m, f, n, tex, glIsEnabled(GL_TEXTURE_2D), glIsEnabled(GL_BLEND),
               glIsEnabled(GL_DEPTH_TEST));
        printf("[gldbg]  vp=%d,%d,%d,%d color=%.2f,%.2f,%.2f,%.2f\n", vp[0], vp[1], vp[2], vp[3],
               col[0], col[1], col[2], col[3]);
        printf("[gldbg]  proj  %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f\n", pr[0], pr[5], pr[10],
               pr[15], pr[12], pr[13], pr[14], pr[1]);
        printf("[gldbg]  model %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f\n", mv[0], mv[5], mv[10],
               mv[15], mv[12], mv[13], mv[14], mv[1]);
    }
    GLint save_abuf = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &save_abuf);
    ff_bind_all(c, f + n);
    glDrawArrays(m, f, n);
    host<bindfn>("glBindBuffer")(GL_ARRAY_BUFFER, (GLuint)save_abuf); // restore guest binding
}
void g1_drawelements(Cpu& c) {
    GLenum m = c.arg32(0);
    GLsizei n = c.arg32(1);
    GLenum t = c.arg32(2);
    uint32_t ip = c.arg32(3);
    GLint guest_ebo = 0, save_abuf = 0; // guest's bound buffers (restored at exit)
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &guest_ebo);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &save_abuf);

    std::vector<uint8_t> idx;  // host copy of client-side indices (EBO mode: empty)
    const void* host_idx;      // what we hand glDrawElements
    if (guest_ebo) {
        // Server-side indices (FruitNinja models): the guest's mirrored EBO stays
        // bound and `ip` is a byte offset into it. Vertex arrays are VBO-backed,
        // so vcount is unused by ff_bind_all.
        ff_bind_all(c, 0);
        host_idx = (const void*)(uintptr_t)ip;
    } else {
        // Client-side indices: read from guest memory, size client arrays by the
        // max index, draw from the host copy.
        uint32_t isz = type_size(t);
        idx.resize((size_t)n * isz);
        c.read_mem(ip, idx.data(), idx.size());
        uint32_t maxi = 0;
        for (int i = 0; i < n; i++) {
            uint32_t v = (isz == 1) ? idx[i] : (isz == 2) ? ((uint16_t*)idx.data())[i]
                                                          : ((uint32_t*)idx.data())[i];
            if (v > maxi) {
                maxi = v;
            }
        }
        ff_bind_all(c, maxi + 1);
        host<bindfn>("glBindBuffer")(GL_ELEMENT_ARRAY_BUFFER, 0);
        host_idx = idx.data();
    }
    glDrawElements(m, n, t, host_idx);
    // Restore the guest's buffer bindings (ff_bind/our client path mutate them).
    host<bindfn>("glBindBuffer")(GL_ARRAY_BUFFER, (GLuint)save_abuf);
    host<bindfn>("glBindBuffer")(GL_ELEMENT_ARRAY_BUFFER, (GLuint)guest_ebo);
}
void g1_getintegerv(Cpu& c) { getiv_into_guest(c, c.arg32(0), c.arg32(1)); }
void g1_getstring(Cpu& c) {
    static std::map<GLenum, uint32_t> cache;
    GLenum n = c.arg32(0);
    if (!cache.count(n)) {
        const char* s = n == 0x1F00 ? "Halfbrick" : n == 0x1F01 ? "bada-hle"
                                                : n == 0x1F02   ? "OpenGL ES-CM 1.1"
                                                                : "";
        uint32_t g = c.alloc(strlen(s) + 1);
        c.write_mem(g, s, strlen(s) + 1);
        cache[n] = g;
    }
    c.set_ret32(cache[n]);
}

// ============================ EGL (sgl*) stubs ============================
// SDL already created the real context; the EGL calls just need to "succeed".
constexpr uint32_t EGL_TRUE_ = 1, EGL_SUCCESS_ = 0x3000;
void egl_true(Cpu& c) { c.set_ret32(EGL_TRUE_); }
void egl_handle(Cpu& c) { c.set_ret32(1); } // nonzero display/surface/context
void egl_geterror(Cpu& c) { c.set_ret32(EGL_SUCCESS_); }
void egl_chooseconfig(Cpu& c) { // (dpy,attrs,configs,size,num)
    uint32_t configs = c.arg32(2), num = c.arg32(4);
    if (configs) {
        c.write_u32(configs, 1);
    }
    if (num) {
        c.write_u32(num, 1);
    }
    c.set_ret32(EGL_TRUE_);
}
// sglGetConfigAttrib(dpy, config, attr, &value)
void egl_getconfigattrib(Cpu& c) {
    uint32_t attr = c.arg32(2), out = c.arg32(3);
    uint32_t v = (attr == 0x3025) ? 24 : (attr == 0x3026) ? 8
                                                          : 8; // DEPTH=24, else 8
    if (out) {
        c.write_u32(out, v);
    }
    c.set_ret32(EGL_TRUE_);
}
std::function<void(Cpu&)> g_preswap; // host overlay, drawn into the guest's frame
void egl_swapbuffers(Cpu& c) {
    if (g_preswap) {
        g_preswap(c); // the app owns the swap, so this is the only seam for it
    }
    if (g_window) {
        SDL_GL_SwapWindow(g_window); // present to the live window (eyeball)
    }
    c.set_ret32(EGL_TRUE_);
}

} // namespace

namespace hle {
void gl_set_window(void* w) { g_window = (SDL_Window*)w; }
void gl_set_preswap(std::function<void(Cpu&)> fn) { g_preswap = std::move(fn); }

void register_gl() {
    register_handler("glClearColor_2", gl_clearcolor);
    register_handler("glClear_2", gl_clear);
    register_handler("glViewport_2", gl_viewport);
    register_handler("glEnable_2", gl_enable);
    register_handler("glDisable_2", gl_disable);
    register_handler("glFinish_2", gl_finish);
    register_handler("glGetError_2", gl_geterror);
    register_handler("glGetBooleanv_2", gl_getbooleanv);
    register_handler("glGetIntegerv_2", gl_getintegerv);
    register_handler("glCreateShader_2", gl_createshader);
    register_handler("glCreateProgram_2", gl_createprogram);
    register_handler("glAttachShader_2", gl_attachshader);
    register_handler("glCompileShader_2", gl_compileshader);
    register_handler("glLinkProgram_2", gl_linkprogram);
    register_handler("glUseProgram_2", gl_useprogram);
    register_handler("glShaderSource_2", gl_shadersource);
    register_handler("glGetShaderiv_2", gl_getshaderiv);
    register_handler("glGetProgramiv_2", gl_getprogramiv);
    register_handler("glGetAttribLocation_2", gl_getattriblocation);
    register_handler("glGetUniformLocation_2", gl_getuniformlocation);
    register_handler("glBindAttribLocation_2", gl_bindattriblocation);
    register_handler("glEnableVertexAttribArray_2", gl_enablevattrib);
    register_handler("glDisableVertexAttribArray_2", gl_disablevattrib);
    register_handler("glVertexAttribPointer_2", gl_vattribpointer);
    register_handler("glUniformMatrix4fv_2", gl_uniformmatrix4fv);
    register_handler("glDrawElements_2", gl_drawelements);
    register_handler("glDrawArrays_2", gl_drawarrays);

    // ---- GL ES 1.x fixed-function (FruitNinja) ----
    register_handler("glClear_1", g1_clear);
    register_handler("glClearColor_1", g1_clearcolor);
    register_handler("glClearDepthf_1", g1_cleardepthf);
    register_handler("glEnable_1", g1_enable);
    register_handler("glDisable_1", g1_disable);
    register_handler("glDepthFunc_1", g1_depthfunc);
    register_handler("glDepthMask_1", g1_depthmask);
    register_handler("glCullFace_1", g1_cullface);
    register_handler("glBlendFunc_1", g1_blendfunc);
    register_handler("glShadeModel_1", g1_shademodel);
    register_handler("glViewport_1", g1_viewport);
    register_handler("glFinish_1", g1_finish);
    register_handler("glFlush_1", g1_flush);
    register_handler("glColor4ub_1", g1_color4ub);
    register_handler("glMatrixMode_1", g1_matrixmode);
    register_handler("glLoadIdentity_1", g1_loadidentity);
    register_handler("glPushMatrix_1", g1_pushmatrix);
    register_handler("glPopMatrix_1", g1_popmatrix);
    register_handler("glFrustumf_1", g1_frustumf);
    register_handler("glOrthof_1", g1_orthof);
    register_handler("glTranslatef_1", g1_translatef);
    register_handler("glRotatef_1", g1_rotatef);
    register_handler("glScalef_1", g1_scalef);
    register_handler("glLoadMatrixf_1", g1_loadmatrixf);
    register_handler("glMultMatrixf_1", g1_multmatrixf);
    register_handler("glActiveTexture_1", g1_activetexture);
    register_handler("glClientActiveTexture_1", g1_clientactivetexture);
    register_handler("glBindTexture_1", g1_bindtexture);
    register_handler("glTexParameteri_1", g1_texparameteri);
    register_handler("glTexEnvi_1", g1_texenvi);
    register_handler("glGenTextures_1", g1_gentextures);
    register_handler("glDeleteTextures_1", g1_deletetextures);
    register_handler("glTexImage2D_1", g1_teximage2d);
    register_handler("glTexSubImage2D_1", g1_texsubimage2d);
    register_handler("glPixelStorei_1", g1_pixelstorei);
    register_handler("glGetError_1", g1_geterror);
    register_handler("glBindFramebufferOES_1", g1_bindframebuffer);
    register_handler("glGenFramebuffersOES_1", g1_genframebuffers);
    register_handler("glDeleteFramebuffersOES_1", g1_deleteframebuffers);
    register_handler("glFramebufferTexture2DOES_1", g1_framebuffertexture2d);
    register_handler("glCheckFramebufferStatusOES_1", g1_checkframebufferstatus);
    register_handler("glBindBuffer_1", g1_bindbuffer);
    register_handler("glGenBuffers_1", g1_genbuffers);
    register_handler("glBufferData_1", g1_bufferdata);
    register_handler("glEnableClientState_1", g1_enableclientstate);
    register_handler("glDisableClientState_1", g1_disableclientstate);
    register_handler("glVertexPointer_1", g1_vertexpointer);
    register_handler("glColorPointer_1", g1_colorpointer);
    register_handler("glTexCoordPointer_1", g1_texcoordpointer);
    register_handler("glNormalPointer_1", g1_normalpointer);
    register_handler("glDrawArrays_1", g1_drawarrays);
    register_handler("glDrawElements_1", g1_drawelements);
    register_handler("glGetIntegerv_1", g1_getintegerv);
    register_handler("glGetString_1", g1_getstring);

    // EGL via Samsung sgl* wrapper
    register_handler("sglBindAPI", egl_true);
    register_handler("sglGetDisplay", egl_handle);
    register_handler("sglInitialize", egl_true);
    register_handler("sglGetError", egl_geterror);
    register_handler("sglChooseConfig", egl_chooseconfig);
    register_handler("sglCreateWindowSurface", egl_handle);
    register_handler("sglCreateContext", egl_handle);
    register_handler("sglMakeCurrent", egl_true);
    register_handler("sglSwapBuffers", egl_swapbuffers);
    register_handler("sglGetConfigAttrib", egl_getconfigattrib);
    register_handler("sglTerminate", egl_true);
    register_handler("sglDestroyContext", egl_true);
    register_handler("sglDestroySurface", egl_true);
}
} // namespace hle
