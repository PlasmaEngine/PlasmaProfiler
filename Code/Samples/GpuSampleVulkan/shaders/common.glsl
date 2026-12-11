// Shared by the sample's shaders. Matrices are row-major and multiply row vectors (v * M), as in the D3D12 sample, and
// the viewport is flipped, so both samples use the same math.

layout(set = 0, binding = 0, std140) uniform Frame
{
  layout(row_major) mat4 viewProj;
  layout(row_major) mat4 lightViewProj;
  vec4 lightDir;
  float time;
  uint gridX, gridY, gridZ;
  uint computeWork, shadeWork;
  float spacing;
  uint instanceCount;
};

struct Instance
{
  mat4 world; // column k holds row k of the D3D12 sample's matrix: world * v there is mul(v, world) here
  vec4 color;
};
