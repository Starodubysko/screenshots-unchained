#include "encoders.hpp"
#include "color_math.hpp"
#include "su_version.h"

#include <miniz.h>
#include <jxl/encode.h>
#include <jxl/cms.h>

#define TINYEXR_USE_MINIZ 1
#define TINYEXR_USE_PIZ 1
#define TINYEXR_IMPLEMENTATION
#include <tinyexr.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <new>
#include <thread>
#include <unordered_set>
#include <vector>

namespace su {

namespace {

template <typename Fn>
void parallel_for_rows(uint32_t height, uint32_t max_threads, Fn &&fn) {
    const unsigned hw = std::thread::hardware_concurrency();
    const uint32_t cap = std::max<uint32_t>(1u, max_threads);
    const uint32_t threads = (height >= 128 && hw > 1) ? std::min<uint32_t>(hw, cap) : 1u;
    if (threads <= 1) {
        fn(0u, 0u, height);
        return;
    }
    std::vector<std::thread> workers;
    workers.reserve(threads - 1);
    std::mutex err_mutex;
    std::exception_ptr first_err;
    auto capture_err = [&] {
        std::lock_guard<std::mutex> lock(err_mutex);
        if (!first_err) {
            first_err = std::current_exception();
        }
    };

    const uint32_t chunk = (height / threads) + ((height % threads != 0u) ? 1u : 0u);
    bool spawn_failed = false;
    try {
        for (uint32_t tid = 1; tid < threads; ++tid) {
            const uint32_t y0 = tid * chunk;
            if (y0 >= height) {
                break;
            }
            const uint32_t y1 = std::min(height, y0 + chunk);
            workers.emplace_back([&, tid, y0, y1] {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                try {
                    fn(tid, y0, y1);
                } catch (...) {
                    capture_err();
                }
            });
        }
    } catch (...) {
        spawn_failed = true;
        capture_err();
    }

    if (!spawn_failed) {
        try {
            fn(0u, 0u, std::min(height, chunk));
        } catch (...) {
            capture_err();
        }
    }
    for (auto &w : workers) {
        if (w.joinable()) {
            w.join();
        }
    }
    if (first_err) {
        std::rethrow_exception(first_err);
    }
}

struct BelowNormalJxlPool {
    explicit BelowNormalJxlPool(size_t max_threads) {
        const size_t hw = std::max<size_t>(1u, std::thread::hardware_concurrency());
        const size_t total = std::clamp<size_t>(max_threads, 1u, hw);
        if (total <= 1u) {
            return;
        }
        workers_.reserve(total - 1u);
        try {
            for (size_t i = 1u; i < total; ++i) {
                workers_.emplace_back([this, i] { worker_main(i); });
            }
        } catch (...) {
            shutdown();
            throw;
        }
    }

    ~BelowNormalJxlPool() {
        shutdown();
    }

    BelowNormalJxlPool(const BelowNormalJxlPool &) = delete;
    BelowNormalJxlPool &operator=(const BelowNormalJxlPool &) = delete;

    static JxlParallelRetCode run(
        void *runner_opaque,
        void *jpegxl_opaque,
        JxlParallelRunInit init,
        JxlParallelRunFunction func,
        uint32_t start_range,
        uint32_t end_range) {
        auto *pool = static_cast<BelowNormalJxlPool *>(runner_opaque);
        if (pool == nullptr || pool->workers_.empty() ||
            end_range <= start_range || (end_range - start_range) <= 1u) {
            const JxlParallelRetCode rc = init(jpegxl_opaque, 1u);
            if (rc != JXL_PARALLEL_RET_SUCCESS) {
                return rc;
            }
            try {
                for (uint32_t i = start_range; i < end_range; ++i) {
                    func(jpegxl_opaque, i, 0u);
                }
            } catch (...) {
                return JXL_PARALLEL_RET_RUNNER_ERROR;
            }
            return JXL_PARALLEL_RET_SUCCESS;
        }

        const size_t total_threads = 1u + pool->workers_.size();
        const JxlParallelRetCode rc = init(jpegxl_opaque, total_threads);
        if (rc != JXL_PARALLEL_RET_SUCCESS) {
            return rc;
        }

        {
            std::lock_guard<std::mutex> lock(pool->mutex_);
            pool->cur_opaque_ = jpegxl_opaque;
            pool->cur_func_ = func;
            pool->cur_end_ = end_range;
            pool->cur_next_.store(start_range, std::memory_order_release);
            pool->worker_failed_.store(false, std::memory_order_release);
            pool->workers_remaining_ = pool->workers_.size();
            ++pool->generation_;
        }
        pool->cv_.notify_all();

        {
            // Wait for all workers before unwinding or checking worker_failed_ so JxlEncoder outlives every callback.
            struct DoneWaitGuard {
                BelowNormalJxlPool *owner;
                ~DoneWaitGuard() {
                    std::unique_lock<std::mutex> lock(owner->mutex_);
                    owner->done_cv_.wait(lock, [this] { return owner->workers_remaining_ == 0u; });
                }
            } wait_guard{pool};

            try {
                for (;;) {
                    if (pool->worker_failed_.load(std::memory_order_relaxed)) {
                        break;
                    }
                    const uint32_t idx = pool->cur_next_.fetch_add(1u, std::memory_order_relaxed);
                    if (idx >= end_range) {
                        break;
                    }
                    func(jpegxl_opaque, idx, 0u);
                }
            } catch (...) {
                pool->worker_failed_.store(true, std::memory_order_release);
            }
        }

        return pool->worker_failed_.load(std::memory_order_acquire)
            ? JXL_PARALLEL_RET_RUNNER_ERROR
            : JXL_PARALLEL_RET_SUCCESS;
    }

private:
    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            ++generation_;
        }
        cv_.notify_all();
        for (auto &w : workers_) {
            if (w.joinable()) {
                w.join();
            }
        }
        workers_.clear();
    }

    void worker_main(size_t tid) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        uint64_t seen_gen = 0;
        for (;;) {
            void *opaque = nullptr;
            JxlParallelRunFunction fn = nullptr;
            uint32_t end = 0;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this, &seen_gen] {
                    return stop_ || generation_ != seen_gen;
                });
                if (stop_) {
                    return;
                }
                seen_gen = generation_;
                opaque = cur_opaque_;
                fn = cur_func_;
                end = cur_end_;
            }

            if (fn != nullptr) {
                try {
                    for (;;) {
                        if (worker_failed_.load(std::memory_order_relaxed)) {
                            break;
                        }
                        const uint32_t idx = cur_next_.fetch_add(1u, std::memory_order_relaxed);
                        if (idx >= end) {
                            break;
                        }
                        fn(opaque, idx, tid);
                    }
                } catch (...) {
                    worker_failed_.store(true, std::memory_order_release);
                }
            }

            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (workers_remaining_ > 0u && --workers_remaining_ == 0u) {
                    done_cv_.notify_one();
                }
            }
        }
    }

    std::vector<std::thread> workers_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    bool stop_ = false;
    uint64_t generation_ = 0;
    size_t workers_remaining_ = 0;
    void *cur_opaque_ = nullptr;
    JxlParallelRunFunction cur_func_ = nullptr;
    uint32_t cur_end_ = 0;
    std::atomic<uint32_t> cur_next_{0};
    std::atomic<bool> worker_failed_{false};
};

std::filesystem::path companion_sdr_path(const std::filesystem::path &hdr_path, SdrCopyFormat fmt) {
    const std::wstring stem = hdr_path.stem().wstring();
    std::wstring sdr_stem;
    if (stem.size() >= 4 && stem.compare(stem.size() - 4, 4, L"_hdr") == 0) {
        sdr_stem = stem.substr(0, stem.size() - 4) + L"_sdr";
    } else {
        sdr_stem = stem + L"_sdr";
    }
    const wchar_t *ext = (fmt == SdrCopyFormat::Jxl) ? L".jxl" : L".png";
    return hdr_path.parent_path() / (sdr_stem + ext);
}

std::filesystem::path companion_depth_path(const std::filesystem::path &primary_path) {
    const std::wstring stem = primary_path.stem().wstring();
    std::wstring depth_stem;
    if (stem.size() >= 4 &&
        (stem.compare(stem.size() - 4, 4, L"_hdr") == 0 ||
         stem.compare(stem.size() - 4, 4, L"_sdr") == 0)) {
        depth_stem = stem.substr(0, stem.size() - 4) + L"_depth";
    } else {
        depth_stem = stem + L"_depth";
    }
    return primary_path.parent_path() / (depth_stem + L".png");
}

struct EncodeIoDetail {
    EncodeErrorStage stage = EncodeErrorStage::None;
    uint32_t os_error = 0;
    uint32_t start_suffix = 0;
    std::filesystem::path final_path;
};

// Win32 file APIs cap non-prefixed paths at MAX_PATH (260) unless extended-length prefixed.
std::wstring to_win32_io_path(const std::filesystem::path &path) {
    const std::wstring &raw = path.native();
    if (raw.empty() || raw.rfind(L"\\\\?\\", 0) == 0 || raw.rfind(L"\\\\.\\", 0) == 0) {
        return raw;
    }
    DWORD needed = GetFullPathNameW(raw.c_str(), 0, nullptr, nullptr);
    if (needed == 0) {
        return raw;
    }
    std::wstring full(needed, L'\0');
    const DWORD written = GetFullPathNameW(raw.c_str(), needed, full.data(), nullptr);
    if (written == 0 || written >= needed) {
        return raw;
    }
    full.resize(written);
    if (full.size() < 248u || full.rfind(L"\\\\?\\", 0) == 0 || full.rfind(L"\\\\.\\", 0) == 0) {
        return raw;
    }
    if (full.size() >= 2u && full[0] == L'\\' && full[1] == L'\\') {
        return L"\\\\?\\UNC\\" + full.substr(2);
    }
    if (full.size() >= 2u && full[1] == L':') {
        return L"\\\\?\\" + full;
    }
    return raw;
}

std::filesystem::path make_temp_path(const std::filesystem::path &target) {
    static std::atomic<uint64_t> counter{0};
    const uint64_t id = counter.fetch_add(1u, std::memory_order_relaxed);
    std::filesystem::path tmp = target;
    tmp += L"." + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(id) + L".tmp";
    return tmp;
}

std::filesystem::path append_collision_suffix(const std::filesystem::path &path, uint32_t suffix) {
    if (suffix == 0u || path.empty()) {
        return path;
    }
    return path.parent_path() / (path.stem().wstring() + L"_" + std::to_wstring(suffix) + path.extension().wstring());
}

std::wstring normalize_reservation_key(const std::filesystem::path &path) {
    std::wstring key = to_win32_io_path(path);
    for (wchar_t &ch : key) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return key;
}

bool exists_as_regular_file(const std::filesystem::path &path) {
    const DWORD attrs = GetFileAttributesW(to_win32_io_path(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::mutex g_reserved_paths_mutex;
std::unordered_set<std::wstring> g_reserved_paths;

struct CaptureGroupReservation {
    std::vector<std::wstring> keys;
    uint32_t suffix = 0;
    ~CaptureGroupReservation() {
        if (keys.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(g_reserved_paths_mutex);
        for (const auto &k : keys) {
            g_reserved_paths.erase(k);
        }
    }
};

CaptureGroupReservation reserve_capture_group_suffix(
    const std::filesystem::path &primary,
    const std::filesystem::path &sdr,
    const std::filesystem::path &depth) {
    CaptureGroupReservation res;
    const std::filesystem::path targets[3] = {primary, sdr, depth};
    std::lock_guard<std::mutex> lock(g_reserved_paths_mutex);
    for (uint32_t suffix = 0u; suffix <= 999u; ++suffix) {
        bool occupied = false;
        std::vector<std::wstring> cand_keys;
        cand_keys.reserve(3);
        for (const auto &t : targets) {
            if (t.empty()) {
                continue;
            }
            const std::filesystem::path cand = append_collision_suffix(t, suffix);
            std::wstring key = normalize_reservation_key(cand);
            if (g_reserved_paths.count(key) != 0 || exists_as_regular_file(cand)) {
                occupied = true;
                break;
            }
            cand_keys.push_back(std::move(key));
        }
        if (!occupied) {
            res.suffix = suffix;
            for (auto &k : cand_keys) {
                g_reserved_paths.insert(k);
                res.keys.push_back(std::move(k));
            }
            return res;
        }
    }
    return res;
}

bool atomic_rename(
    const std::filesystem::path &tmp,
    const std::filesystem::path &dst,
    EncodeIoDetail &io,
    std::string &error) {
    const std::wstring tmp_w = to_win32_io_path(tmp);
    const std::filesystem::path initial_dst = append_collision_suffix(dst, io.start_suffix);
    const std::wstring initial_w = to_win32_io_path(initial_dst);
    if (MoveFileExW(tmp_w.c_str(), initial_w.c_str(), 0) != 0) {
        io.final_path = initial_dst;
        return true;
    }
    DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) {
        const DWORD dst_attrs = GetFileAttributesW(initial_w.c_str());
        if (dst_attrs != INVALID_FILE_ATTRIBUTES && (dst_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            for (uint32_t suffix = io.start_suffix + 1u; suffix <= 999u; ++suffix) {
                std::filesystem::path candidate = append_collision_suffix(dst, suffix);
                const std::wstring cand_w = to_win32_io_path(candidate);
                if (MoveFileExW(tmp_w.c_str(), cand_w.c_str(), 0) != 0) {
                    io.final_path = std::move(candidate);
                    return true;
                }
                err = GetLastError();
                if (err != ERROR_ALREADY_EXISTS && err != ERROR_FILE_EXISTS) {
                    break;
                }
            }
        }
    }
    io.stage = EncodeErrorStage::AtomicRename;
    io.os_error = static_cast<uint32_t>(err);
    error = "could not finalize output file (error " + std::to_string(err) + ")";
    DeleteFileW(tmp_w.c_str());
    return false;
}

bool write_bytes_atomic(
    const std::filesystem::path &path,
    const uint8_t *data,
    size_t size,
    EncodeIoDetail &io,
    std::string &error) {
    if (path.empty() || path.filename().empty()) {
        io.stage = EncodeErrorStage::InvalidInput;
        error = "empty output path";
        return false;
    }
    std::error_code ec;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(std::filesystem::path(to_win32_io_path(path.parent_path())), ec);
    }
    const std::filesystem::path tmp = make_temp_path(path);
    const std::wstring tmp_w = to_win32_io_path(tmp);

    HANDLE h = CreateFileW(
        tmp_w.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        io.stage = EncodeErrorStage::TempFileOpen;
        io.os_error = static_cast<uint32_t>(GetLastError());
        error = "could not write to Output Folder (check folder permissions or path)";
        return false;
    }

    constexpr size_t kMaxWriteChunk = 64u * 1024u * 1024u;
    size_t off = 0;
    bool write_ok = true;
    DWORD write_err = 0;
    while (off < size) {
        const DWORD chunk = static_cast<DWORD>(std::min(kMaxWriteChunk, size - off));
        DWORD wrote = 0;
        if (!WriteFile(h, data + off, chunk, &wrote, nullptr) || wrote == 0) {
            write_err = GetLastError();
            write_ok = false;
            break;
        }
        off += wrote;
    }
    const BOOL closed = CloseHandle(h);
    if (!write_ok || !closed) {
        if (write_err == 0) {
            write_err = GetLastError();
        }
        DeleteFileW(tmp_w.c_str());
        io.stage = EncodeErrorStage::FileWrite;
        io.os_error = static_cast<uint32_t>(write_err);
        error = "file write incomplete (check free disk space)";
        return false;
    }
    return atomic_rename(tmp, path, io, error);
}

void write_be32(std::vector<uint8_t> &buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void write_le16(uint8_t *dst, uint16_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void write_be16(uint8_t *dst, uint16_t v) {
    dst[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[1] = static_cast<uint8_t>(v & 0xFFu);
}

void write_be32_at(uint8_t *dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[3] = static_cast<uint8_t>(v & 0xFFu);
}

void append_png_chunk(std::vector<uint8_t> &png, const char type[4], const uint8_t *data, size_t len) {
    write_be32(png, static_cast<uint32_t>(len));
    const size_t type_pos = png.size();
    png.insert(png.end(), type, type + 4);
    if (data != nullptr && len > 0) {
        png.insert(png.end(), data, data + len);
    }
    const uint32_t crc = static_cast<uint32_t>(
        mz_crc32(MZ_CRC32_INIT, png.data() + type_pos, static_cast<mz_ulong>(len + 4)));
    write_be32(png, crc);
}

uint8_t paeth(uint8_t a, uint8_t b, uint8_t c) {
    const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
    const int pa = std::abs(p - static_cast<int>(a));
    const int pb = std::abs(p - static_cast<int>(b));
    const int pc = std::abs(p - static_cast<int>(c));
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

bool compress_png_scanlines(
    uint32_t width,
    uint32_t height,
    uint32_t bpp,
    const uint8_t *rgb_data,
    std::vector<uint8_t> &out_zlib,
    std::string &error,
    uint32_t max_threads = 8u) {
    if (static_cast<size_t>(width) > (std::numeric_limits<size_t>::max() - 1u) / bpp) {
        error = "PNG dimensions overflow";
        return false;
    }
    const size_t row_bytes = static_cast<size_t>(width) * bpp;
    const size_t filtered_stride = row_bytes + 1;
    if (height > std::numeric_limits<size_t>::max() / filtered_stride) {
        error = "PNG dimensions overflow";
        return false;
    }
    const size_t filtered_total = filtered_stride * height;
    const uint64_t max_mz = static_cast<uint64_t>(std::numeric_limits<mz_ulong>::max());
    if (static_cast<uint64_t>(filtered_total) > max_mz) {
        error = "PNG stream exceeds 32-bit zlib buffer limit";
        return false;
    }
    const uint64_t deflate_bound64 =
        128ull + static_cast<uint64_t>(filtered_total) +
        ((static_cast<uint64_t>(filtered_total) / (31ull * 1024ull)) + 1ull) * 5ull;
    if (deflate_bound64 > max_mz) {
        error = "PNG stream exceeds 32-bit zlib buffer limit";
        return false;
    }
    const mz_ulong raw_bound = mz_compressBound(static_cast<mz_ulong>(filtered_total));
    const mz_ulong bound_cap = static_cast<mz_ulong>(
        std::max<uint64_t>(deflate_bound64, static_cast<uint64_t>(raw_bound)));

    std::vector<uint8_t> filtered(filtered_total);

    parallel_for_rows(height, max_threads, [&](uint32_t, uint32_t y0, uint32_t y1) {
        std::vector<uint8_t> cand_sub(row_bytes);
        std::vector<uint8_t> cand_up(row_bytes);
        std::vector<uint8_t> cand_paeth(row_bytes);

        for (uint32_t y = y0; y < y1; ++y) {
            const uint8_t *cur = rgb_data + static_cast<size_t>(y) * row_bytes;
            const uint8_t *prev = (y > 0) ? (cur - row_bytes) : nullptr;
            uint8_t *dst = filtered.data() + static_cast<size_t>(y) * filtered_stride;

            uint64_t sad_sub = 0;
            uint64_t sad_up = 0;
            uint64_t sad_paeth = 0;

            for (size_t i = 0; i < row_bytes; ++i) {
                const uint8_t a = (i >= bpp) ? cur[i - bpp] : 0;
                const uint8_t b = prev ? prev[i] : 0;
                const uint8_t c = (prev && i >= bpp) ? prev[i - bpp] : 0;

                const uint8_t fs = static_cast<uint8_t>(cur[i] - a);
                const uint8_t fu = static_cast<uint8_t>(cur[i] - b);
                const uint8_t fp = static_cast<uint8_t>(cur[i] - paeth(a, b, c));

                cand_sub[i] = fs;
                cand_up[i] = fu;
                cand_paeth[i] = fp;

                sad_sub += static_cast<uint64_t>(std::abs(static_cast<int8_t>(fs)));
                sad_up += static_cast<uint64_t>(std::abs(static_cast<int8_t>(fu)));
                sad_paeth += static_cast<uint64_t>(std::abs(static_cast<int8_t>(fp)));
            }

            if (sad_paeth <= sad_sub && sad_paeth <= sad_up) {
                dst[0] = 4;
                std::memcpy(dst + 1, cand_paeth.data(), row_bytes);
            } else if (sad_sub <= sad_up) {
                dst[0] = 1;
                std::memcpy(dst + 1, cand_sub.data(), row_bytes);
            } else {
                dst[0] = 2;
                std::memcpy(dst + 1, cand_up.data(), row_bytes);
            }
        }
    });

    mz_ulong bound = bound_cap;
    out_zlib.resize(bound);
    const int zres = mz_compress2(
        out_zlib.data(),
        &bound,
        filtered.data(),
        static_cast<mz_ulong>(filtered.size()),
        2);
    if (zres != MZ_OK) {
        error = "zlib compression failed (" + std::to_string(zres) + ")";
        return false;
    }
    out_zlib.resize(bound);
    return true;
}

float triangular_dither(uint32_t x, uint32_t y, uint32_t c, const uint8_t *blue_noise_rgba) {
    float u = 0.5f;
    if (blue_noise_rgba != nullptr) {
        // Tile slice 0 (top-left 64x64 of 512x256 atlas) to match GPU triangular blue-noise dither.
        const uint32_t bx = x & 63u;
        const uint32_t by = y & 63u;
        const size_t idx = (static_cast<size_t>(by) * 512u + bx) * 4u;
        u = (static_cast<float>(blue_noise_rgba[idx + (c % 3u)]) + 0.5f) / 256.0f;
    } else {
        uint32_t h = (x * 1664525u + y * 1013904223u + c * 747796405u);
        h ^= h >> 16;
        h *= 2246822519u;
        h ^= h >> 13;
        h *= 3266489917u;
        u = static_cast<float>((h >> 8) & 0xFFFFu) / 65536.0f;
    }
    return color::reshape_uniform_to_triangle(u);
}

color::float3 decode_pixel_to_bt709_nits(const RawCaptureData &raw, size_t idx) {
    using namespace color;
    const uint8_t *ptr = raw.pixels.data() + idx * raw.pixel_stride;

    switch (raw.dxgi_format) {
    case 10: { // DXGI_FORMAT_R16G16B16A16_FLOAT
        uint16_t p[3] = {};
        std::memcpy(p, ptr, sizeof(p));
        const float3 v = {
            sanitize_finite(half_to_float(p[0])),
            sanitize_finite(half_to_float(p[1])),
            sanitize_finite(half_to_float(p[2]))};
        if (raw.color_kind == SourceColorKind::ScRgb) {
            return v * kScRgbUnitNits;
        }
        if (raw.color_kind == SourceColorKind::Hdr10Pq) {
            return bt2020_to_bt709(pq_to_nits3(v));
        }
        return (raw.sdr_is_linear ? v : srgb_to_linear(v)) * kDiffuseWhiteNits;
    }
    case 24:
    case 240: { // DXGI_FORMAT_R10G10B10A2_UNORM (24) / Vulkan B10G10R10A2_UNORM (240)
        uint32_t packed = 0;
        std::memcpy(&packed, ptr, 4);
        const uint32_t c0 = packed & 0x3FFu;
        const uint32_t c1 = (packed >> 10) & 0x3FFu;
        const uint32_t c2 = (packed >> 20) & 0x3FFu;
        const uint32_t rq = (raw.dxgi_format == 240) ? c2 : c0;
        const uint32_t gq = c1;
        const uint32_t bq = (raw.dxgi_format == 240) ? c0 : c2;
        if (raw.color_kind == SourceColorKind::Hdr10Pq) {
            const float *lut = pq10_to_nits_lut();
            return bt2020_to_bt709({lut[rq], lut[gq], lut[bq]});
        }
        const float3 norm = {
            static_cast<float>(rq) / 1023.0f,
            static_cast<float>(gq) / 1023.0f,
            static_cast<float>(bq) / 1023.0f};
        return (raw.sdr_is_linear ? norm : srgb_to_linear(norm)) * kDiffuseWhiteNits;
    }
    case 87:
    case 91: { // BGRA8 / BGRA8_SRGB
        const float3 norm = {
            static_cast<float>(ptr[2]) / 255.0f,
            static_cast<float>(ptr[1]) / 255.0f,
            static_cast<float>(ptr[0]) / 255.0f};
        return srgb_to_linear(norm) * kDiffuseWhiteNits;
    }
    default: { // RGBA8 / RGBA8_SRGB / fallback
        const float3 norm = {
            static_cast<float>(ptr[0]) / 255.0f,
            static_cast<float>(ptr[1]) / 255.0f,
            static_cast<float>(ptr[2]) / 255.0f};
        return srgb_to_linear(norm) * kDiffuseWhiteNits;
    }
    }
}

color::float3 decode_sdr_pixel_to_srgb01(const RawCaptureData &raw, size_t idx) {
    using namespace color;
    const uint8_t *ptr = raw.pixels.data() + idx * raw.pixel_stride;
    switch (raw.dxgi_format) {
    case 10: {
        uint16_t p[3] = {};
        std::memcpy(p, ptr, sizeof(p));
        const float3 v = {
            sanitize_finite(half_to_float(p[0])),
            sanitize_finite(half_to_float(p[1])),
            sanitize_finite(half_to_float(p[2]))};
        return raw.sdr_is_linear ? linear_to_srgb(v) : clamp3(v, 0.0f, 1.0f);
    }
    case 24:
    case 240: {
        uint32_t packed = 0;
        std::memcpy(&packed, ptr, 4);
        const float c0 = static_cast<float>(packed & 0x3FFu) / 1023.0f;
        const float c1 = static_cast<float>((packed >> 10) & 0x3FFu) / 1023.0f;
        const float c2 = static_cast<float>((packed >> 20) & 0x3FFu) / 1023.0f;
        const float3 norm = (raw.dxgi_format == 240) ? float3{c2, c1, c0} : float3{c0, c1, c2};
        return raw.sdr_is_linear ? linear_to_srgb(norm) : norm;
    }
    case 87:
    case 91:
        return {
            static_cast<float>(ptr[2]) / 255.0f,
            static_cast<float>(ptr[1]) / 255.0f,
            static_cast<float>(ptr[0]) / 255.0f};
    default:
        return {
            static_cast<float>(ptr[0]) / 255.0f,
            static_cast<float>(ptr[1]) / 255.0f,
            static_cast<float>(ptr[2]) / 255.0f};
    }
}

void build_sdr_rgb8(
    const RawCaptureData &raw,
    const CaptureEncodeOptions &opts,
    const uint8_t *blue_noise_rgba,
    std::vector<uint8_t> &out_rgb8,
    uint32_t max_threads = 8u) {
    using namespace color;
    const uint32_t w = raw.width;
    const uint32_t h = raw.height;
    out_rgb8.resize(static_cast<size_t>(w) * h * 3u);
    const bool is_hdr = (raw.color_kind != SourceColorKind::Srgb);
    const bool apply_dither = opts.dithering &&
        (is_hdr || raw.dxgi_format == 10 || raw.dxgi_format == 24 || raw.dxgi_format == 240);
    const Bt2446aContext bt_ctx = make_bt2446a_context(
        opts.paper_white_nits, opts.reported_peak_nits, opts.exposure_ev);
    const int curve_idx = static_cast<int>(opts.tone_curve);

    parallel_for_rows(h, max_threads, [&](uint32_t, uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const size_t idx = static_cast<size_t>(y) * w + x;
                float3 srgb;
                if (is_hdr) {
                    const float3 nits = decode_pixel_to_bt709_nits(raw, idx);
                    const float3 lin_sdr = (curve_idx == 1)
                        ? tonemap_bt2446a_fast(nits, bt_ctx)
                        : tonemap_linear_sdr(nits, curve_idx, opts.exposure_ev, opts.paper_white_nits, opts.reported_peak_nits);
                    srgb = linear_to_srgb(lin_sdr);
                } else {
                    srgb = decode_sdr_pixel_to_srgb01(raw, idx);
                }

                const float ch[3] = {clamp01(srgb.x), clamp01(srgb.y), clamp01(srgb.z)};
                for (int c = 0; c < 3; ++c) {
                    float code = ch[c] * 255.0f;
                    if (apply_dither && ch[c] > 0.0f && ch[c] < 1.0f) {
                        code += triangular_dither(x, y, static_cast<uint32_t>(c), blue_noise_rgba);
                    }
                    out_rgb8[idx * 3u + static_cast<size_t>(c)] =
                        static_cast<uint8_t>(std::clamp(std::lround(code), 0L, 255L));
                }
            }
        }
    });
}

void build_sdr_rgb_hi(
    const RawCaptureData &raw,
    const CaptureEncodeOptions &opts,
    uint8_t bit_depth,
    bool little_endian,
    std::vector<uint8_t> &out_rgb,
    uint32_t max_threads = 8u) {
    using namespace color;
    const uint32_t w = raw.width;
    const uint32_t h = raw.height;
    out_rgb.resize(static_cast<size_t>(w) * h * 6u);
    const bool is_hdr = (raw.color_kind != SourceColorKind::Srgb);
    const Bt2446aContext bt_ctx = make_bt2446a_context(
        opts.paper_white_nits, opts.reported_peak_nits, opts.exposure_ev);
    const int curve_idx = static_cast<int>(opts.tone_curve);
    const long max_code = (1L << bit_depth) - 1L;
    const float max_f = static_cast<float>(max_code);

    parallel_for_rows(h, max_threads, [&](uint32_t, uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y) {
            const size_t row_start = static_cast<size_t>(y) * w;
            for (uint32_t x = 0; x < w; ++x) {
                const size_t idx = row_start + x;
                float3 srgb;
                if (is_hdr) {
                    const float3 nits = decode_pixel_to_bt709_nits(raw, idx);
                    const float3 lin_sdr = (curve_idx == 1)
                        ? tonemap_bt2446a_fast(nits, bt_ctx)
                        : tonemap_linear_sdr(nits, curve_idx, opts.exposure_ev, opts.paper_white_nits, opts.reported_peak_nits);
                    srgb = linear_to_srgb(lin_sdr);
                } else {
                    srgb = decode_sdr_pixel_to_srgb01(raw, idx);
                }

                uint8_t *dst = out_rgb.data() + idx * 6u;
                const uint16_t r = static_cast<uint16_t>(std::clamp(std::lround(clamp01(srgb.x) * max_f), 0L, max_code));
                const uint16_t g = static_cast<uint16_t>(std::clamp(std::lround(clamp01(srgb.y) * max_f), 0L, max_code));
                const uint16_t b = static_cast<uint16_t>(std::clamp(std::lround(clamp01(srgb.z) * max_f), 0L, max_code));
                if (little_endian) {
                    write_le16(dst + 0, r);
                    write_le16(dst + 2, g);
                    write_le16(dst + 4, b);
                } else {
                    write_be16(dst + 0, r);
                    write_be16(dst + 2, g);
                    write_be16(dst + 4, b);
                }
            }
        }
    });
}

void build_rgb10_le(const RawCaptureData &raw, std::vector<uint8_t> &out_rgb10_le, uint32_t max_threads = 8u) {
    const uint32_t w = raw.width;
    const uint32_t h = raw.height;
    const bool bgr = (raw.dxgi_format == 240);
    out_rgb10_le.resize(static_cast<size_t>(w) * h * 6u);
    parallel_for_rows(h, max_threads, [&](uint32_t, uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y) {
            const size_t row_start = static_cast<size_t>(y) * w;
            for (uint32_t x = 0; x < w; ++x) {
                const size_t idx = row_start + x;
                uint32_t packed = 0;
                std::memcpy(&packed, raw.pixels.data() + idx * 4u, 4);
                const uint16_t c0 = static_cast<uint16_t>(packed & 0x3FFu);
                const uint16_t c1 = static_cast<uint16_t>((packed >> 10) & 0x3FFu);
                const uint16_t c2 = static_cast<uint16_t>((packed >> 20) & 0x3FFu);
                uint8_t *dst = out_rgb10_le.data() + idx * 6u;
                write_le16(dst + 0, bgr ? c2 : c0);
                write_le16(dst + 2, c1);
                write_le16(dst + 4, bgr ? c0 : c2);
            }
        }
    });
}

void build_hdr_pq(
    const RawCaptureData &raw,
    bool little_endian,
    bool keep_10bit_pq,
    std::vector<uint8_t> &out_rgb,
    uint8_t &out_bit_depth,
    float &out_max_cll,
    float &out_max_fall,
    uint32_t max_threads = 8u) {
    using namespace color;
    const uint32_t w = raw.width;
    const uint32_t h = raw.height;
    const size_t count = static_cast<size_t>(w) * h;
    out_rgb.resize(count * 6u);

    const uint32_t clamped_threads = std::clamp(max_threads, 1u, 8u);
    const bool bgr10 = (raw.dxgi_format == 240);
    const bool pq10_direct = ((raw.dxgi_format == 24 || bgr10) && raw.color_kind == SourceColorKind::Hdr10Pq);
    const bool native10 = keep_10bit_pq && pq10_direct;
    out_bit_depth = native10 ? 10u : 16u;

    const float *pq_lut = pq10_to_nits_lut();
    float thread_max_cll[8] = {};
    double thread_sum_fall[8] = {};

    auto write16 = little_endian ? write_le16 : write_be16;

    parallel_for_rows(h, clamped_threads, [&](uint32_t tid, uint32_t y0, uint32_t y1) {
        float local_max = 0.0f;
        double local_sum = 0.0;

        for (uint32_t y = y0; y < y1; ++y) {
            const size_t row_start = static_cast<size_t>(y) * w;
            for (uint32_t x = 0; x < w; ++x) {
                const size_t idx = row_start + x;
                uint8_t *dst = out_rgb.data() + idx * 6u;

                if (pq10_direct) {
                    uint32_t packed = 0;
                    std::memcpy(&packed, raw.pixels.data() + idx * 4u, 4);
                    const uint32_t c0 = packed & 0x3FFu;
                    const uint32_t c1 = (packed >> 10) & 0x3FFu;
                    const uint32_t c2 = (packed >> 20) & 0x3FFu;
                    const uint32_t rq = bgr10 ? c2 : c0;
                    const uint32_t gq = c1;
                    const uint32_t bq = bgr10 ? c0 : c2;

                    const float3 nits2020 = {pq_lut[rq], pq_lut[gq], pq_lut[bq]};
                    const float px_max = std::max({nits2020.x, nits2020.y, nits2020.z});
                    local_max = std::max(local_max, px_max);
                    local_sum += std::max(px_max, 0.0f);

                    if (native10) {
                        write16(dst + 0, static_cast<uint16_t>(rq));
                        write16(dst + 2, static_cast<uint16_t>(gq));
                        write16(dst + 4, static_cast<uint16_t>(bq));
                    } else {
                        const auto scale10to16 = [](uint32_t c) -> uint16_t {
                            return static_cast<uint16_t>((c * 65535u + 511u) / 1023u);
                        };
                        write16(dst + 0, scale10to16(rq));
                        write16(dst + 2, scale10to16(gq));
                        write16(dst + 4, scale10to16(bq));
                    }
                } else {
                    const float3 nits709 = decode_pixel_to_bt709_nits(raw, idx);
                    const float3 nits2020 = max3(bt709_to_bt2020(nits709), 0.0f);
                    const float px_max = std::min(std::max({nits2020.x, nits2020.y, nits2020.z}), kPqPeakNits);
                    if (std::isfinite(px_max)) {
                        local_max = std::max(local_max, px_max);
                        local_sum += std::max(px_max, 0.0f);
                    }

                    const float3 pq = nits_to_pq3(nits2020);
                    write16(dst + 0, static_cast<uint16_t>(std::clamp(std::lround(pq.x * 65535.0f), 0L, 65535L)));
                    write16(dst + 2, static_cast<uint16_t>(std::clamp(std::lround(pq.y * 65535.0f), 0L, 65535L)));
                    write16(dst + 4, static_cast<uint16_t>(std::clamp(std::lround(pq.z * 65535.0f), 0L, 65535L)));
                }
            }
        }
        thread_max_cll[tid] = local_max;
        thread_sum_fall[tid] = local_sum;
    });

    float max_cll = 0.0f;
    double sum_fall = 0.0;
    for (uint32_t i = 0; i < clamped_threads; ++i) {
        max_cll = std::max(max_cll, thread_max_cll[i]);
        sum_fall += thread_sum_fall[i];
    }
    out_max_cll = max_cll;
    out_max_fall = (count > 0) ? static_cast<float>(sum_fall / static_cast<double>(count)) : 0.0f;
}

void build_exr_planes(
    const RawCaptureData &raw,
    ExrPrimaries primaries,
    std::vector<uint16_t> &plane_b,
    std::vector<uint16_t> &plane_g,
    std::vector<uint16_t> &plane_r,
    uint32_t max_threads = 8u) {
    using namespace color;
    const uint32_t w = raw.width;
    const uint32_t h = raw.height;
    const size_t count = static_cast<size_t>(w) * h;
    plane_b.resize(count);
    plane_g.resize(count);
    plane_r.resize(count);

    constexpr float inv_white = 1.0f / kDiffuseWhiteNits;
    const bool bgr10 = (raw.dxgi_format == 240);
    const bool direct_pq_rec2020 =
        (raw.dxgi_format == 24 || bgr10) &&
        (raw.color_kind == SourceColorKind::Hdr10Pq) &&
        (primaries == ExrPrimaries::Rec2020);
    const float *pq_lut = direct_pq_rec2020 ? pq10_to_nits_lut() : nullptr;

    parallel_for_rows(h, max_threads, [&](uint32_t, uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y) {
            const size_t row_start = static_cast<size_t>(y) * w;
            for (uint32_t x = 0; x < w; ++x) {
                const size_t idx = row_start + x;
                float3 linear{};
                if (direct_pq_rec2020) {
                    uint32_t packed = 0;
                    std::memcpy(&packed, raw.pixels.data() + idx * 4u, 4);
                    const uint32_t c0 = packed & 0x3FFu;
                    const uint32_t c1 = (packed >> 10) & 0x3FFu;
                    const uint32_t c2 = (packed >> 20) & 0x3FFu;
                    const float3 nits2020 = {
                        pq_lut[bgr10 ? c2 : c0],
                        pq_lut[c1],
                        pq_lut[bgr10 ? c0 : c2]};
                    linear = nits2020 * inv_white;
                } else {
                    const float3 nits709 = decode_pixel_to_bt709_nits(raw, idx);
                    linear = nits709 * inv_white;
                    if (primaries == ExrPrimaries::Rec2020) {
                        linear = bt709_to_bt2020(linear);
                    } else if (primaries == ExrPrimaries::AcesCg) {
                        linear = bt709_to_acescg(linear);
                    }
                }
                plane_b[idx] = float_to_half(linear.z);
                plane_g[idx] = float_to_half(linear.y);
                plane_r[idx] = float_to_half(linear.x);
            }
        }
    });
}

uint64_t get_file_size(const std::filesystem::path &p) {
    if (p.empty()) {
        return 0;
    }
    WIN32_FILE_ATTRIBUTE_DATA data{};
    const std::wstring p_w = to_win32_io_path(p);
    if (!GetFileAttributesExW(p_w.c_str(), GetFileExInfoStandard, &data)) {
        return 0;
    }
    return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | static_cast<uint64_t>(data.nFileSizeLow);
}

void build_depth_gray16_be(
    const std::vector<float> &depth_z,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t> &out_gray16_be,
    uint32_t max_threads = 2u) {
    const size_t px_count = static_cast<size_t>(width) * height;
    out_gray16_be.resize(px_count * 2u);
    parallel_for_rows(height, max_threads, [&](uint32_t, uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y) {
            const size_t row_start = static_cast<size_t>(y) * width;
            for (uint32_t x = 0; x < width; ++x) {
                const size_t idx = row_start + x;
                const float z = std::isfinite(depth_z[idx])
                    ? std::clamp(depth_z[idx], 0.0f, 1.0f)
                    : 0.0f;
                const uint16_t q = static_cast<uint16_t>(
                    std::clamp(std::lround(z * 65535.0f), 0L, 65535L));
                write_be16(out_gray16_be.data() + idx * 2u, q);
            }
        }
    });
}

std::string jxl_error_detail(JxlEncoder *enc, const char *base_msg) {
    if (enc == nullptr) {
        return base_msg;
    }
    const JxlEncoderError err = JxlEncoderGetError(enc);
    return std::string(base_msg) + " (code " + std::to_string(static_cast<int>(err)) + ")";
}

template <typename ExtraChunksFn>
bool finalize_and_write_png(
    const std::filesystem::path &path,
    uint32_t width,
    uint32_t height,
    uint8_t bit_depth,
    uint8_t color_type,
    const std::vector<uint8_t> &zlib_data,
    ExtraChunksFn &&append_extra_chunks,
    EncodeIoDetail &io,
    std::string &error) {
    std::vector<uint8_t> png;
    png.reserve(zlib_data.size() + 512);
    static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    png.insert(png.end(), kSig, kSig + 8);

    uint8_t ihdr[13] = {};
    write_be32_at(ihdr + 0, width);
    write_be32_at(ihdr + 4, height);
    ihdr[8] = bit_depth;
    ihdr[9] = color_type;
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = 0;
    append_png_chunk(png, "IHDR", ihdr, sizeof(ihdr));

    append_extra_chunks(png);

    constexpr size_t kMaxIdatChunk = 1048576u;
    if (zlib_data.empty()) {
        append_png_chunk(png, "IDAT", nullptr, 0);
    } else {
        for (size_t off = 0; off < zlib_data.size(); off += kMaxIdatChunk) {
            const size_t chunk_len = std::min(kMaxIdatChunk, zlib_data.size() - off);
            append_png_chunk(png, "IDAT", zlib_data.data() + off, chunk_len);
        }
    }
    append_png_chunk(png, "IEND", nullptr, 0);

    return write_bytes_atomic(path, png.data(), png.size(), io, error);
}

bool encode_png_rgb_impl(
    const std::filesystem::path &path,
    uint32_t width,
    uint32_t height,
    uint8_t bit_depth,
    const uint8_t *rgb_data,
    bool write_srgb_chunk,
    bool write_hdr_chunks,
    float max_cll_nits,
    float max_fall_nits,
    float reported_peak_nits,
    float reported_min_nits,
    EncodeIoDetail &io,
    std::string &error,
    uint32_t max_threads) {
    if (width == 0 || height == 0 || rgb_data == nullptr || (bit_depth != 8 && bit_depth != 16)) {
        io.stage = EncodeErrorStage::InvalidInput;
        error = "invalid PNG encode arguments";
        return false;
    }
    if (write_hdr_chunks) {
        write_srgb_chunk = false;
    }

    std::vector<uint8_t> zlib_data;
    const uint32_t bpp = (bit_depth == 16) ? 6u : 3u;
    if (!compress_png_scanlines(width, height, bpp, rgb_data, zlib_data, error, max_threads)) {
        io.stage = EncodeErrorStage::CodecEncode;
        return false;
    }

    return finalize_and_write_png(path, width, height, bit_depth, 2, zlib_data, [&](std::vector<uint8_t> &png) {
        if (write_srgb_chunk) {
            const uint8_t intent = 0; // Perceptual
            append_png_chunk(png, "sRGB", &intent, 1);
        }

        if (write_hdr_chunks) {
            const uint8_t cicp[4] = {9, 16, 0, 1}; // BT.2020, ST.2084 PQ, full range
            append_png_chunk(png, "cICP", cicp, sizeof(cicp));

            // PNG cHRM order: white, red, green, blue (1e-5 units)
            uint8_t chrm[32] = {};
            write_be32_at(chrm + 0, 31270u);
            write_be32_at(chrm + 4, 32900u);
            write_be32_at(chrm + 8, 70800u);
            write_be32_at(chrm + 12, 29200u);
            write_be32_at(chrm + 16, 17000u);
            write_be32_at(chrm + 20, 79700u);
            write_be32_at(chrm + 24, 13100u);
            write_be32_at(chrm + 28, 4600u);
            append_png_chunk(png, "cHRM", chrm, sizeof(chrm));

            const float safe_peak = color::sanitize_finite(reported_peak_nits);
            const float safe_min = color::sanitize_finite(reported_min_nits);
            const float safe_cll = color::sanitize_finite(max_cll_nits);
            const float safe_fall = color::sanitize_finite(max_fall_nits);

            // SMPTE ST.2086 mDCV order: red, green, blue, white (2e-5 units)
            uint8_t mdcv[24] = {};
            write_be16(mdcv + 0, 35400u);
            write_be16(mdcv + 2, 14600u);
            write_be16(mdcv + 4, 8500u);
            write_be16(mdcv + 6, 39850u);
            write_be16(mdcv + 8, 6550u);
            write_be16(mdcv + 10, 2300u);
            write_be16(mdcv + 12, 15635u);
            write_be16(mdcv + 14, 16450u);
            const float clamped_peak = std::clamp(std::max(safe_peak, safe_cll), 1.0f, 10000.0f);
            const uint32_t mdcv_max = static_cast<uint32_t>(static_cast<double>(clamped_peak) * 10000.0 + 0.5);
            const uint32_t mdcv_min_raw = static_cast<uint32_t>(
                static_cast<double>(std::clamp(safe_min, 0.0001f, 10.0f)) * 10000.0 + 0.5);
            const uint32_t mdcv_min = std::min(mdcv_min_raw, mdcv_max - 1u);
            write_be32_at(mdcv + 16, mdcv_max);
            write_be32_at(mdcv + 20, mdcv_min);
            append_png_chunk(png, "mDCV", mdcv, sizeof(mdcv));

            uint8_t clli[8] = {};
            const uint32_t cll_q = static_cast<uint32_t>(
                static_cast<double>(std::clamp(safe_cll, 0.0f, 10000.0f)) * 10000.0 + 0.5);
            const uint32_t fall_q = static_cast<uint32_t>(
                static_cast<double>(std::clamp(safe_fall, 0.0f, 10000.0f)) * 10000.0 + 0.5);
            write_be32_at(clli + 0, cll_q);
            write_be32_at(clli + 4, fall_q);
            append_png_chunk(png, "cLLI", clli, sizeof(clli));
        }
    }, io, error);
}

bool encode_png_gray16_impl(
    const std::filesystem::path &path,
    uint32_t width,
    uint32_t height,
    const uint8_t *gray16_be,
    EncodeIoDetail &io,
    std::string &error,
    uint32_t max_threads) {
    if (width == 0 || height == 0 || gray16_be == nullptr) {
        io.stage = EncodeErrorStage::InvalidInput;
        error = "invalid PNG depth encode arguments";
        return false;
    }

    std::vector<uint8_t> zlib_data;
    if (!compress_png_scanlines(width, height, 2u, gray16_be, zlib_data, error, max_threads)) {
        io.stage = EncodeErrorStage::CodecEncode;
        return false;
    }

    return finalize_and_write_png(path, width, height, 16, 0, zlib_data, [](std::vector<uint8_t> &png) {
        // Linear gamma (1.0 = 100000 in 1e-5 units) keeps color-managed editors from warping linear Z.
        uint8_t gama[4] = {};
        write_be32_at(gama, 100000u);
        append_png_chunk(png, "gAMA", gama, sizeof(gama));
    }, io, error);
}

bool encode_exr_fp16_impl(
    const std::filesystem::path &path,
    uint32_t width,
    uint32_t height,
    const uint16_t *planar_b,
    const uint16_t *planar_g,
    const uint16_t *planar_r,
    const float *planar_z,
    ExrCompression compression,
    ExrPrimaries primaries,
    EncodeIoDetail &io,
    std::string &error) {
    if (width == 0 || height == 0 || !planar_b || !planar_g || !planar_r ||
        width > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
        height > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
        static_cast<size_t>(width) > (std::numeric_limits<size_t>::max)() / height) {
        io.stage = EncodeErrorStage::InvalidInput;
        error = "invalid EXR encode arguments";
        return false;
    }

    const bool has_z = (planar_z != nullptr);
    const int num_ch = has_z ? 4 : 3;
    std::vector<float> z_clean;
    if (has_z) {
        const size_t px_count = static_cast<size_t>(width) * height;
        z_clean.resize(px_count);
        for (size_t i = 0; i < px_count; ++i) {
            z_clean[i] = color::round_depth_fp24(planar_z[i]);
        }
    }

    EXRHeader header;
    InitEXRHeader(&header);
    EXRImage image;
    InitEXRImage(&image);

    image.num_channels = num_ch;
    image.width = static_cast<int>(width);
    image.height = static_cast<int>(height);

    // OpenEXR requires ASCII-sorted channel headers.
    static constexpr const char *kChanNames[4] = {"B", "G", "R", "Z"};
    header.num_channels = num_ch;
    header.channels = static_cast<EXRChannelInfo *>(std::malloc(sizeof(EXRChannelInfo) * static_cast<size_t>(num_ch)));
    header.pixel_types = static_cast<int *>(std::malloc(sizeof(int) * static_cast<size_t>(num_ch)));
    header.requested_pixel_types = static_cast<int *>(std::malloc(sizeof(int) * static_cast<size_t>(num_ch)));
    if (!header.channels || !header.pixel_types || !header.requested_pixel_types) {
        std::free(header.channels);
        std::free(header.pixel_types);
        std::free(header.requested_pixel_types);
        io.stage = EncodeErrorStage::OutOfMemory;
        error = "out of memory allocating EXR header";
        return false;
    }

    for (int i = 0; i < 3; ++i) {
        std::memset(&header.channels[i], 0, sizeof(EXRChannelInfo));
        strncpy_s(header.channels[i].name, sizeof(header.channels[i].name), kChanNames[i], _TRUNCATE);
        header.channels[i].pixel_type = TINYEXR_PIXELTYPE_HALF;
        header.pixel_types[i] = TINYEXR_PIXELTYPE_HALF;
        header.requested_pixel_types[i] = TINYEXR_PIXELTYPE_HALF;
    }
    if (has_z) {
        std::memset(&header.channels[3], 0, sizeof(EXRChannelInfo));
        strncpy_s(header.channels[3].name, sizeof(header.channels[3].name), kChanNames[3], _TRUNCATE);
        header.channels[3].pixel_type = TINYEXR_PIXELTYPE_FLOAT;
        header.pixel_types[3] = TINYEXR_PIXELTYPE_FLOAT;
        header.requested_pixel_types[3] = TINYEXR_PIXELTYPE_FLOAT;
    }

    unsigned char *planes[4] = {
        const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(planar_b)),
        const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(planar_g)),
        const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(planar_r)),
        has_z ? reinterpret_cast<unsigned char *>(z_clean.data()) : nullptr,
    };
    image.images = planes;

    switch (compression) {
    case ExrCompression::Zip:
        header.compression_type = TINYEXR_COMPRESSIONTYPE_ZIP;
        break;
    case ExrCompression::Pxr24:
        header.compression_type = TINYEXR_COMPRESSIONTYPE_PXR24;
        break;
    default:
        header.compression_type = TINYEXR_COMPRESSIONTYPE_PIZ;
        break;
    }
    header.data_window = {0, 0, static_cast<int>(width) - 1, static_cast<int>(height) - 1};
    header.display_window = header.data_window;
    header.pixel_aspect_ratio = 1.0f;
    header.line_order = 0;

    static constexpr float kChromRec709[8] = {0.6400f, 0.3300f, 0.3000f, 0.6000f, 0.1500f, 0.0600f, 0.3127f, 0.3290f};
    static constexpr float kChromRec2020[8] = {0.7080f, 0.2920f, 0.1700f, 0.7970f, 0.1310f, 0.0460f, 0.3127f, 0.3290f};
    static constexpr float kChromAcesCg[8] = {0.7130f, 0.2930f, 0.1650f, 0.8300f, 0.1280f, 0.0440f, 0.32168f, 0.33767f};

    const float *chrom = kChromRec709;
    const char *cs_name = "Linear Rec.709 (sRGB)";
    if (primaries == ExrPrimaries::Rec2020) {
        chrom = kChromRec2020;
        cs_name = "Linear Rec.2020";
    } else if (primaries == ExrPrimaries::AcesCg) {
        chrom = kChromAcesCg;
        cs_name = "ACEScg";
    }

    constexpr float white_lum = color::kDiffuseWhiteNits;
    constexpr const char *software = "Screenshots Unchained " SU_VERSION_STR;

    std::vector<EXRAttribute> attrs;
    struct ExrHeaderGuard {
        EXRHeader *hdr = nullptr;
        std::vector<EXRAttribute> *attr_list = nullptr;
        ~ExrHeaderGuard() {
            if (attr_list != nullptr) {
                for (auto &a : *attr_list) {
                    std::free(a.value);
                }
            }
            if (hdr != nullptr) {
                std::free(hdr->channels);
                std::free(hdr->pixel_types);
                std::free(hdr->requested_pixel_types);
            }
        }
    } hdr_guard{&header, &attrs};
    attrs.reserve(4);

    auto push_attr = [&](const char *name, const char *type, const void *data, size_t sz) {
        EXRAttribute a{};
        strncpy_s(a.name, sizeof(a.name), name, _TRUNCATE);
        strncpy_s(a.type, sizeof(a.type), type, _TRUNCATE);
        a.size = static_cast<int>(sz);
        a.value = static_cast<unsigned char *>(std::malloc(sz));
        if (a.value) {
            std::memcpy(a.value, data, sz);
            attrs.push_back(a);
        }
    };
    push_attr("chromaticities", "chromaticities", chrom, sizeof(kChromRec709));
    push_attr("whiteLuminance", "float", &white_lum, sizeof(white_lum));
    push_attr("colorspace", "string", cs_name, std::strlen(cs_name));
    push_attr("software", "string", software, std::strlen(software));

    header.num_custom_attributes = static_cast<int>(attrs.size());
    header.custom_attributes = attrs.data();

    unsigned char *exr_mem = nullptr;
    const char *terr = nullptr;
    const size_t exr_size = SaveEXRImageToMemory(&image, &header, &exr_mem, &terr);

    struct FreeMemGuard {
        unsigned char *ptr = nullptr;
        ~FreeMemGuard() { std::free(ptr); }
    } mem_guard{exr_mem};

    if (exr_size == 0 || exr_mem == nullptr || terr != nullptr ||
        static_cast<std::ptrdiff_t>(exr_size) < 0) {
        io.stage = (terr != nullptr && std::strstr(terr, "Out of memory") != nullptr)
            ? EncodeErrorStage::OutOfMemory
            : EncodeErrorStage::CodecEncode;
        error = terr ? terr : "EXR serialization failed";
        FreeEXRErrorMessage(terr);
        return false;
    }

    return write_bytes_atomic(path, exr_mem, exr_size, io, error);
}

bool encode_jxl_rgb_impl(
    const std::filesystem::path &path,
    uint32_t width,
    uint32_t height,
    uint8_t bit_depth,
    const uint8_t *rgb_data,
    bool hdr_pq_bt2020,
    JxlQuality quality,
    EncodeIoDetail &io,
    std::string &error,
    size_t max_threads) {
    if (width == 0 || height == 0 || rgb_data == nullptr ||
        (bit_depth != 8 && bit_depth != 10 && bit_depth != 12 && bit_depth != 16)) {
        io.stage = EncodeErrorStage::InvalidInput;
        error = "invalid JXL encode arguments";
        return false;
    }

    BelowNormalJxlPool pool(std::max<size_t>(1u, max_threads));
    JxlEncoder *enc = JxlEncoderCreate(nullptr);
    struct JxlGuard {
        JxlEncoder *e = nullptr;
        ~JxlGuard() {
            if (e) JxlEncoderDestroy(e);
        }
    } guard{enc};

    if (enc == nullptr) {
        io.stage = EncodeErrorStage::CodecEncode;
        error = "JxlEncoderCreate failed";
        return false;
    }

    JxlEncoderSetCms(enc, *JxlGetDefaultCms());
    if (JxlEncoderSetParallelRunner(enc, &BelowNormalJxlPool::run, &pool) != JXL_ENC_SUCCESS) {
        io.stage = EncodeErrorStage::CodecEncode;
        error = jxl_error_detail(enc, "JxlEncoderSetParallelRunner failed");
        return false;
    }

    const bool lossless = (quality == JxlQuality::Lossless);
    JxlBasicInfo basic_info{};
    JxlEncoderInitBasicInfo(&basic_info);
    basic_info.xsize = width;
    basic_info.ysize = height;
    basic_info.bits_per_sample = bit_depth;
    basic_info.exponent_bits_per_sample = 0;
    basic_info.num_color_channels = 3;
    basic_info.num_extra_channels = 0;
    basic_info.uses_original_profile = lossless ? JXL_TRUE : JXL_FALSE;
    if (hdr_pq_bt2020) {
        basic_info.intensity_target = 10000.0f;
    }
    if (JxlEncoderSetBasicInfo(enc, &basic_info) != JXL_ENC_SUCCESS) {
        io.stage = EncodeErrorStage::CodecEncode;
        error = jxl_error_detail(enc, "JxlEncoderSetBasicInfo failed");
        return false;
    }
    const int req_level = JxlEncoderGetRequiredCodestreamLevel(enc);
    if (req_level == -1) {
        io.stage = EncodeErrorStage::CodecEncode;
        error = jxl_error_detail(enc, "image exceeds JPEG XL codestream limits");
        return false;
    }
    if (req_level == 10 && JxlEncoderSetCodestreamLevel(enc, 10) != JXL_ENC_SUCCESS) {
        io.stage = EncodeErrorStage::CodecEncode;
        error = jxl_error_detail(enc, "JxlEncoderSetCodestreamLevel failed");
        return false;
    }

    JxlColorEncoding ce{};
    ce.color_space = JXL_COLOR_SPACE_RGB;
    ce.white_point = JXL_WHITE_POINT_D65;
    ce.primaries = hdr_pq_bt2020 ? JXL_PRIMARIES_2100 : JXL_PRIMARIES_SRGB;
    ce.transfer_function = hdr_pq_bt2020 ? JXL_TRANSFER_FUNCTION_PQ : JXL_TRANSFER_FUNCTION_SRGB;
    ce.rendering_intent = JXL_RENDERING_INTENT_RELATIVE;
    if (JxlEncoderSetColorEncoding(enc, &ce) != JXL_ENC_SUCCESS) {
        io.stage = EncodeErrorStage::CodecEncode;
        error = jxl_error_detail(enc, "JxlEncoderSetColorEncoding failed");
        return false;
    }

    JxlEncoderFrameSettings *fs = JxlEncoderFrameSettingsCreate(enc, nullptr);
    if (fs == nullptr) {
        io.stage = EncodeErrorStage::CodecEncode;
        error = jxl_error_detail(enc, "JxlEncoderFrameSettingsCreate failed");
        return false;
    }
    JxlBitDepth frame_bd{};
    frame_bd.type = JXL_BIT_DEPTH_FROM_CODESTREAM;
    if (JxlEncoderSetFrameBitDepth(fs, &frame_bd) != JXL_ENC_SUCCESS) {
        io.stage = EncodeErrorStage::CodecEncode;
        error = jxl_error_detail(enc, "JxlEncoderSetFrameBitDepth failed");
        return false;
    }

    if (lossless) {
        if (JxlEncoderSetFrameLossless(fs, JXL_TRUE) != JXL_ENC_SUCCESS ||
            JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_EFFORT, 2) != JXL_ENC_SUCCESS) {
            io.stage = EncodeErrorStage::CodecEncode;
            error = jxl_error_detail(enc, "failed to configure lossless JXL frame settings");
            return false;
        }
    } else {
        const float dist = (quality == JxlQuality::Compact) ? 0.5f : 0.25f;
        if (JxlEncoderSetFrameDistance(fs, dist) != JXL_ENC_SUCCESS ||
            JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_EFFORT, 5) != JXL_ENC_SUCCESS) {
            io.stage = EncodeErrorStage::CodecEncode;
            error = jxl_error_detail(enc, "failed to configure lossy JXL frame settings");
            return false;
        }
    }

    JxlPixelFormat px_fmt{};
    px_fmt.num_channels = 3;
    px_fmt.data_type = (bit_depth > 8) ? JXL_TYPE_UINT16 : JXL_TYPE_UINT8;
    px_fmt.endianness = JXL_LITTLE_ENDIAN;
    px_fmt.align = 0;

    const size_t bpp = (bit_depth > 8) ? 6u : 3u;
    if (static_cast<size_t>(width) > std::numeric_limits<size_t>::max() / height ||
        static_cast<size_t>(width) * height > std::numeric_limits<size_t>::max() / bpp) {
        io.stage = EncodeErrorStage::InvalidInput;
        error = "JXL dimensions overflow";
        return false;
    }
    const size_t data_bytes = static_cast<size_t>(width) * height * bpp;
    if (JxlEncoderAddImageFrame(fs, &px_fmt, rgb_data, data_bytes) != JXL_ENC_SUCCESS) {
        io.stage = EncodeErrorStage::CodecEncode;
        error = jxl_error_detail(enc, "JxlEncoderAddImageFrame failed");
        return false;
    }
    JxlEncoderCloseInput(enc);

    std::vector<uint8_t> compressed(65536u);
    uint8_t *next_out = compressed.data();
    size_t avail_out = compressed.size();
    JxlEncoderStatus status = JXL_ENC_NEED_MORE_OUTPUT;
    while (status == JXL_ENC_NEED_MORE_OUTPUT) {
        status = JxlEncoderProcessOutput(enc, &next_out, &avail_out);
        if (status == JXL_ENC_NEED_MORE_OUTPUT) {
            const size_t offset = static_cast<size_t>(next_out - compressed.data());
            compressed.resize(compressed.size() * 2u);
            next_out = compressed.data() + offset;
            avail_out = compressed.size() - offset;
        }
    }
    if (status != JXL_ENC_SUCCESS) {
        io.stage = EncodeErrorStage::CodecEncode;
        error = jxl_error_detail(enc, "JxlEncoderProcessOutput failed");
        return false;
    }
    const size_t encoded_size = static_cast<size_t>(next_out - compressed.data());
    if (encoded_size == 0) {
        io.stage = EncodeErrorStage::CodecEncode;
        error = "JXL encoder produced empty output";
        return false;
    }

    return write_bytes_atomic(path, compressed.data(), encoded_size, io, error);
}

bool validate_pixel_stride(uint32_t dxgi_format, uint32_t pixel_stride) {
    if (dxgi_format == 10u) {
        return pixel_stride >= 8u;
    }
    if (dxgi_format == 24u || dxgi_format == 240u) {
        return pixel_stride == 4u;
    }
    return pixel_stride >= 4u;
}

} // namespace

bool encode_png_rgb(
    const std::filesystem::path &path,
    uint32_t width,
    uint32_t height,
    uint8_t bit_depth,
    const uint8_t *rgb_data,
    bool write_srgb_chunk,
    bool write_hdr_chunks,
    float max_cll_nits,
    float max_fall_nits,
    float reported_peak_nits,
    float reported_min_nits,
    std::string &error,
    uint32_t max_threads) {
    EncodeIoDetail io;
    return encode_png_rgb_impl(
        path, width, height, bit_depth, rgb_data,
        write_srgb_chunk, write_hdr_chunks,
        max_cll_nits, max_fall_nits, reported_peak_nits, reported_min_nits,
        io, error, max_threads);
}

bool encode_and_write_capture(
    const RawCaptureData &raw,
    const CaptureEncodeOptions &opts,
    const uint8_t *blue_noise_512x256_rgba,
    EncodeStats &stats,
    std::string &error) {
    stats = {};
    if (raw.width == 0 || raw.height == 0 || raw.pixel_stride == 0) {
        stats.error_stage = EncodeErrorStage::InvalidInput;
        error = "empty capture buffer";
        return false;
    }
    if (!validate_pixel_stride(raw.dxgi_format, raw.pixel_stride)) {
        stats.error_stage = EncodeErrorStage::InvalidInput;
        error = "invalid pixel stride for capture format";
        return false;
    }
    if (opts.output_path.empty() || opts.output_path.filename().empty()) {
        stats.error_stage = EncodeErrorStage::InvalidInput;
        error = "empty output path";
        return false;
    }
    const size_t row_bytes = static_cast<size_t>(raw.width) * raw.pixel_stride;
    if (raw.height > std::numeric_limits<size_t>::max() / row_bytes ||
        raw.pixels.size() < row_bytes * raw.height) {
        stats.error_stage = EncodeErrorStage::InvalidInput;
        error = "truncated capture buffer";
        return false;
    }
    const auto t0 = std::chrono::steady_clock::now();

    const size_t px_count = static_cast<size_t>(raw.width) * raw.height;
    const bool want_sdr_copy = (raw.color_kind != SourceColorKind::Srgb) &&
        (opts.sdr_copy_format != SdrCopyFormat::Off) &&
        is_hdr_export_format(opts.export_format);
    const bool has_valid_depth = opts.include_depth && (raw.depth_z.size() == px_count);
    const bool want_depth_copy = has_valid_depth && (opts.export_format != ExportFormat::ExrHdr16);
    const uint32_t primary_threads = want_sdr_copy ? 4u : (want_depth_copy ? 6u : 8u);
    const uint32_t companion_threads = 4u;
    const uint32_t depth_threads = 2u;

    const std::filesystem::path sdr_base_path = want_sdr_copy
        ? companion_sdr_path(opts.output_path, opts.sdr_copy_format)
        : std::filesystem::path{};
    const std::filesystem::path depth_base_path = want_depth_copy
        ? companion_depth_path(opts.output_path)
        : std::filesystem::path{};
    // Reserve one shared collision suffix across all outputs so companion files always stay paired.
    const CaptureGroupReservation group_res = reserve_capture_group_suffix(
        opts.output_path, sdr_base_path, depth_base_path);

    std::filesystem::path sdr_path = sdr_base_path;
    EncodeIoDetail sdr_io;
    sdr_io.start_suffix = group_res.suffix;
    uint64_t sdr_bytes = 0;
    std::string sdr_err;
    std::jthread sdr_thread;
    if (want_sdr_copy) {
        sdr_thread = std::jthread([&] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            bool sdr_ok = false;
            try {
                if (opts.sdr_copy_format == SdrCopyFormat::Png) {
                    if (opts.sdr_copy_depth != SdrCopyDepth::Bits8) {
                        std::vector<uint8_t> rgb16;
                        build_sdr_rgb_hi(raw, opts, 16, false, rgb16, companion_threads);
                        sdr_ok = encode_png_rgb_impl(sdr_path, raw.width, raw.height, 16, rgb16.data(), true, false, 0.0f, 0.0f, opts.reported_peak_nits, opts.reported_min_nits, sdr_io, sdr_err, companion_threads);
                    } else {
                        std::vector<uint8_t> rgb8;
                        build_sdr_rgb8(raw, opts, blue_noise_512x256_rgba, rgb8, companion_threads);
                        sdr_ok = encode_png_rgb_impl(sdr_path, raw.width, raw.height, 8, rgb8.data(), true, false, 0.0f, 0.0f, opts.reported_peak_nits, opts.reported_min_nits, sdr_io, sdr_err, companion_threads);
                    }
                } else if (opts.sdr_copy_format == SdrCopyFormat::Jxl) {
                    if (opts.sdr_copy_depth != SdrCopyDepth::Bits8) {
                        std::vector<uint8_t> rgb12;
                        build_sdr_rgb_hi(raw, opts, 12, true, rgb12, companion_threads);
                        sdr_ok = encode_jxl_rgb_impl(sdr_path, raw.width, raw.height, 12, rgb12.data(), false, opts.jxl_quality, sdr_io, sdr_err, companion_threads);
                    } else {
                        std::vector<uint8_t> rgb8;
                        build_sdr_rgb8(raw, opts, blue_noise_512x256_rgba, rgb8, companion_threads);
                        sdr_ok = encode_jxl_rgb_impl(sdr_path, raw.width, raw.height, 8, rgb8.data(), false, opts.jxl_quality, sdr_io, sdr_err, companion_threads);
                    }
                }
            } catch (const std::bad_alloc &) {
                sdr_ok = false;
                sdr_io.stage = EncodeErrorStage::OutOfMemory;
                sdr_err = "out of memory encoding companion SDR";
            } catch (const std::exception &e) {
                sdr_ok = false;
                sdr_err = e.what();
            } catch (...) {
                sdr_ok = false;
                sdr_err = "unexpected exception encoding companion SDR";
            }
            if (sdr_ok) {
                sdr_bytes = get_file_size(sdr_io.final_path);
            } else if (sdr_err.empty()) {
                sdr_err = "unknown companion SDR error";
            }
        });
    }

    std::filesystem::path depth_path = depth_base_path;
    EncodeIoDetail depth_io;
    depth_io.start_suffix = group_res.suffix;
    uint64_t depth_bytes = 0;
    std::string depth_err;
    std::jthread depth_thread;
    if (want_depth_copy) {
        depth_thread = std::jthread([&] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            bool depth_ok = false;
            try {
                std::vector<uint8_t> gray16_be;
                build_depth_gray16_be(raw.depth_z, raw.width, raw.height, gray16_be, depth_threads);
                depth_ok = encode_png_gray16_impl(
                    depth_path, raw.width, raw.height, gray16_be.data(),
                    depth_io, depth_err, depth_threads);
            } catch (const std::bad_alloc &) {
                depth_ok = false;
                depth_io.stage = EncodeErrorStage::OutOfMemory;
                depth_err = "out of memory encoding depth map";
            } catch (const std::exception &e) {
                depth_ok = false;
                depth_err = e.what();
            } catch (...) {
                depth_ok = false;
                depth_err = "unexpected exception encoding depth map";
            }
            if (depth_ok) {
                depth_bytes = get_file_size(depth_io.final_path);
            } else if (depth_err.empty()) {
                depth_err = "unknown depth map error";
            }
        });
    }

    EncodeIoDetail primary_io;
    primary_io.start_suffix = group_res.suffix;
    bool ok = false;
    try {
        switch (opts.export_format) {
        case ExportFormat::PngSdr8: {
            std::vector<uint8_t> rgb8;
            build_sdr_rgb8(raw, opts, blue_noise_512x256_rgba, rgb8, primary_threads);
            ok = encode_png_rgb_impl(opts.output_path, raw.width, raw.height, 8, rgb8.data(), true, false, 0.0f, 0.0f, opts.reported_peak_nits, opts.reported_min_nits, primary_io, error, primary_threads);
            break;
        }
        case ExportFormat::PngSdr16: {
            std::vector<uint8_t> rgb16;
            build_sdr_rgb_hi(raw, opts, 16, false, rgb16, primary_threads);
            ok = encode_png_rgb_impl(opts.output_path, raw.width, raw.height, 16, rgb16.data(), true, false, 0.0f, 0.0f, opts.reported_peak_nits, opts.reported_min_nits, primary_io, error, primary_threads);
            break;
        }
        case ExportFormat::PngHdr16: {
            std::vector<uint8_t> pq16;
            uint8_t bd = 16;
            build_hdr_pq(raw, false, false, pq16, bd, stats.max_cll_nits, stats.max_fall_nits, primary_threads);
            ok = encode_png_rgb_impl(opts.output_path, raw.width, raw.height, 16, pq16.data(), false, true, stats.max_cll_nits, stats.max_fall_nits, opts.reported_peak_nits, opts.reported_min_nits, primary_io, error, primary_threads);
            break;
        }
        case ExportFormat::ExrHdr16: {
            std::vector<uint16_t> pb, pg, pr;
            build_exr_planes(raw, opts.exr_primaries, pb, pg, pr, primary_threads);
            const float *pz = has_valid_depth ? raw.depth_z.data() : nullptr;
            ok = encode_exr_fp16_impl(
                opts.output_path, raw.width, raw.height,
                pb.data(), pg.data(), pr.data(), pz,
                opts.exr_compression, opts.exr_primaries, primary_io, error);
            stats.wrote_depth_z = (ok && pz != nullptr);
            break;
        }
        case ExportFormat::JxlSdr8: {
            std::vector<uint8_t> rgb8;
            build_sdr_rgb8(raw, opts, blue_noise_512x256_rgba, rgb8, primary_threads);
            ok = encode_jxl_rgb_impl(opts.output_path, raw.width, raw.height, 8, rgb8.data(), false, opts.jxl_quality, primary_io, error, primary_threads);
            break;
        }
        case ExportFormat::JxlSdr12: {
            if (raw.color_kind == SourceColorKind::Srgb &&
                (raw.dxgi_format == 24 || raw.dxgi_format == 240) &&
                !raw.sdr_is_linear) {
                std::vector<uint8_t> rgb10;
                build_rgb10_le(raw, rgb10, primary_threads);
                ok = encode_jxl_rgb_impl(opts.output_path, raw.width, raw.height, 10, rgb10.data(), false, opts.jxl_quality, primary_io, error, primary_threads);
            } else {
                std::vector<uint8_t> rgb12;
                build_sdr_rgb_hi(raw, opts, 12, true, rgb12, primary_threads);
                ok = encode_jxl_rgb_impl(opts.output_path, raw.width, raw.height, 12, rgb12.data(), false, opts.jxl_quality, primary_io, error, primary_threads);
            }
            break;
        }
        case ExportFormat::JxlHdr: {
            std::vector<uint8_t> pq;
            uint8_t bd = 16;
            build_hdr_pq(raw, true, true, pq, bd, stats.max_cll_nits, stats.max_fall_nits, primary_threads);
            ok = encode_jxl_rgb_impl(opts.output_path, raw.width, raw.height, bd, pq.data(), true, opts.jxl_quality, primary_io, error, primary_threads);
            break;
        }
        }
    } catch (const std::bad_alloc &) {
        ok = false;
        primary_io.stage = EncodeErrorStage::OutOfMemory;
        primary_io.os_error = 0;
        error = "out of memory while encoding screenshot";
    } catch (const std::exception &e) {
        ok = false;
        if (primary_io.stage == EncodeErrorStage::None) {
            primary_io.stage = EncodeErrorStage::CodecEncode;
        }
        error = e.what();
    } catch (...) {
        ok = false;
        if (primary_io.stage == EncodeErrorStage::None) {
            primary_io.stage = EncodeErrorStage::CodecEncode;
        }
        error = "unexpected encoding error";
    }

    if (sdr_thread.joinable()) {
        sdr_thread.join();
    }
    if (depth_thread.joinable()) {
        depth_thread.join();
    }

    if (!ok) {
        stats.error_stage = primary_io.stage;
        stats.last_os_error = primary_io.os_error;
        if (want_sdr_copy && !sdr_io.final_path.empty()) {
            const std::wstring sdr_w = to_win32_io_path(sdr_io.final_path);
            DeleteFileW(sdr_w.c_str());
        }
        if (want_depth_copy && !depth_io.final_path.empty()) {
            const std::wstring depth_w = to_win32_io_path(depth_io.final_path);
            DeleteFileW(depth_w.c_str());
        }
        return false;
    }
    stats.error_stage = EncodeErrorStage::None;
    stats.last_os_error = !sdr_err.empty()
        ? sdr_io.os_error
        : (!depth_err.empty() ? depth_io.os_error : 0u);
    stats.written_primary_path = primary_io.final_path;
    stats.primary_bytes = get_file_size(primary_io.final_path);
    stats.written_sdr_copy_path = (sdr_bytes > 0) ? sdr_io.final_path : std::filesystem::path{};
    stats.sdr_copy_bytes = sdr_bytes;
    stats.sdr_copy_error = std::move(sdr_err);
    stats.written_depth_path = (depth_bytes > 0) ? depth_io.final_path : std::filesystem::path{};
    stats.depth_copy_bytes = depth_bytes;
    stats.depth_copy_error = std::move(depth_err);
    if (opts.export_format != ExportFormat::ExrHdr16) {
        stats.wrote_depth_z = (depth_bytes > 0);
    }

    const auto t1 = std::chrono::steady_clock::now();
    stats.elapsed_seconds = std::chrono::duration<float>(t1 - t0).count();
    return true;
}

} // namespace su
