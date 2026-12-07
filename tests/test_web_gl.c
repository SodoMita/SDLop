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
#include <stdlib.h>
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
#define GL_TEXTURE_3D 0x806F
#define GL_RGBA8 0x8058
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_NEAREST 0x2600
#define GL_RGBA 0x1908
#define GL_RGBA4 0x8056 /* the only RGBA renderbuffer format WebGL1 has */
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#define GL_UNPACK_SKIP_ROWS 0x0CF3
#define GL_UNPACK_SKIP_PIXELS 0x0CF4
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_UNPACK_SKIP_IMAGES 0x806D
#define GL_UNPACK_IMAGE_HEIGHT 0x806E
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
#define GL_MAX_TEXTURE_SIZE 0x0D33
#define GL_ARRAY_BUFFER_BINDING 0x8894
#define GL_TEXTURE_BINDING_2D 0x8069
#define GL_DEPTH_WRITEMASK 0x0B72
#define GL_ALIASED_LINE_WIDTH_RANGE 0x846E
#define GL_PACK_ROW_LENGTH 0x0D02
#define GL_PACK_SKIP_ROWS 0x0D03
#define GL_PACK_SKIP_PIXELS 0x0D04
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_RGB 0x1907
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE 0x8CD0
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME 0x8CD1
#define GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING 0x889F
#define GL_DEPTH_CLEAR_VALUE 0x0B73
#define GL_DEPTH_RANGE 0x0B70
#define GL_UNSIGNED_SHORT_5_6_5 0x8363
#define GL_VERTEX_ATTRIB_ARRAY_SIZE 0x8623
#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_EXTENSIONS 0x1F03
#define GL_NUM_EXTENSIONS 0x821D
#define GL_INVALID_ENUM 0x0500
#define GL_INVALID_VALUE 0x0501
#define GL_CURRENT_PROGRAM 0x8B8D
#define GL_VERTEX_ATTRIB_ARRAY_ENABLED 0x8622
#define GL_DEPTH_TEST 0x0B71
#define GL_NEVER 0x0200
#define GL_LESS 0x0201
#define GL_SCISSOR_TEST 0x0C11
#define GL_TEXTURE0 0x84C0
#define GL_TEXTURE1 0x84C1
#define GL_ACTIVE_TEXTURE 0x84E0

static int failures;

/* live-block counter: the GL-string slots are SDL allocations, so a leak shows
 * up as a growing count (SDL_GetNumAllocations() is -1 in a release build) */
static int live_blocks;

static void *count_malloc(size_t size)
{
    void *p = malloc(size);
    if (p) {
        live_blocks++;
    }
    return p;
}

static void *count_calloc(size_t nmemb, size_t size)
{
    void *p = calloc(nmemb, size);
    if (p) {
        live_blocks++;
    }
    return p;
}

static void *count_realloc(void *old_ptr, size_t size)
{
    void *p = realloc(old_ptr, size);
    if (p && !old_ptr) {
        live_blocks++;
    }
    return p;
}

static void count_free(void *p)
{
    if (p) {
        live_blocks--;
    }
    free(p);
}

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
typedef void (*PFN_glUniform2f)(GLint, GLfloat, GLfloat);
typedef void (*PFN_glUniform3f)(GLint, GLfloat, GLfloat, GLfloat);
typedef void (*PFN_glUniform4f)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (*PFN_glUniform1i)(GLint, GLint);
typedef void (*PFN_glUniform2i)(GLint, GLint, GLint);
typedef void (*PFN_glUniform3i)(GLint, GLint, GLint, GLint);
typedef void (*PFN_glUniform4i)(GLint, GLint, GLint, GLint, GLint);
typedef void (*PFN_glUniform1fv)(GLint, GLsizei, const GLfloat *);
typedef void (*PFN_glUniform4fv)(GLint, GLsizei, const GLfloat *);
typedef void (*PFN_glUniformBlockBinding)(GLuint, GLuint, GLuint);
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
typedef void (*PFN_glFramebufferTextureLayer)(GLenum, GLenum, GLuint, GLint, GLint);
typedef void (*PFN_glDeleteRenderbuffers)(GLsizei, const GLuint *);
typedef GLboolean (*PFN_glIsFramebuffer)(GLuint);
typedef GLboolean (*PFN_glIsRenderbuffer)(GLuint);

typedef void (*PFN_glViewport)(GLint, GLint, GLsizei, GLsizei);
typedef void (*PFN_glGetIntegerv)(GLenum, GLint *);
typedef void (*PFN_glGetBooleanv)(GLenum, GLboolean *);
typedef void (*PFN_glGetFloatv)(GLenum, GLfloat *);
/* glGetError returns GLenum (0x0501, not a byte): calling it through a
 * GLboolean pointer truncated the code to its low byte, which made 0x0500
 * (GL_INVALID_ENUM) look like GL_NO_ERROR and every other error indistinguishable */
typedef unsigned int (*PFN_glGetError)(void);
typedef void (*PFN_glUniformMatrix4fv)(GLint, GLsizei, GLboolean, const GLfloat *);
typedef void (*PFN_glDetachShader)(GLuint, GLuint);
typedef void (*PFN_glGetFramebufferAttachmentParameteriv)(GLenum, GLenum, GLenum, GLint *);
typedef void (*PFN_glGetVertexAttribiv)(GLuint, GLenum, GLint *);
typedef void (*PFN_glClearDepthf)(GLfloat);
typedef void (*PFN_glDepthRangef)(GLfloat, GLfloat);
typedef void (*PFN_glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (*PFN_glClear)(unsigned int);
typedef void (*PFN_glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
typedef void (*PFN_glEnableVertexAttribArray)(GLuint);
typedef void (*PFN_glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
typedef void (*PFN_glDrawArrays)(GLenum, GLint, GLsizei);
typedef const unsigned char *(*PFN_glGetString)(GLenum);
typedef const unsigned char *(*PFN_glGetStringi)(GLenum, GLuint);
typedef void (*PFN_glGetVertexAttribfv)(GLuint, GLenum, GLfloat *);
typedef void (*PFN_glEnable)(GLenum);
typedef void (*PFN_glDisable)(GLenum);
typedef void (*PFN_glDepthFunc)(GLenum);
typedef void (*PFN_glScissor)(GLint, GLint, GLsizei, GLsizei);
typedef void (*PFN_glColorMask)(GLboolean, GLboolean, GLboolean, GLboolean);
typedef void (*PFN_glActiveTexture)(GLenum);
typedef void (*PFN_glGenVertexArrays)(GLsizei, GLuint *);
typedef void (*PFN_glBindVertexArray)(GLuint);
typedef GLboolean (*PFN_glIsVertexArray)(GLuint);
typedef void (*PFN_glDeleteVertexArrays)(GLsizei, const GLuint *);
typedef void (*PFN_glTexImage3D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);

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
    PFN_glBindAttribLocation BindAttribLocation;
    PFN_glUniform1f Uniform1f;
    PFN_glUniform2f Uniform2f;
    PFN_glUniform3f Uniform3f;
    PFN_glUniform4f Uniform4f;
    PFN_glUniform1i Uniform1i;
    PFN_glUniform2i Uniform2i;
    PFN_glUniform3i Uniform3i;
    PFN_glUniform4i Uniform4i;
    PFN_glUniform1fv Uniform1fv;
    PFN_glUniform4fv Uniform4fv;
    PFN_glUniformBlockBinding UniformBlockBinding;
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
    PFN_glFramebufferTextureLayer FramebufferTextureLayer;
    PFN_glDeleteRenderbuffers DeleteRenderbuffers;
    PFN_glIsFramebuffer IsFramebuffer;
    PFN_glIsRenderbuffer IsRenderbuffer;
    PFN_glViewport Viewport;
    PFN_glGetIntegerv GetIntegerv;
    PFN_glGetBooleanv GetBooleanv;
    PFN_glGetFloatv GetFloatv;
    PFN_glGetError GetError;
    PFN_glUniformMatrix4fv UniformMatrix4fv;
    PFN_glDetachShader DetachShader;
    PFN_glGetFramebufferAttachmentParameteriv GetFramebufferAttachmentParameteriv;
    PFN_glGetVertexAttribiv GetVertexAttribiv;
    PFN_glClearDepthf ClearDepthf;
    PFN_glDepthRangef DepthRangef;
    PFN_glClearColor ClearColor;
    PFN_glClear Clear;
    PFN_glReadPixels ReadPixels;
    PFN_glEnableVertexAttribArray EnableVertexAttribArray;
    PFN_glVertexAttribPointer VertexAttribPointer;
    PFN_glDrawArrays DrawArrays;
    PFN_glGetString GetString;
    PFN_glGetStringi GetStringi;
    PFN_glGetVertexAttribfv GetVertexAttribfv;
    PFN_glEnable Enable;
    PFN_glDisable Disable;
    PFN_glDepthFunc DepthFunc;
    PFN_glScissor Scissor;
    PFN_glColorMask ColorMask;
    PFN_glActiveTexture ActiveTexture;
    PFN_glGenVertexArrays GenVertexArrays;
    PFN_glBindVertexArray BindVertexArray;
    PFN_glIsVertexArray IsVertexArray;
    PFN_glDeleteVertexArrays DeleteVertexArrays;
    PFN_glTexImage3D TexImage3D;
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
        { "glBindAttribLocation", (void **)&gl->BindAttribLocation },
        { "glUniform1f", (void **)&gl->Uniform1f },
        { "glUniform2f", (void **)&gl->Uniform2f },
        { "glUniform3f", (void **)&gl->Uniform3f },
        { "glUniform4f", (void **)&gl->Uniform4f },
        { "glUniform1i", (void **)&gl->Uniform1i },
        { "glUniform2i", (void **)&gl->Uniform2i },
        { "glUniform3i", (void **)&gl->Uniform3i },
        { "glUniform4i", (void **)&gl->Uniform4i },
        { "glUniform1fv", (void **)&gl->Uniform1fv },
        { "glUniform4fv", (void **)&gl->Uniform4fv },
        { "glUniformBlockBinding", (void **)&gl->UniformBlockBinding },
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
        { "glFramebufferTextureLayer", (void **)&gl->FramebufferTextureLayer },
        { "glDeleteRenderbuffers", (void **)&gl->DeleteRenderbuffers },
        { "glIsFramebuffer", (void **)&gl->IsFramebuffer },
        { "glIsRenderbuffer", (void **)&gl->IsRenderbuffer },
        { "glViewport", (void **)&gl->Viewport },
        { "glGetIntegerv", (void **)&gl->GetIntegerv },
        { "glGetBooleanv", (void **)&gl->GetBooleanv },
        { "glGetFloatv", (void **)&gl->GetFloatv },
        { "glGetError", (void **)&gl->GetError },
        { "glUniformMatrix4fv", (void **)&gl->UniformMatrix4fv },
        { "glDetachShader", (void **)&gl->DetachShader },
        { "glGetFramebufferAttachmentParameteriv", (void **)&gl->GetFramebufferAttachmentParameteriv },
        { "glGetVertexAttribiv", (void **)&gl->GetVertexAttribiv },
        { "glClearDepthf", (void **)&gl->ClearDepthf },
        { "glDepthRangef", (void **)&gl->DepthRangef },
        { "glClearColor", (void **)&gl->ClearColor },
        { "glClear", (void **)&gl->Clear },
        { "glReadPixels", (void **)&gl->ReadPixels },
        { "glEnableVertexAttribArray", (void **)&gl->EnableVertexAttribArray },
        { "glVertexAttribPointer", (void **)&gl->VertexAttribPointer },
        { "glDrawArrays", (void **)&gl->DrawArrays },
        { "glGetString", (void **)&gl->GetString },
        { "glGetStringi", (void **)&gl->GetStringi },
        { "glGetVertexAttribfv", (void **)&gl->GetVertexAttribfv },
        { "glEnable", (void **)&gl->Enable },
        { "glDisable", (void **)&gl->Disable },
        { "glDepthFunc", (void **)&gl->DepthFunc },
        { "glScissor", (void **)&gl->Scissor },
        { "glColorMask", (void **)&gl->ColorMask },
        { "glActiveTexture", (void **)&gl->ActiveTexture },
        { "glGenVertexArrays", (void **)&gl->GenVertexArrays },
        { "glBindVertexArray", (void **)&gl->BindVertexArray },
        { "glIsVertexArray", (void **)&gl->IsVertexArray },
        { "glDeleteVertexArrays", (void **)&gl->DeleteVertexArrays },
        { "glTexImage3D", (void **)&gl->TexImage3D },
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
        "#version 300 es\n"
        "in vec2 p; in vec2 uv; out vec2 vuv; uniform mat4 mvp;"
        "void main() { vuv = uv; gl_Position = mvp * vec4(p, 0.0, 1.0); }";
    static const char *fs =
        "#version 300 es\n"
        "precision mediump float; in vec2 vuv; out vec4 fragColor; uniform sampler2D t;"
        "uniform float tint;"
        "void main() { fragColor = texture(t, vuv) * tint; }";

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        LOGF("FAIL: SDL_Init: %s", SDL_GetError());
        return 1;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_Window *window = SDL_CreateWindow("web gl resources", 128, 96, SDL_WINDOW_OPENGL);
    SDL_GLContext context = window ? SDL_GL_CreateContext(window) : NULL;
    if (!window || !context) {
        /* Node has no DOM and intentionally uses the dummy driver; a browser
         * with the web video driver must not silently skip a failed WebGL2
         * request, since that would hide a downgrade to WebGL1. */
        const char *driver = SDL_GetCurrentVideoDriver();
        const bool browser_web = driver && SDL_strcmp(driver, "web") == 0;
        LOGF("test_web_gl: %s (no WebGL2 context: %s)", browser_web ? "FAIL" : "skipped", SDL_GetError());
        if (browser_web) {
            failures++;
        }
        if (window) {
            SDL_DestroyWindow(window);
        }
        SDL_Quit();
        if (failures) {
            return 1;
        }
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

    const char *version = (const char *)gl.GetString(0x1F02 /* GL_VERSION */);
    CHECK(version && SDL_strncmp(version, "OpenGL ES 3.0", 13) == 0,
          "WebGL2 context did not expose an OpenGL ES 3.0 version string: %s", version ? version : "(null)");

    GLint extension_count = -1;
    gl.GetIntegerv(GL_NUM_EXTENSIONS, &extension_count);
    CHECK(extension_count >= 0, "GL_NUM_EXTENSIONS is nonnegative (%d)", (int)extension_count);
    if (extension_count > 0) {
        const char *extension = (const char *)gl.GetStringi(GL_EXTENSIONS, 0);
        CHECK(extension && SDL_strncmp(extension, "GL_", 3) == 0,
              "glGetStringi returns a GLES-style extension name ('%s')", extension ? extension : "(null)");
    }
    CHECK(gl.GetError() == GL_NO_ERROR, "valid extension enumeration leaves no GL error");
    CHECK(gl.GetStringi(GL_EXTENSIONS, (GLuint)extension_count) == NULL,
          "glGetStringi rejects an index equal to GL_NUM_EXTENSIONS");
    CHECK(gl.GetError() == GL_INVALID_VALUE, "out-of-range glGetStringi sets GL_INVALID_VALUE");
    CHECK(gl.GetString(GL_EXTENSIONS) == NULL,
          "GLES 3 glGetString(GL_EXTENSIONS) is not supported");
    CHECK(gl.GetError() == GL_INVALID_ENUM, "glGetString(GL_EXTENSIONS) sets GL_INVALID_ENUM on GLES3");

    /* Object names used by non-unbind operations must not be treated like a
     * null binding: WebGL throws on a null program object, while GL requires
     * an error and continued execution. */
    gl.BindAttribLocation(0, 0, "p");
    CHECK(gl.GetError() == GL_INVALID_VALUE, "glBindAttribLocation rejects program 0");
    gl.UniformBlockBinding(0, 0, 0);
    CHECK(gl.GetError() == GL_INVALID_VALUE, "glUniformBlockBinding rejects program 0");

    /* ES3/WebGL2-only objects and 3D texture allocation prove this was not a
     * WebGL1 context with only a larger advertised version. */
    GLuint vao = 0;
    gl.GenVertexArrays(1, &vao);
    CHECK(vao != 0, "vertex array name generation failed");
    gl.BindVertexArray(vao);
    CHECK(gl.IsVertexArray(vao), "bound vertex array object is not recognized");
    gl.BindVertexArray(0);
    gl.DeleteVertexArrays(1, &vao);
    CHECK(!gl.IsVertexArray(vao), "deleted vertex array is still live");

    GLuint tex3d = 0;
    gl.GenTextures(1, &tex3d);
    gl.BindTexture(GL_TEXTURE_3D, tex3d);
    gl.TexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, 1, 1, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    CHECK(gl.GetError() == GL_NO_ERROR, "3D texture allocation produced a GL error");
    GLuint layer_fbo = 0;
    gl.GenFramebuffers(1, &layer_fbo);
    gl.BindFramebuffer(GL_FRAMEBUFFER, layer_fbo);
    gl.FramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tex3d, 0, 0);
    GLint layer_type = 0;
    gl.GetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                           GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &layer_type);
    CHECK(layer_type == 0x1702 /* GL_TEXTURE */,
          "FramebufferTextureLayer attaches the 3D texture (object type 0x%04X)", (unsigned)layer_type);
    gl.FramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, 0, 0, 0);
    CHECK(gl.GetError() == GL_NO_ERROR,
          "FramebufferTextureLayer with texture 0 detaches without a GL error");
    layer_type = -1;
    gl.GetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                           GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &layer_type);
    CHECK(layer_type == 0, "texture layer attachment is detached (object type 0x%04X)", (unsigned)layer_type);
    gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
    gl.DeleteFramebuffers(1, &layer_fbo);

    /* ES 3 unpack row/image strides and skips enlarge the source span passed
     * to WebGL. Without matching marshalling these otherwise valid uploads are
     * rejected because the typed-array view ends before the selected pixels. */
    static const unsigned char unpack_2d[52] = { 0 };
    GLuint unpack_tex = 0;
    gl.GenTextures(1, &unpack_tex);
    gl.BindTexture(GL_TEXTURE_2D, unpack_tex);
    gl.PixelStorei(GL_UNPACK_ROW_LENGTH, 4);
    gl.PixelStorei(GL_UNPACK_SKIP_ROWS, 1);
    gl.PixelStorei(GL_UNPACK_SKIP_PIXELS, 1);
    gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, unpack_2d);
    CHECK(gl.GetError() == GL_NO_ERROR, "2D upload honors unpack row length and skips");

    GLint unpack_state = 0;
    gl.GetIntegerv(GL_UNPACK_ROW_LENGTH, &unpack_state);
    CHECK(unpack_state == 4, "GL_UNPACK_ROW_LENGTH = %d (want 4)", (int)unpack_state);
    gl.PixelStorei(GL_UNPACK_ROW_LENGTH, 3);
    gl.PixelStorei(GL_UNPACK_IMAGE_HEIGHT, 3);
    gl.PixelStorei(GL_UNPACK_SKIP_IMAGES, 1);
    static const unsigned char unpack_3d[124] = { 0 };
    gl.TexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, 2, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, unpack_3d);
    CHECK(gl.GetError() == GL_NO_ERROR, "3D upload honors unpack row/image strides and skips");

    gl.PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    gl.PixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    gl.PixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    gl.PixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);
    gl.PixelStorei(GL_UNPACK_SKIP_IMAGES, 0);
    gl.DeleteTextures(1, &unpack_tex);
    gl.DeleteTextures(1, &tex3d);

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

    /* An "optional uniform" - one the shader only uses on some paths - has no
     * location, and GL 2.0 says a setter with location -1 is silently ignored.
     * That has to hold for every setter, the plain scalar ones included: they
     * used to raise GL_INVALID_VALUE, and a latched error then made the app's
     * next real error show up one glGetError() query too late. */
    {
        static const GLfloat values[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
        gl.Uniform1f(missing, 1.0f);
        CHECK(gl.GetError() == GL_NO_ERROR, "glUniform1f(-1, ...) is ignored");
        gl.Uniform2f(missing, 1.0f, 2.0f);
        CHECK(gl.GetError() == GL_NO_ERROR, "glUniform2f(-1, ...) is ignored");
        gl.Uniform3f(missing, 1.0f, 2.0f, 3.0f);
        CHECK(gl.GetError() == GL_NO_ERROR, "glUniform3f(-1, ...) is ignored");
        gl.Uniform4f(missing, 1.0f, 2.0f, 3.0f, 4.0f);
        CHECK(gl.GetError() == GL_NO_ERROR, "glUniform4f(-1, ...) is ignored");
        gl.Uniform1i(missing, 1);
        CHECK(gl.GetError() == GL_NO_ERROR, "glUniform1i(-1, ...) is ignored");
        gl.Uniform2i(missing, 1, 2);
        CHECK(gl.GetError() == GL_NO_ERROR, "glUniform2i(-1, ...) is ignored");
        gl.Uniform3i(missing, 1, 2, 3);
        CHECK(gl.GetError() == GL_NO_ERROR, "glUniform3i(-1, ...) is ignored");
        gl.Uniform4i(missing, 1, 2, 3, 4);
        CHECK(gl.GetError() == GL_NO_ERROR, "glUniform4i(-1, ...) is ignored");
        gl.Uniform1fv(missing, 1, values);
        CHECK(gl.GetError() == GL_NO_ERROR, "glUniform1fv(-1, ...) is ignored");
        gl.Uniform4fv(missing, 1, values);
        CHECK(gl.GetError() == GL_NO_ERROR, "glUniform4fv(-1, ...) is ignored");

        /* nothing was left behind: the next real error comes out on the very
         * first query, and only once */
        GLint ignored = -1;
        gl.GetProgramiv(0, GL_LINK_STATUS, &ignored);
        CHECK(gl.GetError() == GL_INVALID_VALUE,
              "the first glGetError() after the ignored sets reports the real GL_INVALID_VALUE");
        CHECK(gl.GetError() == GL_NO_ERROR, "and the error queue is empty again");
        LOGF("test_web_gl: an absent uniform location (-1) is ignored by every setter");
    }

    /* matrices: C is glUniformMatrix4fv(location, count, transpose, value),
     * WebGL wants (location, transpose, value) - the order used to be wrong and
     * the call threw */
    const GLint mvp = gl.GetUniformLocation(program, "mvp");
    CHECK(mvp >= 0, "glGetUniformLocation(\"mvp\") = %d", (int)mvp);
    static const GLfloat identity[16] = {
        1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1
    };
    gl.UniformMatrix4fv(mvp, 1, GL_FALSE, identity);
    CHECK(gl.GetError() == GL_NO_ERROR, "glUniformMatrix4fv(identity) is accepted");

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
    /* state queries: there is no getIntegerv()/getBooleanv()/getFloatv() on a
     * WebGL context, all three are getParameter(), and the binding queries
     * return objects that have to come back as GL names */
    {
        GLint max_texture = 0;
        gl.GetIntegerv(GL_MAX_TEXTURE_SIZE, &max_texture);
        CHECK(max_texture >= 64, "glGetIntegerv(GL_MAX_TEXTURE_SIZE) = %d", (int)max_texture);
        GLint bound_buffer = 0;
        gl.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &bound_buffer);
        CHECK(bound_buffer == (GLint)vbo, "glGetIntegerv(GL_ARRAY_BUFFER_BINDING) = %d (want %u)",
              (int)bound_buffer, (unsigned)vbo);
        GLboolean depth_mask = 0xA5;
        gl.GetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
        CHECK(depth_mask == GL_TRUE || depth_mask == GL_FALSE,
              "glGetBooleanv(GL_DEPTH_WRITEMASK) = %u", (unsigned)depth_mask);
        GLfloat line_range[2] = { 0.0f, 0.0f };
        gl.GetFloatv(GL_ALIASED_LINE_WIDTH_RANGE, line_range);
        CHECK(line_range[0] > 0.0f && line_range[1] >= line_range[0],
              "glGetFloatv(GL_ALIASED_LINE_WIDTH_RANGE) = %g..%g", line_range[0], line_range[1]);
        /* glClearDepthf/glDepthRangef are ES spellings: WebGL calls them
         * clearDepth/depthRange, and guessing the method from the C name made
         * these a no-op */
        gl.ClearDepthf(0.25f);
        gl.DepthRangef(0.1f, 0.9f);
        GLfloat depth_clear = -1.0f;
        gl.GetFloatv(GL_DEPTH_CLEAR_VALUE, &depth_clear);
        CHECK(depth_clear > 0.24f && depth_clear < 0.26f,
              "glClearDepthf(0.25) -> depth clear value %g", depth_clear);
        GLfloat depth_range[2] = { 0.0f, 0.0f };
        gl.GetFloatv(GL_DEPTH_RANGE, depth_range);
        CHECK(depth_range[0] > 0.09f && depth_range[0] < 0.11f && depth_range[1] > 0.89f && depth_range[1] < 0.91f,
              "glDepthRangef(0.1, 0.9) -> %g..%g", depth_range[0], depth_range[1]);
        gl.ClearDepthf(1.0f); /* back to the default: the FBO has no depth */
        gl.DepthRangef(0.0f, 1.0f);

        CHECK(gl.GetError() == GL_NO_ERROR, "the state queries leave no GL error behind");
    }

    /* a name has to name *the* buffer: ask once the object is realized (WebGL
     * creates the backend object on first use, so a fresh name is not "a
     * buffer" yet even in the browser) */
    CHECK(gl.IsBuffer(vbo), "glIsBuffer(name %u)", (unsigned)vbo);
    gl.VertexAttribPointer((GLuint)pos_loc, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
    gl.EnableVertexAttribArray((GLuint)pos_loc);
    gl.VertexAttribPointer((GLuint)uv_loc, 2, GL_FLOAT, GL_FALSE, 16, (const void *)(2 * sizeof(GLfloat)));
    gl.EnableVertexAttribArray((GLuint)uv_loc);
    {
        /* Some glGetVertexAttribfv parameters answer with a single number.
         * The result is a GLfloat and has to be written as one: storing the
         * integer 2 and reading it back as a float gives 2.8e-45. */
        GLfloat attrib_size = -1.0f;
        gl.GetVertexAttribfv((GLuint)pos_loc, GL_VERTEX_ATTRIB_ARRAY_SIZE, &attrib_size);
        CHECK(attrib_size > 1.9f && attrib_size < 2.1f,
              "glGetVertexAttribfv(pos, VERTEX_ATTRIB_ARRAY_SIZE) = %g (want 2)", (double)attrib_size);
    }
    {
        /* the attribute's buffer is a WebGL object: the query has to answer with
         * the name glGenBuffers handed out */
        GLint attrib_buffer = 0;
        gl.GetVertexAttribiv((GLuint)pos_loc, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &attrib_buffer);
        CHECK(attrib_buffer == (GLint)vbo,
              "glGetVertexAttribiv(GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING) = %d (want %u)",
              (int)attrib_buffer, (unsigned)vbo);
    }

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
    {
        /* the binding query answers with the texture it was given */
        GLint bound_texture = 0;
        gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &bound_texture);
        CHECK(bound_texture == (GLint)texture, "GL_TEXTURE_BINDING_2D = %d (want %u)",
              (int)bound_texture, (unsigned)texture);
    }

    /* Row alignment: GL pads rows to GL_UNPACK_ALIGNMENT (4 by default), so a
     * 1x2 RGB image is 8 bytes of memory, not 6. Sizing the upload as
     * width*height*pixelSize under-reads and WebGL rejects it. */
    {
        static const unsigned char padded_rows[8] = { 255, 0, 0, 0, 0, 255, 0, 0 };
        static const unsigned char tight_rows[6] = { 255, 0, 0, 0, 255, 0 };
        GLuint align_tex = 0;
        gl.GenTextures(1, &align_tex);
        gl.BindTexture(GL_TEXTURE_2D, align_tex);
        gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 1, 2, 0, GL_RGB, GL_UNSIGNED_BYTE, padded_rows);
        CHECK(gl.GetError() == GL_NO_ERROR, "1x2 RGB upload with the default unpack alignment (padded rows)");
        gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 1, 2, 0, GL_RGB, GL_UNSIGNED_BYTE, tight_rows);
        CHECK(gl.GetError() == GL_NO_ERROR, "1x2 RGB upload after glPixelStorei(GL_UNPACK_ALIGNMENT, 1)");
        gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        gl.BindTexture(GL_TEXTURE_2D, texture); /* back to the quad's texture */
        gl.DeleteTextures(1, &align_tex);
    }

    /* A packed 16-bit type must reach WebGL as a Uint16Array. Passing the
     * same bytes as a Uint8Array is rejected with GL_INVALID_OPERATION: WebGL
     * checks the array class, not the byte count. */
    {
        static const unsigned short rgb565[4] = { 0xF800, 0xF800, 0xF800, 0xF800 }; /* opaque red */
        GLuint packed_tex = 0;
        gl.GenTextures(1, &packed_tex);
        gl.BindTexture(GL_TEXTURE_2D, packed_tex);
        gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 2, 2, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, rgb565);
        const unsigned packed_error = gl.GetError();
        CHECK(packed_error == GL_NO_ERROR,
              "2x2 GL_UNSIGNED_SHORT_5_6_5 upload (needs a Uint16Array view): GL error 0x%04X",
              packed_error);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl.DeleteTextures(1, &packed_tex);
        gl.BindTexture(GL_TEXTURE_2D, texture);
    }

    /* --- a window surface on a GL window ------------------------------- *
     * The canvas has exactly one WebGL context, and SDL_GetWindowSurface() +
     * SDL_UpdateWindowSurface() present the app's pixels through it. Everything
     * the presenter touches - the current program, the viewport, the texture
     * and buffer bindings, the unpack alignment, the vertex attrib arrays - is
     * the app's state and has to be exactly as the app left it; and the app's
     * next GL call has to reach the app's context again, not the presenter's. */
    {
        gl.UseProgram(program);
        gl.Viewport(10, 10, 20, 20);
        gl.BindTexture(GL_TEXTURE_2D, texture);
        /* unit 1 is the app's active unit: the presenter uploads and samples on
         * unit 0, so both the active unit and unit 0 have to come back */
        gl.ActiveTexture(GL_TEXTURE1);
        gl.BindTexture(GL_TEXTURE_2D, texture);
        gl.BindBuffer(GL_ARRAY_BUFFER, vbo);
        {
            GLint unit = -1;
            gl.GetIntegerv(GL_ACTIVE_TEXTURE, &unit);
            CHECK(unit == GL_TEXTURE1, "glActiveTexture(GL_TEXTURE1) took effect (%d)", (int)unit);
        }
        gl.EnableVertexAttribArray((GLuint)pos_loc);
        gl.VertexAttribPointer((GLuint)pos_loc, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
        gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);

        SDL_Surface *surface = SDL_GetWindowSurface(window);
        CHECK(surface != NULL, "SDL_GetWindowSurface on a GL window: %s", SDL_GetError());
        if (surface) {
            gl.PixelStorei(GL_UNPACK_ROW_LENGTH, surface->w + 4);
            gl.PixelStorei(GL_UNPACK_SKIP_ROWS, 1);
            gl.PixelStorei(GL_UNPACK_SKIP_PIXELS, 1);
            gl.PixelStorei(GL_UNPACK_IMAGE_HEIGHT, surface->h + 4);
            gl.PixelStorei(GL_UNPACK_SKIP_IMAGES, 1);
            CHECK(SDL_FillSurfaceRect(surface, NULL, SDL_MapSurfaceRGBA(surface, 255, 0, 255, 255)),
                  "fill the window surface with magenta");
            CHECK(SDL_UpdateWindowSurface(window), "SDL_UpdateWindowSurface: %s", SDL_GetError());
            /* the second present is the one that reuses the presenter's program,
             * buffer and texture instead of creating them */
            CHECK(SDL_UpdateWindowSurface(window), "a second SDL_UpdateWindowSurface: %s", SDL_GetError());
        }

        GLint current_program = -1, bound_texture = -1, bound_buffer = -1, unpack = -1, attrib_enabled = -1;
        GLint unpack_row_length = -1, unpack_skip_rows = -1, unpack_skip_pixels = -1;
        GLint unpack_image_height = -1, unpack_skip_images = -1;
        GLint active_texture = -1, unit0_texture = -1;
        GLint viewport[4] = { -1, -1, -1, -1 };
        gl.GetIntegerv(GL_CURRENT_PROGRAM, &current_program);
        gl.GetIntegerv(GL_ACTIVE_TEXTURE, &active_texture);
        gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &bound_texture); /* the active unit's */
        gl.ActiveTexture(GL_TEXTURE0);
        gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &unit0_texture); /* what the presenter used */
        gl.ActiveTexture(GL_TEXTURE1);                         /* the app's again */
        gl.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &bound_buffer);
        gl.GetIntegerv(GL_UNPACK_ALIGNMENT, &unpack);
        gl.GetIntegerv(GL_UNPACK_ROW_LENGTH, &unpack_row_length);
        gl.GetIntegerv(GL_UNPACK_SKIP_ROWS, &unpack_skip_rows);
        gl.GetIntegerv(GL_UNPACK_SKIP_PIXELS, &unpack_skip_pixels);
        gl.GetIntegerv(GL_UNPACK_IMAGE_HEIGHT, &unpack_image_height);
        gl.GetIntegerv(GL_UNPACK_SKIP_IMAGES, &unpack_skip_images);
        gl.GetIntegerv(GL_VIEWPORT, viewport);
        gl.GetVertexAttribiv((GLuint)pos_loc, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &attrib_enabled);

        CHECK(current_program == (GLint)program,
              "the app's program is still current after a present (%d, want %u)",
              (int)current_program, (unsigned)program);
        CHECK(viewport[0] == 10 && viewport[1] == 10 && viewport[2] == 20 && viewport[3] == 20,
              "the app's viewport survives a present (%d,%d %dx%d, want 10,10 20x20)",
              (int)viewport[0], (int)viewport[1], (int)viewport[2], (int)viewport[3]);
        CHECK(active_texture == GL_TEXTURE1,
              "the app's active texture unit survives a present (0x%04X, want GL_TEXTURE1)",
              (unsigned)active_texture);
        CHECK(bound_texture == (GLint)texture,
              "the app's texture binding survives a present (%d, want %u)",
              (int)bound_texture, (unsigned)texture);
        CHECK(unit0_texture == (GLint)texture,
              "the binding on texture unit 0 - which the presenter used - is the app's again (%d, want %u)",
              (int)unit0_texture, (unsigned)texture);
        CHECK(bound_buffer == (GLint)vbo,
              "the app's ARRAY_BUFFER binding survives a present (%d, want %u)",
              (int)bound_buffer, (unsigned)vbo);
        CHECK(unpack == 1, "the app's unpack alignment survives a present (%d, want 1)", (int)unpack);
        if (surface) {
            CHECK(unpack_row_length == surface->w + 4 && unpack_skip_rows == 1 && unpack_skip_pixels == 1 &&
                      unpack_image_height == surface->h + 4 && unpack_skip_images == 1,
                  "the present preserves WebGL2 unpack row/image layout state "
                  "(row=%d rows=%d pixels=%d image=%d images=%d)",
                  (int)unpack_row_length, (int)unpack_skip_rows, (int)unpack_skip_pixels,
                  (int)unpack_image_height, (int)unpack_skip_images);
        }
        CHECK(attrib_enabled == 1,
              "the app's enabled vertex attrib array is still enabled after a present (%d)",
              (int)attrib_enabled);
        CHECK(gl.GetError() == GL_NO_ERROR,
              "the GL calls after a present reach the app's context and raise nothing");
        gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        gl.PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        gl.PixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        gl.PixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        gl.PixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);
        gl.PixelStorei(GL_UNPACK_SKIP_IMAGES, 0);

        /* The blit is a full-screen quad, so the app's own enables and masks
         * must not cut it: paint the frame black, then present with a one-pixel
         * scissor box, a colour mask that writes nothing and a depth test that
         * rejects every fragment. Nothing of that may reach the presented
         * frame - it is the app's state, left exactly where the app put it. */
        gl.ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        gl.Clear(GL_COLOR_BUFFER_BIT); /* wipes the earlier present */
        gl.Enable(GL_SCISSOR_TEST);
        gl.Scissor(0, 0, 1, 1);
        gl.ColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        gl.Enable(GL_DEPTH_TEST);
        gl.DepthFunc(GL_NEVER);
        CHECK(SDL_UpdateWindowSurface(window), "a present with the app's enables on: %s", SDL_GetError());
        {
            int win_w = 0, win_h = 0;
            SDL_GetWindowSize(window, &win_w, &win_h);
            unsigned char presented[4] = { 9, 9, 9, 9 };
            gl.ReadPixels(win_w / 2, win_h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, presented);
            CHECK(presented[0] > 200 && presented[1] < 60 && presented[2] > 200,
                  "the surface reaches the canvas despite the app's scissor box, colour mask and depth test "
                  "(%u,%u,%u)",
                  (unsigned)presented[0], (unsigned)presented[1], (unsigned)presented[2]);
        }
        gl.Disable(GL_SCISSOR_TEST);
        gl.Disable(GL_DEPTH_TEST);
        gl.DepthFunc(GL_LESS); /* back to the default */
        gl.ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        gl.ActiveTexture(GL_TEXTURE0); /* back to the unit the rest of the test uses */
        LOGF("test_web_gl: presenting a window surface leaves the app's GL state alone");
    }

    /* GL keeps every string it hands out valid for the life of the context:
     * querying one must not overwrite another (all four used to live in one
     * static buffer, so GL_VERSION ended up holding the vendor string). */
    {
        const char *version = (const char *)gl.GetString(GL_VERSION);
        const char *renderer = (const char *)gl.GetString(GL_RENDERER);
        const char *vendor = (const char *)gl.GetString(GL_VENDOR);
        CHECK(version && renderer && vendor, "glGetString answers");
        if (version && renderer && vendor) {
            CHECK(strstr(version, "WebGL") != NULL,
                  "GL_VERSION still reads as a version after RENDERER and VENDOR were queried ('%s')",
                  version);
            CHECK(version != renderer && renderer != vendor && version != vendor,
                  "GL_VERSION/GL_RENDERER/GL_VENDOR are three separate strings");
            const char *version_again = (const char *)gl.GetString(GL_VERSION);
            CHECK(version_again && strcmp(version_again, version) == 0,
                  "re-querying GL_VERSION reads the same string ('%s' vs '%s')",
                  version_again ? version_again : "(null)", version);
        }
    }

    /* GL strings belong to the context that returned them: creating (or
     * destroying) a second context must not move or change them. One shared
     * slot per name was reused across contexts, so the pointer an app kept
     * from context A's glGetString(GL_VERSION) came back holding context B's
     * vendor string. */
    {
        const char *a_version = (const char *)gl.GetString(GL_VERSION);
        char a_copy[256] = { 0 };
        if (a_version) {
            SDL_strlcpy(a_copy, a_version, sizeof(a_copy));
        }
        CHECK(strstr(a_copy, "WebGL") != NULL, "the first context's version before the second one exists ('%s')", a_copy);

        SDL_Window *other_window = SDL_CreateWindow("second context", 32, 32, SDL_WINDOW_OPENGL);
        SDL_GLContext other_context = other_window ? SDL_GL_CreateContext(other_window) : NULL;
        CHECK(other_context != NULL, "a second WebGL context: %s", SDL_GetError());
        if (other_context) {
            SDL_GL_MakeCurrent(other_window, other_context);
            const char *b_version = (const char *)gl.GetString(GL_VERSION);
            const char *b_vendor = (const char *)gl.GetString(GL_VENDOR);
            CHECK(b_version && strstr(b_version, "WebGL") != NULL, "the second context's version");
            CHECK(b_vendor != NULL, "the second context's vendor");
            CHECK(b_version != a_version && b_vendor != a_version,
                  "the second context does not reuse the first one's string storage");
            CHECK(a_version && strcmp(a_version, a_copy) == 0,
                  "the first context's GL_VERSION still reads '%s' after a second context queried its own "
                  "(it reads '%s')", a_copy, a_version ? a_version : "(null)");

            /* and destroying it again must leave A alone too */
            SDL_GL_MakeCurrent(window, context);
            SDL_GL_DestroyContext(other_context);
            CHECK(a_version && strcmp(a_version, a_copy) == 0,
                  "the first context's GL_VERSION survives the second context being destroyed ('%s')",
                  a_version ? a_version : "(null)");
        }
        if (other_window) {
            SDL_DestroyWindow(other_window);
        }
        SDL_GL_MakeCurrent(window, context);
    }

    /* --- GL strings are released with their window -----------------------
     * glGetString() results live as long as the context, so they have to be
     * copied out of WebGL and cached - one slot per (context, name). A window
     * destroyed without SDL_GL_DestroyContext() (the common case: the app just
     * closes it) drops the context, and the slots it owned have to go with it;
     * otherwise every create/destroy cycle keeps a handful of blocks alive.
     * Counting allocators are the only way to see that from inside the app. */
    {
        SDL_SetMemoryFunctions(count_malloc, count_calloc, count_realloc, count_free);

        /* one warm-up cycle: the first window after SDL_Init() grows tables
         * that stay (event queue, the window list), and those are not leaks */
        for (int i = 0; i < 2; i++) {
            SDL_Window *cycle_window = SDL_CreateWindow("gl strings cycle", 64, 64, SDL_WINDOW_OPENGL);
            SDL_GLContext cycle_context = cycle_window ? SDL_GL_CreateContext(cycle_window) : NULL;
            if (cycle_window && cycle_context) {
                SDL_GL_MakeCurrent(cycle_window, cycle_context);
                gl.GetString(GL_VERSION);
                gl.GetString(GL_VENDOR);
                gl.GetString(GL_RENDERER);
                SDL_GL_MakeCurrent(window, context);
            }
            if (cycle_window) {
                SDL_DestroyWindow(cycle_window); /* no SDL_GL_DestroyContext() */
            }
        }

        const int before = live_blocks;
        const int cycles = 6;
        for (int i = 0; i < cycles; i++) {
            SDL_Window *cycle_window = SDL_CreateWindow("gl strings cycle", 64, 64, SDL_WINDOW_OPENGL);
            SDL_GLContext cycle_context = cycle_window ? SDL_GL_CreateContext(cycle_window) : NULL;
            CHECK(cycle_window && cycle_context, "window/context %d of the create-destroy cycle", i);
            if (cycle_window && cycle_context) {
                SDL_GL_MakeCurrent(cycle_window, cycle_context);
                gl.GetString(GL_VERSION);
                gl.GetString(GL_VENDOR);
                gl.GetString(GL_RENDERER);
                SDL_GL_MakeCurrent(window, context);
            }
            if (cycle_window) {
                SDL_DestroyWindow(cycle_window); /* no SDL_GL_DestroyContext() */
            }
        }
        const int after = live_blocks;
        CHECK(after <= before,
              "%d windows destroyed without SDL_GL_DestroyContext() must not keep their GL strings "
              "(%d -> %d live blocks)",
              cycles, before, after);

        /* and the strings of the context that is still alive are untouched by
         * all of that */
        const char *still = (const char *)gl.GetString(GL_VERSION);
        CHECK(still && strstr(still, "WebGL") != NULL, "the remaining context's GL_VERSION is intact");

        SDL_malloc_func original_malloc;
        SDL_calloc_func original_calloc;
        SDL_realloc_func original_realloc;
        SDL_free_func original_free;
        SDL_GetOriginalMemoryFunctions(&original_malloc, &original_calloc, &original_realloc, &original_free);
        SDL_SetMemoryFunctions(original_malloc, original_calloc, original_realloc, original_free);
    }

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
    {
        /* GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME answers with the attached
         * object: the C side must get the renderbuffer's name back */
        GLint attached_object = 0;
        gl.GetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                               GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &attached_object);
        CHECK(attached_object == (GLint)rbo,
              "GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME = %d (want the renderbuffer %u)",
              (int)attached_object, (unsigned)rbo);
    }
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

        /* Read-back shares the sizing rule. WebGL1 only reads back
         * RGBA/UNSIGNED_BYTE, where a row is always 4-byte clean, so what is
         * testable here is that an odd width still sizes the view correctly. */
        unsigned char wide[3 * 2 * 4];
        memset(wide, 0xAA, sizeof(wide));
        gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
        gl.ReadPixels(0, 0, 3, 2, GL_RGBA, GL_UNSIGNED_BYTE, wide);
        CHECK(gl.GetError() == GL_NO_ERROR, "3x2 RGBA read-back with the default pack alignment");
        CHECK(wide[0] > 200, "read-back row 0 red = %u", (unsigned)wide[0]);
        CHECK(wide[3 * 4] > 200, "read-back row 1 red = %u", (unsigned)wide[3 * 4]);

        unsigned char skipped_readback[52];
        memset(skipped_readback, 0xAA, sizeof(skipped_readback));
        gl.PixelStorei(GL_PACK_ROW_LENGTH, 4);
        gl.PixelStorei(GL_PACK_SKIP_ROWS, 1);
        gl.PixelStorei(GL_PACK_SKIP_PIXELS, 1);
        gl.ReadPixels(0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, skipped_readback);
        CHECK(gl.GetError() == GL_NO_ERROR, "read-back honors pack row length and skips");
        CHECK(skipped_readback[0] == 0xAA && skipped_readback[19] == 0xAA,
              "pack skips leave the leading memory untouched");
        CHECK(skipped_readback[20] > 200 && skipped_readback[36] > 200,
              "pack layout writes pixels at the requested row offsets (%u, %u)",
              (unsigned)skipped_readback[20], (unsigned)skipped_readback[36]);
        gl.PixelStorei(GL_PACK_ROW_LENGTH, 0);
        gl.PixelStorei(GL_PACK_SKIP_ROWS, 0);
        gl.PixelStorei(GL_PACK_SKIP_PIXELS, 0);
    }

    gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
    gl.BindRenderbuffer(GL_RENDERBUFFER, 0);

    /* --- deferred deletion ---------------------------------------------
     * GL does not destroy a shader or a program at glDelete* time: an attached
     * shader and the current program stay alive (Chromium keeps answering true
     * to isShader()/isProgram() and renders with them), so their names have to
     * keep working until the object is really gone. Releasing the name at
     * delete time turned every later call with it into a silent no-op. */
    gl.DeleteShader(vsh);
    gl.DeleteShader(fsh);
    CHECK(gl.IsShader(vsh) && gl.IsShader(fsh),
          "a deleted-but-attached shader is still alive (isShader %d/%d)",
          (int)gl.IsShader(vsh), (int)gl.IsShader(fsh));
    {
        GLuint still[4] = { 0, 0, 0, 0 };
        GLsizei count = 0;
        gl.GetAttachedShaders(program, 4, &count, still);
        CHECK(count == 2, "the program still lists its deleted shaders (%d)", (int)count);
        bool seen_v = false, seen_f = false;
        for (GLsizei i = 0; i < count; i++) {
            CHECK(gl.IsShader(still[i]), "attached name %u still resolves", (unsigned)still[i]);
            seen_v |= still[i] == vsh;
            seen_f |= still[i] == fsh;
        }
        CHECK(seen_v && seen_f, "the deleted shaders keep the names they were created with");
    }

    /* and the program renders with them */
    gl.Clear(GL_COLOR_BUFFER_BIT);
    gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    {
        unsigned char after_delete[4 * 4];
        memset(after_delete, 0, sizeof(after_delete));
        gl.ReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, after_delete);
        CHECK(after_delete[0] > 200, "the program still renders after its shaders were deleted (red = %u)",
              (unsigned)after_delete[0]);
    }

    /* detaching them is what completes the deletion */
    gl.DetachShader(program, vsh);
    gl.DetachShader(program, fsh);
    CHECK(!gl.IsShader(vsh) && !gl.IsShader(fsh),
          "detaching completes the deletion (isShader %d/%d)",
          (int)gl.IsShader(vsh), (int)gl.IsShader(fsh));

    /* a deleted program that is still current lives on, and so do draws */
    gl.DeleteProgram(program);
    CHECK(gl.IsProgram(program), "a deleted-but-current program is still alive (isProgram %d)",
          (int)gl.IsProgram(program));
    gl.Clear(GL_COLOR_BUFFER_BIT);
    gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    {
        unsigned char after_program_delete[4 * 4];
        memset(after_program_delete, 0, sizeof(after_program_delete));
        gl.ReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, after_program_delete);
        CHECK(after_program_delete[0] > 200,
              "the deleted program still renders while it is current (red = %u)",
              (unsigned)after_program_delete[0]);
    }
    gl.UseProgram(0); /* nothing is current any more: the deletion completes */
    CHECK(!gl.IsProgram(program), "binding another program completes the deletion (isProgram %d)",
          (int)gl.IsProgram(program));

    /* --- deletes that do drop the name ---------------------------------- */
    gl.DeleteBuffers(1, &vbo);
    /* A zero or stale object name is GL_INVALID_VALUE and the call does
     * nothing (GL 2.0, "Errors"). Handing the null to WebGL instead throws
     * "parameter 1 is not of type 'WebGLProgram'", which killed the whole
     * module - the page just stopped. */
    {
        GLint status = -1;
        gl.GetProgramiv(0, GL_LINK_STATUS, &status);
        unsigned error = gl.GetError();
        CHECK(error == GL_INVALID_VALUE,
              "glGetProgramiv(0) reports GL_INVALID_VALUE: 0x%04X", error);
        CHECK(status == -1, "glGetProgramiv(0) writes nothing (%d)", (int)status);

        GLsizei count = -1;
        GLuint names[2] = { 0, 0 };
        gl.GetAttachedShaders(0, 2, &count, names);
        error = gl.GetError();
        CHECK(error == GL_INVALID_VALUE, "glGetAttachedShaders(0) reports GL_INVALID_VALUE: 0x%04X", error);

        CHECK(gl.GetUniformLocation(0, "u") == -1, "glGetUniformLocation(0) is -1");
        error = gl.GetError();
        CHECK(error == GL_INVALID_VALUE, "glGetUniformLocation(0) reports GL_INVALID_VALUE: 0x%04X", error);

        /* a name that used to be a shader and is gone now */
        gl.GetShaderiv(vsh, GL_COMPILE_STATUS, &status);
        error = gl.GetError();
        CHECK(error == GL_INVALID_VALUE,
              "glGetShaderiv(<deleted %u>) reports GL_INVALID_VALUE: 0x%04X", (unsigned)vsh, error);

        /* glIs* is the exception: a name that names nothing is simply false,
         * and glDelete* ignores it */
        CHECK(!gl.IsProgram(0) && !gl.IsShader(0), "glIsProgram(0)/glIsShader(0) are false");
        gl.DeleteShader(vsh);
        CHECK(gl.GetError() == GL_NO_ERROR, "glDeleteShader of a stale name is a no-op");
        LOGF("test_web_gl: stale object names answer GL_INVALID_VALUE and keep the module alive");
    }

    CHECK(!gl.IsBuffer(vbo), "deleted buffer %u still answers glIsBuffer", (unsigned)vbo);
    gl.DeleteTextures(1, &texture);
    CHECK(!gl.IsTexture(texture), "deleted texture %u still answers glIsTexture", (unsigned)texture);
    gl.DeleteFramebuffers(1, &fbo);
    gl.DeleteRenderbuffers(1, &rbo);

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
