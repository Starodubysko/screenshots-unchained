#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "capture.hpp"
#include "config.hpp"
#include "display_hooks.hpp"
#include "encoders.hpp"
#include "log.hpp"
#include "swapchain_upgrade.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <limits>
#include <mutex>
#include <new>
#include <stdexcept>

namespace su {

namespace {

constexpr size_t kMaxStagingSlots = 2;
constexpr size_t kMaxQueuedJobs = 4;
constexpr size_t kMaxQueuedRawBytes = 512ull * 1024ull * 1024ull;
constexpr size_t kMaxSingleCaptureRawBytes = 2ull * 1024ull * 1024ull * 1024ull;
constexpr uint64_t kOversizedStagingBytes = 64ull * 1024ull * 1024ull;
constexpr uint64_t kStagingIdleFrames = 600;
constexpr uint64_t kReadbackDelayFrames = 4;
constexpr size_t kBlueNoiseBytes = 512u * 256u * 4u;
constexpr auto kWorkerIdleTimeout = std::chrono::seconds(5);

struct PendingJob {
    RawCaptureData raw;
    CaptureEncodeOptions opts;
    bool used_msaa_resolve = false;
    bool used_fence = false;
    DepthCaptureStatus depth_status = DepthCaptureStatus::Off;
};

struct ReadbackSlot {
    reshade::api::resource resolve_temp = {0};
    reshade::api::format resolve_fmt = reshade::api::format::unknown;
    reshade::api::resource staging = {0};
    reshade::api::resource depth_staging = {0};
    reshade::api::fence fence = {0};
    reshade::api::swapchain *sc = nullptr;
    reshade::api::command_queue *queue = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth_width = 0;
    uint32_t depth_height = 0;
    reshade::api::format typed_fmt = reshade::api::format::unknown;
    uint32_t dxgi_format = 0;
    SourceColorKind color_kind = SourceColorKind::Srgb;
    CaptureEncodeOptions opts;
    bool sdr_is_linear = false;
    bool used_msaa_resolve = false;
    bool used_fence = false;
    bool has_depth_copy = false;
    DepthCaptureStatus depth_status = DepthCaptureStatus::Off;
    bool in_flight = false;
    bool needs_fence_signal = false;
    bool fence_signaled = false;
    uint64_t fence_value = 0;
    uint64_t harvest_frame = 0;
    uint64_t last_used_frame = 0;
};

std::atomic<bool> g_capture_requested{false};
std::atomic<bool> g_capture_shutting_down{false};
std::atomic<uint64_t> g_staging_vram_bytes{0};
std::atomic<uint32_t> g_in_flight_slots{0};
std::atomic<uint32_t> g_queue_depth{0};
std::atomic<uint64_t> g_last_stamp_key{0};
std::atomic<uint32_t> g_same_ms_seq{0};

std::mutex g_blue_noise_mutex;
const uint8_t *g_blue_noise_ptr = nullptr;
size_t g_blue_noise_size = 0;

std::mutex g_slot_mutex;
reshade::api::device *g_slot_device = nullptr;
reshade::api::command_queue *g_slot_queue = nullptr;
uint64_t g_next_fence_value = 0;
ReadbackSlot g_slots[kMaxStagingSlots];

std::mutex g_worker_mutex;
std::condition_variable g_worker_cv;
std::deque<PendingJob> g_job_queue;
size_t g_queued_raw_bytes = 0;
size_t g_active_raw_bytes = 0;
HANDLE g_worker_handle = nullptr;
DWORD g_worker_tid = 0;
bool g_worker_stop = false;
bool g_worker_started = false;

std::mutex g_status_mutex;
std::string g_last_status;
bool g_has_toast = false;
bool g_toast_in_progress = false;
bool g_toast_is_error = false;
std::chrono::steady_clock::time_point g_toast_time{};

std::mutex g_telemetry_mutex;
CaptureTelemetry g_telemetry;

void set_status(const std::string &msg, bool in_progress = false, bool is_error = false) {
    std::lock_guard<std::mutex> lock(g_status_mutex);
    g_last_status = msg;
    g_has_toast = true;
    g_toast_in_progress = in_progress;
    g_toast_is_error = is_error;
    g_toast_time = std::chrono::steady_clock::now();
}

CaptureErrorStage map_encode_error_stage(EncodeErrorStage stage) {
    switch (stage) {
    case EncodeErrorStage::TempFileOpen: return CaptureErrorStage::EncodeTempOpen;
    case EncodeErrorStage::FileWrite:    return CaptureErrorStage::EncodeWrite;
    case EncodeErrorStage::AtomicRename: return CaptureErrorStage::EncodeRename;
    case EncodeErrorStage::CodecEncode:  return CaptureErrorStage::EncodeCodec;
    case EncodeErrorStage::InvalidInput: return CaptureErrorStage::EncodeInvalidInput;
    case EncodeErrorStage::OutOfMemory:  return CaptureErrorStage::EncodeOom;
    default:                             return CaptureErrorStage::EncodeCodec;
    }
}

void record_capture_failure(
    CaptureOutcome outcome,
    CaptureErrorStage stage,
    uint32_t os_error = 0,
    uint32_t width = 0,
    uint32_t height = 0,
    uint32_t dxgi_fmt = 0,
    bool used_msaa = false,
    bool used_fence = false) {
    std::lock_guard<std::mutex> lock(g_telemetry_mutex);
    g_telemetry.last_outcome = outcome;
    g_telemetry.last_error_stage = stage;
    g_telemetry.last_os_error = os_error;
    if (width > 0 && height > 0) {
        g_telemetry.last_width = width;
        g_telemetry.last_height = height;
        g_telemetry.last_dxgi_format = dxgi_fmt;
        g_telemetry.last_used_msaa_resolve = used_msaa;
        g_telemetry.last_used_fence = used_fence;
    }
    if (outcome == CaptureOutcome::DroppedQueueFull) {
        ++g_telemetry.captures_dropped;
    } else if (outcome == CaptureOutcome::Failed) {
        ++g_telemetry.captures_failed;
    }
}

void record_capture_success(
    const PendingJob &job,
    const EncodeStats &stats,
    bool sdr_copy_failed,
    bool depth_copy_failed) {
    std::lock_guard<std::mutex> lock(g_telemetry_mutex);
    if (sdr_copy_failed) {
        g_telemetry.last_outcome = CaptureOutcome::OkSdrCopyFailed;
        g_telemetry.last_error_stage = CaptureErrorStage::EncodeSdrCopy;
        g_telemetry.last_os_error = stats.last_os_error;
    } else if (depth_copy_failed) {
        g_telemetry.last_outcome = CaptureOutcome::OkDepthCopyFailed;
        g_telemetry.last_error_stage = CaptureErrorStage::EncodeDepthCopy;
        g_telemetry.last_os_error = stats.last_os_error;
    } else {
        g_telemetry.last_outcome = CaptureOutcome::Ok;
        g_telemetry.last_error_stage = CaptureErrorStage::None;
        g_telemetry.last_os_error = 0u;
    }
    g_telemetry.last_width = job.raw.width;
    g_telemetry.last_height = job.raw.height;
    g_telemetry.last_dxgi_format = job.raw.dxgi_format;
    g_telemetry.last_used_msaa_resolve = job.used_msaa_resolve;
    g_telemetry.last_used_fence = job.used_fence;
    g_telemetry.last_wrote_depth_z = stats.wrote_depth_z;
    g_telemetry.last_depth_status = (!stats.wrote_depth_z && depth_copy_failed)
        ? DepthCaptureStatus::EncodeFailed
        : job.depth_status;
    g_telemetry.last_encode_ms = stats.elapsed_seconds * 1000.0f;
    g_telemetry.last_primary_bytes = stats.primary_bytes;
    ++g_telemetry.captures_ok;
}

void update_in_flight_counter_locked() {
    uint32_t count = 0;
    for (const auto &s : g_slots) {
        if (s.in_flight) {
            ++count;
        }
    }
    g_in_flight_slots.store(count, std::memory_order_relaxed);
}

uint64_t slot_vram_bytes(const ReadbackSlot &s) {
    const uint64_t bpp = (s.typed_fmt == reshade::api::format::r16g16b16a16_float) ? 8ull : 4ull;
    const uint64_t plane_bytes = static_cast<uint64_t>(s.width) * s.height * bpp;
    uint64_t total = 0;
    if (s.staging.handle != 0) {
        total += plane_bytes;
    }
    if (s.resolve_temp.handle != 0) {
        total += plane_bytes;
    }
    if (s.depth_staging.handle != 0) {
        total += static_cast<uint64_t>(s.depth_width) * s.depth_height * 4ull;
    }
    return total;
}

void update_staging_vram_counter_locked() {
    uint64_t total = 0;
    for (const auto &s : g_slots) {
        total += slot_vram_bytes(s);
    }
    g_staging_vram_bytes.store(total, std::memory_order_relaxed);
}

const char *depth_not_saved_reason(DepthCaptureStatus status) noexcept {
    switch (status) {
    case DepthCaptureStatus::EffectsOff:      return "(effects off, set DepthCopyBeforeClears=1)";
    case DepthCaptureStatus::MsaaUnsupported: return "(MSAA depth unsupported)";
    case DepthCaptureStatus::NoDepthSrv:      return "(no depth buffer found)";
    case DepthCaptureStatus::PipelineInit:
    case DepthCaptureStatus::StagingAlloc:    return "(GPU copy failed)";
    case DepthCaptureStatus::MapFailed:       return "(readback failed)";
    case DepthCaptureStatus::UnsupportedApi:  return "(DirectX 11 or 12 required)";
    case DepthCaptureStatus::EncodeFailed:    return "(encode failed)";
    default:                                  return "(no depth buffer found)";
    }
}

void worker_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const DWORD my_tid = GetCurrentThreadId();
    for (;;) {
        PendingJob job;
        {
            std::unique_lock<std::mutex> lock(g_worker_mutex);
            const bool is_owner = (g_worker_tid == my_tid);
            if (g_job_queue.empty() && !g_worker_stop && is_owner) {
                g_worker_cv.wait_for(lock, kWorkerIdleTimeout, [my_tid] {
                    return g_worker_stop || g_worker_tid != my_tid || !g_job_queue.empty();
                });
            }
            const bool superseded = (g_worker_tid != my_tid) && g_worker_started;
            if (g_job_queue.empty() || superseded) {
                // Release the pinned module refcount once idle without touching a newer worker's handle.
                if (g_worker_tid == my_tid) {
                    if (g_worker_handle != nullptr) {
                        CloseHandle(g_worker_handle);
                        g_worker_handle = nullptr;
                    }
                    g_worker_tid = 0;
                    g_worker_started = false;
                }
                g_queue_depth.store(static_cast<uint32_t>(g_job_queue.size()), std::memory_order_relaxed);
                return;
            }
            job = std::move(g_job_queue.front());
            g_job_queue.pop_front();
            const size_t raw_sz = job.raw.pixels.size() + job.raw.depth_z.size() * sizeof(float);
            g_queued_raw_bytes = (g_queued_raw_bytes >= raw_sz) ? (g_queued_raw_bytes - raw_sz) : 0u;
            g_active_raw_bytes += raw_sz;
            g_queue_depth.store(static_cast<uint32_t>(g_job_queue.size()), std::memory_order_relaxed);
        }

        const size_t active_job_bytes = job.raw.pixels.size() + job.raw.depth_z.size() * sizeof(float);
        struct ActiveBytesGuard {
            PendingJob &job;
            size_t bytes;
            ~ActiveBytesGuard() {
                std::vector<uint8_t>().swap(job.raw.pixels);
                std::vector<float>().swap(job.raw.depth_z);
                std::lock_guard<std::mutex> lock(g_worker_mutex);
                g_active_raw_bytes = (g_active_raw_bytes >= bytes) ? (g_active_raw_bytes - bytes) : 0u;
            }
        } active_guard{job, active_job_bytes};

        EncodeStats stats;
        std::string err;
        const uint8_t *bn = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_blue_noise_mutex);
            if (g_blue_noise_ptr != nullptr && g_blue_noise_size == kBlueNoiseBytes) {
                bn = g_blue_noise_ptr;
            }
        }

        bool ok = false;
        bool caught_oom = false;
        try {
            ok = encode_and_write_capture(job.raw, job.opts, bn, stats, err);
        } catch (const std::bad_alloc &) {
            caught_oom = true;
            err = "not enough memory to encode image";
        } catch (const std::exception &e) {
            err = e.what();
        } catch (...) {
            err = "unexpected capture error";
        }

        if (ok) {
            const std::filesystem::path saved_name = stats.written_primary_path.empty()
                ? job.opts.output_path.filename()
                : stats.written_primary_path.filename();
            const std::string fname = path_to_utf8(saved_name);
            const double mb = static_cast<double>(stats.primary_bytes) / (1024.0 * 1024.0);
            const bool is_exr = (job.opts.export_format == ExportFormat::ExrHdr16);
            const char *z_note = (is_exr && stats.wrote_depth_z) ? " + Z" : "";
            const bool has_sdr_err = !stats.sdr_copy_error.empty();
            const bool has_depth_err = !stats.depth_copy_error.empty();
            const bool depth_not_saved = job.opts.include_depth && !stats.wrote_depth_z;
            const bool has_warning = has_sdr_err || has_depth_err || depth_not_saved;
            const bool has_companions = (stats.sdr_copy_bytes > 0) || (stats.depth_copy_bytes > 0);

            std::string msg = "Saved ";
            msg += fname;
            char part[64];
            if (!has_companions && !has_warning) {
                std::snprintf(part, sizeof(part), " (%.1f MB%s, %.2f s)", mb, z_note, stats.elapsed_seconds);
                msg += part;
            } else {
                std::snprintf(part, sizeof(part), " (%.1f MB%s)", mb, z_note);
                msg += part;
                if (stats.sdr_copy_bytes > 0) {
                    const double sdr_mb = static_cast<double>(stats.sdr_copy_bytes) / (1024.0 * 1024.0);
                    std::snprintf(part, sizeof(part), " + SDR (%.1f MB)", sdr_mb);
                    msg += part;
                }
                if (stats.depth_copy_bytes > 0) {
                    const double depth_mb = static_cast<double>(stats.depth_copy_bytes) / (1024.0 * 1024.0);
                    std::snprintf(part, sizeof(part), " + Depth (%.1f MB)", depth_mb);
                    msg += part;
                }
                if (has_companions && !has_warning) {
                    std::snprintf(part, sizeof(part), " in %.2f s", stats.elapsed_seconds);
                    msg += part;
                }
                if (has_sdr_err) {
                    msg += "; SDR copy failed, ";
                    msg += stats.sdr_copy_error;
                }
                if (has_depth_err) {
                    msg += ", depth not saved, ";
                    msg += stats.depth_copy_error;
                } else if (depth_not_saved) {
                    msg += ", depth not saved ";
                    msg += depth_not_saved_reason(job.depth_status);
                }
            }
            set_status(msg, false, has_warning);
            record_capture_success(job, stats, has_sdr_err, has_depth_err);
            if (has_warning) {
                SU_WARN("%s", msg.c_str());
            } else {
                SU_LOG("%s", msg.c_str());
            }
        } else {
            const CaptureErrorStage err_stage = caught_oom
                ? CaptureErrorStage::EncodeOom
                : map_encode_error_stage(stats.error_stage);
            record_capture_failure(
                CaptureOutcome::Failed,
                err_stage,
                stats.last_os_error,
                job.raw.width,
                job.raw.height,
                job.raw.dxgi_format,
                job.used_msaa_resolve,
                job.used_fence);
            const std::string msg = "Capture failed: " + err;
            set_status(msg, false, true);
            SU_WARN("%s", msg.c_str());
        }
    }
}

DWORD WINAPI worker_thread_proc(LPVOID param) {
    HMODULE pinned = static_cast<HMODULE>(param);
    worker_loop();
    FreeLibraryAndExitThread(pinned, 0);
}

bool ensure_worker_started_locked() {
    if (g_capture_shutting_down.load(std::memory_order_acquire)) {
        return false;
    }
    if (g_worker_started) {
        return true;
    }
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(&worker_thread_proc),
            &pinned)) {
        return false;
    }
    g_worker_stop = false;
    DWORD tid = 0;
    g_worker_handle = CreateThread(nullptr, 0, worker_thread_proc, pinned, 0, &tid);
    if (g_worker_handle != nullptr) {
        g_worker_tid = tid;
        g_worker_started = true;
        return true;
    }
    FreeLibrary(pinned);
    return false;
}

bool queue_has_capacity_locked(size_t incoming_bytes) {
    if (g_job_queue.size() >= kMaxQueuedJobs || incoming_bytes > kMaxSingleCaptureRawBytes) {
        return false;
    }
    const size_t in_flight_bytes = g_active_raw_bytes + g_queued_raw_bytes;
    // Allow one capture through when completely idle (including > 512 MiB hotsamples),
    // but bound combined active + queued memory whenever another job is still encoding.
    if (in_flight_bytes > 0u &&
        (incoming_bytes > kMaxQueuedRawBytes || in_flight_bytes > kMaxQueuedRawBytes - incoming_bytes)) {
        return false;
    }
    return true;
}

uint32_t to_dxgi_code(reshade::api::format fmt, uint32_t &pixel_stride) {
    using F = reshade::api::format;
    switch (fmt) {
    case F::r16g16b16a16_float:
        pixel_stride = 8;
        return 10;
    case F::r10g10b10a2_unorm:
        pixel_stride = 4;
        return 24;
    case F::b10g10r10a2_unorm:
        pixel_stride = 4;
        return 240;
    case F::b8g8r8a8_unorm:
    case F::b8g8r8a8_unorm_srgb:
    case F::b8g8r8x8_unorm:
    case F::b8g8r8x8_unorm_srgb:
        pixel_stride = 4;
        return 87;
    case F::r8g8b8a8_unorm:
    case F::r8g8b8a8_unorm_srgb:
    case F::r8g8b8x8_unorm:
    case F::r8g8b8x8_unorm_srgb:
        pixel_stride = 4;
        return 28;
    default:
        pixel_stride = 0;
        return 0;
    }
}

void wait_slot_gpu_locked(reshade::api::device *dev, ReadbackSlot &slot, reshade::api::command_queue *fallback_queue) {
    if (!slot.in_flight || dev == nullptr) {
        return;
    }
    if (slot.fence_signaled && slot.fence.handle != 0 && dev->wait(slot.fence, slot.fence_value)) {
        return;
    }
    reshade::api::command_queue *q = (slot.queue != nullptr) ? slot.queue : fallback_queue;
    if (q != nullptr) {
        if (slot.needs_fence_signal) {
            q->flush_immediate_command_list();
            slot.needs_fence_signal = false;
        }
        q->wait_idle();
    }
}

void destroy_slot_locked(reshade::api::device *dev, ReadbackSlot &slot) {
    if (dev != nullptr) {
        wait_slot_gpu_locked(dev, slot, g_slot_queue);
        if (slot.resolve_temp.handle != 0) {
            dev->destroy_resource(slot.resolve_temp);
        }
        if (slot.staging.handle != 0) {
            dev->destroy_resource(slot.staging);
        }
        if (slot.depth_staging.handle != 0) {
            dev->destroy_resource(slot.depth_staging);
        }
        if (slot.fence.handle != 0) {
            dev->destroy_fence(slot.fence);
        }
    }
    slot = ReadbackSlot{};
    update_staging_vram_counter_locked();
    update_in_flight_counter_locked();
}

void signal_slots_locked(reshade::api::command_queue *fallback_queue, bool only_prior_frames, uint64_t frame_index) {
    reshade::api::command_queue *flushed[kMaxStagingSlots] = {};
    size_t flushed_count = 0;
    for (auto &slot : g_slots) {
        if (!slot.in_flight || !slot.needs_fence_signal) {
            continue;
        }
        if (only_prior_frames && frame_index <= slot.last_used_frame) {
            continue;
        }
        reshade::api::command_queue *q = (slot.queue != nullptr) ? slot.queue : fallback_queue;
        if (q != nullptr) {
            bool already_flushed = false;
            for (size_t i = 0; i < flushed_count; ++i) {
                if (flushed[i] == q) {
                    already_flushed = true;
                    break;
                }
            }
            if (!already_flushed) {
                q->flush_immediate_command_list();
                if (flushed_count < kMaxStagingSlots) {
                    flushed[flushed_count++] = q;
                }
            }
        }
        slot.needs_fence_signal = false;
        if (q != nullptr && slot.fence.handle != 0) {
            const uint64_t target = ++g_next_fence_value;
            if (q->signal(slot.fence, target)) {
                slot.fence_value = target;
                slot.fence_signaled = true;
                slot.used_fence = true;
            }
        }
    }
}

void harvest_slot_locked(reshade::api::device *dev, ReadbackSlot &slot) {
    const bool copy_depth = slot.has_depth_copy;
    slot.has_depth_copy = false;
    if (dev == nullptr || !slot.in_flight || slot.staging.handle == 0) {
        slot.in_flight = false;
        slot.needs_fence_signal = false;
        slot.fence_signaled = false;
        update_in_flight_counter_locked();
        return;
    }
    slot.in_flight = false;
    slot.needs_fence_signal = false;
    slot.fence_signaled = false;
    update_in_flight_counter_locked();

    uint32_t px_stride = 0;
    const uint32_t dxgi_fmt = to_dxgi_code(slot.typed_fmt, px_stride);
    if (dxgi_fmt == 0 || px_stride == 0) {
        set_status("Capture failed: unsupported back buffer format", false, true);
        record_capture_failure(
            CaptureOutcome::Failed, CaptureErrorStage::UnsupportedFormat, 0,
            slot.width, slot.height, 0, slot.used_msaa_resolve, slot.used_fence);
        return;
    }

    const size_t depth_bytes = (copy_depth && slot.depth_staging.handle != 0 &&
                                slot.depth_width == slot.width && slot.depth_height == slot.height)
        ? (static_cast<size_t>(slot.width) * slot.height * sizeof(float))
        : 0u;
    const size_t expected_bytes = static_cast<size_t>(slot.width) * px_stride * slot.height + depth_bytes;
    {
        std::lock_guard<std::mutex> wlock(g_worker_mutex);
        if (!queue_has_capacity_locked(expected_bytes)) {
            set_status("Capture skipped: still saving previous screenshots", false, true);
            record_capture_failure(
                CaptureOutcome::DroppedQueueFull, CaptureErrorStage::None, 0,
                slot.width, slot.height, dxgi_fmt, slot.used_msaa_resolve, slot.used_fence);
            SU_WARN("encoder queue full, skipping frame");
            return;
        }
    }

    RawCaptureData raw;
    raw.width = slot.width;
    raw.height = slot.height;
    raw.dxgi_format = dxgi_fmt;
    raw.color_kind = slot.color_kind;
    raw.sdr_is_linear = slot.sdr_is_linear;
    raw.pixel_stride = px_stride;
    raw.row_stride = slot.width * px_stride;

    {
        reshade::api::subresource_data mapped{};
        if (!dev->map_texture_region(slot.staging, 0, nullptr, reshade::api::map_access::read_only, &mapped) || mapped.data == nullptr) {
            set_status("Capture failed: could not read GPU frame", false, true);
            record_capture_failure(
                CaptureOutcome::Failed, CaptureErrorStage::MapFailed, 0,
                slot.width, slot.height, dxgi_fmt, slot.used_msaa_resolve, slot.used_fence);
            SU_WARN("map_texture_region failed");
            return;
        }

        struct UnmapGuard {
            reshade::api::device *d;
            reshade::api::resource res;
            ~UnmapGuard() { d->unmap_texture_region(res, 0); }
        } unmap_guard{dev, slot.staging};

        if (mapped.row_pitch < raw.row_stride) {
            set_status("Capture failed: unexpected GPU frame layout", false, true);
            record_capture_failure(
                CaptureOutcome::Failed, CaptureErrorStage::InvalidRowPitch, 0,
                slot.width, slot.height, dxgi_fmt, slot.used_msaa_resolve, slot.used_fence);
            SU_WARN("map_texture_region returned invalid row_pitch=%u (expected at least %u)", mapped.row_pitch, raw.row_stride);
            return;
        }

        try {
            raw.pixels.resize(static_cast<size_t>(raw.row_stride) * slot.height);
        } catch (const std::bad_alloc &) {
            set_status("Capture failed: not enough memory for frame buffer", false, true);
            record_capture_failure(
                CaptureOutcome::Failed, CaptureErrorStage::HostOom, 0,
                slot.width, slot.height, dxgi_fmt, slot.used_msaa_resolve, slot.used_fence);
            SU_WARN("out of memory resizing capture buffer (%ux%u)", slot.width, slot.height);
            return;
        }

        const uint8_t *src = static_cast<const uint8_t *>(mapped.data);
        for (uint32_t y = 0; y < slot.height; ++y) {
            std::memcpy(
                raw.pixels.data() + static_cast<size_t>(y) * raw.row_stride,
                src + static_cast<size_t>(y) * mapped.row_pitch,
                raw.row_stride);
        }
    }

    DepthCaptureStatus depth_status = slot.depth_status;
    if (depth_bytes > 0) {
        reshade::api::subresource_data mapped_z{};
        if (dev->map_texture_region(slot.depth_staging, 0, nullptr, reshade::api::map_access::read_only, &mapped_z) &&
            mapped_z.data != nullptr) {
            struct ZUnmapGuard {
                reshade::api::device *d;
                reshade::api::resource res;
                ~ZUnmapGuard() { d->unmap_texture_region(res, 0); }
            } z_guard{dev, slot.depth_staging};

            const size_t z_row_bytes = static_cast<size_t>(slot.width) * sizeof(float);
            if (mapped_z.row_pitch >= z_row_bytes) {
                try {
                    raw.depth_z.resize(static_cast<size_t>(slot.width) * slot.height);
                    const uint8_t *zsrc = static_cast<const uint8_t *>(mapped_z.data);
                    for (uint32_t y = 0; y < slot.height; ++y) {
                        std::memcpy(
                            raw.depth_z.data() + static_cast<size_t>(y) * slot.width,
                            zsrc + static_cast<size_t>(y) * mapped_z.row_pitch,
                            z_row_bytes);
                    }
                    depth_status = DepthCaptureStatus::Ok;
                } catch (const std::bad_alloc &) {
                    raw.depth_z.clear();
                    depth_status = DepthCaptureStatus::MapFailed;
                    SU_WARN("out of memory allocating depth buffer copy; skipping depth map");
                }
            } else {
                depth_status = DepthCaptureStatus::MapFailed;
                SU_WARN("depth staging returned invalid row_pitch=%u (expected at least %zu)", mapped_z.row_pitch, z_row_bytes);
            }
        } else {
            depth_status = DepthCaptureStatus::MapFailed;
            SU_WARN("failed to map depth staging texture; skipping depth map");
        }
    }

    {
        std::lock_guard<std::mutex> wlock(g_worker_mutex);
        const size_t raw_sz = raw.pixels.size() + raw.depth_z.size() * sizeof(float);
        if (!queue_has_capacity_locked(raw_sz)) {
            set_status("Capture skipped: still saving previous screenshots", false, true);
            record_capture_failure(
                CaptureOutcome::DroppedQueueFull, CaptureErrorStage::None, 0,
                slot.width, slot.height, dxgi_fmt, slot.used_msaa_resolve, slot.used_fence);
            SU_WARN("encoder queue full, skipping frame");
            return;
        }
        if (!ensure_worker_started_locked()) {
            const uint32_t os_err = GetLastError();
            set_status("Capture failed: could not start background encoder", false, true);
            record_capture_failure(
                CaptureOutcome::Failed, CaptureErrorStage::WorkerStart, os_err,
                slot.width, slot.height, dxgi_fmt, slot.used_msaa_resolve, slot.used_fence);
            SU_WARN("failed to start capture worker thread (error=%u)", os_err);
            return;
        }
        try {
            g_job_queue.push_back(PendingJob{std::move(raw), slot.opts, slot.used_msaa_resolve, slot.used_fence, depth_status});
        } catch (const std::bad_alloc &) {
            set_status("Capture failed: not enough memory to queue frame", false, true);
            record_capture_failure(
                CaptureOutcome::Failed, CaptureErrorStage::HostOom, 0,
                slot.width, slot.height, dxgi_fmt, slot.used_msaa_resolve, slot.used_fence);
            SU_WARN("out of memory queueing capture job (%ux%u)", slot.width, slot.height);
            return;
        }
        g_queued_raw_bytes += raw_sz;
        g_queue_depth.store(static_cast<uint32_t>(g_job_queue.size()), std::memory_order_relaxed);
    }
    g_worker_cv.notify_one();
}

std::filesystem::path build_capture_path(const Settings &s, ExportFormat effective_fmt, bool hdr_source) {
    SYSTEMTIME t{};
    GetLocalTime(&t);
    std::wstring stem = get_process_exe_path().stem().wstring();
    if (stem.empty()) {
        stem = L"capture";
    }
    if (stem.size() > 64) {
        stem.resize(64);
        // Never leave a trailing UTF-16 high surrogate when truncating astral characters.
        if (!stem.empty() && stem.back() >= 0xD800u && stem.back() <= 0xDBFFu) {
            stem.pop_back();
        }
    }

    const wchar_t *tag = hdr_source ? L"hdr" : L"sdr";
    const wchar_t *ext = L".png";
    if (effective_fmt == ExportFormat::ExrHdr16) {
        ext = L".exr";
    } else if (effective_fmt == ExportFormat::JxlSdr8 ||
               effective_fmt == ExportFormat::JxlSdr12 ||
               effective_fmt == ExportFormat::JxlHdr) {
        ext = L".jxl";
    }
    if (is_sdr_export_format(effective_fmt)) {
        tag = L"sdr";
    }

    const uint64_t stamp_key =
        (static_cast<uint64_t>(t.wYear) * 10000000000000ull) +
        (static_cast<uint64_t>(t.wMonth) * 100000000000ull) +
        (static_cast<uint64_t>(t.wDay) * 1000000000ull) +
        (static_cast<uint64_t>(t.wHour) * 10000000ull) +
        (static_cast<uint64_t>(t.wMinute) * 100000ull) +
        (static_cast<uint64_t>(t.wSecond) * 1000ull) +
        static_cast<uint64_t>(t.wMilliseconds);
    const uint64_t prev_key = g_last_stamp_key.exchange(stamp_key, std::memory_order_acq_rel);
    const uint32_t seq = (prev_key == stamp_key)
        ? g_same_ms_seq.fetch_add(1u, std::memory_order_acq_rel)
        : (g_same_ms_seq.store(1u, std::memory_order_release), 0u);

    wchar_t stamp[72];
    if (seq > 0) {
        swprintf_s(
            stamp,
            L"_%04u%02u%02u_%02u%02u%02u_%03u_%u_%ls",
            t.wYear, t.wMonth, t.wDay,
            t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
            seq, tag);
    } else {
        swprintf_s(
            stamp,
            L"_%04u%02u%02u_%02u%02u%02u_%03u_%ls",
            t.wYear, t.wMonth, t.wDay,
            t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
            tag);
    }

    const std::filesystem::path dir = resolve_output_dir(s);
    const std::wstring base = stem + stamp;
    return dir / (base + ext);
}

} // namespace

void set_blue_noise_data(const uint8_t *data, size_t bytes) {
    if (data != nullptr && bytes > 0) {
        std::lock_guard<std::mutex> lock(g_blue_noise_mutex);
        g_blue_noise_ptr = data;
        g_blue_noise_size = bytes;
    }
}

void request_capture() {
    g_capture_requested.store(true, std::memory_order_release);
}

bool is_capture_requested() {
    return g_capture_requested.load(std::memory_order_acquire);
}

void signal_pending_capture_fences(reshade::api::command_queue *queue) {
    std::lock_guard<std::mutex> lock(g_slot_mutex);
    signal_slots_locked(queue, false, 0);
}

void on_capture_frame_poll(reshade::api::device *dev, reshade::api::command_queue *queue, uint64_t frame_index) {
    if (dev == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_slot_mutex);
    if (dev != g_slot_device) {
        return;
    }
    signal_slots_locked(queue != nullptr ? queue : g_slot_queue, true, frame_index);

    for (auto &slot : g_slots) {
        if (slot.in_flight) {
            if (slot.fence_signaled && slot.fence.handle != 0) {
                if (dev->get_completed_fence_value(slot.fence) >= slot.fence_value) {
                    harvest_slot_locked(dev, slot);
                }
            } else if (!slot.needs_fence_signal && frame_index >= slot.harvest_frame) {
                wait_slot_gpu_locked(dev, slot, queue != nullptr ? queue : g_slot_queue);
                harvest_slot_locked(dev, slot);
            }
        } else if ((slot.staging.handle != 0 || slot.depth_staging.handle != 0 || slot.resolve_temp.handle != 0) &&
                   frame_index >= slot.last_used_frame + kStagingIdleFrames) {
            destroy_slot_locked(dev, slot);
        }
    }
}

bool consume_capture_if_requested(
    reshade::api::command_queue *queue,
    reshade::api::command_list *cmd,
    reshade::api::swapchain *sc,
    reshade::api::resource source_res,
    reshade::api::resource_usage current_usage,
    uint64_t frame_index,
    reshade::api::resource depth_source,
    DepthCaptureStatus depth_status) {
    if (!g_capture_requested.exchange(false, std::memory_order_acq_rel)) {
        return false;
    }
    if (queue == nullptr || sc == nullptr || source_res.handle == 0) {
        set_status("Capture failed: game display not ready", false, true);
        record_capture_failure(CaptureOutcome::Failed, CaptureErrorStage::SwapchainNotReady);
        return false;
    }

    reshade::api::device *dev = sc->get_device();
    if (dev == nullptr) {
        set_status("Capture failed: game display not ready", false, true);
        record_capture_failure(CaptureOutcome::Failed, CaptureErrorStage::SwapchainNotReady);
        return false;
    }

    std::lock_guard<std::mutex> lock(g_slot_mutex);
    if (g_slot_device != nullptr && g_slot_device != dev) {
        for (auto &s : g_slots) {
            if (s.in_flight) {
                wait_slot_gpu_locked(g_slot_device, s, g_slot_queue);
                harvest_slot_locked(g_slot_device, s);
            }
            destroy_slot_locked(g_slot_device, s);
        }
        g_slot_device = nullptr;
        g_slot_queue = nullptr;
    }

    reshade::api::command_list *const imm_cmd = queue->get_immediate_command_list();
    if (cmd == nullptr) {
        cmd = imm_cmd;
    }
    if (cmd == nullptr || imm_cmd == nullptr || cmd != imm_cmd) {
        set_status("Capture failed: game display not ready", false, true);
        record_capture_failure(CaptureOutcome::Failed, CaptureErrorStage::SwapchainNotReady);
        return false;
    }

    const auto desc = dev->get_resource_desc(source_res);
    if (desc.type != reshade::api::resource_type::texture_2d || desc.texture.width == 0 || desc.texture.height == 0) {
        set_status("Capture failed: game display not ready", false, true);
        record_capture_failure(CaptureOutcome::Failed, CaptureErrorStage::SwapchainNotReady);
        return false;
    }
    const auto typed_fmt = reshade::api::format_to_default_typed(desc.texture.format, 0);
    const auto res_fmt = reshade::api::format_to_default_typed(desc.texture.format, -1);
    uint32_t px_stride = 0;
    const uint32_t dxgi_fmt = to_dxgi_code(typed_fmt, px_stride);
    if (dxgi_fmt == 0 || px_stride == 0) {
        set_status("Capture failed: unsupported back buffer format", false, true);
        record_capture_failure(
            CaptureOutcome::Failed, CaptureErrorStage::UnsupportedFormat, 0,
            desc.texture.width, desc.texture.height, 0);
        return false;
    }
    const size_t max_bytes_per_px = static_cast<size_t>(px_stride) + sizeof(float);
    if (desc.texture.width > std::numeric_limits<uint32_t>::max() / px_stride ||
        static_cast<size_t>(desc.texture.width) > std::numeric_limits<size_t>::max() / max_bytes_per_px ||
        static_cast<size_t>(desc.texture.height) > std::numeric_limits<size_t>::max() / (static_cast<size_t>(desc.texture.width) * max_bytes_per_px)) {
        set_status("Capture failed: game display not ready", false, true);
        record_capture_failure(CaptureOutcome::Failed, CaptureErrorStage::SwapchainNotReady);
        return false;
    }

    g_slot_device = dev;
    g_slot_queue = queue;

    ReadbackSlot *chosen = nullptr;
    for (auto &s : g_slots) {
        if (!s.in_flight) {
            chosen = &s;
            break;
        }
    }
    if (chosen == nullptr) {
        // Reclaim the oldest in-flight slot to minimize GPU stall and preserve capture order.
        ReadbackSlot *oldest = &g_slots[0];
        for (size_t i = 1; i < kMaxStagingSlots; ++i) {
            if (g_slots[i].last_used_frame < oldest->last_used_frame) {
                oldest = &g_slots[i];
            }
        }
        wait_slot_gpu_locked(dev, *oldest, queue);
        harvest_slot_locked(dev, *oldest);
        chosen = oldest;
    }

    const bool need_resolve = (desc.texture.samples > 1);
    if (!need_resolve && chosen->resolve_temp.handle != 0) {
        dev->destroy_resource(chosen->resolve_temp);
        chosen->resolve_temp = {0};
        chosen->resolve_fmt = reshade::api::format::unknown;
        update_staging_vram_counter_locked();
    }

    const bool need_realloc =
        chosen->staging.handle == 0 ||
        chosen->width != desc.texture.width ||
        chosen->height != desc.texture.height ||
        chosen->typed_fmt != typed_fmt ||
        (need_resolve && (chosen->resolve_temp.handle == 0 || chosen->resolve_fmt != res_fmt));

    if (need_realloc) {
        const reshade::api::fence existing_fence = chosen->fence;
        chosen->fence = {0};
        destroy_slot_locked(dev, *chosen);
        chosen->fence = existing_fence;

        if (need_resolve) {
            const reshade::api::resource_desc res_desc(
                desc.texture.width,
                desc.texture.height,
                1,
                1,
                res_fmt,
                1,
                reshade::api::memory_heap::default_,
                reshade::api::resource_usage::resolve_dest | reshade::api::resource_usage::copy_source);
            if (!dev->create_resource(res_desc, nullptr, reshade::api::resource_usage::resolve_dest, &chosen->resolve_temp)) {
                set_status("Capture failed: could not allocate GPU resolve buffer", false, true);
                record_capture_failure(
                    CaptureOutcome::Failed, CaptureErrorStage::ResolveAlloc, 0,
                    desc.texture.width, desc.texture.height, dxgi_fmt, true, false);
                return false;
            }
            chosen->resolve_fmt = res_fmt;
        }

        const reshade::api::resource_desc rb_desc(
            desc.texture.width,
            desc.texture.height,
            1,
            1,
            typed_fmt,
            1,
            reshade::api::memory_heap::readback,
            reshade::api::resource_usage::copy_dest);
        if (!dev->create_resource(rb_desc, nullptr, reshade::api::resource_usage::copy_dest, &chosen->staging)) {
            if (chosen->resolve_temp.handle != 0) {
                dev->destroy_resource(chosen->resolve_temp);
                chosen->resolve_temp = {0};
                chosen->resolve_fmt = reshade::api::format::unknown;
            }
            set_status("Capture failed: could not allocate GPU readback buffer", false, true);
            record_capture_failure(
                CaptureOutcome::Failed, CaptureErrorStage::ReadbackAlloc, 0,
                desc.texture.width, desc.texture.height, dxgi_fmt, need_resolve, false);
            SU_WARN("failed to allocate %ux%u readback texture", desc.texture.width, desc.texture.height);
            return false;
        }
        chosen->width = desc.texture.width;
        chosen->height = desc.texture.height;
        chosen->typed_fmt = typed_fmt;
        update_staging_vram_counter_locked();
    }

    if (chosen->fence.handle == 0) {
        dev->create_fence(0, reshade::api::fence_flags::none, &chosen->fence);
    }

    if (need_resolve) {
        if (current_usage != reshade::api::resource_usage::resolve_source) {
            cmd->barrier(source_res, current_usage, reshade::api::resource_usage::resolve_source);
        }
        cmd->resolve_texture_region(source_res, 0, nullptr, chosen->resolve_temp, 0, 0, 0, 0, res_fmt);
        if (current_usage != reshade::api::resource_usage::resolve_source) {
            cmd->barrier(source_res, reshade::api::resource_usage::resolve_source, current_usage);
        }
        cmd->barrier(chosen->resolve_temp, reshade::api::resource_usage::resolve_dest, reshade::api::resource_usage::copy_source);
        cmd->copy_texture_region(chosen->resolve_temp, 0, nullptr, chosen->staging, 0, nullptr);
        cmd->barrier(chosen->resolve_temp, reshade::api::resource_usage::copy_source, reshade::api::resource_usage::resolve_dest);
    } else {
        if (current_usage != reshade::api::resource_usage::copy_source) {
            cmd->barrier(source_res, current_usage, reshade::api::resource_usage::copy_source);
        }
        cmd->copy_texture_region(source_res, 0, nullptr, chosen->staging, 0, nullptr);
        if (current_usage != reshade::api::resource_usage::copy_source) {
            cmd->barrier(source_res, reshade::api::resource_usage::copy_source, current_usage);
        }
    }

    const Settings s = get_settings_snapshot();
    const auto upg = get_swapchain_upgrade_state(sc);
    const HookTelemetry hk = get_hook_telemetry();
    chosen->sc = sc;
    chosen->queue = queue;
    chosen->dxgi_format = dxgi_fmt;
    chosen->color_kind = classify_swapchain_color(sc);
    chosen->sdr_is_linear = (chosen->color_kind == SourceColorKind::Srgb) &&
                            ((upg.upgraded && upg.srgb_rtv_seen) ||
                             (!upg.upgraded && typed_fmt == reshade::api::format::r16g16b16a16_float));
    chosen->used_msaa_resolve = need_resolve;
    chosen->used_fence = false;

    const bool is_hdr_source = (chosen->color_kind != SourceColorKind::Srgb);
    const ExportFormat effective_fmt = resolve_effective_export_format(s, is_hdr_source, typed_fmt);
    const SdrCopyFormat eff_sdr_copy = resolve_effective_sdr_copy_format(s, is_hdr_source, hk.native_hdr_display);

    chosen->opts.export_format = effective_fmt;
    chosen->opts.exr_compression = s.exr_compression;
    chosen->opts.jxl_quality = s.jxl_quality;
    chosen->opts.exr_primaries = s.exr_primaries;
    const bool depth_api_ok =
        (dev->get_api() == reshade::api::device_api::d3d11 ||
         dev->get_api() == reshade::api::device_api::d3d12);
    const bool want_depth_z = depth_api_ok && s.include_depth;
    chosen->opts.include_depth = want_depth_z;
    chosen->has_depth_copy = false;
    chosen->depth_status = want_depth_z
        ? depth_status
        : (s.include_depth ? DepthCaptureStatus::UnsupportedApi : DepthCaptureStatus::Off);
    if (!want_depth_z && chosen->depth_staging.handle != 0) {
        dev->destroy_resource(chosen->depth_staging);
        chosen->depth_staging = {0};
        chosen->depth_width = 0;
        chosen->depth_height = 0;
        update_staging_vram_counter_locked();
    }
    if (want_depth_z && depth_source.handle != 0) {
        const auto d_desc = dev->get_resource_desc(depth_source);
        if (d_desc.texture.width == desc.texture.width && d_desc.texture.height == desc.texture.height) {
            if (chosen->depth_staging.handle != 0 &&
                (chosen->depth_width != desc.texture.width || chosen->depth_height != desc.texture.height)) {
                dev->destroy_resource(chosen->depth_staging);
                chosen->depth_staging = {0};
                chosen->depth_width = 0;
                chosen->depth_height = 0;
            }
            if (chosen->depth_staging.handle == 0) {
                const reshade::api::resource_desc drb_desc(
                    desc.texture.width,
                    desc.texture.height,
                    1,
                    1,
                    reshade::api::format::r32_float,
                    1,
                    reshade::api::memory_heap::readback,
                    reshade::api::resource_usage::copy_dest);
                if (dev->create_resource(drb_desc, nullptr, reshade::api::resource_usage::copy_dest, &chosen->depth_staging)) {
                    chosen->depth_width = desc.texture.width;
                    chosen->depth_height = desc.texture.height;
                }
            }
            if (chosen->depth_staging.handle != 0) {
                cmd->copy_texture_region(depth_source, 0, nullptr, chosen->depth_staging, 0, nullptr);
                chosen->has_depth_copy = true;
                chosen->depth_status = DepthCaptureStatus::Ok;
            } else {
                chosen->depth_status = DepthCaptureStatus::StagingAlloc;
                SU_WARN("failed to allocate %ux%u depth readback texture", desc.texture.width, desc.texture.height);
            }
            update_staging_vram_counter_locked();
        } else {
            chosen->depth_status = DepthCaptureStatus::PipelineInit;
        }
    } else if (want_depth_z && chosen->depth_status == DepthCaptureStatus::Off) {
        chosen->depth_status = DepthCaptureStatus::NoDepthSrv;
    }
    chosen->opts.sdr_copy_format = eff_sdr_copy;
    chosen->opts.sdr_copy_depth = resolve_effective_sdr_copy_depth(s, eff_sdr_copy);
    chosen->opts.tone_curve = s.tone_curve;
    chosen->opts.exposure_ev = s.exposure_ev;
    chosen->opts.paper_white_nits = s.paper_white_nits;
    chosen->opts.reported_peak_nits = compute_effective_reported_peak_nits(s, hk.native_hdr_display, hk.real_display_peak_nits);
    chosen->opts.reported_min_nits = s.reported_min_nits;
    chosen->opts.dithering = true;
    chosen->opts.output_path = build_capture_path(s, effective_fmt, is_hdr_source);
    chosen->in_flight = true;
    chosen->fence_signaled = false;
    // Always flush the immediate command list before signaling or waiting, even without a GPU fence.
    chosen->needs_fence_signal = true;
    chosen->harvest_frame = frame_index + kReadbackDelayFrames;
    chosen->last_used_frame = frame_index;
    update_in_flight_counter_locked();
    set_status("Capturing...", true, false);
    return true;
}

void on_capture_destroy_swapchain(reshade::api::swapchain *sc, bool resize) {
    if (sc == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_slot_mutex);
    if (sc->get_device() != g_slot_device) {
        return;
    }
    bool canceled = false;
    for (auto &s : g_slots) {
        if (s.sc == sc) {
            if (s.in_flight) {
                wait_slot_gpu_locked(g_slot_device, s, g_slot_queue);
                if (resize) {
                    // Preserve completed GPU copies across hotsample un-resize or window resizes.
                    harvest_slot_locked(g_slot_device, s);
                } else {
                    canceled = true;
                }
            }
            s.in_flight = false;
            s.has_depth_copy = false;
            s.depth_status = DepthCaptureStatus::Off;
            s.needs_fence_signal = false;
            s.fence_signaled = false;
            s.sc = nullptr;
            if (!resize || slot_vram_bytes(s) > kOversizedStagingBytes) {
                destroy_slot_locked(g_slot_device, s);
            }
        }
    }
    update_in_flight_counter_locked();
    if (canceled) {
        set_status("Capture canceled: display mode changed", false, true);
        record_capture_failure(CaptureOutcome::CanceledClosed, CaptureErrorStage::None);
    }
}

void on_capture_destroy_command_queue(reshade::api::command_queue *queue) {
    if (queue == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_slot_mutex);
    bool any_in_flight = false;
    bool any_needs_flush = false;
    for (const auto &s : g_slots) {
        if (s.in_flight && (s.queue == queue || (s.queue == nullptr && queue == g_slot_queue))) {
            any_in_flight = true;
            any_needs_flush |= s.needs_fence_signal;
        }
    }
    if (any_in_flight) {
        if (any_needs_flush) {
            queue->flush_immediate_command_list();
        }
        queue->wait_idle();
        for (auto &s : g_slots) {
            if (s.in_flight && (s.queue == queue || (s.queue == nullptr && queue == g_slot_queue))) {
                harvest_slot_locked(g_slot_device, s);
            }
        }
    }
    for (auto &s : g_slots) {
        if (s.queue == queue) {
            s.queue = nullptr;
        }
    }
    if (queue == g_slot_queue) {
        g_slot_queue = nullptr;
    }
}

void on_capture_destroy_device(reshade::api::device *dev) {
    if (dev == nullptr) {
        return;
    }
    bool matched = false;
    {
        std::lock_guard<std::mutex> lock(g_slot_mutex);
        if (dev == g_slot_device) {
            for (auto &s : g_slots) {
                if (s.in_flight) {
                    wait_slot_gpu_locked(dev, s, g_slot_queue);
                    harvest_slot_locked(dev, s);
                }
                destroy_slot_locked(dev, s);
            }
            g_slot_device = nullptr;
            g_slot_queue = nullptr;
            matched = true;
        }
    }
    if (!matched) {
        return;
    }

    HANDLE to_join = nullptr;
    {
        std::lock_guard<std::mutex> wlock(g_worker_mutex);
        if (g_worker_started) {
            g_worker_stop = true;
            g_worker_started = false;
            g_worker_tid = 0;
            to_join = g_worker_handle;
            g_worker_handle = nullptr;
        }
    }
    g_worker_cv.notify_all();
    if (to_join != nullptr) {
        WaitForSingleObject(to_join, INFINITE);
        CloseHandle(to_join);
    }
}

void shutdown_capture_worker() {
    g_capture_shutting_down.store(true, std::memory_order_release);
    HANDLE to_close = nullptr;
    {
        std::lock_guard<std::mutex> wlock(g_worker_mutex);
        g_worker_stop = true;
        if (g_worker_started) {
            g_worker_started = false;
            g_worker_tid = 0;
            to_close = g_worker_handle;
            g_worker_handle = nullptr;
        }
    }
    g_worker_cv.notify_all();
    // Never WaitForSingleObject inside DllMain(DLL_PROCESS_DETACH); pinned worker decrements via FreeLibraryAndExitThread.
    if (to_close != nullptr) {
        CloseHandle(to_close);
    }
}

std::string get_last_capture_status() {
    std::lock_guard<std::mutex> lock(g_status_mutex);
    return g_last_status;
}

bool get_capture_toast(CaptureToast &out) {
    std::lock_guard<std::mutex> lock(g_status_mutex);
    if (!g_has_toast) {
        return false;
    }
    const double age = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_toast_time).count();
    const double timeout = g_toast_in_progress ? 10.0 : (g_toast_is_error ? 5.5 : 3.5);
    if (age >= timeout) {
        return false;
    }
    out.message = g_last_status;
    out.in_progress = g_toast_in_progress;
    out.is_error = g_toast_is_error;
    out.age_seconds = age;
    return true;
}

CaptureTelemetry get_capture_telemetry() {
    CaptureTelemetry out;
    {
        std::lock_guard<std::mutex> lock(g_telemetry_mutex);
        out = g_telemetry;
    }
    out.in_flight_slots = g_in_flight_slots.load(std::memory_order_relaxed);
    out.queue_depth = g_queue_depth.load(std::memory_order_relaxed);
    out.staging_vram_bytes = g_staging_vram_bytes.load(std::memory_order_relaxed);
    return out;
}

const char *capture_outcome_label(CaptureOutcome outcome) {
    switch (outcome) {
    case CaptureOutcome::Ok:                return "Ok";
    case CaptureOutcome::OkSdrCopyFailed:   return "OkSdrCopyFailed";
    case CaptureOutcome::OkDepthCopyFailed: return "OkDepthCopyFailed";
    case CaptureOutcome::Failed:            return "Failed";
    case CaptureOutcome::DroppedQueueFull:  return "DroppedQueueFull";
    case CaptureOutcome::CanceledClosed:    return "CanceledClosed";
    default:                                return "None";
    }
}

const char *capture_error_stage_label(CaptureErrorStage stage) {
    switch (stage) {
    case CaptureErrorStage::SwapchainNotReady:  return "SwapchainNotReady";
    case CaptureErrorStage::UnsupportedFormat:  return "UnsupportedFormat";
    case CaptureErrorStage::ResolveAlloc:       return "ResolveAlloc";
    case CaptureErrorStage::ReadbackAlloc:      return "ReadbackAlloc";
    case CaptureErrorStage::MapFailed:          return "MapFailed";
    case CaptureErrorStage::InvalidRowPitch:    return "InvalidRowPitch";
    case CaptureErrorStage::HostOom:            return "HostOom";
    case CaptureErrorStage::WorkerStart:        return "WorkerStart";
    case CaptureErrorStage::EncodeTempOpen:     return "EncodeTempOpen";
    case CaptureErrorStage::EncodeWrite:        return "EncodeWrite";
    case CaptureErrorStage::EncodeRename:       return "EncodeRename";
    case CaptureErrorStage::EncodeCodec:        return "EncodeCodec";
    case CaptureErrorStage::EncodeInvalidInput: return "EncodeInvalidInput";
    case CaptureErrorStage::EncodeOom:          return "EncodeOom";
    case CaptureErrorStage::EncodeSdrCopy:      return "EncodeSdrCopy";
    case CaptureErrorStage::EncodeDepthCopy:    return "EncodeDepthCopy";
    default:                                    return "None";
    }
}

} // namespace su
