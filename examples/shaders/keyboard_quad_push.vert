#version 450

/* Same vertex-buffer-free unit-quad trick as keyboard_quad.vert, but the
 * per-quad rect+color arrive via push constants instead of a per-instance
 * vertex buffer, so one draw call renders exactly one KBCQuad and the
 * caller never needs host-visible mapped device memory at all. Used by
 * the Android demo (examples/android_vulkan_window/android_vulkan_window.c)
 * where mapping device memory was found unreliable on at least one
 * emulator/ICD combination; the desktop demo still uses the simpler
 * instanced-buffer keyboard_quad.vert/.frag. */

layout(push_constant) uniform Quad {
    vec4 rect;   /* x, y, w, h in 0..1 layout space */
    vec4 color;  /* r, g, b, a */
} pc;

layout(location = 0) out vec4 v_color;

void main()
{
    vec2 corners[6] = vec2[6](
        vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(0.0, 1.0),
        vec2(0.0, 1.0), vec2(1.0, 0.0), vec2(1.0, 1.0)
    );
    vec2 local = corners[gl_VertexIndex % 6];
    vec2 pos01 = pc.rect.xy + local * pc.rect.zw;
    vec2 ndc = pos01 * 2.0 - 1.0;
    gl_Position = vec4(ndc, 0.0, 1.0);
    v_color = pc.color;
}
