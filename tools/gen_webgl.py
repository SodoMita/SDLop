#!/usr/bin/env python3
"""
tools/gen_webgl.py - generate the web build's WebGL glue from webgl_api.def.

    tools/gen_webgl.py webgl_api.def OUTPUT_DIR [--check]

The web build links no GL library. Every GL entry point is

  * a wasm import from the host module "gl" (web/sdlop.mjs forwards it to the
    current WebGL rendering context), and
  * a real C function (the "trampoline") with the GL signature, so that
    SDL_GL_GetProcAddress() can return a function pointer the app can call
    through the wasm function table.

Three files are written to OUTPUT_DIR:

  webgl_glue.h    GL typedefs, import declarations, trampoline prototypes
  webgl_glue.c    trampolines + the name -> trampoline table used by
                  SDLOP_WebGL_GetProcAddress()
  webgl_glue.mjs  [{ name, kind, handles }] describing each entry point to
                  the JS dispatcher: the kind selects the pointer-marshalling
                  rule and `handles` lists the argument positions that carry a
                  GL object name (see HANDLE_ARG_NAMES below)

--check reports whether the outputs are already up to date without writing
anything (used by CI so a stale generated file cannot be committed).
"""

import os
import sys

# GL types used by the entry points. Kept here (instead of pulling in a
# GLES2 header) so the web build needs no GL headers at all.
TYPES = [
    ("GLenum", "unsigned int"),
    ("GLboolean", "unsigned char"),
    ("GLbitfield", "unsigned int"),
    ("GLbyte", "signed char"),
    ("GLubyte", "unsigned char"),
    ("GLshort", "short"),
    ("GLushort", "unsigned short"),
    ("GLint", "int"),
    ("GLuint", "unsigned int"),
    ("GLsizei", "int"),
    ("GLfloat", "float"),
    ("GLclampf", "float"),
    ("GLchar", "char"),
    ("GLintptr", "int"),
    ("GLsizeiptr", "int"),
    ("GLint64", "int64_t"),
    ("GLuint64", "uint64_t"),
    ("GLsync", "void *"),
]

# GL constants the library itself (and the web driver's software-blit shader)
# needs. Apps get their constants from their own GL/GLES headers; the values
# are the GLES2/WebGL ones either way.
CONSTANTS = [
    # types
    ("GL_BYTE", 0x1400), ("GL_UNSIGNED_BYTE", 0x1401), ("GL_SHORT", 0x1402),
    ("GL_UNSIGNED_SHORT", 0x1403), ("GL_INT", 0x1404), ("GL_UNSIGNED_INT", 0x1405),
    ("GL_FLOAT", 0x1406), ("GL_UNSIGNED_SHORT_5_6_5", 0x8363),
    ("GL_UNSIGNED_SHORT_4_4_4_4", 0x8033), ("GL_UNSIGNED_SHORT_5_5_5_1", 0x8034),
    # booleans / clear
    ("GL_FALSE", 0), ("GL_TRUE", 1),
    ("GL_COLOR_BUFFER_BIT", 0x4000), ("GL_DEPTH_BUFFER_BIT", 0x0100),
    ("GL_STENCIL_BUFFER_BIT", 0x0400),
    # primitives
    ("GL_POINTS", 0x0000), ("GL_LINES", 0x0001), ("GL_LINE_STRIP", 0x0003),
    ("GL_TRIANGLES", 0x0004), ("GL_TRIANGLE_STRIP", 0x0005), ("GL_TRIANGLE_FAN", 0x0006),
    # buffers
    ("GL_ARRAY_BUFFER", 0x8892), ("GL_ELEMENT_ARRAY_BUFFER", 0x8893),
    ("GL_STREAM_DRAW", 0x88E0), ("GL_STATIC_DRAW", 0x88E4), ("GL_DYNAMIC_DRAW", 0x88E8),
    # shaders
    ("GL_FRAGMENT_SHADER", 0x8B30), ("GL_VERTEX_SHADER", 0x8B31),
    ("GL_COMPILE_STATUS", 0x8B81), ("GL_LINK_STATUS", 0x8B82),
    ("GL_INFO_LOG_LENGTH", 0x8B84), ("GL_ACTIVE_UNIFORMS", 0x8B86),
    ("GL_ACTIVE_ATTRIBUTES", 0x8B89), ("GL_DELETE_STATUS", 0x8B80),
    ("GL_VALIDATE_STATUS", 0x8B83), ("GL_SHADER_TYPE", 0x8B4F),
    # textures
    ("GL_TEXTURE_2D", 0x0DE1), ("GL_TEXTURE0", 0x84C0),
    ("GL_TEXTURE_MIN_FILTER", 0x2801), ("GL_TEXTURE_MAG_FILTER", 0x2800),
    ("GL_TEXTURE_WRAP_S", 0x2802), ("GL_TEXTURE_WRAP_T", 0x2803),
    ("GL_NEAREST", 0x2600), ("GL_LINEAR", 0x2601),
    ("GL_NEAREST_MIPMAP_NEAREST", 0x2700), ("GL_LINEAR_MIPMAP_LINEAR", 0x2703),
    ("GL_CLAMP_TO_EDGE", 0x812F), ("GL_REPEAT", 0x2901), ("GL_MIRRORED_REPEAT", 0x8370),
    ("GL_TEXTURE_WIDTH", 0x1000), ("GL_TEXTURE_HEIGHT", 0x1001),
    ("GL_UNPACK_ALIGNMENT", 0x0CF5), ("GL_PACK_ALIGNMENT", 0x0D05),
    # pixel formats
    ("GL_RED", 0x1903), ("GL_RGB", 0x1907), ("GL_RGBA", 0x1908),
    ("GL_LUMINANCE", 0x1909), ("GL_LUMINANCE_ALPHA", 0x190A), ("GL_ALPHA", 0x1906),
    # state
    ("GL_DEPTH_TEST", 0x0B71), ("GL_BLEND", 0x0BE2), ("GL_CULL_FACE", 0x0B44),
    ("GL_SCISSOR_TEST", 0x0C11), ("GL_STENCIL_TEST", 0x0B90),
    ("GL_SRC_ALPHA", 0x0302), ("GL_ONE_MINUS_SRC_ALPHA", 0x0303), ("GL_ONE", 1),
    ("GL_ZERO", 0), ("GL_VIEWPORT", 0x0BA2),
    # framebuffers
    ("GL_FRAMEBUFFER", 0x8D40), ("GL_RENDERBUFFER", 0x8D41),
    ("GL_FRAMEBUFFER_COMPLETE", 0x8CD5), ("GL_COLOR_ATTACHMENT0", 0x8CE0),
    ("GL_DEPTH_ATTACHMENT", 0x8D00), ("GL_STENCIL_ATTACHMENT", 0x8D20),
    # queries
    ("GL_VENDOR", 0x1F00), ("GL_RENDERER", 0x1F01), ("GL_VERSION", 0x1F02),
    ("GL_EXTENSIONS", 0x1F03), ("GL_SHADING_LANGUAGE_VERSION", 0x8B8C),
    ("GL_MAX_TEXTURE_SIZE", 0x0D33), ("GL_MAX_VERTEX_ATTRIBS", 0x8869),
    ("GL_MAX_TEXTURE_IMAGE_UNITS", 0x8872), ("GL_MAX_VIEWPORT_DIMS", 0x0D3A),
    ("GL_MAX_VERTEX_UNIFORM_VECTORS", 0x8DFB),
    ("GL_MAX_FRAGMENT_UNIFORM_VECTORS", 0x8DFD),
    ("GL_MAX_VARYING_VECTORS", 0x8DFC),
    # errors
    ("GL_NO_ERROR", 0), ("GL_INVALID_ENUM", 0x0500), ("GL_INVALID_VALUE", 0x0501),
    ("GL_INVALID_OPERATION", 0x0502), ("GL_OUT_OF_MEMORY", 0x0505),
]

HEADER_COMMENT = """\
/*
  SDLop web build - WebGL glue. GENERATED by tools/gen_webgl.py from
  src/video/web/webgl_api.def; do not edit by hand.
*/

"""


# WebGL resource names (shaders, programs, buffers, textures, framebuffers,
# renderbuffers, uniform locations, ...) are JavaScript objects, while the C
# API passes GLuints around. The JS dispatcher keeps a registry that maps one
# to the other (web/gl_handles.mjs); these parameter *names* are the ones that
# carry such a name, so the generated table can tell it which arguments to
# translate. Names are unambiguous in the GLES2/WebGL API: `target`, `index`,
# `pname`, `count`, ... are never object names, and `texture`/`buffer`/... are
# never anything else.
HANDLE_ARG_NAMES = {
    "program",
    "shader",
    "buffer",
    "texture",
    "framebuffer",
    "renderbuffer",
    "location",
    "vertexarray",
    "array",
    "sync",
    "transformfeedback",
    "query",
    "sampler",
    "id",
}

# Entry points whose *return value* is an object name. `glCreateX()` returns a
# fresh WebGL object (0 on failure) and glGetUniformLocation() returns a
# WebGLUniformLocation object (-1 when the name is not a uniform).
HANDLE_RETURNING_KINDS = ("create", "location", "fencesync")


def arg_types(fn):
    """Parameter types, in declaration order ("const GLfloat *value" -> GLfloat)."""
    types = []
    for arg in fn["args"].split(","):
        arg = arg.strip()
        if not arg:
            continue
        parts = [p for p in arg.replace("*", " ").split() if p != "const"]
        types.append(parts[0] if parts else "")
    return types


def handle_args(fn):
    """Argument positions that carry a GL object name.

    The parameter name alone is not enough: glActiveTexture(GLenum texture)
    names a texture *unit* (GL_TEXTURE0 + n), not an object, so translating it
    through the registry turned every glActiveTexture(GL_TEXTURE1) into
    glActiveTexture(0) - multitexturing silently used unit 0. Object names are
    GLuint in the GLES2 API; the one exception is a uniform `location`, a GLint
    (-1 for "not a uniform").
    """
    args = []
    for i, (name, type_) in enumerate(zip(arg_names(fn), arg_types(fn))):
        if name not in HANDLE_ARG_NAMES:
            continue
        if type_ in ("GLuint", "GLsync") or (type_ == "GLint" and name == "location"):
            args.append(i)
    return args


def kind_name(kind):
    return kind.split(":", 1)[0]


def parse(path):
    fns = []
    seen = set()
    major = 2
    for lineno, raw in enumerate(open(path), 1):
        line = raw.strip()
        if line.startswith("# --- WebGL 2"):
            major = 3
        if not line or line.startswith("#"):
            continue
        parts = [p.strip() for p in line.split("|")]
        if len(parts) != 4:
            raise SystemExit("%s:%d: expected 4 '|' separated fields" % (path, lineno))
        name, ret, args, kind = parts
        if name in seen:
            raise SystemExit("%s:%d: duplicate entry point %s" % (path, lineno, name))
        seen.add(name)
        fns.append({"name": name, "ret": ret, "args": args, "kind": kind, "major": major})
    return fns


def c_args(fn):
    """Parameter list: 'void' for an empty list, else the list verbatim."""
    return fn["args"] if fn["args"] else "void"


def arg_names(fn):
    names = []
    for arg in fn["args"].split(","):
        arg = arg.strip()
        if not arg:
            continue
        name = arg.replace("*", " ").split()[-1]
        names.append(name)
    return names


def gen_header(fns):
    out = [HEADER_COMMENT]
    out.append("#ifndef webgl_glue_h_\n#define webgl_glue_h_\n\n")
    out.append("#include <stdint.h>\n\n")
    out.append("/* GL types (subset of the GLES2 / GLES3 API) */\n")
    for name, base in TYPES:
        out.append("typedef %s %s;\n" % (base, name))
    out.append("\n/* GL constants the library uses */\n")
    for name, value in CONSTANTS:
        out.append("#define %s 0x%04X\n" % (name, value) if value > 9 else "#define %s %d\n" % (name, value))
    out.append("\n/*\n * Entry points. Each one is imported from the host's \"gl\" module and\n")
    out.append(" * re-exported as a plain C function of the same name; the import carries\n")
    out.append(" * a __sdlop_gl_ prefix so the two never collide.\n */\n")
    for fn in fns:
        out.append('extern %s __sdlop_gl_%s(%s)\n    __attribute__((import_module("gl"), import_name("%s")));\n'
                   % (fn["ret"], fn["name"], c_args(fn), fn["name"]))
        out.append("%s %s(%s);\n" % (fn["ret"], fn["name"], c_args(fn)))
        out.append("\n")
    out.append("\n#endif /* webgl_glue_h_ */\n")
    return "".join(out)


def gen_source(fns):
    out = [HEADER_COMMENT]
    out.append('#include "webgl_glue.h"\n\n#include <string.h>\n\n')
    out.append("/* Trampolines: the wasm function table entries SDL_GL_GetProcAddress()\n")
    out.append(" * hands out. Calling one forwards straight to the host's WebGL context. */\n")
    for fn in fns:
        # the return type may end in '*', so keep the declaration on one line
        call = "__sdlop_gl_%s(%s)" % (fn["name"], ", ".join(arg_names(fn)))
        if fn["ret"] == "void":
            out.append("%s %s(%s)\n{\n    %s;\n}\n\n"
                       % (fn["ret"], fn["name"], c_args(fn), call))
        else:
            out.append("%s %s(%s)\n{\n    return %s;\n}\n\n"
                       % (fn["ret"], fn["name"], c_args(fn), call))

    out.append("typedef struct SDLOP_WebGLProc\n{\n    const char *name;\n    void *fn;\n    int major;\n} SDLOP_WebGLProc;\n\n")
    out.append("static const SDLOP_WebGLProc sdlop_gl_procs[] = {\n")
    for fn in fns:
        out.append('    { "%s", (void *)&%s, %d },\n' % (fn["name"], fn["name"], fn["major"]))
    out.append("};\n\n")
    out.append(
        "void *SDLOP_WebGLGetProcAddress(const char *name)\n"
        "{\n"
        "    if (!name) {\n"
        "        return NULL;\n"
        "    }\n"
        "    for (size_t i = 0; i < sizeof(sdlop_gl_procs) / sizeof(sdlop_gl_procs[0]); i++) {\n"
        "        if (strcmp(sdlop_gl_procs[i].name, name) == 0) {\n"
        "            return sdlop_gl_procs[i].fn;\n"
        "        }\n"
        "    }\n"
        "    return NULL;\n"
        "}\n\n"
        "int SDLOP_WebGLProcMajor(const char *name)\n"
        "{\n"
        "    if (!name) {\n"
        "        return 0;\n"
        "    }\n"
        "    for (size_t i = 0; i < sizeof(sdlop_gl_procs) / sizeof(sdlop_gl_procs[0]); i++) {\n"
        "        if (strcmp(sdlop_gl_procs[i].name, name) == 0) {\n"
        "            return sdlop_gl_procs[i].major;\n"
        "        }\n"
        "    }\n"
        "    return 0;\n"
        "}\n\n"
        "int SDLOP_WebGLProcCount(void)\n"
        "{\n"
        "    return (int)(sizeof(sdlop_gl_procs) / sizeof(sdlop_gl_procs[0]));\n"
        "}\n\n"
        "/* the name of entry point `index`, or NULL (used by the self-test) */\n"
        "const char *SDLOP_WebGLProcName(int index)\n"
        "{\n"
        "    if (index < 0 || index >= SDLOP_WebGLProcCount()) {\n"
        "        return NULL;\n"
        "    }\n"
        "    return sdlop_gl_procs[index].name;\n"
        "}\n")
    return "".join(out)


def gen_module(fns):
    out = [HEADER_COMMENT]
    out.append("// [{ name, kind, handles, ret }] - the JS dispatcher (web/sdlop.mjs)\n")
    out.append("// forwards each entry point to the current WebGL context: `kind` names the\n")
    out.append("// pointer-marshalling rule, `handles` lists the arguments that carry a GL\n")
    out.append("// object name (translated to the WebGL object by web/gl_handles.mjs) and\n")
    out.append("// `ret: \"handle\"` means the result is such a name too.\n")
    out.append("export const glEntryPoints = [\n")
    for fn in fns:
        handles = handle_args(fn)
        extra = ""
        if handles:
            extra += ", handles: [%s]" % ", ".join(str(i) for i in handles)
        if kind_name(fn["kind"]) in HANDLE_RETURNING_KINDS:
            extra += ", ret: \"handle\""
        out.append('  { name: "%s", kind: "%s"%s },\n' % (fn["name"], fn["kind"], extra))
    out.append("];\n")
    return "".join(out)


def main(argv):
    if len(argv) < 3:
        raise SystemExit(__doc__)
    check = "--check" in argv
    src = argv[1]
    outdir = argv[2]
    fns = parse(src)
    outputs = {
        "webgl_glue.h": gen_header(fns),
        "webgl_glue.c": gen_source(fns),
        "webgl_glue.mjs": gen_module(fns),
    }
    stale = []
    if check:
        for name, text in outputs.items():
            path = os.path.join(outdir, name)
            old = open(path).read() if os.path.exists(path) else None
            if old != text:
                stale.append(name)
        if stale:
            print("stale: " + " ".join(stale))
            return 1
        print("webgl glue up to date (%d entry points)" % len(fns))
        return 0
    os.makedirs(outdir, exist_ok=True)
    for name, text in outputs.items():
        path = os.path.join(outdir, name)
        old = open(path).read() if os.path.exists(path) else None
        if old != text:
            with open(path, "w") as fh:
                fh.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
