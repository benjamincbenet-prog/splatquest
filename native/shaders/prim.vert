#version 450
// Unit cube (36 vertices, -0.5..0.5) or unit quad (6 vertices, -0.5..0.5 in xy) from the vertex index.
layout(push_constant) uniform PC {
  mat4 mvp;
  vec4 color;
  vec4 misc;  // x: 0 = cube, 1 = textured quad, 2 = mirror glass, 3 = mirror glass at infinite depth; y: 1 = convert output to linear; z: texture
  vec4 uv;    // quads: u0 v0 u1 v1
} pc;
layout(location = 0) out vec2 vUv;
layout(location = 1) out float vShade;

const vec3 N[6] = vec3[](vec3(1, 0, 0), vec3(-1, 0, 0), vec3(0, 1, 0), vec3(0, -1, 0), vec3(0, 0, 1), vec3(0, 0, -1));
const vec2 Q[6] = vec2[](vec2(0, 0), vec2(1, 0), vec2(1, 1), vec2(0, 0), vec2(1, 1), vec2(0, 1));

void main() {
  if (pc.misc.x > 0.5) {
    vec2 p = Q[gl_VertexIndex];
    vUv = mix(pc.uv.xy, pc.uv.zw, vec2(p.x, 1.0 - p.y));
    vShade = 1.0;
    gl_Position = pc.mvp * vec4(p - 0.5, 0.0, 1.0);
    if (pc.misc.x > 2.5) gl_Position.z = 0.0;  // reversed Z: 0 is the far end
    return;
  }
  int face = gl_VertexIndex / 6;
  vec2 p = Q[gl_VertexIndex % 6] - 0.5;
  vec3 n = N[face];
  vec3 u = abs(n.x) > 0.5 ? vec3(0, 1, 0) : vec3(1, 0, 0);
  vec3 v = cross(n, u);
  vec3 pos = n * 0.5 + u * p.x + v * p.y;
  vUv = vec2(0.0);
  vShade = 0.65 + 0.35 * max(dot(n, normalize(vec3(0.3, 1.0, 0.5))), 0.0);
  gl_Position = pc.mvp * vec4(pos, 1.0);
}
