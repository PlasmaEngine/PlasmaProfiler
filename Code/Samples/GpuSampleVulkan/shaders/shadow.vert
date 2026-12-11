#version 450
#include "common.glsl"
#include "cube.glsl"

void main()
{
  uint face;
  gl_Position = WorldPosition(uint(gl_VertexIndex), uint(gl_InstanceIndex), face) * lightViewProj;
}
