// Contest crowd impostors (Skate 3 crowdimposter_default, from its disassembled microcode).
// SPIR-V: tools/generate_crowd_spirv.py.
// Skate 3 renders a large crowd's characters into an impostor atlas (the "Crowd Target Render" resolves,
// read back into guest memory for the native decoder: rex/graphics/app_readback.h) and draws every member
// as one textured quad. The guest VS (rows c9-c12 i_matModelTarget, c5-c8 i_matModelView, c13/c14
// i_matTexture, fog from g_vViewPos c4 / g_FogK1 c15 / g_FogColour c16) is evaluated on the CPU at capture
// (CaptureCrowdDraw): world positions, atlas UVs and the per-vertex fog; the VS here projects them with
// the scene's (smoothed) view_proj rows, like the spline pass.
// PS (exact): d = i_diffuse (t3 in the game), colorized = d.r * i_colorize_red + d.b * i_colorize_blue,
// imposter = (1 - d.a) * colorized + d.a * d.rgb, lit = imposter * shade * fog.a + fog.rgb, then the shared
// fog / tone chain (PS_Fog_Bloom_Tone, exposure 1); alpha = i_stencil.b (t4 in the game).
// shade = the game's static world-shadow term s * 0.5 + 0.5 (shadowWorld, 4-tap PCF, floored by
// g_CSMSelfBias.w); not ported yet: misc.x carries 1 (unshadowed).
cbuffer C : register(b0) {
  float4 vp0;  // scene view_proj rows (row-vector: clip = x*vp0+y*vp1+z*vp2+w*vp3)
  float4 vp1;
  float4 vp2;
  float4 vp3;
  float4 colorize_red;   // i_colorize_red (PS c0)
  float4 colorize_blue;  // i_colorize_blue (PS c1)
  float4 misc;           // x = shade, yzw spare
};
Texture2D<float4> diffuse : register(t0);
Texture2D<float4> stencil : register(t1);
SamplerState smp_clamp : register(s1);
struct VSOut {
  float4 pos : SV_Position;
  float2 uv : TEXCOORD0;
  float4 fog : TEXCOORD1;  // rgb = g_FogColour * f, a = 1 + g_FogColour.w * f
};
VSOut vs_main(float4 p : POSITION, float2 uv : TEXCOORD0, float4 fog : TEXCOORD1) {
  VSOut o;
  o.pos = p.x * vp0 + p.y * vp1 + p.z * vp2 + p.w * vp3;
  o.uv = uv;
  o.fog = fog;
  return o;
}
// The scene's tone chain output (scene_common.hlsli ToneOut, reduced = false): under HDR the scene target
// holds the chain's input and the host tonemap pass applies it.
float4 CrowdToneOut(float3 xe, float a) {
#ifdef HDR
  return float4(max(xe, 0.0), a);
#else
  float3 t1 = saturate(1.0 - xe);
  float3 tm = max(xe * 0.25 + 0.75, 1.0) - t1 * t1;
  return float4(saturate(sqrt(max(tm * 0.5, 0.0)) * 1.41), a);
#endif
}
// crowdimposter.fx (Skate 2 ships the source; Skate 3's microcode matches): outcolor.a = cStencil.b, and the
// material (crowdimposter.xml) alpha-tests it GREATEREQUAL 30 and blends SRCALPHA / INVSRCALPHA (colour write
// RGB, depth write on): the pipeline (EnsureCrowdPso) blends, this clips below 30/255.
float4 ps_main(VSOut i) : SV_Target {
  float a = stencil.Sample(smp_clamp, i.uv).b;
  clip(a * 255.0 - 29.5);
  float4 d = diffuse.Sample(smp_clamp, i.uv);
  float3 colorized = d.r * colorize_red.rgb + d.b * colorize_blue.rgb;
  float3 imposter = (1.0 - d.a) * colorized + d.a * d.rgb;
  float3 lit = imposter * (misc.x * i.fog.a) + i.fog.rgb;
  return CrowdToneOut(lit, a);
}
