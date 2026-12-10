#include "color_math.hpp"
#include "config.hpp"
#include "encoders.hpp"
#include "hotkey_input.hpp"
#include "log.hpp"

#include <jxl/decode.h>
#include <miniz.h>

#define TINYEXR_USE_MINIZ 1
#define TINYEXR_USE_PIZ 1
#include <tinyexr.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <set>
#include <string>
#include <vector>

using namespace su;
using namespace su::color;

namespace {

int g_failures = 0;

void check(bool cond, const char *msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

uint32_t read_be32(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint16_t read_be16(const uint8_t *p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

struct PngChunk {
    std::string type;
    std::vector<uint8_t> data;
};

bool parse_png(const std::filesystem::path &path, std::vector<PngChunk> &chunks) {
    FILE *f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> bytes(static_cast<size_t>(sz));
    std::fread(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);

    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (bytes.size() < 8 || std::memcmp(bytes.data(), kSig, 8) != 0) return false;

    size_t pos = 8;
    while (pos + 12 <= bytes.size()) {
        const uint32_t len = read_be32(bytes.data() + pos);
        const uint8_t *type = bytes.data() + pos + 4;
        if (pos + 12 + len > bytes.size()) return false;
        const uint32_t stored_crc = read_be32(bytes.data() + pos + 8 + len);
        const uint32_t calc_crc = static_cast<uint32_t>(
            mz_crc32(MZ_CRC32_INIT, type, static_cast<mz_ulong>(len + 4)));
        if (stored_crc != calc_crc) {
            std::fprintf(stderr, "CRC mismatch in chunk %.4s\n", type);
            return false;
        }
        PngChunk c;
        c.type.assign(reinterpret_cast<const char *>(type), 4);
        c.data.assign(bytes.data() + pos + 8, bytes.data() + pos + 8 + len);
        chunks.push_back(std::move(c));
        pos += 12 + len;
    }
    return !chunks.empty() && chunks.back().type == "IEND";
}

const PngChunk *find_chunk(const std::vector<PngChunk> &chunks, const char *name) {
    for (const auto &c : chunks) {
        if (c.type == name) return &c;
    }
    return nullptr;
}

void test_color_math() {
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

    const Bt2390Context bt_ctx = make_bt2390_context(203.0f, 1000.0f, 0.0f);
    for (float n : {0.0f, 18.0f, 100.0f, 203.0f, 500.0f, 1000.0f, 2000.0f}) {
        const float slow = bt2390_scalar(n, 1000.0f);
        const float fast = bt2390_scalar_fast(n, bt_ctx);
        check(std::fabs(slow - fast) < 1e-4f, "bt2390_scalar_fast matches bt2390_scalar");
    }

    for (int curve = 0; curve <= 2; ++curve) {
        const float3 blk = tonemap_linear_sdr({0.0f, 0.0f, 0.0f}, curve, 0.0f, 203.0f, 1000.0f);
        const float3 mid = tonemap_linear_sdr({36.5f, 36.5f, 36.5f}, curve, 0.0f, 203.0f, 1000.0f);
        const float3 wht = tonemap_linear_sdr({203.0f, 203.0f, 203.0f}, curve, 0.0f, 203.0f, 1000.0f);
        const float3 hi  = tonemap_linear_sdr({4000.0f, 4000.0f, 4000.0f}, curve, 0.0f, 203.0f, 1000.0f);

        const float wht_srgb = linear_to_srgb_scalar(wht.x);
        check(std::fabs(blk.x) < 1e-4f, "Curve black <= ~0");
        check(mid.x > blk.x && wht.x > mid.x && hi.x >= wht.x, "Curve monotonic");
        check(wht_srgb >= 0.75f && wht_srgb <= 0.95f, "203 nits diffuse white well exposed");
        check(hi.x <= 1.0f + 1e-5f, "4000 nits <= 1.0");
    }

    const float3 neu_mid = tonemap_linear_sdr({36.54f, 36.54f, 36.54f}, 2, 0.0f, 203.0f, 1000.0f);
    const float3 bt_mid  = tonemap_linear_sdr({36.54f, 36.54f, 36.54f}, 0, 0.0f, 203.0f, 1000.0f);
    check(std::fabs(neu_mid.x - 0.18f) < 1e-4f, "Neutral preserves 18% gray");
    check(std::fabs(bt_mid.x - 0.18f) < 1e-4f, "BT.2390 preserves 18% gray");

    {
        const float3 agx_blk = tonemap_agx({0.0f, 0.0f, 0.0f}, 203.0f, 0.0f);
        check(agx_blk.x == 0.0f && agx_blk.y == 0.0f && agx_blk.z == 0.0f,
              "AgX maps pure black 0.0 to exact 0.0");

        const float3 agx_005 = tonemap_agx({0.005f * 203.0f, 0.005f * 203.0f, 0.005f * 203.0f}, 203.0f, 0.0f);
        const float3 agx_010 = tonemap_agx({0.01f * 203.0f, 0.01f * 203.0f, 0.01f * 203.0f}, 203.0f, 0.0f);
        const float srgb_005 = linear_to_srgb_scalar(agx_005.x);
        const float srgb_010 = linear_to_srgb_scalar(agx_010.x);
        check(srgb_005 >= 0.05f, "AgX 0.005 linear preserves shadow detail (sRGB >= 0.05)");
        check(srgb_010 >= 0.09f && srgb_010 > srgb_005, "AgX 0.01 linear preserves shadow detail (sRGB >= 0.09)");

        const float3 sat_1x  = tonemap_agx({203.0f, 10.0f, 10.0f}, 203.0f, 0.0f);
        const float3 sat_4x  = tonemap_agx({812.0f, 40.0f, 40.0f}, 203.0f, 0.0f);
        const float3 sat_16x = tonemap_agx({3248.0f, 160.0f, 160.0f}, 203.0f, 0.0f);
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
    }

    const float3 neu_750  = tonemap_linear_sdr({750.0f, 750.0f, 750.0f}, 2, 0.0f, 203.0f, 1000.0f);
    const float3 neu_1000 = tonemap_linear_sdr({1000.0f, 1000.0f, 1000.0f}, 2, 0.0f, 203.0f, 1000.0f);
    check(neu_750.x < 0.99f, "Neutral keeps 750 nits below clipping (< 0.99 linear)");
    check(neu_1000.x > 0.999f, "Neutral reaches peak at 1000 nits");

    const float3 neu_col = tonemap_linear_sdr({600.0f, 300.0f, 100.0f}, 2, 0.0f, 203.0f, 1000.0f);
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
        for (int curve : {0, 2}) {
            const float3 out_rgb = tonemap_linear_sdr(hdr, curve, 0.0f, 203.0f, 1000.0f);
            check(min3_scalar(out_rgb) >= -1e-5f && max3_scalar(out_rgb) <= 1.00001f,
                  "Curve output stays within [0, 1] sRGB gamut");
            const float out_h = oklab_hue_deg(out_rgb);
            float dh = std::fabs(out_h - orig_h);
            if (dh > 180.0f) dh = 360.0f - dh;
            check(dh < 0.5f, "Neutral/BT.2390 preserve OKLab perceptual hue");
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

    {
        float3 prev = tonemap_neutral({0.0f, 0.0f, 0.50f * 203.0f}, 203.0f, 1000.0f, 0.0f);
        for (int step = 101; step <= 300; ++step) {
            const float b_nits = (static_cast<float>(step) * 0.005f) * 203.0f;
            const float3 cur = tonemap_neutral({0.0f, 0.0f, b_nits}, 203.0f, 1000.0f, 0.0f);
            check(min3_scalar(cur) >= 0.0f && max3_scalar(cur) <= 1.0f, "Neutral blue sweep in [0, 1]");
            const float jump = std::max({std::fabs(cur.x - prev.x), std::fabs(cur.y - prev.y), std::fabs(cur.z - prev.z)});
            check(jump < 0.015f, "Neutral pure blue continuous across 0.55 knee");
            prev = cur;
        }
    }
    {
        float3 prev = tonemap_bt2390({0.0f, 0.0f, 190.0f}, 203.0f, 1000.0f, 0.0f);
        for (int b_i = 191; b_i <= 260; ++b_i) {
            const float3 cur = tonemap_bt2390({0.0f, 0.0f, static_cast<float>(b_i)}, 203.0f, 1000.0f, 0.0f);
            check(min3_scalar(cur) >= 0.0f && max3_scalar(cur) <= 1.0f, "BT.2390 blue sweep in [0, 1]");
            const float jump = std::max({std::fabs(cur.x - prev.x), std::fabs(cur.y - prev.y), std::fabs(cur.z - prev.z)});
            check(jump < 0.02f, "BT.2390 pure blue continuous across 203 nits");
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
            for (int curve : {0, 2}) {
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
        const float3 ref = tonemap_bt2390({203.0f, 203.0f, 203.0f}, 203.0f, 1000.0f, 0.0f);
        const float3 pw100_w = tonemap_bt2390({100.0f, 100.0f, 100.0f}, 100.0f, 1000.0f, 0.0f);
        const float3 pw300_w = tonemap_bt2390({300.0f, 300.0f, 300.0f}, 300.0f, 1000.0f, 0.0f);
        const float3 pw100_mid = tonemap_bt2390({18.0f, 18.0f, 18.0f}, 100.0f, 1000.0f, 0.0f);
        const float3 pw300_mid = tonemap_bt2390({54.0f, 54.0f, 54.0f}, 300.0f, 1000.0f, 0.0f);
        const float3 pw100_250 = tonemap_bt2390({250.0f, 250.0f, 250.0f}, 100.0f, 1000.0f, 0.0f);
        const float3 pw100_500 = tonemap_bt2390({500.0f, 500.0f, 500.0f}, 100.0f, 1000.0f, 0.0f);
        const float3 pw100_peak = tonemap_bt2390({1000.0f, 1000.0f, 1000.0f}, 100.0f, 1000.0f, 0.0f);
        const float3 pw300_peak = tonemap_bt2390({1000.0f, 1000.0f, 1000.0f}, 300.0f, 1000.0f, 0.0f);
        check(std::fabs(pw100_mid.x - 0.18f) < 1e-3f && std::fabs(pw300_mid.x - 0.18f) < 1e-3f,
              "BT.2390 preserves 18% gray across paper_white_nits");
        check(pw100_w.x > 0.55f && pw100_w.x < ref.x && ref.x < pw300_w.x && pw300_w.x <= 0.99f,
              "BT.2390 diffuse white monotonic in headroom across paper_white_nits");
        check(pw100_250.x < 0.97f && pw100_250.x < pw100_500.x && pw100_500.x < pw100_peak.x &&
              pw100_peak.x >= 0.995f && pw300_peak.x >= 0.995f,
              "BT.2390 maps 1000-nit peak smoothly to ceiling without clipping or under-shoot");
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
        }
    }
}

RawCaptureData make_test_hdr_image(uint32_t w, uint32_t h) {
    RawCaptureData raw;
    raw.width = w;
    raw.height = h;
    raw.dxgi_format = 10; // RGBA16F
    raw.color_kind = SourceColorKind::ScRgb;
    raw.pixel_stride = 8;
    raw.row_stride = w * 8;
    raw.pixels.resize(static_cast<size_t>(w) * h * 8);

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const float t = static_cast<float>(x) / static_cast<float>(w - 1);
            float nits = t * 1000.0f;
            if (x == 0 && y == 0) nits = 203.0f;
            if (x == 1 && y == 0) nits = 1000.0f;
            const float scrgb = nits / kScRgbUnitNits;

            uint16_t px[4] = {
                float_to_half(scrgb),
                float_to_half(scrgb),
                float_to_half(scrgb),
                float_to_half(1.0f)};
            if (x == 2 && y == 0) {
                px[0] = 0x7E00u;
            }
            std::memcpy(raw.pixels.data() + (static_cast<size_t>(y) * w + x) * 8, px, 8);
        }
    }
    return raw;
}

RawCaptureData make_test_hdr10_image(uint32_t w, uint32_t h, SourceColorKind kind = SourceColorKind::Hdr10Pq) {
    RawCaptureData raw;
    raw.width = w;
    raw.height = h;
    raw.dxgi_format = 24; // RGB10A2
    raw.color_kind = kind;
    raw.pixel_stride = 4;
    raw.row_stride = w * 4;
    raw.pixels.resize(static_cast<size_t>(w) * h * 4);

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const float t = static_cast<float>(x) / static_cast<float>(w - 1);
            uint32_t r = 0, g = 0, b = 0;
            if (kind == SourceColorKind::Hdr10Pq) {
                const float nits = (x == 0 && y == 0) ? 203.0f : ((x == 1 && y == 0) ? 1000.0f : t * 1000.0f);
                const float pq = nits_to_pq(nits);
                r = g = b = static_cast<uint32_t>(std::clamp(std::lround(pq * 1023.0f), 0L, 1023L));
            } else {
                r = static_cast<uint32_t>(std::clamp(std::lround(t * 1023.0f), 0L, 1023L));
                g = static_cast<uint32_t>(std::clamp(std::lround(t * 0.5f * 1023.0f), 0L, 1023L));
                b = 512u;
            }
            const uint32_t packed = (3u << 30) | (b << 20) | (g << 10) | r;
            std::memcpy(raw.pixels.data() + (static_cast<size_t>(y) * w + x) * 4, &packed, 4);
        }
    }
    return raw;
}

bool has_valid_jxl_signature(const std::vector<uint8_t> &b) {
    static constexpr uint8_t kContainerSig[12] = {
        0x00, 0x00, 0x00, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A};
    return (b.size() > 16 && b[0] == 0xFF && b[1] == 0x0A) ||
           (b.size() > 24 && std::memcmp(b.data(), kContainerSig, 12) == 0);
}

std::vector<uint8_t> read_file_bytes(const std::filesystem::path &path) {
    FILE *f = _wfopen(path.c_str(), L"rb");
    if (!f) return {};
    std::fseek(f, 0, SEEK_END);
    const long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> bytes(sz > 0 ? static_cast<size_t>(sz) : 0u);
    if (!bytes.empty()) {
        std::fread(bytes.data(), 1, bytes.size(), f);
    }
    std::fclose(f);
    return bytes;
}

bool decode_jxl_for_test(
    const std::filesystem::path &path,
    JxlBasicInfo &out_info,
    JxlColorEncoding &out_ce,
    std::vector<uint16_t> &out_pixels_u16) {
    const auto bytes = read_file_bytes(path);
    if (bytes.empty()) {
        return false;
    }
    JxlDecoder *dec = JxlDecoderCreate(nullptr);
    if (dec == nullptr) {
        return false;
    }
    struct Guard {
        JxlDecoder *d = nullptr;
        ~Guard() { if (d) JxlDecoderDestroy(d); }
    } guard{dec};

    if (JxlDecoderSubscribeEvents(
            dec,
            JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS) {
        return false;
    }
    if (JxlDecoderSetKeepOrientation(dec, JXL_TRUE) != JXL_DEC_SUCCESS) {
        return false;
    }
    if (JxlDecoderSetInput(dec, bytes.data(), bytes.size()) != JXL_DEC_SUCCESS) {
        return false;
    }
    JxlDecoderCloseInput(dec);

    JxlPixelFormat fmt{};
    fmt.num_channels = 3;
    fmt.data_type = JXL_TYPE_UINT16;
    fmt.endianness = JXL_LITTLE_ENDIAN;
    fmt.align = 0;

    bool got_info = false;
    bool got_color = false;
    bool got_image = false;
    for (;;) {
        const JxlDecoderStatus st = JxlDecoderProcessInput(dec);
        if (st == JXL_DEC_BASIC_INFO) {
            if (JxlDecoderGetBasicInfo(dec, &out_info) != JXL_DEC_SUCCESS) {
                return false;
            }
            got_info = true;
        } else if (st == JXL_DEC_COLOR_ENCODING) {
            if (JxlDecoderGetColorAsEncodedProfile(dec, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &out_ce) != JXL_DEC_SUCCESS) {
                return false;
            }
            got_color = true;
        } else if (st == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
            size_t out_bytes = 0;
            if (JxlDecoderImageOutBufferSize(dec, &fmt, &out_bytes) != JXL_DEC_SUCCESS) {
                return false;
            }
            out_pixels_u16.resize((out_bytes + 1u) / 2u);
            if (JxlDecoderSetImageOutBuffer(dec, &fmt, out_pixels_u16.data(), out_bytes) != JXL_DEC_SUCCESS) {
                return false;
            }
            JxlBitDepth bd{};
            bd.type = JXL_BIT_DEPTH_FROM_CODESTREAM;
            if (JxlDecoderSetImageOutBitDepth(dec, &bd) != JXL_DEC_SUCCESS) {
                return false;
            }
        } else if (st == JXL_DEC_FULL_IMAGE) {
            got_image = true;
        } else if (st == JXL_DEC_SUCCESS) {
            break;
        } else {
            return false;
        }
    }
    return got_info && got_color && got_image;
}

RawCaptureData make_textured_hdr10_image(uint32_t w, uint32_t h, SourceColorKind kind) {
    RawCaptureData raw;
    raw.width = w;
    raw.height = h;
    raw.dxgi_format = 24;
    raw.color_kind = kind;
    raw.pixel_stride = 4;
    raw.row_stride = w * 4;
    raw.pixels.resize(static_cast<size_t>(w) * h * 4);
    uint32_t state = 0x12345678u;
    auto next_u32 = [&]() -> uint32_t {
        state = state * 1664525u + 1013904223u;
        return state;
    };
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const float u = static_cast<float>(x) / static_cast<float>(w - 1);
            const float v = static_cast<float>(y) / static_cast<float>(h - 1);
            const uint32_t noise = (next_u32() >> 26) & 63u;
            uint32_t r = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(u * 900.0f)) + static_cast<int>(noise), 0, 1023));
            uint32_t g = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(v * 820.0f)) + static_cast<int>(noise >> 1), 0, 1023));
            uint32_t b = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround((1.0f - u) * 760.0f)) + static_cast<int>((noise * 3u) & 63u), 0, 1023));
            const uint32_t packed = (3u << 30) | (b << 20) | (g << 10) | r;
            std::memcpy(raw.pixels.data() + (static_cast<size_t>(y) * w + x) * 4, &packed, 4);
        }
    }
    return raw;
}

void test_encoders() {
    const std::filesystem::path tmp_dir = std::filesystem::temp_directory_path() / L"su_unit_tests";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    const RawCaptureData raw = make_test_hdr_image(512, 64);
    EncodeStats stats{};
    std::string err;

    {
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngSdr8;
        opts.output_path = tmp_dir / L"test_sdr8.png";
        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());

        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "valid PNG sdr8");
        const PngChunk *ihdr = find_chunk(chunks, "IHDR");
        const PngChunk *srgb = find_chunk(chunks, "sRGB");
        check(ihdr && ihdr->data[8] == 8 && ihdr->data[9] == 2, "sdr8 IHDR 8-bit RGB");
        check(srgb && srgb->data.size() == 1 && srgb->data[0] == 0, "sdr8 sRGB chunk");
    }

    {
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngSdr16;
        opts.output_path = tmp_dir / L"test_sdr16.png";
        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());

        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "valid PNG sdr16");
        const PngChunk *ihdr = find_chunk(chunks, "IHDR");
        check(ihdr && ihdr->data[8] == 16 && ihdr->data[9] == 2, "sdr16 IHDR 16-bit RGB");
        check(find_chunk(chunks, "sRGB") != nullptr, "sdr16 sRGB chunk");
    }

    {
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngHdr16;
        opts.sdr_copy_format = SdrCopyFormat::Png;
        opts.sdr_copy_depth = SdrCopyDepth::Bits8;
        opts.output_path = tmp_dir / L"test_hdr16_hdr.png";
        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());
        check(std::filesystem::exists(tmp_dir / L"test_hdr16_sdr.png"), "companion _hdr -> _sdr replacement");

        CaptureEncodeOptions opts_fallback = opts;
        opts_fallback.output_path = tmp_dir / L"plain_hdr16.png";
        check(encode_and_write_capture(raw, opts_fallback, nullptr, stats, err), err.c_str());
        check(std::filesystem::exists(tmp_dir / L"plain_hdr16_sdr.png"), "companion fallback _sdr copy saved");

        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "valid PNG hdr16");
        const PngChunk *ihdr = find_chunk(chunks, "IHDR");
        const PngChunk *cicp = find_chunk(chunks, "cICP");
        const PngChunk *chrm = find_chunk(chunks, "cHRM");
        const PngChunk *mdcv = find_chunk(chunks, "mDCV");
        const PngChunk *clli = find_chunk(chunks, "cLLI");
        check(ihdr && ihdr->data[8] == 16, "hdr16 16-bit");
        check(find_chunk(chunks, "sRGB") == nullptr, "hdr16 omits sRGB chunk");
        check(find_chunk(chunks, "cLLi") == nullptr, "hdr16 does not write lowercase cLLi");
        check(cicp && cicp->data == std::vector<uint8_t>({9, 16, 0, 1}), "hdr16 cICP BT.2020 PQ");
        check(chrm && chrm->data.size() == 32 && read_be32(chrm->data.data() + 8) == 70800u, "hdr16 cHRM BT.2020");
        check(mdcv && mdcv->data.size() == 24 && read_be16(mdcv->data.data()) == 35400u, "hdr16 mDCV");
        check(clli && clli->data.size() == 8 && read_be32(clli->data.data()) >= 9990000u, "hdr16 cLLI ~1000 nits");

        const PngChunk *idat = find_chunk(chunks, "IDAT");
        check(idat != nullptr, "hdr16 IDAT exists");
        if (idat) {
            const size_t row_bytes = raw.width * 6;
            const size_t raw_bytes = (row_bytes + 1) * raw.height;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK, "IDAT uncompress");
            const uint8_t filter_type = inflated[0];
            uint16_t pq16_r = 0;
            if (filter_type == 1 || filter_type == 4 || filter_type == 2) {
                pq16_r = read_be16(&inflated[1]);
            }
            const int expected = static_cast<int>(std::lround(nits_to_pq(203.0f) * 65535.0f));
            check(std::abs(static_cast<int>(pq16_r) - expected) <= 2, "hdr16 203 nits PQ16 pixel check");
        }
    }

    {
        const ExrCompression exr_comps[3] = {ExrCompression::Piz, ExrCompression::Zip, ExrCompression::Pxr24};
        const int tinyexr_comps[3] = {TINYEXR_COMPRESSIONTYPE_PIZ, TINYEXR_COMPRESSIONTYPE_ZIP, TINYEXR_COMPRESSIONTYPE_PXR24};
        const wchar_t *exr_names[3] = {L"test_piz.exr", L"test_zip.exr", L"test_pxr24.exr"};
        std::vector<uint16_t> ref_b, ref_g, ref_r;

        for (int comp_idx = 0; comp_idx < 3; ++comp_idx) {
            CaptureEncodeOptions opts;
            opts.export_format = ExportFormat::ExrHdr16;
            opts.exr_compression = exr_comps[comp_idx];
            opts.exr_primaries = ExrPrimaries::Rec709;
            opts.sdr_copy_format = SdrCopyFormat::Off;
            opts.output_path = tmp_dir / exr_names[comp_idx];

            check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());

            const std::string exr_u8 = path_to_utf8(opts.output_path);
            EXRVersion ver{};
            check(ParseEXRVersionFromFile(&ver, exr_u8.c_str()) == TINYEXR_SUCCESS, "EXR version valid");

            EXRHeader hdr{};
            InitEXRHeader(&hdr);
            const char *perr = nullptr;
            check(ParseEXRHeaderFromFile(&hdr, &ver, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS, "EXR header valid");
            check(hdr.compression_type == tinyexr_comps[comp_idx], "EXR compression matches");
            check(hdr.num_channels == 3 &&
                  std::strcmp(hdr.channels[0].name, "B") == 0 &&
                  std::strcmp(hdr.channels[1].name, "G") == 0 &&
                  std::strcmp(hdr.channels[2].name, "R") == 0,
                  "EXR alphabetical B/G/R channels");

            bool found_white_lum = false;
            bool found_chrom = false;
            bool found_colorspace_no_nul = false;
            bool found_software_no_nul = false;
            for (int i = 0; i < hdr.num_custom_attributes; ++i) {
                const auto &a = hdr.custom_attributes[i];
                if (std::strcmp(a.name, "whiteLuminance") == 0 && a.size == 4) {
                    float wl = 0.0f;
                    std::memcpy(&wl, a.value, 4);
                    found_white_lum = (std::fabs(wl - 203.0f) < 1e-4f);
                }
                if (std::strcmp(a.name, "chromaticities") == 0 && a.size == 32) {
                    found_chrom = true;
                }
                if (std::strcmp(a.name, "colorspace") == 0 && a.size > 0) {
                    found_colorspace_no_nul = (a.value[a.size - 1] != '\0');
                }
                if (std::strcmp(a.name, "software") == 0 && a.size > 0) {
                    found_software_no_nul = (a.value[a.size - 1] != '\0');
                }
            }
            check(found_white_lum, "EXR whiteLuminance == 203.0");
            check(found_chrom, "EXR chromaticities present");
            check(found_colorspace_no_nul, "EXR colorspace has no trailing null");
            check(found_software_no_nul, "EXR software has no trailing null");

            EXRImage img{};
            InitEXRImage(&img);
            check(LoadEXRImageFromFile(&img, &hdr, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS, "EXR image reload");
            const size_t px_count = static_cast<size_t>(raw.width) * raw.height;
            const uint16_t *pb = reinterpret_cast<const uint16_t *>(img.images[0]);
            const uint16_t *pg = reinterpret_cast<const uint16_t *>(img.images[1]);
            const uint16_t *pr = reinterpret_cast<const uint16_t *>(img.images[2]);
            const float px0 = half_to_float(pr[0]);
            const float px1 = half_to_float(pr[1]);
            const float px2 = half_to_float(pr[2]);
            check(std::fabs(px0 - 1.0f) < 1e-3f, "EXR 203 nits == 1.0 linear");
            check(std::fabs(px1 - (1000.0f / 203.0f)) < 2e-2f, "EXR 1000 nits == 4.926 linear");
            check(px2 == 0.0f, "EXR NaN pixel sanitized to 0");

            if (comp_idx == 0) {
                ref_b.assign(pb, pb + px_count);
                ref_g.assign(pg, pg + px_count);
                ref_r.assign(pr, pr + px_count);
            } else {
                check(std::memcmp(pb, ref_b.data(), px_count * 2u) == 0 &&
                      std::memcmp(pg, ref_g.data(), px_count * 2u) == 0 &&
                      std::memcmp(pr, ref_r.data(), px_count * 2u) == 0,
                      "EXR 3-channel HALF RGB is bit-exact lossless across PIZ/ZIP/PXR24");
            }

            const uint64_t raw_payload = static_cast<uint64_t>(raw.width) * raw.height * 6u;
            check(stats.primary_bytes < raw_payload, "EXR compression reduced size");

            FreeEXRImage(&img);
            FreeEXRHeader(&hdr);
        }
    }

    {
        CaptureEncodeOptions opts;
        check(opts.exr_primaries == ExrPrimaries::Rec2020, "Default CaptureEncodeOptions exr_primaries is Rec2020");
        opts.export_format = ExportFormat::ExrHdr16;
        opts.exr_primaries = ExrPrimaries::AcesCg;
        opts.sdr_copy_format = SdrCopyFormat::Off;
        opts.output_path = tmp_dir / L"test_acescg.exr";
        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());

        const std::string exr_u8 = path_to_utf8(opts.output_path);
        EXRVersion ver{};
        EXRHeader hdr{};
        InitEXRHeader(&hdr);
        const char *perr = nullptr;
        check(ParseEXRVersionFromFile(&ver, exr_u8.c_str()) == TINYEXR_SUCCESS &&
              ParseEXRHeaderFromFile(&hdr, &ver, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS,
              "ACEScg EXR valid header");
        std::string cs_val;
        for (int i = 0; i < hdr.num_custom_attributes; ++i) {
            if (std::strcmp(hdr.custom_attributes[i].name, "colorspace") == 0) {
                cs_val.assign(reinterpret_cast<const char *>(hdr.custom_attributes[i].value),
                              static_cast<size_t>(hdr.custom_attributes[i].size));
            }
        }
        check(cs_val == "ACEScg", "EXR colorspace attribute is ACEScg");
        EXRImage img{};
        InitEXRImage(&img);
        check(LoadEXRImageFromFile(&img, &hdr, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS, "ACEScg EXR reload");
        const float r0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[2])[0]);
        const float g0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[1])[0]);
        const float3 expected = bt709_to_acescg({1.0f, 1.0f, 1.0f});
        check(std::fabs(r0 - expected.x) < 1e-2f && std::fabs(g0 - expected.y) < 1e-2f,
              "ACEScg EXR converts 203-nit neutral accurately");
        FreeEXRImage(&img);
        FreeEXRHeader(&hdr);
    }

    {
        const ExrCompression exr_comps[3] = {ExrCompression::Piz, ExrCompression::Zip, ExrCompression::Pxr24};
        const int tinyexr_comps[3] = {TINYEXR_COMPRESSIONTYPE_PIZ, TINYEXR_COMPRESSIONTYPE_ZIP, TINYEXR_COMPRESSIONTYPE_PXR24};
        const wchar_t *z_names[3] = {L"test_piz_z.exr", L"test_zip_z.exr", L"test_pxr24_z.exr"};

        RawCaptureData raw_z = make_test_hdr_image(37, 23);
        const size_t px_count = static_cast<size_t>(raw_z.width) * raw_z.height;
        raw_z.depth_z.resize(px_count);
        for (size_t i = 0; i < px_count; ++i) {
            if (i == 0) raw_z.depth_z[i] = -0.0f;
            else if (i == 1) raw_z.depth_z[i] = 0.25f;
            else if (i == 2) raw_z.depth_z[i] = std::numeric_limits<float>::quiet_NaN();
            else if (i == 3) raw_z.depth_z[i] = 1.25f;
            else raw_z.depth_z[i] = 1.0f / (1.0f + 0.037f * static_cast<float>(i));
        }

        std::vector<uint16_t> ref_b, ref_g, ref_r;
        for (int comp_idx = 0; comp_idx < 3; ++comp_idx) {
            CaptureEncodeOptions opts;
            opts.export_format = ExportFormat::ExrHdr16;
            opts.exr_compression = exr_comps[comp_idx];
            opts.exr_primaries = ExrPrimaries::Rec709;
            opts.exr_include_depth = true;
            opts.sdr_copy_format = SdrCopyFormat::Off;
            opts.output_path = tmp_dir / z_names[comp_idx];

            check(encode_and_write_capture(raw_z, opts, nullptr, stats, err), err.c_str());
            check(stats.wrote_depth_z, "EXR capture reports wrote_depth_z when Z plane provided");

            const std::string exr_u8 = path_to_utf8(opts.output_path);
            EXRVersion ver{};
            check(ParseEXRVersionFromFile(&ver, exr_u8.c_str()) == TINYEXR_SUCCESS, "EXR+Z version valid");

            EXRHeader hdr{};
            InitEXRHeader(&hdr);
            const char *perr = nullptr;
            check(ParseEXRHeaderFromFile(&hdr, &ver, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS, "EXR+Z header valid");
            check(hdr.compression_type == tinyexr_comps[comp_idx], "EXR+Z compression matches");
            check(hdr.num_channels == 4 &&
                  std::strcmp(hdr.channels[0].name, "B") == 0 &&
                  std::strcmp(hdr.channels[1].name, "G") == 0 &&
                  std::strcmp(hdr.channels[2].name, "R") == 0 &&
                  std::strcmp(hdr.channels[3].name, "Z") == 0,
                  "EXR+Z alphabetical B/G/R/Z channels");
            check(hdr.channels[0].pixel_type == TINYEXR_PIXELTYPE_HALF &&
                  hdr.channels[1].pixel_type == TINYEXR_PIXELTYPE_HALF &&
                  hdr.channels[2].pixel_type == TINYEXR_PIXELTYPE_HALF &&
                  hdr.channels[3].pixel_type == TINYEXR_PIXELTYPE_FLOAT,
                  "EXR+Z uses HALF for B/G/R and FLOAT for Z");

            EXRImage img{};
            InitEXRImage(&img);
            check(LoadEXRImageFromFile(&img, &hdr, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS, "EXR+Z image reload");
            const uint16_t *pb = reinterpret_cast<const uint16_t *>(img.images[0]);
            const uint16_t *pg = reinterpret_cast<const uint16_t *>(img.images[1]);
            const uint16_t *pr = reinterpret_cast<const uint16_t *>(img.images[2]);
            const float *pz = reinterpret_cast<const float *>(img.images[3]);
            check(std::fabs(half_to_float(pr[0]) - 1.0f) < 1e-3f &&
                  std::fabs(half_to_float(pr[1]) - (1000.0f / 203.0f)) < 2e-2f,
                  "EXR+Z preserves RGB HDR values");

            if (comp_idx == 0) {
                ref_b.assign(pb, pb + px_count);
                ref_g.assign(pg, pg + px_count);
                ref_r.assign(pr, pr + px_count);
            } else {
                check(std::memcmp(pb, ref_b.data(), px_count * 2u) == 0 &&
                      std::memcmp(pg, ref_g.data(), px_count * 2u) == 0 &&
                      std::memcmp(pr, ref_r.data(), px_count * 2u) == 0,
                      "EXR+Z RGB is bit-exact lossless across PIZ/ZIP/PXR24");
            }

            bool z_bit_exact = true;
            for (size_t i = 0; i < px_count; ++i) {
                const float exp_z = round_depth_fp24(raw_z.depth_z[i]);
                uint32_t got_b = 0, exp_b = 0;
                std::memcpy(&got_b, &pz[i], 4);
                std::memcpy(&exp_b, &exp_z, 4);
                if (got_b != exp_b) {
                    z_bit_exact = false;
                    break;
                }
            }
            check(z_bit_exact, "EXR+Z matches round_depth_fp24(src_z) bit-for-bit across PIZ/ZIP/PXR24");

            FreeEXRImage(&img);
            FreeEXRHeader(&hdr);
        }

        {
            RawCaptureData odd_rgb = make_test_hdr_image(37, 23);
            CaptureEncodeOptions opts;
            opts.export_format = ExportFormat::ExrHdr16;
            opts.exr_compression = ExrCompression::Pxr24;
            opts.exr_primaries = ExrPrimaries::Rec709;
            opts.sdr_copy_format = SdrCopyFormat::Off;
            opts.output_path = tmp_dir / L"test_pxr24_odd37x23_rgb.exr";
            check(encode_and_write_capture(odd_rgb, opts, nullptr, stats, err), err.c_str());

            EXRVersion ver{};
            EXRHeader hdr{};
            InitEXRHeader(&hdr);
            const char *perr = nullptr;
            const std::string u8 = path_to_utf8(opts.output_path);
            check(ParseEXRVersionFromFile(&ver, u8.c_str()) == TINYEXR_SUCCESS &&
                  ParseEXRHeaderFromFile(&hdr, &ver, u8.c_str(), &perr) == TINYEXR_SUCCESS &&
                  hdr.compression_type == TINYEXR_COMPRESSIONTYPE_PXR24 && hdr.num_channels == 3,
                  "Odd-height 37x23 3-channel PXR24 EXR header valid");
            EXRImage img{};
            InitEXRImage(&img);
            check(LoadEXRImageFromFile(&img, &hdr, u8.c_str(), &perr) == TINYEXR_SUCCESS,
                  "Odd-height 37x23 3-channel PXR24 EXR reload");
            check(std::memcmp(img.images[0], ref_b.data(), px_count * 2u) == 0 &&
                  std::memcmp(img.images[1], ref_g.data(), px_count * 2u) == 0 &&
                  std::memcmp(img.images[2], ref_r.data(), px_count * 2u) == 0,
                  "Odd-height 37x23 3-channel PXR24 RGB is bit-exact");
            FreeEXRImage(&img);
            FreeEXRHeader(&hdr);

            RawCaptureData tiny_incomp;
            tiny_incomp.width = 4;
            tiny_incomp.height = 1;
            tiny_incomp.dxgi_format = 10;
            tiny_incomp.color_kind = SourceColorKind::ScRgb;
            tiny_incomp.pixel_stride = 8;
            tiny_incomp.row_stride = 32;
            tiny_incomp.pixels.resize(32);
            const uint16_t raw_h[4][4] = {
                {float_to_half(0.13f), float_to_half(2.71f), float_to_half(0.89f), float_to_half(1.0f)},
                {float_to_half(4.17f), float_to_half(0.03f), float_to_half(1.93f), float_to_half(1.0f)},
                {float_to_half(0.61f), float_to_half(3.31f), float_to_half(0.29f), float_to_half(1.0f)},
                {float_to_half(2.23f), float_to_half(0.47f), float_to_half(5.09f), float_to_half(1.0f)},
            };
            std::memcpy(tiny_incomp.pixels.data(), raw_h, sizeof(raw_h));
            for (bool with_z : {false, true}) {
                RawCaptureData tc = tiny_incomp;
                if (with_z) {
                    tc.depth_z = {0.111111f, 0.777777f, 0.333333f, 0.919191f};
                }
                opts.exr_include_depth = with_z;
                opts.output_path = tmp_dir / (with_z ? L"test_pxr24_4x1_z.exr" : L"test_pxr24_4x1_rgb.exr");
                check(encode_and_write_capture(tc, opts, nullptr, stats, err), err.c_str());

                EXRVersion tv{};
                EXRHeader th{};
                InitEXRHeader(&th);
                EXRImage ti{};
                InitEXRImage(&ti);
                const std::string tu8 = path_to_utf8(opts.output_path);
                check(ParseEXRVersionFromFile(&tv, tu8.c_str()) == TINYEXR_SUCCESS &&
                      ParseEXRHeaderFromFile(&th, &tv, tu8.c_str(), &perr) == TINYEXR_SUCCESS &&
                      LoadEXRImageFromFile(&ti, &th, tu8.c_str(), &perr) == TINYEXR_SUCCESS,
                      "Tiny 4x1 incompressible PXR24 EXR round-trips cleanly");
                if (with_z && ti.images != nullptr) {
                    const float *tz = reinterpret_cast<const float *>(ti.images[3]);
                    bool ok_z = true;
                    for (size_t i = 0; i < 4; ++i) {
                        const float ez = round_depth_fp24(tc.depth_z[i]);
                        uint32_t gb = 0, eb = 0;
                        std::memcpy(&gb, &tz[i], 4);
                        std::memcpy(&eb, &ez, 4);
                        if (gb != eb) ok_z = false;
                    }
                    check(ok_z, "Tiny 4x1 incompressible PXR24 Z matches round_depth_fp24 bit-for-bit");
                }
                FreeEXRImage(&ti);
                FreeEXRHeader(&th);
            }
        }

        {
            RawCaptureData grad = make_test_hdr_image(256, 256);
            grad.depth_z.resize(256u * 256u);
            for (uint32_t y = 0; y < 256u; ++y) {
                const float v = static_cast<float>(y) / 255.0f;
                for (uint32_t x = 0; x < 256u; ++x) {
                    const float u = static_cast<float>(x) / 255.0f;
                    const float z_lin = 0.002f + 0.993f / (1.0f + 12.0f * (1.0f - v) * (0.75f + 0.5f * u));
                    grad.depth_z[static_cast<size_t>(y) * 256u + x] = z_lin;
                }
            }
            const uint64_t raw_rgbz_bytes = 256ull * 256ull * 10ull;
            uint64_t sizes[3] = {};
            const wchar_t *gnames[3] = {L"grad_256_piz.exr", L"grad_256_zip.exr", L"grad_256_pxr24.exr"};
            for (int c = 0; c < 3; ++c) {
                CaptureEncodeOptions opts;
                opts.export_format = ExportFormat::ExrHdr16;
                opts.exr_compression = exr_comps[c];
                opts.exr_include_depth = true;
                opts.sdr_copy_format = SdrCopyFormat::Off;
                opts.output_path = tmp_dir / gnames[c];
                check(encode_and_write_capture(grad, opts, nullptr, stats, err), err.c_str());
                sizes[c] = stats.primary_bytes;
            }
            check(sizes[1] < raw_rgbz_bytes / 2u, "FP24-rounded ZIP EXR+Z achieves >2x compression on 256x256 gradient");
            check(sizes[2] < raw_rgbz_bytes / 4u, "PXR24 EXR+Z achieves >4x compression on 256x256 gradient");
            check(sizes[2] < sizes[1], "PXR24 EXR+Z smaller than ZIP EXR+Z on realistic depth gradient");
            check(sizes[2] < sizes[0], "PXR24 EXR+Z smaller than PIZ EXR+Z on realistic depth gradient");
        }
    }

    {
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::ExrHdr16;
        opts.exr_include_depth = true;
        opts.sdr_copy_format = SdrCopyFormat::Off;
        opts.output_path = tmp_dir / L"test_exr_no_depth.exr";

        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());
        check(!stats.wrote_depth_z, "EXR falls back to 3 channels cleanly when depth_z is empty");

        EXRVersion ver{};
        EXRHeader hdr{};
        InitEXRHeader(&hdr);
        const char *perr = nullptr;
        const std::string exr_u8 = path_to_utf8(opts.output_path);
        check(ParseEXRVersionFromFile(&ver, exr_u8.c_str()) == TINYEXR_SUCCESS &&
              ParseEXRHeaderFromFile(&hdr, &ver, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS &&
              hdr.num_channels == 3,
              "EXR fallback writes 3-channel file when depth buffer absent");
        FreeEXRHeader(&hdr);
    }

    {
        const uint32_t pw = 800u, ph = 400u;
        std::vector<uint8_t> rgb_be(static_cast<size_t>(pw) * ph * 6u);
        uint32_t rng = 0x13572468u;
        for (size_t i = 0; i < rgb_be.size(); i += 2) {
            rng = rng * 1664525u + 1013904223u;
            rgb_be[i + 0] = static_cast<uint8_t>((rng >> 24) & 0xFFu);
            rgb_be[i + 1] = static_cast<uint8_t>((rng >> 16) & 0xFFu);
        }
        const std::filesystem::path multi_png = tmp_dir / L"multi_idat_mdcv.png";
        check(encode_png_rgb(multi_png, pw, ph, 16, rgb_be.data(),
                             true, true, 1200.0f, 350.0f, 2000.0f, 0.05f, err),
              err.c_str());

        std::vector<PngChunk> chunks;
        check(parse_png(multi_png, chunks), "Multi-IDAT noisy PNG valid");
        check(find_chunk(chunks, "sRGB") == nullptr, "HDR direct PNG omits sRGB even if write_srgb_chunk=true");
        const PngChunk *mdcv = find_chunk(chunks, "mDCV");
        const PngChunk *clli = find_chunk(chunks, "cLLI");
        check(mdcv && mdcv->data.size() == 24 &&
              read_be32(mdcv->data.data() + 16) == 20000000u &&
              read_be32(mdcv->data.data() + 20) == 500u,
              "Direct encode_png_rgb writes custom mDCV peak (2000) and min (0.05 -> 500)");
        check(clli && clli->data.size() == 8 &&
              read_be32(clli->data.data() + 0) == 12000000u &&
              read_be32(clli->data.data() + 4) == 3500000u,
              "Direct encode_png_rgb writes cLLI MaxCLL/MaxFALL");

        std::vector<uint8_t> combined_idat;
        int idat_count = 0;
        for (const auto &c : chunks) {
            if (c.type == "IDAT") {
                ++idat_count;
                combined_idat.insert(combined_idat.end(), c.data.begin(), c.data.end());
            }
        }
        check(idat_count >= 2, "Large noisy 16-bit PNG splits IDAT into >= 2 chunks");
        const size_t expected_raw = (static_cast<size_t>(pw) * 6u + 1u) * ph;
        std::vector<uint8_t> out_raw(expected_raw);
        mz_ulong dst_len = static_cast<mz_ulong>(expected_raw);
        check(mz_uncompress(out_raw.data(), &dst_len, combined_idat.data(),
                            static_cast<mz_ulong>(combined_idat.size())) == MZ_OK &&
              dst_len == expected_raw,
              "Multi-IDAT stream concatenates and decompresses cleanly");
    }

    {
        CaptureEncodeOptions opts;
        opts.jxl_quality = JxlQuality::Lossless;
        opts.export_format = ExportFormat::JxlSdr8;
        opts.output_path = tmp_dir / L"test_sdr8.jxl";
        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());
        const auto bytes8 = read_file_bytes(opts.output_path);
        check(bytes8.size() > 16 && bytes8[0] == 0xFF && bytes8[1] == 0x0A, "JXL SDR8 valid codestream");
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(opts.output_path, info, ce, px), "JXL SDR8 decode");
            check(info.xsize == 512 && info.ysize == 64 && info.bits_per_sample == 8 && info.uses_original_profile == JXL_TRUE,
                  "JXL SDR8 lossless metadata");
            check(ce.primaries == JXL_PRIMARIES_SRGB && ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                  "JXL SDR8 sRGB color encoding");
        }

        opts.export_format = ExportFormat::JxlSdr12;
        opts.output_path = tmp_dir / L"test_sdr12.jxl";
        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());
        const auto bytes12 = read_file_bytes(opts.output_path);
        check(has_valid_jxl_signature(bytes12), "JXL SDR12 from HDR valid codestream");
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(opts.output_path, info, ce, px), "JXL SDR12 decode");
            check(info.xsize == 512 && info.ysize == 64 && info.bits_per_sample == 12 && info.uses_original_profile == JXL_TRUE,
                  "JXL SDR12 12-bit integer metadata");
            check(ce.color_space == JXL_COLOR_SPACE_RGB && ce.white_point == JXL_WHITE_POINT_D65 &&
                  ce.primaries == JXL_PRIMARIES_SRGB && ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                  "JXL SDR12 sRGB metadata");
        }

        opts.export_format = ExportFormat::JxlSdr16;
        opts.output_path = tmp_dir / L"test_sdr16.jxl";
        check(encode_and_write_capture(raw, opts, nullptr, stats, err), err.c_str());
        const auto bytes16 = read_file_bytes(opts.output_path);
        check(has_valid_jxl_signature(bytes16), "JXL SDR16 from HDR valid signature");
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(opts.output_path, info, ce, px), "JXL SDR16 decode");
            check(info.xsize == 512 && info.ysize == 64 && info.bits_per_sample == 12 && info.uses_original_profile == JXL_TRUE,
                  "JXL SDR16 normalizes to 12-bit lossless metadata");
        }
        check(bytes16 == bytes12, "JXL SDR16 matches JXL SDR12 encoding");

        const RawCaptureData raw_sdr10 = make_test_hdr10_image(512, 64, SourceColorKind::Srgb);
        opts.output_path = tmp_dir / L"test_sdr10.jxl";
        check(encode_and_write_capture(raw_sdr10, opts, nullptr, stats, err), err.c_str());
        const auto bytes10 = read_file_bytes(opts.output_path);
        check(bytes10.size() > 16 && bytes10[0] == 0xFF && bytes10[1] == 0x0A, "JXL SDR16 from Upgraded 10-bit valid codestream");
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(opts.output_path, info, ce, px), "JXL SDR10 decode");
            check(info.bits_per_sample == 10 && info.uses_original_profile == JXL_TRUE, "JXL SDR10 10-bit lossless metadata");
        }
    }

    {
        const RawCaptureData raw_pq10 = make_test_hdr10_image(512, 64, SourceColorKind::Hdr10Pq);

        CaptureEncodeOptions png_opts;
        png_opts.export_format = ExportFormat::PngHdr16;
        png_opts.sdr_copy_format = SdrCopyFormat::Off;
        png_opts.output_path = tmp_dir / L"ref_pq10_hdr.png";
        check(encode_and_write_capture(raw_pq10, png_opts, nullptr, stats, err), err.c_str());
        const uint64_t png_bytes = stats.primary_bytes;

        CaptureEncodeOptions jxl_opts;
        jxl_opts.export_format = ExportFormat::JxlHdr;
        jxl_opts.jxl_quality = JxlQuality::Lossless;
        jxl_opts.sdr_copy_format = SdrCopyFormat::Png;
        jxl_opts.sdr_copy_depth = SdrCopyDepth::Bits8;
        jxl_opts.output_path = tmp_dir / L"test_pq10_hdr.jxl";
        check(encode_and_write_capture(raw_pq10, jxl_opts, nullptr, stats, err), err.c_str());
        check(std::filesystem::exists(tmp_dir / L"test_pq10_sdr.png"), "JXL HDR companion _sdr.png created");
        check(stats.max_cll_nits >= 990.0f && stats.max_cll_nits <= 1010.0f, "JXL HDR10 MaxCLL ~1000 nits");
        check(stats.primary_bytes > 16 && stats.primary_bytes < png_bytes, "JXL HDR10 smaller than 16-bit HDR PNG");

        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(jxl_opts.output_path, info, ce, px), "JXL HDR10 lossless decode");
            check(info.xsize == 512 && info.ysize == 64 && info.bits_per_sample == 10 && info.uses_original_profile == JXL_TRUE,
                  "JXL HDR10 lossless basic info");
            check(info.intensity_target >= 9999.0f, "JXL HDR10 intensity_target == 10000 nits");
            check(ce.color_space == JXL_COLOR_SPACE_RGB && ce.white_point == JXL_WHITE_POINT_D65 &&
                  ce.primaries == JXL_PRIMARIES_2100 && ce.transfer_function == JXL_TRANSFER_FUNCTION_PQ,
                  "JXL HDR10 Rec.2100 PQ color encoding");
            const uint16_t exp_203 = static_cast<uint16_t>(std::lround(nits_to_pq(203.0f) * 1023.0f));
            const uint16_t exp_1000 = static_cast<uint16_t>(std::lround(nits_to_pq(1000.0f) * 1023.0f));
            check(px.size() >= 6 && px[0] == exp_203 && px[3] == exp_1000,
                  "JXL HDR10 lossless pixel (0,0)=203 nits and (1,0)=1000 nits exact");
        }

        const auto bytes_pq10 = read_file_bytes(jxl_opts.output_path);
        check(has_valid_jxl_signature(bytes_pq10), "JXL HDR10 codestream signature");

        {
            CaptureEncodeOptions comp_opts;
            comp_opts.export_format = ExportFormat::JxlHdr;
            comp_opts.sdr_copy_format = SdrCopyFormat::Png;
            comp_opts.sdr_copy_depth = SdrCopyDepth::Bits16;
            comp_opts.output_path = tmp_dir / L"comp_png16_hdr.jxl";
            check(encode_and_write_capture(raw_pq10, comp_opts, nullptr, stats, err), err.c_str());
            std::vector<PngChunk> chunks;
            check(parse_png(tmp_dir / L"comp_png16_sdr.png", chunks), "companion 16-bit SDR PNG valid");
            const PngChunk *ihdr = find_chunk(chunks, "IHDR");
            check(ihdr && ihdr->data[8] == 16 && ihdr->data[9] == 2, "companion 16-bit SDR PNG IHDR is 16-bit");
        }

        {
            CaptureEncodeOptions comp_opts;
            comp_opts.export_format = ExportFormat::JxlHdr;
            comp_opts.sdr_copy_format = SdrCopyFormat::Jxl;
            comp_opts.sdr_copy_depth = SdrCopyDepth::Bits8;
            comp_opts.output_path = tmp_dir / L"comp_jxl8_hdr.jxl";
            check(encode_and_write_capture(raw_pq10, comp_opts, nullptr, stats, err), err.c_str());
            const auto sb = read_file_bytes(tmp_dir / L"comp_jxl8_sdr.jxl");
            check(sb.size() > 16 && sb[0] == 0xFF && sb[1] == 0x0A, "companion 8-bit SDR JXL valid");
        }

        {
            CaptureEncodeOptions comp_opts;
            comp_opts.export_format = ExportFormat::JxlHdr;
            comp_opts.jxl_quality = JxlQuality::Lossless;
            comp_opts.sdr_copy_format = SdrCopyFormat::Jxl;
            comp_opts.sdr_copy_depth = SdrCopyDepth::Bits12;
            comp_opts.output_path = tmp_dir / L"comp_jxl12_hdr.jxl";
            check(encode_and_write_capture(raw_pq10, comp_opts, nullptr, stats, err), err.c_str());
            const auto sb12 = read_file_bytes(tmp_dir / L"comp_jxl12_sdr.jxl");
            check(has_valid_jxl_signature(sb12), "companion 12-bit SDR JXL valid");
            {
                JxlBasicInfo info{};
                JxlColorEncoding ce{};
                std::vector<uint16_t> px;
                check(decode_jxl_for_test(tmp_dir / L"comp_jxl12_sdr.jxl", info, ce, px), "companion JXL 12-bit decode");
                check(info.bits_per_sample == 12 && info.uses_original_profile == JXL_TRUE &&
                      ce.primaries == JXL_PRIMARIES_SRGB && ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                      "companion JXL 12-bit metadata header");
            }
            {
                RawCaptureData shadow_pq = make_test_hdr10_image(32, 16, SourceColorKind::Hdr10Pq);
                const uint32_t q_203pct = static_cast<uint32_t>(std::lround(nits_to_pq(2.03f) * 1023.0f));
                const uint32_t packed = (3u << 30) | (q_203pct << 20) | (q_203pct << 10) | q_203pct;
                for (size_t i = 0; i < 32u * 16u; ++i) {
                    std::memcpy(shadow_pq.pixels.data() + i * 4u, &packed, 4);
                }
                CaptureEncodeOptions sh_opts;
                sh_opts.export_format = ExportFormat::JxlHdr;
                sh_opts.jxl_quality = JxlQuality::Lossless;
                sh_opts.tone_curve = ToneCurve::Neutral;
                sh_opts.sdr_copy_format = SdrCopyFormat::Jxl;
                sh_opts.sdr_copy_depth = SdrCopyDepth::Bits12;
                sh_opts.output_path = tmp_dir / L"shadow_srgb_hdr.jxl";
                check(encode_and_write_capture(shadow_pq, sh_opts, nullptr, stats, err), err.c_str());

                JxlBasicInfo info{};
                JxlColorEncoding ce{};
                std::vector<uint16_t> px;
                check(decode_jxl_for_test(tmp_dir / L"shadow_srgb_sdr.jxl", info, ce, px),
                      "Shadow 12-bit SDR JXL decode");
                const int exp_srgb12 = static_cast<int>(std::lround(linear_to_srgb_scalar(0.01f) * 4095.0f));
                check(!px.empty() && std::abs(static_cast<int>(px[0]) - exp_srgb12) <= 6,
                      "2.03 nits shadow encodes to IEC 61966-2-1 sRGB code (~409), not gamma 2.2 (~505)");
            }

            comp_opts.sdr_copy_depth = SdrCopyDepth::Bits16;
            comp_opts.output_path = tmp_dir / L"comp_jxl16_hdr.jxl";
            check(encode_and_write_capture(raw_pq10, comp_opts, nullptr, stats, err), err.c_str());
            const auto sb16 = read_file_bytes(tmp_dir / L"comp_jxl16_sdr.jxl");
            check(has_valid_jxl_signature(sb16), "companion non-8-bit SDR JXL valid");
            {
                JxlBasicInfo info{};
                JxlColorEncoding ce{};
                std::vector<uint16_t> px;
                check(decode_jxl_for_test(tmp_dir / L"comp_jxl16_sdr.jxl", info, ce, px), "companion JXL normalized 12-bit decode");
                check(info.bits_per_sample == 12 && info.uses_original_profile == JXL_TRUE &&
                      ce.primaries == JXL_PRIMARIES_SRGB && ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                      "companion JXL Bits16 normalizes to 12-bit sRGB");
            }
            check(sb12.size() == sb16.size(), "companion JXL Bits16 matches 12-bit output size");
        }

        {
            const RawCaptureData tex_hdr = make_textured_hdr10_image(256, 256, SourceColorKind::Hdr10Pq);
            const JxlQuality presets[3] = {
                JxlQuality::Lossless, JxlQuality::Balanced, JxlQuality::Compact};
            const wchar_t *tags[3] = {L"lossless", L"balanced", L"compact"};
            uint64_t hdr_sizes[3] = {};
            uint64_t sdr12_sizes[3] = {};
            uint64_t sdr8_sizes[3] = {};

            for (int i = 0; i < 3; ++i) {
                CaptureEncodeOptions qopts;
                qopts.export_format = ExportFormat::JxlHdr;
                qopts.jxl_quality = presets[i];
                qopts.sdr_copy_format = SdrCopyFormat::Jxl;
                qopts.sdr_copy_depth = SdrCopyDepth::Bits12;
                qopts.output_path = tmp_dir / (std::wstring(L"q_") + tags[i] + L"_hdr.jxl");
                check(encode_and_write_capture(tex_hdr, qopts, nullptr, stats, err), err.c_str());
                hdr_sizes[i] = stats.primary_bytes;
                sdr12_sizes[i] = stats.sdr_copy_bytes;

                JxlBasicInfo h_info{}, s_info{};
                JxlColorEncoding h_ce{}, s_ce{};
                std::vector<uint16_t> h_px, s_px;
                check(decode_jxl_for_test(qopts.output_path, h_info, h_ce, h_px), "JxlQuality HDR decode");
                check(h_info.bits_per_sample == 10 && h_info.intensity_target >= 9999.0f &&
                      h_ce.primaries == JXL_PRIMARIES_2100 && h_ce.transfer_function == JXL_TRANSFER_FUNCTION_PQ,
                      "JxlQuality HDR profile Rec.2100 PQ preserved");

                const auto sdr12_path = tmp_dir / (std::wstring(L"q_") + tags[i] + L"_sdr.jxl");
                check(decode_jxl_for_test(sdr12_path, s_info, s_ce, s_px), "JxlQuality SDR12 decode");
                check(s_info.bits_per_sample == 12 &&
                      s_ce.primaries == JXL_PRIMARIES_SRGB && s_ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                      "JxlQuality SDR12 profile sRGB preserved");

                qopts.sdr_copy_depth = SdrCopyDepth::Bits8;
                qopts.output_path = tmp_dir / (std::wstring(L"q8_") + tags[i] + L"_hdr.jxl");
                check(encode_and_write_capture(tex_hdr, qopts, nullptr, stats, err), err.c_str());
                sdr8_sizes[i] = stats.sdr_copy_bytes;
                const auto sdr8_path = tmp_dir / (std::wstring(L"q8_") + tags[i] + L"_sdr.jxl");
                check(decode_jxl_for_test(sdr8_path, s_info, s_ce, s_px), "JxlQuality SDR8 decode");
                check(s_info.bits_per_sample == 8 && s_ce.primaries == JXL_PRIMARIES_SRGB,
                      "JxlQuality SDR8 profile sRGB preserved");
            }

            check(hdr_sizes[2] <= hdr_sizes[1] && hdr_sizes[1] < hdr_sizes[0],
                  "JXL HDR size ordering Compact <= Balanced < Lossless");
            check(sdr12_sizes[2] <= sdr12_sizes[1] && sdr12_sizes[1] < sdr12_sizes[0],
                  "JXL SDR12 size ordering Compact <= Balanced < Lossless");
            check(sdr8_sizes[2] <= sdr8_sizes[1] && sdr8_sizes[1] < sdr8_sizes[0],
                  "JXL SDR8 size ordering Compact <= Balanced < Lossless");
        }

        CaptureEncodeOptions scrgb_opts;
        scrgb_opts.export_format = ExportFormat::JxlHdr;
        scrgb_opts.sdr_copy_format = SdrCopyFormat::Off;
        scrgb_opts.output_path = tmp_dir / L"test_scrgb_hdr.jxl";
        check(encode_and_write_capture(raw, scrgb_opts, nullptr, stats, err), err.c_str());
        const auto bytes_scrgb = read_file_bytes(scrgb_opts.output_path);
        check(has_valid_jxl_signature(bytes_scrgb), "JXL scRGB->16bit PQ signature");
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(scrgb_opts.output_path, info, ce, px), "JXL scRGB->16bit PQ decode");
            check(info.bits_per_sample == 16 && info.intensity_target >= 9999.0f &&
                  ce.primaries == JXL_PRIMARIES_2100 && ce.transfer_function == JXL_TRANSFER_FUNCTION_PQ,
                  "JXL scRGB->16bit PQ profile preserved");
        }
    }

    std::filesystem::remove_all(tmp_dir, ec);
}

void test_adaptive_config_and_sdr_capture() {
    Settings def;
    check(def.export_format == ExportFormat::PngHdr16, "Default HDR export_format is PngHdr16");
    check(def.sdr_export_format == ExportFormat::PngSdr16, "Default SDR export_format is PngSdr16");
    check(def.jxl_quality == JxlQuality::Balanced, "Default jxl_quality is Balanced");
    check(def.exr_primaries == ExrPrimaries::Rec2020, "Default exr_primaries is Rec2020");
    check(def.tone_curve == ToneCurve::Neutral, "Default tone_curve is Neutral");
    check(def.sdr_copy_auto, "Default sdr_copy_auto is true");
    check(def.capture_vk == 0x2C && !def.capture_ctrl && !def.capture_shift &&
          def.capture_alt_mode == CaptureAltMode::Right,
          "Default shortcut is Right Alt + Print Screen");
    check(format_hotkey(def.capture_vk, def.capture_ctrl, def.capture_shift, def.capture_alt_mode) == "Right Alt + Print Screen",
          "format_hotkey formats Right Alt + Print Screen");
    check(format_hotkey('S', true, false, CaptureAltMode::Off) == "Ctrl + S",
          "format_hotkey formats layout-independent ASCII letter");
    check(format_hotkey('7', false, true, CaptureAltMode::Left) == "Shift + Left Alt + 7",
          "format_hotkey formats layout-independent ASCII digit and Left Alt");
    check(format_hotkey(0x78, true, true, CaptureAltMode::Any) == "Ctrl + Shift + Alt + F9",
          "format_hotkey formats Ctrl + Shift + Alt + F9");

    check(is_forbidden_capture_vk(0x10) && is_forbidden_capture_vk(0xA2) && is_forbidden_capture_vk(0xA5),
          "is_forbidden_capture_vk rejects modifier keys");
    check(is_forbidden_capture_vk(0x5B) && is_forbidden_capture_vk(0x5D) && is_forbidden_capture_vk(0x1B),
          "is_forbidden_capture_vk rejects Win, Apps and Escape");
    check(is_forbidden_capture_vk(0x00) && is_forbidden_capture_vk(0x01) && is_forbidden_capture_vk(0xFF),
          "is_forbidden_capture_vk rejects mouse and out-of-range virtual keys");
    check(!is_forbidden_capture_vk(0x2C) && !is_forbidden_capture_vk(0x24) &&
          !is_forbidden_capture_vk('S') && !is_forbidden_capture_vk(0x78),
          "is_forbidden_capture_vk accepts Print Screen, Home, S and F9");

    {
        const ModifierState altgr = normalize_modifier_state(
            true, false, false, false, false, true);
        check(!altgr.ctrl && !altgr.shift && altgr.r_alt && !altgr.l_alt && altgr.alt_any &&
              altgr.alt_mode == CaptureAltMode::Right,
              "AltGr strips synthesized VK_LCONTROL and reports Right Alt");
        check(modifiers_match_hotkey(altgr, false, false, CaptureAltMode::Right),
              "AltGr matches Right Alt without Ctrl");
        check(!modifiers_match_hotkey(altgr, true, false, CaptureAltMode::Right),
              "AltGr does not falsely match Ctrl + Right Alt");
        check(modifiers_match_hotkey(altgr, false, false, CaptureAltMode::Any),
              "AltGr matches Alt Any");
        check(!modifiers_match_hotkey(altgr, false, false, CaptureAltMode::Left),
              "AltGr does not match Left Alt");

        const ModifierState us_ralt = normalize_modifier_state(
            false, false, false, false, false, true);
        check(!us_ralt.ctrl && us_ralt.alt_mode == CaptureAltMode::Right,
              "US Right Alt reports Right Alt without Ctrl");
        check(modifiers_match_hotkey(us_ralt, false, false, CaptureAltMode::Right),
              "US Right Alt matches Right Alt");
        check(modifiers_match_hotkey(us_ralt, false, false, CaptureAltMode::Any),
              "US Right Alt matches Alt Any");

        const ModifierState rctrl_ralt = normalize_modifier_state(
            true, true, false, false, false, true);
        check(rctrl_ralt.ctrl && rctrl_ralt.alt_mode == CaptureAltMode::Right,
              "Real Right Ctrl + Right Alt preserves Ctrl");
        check(modifiers_match_hotkey(rctrl_ralt, true, false, CaptureAltMode::Right),
              "Real Right Ctrl + Right Alt matches Ctrl + Right Alt");

        const ModifierState ctrl_only = normalize_modifier_state(
            true, false, false, false, false, false);
        check(modifiers_match_hotkey(ctrl_only, true, false, CaptureAltMode::Off),
              "Ctrl-only matches Ctrl without Alt");
        check(!modifiers_match_hotkey(ctrl_only, false, false, CaptureAltMode::Off),
              "Ctrl-only rejected when Ctrl not wanted");

        const ModifierState shift_only = normalize_modifier_state(
            false, false, true, false, false, false);
        check(modifiers_match_hotkey(shift_only, false, true, CaptureAltMode::Off),
              "Shift-only matches Shift");
        check(!modifiers_match_hotkey(shift_only, false, false, CaptureAltMode::Off),
              "Shift-only rejected when Shift not wanted");

        const ModifierState fb_alt_shift = normalize_modifier_state(
            false, false, false, false, false, false, true, true);
        check(!fb_alt_shift.ctrl && fb_alt_shift.shift && fb_alt_shift.alt_any &&
              fb_alt_shift.alt_mode == CaptureAltMode::Any,
              "Runtime fallback Alt + Shift sets Any Alt without Ctrl");
        check(modifiers_match_hotkey(fb_alt_shift, false, true, CaptureAltMode::Any),
              "Runtime fallback Alt + Shift matches Shift + Alt Any");
        check(!modifiers_match_hotkey(fb_alt_shift, false, true, CaptureAltMode::Right),
              "Runtime fallback Alt Any does not match Right Alt");

        const ModifierState fb_ctrl_only = normalize_modifier_state(
            false, false, false, false, false, false, false, false, true);
        check(fb_ctrl_only.ctrl && !fb_ctrl_only.shift && !fb_ctrl_only.alt_any &&
              fb_ctrl_only.alt_mode == CaptureAltMode::Off,
              "Runtime fallback Ctrl sets ctrl when async l_ctrl/r_ctrl are zero");
        check(modifiers_match_hotkey(fb_ctrl_only, true, false, CaptureAltMode::Off),
              "Runtime fallback Ctrl matches Ctrl hotkey");
        check(!modifiers_match_hotkey(fb_ctrl_only, false, false, CaptureAltMode::Off),
              "Runtime fallback Ctrl rejected when Ctrl not wanted");

        const ModifierState altgr_fb_both = normalize_modifier_state(
            true, false, false, false, false, true, false, false, true);
        check(!altgr_fb_both.ctrl && altgr_fb_both.r_alt && !altgr_fb_both.l_alt &&
              altgr_fb_both.alt_mode == CaptureAltMode::Right,
              "AltGr suppresses both l_ctrl and fallback_ctrl when r_alt is held without r_ctrl");
        check(modifiers_match_hotkey(altgr_fb_both, false, false, CaptureAltMode::Right),
              "AltGr with fallback_ctrl matches Right Alt without Ctrl");
        check(!modifiers_match_hotkey(altgr_fb_both, true, false, CaptureAltMode::Right),
              "AltGr with fallback_ctrl does not falsely match Ctrl + Right Alt");

        const ModifierState altgr_fb_only = normalize_modifier_state(
            false, false, false, false, false, true, false, false, true);
        check(!altgr_fb_only.ctrl && altgr_fb_only.alt_mode == CaptureAltMode::Right,
              "AltGr suppresses fallback_ctrl alone when r_alt is held without r_ctrl");

        const ModifierState rctrl_ralt_fb = normalize_modifier_state(
            false, true, false, false, false, true, false, false, true);
        check(rctrl_ralt_fb.ctrl && rctrl_ralt_fb.alt_mode == CaptureAltMode::Right,
              "Real Right Ctrl + Right Alt with fallback_ctrl preserves Ctrl");

        const ModifierState win_ralt = normalize_modifier_state(
            false, false, false, false, false, true, false, false, false, true);
        check(win_ralt.win && !modifiers_match_hotkey(win_ralt, false, false, CaptureAltMode::Right),
              "Windows key prevents matching Right Alt hotkey");
        const ModifierState win_shift = normalize_modifier_state(
            false, false, true, false, false, false, false, false, false, true);
        check(!modifiers_match_hotkey(win_shift, false, true, CaptureAltMode::Off),
              "Win + Shift does not match Shift hotkey (Win+Shift+S guard)");

        const ModifierState both_alt_altgr = normalize_modifier_state(
            true, false, false, false, true, true, false, true, true);
        check(!both_alt_altgr.ctrl && both_alt_altgr.alt_mode == CaptureAltMode::Any,
              "Both Alts on AltGr layout strip synthetic LControl and report Any Alt");

        check(format_hotkey_modifiers(false, false, CaptureAltMode::Off).empty(),
              "format_hotkey_modifiers empty when no modifiers held");
        check(format_hotkey_modifiers(false, false, CaptureAltMode::Right) == "Right Alt + ",
              "format_hotkey_modifiers formats Right Alt prefix");
        check(format_hotkey_modifiers(true, true, CaptureAltMode::Left) == "Ctrl + Shift + Left Alt + ",
              "format_hotkey_modifiers formats Ctrl + Shift + Left Alt prefix");

        const int ascii_vks[] = {
            0x08, 0x09, 0x0D, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
            0x2C, 0x2D, 0x2E, 0x60, 0x69, 0x6A, 0x6B, 0x6D, 0x6E, 0x6F,
            0x70, 0x7B, 0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF, 0xC0, 0xDB, 0xDC, 0xDD, 0xDE
        };
        bool all_ascii_names = true;
        for (int vk : ascii_vks) {
            const std::string lbl = format_hotkey(vk, false, false, CaptureAltMode::Right);
            if (lbl.rfind("Right Alt + ", 0) != 0 || lbl.size() <= 12) {
                all_ascii_names = false;
                break;
            }
            for (unsigned char ch : lbl) {
                if (ch < 0x20 || ch > 0x7E) {
                    all_ascii_names = false;
                    break;
                }
            }
        }
        check(all_ascii_names, "format_hotkey produces layout-independent printable ASCII names");
        check(format_hotkey(0x24, false, false, CaptureAltMode::Right) == "Right Alt + Home",
              "format_hotkey formats Right Alt + Home");
        check(format_hotkey(0x65, false, false, CaptureAltMode::Right) == "Right Alt + Numpad 5",
              "format_hotkey formats Right Alt + Numpad 5");

        (void)raw_async_key_down(0xA5);

        const ReShadeKeyBinding rs_home{0x24u, false, false, false};
        Settings s_ralt_home = def;
        s_ralt_home.capture_vk = 0x24;
        s_ralt_home.capture_alt_mode = CaptureAltMode::Right;
        check(!hotkey_conflicts_with_reshade_overlay(def, rs_home, true) &&
              !hotkey_conflicts_with_reshade_overlay(def, rs_home, false),
              "Default Right Alt + Print Screen never conflicts with Home overlay key");
        check(!hotkey_conflicts_with_reshade_overlay(s_ralt_home, rs_home, true),
              "Right Alt + Home does not conflict with Home when ForceShortcutModifiers is on");
        check(hotkey_conflicts_with_reshade_overlay(s_ralt_home, rs_home, false),
              "Right Alt + Home conflicts with Home when ForceShortcutModifiers is off");
        Settings s_bare_home = def;
        s_bare_home.capture_vk = 0x24;
        s_bare_home.capture_alt_mode = CaptureAltMode::Off;
        check(hotkey_conflicts_with_reshade_overlay(s_bare_home, rs_home, true),
              "Bare Home conflicts with Home overlay key");
        check(!hotkey_conflicts_with_reshade_overlay(s_bare_home, ReShadeKeyBinding{}, false),
              "Unbound ReShade overlay key (0,0,0,0) never conflicts");

        reset_hotkey_suppression();
        check(!is_hotkey_capture_suppressed(), "Hotkey suppression initially off");
        set_hotkey_text_input_active(true, 10u);
        check(is_hotkey_capture_suppressed(), "Text input suppresses capture hotkeys");
        expire_hotkey_listening(13u);
        check(!is_hotkey_capture_suppressed(), "Text input suppression expires after >2 stale frames");
        set_hotkey_listening(true, 20u);
        check(is_hotkey_listening_active() && is_hotkey_capture_suppressed(),
              "Listening activates suppression");
        expire_hotkey_listening(23u);
        check(!is_hotkey_listening_active() && !is_hotkey_capture_suppressed(),
              "Listening expires after >2 stale frames");
        reset_hotkey_suppression();
    }
    check(normalize_output_dir_input("  \"G:\\Shots\\Out\"  ") == "G:\\Shots\\Out",
          "normalize_output_dir_input trims quotes and whitespace");
    check(normalize_output_dir_input("  C:\\  ") == "C:\\",
          "normalize_output_dir_input preserves drive root backslash");
    check(!resolve_output_dir(def).empty(), "resolve_output_dir yields default path");
    Settings rel_cfg = def;
    rel_cfg.output_dir_utf8 = "CustomOut";
    check(resolve_output_dir(rel_cfg).filename() == L"CustomOut", "resolve_output_dir keeps relative subdir");

    check(resolve_effective_export_format(def, false, reshade::api::format::r10g10b10a2_unorm) == ExportFormat::PngSdr16,
          "Default 10-bit upgraded SDR uses PngSdr16");
    check(resolve_effective_export_format(def, false, reshade::api::format::r16g16b16a16_float) == ExportFormat::PngSdr16,
          "Default FP16 upgraded SDR uses PngSdr16");
    check(resolve_effective_export_format(def, false, reshade::api::format::r8g8b8a8_unorm) == ExportFormat::PngSdr8,
          "Default 8-bit SDR steps down to PngSdr8");
    check(resolve_effective_export_format(def, true, reshade::api::format::r10g10b10a2_unorm) == ExportFormat::PngHdr16,
          "Default HDR uses PngHdr16");

    check(resolve_effective_sdr_copy_format(def, true, false) == SdrCopyFormat::Png,
          "Auto SDR copy is Png for HDR game on SDR monitor");
    check(resolve_effective_sdr_copy_format(def, true, true) == SdrCopyFormat::Off,
          "Auto SDR copy is Off for HDR game on Native HDR monitor");
    check(resolve_effective_sdr_copy_format(def, false, false) == SdrCopyFormat::Off,
          "Auto SDR copy is Off for SDR game");

    Settings manual = def;
    manual.sdr_copy_auto = false;
    manual.sdr_copy_format = SdrCopyFormat::Jxl;
    check(resolve_effective_sdr_copy_format(manual, true, true) == SdrCopyFormat::Jxl,
          "Manual SDR copy Jxl honored on Native HDR monitor");
    check(resolve_effective_sdr_copy_format(manual, false, false) == SdrCopyFormat::Off,
          "Manual SDR copy suppressed on SDR source");

    Settings s;
    s.export_format = ExportFormat::JxlHdr;
    s.sdr_export_format = ExportFormat::JxlSdr16;

    check(resolve_effective_export_format(s, true, reshade::api::format::r10g10b10a2_unorm) == ExportFormat::JxlHdr,
          "HDR source keeps JxlHdr");
    s.export_format = ExportFormat::JxlSdr16;
    check(resolve_effective_export_format(s, true, reshade::api::format::r10g10b10a2_unorm) == ExportFormat::JxlSdr12,
          "HDR source normalizes JxlSdr16 to JxlSdr12");
    s.export_format = ExportFormat::JxlHdr;

    check(resolve_effective_export_format(s, false, reshade::api::format::r10g10b10a2_unorm) == ExportFormat::JxlSdr12,
          "10-bit SDR normalizes JxlSdr16 to JxlSdr12");
    check(resolve_effective_export_format(s, false, reshade::api::format::r16g16b16a16_float) == ExportFormat::JxlSdr12,
          "FP16 SDR normalizes JxlSdr16 to JxlSdr12");

    check(resolve_effective_export_format(s, false, reshade::api::format::r8g8b8a8_unorm) == ExportFormat::JxlSdr8,
          "8-bit SDR steps JxlSdr16 down to JxlSdr8");
    s.sdr_export_format = ExportFormat::JxlSdr12;
    check(resolve_effective_export_format(s, false, reshade::api::format::r16g16b16a16_float) == ExportFormat::JxlSdr12,
          "FP16 SDR keeps JxlSdr12");
    check(resolve_effective_export_format(s, false, reshade::api::format::r8g8b8a8_unorm) == ExportFormat::JxlSdr8,
          "8-bit SDR steps JxlSdr12 down to JxlSdr8");
    s.sdr_export_format = ExportFormat::PngSdr16;
    check(resolve_effective_export_format(s, false, reshade::api::format::b8g8r8a8_unorm_srgb) == ExportFormat::PngSdr8,
          "8-bit SDR steps PngSdr16 down to PngSdr8");

    s.sdr_copy_depth = SdrCopyDepth::Bits12;
    check(resolve_effective_sdr_copy_depth(s, SdrCopyFormat::Jxl) == SdrCopyDepth::Bits12,
          "12-bit SDR copy depth kept for JXL");
    check(resolve_effective_sdr_copy_depth(s, SdrCopyFormat::Png) == SdrCopyDepth::Bits16,
          "12-bit SDR copy depth maps to 16-bit for PNG");
    s.sdr_copy_depth = SdrCopyDepth::Bits8;
    check(resolve_effective_sdr_copy_depth(s, SdrCopyFormat::Png) == SdrCopyDepth::Bits8,
          "8-bit SDR copy depth unchanged for PNG");
    check(resolve_effective_sdr_copy_depth(s, SdrCopyFormat::Jxl) == SdrCopyDepth::Bits8,
          "8-bit SDR copy depth unchanged for JXL");
    s.sdr_copy_depth = SdrCopyDepth::Bits16;
    check(resolve_effective_sdr_copy_depth(s, SdrCopyFormat::Jxl) == SdrCopyDepth::Bits12,
          "16-bit SDR copy depth resolves to 12-bit for JXL");
    check(resolve_effective_sdr_copy_depth(s, SdrCopyFormat::Png) == SdrCopyDepth::Bits16,
          "16-bit SDR copy depth kept for PNG");

    s.sdr_export_format = ExportFormat::ExrHdr16;
    check(resolve_effective_export_format(s, false, reshade::api::format::r10g10b10a2_unorm) == ExportFormat::PngSdr16,
          "HDR enum in sdr_export_format falls back to PngSdr16 on 10-bit");
    check(resolve_effective_export_format(s, false, reshade::api::format::r8g8b8a8_unorm) == ExportFormat::PngSdr8,
          "HDR enum in sdr_export_format falls back to PngSdr8 on 8-bit");

    s.reported_peak_nits = 900.0f;
    check(std::fabs(compute_effective_reported_peak_nits(s, true, 1200.0f) - 1200.0f) < 1e-4f,
          "Native HDR uses real reported peak");
    check(std::fabs(compute_effective_reported_peak_nits(s, false, 270.0f) - 900.0f) < 1e-4f,
          "Spoofed SDR keeps user reported_peak_nits");

    const std::filesystem::path tmp_dir = std::filesystem::temp_directory_path() / L"su_unit_tests_sdr";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    RawCaptureData raw8;
    raw8.width = 64;
    raw8.height = 16;
    raw8.dxgi_format = 28; // RGBA8
    raw8.color_kind = SourceColorKind::Srgb;
    raw8.pixel_stride = 4;
    raw8.row_stride = 64 * 4;
    raw8.pixels.resize(64u * 16u * 4u);
    for (uint32_t i = 0; i < 64u * 16u; ++i) {
        raw8.pixels[i * 4 + 0] = static_cast<uint8_t>((i * 7u) & 0xFFu);
        raw8.pixels[i * 4 + 1] = static_cast<uint8_t>((i * 13u) & 0xFFu);
        raw8.pixels[i * 4 + 2] = static_cast<uint8_t>((i * 29u) & 0xFFu);
        raw8.pixels[i * 4 + 3] = 255u;
    }

    CaptureEncodeOptions opts;
    opts.export_format = ExportFormat::PngSdr8;
    opts.sdr_copy_format = SdrCopyFormat::Png;
    opts.dithering = true;
    opts.output_path = tmp_dir / L"exact_sdr.png";
    EncodeStats stats{};
    std::string err;
    check(encode_and_write_capture(raw8, opts, nullptr, stats, err), err.c_str());
    check(stats.sdr_copy_bytes == 0, "SDR capture suppresses companion copy");
    check(!std::filesystem::exists(tmp_dir / L"exact_sdr_sdr.png"), "No companion _sdr file created for SDR source");

    std::vector<PngChunk> chunks;
    check(parse_png(opts.output_path, chunks), "8-bit SDR PNG valid");
    const PngChunk *idat = find_chunk(chunks, "IDAT");
    check(idat != nullptr, "8-bit SDR PNG has IDAT");
    if (idat) {
        const size_t row_bytes = raw8.width * 3u;
        const size_t raw_bytes = (row_bytes + 1u) * raw8.height;
        std::vector<uint8_t> inflated(raw_bytes);
        mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
        check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
              "8-bit SDR IDAT uncompress");
        check(inflated[1] == raw8.pixels[0] && inflated[2] == raw8.pixels[1] && inflated[3] == raw8.pixels[2],
              "8-bit SDR pixel 0 bit-exact despite dithering=true");
        const uint8_t ft = inflated[0];
        uint8_t prev_r = 0, prev_g = 0, prev_b = 0;
        bool all_exact = true;
        for (uint32_t x = 0; x < raw8.width; ++x) {
            uint8_t r = inflated[1 + x * 3 + 0];
            uint8_t g = inflated[1 + x * 3 + 1];
            uint8_t b = inflated[1 + x * 3 + 2];
            if (ft == 1 || ft == 4) {
                r = static_cast<uint8_t>(r + prev_r);
                g = static_cast<uint8_t>(g + prev_g);
                b = static_cast<uint8_t>(b + prev_b);
            }
            if (r != raw8.pixels[x * 4 + 0] || g != raw8.pixels[x * 4 + 1] || b != raw8.pixels[x * 4 + 2]) {
                all_exact = false;
                break;
            }
            prev_r = r;
            prev_g = g;
            prev_b = b;
        }
        check(all_exact, "8-bit SDR row 0 bit-exact without dither noise");
    }

    std::filesystem::remove_all(tmp_dir, ec);
}

void test_edge_cases_and_unicode() {
    const std::filesystem::path tmp_dir = std::filesystem::temp_directory_path() / L"su_unit_tests_edge";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    EncodeStats stats{};
    std::string err;

    {
        RawCaptureData raw10_lin;
        raw10_lin.width = 64;
        raw10_lin.height = 16;
        raw10_lin.dxgi_format = 24;
        raw10_lin.color_kind = SourceColorKind::Srgb;
        raw10_lin.sdr_is_linear = true;
        raw10_lin.pixel_stride = 4;
        raw10_lin.row_stride = 64 * 4;
        raw10_lin.pixels.resize(64u * 16u * 4u);
        const uint32_t q18 = static_cast<uint32_t>(std::lround(0.18f * 1023.0f));
        const uint32_t packed = (3u << 30) | (q18 << 20) | (q18 << 10) | q18;
        for (uint32_t i = 0; i < 64u * 16u; ++i) {
            std::memcpy(raw10_lin.pixels.data() + i * 4u, &packed, 4);
        }

        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngSdr8;
        opts.dithering = false;
        opts.output_path = tmp_dir / L"upg_10bit_lin.png";
        check(encode_and_write_capture(raw10_lin, opts, nullptr, stats, err), err.c_str());

        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "Upgraded 10-bit linear PNG valid");
        const PngChunk *idat = find_chunk(chunks, "IDAT");
        check(idat != nullptr, "Upgraded 10-bit linear PNG IDAT");
        if (idat) {
            const size_t raw_bytes = (64u * 3u + 1u) * 16u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "Upgraded 10-bit linear IDAT uncompress");
            const uint8_t r0 = inflated[1];
            check(r0 >= 114 && r0 <= 122, "Upgraded 10-bit linear 0.18 encodes to sRGB ~118 (not 46)");
        }

        opts.export_format = ExportFormat::PngSdr16;
        opts.output_path = tmp_dir / L"upg_10bit_lin16.png";
        check(encode_and_write_capture(raw10_lin, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "Upgraded 10-bit linear PNG16 valid");
        idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (64u * 6u + 1u) * 16u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "Upgraded 10-bit linear PNG16 IDAT uncompress");
            const uint16_t r16 = read_be16(&inflated[1]);
            check(r16 >= 29500 && r16 <= 31000, "Upgraded 10-bit linear 0.18 encodes to 16-bit sRGB ~30270");
        }

        opts.export_format = ExportFormat::JxlSdr12;
        opts.output_path = tmp_dir / L"upg_10bit_lin.jxl";
        check(encode_and_write_capture(raw10_lin, opts, nullptr, stats, err), err.c_str());
        const auto jb = read_file_bytes(opts.output_path);
        check(jb.size() > 16 && jb[0] == 0xFF && jb[1] == 0x0A, "Upgraded 10-bit linear JXL codestream valid");

        RawCaptureData raw_fp16_lin;
        raw_fp16_lin.width = 64;
        raw_fp16_lin.height = 16;
        raw_fp16_lin.dxgi_format = 10;
        raw_fp16_lin.color_kind = SourceColorKind::Srgb;
        raw_fp16_lin.sdr_is_linear = true;
        raw_fp16_lin.pixel_stride = 8;
        raw_fp16_lin.row_stride = 64 * 8;
        raw_fp16_lin.pixels.resize(64u * 16u * 8u);
        const uint16_t h18 = float_to_half(0.18f);
        const uint16_t h1 = float_to_half(1.0f);
        const uint16_t px_fp16[4] = {h18, h18, h18, h1};
        for (uint32_t i = 0; i < 64u * 16u; ++i) {
            std::memcpy(raw_fp16_lin.pixels.data() + i * 8u, px_fp16, 8);
        }
        opts.export_format = ExportFormat::PngSdr8;
        opts.output_path = tmp_dir / L"native_fp16_lin.png";
        check(encode_and_write_capture(raw_fp16_lin, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "Native FP16 linear PNG valid");
        idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (64u * 3u + 1u) * 16u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "Native FP16 linear IDAT uncompress");
            check(inflated[1] >= 114 && inflated[1] <= 122, "Native FP16 linear 0.18 encodes to sRGB ~118");
        }

        RawCaptureData raw10_nonlin = raw10_lin;
        raw10_nonlin.sdr_is_linear = false;
        opts.export_format = ExportFormat::PngSdr8;
        opts.output_path = tmp_dir / L"nonlin_10bit.png";
        check(encode_and_write_capture(raw10_nonlin, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "10-bit non-linear PNG valid");
        idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (64u * 3u + 1u) * 16u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "10-bit non-linear IDAT uncompress");
            check(inflated[1] >= 42 && inflated[1] <= 50, "10-bit sdr_is_linear=false preserves 0.18 (~46)");
        }

        RawCaptureData raw_fp16_nonlin = raw_fp16_lin;
        raw_fp16_nonlin.sdr_is_linear = false;
        opts.output_path = tmp_dir / L"nonlin_fp16.png";
        check(encode_and_write_capture(raw_fp16_nonlin, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "FP16 non-linear PNG valid");
        idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (64u * 3u + 1u) * 16u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "FP16 non-linear IDAT uncompress");
            check(inflated[1] >= 42 && inflated[1] <= 50, "FP16 sdr_is_linear=false preserves 0.18 (~46)");
        }

        opts.export_format = ExportFormat::JxlSdr12;
        opts.output_path = tmp_dir / L"native_fp16_lin.jxl";
        check(encode_and_write_capture(raw_fp16_lin, opts, nullptr, stats, err), err.c_str());
        {
            JxlBasicInfo fp16_info{};
            JxlColorEncoding fp16_ce{};
            std::vector<uint16_t> fp16_px;
            check(decode_jxl_for_test(opts.output_path, fp16_info, fp16_ce, fp16_px), "FP16 linear JXL12 decode");
            check(fp16_info.bits_per_sample == 12 && fp16_ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                  "FP16 sdr_is_linear=true encodes 12-bit sRGB JXL");
        }

        const uint32_t q_srgb = static_cast<uint32_t>(
            std::lround(linear_to_srgb_scalar(static_cast<float>(q18) / 1023.0f) * 1023.0f));
        const uint32_t packed_srgb = (3u << 30) | (q_srgb << 20) | (q_srgb << 10) | q_srgb;
        RawCaptureData raw10_srgb = raw10_nonlin;
        for (uint32_t i = 0; i < 64u * 16u; ++i) {
            std::memcpy(raw10_srgb.pixels.data() + i * 4u, &packed_srgb, 4);
        }
        opts.export_format = ExportFormat::JxlSdr12;
        opts.output_path = tmp_dir / L"upg_10bit_srgb_ref.jxl";
        check(encode_and_write_capture(raw10_srgb, opts, nullptr, stats, err), err.c_str());
        const auto jxl_srgb_ref = read_file_bytes(opts.output_path);
        opts.output_path = tmp_dir / L"upg_10bit_nonlin_018.jxl";
        check(encode_and_write_capture(raw10_nonlin, opts, nullptr, stats, err), err.c_str());
        const auto jxl_nonlin = read_file_bytes(opts.output_path);
        {
            JxlBasicInfo lin_info{}, srgb_info{};
            JxlColorEncoding lin_ce{}, srgb_ce{};
            std::vector<uint16_t> lin_px, srgb_px;
            check(decode_jxl_for_test(tmp_dir / L"upg_10bit_lin.jxl", lin_info, lin_ce, lin_px),
                  "Upgraded 10-bit linear JXL decode");
            check(lin_info.bits_per_sample == 12 && lin_ce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                  "Upgraded 10-bit linear JXL upgrades to 12-bit sRGB for shadow precision");
            const int exp12 = static_cast<int>(std::lround(
                linear_to_srgb_scalar(static_cast<float>(q18) / 1023.0f) * 4095.0f));
            check(!lin_px.empty() && std::abs(static_cast<int>(lin_px[0]) - exp12) <= 6,
                  "Upgraded 10-bit linear JXL pixel value matches sRGB(0.18) at 12-bit");
            check(decode_jxl_for_test(tmp_dir / L"upg_10bit_srgb_ref.jxl", srgb_info, srgb_ce, srgb_px),
                  "10-bit non-linear sRGB JXL decode");
            check(srgb_info.bits_per_sample == 10, "Non-linear 10-bit sRGB JXL stays 10-bit");
        }
        check(jxl_srgb_ref != jxl_nonlin, "Non-linear 10-bit JXL differentiates sRGB vs linear values");

        const RawCaptureData raw_mt = make_test_hdr_image(32, 160);
        opts.export_format = ExportFormat::PngHdr16;
        opts.sdr_copy_format = SdrCopyFormat::Png;
        opts.sdr_copy_depth = SdrCopyDepth::Bits8;
        opts.output_path = tmp_dir / L"mt_160_png.png";
        check(encode_and_write_capture(raw_mt, opts, nullptr, stats, err), err.c_str());
        check(stats.primary_bytes > 0 && stats.sdr_copy_bytes > 0 && stats.sdr_copy_error.empty(),
              "Multithreaded height >= 128 PNG+PNG companion succeeds");

        opts.sdr_copy_format = SdrCopyFormat::Jxl;
        opts.sdr_copy_depth = SdrCopyDepth::Bits12;
        opts.output_path = tmp_dir / L"mt_160_jxl.png";
        check(encode_and_write_capture(raw_mt, opts, nullptr, stats, err), err.c_str());
        check(stats.primary_bytes > 0 && stats.sdr_copy_bytes > 0 && stats.sdr_copy_error.empty(),
              "Multithreaded height >= 128 PNG+JXL companion succeeds");
    }

    {
        RawCaptureData raw_pq_col = make_test_hdr10_image(64, 16, SourceColorKind::Hdr10Pq);
        const uint32_t qr = static_cast<uint32_t>(std::lround(nits_to_pq(203.0f) * 1023.0f));
        const uint32_t qg = static_cast<uint32_t>(std::lround(nits_to_pq(18.0f) * 1023.0f));
        const uint32_t qb = static_cast<uint32_t>(std::lround(nits_to_pq(406.0f) * 1023.0f));
        const uint32_t packed = (3u << 30) | (qb << 20) | (qg << 10) | qr;
        std::memcpy(raw_pq_col.pixels.data(), &packed, 4);

        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::ExrHdr16;
        opts.exr_primaries = ExrPrimaries::Rec2020;
        opts.sdr_copy_format = SdrCopyFormat::Off;
        opts.output_path = tmp_dir / L"direct_rec2020.exr";
        check(encode_and_write_capture(raw_pq_col, opts, nullptr, stats, err), err.c_str());

        const std::string exr_u8 = path_to_utf8(opts.output_path);
        EXRVersion ver{};
        EXRHeader hdr{};
        InitEXRHeader(&hdr);
        const char *perr = nullptr;
        check(ParseEXRVersionFromFile(&ver, exr_u8.c_str()) == TINYEXR_SUCCESS, "Rec.2020 EXR version");
        check(ParseEXRHeaderFromFile(&hdr, &ver, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS, "Rec.2020 EXR header");
        EXRImage img{};
        InitEXRImage(&img);
        check(LoadEXRImageFromFile(&img, &hdr, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS, "Rec.2020 EXR reload");
        const float r0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[2])[0]);
        const float b0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[0])[0]);
        check(std::fabs(r0 - 1.0f) < 1e-2f, "Direct HDR10->EXR Rec.2020 R == 1.0");
        check(std::fabs(b0 - 2.0f) < 2e-2f, "Direct HDR10->EXR Rec.2020 B == 2.0");
        FreeEXRImage(&img);
        FreeEXRHeader(&hdr);
    }

    {
        const RawCaptureData raw_hdr = make_test_hdr_image(64, 16);
        const std::filesystem::path uni_dir = tmp_dir / L"\u0421\u043a\u0440\u0456\u043d\u0448\u043e\u0442\u0438";
        CaptureEncodeOptions opts;
        opts.sdr_copy_format = SdrCopyFormat::Off;

        opts.export_format = ExportFormat::PngHdr16;
        opts.output_path = uni_dir / L"\u0442\u0435\u0441\u0442.png";
        check(encode_and_write_capture(raw_hdr, opts, nullptr, stats, err), err.c_str());
        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "Unicode Cyrillic path PNG valid");

        opts.export_format = ExportFormat::JxlHdr;
        opts.output_path = uni_dir / L"\u0442\u0435\u0441\u0442.jxl";
        check(encode_and_write_capture(raw_hdr, opts, nullptr, stats, err), err.c_str());
        const auto jb = read_file_bytes(opts.output_path);
        check(jb.size() > 16 && jb[0] == 0xFF && jb[1] == 0x0A, "Unicode Cyrillic path JXL valid");

        opts.export_format = ExportFormat::ExrHdr16;
        opts.output_path = uni_dir / L"\u0442\u0435\u0441\u0442.exr";
        check(encode_and_write_capture(raw_hdr, opts, nullptr, stats, err), err.c_str());
        const std::string exr_u8 = path_to_utf8(opts.output_path);
        EXRVersion ver{};
        check(ParseEXRVersionFromFile(&ver, exr_u8.c_str()) == TINYEXR_SUCCESS, "Unicode Cyrillic path EXR valid");
    }

    {
        RawCaptureData raw_bright = make_test_hdr_image(64, 16);
        const uint16_t h_max = float_to_half(500000.0f / kScRgbUnitNits);
        const uint16_t h_one = float_to_half(1.0f);
        const uint16_t bright_px[4] = {h_max, h_max, h_max, h_one};
        std::memcpy(raw_bright.pixels.data(), bright_px, 8);

        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngHdr16;
        opts.sdr_copy_format = SdrCopyFormat::Off;
        opts.reported_peak_nits = 4000.0f;
        opts.output_path = tmp_dir / L"mdcv_clamp.png";
        check(encode_and_write_capture(raw_bright, opts, nullptr, stats, err), err.c_str());

        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "mDCV clamp PNG valid");
        const PngChunk *mdcv = find_chunk(chunks, "mDCV");
        const PngChunk *clli = find_chunk(chunks, "cLLI");
        check(mdcv && read_be32(mdcv->data.data() + 16) == 100000000u, "mDCV max clamped at 10000 nits without overflow");
        check(clli && read_be32(clli->data.data()) == 100000000u, "cLLI max clamped at 10000 nits");

        const RawCaptureData raw_1000 = make_test_hdr_image(64, 16);
        opts.output_path = tmp_dir / L"mdcv_4000.png";
        check(encode_and_write_capture(raw_1000, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "mDCV 4000 nits PNG valid");
        mdcv = find_chunk(chunks, "mDCV");
        check(mdcv && read_be32(mdcv->data.data() + 16) == 40000000u, "mDCV reflects reported_peak_nits = 4000");
    }

    {
        const RawCaptureData raw_hdr = make_test_hdr_image(64, 16);
        std::filesystem::create_directories(tmp_dir / L"fail_comp_sdr.png", ec);
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngHdr16;
        opts.sdr_copy_format = SdrCopyFormat::Png;
        opts.sdr_copy_depth = SdrCopyDepth::Bits8;
        opts.output_path = tmp_dir / L"fail_comp_hdr.png";
        check(encode_and_write_capture(raw_hdr, opts, nullptr, stats, err), "Primary PNG still succeeds on companion error");
        check(stats.sdr_copy_bytes == 0 && !stats.sdr_copy_error.empty(), "Companion SDR write error surfaced in EncodeStats");
    }

    {
        std::vector<uint8_t> synth_bn(512u * 256u * 4u);
        uint32_t rng = 0xCAFEBABEu;
        for (size_t i = 0; i < synth_bn.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            synth_bn[i] = static_cast<uint8_t>((rng >> 24) & 0xFFu);
        }
        RawCaptureData raw_blk = make_test_hdr10_image(32, 16, SourceColorKind::Srgb);
        std::memset(raw_blk.pixels.data(), 0, 4);
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngSdr8;
        opts.dithering = true;
        opts.output_path = tmp_dir / L"dither_black_keep.png";
        check(encode_and_write_capture(raw_blk, opts, synth_bn.data(), stats, err), err.c_str());
        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "Blue-noise dithered PNG valid");
        const PngChunk *idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (32u * 3u + 1u) * 16u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "Blue-noise dithered IDAT uncompress");
            check(inflated[1] == 0 && inflated[2] == 0 && inflated[3] == 0,
                  "CPU TPDF blue-noise dither preserves exact (0,0,0) pure black");
        }

        RawCaptureData raw_bgra;
        raw_bgra.width = 16;
        raw_bgra.height = 8;
        raw_bgra.dxgi_format = 87;
        raw_bgra.color_kind = SourceColorKind::Srgb;
        raw_bgra.pixel_stride = 4;
        raw_bgra.row_stride = 16 * 4;
        raw_bgra.pixels.resize(16u * 8u * 4u);
        for (size_t i = 0; i < 16u * 8u; ++i) {
            raw_bgra.pixels[i * 4 + 0] = 0u;
            raw_bgra.pixels[i * 4 + 1] = 0u;
            raw_bgra.pixels[i * 4 + 2] = 255u;
            raw_bgra.pixels[i * 4 + 3] = 255u;
        }
        opts.output_path = tmp_dir / L"bgra8_red.png";
        check(encode_and_write_capture(raw_bgra, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "BGRA8 PNG valid");
        idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (16u * 3u + 1u) * 8u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "BGRA8 IDAT uncompress");
            check(inflated[1] == 255 && inflated[2] == 0 && inflated[3] == 0, "BGRA8 preserves Red channel order");
        }

        RawCaptureData raw_bgr10;
        raw_bgr10.width = 16;
        raw_bgr10.height = 8;
        raw_bgr10.dxgi_format = 240;
        raw_bgr10.color_kind = SourceColorKind::Srgb;
        raw_bgr10.pixel_stride = 4;
        raw_bgr10.row_stride = 16 * 4;
        raw_bgr10.pixels.resize(16u * 8u * 4u);
        const uint32_t packed_blue = (3u << 30) | 1023u;
        for (size_t i = 0; i < 16u * 8u; ++i) {
            std::memcpy(raw_bgr10.pixels.data() + i * 4u, &packed_blue, 4);
        }
        opts.output_path = tmp_dir / L"bgr10_blue.png";
        check(encode_and_write_capture(raw_bgr10, opts, nullptr, stats, err), err.c_str());
        chunks.clear();
        check(parse_png(opts.output_path, chunks), "B10G10R10A2 PNG valid");
        idat = find_chunk(chunks, "IDAT");
        if (idat) {
            const size_t raw_bytes = (16u * 3u + 1u) * 8u;
            std::vector<uint8_t> inflated(raw_bytes);
            mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
            check(mz_uncompress(inflated.data(), &dst_len, idat->data.data(), static_cast<mz_ulong>(idat->data.size())) == MZ_OK,
                  "B10G10R10A2 IDAT uncompress");
            check(inflated[1] == 0 && inflated[2] == 0 && inflated[3] == 255, "B10G10R10A2 preserves Blue channel order");
        }
    }

    {
        const RawCaptureData raw_odd = make_test_hdr_image(64, 33);
        CaptureEncodeOptions opts;
        opts.sdr_copy_format = SdrCopyFormat::Off;

        opts.export_format = ExportFormat::PngHdr16;
        opts.output_path = tmp_dir / L"odd_33.png";
        check(encode_and_write_capture(raw_odd, opts, nullptr, stats, err), "Odd height PNG succeeds");

        opts.export_format = ExportFormat::JxlHdr;
        opts.output_path = tmp_dir / L"odd_33.jxl";
        check(encode_and_write_capture(raw_odd, opts, nullptr, stats, err), "Odd height JXL succeeds");

        opts.export_format = ExportFormat::ExrHdr16;
        opts.output_path = tmp_dir / L"odd_33.exr";
        check(encode_and_write_capture(raw_odd, opts, nullptr, stats, err), "Odd height EXR succeeds");

        RawCaptureData bad_raw = raw_odd;
        bad_raw.pixels.resize(16u);
        std::string bad_err;
        opts.export_format = ExportFormat::PngHdr16;
        opts.output_path = tmp_dir / L"truncated_should_fail.png";
        check(!encode_and_write_capture(bad_raw, opts, nullptr, stats, bad_err) && !bad_err.empty(),
              "Truncated pixels buffer cleanly rejected with error");
    }

    std::filesystem::remove_all(tmp_dir, ec);
}

bool decode_png_rgb_for_test(
    const std::filesystem::path &path,
    uint32_t &out_w,
    uint32_t &out_h,
    uint8_t &out_bd,
    std::vector<uint8_t> &out_pixels) {
    std::vector<PngChunk> chunks;
    if (!parse_png(path, chunks)) {
        return false;
    }
    const PngChunk *ihdr = find_chunk(chunks, "IHDR");
    if (ihdr == nullptr || ihdr->data.size() < 13 || ihdr->data[9] != 2) {
        return false;
    }
    out_w = read_be32(ihdr->data.data());
    out_h = read_be32(ihdr->data.data() + 4);
    out_bd = ihdr->data[8];
    if (out_w == 0 || out_h == 0 || (out_bd != 8 && out_bd != 16)) {
        return false;
    }
    std::vector<uint8_t> zlib_stream;
    for (const auto &c : chunks) {
        if (c.type == "IDAT") {
            zlib_stream.insert(zlib_stream.end(), c.data.begin(), c.data.end());
        }
    }
    const uint32_t bpp = (out_bd == 16) ? 6u : 3u;
    const size_t row_bytes = static_cast<size_t>(out_w) * bpp;
    const size_t raw_bytes = (row_bytes + 1u) * out_h;
    std::vector<uint8_t> inflated(raw_bytes);
    mz_ulong dst_len = static_cast<mz_ulong>(raw_bytes);
    if (mz_uncompress(inflated.data(), &dst_len, zlib_stream.data(), static_cast<mz_ulong>(zlib_stream.size())) != MZ_OK ||
        dst_len != raw_bytes) {
        return false;
    }

    auto paeth_pred = [](uint8_t a, uint8_t b, uint8_t c) -> uint8_t {
        const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
        const int pa = std::abs(p - static_cast<int>(a));
        const int pb = std::abs(p - static_cast<int>(b));
        const int pc = std::abs(p - static_cast<int>(c));
        if (pa <= pb && pa <= pc) return a;
        if (pb <= pc) return b;
        return c;
    };

    out_pixels.assign(row_bytes * out_h, 0);
    for (uint32_t y = 0; y < out_h; ++y) {
        const uint8_t *src = inflated.data() + static_cast<size_t>(y) * (row_bytes + 1u);
        const uint8_t ft = src[0];
        const uint8_t *filt = src + 1;
        uint8_t *dst = out_pixels.data() + static_cast<size_t>(y) * row_bytes;
        const uint8_t *prev = (y > 0) ? (dst - row_bytes) : nullptr;
        for (size_t i = 0; i < row_bytes; ++i) {
            const uint8_t a = (i >= bpp) ? dst[i - bpp] : 0;
            const uint8_t b = prev ? prev[i] : 0;
            const uint8_t c = (prev && i >= bpp) ? prev[i - bpp] : 0;
            uint8_t pred = 0;
            switch (ft) {
            case 0: pred = 0; break;
            case 1: pred = a; break;
            case 2: pred = b; break;
            case 3: pred = static_cast<uint8_t>((static_cast<unsigned>(a) + static_cast<unsigned>(b)) >> 1); break;
            case 4: pred = paeth_pred(a, b, c); break;
            default: return false;
            }
            dst[i] = static_cast<uint8_t>(filt[i] + pred);
        }
    }
    return true;
}

void test_extended_coverage_and_io() {
    const std::filesystem::path tmp_dir = std::filesystem::temp_directory_path() / L"su_unit_tests_ext";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    {
        check(is_reshade_alive(), "log alive flag starts true");
        set_reshade_alive(false);
        check(!is_reshade_alive(), "set_reshade_alive(false) clears alive flag");
        SU_LOG("suppressed log test %d", 1);
        SU_WARN("suppressed warn test");
        check(!exchange_reshade_alive(true), "exchange_reshade_alive returns prior false");
        check(is_reshade_alive(), "exchange_reshade_alive sets true");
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

        const float3 b25_p1 = tonemap_bt2390({25.0f, 25.0f, 25.0f}, 203.0f, 1000.0f, +1.0f);
        const float3 b50_0 = tonemap_bt2390({50.0f, 50.0f, 50.0f}, 203.0f, 1000.0f, 0.0f);
        check(std::fabs(b25_p1.x - b50_0.x) < 1e-5f, "BT.2390 +1 EV doubles linear exposure");

        const float3 a50_p1 = tonemap_agx({50.0f, 30.0f, 15.0f}, 203.0f, +1.0f);
        const float3 a100_0 = tonemap_agx({100.0f, 60.0f, 30.0f}, 203.0f, 0.0f);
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
        check(is_high_bit_depth_format(reshade::api::format::b10g10r10a2_unorm),
              "is_high_bit_depth_format recognizes b10g10r10a2_unorm");
        Settings s_bgr = default_settings();
        check(resolve_effective_export_format(s_bgr, false, reshade::api::format::b10g10r10a2_unorm) == ExportFormat::PngSdr16,
              "b10g10r10a2_unorm SDR keeps PngSdr16");
        s_bgr.sdr_export_format = ExportFormat::JxlSdr12;
        check(resolve_effective_export_format(s_bgr, false, reshade::api::format::b10g10r10a2_unorm) == ExportFormat::JxlSdr12,
              "b10g10r10a2_unorm SDR keeps JxlSdr12");

        const uint32_t qr = static_cast<uint32_t>(std::lround(nits_to_pq(203.0f) * 1023.0f));
        const uint32_t qg = static_cast<uint32_t>(std::lround(nits_to_pq(18.0f) * 1023.0f));
        const uint32_t qb = static_cast<uint32_t>(std::lround(nits_to_pq(406.0f) * 1023.0f));
        const uint32_t packed_bgr10 = (3u << 30) | (qr << 20) | (qg << 10) | qb;

        RawCaptureData bgr_hdr;
        bgr_hdr.width = 32;
        bgr_hdr.height = 16;
        bgr_hdr.dxgi_format = 240;
        bgr_hdr.color_kind = SourceColorKind::Hdr10Pq;
        bgr_hdr.pixel_stride = 4;
        bgr_hdr.row_stride = 32 * 4;
        bgr_hdr.pixels.resize(32u * 16u * 4u);
        for (size_t i = 0; i < 32u * 16u; ++i) {
            std::memcpy(bgr_hdr.pixels.data() + i * 4u, &packed_bgr10, 4);
        }

        EncodeStats stats{};
        std::string err;
        CaptureEncodeOptions opts;
        opts.sdr_copy_format = SdrCopyFormat::Off;

        opts.export_format = ExportFormat::PngHdr16;
        opts.output_path = tmp_dir / L"bgr10_hdr16.png";
        check(encode_and_write_capture(bgr_hdr, opts, nullptr, stats, err), err.c_str());
        {
            uint32_t pw = 0, ph = 0;
            uint8_t pbd = 0;
            std::vector<uint8_t> px;
            check(decode_png_rgb_for_test(opts.output_path, pw, ph, pbd, px) && pbd == 16,
                  "B10G10R10A2 HDR16 PNG decodes");
            const uint16_t r16 = read_be16(&px[0]);
            const uint16_t g16 = read_be16(&px[2]);
            const uint16_t b16 = read_be16(&px[4]);
            const uint16_t exp_r = static_cast<uint16_t>((qr * 65535u + 511u) / 1023u);
            const uint16_t exp_g = static_cast<uint16_t>((qg * 65535u + 511u) / 1023u);
            const uint16_t exp_b = static_cast<uint16_t>((qb * 65535u + 511u) / 1023u);
            check(r16 == exp_r && g16 == exp_g && b16 == exp_b,
                  "B10G10R10A2 HDR16 PNG preserves exact R/G/B PQ channel order");
        }

        opts.export_format = ExportFormat::JxlHdr;
        opts.jxl_quality = JxlQuality::Lossless;
        opts.output_path = tmp_dir / L"bgr10_hdr10.jxl";
        check(encode_and_write_capture(bgr_hdr, opts, nullptr, stats, err), err.c_str());
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(opts.output_path, info, ce, px), "B10G10R10A2 HDR10 JXL decode");
            check(info.bits_per_sample == 10 && ce.primaries == JXL_PRIMARIES_2100 &&
                  ce.transfer_function == JXL_TRANSFER_FUNCTION_PQ &&
                  px.size() >= 3 && px[0] == qr && px[1] == qg && px[2] == qb,
                  "B10G10R10A2 HDR10 JXL preserves 10-bit Rec.2100 PQ exact R/G/B");
        }

        opts.export_format = ExportFormat::ExrHdr16;
        opts.exr_primaries = ExrPrimaries::Rec2020;
        opts.output_path = tmp_dir / L"bgr10_direct_rec2020.exr";
        check(encode_and_write_capture(bgr_hdr, opts, nullptr, stats, err), err.c_str());
        {
            const std::string exr_u8 = path_to_utf8(opts.output_path);
            EXRVersion ver{};
            EXRHeader hdr{};
            InitEXRHeader(&hdr);
            const char *perr = nullptr;
            check(ParseEXRVersionFromFile(&ver, exr_u8.c_str()) == TINYEXR_SUCCESS &&
                  ParseEXRHeaderFromFile(&hdr, &ver, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS,
                  "B10G10R10A2 EXR header parse");
            EXRImage img{};
            InitEXRImage(&img);
            check(LoadEXRImageFromFile(&img, &hdr, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS,
                  "B10G10R10A2 EXR image load");
            const float b0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[0])[0]);
            const float g0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[1])[0]);
            const float r0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[2])[0]);
            check(std::fabs(r0 - 1.0f) < 1e-2f &&
                  std::fabs(g0 - (18.0f / 203.0f)) < 5e-3f &&
                  std::fabs(b0 - 2.0f) < 2e-2f,
                  "B10G10R10A2 direct PQ->EXR Rec.2020 preserves exact R/G/B values");
            FreeEXRImage(&img);
            FreeEXRHeader(&hdr);
        }

        RawCaptureData bgr_sdr = bgr_hdr;
        bgr_sdr.color_kind = SourceColorKind::Srgb;
        bgr_sdr.sdr_is_linear = false;
        const uint32_t packed_mid = (3u << 30) | (511u << 20) | (255u << 10) | 767u;
        for (size_t i = 0; i < 32u * 16u; ++i) {
            std::memcpy(bgr_sdr.pixels.data() + i * 4u, &packed_mid, 4);
        }
        opts.export_format = ExportFormat::JxlSdr12;
        opts.jxl_quality = JxlQuality::Lossless;
        opts.output_path = tmp_dir / L"bgr10_sdr10.jxl";
        check(encode_and_write_capture(bgr_sdr, opts, nullptr, stats, err), err.c_str());
        {
            JxlBasicInfo info{};
            JxlColorEncoding ce{};
            std::vector<uint16_t> px;
            check(decode_jxl_for_test(opts.output_path, info, ce, px), "B10G10R10A2 SDR10 JXL decode");
            check(info.bits_per_sample == 10 && px.size() >= 3 &&
                  px[0] == 511u && px[1] == 255u && px[2] == 767u,
                  "B10G10R10A2 SDR JXL stays 10-bit with exact R/G/B");
        }
        opts.export_format = ExportFormat::PngSdr8;
        opts.dithering = true;
        opts.output_path = tmp_dir / L"bgr10_sdr8_dither.png";
        check(encode_and_write_capture(bgr_sdr, opts, nullptr, stats, err), err.c_str());
        {
            uint32_t pw = 0, ph = 0;
            uint8_t pbd = 0;
            std::vector<uint8_t> px;
            check(decode_png_rgb_for_test(opts.output_path, pw, ph, pbd, px) && pbd == 8,
                  "B10G10R10A2 dithered PNG8 decode");
            std::set<uint8_t> red_vals;
            for (size_t i = 0; i < static_cast<size_t>(pw) * ph; ++i) {
                red_vals.insert(px[i * 3u]);
            }
            check(red_vals.size() >= 2u, "B10G10R10A2 8-bit SDR export applies TPDF dithering");
        }
    }

    {
        RawCaptureData scene;
        scene.width = 128;
        scene.height = 128;
        scene.dxgi_format = 24;
        scene.color_kind = SourceColorKind::Hdr10Pq;
        scene.pixel_stride = 4;
        scene.row_stride = 128 * 4;
        scene.pixels.resize(128u * 128u * 4u);
        for (uint32_t y = 0; y < 128; ++y) {
            for (uint32_t x = 0; x < 128; ++x) {
                const float u = static_cast<float>(x) / 127.0f;
                const float v = static_cast<float>(y) / 127.0f;
                const float wave = 0.08f * std::sin(u * 18.0f) * std::cos(v * 14.0f);
                const float base_nits = 5.0f + 220.0f * u + 400.0f * (v * v);
                const int dx = static_cast<int>(x) - 96;
                const int dy = static_cast<int>(y) - 32;
                const float spec = (dx * dx + dy * dy < 196) ? 600.0f : 0.0f;
                const float3 nits709 = {
                    std::max(1.0f, base_nits * (0.95f + 0.25f * u + wave) + spec),
                    std::max(1.0f, base_nits * (0.85f + 0.15f * v - wave) + spec * 0.9f),
                    std::max(1.0f, base_nits * (0.75f + 0.30f * (1.0f - u) + wave * 0.5f) + spec * 0.8f)};
                const float3 pq = nits_to_pq3(max3(bt709_to_bt2020(nits709), 0.0f));
                const uint32_t rq = static_cast<uint32_t>(std::clamp(std::lround(pq.x * 1023.0f), 0L, 1023L));
                const uint32_t gq = static_cast<uint32_t>(std::clamp(std::lround(pq.y * 1023.0f), 0L, 1023L));
                const uint32_t bq = static_cast<uint32_t>(std::clamp(std::lround(pq.z * 1023.0f), 0L, 1023L));
                const uint32_t packed = (3u << 30) | (bq << 20) | (gq << 10) | rq;
                std::memcpy(scene.pixels.data() + (static_cast<size_t>(y) * 128u + x) * 4u, &packed, 4);
            }
        }

        EncodeStats stats{};
        std::string err;
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::JxlHdr;
        opts.sdr_copy_format = SdrCopyFormat::Jxl;
        opts.sdr_copy_depth = SdrCopyDepth::Bits12;

        std::vector<uint16_t> hdr_px[3];
        std::vector<uint16_t> sdr_px[3];
        const JxlQuality qs[3] = {JxlQuality::Lossless, JxlQuality::Balanced, JxlQuality::Compact};
        const wchar_t *names[3] = {L"fid_ll_hdr.jxl", L"fid_bal_hdr.jxl", L"fid_cmp_hdr.jxl"};
        const wchar_t *snames[3] = {L"fid_ll_sdr.jxl", L"fid_bal_sdr.jxl", L"fid_cmp_sdr.jxl"};

        for (int i = 0; i < 3; ++i) {
            opts.jxl_quality = qs[i];
            opts.output_path = tmp_dir / names[i];
            check(encode_and_write_capture(scene, opts, nullptr, stats, err), err.c_str());
            JxlBasicInfo hi{}, si{};
            JxlColorEncoding hce{}, sce{};
            check(decode_jxl_for_test(opts.output_path, hi, hce, hdr_px[i]), "Lossy fidelity HDR decode");
            check(decode_jxl_for_test(tmp_dir / snames[i], si, sce, sdr_px[i]), "Lossy fidelity SDR12 decode");
        }

        auto compute_rmse = [](const std::vector<uint16_t> &a, const std::vector<uint16_t> &b) -> double {
            if (a.size() != b.size() || a.empty()) return 1e9;
            double sum_sq = 0.0;
            for (size_t i = 0; i < a.size(); ++i) {
                const double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
                sum_sq += d * d;
            }
            return std::sqrt(sum_sq / static_cast<double>(a.size()));
        };

        const double hdr_rmse_bal = compute_rmse(hdr_px[0], hdr_px[1]);
        const double hdr_rmse_cmp = compute_rmse(hdr_px[0], hdr_px[2]);
        const double sdr_rmse_bal = compute_rmse(sdr_px[0], sdr_px[1]);
        const double sdr_rmse_cmp = compute_rmse(sdr_px[0], sdr_px[2]);
        check(hdr_rmse_bal < 6.0, "Balanced HDR10 JXL decoded RMSE < 6 codes (out of 1023)");
        check(hdr_rmse_cmp < 12.0, "Compact HDR10 JXL decoded RMSE < 12 codes (out of 1023)");
        check(hdr_rmse_bal <= hdr_rmse_cmp + 0.5, "Balanced HDR10 JXL fidelity >= Compact");
        check(sdr_rmse_bal < 20.0, "Balanced SDR12 JXL decoded RMSE < 20 codes (out of 4095)");
        check(sdr_rmse_cmp < 40.0, "Compact SDR12 JXL decoded RMSE < 40 codes (out of 4095)");
        check(sdr_rmse_bal <= sdr_rmse_cmp + 1.0, "Balanced SDR12 JXL fidelity >= Compact");
    }

    {
        RawCaptureData hdr_const;
        hdr_const.width = 32;
        hdr_const.height = 16;
        hdr_const.dxgi_format = 10;
        hdr_const.color_kind = SourceColorKind::ScRgb;
        hdr_const.pixel_stride = 8;
        hdr_const.row_stride = 32 * 8;
        hdr_const.pixels.resize(32u * 16u * 8u);
        const float3 scene_nits = {420.0f, 180.0f, 95.0f};
        const uint16_t px_fp16[4] = {
            float_to_half(scene_nits.x / kScRgbUnitNits),
            float_to_half(scene_nits.y / kScRgbUnitNits),
            float_to_half(scene_nits.z / kScRgbUnitNits),
            float_to_half(1.0f)};
        for (size_t i = 0; i < 32u * 16u; ++i) {
            std::memcpy(hdr_const.pixels.data() + i * 8u, px_fp16, 8);
        }
        const float3 decoded_nits = {
            half_to_float(px_fp16[0]) * kScRgbUnitNits,
            half_to_float(px_fp16[1]) * kScRgbUnitNits,
            half_to_float(px_fp16[2]) * kScRgbUnitNits};

        EncodeStats stats{};
        std::string err;
        for (ToneCurve curve : {ToneCurve::Bt2390, ToneCurve::AgX}) {
            const float3 ref_srgb = linear_to_srgb(
                tonemap_linear_sdr(decoded_nits, static_cast<int>(curve), 0.25f, 203.0f, 1000.0f));
            CaptureEncodeOptions opts;
            opts.tone_curve = curve;
            opts.exposure_ev = 0.25f;
            opts.paper_white_nits = 203.0f;
            opts.reported_peak_nits = 1000.0f;
            opts.sdr_copy_format = SdrCopyFormat::Off;
            opts.jxl_quality = JxlQuality::Lossless;

            opts.export_format = ExportFormat::PngSdr16;
            opts.output_path = tmp_dir / (curve == ToneCurve::AgX ? L"curve_agx.png" : L"curve_bt2390.png");
            check(encode_and_write_capture(hdr_const, opts, nullptr, stats, err), err.c_str());
            {
                uint32_t pw = 0, ph = 0;
                uint8_t pbd = 0;
                std::vector<uint8_t> px;
                check(decode_png_rgb_for_test(opts.output_path, pw, ph, pbd, px) && pbd == 16,
                      "Curve PngSdr16 decode");
                const int er = static_cast<int>(std::lround(ref_srgb.x * 65535.0f));
                const int eg = static_cast<int>(std::lround(ref_srgb.y * 65535.0f));
                const int eb = static_cast<int>(std::lround(ref_srgb.z * 65535.0f));
                check(std::abs(static_cast<int>(read_be16(&px[0])) - er) <= 2 &&
                      std::abs(static_cast<int>(read_be16(&px[2])) - eg) <= 2 &&
                      std::abs(static_cast<int>(read_be16(&px[4])) - eb) <= 2,
                      "AgX/BT.2390 PngSdr16 output matches reference color math");
            }

            opts.export_format = ExportFormat::JxlSdr12;
            opts.output_path = tmp_dir / (curve == ToneCurve::AgX ? L"curve_agx.jxl" : L"curve_bt2390.jxl");
            check(encode_and_write_capture(hdr_const, opts, nullptr, stats, err), err.c_str());
            {
                JxlBasicInfo info{};
                JxlColorEncoding ce{};
                std::vector<uint16_t> px;
                check(decode_jxl_for_test(opts.output_path, info, ce, px) && info.bits_per_sample == 12,
                      "Curve JxlSdr12 decode");
                const int er = static_cast<int>(std::lround(ref_srgb.x * 4095.0f));
                const int eg = static_cast<int>(std::lround(ref_srgb.y * 4095.0f));
                const int eb = static_cast<int>(std::lround(ref_srgb.z * 4095.0f));
                check(std::abs(static_cast<int>(px[0]) - er) <= 2 &&
                      std::abs(static_cast<int>(px[1]) - eg) <= 2 &&
                      std::abs(static_cast<int>(px[2]) - eb) <= 2,
                      "AgX/BT.2390 JxlSdr12 output matches reference color math");
            }
        }
    }

    {
        RawCaptureData sat_red;
        sat_red.width = 32;
        sat_red.height = 16;
        sat_red.dxgi_format = 24;
        sat_red.color_kind = SourceColorKind::Hdr10Pq;
        sat_red.pixel_stride = 4;
        sat_red.row_stride = 32 * 4;
        sat_red.pixels.resize(32u * 16u * 4u);
        const uint32_t qr = static_cast<uint32_t>(std::lround(nits_to_pq(203.0f) * 1023.0f));
        const uint32_t packed = (3u << 30) | qr;
        for (size_t i = 0; i < 32u * 16u; ++i) {
            std::memcpy(sat_red.pixels.data() + i * 4u, &packed, 4);
        }

        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngHdr16;
        opts.sdr_copy_format = SdrCopyFormat::Off;
        opts.output_path = tmp_dir / L"cta861_maxfall_red.png";
        EncodeStats stats{};
        std::string err;
        check(encode_and_write_capture(sat_red, opts, nullptr, stats, err), err.c_str());
        check(std::fabs(stats.max_cll_nits - 203.0f) < 3.0f, "CTA-861.3 MaxCLL ~203 nits on pure red");
        check(std::fabs(stats.max_fall_nits - 203.0f) < 3.0f,
              "CTA-861.3 MaxFALL ~203 nits (maxRGB), not BT.2020 luma (~53 nits)");
        std::vector<PngChunk> chunks;
        check(parse_png(opts.output_path, chunks), "CTA-861.3 PNG valid");
        const PngChunk *clli = find_chunk(chunks, "cLLI");
        check(clli != nullptr && clli->data.size() == 8, "CTA-861.3 cLLI chunk present");
        if (clli && clli->data.size() == 8) {
            const float fall_chunk = static_cast<float>(read_be32(clli->data.data() + 4)) / 10000.0f;
            check(std::fabs(fall_chunk - 203.0f) < 3.0f, "cLLI MaxFALL matches CTA-861.3 maxRGB (~203 nits)");
        }
    }

    {
        auto expect_invalid_stride = [&](uint32_t fmt, uint32_t stride, const char *label) {
            RawCaptureData bad;
            bad.width = 16;
            bad.height = 8;
            bad.dxgi_format = fmt;
            bad.color_kind = (fmt == 10) ? SourceColorKind::ScRgb : SourceColorKind::Hdr10Pq;
            bad.pixel_stride = stride;
            bad.row_stride = bad.width * stride;
            bad.pixels.assign(static_cast<size_t>(bad.row_stride) * bad.height, 0);
            CaptureEncodeOptions opts;
            opts.export_format = ExportFormat::PngHdr16;
            opts.sdr_copy_format = SdrCopyFormat::Off;
            opts.output_path = tmp_dir / L"bad_stride.png";
            EncodeStats stats{};
            std::string err;
            const bool ok = encode_and_write_capture(bad, opts, nullptr, stats, err);
            check(!ok && stats.error_stage == EncodeErrorStage::InvalidInput && !err.empty(), label);
        };
        expect_invalid_stride(10u, 4u, "Reject RGBA16F (10) with pixel_stride=4");
        expect_invalid_stride(24u, 2u, "Reject RGB10A2 (24) with pixel_stride=2");
        expect_invalid_stride(24u, 8u, "Reject RGB10A2 (24) with pixel_stride=8");
        expect_invalid_stride(240u, 2u, "Reject BGR10A2 (240) with pixel_stride=2");
        expect_invalid_stride(240u, 8u, "Reject BGR10A2 (240) with pixel_stride=8");
        expect_invalid_stride(28u, 2u, "Reject RGBA8 (28) with pixel_stride=2");
    }

    {
        std::vector<uint8_t> synth_bn(512u * 256u * 4u);
        uint32_t rng = 0xDEADBEEFu;
        for (size_t i = 0; i < synth_bn.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            synth_bn[i] = static_cast<uint8_t>((rng >> 24) & 0xFFu);
        }
        RawCaptureData white10;
        white10.width = 64;
        white10.height = 32;
        white10.dxgi_format = 24;
        white10.color_kind = SourceColorKind::Srgb;
        white10.pixel_stride = 4;
        white10.row_stride = 64 * 4;
        white10.pixels.resize(64u * 32u * 4u);
        const uint32_t packed_white = 0xFFFFFFFFu;
        for (size_t i = 0; i < 64u * 32u; ++i) {
            std::memcpy(white10.pixels.data() + i * 4u, &packed_white, 4);
        }

        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngSdr8;
        opts.dithering = true;
        opts.sdr_copy_format = SdrCopyFormat::Off;
        opts.output_path = tmp_dir / L"dither_white_keep.png";
        EncodeStats stats{};
        std::string err;
        check(encode_and_write_capture(white10, opts, synth_bn.data(), stats, err), err.c_str());

        uint32_t pw = 0, ph = 0;
        uint8_t pbd = 0;
        std::vector<uint8_t> px;
        check(decode_png_rgb_for_test(opts.output_path, pw, ph, pbd, px) && pbd == 8,
              "Pure-white dithered PNG8 decode");
        bool all_255 = !px.empty();
        for (uint8_t v : px) {
            if (v != 255u) {
                all_255 = false;
                break;
            }
        }
        check(all_255, "Pure-white 1.0 preserved as exact (255,255,255) under TPDF blue-noise dithering");
    }

    {
        const std::vector<uint8_t> rgb16(16u * 8u * 6u, 0);
        std::string err;
        const auto nan_path = tmp_dir / L"nan_meta_hdr.png";
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float inf = std::numeric_limits<float>::infinity();
        check(encode_png_rgb(nan_path, 16, 8, 16, rgb16.data(), false, true, inf, qnan, qnan, qnan, err),
              "encode_png_rgb sanitizes NaN/Inf HDR metadata");
        std::vector<PngChunk> chunks;
        check(parse_png(nan_path, chunks), "NaN-sanitized HDR PNG valid");
        const PngChunk *mdcv = find_chunk(chunks, "mDCV");
        const PngChunk *clli = find_chunk(chunks, "cLLI");
        check(mdcv && read_be32(mdcv->data.data() + 16) == 10000u && read_be32(mdcv->data.data() + 20) == 1u,
              "NaN mDCV peak/min safely clamped to finite lower bounds");
        check(clli && read_be32(clli->data.data()) == 0u && read_be32(clli->data.data() + 4) == 0u,
              "Inf/NaN cLLI sanitized to 0");

        const RawCaptureData raw_a = make_test_hdr_image(16, 8);
        CaptureEncodeOptions opts;
        opts.export_format = ExportFormat::PngSdr8;
        opts.sdr_copy_format = SdrCopyFormat::Off;
        opts.output_path = tmp_dir / L"no_clobber.png";
        EncodeStats st1{}, st2{};
        check(encode_and_write_capture(raw_a, opts, nullptr, st1, err), err.c_str());
        const auto orig_bytes = read_file_bytes(opts.output_path);
        check(st1.written_primary_path == opts.output_path && st1.error_stage == EncodeErrorStage::None,
              "First capture writes directly to requested output_path");

        check(encode_and_write_capture(raw_a, opts, nullptr, st2, err), err.c_str());
        check(st2.written_primary_path == (tmp_dir / L"no_clobber_1.png") && st2.primary_bytes > 0,
              "Second capture to existing target retries unique _1 suffix without clobbering");
        check(read_file_bytes(opts.output_path) == orig_bytes, "Original file remains untouched");

        const auto dir_collision = tmp_dir / L"dir_target.png";
        std::filesystem::create_directories(dir_collision, ec);
        opts.output_path = dir_collision;
        EncodeStats st_fail{};
        std::string fail_err;
        check(!encode_and_write_capture(raw_a, opts, nullptr, st_fail, fail_err),
              "Directory target collision rejected");
        check(st_fail.error_stage == EncodeErrorStage::AtomicRename && st_fail.last_os_error != 0 &&
              fail_err.find("could not finalize output file") != std::string::npos,
              "Directory target collision reports AtomicRename stage and OS error");
    }

    {
        constexpr char kCaseWs[] = " OTHER.ADDON64 \0 SCREENSHOTS_UNCHAINED.ADDON64 \0 foo.addon";
        constexpr char kStem[] = "alpha.addon64\0screenshots_unchained\0beta.addon64";
        constexpr char kRenamed[] = "foo.addon64\0 CUSTOM_ADDON ";
        constexpr char kSubstr[] = "screenshots_unchained_v2.addon64\0my_screenshots_unchained.addon64";
        check(is_addon_listed_in_early_load_array(kCaseWs, sizeof(kCaseWs), "screenshots_unchained.addon64"),
              "Early-load array case-insensitive and whitespace-trimmed token match");
        check(is_addon_listed_in_early_load_array(kStem, sizeof(kStem), "screenshots_unchained.addon64"),
              "Early-load array stem token match");
        check(is_addon_listed_in_early_load_array(kRenamed, sizeof(kRenamed), "custom_addon.addon64"),
              "Early-load array matches renamed addon stem");
        check(!is_addon_listed_in_early_load_array(kSubstr, sizeof(kSubstr), "screenshots_unchained.addon64"),
              "Early-load array rejects substring non-matches");
        check(!is_addon_listed_in_early_load_array("", 0, "screenshots_unchained.addon64") &&
              !is_addon_listed_in_early_load_array("screenshots_unchained.addon64", 29, ""),
              "Early-load array rejects empty buffer or empty filename");
        check(!is_addon_listed_in_early_load_ini("screenshots_unchained.addon64"),
              "is_addon_listed_in_early_load_ini safely returns false without ReShade host");
        check(!get_self_addon_filename().empty(), "get_self_addon_filename returns non-empty module filename");

        {
            constexpr char kNullSingle[] = "screenshots_unchained.addon64";
            constexpr char kNullMulti[] = "other.addon64\0" "screenshots_unchained.addon64\0" "third.addon64";
            constexpr char kNullMissing[] = "other.addon64\0" "my_screenshots_unchained.addon64";
            constexpr char kEmbeddedComma[] = "other.addon64,screenshots_unchained.addon64";
            check(is_addon_listed_in_early_load_array(kNullSingle, sizeof(kNullSingle), "screenshots_unchained.addon64"),
                  "Early-load null array matches single element with trailing NUL");
            check(is_addon_listed_in_early_load_array(kNullMulti, sizeof(kNullMulti) - 1, "screenshots_unchained.addon64"),
                  "Early-load null array matches multi-element buffer");
            check(!is_addon_listed_in_early_load_array(kNullMissing, sizeof(kNullMissing), "screenshots_unchained.addon64"),
                  "Early-load null array rejects missing item");
            check(!is_addon_listed_in_early_load_array(kEmbeddedComma, sizeof(kEmbeddedComma), "screenshots_unchained.addon64"),
                  "Early-load null array rejects comma-joined single element");

            const std::string p0 = pack_reshade_config_array({});
            const std::string p1 = pack_reshade_config_array({"a.addon64"});
            const std::string p2 = pack_reshade_config_array({"a.addon64", "b.addon64"});
            const std::string p3 = pack_reshade_config_array({"a.addon64", "b.addon64", "c.addon64"});
            const std::string expected_p2 = std::string("a.addon64") + '\0' + "b.addon64";
            const std::string expected_p3 = expected_p2 + '\0' + "c.addon64";
            check(p0.empty() && p1 == "a.addon64" && p2 == expected_p2 && p3 == expected_p3 &&
                  p3.find(',') == std::string::npos,
                  "pack_reshade_config_array joins items with NUL delimiters and no commas");

            ReShadeKeyBinding kb{};
            constexpr char kPrtScAlt[] = "44\0" "0\0" "0\0" "1";
            constexpr char kHomeCtrlShift[] = "36\0" "1\0" "1\0" "0";
            constexpr char kHomeOnly[] = "36";
            constexpr char kCsv[] = "44,0,1,0";
            constexpr char kCsvEmptyMid[] = "36,,1,0";
            constexpr char kBadZero[] = "0\0" "0\0" "0\0" "0";
            constexpr char kBadAlpha[] = "abc";
            check(parse_reshade_key_binding(kPrtScAlt, sizeof(kPrtScAlt), kb) &&
                  kb.vk == 44u && !kb.ctrl && !kb.shift && kb.alt,
                  "parse_reshade_key_binding handles ReShade NUL-delimited Print Screen + Alt");
            check(parse_reshade_key_binding(kHomeCtrlShift, sizeof(kHomeCtrlShift) - 1, kb) &&
                  kb.vk == 36u && kb.ctrl && kb.shift && !kb.alt,
                  "parse_reshade_key_binding handles ReShade NUL-delimited Ctrl+Shift+Home");
            check(parse_reshade_key_binding(kHomeOnly, sizeof(kHomeOnly), kb) &&
                  kb.vk == 36u && !kb.ctrl && !kb.shift && !kb.alt,
                  "parse_reshade_key_binding handles single-element key");
            check(parse_reshade_key_binding(kCsv, sizeof(kCsv) - 1, kb) &&
                  kb.vk == 44u && !kb.ctrl && kb.shift && !kb.alt,
                  "parse_reshade_key_binding handles CSV key binding");
            check(parse_reshade_key_binding(kCsvEmptyMid, sizeof(kCsvEmptyMid) - 1, kb) &&
                  kb.vk == 36u && !kb.ctrl && kb.shift && !kb.alt,
                  "parse_reshade_key_binding treats omitted middle slot as 0");
            check(!parse_reshade_key_binding("", 0, kb) &&
                  !parse_reshade_key_binding(kBadZero, sizeof(kBadZero), kb) &&
                  !parse_reshade_key_binding(kBadAlpha, sizeof(kBadAlpha) - 1, kb),
                  "parse_reshade_key_binding rejects empty, zero and non-numeric inputs");
            check(!default_settings().separate_window, "SeparateWindow defaults to false");
        }

        ReShadeKeyBinding rs_key{99u, true, true, true};
        check(!read_reshade_screenshot_key(nullptr, rs_key) && rs_key.vk == 0u && !rs_key.ctrl,
              "read_reshade_screenshot_key resets output and returns false without ReShade host");

        Settings dir_s = default_settings();
        check(classify_output_dir_mode(dir_s) == OutputDirMode::Default, "Empty output dir -> Default");
        dir_s.output_dir_utf8 = "   \"\"  ";
        check(classify_output_dir_mode(dir_s) == OutputDirMode::Default, "Quoted empty output dir -> Default");
        dir_s.output_dir_utf8 = "  \"SubFolder\\Shots\"  ";
        check(classify_output_dir_mode(dir_s) == OutputDirMode::CustomRelative, "Relative path -> CustomRelative");
        dir_s.output_dir_utf8 = "G:\\Captures\\HDR";
        check(classify_output_dir_mode(dir_s) == OutputDirMode::CustomAbsolute, "Drive path -> CustomAbsolute");
        dir_s.output_dir_utf8 = "\\\\server\\share\\shots";
        check(classify_output_dir_mode(dir_s) == OutputDirMode::CustomAbsolute, "UNC path -> CustomAbsolute");
    }

    {
        Settings dirty = default_settings();
        dirty.export_format = static_cast<ExportFormat>(99);
        dirty.sdr_export_format = ExportFormat::ExrHdr16;
        dirty.jxl_quality = static_cast<JxlQuality>(-5);
        dirty.capture_vk = 0x1B; // VK_ESCAPE
        dirty.exposure_ev = std::numeric_limits<float>::quiet_NaN();
        dirty.paper_white_nits = 900.0f;
        dirty.reported_peak_nits = 20000.0f;
        dirty.reported_min_nits = -1.0f;
        dirty.reported_max_fall = 50000.0f;
        dirty.output_dir_utf8 = "  \"MyShots\"  ";

        update_live_settings(dirty);
        const Settings live = get_settings_snapshot();
        check(live.export_format == ExportFormat::JxlSdr12 &&
              live.sdr_export_format == ExportFormat::PngSdr16 &&
              live.jxl_quality == JxlQuality::Lossless &&
              live.capture_vk == 0x2C &&
              std::isfinite(live.exposure_ev) && live.exposure_ev == 0.0f &&
              live.paper_white_nits == 400.0f &&
              live.reported_peak_nits == 10000.0f &&
              std::fabs(live.reported_min_nits - 0.0001f) < 1e-6f &&
              live.reported_max_fall == 10000.0f &&
              live.output_dir_utf8 == "MyShots",
              "update_live_settings sanitizes and clamps all fields");

        dirty.reported_peak_nits = 500.0f;
        dirty.reported_max_fall = 900.0f;
        apply_settings(dirty, nullptr);
        const Settings applied = get_settings_snapshot();
        check(applied.reported_peak_nits == 500.0f && applied.reported_max_fall == 500.0f,
              "apply_settings clamps reported_max_fall to reported_peak_nits");

        for (int bad_vk : {0x15, 0x1B, 0x5D, 0x5F, 0xE5, 0xE7, 0xF6, 0xFE}) {
            Settings bad = default_settings();
            bad.capture_vk = bad_vk;
            update_live_settings(bad);
            check(get_settings_snapshot().capture_vk == 0x2C,
                  "Forbidden special/IME capture_vk resets to VK_SNAPSHOT");
        }
        reset_settings(nullptr);
    }

    std::filesystem::remove_all(tmp_dir, ec);
}

} // namespace

int main() {
    test_color_math();
    test_encoders();
    test_adaptive_config_and_sdr_capture();
    test_edge_cases_and_unicode();
    test_extended_coverage_and_io();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d test(s) failed\n", g_failures);
        return 1;
    }
    std::printf("All Screenshots Unchained math & encoder tests passed.\n");
    return 0;
}
