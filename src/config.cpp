#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "config.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <mutex>
#include <vector>

namespace su {

namespace {

constexpr int kCurrentConfigVersion = 1;

std::mutex g_settings_mutex;
Settings g_settings = default_settings();
bool g_loaded_from_runtime = false;
std::atomic<bool> g_loaded_any{false};
std::atomic<bool> g_early_load_auto_configured{false};

bool has_reshade_host() {
    return reshade::internal::get_reshade_module_handle() != nullptr;
}

std::filesystem::path utf8_to_path(const std::string &s) {
    return std::filesystem::path(std::u8string(
        reinterpret_cast<const char8_t *>(s.data()),
        reinterpret_cast<const char8_t *>(s.data() + s.size())));
}

bool rs_get_value(reshade::api::effect_runtime *rt, const char *section, const char *key, char *buf, size_t *len) {
    if (!has_reshade_host()) {
        return false;
    }
    return reshade::get_config_value(rt, section, key, buf, len);
}

template <typename T>
bool rs_get_value(reshade::api::effect_runtime *rt, const char *section, const char *key, T &val) {
    if (!has_reshade_host()) {
        return false;
    }
    return reshade::get_config_value(rt, section, key, val);
}

template <typename T>
void rs_set_value(reshade::api::effect_runtime *rt, const char *section, const char *key, const T &val) {
    if (!has_reshade_host()) {
        return;
    }
    reshade::set_config_value(rt, section, key, val);
}

void rs_set_array(reshade::api::effect_runtime *rt, const char *section, const char *key, const char *val, size_t len) {
    if (!has_reshade_host()) {
        return;
    }
    reshade::set_config_value(rt, section, key, val, len);
}

constexpr size_t kMaxConfigBufferBytes = 1024u * 1024u;

std::string ascii_lower(std::string s) {
    for (char &ch : s) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return s;
}

std::string trim_ascii_ws(std::string s) {
    auto is_ws = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    size_t b = 0;
    while (b < s.size() && is_ws(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && is_ws(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

bool rs_get_string_buffer(
    reshade::api::effect_runtime *rt,
    const char *section,
    const char *key,
    std::string &out) {
    out.clear();
    if (!has_reshade_host()) {
        return false;
    }
    size_t sz = 0;
    if (!rs_get_value(rt, section, key, nullptr, &sz) || sz > kMaxConfigBufferBytes) {
        return false;
    }
    if (sz == 0) {
        return true;
    }
    out.assign(sz, '\0');
    size_t read_sz = sz;
    if (!rs_get_value(rt, section, key, out.data(), &read_sz)) {
        out.clear();
        return false;
    }
    out.resize(std::min(read_sz, sz));
    return true;
}

bool read_int(reshade::api::effect_runtime *rt, const char *key, int &val, int lo, int hi) {
    char buf[64] = {};
    size_t sz = sizeof(buf) - 1u;
    if (!rs_get_value(rt, kConfigSection, key, buf, &sz)) {
        return false;
    }
    buf[std::min(sz, sizeof(buf) - 1u)] = '\0';
    const std::string t = trim_ascii_ws(buf);
    if (t.empty()) {
        return false;
    }
    errno = 0;
    char *end = nullptr;
    const long v = std::strtol(t.c_str(), &end, 10);
    if (errno == ERANGE || end != t.c_str() + t.size() ||
        v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) {
        return false;
    }
    val = std::clamp(static_cast<int>(v), lo, hi);
    return true;
}

bool parse_ascii_float(const std::string &t, float &out) {
    if (t.empty()) {
        return false;
    }
    const char *begin = t.data();
    const char *end = begin + t.size();
    if (*begin == '+') {
        ++begin;
        if (begin == end || *begin == '+' || *begin == '-') {
            return false;
        }
    }
    float v = 0.0f;
    const auto res = std::from_chars(begin, end, v);
    if (res.ec != std::errc{} || res.ptr != end || !std::isfinite(v)) {
        return false;
    }
    out = v;
    return true;
}

bool parse_ascii_double(const std::string &t, double &out) {
    if (t.empty()) {
        return false;
    }
    const char *begin = t.data();
    const char *end = begin + t.size();
    if (*begin == '+') {
        ++begin;
        if (begin == end || *begin == '+' || *begin == '-') {
            return false;
        }
    }
    double v = 0.0;
    const auto res = std::from_chars(begin, end, v);
    if (res.ec != std::errc{} || res.ptr != end || !std::isfinite(v)) {
        return false;
    }
    out = v;
    return true;
}

bool read_float(reshade::api::effect_runtime *rt, const char *key, float &val, float lo, float hi) {
    char buf[64] = {};
    size_t sz = sizeof(buf) - 1u;
    if (!rs_get_value(rt, kConfigSection, key, buf, &sz)) {
        return false;
    }
    buf[std::min(sz, sizeof(buf) - 1u)] = '\0';
    const std::string t = trim_ascii_ws(buf);
    float v = 0.0f;
    if (!parse_ascii_float(t, v)) {
        return false;
    }
    val = std::clamp(v, lo, hi);
    return true;
}

bool read_bool_from_section(reshade::api::effect_runtime *rt, const char *section, const char *key, bool &val) {
    char buf[64] = {};
    size_t sz = sizeof(buf) - 1u;
    if (!rs_get_value(rt, section, key, buf, &sz)) {
        return false;
    }
    buf[std::min(sz, sizeof(buf) - 1u)] = '\0';
    const std::string t = trim_ascii_ws(buf);
    if (t.empty()) {
        return false;
    }
    errno = 0;
    char *end = nullptr;
    const long v = std::strtol(t.c_str(), &end, 10);
    if (errno != ERANGE && end == t.c_str() + t.size()) {
        val = (v != 0);
        return true;
    }
    const std::string low = ascii_lower(t);
    if (low == "true") {
        val = true;
        return true;
    }
    if (low == "false") {
        val = false;
        return true;
    }
    return false;
}

bool read_bool(reshade::api::effect_runtime *rt, const char *key, bool &val) {
    return read_bool_from_section(rt, kConfigSection, key, val);
}

void write_settings_to_ini(const Settings &s, reshade::api::effect_runtime *rt) {
    if (!has_reshade_host()) {
        return;
    }
    rs_set_value(rt, kConfigSection, "ConfigVersion", kCurrentConfigVersion);
    rs_set_value(rt, kConfigSection, "ExportFormat", static_cast<int>(s.export_format));
    rs_set_value(rt, kConfigSection, "SdrExportFormat", static_cast<int>(s.sdr_export_format));
    rs_set_value(rt, kConfigSection, "ExrCompression", static_cast<int>(s.exr_compression));
    rs_set_value(rt, kConfigSection, "JxlQuality", static_cast<int>(s.jxl_quality));
    rs_set_value(rt, kConfigSection, "ExrPrimaries", static_cast<int>(s.exr_primaries));
    rs_set_value(rt, kConfigSection, "IncludeDepth", s.include_depth);
    rs_set_value(rt, kConfigSection, "SdrCopyFormat", static_cast<int>(s.sdr_copy_format));
    rs_set_value(rt, kConfigSection, "SdrCopyAuto", s.sdr_copy_auto);
    rs_set_value(rt, kConfigSection, "SdrCopyDepth", static_cast<int>(s.sdr_copy_depth));
    rs_set_value(rt, kConfigSection, "CaptureKey", s.capture_vk);
    rs_set_value(rt, kConfigSection, "CaptureCtrl", s.capture_ctrl);
    rs_set_value(rt, kConfigSection, "CaptureShift", s.capture_shift);
    rs_set_value(rt, kConfigSection, "CaptureAltMode", static_cast<int>(s.capture_alt_mode));
    rs_set_value(rt, kConfigSection, "OutputDir", s.output_dir_utf8.c_str());

    rs_set_value(rt, kConfigSection, "ToneCurve", static_cast<int>(s.tone_curve));
    rs_set_value(rt, kConfigSection, "ExposureEV", s.exposure_ev);
    rs_set_value(rt, kConfigSection, "ReferenceWhiteNits", s.paper_white_nits);

    rs_set_value(rt, kConfigSection, "SwapchainUpgrade", static_cast<int>(s.swapchain_upgrade));
    rs_set_value(rt, kConfigSection, "BorderlessFullscreen", s.borderless_fullscreen);
    rs_set_value(rt, kConfigSection, "ReportedPeakNits", s.reported_peak_nits);
    rs_set_value(rt, kConfigSection, "ReportedMinNits", s.reported_min_nits);
    rs_set_value(rt, kConfigSection, "ReportedMaxFall", s.reported_max_fall);
    rs_set_value(rt, kConfigSection, "EarlyLoadOptOut", s.early_load_opt_out);

    rs_set_value(rt, kConfigSection, "SpoofDXGI", s.spoof_dxgi);
    rs_set_value(rt, kConfigSection, "SpoofNVAPI", s.spoof_nvapi);
    rs_set_value(rt, kConfigSection, "HideNVAPI", s.hide_nvapi);
    rs_set_value(rt, kConfigSection, "SyncReshadeScreenshot", s.sync_reshade_screenshot);
    rs_set_value(rt, kConfigSection, "SeparateWindow", s.separate_window);
    rs_set_value(rt, kConfigSection, "DebugBypassViewfinder", s.debug_bypass_viewfinder);
}

std::vector<std::string> split_null_delimited_array(const char *buf, size_t len) {
    std::vector<std::string> out;
    if (buf == nullptr || len == 0) {
        return out;
    }
    size_t pos = 0;
    while (pos < len) {
        size_t end = pos;
        while (end < len && buf[end] != '\0') {
            ++end;
        }
        const std::string tok = trim_ascii_ws(std::string(buf + pos, end - pos));
        if (!tok.empty()) {
            out.push_back(tok);
        }
        pos = (end < len) ? (end + 1) : len;
    }
    return out;
}

bool read_depth_preproc_bool(reshade::api::effect_runtime *rt, const char *name, bool fallback) {
    char buf[64] = {};
    size_t sz = sizeof(buf) - 1u;
    if (!rt->get_preprocessor_definition(name, buf, &sz)) {
        return fallback;
    }
    buf[std::min(sz, sizeof(buf) - 1u)] = '\0';
    if (buf[0] == '\0') {
        return fallback;
    }
    const std::string t = trim_ascii_ws(buf);
    if (t.empty()) {
        return fallback;
    }
    double v = 0.0;
    if (parse_ascii_double(t, v)) {
        return (v != 0.0);
    }
    const std::string low = ascii_lower(t);
    if (low == "true") return true;
    if (low == "false") return false;
    return fallback;
}

float read_depth_preproc_float(reshade::api::effect_runtime *rt, const char *name, float fallback) {
    char buf[64] = {};
    size_t sz = sizeof(buf) - 1u;
    if (!rt->get_preprocessor_definition(name, buf, &sz)) {
        return fallback;
    }
    buf[std::min(sz, sizeof(buf) - 1u)] = '\0';
    if (buf[0] == '\0') {
        return fallback;
    }
    std::string t = trim_ascii_ws(buf);
    if (t.empty()) {
        return fallback;
    }
    if (t.back() == 'f' || t.back() == 'F') {
        t.pop_back();
        t = trim_ascii_ws(std::move(t));
    }
    float v = 0.0f;
    if (!parse_ascii_float(t, v)) {
        return fallback;
    }
    return v;
}

float clamp_nonzero_scale(float s) {
    if (!std::isfinite(s)) {
        return 1.0f;
    }
    if (std::fabs(s) < 1e-4f) {
        return (s < 0.0f) ? -1e-4f : 1.0f;
    }
    return s;
}

std::filesystem::path get_base_dir() {
    if (has_reshade_host()) {
        size_t len = 0;
        reshade::get_reshade_base_path(nullptr, &len);
        if (len > 1u && len <= kMaxConfigBufferBytes) {
            std::string base(len, '\0');
            size_t read_len = len;
            reshade::get_reshade_base_path(base.data(), &read_len);
            const size_t nul = base.find('\0');
            if (nul != std::string::npos) {
                base.resize(nul);
            }
            if (!base.empty()) {
                return utf8_to_path(base);
            }
        }
    }
    return get_process_exe_path().parent_path();
}

float clamp_finite_float(float val, float fallback, float lo, float hi) {
    if (!std::isfinite(val)) {
        return std::clamp(fallback, lo, hi);
    }
    return std::clamp(val, lo, hi);
}

Settings sanitize_settings(Settings s) {
    const int fmt = std::clamp(static_cast<int>(s.export_format), 0, 6);
    s.export_format = static_cast<ExportFormat>(fmt);

    const int sdr_exp = std::clamp(static_cast<int>(s.sdr_export_format), 0, 6);
    const ExportFormat sdr_fmt_enum = static_cast<ExportFormat>(sdr_exp);
    s.sdr_export_format = is_valid_sdr_export_format(sdr_fmt_enum)
        ? sdr_fmt_enum
        : ExportFormat::PngSdr16;

    s.exr_compression = static_cast<ExrCompression>(std::clamp(static_cast<int>(s.exr_compression), 0, 2));
    s.jxl_quality = static_cast<JxlQuality>(std::clamp(static_cast<int>(s.jxl_quality), 0, 2));
    s.exr_primaries = static_cast<ExrPrimaries>(std::clamp(static_cast<int>(s.exr_primaries), 0, 2));
    s.sdr_copy_format = static_cast<SdrCopyFormat>(std::clamp(static_cast<int>(s.sdr_copy_format), 0, 2));
    s.sdr_copy_depth = static_cast<SdrCopyDepth>(std::clamp(static_cast<int>(s.sdr_copy_depth), 0, 2));

    if (is_forbidden_capture_vk(s.capture_vk)) {
        s.capture_vk = VK_SNAPSHOT;
    }
    s.capture_alt_mode = static_cast<CaptureAltMode>(std::clamp(static_cast<int>(s.capture_alt_mode), 0, 3));
    s.output_dir_utf8 = normalize_output_dir_input(s.output_dir_utf8);

    s.viewfinder_mode = static_cast<ViewfinderMode>(std::clamp(static_cast<int>(s.viewfinder_mode), 0, 3));
    s.tone_curve = static_cast<ToneCurve>(std::clamp(static_cast<int>(s.tone_curve), 0, 2));
    s.exposure_ev = clamp_finite_float(s.exposure_ev, 0.0f, -4.0f, 4.0f);
    s.paper_white_nits = clamp_finite_float(s.paper_white_nits, 203.0f, 80.0f, 400.0f);

    s.swapchain_upgrade = static_cast<SwapchainUpgradeMode>(std::clamp(static_cast<int>(s.swapchain_upgrade), 0, 2));
    s.reported_peak_nits = clamp_finite_float(s.reported_peak_nits, 1000.0f, 400.0f, 10000.0f);
    s.reported_min_nits = clamp_finite_float(s.reported_min_nits, 0.005f, 0.0001f, 0.5f);
    s.reported_max_fall = clamp_finite_float(s.reported_max_fall, 250.0f, 100.0f, s.reported_peak_nits);
    return s;
}

bool early_load_token_matches(
    const std::string &tok,
    const std::string &target_low,
    const std::string &target_stem) {
    const std::string tok_name = path_to_utf8(utf8_to_path(tok).filename());
    if (tok_name.empty()) {
        return false;
    }
    const std::string low = ascii_lower(tok_name);
    const std::string stem = ascii_lower(path_to_utf8(utf8_to_path(tok_name).stem()));
    return low == target_low || (!target_stem.empty() && stem == target_stem);
}

std::wstring to_win32_long_path(const std::filesystem::path &p) {
    std::wstring w = p.lexically_normal().native();
    if (w.size() < 248u || w.starts_with(L"\\\\?\\") || w.starts_with(L"\\\\.\\")) {
        return w;
    }
    if (w.starts_with(L"\\\\")) {
        return L"\\\\?\\UNC\\" + w.substr(2);
    }
    if (p.is_absolute()) {
        return L"\\\\?\\" + w;
    }
    return w;
}

bool is_ini_file_writable(const std::filesystem::path &ini_path) {
    if (ini_path.empty()) {
        return false;
    }
    const std::wstring ini_w = to_win32_long_path(ini_path);
    const DWORD attrs = GetFileAttributesW(ini_w.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 || (attrs & FILE_ATTRIBUTE_READONLY) != 0) {
            return false;
        }
        HANDLE h = CreateFileW(
            ini_w.c_str(),
            FILE_WRITE_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return false;
        }
        CloseHandle(h);
        return true;
    }
    const std::filesystem::path dir = ini_path.parent_path();
    if (dir.empty()) {
        return false;
    }
    const std::filesystem::path probe = dir / (
        L".su_ini_probe_" + std::to_wstring(GetCurrentProcessId()) +
        L"_" + std::to_wstring(GetCurrentThreadId()) + L".tmp");
    const std::wstring probe_w = to_win32_long_path(probe);
    HANDLE h = CreateFileW(
        probe_w.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        CREATE_NEW,
        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(h);
    return true;
}

} // namespace

Settings default_settings() {
    return Settings{};
}

HotSettings get_hot_settings() {
    std::lock_guard<std::mutex> lock(g_settings_mutex);
    return static_cast<const HotSettings &>(g_settings);
}

Settings get_settings_snapshot() {
    std::lock_guard<std::mutex> lock(g_settings_mutex);
    return g_settings;
}

void update_live_settings(const Settings &s) {
    Settings clean = sanitize_settings(s);
    std::lock_guard<std::mutex> lock(g_settings_mutex);
    g_settings = std::move(clean);
    g_loaded_any.store(true, std::memory_order_release);
}

void apply_settings(const Settings &s, reshade::api::effect_runtime *runtime) {
    Settings snap = sanitize_settings(s);
    {
        std::lock_guard<std::mutex> lock(g_settings_mutex);
        g_settings = snap;
        g_loaded_any.store(true, std::memory_order_release);
    }
    write_settings_to_ini(snap, runtime);
}

std::string normalize_output_dir_input(const std::string &raw) {
    const size_t nul = raw.find('\0');
    std::string out = trim_ascii_ws((nul != std::string::npos) ? raw.substr(0, nul) : raw);
    if (out.size() >= 2 && out.front() == '"' && out.back() == '"') {
        out = trim_ascii_ws(out.substr(1, out.size() - 2));
    }
    return out;
}

OutputDirMode classify_output_dir_mode(const Settings &s) {
    const std::string normalized = normalize_output_dir_input(s.output_dir_utf8);
    if (normalized.empty()) {
        return OutputDirMode::Default;
    }
    const std::filesystem::path p = utf8_to_path(normalized);
    return p.is_relative() ? OutputDirMode::CustomRelative : OutputDirMode::CustomAbsolute;
}

std::string get_self_addon_filename() {
    HMODULE self_mod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&get_self_addon_filename),
            &self_mod) ||
        self_mod == nullptr) {
        return "screenshots_unchained.addon64";
    }
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(self_mod, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return "screenshots_unchained.addon64";
        }
        if (len < buf.size() - 1 || buf.size() >= 32768u) {
            buf.resize(len);
            const std::string name = path_to_utf8(std::filesystem::path(buf).filename());
            return name.empty() ? "screenshots_unchained.addon64" : name;
        }
        buf.resize(buf.size() * 2u);
    }
}

bool read_reshade_screenshot_key(reshade::api::effect_runtime *rt, ReShadeKeyBinding &out) {
    out = ReShadeKeyBinding{};
    if (!has_reshade_host()) {
        return false;
    }
    char buf[64] = {};
    size_t sz = sizeof(buf);
    if (!rs_get_value(rt, "INPUT", "KeyScreenshot", buf, &sz)) {
        return false;
    }
    sz = std::min(sz, sizeof(buf));
    return parse_reshade_key_binding(buf, sz, out);
}

bool read_reshade_overlay_key(reshade::api::effect_runtime *rt, ReShadeKeyBinding &out, bool &out_force_modifiers) {
    out = ReShadeKeyBinding{};
    out_force_modifiers = true;
    if (!has_reshade_host()) {
        return false;
    }
    bool force_mods = true;
    if (read_bool_from_section(rt, "INPUT", "ForceShortcutModifiers", force_mods)) {
        out_force_modifiers = force_mods;
    }
    char buf[64] = {};
    size_t sz = sizeof(buf);
    if (!rs_get_value(rt, "INPUT", "KeyOverlay", buf, &sz)) {
        out = ReShadeKeyBinding{VK_HOME, false, false, false};
        return true;
    }
    sz = std::min(sz, sizeof(buf));
    bool all_ws = true;
    for (size_t i = 0; i < sz; ++i) {
        const unsigned char c = static_cast<unsigned char>(buf[i]);
        if (c != '\0' && c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            all_ws = false;
            break;
        }
    }
    if (all_ws) {
        out = ReShadeKeyBinding{VK_HOME, false, false, false};
        return true;
    }
    ReShadeKeyBinding parsed{};
    if (parse_reshade_key_binding(buf, sz, parsed)) {
        out = parsed;
        return true;
    }
    return false;
}

DepthLinearizationParams read_reshade_depth_params(reshade::api::effect_runtime *rt) {
    DepthLinearizationParams p;
    if (!has_reshade_host() || rt == nullptr) {
        return p;
    }
    p.upside_down = read_depth_preproc_bool(rt, "RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN", false);
    p.reversed = read_depth_preproc_bool(rt, "RESHADE_DEPTH_INPUT_IS_REVERSED", true);
    p.mirrored = read_depth_preproc_bool(rt, "RESHADE_DEPTH_INPUT_IS_MIRRORED", false);
    p.logarithmic = read_depth_preproc_bool(rt, "RESHADE_DEPTH_INPUT_IS_LOGARITHMIC", false);
    const float mult = read_depth_preproc_float(rt, "RESHADE_DEPTH_MULTIPLIER", 1.0f);
    p.multiplier = (std::isfinite(mult) && mult >= 0.0f) ? mult : 1.0f;
    const float far_p = read_depth_preproc_float(rt, "RESHADE_DEPTH_LINEARIZATION_FAR_PLANE", 1000.0f);
    p.far_plane = std::isfinite(far_p) ? std::max(far_p, 1.0f) : 1000.0f;
    p.x_scale = clamp_nonzero_scale(read_depth_preproc_float(rt, "RESHADE_DEPTH_INPUT_X_SCALE", 1.0f));
    p.y_scale = clamp_nonzero_scale(read_depth_preproc_float(rt, "RESHADE_DEPTH_INPUT_Y_SCALE", 1.0f));
    p.x_offset = read_depth_preproc_float(rt, "RESHADE_DEPTH_INPUT_X_OFFSET", 0.0f);
    p.y_offset = read_depth_preproc_float(rt, "RESHADE_DEPTH_INPUT_Y_OFFSET", 0.0f);
    p.x_pixel_offset = read_depth_preproc_float(rt, "RESHADE_DEPTH_INPUT_X_PIXEL_OFFSET", 0.0f);
    p.y_pixel_offset = read_depth_preproc_float(rt, "RESHADE_DEPTH_INPUT_Y_PIXEL_OFFSET", 0.0f);
    return p;
}

std::filesystem::path get_process_exe_path() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() - 1) {
            buf.resize(len);
            return std::filesystem::path(buf);
        }
        if (buf.size() >= 32768u) {
            buf.resize(len);
            return std::filesystem::path(buf);
        }
        buf.resize(buf.size() * 2u);
    }
}

std::filesystem::path resolve_output_dir(const Settings &s) {
    const std::string normalized = normalize_output_dir_input(s.output_dir_utf8);
    if (!normalized.empty()) {
        std::filesystem::path p = utf8_to_path(normalized);
        if (p.is_relative()) {
            return get_base_dir() / p;
        }
        return p;
    }
    return get_base_dir() / L"Screenshots Unchained";
}

void load_settings(reshade::api::effect_runtime *rt) {
    Settings s = default_settings();

    int cfg_ver = 0;
    read_int(rt, "ConfigVersion", cfg_ver, 0, 100);

    int fmt = static_cast<int>(s.export_format);
    read_int(rt, "ExportFormat", fmt, 0, 6);
    s.export_format = static_cast<ExportFormat>(fmt);

    int sdr_exp = static_cast<int>(s.sdr_export_format);
    read_int(rt, "SdrExportFormat", sdr_exp, 0, 6);
    if (is_valid_sdr_export_format(static_cast<ExportFormat>(sdr_exp))) {
        s.sdr_export_format = static_cast<ExportFormat>(sdr_exp);
    }

    int comp = static_cast<int>(s.exr_compression);
    read_int(rt, "ExrCompression", comp, 0, 2);
    s.exr_compression = static_cast<ExrCompression>(comp);

    int jxl_q = static_cast<int>(s.jxl_quality);
    read_int(rt, "JxlQuality", jxl_q, 0, 2);
    s.jxl_quality = static_cast<JxlQuality>(jxl_q);

    int prim = static_cast<int>(s.exr_primaries);
    read_int(rt, "ExrPrimaries", prim, 0, 2);
    s.exr_primaries = static_cast<ExrPrimaries>(prim);
    read_bool(rt, "IncludeDepth", s.include_depth);

    const bool has_sdr_copy_auto = read_bool(rt, "SdrCopyAuto", s.sdr_copy_auto);
    int sdr_fmt = static_cast<int>(s.sdr_copy_format);
    if (read_int(rt, "SdrCopyFormat", sdr_fmt, 0, 2)) {
        s.sdr_copy_format = static_cast<SdrCopyFormat>(sdr_fmt);
        if (!has_sdr_copy_auto) {
            s.sdr_copy_auto = false;
        }
    }

    int sdr_dep = static_cast<int>(s.sdr_copy_depth);
    read_int(rt, "SdrCopyDepth", sdr_dep, 0, 2);
    s.sdr_copy_depth = static_cast<SdrCopyDepth>(sdr_dep);

    int cap_vk = s.capture_vk;
    if (read_int(rt, "CaptureKey", cap_vk, std::numeric_limits<int>::min(), std::numeric_limits<int>::max())) {
        s.capture_vk = is_forbidden_capture_vk(cap_vk) ? VK_SNAPSHOT : cap_vk;
    }
    read_bool(rt, "CaptureCtrl", s.capture_ctrl);
    read_bool(rt, "CaptureShift", s.capture_shift);

    int alt_mode = static_cast<int>(s.capture_alt_mode);
    if (read_int(rt, "CaptureAltMode", alt_mode, 0, 3)) {
        s.capture_alt_mode = static_cast<CaptureAltMode>(alt_mode);
    }

    std::string dir_raw;
    if (rs_get_string_buffer(rt, kConfigSection, "OutputDir", dir_raw) && !dir_raw.empty()) {
        // ReShade splits INI values on commas into NUL-delimited tokens; rejoin before normalizing.
        while (!dir_raw.empty() && dir_raw.back() == '\0') {
            dir_raw.pop_back();
        }
        std::replace(dir_raw.begin(), dir_raw.end(), '\0', ',');
        s.output_dir_utf8 = normalize_output_dir_input(dir_raw);
    }

    int curve = static_cast<int>(s.tone_curve);
    read_int(rt, "ToneCurve", curve, 0, 2);
    s.tone_curve = static_cast<ToneCurve>(curve);

    read_float(rt, "ExposureEV", s.exposure_ev, -4.0f, 4.0f);
    read_float(rt, "ReferenceWhiteNits", s.paper_white_nits, 80.0f, 400.0f);

    int upg = static_cast<int>(s.swapchain_upgrade);
    read_int(rt, "SwapchainUpgrade", upg, 0, 2);
    s.swapchain_upgrade = static_cast<SwapchainUpgradeMode>(upg);

    read_bool(rt, "BorderlessFullscreen", s.borderless_fullscreen);
    read_float(rt, "ReportedPeakNits", s.reported_peak_nits, 400.0f, 10000.0f);
    read_float(rt, "ReportedMinNits", s.reported_min_nits, 0.0001f, 0.5f);
    read_float(rt, "ReportedMaxFall", s.reported_max_fall, 100.0f, s.reported_peak_nits);
    read_bool(rt, "EarlyLoadOptOut", s.early_load_opt_out);

    read_bool(rt, "SpoofDXGI", s.spoof_dxgi);
    read_bool(rt, "SpoofNVAPI", s.spoof_nvapi);
    read_bool(rt, "HideNVAPI", s.hide_nvapi);
    read_bool(rt, "SyncReshadeScreenshot", s.sync_reshade_screenshot);
    read_bool(rt, "SeparateWindow", s.separate_window);
    read_bool(rt, "DebugBypassViewfinder", s.debug_bypass_viewfinder);

    s = sanitize_settings(std::move(s));

    {
        std::lock_guard<std::mutex> lock(g_settings_mutex);
        if (rt == nullptr && g_loaded_from_runtime) {
            return;
        }
        g_settings = std::move(s);
        if (rt != nullptr) {
            g_loaded_from_runtime = true;
        }
        g_loaded_any.store(true, std::memory_order_release);
    }
    if (rt != nullptr && cfg_ver < kCurrentConfigVersion) {
        write_settings_to_ini(get_settings_snapshot(), rt);
    }
}

void ensure_settings_loaded(reshade::api::effect_runtime *rt) {
    if (rt == nullptr && g_loaded_any.load(std::memory_order_acquire)) {
        return;
    }
    load_settings(rt);
}

void reset_settings(reshade::api::effect_runtime *rt) {
    apply_settings(default_settings(), rt);
}

bool parse_reshade_key_binding(const char *buf, size_t len, ReShadeKeyBinding &out) {
    out = ReShadeKeyBinding{};
    if (buf == nullptr || len == 0) {
        return false;
    }
    int vals[4] = {};
    int count = 0;
    size_t pos = 0;
    while (pos < len && count < 4) {
        size_t end = pos;
        while (end < len && buf[end] != '\0' && buf[end] != ',') {
            ++end;
        }
        const std::string tok = trim_ascii_ws(std::string(buf + pos, end - pos));
        if (tok.empty()) {
            if (count == 0) {
                return false;
            }
            vals[count++] = 0;
        } else {
            errno = 0;
            char *endptr = nullptr;
            const long v = std::strtol(tok.c_str(), &endptr, 10);
            if (errno == ERANGE ||
                endptr != tok.c_str() + tok.size() ||
                v < std::numeric_limits<int>::min() ||
                v > std::numeric_limits<int>::max()) {
                return false;
            }
            vals[count++] = static_cast<int>(v);
        }
        pos = (end < len) ? (end + 1) : len;
    }
    if (count < 1 || vals[0] <= 0 || vals[0] > 0xFF) {
        return false;
    }
    out.vk = static_cast<uint32_t>(vals[0]);
    out.ctrl = (count > 1 && vals[1] != 0);
    out.shift = (count > 2 && vals[2] != 0);
    out.alt = (count > 3 && vals[3] != 0);
    return true;
}

bool is_addon_listed_in_early_load_array(const char *buf, size_t len, const std::string &addon_filename) {
    const std::string trimmed = trim_ascii_ws(addon_filename);
    if (trimmed.empty() || buf == nullptr || len == 0) {
        return false;
    }
    const std::string target_name = path_to_utf8(utf8_to_path(trimmed).filename());
    if (target_name.empty()) {
        return false;
    }
    const std::string target_low = ascii_lower(target_name);
    const std::string target_stem = ascii_lower(path_to_utf8(utf8_to_path(target_name).stem()));

    for (const std::string &tok : split_null_delimited_array(buf, len)) {
        if (early_load_token_matches(tok, target_low, target_stem)) {
            return true;
        }
    }
    return false;
}

std::string pack_reshade_config_array(const std::vector<std::string> &items) {
    std::string packed;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) {
            packed.push_back('\0');
        }
        packed += items[i];
    }
    return packed;
}

bool is_addon_listed_in_early_load_ini(const std::string &addon_filename) {
    if (!has_reshade_host() || addon_filename.empty()) {
        return false;
    }
    std::string list;
    if (!rs_get_string_buffer(nullptr, "ADDON", "LoadFromDllMain", list)) {
        return false;
    }
    return is_addon_listed_in_early_load_array(list.data(), list.size(), addon_filename);
}

bool ensure_early_load_configured(const std::string &addon_filename, bool enable) {
    const std::string trimmed = trim_ascii_ws(addon_filename);
    if (!has_reshade_host() || trimmed.empty()) {
        return false;
    }
    std::string list;
    const bool has_existing = rs_get_string_buffer(nullptr, "ADDON", "LoadFromDllMain", list);

    const std::string target_name = path_to_utf8(utf8_to_path(trimmed).filename());
    if (target_name.empty()) {
        return false;
    }
    const std::string target_low = ascii_lower(target_name);
    const std::string target_stem = ascii_lower(path_to_utf8(utf8_to_path(target_name).stem()));

    std::vector<std::string> items;
    bool present = false;
    bool had_embedded_comma = false;
    bool had_duplicate_target = false;
    bool kept_target = false;
    if (has_existing) {
        for (const std::string &elem : split_null_delimited_array(list.data(), list.size())) {
            if (elem.find(',') != std::string::npos) {
                had_embedded_comma = true;
            }
            size_t start = 0;
            while (start <= elem.size()) {
                const size_t comma = elem.find(',', start);
                const size_t end = (comma == std::string::npos) ? elem.size() : comma;
                const std::string tok = trim_ascii_ws(elem.substr(start, end - start));
                if (!tok.empty()) {
                    if (early_load_token_matches(tok, target_low, target_stem)) {
                        if (present) {
                            had_duplicate_target = true;
                        }
                        present = true;
                        if (enable && !kept_target) {
                            items.push_back(tok);
                            kept_target = true;
                        }
                    } else {
                        items.push_back(tok);
                    }
                }
                if (comma == std::string::npos) {
                    break;
                }
                start = comma + 1;
            }
        }
    }

    if ((enable && present && !had_embedded_comma && !had_duplicate_target) ||
        (!enable && !present && !had_embedded_comma)) {
        g_early_load_auto_configured.store(present && !had_embedded_comma, std::memory_order_release);
        return false;
    }

    // Skip rs_set_array when ReShade.ini is read-only so in-memory state matches disk.
    if (!is_ini_file_writable(get_base_dir() / L"ReShade.ini")) {
        g_early_load_auto_configured.store(present && !had_embedded_comma, std::memory_order_release);
        return false;
    }

    if (enable && !present) {
        items.push_back(target_name);
    }

    const std::string packed = pack_reshade_config_array(items);
    rs_set_array(nullptr, "ADDON", "LoadFromDllMain", packed.data(), packed.size());

    const bool listed_now = is_addon_listed_in_early_load_ini(target_name);
    g_early_load_auto_configured.store(listed_now, std::memory_order_release);
    return enable ? listed_now : !listed_now;
}

bool is_forbidden_capture_vk(int vk) noexcept {
    if (vk <= 0x07 || vk >= 0xFF) {
        return true;
    }
    if (vk >= 0x15 && vk <= 0x1F) {
        return true;
    }
    if (vk >= 0xF6 && vk <= 0xFE) {
        return true;
    }
    switch (vk) {
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
    case VK_LWIN:
    case VK_RWIN:
    case VK_APPS:
    case VK_SLEEP:
    case VK_PROCESSKEY:
    case VK_PACKET:
        return true;
    default:
        return false;
    }
}

bool is_early_load_auto_configured() {
    return g_early_load_auto_configured.load(std::memory_order_acquire);
}

} // namespace su
