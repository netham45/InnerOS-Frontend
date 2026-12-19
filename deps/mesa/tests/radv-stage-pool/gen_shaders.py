#!/usr/bin/env python3
"""Writes ue_surface.vert and ue_surface.frag, the host benchmark's shader pair (bench.c).

The pair has the shape of a UE-style opaque material pass: a skinned, wind-animated vertex shader with ten interpolants, and a forward-lit PBR pixel shader with parallax
occlusion mapping, detail normals, a GGX light loop with spot cones, PCF shadows, ambient SH, emissive, fog and three render targets.  The loops are written out (the way a
material compiler emits them), so the code size, and with it the compile time, scales with the counts below instead of depending on how far NIR unrolls a loop.  The only
specialization constant is K (one per stage): it changes literals, so every variant of the benchmark is a distinct, full compile that no cache can answer.

usage: gen_shaders.py <out dir> [lights pom_steps pcf_radius wind_iters influences]
"""
import sys

out = sys.argv[1]
lights, pom, pcf, wind, infl = (int(x) for x in sys.argv[2:7]) if len(sys.argv) >= 7 else (16, 16, 3, 8, 4)

VS_HEAD = """#version 450
layout(constant_id = 0) const float K = 1.0;
layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec4 inTangent;
layout(location = 3) in vec2 inUV0;
layout(location = 4) in vec2 inUV1;
layout(location = 5) in vec4 inColor;
layout(location = 6) in uvec4 inBoneIdx;
layout(location = 7) in vec4 inBoneW;
layout(set = 0, binding = 0, std140) uniform View {
   mat4 viewProj; mat4 prevViewProj; mat4 model; vec4 camPos; vec4 time; vec4 windParams[8]; mat4 bones[64];
} u;
layout(location = 0) out vec4 vWorldPos;
layout(location = 1) out vec4 vNormal;
layout(location = 2) out vec4 vTangent;
layout(location = 3) out vec4 vUV;
layout(location = 4) out vec4 vColor;
layout(location = 5) out vec4 vPrevClip;
layout(location = 6) out vec4 vClip;
layout(location = 7) out vec4 vViewDir;
layout(location = 8) out vec4 vLightUV;
layout(location = 9) out vec4 vFog;
void main()
{
   vec4 pos = vec4(inPos, 1.0);
   mat4 skin = mat4(0.0);
   float wsum = 0.0;
"""

VS_TAIL = """   skin = wsum > 0.0 ? skin / wsum : mat4(1.0);
   vec4 skinned = skin * pos;
   vec3 sn = normalize(mat3(skin) * inNormal);
   vec3 st = normalize(mat3(skin) * inTangent.xyz);
   vec4 world = u.model * skinned;
   vec3 d = vec3(0.0);
   float phase = inColor.g * 6.2831;
"""

VS_END = """   world.xyz += K * d * inColor.r;
   vec4 clip = u.viewProj * world;
   vWorldPos = vec4(world.xyz, clip.w);
   vNormal = vec4(normalize(mat3(u.model) * sn), inTangent.w);
   vTangent = vec4(normalize(mat3(u.model) * st), 1.0);
   vUV = vec4(inUV0, inUV1);
   vColor = inColor;
   vPrevClip = u.prevViewProj * world;
   vClip = clip;
   vViewDir = vec4(normalize(u.camPos.xyz - world.xyz), length(u.camPos.xyz - world.xyz));
   vLightUV = vec4(world.xz * 0.01 + 0.5, world.y * 0.01, 1.0);
   vFog = vec4(exp(-vViewDir.w * 0.002), pow(clamp(world.y * 0.01, 0.0, 1.0), 2.2), K, 0.0);
   gl_Position = clip;
}
"""

FS_HEAD = """#version 450
layout(constant_id = 0) const float K = 1.0;
layout(set = 0, binding = 1) uniform sampler2D tex[8];
layout(set = 0, binding = 2) uniform sampler2DShadow shadowMap;
layout(set = 0, binding = 3, std140) uniform Lights { vec4 pos[32]; vec4 color[32]; vec4 dir[32]; mat4 shadowVP; vec4 ambient[9]; } L;
layout(location = 0) in vec4 vWorldPos;
layout(location = 1) in vec4 vNormal;
layout(location = 2) in vec4 vTangent;
layout(location = 3) in vec4 vUV;
layout(location = 4) in vec4 vColor;
layout(location = 5) in vec4 vPrevClip;
layout(location = 6) in vec4 vClip;
layout(location = 7) in vec4 vViewDir;
layout(location = 8) in vec4 vLightUV;
layout(location = 9) in vec4 vFog;
layout(location = 0) out vec4 outColor;
layout(location = 1) out vec4 outNormal;
layout(location = 2) out vec4 outVelocity;
const float PI = 3.14159265;
float dist_ggx(float nh, float a) { float a2 = a * a; float d = nh * nh * (a2 - 1.0) + 1.0; return a2 / (PI * d * d); }
float geo_smith(float nv, float nl, float r) { float k = (r + 1.0) * (r + 1.0) / 8.0; return (nv / (nv * (1.0 - k) + k)) * (nl / (nl * (1.0 - k) + k)); }
vec3 fresnel(float c, vec3 f0) { return f0 + (1.0 - f0) * pow(1.0 - c, 5.0); }
void main()
{
   vec3 N0 = normalize(vNormal.xyz);
   vec3 T = normalize(vTangent.xyz - N0 * dot(N0, vTangent.xyz));
   vec3 B = cross(N0, T) * vNormal.w;
   mat3 TBN = mat3(T, B, N0);
   vec3 V = normalize(vViewDir.xyz);
   vec3 viewTS = transpose(TBN) * V;
"""

with open(f"{out}/ue_surface.vert", "w") as f:
    f.write(VS_HEAD)
    for i in range(infl):
        f.write(f"   {{ float w = inBoneW[{i % 4}]; skin += u.bones[(inBoneIdx[{i % 4}] + {i // 4}u) & 63u] * w; wsum += w; }}\n")
    f.write(VS_TAIL)
    for i in range(wind):
        f.write(f"   {{ vec4 w = u.windParams[{i & 7}]; float fr = {1.0 + 1.03 * i:.3f}; d += {0.55 ** i:.4f} * w.xyz * sin(dot(world.xz, w.zw * fr) + u.time.x * w.w * fr + phase * {i + 1}.0); "
                f"d.y += {0.25 * 0.55 ** i:.4f} * cos(world.y * fr * 1.7 + u.time.y + phase); }}\n")
    f.write(VS_END)

with open(f"{out}/ue_surface.frag", "w") as f:
    f.write(FS_HEAD)
    f.write(f"   float step = {1.0 / pom:.5f};\n   vec2 delta = viewTS.xy / max(viewTS.z, 0.2) * 0.05 * step;\n   float depth = 0.0;\n   vec2 cur = vUV.xy;\n   float h = texture(tex[3], cur).a;\n")
    for i in range(pom):
        f.write(f"   if (depth < h) {{ cur -= delta; h = textureLod(tex[3], cur, 0.0).a; depth += step; }}\n")
    f.write("""   vec2 uv = cur;
   vec4 albedo = texture(tex[0], uv) * vColor;
   vec3 nm = texture(tex[1], uv).xyz * 2.0 - 1.0;
   vec3 detail = texture(tex[4], uv * 8.0).xyz * 2.0 - 1.0;
   nm = normalize(vec3(nm.xy + detail.xy * 0.5, nm.z));
   vec3 N = normalize(TBN * nm);
   vec3 orm = texture(tex[2], uv).xyz;
   float ao = orm.x * texture(tex[5], vUV.zw).r;
   float rough = clamp(orm.y * K, 0.04, 1.0);
   float metal = orm.z;
   vec3 f0 = mix(vec3(0.04), albedo.rgb, metal);
   vec3 diffuseColor = albedo.rgb * (1.0 - metal);
   vec3 Lo = vec3(0.0);
   float nv = max(dot(N, V), 1e-4);
""")
    for i in range(lights):
        li = i % 32
        f.write(f"""   {{
      vec3 toL = L.pos[{li}].xyz - vWorldPos.xyz + vec3({i}.0 * 0.013, {i}.0 * 0.007, 0.0);
      float d2 = dot(toL, toL);
      vec3 Ld = toL * inversesqrt(d2);
      float att = clamp(1.0 - d2 * L.pos[{li}].w * L.pos[{li}].w, 0.0, 1.0);
      att *= att;
      float cone = clamp((dot(-Ld, L.dir[{li}].xyz) - L.dir[{li}].w) * 8.0, 0.0, 1.0);
      vec3 H = normalize(Ld + V);
      float nl = max(dot(N, Ld), 0.0), nh = max(dot(N, H), 0.0), vh = max(dot(V, H), 0.0);
      vec3 F = fresnel(vh, f0);
      vec3 spec = dist_ggx(nh, rough * rough) * geo_smith(nv, nl, rough) * F / max(4.0 * nv * nl, 1e-3);
      Lo += ((1.0 - F) * (1.0 - metal) * diffuseColor / PI + spec) * L.color[{li}].rgb * nl * att * cone;
   }}
""")
    f.write("""   vec4 sp = L.shadowVP * vec4(vWorldPos.xyz, 1.0);
   vec3 sc = sp.xyz / sp.w * 0.5 + 0.5;
   float sh = 0.0;
""")
    for y in range(-pcf, pcf + 1):
        for x in range(-pcf, pcf + 1):
            f.write(f"   sh += texture(shadowMap, vec3(sc.xy + vec2({x}.0, {y}.0) / 2048.0, sc.z - 0.0008));\n")
    f.write(f"   sh /= {float((2 * pcf + 1) ** 2):.1f};\n   Lo *= mix(1.0, sh, 0.9);\n   vec3 amb = vec3(0.0);\n")
    for i in range(9):
        f.write(f"   amb += L.ambient[{i}].rgb * {0.282 if i == 0 else 0.4} * (N[{i % 3}] * {1.0 if i < 3 else 0.5} + 0.5);\n")
    f.write("""   vec3 color = Lo + amb * diffuseColor * ao + texture(tex[6], uv).rgb * texture(tex[6], uv).a * 4.0;
   color = mix(vec3(0.5, 0.6, 0.7) * vFog.y, color, vFog.x);
   color = color / (color + 1.0);
   color = pow(color, vec3(1.0 / 2.2));
   outColor = vec4(color, albedo.a);
   outNormal = vec4(N * 0.5 + 0.5, rough);
   vec2 a = vClip.xy / vClip.w, b = vPrevClip.xy / vPrevClip.w;
   outVelocity = vec4((a - b) * 0.5, metal, ao);
}
""")
