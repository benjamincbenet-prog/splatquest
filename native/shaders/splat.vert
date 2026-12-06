#version 450
// One instanced quad per splat, drawn back to front; project.comp already did the math.

struct Projected { vec2 c; uint a1; uint a2; uint rgba; float depth; };
layout(std430, set = 0, binding = 4) readonly buffer Proj { Projected proj[]; };
layout(push_constant) uniform PC { uint eye; uint capacity; } pc;

layout(location = 0) out mediump vec4 vColor;
layout(location = 1) out mediump vec2 vUv;

void main() {
  Projected p = proj[pc.eye * pc.capacity + gl_InstanceIndex];
  if (p.c.x > 50.0) {
    gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
    return;
  }
  vec4 color = unpackUnorm4x8(p.rgba);
  // Same extent (in standard deviations) project.comp sized the quad with.
  float k = min(2.8284, sqrt(2.0 * log(max(color.a * 255.0, 1.0))));
  vec2 corner = vec2(float(gl_VertexIndex & 1) * 2.0 - 1.0, float(gl_VertexIndex >> 1) * 2.0 - 1.0);
  vec2 off = corner.x * unpackHalf2x16(p.a1) + corner.y * unpackHalf2x16(p.a2);
  gl_Position = vec4(p.c + off, p.depth, 1.0);
  vUv = corner * k;
  vColor = color;
}
