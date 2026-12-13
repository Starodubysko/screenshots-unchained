#include "test_common.hpp"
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
    const std::filesystem::path tmp_dir = std::filesystem::temp_directory_path() / L"su_unit_tests_exr_depth";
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
        check(LoadEXRImageFromFile(&img, &hdr, exr_u8.c_str(), &perr) == TINYEXR_SUCCESS, "Rec.2020 EXR reload");
        const float r0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[2])[0]);
        const float b0 = half_to_float(reinterpret_cast<const uint16_t *>(img.images[0])[0]);
        check(std::fabs(r0 - 1.0f) < 1e-2f, "Direct HDR10->EXR Rec.2020 R == 1.0");
        check(std::fabs(b0 - 2.0f) < 2e-2f, "Direct HDR10->EXR Rec.2020 B == 2.0");
        FreeEXRImage(&img);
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

    std::filesystem::remove_all(tmp_dir, ec);
}

} // namespace su::test
