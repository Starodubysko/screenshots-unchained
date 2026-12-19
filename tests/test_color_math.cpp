#include "test_common.hpp"
#include "color_math.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace su::test {

using namespace su::color;

void run_color_math_tests() {
    for (float nits : {0.0f, 0.005f, 1.0f, 18.0f, 80.0f, 203.0f, 1000.0f, 4000.0f, 10000.0f}) {
        const float rt = pq_to_nits(nits_to_pq(nits));
        check(std::fabs(rt - nits) < std::max(1e-3f, nits * 1e-4f), "PQ roundtrip");
    }

    for (float v : {0.0f, 0.00189f, 0.0031308f, 0.04726f, 0.18f, 0.48393f, 1.0f}) {
        const float rt = srgb_to_linear_scalar(linear_to_srgb_scalar(v));
        check(std::fabs(rt - v) < 1e-6f, "sRGB roundtrip");
    }

    const float3 sample = {0.8f, 0.35f, 0.12f};
    const float3 rt2020 = bt2020_to_bt709(bt709_to_bt2020(sample));
    const float3 rt_aces = acescg_to_bt709(bt709_to_acescg(sample));
    check(std::fabs(rt2020.x - sample.x) < 1e-4f && std::fabs(rt2020.y - sample.y) < 1e-4f && std::fabs(rt2020.z - sample.z) < 1e-4f,
          "BT.709<->BT.2020 roundtrip");
    check(std::fabs(rt_aces.x - sample.x) < 1e-4f && std::fabs(rt_aces.y - sample.y) < 1e-4f && std::fabs(rt_aces.z - sample.z) < 1e-4f,
          "BT.709<->ACEScg roundtrip");

    check(float_to_half(std::numeric_limits<float>::quiet_NaN()) == 0, "NaN sanitized to 0");
    check(float_to_half(std::numeric_limits<float>::infinity()) == 0, "Inf sanitized to 0");
    for (float f : {0.0f, 0.0005f, 1.0f, 203.0f / 203.0f, 1000.0f / 203.0f, -0.25f}) {
        const float rt = half_to_float(float_to_half(f));
        check(std::fabs(rt - f) <= std::max(1e-4f, std::fabs(f) * 2e-3f), "FP16 roundtrip");
    }

    {
        auto bits_of = [](float f) -> uint32_t {
            uint32_t b = 0;
            std::memcpy(&b, &f, sizeof(b));
            return b;
        };
        auto from_bits = [](uint32_t b) -> float {
            float f = 0.0f;
            std::memcpy(&f, &b, sizeof(f));
            return f;
        };

        check(bits_of(round_depth_fp24(0.0f)) == 0x00000000u, "round_depth_fp24(+0.0f) == +0.0f");
        check(bits_of(round_depth_fp24(-0.0f)) == 0x00000000u, "round_depth_fp24(-0.0f) == +0.0f");
        check(bits_of(round_depth_fp24(-0.5f)) == 0x00000000u, "round_depth_fp24(-0.5f) == 0.0f");
        check(bits_of(round_depth_fp24(1.0f)) == 0x3F800000u, "round_depth_fp24(1.0f) == 1.0f");
        check(bits_of(round_depth_fp24(2.5f)) == 0x3F800000u, "round_depth_fp24(2.5f) == 1.0f");
        check(bits_of(round_depth_fp24(std::numeric_limits<float>::quiet_NaN())) == 0x00000000u,
              "round_depth_fp24(NaN) == 0.0f");
        check(bits_of(round_depth_fp24(std::numeric_limits<float>::infinity())) == 0x00000000u,
              "round_depth_fp24(+Inf) == 0.0f");
        check(bits_of(round_depth_fp24(-std::numeric_limits<float>::infinity())) == 0x00000000u,
              "round_depth_fp24(-Inf) == 0.0f");
        check(bits_of(round_depth_fp24(from_bits(0x3F7FFFFFu))) == 0x3F800000u,
              "round_depth_fp24(0x3F7FFFFF) rounds up to 1.0f");

        check(bits_of(round_depth_fp24(from_bits(0x3F000080u))) == 0x3F000000u,
              "round_depth_fp24 tie-to-even rounds down when LSB=0");
        check(bits_of(round_depth_fp24(from_bits(0x3F000180u))) == 0x3F000200u,
              "round_depth_fp24 tie-to-even rounds up when LSB=1");
        check(bits_of(round_depth_fp24(from_bits(0x3F000081u))) == 0x3F000100u,
              "round_depth_fp24 above midpoint rounds up");
        check(bits_of(round_depth_fp24(from_bits(0x3F00017Fu))) == 0x3F000100u,
              "round_depth_fp24 below midpoint rounds down");
        check(bits_of(round_depth_fp24(from_bits(0x3EFFFF80u))) == 0x3F000000u,
              "round_depth_fp24 carries cleanly into exponent");

        check(bits_of(round_depth_fp24(from_bits(0x00000001u))) == 0x00000000u,
              "round_depth_fp24 tiny subnormal flushes to 0");
        check(bits_of(round_depth_fp24(from_bits(0x00000080u))) == 0x00000000u,
              "round_depth_fp24 subnormal tie-to-even 0");
        check(bits_of(round_depth_fp24(from_bits(0x00000081u))) == 0x00000100u,
              "round_depth_fp24 subnormal above tie rounds to 0x100");
        check(bits_of(round_depth_fp24(from_bits(0x007FFF80u))) == 0x00800000u,
              "round_depth_fp24 max subnormal carries to smallest normal");

        bool low8_zero = true;
        bool idempotent = true;
        bool within_err = true;
        for (int i = 1; i <= 4095; ++i) {
            const float x = static_cast<float>(i) / 4096.0f + 1.23456e-7f;
            const float r = round_depth_fp24(x);
            if ((bits_of(r) & 0xFFu) != 0u) low8_zero = false;
            if (bits_of(round_depth_fp24(r)) != bits_of(r)) idempotent = false;
            if (std::fabs(r - x) > x * (1.0f / 65536.0f) + 1e-12f) within_err = false;
        }
        check(low8_zero, "round_depth_fp24 zeroes low 8 mantissa bits");
        check(idempotent, "round_depth_fp24 is idempotent");
        check(within_err, "round_depth_fp24 relative error <= 2^-16");
    }

    const Bt2446aContext bt_ctx = make_bt2446a_context(203.0f, 1000.0f, 0.0f);
    for (float n : {0.0f, 18.0f, 100.0f, 203.0f, 500.0f, 1000.0f, 2000.0f}) {
        const float slow = bt2446a_scalar(n, 1000.0f);
        const float fast = bt2446a_scalar_fast(n, bt_ctx);
        check(std::fabs(slow - fast) < 1e-4f, "bt2446a_scalar_fast matches bt2446a_scalar");
    }

    for (int curve = 0; curve <= 2; ++curve) {
        const float3 blk = tonemap_linear_sdr({0.0f, 0.0f, 0.0f}, curve, 0.0f, 203.0f, 1000.0f);
        const float3 mid = tonemap_linear_sdr({36.5f, 36.5f, 36.5f}, curve, 0.0f, 203.0f, 1000.0f);
        const float3 wht = tonemap_linear_sdr({203.0f, 203.0f, 203.0f}, curve, 0.0f, 203.0f, 1000.0f);
        const float3 hi  = tonemap_linear_sdr({4000.0f, 4000.0f, 4000.0f}, curve, 0.0f, 203.0f, 1000.0f);

        const float wht_srgb = linear_to_srgb_scalar(wht.x);
        check(std::fabs(blk.x) < 1e-4f, "Curve black <= ~0");
        check(mid.x > blk.x && wht.x > mid.x && hi.x >= wht.x, "Curve monotonic");
        check(wht_srgb >= 0.65f && wht_srgb <= 0.90f, "203 nits diffuse white well exposed");
        check(hi.x <= 1.0f + 1e-5f, "4000 nits <= 1.0");
    }

    const float3 neu_1 = tonemap_linear_sdr({1.0f, 1.0f, 1.0f}, 0, 0.0f, 203.0f, 1000.0f);
    check(std::fabs(neu_1.x - (1.0f / 203.0f)) <= (0.02f / 203.0f),
          "Neutral keeps deep shadow slope within 2% of 1:1");
    const float3 neu_mid = tonemap_linear_sdr({36.54f, 36.54f, 36.54f}, 0, 0.0f, 203.0f, 1000.0f);
    const float3 bt_mid  = tonemap_linear_sdr({36.54f, 36.54f, 36.54f}, 1, 0.0f, 203.0f, 1000.0f);
    check(neu_mid.x > 0.14f && neu_mid.x < 0.17f, "Neutral maps 18% gray near Extended Reinhard (~0.154)");
    check(bt_mid.x > 0.08f && bt_mid.x < neu_mid.x, "BT.2446A deepens diffuse midtones below Neutral for HDR punch");
    const float3 neu_400 = tonemap_linear_sdr({400.0f, 400.0f, 400.0f}, 0, 0.0f, 203.0f, 1000.0f);
    const float3 bt_400  = tonemap_linear_sdr({400.0f, 400.0f, 400.0f}, 1, 0.0f, 203.0f, 1000.0f);
    check(linear_to_srgb_scalar(neu_400.x) < 0.88f && linear_to_srgb_scalar(bt_400.x) < 0.84f,
          "Neutral and BT.2446A retain highlight separation at 400 nits");

    {
        const float3 agx_blk = tonemap_agx({0.0f, 0.0f, 0.0f}, 203.0f, 1000.0f, 0.0f);
        check(agx_blk.x == 0.0f && agx_blk.y == 0.0f && agx_blk.z == 0.0f,
              "AgX maps pure black 0.0 to exact 0.0");

        const float3 agx_005 = tonemap_agx({0.005f * 203.0f, 0.005f * 203.0f, 0.005f * 203.0f}, 203.0f, 1000.0f, 0.0f);
        const float3 agx_010 = tonemap_agx({0.01f * 203.0f, 0.01f * 203.0f, 0.01f * 203.0f}, 203.0f, 1000.0f, 0.0f);
        const float srgb_005 = linear_to_srgb_scalar(agx_005.x);
        const float srgb_010 = linear_to_srgb_scalar(agx_010.x);
        check(srgb_005 >= 0.05f, "AgX 0.005 linear preserves shadow detail (sRGB >= 0.05)");
        check(srgb_010 >= 0.09f && srgb_010 > srgb_005, "AgX 0.01 linear preserves shadow detail (sRGB >= 0.09)");

        const float3 agx_mid = tonemap_agx({36.54f, 36.54f, 36.54f}, 203.0f, 1000.0f, 0.0f);
        check(std::fabs(agx_mid.x - neu_mid.x) < 1e-4f, "AgX 18% gray matches Neutral");

        const float3 agx_shadow_chr = tonemap_agx({0.05f * 203.0f, 0.02f * 203.0f, 0.01f * 203.0f}, 203.0f, 1000.0f, 0.0f);
        check(std::fabs(agx_shadow_chr.x - 0.05f) < 0.005f &&
              std::fabs(agx_shadow_chr.y - 0.02f) < 0.005f &&
              std::fabs(agx_shadow_chr.z - 0.01f) < 0.005f,
              "AgX keeps dark chromatic midtones close to input without tint");

        const float3 agx_1000 = tonemap_agx({1000.0f, 1000.0f, 1000.0f}, 203.0f, 1000.0f, 0.0f);
        check(agx_1000.x > 0.999f, "AgX reaches peak at 1000 nits");

        const float3 sat_1x  = tonemap_agx({203.0f, 10.0f, 10.0f}, 203.0f, 1000.0f, 0.0f);
        const float3 sat_4x  = tonemap_agx({812.0f, 40.0f, 40.0f}, 203.0f, 1000.0f, 0.0f);
        const float3 sat_16x = tonemap_agx({3248.0f, 160.0f, 160.0f}, 203.0f, 1000.0f, 0.0f);
        check(min3_scalar(sat_1x) >= 0.0f && max3_scalar(sat_1x) <= 1.0f &&
              min3_scalar(sat_4x) >= 0.0f && max3_scalar(sat_4x) <= 1.0f &&
              min3_scalar(sat_16x) >= 0.0f && max3_scalar(sat_16x) <= 1.0f,
              "AgX highlights above white remain within [0, 1]");
        check(sat_1x.x > sat_1x.y && sat_4x.x > sat_4x.y && sat_16x.x > sat_16x.y,
              "AgX preserves dominant channel ordering on bright red highlights");
        const float r1 = sat_1x.y / std::max(sat_1x.x, 1e-6f);
        const float r4 = sat_4x.y / std::max(sat_4x.x, 1e-6f);
        const float r16 = sat_16x.y / std::max(sat_16x.x, 1e-6f);
        check(r1 < r4 && r4 < r16 && r16 > 0.35f,
              "AgX highlights above white desaturate smoothly toward neutral");

        float3 agx_prev = tonemap_agx({0.01f * 203.0f, 0.0f, 0.0f}, 203.0f, 1000.0f, 0.0f);
        for (int step = 2; step <= 500; ++step) {
            const float r_nits = (static_cast<float>(step) * 0.01f) * 203.0f;
            const float3 cur = tonemap_agx({r_nits, 0.0f, 0.0f}, 203.0f, 1000.0f, 0.0f);
            const float jump = std::max({std::fabs(cur.x - agx_prev.x), std::fabs(cur.y - agx_prev.y), std::fabs(cur.z - agx_prev.z)});
            check(jump < 0.02f, "AgX pure red sweep stays continuous across knee and gamut boundary");
            agx_prev = cur;
        }
    }

    const float3 neu_750  = tonemap_linear_sdr({750.0f, 750.0f, 750.0f}, 0, 0.0f, 203.0f, 1000.0f);
    const float3 neu_1000 = tonemap_linear_sdr({1000.0f, 1000.0f, 1000.0f}, 0, 0.0f, 203.0f, 1000.0f);
    check(neu_750.x < 0.99f, "Neutral keeps 750 nits below clipping (< 0.99 linear)");
    check(neu_1000.x > 0.999f, "Neutral reaches peak at 1000 nits");

    const float3 neu_col = tonemap_linear_sdr({600.0f, 300.0f, 100.0f}, 0, 0.0f, 203.0f, 1000.0f);
    check(neu_col.x > neu_col.y && neu_col.y > neu_col.z && luma_bt709(neu_col) < 0.95f,
          "Neutral preserves colored highlight hue ordering without luminance clip");

    {
        check(linearize_depth_value(0.0f, false, false, 1000.0f) == 0.0f &&
              linearize_depth_value(1.0f, false, false, 1000.0f) == 1.0f,
              "Standard depth endpoints map 0->0 and 1->1");
        check(linearize_depth_value(1.0f, true, false, 1000.0f) == 0.0f &&
              linearize_depth_value(0.0f, true, false, 1000.0f) == 1.0f,
              "Reversed depth endpoints map 1->0 and 0->1");
        const float mid_std = linearize_depth_value(0.5f, false, false, 1000.0f);
        const float mid_rev = linearize_depth_value(0.5f, true, false, 1000.0f);
        const float expected_mid = 0.5f / (1000.0f - 0.5f * 999.0f);
        check(std::fabs(mid_std - expected_mid) < 1e-6f && std::fabs(mid_rev - expected_mid) < 1e-6f,
              "Depth mid-point linearization matches ReShade formula");
        const float log_a = linearize_depth_value(0.25f, false, true, 1000.0f);
        const float log_b = linearize_depth_value(0.75f, false, true, 1000.0f);
        check(log_a >= 0.0f && log_a < log_b && log_b <= 1.0f,
              "Logarithmic depth linearization stays monotonic within [0, 1]");
        check(linearize_depth_value(std::numeric_limits<float>::quiet_NaN(), true, false, 1000.0f) == 0.0f &&
              linearize_depth_value(std::numeric_limits<float>::infinity(), false, false, 1000.0f) == 0.0f,
              "Depth linearization sanitizes NaN and Inf");
        const float neg_std = linearize_depth_value(0.5f, false, false, 1000.0f, -2.5f);
        const float neg_rev = linearize_depth_value(0.5f, true, false, 1000.0f, -0.5f);
        check(std::fabs(neg_std - mid_std) < 1e-6f && std::fabs(neg_rev - mid_rev) < 1e-6f,
              "Depth linearization falls back to multiplier 1.0 on negative multiplier");
        check(std::fabs(linearize_depth_value(0.5f, false, false, 1.0f) - 0.5f) < 1e-6f,
              "Depth linearization handles far_plane == 1.0 cleanly");
        const float qnan_d = std::numeric_limits<float>::quiet_NaN();
        const float inf_d = std::numeric_limits<float>::infinity();
        for (float bad_far : {0.0f, -5.0f, qnan_d, inf_d}) {
            const float fb = linearize_depth_value(0.5f, false, false, bad_far);
            check(std::fabs(fb - mid_std) < 1e-6f,
                  "Depth linearization falls back to far_plane 1000 on invalid far_plane");
        }
        const float pole_d = 1000.0f / 999.0f;
        const float pole_out = linearize_depth_value(pole_d, false, false, 1000.0f);
        check(std::isfinite(pole_out) && pole_out == 1.0f,
              "Depth linearization handles zero denominator without NaN/Inf");
    }

    const float3 oob = {120.0f, 40.0f, -20.0f};
    const float3 clamped_oob = soft_clip_bt709_gamut(oob);
    check(clamped_oob.x >= 0.0f && clamped_oob.y >= 0.0f && clamped_oob.z >= 0.0f,
          "soft_clip_bt709_gamut removes negative channels");
    check(std::fabs(luma_bt709(clamped_oob) - luma_bt709(oob)) < 1e-3f,
          "soft_clip_bt709_gamut preserves BT.709 luminance");

    for (float v : {0.002f, 0.005f, 0.01f, 0.02f, 0.05f, 0.18f, 0.5f, 1.0f}) {
        check(std::fabs(srgb_to_linear_scalar(linear_to_srgb_scalar(v)) - v) < 1e-5f,
              "Piecewise sRGB OETF/EOTF round-trips accurately");
    }

    const auto oklab_hue_deg = [](float3 rgb) {
        const float3 lab = rgb_to_oklab(rgb);
        float deg = std::atan2(lab.z, lab.y) * (180.0f / 3.14159265f);
        if (deg < 0.0f) deg += 360.0f;
        return deg;
    };
    const float3 hue_samples[] = {
        {15.0f, 80.0f, 385.0f},
        {100.0f, 220.0f, 650.0f},
        {500.0f, 30.0f, 10.0f},
        {800.0f, 450.0f, 40.0f},
        {40.0f, 350.0f, 50.0f},
    };
    for (const float3 &hdr : hue_samples) {
        const float orig_h = oklab_hue_deg({hdr.x / 203.0f, hdr.y / 203.0f, hdr.z / 203.0f});
        for (int curve : {0, 1}) {
            const float3 out_rgb = tonemap_linear_sdr(hdr, curve, 0.0f, 203.0f, 1000.0f);
            check(min3_scalar(out_rgb) >= -1e-5f && max3_scalar(out_rgb) <= 1.00001f,
                  "Curve output stays within [0, 1] sRGB gamut");
            const float out_h = oklab_hue_deg(out_rgb);
            float dh = std::fabs(out_h - orig_h);
            if (dh > 180.0f) dh = 360.0f - dh;
            check(dh < 0.5f, "Neutral/BT.2446A preserve OKLab perceptual hue");
        }
    }

    const float3 roundtrip_samples[] = {
        {1.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f},
        {0.0f, 0.0f, 1.0f},
        {0.5f, 0.5f, 0.5f},
        {0.18f, 0.42f, 0.77f},
    };
    for (const float3 &c : roundtrip_samples) {
        const float3 rt = oklab_to_rgb(rgb_to_oklab(c));
        check(std::fabs(rt.x - c.x) < 1e-4f && std::fabs(rt.y - c.y) < 1e-4f && std::fabs(rt.z - c.z) < 1e-4f,
              "OKLab round-trip accuracy");
    }
    const float3 clamp_lo = clamp_oklab_to_rgb01({-0.1f, 0.2f, -0.3f});
    check(clamp_lo.x == 0.0f && clamp_lo.y == 0.0f && clamp_lo.z == 0.0f, "clamp_oklab_to_rgb01 L <= 0");
    const float3 clamp_hi = clamp_oklab_to_rgb01({1.0f, 0.1f, -0.1f});
    check(clamp_hi.x == 1.0f && clamp_hi.y == 1.0f && clamp_hi.z == 1.0f, "clamp_oklab_to_rgb01 L >= 1");
    const float3 clamp_blue = clamp_oklab_to_rgb01(rgb_to_oklab({0.0f, 0.0f, 1.0f}));
    check(std::fabs(clamp_blue.x) < 1e-4f && std::fabs(clamp_blue.y) < 1e-4f && std::fabs(clamp_blue.z - 1.0f) < 1e-4f,
          "clamp_oklab_to_rgb01 preserves pure blue");
    for (const float3 &extreme_lab : {float3{0.5f, 1e20f, 0.0f}, float3{0.5f, -1e20f, 1e20f}}) {
        const float3 clamped_ext = clamp_oklab_to_rgb01(extreme_lab);
        check(std::isfinite(clamped_ext.x) && std::isfinite(clamped_ext.y) && std::isfinite(clamped_ext.z) &&
              min3_scalar(clamped_ext) >= 0.0f && max3_scalar(clamped_ext) <= 1.0f,
              "clamp_oklab_to_rgb01 returns finite [0, 1] RGB on extreme chroma");
    }

    {
        float3 prev = tonemap_neutral({0.0f, 0.0f, 0.50f * 203.0f}, 203.0f, 1000.0f, 0.0f);
        for (int step = 101; step <= 300; ++step) {
            const float b_nits = (static_cast<float>(step) * 0.005f) * 203.0f;
            const float3 cur = tonemap_neutral({0.0f, 0.0f, b_nits}, 203.0f, 1000.0f, 0.0f);
            check(min3_scalar(cur) >= 0.0f && max3_scalar(cur) <= 1.0f, "Neutral blue sweep in [0, 1]");
            const float jump = std::max({std::fabs(cur.x - prev.x), std::fabs(cur.y - prev.y), std::fabs(cur.z - prev.z)});
            check(jump < 0.015f, "Neutral pure blue continuous");
            prev = cur;
        }
    }
    {
        float3 prev = tonemap_bt2446a({0.0f, 0.0f, 190.0f}, 203.0f, 1000.0f, 0.0f);
        for (int b_i = 191; b_i <= 260; ++b_i) {
            const float3 cur = tonemap_bt2446a({0.0f, 0.0f, static_cast<float>(b_i)}, 203.0f, 1000.0f, 0.0f);
            check(min3_scalar(cur) >= 0.0f && max3_scalar(cur) <= 1.0f, "BT.2446A blue sweep in [0, 1]");
            const float jump = std::max({std::fabs(cur.x - prev.x), std::fabs(cur.y - prev.y), std::fabs(cur.z - prev.z)});
            check(jump < 0.02f, "BT.2446A pure blue continuous across 203 nits");
            prev = cur;
        }
    }

    {
        struct BlendPair {
            float3 a;
            float3 b;
        };
        const BlendPair pairs[] = {
            {{372.6f, 418.3f, 525.0f}, {422.4f, 298.2f, 154.3f}},
            {{81.2f, 243.6f, 710.5f}, {710.5f, 304.5f, 40.6f}},
        };
        for (const BlendPair &p : pairs) {
            for (int curve : {0, 1}) {
                const float3 out_a = tonemap_linear_sdr(p.a, curve, 0.0f, 203.0f, 1000.0f);
                const float3 out_b = tonemap_linear_sdr(p.b, curve, 0.0f, 203.0f, 1000.0f);
                const float max_end_y = std::max(luma_bt709(out_a), luma_bt709(out_b));
                float3 prev = out_a;
                for (int i = 1; i <= 100; ++i) {
                    const float t = static_cast<float>(i) / 100.0f;
                    const float3 c = lerp3(p.a, p.b, t);
                    const float3 cur = tonemap_linear_sdr(c, curve, 0.0f, 203.0f, 1000.0f);
                    check(luma_bt709(cur) <= max_end_y + 1e-3f,
                          "Opposing-color blend produces no luminance halo overshoot");
                    const float jump = std::max({std::fabs(cur.x - prev.x), std::fabs(cur.y - prev.y), std::fabs(cur.z - prev.z)});
                    check(jump < 0.02f, "Opposing-color blend stays continuous");
                    prev = cur;
                }
            }
        }
    }

    {
        const float3 ref = tonemap_bt2446a({203.0f, 203.0f, 203.0f}, 203.0f, 1000.0f, 0.0f);
        const float3 pw100_w = tonemap_bt2446a({100.0f, 100.0f, 100.0f}, 100.0f, 1000.0f, 0.0f);
        const float3 pw300_w = tonemap_bt2446a({300.0f, 300.0f, 300.0f}, 300.0f, 1000.0f, 0.0f);
        const float3 pw100_mid = tonemap_bt2446a({18.0f, 18.0f, 18.0f}, 100.0f, 1000.0f, 0.0f);
        const float3 pw300_mid = tonemap_bt2446a({54.0f, 54.0f, 54.0f}, 300.0f, 1000.0f, 0.0f);
        const float3 pw100_250 = tonemap_bt2446a({250.0f, 250.0f, 250.0f}, 100.0f, 1000.0f, 0.0f);
        const float3 pw100_500 = tonemap_bt2446a({500.0f, 500.0f, 500.0f}, 100.0f, 1000.0f, 0.0f);
        const float3 pw100_peak = tonemap_bt2446a({1000.0f, 1000.0f, 1000.0f}, 100.0f, 1000.0f, 0.0f);
        const float3 pw300_peak = tonemap_bt2446a({1000.0f, 1000.0f, 1000.0f}, 300.0f, 1000.0f, 0.0f);
        check(pw100_mid.x > 0.04f && pw100_mid.x < pw300_mid.x && pw300_mid.x < 0.18f,
              "BT.2446A scales midtones cleanly with peak-to-white headroom");
        check(pw100_w.x > 0.20f && pw100_w.x < ref.x && ref.x < pw300_w.x && pw300_w.x <= 0.70f,
              "BT.2446A diffuse white monotonic in headroom across paper_white_nits");
        check(pw100_250.x < 0.65f && pw100_250.x < pw100_500.x && pw100_500.x < pw100_peak.x &&
              pw100_peak.x >= 0.995f && pw300_peak.x >= 0.995f,
              "BT.2446A maps 1000-nit peak smoothly to ceiling without clipping or under-shoot");
    }

    {
        double sum = 0.0;
        for (int i = 0; i < 256; ++i) {
            const float u = static_cast<float>(i) / 255.0f;
            const float tri = reshape_uniform_to_triangle(u);
            check(tri >= -1.0001f && tri <= 1.0001f, "reshape_uniform_to_triangle in [-1, 1]");
            sum += tri;
        }
        check(std::fabs(sum / 256.0) < 0.02, "reshape_uniform_to_triangle mean ~ 0");

        uint32_t rng = 0x9E3779B9u;
        auto next_u = [&]() -> float {
            rng = rng * 1664525u + 1013904223u;
            return static_cast<float>(rng >> 8) / 16777216.0f;
        };
        double sx = 0.0, sy = 0.0, sxx = 0.0, syy = 0.0, sxy = 0.0;
        constexpr int kN = 1024;
        for (int i = 0; i < kN; ++i) {
            const float x = reshape_uniform_to_triangle(next_u());
            const float y = reshape_uniform_to_triangle(next_u());
            sx += x;
            sy += y;
            sxx += x * x;
            syy += y * y;
            sxy += x * y;
        }
        const double mx = sx / kN;
        const double my = sy / kN;
        const double cov = (sxy / kN) - mx * my;
        const double vx = (sxx / kN) - mx * mx;
        const double vy = (syy / kN) - my * my;
        const double corr = cov / std::sqrt(vx * vy);
        check(std::fabs(corr) < 0.1, "Independent reshaped TPDF channels stay uncorrelated");
    }

    {
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float pinf = std::numeric_limits<float>::infinity();
        const float ninf = -std::numeric_limits<float>::infinity();
        const float3 bad{qnan, pinf, ninf};
        const float3 sc = soft_clip_bt709_gamut(bad);
        check(std::isfinite(sc.x) && std::isfinite(sc.y) && std::isfinite(sc.z),
              "soft_clip_bt709_gamut sanitizes non-finite inputs");
        for (int curve = 0; curve <= 2; ++curve) {
            const float3 tm = tonemap_linear_sdr(bad, curve, 0.0f, 203.0f, 1000.0f);
            check(std::isfinite(tm.x) && std::isfinite(tm.y) && std::isfinite(tm.z) &&
                  min3_scalar(tm) >= 0.0f && max3_scalar(tm) <= 1.0f,
                  "Tone curves sanitize NaN/Inf cleanly");

            const float3 hi_ev = tonemap_linear_sdr({203.0f, 203.0f, 203.0f}, curve, 200.0f, 203.0f, 1000.0f);
            const float3 lo_ev = tonemap_linear_sdr({203.0f, 203.0f, 203.0f}, curve, -200.0f, 203.0f, 1000.0f);
            check(std::isfinite(hi_ev.x) && hi_ev.x > 0.99f && hi_ev.x <= 1.0f &&
                  std::isfinite(lo_ev.x) && lo_ev.x >= 0.0f && lo_ev.x < 1e-4f,
                  "Tone curves clamp extreme finite exposure_ev without Inf/black collapse");

            const float3 huge_pk = tonemap_linear_sdr({203.0f, 203.0f, 203.0f}, curve, 0.0f, 1.0f, 1e38f);
            check(std::isfinite(huge_pk.x) && huge_pk.x > 0.05f && huge_pk.x <= 1.0f,
                  "Tone curves clamp extreme reported_peak_nits without NaN/black collapse");

            for (float bad_p : {qnan, pinf, ninf, -10.0f, 0.0f}) {
                const float3 t1 = tonemap_linear_sdr({100.0f, 50.0f, 25.0f}, curve, bad_p, 203.0f, 1000.0f);
                const float3 t2 = tonemap_linear_sdr({100.0f, 50.0f, 25.0f}, curve, 0.0f, bad_p, 1000.0f);
                const float3 t3 = tonemap_linear_sdr({100.0f, 50.0f, 25.0f}, curve, 0.0f, 203.0f, bad_p);
                check(std::isfinite(t1.x) && min3_scalar(t1) >= 0.0f && max3_scalar(t1) <= 1.0f &&
                      std::isfinite(t2.x) && min3_scalar(t2) >= 0.0f && max3_scalar(t2) <= 1.0f &&
                      std::isfinite(t3.x) && min3_scalar(t3) >= 0.0f && max3_scalar(t3) <= 1.0f,
                      "Tone curves sanitize non-finite and non-positive parameters");
            }
        }
    }

    {
        const float3 mid_gray = {50.0f, 50.0f, 50.0f};
        const float3 chromatic = {60.0f, 35.0f, 20.0f};
        for (int curve = 0; curve < 3; ++curve) {
            const float3 m1 = tonemap_linear_sdr(mid_gray, curve, -1.0f, 203.0f, 1000.0f);
            const float3 z0 = tonemap_linear_sdr(mid_gray, curve, 0.0f, 203.0f, 1000.0f);
            const float3 p1 = tonemap_linear_sdr(mid_gray, curve, +1.0f, 203.0f, 1000.0f);
            check(m1.x < z0.x && z0.x < p1.x, "exposure_ev strictly monotonic on mid-gray");

            const float3 cm1 = tonemap_linear_sdr(chromatic, curve, -1.0f, 203.0f, 1000.0f);
            const float3 cz0 = tonemap_linear_sdr(chromatic, curve, 0.0f, 203.0f, 1000.0f);
            const float3 cp1 = tonemap_linear_sdr(chromatic, curve, +1.0f, 203.0f, 1000.0f);
            check(luma_bt709(cm1) < luma_bt709(cz0) && luma_bt709(cz0) < luma_bt709(cp1),
                  "exposure_ev strictly monotonic on chromatic HDR");
        }
        const float3 n25_p1 = tonemap_neutral({25.0f, 25.0f, 25.0f}, 203.0f, 1000.0f, +1.0f);
        const float3 n50_0 = tonemap_neutral({50.0f, 50.0f, 50.0f}, 203.0f, 1000.0f, 0.0f);
        check(std::fabs(n25_p1.x - n50_0.x) < 1e-5f, "Neutral +1 EV doubles linear exposure");

        const float3 b25_p1 = tonemap_bt2446a({25.0f, 25.0f, 25.0f}, 203.0f, 1000.0f, +1.0f);
        const float3 b50_0 = tonemap_bt2446a({50.0f, 50.0f, 50.0f}, 203.0f, 1000.0f, 0.0f);
        check(std::fabs(b25_p1.x - b50_0.x) < 1e-5f, "BT.2446A +1 EV doubles linear exposure");

        const float3 a50_p1 = tonemap_agx({50.0f, 30.0f, 15.0f}, 203.0f, 1000.0f, +1.0f);
        const float3 a100_0 = tonemap_agx({100.0f, 60.0f, 30.0f}, 203.0f, 1000.0f, 0.0f);
        check(std::fabs(a50_p1.x - a100_0.x) < 1e-5f &&
              std::fabs(a50_p1.y - a100_0.y) < 1e-5f &&
              std::fabs(a50_p1.z - a100_0.z) < 1e-5f,
              "AgX +1 EV matches 2x scene luminance at 0 EV");
    }

    {
        check(float_to_half(70000.0f) == 0x7BFFu, "float_to_half clamps +70000 to max finite FP16 (0x7BFF)");
        check(float_to_half(-70000.0f) == 0xFBFFu, "float_to_half clamps -70000 to -max finite FP16 (0xFBFF)");
        check(float_to_half(65520.0f) == 0x7BFFu, "float_to_half clamps rounding overflow 65520 to 0x7BFF");
        check(float_to_half(-std::numeric_limits<float>::infinity()) == 0u, "float_to_half maps -Inf to 0");
        check(float_to_half(std::numeric_limits<float>::infinity()) == 0u, "float_to_half maps +Inf to 0");

        const float sub_min = std::ldexp(1.0f, -24);
        const float sub_mid = std::ldexp(1.0f, -20);
        const float sub_hi = std::ldexp(1.0f, -15);
        check(float_to_half(sub_min) == 0x0001u, "float_to_half smallest positive subnormal 2^-24 == 0x0001");
        check(float_to_half(-sub_min) == 0x8001u, "float_to_half smallest negative subnormal -2^-24 == 0x8001");
        check(float_to_half(sub_mid) == 0x0010u, "float_to_half subnormal 2^-20 == 0x0010");
        check(float_to_half(sub_hi) == 0x0200u, "float_to_half subnormal 2^-15 == 0x0200");
        for (float sv : {sub_min, -sub_min, sub_mid, sub_hi}) {
            check(std::fabs(half_to_float(float_to_half(sv)) - sv) == 0.0f, "FP16 subnormal exact roundtrip");
        }
        check(float_to_half(std::ldexp(1.0f, -26)) == 0x0000u, "float_to_half deep underflow flushes to +0");
    }

    {
        const float3 test_srgb[] = {
            {0.0f, 0.0f, 0.0f},
            {1.0f, 1.0f, 1.0f},
            {0.5f, 0.5f, 0.5f},
            {0.25f, 0.60f, 0.90f},
            {0.85f, 0.15f, 0.40f},
        };
        for (float pw : {80.0f, 203.0f, 400.0f}) {
            const float3 pq_blk = reencode_srgb_to_hdr10_pq({0.0f, 0.0f, 0.0f}, pw);
            const float3 sc_blk = reencode_srgb_to_scrgb({0.0f, 0.0f, 0.0f}, pw);
            check(pq_blk.x == 0.0f && pq_blk.y == 0.0f && pq_blk.z == 0.0f &&
                  sc_blk.x == 0.0f && sc_blk.y == 0.0f && sc_blk.z == 0.0f,
                  "HDR preview reencode maps pure black to exact 0");

            const float3 pq_wht = reencode_srgb_to_hdr10_pq({1.0f, 1.0f, 1.0f}, pw);
            const float exp_pq_wht = nits_to_pq(pw);
            check(std::fabs(pq_wht.x - exp_pq_wht) < 1e-4f &&
                  std::fabs(pq_wht.y - exp_pq_wht) < 1e-4f &&
                  std::fabs(pq_wht.z - exp_pq_wht) < 1e-4f,
                  "reencode_srgb_to_hdr10_pq maps white to paper_white_nits in PQ");

            const float3 sc_wht = reencode_srgb_to_scrgb({1.0f, 1.0f, 1.0f}, pw);
            const float exp_sc_wht = pw / kScRgbUnitNits;
            check(std::fabs(sc_wht.x - exp_sc_wht) < 1e-5f &&
                  std::fabs(sc_wht.y - exp_sc_wht) < 1e-5f &&
                  std::fabs(sc_wht.z - exp_sc_wht) < 1e-5f,
                  "reencode_srgb_to_scrgb maps white to paper_white_nits / 80");

            for (const float3 &c : test_srgb) {
                const float3 pq = reencode_srgb_to_hdr10_pq(c, pw);
                const float3 rt_pq_lin = bt2020_to_bt709(pq_to_nits3(pq)) * (1.0f / pw);
                const float3 rt_pq_srgb = linear_to_srgb(rt_pq_lin);
                check(std::fabs(rt_pq_srgb.x - c.x) < 2e-3f &&
                      std::fabs(rt_pq_srgb.y - c.y) < 2e-3f &&
                      std::fabs(rt_pq_srgb.z - c.z) < 2e-3f,
                      "reencode_srgb_to_hdr10_pq round-trips accurately");

                const float3 sc = reencode_srgb_to_scrgb(c, pw);
                const float3 rt_sc_srgb = linear_to_srgb(sc * (kScRgbUnitNits / pw));
                check(std::fabs(rt_sc_srgb.x - c.x) < 1e-5f &&
                      std::fabs(rt_sc_srgb.y - c.y) < 1e-5f &&
                      std::fabs(rt_sc_srgb.z - c.z) < 1e-5f,
                      "reencode_srgb_to_scrgb round-trips accurately");
            }
        }

        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float pinf = std::numeric_limits<float>::infinity();
        const float ninf = -std::numeric_limits<float>::infinity();
        const float3 bad_rgb{qnan, pinf, ninf};
        for (float bad_pw : {qnan, pinf, ninf, -50.0f, 0.0f, 203.0f, 1e30f}) {
            const float3 pq_bad = reencode_srgb_to_hdr10_pq(bad_rgb, bad_pw);
            const float3 sc_bad = reencode_srgb_to_scrgb(bad_rgb, bad_pw);
            check(std::isfinite(pq_bad.x) && std::isfinite(pq_bad.y) && std::isfinite(pq_bad.z) &&
                  min3_scalar(pq_bad) >= 0.0f && max3_scalar(pq_bad) <= 1.0f &&
                  std::isfinite(sc_bad.x) && std::isfinite(sc_bad.y) && std::isfinite(sc_bad.z) &&
                  min3_scalar(sc_bad) >= 0.0f,
                  "HDR preview reencode sanitizes NaN/Inf color and paper_white_nits");
        }
    }
}

} // namespace su::test
