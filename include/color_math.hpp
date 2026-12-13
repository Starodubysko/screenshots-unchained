#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace su::color {

inline constexpr float kDiffuseWhiteNits = 203.0f;
inline constexpr float kScRgbUnitNits = 80.0f;
inline constexpr float kPqPeakNits = 10000.0f;

struct float3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

inline float3 operator+(float3 a, float3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline float3 operator-(float3 a, float3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline float3 operator*(float3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float3 operator*(float s, float3 a) { return {a.x * s, a.y * s, a.z * s}; }

inline float sanitize_finite(float v) {
    return std::isfinite(v) ? v : 0.0f;
}

inline float3 sanitize_finite3(float3 v) {
    return {sanitize_finite(v.x), sanitize_finite(v.y), sanitize_finite(v.z)};
}

inline float clamp01(float v) {
    if (!std::isfinite(v)) return 0.0f;
    return std::clamp(v, 0.0f, 1.0f);
}

inline float round_depth_fp24(float v) noexcept {
    if (!std::isfinite(v) || v <= 0.0f) {
        return 0.0f;
    }
    if (v >= 1.0f) {
        return 1.0f;
    }
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    bits = (bits + 0x7Fu + ((bits >> 8u) & 1u)) & 0xFFFFFF00u;
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

inline float3 max3(float3 v, float lo) {
    return {
        std::isfinite(v.x) ? std::max(v.x, lo) : lo,
        std::isfinite(v.y) ? std::max(v.y, lo) : lo,
        std::isfinite(v.z) ? std::max(v.z, lo) : lo,
    };
}

inline float3 clamp3(float3 v, float lo, float hi) {
    auto clamp_one = [lo, hi](float x) {
        return std::isfinite(x) ? std::clamp(x, lo, hi) : lo;
    };
    return {clamp_one(v.x), clamp_one(v.y), clamp_one(v.z)};
}

inline float3 lerp3(float3 a, float3 b, float t) {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
}

inline float luma_bt709(float3 c) {
    return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z;
}

inline float luma_bt2020(float3 c) {
    return 0.2627f * c.x + 0.6780f * c.y + 0.0593f * c.z;
}

inline float linear_to_srgb_scalar(float v) {
    v = clamp01(v);
    return (v <= 0.0031308f) ? (v * 12.92f) : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
}

inline float srgb_to_linear_scalar(float v) {
    v = clamp01(v);
    return (v <= 0.04045f) ? (v / 12.92f) : std::pow((v + 0.055f) / 1.055f, 2.4f);
}

inline float3 linear_to_srgb(float3 c) {
    return {linear_to_srgb_scalar(c.x), linear_to_srgb_scalar(c.y), linear_to_srgb_scalar(c.z)};
}

inline float3 srgb_to_linear(float3 c) {
    return {srgb_to_linear_scalar(c.x), srgb_to_linear_scalar(c.y), srgb_to_linear_scalar(c.z)};
}

inline float min3_scalar(float3 v) { return std::min(v.x, std::min(v.y, v.z)); }
inline float max3_scalar(float3 v) { return std::max(v.x, std::max(v.y, v.z)); }

inline float reshape_uniform_to_triangle(float v) {
    if (!std::isfinite(v)) return 0.0f;
    const float shifted = v + 0.5f;
    const float wrapped = shifted - std::floor(shifted);
    const float orig = wrapped * 2.0f - 1.0f;
    if (orig == 0.0f) {
        return -1.0f;
    }
    const float sgn = (orig > 0.0f) ? 1.0f : -1.0f;
    return (orig / std::sqrt(std::fabs(orig))) - sgn;
}

inline float3 rgb_to_oklab(float3 rgb) {
    const float r = std::isfinite(rgb.x) ? std::max(rgb.x, 0.0f) : 0.0f;
    const float g = std::isfinite(rgb.y) ? std::max(rgb.y, 0.0f) : 0.0f;
    const float b = std::isfinite(rgb.z) ? std::max(rgb.z, 0.0f) : 0.0f;
    const float l = 0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b;
    const float m = 0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b;
    const float s = 0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b;
    const float l_ = std::cbrt(std::max(l, 0.0f));
    const float m_ = std::cbrt(std::max(m, 0.0f));
    const float s_ = std::cbrt(std::max(s, 0.0f));
    return {
        0.2104542553f * l_ + 0.7936177850f * m_ - 0.0040720468f * s_,
        1.9779984951f * l_ - 2.4285922050f * m_ + 0.4505937099f * s_,
        0.0259040371f * l_ + 0.7827717662f * m_ - 0.8086757660f * s_,
    };
}

inline float3 oklab_to_rgb(float3 lab) {
    const float l_ = lab.x + 0.3963377774f * lab.y + 0.2158037573f * lab.z;
    const float m_ = lab.x - 0.1055613458f * lab.y - 0.0638541728f * lab.z;
    const float s_ = lab.x - 0.0894841775f * lab.y - 1.2914855480f * lab.z;
    const float l = l_ * l_ * l_;
    const float m = m_ * m_ * m_;
    const float s = s_ * s_ * s_;
    return {
        4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s,
        -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s,
        -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s,
    };
}

inline float3 clamp_oklab_to_rgb01(float3 lab) {
    if (!std::isfinite(lab.x) || !std::isfinite(lab.y) || !std::isfinite(lab.z) || lab.x <= 0.0f) {
        return {0.0f, 0.0f, 0.0f};
    }
    if (lab.x >= 1.0f) return {1.0f, 1.0f, 1.0f};
    // Check only the monotone upper bound at 1 to avoid OKLab's blue-black cubic concavity notch.
    const float3 rgb = oklab_to_rgb(lab);
    if (std::isfinite(rgb.x) && std::isfinite(rgb.y) && std::isfinite(rgb.z) &&
        max3_scalar(rgb) <= 1.0f) {
        return clamp3(rgb, 0.0f, 1.0f);
    }
    float lo = 0.0f;
    float hi = 1.0f;
    for (int i = 0; i < 16; ++i) {
        const float mid = 0.5f * (lo + hi);
        const float3 test_rgb = oklab_to_rgb({lab.x, lab.y * mid, lab.z * mid});
        if (std::isfinite(test_rgb.x) && std::isfinite(test_rgb.y) && std::isfinite(test_rgb.z) &&
            max3_scalar(test_rgb) <= 1.0f) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return clamp3(oklab_to_rgb({lab.x, lab.y * lo, lab.z * lo}), 0.0f, 1.0f);
}

inline float3 soft_clip_bt709_gamut(float3 c) {
    c = sanitize_finite3(c);
    const float l_raw = luma_bt709(c);
    if (!std::isfinite(l_raw)) {
        return {};
    }
    const float l = std::max(l_raw, 0.0f);
    const float min_c = min3_scalar(c);
    if (min_c < 0.0f) {
        const float denom = l - min_c;
        const float t = (std::isfinite(denom) && denom > 1e-6f) ? clamp01(l / denom) : 0.0f;
        c = lerp3({l, l, l}, c, t);
    }
    return max3(c, 0.0f);
}

inline float pq_to_nits(float e) {
    constexpr float m1 = 2610.0f / 16384.0f;
    constexpr float m2 = (2523.0f / 4096.0f) * 128.0f;
    constexpr float c1 = 3424.0f / 4096.0f;
    constexpr float c2 = (2413.0f / 4096.0f) * 32.0f;
    constexpr float c3 = (2392.0f / 4096.0f) * 32.0f;
    const float clamped = clamp01(e);
    if (clamped <= 0.0f) return 0.0f;
    const float p = std::pow(clamped, 1.0f / m2);
    const float num = std::max(p - c1, 0.0f);
    const float den = std::max(c2 - c3 * p, 1e-7f);
    return kPqPeakNits * std::pow(num / den, 1.0f / m1);
}

inline float nits_to_pq(float nits) {
    constexpr float m1 = 2610.0f / 16384.0f;
    constexpr float m2 = (2523.0f / 4096.0f) * 128.0f;
    constexpr float c1 = 3424.0f / 4096.0f;
    constexpr float c2 = (2413.0f / 4096.0f) * 32.0f;
    constexpr float c3 = (2392.0f / 4096.0f) * 32.0f;
    if (nits <= 0.0f || !std::isfinite(nits)) return 0.0f;
    const float l = std::min(nits / kPqPeakNits, 1.0f);
    const float l_m1 = std::pow(l, m1);
    return clamp01(std::pow((c1 + c2 * l_m1) / (1.0f + c3 * l_m1), m2));
}

inline float3 pq_to_nits3(float3 e) {
    return {pq_to_nits(e.x), pq_to_nits(e.y), pq_to_nits(e.z)};
}

inline float3 nits_to_pq3(float3 nits) {
    return {nits_to_pq(nits.x), nits_to_pq(nits.y), nits_to_pq(nits.z)};
}

inline const float *pq10_to_nits_lut() {
    static const struct Lut {
        float table[1024];
        Lut() {
            for (int i = 0; i < 1024; ++i) {
                table[i] = pq_to_nits(static_cast<float>(i) / 1023.0f);
            }
        }
    } lut;
    return lut.table;
}

inline float3 bt2020_to_bt709(float3 c) {
    return {
        1.6604910f * c.x - 0.5876411f * c.y - 0.0728499f * c.z,
        -0.1245505f * c.x + 1.1328999f * c.y - 0.0083494f * c.z,
        -0.0181508f * c.x - 0.1005789f * c.y + 1.1187297f * c.z,
    };
}

inline float3 bt709_to_bt2020(float3 c) {
    return {
        0.6274039f * c.x + 0.3292830f * c.y + 0.0433131f * c.z,
        0.0690973f * c.x + 0.9195404f * c.y + 0.0113623f * c.z,
        0.0163914f * c.x + 0.0880133f * c.y + 0.8955953f * c.z,
    };
}

inline float3 bt709_to_acescg(float3 c) {
    return {
        0.613097f * c.x + 0.339523f * c.y + 0.047379f * c.z,
        0.070194f * c.x + 0.916354f * c.y + 0.013452f * c.z,
        0.020616f * c.x + 0.109570f * c.y + 0.869814f * c.z,
    };
}

inline float3 acescg_to_bt709(float3 c) {
    return {
        1.705051f * c.x - 0.621792f * c.y - 0.083259f * c.z,
        -0.130256f * c.x + 1.140805f * c.y - 0.010549f * c.z,
        -0.024003f * c.x - 0.128969f * c.y + 1.152972f * c.z,
    };
}

inline uint16_t float_to_half(float f) {
    if (!std::isfinite(f)) return 0;
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int exp = static_cast<int>((bits >> 23) & 0xFFu) - 127 + 15;
    const uint32_t mant = bits & 0x7FFFFFu;

    if (exp <= 0) {
        if (exp < -10) return static_cast<uint16_t>(sign);
        const uint32_t m = mant | 0x800000u;
        const int shift = 14 - exp;
        const uint32_t half_mant = m >> shift;
        const uint32_t rem = m & ((1u << shift) - 1u);
        const uint32_t mid = 1u << (shift - 1);
        const uint32_t round_up = (rem > mid || (rem == mid && (half_mant & 1u))) ? 1u : 0u;
        return static_cast<uint16_t>(sign | (half_mant + round_up));
    }
    if (exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7BFFu); // Clamp overflow to max finite FP16 (65504)
    }
    const uint32_t half_mant = mant >> 13;
    const uint32_t rem = mant & 0x1FFFu;
    const uint32_t round_up = (rem > 0x1000u || (rem == 0x1000u && (half_mant & 1u))) ? 1u : 0u;
    const uint32_t out = (static_cast<uint32_t>(exp) << 10) + half_mant + round_up;
    if ((out & 0x7FFFu) >= 0x7C00u) return static_cast<uint16_t>(sign | 0x7BFFu);
    return static_cast<uint16_t>(sign | out);
}

inline float half_to_float(uint16_t h) {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x3FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            int e = -1;
            uint32_t m = mant;
            do {
                m <<= 1;
                ++e;
            } while ((m & 0x400u) == 0);
            bits = sign | (static_cast<uint32_t>(127 - 15 - e) << 23) | ((m & 0x3FFu) << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

struct Bt2390Context {
    float gain = 1.0f;
    float dst_peak = kDiffuseWhiteNits;
    float inv_dst_peak = 1.0f / kDiffuseWhiteNits;
    float src_e = 1.0f;
    float inv_src_e = 1.0f;
    float target = 1.0f;
    float ks = 0.0f;
    float ks_nits = 0.0f;
    float one_minus_ks = 1.0f;
    float inv_one_minus_ks = 1.0f;
};

inline Bt2390Context make_bt2390_context(
    float paper_white_nits,
    float reported_peak_nits,
    float exposure_ev) {
    Bt2390Context ctx;
    const float pw = std::max(sanitize_finite(paper_white_nits), 1.0f);
    const float pw_scale = kDiffuseWhiteNits / pw;
    const float ev = std::isfinite(exposure_ev) ? exposure_ev : 0.0f;
    ctx.gain = std::exp2(ev) * pw_scale;
    ctx.dst_peak = kDiffuseWhiteNits;
    ctx.inv_dst_peak = 1.0f / ctx.dst_peak;
    const float rep_peak = std::max(sanitize_finite(reported_peak_nits), 1.0f);
    const float src_peak = std::max(rep_peak * pw_scale, ctx.dst_peak);
    ctx.src_e = nits_to_pq(src_peak);
    ctx.inv_src_e = (ctx.src_e > 1e-6f) ? (1.0f / ctx.src_e) : 0.0f;
    ctx.target = std::min(nits_to_pq(ctx.dst_peak) * ctx.inv_src_e, 1.0f);
    ctx.ks = std::max(1.5f * ctx.target - 0.5f, 0.0f);
    ctx.ks_nits = (ctx.src_e > 1e-6f) ? pq_to_nits(ctx.ks * ctx.src_e) : 0.0f;
    ctx.one_minus_ks = 1.0f - ctx.ks;
    ctx.inv_one_minus_ks = (ctx.one_minus_ks > 1e-6f) ? (1.0f / ctx.one_minus_ks) : 0.0f;
    return ctx;
}

inline float bt2390_scalar_fast(float nits, const Bt2390Context &ctx) {
    if (!std::isfinite(nits) || nits <= 0.0f || ctx.src_e <= 1e-6f) return 0.0f;
    if (nits <= ctx.ks_nits) return nits;
    float e = std::min(nits_to_pq(nits) * ctx.inv_src_e, 1.0f);
    if (e > ctx.ks && ctx.inv_one_minus_ks > 0.0f) {
        const float t = (e - ctx.ks) * ctx.inv_one_minus_ks;
        const float t2 = t * t;
        const float t3 = t2 * t;
        e = (2.0f * t3 - 3.0f * t2 + 1.0f) * ctx.ks +
            (t3 - 2.0f * t2 + t) * ctx.one_minus_ks +
            (-2.0f * t3 + 3.0f * t2) * ctx.target;
    }
    return pq_to_nits(e * ctx.src_e);
}

inline float bt2390_scalar(float nits, float src_peak_nits) {
    const Bt2390Context ctx = make_bt2390_context(kDiffuseWhiteNits, src_peak_nits, 0.0f);
    return bt2390_scalar_fast(nits, ctx);
}

inline float3 tonemap_bt2390_fast(float3 rgb_nits, const Bt2390Context &ctx) {
    const float3 exposed = soft_clip_bt709_gamut(rgb_nits) * ctx.gain;
    const float luma = luma_bt709(exposed);
    if (!std::isfinite(luma) || luma <= 1e-6f) {
        return {};
    }
    const float luma_tm = bt2390_scalar_fast(luma, ctx);
    const float3 scaled = exposed * ((luma_tm / luma) * ctx.inv_dst_peak);
    if (std::isfinite(scaled.x) && std::isfinite(scaled.y) && std::isfinite(scaled.z) &&
        max3_scalar(scaled) <= 1.0f) {
        return clamp3(scaled, 0.0f, 1.0f);
    }
    float3 lab = rgb_to_oklab(scaled);
    lab.x = std::min(lab.x, 1.0f);
    return clamp_oklab_to_rgb01(lab);
}

inline float3 tonemap_bt2390(float3 rgb_nits, float paper_white_nits, float reported_peak_nits, float exposure_ev) {
    return tonemap_bt2390_fast(rgb_nits, make_bt2390_context(paper_white_nits, reported_peak_nits, exposure_ev));
}

inline float3 agx_contrast_approx(float3 x) {
    const float3 x2 = {x.x * x.x, x.y * x.y, x.z * x.z};
    const float3 x4 = {x2.x * x2.x, x2.y * x2.y, x2.z * x2.z};
    const auto eval = [](float x1, float x2v, float x4v) {
        const float x3v = x2v * x1;
        const float x5v = x4v * x1;
        const float x6v = x4v * x2v;
        return 15.5f * x6v - 40.14f * x5v + 31.96f * x4v - 6.868f * x3v + 0.4298f * x2v + 0.1191f * x1 - 0.00232f;
    };
    return {eval(x.x, x2.x, x4.x), eval(x.y, x2.y, x4.y), eval(x.z, x2.z, x4.z)};
}

inline float3 tonemap_agx(float3 rgb_nits, float paper_white_nits, float exposure_ev) {
    const float pw = std::max(sanitize_finite(paper_white_nits), 1.0f);
    const float gain = std::exp2(std::isfinite(exposure_ev) ? exposure_ev : 0.0f) / pw;
    float3 c = soft_clip_bt709_gamut(rgb_nits) * gain;
    if (!std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(c.z)) {
        return {};
    }
    // AgX inset
    float3 v = {
        0.84247906f * c.x + 0.07843360f * c.y + 0.07922375f * c.z,
        0.04232824f * c.x + 0.87846864f * c.y + 0.07916613f * c.z,
        0.04237565f * c.x + 0.07843360f * c.y + 0.87914297f * c.z,
    };
    constexpr float min_ev = -12.47393f;
    constexpr float max_ev = 4.02607f;
    constexpr float inv_range = 1.0f / (max_ev - min_ev);
    const auto encode_log = [](float x) {
        if (!std::isfinite(x)) return 0.0f;
        return std::clamp((std::log2(std::max(x, 1e-10f)) - min_ev) * inv_range, 0.0f, 1.0f);
    };
    v = {encode_log(v.x), encode_log(v.y), encode_log(v.z)};
    v = agx_contrast_approx(v);
    // AgX outset
    float3 out = {
        1.19687900f * v.x - 0.09802088f * v.y - 0.09902974f * v.z,
        -0.05289685f * v.x + 1.15190313f * v.y - 0.09896118f * v.z,
        -0.05297163f * v.x - 0.09804345f * v.y + 1.15107367f * v.z,
    };
    out = clamp3(out, 0.0f, 1.0f);
    return srgb_to_linear(out);
}

inline float3 tonemap_neutral(float3 rgb_nits, float paper_white_nits, float reported_peak_nits, float exposure_ev) {
    const float pw = std::max(sanitize_finite(paper_white_nits), 1.0f);
    const float gain = std::exp2(std::isfinite(exposure_ev) ? exposure_ev : 0.0f) / pw;
    const float3 c = soft_clip_bt709_gamut(rgb_nits) * gain;
    const float luma = luma_bt709(c);
    if (!std::isfinite(luma) || luma <= 1e-6f) {
        return {};
    }
    constexpr float knee = 0.55f;
    float3 scaled = c;
    if (luma > knee) {
        const float rep_peak = std::max(sanitize_finite(reported_peak_nits), 1.0f);
        const float P = std::max(rep_peak / pw, 1.25f);
        const float d = 1.0f - knee;
        const float T = std::max(P - knee, d + 1e-4f);
        const float t = std::min(luma - knee, T);
        const float alpha = d / (T * T);
        const float new_luma = std::min(1.0f, knee + d * (t * (1.0f + alpha * t)) / (t + d));
        scaled = c * (new_luma / luma);
    }
    if (std::isfinite(scaled.x) && std::isfinite(scaled.y) && std::isfinite(scaled.z) &&
        max3_scalar(scaled) <= 1.0f) {
        return clamp3(scaled, 0.0f, 1.0f);
    }
    float3 lab = rgb_to_oklab(scaled);
    lab.x = std::min(lab.x, 1.0f);
    return clamp_oklab_to_rgb01(lab);
}

inline float linearize_depth_value(
    float raw_depth,
    bool reversed,
    bool logarithmic,
    float far_plane,
    float multiplier = 1.0f) {
    if (!std::isfinite(raw_depth)) {
        return 0.0f;
    }
    const float mult = (std::isfinite(multiplier) && multiplier >= 0.0f) ? multiplier : 1.0f;
    const float far_p = (std::isfinite(far_plane) && far_plane >= 1.0f) ? far_plane : 1000.0f;
    float d = raw_depth * mult;
    if (logarithmic) {
        constexpr float c = 0.01f;
        const float log_term = std::log(c + 1.0f);
        d = (std::exp(std::clamp(d, -10.0f, 10.0f) * log_term) - 1.0f) / c;
    }
    if (reversed) {
        d = 1.0f - d;
    }
    constexpr float near_p = 1.0f;
    const float denom = far_p - d * (far_p - near_p);
    if (!std::isfinite(denom) || std::fabs(denom) <= 1e-7f) {
        return (d > 0.5f) ? 1.0f : 0.0f;
    }
    return clamp01(d / denom);
}

inline float3 tonemap_linear_sdr(
    float3 rgb_nits,
    int curve_index,
    float exposure_ev,
    float paper_white_nits,
    float reported_peak_nits) {
    switch (curve_index) {
    case 0: return tonemap_bt2390(rgb_nits, paper_white_nits, reported_peak_nits, exposure_ev);
    case 1: return tonemap_agx(rgb_nits, paper_white_nits, exposure_ev);
    default: return tonemap_neutral(rgb_nits, paper_white_nits, reported_peak_nits, exposure_ev);
    }
}

} // namespace su::color
