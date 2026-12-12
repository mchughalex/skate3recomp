float HairWorldShadow(float3 wp) {
  if (overlay.w < 0.5) return 1.0;

  const int kHairShadowSize = 512;
  float4 p = float4(wp, 1.0);
  float2 uv = float2(dot(p, ch_sh[0]) * 0.5 + 0.5,
                     dot(p, ch_sh[1]) * -0.5 + 0.5);
  float depth = dot(p, ch_sh[2]);
  float2 st = uv * kHairShadowSize - 0.5;
  int2 base = int2(floor(st));
  float4 taps;
  taps.x = normal_map.Load(int3(clamp(base, 0, kHairShadowSize - 1), 0)).x >= depth;
  taps.y = normal_map.Load(int3(clamp(base + int2(1, 0), 0, kHairShadowSize - 1), 0)).x >= depth;
  taps.z = normal_map.Load(int3(clamp(base + int2(0, 1), 0, kHairShadowSize - 1), 0)).x >= depth;
  taps.w = normal_map.Load(int3(clamp(base + int2(1, 1), 0, kHairShadowSize - 1), 0)).x >= depth;
  float2 f = frac(st);
  return lerp(lerp(taps.x, taps.y, f.x), lerp(taps.z, taps.w, f.x), f.y);
}

// Character families: the game's own lighting in LINEAR space (diffuse is
// gamma -> square it), then the exact tone chain from the disassembly and
// the postfx uber's 1.41 scene multiplier (which the empirical world
// shading already folds into its constants; without it characters sit
// ~30% darker than their surroundings, measured on an F11 A/B pair).
float4 ShadeCharacter(VSOut i, float4 albedo) {
  float fam = cam_pos.w;
  float3 dlin = albedo.rgb * albedo.rgb;
  float3 cn = dot(i.nrm, i.nrm) > 0.01
                  ? normalize(i.nrm)
                  : normalize(cross(ddx(i.rpos), ddy(i.rpos)));
  float ndl = saturate(dot(cn, ch_light.xyz));
  float3 vd = -normalize(i.rpos);
  float3 lin;
  float out_a = 1.0;
  if (fam > 5.5) {
    // Traffic vehicles (vehicle.fx fam 6 body / vehicle_glass.fx fam 7
    // windows, disassembled from vehicle_defaultPS): paint recolor where
    // the diffuse green channel is below the mask threshold (red-channel
    // mask * colorize_red + blue-channel mask * colorize_blue, the taxi
    // yellow), key light + the livingworld flat ambient, phong specular
    // along the reflected sun, and an environment-cube reflection scaled
    // by fresnel and the gloss packed in the diffuse alpha. Glass keeps
    // only the reflection terms (its tint rows are zero) and blends at
    // the captured alpha. overlay.y > 0 = the material's cube resolved
    // at t6 (same convention as water).
    float3 sel;
    if (fam < 6.5) {
      sel = dlin.g > 0.001225
                ? dlin
                : ch_tintA.rgb * dlin.r + ch_tintB.rgb * dlin.b;
    } else {
      sel = ch_tintA.rgb;
    }
    // DXN panel normal map (the material's `normal` channel, riding the
    // macro slot; overlay.z > 0 = resolved). The vertex layout carries no
    // tangent frame, so build a screen-space cotangent frame from the
    // position/uv derivatives; it reproduces the authored panel shading
    // including mirrored UV islands. Skipping the map entirely shades the
    // hinged panels by their vertex normals, which face away from the sun
    // - the dark ambient-blue "misdrawn shadow" that stopped at the door
    // seam (verified against the ucode: flat map = the artifact, real
    // map = the emulated car).
    float3 vn = cn;
    if (overlay.z > 0.5) {
      // DXT5nm (overlay.w, from the resolved format) uses AG, the channels
      // vehicle_defaultPS reads; a DXN map keeps RG.
      float4 normal_sample = macro.Sample(smp, i.uv);
      float2 nm = (overlay.w > 0.5 ? normal_sample.ag : normal_sample.rg) * 2.0 - 1.0;
      // Use the calibrated screen tangent frame every other family uses
      // (negated U axis, raw V axis): the old unnegated frame ran the map's
      // x tilt backwards and lit baked panel curvature as dark blotches on
      // hoods and doors.
      float3 tt, bb;
      ScreenTangentFrame(cn, i.rpos, i.uv, tt, bb);
      vn = normalize(nm.x * tt + nm.y * bb +
                     cn * sqrt(saturate(1.0 - dot(nm, nm))));
    }
    float vndl = saturate(dot(vn, ch_light.xyz));
    float3 rfl = ch_light.xyz - 2.0 * dot(vn, ch_light.xyz) * vn;
    // The sun spec is gated on N.L >= 0 (the ucode multiplies the spec
    // term by an sge result); the cube reflection is not.
    float spec = pow(saturate(dot(vd, -rfl)), max(ch_sh[0].w, 1.0)) *
                 (dot(vn, ch_light.xyz) >= 0.0 ? 1.0 : 0.0);
    float fres = pow(1.0 - saturate(dot(vn, vd)), max(ch_light.w, 1.0));
    float3 cube = float3(0.0, 0.0, 0.0);
    if (overlay.y > 0.5) {
      // vehicle_defaultPS looks the cube up at (R.x, R.y, -R.z), R =
      // reflect(-V, N): its reflected eye vector has xy negated (c252.y =
      // -1), the same lookup convention as the world and water families.
      float3 rv = reflect(-vd, vn);
      cube = env_cube.Sample(smp, float3(rv.x, rv.y, -rv.z)).rgb;
      cube *= cube;  // the PS consumes the cube squared (linear space)
    }
    // Gloss = the diffuse alpha SQUARED: the ucode squares the whole
    // diffuse fetch (linear-space decode), alpha included; raw alpha
    // over-specs ~5x and mottles the body panels.
    float gloss = fam < 6.5 ? albedo.a * albedo.a : 1.0;
    // vehicle_defaultPS / vehicle_glass_defaultPS shadow direct diffuse and
    // key specular only (ambient and env reflection stay unshadowed):
    // shadow = min(CSM x (N.L >= 0), max(world shadow, g_CSMSelfBias.w)).
    float vehicle_shadow = min(
        SampleCsmShadowSoft(i.rpos + cam_pos.xyz, 0.012, cn, i.pos.xy) *
            (dot(vn, ch_light.xyz) >= 0.0 ? 1.0 : 0.0),
        max(SampleStaticSun(i.rpos + cam_pos.xyz, cn, i.pos.xy), ch_misc.z));
    lin = sel * (ch_key.rgb * vndl * vehicle_shadow + ch_amb.rgb) +
          (spec * ch_sh[0].rgb * vehicle_shadow + cube) * fres * gloss;
    out_a = ch_misc.x;
  } else if (fam > 3.5) {
    float3 ht = i.hair_tangent, hb = i.tanb.xyz;
    float3 hn = i.nrm;
    if (i.tanb.w < 0.5) {
      ScreenTangentFrame(cn, i.rpos, i.uv, ht, hb);
      hn = cn;
    }
    float2 nm = overlay.z > 0.5
                    ? macro.SampleBias(smp, i.uv, misc.y).ag * 2.0 - 1.0
                    : float2(0.0, 0.0);
    float3 mapped = normalize(nm.x * ht + nm.y * hb +
                              sqrt(abs(1.0 - dot(nm, nm))) * hn);
    // Hair uses the baked world map, with the material's own shadow floor.
    float shadow = max(HairWorldShadow(i.rpos + cam_pos.xyz), ch_tintA.w);
    if (fam < 4.5) {
      lin = CacHairLight(dlin, mapped, ht, vd, ch_light.xyz, shadow,
                        ch_amb.w, ch_key.rgb, ch_tintB.rgb, ch_light.w);
    } else {
      lin = DefaultHairLight(albedo * albedo, mapped, vd, ch_light.xyz,
                            shadow, ch_amb.w, float4(ch_key.rgb, ch_rim.w),
                            ch_ks, ch_rs, ch_rim.rgb, ch_misc.w, ch_tintA.x);
    }
    out_a = saturate(decal_art.Sample(smp, i.uv2).r * ch_tintB.w);
  } else if (fam > 2.5) {
    // livingworld pedestrians, exact from livingworld_stamp_defaultPS:
    // the diffuse is a stamp-mask atlas; red regions recolor with tintA,
    // blue with tintB (judged in linear space; real-color regions have green
    // above the threshold). Normal is an RGB tangent-space normal map whose
    // green channel is also the spec mask (smask = nm.y).
    float3 sel = dlin.g > 0.001225
                     ? dlin
                     : ch_tintA.rgb * dlin.r + ch_tintB.rgb * dlin.b;
    float3 pn = cn;
    float smask = 0.0;
    if (overlay.z > 0.5) {
      float3 nm = macro.SampleBias(smp, i.uv, misc.y).rgb * 2.0 - 1.0;
      float3 ptt, pbb;
      ScreenTangentFrame(cn, i.rpos, i.uv, ptt, pbb);
      float3 pm = nm.x * ptt + nm.y * pbb + nm.z * cn;
      pn = dot(pm, pm) > 1e-8 ? normalize(pm) : cn;
      smask = nm.y;
    }
    float pndl_u = dot(pn, ch_light.xyz);
    float pcsm = SampleCsmShadowSoft(i.rpos + cam_pos.xyz, 0.012, cn, i.pos.xy) *
                 (pndl_u >= 0.0 ? 1.0 : 0.0);
    float psh = min(pcsm, max(SampleStaticSun(i.rpos + cam_pos.xyz, cn, i.pos.xy),
                              ch_misc.z));
    float3 plit = ch_key.rgb * saturate(pndl_u) * psh + ch_amb.rgb;
    float3 pspec = float3(0.0, 0.0, 0.0);
    if (ch_ks.w > 0.0) {
      float fb = 1.0 - saturate(dot(pn, vd));
      float kfres = pow(max(fb, 1e-6), ch_rim.w);
      float rfres = pow(max(fb, 1e-6), ch_misc.w);
      float3 rd = normalize(ch_light.xyz * float3(-1.0, 0.2, -1.0) - vd);
      plit += ch_rim.rgb * saturate(saturate(dot(pn, rd)) * rfres);
      float3 kr = ch_light.xyz - 2.0 * pndl_u * pn;
      float ks = pow(saturate(dot(vd, -kr)), ch_ks.w) * psh;
      float3 rr = rd - 2.0 * dot(pn, rd) * pn;
      float rs = pow(saturate(dot(vd, -rr)), ch_rs.w);
      pspec = saturate((ks * ch_ks.rgb * kfres + rs * ch_rs.rgb * rfres) * smask);
    }
    lin = (sel * plit + pspec) * (ch_light.w > 0.25 ? ch_light.w : 1.0);
    // livingworld_stamp_defaultPS ends `max oC0.w, c21.x`: the entity's
    // spawn/distance fade. Only visible when the item is routed to the
    // blended sub-pass (alpha < 1); the opaque pass ignores it.
    out_a = ch_misc.x;
  } else {
    // defaultcharacter / CAC pieces: key light + SH irradiance ambient,
    // key gated by the CSM shadow (see the livingworld comment above).
    // The material's DXT5nm normal map (x in ALPHA, y in GREEN; the PSes
    // read tf4.wy) rides the macro slot; overlay.z > 0 = resolved. The
    // skinned vertex layout has no free bytes for the authored tangent
    // frame (blend weights/indices own them), so use the screen-space
    // cotangent frame. ScreenTangentFrame's env calibration (negated U
    // axis, raw V axis) holds for characters too: projecting the skinned
    // meshes through the frame's real view_proj and taking the D3D y-down
    // screen-basis derivatives on the CAMERA-FACING triangles dots the
    // frame against the skinned usage-6/7 tangent frame at -0.95 (tt.T) /
    // +0.95 (bb.B); an edge-basis check without the projection lands on
    // the back-face orientation and reads inverted. Map x rides T, map y
    // rides B (the VS skins the usage-6 tangent into the interpolator the
    // PS pairs with tf4.w, the usage-7 binormal into the tf4.y one).
    float3 vn = cn;
    if (overlay.z > 0.5) {
      // misc.y = LOD bias to the console's 640p-gradient mip (same
      // rationale as the reflective families' cube bias): mip 0 at 4K
      // keeps fine wrinkle noise the console filters away, which reads
      // as weaker authored folds than the emulated reference.
      float2 nm = macro.SampleBias(smp, i.uv, misc.y).ag * 2.0 - 1.0;
      float3 tt, bb;
      ScreenTangentFrame(cn, i.rpos, i.uv, tt, bb);
      vn = normalize(nm.x * tt + nm.y * bb +
                     cn * sqrt(saturate(1.0 - dot(nm, nm))));
    }
    float vndl_u = dot(vn, ch_light.xyz);
    float vndl = saturate(vndl_u);
    // ch_amb.b > 0.5 (fam 1 only) = defaultcharacter_light: no shadow receive
    // and no N.L gate on the key spec (DrawItem::char_noshadow).
    bool noshadow = fam < 1.5 && ch_amb.b > 0.5;
    float csm = noshadow
                    ? 1.0
                    : min(SampleCsmShadowSoft(i.rpos + cam_pos.xyz, 0.012, vn, i.pos.xy),
                          SampleStaticSun(i.rpos + cam_pos.xyz, vn, i.pos.xy));
    if (ch_tintA.w > 0.0) {
      dlin *= ch_tintA.rgb;
    }
    // CAC skin stamps (cacstamp_skin_defaultPS; misc.z flags staged only on
    // that layout) and clothing dirt (cac_cloth_defaultPS, flag 2 only): the
    // composed tattoo texture at the second texcoord multiplies by
    // lerp(1, rgb, a); the second overlay / dirt (first texcoord) blends
    // over by its alpha x i_params (misc.w). Stamp colors are used as
    // fetched (the ucode does not square them).
    if (misc.z > 0.5) {
      uint sf = (uint)(misc.z + 0.5);
      if ((sf & 1u) != 0u) {
        // Tattoo uv = the VS rows (c190/c191) applied to (uv1, 1): row 0 in
        // mat_tint.xyz, row 1 in (overlay.xy, mat_tint.w).
        float3 u1 = float3(i.uv2, 1.0);
        float2 tuv = float2(dot(u1, mat_tint.xyz),
                            dot(u1, float3(overlay.xy, mat_tint.w)));
        // Address mode (flags 4 edge / 16 border, else wrap) from the
        // draw's fetch constant. Border = transparent outside [0,1], the
        // multiply's neutral.
        float4 tat = (sf & 20u) != 0u ? detail_map.Sample(smp_clamp, tuv)
                                      : detail_map.Sample(smp, tuv);
        if ((sf & 16u) != 0u && any(saturate(tuv) != tuv)) {
          tat.a = 0.0;
        }
        dlin *= lerp(float3(1.0, 1.0, 1.0), tat.rgb, tat.a);
      }
      if ((sf & 2u) != 0u) {
        float4 ov2 = (sf & 40u) != 0u ? spec2_map.Sample(smp_clamp, i.uv)
                                      : spec2_map.Sample(smp, i.uv);
        if ((sf & 32u) != 0u && any(saturate(i.uv) != i.uv)) {
          ov2.a = 0.0;
        }
        dlin = lerp(dlin, ov2.rgb, ov2.a * misc.w);
      }
    }
    float3 irr = saturate(
        ch_sh[0].rgb + vn.x * ch_sh[1].rgb + vn.y * ch_sh[2].rgb +
        vn.z * ch_sh[3].rgb + (vn.x * vn.z) * ch_sh[4].rgb +
        (vn.z * vn.y) * ch_sh[5].rgb + (vn.y * vn.x) * ch_sh[6].rgb +
        (vn.z * vn.z) * ch_sh[7].rgb +
        (vn.x * vn.x - vn.y * vn.y) * ch_sh[8].rgb);
    float3 lit = ch_key.rgb * vndl * csm + irr * ch_amb.w;
    float3 spec = float3(0.0, 0.0, 0.0);
    // Rim light + key/rim phong specular, exact from the character PSes
    // (ch_ks.w == 0 = rows not captured -> the terms vanish). The key spec
    // reflects the sun about the mapped normal, gated on N.L >= 0 and the
    // shadow; the rim terms share the game's fixed rim direction built
    // from the sun and view. Spec mask = the diffuse alpha SQUARED
    // (linear-space decode, like the vehicle gloss); skin/face carry a
    // dedicated mask map in the free decal slot instead (overlay.w = 3;
    // 2 = map present but not yet decoded -> mask 0, because the DXT1
    // skin diffuse's opaque alpha would read as a full-white mask).
    if (ch_ks.w > 0.0) {
      float fb = 1.0 - saturate(dot(vn, vd));
      float kfres = pow(max(fb, 1e-6), ch_rim.w);
      float rfres = pow(max(fb, 1e-6), ch_misc.w);
      float3 rd = normalize(ch_light.xyz * float3(-1.0, 0.2, -1.0) - vd);
      lit += saturate(rfres * saturate(dot(vn, rd))) * ch_rim.rgb;
      float3 kr = ch_light.xyz - 2.0 * vndl_u * vn;
      float ks = pow(saturate(dot(vd, -kr)), ch_ks.w) * csm *
                 (vndl_u >= 0.0 || noshadow ? 1.0 : 0.0);
      float3 rr = rd - 2.0 * dot(vn, rd) * vn;
      float rs = pow(saturate(dot(vd, -rr)), ch_rs.w) * rfres;
      float smask = overlay.w > 2.5 ? decal_art.SampleBias(smp, i.uv, misc.y).r
                                    : (overlay.w > 1.5 ? 0.0 : albedo.a);
      smask *= smask;
      spec = saturate((ks * ch_ks.rgb * kfres + rs * ch_rs.rgb) * smask);
    }
    lin = dlin * lit + spec;
    // The PS multiplies the lit color by the material multiplier
    // m_params[0].y before the tone chain (1.2 on the gameplay banks;
    // without it the jeans sit ~14% darker than the emulated reference).
    // Captured into the otherwise-unused tintB.w on fams 1/2; 0 = an
    // older capture without it.
    if (ch_tintB.w > 0.25) {
      lin *= ch_tintB.w;
    }
    // defaultcharacter/cacstamp PSes end `max oC0.w, c13.x / c22.x`:
    // the entity's spawn fade (see the livingworld comment above).
    out_a = ch_misc.x;
    // character.alpha accessory (sunglass lens): coverage from the mesh's
    // "alpha" channel at the raw second texcoord, like hair (cac_alphaPS:
    // oC0.w = tf5(uv2).r * c22.x), routed to the blended sub-pass.
    if (ch_misc.z > 0.5) {
      out_a *= saturate(decal_art.Sample(smp, i.uv2).r);
    }
  }
  // Exact tone chain: sqrt(0.5 * (max(x*E/4 + 0.75, 1) - sat(1 - x*E)^2)).
  float E = max(ch_key.w, 0.01);
  return ToneOut(lin * E, out_a, false);

}
