#version 450
layout(location = 0) in vec4 vColor;
layout(location = 1) in vec2 vUv;
layout(location = 0) out vec4 outColor;

void main() {
  float g = dot(vUv, vUv);
  if (g > 9.0) discard;
  float alpha = vColor.a * exp(-0.5 * g);
  if (alpha < 1.0 / 255.0) discard;
  outColor = vec4(vColor.rgb * alpha, alpha);  // premultiplied, blended ONE / ONE_MINUS_SRC_ALPHA
}
