/*
  SDLop test: a full WebGL resource workflow, i.e. the GL object model.

  The C API talks about resources with numbers (GLuint); WebGL returns and
  takes JavaScript objects. This test is the contract check for that bridge:
  every kind of resource a normal GL app creates is created, used, queried and
  deleted through the numbers the C side sees.

    shaders   create, source, compile, compile status, info log
    programs  create, attach, link, link status, use, getAttachedShaders
    uniforms  get location by name (and the -1 for a name that is not one)
    buffers   gen, bind, data, is-buffer, get-buffer-parameter
    textures  gen, bind, image, parameters, is-texture
    fbo       gen framebuffer + renderbuffer, attach, check completeness,
              draw into it and read the pixels back
    deletes   delete drops the name (is-buffer/is-texture go false)

  Runs in the browser (a real WebGL context) and under node, where there is no
  GL context at all: there it reports "skipped" and passes, because the point of
  the test is the WebGL path.

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>

/* The handful of GLES2/WebGL1 constants and types this test needs. Apps get
 * them from their own GL headers; the web build links no GL, so the entry
 * points come from SDL_GL_GetProcAddress() and these keep the test
 * self-contained. */
typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef int GLintptr;
typedef int GLsizeiptr;
typedef float GLfloat;
typedef unsigned char GLboolean;
typedef char GLchar;

#define GL_FALSE 0
#define GL_TRUE 1
#define GL_TRIANGLES 0x0004
#define GL_UNSIGNED_BYTE 0x1401
#define GL_FLOAT 0x1406
#define GL_TRIANGLE_STRIP 0x0005
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_NEAREST 0x2600
#define GL_RGBA 0x1908
#define GL_RGBA4 0x8056 /* the only RGBA renderbuffer format WebGL1 has */
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_ARRAY_BUFFER 0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_STATIC_DRAW 0x88E4
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_INFO_LOG_LENGTH 0x8B84
#define GL_ATTACHED_SHADERS 0x8B85
#define GL_BUFFER_SIZE 0x8764
#define GL_FRAMEBUFFER 0x8D40
#define GL_RENDERBUFFER 0x8D41
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_VIEWPORT 0x0BA2
#define GL_NO_ERROR 0

static int failures;

#define CHECK(cond, ...)                                \
    do {                                                \
        if (!(cond)) {                                  \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);  \
            printf(__VA_ARGS__);                        \
            printf("\n");                               \
            failures++;                                 \
        }                                               \
    } while (0)

#define LOGF(...)                \
    do {                         \
        printf(__VA_ARGS__);     \
        printf("\n");            \
    } while (0)

/* entry points, as an app would fetch them */
typedef GLuint (*PFN_glCreateShader)(GLenum);
typedef void (*PFN_glShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
typedef void (*PFN_glCompileShader)(GLuint);
typedef void (*PFN_glGetShaderiv)(GLuint, GLenum, GLint *);
typedef void (*PFN_glGetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void (*PFN_glDeleteShader)(GLuint);
typedef GLuint (*PFN_glCreateProgram)(void);
typedef void (*PFN_glAttachShader)(GLuint, GLuint);
typedef void (*PFN_glLinkProgram)(GLuint);
typedef void (*PFN_glGetProgramiv)(GLuint, GLenum, GLint *);
typedef void (*PFN_glGetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void (*PFN_glGetAttachedShaders)(GLuint, GLsizei, GLsizei *, GLuint *);
typedef void (*PFN_glUseProgram)(GLuint);
typedef void (*PFN_glDeleteProgram)(GLuint);
typedef GLint (*PFN_glGetUniformLocation)(GLuint, const GLchar *);
typedef GLint (*PFN_glGetAttribLocation)(GLuint, const GLchar *);
typedef void (*PFN_glUniform1f)(GLint, GLfloat);
typedef void (*PFN_glBindAttribLocation)(GLuint, GLuint, const GLchar *);
typedef GLboolean (*PFN_glIsShader)(GLuint);
typedef GLboolean (*PFN_glIsProgram)(GLuint);

typedef void (*PFN_glGenBuffers)(GLsizei, GLuint *);
typedef void (*PFN_glBindBuffer)(GLenum, GLuint);
typedef void (*PFN_glBufferData)(GLenum, GLsizeiptr, const void *, GLenum);
typedef void (*PFN_glGetBufferParameteriv)(GLenum, GLenum, GLint *);
typedef GLboolean (*PFN_glIsBuffer)(GLuint);
typedef void (*PFN_glDeleteBuffers)(GLsizei, const GLuint *);

typedef void (*PFN_glGenTextures)(GLsizei, GLuint *);
typedef void (*PFN_glBindTexture)(GLenum, GLuint);
typedef void (*PFN_glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
typedef void (*PFN_glTexParameteri)(GLenum, GLenum, GLint);
typedef void (*PFN_glPixelStorei)(GLenum, GLint);
typedef GLboolean (*PFN_glIsTexture)(GLuint);
typedef void (*PFN_glDeleteTextures)(GLsizei, const GLuint *);

typedef void (*PFN_glGenFramebuffers)(GLsizei, GLuint *);
typedef void (*PFN_glBindFramebuffer)(GLenum, GLuint);
typedef GLenum (*PFN_glCheckFramebufferStatus)(GLenum);
typedef void (*PFN_glDeleteFramebuffers)(GLsizei, const GLuint *);
typedef void (*PFN_glGenRenderbuffers)(GLsizei, GLuint *);
typedef void (*PFN_glBindRenderbuffer)(GLenum, GLuint);
typedef void (*PFN_glRenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei);
typedef void (*PFN_glFramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
typedef void (*PFN_glDeleteRenderbuffers)(GLsizei, const GLuint *);
typedef GLboolean (*PFN_glIsFramebuffer)(GLuint);
typedef GLboolean (*PFN_glIsRenderbuffer)(GLuint);

typedef void (*PFN_glViewport)(GLint, GLint, GLsizei, GLsizei);
typedef void (*PFN_glGetIntegerv)(GLenum, GLint *);
typedef void (*PFN_glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (*PFN_glClear)(unsigned int);
typedef void (*PFN_glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
typedef void (*PFN_glEnableVertexAttribArray)(GLuint);
typedef void (*PFN_glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
typedef void (*PFN_glDrawArrays)(GLenum, GLint, GLsizei);

/* one struct so a missing entry point is one check, not forty */
typedef struct
{
    PFN_glCreateShader CreateShader;
    PFN_glShaderSource ShaderSource;
    PFN_glCompileShader CompileShader;
    PFN_glGetShaderiv GetShaderiv;
    PFN_glGetShaderInfoLog GetShaderInfoLog;
    PFN_glDeleteShader DeleteShader;
    PFN_glCreateProgram CreateProgram;
    PFN_glAttachShader AttachShader;
    PFN_glLinkProgram LinkProgram;
    PFN_glGetProgramiv GetProgramiv;
    PFN_glGetProgramInfoLog GetProgramInfoLog;
    PFN_glGetAttachedShaders GetAttachedShaders;
    PFN_glUseProgram UseProgram;
    PFN_glDeleteProgram DeleteProgram;
    PFN_glGetUniformLocation GetUniformLocation;
    PFN_glGetAttribLocation GetAttribLocation;
    PFN_glUniform1f Uniform1f;
    PFN_glIsShader IsShader;
    PFN_glIsProgram IsProgram;
    PFN_glGenBuffers GenBuffers;
    PFN_glBindBuffer BindBuffer;
    PFN_glBufferData BufferData;
    PFN_glGetBufferParameteriv GetBufferParameteriv;
    PFN_glIsBuffer IsBuffer;
    PFN_glDeleteBuffers DeleteBuffers;
    PFN_glGenTextures GenTextures;
    PFN_glBindTexture BindTexture;
    PFN_glTexImage2D TexImage2D;
    PFN_glTexParameteri TexParameteri;
    PFN_glPixelStorei PixelStorei;
    PFN_glIsTexture IsTexture;
    PFN_glDeleteTextures DeleteTextures;
    PFN_glGenFramebuffers GenFramebuffers;
    PFN_glBindFramebuffer BindFramebuffer;
    PFN_glCheckFramebufferStatus CheckFramebufferStatus;
    PFN_glDeleteFramebuffers DeleteFramebuffers;
    PFN_glGenRenderbuffers GenRenderbuffers;
    PFN_glBindRenderbuffer BindRenderbuffer;
    PFN_glRenderbufferStorage RenderbufferStorage;
    PFN_glFramebufferRenderbuffer FramebufferRenderbuffer;
    PFN_glDeleteRenderbuffers DeleteRenderbuffers;
    PFN_glIsFramebuffer IsFramebuffer;
    PFN_glIsRenderbuffer IsRenderbuffer;
    PFN_glViewport Viewport;
    PFN_glGetIntegerv GetIntegerv;
    PFN_glClearColor ClearColor;
    PFN_glClear Clear;
    PFN_glReadPixels ReadPixels;
    PFN_glEnableVertexAttribArray EnableVertexAttribArray;
    PFN_glVertexAttribPointer VertexAttribPointer;
    PFN_glDrawArrays DrawArrays;
} GL;

static bool resolve_gl(GL *gl)
{
    const struct
    {
        const char *name;
        void **slot;
    } entries[] = {
        { "glCreateShader", (void **)&gl->CreateShader },
        { "glShaderSource", (void **)&gl->ShaderSource },
        { "glCompileShader", (void **)&gl->CompileShader },
        { "glGetShaderiv", (void **)&gl->GetShaderiv },
        { "glGetShaderInfoLog", (void **)&gl->GetShaderInfoLog },
        { "glDeleteShader", (void **)&gl->DeleteShader },
        { "glCreateProgram", (void **)&gl->CreateProgram },
        { "glAttachShader", (void **)&gl->AttachShader },
        { "glLinkProgram", (void **)&gl->LinkProgram },
        { "glGetProgramiv", (void **)&gl->GetProgramiv },
        { "glGetProgramInfoLog", (void **)&gl->GetProgramInfoLog },
        { "glGetAttachedShaders", (void **)&gl->GetAttachedShaders },
        { "glUseProgram", (void **)&gl->UseProgram },
        { "glDeleteProgram", (void **)&gl->DeleteProgram },
        { "glGetUniformLocation", (void **)&gl->GetUniformLocation },
        { "glGetAttribLocation", (void **)&gl->GetAttribLocation },
        { "glUniform1f", (void **)&gl->Uniform1f },
        { "glIsShader", (void **)&gl->IsShader },
        { "glIsProgram", (void **)&gl->IsProgram },
        { "glGenBuffers", (void **)&gl->GenBuffers },
        { "glBindBuffer", (void **)&gl->BindBuffer },
        { "glBufferData", (void **)&gl->BufferData },
        { "glGetBufferParameteriv", (void **)&gl->GetBufferParameteriv },
        { "glIsBuffer", (void **)&gl->IsBuffer },
        { "glDeleteBuffers", (void **)&gl->DeleteBuffers },
        { "glGenTextures", (void **)&gl->GenTextures },
        { "glBindTexture", (void **)&gl->BindTexture },
        { "glTexImage2D", (void **)&gl->TexImage2D },
        { "glTexParameteri", (void **)&gl->TexParameteri },
        { "glPixelStorei", (void **)&gl->PixelStorei },
        { "glIsTexture", (void **)&gl->IsTexture },
        { "glDeleteTextures", (void **)&gl->DeleteTextures },
        { "glGenFramebuffers", (void **)&gl->GenFramebuffers },
        { "glBindFramebuffer", (void **)&gl->BindFramebuffer },
        { "glCheckFramebufferStatus", (void **)&gl->CheckFramebufferStatus },
        { "glDeleteFramebuffers", (void **)&gl->DeleteFramebuffers },
        { "glGenRenderbuffers", (void **)&gl->GenRenderbuffers },
        { "glBindRenderbuffer", (void **)&gl->BindRenderbuffer },
        { "glRenderbufferStorage", (void **)&gl->RenderbufferStorage },
        { "glFramebufferRenderbuffer", (void **)&gl->FramebufferRenderbuffer },
        { "glDeleteRenderbuffers", (void **)&gl->DeleteRenderbuffers },
        { "glIsFramebuffer", (void **)&gl->IsFramebuffer },
        { "glIsRenderbuffer", (void **)&gl->IsRenderbuffer },
        { "glViewport", (void **)&gl->Viewport },
        { "glGetIntegerv", (void **)&gl->GetIntegerv },
        { "glClearColor", (void **)&gl->ClearColor },
        { "glClear", (void **)&gl->Clear },
        { "glReadPixels", (void **)&gl->ReadPixels },
        { "glEnableVertexAttribArray", (void **)&gl->EnableVertexAttribArray },
        { "glVertexAttribPointer", (void **)&gl->VertexAttribPointer },
        { "glDrawArrays", (void **)&gl->DrawArrays },
    };
    bool ok = true;
    for (size_t i = 0; i < SDL_arraysize(entries); i++) {
        void *fn = SDL_GL_GetProcAddress(entries[i].name);
        *entries[i].slot = fn;
        if (!fn) {
            CHECK(false, "%s: no entry point (SDL_GL_GetProcAddress)", entries[i].name);
            ok = false;
        }
    }
    return ok;
}

static GLuint compile(GL *gl, GLenum type, const char *source)
{
    GLuint shader = gl->CreateShader(type);
    CHECK(shader != 0, "glCreateShader(%u) returned 0", (unsigned)type);
    if (!shader) {
        return 0;
    }
    /* a number the C side can use must be a *there* handle: the object it names
     * has to answer questions */
    CHECK(gl->IsShader(shader), "glIsShader(name %u)", (unsigned)shader);
    gl->ShaderSource(shader, 1, &source, NULL);
    gl->CompileShader(shader);
    GLint status = 0;
    gl->GetShaderiv(shader, GL_COMPILE_STATUS, &status);
    if (!status) {
        char log[1024];
        gl->GetShaderInfoLog(shader, (GLsizei)sizeof(log), NULL, log);
        CHECK(false, "shader %u failed to compile: %s", (unsigned)shader, log);
        gl->DeleteShader(shader);
        return 0;
    }
    return shader;
}

int main(void)
{
    static const char *vs =
        "attribute vec2 p; attribute vec2 uv; varying vec2 vuv;"
        "void main() { vuv = uv; gl_Position = vec4(p, 0.0, 1.0); }";
    static const char *fs =
        "precision mediump float; varying vec2 vuv; uniform sampler2D t;"
        "uniform float tint;"
        "void main() { gl_FragColor = texture2D(t, vuv) * tint; }";

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        LOGF("FAIL: SDL_Init: %s", SDL_GetError());
        return 1;
    }
    SDL_Window *window = SDL_CreateWindow("web gl resources", 128, 96, SDL_WINDOW_OPENGL);
    SDL_GLContext context = window ? SDL_GL_CreateContext(window) : NULL;
    if (!window || !context) {
        /* no GL here (node: the dummy driver has none): the WebGL object model
         * is what this test is about, and there is nothing to check */
        LOGF("test_web_gl: skipped (no GL context: %s)", SDL_GetError());
        if (window) {
            SDL_DestroyWindow(window);
        }
        SDL_Quit();
        LOGF("test_web_gl: PASS");
        return 0;
    }
    SDL_GL_MakeCurrent(window, context);
    LOGF("test_web_gl: %s, driver = %s",
         (const char *)SDL_GL_GetProcAddress("glGetString") ? "GL entry points resolved" : "no GL",
         SDL_GetCurrentVideoDriver());

    GL gl;
    SDL_zero(gl);
    if (!resolve_gl(&gl)) {
        LOGF("test_web_gl: FAIL (%d checks)", failures);
        return 1;
    }

    /* --- shaders and program ------------------------------------------ */
    GLuint vsh = compile(&gl, GL_VERTEX_SHADER, vs);
    GLuint fsh = compile(&gl, GL_FRAGMENT_SHADER, fs);
    if (!vsh || !fsh) {
        LOGF("test_web_gl: FAIL (%d checks)", failures);
        return 1;
    }

    GLuint program = gl.CreateProgram();
    CHECK(program != 0, "glCreateProgram returned 0");
    CHECK(gl.IsProgram(program), "glIsProgram(name %u)", (unsigned)program);
    gl.AttachShader(program, vsh);
    gl.AttachShader(program, fsh);

    /* the program reports the shaders it has: their names must round-trip */
    {
        GLuint attached[4] = { 0, 0, 0, 0 };
        GLsizei count = 0;
        gl.GetAttachedShaders(program, 4, &count, attached);
        CHECK(count == 2, "glGetAttachedShaders count %d", (int)count);
        bool saw_vertex = false, saw_fragment = false;
        for (GLsizei i = 0; i < count; i++) {
            CHECK(gl.IsShader(attached[i]), "attached shader %u is not a shader name", (unsigned)attached[i]);
            saw_vertex |= attached[i] == vsh;
            saw_fragment |= attached[i] == fsh;
        }
        CHECK(saw_vertex && saw_fragment, "attached shader names match the created ones");
    }

    gl.LinkProgram(program);
    GLint linked = 0;
    gl.GetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[1024];
        gl.GetProgramInfoLog(program, (GLsizei)sizeof(log), NULL, log);
        CHECK(false, "program failed to link: %s", log);
    }
    gl.UseProgram(program);

    /* --- uniforms ------------------------------------------------------ */
    const GLint tint = gl.GetUniformLocation(program, "tint");
    CHECK(tint >= 0, "glGetUniformLocation(\"tint\") = %d", (int)tint);
    const GLint missing = gl.GetUniformLocation(program, "not_a_uniform");
    CHECK(missing == -1, "unknown uniform gives -1 (got %d)", (int)missing);
    gl.Uniform1f(tint, 1.0f); /* a location name that is not a plain 0 */

    const GLint pos_loc = gl.GetAttribLocation(program, "p");
    const GLint uv_loc = gl.GetAttribLocation(program, "uv");
    CHECK(pos_loc >= 0 && uv_loc >= 0, "attribute locations %d/%d", (int)pos_loc, (int)uv_loc);

    /* --- vertex buffer ------------------------------------------------- */
    static const GLfloat quad[16] = {
        -1, -1, 0, 1, /* position, uv */
        1, -1, 1, 1,
        -1, 1, 0, 0,
        1, 1, 1, 0
    };
    GLuint vbo = 0;
    gl.GenBuffers(1, &vbo);
    CHECK(vbo != 0, "glGenBuffers gave name 0");
    gl.BindBuffer(GL_ARRAY_BUFFER, vbo);
    gl.BufferData(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof(quad), quad, GL_STATIC_DRAW);
    {
        GLint size = 0;
        gl.GetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &size);
        CHECK(size == (GLint)sizeof(quad), "buffer size %d (want %d)", (int)size, (int)sizeof(quad));
    }
    /* a name has to name *the* buffer: ask once the object is realized (WebGL
     * creates the backend object on first use, so a fresh name is not "a
     * buffer" yet even in the browser) */
    CHECK(gl.IsBuffer(vbo), "glIsBuffer(name %u)", (unsigned)vbo);
    gl.VertexAttribPointer((GLuint)pos_loc, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
    gl.EnableVertexAttribArray((GLuint)pos_loc);
    gl.VertexAttribPointer((GLuint)uv_loc, 2, GL_FLOAT, GL_FALSE, 16, (const void *)(2 * sizeof(GLfloat)));
    gl.EnableVertexAttribArray((GLuint)uv_loc);

    /* --- texture ------------------------------------------------------- */
    static const unsigned char pixels[4 * 4] = {
        255, 0, 0, 255, 255, 0, 0, 255,
        255, 0, 0, 255, 255, 0, 0, 255,
    };
    GLuint texture = 0;
    gl.GenTextures(1, &texture);
    CHECK(texture != 0, "glGenTextures gave name 0");
    gl.BindTexture(GL_TEXTURE_2D, texture);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    CHECK(gl.IsTexture(texture), "glIsTexture(name %u)", (unsigned)texture);
    /* binding 0 unbinds: name 0 must mean "no object", not "object zero" */
    gl.BindTexture(GL_TEXTURE_2D, 0);
    gl.BindTexture(GL_TEXTURE_2D, texture);

    /* --- framebuffer + renderbuffer, drawn into and read back ---------- */
    GLuint fbo = 0, rbo = 0;
    gl.GenFramebuffers(1, &fbo);
    gl.GenRenderbuffers(1, &rbo);
    CHECK(fbo != 0 && rbo != 0, "framebuffer/renderbuffer names %u/%u", (unsigned)fbo, (unsigned)rbo);

    gl.BindFramebuffer(GL_FRAMEBUFFER, fbo);
    gl.BindRenderbuffer(GL_RENDERBUFFER, rbo);
    gl.RenderbufferStorage(GL_RENDERBUFFER, GL_RGBA4, 4, 4);
    CHECK(gl.IsFramebuffer(fbo), "glIsFramebuffer(name %u)", (unsigned)fbo);
    CHECK(gl.IsRenderbuffer(rbo), "glIsRenderbuffer(name %u)", (unsigned)rbo);
    gl.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo);
    const GLenum complete = gl.CheckFramebufferStatus(GL_FRAMEBUFFER);
    CHECK(complete == GL_FRAMEBUFFER_COMPLETE, "framebuffer status 0x%04X", (unsigned)complete);

    gl.Viewport(0, 0, 4, 4);
    gl.ClearColor(0.0f, 0.0f, 1.0f, 1.0f);
    gl.Clear(GL_COLOR_BUFFER_BIT);
    gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    {
        unsigned char readback[4 * 4 * 4];
        memset(readback, 0, sizeof(readback));
        gl.ReadPixels(0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, readback);
        /* the quad samples a red texture: red channel set, blue from the clear
         * is gone where the quad drew */
        const unsigned char *center = readback + (2 * 4 + 2) * 4;
        CHECK(center[0] > 200, "drawn pixel red = %u", (unsigned)center[0]);
        CHECK(center[2] < 60, "drawn pixel blue = %u (quad covered the clear)", (unsigned)center[2]);
    }

    gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
    gl.BindRenderbuffer(GL_RENDERBUFFER, 0);

    /* --- deletes drop the names ---------------------------------------- */
    gl.DeleteShader(vsh);
    gl.DeleteShader(fsh);
    CHECK(!gl.IsShader(vsh), "deleted shader %u still answers glIsShader", (unsigned)vsh);
    gl.DeleteBuffers(1, &vbo);
    CHECK(!gl.IsBuffer(vbo), "deleted buffer %u still answers glIsBuffer", (unsigned)vbo);
    gl.DeleteTextures(1, &texture);
    CHECK(!gl.IsTexture(texture), "deleted texture %u still answers glIsTexture", (unsigned)texture);
    gl.DeleteFramebuffers(1, &fbo);
    gl.DeleteRenderbuffers(1, &rbo);
    gl.DeleteProgram(program);

    SDL_GL_DestroyContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();

    if (failures) {
        LOGF("test_web_gl: FAIL (%d checks)", failures);
        return 1;
    }
    LOGF("test_web_gl: PASS");
    return 0;
}
