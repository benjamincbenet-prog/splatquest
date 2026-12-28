#version 450
// Linear-blend skinned avatar meshes. Rigid (unskinned) meshes use one joint with weight 1.

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNrm;
layout(location = 2) in vec2 inUv;
layout(location = 3) in uvec4 inJoints;
layout(location = 4) in vec4 inWeights;

layout(std430, set = 0, binding = 6) readonly buffer Joints { mat4 joints[]; };
layout(push_constant) uniform PC {
  mat4 viewProj;
  vec4 color;
  vec4 misc;  // x: joint base, y: textured, z: linear output, w: alpha cutoff
  vec4 plane; // mirrors: only what's in front of this world-space plane (zero: everything)
} pc;

layout(location = 0) out vec3 vNrm;
layout(location = 1) out vec2 vUv;
layout(location = 2) out float vFront;

void main() {
  uint base = uint(pc.misc.x);
  mat4 skin = inWeights.x * joints[base + inJoints.x] + inWeights.y * joints[base + inJoints.y] +
              inWeights.z * joints[base + inJoints.z] + inWeights.w * joints[base + inJoints.w];
  vec4 world = skin * vec4(inPos, 1.0);
  vNrm = mat3(skin) * inNrm;
  vUv = inUv;
  vFront = dot(pc.plane, vec4(world.xyz, 1.0));
  gl_Position = pc.viewProj * world;
}
