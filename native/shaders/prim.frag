#version 450
layout(set = 0, binding = 3) uniform sampler2D panelTex;
layout(set = 0, binding = 5) uniform sampler2D labelTex;
layout(push_constant) uniform PC {
  mat4 mvp;
  vec4 color;
  vec4 misc;
  vec4 uv;
} pc;
layout(location = 0) in vec2 vUv;
layout(location = 1) in float vShade;
layout(location = 0) out vec4 outColor;

void main() {
  vec4 c = pc.color;
  if (pc.misc.x > 1.5) c.rgb *= mix(1.25, 0.8, vUv.y);  // mirror glass: soft top-down gradient
  else if (pc.misc.x > 0.5) c *= pc.misc.z > 0.5 ? texture(labelTex, vUv) : texture(panelTex, vUv);
  c.rgb *= vShade;
  if (pc.misc.y > 0.5) c.rgb = pow(c.rgb, vec3(2.2));
  outColor = vec4(c.rgb * c.a, c.a);
}
