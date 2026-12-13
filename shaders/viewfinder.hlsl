Texture2D tSource : register(t0);

void VSFullscreen(in uint id : SV_VertexID, out float4 pos : SV_Position) {
    float2 uv;
    uv.x = (id == 2) ? 2.0 : 0.0;
    uv.y = (id == 1) ? 2.0 : 0.0;
    pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

bool IsFiniteF(float v) {
    return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

bool3 IsFinite3(float3 v) {
    return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

#ifdef SU_COPY_DEPTH

cbuffer DepthCopyCB : register(b0) {
    float g_dc_inv_out_w;
    float g_dc_inv_out_h;
    float g_dc_src_w;
    float g_dc_src_h;
    float g_dc_x_scale;
    float g_dc_y_scale;
    float g_dc_x_offset;
    float g_dc_y_offset;
    float g_dc_x_pixel_offset;
    float g_dc_y_pixel_offset;
    float g_dc_multiplier;
    float g_dc_far_plane;
    uint  g_dc_flags; // bit0=upside_down, bit1=reversed, bit2=logarithmic, bit3=mirrored
    uint3 g_dc_pad;
};

float4 PSCopyDepth(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * float2(g_dc_inv_out_w, g_dc_inv_out_h);
    if ((g_dc_flags & 1u) != 0u) {
        uv.y = 1.0 - uv.y;
    }
    if ((g_dc_flags & 8u) != 0u) {
        uv.x = 1.0 - uv.x;
    }
    uv.x /= (abs(g_dc_x_scale) > 1e-6) ? g_dc_x_scale : 1.0;
    uv.y /= (abs(g_dc_y_scale) > 1e-6) ? g_dc_y_scale : 1.0;
    if (g_dc_x_pixel_offset != 0.0) {
        uv.x -= g_dc_x_pixel_offset * g_dc_inv_out_w;
    } else {
        uv.x -= g_dc_x_offset / 2.000000001;
    }
    if (g_dc_y_pixel_offset != 0.0) {
        uv.y += g_dc_y_pixel_offset * g_dc_inv_out_h;
    } else {
        uv.y += g_dc_y_offset / 2.000000001;
    }

    if (!IsFiniteF(uv.x) || !IsFiniteF(uv.y)) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }
    uv = saturate(uv);
    int2 max_px = int2(max(int(g_dc_src_w) - 1, 0), max(int(g_dc_src_h) - 1, 0));
    int2 texel = clamp(int2(floor(uv * float2(g_dc_src_w, g_dc_src_h))), int2(0, 0), max_px);
    float depth = tSource.Load(int3(texel, 0)).x * g_dc_multiplier;
    if (!IsFiniteF(depth)) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }
    if ((g_dc_flags & 4u) != 0u) {
        const float c = 0.01;
        depth = (exp(clamp(depth, -10.0, 10.0) * log(c + 1.0)) - 1.0) / c;
    }
    if ((g_dc_flags & 2u) != 0u) {
        depth = 1.0 - depth;
    }
    const float far_p = max(g_dc_far_plane, 1.0);
    float denom = far_p - depth * (far_p - 1.0);
    float lin = (IsFiniteF(denom) && abs(denom) > 1e-7) ? saturate(depth / denom) : ((depth > 0.5) ? 1.0 : 0.0);
    if (!IsFiniteF(lin)) {
        lin = 0.0;
    }
    return float4(lin, 0.0, 0.0, 1.0);
}

#else

Texture2D tBlueNoise : register(t1);

cbuffer ViewfinderCB : register(b0) {
    uint g_mode;              // 0=Normal, 1=ElZone, 2=Zebra, 3=GamutWarning
    uint g_curve;             // 0=Bt2390, 1=AgX, 2=Neutral
    uint g_dithering;
    uint g_frame_index;
    uint g_repair_mode;       // 0=srgb+dither, 1=linear_to_srgb+dither, 2=srgb_to_linear+dither, 3=fp16_linear_srgb_dither
    float g_exp_scale;
    float g_paper_white_nits;
    float g_reported_peak_nits;
    float g_dither_inv_steps;
    float g_bt_src_e;
    float g_bt_inv_src_e;
    float g_bt_target;
    float g_bt_ks;
    float g_bt_ks_nits;
    float g_bt_inv_one_minus_ks;
    float g_neutral_t;
    float g_neutral_alpha;
    uint3 g_pad;
};

static const float3 kLuma709 = float3(0.2126, 0.7152, 0.0722);
static const float kDiffuseWhiteNits = 203.0;
static const float kScRgbUnitNits = 80.0;
static const float kPqPeakNits = 10000.0;

float3 SanitizeFinite3(float3 v) {
    uint3 exp_bits = asuint(v) & 0x7F800000u;
    return float3(
        exp_bits.x != 0x7F800000u ? v.x : 0.0,
        exp_bits.y != 0x7F800000u ? v.y : 0.0,
        exp_bits.z != 0x7F800000u ? v.z : 0.0);
}

float3 LinearToSrgb(float3 c) {
    c = saturate(SanitizeFinite3(c));
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0031308), 1.0 / 2.4) - 0.055;
    return (c <= 0.0031308) ? lo : hi;
}

float3 SrgbToLinear(float3 c) {
    c = saturate(SanitizeFinite3(c));
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 1e-6), 2.4);
    return (c <= 0.04045) ? lo : hi;
}

float3 SoftClipBt709Gamut(float3 c) {
    c = SanitizeFinite3(c);
    float l = max(dot(c, kLuma709), 0.0);
    if (!IsFiniteF(l)) {
        return float3(0.0, 0.0, 0.0);
    }
    float min_c = min(c.x, min(c.y, c.z));
    if (min_c < 0.0) {
        float t = saturate(l / max(l - min_c, 1e-6));
        c = lerp(float3(l, l, l), c, t);
    }
    return max(c, 0.0);
}

float3 RgbToOklab(float3 rgb) {
    float3 c = max(SanitizeFinite3(rgb), 0.0);
    float l = 0.4122214708 * c.x + 0.5363325363 * c.y + 0.0514459929 * c.z;
    float m = 0.2119034982 * c.x + 0.6806995451 * c.y + 0.1073969566 * c.z;
    float s = 0.0883024619 * c.x + 0.2817188376 * c.y + 0.6299787005 * c.z;
    float l_ = pow(max(l, 0.0), 1.0 / 3.0);
    float m_ = pow(max(m, 0.0), 1.0 / 3.0);
    float s_ = pow(max(s, 0.0), 1.0 / 3.0);
    return float3(
        0.2104542553 * l_ + 0.7936177850 * m_ - 0.0040720468 * s_,
        1.9779984951 * l_ - 2.4285922050 * m_ + 0.4505937099 * s_,
        0.0259040371 * l_ + 0.7827717662 * m_ - 0.8086757660 * s_);
}

float3 OklabToRgb(float3 lab) {
    float l_ = lab.x + 0.3963377774 * lab.y + 0.2158037573 * lab.z;
    float m_ = lab.x - 0.1055613458 * lab.y - 0.0638541728 * lab.z;
    float s_ = lab.x - 0.0894841775 * lab.y - 1.2914855480 * lab.z;
    float l = l_ * l_ * l_;
    float m = m_ * m_ * m_;
    float s = s_ * s_ * s_;
    return float3(
        4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
        -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
        -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s);
}

float3 ClampOklabToRgb01(float3 lab) {
    if (!all(IsFinite3(lab)) || lab.x <= 0.0) {
        return float3(0.0, 0.0, 0.0);
    }
    if (lab.x >= 1.0) {
        return float3(1.0, 1.0, 1.0);
    }
    // Check only the monotone upper bound at 1 to avoid OKLab's blue-black cubic concavity notch.
    float3 rgb = OklabToRgb(lab);
    if (all(IsFinite3(rgb)) && max(rgb.x, max(rgb.y, rgb.z)) <= 1.0) {
        return saturate(rgb);
    }
    float lo = 0.0;
    float hi = 1.0;
    [unroll]
    for (int i = 0; i < 12; ++i) {
        float mid = 0.5 * (lo + hi);
        float3 test_rgb = OklabToRgb(float3(lab.x, lab.y * mid, lab.z * mid));
        if (all(IsFinite3(test_rgb)) && max(test_rgb.x, max(test_rgb.y, test_rgb.z)) <= 1.0) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return saturate(SanitizeFinite3(OklabToRgb(float3(lab.x, lab.y * lo, lab.z * lo))));
}

float3 GamutClipLinearRgb01(float3 scaled) {
    if (all(IsFinite3(scaled)) && max(scaled.x, max(scaled.y, scaled.z)) <= 1.0) {
        return saturate(scaled);
    }
    float3 lab = RgbToOklab(scaled);
    lab.x = min(lab.x, 1.0);
    return ClampOklabToRgb01(lab);
}

float3 PqToNits(float3 e) {
    const float m1 = 2610.0 / 16384.0;
    const float m2 = (2523.0 / 4096.0) * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = (2413.0 / 4096.0) * 32.0;
    const float c3 = (2392.0 / 4096.0) * 32.0;
    float3 p = pow(saturate(SanitizeFinite3(e)), 1.0 / m2);
    float3 num = max(p - c1, 0.0);
    float3 den = max(c2 - c3 * p, 1e-7);
    return kPqPeakNits * pow(num / den, 1.0 / m1);
}

float NitsToPqScalar(float nits) {
    if (!IsFiniteF(nits) || nits <= 0.0) {
        return 0.0;
    }
    const float m1 = 2610.0 / 16384.0;
    const float m2 = (2523.0 / 4096.0) * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = (2413.0 / 4096.0) * 32.0;
    const float c3 = (2392.0 / 4096.0) * 32.0;
    float l = saturate(nits / kPqPeakNits);
    float lm1 = pow(max(l, 0.0), m1);
    return saturate(pow((c1 + c2 * lm1) / (1.0 + c3 * lm1), m2));
}

float3 Bt2020ToBt709(float3 c) {
    return float3(
        1.6604910 * c.x - 0.5876411 * c.y - 0.0728499 * c.z,
        -0.1245505 * c.x + 1.1328999 * c.y - 0.0083494 * c.z,
        -0.0181508 * c.x - 0.1005789 * c.y + 1.1187297 * c.z);
}

float Bt2390Scalar(float nits) {
    if (!IsFiniteF(nits) || nits <= 0.0 || g_bt_src_e <= 1e-6) return 0.0;
    if (nits <= g_bt_ks_nits) return nits;
    float e = min(NitsToPqScalar(nits) * g_bt_inv_src_e, 1.0);
    if (e > g_bt_ks && g_bt_inv_one_minus_ks > 0.0) {
        float t = (e - g_bt_ks) * g_bt_inv_one_minus_ks;
        float t2 = t * t;
        float t3 = t2 * t;
        e = (2.0 * t3 - 3.0 * t2 + 1.0) * g_bt_ks +
            (t3 - 2.0 * t2 + t) * (1.0 - g_bt_ks) +
            (-2.0 * t3 + 3.0 * t2) * g_bt_target;
    }
    float pq = e * g_bt_src_e;
    const float m1 = 2610.0 / 16384.0;
    const float m2 = (2523.0 / 4096.0) * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = (2413.0 / 4096.0) * 32.0;
    const float c3 = (2392.0 / 4096.0) * 32.0;
    float p = pow(saturate(pq), 1.0 / m2);
    return kPqPeakNits * pow(max(p - c1, 0.0) / max(c2 - c3 * p, 1e-7), 1.0 / m1);
}

float3 TonemapBt2390Scaled(float3 gamut_nits) {
    float gain = g_exp_scale * (kDiffuseWhiteNits / max(g_paper_white_nits, 1.0));
    float3 exposed = gamut_nits * gain;
    float luma = dot(exposed, kLuma709);
    if (!IsFiniteF(luma) || luma <= 1e-6) {
        return float3(0.0, 0.0, 0.0);
    }
    float luma_tm = Bt2390Scalar(luma);
    return exposed * (luma_tm / luma) / kDiffuseWhiteNits;
}

float3 TonemapAgX(float3 gamut_nits) {
    float gain = g_exp_scale / max(g_paper_white_nits, 1.0);
    float3 c = gamut_nits * gain;
    if (!all(IsFinite3(c))) {
        return float3(0.0, 0.0, 0.0);
    }
    float3 v = float3(
        0.84247906 * c.x + 0.07843360 * c.y + 0.07922375 * c.z,
        0.04232824 * c.x + 0.87846864 * c.y + 0.07916613 * c.z,
        0.04237565 * c.x + 0.07843360 * c.y + 0.87914297 * c.z);
    v = saturate((log2(max(v, 1e-10)) + 12.47393) / 16.5);
    float3 v2 = v * v;
    float3 v4 = v2 * v2;
    v = 15.5 * (v4 * v2) - 40.14 * (v4 * v) + 31.96 * v4 - 6.868 * (v2 * v) + 0.4298 * v2 + 0.1191 * v - 0.00232;
    float3 out_col = float3(
        1.19687900 * v.x - 0.09802088 * v.y - 0.09902974 * v.z,
        -0.05289685 * v.x + 1.15190313 * v.y - 0.09896118 * v.z,
        -0.05297163 * v.x - 0.09804345 * v.y + 1.15107367 * v.z);
    return SrgbToLinear(saturate(out_col));
}

float3 TonemapNeutralScaled(float3 gamut_nits) {
    float pw = max(g_paper_white_nits, 1.0);
    float gain = g_exp_scale / pw;
    float3 c = gamut_nits * gain;
    float luma = dot(c, kLuma709);
    if (!IsFiniteF(luma) || luma <= 1e-6) {
        return float3(0.0, 0.0, 0.0);
    }
    const float knee = 0.55;
    float3 scaled = c;
    if (luma > knee) {
        const float d = 1.0 - knee;
        float t = min(luma - knee, g_neutral_t);
        float new_luma = min(1.0, knee + d * (t * (1.0 + g_neutral_alpha * t)) / (t + d));
        scaled = c * (new_luma / luma);
    }
    return scaled;
}

float3 ElZoneColor(float y_nits) {
    float gray_nits = 0.18 * max(g_paper_white_nits, 1.0);
    float exposed = max(y_nits, 1e-7) * g_exp_scale;
    float stops = log2(exposed / gray_nits);
    if (stops < -6.5) return float3(0.0, 0.0, 0.0);
    if (stops < -5.5) return float3(0.26, 0.05, 0.45);
    if (stops < -4.5) return float3(0.48, 0.14, 0.72);
    if (stops < -3.5) return float3(0.05, 0.22, 0.75);
    if (stops < -2.5) return float3(0.05, 0.65, 0.90);
    if (stops < -1.5) return float3(0.08, 0.50, 0.18);
    if (stops < -0.5) return float3(0.38, 0.80, 0.25);
    if (stops < 0.5)  return float3(0.46, 0.46, 0.46);
    if (stops < 1.5)  return float3(0.96, 0.94, 0.35);
    if (stops < 2.5)  return float3(0.98, 0.78, 0.10);
    if (stops < 3.5)  return float3(0.96, 0.44, 0.08);
    if (stops < 4.5)  return float3(0.88, 0.12, 0.10);
    if (stops < 5.5)  return float3(0.85, 0.15, 0.65);
    if (stops < 6.5)  return float3(0.98, 0.58, 0.82);
    return float3(1.0, 1.0, 1.0);
}

float3 ReshapeUniformToTriangle(float3 v) {
    v = frac(v + 0.5);
    float3 orig = v * 2.0 - 1.0;
    float3 rnd = (orig == 0.0) ? -1.0 : (orig * rsqrt(max(abs(orig), 1e-20)));
    return rnd - sign(orig);
}

float3 SampleTriangularBlueNoise(float2 pos_px) {
    uint slice = g_frame_index & 31u;
    uint col = slice & 7u;
    uint row = slice >> 3u;
    uint2 cell = uint2(pos_px) & 63u;
    int2 texel = int2(col * 64u + cell.x, row * 64u + cell.y);
    float3 raw = tBlueNoise.Load(int3(texel, 0)).rgb;
    return ReshapeUniformToTriangle((raw * 255.0 + 0.5) / 256.0);
}

float3 ApplySrgbDither(float3 srgb, float2 pos_px) {
    srgb = saturate(srgb);
    if (g_dithering == 0u) {
        return srgb;
    }
    float3 d = SampleTriangularBlueNoise(pos_px) * g_dither_inv_steps;
    float3 dithered = saturate(srgb + d);
    return (srgb > 0.0 && srgb < 1.0) ? dithered : srgb;
}

float3 RunViewfinderSrgb(float3 nits709, float4 sv_pos) {
    float3 result = float3(0.0, 0.0, 0.0);
    float3 gamut_nits = SoftClipBt709Gamut(nits709);
    if (g_mode == 1u) {
        float y = dot(gamut_nits, kLuma709);
        result = ElZoneColor(y);
    } else {
        float3 lin_sdr;
        if (g_curve == 1u) {
            lin_sdr = TonemapAgX(gamut_nits);
        } else {
            float3 scaled = (g_curve == 2u)
                ? TonemapNeutralScaled(gamut_nits)
                : TonemapBt2390Scaled(gamut_nits);
            lin_sdr = GamutClipLinearRgb01(scaled);
        }

        result = ApplySrgbDither(LinearToSrgb(lin_sdr), sv_pos.xy);

        if (g_mode == 2u) {
            float pw = max(g_paper_white_nits, 1.0);
            bool clipped = false;
            if (g_curve == 1u) {
                float3 c = gamut_nits * g_exp_scale / pw;
                float3 v = float3(
                    0.84247906 * c.x + 0.07843360 * c.y + 0.07922375 * c.z,
                    0.04232824 * c.x + 0.87846864 * c.y + 0.07916613 * c.z,
                    0.04237565 * c.x + 0.07843360 * c.y + 0.87914297 * c.z);
                clipped = max(v.x, max(v.y, v.z)) >= 16.29175;
            } else if (g_curve == 2u) {
                float clip_nits = max(g_reported_peak_nits, 1.25 * pw);
                float luma_nits = dot(gamut_nits, kLuma709);
                clipped = (luma_nits * g_exp_scale) >= clip_nits;
            } else {
                float pw_scale = kDiffuseWhiteNits / pw;
                float clip_nits = max(g_reported_peak_nits * pw_scale, kDiffuseWhiteNits);
                float luma_nits = dot(gamut_nits, kLuma709);
                clipped = (luma_nits * g_exp_scale * pw_scale) >= clip_nits;
            }
            if (clipped) {
                float phase = float(g_frame_index % 1000u) * 0.03;
                float stripe = step(0.5, frac((sv_pos.x + sv_pos.y) * 0.08 + phase));
                result = lerp(result, float3(1.0, 0.15, 0.15), stripe * 0.65);
            }
        } else if (g_mode == 3u) {
            float min_709 = min(nits709.x, min(nits709.y, nits709.z));
            if (IsFiniteF(min_709) && min_709 < -0.5) {
                float phase = float(g_frame_index % 1000u) * 0.03;
                float stripe = step(0.5, frac((sv_pos.x - sv_pos.y) * 0.08 + phase));
                float strength = saturate((-min_709 - 0.5) / max(dot(max(nits709, 0.0), kLuma709) * 0.25, 10.0));
                float w = lerp(0.35, 0.78, strength) * (0.45 + 0.55 * stripe);
                result = lerp(result, float3(0.95, 0.20, 0.88), w);
            }
        }
    }
    return result;
}

float4 PSViewfinderHDR10(float4 pos : SV_Position) : SV_Target {
    float4 src = tSource.Load(int3(int2(pos.xy), 0));
    float3 nits709 = Bt2020ToBt709(PqToNits(src.rgb));
    float3 srgb = RunViewfinderSrgb(nits709, pos);
    float alpha = IsFiniteF(src.a) ? saturate(src.a) : 1.0;
    return float4(srgb, alpha);
}

float4 PSViewfinderScRGB(float4 pos : SV_Position) : SV_Target {
    float4 src = tSource.Load(int3(int2(pos.xy), 0));
    float3 nits709 = SanitizeFinite3(src.rgb) * kScRgbUnitNits;
    float3 srgb = RunViewfinderSrgb(nits709, pos);
    // DWM applies linear to sRGB OETF onto G10_P709 scRGB.
    float alpha = IsFiniteF(src.a) ? saturate(src.a) : 1.0;
    return float4(SrgbToLinear(srgb), alpha);
}

float4 PSViewfinderSdrRepair(float4 pos : SV_Position) : SV_Target {
    float4 src = tSource.Load(int3(int2(pos.xy), 0));
    float3 col = SanitizeFinite3(src.rgb);
    if (g_repair_mode == 1u) {
        col = ApplySrgbDither(LinearToSrgb(col), pos.xy);
    } else if (g_repair_mode == 2u) {
        col = SrgbToLinear(ApplySrgbDither(col, pos.xy));
    } else if (g_repair_mode == 3u) {
        col = SrgbToLinear(ApplySrgbDither(LinearToSrgb(col), pos.xy));
    } else {
        col = ApplySrgbDither(col, pos.xy);
    }
    float alpha = IsFiniteF(src.a) ? saturate(src.a) : 1.0;
    return float4(col, alpha);
}

#endif
