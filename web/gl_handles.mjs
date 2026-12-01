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
    }

    /* A WebGL object (or null) -> the GLuint the C side sees. */
    intern(object) {
        if (object === null || object === undefined || object === 0) {
            return 0;
        }
        const existing = this.byObject.get(object);
        if (existing !== undefined) {
            return existing;
        }
        const name = ++this.next;
        this.byName.set(name, { object });
        this.byObject.set(object, name);
        this.created++;
        return name;
    }

    /* The GLuint the C side sees -> the WebGL object (null for 0/unknown). */
    deref(name) {
        if (!name) {
            return null;
        }
        const entry = this.byName.get(name >>> 0);
        return entry ? entry.object : null;
    }

    /* The object was deleted: forget the name. */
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
