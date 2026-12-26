#pragma once

#include "encoders.hpp"

#include <jxl/decode.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace su::test {

void check(bool cond, const char *msg);
int failure_count();

uint32_t read_be32(const uint8_t *p);
uint16_t read_be16(const uint8_t *p);

struct PngChunk {
    std::string type;
    std::vector<uint8_t> data;
};

bool parse_png(const std::filesystem::path &path, std::vector<PngChunk> &chunks);
const PngChunk *find_chunk(const std::vector<PngChunk> &chunks, const char *name);

bool decode_png_rgb_for_test(
    const std::filesystem::path &path,
    uint32_t &out_w,
    uint32_t &out_h,
    uint8_t &out_bd,
    std::vector<uint8_t> &out_pixels);

bool decode_png_gray_for_test(
    const std::filesystem::path &path,
    uint32_t &out_w,
    uint32_t &out_h,
    uint8_t &out_bd,
    std::vector<uint8_t> &out_pixels);

bool has_valid_jxl_signature(const std::vector<uint8_t> &b);
std::filesystem::path make_unique_test_dir(const wchar_t *suite_name);
std::filesystem::path long_io_path(const std::filesystem::path &path, bool force_prefix = false);
bool path_exists_long(const std::filesystem::path &path);
void remove_tree_long(const std::filesystem::path &dir);
std::vector<uint8_t> read_file_bytes(const std::filesystem::path &path);
bool decode_jxl_for_test(
    const std::filesystem::path &path,
    JxlBasicInfo &out_info,
    JxlColorEncoding &out_ce,
    std::vector<uint16_t> &out_pixels_u16);

RawCaptureData make_test_hdr_image(uint32_t w, uint32_t h);
RawCaptureData make_test_hdr10_image(uint32_t w, uint32_t h, SourceColorKind kind = SourceColorKind::Hdr10Pq);
RawCaptureData make_textured_hdr10_image(uint32_t w, uint32_t h, SourceColorKind kind);

void run_color_math_tests();
void run_encoders_core_tests();
void run_exr_and_depth_tests();
void run_config_hotkey_tests();
void run_encoder_edge_tests();

} // namespace su::test
