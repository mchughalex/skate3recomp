// Particle effects (the game's "lion" particle renderer: lionREC_RenderVS/PS, the material created by
// sub_82D9BC38 with hash FNV-1("lionREC") = EA0DD1CF). Skate 3's compiled shaders are the same microcode
// as Skate 2's, whose source ships in Skate 2's render.big (lionREC.fx):
//   VS: ProjPos = mul(float4(ObjPos, 1), g_matVP); Color = In.Color; UV = In.UV  (no fog, no lighting)
//   PS: return tex2D(i_textureSampler, UV) * Color
// lionREC.xml (pass 0): SRCALPHA / INVSRCALPHA, ALPHATEST GREATEREQUAL 1, ZENABLE, ZWRITE off.
// The particle vertices are CPU-simulated in world space (sub_82D9BEA0 draws one quad list per effect
// type); CaptureParticleDraw expands them into triangles of 40-byte vertices {float4 world (w = 1),
// float2 uv, float4 colour} and the VS here projects them with the scene's (smoothed) view_proj rows.
// The game draws them inside the scene pass right after the crowd impostors, on top of scene shaders that
// already ran the tone chain; lionREC itself has none, so its colour is the displayed value. HDR=1: the
// scene target holds the chain's input, so the colour encodes through the chain's exact inverse (as
// spline.hlsl) and the host tonemap restores it.
// SPIR-V: tools/generate_particle_spirv.py.
cbuffer C : register(b0) {
  float4 vp0;  // scene view_proj rows (row-vector: clip = x*vp0+y*vp1+z*vp2+w*vp3)
  float4 vp1;
  float4 vp2;
  float4 vp3;
  float4 gate;  // x = 1: the texture's fetch constant wraps (else clamps); z/w = showcase blackout gate
                // (split x in output pixels, left|right visibility bits), as spline.hlsl
};
Texture2D<float4> tex : register(t0);
SamplerState smp_wrap : register(s0);
SamplerState smp_clamp : register(s1);
struct VSOut {
  float4 pos : SV_Position;
  float2 uv : TEXCOORD0;
  float4 color : TEXCOORD1;
};
VSOut vs_main(float4 p : POSITION, float2 uv : TEXCOORD0, float4 color : TEXCOORD1) {
  VSOut o;
  o.pos = p.x * vp0 + p.y * vp1 + p.z * vp2 + p.w * vp3;
  o.uv = uv;
  o.color = color;
  return o;
}
float3 ParticleOut(float3 c) {
#ifdef HDR
  float3 tm = c * c * (2.0 / (1.41 * 1.41));
  float3 lo = 1.0 - sqrt(saturate(1.0 - tm));
  float3 hi = 4.0 * tm - 3.0;
  return lerp(lo, hi, step(1.0, tm));  // per-channel select (fxc + dxc)
#else
  return c;
#endif
}
#ifndef SHOWCASE
#define SHOWCASE 0
#endif
bool ParticleVisible(float px_x) {
#if SHOWCASE
  int bits = (int)(gate.w + 0.5);
  return ((px_x < gate.z ? 1 : 2) & bits) != 0;
#else
  return true;
#endif
}
float4 ps_main(VSOut i) : SV_Target {
  if (!ParticleVisible(i.pos.x)) {
    clip(-1.0);
  }
  float4 t = gate.x > 0.5 ? tex.Sample(smp_wrap, i.uv) : tex.Sample(smp_clamp, i.uv);
  float4 c = t * i.color;
  // ALPHATESTENABLE, ALPHAFUNC GREATEREQUAL, ALPHAREF 1 (of 255).
  clip(c.a * 255.0 - 0.5);
  return float4(ParticleOut(saturate(c.rgb)), c.a);
}
