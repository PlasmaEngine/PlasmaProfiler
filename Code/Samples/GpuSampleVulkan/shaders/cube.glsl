// The cube, from the vertex id.

layout(set = 0, binding = 1, std430) readonly buffer Instances
{
  Instance instances[];
};

const vec3 kFaces[24] = vec3[](
  vec3(1, -1, -1), vec3(1, 1, -1), vec3(1, 1, 1), vec3(1, -1, 1),
  vec3(-1, -1, 1), vec3(-1, 1, 1), vec3(-1, 1, -1), vec3(-1, -1, -1),
  vec3(-1, 1, -1), vec3(-1, 1, 1), vec3(1, 1, 1), vec3(1, 1, -1),
  vec3(-1, -1, 1), vec3(-1, -1, -1), vec3(1, -1, -1), vec3(1, -1, 1),
  vec3(1, -1, 1), vec3(1, 1, 1), vec3(-1, 1, 1), vec3(-1, -1, 1),
  vec3(-1, -1, -1), vec3(-1, 1, -1), vec3(1, 1, -1), vec3(1, -1, -1));
const vec3 kNormals[6] = vec3[](vec3(1, 0, 0), vec3(-1, 0, 0), vec3(0, 1, 0), vec3(0, -1, 0), vec3(0, 0, 1), vec3(0, 0, -1));
const uint kCorner[6] = uint[](0u, 1u, 2u, 0u, 2u, 3u);

vec4 WorldPosition(uint vid, uint iid, out uint face)
{
  face = vid / 6u;
  vec3 local = kFaces[face * 4u + kCorner[vid % 6u]] * 0.5;
  return instances[iid].world * vec4(local, 1);
}
