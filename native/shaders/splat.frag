#version 450
// No discard: on tiled GPUs it costs more than blending a zero (premultiplied) fragment.
layout(location = 0) in mediump vec4 vColor;
layout(location = 1) in mediump vec2 vUv;
layout(location = 0) out mediump vec4 outColor;

void main() {
  mediump float alpha = vColor.a * exp(-0.5 * dot(vUv, vUv));
  outColor = vec4(vColor.rgb * alpha, alpha);  // premultiplied, blended ONE / ONE_MINUS_SRC_ALPHA
}
