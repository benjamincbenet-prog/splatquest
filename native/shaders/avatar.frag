#version 450
layout(set = 1, binding = 0) uniform sampler2D baseColor;
layout(push_constant) uniform PC {
  mat4 viewProj;
  vec4 color;
  vec4 misc;  // x: joint base, y: textured, z: linear output, w: alpha cutoff
  vec4 plane;
} pc;
layout(location = 0) in vec3 vNrm;
layout(location = 1) in vec2 vUv;
layout(location = 2) in float vFront;
layout(location = 0) out vec4 outColor;

void main() {
  if (vFront < 0.0) discard;
  vec4 c = pc.color;
  if (pc.misc.y > 0.5) c *= texture(baseColor, vUv);
  if (pc.misc.w > 0.0 && c.a < pc.misc.w) discard;
  // Soft key light from above plus plenty of ambient: splat scenes have baked lighting, so
  // avatars should look evenly lit rather than shaded by a scene light we don't know.
  vec3 n = normalize(vNrm);
  float light = 0.62 + 0.38 * max(dot(n, normalize(vec3(0.3, 1.0, 0.45))), 0.0);
  vec3 rgb = c.rgb * light;
  if (pc.misc.z > 0.5) rgb = pow(rgb, vec3(2.2));
  outColor = vec4(rgb, 1.0);
}
