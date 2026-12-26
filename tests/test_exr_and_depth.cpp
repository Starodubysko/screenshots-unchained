#include "test_common.hpp"
#include "capture.hpp"
#include "color_math.hpp"

#define TINYEXR_USE_MINIZ 1
#define TINYEXR_USE_PIZ 1
#include <tinyexr.h>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

namespace su::test {

using namespace su::color;

void run_exr_and_depth_tests() {
    const std::filesystem::path tmp_dir = make_unique_test_dir(L"su_unit_tests_exr_depth");
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    const RawCaptureData raw = make_test_hdr_image(512, 64);
    EncodeStats stats{};
    std::string err;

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
            const bool img_ok = LoadEXRImageFromFile(&img, &hdr, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS;
            check(img_ok && img.images != nullptr, "EXR image reload");
            if (img_ok && img.images != nullptr) {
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
                FreeEXRImage(&img);
            }

            const uint64_t raw_payload = static_cast<uint64_t>(raw.width) * raw.height * 6u;
            check(stats.primary_bytes < raw_payload, "EXR compression reduced size");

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
        const bool img_ok = LoadEXRImageFromFile(&img, &hdr, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS;
        check(img_ok && img.images != nullptr, "ACEScg EXR reload");
        if (img_ok && img.images != nullptr) {
            const float r0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[2])[0]);
            const float g0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[1])[0]);
            const float3 expected = bt709_to_acescg({1.0f, 1.0f, 1.0f});
            check(std::fabs(r0 - expected.x) < 1e-2f && std::fabs(g0 - expected.y) < 1e-2f,
                  "ACEScg EXR converts 203-nit neutral accurately");
            FreeEXRImage(&img);
        }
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
            opts.include_depth = true;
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
            const bool img_ok = LoadEXRImageFromFile(&img, &hdr, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS;
            check(img_ok && img.images != nullptr, "EXR+Z image reload");
            if (img_ok && img.images != nullptr) {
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
            }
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
            const bool img_ok = LoadEXRImageFromFile(&img, &hdr, u8.c_str(), &perr) == TINYEXR_SUCCESS;
            check(img_ok && img.images != nullptr,
                  "Odd-height 37x23 3-channel PXR24 EXR reload");
            if (img_ok && img.images != nullptr && ref_b.size() == px_count && ref_g.size() == px_count && ref_r.size() == px_count) {
                check(std::memcmp(img.images[0], ref_b.data(), px_count * 2u) == 0 &&
                      std::memcmp(img.images[1], ref_g.data(), px_count * 2u) == 0 &&
                      std::memcmp(img.images[2], ref_r.data(), px_count * 2u) == 0,
                      "Odd-height 37x23 3-channel PXR24 RGB is bit-exact");
                FreeEXRImage(&img);
            }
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
                opts.include_depth = with_z;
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
                opts.include_depth = true;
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
        opts.include_depth = true;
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
        const bool img_ok = LoadEXRImageFromFile(&img, &hdr, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS;
        check(img_ok && img.images != nullptr, "Rec.2020 EXR reload");
        if (img_ok && img.images != nullptr) {
            const float r0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[2])[0]);
            const float b0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[0])[0]);
            check(std::fabs(r0 - 1.0f) < 1e-2f, "Direct HDR10->EXR Rec.2020 R == 1.0");
            check(std::fabs(b0 - 2.0f) < 2e-2f, "Direct HDR10->EXR Rec.2020 B == 2.0");
            FreeEXRImage(&img);
        }
        FreeEXRHeader(&hdr);
    }

    {
        std::string derr;
        EncodeStats dstats;

        RawCaptureData raw_hdr_d = make_test_hdr_image(16, 4);
        raw_hdr_d.depth_z.assign(16u * 4u, 0.75f);
        raw_hdr_d.depth_z[0] = 0.0f;
        raw_hdr_d.depth_z[1] = -0.0f;
        raw_hdr_d.depth_z[2] = 0.25f;
        raw_hdr_d.depth_z[3] = 0.5f;
        raw_hdr_d.depth_z[4] = 1.0f;
        raw_hdr_d.depth_z[5] = std::numeric_limits<float>::quiet_NaN();
        raw_hdr_d.depth_z[6] = 1.25f;

        CaptureEncodeOptions jxl_d;
        jxl_d.export_format = ExportFormat::JxlHdr;
        jxl_d.include_depth = true;
        jxl_d.sdr_copy_format = SdrCopyFormat::Off;
        jxl_d.output_path = tmp_dir / L"test_depth_hdr.jxl";
        check(encode_and_write_capture(raw_hdr_d, jxl_d, nullptr, dstats, derr), derr.c_str());
        const std::filesystem::path exp_hdr_depth = tmp_dir / L"test_depth_depth.png";
        check(dstats.wrote_depth_z && dstats.depth_copy_bytes > 0 && dstats.written_depth_path == exp_hdr_depth,
              "JXL HDR companion depth PNG recorded in EncodeStats");

        std::vector<PngChunk> dchunks;
        check(parse_png(exp_hdr_depth, dchunks), "Companion depth PNG parses cleanly");
        const PngChunk *dihdr = find_chunk(dchunks, "IHDR");
        const PngChunk *dgama = find_chunk(dchunks, "gAMA");
        check(dihdr && dihdr->data.size() >= 13 && dihdr->data[8] == 16 && dihdr->data[9] == 0,
              "Companion depth PNG is 16-bit grayscale (color_type=0)");
        check(dgama && dgama->data.size() == 4 && read_be32(dgama->data.data()) == 100000u,
              "Companion depth PNG tags linear gamma gAMA=100000");
        check(find_chunk(dchunks, "sRGB") == nullptr &&
              find_chunk(dchunks, "cICP") == nullptr &&
              find_chunk(dchunks, "cHRM") == nullptr &&
              find_chunk(dchunks, "mDCV") == nullptr &&
              find_chunk(dchunks, "cLLI") == nullptr,
              "Companion depth PNG omits sRGB and HDR chunks");

        uint32_t dw = 0, dh = 0;
        uint8_t dbd = 0;
        std::vector<uint8_t> dpx;
        check(decode_png_gray_for_test(exp_hdr_depth, dw, dh, dbd, dpx) &&
              dw == 16u && dh == 4u && dbd == 16u && dpx.size() == 16u * 4u * 2u,
              "Companion depth PNG decodes cleanly");
        if (dpx.size() >= 14u) {
            const uint16_t exp_vals[7] = {0u, 0u, 16384u, 32768u, 65535u, 0u, 65535u};
            bool exact = true;
            for (size_t i = 0; i < 7u; ++i) {
                if (read_be16(&dpx[i * 2u]) != exp_vals[i]) {
                    exact = false;
                    break;
                }
            }
            check(exact, "Companion depth PNG linear 16-bit values clamp and quantize accurately");
        }

        RawCaptureData raw_sdr_d = make_test_hdr10_image(16, 4, SourceColorKind::Srgb);
        raw_sdr_d.depth_z.assign(16u * 4u, 0.5f);
        CaptureEncodeOptions png_sdr16_d;
        png_sdr16_d.export_format = ExportFormat::PngSdr16;
        png_sdr16_d.include_depth = true;
        png_sdr16_d.sdr_copy_format = SdrCopyFormat::Off;
        png_sdr16_d.output_path = tmp_dir / L"test_sdr16_d_sdr.png";
        check(encode_and_write_capture(raw_sdr_d, png_sdr16_d, nullptr, dstats, derr), derr.c_str());
        const std::filesystem::path exp_sdr_depth = tmp_dir / L"test_sdr16_d_depth.png";
        check(std::filesystem::exists(exp_sdr_depth) &&
              decode_png_gray_for_test(exp_sdr_depth, dw, dh, dbd, dpx) && dbd == 16u &&
              read_be16(dpx.data()) == 32768u,
              "PngSdr16 _sdr -> _depth companion 16-bit grayscale PNG valid");

        CaptureEncodeOptions png_sdr8_d;
        png_sdr8_d.export_format = ExportFormat::PngSdr8;
        png_sdr8_d.include_depth = true;
        png_sdr8_d.sdr_copy_format = SdrCopyFormat::Off;
        png_sdr8_d.output_path = tmp_dir / L"plain_cap.png";
        check(encode_and_write_capture(raw_sdr_d, png_sdr8_d, nullptr, dstats, derr), derr.c_str());
        check(std::filesystem::exists(tmp_dir / L"plain_cap_depth.png"),
              "PngSdr8 fallback stem writes plain_cap_depth.png");

        CaptureEncodeOptions exr_combo_d;
        exr_combo_d.export_format = ExportFormat::ExrHdr16;
        exr_combo_d.include_depth = true;
        exr_combo_d.sdr_copy_format = SdrCopyFormat::Png;
        exr_combo_d.output_path = tmp_dir / L"exr_combo_hdr.exr";
        check(encode_and_write_capture(raw_hdr_d, exr_combo_d, nullptr, dstats, derr), derr.c_str());
        check(dstats.wrote_depth_z && dstats.depth_copy_bytes == 0u &&
              std::filesystem::exists(tmp_dir / L"exr_combo_sdr.png") &&
              !std::filesystem::exists(tmp_dir / L"exr_combo_depth.png"),
              "EXR+Depth embeds Z and writes SDR copy without redundant _depth.png");

        CaptureEncodeOptions exr_jxl_d;
        exr_jxl_d.export_format = ExportFormat::ExrHdr16;
        exr_jxl_d.include_depth = true;
        exr_jxl_d.sdr_copy_format = SdrCopyFormat::Jxl;
        exr_jxl_d.sdr_copy_depth = SdrCopyDepth::Bits12;
        exr_jxl_d.output_path = tmp_dir / L"exr_jxl_hdr.exr";
        check(encode_and_write_capture(raw_hdr_d, exr_jxl_d, nullptr, dstats, derr), derr.c_str());
        check(dstats.wrote_depth_z && dstats.depth_copy_bytes == 0u && dstats.sdr_copy_bytes > 0u &&
              std::filesystem::exists(tmp_dir / L"exr_jxl_sdr.jxl") &&
              !std::filesystem::exists(tmp_dir / L"exr_jxl_depth.png"),
              "EXR+Depth with JXL SDR copy embeds Z and skips redundant _depth.png");
        {
            JxlBasicInfo jinfo{};
            JxlColorEncoding jce{};
            std::vector<uint16_t> jpx;
            check(decode_jxl_for_test(tmp_dir / L"exr_jxl_sdr.jxl", jinfo, jce, jpx) &&
                  jinfo.bits_per_sample == 12u && jce.transfer_function == JXL_TRANSFER_FUNCTION_SRGB,
                  "EXR+Depth JXL SDR copy decodes cleanly");
        }

        std::filesystem::create_directories(tmp_dir / L"exr_sdr_fail_sdr.png", ec);
        CaptureEncodeOptions exr_sdr_fail = exr_combo_d;
        exr_sdr_fail.output_path = tmp_dir / L"exr_sdr_fail_hdr.exr";
        check(encode_and_write_capture(raw_hdr_d, exr_sdr_fail, nullptr, dstats, derr), derr.c_str());
        check(dstats.wrote_depth_z && dstats.depth_copy_bytes == 0u &&
              dstats.sdr_copy_bytes == 0u && !dstats.sdr_copy_error.empty(),
              "EXR+Depth preserves wrote_depth_z when companion SDR copy fails");

        RawCaptureData raw_bad_z = raw_hdr_d;
        raw_bad_z.depth_z.pop_back();
        CaptureEncodeOptions exr_bad_z;
        exr_bad_z.export_format = ExportFormat::ExrHdr16;
        exr_bad_z.include_depth = true;
        exr_bad_z.sdr_copy_format = SdrCopyFormat::Off;
        exr_bad_z.output_path = tmp_dir / L"bad_z_hdr.exr";
        check(encode_and_write_capture(raw_bad_z, exr_bad_z, nullptr, dstats, derr), derr.c_str());
        check(!dstats.wrote_depth_z && dstats.depth_copy_bytes == 0u,
              "EXR skips Z channel when non-empty depth_z size mismatches pixel count");
        {
            EXRVersion bv{};
            EXRHeader bh{};
            InitEXRHeader(&bh);
            const char *berr = nullptr;
            const std::string bu8 = path_to_utf8(exr_bad_z.output_path);
            const bool bad_hdr_ok =
                ParseEXRVersionFromFile(&bv, bu8.c_str()) == TINYEXR_SUCCESS &&
                ParseEXRHeaderFromFile(&bh, &bv, bu8.c_str(), &berr) == TINYEXR_SUCCESS;
            if (berr != nullptr) {
                FreeEXRErrorMessage(berr);
            }
            check(bad_hdr_ok && bh.num_channels == 3,
                  "EXR with mismatched depth_z writes 3-channel file");
            FreeEXRHeader(&bh);
        }

        CaptureEncodeOptions png_bad_z;
        png_bad_z.export_format = ExportFormat::PngHdr16;
        png_bad_z.include_depth = true;
        png_bad_z.sdr_copy_format = SdrCopyFormat::Off;
        png_bad_z.output_path = tmp_dir / L"bad_z_hdr.png";
        check(encode_and_write_capture(raw_bad_z, png_bad_z, nullptr, dstats, derr), derr.c_str());
        check(!dstats.wrote_depth_z && dstats.depth_copy_bytes == 0u &&
              !std::filesystem::exists(tmp_dir / L"bad_z_depth.png"),
              "PNG skips companion depth map when non-empty depth_z size mismatches pixel count");

        RawCaptureData raw_hdr_nod = make_test_hdr_image(16, 4);
        CaptureEncodeOptions png_nod;
        png_nod.export_format = ExportFormat::PngHdr16;
        png_nod.include_depth = true;
        png_nod.sdr_copy_format = SdrCopyFormat::Off;
        png_nod.output_path = tmp_dir / L"no_depth_hdr.png";
        check(encode_and_write_capture(raw_hdr_nod, png_nod, nullptr, dstats, derr), derr.c_str());
        check(!dstats.wrote_depth_z && dstats.depth_copy_bytes == 0u &&
              !std::filesystem::exists(tmp_dir / L"no_depth_depth.png"),
              "Non-EXR skips companion depth PNG cleanly when depth_z is empty");
    }

    {
        check(std::strcmp(depth_capture_status_label(DepthCaptureStatus::MsaaUnsupported), "MsaaUnsupported") == 0,
              "depth_capture_status_label formats MsaaUnsupported");

        // SDR 8-bit sRGB to EXR + Z (no duplicate _depth.png, no companion SDR copy)
        RawCaptureData sdr8;
        sdr8.width = 4;
        sdr8.height = 2;
        sdr8.dxgi_format = 28;
        sdr8.color_kind = SourceColorKind::Srgb;
        sdr8.sdr_is_linear = false;
        sdr8.pixel_stride = 4;
        sdr8.row_stride = 16;
        sdr8.pixels.assign(32, 0);
        const uint8_t px8[4][4] = {
            {0, 0, 0, 255},
            {128, 64, 255, 255},
            {255, 255, 255, 255},
            {10, 200, 50, 255},
        };
        std::memcpy(sdr8.pixels.data(), px8, sizeof(px8));
        sdr8.depth_z = {0.0f, 0.25f, 0.5f, 1.0f, 0.1f, 0.2f, 0.3f, 0.4f};

        CaptureEncodeOptions sdr_exr_opts;
        sdr_exr_opts.export_format = ExportFormat::ExrHdr16;
        sdr_exr_opts.exr_primaries = ExrPrimaries::Rec709;
        sdr_exr_opts.include_depth = true;
        sdr_exr_opts.sdr_copy_format = SdrCopyFormat::Png;
        sdr_exr_opts.output_path = tmp_dir / L"sdr8_sdr.exr";
        check(encode_and_write_capture(sdr8, sdr_exr_opts, nullptr, stats, err), err.c_str());
        check(stats.wrote_depth_z && stats.depth_copy_bytes == 0u && stats.sdr_copy_bytes == 0u &&
              !std::filesystem::exists(tmp_dir / L"sdr8_depth.png") &&
              !std::filesystem::exists(tmp_dir / L"sdr8_sdr.png"),
              "8-bit SDR EXR embeds Z without duplicate _depth.png or companion SDR copy");
        {
            const std::string u8 = path_to_utf8(sdr_exr_opts.output_path);
            EXRVersion ver{};
            EXRHeader hdr{};
            InitEXRHeader(&hdr);
            EXRImage img{};
            InitEXRImage(&img);
            const char *perr = nullptr;
            const bool img_ok =
                ParseEXRVersionFromFile(&ver, u8.c_str()) == TINYEXR_SUCCESS &&
                ParseEXRHeaderFromFile(&hdr, &ver, u8.c_str(), &perr) == TINYEXR_SUCCESS &&
                LoadEXRImageFromFile(&img, &hdr, u8.c_str(), &perr) == TINYEXR_SUCCESS;
            check(img_ok && img.images != nullptr, "8-bit SDR EXR reloads cleanly");
            check(hdr.num_channels == 4 &&
                  hdr.channels != nullptr &&
                  std::strcmp(hdr.channels[3].name, "Z") == 0 &&
                  hdr.channels[3].pixel_type == TINYEXR_PIXELTYPE_FLOAT,
                  "8-bit SDR EXR contains float Z channel");
            if (img_ok && img.images != nullptr) {
                const uint16_t *pb = reinterpret_cast<const uint16_t *>(img.images[0]);
                const uint16_t *pg = reinterpret_cast<const uint16_t *>(img.images[1]);
                const uint16_t *pr = reinterpret_cast<const uint16_t *>(img.images[2]);
                const float *pz = reinterpret_cast<const float *>(img.images[3]);
                check(half_to_float(pr[0]) == 0.0f &&
                      std::fabs(half_to_float(pr[1]) - srgb_to_linear_scalar(128.0f / 255.0f)) < 2e-3f &&
                      std::fabs(half_to_float(pg[1]) - srgb_to_linear_scalar(64.0f / 255.0f)) < 2e-3f &&
                      std::fabs(half_to_float(pb[1]) - 1.0f) < 1e-3f &&
                      std::fabs(half_to_float(pr[2]) - 1.0f) < 1e-3f &&
                      std::fabs(pz[1] - round_depth_fp24(0.25f)) == 0.0f,
                      "8-bit SDR EXR linearizes sRGB pixels and preserves Z accurately");
                FreeEXRImage(&img);
            }
            FreeEXRHeader(&hdr);
        }

        // SDR 10-bit (gamma-encoded and linear) to EXR + Z
        for (bool linear_sdr : {false, true}) {
            RawCaptureData sdr10;
            sdr10.width = 4;
            sdr10.height = 1;
            sdr10.dxgi_format = 24;
            sdr10.color_kind = SourceColorKind::Srgb;
            sdr10.sdr_is_linear = linear_sdr;
            sdr10.pixel_stride = 4;
            sdr10.row_stride = 16;
            sdr10.pixels.resize(16);
            const uint32_t packed[4] = {
                (3u << 30) | (0u << 20) | (0u << 10) | 0u,
                (3u << 30) | (1023u << 20) | (512u << 10) | 256u,
                (3u << 30) | (1023u << 20) | (1023u << 10) | 1023u,
                (3u << 30) | (128u << 20) | (768u << 10) | 640u,
            };
            std::memcpy(sdr10.pixels.data(), packed, sizeof(packed));
            sdr10.depth_z = {0.0f, 0.375f, 0.75f, 1.0f};

            sdr_exr_opts.output_path = tmp_dir / (linear_sdr ? L"sdr10_lin_sdr.exr" : L"sdr10_srgb_sdr.exr");
            check(encode_and_write_capture(sdr10, sdr_exr_opts, nullptr, stats, err), err.c_str());
            check(stats.wrote_depth_z && stats.depth_copy_bytes == 0u &&
                  !std::filesystem::exists(tmp_dir / (linear_sdr ? L"sdr10_lin_depth.png" : L"sdr10_srgb_depth.png")),
                  "10-bit SDR EXR embeds Z without duplicate _depth.png");

            const std::string u8 = path_to_utf8(sdr_exr_opts.output_path);
            EXRVersion ver{};
            EXRHeader hdr{};
            InitEXRHeader(&hdr);
            EXRImage img{};
            InitEXRImage(&img);
            const char *perr = nullptr;
            const bool img_ok =
                ParseEXRVersionFromFile(&ver, u8.c_str()) == TINYEXR_SUCCESS &&
                ParseEXRHeaderFromFile(&hdr, &ver, u8.c_str(), &perr) == TINYEXR_SUCCESS &&
                LoadEXRImageFromFile(&img, &hdr, u8.c_str(), &perr) == TINYEXR_SUCCESS;
            check(img_ok && img.images != nullptr, "10-bit SDR EXR reloads cleanly");
            if (img_ok && img.images != nullptr) {
                const uint16_t *pg = reinterpret_cast<const uint16_t *>(img.images[1]);
                const uint16_t *pr = reinterpret_cast<const uint16_t *>(img.images[2]);
                const float *pz = reinterpret_cast<const float *>(img.images[3]);
                const float exp_r1 = linear_sdr ? (256.0f / 1023.0f) : srgb_to_linear_scalar(256.0f / 1023.0f);
                const float exp_g1 = linear_sdr ? (512.0f / 1023.0f) : srgb_to_linear_scalar(512.0f / 1023.0f);
                check(std::fabs(half_to_float(pr[1]) - exp_r1) < 2e-3f &&
                      std::fabs(half_to_float(pg[1]) - exp_g1) < 2e-3f &&
                      std::fabs(pz[1] - round_depth_fp24(0.375f)) == 0.0f,
                      "10-bit SDR EXR decodes linear/sRGB channels and Z accurately");
                FreeEXRImage(&img);
            }
            FreeEXRHeader(&hdr);
        }

        // Linear FP16 SDR with above-1.0 headroom preserved to EXR + Z
        RawCaptureData sdr_fp16;
        sdr_fp16.width = 4;
        sdr_fp16.height = 1;
        sdr_fp16.dxgi_format = 10;
        sdr_fp16.color_kind = SourceColorKind::Srgb;
        sdr_fp16.sdr_is_linear = true;
        sdr_fp16.pixel_stride = 8;
        sdr_fp16.row_stride = 32;
        sdr_fp16.pixels.resize(32);
        const uint16_t px16[4][4] = {
            {float_to_half(0.0f), float_to_half(0.5f), float_to_half(1.0f), float_to_half(1.0f)},
            {float_to_half(2.5f), float_to_half(4.25f), float_to_half(1.75f), float_to_half(1.0f)},
            {0x7E00u, 0x7C00u, float_to_half(0.25f), float_to_half(1.0f)},
            {float_to_half(0.18f), float_to_half(0.18f), float_to_half(0.18f), float_to_half(1.0f)},
        };
        std::memcpy(sdr_fp16.pixels.data(), px16, sizeof(px16));
        sdr_fp16.depth_z = {0.125f, 0.5f, 0.875f, 1.0f};

        sdr_exr_opts.output_path = tmp_dir / L"sdr_fp16_sdr.exr";
        check(encode_and_write_capture(sdr_fp16, sdr_exr_opts, nullptr, stats, err), err.c_str());
        check(stats.wrote_depth_z && stats.depth_copy_bytes == 0u && stats.sdr_copy_bytes == 0u &&
              !std::filesystem::exists(tmp_dir / L"sdr_fp16_depth.png"),
              "Linear FP16 SDR EXR embeds Z without duplicate _depth.png");
        {
            const std::string u8 = path_to_utf8(sdr_exr_opts.output_path);
            EXRVersion ver{};
            EXRHeader hdr{};
            InitEXRHeader(&hdr);
            EXRImage img{};
            InitEXRImage(&img);
            const char *perr = nullptr;
            const bool img_ok =
                ParseEXRVersionFromFile(&ver, u8.c_str()) == TINYEXR_SUCCESS &&
                ParseEXRHeaderFromFile(&hdr, &ver, u8.c_str(), &perr) == TINYEXR_SUCCESS &&
                LoadEXRImageFromFile(&img, &hdr, u8.c_str(), &perr) == TINYEXR_SUCCESS;
            check(img_ok && img.images != nullptr, "Linear FP16 SDR EXR reloads cleanly");
            if (img_ok && img.images != nullptr) {
                const uint16_t *pb = reinterpret_cast<const uint16_t *>(img.images[0]);
                const uint16_t *pg = reinterpret_cast<const uint16_t *>(img.images[1]);
                const uint16_t *pr = reinterpret_cast<const uint16_t *>(img.images[2]);
                const float *pz = reinterpret_cast<const float *>(img.images[3]);
                check(std::fabs(half_to_float(pr[1]) - 2.5f) < 1e-2f &&
                      std::fabs(half_to_float(pg[1]) - 4.25f) < 2e-2f &&
                      std::fabs(half_to_float(pb[1]) - 1.75f) < 1e-2f &&
                      half_to_float(pr[2]) == 0.0f &&
                      half_to_float(pg[2]) == 0.0f &&
                      std::fabs(half_to_float(pb[2]) - 0.25f) < 1e-3f &&
                      std::fabs(pz[2] - round_depth_fp24(0.875f)) == 0.0f,
                      "Linear FP16 SDR EXR preserves above-1.0 headroom, sanitizes NaN/Inf and embeds Z");
                FreeEXRImage(&img);
            }
            FreeEXRHeader(&hdr);
        }
    }

    {
        EXRHeader invalid_hdr{};
        InitEXRHeader(&invalid_hdr);
        invalid_hdr.compression_type = -1;
        EXRImage invalid_img{};
        InitEXRImage(&invalid_img);
        unsigned char *mem = nullptr;
        const char *perr = nullptr;
        const size_t n = SaveEXRImageToMemory(&invalid_img, &invalid_hdr, &mem, &perr);
        check(n == 0 && mem == nullptr && perr != nullptr,
              "SaveEXRImageToMemory returns 0 with error message and null output on invalid header");
        std::free(mem);
        FreeEXRErrorMessage(perr);
        FreeEXRHeader(&invalid_hdr);
    }

    std::filesystem::remove_all(tmp_dir, ec);
}

} // namespace su::test
