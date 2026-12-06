#version 450
// One instanced quad per splat, drawn back to front in the order the sorter produced.

layout(std140, set = 0, binding = 0) uniform Frame {
  mat4 modelView[2];
  mat4 proj[2];
  vec4 viewport[2];  // width, height, focal x, focal y (pixels; focal y is negative: Vulkan y points down)
  vec4 params;       // x: splat size multiplier, y: 1 = convert output to linear
} F;

struct Splat { vec3 pos; uint rgba; uint q01; uint q23; uint s01; uint s2; };
layout(std430, set = 0, binding = 1) readonly buffer Splats { Splat splats[]; };
layout(std430, set = 0, binding = 2) readonly buffer Order { uint order[]; };
layout(push_constant) uniform PC { uint eye; } pc;

layout(location = 0) out vec4 vColor;
layout(location = 1) out vec2 vUv;

void cull() { gl_Position = vec4(0.0, 0.0, 2.0, 1.0); }

void main() {
  Splat s = splats[order[gl_InstanceIndex]];
  uint eye = pc.eye;
  vec4 t = F.modelView[eye] * vec4(s.pos, 1.0);
  float z = -t.z;
  if (z < 0.02) { cull(); return; }
  vec4 clip = F.proj[eye] * t;
  vec2 ndc = clip.xy / clip.w;
  if (any(greaterThan(abs(ndc), vec2(1.3)))) { cull(); return; }

  vec4 color = unpackUnorm4x8(s.rgba);
  vec4 q = normalize(vec4(unpackSnorm2x16(s.q01), unpackSnorm2x16(s.q23)));  // x y z w
  vec3 sc = vec3(unpackHalf2x16(s.s01), unpackHalf2x16(s.s2).x) * F.params.x;
  float x = q.x, y = q.y, qz = q.z, w = q.w;
  mat3 R = mat3(1.0 - 2.0 * (y * y + qz * qz), 2.0 * (x * y + w * qz), 2.0 * (x * qz - w * y),
                2.0 * (x * y - w * qz), 1.0 - 2.0 * (x * x + qz * qz), 2.0 * (y * qz + w * x),
                2.0 * (x * qz + w * y), 2.0 * (y * qz - w * x), 1.0 - 2.0 * (x * x + y * y));
  mat3 M = R * mat3(sc.x, 0.0, 0.0, 0.0, sc.y, 0.0, 0.0, 0.0, sc.z);
  mat3 W = mat3(F.modelView[eye]);
  mat3 V = W * (M * transpose(M)) * transpose(W);

  float fx = F.viewport[eye].z, fy = F.viewport[eye].w;
  // Clamp the off-axis terms like the reference 3DGS rasterizer, so splats at the edge don't blow up.
  vec2 lim = 1.3 * abs(vec2(1.0 / F.proj[eye][0][0], 1.0 / F.proj[eye][1][1])) + abs(vec2(F.proj[eye][2][0] / F.proj[eye][0][0], F.proj[eye][2][1] / F.proj[eye][1][1]));
  vec2 txy = clamp(t.xy / z, -lim, lim) * z;
  mat3 J = mat3(fx / z, 0.0, 0.0,
                0.0, fy / z, 0.0,
                fx * txy.x / (z * z), fy * txy.y / (z * z), 0.0);
  mat3 cov = J * V * transpose(J);
  float a = cov[0][0] + 0.3, b = cov[0][1], c = cov[1][1] + 0.3;

  float mid = 0.5 * (a + c);
  float rad = length(vec2(0.5 * (a - c), b));
  float l1 = mid + rad, l2 = max(mid - rad, 0.05);
  vec2 axis = abs(b) > 1e-7 ? normalize(vec2(b, l1 - a)) : (a >= c ? vec2(1.0, 0.0) : vec2(0.0, 1.0));
  float r1 = min(3.0 * sqrt(l1), 2048.0), r2 = min(3.0 * sqrt(l2), 2048.0);

  vec2 corner = vec2(float(gl_VertexIndex & 1) * 2.0 - 1.0, float(gl_VertexIndex >> 1) * 2.0 - 1.0);
  vec2 off = corner.x * axis * r1 + corner.y * vec2(-axis.y, axis.x) * r2;
  gl_Position = vec4(ndc + off / (0.5 * F.viewport[eye].xy), 0.5, 1.0);
  vUv = corner * 3.0;
  vColor = vec4(F.params.y > 0.5 ? pow(color.rgb, vec3(2.2)) : color.rgb, color.a);
}
