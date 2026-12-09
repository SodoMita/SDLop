#version 450

/* Instanced axis-aligned colored quads. No vertex buffer at all: the unit
 * quad's 6 corner vertices come from gl_VertexIndex (same trick the
 * existing fullscreen-triangle shaders use), binding 0 supplies one
 * instance per quad (rect + color). */

layout(location = 0) in vec4 in_rect;  /* x, y, w, h in 0..1 layout space */
layout(location = 1) in vec4 in_color; /* r, g, b, a */

layout(location = 0) out vec4 v_color;

void main()
{
    vec2 corners[6] = vec2[](
        vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(0.0, 1.0),
        vec2(0.0, 1.0), vec2(1.0, 0.0), vec2(1.0, 1.0)
    );
    vec2 corner = corners[gl_VertexIndex % 6];
    vec2 p = in_rect.xy + corner * in_rect.zw;
    vec2 ndc = p * 2.0 - 1.0;
    gl_Position = vec4(ndc, 0.0, 1.0);
    v_color = in_color;
}
