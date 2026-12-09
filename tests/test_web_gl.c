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
#include <stdint.h>

/* The handful of GLES2/WebGL1 constants and types this test needs. Apps get
 * them from their own GL headers; the web build links no GL, so the entry
 * points come from SDL_GL_GetProcAddress() and these keep the test
 * self-contained. */
typedef unsigned int GLenum;
typedef unsigned int GLbitfield;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef int GLintptr;
typedef int GLsizeiptr;
typedef float GLfloat;
typedef unsigned char GLboolean;
typedef char GLchar;
typedef int64_t GLint64;
typedef uint64_t GLuint64;
typedef void *GLsync;

#define GL_FALSE 0
#define GL_TRUE 1
#define GL_TRIANGLES 0x0004
#define GL_UNSIGNED_BYTE 0x1401
#define GL_FLOAT 0x1406
#define GL_TRIANGLE_STRIP 0x0005
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_3D 0x806F
#define GL_RGBA8 0x8058
#define GL_RGB8 0x8051
#define GL_R8I 0x8231
#define GL_R16I 0x8233
#define GL_R32I 0x8235
#define GL_R16F 0x822D
#define GL_RED_INTEGER 0x8D94
#define GL_RED 0x1903
#define GL_BYTE 0x1400
#define GL_SHORT 0x1402
#define GL_UNSIGNED_SHORT 0x1403
#define GL_INT 0x1404
#define GL_HALF_FLOAT 0x140B
#define GL_PIXEL_PACK_BUFFER 0x88EB
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#define GL_COPY_READ_BUFFER 0x8F36
#define GL_COPY_WRITE_BUFFER 0x8F37
#define GL_STREAM_READ 0x88E1
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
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
#define GL_MAP_READ_BIT 0x0001
#define GL_MAP_WRITE_BIT 0x0002
#define GL_MAP_INVALIDATE_RANGE_BIT 0x0004
#define GL_MAP_FLUSH_EXPLICIT_BIT 0x0010
#define GL_BUFFER_MAP_POINTER 0x88BD
#define GL_BUFFER_MAPPED 0x88BC
#define GL_BUFFER_ACCESS_FLAGS 0x911F
#define GL_BUFFER_MAP_LENGTH 0x9120
#define GL_BUFFER_MAP_OFFSET 0x9121
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_ACTIVE_UNIFORMS 0x8B86
#define GL_ACTIVE_ATTRIBUTES 0x8B89
#define GL_UNIFORM_BUFFER 0x8A11
#define GL_UNIFORM_BLOCK_INDEX 0x8A3A
#define GL_UNIFORM_BLOCK_DATA_SIZE 0x8A40
#define GL_UNIFORM_BUFFER_START 0x8A29
#define GL_UNIFORM_BUFFER_SIZE 0x8A2A
#define GL_UNIFORM_BUFFER_BINDING 0x8A28
#define GL_MAX_UNIFORM_BLOCK_SIZE 0x8A30
#define GL_INVALID_INDEX 0xFFFFFFFFu
#define GL_INFO_LOG_LENGTH 0x8B84
#define GL_ATTACHED_SHADERS 0x8B85
#define GL_BUFFER_SIZE 0x8764
#define GL_FRAMEBUFFER 0x8D40
#define GL_RENDERBUFFER 0x8D41
#define GL_SAMPLES 0x80A9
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
#define GL_VERTEX_ATTRIB_ARRAY_INTEGER 0x88FD
#define GL_CURRENT_VERTEX_ATTRIB 0x8626
#define GL_DEPTH_CLEAR_VALUE 0x0B73
#define GL_DEPTH_RANGE 0x0B70
#define GL_UNSIGNED_SHORT_5_6_5 0x8363
#define GL_VERTEX_ATTRIB_ARRAY_SIZE 0x8623
#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_EXTENSIONS 0x1F03
#define GL_NUM_EXTENSIONS 0x821D
#define GL_TRANSFORM_FEEDBACK 0x8E22
#define GL_TRANSFORM_FEEDBACK_BUFFER 0x8C8E
#define GL_INTERLEAVED_ATTRIBS 0x8C8C
#define GL_RASTERIZER_DISCARD 0x8C89
#define GL_QUERY_RESULT 0x8866
#define GL_QUERY_RESULT_AVAILABLE 0x8867
#define GL_CURRENT_QUERY 0x8865
#define GL_ANY_SAMPLES_PASSED 0x8C2F
#define GL_SAMPLER_BINDING 0x8919
#define GL_SYNC_GPU_COMMANDS_COMPLETE 0x9117
#define GL_SYNC_FLUSH_COMMANDS_BIT 0x00000001
#define GL_SYNC_STATUS 0x9114
#define GL_SIGNALED 0x9119
#define GL_UNSIGNALED 0x9118
#define GL_TIMEOUT_EXPIRED 0x911B
#define GL_ALREADY_SIGNALED 0x911A
#define GL_CONDITION_SATISFIED 0x911C
#define GL_INVALID_ENUM 0x0500
#define GL_INVALID_VALUE 0x0501
#define GL_INVALID_OPERATION 0x0502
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
typedef void (*PFN_glGetBufferParameteri64v)(GLenum, GLenum, GLint64 *);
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
typedef void (*PFN_glDisableVertexAttribArray)(GLuint);
typedef void (*PFN_glVertexAttribIPointer)(GLuint, GLint, GLenum, GLsizei, const void *);
typedef void (*PFN_glVertexAttribI4i)(GLuint, GLint, GLint, GLint, GLint);
typedef void (*PFN_glVertexAttribI4iv)(GLuint, const GLint *);
typedef void (*PFN_glVertexAttribI4ui)(GLuint, GLuint, GLuint, GLuint, GLuint);
typedef void (*PFN_glVertexAttribI4uiv)(GLuint, const GLuint *);
typedef void (*PFN_glGetVertexAttribIiv)(GLuint, GLenum, GLint *);
typedef void (*PFN_glGetVertexAttribIuiv)(GLuint, GLenum, GLuint *);
typedef void (*PFN_glDrawArrays)(GLenum, GLint, GLsizei);
typedef const unsigned char *(*PFN_glGetString)(GLenum);
typedef const unsigned char *(*PFN_glGetStringi)(GLenum, GLuint);
typedef void (*PFN_glGenQueries)(GLsizei, GLuint *);
typedef void (*PFN_glDeleteQueries)(GLsizei, const GLuint *);
typedef GLboolean (*PFN_glIsQuery)(GLuint);
typedef void (*PFN_glBeginQuery)(GLenum, GLuint);
typedef void (*PFN_glEndQuery)(GLenum);
typedef void (*PFN_glGetQueryiv)(GLenum, GLenum, GLint *);
typedef void (*PFN_glGetQueryObjectuiv)(GLuint, GLenum, GLuint *);
typedef void (*PFN_glGenSamplers)(GLsizei, GLuint *);
typedef void (*PFN_glDeleteSamplers)(GLsizei, const GLuint *);
typedef GLboolean (*PFN_glIsSampler)(GLuint);
typedef void (*PFN_glBindSampler)(GLuint, GLuint);
typedef void (*PFN_glSamplerParameteri)(GLuint, GLenum, GLint);
typedef void (*PFN_glGetSamplerParameteriv)(GLuint, GLenum, GLint *);
typedef void (*PFN_glGenTransformFeedbacks)(GLsizei, GLuint *);
typedef void (*PFN_glDeleteTransformFeedbacks)(GLsizei, const GLuint *);
typedef GLboolean (*PFN_glIsTransformFeedback)(GLuint);
typedef void (*PFN_glBindTransformFeedback)(GLenum, GLuint);
typedef GLsync (*PFN_glFenceSync)(GLenum, GLbitfield);
typedef GLboolean (*PFN_glIsSync)(GLsync);
typedef void (*PFN_glDeleteSync)(GLsync);
typedef GLenum (*PFN_glClientWaitSync)(GLsync, GLbitfield, GLuint64);
typedef void (*PFN_glWaitSync)(GLsync, GLbitfield, GLuint64);
typedef void (*PFN_glGetSynciv)(GLsync, GLenum, GLsizei, GLsizei *, GLint *);
typedef void (*PFN_glFinish)(void);
typedef void *(*PFN_glMapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
typedef GLboolean (*PFN_glUnmapBuffer)(GLenum);
typedef void (*PFN_glFlushMappedBufferRange)(GLenum, GLintptr, GLsizeiptr);
typedef void (*PFN_glGetBufferSubData)(GLenum, GLintptr, GLsizeiptr, void *);
typedef void (*PFN_glGetBufferPointerv)(GLenum, GLenum, void **);
typedef void (*PFN_glUniformMatrix2x3fv)(GLint, GLsizei, GLboolean, const GLfloat *);
typedef void (*PFN_glGetActiveAttrib)(GLuint, GLuint, GLsizei, GLsizei *, GLint *, GLenum *, GLchar *);
typedef void (*PFN_glGetActiveUniform)(GLuint, GLuint, GLsizei, GLsizei *, GLint *, GLenum *, GLchar *);
typedef void (*PFN_glTransformFeedbackVaryings)(GLuint, GLsizei, const GLchar *const *, GLenum);
typedef void (*PFN_glGetTransformFeedbackVarying)(GLuint, GLuint, GLsizei, GLsizei *, GLsizei *, GLenum *, GLchar *);
typedef void (*PFN_glBeginTransformFeedback)(GLenum);
typedef void (*PFN_glEndTransformFeedback)(void);
typedef void (*PFN_glPauseTransformFeedback)(void);
typedef void (*PFN_glResumeTransformFeedback)(void);
typedef void (*PFN_glBindBufferBase)(GLenum, GLuint, GLuint);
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
        "in vec2 p; in vec2 uv; out vec2 vuv; uniform mat4 mvp; uniform mat2x3 rect;"
        "layout(std140) uniform Params { vec4 blockOffset; };"
        "void main() { vuv = uv; vec3 shift = rect * p; "
        "gl_Position = mvp * vec4(p, 0.0, 1.0) + vec4(shift, 0.0) + blockOffset; }";
    static const char *fs =
        "#version 300 es\n"
        "precision mediump float; in vec2 vuv; out vec4 fragColor; uniform sampler2D t;"
        "uniform float tint; uniform uint ucount; uniform uvec4 ucolors;"
        "void main() { fragColor = texture(t, vuv) * tint + vec4(float(ucount) * 0.000001) "
        "+ vec4(ucolors) * 0.000000001; }";

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        LOGF("FAIL: SDL_Init: %s", SDL_GetError());
        return 1;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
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

    /* The ES 3.0 request has to be what the driver reports back: an example
     * that decides its shader version from SDL_GL_GetAttribute() must see ES 3,
     * and a context that silently came back as ES 2 would make the whole test
     * below meaningless. */
    {
        int major = -1, minor = -1, profile = -1;
        CHECK(SDL_GL_GetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, &major) &&
                  SDL_GL_GetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, &minor),
              "GL_CONTEXT version is reported for an ES3 context");
        CHECK(major == 3 && minor == 0, "the context really is ES 3.0 (%d.%d)", major, minor);
        CHECK(SDL_GL_GetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, &profile) &&
                  profile == SDL_GL_CONTEXT_PROFILE_ES,
              "its profile is ES (%d)", profile);
    }

    GL gl;
    SDL_zero(gl);
    if (!resolve_gl(&gl)) {
        LOGF("test_web_gl: FAIL (%d checks)", failures);
        return 1;
    }

    const char *version = (const char *)gl.GetString(0x1F02 /* GL_VERSION */);
    CHECK(version && SDL_strncmp(version, "OpenGL ES 3.0", 13) == 0,
          "WebGL2 context did not expose an OpenGL ES 3.0 version string: %s", version ? version : "(null)");
    {
        typedef void (*PFNDrawingBufferStorage)(GLenum, GLsizei, GLsizei);
        typedef GLboolean (*PFNIsContextLost)(void);
        PFNIsContextLost is_context_lost =
            (PFNIsContextLost)SDL_GL_GetProcAddress("glIsContextLost");
        CHECK(is_context_lost != NULL, "WebGL context-loss query bridge is present");
        if (is_context_lost) {
            CHECK(!is_context_lost(), "a newly created WebGL2 context is not lost");
        }
        PFNDrawingBufferStorage drawing_buffer_storage =
            (PFNDrawingBufferStorage)SDL_GL_GetProcAddress("glDrawingBufferStorage");
        CHECK(drawing_buffer_storage != NULL, "WebGL drawingBufferStorage bridge is present");
        if (drawing_buffer_storage) {
            int drawable_width = 0, drawable_height = 0;
            SDL_GetWindowSizeInPixels(window, &drawable_width, &drawable_height);
            drawing_buffer_storage(GL_RGBA8, drawable_width, drawable_height);
            CHECK(gl.GetError() == GL_NO_ERROR,
                  "WebGL drawingBufferStorage accepts RGBA8 for the alpha context");
        }
    }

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

#define LOAD_GL(name, type) type p##name = (type)SDL_GL_GetProcAddress("gl" #name)
    LOAD_GL(GenQueries, PFN_glGenQueries);
    LOAD_GL(DeleteQueries, PFN_glDeleteQueries);
    LOAD_GL(IsQuery, PFN_glIsQuery);
    LOAD_GL(BeginQuery, PFN_glBeginQuery);
    LOAD_GL(EndQuery, PFN_glEndQuery);
    LOAD_GL(GetQueryiv, PFN_glGetQueryiv);
    LOAD_GL(GetQueryObjectuiv, PFN_glGetQueryObjectuiv);
    LOAD_GL(GenSamplers, PFN_glGenSamplers);
    LOAD_GL(DeleteSamplers, PFN_glDeleteSamplers);
    LOAD_GL(IsSampler, PFN_glIsSampler);
    LOAD_GL(BindSampler, PFN_glBindSampler);
    LOAD_GL(SamplerParameteri, PFN_glSamplerParameteri);
    LOAD_GL(GetSamplerParameteriv, PFN_glGetSamplerParameteriv);
    LOAD_GL(GenTransformFeedbacks, PFN_glGenTransformFeedbacks);
    LOAD_GL(DeleteTransformFeedbacks, PFN_glDeleteTransformFeedbacks);
    LOAD_GL(IsTransformFeedback, PFN_glIsTransformFeedback);
    LOAD_GL(BindTransformFeedback, PFN_glBindTransformFeedback);
    LOAD_GL(FenceSync, PFN_glFenceSync);
    LOAD_GL(IsSync, PFN_glIsSync);
    LOAD_GL(DeleteSync, PFN_glDeleteSync);
    LOAD_GL(ClientWaitSync, PFN_glClientWaitSync);
    LOAD_GL(WaitSync, PFN_glWaitSync);
    LOAD_GL(GetSynciv, PFN_glGetSynciv);
    LOAD_GL(Finish, PFN_glFinish);
    CHECK(pGenQueries && pDeleteQueries && pIsQuery && pBeginQuery && pEndQuery && pGetQueryiv &&
              pGetQueryObjectuiv && pGenSamplers && pDeleteSamplers && pIsSampler && pBindSampler &&
              pSamplerParameteri && pGetSamplerParameteriv && pGenTransformFeedbacks &&
              pDeleteTransformFeedbacks && pIsTransformFeedback && pBindTransformFeedback && pFenceSync &&
              pIsSync && pDeleteSync && pClientWaitSync && pWaitSync && pGetSynciv && pFinish,
          "query, sampler, transform-feedback and sync entry points are available");
    if (pGenQueries && pDeleteQueries && pIsQuery && pBeginQuery && pEndQuery && pGetQueryiv &&
        pGetQueryObjectuiv && pGenSamplers && pDeleteSamplers && pIsSampler && pBindSampler &&
        pSamplerParameteri && pGetSamplerParameteriv && pGenTransformFeedbacks && pDeleteTransformFeedbacks &&
        pIsTransformFeedback && pBindTransformFeedback && pFenceSync && pIsSync && pDeleteSync &&
        pClientWaitSync && pWaitSync && pGetSynciv && pFinish) {
        GLuint query = 0;
        pGenQueries(1, &query);
        CHECK(query != 0, "query object name %u is allocated", (unsigned)query);
        pBeginQuery(GL_ANY_SAMPLES_PASSED, query);
        CHECK(pIsQuery(query), "begun query is recognized as a query object");
        GLint active_query = 0;
        pGetQueryiv(GL_ANY_SAMPLES_PASSED, GL_CURRENT_QUERY, &active_query);
        CHECK(active_query == (GLint)query, "GL_CURRENT_QUERY returns its GL name");
        gl.Clear(GL_COLOR_BUFFER_BIT);
        pEndQuery(GL_ANY_SAMPLES_PASSED);
        pFinish();
        GLuint available = 0, query_result = 0;
        pGetQueryObjectuiv(query, GL_QUERY_RESULT_AVAILABLE, &available);
        CHECK(available <= 1, "GL_QUERY_RESULT_AVAILABLE is boolean (%u)", available);
        if (available) {
            pGetQueryObjectuiv(query, GL_QUERY_RESULT, &query_result);
        }
        CHECK(gl.GetError() == GL_NO_ERROR, "query object lifecycle has no GL error");
        pDeleteQueries(1, &query);
        CHECK(!pIsQuery(query), "deleted query is no longer live");

        GLuint sampler = 0;
        pGenSamplers(1, &sampler);
        pBindSampler(0, sampler);
        pSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        typedef void (*PFNSamplerParameterf)(GLuint, GLenum, GLfloat);
        typedef void (*PFNSamplerParameterfv)(GLuint, GLenum, const GLfloat *);
        typedef void (*PFNSamplerParameteriv)(GLuint, GLenum, const GLint *);
        typedef void (*PFNGetSamplerParameterfv)(GLuint, GLenum, GLfloat *);
        PFNSamplerParameterf sampler_parameter_f =
            (PFNSamplerParameterf)SDL_GL_GetProcAddress("glSamplerParameterf");
        PFNSamplerParameterfv sampler_parameter_fv =
            (PFNSamplerParameterfv)SDL_GL_GetProcAddress("glSamplerParameterfv");
        PFNSamplerParameteriv sampler_parameter_iv =
            (PFNSamplerParameteriv)SDL_GL_GetProcAddress("glSamplerParameteriv");
        PFNGetSamplerParameterfv get_sampler_parameter_fv =
            (PFNGetSamplerParameterfv)SDL_GL_GetProcAddress("glGetSamplerParameterfv");
        GLint min_filter = 0;
        pGetSamplerParameteriv(sampler, GL_TEXTURE_MIN_FILTER, &min_filter);
        CHECK(sampler && pIsSampler(sampler) && min_filter == GL_NEAREST,
              "sampler object parameters round-trip through its GL name");
        const GLint linear_filter = GL_LINEAR;
        if (sampler_parameter_iv) sampler_parameter_iv(sampler, GL_TEXTURE_MIN_FILTER, &linear_filter);
        pGetSamplerParameteriv(sampler, GL_TEXTURE_MIN_FILTER, &min_filter);
        CHECK(sampler_parameter_iv && min_filter == GL_LINEAR,
              "glSamplerParameteriv reads an integer parameter value");
        if (sampler_parameter_f && sampler_parameter_fv && get_sampler_parameter_fv) {
            sampler_parameter_f(sampler, 0x813A /* GL_TEXTURE_MIN_LOD */, 0.25f);
            GLfloat min_lod = 0.0f;
            get_sampler_parameter_fv(sampler, 0x813A /* GL_TEXTURE_MIN_LOD */, &min_lod);
            CHECK(min_lod == 0.25f, "sampler float parameter queries preserve fractional values");
            const GLfloat max_lod_value = 6.5f;
            sampler_parameter_fv(sampler, 0x813B /* GL_TEXTURE_MAX_LOD */, &max_lod_value);
            GLfloat max_lod = 0.0f;
            get_sampler_parameter_fv(sampler, 0x813B /* GL_TEXTURE_MAX_LOD */, &max_lod);
            CHECK(max_lod == 6.5f, "glSamplerParameterfv reads a float array");
        } else {
            CHECK(false, "float sampler parameter entry points are available");
        }
        pBindSampler(0, 0);
        pDeleteSamplers(1, &sampler);
        CHECK(!pIsSampler(sampler), "deleted sampler is no longer live");

        GLuint feedback = 0;
        pGenTransformFeedbacks(1, &feedback);
        pBindTransformFeedback(GL_TRANSFORM_FEEDBACK, feedback);
        CHECK(feedback && pIsTransformFeedback(feedback), "transform feedback object is live");
        pBindTransformFeedback(GL_TRANSFORM_FEEDBACK, 0);
        pDeleteTransformFeedbacks(1, &feedback);
        CHECK(!pIsTransformFeedback(feedback), "deleted transform feedback object is no longer live");

        GLsync sync = pFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        CHECK(sync && pIsSync(sync), "fence sync returns a live GLsync handle");
        const GLenum wait_result = pClientWaitSync(sync, 0, (GLuint64)0);
        CHECK(wait_result == GL_ALREADY_SIGNALED || wait_result == GL_CONDITION_SATISFIED ||
                  wait_result == GL_TIMEOUT_EXPIRED,
              "client wait returns a valid completion status (0x%04X)", (unsigned)wait_result);
        pWaitSync(sync, 0, UINT64_MAX);
        pFinish();
        CHECK(gl.GetError() == GL_NO_ERROR, "glWaitSync accepts GL_TIMEOUT_IGNORED");
        GLint sync_values[2] = { 0, 0 };
        GLsizei sync_length = 0;
        pGetSynciv(sync, GL_SYNC_STATUS, 1, &sync_length, sync_values);
        CHECK(sync_length == 1 && (sync_values[0] == GL_SIGNALED || sync_values[0] == GL_UNSIGNALED),
              "glGetSynciv returns a valid fence status (0x%04X)", (unsigned)sync_values[0]);
        /* glDeleteSync(NULL) and glIsSync(NULL) are legal no-ops, as on GL:
         * there is no object, so there is nothing to delete and the handle is
         * not one (a throwing call here would abort the module, because the
         * dispatcher would hand the null to WebGL). */
        pDeleteSync(NULL);
        CHECK(!pIsSync(NULL), "glIsSync(NULL) is false and glDeleteSync(NULL) does nothing");
        CHECK(gl.GetError() == GL_NO_ERROR, "a NULL sync is not a GL error");
        pDeleteSync(sync);
        CHECK(!pIsSync(sync), "deleted sync is no longer live");
        CHECK(gl.GetError() == GL_NO_ERROR, "query/sampler/transform-feedback/sync tests leave no GL error");
    }
#undef LOAD_GL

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
    /* This is an ES 3.0 context, where ETC2/EAC is *core*, so compressed
     * uploads must work with no extension probe at all. Gating them on a probe
     * made this a test of the probe rather than of the uploader, and the probe
     * was for the ETC1 extension while the upload used an ETC2 token - the two
     * are different features (ETC2 is not ETC1). */
    int gles_major = 0;
    const bool gles3 = SDL_GL_GetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, &gles_major) &&
                       gles_major >= 3;
    LOGF("test_web_gl: ES 3.0 context = %d (ETC2/EAC is core)", gles3 ? 1 : 0);
    if (gles3) {
        typedef void (*PFNCompressedTexImage2D)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint,
                                                 GLsizei, const void *);
        typedef void (*PFNCompressedTexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei,
                                                    GLenum, GLsizei, const void *);
        PFNCompressedTexImage2D compressed_image =
            (PFNCompressedTexImage2D)SDL_GL_GetProcAddress("glCompressedTexImage2D");
        PFNCompressedTexSubImage2D compressed_subimage =
            (PFNCompressedTexSubImage2D)SDL_GL_GetProcAddress("glCompressedTexSubImage2D");
        CHECK(compressed_image && compressed_subimage,
              "compressed texture entry points are available");
        if (compressed_image && compressed_subimage) {
            static const unsigned char eac_block[8] = { 0 };
            GLuint compressed_texture = 0;
            gl.GenTextures(1, &compressed_texture);
            gl.BindTexture(GL_TEXTURE_2D, compressed_texture);
            compressed_image(GL_TEXTURE_2D, 0, 0x9270 /* GL_COMPRESSED_R11_EAC */,
                             4, 4, 0, sizeof(eac_block), eac_block);
            GLenum comp_err = gl.GetError();
            GLint comp_ver = -1, comp_minor = -1;
            SDL_GL_GetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, &comp_ver);
            SDL_GL_GetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, &comp_minor);
            /* an unsupported compressed format in WebGL is INVALID_ENUM; report
             * the code and the context so the failure names its cause */
            CHECK(comp_err == GL_NO_ERROR,
                  "compressed ETC2/EAC texture upload succeeds on a core ES 3.0 context "
                  "(error 0x%04X, context ES %d.%d, renderer %s)",
                  comp_err, comp_ver, comp_minor, (const char *)gl.GetString(GL_RENDERER));
            compressed_subimage(GL_TEXTURE_2D, 0, 0, 0, 4, 4, 0x9270 /* GL_COMPRESSED_R11_EAC */,
                                sizeof(eac_block), eac_block);
            CHECK(gl.GetError() == GL_NO_ERROR, "compressed EAC subimage upload succeeds");
            GLuint compressed_pbo = 0;
            gl.GenBuffers(1, &compressed_pbo);
            gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, compressed_pbo);
            gl.BufferData(GL_PIXEL_UNPACK_BUFFER, sizeof(eac_block), eac_block, GL_STATIC_DRAW);
            GLuint compressed_pbo_texture = 0;
            gl.GenTextures(1, &compressed_pbo_texture);
            gl.BindTexture(GL_TEXTURE_2D, compressed_pbo_texture);
            compressed_image(GL_TEXTURE_2D, 0, 0x9270 /* GL_COMPRESSED_R11_EAC */,
                             4, 4, 0, sizeof(eac_block), (const void *)(uintptr_t)0);
            CHECK(gl.GetError() == GL_NO_ERROR, "PBO-backed compressed image uses a byte offset");
            compressed_subimage(GL_TEXTURE_2D, 0, 0, 0, 4, 4, 0x9270 /* GL_COMPRESSED_R11_EAC */,
                                sizeof(eac_block), (const void *)(uintptr_t)0);
            CHECK(gl.GetError() == GL_NO_ERROR, "PBO-backed compressed subimage uses a byte offset");
            gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            gl.DeleteBuffers(1, &compressed_pbo);
            gl.DeleteTextures(1, &compressed_pbo_texture);
            gl.DeleteTextures(1, &compressed_texture);
            gl.BindTexture(GL_TEXTURE_3D, tex3d);
        }
    }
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
    /* A bad client pointer must reach WebGL as an undersized view and produce
     * a GL error, not throw RangeError while constructing a wasm-backed view. */
    gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                  (const void *)(uintptr_t)0xFFFFFFFCu);
    CHECK(gl.GetError() == GL_INVALID_OPERATION,
          "out-of-bounds pixel memory is reported as GL_INVALID_OPERATION, not a JS exception");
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
    GLuint uniform_buffer = 0;
    CHECK(program != 0, "glCreateProgram returned 0");
    CHECK(gl.IsProgram(program), "glIsProgram(name %u)", (unsigned)program);
    gl.AttachShader(program, vsh);
    gl.AttachShader(program, fsh);
    PFN_glTransformFeedbackVaryings set_tf_varyings =
        (PFN_glTransformFeedbackVaryings)SDL_GL_GetProcAddress("glTransformFeedbackVaryings");
    const GLchar *feedback_varyings[] = { "vuv" };
    CHECK(set_tf_varyings != NULL, "glTransformFeedbackVaryings entry point is available");
    if (set_tf_varyings) {
        set_tf_varyings(program, 1, feedback_varyings, GL_INTERLEAVED_ATTRIBS);
    }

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
    {
        typedef GLuint (*PFNGetUniformBlockIndex)(GLuint, const GLchar *);
        typedef void (*PFNGetUniformIndices)(GLuint, GLsizei, const GLchar *const *, GLuint *);
        typedef void (*PFNGetActiveUniformsiv)(GLuint, GLsizei, const GLuint *, GLenum, GLint *);
        typedef void (*PFNGetActiveUniformBlockiv)(GLuint, GLuint, GLenum, GLint *);
        typedef void (*PFNGetActiveUniformBlockName)(GLuint, GLuint, GLsizei, GLsizei *, GLchar *);
        typedef void (*PFNBindBufferBase)(GLenum, GLuint, GLuint);
        typedef void (*PFNGetInteger64i)(GLenum, GLuint, GLint64 *);
        typedef void (*PFNGetInteger64)(GLenum, GLint64 *);
        typedef void (*PFNGetIntegeri)(GLenum, GLuint, GLint *);
        PFNGetInteger64i get_integer64i =
            (PFNGetInteger64i)SDL_GL_GetProcAddress("glGetInteger64i_v");
        PFNGetInteger64 get_integer64 =
            (PFNGetInteger64)SDL_GL_GetProcAddress("glGetInteger64v");
        PFNGetIntegeri get_integeri =
            (PFNGetIntegeri)SDL_GL_GetProcAddress("glGetIntegeri_v");
        PFNGetUniformBlockIndex get_block_index =
            (PFNGetUniformBlockIndex)SDL_GL_GetProcAddress("glGetUniformBlockIndex");
        PFNGetUniformIndices get_uniform_indices =
            (PFNGetUniformIndices)SDL_GL_GetProcAddress("glGetUniformIndices");
        PFNGetActiveUniformsiv get_active_uniforms =
            (PFNGetActiveUniformsiv)SDL_GL_GetProcAddress("glGetActiveUniformsiv");
        PFNGetActiveUniformBlockiv get_block_param =
            (PFNGetActiveUniformBlockiv)SDL_GL_GetProcAddress("glGetActiveUniformBlockiv");
        PFNGetActiveUniformBlockName get_block_name =
            (PFNGetActiveUniformBlockName)SDL_GL_GetProcAddress("glGetActiveUniformBlockName");
        PFNBindBufferBase bind_buffer_base =
            (PFNBindBufferBase)SDL_GL_GetProcAddress("glBindBufferBase");
        CHECK(get_block_index && get_uniform_indices && get_active_uniforms && get_block_param &&
                  get_block_name && bind_buffer_base && get_integer64i && get_integer64 && get_integeri,
              "uniform-block introspection, 64-bit indexed queries, and binding entry points are available");
        if (get_block_index && get_uniform_indices && get_active_uniforms && get_block_param &&
            get_block_name && bind_buffer_base && get_integer64i && get_integer64 && get_integeri) {
            const GLuint block = get_block_index(program, "Params");
            CHECK(block != GL_INVALID_INDEX, "uniform block Params has a valid index");
            if (block != GL_INVALID_INDEX) {
                char block_name[64] = { 0 };
                GLsizei block_name_length = 0;
                GLint block_size = 0;
                get_block_name(program, block, sizeof(block_name), &block_name_length, block_name);
                get_block_param(program, block, GL_UNIFORM_BLOCK_DATA_SIZE, &block_size);
                CHECK(block_name_length == 6 && strcmp(block_name, "Params") == 0 && block_size >= 16,
                      "uniform-block name and std140 data size round-trip");
                const GLchar *uniform_name[] = { "blockOffset" };
                GLuint uniform_index = GL_INVALID_INDEX;
                get_uniform_indices(program, 1, uniform_name, &uniform_index);
                GLint uniform_block_index = -1;
                if (uniform_index != GL_INVALID_INDEX) {
                    get_active_uniforms(program, 1, &uniform_index, GL_UNIFORM_BLOCK_INDEX,
                                        &uniform_block_index);
                }
                CHECK(uniform_index != GL_INVALID_INDEX && uniform_block_index == (GLint)block,
                      "uniform index lookup and active block index round-trip (uniform %u, block %d/%u)",
                      (unsigned)uniform_index, uniform_block_index, (unsigned)block);
                gl.UniformBlockBinding(program, block, 0);
                gl.GenBuffers(1, &uniform_buffer);
                gl.BindBuffer(GL_UNIFORM_BUFFER, uniform_buffer);
                gl.BufferData(GL_UNIFORM_BUFFER, block_size, NULL, GL_STATIC_DRAW);
                bind_buffer_base(GL_UNIFORM_BUFFER, 0, uniform_buffer);
                GLint64 uniform_start = -1, uniform_size = -1, max_block_size64 = 0;
                GLint uniform_binding = 0;
                get_integer64i(GL_UNIFORM_BUFFER_START, 0, &uniform_start);
                get_integer64i(GL_UNIFORM_BUFFER_SIZE, 0, &uniform_size);
                get_integer64(GL_MAX_UNIFORM_BLOCK_SIZE, &max_block_size64);
                get_integeri(GL_UNIFORM_BUFFER_BINDING, 0, &uniform_binding);
                CHECK(uniform_start >= 0 && uniform_size >= 0,
                      "glGetInteger64i_v returns nonnegative indexed buffer state");
                CHECK(max_block_size64 >= block_size,
                      "glGetInteger64v returns the 64-bit uniform-block limit");
                CHECK(uniform_binding == (GLint)uniform_buffer,
                      "glGetIntegeri_v returns the indexed uniform-buffer GL name");
                CHECK(gl.GetError() == GL_NO_ERROR, "uniform block buffer binding and indexed queries succeed");
            }
        }
    }
    gl.UseProgram(program);
    PFN_glGetTransformFeedbackVarying get_tf_varying =
        (PFN_glGetTransformFeedbackVarying)SDL_GL_GetProcAddress("glGetTransformFeedbackVarying");
    if (get_tf_varying) {
        char varying_name[64] = { 0 };
        GLsizei varying_length = 0, varying_size = 0;
        GLenum varying_type = 0;
        get_tf_varying(program, 0, sizeof(varying_name), &varying_length, &varying_size,
                       &varying_type, varying_name);
        CHECK(varying_length == 3 && strcmp(varying_name, "vuv") == 0 && varying_size == 1,
              "transform-feedback varying metadata round-trips ('%s', size %d)",
              varying_name, (int)varying_size);
    } else {
        CHECK(false, "glGetTransformFeedbackVarying entry point is available");
    }

    {
        PFN_glGetActiveAttrib get_active_attrib =
            (PFN_glGetActiveAttrib)SDL_GL_GetProcAddress("glGetActiveAttrib");
        PFN_glGetActiveUniform get_active_uniform =
            (PFN_glGetActiveUniform)SDL_GL_GetProcAddress("glGetActiveUniform");
        CHECK(get_active_attrib && get_active_uniform,
              "active-attribute and active-uniform introspection entry points are available");
        if (get_active_attrib && get_active_uniform) {
            char name[128] = { 0 };
            GLsizei length = 0;
            GLint size = 0;
            GLenum type = 0;
            get_active_attrib(program, 0, sizeof(name), &length, &size, &type, name);
            CHECK(length > 0 && size > 0 && name[0] != '\0',
                  "glGetActiveAttrib writes name, length and size");
            /* the length GL writes back excludes the terminator, and the type
             * is a 32-bit GLenum written through the right width */
            CHECK(length == (GLsizei)SDL_strlen(name),
                  "glGetActiveAttrib length %d matches '%s' (%d)",
                  (int)length, name, (int)SDL_strlen(name));
            CHECK(type != 0, "glGetActiveAttrib writes a real type enum (0x%04X)", (unsigned)type);
            memset(name, 0, sizeof(name));
            get_active_uniform(program, 0, sizeof(name), &length, &size, &type, name);
            CHECK(length > 0 && size > 0 && name[0] != '\0',
                  "glGetActiveUniform writes name, length and size");
            CHECK(length == (GLsizei)SDL_strlen(name),
                  "glGetActiveUniform length %d matches '%s' (%d)",
                  (int)length, name, (int)SDL_strlen(name));
            CHECK(type != 0, "glGetActiveUniform writes a real type enum (0x%04X)", (unsigned)type);
            {
                /* a caller's buffer that is too small gets a truncated name and
                 * a length that does not run past it. The buffer has to be
                 * shorter than the name for this to test anything: 'mvp' fits
                 * whole into 5 bytes, terminator included. */
                char small[3] = { 'x', 'x', 'x' };
                GLsizei small_length = -1;
                get_active_uniform(program, 0, (GLsizei)sizeof(small), &small_length, &size, &type, small);
                CHECK(small[sizeof(small) - 1] == '\0' && SDL_strlen(small) == sizeof(small) - 1,
                      "glGetActiveUniform truncates a short name buffer ('%s')", small);
                CHECK(small_length == (GLsizei)SDL_strlen(small) && small_length < (GLsizei)sizeof(small),
                      "and reports a length that fits the buffer (%d)", (int)small_length);
                CHECK(SDL_strcmp(small, "mv") == 0,
                      "the truncated name is the head of the real one ('%s')", small);
            }
        }
    }

    /* --- uniforms ------------------------------------------------------ */
    const GLint tint = gl.GetUniformLocation(program, "tint");
    CHECK(tint >= 0, "glGetUniformLocation(\"tint\") = %d", (int)tint);
    const GLint missing = gl.GetUniformLocation(program, "not_a_uniform");
    CHECK(missing == -1, "unknown uniform gives -1 (got %d)", (int)missing);
    gl.Uniform1f(tint, 1.0f); /* a location name that is not a plain 0 */
    {
        typedef void (*PFNGetUniformfv)(GLuint, GLint, GLfloat *);
        typedef void (*PFNGetUniformuiv)(GLuint, GLint, GLuint *);
        typedef void (*PFNUniform1ui)(GLint, GLuint);
        typedef void (*PFNUniform4uiv)(GLint, GLsizei, const GLuint *);
        PFNGetUniformfv get_uniform_f = (PFNGetUniformfv)SDL_GL_GetProcAddress("glGetUniformfv");
        PFNGetUniformuiv get_uniform_u = (PFNGetUniformuiv)SDL_GL_GetProcAddress("glGetUniformuiv");
        PFNUniform1ui uniform_1ui = (PFNUniform1ui)SDL_GL_GetProcAddress("glUniform1ui");
        PFNUniform4uiv uniform_4uiv = (PFNUniform4uiv)SDL_GL_GetProcAddress("glUniform4uiv");
        CHECK(get_uniform_f && get_uniform_u && uniform_1ui && uniform_4uiv,
              "float and unsigned uniform query/set entry points are available");
        if (get_uniform_f && get_uniform_u && uniform_1ui && uniform_4uiv) {
            GLfloat queried_tint = 0.0f;
            get_uniform_f(program, tint, &queried_tint);
            CHECK(queried_tint == 1.0f, "glGetUniformfv returns the scalar tint value");
            const GLint count_location = gl.GetUniformLocation(program, "ucount");
            const GLint colors_location = gl.GetUniformLocation(program, "ucolors");
            uniform_1ui(count_location, 37);
            GLuint queried_count = 0;
            get_uniform_u(program, count_location, &queried_count);
            CHECK(queried_count == 37, "glUniform1ui/glGetUniformuiv round-trip a scalar");
            const GLuint colors[4] = { 4, 8, 12, 16 };
            uniform_4uiv(colors_location, 1, colors);
            GLuint queried_colors[4] = { 0 };
            get_uniform_u(program, colors_location, queried_colors);
            CHECK(memcmp(colors, queried_colors, sizeof(colors)) == 0,
                  "glUniform4uiv/glGetUniformuiv round-trip a vector");
        }
    }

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
    PFN_glUniformMatrix2x3fv uniform_matrix_2x3 =
        (PFN_glUniformMatrix2x3fv)SDL_GL_GetProcAddress("glUniformMatrix2x3fv");
    const GLint rect = gl.GetUniformLocation(program, "rect");
    static const GLfloat rect_values[6] = { 0, 0, 0, 0, 0, 0 };
    CHECK(uniform_matrix_2x3 && rect >= 0, "non-square matrix uniform is available (%d)", (int)rect);
    if (uniform_matrix_2x3 && rect >= 0) {
        uniform_matrix_2x3(rect, 1, GL_FALSE, rect_values);
        CHECK(gl.GetError() == GL_NO_ERROR, "glUniformMatrix2x3fv accepts six matrix elements");
    }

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
        PFN_glGenTransformFeedbacks gen_feedback =
            (PFN_glGenTransformFeedbacks)SDL_GL_GetProcAddress("glGenTransformFeedbacks");
        PFN_glBindTransformFeedback bind_feedback =
            (PFN_glBindTransformFeedback)SDL_GL_GetProcAddress("glBindTransformFeedback");
        PFN_glDeleteTransformFeedbacks delete_feedback =
            (PFN_glDeleteTransformFeedbacks)SDL_GL_GetProcAddress("glDeleteTransformFeedbacks");
        PFN_glBindBufferBase bind_buffer_base =
            (PFN_glBindBufferBase)SDL_GL_GetProcAddress("glBindBufferBase");
        PFN_glBeginTransformFeedback begin_feedback =
            (PFN_glBeginTransformFeedback)SDL_GL_GetProcAddress("glBeginTransformFeedback");
        PFN_glEndTransformFeedback end_feedback =
            (PFN_glEndTransformFeedback)SDL_GL_GetProcAddress("glEndTransformFeedback");
        PFN_glPauseTransformFeedback pause_feedback =
            (PFN_glPauseTransformFeedback)SDL_GL_GetProcAddress("glPauseTransformFeedback");
        PFN_glResumeTransformFeedback resume_feedback =
            (PFN_glResumeTransformFeedback)SDL_GL_GetProcAddress("glResumeTransformFeedback");
        CHECK(gen_feedback && bind_feedback && delete_feedback && bind_buffer_base && begin_feedback &&
                  end_feedback && pause_feedback && resume_feedback,
              "transform-feedback lifecycle entry points are available");
        if (gen_feedback && bind_feedback && delete_feedback && bind_buffer_base && begin_feedback &&
            end_feedback && pause_feedback && resume_feedback) {
            GLuint feedback = 0, feedback_buffer = 0;
            gl.GenBuffers(1, &feedback_buffer);
            gl.BindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, feedback_buffer);
            gl.BufferData(GL_TRANSFORM_FEEDBACK_BUFFER, 24, NULL, GL_STATIC_DRAW);
            gen_feedback(1, &feedback);
            bind_feedback(GL_TRANSFORM_FEEDBACK, feedback);
            bind_buffer_base(GL_TRANSFORM_FEEDBACK_BUFFER, 0, feedback_buffer);
            gl.Enable(GL_RASTERIZER_DISCARD);
            begin_feedback(GL_TRIANGLES);
            pause_feedback();
            resume_feedback();
            end_feedback();
            gl.Disable(GL_RASTERIZER_DISCARD);
            bind_buffer_base(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0);
            bind_feedback(GL_TRANSFORM_FEEDBACK, 0);
            CHECK(gl.GetError() == GL_NO_ERROR, "transform-feedback begin/pause/resume/end succeeds");
            delete_feedback(1, &feedback);
            gl.DeleteBuffers(1, &feedback_buffer);
            gl.BindBuffer(GL_ARRAY_BUFFER, vbo);
        }
    }
    {
        typedef void *(*PFNMap)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
        typedef GLboolean (*PFNUnmap)(GLenum);
        typedef void (*PFNFlushMapped)(GLenum, GLintptr, GLsizeiptr);
        typedef void (*PFNGetPointer)(GLenum, GLenum, void **);
        PFN_glGetBufferParameteri64v get_param64 =
            (PFN_glGetBufferParameteri64v)SDL_GL_GetProcAddress("glGetBufferParameteri64v");
        typedef void (*PFNGetSubData)(GLenum, GLintptr, GLsizeiptr, void *);
        typedef void (*PFNBufferSubData)(GLenum, GLintptr, GLsizeiptr, const void *);
        PFNBufferSubData buffer_sub_data =
            (PFNBufferSubData)SDL_GL_GetProcAddress("glBufferSubData");
        PFNMap map_range = (PFNMap)SDL_GL_GetProcAddress("glMapBufferRange");
        PFNUnmap unmap = (PFNUnmap)SDL_GL_GetProcAddress("glUnmapBuffer");
        PFNFlushMapped flush_mapped = (PFNFlushMapped)SDL_GL_GetProcAddress("glFlushMappedBufferRange");
        PFNGetPointer get_pointer = (PFNGetPointer)SDL_GL_GetProcAddress("glGetBufferPointerv");
        PFNGetSubData get_sub_data = (PFNGetSubData)SDL_GL_GetProcAddress("glGetBufferSubData");
        CHECK(map_range && unmap && flush_mapped && get_pointer && get_sub_data && get_param64 &&
                  buffer_sub_data,
              "mapped-buffer and WebGL2 buffer-readback entry points are available");
        if (map_range && unmap && flush_mapped && get_pointer && get_sub_data && get_param64 &&
            buffer_sub_data) {
            static const unsigned char initial[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
            GLuint map_buffer = 0;
            gl.GenBuffers(1, &map_buffer);
            gl.BindBuffer(GL_ARRAY_BUFFER, map_buffer);
            gl.BufferData(GL_ARRAY_BUFFER, sizeof(initial), initial, GL_STATIC_DRAW);
            unsigned char *mapped = (unsigned char *)map_range(
                GL_ARRAY_BUFFER, 0, sizeof(initial), GL_MAP_WRITE_BIT | GL_MAP_FLUSH_EXPLICIT_BIT);
            CHECK(mapped != NULL, "glMapBufferRange returns wasm memory");
            if (mapped) {
                void *reported = NULL;
                get_pointer(GL_ARRAY_BUFFER, GL_BUFFER_MAP_POINTER, &reported);
                CHECK(reported == mapped, "GL_BUFFER_MAP_POINTER returns the mapped pointer");
                GLint mapped_state = 0, access_flags = 0, map_length = 0;
                GLint64 map_offset64 = -1, map_length64 = -1;
                gl.GetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_MAPPED, &mapped_state);
                gl.GetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_ACCESS_FLAGS, &access_flags);
                gl.GetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_MAP_LENGTH, &map_length);
                get_param64(GL_ARRAY_BUFFER, GL_BUFFER_MAP_OFFSET, &map_offset64);
                get_param64(GL_ARRAY_BUFFER, GL_BUFFER_MAP_LENGTH, &map_length64);
                CHECK(mapped_state == 1 && access_flags == (GL_MAP_WRITE_BIT | GL_MAP_FLUSH_EXPLICIT_BIT) &&
                          map_length == (GLint)sizeof(initial) && map_offset64 == 0 &&
                          map_length64 == (GLint64)sizeof(initial),
                      "mapped-buffer parameter queries report flags, offset, and length");
                mapped[0] = 0x40;
                const unsigned char forbidden_write = 0x7F;
                buffer_sub_data(GL_ARRAY_BUFFER, 1, sizeof(forbidden_write), &forbidden_write);
                CHECK(gl.GetError() == GL_INVALID_OPERATION,
                      "glBufferSubData rejects updates to a mapped buffer");
                unsigned char mapped_readback[sizeof(initial)] = { 0 };
                get_sub_data(GL_ARRAY_BUFFER, 0, sizeof(mapped_readback), mapped_readback);
                CHECK(gl.GetError() == GL_INVALID_OPERATION,
                      "glGetBufferSubData rejects reads from a mapped buffer");
                flush_mapped(GL_ARRAY_BUFFER, 0, 1);
                CHECK(unmap(GL_ARRAY_BUFFER), "glUnmapBuffer succeeds");
                mapped_state = 1;
                reported = (void *)1;
                gl.GetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_MAPPED, &mapped_state);
                get_pointer(GL_ARRAY_BUFFER, GL_BUFFER_MAP_POINTER, &reported);
                CHECK(mapped_state == 0 && reported == NULL,
                      "unmapped buffers report no active mapping or pointer");
                unsigned char readback[sizeof(initial)] = { 0 };
                get_sub_data(GL_ARRAY_BUFFER, 0, sizeof(readback), readback);
                CHECK(readback[0] == 0x40 && readback[1] == 2 && readback[7] == 8,
                      "mapped writes flush back to the WebGL buffer");
                void *illegal_map = map_range(GL_ARRAY_BUFFER, 0, sizeof(initial),
                                              GL_MAP_READ_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
                CHECK(illegal_map == NULL && gl.GetError() == GL_INVALID_OPERATION,
                      "read mapping rejects incompatible invalidate flags");
                CHECK(!unmap(GL_ARRAY_BUFFER) && gl.GetError() == GL_INVALID_OPERATION,
                      "unmapping an unmapped buffer reports GL_INVALID_OPERATION");
                mapped = (unsigned char *)map_range(GL_ARRAY_BUFFER, 0, sizeof(initial), GL_MAP_WRITE_BIT);
                CHECK(mapped != NULL, "ordinary write mapping succeeds");
                if (mapped) {
                    mapped[3] = 0x66;
                    CHECK(unmap(GL_ARRAY_BUFFER), "ordinary write mapping unmaps successfully");
                    memset(readback, 0, sizeof(readback));
                    get_sub_data(GL_ARRAY_BUFFER, 0, sizeof(readback), readback);
                    CHECK(readback[0] == 0x40 && readback[3] == 0x66,
                          "non-explicit mapped writes upload at unmap time");
                }
                mapped = (unsigned char *)map_range(GL_ARRAY_BUFFER, 0, sizeof(initial), GL_MAP_READ_BIT);
                CHECK(mapped != NULL && mapped[0] == 0x40 && mapped[3] == 0x66,
                      "read mappings initialize wasm memory from the WebGL buffer");
                if (mapped) CHECK(unmap(GL_ARRAY_BUFFER), "read-only mapping unmaps successfully");
            }
            gl.DeleteBuffers(1, &map_buffer);

            /* ES 3.0 2.10.3.1: "Buffers are implicitly unmapped as a side effect
             * of deletion (i.e. calling DeleteBuffers or BufferData)". So
             * deleting a mapped buffer is legal - it unmaps first - and it must
             * not report GL_INVALID_OPERATION or leave the emulated mapping (and
             * its wasm block) behind. */
            GLuint mapped_deleted = 0;
            gl.GenBuffers(1, &mapped_deleted);
            gl.BindBuffer(GL_ARRAY_BUFFER, mapped_deleted);
            gl.BufferData(GL_ARRAY_BUFFER, sizeof(initial), initial, GL_STATIC_DRAW);
            unsigned char *doomed = (unsigned char *)map_range(
                GL_ARRAY_BUFFER, 0, sizeof(initial), GL_MAP_WRITE_BIT);
            CHECK(doomed != NULL, "a second buffer maps for the delete test");
            /* drain any error the earlier checks may have left behind -
             * bounded so a stuck error source fails loudly instead of
             * hanging the suite */
            int drain_guard = 0;
            while (gl.GetError() != GL_NO_ERROR) {
                if (++drain_guard > 64) {
                    CHECK(0, "error drain did not terminate after 64 iterations");
                    break;
                }
            }
            gl.DeleteBuffers(1, &mapped_deleted);
            CHECK(gl.GetError() == GL_NO_ERROR,
                  "deleting a mapped buffer is legal (implicit unmap), not GL_INVALID_OPERATION");
            CHECK(!gl.IsBuffer(mapped_deleted),
                  "the deleted mapped buffer's name is gone");
            /* map the same size again: the freed block is available, and a new
             * mapping must not alias the deleted one */
            gl.GenBuffers(1, &mapped_deleted);
            gl.BindBuffer(GL_ARRAY_BUFFER, mapped_deleted);
            gl.BufferData(GL_ARRAY_BUFFER, sizeof(initial), initial, GL_STATIC_DRAW);
            unsigned char *reused = (unsigned char *)map_range(
                GL_ARRAY_BUFFER, 0, sizeof(initial), GL_MAP_WRITE_BIT);
            CHECK(reused != NULL, "the mapping block is reusable after the delete");
            if (reused) CHECK(unmap(GL_ARRAY_BUFFER), "the new mapping unmaps cleanly");
            gl.DeleteBuffers(1, &mapped_deleted);
            /* a buffer name that was never generated is still an error */
            gl.BindBuffer(GL_ARRAY_BUFFER, vbo);
        }
    }
    {
        GLint size = 0;
        gl.GetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &size);
        CHECK(size == (GLint)sizeof(quad), "buffer size %d (want %d)", (int)size, (int)sizeof(quad));
    }
    /* Wrong-but-real targets: a value that is a GL enum but not this entry
     * point's target is INVALID_ENUM in the context and must not realize a
     * reserved name - glIs* keeps answering false. This is the browser-tier
     * probe of the runtime's per-entry bindTargetValid() sets. */
    {
        typedef void (*PFNBindBufferBaseLocal)(GLenum, GLuint, GLuint);
        PFNBindBufferBaseLocal bind_base =
            (PFNBindBufferBaseLocal)SDL_GL_GetProcAddress("glBindBufferBase");
        CHECK(bind_base != NULL, "glBindBufferBase proc for the target probe");
        /* the probe rebinds ARRAY_BUFFER and TEXTURE_2D; the rest of the suite
         * expects the bindings it set up, so save and restore them */
        GLint prev_array_buffer = 0, prev_texture_2d = 0;
        gl.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_array_buffer);
        gl.GetIntegerv(0x8069 /* TEXTURE_BINDING_2D */, &prev_texture_2d);
        GLuint probe_buf = 0;
        gl.GenBuffers(1, &probe_buf);
        gl.BindBuffer(GL_ARRAY_BUFFER, probe_buf);
        CHECK(gl.IsBuffer(probe_buf), "the probe buffer realizes on a valid bind");
        gl.DeleteBuffers(1, &probe_buf);
        gl.GenBuffers(1, &probe_buf); /* a fresh reserved name */
        int probe_drain = 0;
        while (gl.GetError() != GL_NO_ERROR) {
            if (++probe_drain > 64) break; /* bounded: clear leftover errors */
        }
        if (bind_base) {
            /* GL_ARRAY_BUFFER is a real target, just not for BindBufferBase */
            bind_base(GL_ARRAY_BUFFER, 0, probe_buf);
            CHECK(gl.GetError() == 0x0500 /* GL_INVALID_ENUM */,
                  "glBindBufferBase(GL_ARRAY_BUFFER) is INVALID_ENUM");
            CHECK(!gl.IsBuffer(probe_buf),
                  "glBindBufferBase(GL_ARRAY_BUFFER) leaves the name reserved");
            /* an out-of-range index is INVALID_VALUE and binds nothing */
            bind_base(GL_UNIFORM_BUFFER, 0xFFFFFFFFu, probe_buf);
            CHECK(gl.GetError() == 0x0501 /* GL_INVALID_VALUE */,
                  "glBindBufferBase(UNIFORM_BUFFER, out-of-range index) is INVALID_VALUE");
            CHECK(!gl.IsBuffer(probe_buf),
                  "the out-of-range index binds nothing");
        }
        /* 0x851C is TEXTURE_BINDING_CUBE_MAP - a pname, not a texture target */
        GLuint probe_tex = 0;
        gl.GenTextures(1, &probe_tex);
        gl.BindTexture(0x851C, probe_tex);
        CHECK(gl.GetError() == 0x0500 /* GL_INVALID_ENUM */,
              "glBindTexture(TEXTURE_BINDING_CUBE_MAP) is INVALID_ENUM");
        CHECK(!gl.IsTexture(probe_tex),
              "glBindTexture(pname) leaves the texture name reserved");
        gl.BindTexture(GL_TEXTURE_2D, probe_tex);
        CHECK(gl.GetError() == GL_NO_ERROR && gl.IsTexture(probe_tex),
              "the valid glBindTexture realizes the probe texture");
        gl.DeleteTextures(1, &probe_tex);
        gl.DeleteBuffers(1, &probe_buf);
        /* put back what the probe borrowed (deleting the bound probe buffer
         * left ARRAY_BUFFER at 0) */
        gl.BindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_array_buffer);
        gl.BindTexture(GL_TEXTURE_2D, (GLuint)prev_texture_2d);
        CHECK(gl.GetError() == GL_NO_ERROR,
              "the probe's binding restore leaves no error behind");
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
    {
        const GLuint index = (GLuint)pos_loc;
        PFN_glDisableVertexAttribArray disable_attrib =
            (PFN_glDisableVertexAttribArray)SDL_GL_GetProcAddress("glDisableVertexAttribArray");
        PFN_glVertexAttribI4i attrib_i4i =
            (PFN_glVertexAttribI4i)SDL_GL_GetProcAddress("glVertexAttribI4i");
        PFN_glVertexAttribI4iv attrib_i4iv =
            (PFN_glVertexAttribI4iv)SDL_GL_GetProcAddress("glVertexAttribI4iv");
        PFN_glVertexAttribI4ui attrib_i4ui =
            (PFN_glVertexAttribI4ui)SDL_GL_GetProcAddress("glVertexAttribI4ui");
        PFN_glVertexAttribI4uiv attrib_i4uiv =
            (PFN_glVertexAttribI4uiv)SDL_GL_GetProcAddress("glVertexAttribI4uiv");
        PFN_glGetVertexAttribIiv get_attrib_i =
            (PFN_glGetVertexAttribIiv)SDL_GL_GetProcAddress("glGetVertexAttribIiv");
        PFN_glGetVertexAttribIuiv get_attrib_ui =
            (PFN_glGetVertexAttribIuiv)SDL_GL_GetProcAddress("glGetVertexAttribIuiv");
        PFN_glVertexAttribIPointer attrib_ipointer =
            (PFN_glVertexAttribIPointer)SDL_GL_GetProcAddress("glVertexAttribIPointer");
        CHECK(disable_attrib && attrib_i4i && attrib_i4iv && attrib_i4ui && attrib_i4uiv &&
                  get_attrib_i && get_attrib_ui && attrib_ipointer,
              "integer vertex-attribute APIs are available");
        if (disable_attrib && attrib_i4i && attrib_i4iv && attrib_i4ui && attrib_i4uiv &&
            get_attrib_i && get_attrib_ui && attrib_ipointer) {
            disable_attrib(index);
            attrib_i4i(index, 7, -3, 11, 1);
            GLint signed_value[4] = { 0 };
            get_attrib_i(index, GL_CURRENT_VERTEX_ATTRIB, signed_value);
            CHECK(signed_value[0] == 7 && signed_value[1] == -3 && signed_value[2] == 11 && signed_value[3] == 1,
                  "glVertexAttribI4i/glGetVertexAttribIiv round-trip signed components");
            const GLint signed_input[4] = { -9, 8, -7, 6 };
            attrib_i4iv(index, signed_input);
            get_attrib_i(index, GL_CURRENT_VERTEX_ATTRIB, signed_value);
            CHECK(signed_value[0] == -9 && signed_value[1] == 8 && signed_value[2] == -7 && signed_value[3] == 6,
                  "glVertexAttribI4iv reads an Int32Array from wasm memory");
            attrib_i4ui(index, 9, 10, 11, 12);
            GLuint unsigned_value[4] = { 0 };
            get_attrib_ui(index, GL_CURRENT_VERTEX_ATTRIB, unsigned_value);
            CHECK(unsigned_value[0] == 9 && unsigned_value[3] == 12,
                  "glVertexAttribI4ui/glGetVertexAttribIuiv round-trip unsigned components");
            const GLuint unsigned_input[4] = { 15, 16, 17, 18 };
            attrib_i4uiv(index, unsigned_input);
            get_attrib_ui(index, GL_CURRENT_VERTEX_ATTRIB, unsigned_value);
            CHECK(unsigned_value[0] == 15 && unsigned_value[3] == 18,
                  "glVertexAttribI4uiv reads a Uint32Array from wasm memory");
            static const GLint integer_data[4] = { 1, 2, 3, 4 };
            GLuint integer_buffer = 0;
            gl.GenBuffers(1, &integer_buffer);
            gl.BindBuffer(GL_ARRAY_BUFFER, integer_buffer);
            gl.BufferData(GL_ARRAY_BUFFER, sizeof(integer_data), integer_data, GL_STATIC_DRAW);
            attrib_ipointer(index, 4, GL_INT, 0, (const void *)0);
            GLint integer_array = 0;
            get_attrib_i(index, GL_VERTEX_ATTRIB_ARRAY_INTEGER, &integer_array);
            CHECK(integer_array == 1, "glVertexAttribIPointer marks the array as integer data");
            gl.DeleteBuffers(1, &integer_buffer);
            gl.BindBuffer(GL_ARRAY_BUFFER, vbo);
            gl.VertexAttribPointer(index, 2, GL_FLOAT, GL_FALSE, 16, (const void *)0);
            gl.EnableVertexAttribArray(index);
            CHECK(gl.GetError() == GL_NO_ERROR, "integer vertex-attribute calls leave no GL error");
        }
    }
    {
        typedef void (*PFNDrawArraysInstanced)(GLenum, GLint, GLsizei, GLsizei);
        typedef void (*PFNDrawElementsInstanced)(GLenum, GLsizei, GLenum, const void *, GLsizei);
        typedef void (*PFNDrawRangeElements)(GLenum, GLuint, GLuint, GLsizei, GLenum, const void *);
        PFNDrawArraysInstanced draw_arrays_instanced =
            (PFNDrawArraysInstanced)SDL_GL_GetProcAddress("glDrawArraysInstanced");
        PFNDrawElementsInstanced draw_elements_instanced =
            (PFNDrawElementsInstanced)SDL_GL_GetProcAddress("glDrawElementsInstanced");
        PFNDrawRangeElements draw_range_elements =
            (PFNDrawRangeElements)SDL_GL_GetProcAddress("glDrawRangeElements");
        CHECK(draw_arrays_instanced && draw_elements_instanced && draw_range_elements,
              "instanced and range draw entry points are available");
        if (draw_arrays_instanced && draw_elements_instanced && draw_range_elements) {
            static const unsigned short indices[3] = { 0, 1, 2 };
            GLuint element_buffer = 0;
            gl.GenBuffers(1, &element_buffer);
            gl.BindBuffer(GL_ELEMENT_ARRAY_BUFFER, element_buffer);
            gl.BufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);
            draw_arrays_instanced(GL_TRIANGLES, 0, 3, 1);
            draw_elements_instanced(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, (const void *)0, 1);
            draw_range_elements(GL_TRIANGLES, 0, 3, 3, GL_UNSIGNED_SHORT, (const void *)0);
            CHECK(gl.GetError() == GL_NO_ERROR,
                  "instanced and range draw calls marshal element-buffer byte offsets correctly");
            gl.BindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            gl.DeleteBuffers(1, &element_buffer);
        }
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
    {
        typedef void (*PFNTexParameteriv)(GLenum, GLenum, const GLint *);
        typedef void (*PFNTexParameterfv)(GLenum, GLenum, const GLfloat *);
        typedef void (*PFNGetTexParameteriv)(GLenum, GLenum, GLint *);
        typedef void (*PFNGetTexParameterfv)(GLenum, GLenum, GLfloat *);
        PFNTexParameteriv tex_parameter_iv =
            (PFNTexParameteriv)SDL_GL_GetProcAddress("glTexParameteriv");
        PFNTexParameterfv tex_parameter_fv =
            (PFNTexParameterfv)SDL_GL_GetProcAddress("glTexParameterfv");
        PFNGetTexParameteriv get_tex_parameter_iv =
            (PFNGetTexParameteriv)SDL_GL_GetProcAddress("glGetTexParameteriv");
        PFNGetTexParameterfv get_tex_parameter_fv =
            (PFNGetTexParameterfv)SDL_GL_GetProcAddress("glGetTexParameterfv");
        CHECK(tex_parameter_iv && tex_parameter_fv && get_tex_parameter_iv && get_tex_parameter_fv,
              "vector texture-parameter APIs are available");
        if (tex_parameter_iv && tex_parameter_fv && get_tex_parameter_iv && get_tex_parameter_fv) {
            const GLint filter = GL_LINEAR;
            tex_parameter_iv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &filter);
            GLint queried_filter = 0;
            get_tex_parameter_iv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &queried_filter);
            CHECK(queried_filter == GL_LINEAR, "glTexParameteriv/getTexParameteriv round-trip");
            const GLfloat max_lod_value = 5.5f;
            tex_parameter_fv(GL_TEXTURE_2D, 0x813B /* GL_TEXTURE_MAX_LOD */, &max_lod_value);
            GLfloat queried_lod = 0.0f;
            get_tex_parameter_fv(GL_TEXTURE_2D, 0x813B /* GL_TEXTURE_MAX_LOD */, &queried_lod);
            CHECK(queried_lod == 5.5f, "glTexParameterfv/getTexParameterfv preserve float values");
            gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        }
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

    /* Signed integer and half-float transfers require the matching JS typed
     * array class, not a byte view of the same wasm memory. */
    {
        const signed char byte_value = -7;
        const short short_value = -321;
        const int int_value = -654321;
        const unsigned short half_value = 0x3C00;
        const struct { GLenum internal_format, format, type; const void *data; } cases[] = {
            { GL_R8I, GL_RED_INTEGER, GL_BYTE, &byte_value },
            { GL_R16I, GL_RED_INTEGER, GL_SHORT, &short_value },
            { GL_R32I, GL_RED_INTEGER, GL_INT, &int_value },
            { GL_R16F, GL_RED, GL_HALF_FLOAT, &half_value },
        };
        GLuint typed_tex = 0;
        gl.GenTextures(1, &typed_tex);
        gl.BindTexture(GL_TEXTURE_2D, typed_tex);
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            gl.TexImage2D(GL_TEXTURE_2D, 0, (GLint)cases[i].internal_format, 1, 1, 0,
                          cases[i].format, cases[i].type, cases[i].data);
            CHECK(gl.GetError() == GL_NO_ERROR,
                  "typed pixel transfer class %u is accepted", (unsigned)i);
        }
        gl.DeleteTextures(1, &typed_tex);
        gl.BindTexture(GL_TEXTURE_2D, texture);
    }

    /* Pixel pack/unpack buffers change GL pointer arguments into byte offsets.
     * Exercise both directions, including readback from the attached texture. */
    {
        static const unsigned char expected_pixel[4] = { 23, 81, 149, 255 };
        PFN_glGetBufferSubData get_buffer_sub_data =
            (PFN_glGetBufferSubData)SDL_GL_GetProcAddress("glGetBufferSubData");
        CHECK(get_buffer_sub_data != NULL, "glGetBufferSubData is available for PBO verification");
        if (get_buffer_sub_data) {
            typedef void (*PFNFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
            PFNFramebufferTexture2D framebuffer_texture =
                (PFNFramebufferTexture2D)SDL_GL_GetProcAddress("glFramebufferTexture2D");
            CHECK(framebuffer_texture != NULL, "glFramebufferTexture2D is available for PBO verification");
            GLuint unpack_buffer = 0, pack_buffer = 0, pbo_texture = 0, pbo_framebuffer = 0;
            gl.GenBuffers(1, &unpack_buffer);
            gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, unpack_buffer);
            gl.BufferData(GL_PIXEL_UNPACK_BUFFER, sizeof(expected_pixel), expected_pixel, GL_STATIC_DRAW);
            gl.GenTextures(1, &pbo_texture);
            gl.BindTexture(GL_TEXTURE_2D, pbo_texture);
            gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                          (const void *)(uintptr_t)0);
            CHECK(gl.GetError() == GL_NO_ERROR, "PBO-backed TexImage2D accepts byte offset zero");
            gl.GenFramebuffers(1, &pbo_framebuffer);
            gl.BindFramebuffer(GL_FRAMEBUFFER, pbo_framebuffer);
            if (framebuffer_texture) {
                framebuffer_texture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, pbo_texture, 0);
            }
            CHECK(gl.CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE,
                  "PBO test texture is framebuffer complete");
            gl.GenBuffers(1, &pack_buffer);
            gl.BindBuffer(GL_PIXEL_PACK_BUFFER, pack_buffer);
            gl.BufferData(GL_PIXEL_PACK_BUFFER, sizeof(expected_pixel), NULL, GL_STREAM_READ);
            gl.ReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, (void *)(uintptr_t)0);
            CHECK(gl.GetError() == GL_NO_ERROR, "PBO-backed ReadPixels accepts byte offset zero");
            unsigned char actual_pixel[sizeof(expected_pixel)] = { 0 };
            get_buffer_sub_data(GL_PIXEL_PACK_BUFFER, 0, sizeof(actual_pixel), actual_pixel);
            CHECK(memcmp(actual_pixel, expected_pixel, sizeof(expected_pixel)) == 0,
                  "PBO upload and readback preserve exact pixel bytes");
            typedef void (*PFNInvalidateFramebuffer)(GLenum, GLsizei, const GLenum *);
            typedef void (*PFNInvalidateSubFramebuffer)(GLenum, GLsizei, const GLenum *, GLint, GLint, GLsizei, GLsizei);
            typedef void (*PFNGetInternalformativ)(GLenum, GLenum, GLenum, GLsizei, GLint *);
            PFNInvalidateFramebuffer invalidate =
                (PFNInvalidateFramebuffer)SDL_GL_GetProcAddress("glInvalidateFramebuffer");
            PFNInvalidateSubFramebuffer invalidate_sub =
                (PFNInvalidateSubFramebuffer)SDL_GL_GetProcAddress("glInvalidateSubFramebuffer");
            PFNGetInternalformativ get_internalformat =
                (PFNGetInternalformativ)SDL_GL_GetProcAddress("glGetInternalformativ");
            CHECK(invalidate && invalidate_sub && get_internalformat,
                  "framebuffer invalidation and internal-format query entry points are available");
            if (invalidate && invalidate_sub && get_internalformat) {
                const GLenum attachment = GL_COLOR_ATTACHMENT0;
                invalidate(GL_FRAMEBUFFER, 1, &attachment);
                invalidate_sub(GL_FRAMEBUFFER, 1, &attachment, 0, 0, 1, 1);
                GLint samples[8] = { 0 };
                get_internalformat(GL_RENDERBUFFER, GL_RGBA8, GL_SAMPLES, 8, samples);
                CHECK(gl.GetError() == GL_NO_ERROR,
                      "invalidation and internal-format sample queries succeed");
            }
            gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
            gl.DeleteBuffers(1, &pack_buffer);
            gl.DeleteBuffers(1, &unpack_buffer);
            gl.DeleteFramebuffers(1, &pbo_framebuffer);
            gl.DeleteTextures(1, &pbo_texture);
            gl.BindTexture(GL_TEXTURE_2D, texture);
        }
    }

    /* Copy-buffer targets are independent bindings; verify copy plus readback. */
    {
        typedef void (*PFNCopyBufferSubData)(GLenum, GLenum, GLintptr, GLintptr, GLsizeiptr);
        PFNCopyBufferSubData copy_buffer =
            (PFNCopyBufferSubData)SDL_GL_GetProcAddress("glCopyBufferSubData");
        PFN_glGetBufferSubData get_buffer_sub_data =
            (PFN_glGetBufferSubData)SDL_GL_GetProcAddress("glGetBufferSubData");
        CHECK(copy_buffer && get_buffer_sub_data, "copy-buffer and buffer-readback entry points are available");
        if (copy_buffer && get_buffer_sub_data) {
            static const unsigned char source[8] = { 9, 8, 7, 6, 5, 4, 3, 2 };
            unsigned char destination[sizeof(source)] = { 0 };
            GLuint source_buffer = 0, destination_buffer = 0;
            gl.GenBuffers(1, &source_buffer);
            gl.GenBuffers(1, &destination_buffer);
            gl.BindBuffer(GL_COPY_READ_BUFFER, source_buffer);
            gl.BufferData(GL_COPY_READ_BUFFER, sizeof(source), source, GL_STATIC_DRAW);
            gl.BindBuffer(GL_COPY_WRITE_BUFFER, destination_buffer);
            gl.BufferData(GL_COPY_WRITE_BUFFER, sizeof(destination), NULL, GL_STATIC_DRAW);
            copy_buffer(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, sizeof(source));
            get_buffer_sub_data(GL_COPY_WRITE_BUFFER, 0, sizeof(destination), destination);
            CHECK(memcmp(source, destination, sizeof(source)) == 0,
                  "glCopyBufferSubData copies the requested range exactly");
            CHECK(gl.GetError() == GL_NO_ERROR, "copy-buffer workflow leaves no GL error");
            gl.DeleteBuffers(1, &source_buffer);
            gl.DeleteBuffers(1, &destination_buffer);
            gl.BindBuffer(GL_ARRAY_BUFFER, vbo);
        }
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

    /* A GLES client reads GL_SHADING_LANGUAGE_VERSION to decide whether its
     * "#version 300 es" shaders are allowed: the string has to start with the
     * GL ES GLSL version, as on a real GLES 3 driver - the browser's own
     * "WebGL GLSL ES 3.00 (...)" is not that, and a client that parses the
     * leading digits of GL_VERSION would read "WebGL" as version 0. */
    {
        const char *glsl = (const char *)gl.GetString(0x8B8C /* GL_SHADING_LANGUAGE_VERSION */);
        CHECK(glsl && SDL_strncmp(glsl, "OpenGL ES GLSL ES 3.00", 22) == 0,
              "GL_SHADING_LANGUAGE_VERSION reads as GLSL ES 3.00 ('%s')", glsl ? glsl : "(null)");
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
    /* ES 2.0/3.0 glGenBuffers (and every other glGen*): the names are "marked
     * as used, for the purposes of glGenBuffers only, but they acquire state
     * and type only when they are first bound". So a fresh name is NOT an
     * object yet - glIsFramebuffer()/glIsRenderbuffer() answer GL_FALSE for it
     * until the first bind realizes it. The two checks below the binds assert
     * the other half of that rule. */
    CHECK(!gl.IsFramebuffer(fbo) && !gl.IsFramebuffer(rbo) && !gl.IsFramebuffer(0),
          "a fresh glGenFramebuffers name is not yet a framebuffer");
    CHECK(!gl.IsRenderbuffer(rbo) && !gl.IsRenderbuffer(fbo) && !gl.IsRenderbuffer(0),
          "a fresh glGenRenderbuffers name is not yet a renderbuffer");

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
    if (uniform_buffer) gl.DeleteBuffers(1, &uniform_buffer);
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
