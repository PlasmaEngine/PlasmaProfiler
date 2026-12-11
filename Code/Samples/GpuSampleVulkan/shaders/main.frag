#version 450
#include "common.glsl"

layout(set = 0, binding = 2) uniform sampler2DShadow shadowMap;

layout(location = 0) in vec3 inNormal;
layout(location = 1) in vec4 inColor;
layout(location = 2) in vec4 inShadow;
layout(location = 0) out vec4 outColor;

void main()
{
  vec3 n = normalize(inNormal);
  float ndl = clamp(dot(n, -lightDir.xyz), 0.0, 1.0);
  vec3 sp = inShadow.xyz / inShadow.w;
  vec2 uv = sp.xy * vec2(0.5, -0.5) + 0.5;
  float lit = 0.0;
  for (int y = -2; y <= 2; ++y)
    for (int x = -2; x <= 2; ++x)
      lit += texture(shadowMap, vec3(uv + vec2(x, y) / 2048.0, sp.z - 0.0015));
  lit /= 25.0;

  vec3 c = inColor.rgb * (0.18 + 0.82 * ndl * lit);

  // extra shading work, so the pass has a cost worth measuring
  vec3 acc = vec3(0);
  for (uint k = 0u; k < shadeWork; ++k)
    acc += sin(c * float(k + 1u) + time) * 0.00002;
  outColor = vec4(c + acc, 1);
}
