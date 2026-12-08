/*
  SDLop web build - GL object names <-> WebGL objects.

  The C API talks about GL resources with numbers (GLuint), because that is what
  a GL implementation returns from glCreateShader(), glGenBuffers(), and puts
  into glBindTexture() again. WebGL has no such numbers: it returns JavaScript
  objects (WebGLShader, WebGLProgram, WebGLBuffer, WebGLTexture,
  WebGLFramebuffer, WebGLRenderbuffer, WebGLUniformLocation, ...).

  This registry is the bridge, one per rendering context:

      glCreateShader(...)          object  --intern()-->  name
      glBindTexture(target, name)  name    --deref()-->   object

  Rules that keep it honest:

  * 0 is never handed out. GL uses 0 as "no object" (unbinding a texture), so
    deref(0) is null and intern(null) is 0 - that is exactly the round trip GL
    apps expect, including "a delete/failed create did nothing".
  * names are per context, so a name from another context resolves to null here
    instead of silently addressing the wrong resource.
  * release() drops a name when the app deletes the object, so a long-running
    app that creates and destroys resources does not grow the table.

  This module is plain JavaScript with no DOM access, so it can be exercised
  from node (tests/web/run_node_test.mjs drives the whole runtime there).

  This software is provided 'as-is', without any express or implied
  warranty (zlib license, see LICENSE).
*/

/* The object classes the registry speaks, i.e. the vocabulary the generated
 * glue uses (`classes: { 0: "vertexarray" }` for glBindVertexArray) and that
 * glIs*()/glDelete*() compare against. WebGL's own interface names are not that
 * vocabulary: a WebGLVertexArrayObject is a "vertexarray" here, and a
 * WebGLUniformLocation is a "location".
 *
 * Anything that derives a class from a WebGL object (a query result, a
 * constructor name) has to come through this map, or a name ends up with a
 * class neither glIs*() nor the delete guards recognise - which makes the
 * object invisible to both: glIs*() answers false for a real object and the
 * deleter skips it as wrong-class while it stays alive.
 */
const WEBGL_CLASS_NAMES = {
    Shader: "shader",
    Program: "program",
    Buffer: "buffer",
    Texture: "texture",
    Framebuffer: "framebuffer",
    Renderbuffer: "renderbuffer",
    VertexArrayObject: "vertexarray",
    Query: "query",
    Sampler: "sampler",
    TransformFeedback: "transformfeedback",
    Sync: "sync",
    UniformLocation: "location",
};

/* The same map, keyed by lower case, so a mock (or a future WebGL interface
 * spelled in lower case) resolves the same way a WebGL constructor name does. */
const WEBGL_CLASS_BY_LOWER = new Map(
    Object.entries(WEBGL_CLASS_NAMES).map(([name, cls]) => [name.toLowerCase(), cls]));

/* "WebGLVertexArrayObject" / "vertexarrayobject" / "VertexArrayObject" ->
 * "vertexarray"; null for anything this bridge does not name. */
export function glClassOfObject(value) {
    if (!value || typeof value !== "object") {
        return null;
    }
    /* mock objects (tests, a foreign runtime) may say what they are */
    const declared = value.__glObject;
    if (typeof declared === "string" && declared) {
        return WEBGL_CLASS_BY_LOWER.get(declared.toLowerCase()) || null;
    }
    const ctor = value.constructor && value.constructor.name;
    const match = typeof ctor === "string" ? /^WebGL(\w+)$/.exec(ctor) : null;
    return match ? (WEBGL_CLASS_BY_LOWER.get(match[1].toLowerCase()) || null) : null;
}

export class GLHandles {
    constructor() {
        this.next = 0;
        /* name -> { object } (an entry, not the object, so that a released
         * name can be told apart from a live one) */
        this.byName = new Map();
        /* object -> name: WebGL objects are ordinary objects, so a WeakMap
         * keeps the reverse lookup from pinning them */
        this.byObject = new WeakMap();
        this.created = 0;
        this.released = 0;
        /* Names handed out by glGen* that are reserved but not yet objects.
         * GLES: glIs* returns false for these until first bind realizes them.
         * Bound names are removed from this set by the bind call. */
        this.reserved = new Set();
    }

    /* A WebGL object (or null) -> the GLuint the C side sees.

     * `kind` is the realized object class ("buffer", "texture", ...) - null
     * for glGen* names until first bind realizes them. `createdAs` is the
     * class the name was born as (the glGen* creator), kept so that wrong-class
     * guards can still catch a name whose kind is not yet realized. */
    intern(object, kind, createdAs) {
        if (object === null || object === undefined || object === 0) {
            return 0;
        }
        const existing = this.byObject.get(object);
        if (existing !== undefined) {
            const entry = this.byName.get(existing);
            if (entry) {
                /* only ever fill a gap: a name whose class a creator already
                 * set must not be relabelled by a later mention of it */
                if (kind && !entry.kind && !entry.createdAs) {
                    entry.kind = kind;
                    entry.createdAs = kind;
                }
                if (createdAs && !entry.createdAs) {
                    entry.createdAs = createdAs;
                }
            }
            return existing;
        }
        const name = ++this.next;
        this.byName.set(name, { object, kind: kind || null, createdAs: createdAs || null });
        this.byObject.set(object, name);
        this.created++;
        return name;
    }

    /* The object class a name was created as ("buffer", ...) - the glGen*
     * creator's class - or null when the name did not come from a creator
     * (e.g. a name that came back from a query). This is distinct from kindOf,
     * which is null for glGen* names until first bind. */
    originKindOf(name) {
        if (!name) {
            return null;
        }
        const entry = this.byName.get(name >>> 0);
        return entry ? (entry.createdAs || entry.kind || null) : null;
    }

    /* Mark a glGen* name as reserved: not an object until first bind,
     * so glIs* answers false for it. */
    reserve(name) {
        if (!name) {
            return;
        }
        this.reserved.add(name >>> 0);
    }

    /* True when `name` is a glGen* name that has not been bound yet:
     * glIs* answers false for reserved names. */
    isReserved(name) {
        if (!name) {
            return false;
        }
        return this.reserved.has(name >>> 0);
    }

    /* The object class a name was created as ("buffer", ...) or null when the
     * name does not exist or its class is not known. */
    kindOf(name) {
        if (!name) {
            return null;
        }
        const entry = this.byName.get(name >>> 0);
        return entry ? entry.kind || null : null;
    }

    /* Record the class of an existing name after a glBind*() realized it.
     *
     * A glGen* name is reserved until its first bind (GLES: glIsBuffer is false
     * before first bind), and the bind is what says what it is. A name that
     * came back from a query has no creator to say what it is, so the first
     * bind that succeeds is what tells the registry.
     *
     * `expect` is the class the call site asked for:
     *   - a reserved name whose origin class is `expect` is realized,
     *   - a name the registry does not know yet is adopted as `expect`,
     *   - anything else is left alone. In particular a live object of a
     *     *different* class is not relabelled: glBindTexture(target, buffer)
     *     is rejected before it gets here, and if it ever did get here the
     *     app's buffer must still be a buffer (and still deletable as one).
     *
     * Returns true when the name was realized/adopted. */
    setKind(name, expect) {
        if (!name || !expect) {
            return false;
        }
        const key = name >>> 0;
        const entry = this.byName.get(key);
        if (!entry) {
            return false;
        }
        if (entry.kind) {
            return false;
        }
        if (this.reserved.has(key)) {
            if (entry.createdAs && entry.createdAs !== expect) {
                return false;
            }
            entry.kind = expect;
            this.reserved.delete(key);
            return true;
        }
        /* a name that only exists because a query handed it out: the caller
         * established that it is being used as `expect`, and nothing else has
         * a claim on its class */
        if (!entry.createdAs) {
            entry.kind = expect;
            entry.createdAs = expect;
            return true;
        }
        return false;
    }

    /* The GLuint the C side sees -> the WebGL object (null for 0/unknown). */
    deref(name) {
        if (!name) {
            return null;
        }
        const entry = this.byName.get(name >>> 0);
        return entry ? entry.object : null;
    }

    /* The object was deleted: forget the name. Remember that it existed so
     * glDelete* can tell "delete again" (silent no-op) from "delete a name
     * that was never created" (GL_INVALID_VALUE). */
    release(name) {
        if (!name) {
            return;
        }
        const key = name >>> 0;
        const entry = this.byName.get(key);
        if (!entry) {
            return;
        }
        this.byName.delete(key);
        this.byObject.delete(entry.object);
        this.reserved.delete(key);
        this.released++;
    }

    /* An array of GLuints in wasm memory -> the WebGL objects. */
    derefAll(names) {
        return Array.from(names, (name) => this.deref(name));
    }

    get size() {
        return this.byName.size;
    }
}

/* ------------------------------------------------------------------ */
/* deferred deletion                                                   */
/* ------------------------------------------------------------------ */

/* glDeleteShader()/glDeleteProgram() do not destroy the object on the spot:
 * a shader stays alive while it is attached to a program, and a program stays
 * alive while it is the current program. Until then the name still names a
 * working object - Chromium answers true to isShader()/isProgram(), keeps
 * listing the shader in glGetAttachedShaders(), and renders with the deleted
 * program - so the registry entry has to survive the delete and only go away
 * when the object really does:
 *
 *   shader   destroyed when it is detached from its last program, or when that
 *            program is destroyed
 *   program  destroyed when it is no longer the current program
 *
 * Releasing the name at glDelete* time instead would make every later call
 * with it a silent no-op (deref() -> null), which is exactly the kind of
 * failure that is impossible to see from the application side.
 */
export class GLLifecycle {
    constructor(handles) {
        this.handles = handles;
        this.shadersOf = new Map(); /* program name -> Set<shader name> */
        this.programsOf = new Map(); /* shader name -> Set<program name> */
        this.pending = new Set(); /* deleted, but still alive */
        this.currentProgram = 0;
    }

    attachShader(program, shader) {
        if (!program || !shader) {
            return;
        }
        this.#setAdd(this.shadersOf, program, shader);
        this.#setAdd(this.programsOf, shader, program);
    }

    detachShader(program, shader) {
        if (!program || !shader) {
            return;
        }
        this.#dropPair(program, shader);
        this.collect(shader); /* a pending shader may be gone now */
    }

    useProgram(program) {
        const previous = this.currentProgram;
        this.currentProgram = program || 0;
        if (previous && previous !== this.currentProgram) {
            this.collect(previous); /* a deleted program stops being current */
        }
    }

    deleteShader(shader) {
        if (!shader) {
            return;
        }
        if (this.isAlive(shader)) {
            this.pending.add(shader);
        } else {
            this.handles.release(shader);
        }
    }

    deleteProgram(program) {
        if (!program) {
            return;
        }
        if (this.isAlive(program)) {
            this.pending.add(program); /* still current: destroyed later */
        } else {
            this.destroyProgram(program);
        }
    }

    isAlive(name) {
        const programs = this.programsOf.get(name);
        if (programs && programs.size) {
            return true; /* an attached shader */
        }
        return name === this.currentProgram; /* the current program */
    }

    /* Release a pending object whose last reason to live is gone. */
    collect(name) {
        if (!this.pending.has(name) || this.isAlive(name)) {
            return;
        }
        this.pending.delete(name);
        if (this.shadersOf.has(name)) {
            this.destroyProgram(name);
        } else {
            this.handles.release(name);
        }
    }

    /* The program is going away for good: its shaders lose their last
     * reference with it. */
    destroyProgram(program) {
        const shaders = this.shadersOf.get(program);
        this.shadersOf.delete(program);
        this.pending.delete(program);
        this.handles.release(program);
        if (!shaders) {
            return;
        }
        for (const shader of Array.from(shaders)) {
            this.#dropPair(program, shader);
            this.collect(shader);
        }
    }

    #setAdd(map, key, value) {
        let set = map.get(key);
        if (!set) {
            set = new Set();
            map.set(key, set);
        }
        set.add(value);
    }

    #dropPair(program, shader) {
        const shaders = this.shadersOf.get(program);
        if (shaders) {
            shaders.delete(shader);
            if (!shaders.size) {
                this.shadersOf.delete(program);
            }
        }
        const programs = this.programsOf.get(shader);
        if (programs) {
            programs.delete(program);
            if (!programs.size) {
                this.programsOf.delete(shader);
            }
        }
    }
}
