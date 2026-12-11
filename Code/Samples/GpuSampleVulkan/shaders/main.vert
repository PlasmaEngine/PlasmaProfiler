#version 450
#include "common.glsl"
#include "cube.glsl"

layout(location = 0) out vec3 outNormal;
layout(location = 1) out vec4 outColor;
layout(location = 2) out vec4 outShadow;

void main()
{
  uint face;
  uint iid = uint(gl_InstanceIndex);
  vec4 world = WorldPosition(uint(gl_VertexIndex), iid, face);
  gl_Position = world * viewProj;
  outNormal = mat3(instances[iid].world) * kNormals[face];
  outColor = instances[iid].color;
  outShadow = world * lightViewProj;
}
