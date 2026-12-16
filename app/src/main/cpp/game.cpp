#include "engine.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/log.h>
#include <android/native_window.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/system_properties.h>

namespace xcom {

// =============================================================== Renderer
struct RendererNative {
    ANativeWindow* window = nullptr; // acquired in Init, released in Shutdown
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    GLuint worldProgram = 0;
    GLuint hudProgram = 0;
    GLuint vbo = 0;
    GLuint texVbo = 0;
    GLuint hudVbo = 0;
    GLuint quadVbo = 0;
    GLuint texture = 0; // 1x1 white fallback texture
    int width = 0;
    int height = 0;
    double fps = 0;
    // Uploaded world textures for the current EGL context, keyed by
    // texture import index, and the context generation they belong to.
    std::map<int32_t, GLuint> textures;
    int textureEpoch = 0;
    // FPS EMA
    double frameAccum = 0;
    int64_t frameCount = 0;
    std::chrono::steady_clock::time_point fpsWindowStart;
    bool fpsStarted = false;
};

static const char* kWorldVert =
    "attribute vec3 aPos;\n"
    "attribute vec2 aUV;\n"
    "attribute vec3 aNormal;\n"
    "uniform mat4 uMVP;\n"
    "uniform mat4 uModel;\n"
    "varying vec2 vUV;\n"
    "varying vec3 vNormalW;\n"
    "void main(){\n"
    " vUV=aUV;\n"
    " vec4 wp=uModel*vec4(aPos,1.0);\n"
    " vNormalW=normalize((uModel*vec4(aNormal,0.0)).xyz);\n"
    " gl_Position=uMVP*wp;\n"
    "}\n";

static const char* kWorldFrag =
    "precision mediump float;\n"
    "precision highp float;\n"
    "varying vec2 vUV;\n"
    "varying vec3 vNormalW;\n"
    "uniform sampler2D uTex;\n"
    "uniform vec4 uTint;\n"
    "uniform vec3 uLightDir;\n"
    "uniform vec2 uUVScale;\n"
    "uniform float uUseTex;\n"
    "uniform float uMasked;\n"
    "void main(){\n"
    " vec4 t=texture2D(uTex,vUV*uUVScale);\n"
    " vec4 c=mix(uTint,t*uTint,uUseTex);\n"
    " if(uMasked>0.5 && c.a<0.5) discard;\n"
    " vec3 L=normalize(uLightDir);\n"
    " vec3 N=normalize(vNormalW);\n"
    " float diff=max(dot(N,L),0.0)*0.75+0.35;\n"
    " c.rgb*=diff;\n"
    " gl_FragColor=c;\n"
    "}\n";

static const char* kHudVert =
    "attribute vec2 aPos;\n"
    "attribute vec4 aColor;\n"
    "uniform vec2 uRes;\n"
    "varying vec4 vColor;\n"
    "void main(){\n"
    " vColor=aColor;\n"
    " vec2 clip=aPos/uRes*2.0-1.0;\n"
    " gl_Position=vec4(clip.x,-clip.y,0.0,1.0);\n"
    "}\n";

static const char* kHudFrag =
    "precision mediump float;\n"
    "varying vec4 vColor;\n"
    "void main(){ gl_FragColor=vColor; }\n";

static GLuint CompileShader(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    if (!sh) {
        Logger::Inst().Log("shader", "glCreateShader returned 0 for type=" + std::to_string(type) +
                                     " glError=0x" + std::to_string(glGetError()));
        return 0;
    }
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[1024] = {0};
        glGetShaderInfoLog(sh, sizeof(buf), nullptr, buf);
        Logger::Inst().Log("shader", (type == GL_VERTEX_SHADER ? "vertex" : "fragment") +
                                     std::string(" shader compile failed: ") + buf +
                                     " glError=0x" + std::to_string(glGetError()));
        glDeleteShader(sh);
        return 0;
    }
    Logger::Inst().Log("shader", std::string(type == GL_VERTEX_SHADER ? "vertex" : "fragment") +
                                 " shader compiled");
    return sh;
}

static GLuint LinkProgram(const char* vsSrc, const char* fsSrc) {
    GLuint vs = CompileShader(GL_VERTEX_SHADER, vsSrc);
    GLuint fs = CompileShader(GL_FRAGMENT_SHADER, fsSrc);
    if (!vs || !fs) {
        Logger::Inst().Log("shader", "program link skipped: shader compile failed");
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    glDeleteShader(vs);
    glDeleteShader(fs);
    if (!ok) {
        char buf[1024] = {0};
        glGetProgramInfoLog(p, sizeof(buf), nullptr, buf);
        Logger::Inst().Log("shader", std::string("program link failed: ") + buf +
                                     " glError=0x" + std::to_string(glGetError()));
        glDeleteProgram(p);
        return 0;
    }
    Logger::Inst().Log("shader", "program linked");
    return p;
}

static std::string EglError(int e) {
    switch (e) {
        case EGL_SUCCESS: return "EGL_SUCCESS";
        case EGL_NOT_INITIALIZED: return "EGL_NOT_INITIALIZED";
        case EGL_BAD_ACCESS: return "EGL_BAD_ACCESS";
        case EGL_BAD_ALLOC: return "EGL_BAD_ALLOC";
        case EGL_BAD_ATTRIBUTE: return "EGL_BAD_ATTRIBUTE";
        case EGL_BAD_CONFIG: return "EGL_BAD_CONFIG";
        case EGL_BAD_CONTEXT: return "EGL_BAD_CONTEXT";
        case EGL_BAD_CURRENT_SURFACE: return "EGL_BAD_CURRENT_SURFACE";
        case EGL_BAD_DISPLAY: return "EGL_BAD_DISPLAY";
        case EGL_BAD_MATCH: return "EGL_BAD_MATCH";
        case EGL_BAD_NATIVE_WINDOW: return "EGL_BAD_NATIVE_WINDOW";
        case EGL_BAD_PARAMETER: return "EGL_BAD_PARAMETER";
        case EGL_BAD_SURFACE: return "EGL_BAD_SURFACE";
        case EGL_CONTEXT_LOST: return "EGL_CONTEXT_LOST";
        default: return "EGL error " + std::to_string(e);
    }
}

// Defined below in this namespace; called from main.cpp once per frame.
bool XCom_SwapBuffers(Renderer& renderer);

bool Renderer::Init(void* window) {
    if (native) Shutdown();
    if (!window) {
        Logger::Inst().Log("egl", "Renderer::Init called with null window");
        return false;
    }
    ANativeWindow_acquire(reinterpret_cast<ANativeWindow*>(window));
    static int epochCounter = 0;
    auto* rn = new RendererNative();
    native = rn;
    rn->window = reinterpret_cast<ANativeWindow*>(window);
    rn->textureEpoch = ++epochCounter;
    rn->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (rn->display == EGL_NO_DISPLAY) {
        Logger::Inst().Log("egl", "eglGetDisplay failed: " + EglError(eglGetError()));
        return false;
    }
    EGLint major = 0, minor = 0;
    if (!eglInitialize(rn->display, &major, &minor)) {
        Logger::Inst().Log("egl", "eglInitialize failed: " + EglError(eglGetError()));
        return false;
    }
    Logger::Inst().Log("egl", "EGL " + std::to_string(major) + "." + std::to_string(minor) +
                              " vendor=" + std::string(eglQueryString(rn->display, EGL_VENDOR) ?: "?"));

    const EGLint configAttempts[][16] = {
        {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
         EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE},
        {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 5, EGL_GREEN_SIZE, 6, EGL_BLUE_SIZE, 5,
         EGL_ALPHA_SIZE, 0, EGL_DEPTH_SIZE, 16, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE},
        {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 5, EGL_GREEN_SIZE, 6, EGL_BLUE_SIZE, 5,
         EGL_ALPHA_SIZE, 0, EGL_DEPTH_SIZE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE},
        {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE},
    };
    const char* attemptNames[] = {"rgba8888/depth24", "rgb565/depth16", "rgb565/nodepth", "minimal"};
    const EGLint ctxAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLConfig config = nullptr;
    bool surfaceOk = false;
    for (size_t ai = 0; ai < 4 && !surfaceOk; ++ai) {
        EGLint attribs[32];
        int n = 0;
        for (int k = 0; k < 16 && configAttempts[ai][k] != EGL_NONE; ++k) attribs[n++] = configAttempts[ai][k];
        attribs[n++] = EGL_NONE;
        EGLint numConfigs = 0;
        if (!eglChooseConfig(rn->display, attribs, &config, 1, &numConfigs) || numConfigs == 0) {
            Logger::Inst().Log("egl", std::string("eglChooseConfig failed (") + attemptNames[ai] +
                                      "): " + EglError(eglGetError()));
            continue;
        }
        rn->context = eglCreateContext(rn->display, config, EGL_NO_CONTEXT, ctxAttribs);
        if (rn->context == EGL_NO_CONTEXT) {
            Logger::Inst().Log("egl", std::string("eglCreateContext failed (") + attemptNames[ai] +
                                      "): " + EglError(eglGetError()));
            continue;
        }
        rn->surface = eglCreateWindowSurface(rn->display, config, reinterpret_cast<ANativeWindow*>(window), nullptr);
        if (rn->surface == EGL_NO_SURFACE) {
            Logger::Inst().Log("egl", std::string("eglCreateWindowSurface failed (") + attemptNames[ai] +
                                      "): " + EglError(eglGetError()));
            eglDestroyContext(rn->display, rn->context);
            rn->context = EGL_NO_CONTEXT;
            continue;
        }
        if (!eglMakeCurrent(rn->display, rn->surface, rn->surface, rn->context)) {
            Logger::Inst().Log("egl", std::string("eglMakeCurrent failed (") + attemptNames[ai] +
                                      "): " + EglError(eglGetError()));
            eglDestroySurface(rn->display, rn->surface);
            rn->surface = EGL_NO_SURFACE;
            eglDestroyContext(rn->display, rn->context);
            rn->context = EGL_NO_CONTEXT;
            continue;
        }
        surfaceOk = true;
        Logger::Inst().Log("egl", std::string("EGL ready with config ") + attemptNames[ai]);
    }
    if (!surfaceOk) {
        Logger::Inst().Log("egl", "all EGL config attempts failed: " + EglError(eglGetError()));
        return false;
    }
    {
        EGLint dsize = -1, samples = -1, rsize = -1;
        eglGetConfigAttrib(rn->display, config, EGL_DEPTH_SIZE, &dsize);
        eglGetConfigAttrib(rn->display, config, EGL_SAMPLES, &samples);
        eglGetConfigAttrib(rn->display, config, EGL_RED_SIZE, &rsize);
        GLint gldepth = -1;
        glGetIntegerv(GL_DEPTH_BITS, &gldepth);
        Logger::Inst().Log("egl", "config depth=" + std::to_string(dsize) + " samples=" + std::to_string(samples) +
                                  " red=" + std::to_string(rsize) + " glDepthBits=" + std::to_string(gldepth));
    }
    // Uncapped FPS: swap interval 0, applied after the context is current.
    eglSwapInterval(rn->display, 0);
    // Device diagnostics (Adreno/Mali/PowerVR etc.)
    const GLubyte* vendor = glGetString(GL_VENDOR);
    const GLubyte* renderer = glGetString(GL_RENDERER);
    const GLubyte* version = glGetString(GL_VERSION);
    std::string diag = "GPU vendor=";
    diag += vendor ? reinterpret_cast<const char*>(vendor) : "?";
    diag += " renderer=";
    diag += renderer ? reinterpret_cast<const char*>(renderer) : "?";
    diag += " version=";
    diag += version ? reinterpret_cast<const char*>(version) : "?";
    Logger::Inst().Log("gpu", diag);

    rn->worldProgram = LinkProgram(kWorldVert, kWorldFrag);
    rn->hudProgram = LinkProgram(kHudVert, kHudFrag);
    if (!rn->worldProgram || !rn->hudProgram) {
        Logger::Inst().Log("shader", "shader program link failed; world=" +
                                     std::to_string(rn->worldProgram) + " hud=" +
                                     std::to_string(rn->hudProgram));
    }
    glGenBuffers(1, &rn->vbo);
    glGenBuffers(1, &rn->texVbo);
    glGenBuffers(1, &rn->hudVbo);
    glGenBuffers(1, &rn->quadVbo);
    glGenTextures(1, &rn->texture);
    glBindTexture(GL_TEXTURE_2D, rn->texture);
    {
        const uint8_t white[4] = {255, 255, 255, 255};
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glDisable(GL_CULL_FACE); // FBSP winding varies; normals come from the poly data
    // Instant clear frame: the first thing the user sees is dark blue,
    // never black, even before any game data loads.
    glEnable(GL_DEPTH_TEST);
    glClearColor(0.08f, 0.12f, 0.22f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    EGLBoolean swapped = eglSwapBuffers(rn->display, rn->surface);
    Logger::Inst().Log("egl", std::string("first clear frame swapped=") +
                              (swapped ? "yes" : "no") + " " + EglError(eglGetError()));
    rn->fpsWindowStart = std::chrono::steady_clock::now();
    rn->fpsStarted = true;
    Logger::Inst().Log("egl", "renderer ready " + std::to_string(rn->width) + "x" + std::to_string(rn->height) +
                              " swapInterval=" + std::to_string(eglSwapInterval(rn->display, 0)));
    // The HUD program is enough for the status screen; the world program
    // is only required for gameplay. Report ready when the status screen
    // can be drawn, and keep playing (with a warning) if only the world
    // program failed.
    return rn->hudProgram != 0;
}

bool Renderer::IsReady() const {
    auto* rn = static_cast<RendererNative*>(native);
    return rn && rn->display != EGL_NO_DISPLAY && rn->surface != EGL_NO_SURFACE &&
           rn->context != EGL_NO_CONTEXT && rn->hudProgram != 0;
}

void Renderer::Shutdown() {
    auto* rn = static_cast<RendererNative*>(native);
    if (!rn) return;
    if (rn->display != EGL_NO_DISPLAY && rn->context != EGL_NO_CONTEXT) {
        eglMakeCurrent(rn->display, rn->surface, rn->surface, rn->context);
        for (auto& kv : rn->textures) {
            if (kv.second) glDeleteTextures(1, &kv.second);
        }
        rn->textures.clear();
        if (rn->texture) glDeleteTextures(1, &rn->texture);
        if (rn->vbo) glDeleteBuffers(1, &rn->vbo);
        if (rn->texVbo) glDeleteBuffers(1, &rn->texVbo);
        if (rn->hudVbo) glDeleteBuffers(1, &rn->hudVbo);
        if (rn->quadVbo) glDeleteBuffers(1, &rn->quadVbo);
        if (rn->worldProgram) glDeleteProgram(rn->worldProgram);
        if (rn->hudProgram) glDeleteProgram(rn->hudProgram);
        eglMakeCurrent(rn->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    if (rn->display != EGL_NO_DISPLAY) {
        if (rn->surface != EGL_NO_SURFACE) eglDestroySurface(rn->display, rn->surface);
        if (rn->context != EGL_NO_CONTEXT) eglDestroyContext(rn->display, rn->context);
        eglTerminate(rn->display);
    }
    if (rn->window) {
        ANativeWindow_release(rn->window);
        rn->window = nullptr;
    }
    delete rn;
    native = nullptr;
}

void Renderer::Resize(int w, int h) {
    auto* rn = static_cast<RendererNative*>(native);
    if (!rn) return;
    rn->width = w;
    rn->height = h;
}

double Renderer::Fps() const {
    auto* rn = static_cast<RendererNative*>(native);
    return rn ? rn->fps : 0.0;
}

int Renderer::Width() const {
    auto* rn = static_cast<RendererNative*>(native);
    return rn ? rn->width : 0;
}

int Renderer::Height() const {
    auto* rn = static_cast<RendererNative*>(native);
    return rn ? rn->height : 0;
}

// Upload geometry and render one frame. Drawn in game.cpp Game::Render via a
// file-local helper so geometry upload stays cached.
namespace {
struct HudVert { float x, y, r, g, b, a; };
void DrawQuad(GLuint vbo, float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
    HudVert verts[6] = {
        {x0, y0, r, g, b, a}, {x1, y0, r, g, b, a}, {x0, y1, r, g, b, a},
        {x1, y0, r, g, b, a}, {x1, y1, r, g, b, a}, {x0, y1, r, g, b, a},
    };
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_DYNAMIC_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, 6);
}
struct WorldVert {
    float x, y, z, u, v, nx, ny, nz;
};
} // namespace

void Renderer::RenderFrame(const Camera& cam) {
    // Kept for API completeness; the live loop draws via Game::Render and
    // presents with XCom_SwapBuffers (one swap per frame).
    (void)cam;
}

// Small 5x7 bitmap font for the status screen. Shapes only reach a few
// characters of layout needs: letters, digits and punctuation.
namespace {
struct Glyph { const char* rows[7]; };
const Glyph kGlyphs[] = {
    // 0-9
    {{" ### ", "#   #", "#  ##", "# # #", "##  #", "#   #", " ### "}},
    {{"  #  ", " ##  ", "# #  ", "  #  ", "  #  ", "  #  ", " ### "}},
    {{" ### ", "#   #", "    #", "   # ", "  #  ", " #   ", "#####"}},
    {{" ### ", "#   #", "    #", "  ## ", "    #", "#   #", " ### "}},
    {{"   # ", "  ## ", " # # ", "#####", "   # ", "   # ", "   # "}},
    {{"#####", "#    ", "#### ", "    #", "    #", "#   #", " ### "}},
    {{" ### ", "#    ", "#    ", "#### ", "#   #", "#   #", " ### "}},
    {{"#####", "    #", "   # ", "  #  ", " #   ", "#    ", "#    "}},
    {{" ### ", "#   #", "#   #", " ### ", "#   #", "#   #", " ### "}},
    {{" ### ", "#   #", "#   #", " ####", "    #", "    #", " ### "}},
    // A B C D E F G H I J K L M
    {{" ### ", "#   #", "#   #", "#####", "#   #", "#   #", "#   #"}},
    {{"#### ", "#   #", "#   #", "#### ", "#   #", "#   #", "#### "}},
    {{" ### ", "#   #", "#    ", "#    ", "#    ", "#   #", " ### "}},
    {{"#### ", "#   #", "#   #", "#   #", "#   #", "#   #", "#### "}},
    {{"#####", "#    ", "#    ", "#### ", "#    ", "#    ", "#####"}},
    {{"#####", "#    ", "#    ", "#### ", "#    ", "#    ", "#    "}},
    {{" ### ", "#   #", "#    ", "#  ##", "#   #", "#   #", " ### "}},
    {{"#   #", "#   #", "#   #", "#####", "#   #", "#   #", "#   #"}},
    {{" ### ", "  #  ", "  #  ", "  #  ", "  #  ", "  #  ", " ### "}},
    {{"#####", "    #", "    #", "    #", "    #", "#   #", " ### "}},
    {{"#   #", "#   #", "#   #", "#   #", "#   #", "#  # ", " ##  "}},
    {{"#    ", "#    ", "#    ", "#    ", "#    ", "#    ", "#####"}},
    {{"#   #", "## ##", "# # #", "# # #", "#   #", "#   #", "#   #"}},
    // N O P Q R S T U V W X Y Z
    {{"#   #", "##  #", "# # #", "#  ##", "#   #", "#   #", "#   #"}},
    {{" ### ", "#   #", "#   #", "#   #", "#   #", "#   #", " ### "}},
    {{"#### ", "#   #", "#   #", "#### ", "#    ", "#    ", "#    "}},
    {{" ### ", "#   #", "#   #", "#   #", "# # #", "#  # ", " ## #"}},
    {{"#### ", "#   #", "#   #", "#### ", "# #  ", "#  # ", "#   #"}},
    {{" ####", "#    ", "#    ", " ### ", "    #", "    #", "#### "}},
    {{"#####", "  #  ", "  #  ", "  #  ", "  #  ", "  #  ", "  #  "}},
    {{"#   #", "#   #", "#   #", "#   #", "#   #", "#   #", " ### "}},
    {{"#   #", "#   #", "#   #", "#   #", "#   #", " # # ", "  #  "}},
    {{"#   #", "#   #", "#   #", "# # #", "# # #", "## ##", "#   #"}},
    {{"#   #", " # # ", "  #  ", "  #  ", "  #  ", " # # ", "#   #"}},
    {{"#   #", " # # ", "  #  ", "  #  ", "  #  ", "  #  ", "  #  "}},
    {{"#####", "    #", "   # ", "  #  ", " #   ", "#    ", "#####"}},
};
static const Glyph kGlyphHyphen = {{"     ", "     ", "     ", " ### ", "     ", "     ", "     "}};
static const Glyph kGlyphSlash = {{"    #", "   # ", "  #  ", " #   ", "#    ", "     ", "     "}};
static const Glyph kGlyphPeriod = {{"     ", "     ", "     ", "     ", "     ", "  #  ", "  #  "}};
static const Glyph kGlyphColon = {{"     ", "  #  ", "  #  ", "     ", "  #  ", "  #  ", "     "}};
static const Glyph kGlyphUnderscore = {{"     ", "     ", "     ", "     ", "     ", "     ", "#####"}};

const Glyph* GlyphFor(char c) {
    if (c >= '0' && c <= '9') return &kGlyphs[c - '0'];
    if (c >= 'A' && c <= 'Z') return &kGlyphs[10 + (c - 'A')];
    if (c >= 'a' && c <= 'z') return &kGlyphs[10 + (c - 'a')];
    if (c == '-') return &kGlyphHyphen;
    if (c == '/') return &kGlyphSlash;
    if (c == '.') return &kGlyphPeriod;
    if (c == ':') return &kGlyphColon;
    if (c == '_') return &kGlyphUnderscore;
    return nullptr;
}
void DrawText(GLuint vbo, float x, float yTop, float scale, const std::string& text,
              float r, float g, float b, float a) {
    float cw = 6.0f * scale;
    float cx = x;
    for (char c : text) {
        if (c == ' ') { cx += cw; continue; }
        const Glyph* gl = GlyphFor(c);
        if (!gl) { cx += cw; continue; }
        for (int row = 0; row < 7; ++row)
            for (int col = 0; col < 5; ++col)
                if (gl->rows[row][col] == '#')
                    DrawQuad(vbo, cx + col * scale, yTop + row * scale,
                             cx + (col + 1) * scale, yTop + (row + 1) * scale, r, g, b, a);
        cx += cw;
    }
}
}

void Renderer::DrawStatusScreen(const std::string& title, const std::string& line, float progress) {
    auto* rn = static_cast<RendererNative*>(native);
    if (!rn || !rn->hudProgram) return;
    int W = rn->width, H = rn->height;
    if (W <= 0 || H <= 0) return;
    glViewport(0, 0, W, H);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glClearColor(0.08f, 0.12f, 0.22f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glUseProgram(rn->hudProgram);
    GLint hRes = glGetUniformLocation(rn->hudProgram, "uRes");
    glUniform2f(hRes, (float)W, (float)H);
    GLint aPos = glGetAttribLocation(rn->hudProgram, "aPos");
    GLint aColor = glGetAttribLocation(rn->hudProgram, "aColor");
    glBindBuffer(GL_ARRAY_BUFFER, rn->hudVbo);
    glEnableVertexAttribArray((GLuint)aPos);
    glEnableVertexAttribArray((GLuint)aColor);
    glVertexAttribPointer((GLuint)aPos, 2, GL_FLOAT, GL_FALSE, sizeof(HudVert), reinterpret_cast<void*>(0));
    glVertexAttribPointer((GLuint)aColor, 4, GL_FLOAT, GL_FALSE, sizeof(HudVert), reinterpret_cast<void*>(offsetof(HudVert, r)));
    float panelW = std::min<float>((float)W * 0.86f, 980.0f);
    float panelH = std::min<float>((float)H * 0.52f, 420.0f);
    float px = ((float)W - panelW) * 0.5f;
    float py = ((float)H - panelH) * 0.42f;
    DrawQuad(rn->hudVbo, px, py, px + panelW, py + panelH, 0.05f, 0.08f, 0.16f, 0.96f);
    DrawQuad(rn->hudVbo, px, py, px + panelW, py + 6, 0.35f, 0.65f, 1.0f, 1.0f);
    DrawQuad(rn->hudVbo, px, py + panelH - 6, px + panelW, py + panelH, 0.35f, 0.65f, 1.0f, 1.0f);
    float scale = std::max(2.0f, panelW / 320.0f);
    float tx = px + 36.0f;
    DrawText(rn->hudVbo, tx, py + 30.0f, scale, title, 1.0f, 1.0f, 1.0f, 1.0f);
    float lineScale = scale * 0.72f;
    float lineY = py + 30.0f + 9.0f * scale;
    std::string cur;
    for (size_t i = 0; i <= line.size(); ++i) {
        if (i == line.size() || line[i] == '\n') {
            DrawText(rn->hudVbo, tx, lineY, lineScale, cur, 0.75f, 0.88f, 1.0f, 0.95f);
            lineY += 8.0f * lineScale;
            cur.clear();
        } else {
            cur.push_back(line[i]);
        }
    }

    float barX = px + 36.0f, barY = py + panelH - 64.0f;
    float barW = panelW - 72.0f, barH = 20.0f;
    DrawQuad(rn->hudVbo, barX, barY, barX + barW, barY + barH, 0.10f, 0.14f, 0.24f, 1.0f);
    if (progress >= 0.0f) {
        float f = std::clamp(progress, 0.0f, 1.0f);
        if (f > 0.01f) DrawQuad(rn->hudVbo, barX + 2, barY + 2, barX + 2 + (barW - 4) * f, barY + barH - 2, 0.35f, 0.85f, 1.0f, 1.0f);
    } else {
        double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        float seg = barW * 0.22f;
        float pos = std::fmod((float)t * barW * 0.45f, barW + seg) - seg;
        float x0 = barX + std::max(2.0f, pos);
        float x1 = barX + std::min(barW - 2.0f, pos + seg);
        if (x1 > x0) DrawQuad(rn->hudVbo, x0, barY + 2, x1, barY + barH - 2, 0.35f, 0.85f, 1.0f, 1.0f);
    }
    // Folder picker button (touch target handled in main.cpp).
    float btnX0 = px + 36.0f;
    float btnY0 = py + panelH - 120.0f;
    float btnX1 = px + panelW - 36.0f;
    float btnY1 = py + panelH - 80.0f;
    DrawQuad(rn->hudVbo, btnX0, btnY0, btnX1, btnY1, 0.20f, 0.45f, 0.95f, 1.0f);
    DrawQuad(rn->hudVbo, btnX0, btnY0, btnX1, btnY0 + 3.0f, 0.55f, 0.80f, 1.0f, 1.0f);
    DrawText(rn->hudVbo, btnX0 + 16.0f, btnY0 + 12.0f, lineScale, "SELECT GAME DATA FOLDER", 1.0f, 1.0f, 1.0f, 1.0f);

    glDisableVertexAttribArray((GLuint)aPos);
    glDisableVertexAttribArray((GLuint)aColor);
}

// File-local present: swaps the EGL surface (interval 0 = uncapped).
bool XCom_SwapBuffers(Renderer& renderer) {
    auto* rn = static_cast<RendererNative*>(renderer.native);
    if (!rn || rn->display == EGL_NO_DISPLAY) return false;
    auto now = std::chrono::steady_clock::now();
    if (rn->fpsStarted) {
        double elapsed = std::chrono::duration<double>(now - rn->fpsWindowStart).count();
        rn->frameCount++;
        if (elapsed >= 0.5) {
            rn->fps = rn->frameCount / elapsed;
            rn->frameCount = 0;
            rn->fpsWindowStart = now;
        }
    }
    EGLBoolean ok = eglSwapBuffers(rn->display, rn->surface);
    if (!ok) {
        int e = eglGetError();
        static std::atomic<int> logged{0};
        int n = logged.fetch_add(1);
        if (n < 20 || e == EGL_CONTEXT_LOST) {
            Logger::Inst().Log("egl", "eglSwapBuffers failed: " + EglError(e));
        }
        return false;
    }
    return true;
}

// =============================================================== File utils
namespace {
bool ListDir(const std::string& path, std::vector<std::string>& out) {
    DIR* d = opendir(path.c_str());
    if (!d) return false;
    while (auto* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        out.emplace_back(e->d_name);
    }
    closedir(d);
    return true;
}
std::string LowerAscii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}
std::string JoinPath(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}
bool EndsWith(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}
struct WeaponDef { const char* name; float damage; float rate; float speed; const char* desc; };
const WeaponDef kWeapons[] = {
    {"Plasma Gun", 12.0f, 0.14f, 2200.0f, "Plasma Gun"},
    {"Laser Rifle", 20.0f, 0.22f, 3000.0f, "Laser Rifle"},
    {"Minigun", 6.0f, 0.05f, 2400.0f, "Minigun"},
    {"Rocket Launcher", 80.0f, 0.8f, 1200.0f, "Rocket Launcher"},
    {"Ion Cannon", 45.0f, 0.35f, 2600.0f, "Ion Cannon"},
};
constexpr int kWeaponCount = 5;
} // namespace

// =============================================================== Game
void Game::ReportProgress(const std::string& msg) {
    Logger::Inst().Log("main", msg);
    if (progressCb_) {
        try { progressCb_(msg); } catch (...) {}
    }
}

namespace {
bool IsDirPath(const std::string& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
void CollectMapFiles(const std::string& root, int depth, std::vector<std::string>& out) {
    if (depth < 0 || !IsDirPath(root)) return;
    std::vector<std::string> entries;
    if (!ListDir(root, entries)) return;
    for (auto& n : entries) {
        std::string full = JoinPath(root, n);
        if (IsDirPath(full)) {
            CollectMapFiles(full, depth - 1, out);
        } else {
            std::string low = LowerAscii(n);
            if (EndsWith(low, ".xcm") || EndsWith(low, ".unr"))
                out.push_back(full);
        }
    }
}
void CollectPackageFiles(const std::string& root, int depth, std::vector<std::string>& out) {
    if (depth < 0 || !IsDirPath(root)) return;
    std::vector<std::string> entries;
    if (!ListDir(root, entries)) return;
    for (auto& n : entries) {
        std::string full = JoinPath(root, n);
        if (IsDirPath(full)) {
            CollectPackageFiles(full, depth - 1, out);
        } else {
            std::string low = LowerAscii(n);
            if (EndsWith(low, ".utx") || EndsWith(low, ".u"))
                out.push_back(full);
        }
    }
}
} // namespace

bool Game::Init(const std::string& assetRoot) {
    failed_.clear();
    assetRoot_ = assetRoot;
    ReportProgress("Searching for X-COM Enforcer files");
    Logger::Inst().Log("game", "Init assetRoot=" + assetRoot_);
    IndexTextures();

    std::vector<std::string> foundMaps;
    CollectMapFiles(assetRoot_, 8, foundMaps);
    std::sort(foundMaps.begin(), foundMaps.end());
    mapFiles_ = foundMaps;
    if (mapFiles_.empty()) {
        failed_ = "No .xcm/.unr maps found under " + assetRoot_;
        ReportProgress(failed_ + "\nChecked root: " + assetRoot_);
        Logger::Inst().Log("game", failed_);
        return false;
    }
    ReportProgress("Found " + std::to_string(mapFiles_.size()) + " map(s)");
    // Prefer the map named by XCOM_MAP env/property override if present
    // (adb shell setprop debug.xcom.map Map03), else Map01.
    mapIndex_ = 0;
    {
        std::string want;
        const char* envMap = std::getenv("XCOM_MAP");
        if (envMap && *envMap) want = LowerAscii(envMap);
        if (want.empty()) {
            char propBuf[PROP_VALUE_MAX] = {0};
            if (__system_property_get("debug.xcom.map", propBuf) > 0 && propBuf[0])
                want = LowerAscii(propBuf);
        }
        for (size_t i = 0; i < mapFiles_.size(); ++i) {
            std::string low = LowerAscii(mapFiles_[i]);
            if (!want.empty() && low.find(want) != std::string::npos) {
                mapIndex_ = static_cast<int>(i);
                Logger::Inst().Log("game", "map override via XCOM_MAP: " + mapFiles_[i]);
                break;
            }
            if (want.empty() && low.find("map01") != std::string::npos) { mapIndex_ = static_cast<int>(i); break; }
        }
    }
    ReportProgress("Loading map " + mapFiles_[static_cast<size_t>(mapIndex_)]);
    if (!LoadMap(mapFiles_[static_cast<size_t>(mapIndex_)])) {
        failed_ = "Failed to load first map";
        ReportProgress("Map load failed");
        return false;
    }
    ReportProgress("Starting audio");
    if (!audio_.Init()) {
        Logger::Inst().Log("game", "audio init failed (continuing silent)");
    }
    return true;
}

void Game::Shutdown() {
    audio_.Shutdown();
    mapPackage_.reset();
    texPackages_.clear();
    batchTextures_.clear();
    textureCache_.clear();
    geometry_ = MapGeometry();
}

void Game::IndexTextures() {
    // Search the whole asset root recursively so texture/code packages are
    // found no matter which folder nesting the archive uses.
    std::vector<std::string> files;
    CollectPackageFiles(assetRoot_, 8, files);
    std::sort(files.begin(), files.end());
    for (auto& full : files) {
        std::string n = full.substr(full.find_last_of("/\\") + 1);
        std::string low = LowerAscii(n);
        if (EndsWith(low, ".utx") || EndsWith(low, ".u")) {
            std::string key;
            size_t dot = low.find_last_of('.');
            if (dot != std::string::npos) key = low.substr(0, dot);
            if (!key.empty() && textureFileIndex_.find(key) == textureFileIndex_.end())
                textureFileIndex_[key] = full;
        }
    }
    Logger::Inst().Log("game", "indexed " + std::to_string(textureFileIndex_.size()) + " texture packages");
}

Package* Game::GetMeshPackage(const std::string& path) {
    auto it = meshPackages_.find(path);
    if (it != meshPackages_.end()) return it->second.get();
    auto fit = textureFileIndex_.find(LowerAscii(path.substr(path.find_last_of("/\\")+1)));
    // Actually path may be a key or full path. Try direct file.
    struct stat st{};
    std::string fullPath = path;
    if (stat(fullPath.c_str(), &st) != 0) {
        // search by basename key
        std::string base = path;
        size_t slash = base.find_last_of("/\\");
        if (slash != std::string::npos) base = base.substr(slash+1);
        size_t dot = base.find_last_of('.');
        std::string key = (dot==std::string::npos)? base : base.substr(0,dot);
        key = LowerAscii(key);
        auto fit2 = textureFileIndex_.find(key);
        if (fit2 != textureFileIndex_.end()) fullPath = fit2->second;
    }
    if (stat(fullPath.c_str(), &st) != 0) return nullptr;
    auto np = std::make_unique<Package>();
    if (!np->Load(fullPath)) return nullptr;
    Package* raw = np.get();
    meshPackages_[path] = std::move(np);
    return raw;
}

bool Game::LoadMesh(const std::string& packagePath, const std::string& meshName, MeshData& out) {
    out = MeshData();
    out.packagePath = packagePath;
    Package* pkg = GetMeshPackage(packagePath);
    if (!pkg) { Logger::Inst().Log("mesh", "package not found: " + packagePath); return false; }
    int32_t exportIdx = 0;
    for (int32_t i = 1; i <= pkg->ExportCount(); ++i) {
        if (pkg->ObjectClass(i) == "LodMesh" || pkg->ObjectClass(i) == "Mesh") {
            if (pkg->ObjectName(i) == meshName) { exportIdx = i; break; }
        }
    }
    if (exportIdx == 0) { Logger::Inst().Log("mesh", "mesh not found: " + meshName + " in " + packagePath); return false; }
    const ExportEntry& e = pkg->Export(exportIdx);
    if (e.serialSize < 10 || e.serialOffset < 0) return false;
    if ((size_t)e.serialOffset + (size_t)e.serialSize > pkg->Data().size()) return false;
    xcom::ByteReader rd(pkg->Data().data() + e.serialOffset, e.serialSize);
    int ver = pkg->Version();
    bool gt61 = ver > 61;
    // property skipper
    for (;;) {
        int32_t nameIdx = rd.CompactInt();
        if (pkg->Name(nameIdx) == "None") break;
        uint8_t info = rd.U8();
        int type = info & 0x0F;
        bool isArray = (info & 0x80) != 0;
        if (type == 10) rd.CompactInt(); // struct name
        int selector = (info >> 4) & 7;
        int32_t dataSize = 0;
        switch (selector) {
            case 0: dataSize=1; break; case 1: dataSize=2; break; case 2: dataSize=4; break;
            case 3: dataSize=12; break; case 4: dataSize=16; break;
            case 5: dataSize=rd.U8(); break; case 6: dataSize=rd.U16(); break; case 7: dataSize=rd.I32(); break;
        }
        if (type != 3 && isArray) { // not BoolProperty
            uint8_t b = rd.U8();
            if (b >= 128) {
                uint8_t b2 = rd.U8();
                if (b & 0x40) { rd.U8(); rd.U8(); }
            }
        }
        rd.Skip(dataSize);
    }
    // UPrimitive native: BoundingBox 25 + BoundingSphere 16
    rd.Skip(25 + 16);
    // Verts lazy
    if (gt61) rd.I32(); // skipPos
    int nVerts = rd.CompactInt();
    out.packedVerts.resize((size_t)nVerts);
    for (int i = 0; i < nVerts; ++i) out.packedVerts[i] = rd.U32(); // wait FMeshVert is compact int? Actually serialized as GET_DWORD (u32). rd.U32 reads 4 bytes. But FMeshVert packed is 32-bit. Use U32.
    // Actually rd has no direct U32? ByteReader has U32(). yes.
    // Tris lazy
    if (gt61) rd.I32();
    int nTris = rd.CompactInt();
    rd.Skip((size_t)nTris * 20);
    // AnimSeqs
    int nAnim = rd.CompactInt();
    for (int i = 0; i < nAnim; ++i) {
        if (ver >= 115) rd.F32();
        rd.CompactInt(); // Name
        int32_t grp = rd.CompactInt();
        if (grp != pkg->FindNameIndex("None")) { /* consumed */ }
        rd.I32(); rd.I32(); // StartFrame, NumFrames
        int nNotif = rd.CompactInt();
        for (int j = 0; j < nNotif; ++j) { rd.F32(); rd.CompactInt(); if (ver >= 112) rd.CompactInt(); }
        rd.F32(); // Rate
    }
    // Connects lazy
    if (gt61) rd.I32();
    int nConn = rd.CompactInt();
    rd.Skip((size_t)nConn * 8);
    // BoundingBox + BoundingSphere
    rd.Skip(25 + 16);
    // VertLinks lazy
    if (gt61) rd.I32();
    int nVL = rd.CompactInt();
    rd.Skip((size_t)nVL * 4);
    // Textures
    int nTex = rd.CompactInt();
    out.textureObjs.resize(nTex);
    for (int i = 0; i < nTex; ++i) out.textureObjs[i] = rd.CompactInt();
    // BoundingBoxes
    int nBB = rd.CompactInt();
    rd.Skip((size_t)nBB * 25);
    // BoundingSpheres
    int nBS = rd.CompactInt();
    rd.Skip((size_t)nBS * 16);
    // VertexCount, FrameCount
    out.vertexCount = rd.I32();
    out.frameCount = rd.I32();
    // and/or flags
    rd.U32(); rd.U32();
    // MeshScale, MeshOrigin, RotOrigin
    out.meshScale = {rd.F32(), rd.F32(), rd.F32()};
    out.meshOrigin = {rd.F32(), rd.F32(), rd.F32()};
    Logger::Inst().Log("mesh", meshName + " meshScale=" + std::to_string(out.meshScale.x) + "," + std::to_string(out.meshScale.y) + "," + std::to_string(out.meshScale.z) +
                       " origin=" + std::to_string(out.meshOrigin.x) + "," + std::to_string(out.meshOrigin.y) + "," + std::to_string(out.meshOrigin.z));
    out.rotOrigin[0] = rd.I32(); out.rotOrigin[1] = rd.I32(); out.rotOrigin[2] = rd.I32(); // RotOrigin pitch,yaw,roll
    rd.I32(); rd.I32(); // curPoly, curVertex
    // TextureLOD
    if (ver == 65) rd.F32();
    else if (ver >= 66) { int nLOD = rd.CompactInt(); rd.Skip((size_t)nLOD*4); }
    std::string cls = pkg->ObjectClass(exportIdx);
    if (cls != "Mesh") {
        // CollapsePointThus
        int nCPT = rd.CompactInt(); rd.Skip((size_t)nCPT*2);
        int nFL = rd.CompactInt(); rd.Skip((size_t)nFL*2);
        int nFaces = rd.CompactInt();
        out.faces.resize(nFaces);
        for (int i = 0; i < nFaces; ++i) {
            out.faces[i].w[0] = rd.U16();
            out.faces[i].w[1] = rd.U16();
            out.faces[i].w[2] = rd.U16();
            out.faces[i].materialIndex = rd.U16();
        }
        int nCWT = rd.CompactInt(); rd.Skip((size_t)nCWT*2);
        int nWed = rd.CompactInt();
        out.wedges.resize(nWed);
        for (int i = 0; i < nWed; ++i) {
            out.wedges[i].iVertex = rd.U16();
            uint8_t u = rd.U8();
            uint8_t v = rd.U8();
            out.wedges[i].u = u / 255.0f;
            out.wedges[i].v = v / 255.0f;
        }
        int nMat = rd.CompactInt();
        out.materials.resize(nMat);
        for (int i = 0; i < nMat; ++i) {
            out.materials[i].polyFlags = rd.U32();
            out.materials[i].textureIndex = rd.I32();
        }
        int nSF = rd.CompactInt(); rd.Skip((size_t)nSF*8);
        rd.I32(); rd.I32(); // modelVerts, specialVerts
        rd.F32(); rd.F32(); rd.F32(); rd.I32(); rd.F32(); rd.F32(); // scalemax,hyst,strength,minverts,morph,zdisp
        int nRAV = rd.CompactInt(); rd.Skip((size_t)nRAV*2);
        rd.I32(); // oldFrameVerts
    } else {
        // Mesh class: convert tris to faces/wedges/materials
        // Build materials from textures
        out.materials.resize(out.textureObjs.size());
        for (size_t i = 0; i < out.materials.size(); ++i) { out.materials[i].polyFlags = 0; out.materials[i].textureIndex = (int)i; }
        // faces from tris: need tri data; we skipped. Re-parse? We skipped tris. For Mesh class rare. Skip full support.
    }
    Logger::Inst().Log("mesh", meshName + " texObjs=" + std::to_string(out.textureObjs.size()) +
                       " materials=" + std::to_string(out.materials.size()));
    out.valid = (out.vertexCount > 0 && !out.faces.empty() && !out.wedges.empty());
    Logger::Inst().Log("mesh", "loaded " + meshName + " verts=" + std::to_string(out.vertexCount) +
                 " frames=" + std::to_string(out.frameCount) + " faces=" + std::to_string(out.faces.size()) +
                 " wedges=" + std::to_string(out.wedges.size()));
    return out.valid;
}

MeshData* Game::GetMesh(const std::string& packagePath, const std::string& meshName) {
    std::string key = packagePath + "|" + meshName;
    auto it = meshCache_.find(key);
    if (it != meshCache_.end()) return &it->second;
    MeshData md;
    if (!LoadMesh(packagePath, meshName, md)) return nullptr;
    auto ins = meshCache_.emplace(key, std::move(md));
    return &ins.first->second;
}

TextureImage Game::LoadMeshTexture(const std::string& packagePath, int32_t objIdx) {
    std::string key = packagePath + "|" + std::to_string(objIdx);
    auto it = meshTextureCache_.find(key);
    if (it != meshTextureCache_.end()) return it->second;
    TextureImage img;
    Package* pkg = GetMeshPackage(packagePath);
    if (!pkg || objIdx <= 0 || objIdx > pkg->ExportCount()) { meshTextureCache_[key]=img; return img; }
    DecodeTextureFromPackage(*pkg, objIdx, img);
    meshTextureCache_[key] = img;
    return img;
}

TextureImage Game::LoadTextureByImport(int32_t objIdx) {
    auto it = textureCache_.find(objIdx);
    if (it != textureCache_.end()) return it->second;
    TextureImage img;
    if (objIdx == 0) {
        // A texture index of 0 means "no texture" (UE1 None). Bonus05 has
        // 6 polys with index 0: they form one batch that must not vanish.
        // Return a valid 1x1 mid-gray image so the batch draws gray.
        img.width = 1;
        img.height = 1;
        img.rgba = {128, 128, 128, 255};
        img.valid = true;
        textureCache_[objIdx] = img;
        return img;
    }
    if (mapPackage_ && objIdx < 0 && -objIdx <= mapPackage_->ImportCount()) {
        const ImportEntry& imp = mapPackage_->Import(objIdx);
        std::string objName = mapPackage_->Name(imp.objectNameIdx);
        // Outer chain, nearest first. Example Map36: DMG-metallab02 sits
        // in group LabPal (-1) inside package LabFull (-2). Example
        // Bonus05: Continue_Power sits in group Icons (-21) inside
        // package XInventory (-9), whose file is System/XInventory.u.
        // The old code kept only the outermost name, which is wrong for
        // the second case. Keep every outer name: the real file can be
        // any step of the chain, and the nearest step wins.
        std::vector<std::string> chainKeys;
        {
            int32_t cur = imp.packageObjectIndex;
            int guard = 0;
            while (cur < 0 && -cur <= mapPackage_->ImportCount() && guard++ < 8) {
                const ImportEntry& outer = mapPackage_->Import(cur);
                chainKeys.push_back(LowerAscii(mapPackage_->Name(outer.objectNameIdx)));
                cur = outer.packageObjectIndex;
            }
            if (chainKeys.empty())
                chainKeys.push_back(LowerAscii(mapPackage_->Name(imp.classPackageNameIdx)));
        }
        // Remember every group this map names, in first-seen order. The
        // last-resort scan below only opens these files, never all 42.
        for (const std::string& k : chainKeys) {
            if (std::find(importGroupKeys_.begin(), importGroupKeys_.end(), k) ==
                importGroupKeys_.end())
                importGroupKeys_.push_back(k);
        }
        std::string rootPkg = chainKeys.back();
        // Map36 asks LabFull for DMG-metallab02 under group LabPal.
        // LabFull holds metallab02 (no DMG- prefix) and has no
        // DMG-metallab02 record at all, so retry without the prefix.
        // This is a name fix, tried only inside the chain packages and
        // the named-group scan below, never in a random package.
        std::string tryName = objName;
        if (objName.size() > 4 && objName.compare(0, 4, "DMG-") == 0)
            tryName = objName.substr(4);
        auto isTexClass = [](const std::string& cls) {
            return cls == "Texture" || cls == "WetTexture" || cls == "FireTexture" ||
                   cls == "WaterTexture" || cls == "IceTexture";
        };
        // Try one name in one package. Several Fractals exports share
        // one name: a Palette and a FireTexture/WetTexture both called
        // "smallflame01". FindObjectByName returns the FIRST match,
        // which is the Palette here and can never decode, so after a
        // failure also try every later same-name texture-class export.
        auto tryNameIn = [&](Package& pkg, const std::string& name) -> bool {
            int32_t found = 0;
            if (!pkg.FindObjectByName(name, found) || found <= 0) return false;
            DecodeTextureFromPackage(pkg, found, img);
            if (img.valid) return true;
            for (int32_t ci = 1; ci <= pkg.ExportCount(); ++ci) {
                if (ci == found || pkg.ObjectName(ci) != name) continue;
                if (!isTexClass(pkg.ObjectClass(ci))) continue;
                DecodeTextureFromPackage(pkg, ci, img);
                if (img.valid) return true;
            }
            return false;
        };
        // Cached load for chain packages (the normal path, few files).
        auto loadCached = [&](const std::string& key) -> Package* {
            auto pit = texPackages_.find(key);
            if (pit != texPackages_.end()) return pit->second.get();
            auto fit = textureFileIndex_.find(key);
            if (fit == textureFileIndex_.end()) return nullptr;
            auto np = std::make_unique<Package>();
            if (!np->Load(fit->second)) return nullptr;
            Package* raw = np.get();
            texPackages_[key] = std::move(np);
            return raw;
        };
        // 1) The import's own chain, nearest outer first, exact name
        //    then DMG-stripped name. This covers Editor.BkgndHi,
        //    UWindow.BlackTexture, XInventory.Continue_Power (chain:
        //    icons -> xinventory; icons.u does not exist, the next
        //    step hits) and LabFull.DMG-metallab02 (stripped retry).
        for (const std::string& key : chainKeys) {
            Package* pkg = loadCached(key);
            if (!pkg) continue;
            if (tryNameIn(*pkg, objName)) break;
            if (tryName != objName && tryNameIn(*pkg, tryName)) break;
        }
        // 2) Last resort: the name in other groups/packages that THIS
        //    map's own import list names (importGroupKeys_). The old
        //    code scanned all 42 indexed files in alphabetical order
        //    and kept them all in memory (123 MB); 88 texture names
        //    exist in more than one package, so an alphabetical first
        //    hit can be the wrong picture. These files are opened
        //    transiently and freed at once; only a real hit is cached.
        if (!img.valid) {
            for (const std::string& key : importGroupKeys_) {
                if (std::find(chainKeys.begin(), chainKeys.end(), key) != chainKeys.end())
                    continue;
                auto fit = textureFileIndex_.find(key);
                if (fit == textureFileIndex_.end()) continue;
                auto np = std::make_unique<Package>();
                if (!np->Load(fit->second)) continue;
                bool hit = tryNameIn(*np, objName) ||
                           (tryName != objName && tryNameIn(*np, tryName));
                if (hit) {
                    Package* raw = np.get();
                    texPackages_[key] = std::move(np);
                    (void)raw;
                    break;
                }
            }
        }
        if (!img.valid) {
            Logger::Inst().Log("texture", "decode failed for " + rootPkg + "." + objName + " (idx " +
                                          std::to_string(objIdx) + ")");
        }
    }
    textureCache_[objIdx] = img;
    return img;
}

bool Game::LoadMap(const std::string& path) {
    ReportProgress("Parsing map file");
    mapPackage_ = std::make_unique<Package>();
    if (!mapPackage_->Load(path)) return false;
    importGroupKeys_.clear();
    ReportProgress("Building world geometry");
    BuildGeometry();
    ReportProgress("Decoding textures");
    // Decode the CPU-side texture for every geometry batch (GL upload
    // happens later in Render on the render thread).
    batchTextures_.assign(geometry_.batches.size(), TextureImage());
    {
        int okTex = 0;
        for (size_t bi = 0; bi < geometry_.batches.size(); ++bi) {
            if (bi % 8 == 0 && !geometry_.batches.empty())
                ReportProgress("Decoding textures " + std::to_string(bi) + "/" +
                               std::to_string(geometry_.batches.size()));
            batchTextures_[bi] = LoadTextureByImport(geometry_.batches[bi].texObjIdx);
            if (batchTextures_[bi].valid) ++okTex;
        }
        Logger::Inst().Log("game", "batch textures decoded=" + std::to_string(okTex) + "/" +
                     std::to_string(geometry_.batches.size()));
    }
    auto actors = mapPackage_->ExtractActors();
    Logger::Inst().Log("game", "actors=" + std::to_string(actors.size()));
    pathNodes_.clear();
    spawnPoints_.clear();
    Vec3 playerStart{0, 0, 256};
    bool haveStart = false;
    for (auto& a : actors) {
        if (a.className == "PathNode") pathNodes_.push_back(a.location);
        else if (a.className == "PlayerStart" && !haveStart) { playerStart = a.location; haveStart = true; }
        else if (a.className == "AlienGenerator") spawnPoints_.push_back(a.location);
        else if (a.className == "ItemSpawner") {
            Pickup p; p.pos = a.location + Vec3{0, 0, 32}; p.type = 2; p.amount = 25; p.alive = true;
            pickups_.push_back(p);
        }
    }
    if (!haveStart && !pathNodes_.empty()) playerStart = pathNodes_[0];
    // Ground the spawn: most .xcm maps keep the CSG result only inside the
    // big Model export (not yet decoded), so the trace may find no floor.
    // Fall back to the highest triangle within 512 units in XY (and at most
    // 1200 below the start); log which case happened per map.
    {
        float gz = 0;
        Vec3 probe{playerStart.x, playerStart.y, playerStart.z + 20.0f};
        if (TraceGround(probe, gz)) {
            Logger::Inst().Log("game", "spawn grounded on floor z=" + std::to_string(gz) +
                             " startZ=" + std::to_string(playerStart.z));
        } else {
            float bestZ = -1e18f;
            bool foundNear = false;
            const auto& verts = geometry_.verts;
            const auto& idx = geometry_.indices;
            for (size_t t = 0; t + 2 < idx.size(); t += 3) {
                const auto& a = verts[idx[t]];
                const auto& b = verts[idx[t + 1]];
                const auto& c = verts[idx[t + 2]];
                float denom = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
                if (std::abs(denom) < 1e-6f) continue;
                float w0 = ((b.y - c.y) * (playerStart.x - c.x) + (c.x - b.x) * (playerStart.y - c.y)) / denom;
                float w1 = ((c.y - a.y) * (playerStart.x - c.x) + (a.x - c.x) * (playerStart.y - c.y)) / denom;
                float w2 = 1.0f - w0 - w1;
                if (w0 < -0.01f || w1 < -0.01f || w2 < -0.01f) continue;
                float z = w0 * a.z + w1 * b.z + w2 * c.z;
                if (z > bestZ) { bestZ = z; foundNear = true; }
            }
            if (!foundNear) {
                // No triangle under the start at all: use nearest vertex
                // in XY within 512 units, else the world bounds floor.
                float bestD2 = 512.0f * 512.0f;
                for (auto& v : verts) {
                    float dx = v.x - playerStart.x, dy = v.y - playerStart.y;
                    float d2 = dx * dx + dy * dy;
                    if (d2 < bestD2) { bestD2 = d2; bestZ = v.z; foundNear = true; }
                }
            }
            if (foundNear && bestZ > playerStart.z - 1200.0f) {
                playerStart.z = bestZ;
                Logger::Inst().Log("game", "spawn fallback floor z=" + std::to_string(bestZ) +
                                 " (no triangle under PlayerStart; world Model not yet decoded)");
            } else {
                Logger::Inst().Log("game", "spawn NOFLOOR (no geometry near PlayerStart; world Model not yet decoded)");
            }
        }
    }
    playerPos = playerStart;
    playerVel = {0, 0, 0};
    playerYaw = 0; playerPitch = 0;
    health = maxHealth; shield = 0; score = 0; dataPoints = 0;
    weaponIndex = 0; fireCooldown = 0;
    invulnTimer = rapidFireTimer = doubleDamageTimer = 0;
    enemies_.clear();
    projectiles_.clear();
    powerups_.clear();
    SpawnInitialEnemies();
    for (int i = 0; i < 3; ++i) {
        Pickup p; p.pos = playerStart + Vec3{120.0f * (i - 1), 150.0f, 40.0f};
        p.type = 0; p.amount = 25; p.alive = true;
        pickups_.push_back(p);
    }
    PowerUp pu; pu.pos = playerStart + Vec3{0, 300, 60}; pu.type = 1; pu.alive = true;
    powerups_.push_back(pu);
    cameraInit_ = false;
    spawnTimer_ = 0;
    elapsed_ = 0;
    Logger::Inst().Log("game", "map loaded: " + path + " pathNodes=" +
                 std::to_string(pathNodes_.size()) + " spawns=" + std::to_string(spawnPoints_.size()) +
                 " tris=" + std::to_string(geometry_.indices.size() / 3));
    return true;
}

// FBSP Polys layout (verified byte-exact on Map01 Polys30599, 535 bytes):
//   u8 0x00, i32 count,
//   per poly: i32 flags, u8 numVerts, FVector Base, FVector Normal,
//             FVector TextureU, FVector TextureV, numVerts x FVector verts,
//             i32 linkIndex, compact stream: 0, textureObjIdx, ?, index,
//             -1 terminator (2 bytes: 81 00, second byte shared with the
//             next record's flags low byte),
//   trailing i32 (4 bytes) after the last poly.
// Texture objIdx is the 2nd compact int of the tail (e.g. -4 = envirock13).
// Model (BSP) export layout, verified on Map03 #733 (2581 nodes, 1092
// surfs, 37725 verts, 2580 polys, planarity exact) and Map01 #1022:
//   [42-byte header for big models; the offset varies for small ones,
//    so we scan candidate bases 0..64 and keep the parse whose polys
//    all lie on their node plane (max distance 1.0 world unit)]
//   CI count, Vectors[nvec] (3xf32),
//   CI count, Points[npts] (3xf32),
//   CI count, Nodes: FPlane(4xf32), u64 zoneMask, u8 nodeFlags,
//     7 compact ints [iVertPool, iSurf, iFront, iBack, iPlane,
//     iCollisionBound, iRenderBound], u8 iZone0, u8 iZone1,
//     u8 numVertices, i32 iLeaf0, i32 iLeaf1,
//   CI count, Surfs: CI textureObjIdx, u32 polyFlags,
//     6 compact ints [pBase(point idx), vNormal(vec idx),
//     vTextureU(vec idx), vTextureV(vec idx), iLightMap, iBrushPoly],
//     i16 panU, i16 panV, CI actorObjIdx,
//   CI count, Verts: pairs of CI [pVertex(point idx), iSide].
// A poly is node verts [iVertPool, iVertPool+numVertices) resolved through
// Points; UV = dot(point - Points[pBase], vecs[vTextureU/V]) plus pan,
// with V negated (UE1 texture space). Polys may repeat a corner point
// (degenerate fan triangles are skipped).
namespace {
struct ModelSurf {
    int32_t texObjIdx = 0;
    uint32_t polyFlags = 0;
    int32_t pBase = 0, vNormal = 0, vTexU = 0, vTexV = 0;
    int32_t panU = 0, panV = 0;
};
struct ModelNode {
    float plane[4] = {0, 0, 0, 0};
    int32_t iVertPool = 0;
    int32_t iSurf = 0;
    int32_t numVerts = 0;
};
bool ReadVec3List(ByteReader& rd, std::vector<Vec3>& out, int32_t count) {
    if (count < 0 || count > 200000) return false;
    if (rd.Remaining() < static_cast<size_t>(count) * 12) return false;
    out.reserve(static_cast<size_t>(count));
    for (int32_t i = 0; i < count; ++i) {
        Vec3 v{rd.F32(), rd.F32(), rd.F32()};
        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) return false;
        out.push_back(v);
    }
    return true;
}
} // namespace

void Game::BuildModelGeometry(Package& pkg, std::map<int64_t, std::vector<uint32_t>>& perTex,
                              float& minX, float& minY, float& minZ,
                              float& maxX, float& maxY, float& maxZ,
                              bool bigOnly, int& bigPolys) {
    bigPolys = 0;
    int decodedModels = 0, totalPolys = 0;
    for (int32_t i = 1; i <= pkg.ExportCount(); ++i) {
        if (pkg.ObjectClass(i) != "Model") continue;
        const ExportEntry& e = pkg.Export(i);
        if (e.serialSize < 60 || e.serialOffset < 0) continue;
        // In bigOnly mode (the world-source probe) only the largest
        // Model counts: brush Models are small and their polys sit at
        // the brush origin, not in world space, so they must never
        // replace the Polys world.
        if (bigOnly && e.serialSize < 200000) continue;
        if (static_cast<size_t>(e.serialOffset) + static_cast<size_t>(e.serialSize) > pkg.Data().size()) continue;
        const uint8_t* raw = pkg.Data().data() + e.serialOffset;
        size_t rawSize = static_cast<size_t>(e.serialSize);
        bool done = false;
        for (int attempt = 0; attempt < 66 && !done; ++attempt) {
            int base = (attempt == 0) ? 42 : attempt - 1;
            if (attempt > 0 && base == 42) continue;
            ByteReader rd(raw, rawSize);
            rd.Seek(static_cast<size_t>(base));
            int32_t nvec = rd.CompactInt();
            std::vector<Vec3> vecs;
            if (!ReadVec3List(rd, vecs, nvec)) continue;
            int32_t npts = rd.CompactInt();
            std::vector<Vec3> pts;
            if (!ReadVec3List(rd, pts, npts)) continue;
            int32_t nnodes = rd.CompactInt();
            if (nnodes <= 0 || nnodes > 100000) continue;
            std::vector<ModelNode> nodes;
            nodes.reserve(static_cast<size_t>(nnodes));
            bool bad = false;
            for (int32_t ni = 0; ni < nnodes && !bad; ++ni) {
                if (rd.Remaining() < 16 + 8 + 1 + 3 + 8) { bad = true; break; }
                ModelNode nd;
                for (int k = 0; k < 4; ++k) nd.plane[k] = rd.F32();
                rd.Skip(8);
                rd.Skip(1);
                int32_t vals[7] = {0};
                for (int k = 0; k < 7; ++k) vals[k] = rd.CompactInt();
                nd.iVertPool = vals[0];
                nd.iSurf = vals[1];
                rd.Skip(2);
                nd.numVerts = rd.U8();
                rd.Skip(8);
                if (!std::isfinite(nd.plane[0]) || !std::isfinite(nd.plane[1]) ||
                    !std::isfinite(nd.plane[2]) || !std::isfinite(nd.plane[3])) bad = true;
                nodes.push_back(nd);
            }
            if (bad) continue;
            int32_t nsurf = rd.CompactInt();
            if (nsurf < 0 || nsurf > 50000) continue;
            std::vector<ModelSurf> surfs;
            surfs.reserve(static_cast<size_t>(nsurf));
            for (int32_t si = 0; si < nsurf && !bad; ++si) {
                ModelSurf sf;
                sf.texObjIdx = rd.CompactInt();
                sf.polyFlags = static_cast<uint32_t>(rd.U32());
                sf.pBase = rd.CompactInt();
                sf.vNormal = rd.CompactInt();
                sf.vTexU = rd.CompactInt();
                sf.vTexV = rd.CompactInt();
                rd.CompactInt();
                rd.CompactInt();
                sf.panU = static_cast<int16_t>(rd.U16());
                sf.panV = static_cast<int16_t>(rd.U16());
                rd.CompactInt();
                surfs.push_back(sf);
            }
            if (bad) continue;
            int32_t nvert = rd.CompactInt();
            if (nvert < 0 || nvert > 500000) continue;
            std::vector<int32_t> vertPt;
            vertPt.reserve(static_cast<size_t>(nvert));
            for (int32_t vi = 0; vi < nvert && !bad; ++vi) {
                int32_t a = rd.CompactInt();
                rd.CompactInt();
                vertPt.push_back(a);
            }
            if (bad) continue;
            struct CandPoly { const ModelNode* node; const ModelSurf* surf; std::vector<Vec3> pts; };
            std::vector<CandPoly> cands;
            int renderable = 0, skippedBad = 0;
            // A couple of shipped Models (Map26 #1098, Map35 #1701,
            // Map12 #2252) hold a handful of polys whose stored plane is
            // 1.5-4 units off their points (real data, not a parse error:
            // every index is in range and 4777 of 4782 polys are exact).
            // Skip only the bad polys; accept the Model when at least
            // 90% of renderable polys pass every check. A wrong header
            // base still fails: it scrambles vectors/points, so almost
            // every poly fails the plane test.
            for (auto& nd : nodes) {
                if (nd.numVerts < 3) continue;
                ++renderable;
                if (nd.iVertPool < 0 || nd.iVertPool + nd.numVerts > nvert ||
                    nd.iSurf < 0 || nd.iSurf >= nsurf) { ++skippedBad; continue; }
                const ModelSurf& sf = surfs[static_cast<size_t>(nd.iSurf)];
                if (sf.pBase < 0 || sf.pBase >= npts ||
                    sf.vNormal < 0 || sf.vNormal >= nvec ||
                    sf.vTexU < 0 || sf.vTexU >= nvec ||
                    sf.vTexV < 0 || sf.vTexV >= nvec) { ++skippedBad; continue; }
                CandPoly cp;
                cp.node = &nd;
                cp.surf = &sf;
                bool polyOk = true;
                for (int32_t k = 0; k < nd.numVerts; ++k) {
                    int32_t pidx = vertPt[static_cast<size_t>(nd.iVertPool + k)];
                    if (pidx < 0 || pidx >= npts) { polyOk = false; break; }
                    const Vec3& q = pts[static_cast<size_t>(pidx)];
                    float d = std::abs(nd.plane[0] * q.x + nd.plane[1] * q.y +
                                       nd.plane[2] * q.z - nd.plane[3]);
                    if (d > 1.0f) { polyOk = false; break; }
                    cp.pts.push_back(q);
                }
                if (!polyOk) { ++skippedBad; continue; }
                cands.push_back(std::move(cp));
            }
            if (renderable == 0 || cands.empty() ||
                static_cast<int>(cands.size()) < (renderable * 9) / 10) continue;
            for (auto& cp : cands) {
                const ModelSurf& sf = *cp.surf;
                const Vec3& bp = pts[static_cast<size_t>(sf.pBase)];
                const Vec3& tu = vecs[static_cast<size_t>(sf.vTexU)];
                const Vec3& tv = vecs[static_cast<size_t>(sf.vTexV)];
                Vec3 n{cp.node->plane[0], cp.node->plane[1], cp.node->plane[2]};
                Vec3 nn = n.Normalized();
                if (nn.Length() < 0.5f) nn = {0, 0, 1};
                struct UVP { Vec3 p; float u, v; };
                std::vector<UVP> ring;
                for (auto& q : cp.pts) {
                    if (!ring.empty()) {
                        const Vec3& lp = ring.back().p;
                        if (lp.x == q.x && lp.y == q.y && lp.z == q.z) continue;
                    }
                    Vec3 rel = q - bp;
                    UVP up;
                    up.p = q;
                    up.u = Dot(rel, tu) + static_cast<float>(sf.panU);
                    up.v = -(Dot(rel, tv) + static_cast<float>(sf.panV));
                    ring.push_back(up);
                    minX = std::min(minX, q.x); maxX = std::max(maxX, q.x);
                    minY = std::min(minY, q.y); maxY = std::max(maxY, q.y);
                    minZ = std::min(minZ, q.z); maxZ = std::max(maxZ, q.z);
                }
                if (ring.size() >= 2 && ring.front().p.x == ring.back().p.x &&
                    ring.front().p.y == ring.back().p.y && ring.front().p.z == ring.back().p.z)
                    ring.pop_back();
                if (ring.size() < 3) continue;
                uint32_t baseIdx = static_cast<uint32_t>(geometry_.verts.size());
                for (auto& up : ring) {
                    MapGeometry::Vert gv;
                    gv.x = up.p.x; gv.y = up.p.y; gv.z = up.p.z;
                    gv.u = up.u; gv.v = up.v;
                    gv.nx = nn.x; gv.ny = nn.y; gv.nz = nn.z;
                    gv.texObjIdx = sf.texObjIdx;
                    geometry_.verts.push_back(gv);
                }
                int64_t compKey = (static_cast<int64_t>(static_cast<uint32_t>(sf.texObjIdx)) << 32) |
                                  sf.polyFlags;
                auto& tri = perTex[compKey];
                for (size_t vi = 1; vi + 1 < ring.size(); ++vi) {
                    tri.push_back(baseIdx);
                    tri.push_back(baseIdx + static_cast<uint32_t>(vi));
                    tri.push_back(baseIdx + static_cast<uint32_t>(vi + 1));
                }
                ++totalPolys;
            }
            ++decodedModels;
            bigPolys += static_cast<int>(cands.size());
            done = true;
            Logger::Inst().Log("game", "Model BSP export #" + std::to_string(i) +
                         " decoded polys=" + std::to_string(cands.size()) +
                         " nodes=" + std::to_string(nnodes) + " surfs=" + std::to_string(nsurf) +
                         " base=" + std::to_string(base));
        }
    }
    Logger::Inst().Log("game", "Model BSP decoded models=" + std::to_string(decodedModels) +
                 " polys=" + std::to_string(totalPolys) +
                 (bigOnly ? " (big-only probe)" : ""));
    if (bigOnly && decodedModels == 0) totalPolys = 0;
}

void Game::BuildGeometry() {
    geometry_ = MapGeometry();
    if (!mapPackage_) return;
    Package& pkg = *mapPackage_;
    float minX = 1e9f, minY = 1e9f, minZ = 1e9f, maxX = -1e9f, maxY = -1e9f, maxZ = -1e9f;
    int parsedPolys = 0;
    int fullObjects = 0;
    int totalObjects = 0;
    std::map<int64_t, std::vector<uint32_t>> perTex;
    // World source choice: on shipped maps the Polys objects and the big
    // Model export describe the SAME baked world (Map01: Polys 6483
    // polys vs Model #1022 4811 polys over identical bounds). Merging
    // both draws the world twice and z-fights. So: probe-decode the big
    // Model alone first; when it yields a real world (>=500 polys), use
    // it as the only source. Otherwise fall back to Polys. Small brush
    // Models are never taken this way (their polys are at the brush
    // origin, not world space); they were merged before only as extra
    // geometry, and are now skipped with the probe.
    int bigPolys = 0;
    {
        float pMinX = minX, pMinY = minY, pMinZ = minZ, pMaxX = maxX, pMaxY = maxY, pMaxZ = maxZ;
        BuildModelGeometry(pkg, perTex, pMinX, pMinY, pMinZ, pMaxX, pMaxY, pMaxZ, true, bigPolys);
        if (bigPolys >= 500) {
            minX = pMinX; minY = pMinY; minZ = pMinZ;
            maxX = pMaxX; maxY = pMaxY; maxZ = pMaxZ;
            Logger::Inst().Log("game", "world source: big Model only polys=" +
                         std::to_string(bigPolys) + " (Polys skipped, no double draw)");
        } else {
            // Probe found no real world Model. Discard any partial probe
            // geometry; the Polys path below runs, then all Models
            // (small brush Models included) are merged as before.
            int probePolys = bigPolys;
            perTex.clear();
            geometry_.verts.clear();
            bigPolys = 0;
            Logger::Inst().Log("game", "world source: Polys (big Model polys=" +
                         std::to_string(probePolys) + " below threshold)");
        }
    }
    if (bigPolys == 0) {
    for (int32_t i = 1; i <= pkg.ExportCount(); ++i) {
        if (pkg.ObjectClass(i) != "Polys") continue;
        ++totalObjects;
        const ExportEntry& e = pkg.Export(i);
        if (e.serialSize < 10 || e.serialOffset < 0) continue;
        if (static_cast<size_t>(e.serialOffset) + static_cast<size_t>(e.serialSize) > pkg.Data().size()) continue;
        const uint8_t* raw = pkg.Data().data() + e.serialOffset;
        size_t rawSize = static_cast<size_t>(e.serialSize);
        ByteReader rd(raw, rawSize);
        rd.Skip(1);
        int32_t count = rd.I32();
        if (count <= 0 || count > 100000) continue;
        bool failed = false;
        int okHere = 0;
        for (int32_t pi = 0; pi < count; ++pi) {
            int32_t flags = rd.I32();
            (void)flags;
            if (rd.Eof()) { failed = true; break; }
            uint8_t numVerts = rd.U8();
            if (numVerts < 3 || numVerts > 32) { failed = true; break; }
            Vec3 baseV{rd.F32(), rd.F32(), rd.F32()};
            Vec3 normalV{rd.F32(), rd.F32(), rd.F32()};
            Vec3 texU{rd.F32(), rd.F32(), rd.F32()};
            Vec3 texV{rd.F32(), rd.F32(), rd.F32()};
            std::vector<Vec3> verts;
            verts.reserve(numVerts);
            bool bad = false;
            for (int vi = 0; vi < numVerts; ++vi) {
                if (rd.Remaining() < 12) { bad = true; break; }
                Vec3 v{rd.F32(), rd.F32(), rd.F32()};
                if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) { bad = true; break; }
                if (std::abs(v.x) > 200000.0f || std::abs(v.y) > 200000.0f || std::abs(v.z) > 200000.0f) { bad = true; break; }
                verts.push_back(v);
            }
            if (bad || verts.size() < 3) { failed = true; break; }
            int32_t link = rd.I32();
            (void)link;
            // Tail: exactly 5 compact ints [0, textureObjIdx, ?, 0, -1|0]
            // (verified on all 389 Polys objects of Map01: 3103+ polys end
            // exactly 4 bytes before the serial end).
            int32_t texObjIdx = 0;
            for (int t = 0; t < 5; ++t) {
                int32_t v = rd.CompactInt();
                if (t == 1) texObjIdx = v;
            }
            uint32_t baseIdx = static_cast<uint32_t>(geometry_.verts.size());
            Vec3 n = normalV.Normalized();
            if (n.Length() < 0.5f) n = {0, 0, 1};
            Vec3 tu = texU, tv = texV;
            if (tu.Length() < 1e-4f) tu = {1, 0, 0};
            if (tv.Length() < 1e-4f) tv = {0, 1, 0};
            for (auto& v : verts) {
                MapGeometry::Vert gv;
                gv.x = v.x; gv.y = v.y; gv.z = v.z;
                Vec3 rel = v - baseV;
                gv.u = Dot(rel, tu);
                gv.v = Dot(rel, tv);
                gv.nx = n.x; gv.ny = n.y; gv.nz = n.z;
                gv.texObjIdx = texObjIdx;
                geometry_.verts.push_back(gv);
                minX = std::min(minX, v.x); maxX = std::max(maxX, v.x);
                minY = std::min(minY, v.y); maxY = std::max(maxY, v.y);
                minZ = std::min(minZ, v.z); maxZ = std::max(maxZ, v.z);
            }
            int64_t compKey = (static_cast<int64_t>(static_cast<uint32_t>(texObjIdx)) << 32) |
                              static_cast<uint32_t>(flags);
            auto& tri = perTex[compKey];
            for (int vi = 1; vi + 1 < numVerts; ++vi) {
                tri.push_back(baseIdx);
                tri.push_back(baseIdx + static_cast<uint32_t>(vi));
                tri.push_back(baseIdx + static_cast<uint32_t>(vi + 1));
            }
            ++parsedPolys;
            ++okHere;
        }
        if (!failed && okHere == count) ++fullObjects;
    }
    // Polys fallback keeps the pre-fix merge of small Models: maps with
    // no big world Model (Bonus01-Bonus05 etc.) drew their brush Models
    // this way before and grounded on them. bigPolys stays 0 so the
    // final log keeps the Polys label.
    if (bigPolys == 0) {
        int smallModelPolys = 0;
        BuildModelGeometry(pkg, perTex, minX, minY, minZ, maxX, maxY, maxZ,
                           false, smallModelPolys);
    }
    } // Polys fallback
    // Group triangles by texture import index so each batch draws with one
    size_t totalIdx = 0;
    for (auto& kv : perTex) totalIdx += kv.second.size();
    geometry_.indices.reserve(totalIdx);
    for (auto& kv : perTex) {
        MapGeometry::Batch b;
        b.texObjIdx = static_cast<int32_t>(kv.first >> 32);
        b.polyFlags = static_cast<uint32_t>(kv.first);
        b.indexOffset = static_cast<uint32_t>(geometry_.indices.size());
        b.indexCount = static_cast<uint32_t>(kv.second.size());
        geometry_.indices.insert(geometry_.indices.end(), kv.second.begin(), kv.second.end());
        geometry_.batches.push_back(b);
    }
    // Chunk each texture batch into draws of <65536 vertices for the GLES2
    // 16-bit index path. Indices inside a chunk are rebased to the chunk's
    // lowest vertex (Batch::vertBase), and the renderer offsets vertex
    // attribute pointers by vertBase per draw. A whole index range is one
    // chunk when it already fits.
    if (!geometry_.verts.empty()) {
        geometry_.boundsMin = {minX, minY, minZ};
        geometry_.boundsMax = {maxX, maxY, maxZ};
        geometry_.valid = true;
        std::vector<MapGeometry::Batch> chunked = geometry_.batches;
        geometry_.batches.clear();
        geometry_.indices16.clear();
        for (auto& b : chunked) {
            size_t begin = b.indexOffset;
            size_t end = begin + b.indexCount;
            while (begin < end) {
                uint32_t lo = UINT32_MAX, hi = 0;
                size_t scanEnd = begin;
                while (scanEnd < end) {
                    uint32_t L = UINT32_MAX, H = 0;
                    for (size_t t = scanEnd; t < end && t < scanEnd + 3; ++t) {
                        uint32_t ix = geometry_.indices[t];
                        L = std::min(L, ix); H = std::max(H, ix);
                    }
                    if (std::min(lo, L) + 65535u < std::max(hi, H) && scanEnd > begin) break;
                    lo = std::min(lo, L);
                    hi = std::max(hi, H);
                    scanEnd += 3;
                }
                if (scanEnd == begin) scanEnd = begin + 3; // single tri, cannot split further
                MapGeometry::Batch nb;
                nb.texObjIdx = b.texObjIdx;
                nb.polyFlags = b.polyFlags;
                nb.vertBase = lo;
                nb.indexOffset = static_cast<uint32_t>(geometry_.indices16.size());
                for (size_t t = begin; t < scanEnd; ++t)
                    geometry_.indices16.push_back(static_cast<uint16_t>(geometry_.indices[t] - lo));
                nb.indexCount = static_cast<uint32_t>(scanEnd - begin);
                geometry_.batches.push_back(nb);
                begin = scanEnd;
            }
        }
    }
    Logger::Inst().Log("game", "FBSP polys parsed=" + std::to_string(parsedPolys) +
                 " objects=" + std::to_string(fullObjects) + "/" + std::to_string(totalObjects) +
                 " verts=" + std::to_string(geometry_.verts.size()) +
                 " tris=" + std::to_string(geometry_.indices.size() / 3) +
                 " batches=" + std::to_string(geometry_.batches.size()) +
                 (bigPolys >= 500 ? " (Model world)" : ""));
}

void Game::SpawnEnemyAt(const Vec3& p, const std::string& kind) {
    Enemy e;
    e.pos = p;
    e.kind = kind;
    e.yaw = std::atan2(0.0f, 1.0f);
    if (kind == "Snakeman") { e.maxHealth = 180; e.radius = 40; }
    else if (kind == "ArmoredDrone") { e.maxHealth = 300; e.radius = 44; }
    else if (kind == "Cactus") { e.maxHealth = 40; e.radius = 28; }
    else { e.maxHealth = 100; e.radius = 34; }
    e.health = e.maxHealth;
    e.wanderDir = {1, 0, 0};
    enemies_.push_back(e);
}

void Game::SpawnInitialEnemies() {
    const char* kinds[] = {"Sectoid", "Snakeman", "ArmoredDrone", "Sectoid", "Cactus"};
    int spawned = 0;
    for (size_t i = 0; i < spawnPoints_.size() && spawned < 12; ++i) {
        float d = (spawnPoints_[i] - playerPos).Length();
        if (d < 600.0f) continue;
        SpawnEnemyAt(spawnPoints_[i], kinds[spawned % 5]);
        ++spawned;
    }
    // Fallback: ring around path nodes.
    if (spawned == 0 && !pathNodes_.empty()) {
        for (int i = 0; i < 6 && i < static_cast<int>(pathNodes_.size()); ++i) {
            SpawnEnemyAt(pathNodes_[static_cast<size_t>(i)], kinds[i % 5]);
            ++spawned;
        }
    }
    Logger::Inst().Log("game", "spawned enemies=" + std::to_string(spawned));
}

bool Game::TraceGround(const Vec3& pos, float& outZ) const {
    // Raycast down against triangles containing (x,y): slab test via
    // barycentric in XY, then interpolate Z. Brute force over parsed
    // geometry is fine (maps are a few thousand tris).
    bool found = false;
    float best = -1e18f;
    const auto& verts = geometry_.verts;
    const auto& idx = geometry_.indices;
    for (size_t t = 0; t + 2 < idx.size(); t += 3) {
        const auto& a = verts[idx[t]];
        const auto& b = verts[idx[t + 1]];
        const auto& c = verts[idx[t + 2]];
        float denom = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
        if (std::abs(denom) < 1e-6f) continue;
        float w0 = ((b.y - c.y) * (pos.x - c.x) + (c.x - b.x) * (pos.y - c.y)) / denom;
        float w1 = ((c.y - a.y) * (pos.x - c.x) + (a.x - c.x) * (pos.y - c.y)) / denom;
        float w2 = 1.0f - w0 - w1;
        if (w0 < -0.01f || w1 < -0.01f || w2 < -0.01f) continue;
        float z = w0 * a.z + w1 * b.z + w2 * c.z;
        if (z <= pos.z + 1.0f && z > best) { best = z; found = true; }
    }
    if (found) outZ = best;
    return found;
}

bool Game::CollideCircle(Vec3& pos, float radius) const {
    // Push out of geometry bounds and away from triangle edges in XY.
    // Simple version: clamp inside BSP bounds with margin.
    bool hit = false;
    if (geometry_.valid) {
        Vec3 mn = geometry_.boundsMin, mx = geometry_.boundsMax;
        float m = radius;
        if (pos.x < mn.x + m) { pos.x = mn.x + m; hit = true; }
        if (pos.x > mx.x - m) { pos.x = mx.x - m; hit = true; }
        if (pos.y < mn.y + m) { pos.y = mn.y + m; hit = true; }
        if (pos.y > mx.y - m) { pos.y = mx.y - m; hit = true; }
    }
    return hit;
}

void Game::RespawnPlayer() {
    health = maxHealth;
    shield = 0;
    playerVel = {0, 0, 0};
    if (!pathNodes_.empty()) playerPos = pathNodes_[0] + Vec3{0, 0, 64};
    invulnTimer = 2.0f;
}

void Game::NextMap() {
    if (mapFiles_.empty()) return;
    mapIndex_ = (mapIndex_ + 1) % static_cast<int>(mapFiles_.size());
    pickups_.clear(); powerups_.clear(); enemies_.clear(); projectiles_.clear();
    textureCache_.clear();
    batchTextures_.clear();
    LoadMap(mapFiles_[static_cast<size_t>(mapIndex_)]);
}

void Game::PrevMap() {
    if (mapFiles_.empty()) return;
    mapIndex_ = (mapIndex_ - 1 + static_cast<int>(mapFiles_.size())) % static_cast<int>(mapFiles_.size());
    pickups_.clear(); powerups_.clear(); enemies_.clear(); projectiles_.clear();
    textureCache_.clear();
    batchTextures_.clear();
    LoadMap(mapFiles_[static_cast<size_t>(mapIndex_)]);
}

void Game::FireWeapon() {
    const WeaponDef& w = kWeapons[weaponIndex % kWeaponCount];
    Vec3 fwd{std::cos(playerYaw) * std::cos(playerPitch),
             std::sin(playerYaw) * std::cos(playerPitch),
             std::sin(playerPitch)};
    Projectile pr;
    pr.pos = playerPos + Vec3{0, 0, 56} + fwd * 48.0f;
    pr.vel = fwd * w.speed;
    pr.life = 2.5f;
    pr.damage = w.damage * (doubleDamageTimer > 0 ? 2.0f : 1.0f);
    pr.fromPlayer = true;
    projectiles_.push_back(pr);
    // Muzzle feedback shake tiny.
    playerPitch += 0.002f;
}

void Game::UpdateEnemies(float dt) {
    for (auto& e : enemies_) {
        if (!e.alive) continue;
        e.attackCooldown -= dt;
        e.wanderTimer -= dt;
        Vec3 toPlayer = playerPos - e.pos;
        float dist = toPlayer.Length();
        Vec3 dir = dist > 1e-4f ? toPlayer * (1.0f / dist) : Vec3{1, 0, 0};
        e.yaw = std::atan2(dir.y, dir.x);
        float speed = 0;
        if (dist > 900.0f) {
            // Wander toward nearest path node.
            if (e.wanderTimer <= 0) {
                e.wanderTimer = 2.0f + std::rand() % 200 / 100.0f;
                if (!pathNodes_.empty())
                    e.wanderDir = (pathNodes_[std::rand() % pathNodes_.size()] - e.pos).Normalized();
            }
            e.pos += e.wanderDir * (140.0f * dt);
            speed = 140;
        } else if (dist > 220.0f) {
            e.pos += dir * (210.0f * dt);
            speed = 210;
        } else {
            // In attack range: strafe slightly and shoot.
            float strafe = std::sin(elapsed_ * 1.7f + e.pos.x * 0.01f) > 0 ? 1.0f : -1.0f;
            Vec3 side{-dir.y, dir.x, 0};
            e.pos += side * strafe * 60.0f * dt;
            if (e.attackCooldown <= 0) {
                e.attackCooldown = 0.9f + (std::rand() % 100) / 200.0f;
                if (dist < 700.0f) {
                    Projectile pr;
                    pr.pos = e.pos + Vec3{0, 0, 48};
                    Vec3 aim = (playerPos + Vec3{0, 0, 40} - pr.pos).Normalized();
                    // Inaccuracy grows with distance.
                    float inacc = 0.04f + dist * 0.00008f;
                    aim.x += (std::rand() / (float)RAND_MAX - 0.5f) * inacc;
                    aim.y += (std::rand() / (float)RAND_MAX - 0.5f) * inacc;
                    aim.z += (std::rand() / (float)RAND_MAX - 0.5f) * inacc * 0.5f;
                    pr.vel = aim.Normalized() * 900.0f;
                    pr.life = 3.0f;
                    pr.damage = 8.0f;
                    pr.fromPlayer = false;
                    projectiles_.push_back(pr);
                }
            }
        }
        (void)speed;
        // Ground stick.
        float gz = 0;
        if (TraceGround(e.pos + Vec3{0, 0, 200}, gz)) e.pos.z = gz;
        CollideCircle(e.pos, e.radius);
        if (e.health <= 0) {
            e.alive = false;
            score += e.kind == "ArmoredDrone" ? 500 : (e.kind == "Snakeman" ? 250 : 100);
            dataPoints += 10;
            kills += 1;
            killStreak += 1;
            int dropRoll = std::rand() % 100;
            if (dropRoll < 35) {
                Pickup p; p.pos = e.pos + Vec3{0, 0, 24}; p.type = (std::rand() % 4); p.amount = 20; p.alive = true;
                pickups_.push_back(p);
            }
        }
    }
    // Wave respawn pressure.
    spawnTimer_ -= dt;
    if (spawnTimer_ <= 0) {
        spawnTimer_ = 8.0f;
        int alive = 0;
        for (auto& e : enemies_) if (e.alive) ++alive;
        if (alive < 10 && !spawnPoints_.empty()) {
            Vec3 sp = spawnPoints_[std::rand() % spawnPoints_.size()];
            static const char* kinds[] = {"Sectoid", "Snakeman", "ArmoredDrone"};
            SpawnEnemyAt(sp, kinds[std::rand() % 3]);
        }
    }
}

void Game::UpdateProjectiles(float dt) {
    std::vector<Projectile> kept;
    kept.reserve(projectiles_.size());
    for (auto& pr : projectiles_) {
        pr.pos += pr.vel * dt;
        pr.life -= dt;
        if (pr.life <= 0) continue;
        bool dead = false;
        // Ground hit.
        float gz = 0;
        if (TraceGround(pr.pos + Vec3{0, 0, 40}, gz) && pr.pos.z < gz + 2.0f) dead = true;
        if (pr.fromPlayer) {
            for (auto& e : enemies_) {
                if (!e.alive) continue;
                Vec3 c = e.pos + Vec3{0, 0, e.height * 0.5f};
                if ((pr.pos - c).Length() < e.radius + 14.0f) {
                    e.health -= pr.damage;
                    dead = true;
                    break;
                }
            }
        } else {
            Vec3 c = playerPos + Vec3{0, 0, 48};
            if ((pr.pos - c).Length() < 40.0f) {
                if (invulnTimer <= 0) {
                    if (shield > 0) {
                        shield -= pr.damage;
                        if (shield < 0) { health += shield; shield = 0; }
                    } else {
                        health -= pr.damage;
                    }
                }
                dead = true;
            }
        }
        if (!dead) kept.push_back(pr);
    }
    projectiles_.swap(kept);
    if (health <= 0) {
        RespawnPlayer();
    }
}

void Game::UpdatePickups(float dt) {
    for (auto& p : pickups_) {
        if (!p.alive) continue;
        p.bobPhase += dt * 3.0f;
        float d = (p.pos - (playerPos + Vec3{0, 0, 32})).Length();
        if (d < 64.0f) {
            p.alive = false;
            switch (p.type) {
                case 0: health = std::min(maxHealth, health + p.amount); break;
                case 1: shield = std::min(maxShield, shield + p.amount); break;
                case 2: dataPoints += static_cast<int32_t>(p.amount); score += 50; break;
                case 3: break; // ammo: weapons are energy-based here
            }
        }
    }
    for (auto& pu : powerups_) {
        if (!pu.alive) continue;
        float d = (pu.pos - (playerPos + Vec3{0, 0, 32})).Length();
        if (d < 72.0f) {
            pu.alive = false;
            if (pu.type == 0) invulnTimer = 8.0f;
            else if (pu.type == 1) rapidFireTimer = 12.0f;
            else if (pu.type == 2) doubleDamageTimer = 12.0f;
            score += 200;
        }
    }
}

void Game::Update(float dt, const InputState& input) {
    lastInput_ = input;
    // Pause gate: the touch Pause button freezes the world but the frame
    // still renders (the render thread keeps presenting), so the player
    // sees the frozen scene with the PAUSED panel. Only the toggle
    // itself is processed while paused.
    if (input.pauseToggle) paused = !paused;
    if (input.autoFireToggle) autoFireOn = !autoFireOn;
    if (paused) { sprinting = false; hintShown = false; return; }

    // Fast-forward: brief 3x burst, decays back to normal speed.
    if (input.fastForward) gameSpeed_ = 3.0f;
    gameSpeed_ += (1.0f - gameSpeed_) * std::min(1.0f, 1.5f * dt);
    float sdt = dt * gameSpeed_;

    elapsed_ += sdt;
    // Timers
    if (invulnTimer > 0) invulnTimer -= sdt;
    if (rapidFireTimer > 0) rapidFireTimer -= sdt;
    if (doubleDamageTimer > 0) doubleDamageTimer -= sdt;
    if (fireCooldown > 0) fireCooldown -= sdt;
    if (hintTimer_ > 0) hintTimer_ -= sdt;
    hintShown = hintTimer_ > 0;

    // Weapon switching (edge handled by caller toggling flags; here we
    // treat weaponNext/weaponPrev pulses as one-step switches).
    if (input.weaponNext) {
        weaponIndex = (weaponIndex + 1) % kWeaponCount;
    }
    if (input.weaponPrev) {
        weaponIndex = (weaponIndex - 1 + kWeaponCount) % kWeaponCount;
    }
    if (input.weaponSelect >= 0 && input.weaponSelect < kWeaponCount) {
        weaponIndex = input.weaponSelect;
    }

    // Aim: touch drag delta (radians) rotates yaw/pitch directly.
    // Squared response gives fine control for small drags and fast
    // turns for big flicks.
    auto aimCurve = [](float v) {
        float a = std::abs(v);
        return (v < 0 ? -1.0f : 1.0f) * (v * (0.35f + 0.65f * a));
    };
    playerYaw += aimCurve(input.aimX) * 2.6f * (dt > 0 ? 1.0f : 0.0f);
    playerPitch -= aimCurve(input.aimY) * 2.6f * (dt > 0 ? 1.0f : 0.0f);
    const float maxPitch = 1.35f;
    playerPitch = std::clamp(playerPitch, -maxPitch, maxPitch);

    // Movement relative to camera yaw (full 360 degree analog stick).
    Vec3 fwd{std::cos(playerYaw), std::sin(playerYaw), 0};
    Vec3 right{-std::sin(playerYaw), std::cos(playerYaw), 0};
    Vec3 wish = fwd * input.moveY + right * input.moveX;
    float wishLen = wish.Length();
    if (wishLen > 1.0f) wish = wish * (1.0f / wishLen);
    // Sprint when the stick is pushed to its outer edge.
    sprinting = input.sprint && wishLen > 0.05f;
    Vec3 wishDir = wishLen > 1e-4f ? wish * (1.0f / wishLen) : Vec3{0, 0, 0};
    const float walkSpeed = 420.0f;
    const float moveSpeed = sprinting ? walkSpeed * 1.85f : walkSpeed;
    Vec3 horizVel = wish * moveSpeed;
    // Smooth acceleration.
    const float accel = 10.0f;
    float blend = std::min(1.0f, accel * sdt);
    playerVel.x += (horizVel.x - playerVel.x) * blend;
    playerVel.y += (horizVel.y - playerVel.y) * blend;

    // Dodge / somersault: a quick roll in the current wish direction
    // (stick direction, else facing). 0.35 s burst, ignores normal accel.
    if (input.dodge && dodgeTimer_ <= 0) {
        dodgeTimer_ = 0.35f;
        Vec3 dir = wishLen > 0.05f ? wishDir : fwd;
        playerVel.x = dir.x * 1150.0f;
        playerVel.y = dir.y * 1150.0f;
        if (grounded) {
            playerVel.z = 380.0f;
            grounded = false;
        }
    }
    if (dodgeTimer_ > 0) {
        dodgeTimer_ -= sdt;
        dodgeActive = dodgeTimer_ > 0;
    } else {
        dodgeActive = false;
    }

    // Gravity + jump / jumpjets. Holding Jump in the air thrusts upward
    // (the jetpack from Enforcer), capped so it cannot climb foreverfast.
    const float gravity = -1400.0f;
    playerVel.z += gravity * sdt;
    if (input.jump) {
        if (grounded) {
            playerVel.z = 620.0f;
            grounded = false;
        } else if (playerVel.z < 300.0f) {
            playerVel.z += 2400.0f * sdt;
            if (playerVel.z > 300.0f) playerVel.z = 300.0f;
        }
    }
    const float prevZ = playerPos.z;
    playerPos += playerVel * sdt;
    CollideCircle(playerPos, 28.0f);
    // Trace from the pre-move height so a fast fall cannot pass through a
    // floor between two frames (the trace only accepts surfaces at or below
    // the probe height). A small lift allows low step-ups.
    float gz = 0;
    Vec3 probe{playerPos.x, playerPos.y, prevZ + 20.0f};
    if (TraceGround(probe, gz)) {
        if (playerPos.z <= gz && playerVel.z <= 0) {
            playerPos.z = gz;
            playerVel.z = 0;
            grounded = true;
        } else if (playerPos.z > gz + 2.0f) {
            grounded = false;
        }
    } else {
        grounded = false;
    }
    // Safety net: never fall out of the world if the floor mesh is missing
    // under the player.
    if (geometry_.valid && playerPos.z < geometry_.boundsMin.z - 128.0f) {
        RespawnPlayer();
        playerPos.z = std::max(playerPos.z, geometry_.boundsMin.z + 64.0f);
    }

    // Hint arrow: point at the nearest living enemy for ~2.5 s.
    if (input.hint) hintTimer_ = 2.5f;

    // Fire. Main trigger uses the weapon rate. Alt-Fire is a slower,
    // stronger shot (double damage, longer cooldown). Auto-Fire (the
    // option) keeps firing while an enemy sits near the crosshair.
    bool wantFire = input.fire;
    bool wantAlt = input.altFire || input.special;
    if (input.autoFire && fireCooldown <= 0) {
        Vec3 aimDir2{std::cos(playerYaw) * std::cos(playerPitch),
                     std::sin(playerYaw) * std::cos(playerPitch),
                     std::sin(playerPitch)};
        for (auto& e : enemies_) {
            if (!e.alive) continue;
            Vec3 to = (e.pos + Vec3{0, 0, 48}) - (playerPos + Vec3{0, 0, 56});
            float d = to.Length();
            if (d < 1.0f || d > 4000.0f) continue;
            float dot = Dot(to * (1.0f / d), aimDir2);
            if (dot > 0.985f) { wantFire = true; break; }
        }
    }
    if ((wantFire || wantAlt) && fireCooldown <= 0) {
        if (wantAlt && !wantFire) {
            float rate = kWeapons[weaponIndex % kWeaponCount].rate;
            if (rapidFireTimer > 0) rate *= 0.45f;
            FireWeapon();
            // Alt shot hurts twice and cools down slower.
            if (!projectiles_.empty()) projectiles_.back().damage *= 2.0f;
            fireCooldown = rate * 2.2f;
        } else {
            float rate = kWeapons[weaponIndex % kWeaponCount].rate;
            if (rapidFireTimer > 0) rate *= 0.45f;
            FireWeapon();
            fireCooldown = rate;
        }
    }

    UpdateEnemies(sdt);
    UpdateProjectiles(sdt);
    UpdatePickups(sdt);

    // Third-person camera: behind player along -aim, elevated.
    Vec3 aimDir{std::cos(playerYaw) * std::cos(playerPitch),
                std::sin(playerYaw) * std::cos(playerPitch),
                std::sin(playerPitch)};
    Vec3 desiredCamPos = playerPos + Vec3{0, 0, 90} - aimDir * 320.0f + Vec3{0, 0, 40};
    // Keep camera above ground.
    float cgz = 0;
    if (TraceGround(desiredCamPos + Vec3{0, 0, 10}, cgz) && desiredCamPos.z < cgz + 24.0f)
        desiredCamPos.z = cgz + 24.0f;
    if (!cameraInit_) {
        camera_.pos = desiredCamPos;
        cameraInit_ = true;
    } else {
        float k = std::min(1.0f, 14.0f * sdt);
        camera_.pos += (desiredCamPos - camera_.pos) * k;
    }
    camera_.yaw = playerYaw;
    camera_.pitch = playerPitch;
}

// --------------------------------------------------------------- Rendering
void Game::Render(Renderer& renderer) {
    auto* rn = static_cast<RendererNative*>(renderer.native);
    if (!rn) return;
    int W = rn->width, H = rn->height;
    if (W <= 0 || H <= 0) return;
    if (!rn->worldProgram) {
        // Show a readable error screen instead of a black frame.
        renderer.DrawStatusScreen("X-COM ENFORCER", "World shader failed to link", -1.0f);
        return;
    }
    glViewport(0, 0, W, H);
    glDisable(GL_DEPTH_TEST);
    glClearColor(0.04f, 0.05f, 0.09f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    float aspect = static_cast<float>(W) / static_cast<float>(H);
    Mat4 proj = Mat4::Perspective(camera_.fovY, aspect, 5.0f, 20000.0f);
    Mat4 view = camera_.ViewMatrix();
    Mat4 model = Mat4::Identity();
    Mat4 mvp = proj * view * model;

    // ---- World geometry: one textured draw per texture batch.
    if (geometry_.valid && !geometry_.verts.empty()) {
        if (glEpoch_ != rn->textureEpoch) {
            rn->textures.clear();
            glEpoch_ = rn->textureEpoch;
        }
        glUseProgram(rn->worldProgram);
        GLint locMVP = glGetUniformLocation(rn->worldProgram, "uMVP");
        GLint locModel = glGetUniformLocation(rn->worldProgram, "uModel");
        GLint locTex = glGetUniformLocation(rn->worldProgram, "uTex");
        GLint locTint = glGetUniformLocation(rn->worldProgram, "uTint");
        GLint locLight = glGetUniformLocation(rn->worldProgram, "uLightDir");
        GLint locUVScale = glGetUniformLocation(rn->worldProgram, "uUVScale");
        GLint locUseTex = glGetUniformLocation(rn->worldProgram, "uUseTex");
        GLint locMasked = glGetUniformLocation(rn->worldProgram, "uMasked");
        glUniformMatrix4fv(locMVP, 1, GL_FALSE, mvp.m);
        glUniformMatrix4fv(locModel, 1, GL_FALSE, model.m);
        glUniform4f(locTint, 0.92f, 0.94f, 1.0f, 1.0f);
        float lx = 0.4f, ly = 0.3f, lz = 0.85f;
        float ll = std::sqrt(lx * lx + ly * ly + lz * lz);
        glUniform3f(locLight, lx / ll, ly / ll, lz / ll);
        glUniform1f(locUseTex, 1.0f);
        glUniform1f(locMasked, 0.0f);
        glUniform1i(locTex, 0);
        glActiveTexture(GL_TEXTURE0);
        // Polys are stored wound counter-clockwise around their outward
        // normal, so back-face culling drops terrain/back sides seen from
        // below (e.g. the outdoor rock shell above corridors).
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        glFrontFace(GL_CCW);

        glBindBuffer(GL_ARRAY_BUFFER, rn->vbo);
        // Upload interleaved world verts (8 floats each). UVs stay in raw
        // texel coordinates; each batch scales by 1/texture size.
        {
            std::vector<WorldVert> tmp;
            tmp.reserve(geometry_.verts.size());
            for (auto& v : geometry_.verts)
                tmp.push_back({v.x, v.y, v.z, v.u, v.v, v.nx, v.ny, v.nz});
            glBufferData(GL_ARRAY_BUFFER, tmp.size() * sizeof(WorldVert), tmp.data(), GL_STREAM_DRAW);
        }
        GLint aPos = glGetAttribLocation(rn->worldProgram, "aPos");
        GLint aUV = glGetAttribLocation(rn->worldProgram, "aUV");
        GLint aNormal = glGetAttribLocation(rn->worldProgram, "aNormal");
        glEnableVertexAttribArray(static_cast<GLuint>(aPos));
        glEnableVertexAttribArray(static_cast<GLuint>(aUV));
        glEnableVertexAttribArray(static_cast<GLuint>(aNormal));
        glVertexAttribPointer(static_cast<GLuint>(aPos), 3, GL_FLOAT, GL_FALSE, sizeof(WorldVert), reinterpret_cast<void*>(0));
        glVertexAttribPointer(static_cast<GLuint>(aUV), 2, GL_FLOAT, GL_FALSE, sizeof(WorldVert), reinterpret_cast<void*>(offsetof(WorldVert, u)));
        glVertexAttribPointer(static_cast<GLuint>(aNormal), 3, GL_FLOAT, GL_FALSE, sizeof(WorldVert), reinterpret_cast<void*>(offsetof(WorldVert, nx)));
        for (size_t bi = 0; bi < geometry_.batches.size(); ++bi) {
            const MapGeometry::Batch& b = geometry_.batches[bi];
            if (bi >= batchTextures_.size() || !batchTextures_[bi].valid) continue;
            const TextureImage& img = batchTextures_[bi];
            auto tit = rn->textures.find(b.texObjIdx);
            if (tit == rn->textures.end()) {
                GLuint id = 0;
                glGenTextures(1, &id);
                glBindTexture(GL_TEXTURE_2D, id);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, img.width, img.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, img.rgba.data());
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
                tit = rn->textures.emplace(b.texObjIdx, id).first;
            }
            glBindTexture(GL_TEXTURE_2D, tit->second);
            // PolyFlags rendering states.
            {
                uint32_t pf = b.polyFlags;
                bool masked = (pf & 0x00000002u) != 0;
                bool trans = (pf & 0x00000004u) != 0;
                bool mod = (pf & 0x00000040u) != 0;
                if (trans) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE); }
                else if (mod) { glEnable(GL_BLEND); glBlendFunc(GL_DST_COLOR, GL_SRC_COLOR); }
                else if (masked) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); }
                else { glDisable(GL_BLEND); }
                glUniform1f(locMasked, masked ? 1.0f : 0.0f);
            }
            glUniform2f(locUVScale, 1.0f / static_cast<float>(img.width), 1.0f / static_cast<float>(img.height));
            if (!geometry_.indices16.empty()) {
                const void* vb = reinterpret_cast<const void*>(
                    static_cast<uintptr_t>(b.vertBase) * sizeof(WorldVert));
                glVertexAttribPointer(static_cast<GLuint>(aPos), 3, GL_FLOAT, GL_FALSE, sizeof(WorldVert), vb);
                glVertexAttribPointer(static_cast<GLuint>(aUV), 2, GL_FLOAT, GL_FALSE, sizeof(WorldVert),
                                      reinterpret_cast<const void*>(offsetof(WorldVert, u) +
                                        static_cast<uintptr_t>(b.vertBase) * sizeof(WorldVert)));
                glVertexAttribPointer(static_cast<GLuint>(aNormal), 3, GL_FLOAT, GL_FALSE, sizeof(WorldVert),
                                      reinterpret_cast<const void*>(offsetof(WorldVert, nx) +
                                        static_cast<uintptr_t>(b.vertBase) * sizeof(WorldVert)));
                glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(b.indexCount), GL_UNSIGNED_SHORT,
                               geometry_.indices16.data() + b.indexOffset);
            }
        }
        {
            GLenum err = glGetError();
            static bool loggedErr = false;
            if (err != GL_NO_ERROR && !loggedErr) {
                loggedErr = true;
                Logger::Inst().Log("gl", "error after world pass: 0x" + std::to_string(err));
            }
        }
        glDisable(GL_CULL_FACE);
        glDisableVertexAttribArray(static_cast<GLuint>(aPos));
        glDisableVertexAttribArray(static_cast<GLuint>(aUV));
        glDisableVertexAttribArray(static_cast<GLuint>(aNormal));
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }

    // ---- Entities as colored boxes (player cyan, enemies red shades,
    // projectiles yellow tracer quads, pickups green/blue discs).
    auto drawBox = [&](const Vec3& center, float sx, float sy, float sz,
                       float r, float g, float b) {
        // Simple billboarded-ish box approximated with 2 triangles facing camera.
        Vec3 right = camera_.Right(), up = camera_.Up();
        Vec3 corners[4] = {
            center - right * sx * 0.5f - up * sz * 0.5f,
            center + right * sx * 0.5f - up * sz * 0.5f,
            center + right * sx * 0.5f + up * sz * 0.5f,
            center - right * sx * 0.5f + up * sz * 0.5f,
        };
        (void)sy;
        WorldVert verts[4];
        for (int i = 0; i < 4; ++i) {
            verts[i] = {corners[i].x, corners[i].y, corners[i].z, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
        }
        glUseProgram(rn->worldProgram);
        GLint locMVP = glGetUniformLocation(rn->worldProgram, "uMVP");
        GLint locModel = glGetUniformLocation(rn->worldProgram, "uModel");
        GLint locTint = glGetUniformLocation(rn->worldProgram, "uTint");
        GLint locLight = glGetUniformLocation(rn->worldProgram, "uLightDir");
        GLint locUVScale = glGetUniformLocation(rn->worldProgram, "uUVScale");
        GLint locUseTex = glGetUniformLocation(rn->worldProgram, "uUseTex");
        glUniformMatrix4fv(locMVP, 1, GL_FALSE, mvp.m);
        glUniformMatrix4fv(locModel, 1, GL_FALSE, model.m);
        glUniform4f(locTint, r, g, b, 1.0f);
        glUniform3f(locLight, 0.0f, 0.0f, 1.0f);
        glUniform2f(locUVScale, 1.0f, 1.0f);
        glUniform1f(locUseTex, 0.0f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, rn->texture); // 1x1 white fallback
        glBindBuffer(GL_ARRAY_BUFFER, rn->quadVbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STREAM_DRAW);
        GLint aPos = glGetAttribLocation(rn->worldProgram, "aPos");
        GLint aUV = glGetAttribLocation(rn->worldProgram, "aUV");
        GLint aNormal = glGetAttribLocation(rn->worldProgram, "aNormal");
        glEnableVertexAttribArray(static_cast<GLuint>(aPos));
        glEnableVertexAttribArray(static_cast<GLuint>(aUV));
        glEnableVertexAttribArray(static_cast<GLuint>(aNormal));
        glVertexAttribPointer(static_cast<GLuint>(aPos), 3, GL_FLOAT, GL_FALSE, sizeof(WorldVert), reinterpret_cast<void*>(0));
        glVertexAttribPointer(static_cast<GLuint>(aUV), 2, GL_FLOAT, GL_FALSE, sizeof(WorldVert), reinterpret_cast<void*>(offsetof(WorldVert, u)));
        glVertexAttribPointer(static_cast<GLuint>(aNormal), 3, GL_FLOAT, GL_FALSE, sizeof(WorldVert), reinterpret_cast<void*>(offsetof(WorldVert, nx)));
        glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
        glDisableVertexAttribArray(static_cast<GLuint>(aPos));
        glDisableVertexAttribArray(static_cast<GLuint>(aUV));
        glDisableVertexAttribArray(static_cast<GLuint>(aNormal));
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    };

    // ---- Real 3D meshes (no placeholder boxes). Load on demand.
    auto meshNameForEnemy = [](const std::string& kind) -> std::string {
        if (kind == "Snakeman") return "SnakeMan1";
        if (kind == "ArmoredDrone") return "ArmoredDrone1";
        if (kind == "Sectoid") return "Sectoid1";
        if (kind == "Reaper") return "Reaper1";
        if (kind == "Muton") return "Muton1";
        if (kind == "Chrysalid") return "Chrysalid1";
        if (kind == "Cyberdisc") return "Cyberdisc1";
        if (kind == "Basilisk") return "Basilisk1";
        if (kind == "Sectopod") return "Sectopod1";
        return "Sectoid1";
    };
    auto drawMesh = [&](MeshData* md, const Vec3& pos, float yaw, float scale) {
        if (!md || !md->valid) return;
        glUseProgram(rn->worldProgram);
        GLint locMVPm = glGetUniformLocation(rn->worldProgram, "uMVP");
        GLint locModelm = glGetUniformLocation(rn->worldProgram, "uModel");
        GLint locTexm = glGetUniformLocation(rn->worldProgram, "uTex");
        GLint locTintm = glGetUniformLocation(rn->worldProgram, "uTint");
        GLint locLightm = glGetUniformLocation(rn->worldProgram, "uLightDir");
        GLint locUVm = glGetUniformLocation(rn->worldProgram, "uUVScale");
        GLint locUsem = glGetUniformLocation(rn->worldProgram, "uUseTex");
        GLint locMaskedm = glGetUniformLocation(rn->worldProgram, "uMasked");
        glUniformMatrix4fv(locMVPm, 1, GL_FALSE, mvp.m);
        Mat4 ident = Mat4::Identity();
        glUniformMatrix4fv(locModelm, 1, GL_FALSE, ident.m);
        glUniform4f(locTintm, 1.0f, 1.0f, 1.0f, 1.0f);
        float lx = 0.4f, ly = 0.3f, lz = 0.85f;
        float ll = std::sqrt(lx*lx+ly*ly+lz*lz);
        glUniform3f(locLightm, lx/ll, ly/ll, lz/ll);
        glUniform1f(locUsem, 1.0f);
        glUniform1i(locTexm, 0);
        glActiveTexture(GL_TEXTURE0);
        glDisable(GL_CULL_FACE);
        // group faces by material
        std::map<int, std::vector<int>> byMat;
        for (size_t fi = 0; fi < md->faces.size(); ++fi) byMat[md->faces[fi].materialIndex].push_back((int)fi);
        for (auto& kv : byMat) {
            int mi = kv.first;
            if (mi < 0 || mi >= (int)md->materials.size()) mi = 0;
            // build expanded verts
            std::vector<WorldVert> tv;
            for (int fi : kv.second) {
                auto& f = md->faces[fi];
                for (int k = 0; k < 3; ++k) {
                    int wi = f.w[k];
                    if (wi < 0 || wi >= (int)md->wedges.size()) wi = 0;
                    auto& w = md->wedges[wi];
                    int vi = w.iVertex;
                    if (vi < 0 || vi >= md->vertexCount) vi = 0;
                    uint32_t pw = md->packedVerts[vi];
                    int x = pw & 0x7ff; if (x & 0x400) x -= 0x800;
                    int y = (pw >> 11) & 0x7ff; if (y & 0x400) y -= 0x800;
                    int z = (pw >> 22) & 0x3ff; if (z & 0x200) z -= 0x400;
                    float vx = (x - md->meshOrigin.x) * md->meshScale.x * scale;
                    float vy = (y - md->meshOrigin.y) * md->meshScale.y * scale;
                    float vz = (z - md->meshOrigin.z) * md->meshScale.z * scale;
                    // apply mesh RotOrigin (pitch/yaw/roll)
                    float pitch = md->rotOrigin[0] * 6.2831853f / 65536.0f;
                    float myaw = md->rotOrigin[1] * 6.2831853f / 65536.0f;
                    float cy0 = std::cos(myaw), sy0 = std::sin(myaw);
                    float x0 = vx*cy0 - vy*sy0;
                    float y0 = vx*sy0 + vy*cy0;
                    float z0 = vz;
                    float cp = std::cos(pitch), sp = std::sin(pitch);
                    float y1 = y0*cp - z0*sp;
                    float z1 = y0*sp + z0*cp;
                    vx = x0; vy = y1; vz = z1;
                    // entity yaw
                    float c = std::cos(yaw), s = std::sin(yaw);
                    float rx = vx*c - vy*s;
                    float ry = vx*s + vy*c;
                    Vec3 wp = pos + Vec3{rx, ry, vz};
                    WorldVert wv{wp.x, wp.y, wp.z, w.u, w.v, 0.0f, 0.0f, 1.0f};
                    tv.push_back(wv);
                }
            }
            if (tv.empty()) continue;
            // texture
            int texObj = 0;
            if (mi >= 0 && mi < (int)md->materials.size()) {
                int ti = md->materials[mi].textureIndex;
                if (ti >= 0 && ti < (int)md->textureObjs.size()) texObj = md->textureObjs[ti];
            }
            TextureImage img;
            if (texObj > 0) img = LoadMeshTexture(md->packagePath, texObj);
            if (!img.valid) {
                // fallback 1x1 white
                img.width = 1; img.height = 1; img.rgba = {255,255,255,255}; img.valid = true;
            }
            GLuint id = 0;
            auto tit = rn->textures.find(texObj != 0 ? texObj : -1);
            // use a unique key per (package,obj) by reusing texObj (may collide across packages but ok for now)
            if (tit == rn->textures.end()) {
                glGenTextures(1, &id);
                glBindTexture(GL_TEXTURE_2D, id);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, img.width, img.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, img.rgba.data());
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
                tit = rn->textures.emplace(texObj, id).first;
            }
            glBindTexture(GL_TEXTURE_2D, tit->second);
            uint32_t pf = (mi >= 0 && mi < (int)md->materials.size()) ? md->materials[mi].polyFlags : 0;
            bool masked = (pf & 0x00000002u) != 0;
            bool trans = (pf & 0x00000004u) != 0;
            bool mod = (pf & 0x00000040u) != 0;
            if (trans) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE); }
            else if (mod) { glEnable(GL_BLEND); glBlendFunc(GL_DST_COLOR, GL_SRC_COLOR); }
            else if (masked) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); }
            else { glDisable(GL_BLEND); }
            glUniform1f(locMaskedm, masked ? 1.0f : 0.0f);
            glUniform2f(locUVm, 1.0f / (float)img.width, 1.0f / (float)img.height);
            glBindBuffer(GL_ARRAY_BUFFER, rn->vbo);
            glBufferData(GL_ARRAY_BUFFER, tv.size() * sizeof(WorldVert), tv.data(), GL_STREAM_DRAW);
            GLint aPos = glGetAttribLocation(rn->worldProgram, "aPos");
            GLint aUV = glGetAttribLocation(rn->worldProgram, "aUV");
            GLint aNormal = glGetAttribLocation(rn->worldProgram, "aNormal");
            glEnableVertexAttribArray((GLuint)aPos);
            glEnableVertexAttribArray((GLuint)aUV);
            glEnableVertexAttribArray((GLuint)aNormal);
            glVertexAttribPointer((GLuint)aPos, 3, GL_FLOAT, GL_FALSE, sizeof(WorldVert), (void*)0);
            glVertexAttribPointer((GLuint)aUV, 2, GL_FLOAT, GL_FALSE, sizeof(WorldVert), (void*)offsetof(WorldVert, u));
            glVertexAttribPointer((GLuint)aNormal, 3, GL_FLOAT, GL_FALSE, sizeof(WorldVert), (void*)offsetof(WorldVert, nx));
            glDrawArrays(GL_TRIANGLES, 0, (GLsizei)tv.size());
            glDisableVertexAttribArray((GLuint)aPos);
            glDisableVertexAttribArray((GLuint)aUV);
            glDisableVertexAttribArray((GLuint)aNormal);
        }
    };
    // Player mesh
    MeshData* playerMesh = GetMesh("/tmp/xcom_files/X-COM Enforcer/System/Enforcer.u", "EnforcerTrooper");
    // fallback search by key name if path differs
    if (!playerMesh) playerMesh = GetMesh("Enforcer.u", "EnforcerTrooper");
    drawMesh(playerMesh, playerPos, playerYaw, 1.0f);
    // Enemies
    for (auto& e : enemies_) {
        if (!e.alive) continue;
        std::string meshName = meshNameForEnemy(e.kind);
        // try XPawn.u first
        MeshData* em = GetMesh("/tmp/xcom_files/X-COM Enforcer/System/XPawn.u", meshName);
        if (!em) em = GetMesh("XPawn.u", meshName);
        drawMesh(em, e.pos, e.yaw, 1.0f);
    }

    // ---- HUD pass (2D): health/shield bars, score, weapon, crosshair,
    // touch sticks echoed from InputState is drawn in main loop; here we
    // draw bars + center crosshair + top-left info panel.
    glDisable(GL_DEPTH_TEST);
    glUseProgram(rn->hudProgram);
    GLint hRes = glGetUniformLocation(rn->hudProgram, "uRes");
    glUniform2f(hRes, static_cast<float>(W), static_cast<float>(H));
    GLint aPos = glGetAttribLocation(rn->hudProgram, "aPos");
    GLint aColor = glGetAttribLocation(rn->hudProgram, "aColor");
    // Attribute pointers capture the currently bound array buffer, so bind
    // the HUD VBO before setting them (otherwise they look like client-side
    // pointers at small offsets and crash the driver on draw).
    glBindBuffer(GL_ARRAY_BUFFER, rn->hudVbo);
    glEnableVertexAttribArray(static_cast<GLuint>(aPos));
    glEnableVertexAttribArray(static_cast<GLuint>(aColor));
    glVertexAttribPointer(static_cast<GLuint>(aPos), 2, GL_FLOAT, GL_FALSE, sizeof(HudVert), reinterpret_cast<void*>(0));
    glVertexAttribPointer(static_cast<GLuint>(aColor), 4, GL_FLOAT, GL_FALSE, sizeof(HudVert), reinterpret_cast<void*>(offsetof(HudVert, r)));

    float margin = 24.0f;
    float barW = std::min<float>(320.0f, W * 0.3f);
    float barH = 18.0f;
    DrawQuad(rn->hudVbo, margin, margin, margin + barW, margin + barH, 0.15f, 0.15f, 0.15f, 0.8f);
    float hpFrac = std::clamp(health / maxHealth, 0.0f, 1.0f);
    DrawQuad(rn->hudVbo, margin + 2, margin + 2, margin + 2 + (barW - 4) * hpFrac, margin + barH - 2,
             hpFrac > 0.3f ? 0.15f : 0.9f, hpFrac > 0.3f ? 0.85f : 0.15f, 0.2f, 0.95f);
    DrawQuad(rn->hudVbo, margin, margin + barH + 8, margin + barW, margin + barH * 2 + 8, 0.15f, 0.15f, 0.15f, 0.8f);
    float shFrac = std::clamp(shield / maxShield, 0.0f, 1.0f);
    DrawQuad(rn->hudVbo, margin + 2, margin + barH + 10, margin + 2 + (barW - 4) * shFrac, margin + barH * 2 + 6,
             0.2f, 0.5f, 1.0f, 0.95f);
    // Weapon pips bottom-center.
    float cx = W * 0.5f;
    float weapY = H - 44.0f;
    float pipW = 34.0f, pipGap = 8.0f;
    float x0 = cx - (pipW * kWeaponCount + pipGap * (kWeaponCount - 1)) * 0.5f;
    for (int i = 0; i < kWeaponCount; ++i) {
        float x = x0 + i * (pipW + pipGap);
        bool sel = i == (weaponIndex % kWeaponCount);
        DrawQuad(rn->hudVbo, x, weapY, x + pipW, weapY + 22.0f,
                 sel ? 1.0f : 0.25f, sel ? 0.7f : 0.25f, sel ? 0.1f : 0.3f, 0.9f);
    }
    // Crosshair center.
    float ch = 14.0f, th = 3.0f;
    DrawQuad(rn->hudVbo, cx - ch, H * 0.5f - th * 0.5f, cx - 4, H * 0.5f + th * 0.5f, 0.9f, 1.0f, 0.9f, 0.95f);
    DrawQuad(rn->hudVbo, cx + 4, H * 0.5f - th * 0.5f, cx + ch, H * 0.5f + th * 0.5f, 0.9f, 1.0f, 0.9f, 0.95f);
    DrawQuad(rn->hudVbo, cx - th * 0.5f, H * 0.5f - ch, cx + th * 0.5f, H * 0.5f - 4, 0.9f, 1.0f, 0.9f, 0.95f);
    DrawQuad(rn->hudVbo, cx - th * 0.5f, H * 0.5f + 4, cx + th * 0.5f, H * 0.5f + ch, 0.9f, 1.0f, 0.9f, 0.95f);
    // Score panel top-right background (text glyphs drawn by main HUD text pass).
    DrawQuad(rn->hudVbo, W - margin - 300.0f, margin, W - margin, margin + 64.0f, 0.05f, 0.05f, 0.08f, 0.65f);
    // HUD labels matching X-COM Enforcer reference.
    DrawText(rn->hudVbo, margin, margin - 16.0f, 2.0f, "HEALTH", 0.9f, 0.95f, 1.0f, 0.95f);
    DrawText(rn->hudVbo, margin, margin + barH * 2 + 4.0f, 2.0f, "DATA POINTS " + std::to_string(dataPoints), 0.9f, 0.95f, 1.0f, 0.95f);
    DrawText(rn->hudVbo, W - margin - 290.0f, margin + 4.0f, 2.0f, "KILLS " + std::to_string(kills), 0.9f, 0.95f, 1.0f, 0.95f);
    DrawText(rn->hudVbo, W - margin - 290.0f, margin + 24.0f, 2.0f, "KILL STREAK " + std::to_string(killStreak), 0.9f, 0.95f, 1.0f, 0.95f);
    DrawText(rn->hudVbo, margin + barW + 8.0f, margin + 2.0f, 2.0f, std::to_string((int)health), 0.9f, 0.95f, 1.0f, 0.95f);
    // Invuln/buff indicators under health bar.
    float by = margin + barH * 2 + 20.0f;
    if (invulnTimer > 0) DrawQuad(rn->hudVbo, margin, by, margin + 60, by + 14, 1.0f, 0.9f, 0.2f, 0.95f);
    if (rapidFireTimer > 0) DrawQuad(rn->hudVbo, margin + 68, by, margin + 128, by + 14, 0.3f, 1.0f, 0.5f, 0.95f);
    if (doubleDamageTimer > 0) DrawQuad(rn->hudVbo, margin + 136, by, margin + 196, by + 14, 1.0f, 0.4f, 0.2f, 0.95f);


    // ---- Touch controls overlay (PUBG-style): floating left stick,
    // right-side buttons. Shapes are drawn by many small quads (the HUD
    // pass has no circle primitive). Colours light up while pressed.
    {
        TouchLayout L = ComputeTouchLayout((float)W, (float)H);
        auto disc = [&](float cx, float cy, float r, float cr, float cg, float cb, float a) {
            const int seg = 24;
            for (int i = 0; i < seg; ++i) {
                float a0 = (float)i / (float)seg * 6.2831853f;
                float a1 = (float)(i + 1) / (float)seg * 6.2831853f;
                float mx = cx + std::cos((a0 + a1) * 0.5f) * r * 0.55f;
                float my = cy - std::sin((a0 + a1) * 0.5f) * r * 0.55f;
                DrawQuad(rn->hudVbo, cx - std::abs(std::cos(a0)) * r, cy - std::abs(std::sin(a0)) * r,
                         cx + std::abs(std::cos(a1)) * r, cy + std::abs(std::sin(a1)) * r, cr, cg, cb, a);
                (void)mx; (void)my;
            }
        };
        // Bounding-box discs read as round buttons at small alpha; the
        // finger cap below shows the real thumb position.
        auto button = [&](float cx, float cy, float r, bool pressed, float pr, float pg, float pb) {
            float a = pressed ? 0.85f : 0.38f;
            float rr = pressed ? pr : 0.85f, gg = pressed ? pg : 0.85f, bb = pressed ? pb : 0.85f;
            // Ring: four edge bars + filled disc approximation.
            DrawQuad(rn->hudVbo, cx - r, cy - r, cx + r, cy + r, rr, gg, bb, a * 0.55f);
            DrawQuad(rn->hudVbo, cx - r * 0.55f, cy - 3.0f, cx + r * 0.55f, cy + 3.0f, rr, gg, bb, a);
            DrawQuad(rn->hudVbo, cx - 3.0f, cy - r * 0.55f, cx + 3.0f, cy + r * 0.55f, rr, gg, bb, a);
            DrawQuad(rn->hudVbo, cx - r * 0.7f, cy - r * 0.7f, cx - r * 0.45f, cy - r * 0.45f, rr, gg, bb, a);
            DrawQuad(rn->hudVbo, cx + r * 0.45f, cy - r * 0.7f, cx + r * 0.7f, cy - r * 0.45f, rr, gg, bb, a);
            DrawQuad(rn->hudVbo, cx - r * 0.7f, cy + r * 0.45f, cx - r * 0.45f, cy + r * 0.7f, rr, gg, bb, a);
            DrawQuad(rn->hudVbo, cx + r * 0.45f, cy + r * 0.45f, cx + r * 0.7f, cy + r * 0.7f, rr, gg, bb, a);
        };
        (void)disc;
        const InputState& in = lastInput_;
        // Left floating stick: base ring where the thumb landed, knob at
        // the thumb. Sprint edge glows orange.
        if (in.stickActive) {
            float br = L.stickR;
            DrawQuad(rn->hudVbo, in.stickBaseX - br, in.stickBaseY - br,
                     in.stickBaseX + br, in.stickBaseY + br, 0.9f, 0.9f, 0.9f, 0.16f);
            DrawQuad(rn->hudVbo, in.stickBaseX - br, in.stickBaseY - 4, in.stickBaseX + br, in.stickBaseY + 4, 0.9f, 0.9f, 0.9f, 0.35f);
            DrawQuad(rn->hudVbo, in.stickBaseX - 4, in.stickBaseY - br, in.stickBaseX + 4, in.stickBaseY + br, 0.9f, 0.9f, 0.9f, 0.35f);
            float kr = br * 0.45f;
            float kc = in.sprint ? 1.0f : 0.85f;
            DrawQuad(rn->hudVbo, in.stickKnobX - kr, in.stickKnobY - kr,
                     in.stickKnobX + kr, in.stickKnobY + kr, kc, in.sprint ? 0.55f : 0.85f, 0.25f, 0.75f);
        } else {
            // Idle hint: faint fixed ring at the usual thumb spot.
            float hx = W * 0.16f, hy = H * 0.72f, hr = L.stickR;
            DrawQuad(rn->hudVbo, hx - hr, hy - hr, hx + hr, hy + hr, 0.9f, 0.9f, 0.9f, 0.08f);
            DrawQuad(rn->hudVbo, hx - 30, hy - 3, hx + 30, hy + 3, 0.9f, 0.9f, 0.9f, 0.22f);
            DrawQuad(rn->hudVbo, hx - 3, hy - 30, hx + 3, hy + 30, 0.9f, 0.9f, 0.9f, 0.22f);
        }
        // Right buttons.
        button(L.fireX, L.fireY, L.fireR, in.firePressed, 1.0f, 0.35f, 0.2f);
        DrawQuad(rn->hudVbo, L.fireX - L.fireR * 0.45f, L.fireY - 5, L.fireX + L.fireR * 0.45f, L.fireY + 5, 1.0f, 0.6f, 0.4f, 0.9f);
        button(L.altX, L.altY, L.altR, in.altPressed, 1.0f, 0.75f, 0.25f);
        DrawQuad(rn->hudVbo, L.altX - L.altR * 0.18f, L.altY - L.altR * 0.5f, L.altX + L.altR * 0.18f, L.altY + L.altR * 0.1f, 1.0f, 0.8f, 0.4f, 0.9f);
        DrawQuad(rn->hudVbo, L.altX - L.altR * 0.4f, L.altY + L.altR * 0.05f, L.altX + L.altR * 0.4f, L.altY + L.altR * 0.3f, 1.0f, 0.8f, 0.4f, 0.9f);
        button(L.jumpX, L.jumpY, L.jumpR, in.jumpPressed, 0.4f, 0.9f, 0.5f);
        DrawQuad(rn->hudVbo, L.jumpX - L.jumpR * 0.5f, L.jumpY - L.jumpR * 0.45f, L.jumpX + L.jumpR * 0.5f, L.jumpY - L.jumpR * 0.2f, 0.6f, 1.0f, 0.7f, 0.9f);
        button(L.dodgeX, L.dodgeY, L.dodgeR, in.dodgePressed || dodgeActive, 0.5f, 0.8f, 1.0f);
        DrawQuad(rn->hudVbo, L.dodgeX - L.dodgeR * 0.5f, L.dodgeY - 4, L.dodgeX + L.dodgeR * 0.5f, L.dodgeY + 4, 0.7f, 0.9f, 1.0f, 0.9f);
        DrawQuad(rn->hudVbo, L.dodgeX - 4, L.dodgeY - L.dodgeR * 0.5f, L.dodgeX + 4, L.dodgeY + L.dodgeR * 0.5f, 0.7f, 0.9f, 1.0f, 0.9f);
        button(L.autoX, L.autoY, L.autoR, in.autoPressed || autoFireOn, 1.0f, 0.9f, 0.3f);
        DrawQuad(rn->hudVbo, L.autoX - L.autoR * 0.45f, L.autoY - L.autoR * 0.45f, L.autoX + L.autoR * 0.45f, L.autoY + L.autoR * 0.45f, 1.0f, 0.95f, 0.5f, 0.55f);
        button(L.pauseX, L.pauseY, L.pauseR, in.pausePressed || paused, 0.95f, 0.95f, 0.95f);
        DrawQuad(rn->hudVbo, L.pauseX - L.pauseR * 0.45f, L.pauseY - L.pauseR * 0.45f, L.pauseX - L.pauseR * 0.12f, L.pauseY + L.pauseR * 0.45f, 1.0f, 1.0f, 1.0f, 0.95f);
        DrawQuad(rn->hudVbo, L.pauseX + L.pauseR * 0.12f, L.pauseY - L.pauseR * 0.45f, L.pauseX + L.pauseR * 0.45f, L.pauseY + L.pauseR * 0.45f, 1.0f, 1.0f, 1.0f, 0.95f);
        button(L.ffX, L.ffY, L.ffR, in.ffPressed, 0.6f, 1.0f, 1.0f);
        DrawQuad(rn->hudVbo, L.ffX - L.ffR * 0.5f, L.ffY - L.ffR * 0.5f, L.ffX - L.ffR * 0.05f, L.ffY + L.ffR * 0.5f, 0.8f, 1.0f, 1.0f, 0.9f);
        DrawQuad(rn->hudVbo, L.ffX + L.ffR * 0.08f, L.ffY - L.ffR * 0.5f, L.ffX + L.ffR * 0.55f, L.ffY + L.ffR * 0.5f, 0.8f, 1.0f, 1.0f, 0.9f);
        button(L.hintX, L.hintY, L.hintR, in.hintPressed || hintShown, 1.0f, 0.95f, 0.4f);
        DrawQuad(rn->hudVbo, L.hintX - L.hintR * 0.5f, L.hintY - 4, L.hintX + L.hintR * 0.5f, L.hintY + 4, 1.0f, 0.95f, 0.5f, 0.9f);
        DrawQuad(rn->hudVbo, L.hintX - 4, L.hintY - L.hintR * 0.5f, L.hintX + 4, L.hintY + L.hintR * 0.5f, 1.0f, 0.95f, 0.5f, 0.9f);
        // Hint arrow to the nearest enemy (screen edge point toward it).
        if (hintShown) {
            float bestD = 1e18f; const Enemy* best = nullptr;
            for (auto& e : enemies_) if (e.alive) {
                float d = (e.pos - playerPos).Length();
                if (d < bestD) { bestD = d; best = &e; }
            }
            if (best) {
                float rel = std::atan2(best->pos.y - playerPos.y, best->pos.x - playerPos.x) - playerYaw;
                float ax = W * 0.5f, ay = H * 0.5f;
                float tx = ax + std::sin(rel) * 150.0f;
                float ty = ay + std::cos(rel) * 150.0f;
                DrawQuad(rn->hudVbo, tx - 10, ty - 10, tx + 10, ty + 10, 1.0f, 0.85f, 0.2f, 0.95f);
                DrawQuad(rn->hudVbo, ax + std::sin(rel) * 60.0f - 3, ay + std::cos(rel) * 60.0f - 3,
                         ax + std::sin(rel) * 60.0f + 3, ay + std::cos(rel) * 60.0f + 3, 1.0f, 0.85f, 0.2f, 0.7f);
            }
        }
        if (paused) {
            DrawQuad(rn->hudVbo, W * 0.5f - 130, H * 0.42f - 26, W * 0.5f + 130, H * 0.42f + 26, 0.05f, 0.05f, 0.1f, 0.8f);
            DrawQuad(rn->hudVbo, W * 0.5f - 90, H * 0.42f - 4, W * 0.5f - 55, H * 0.42f + 4, 1.0f, 1.0f, 1.0f, 0.95f);
            DrawQuad(rn->hudVbo, W * 0.5f + 55, H * 0.42f - 4, W * 0.5f + 90, H * 0.42f + 4, 1.0f, 1.0f, 1.0f, 0.95f);
        }
    }

    glDisableVertexAttribArray(static_cast<GLuint>(aPos));
    glDisableVertexAttribArray(static_cast<GLuint>(aColor));
}

} // namespace xcom
