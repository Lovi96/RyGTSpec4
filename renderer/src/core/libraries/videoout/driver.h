// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/frame_queue_trace.h"
#include "common/debug.h"
#include "common/polyfill_thread.h"
#include "core/libraries/videoout/video_out.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <queue>

namespace Vulkan {
struct Frame;
}

namespace Libraries::VideoOut {

struct VideoOutPort {
    SceVideoOutResolutionStatus resolution;
    std::array<VideoOutBuffer, MaxDisplayBuffers> buffer_slots;
    std::array<u64, MaxDisplayBuffers> buffer_labels; // should be contiguous in memory
    static_assert(sizeof(buffer_labels[0]) == 8u);
    std::array<BufferAttributeGroup, MaxDisplayBufferGroups> groups;
    FlipStatus flip_status;
    SceVideoOutVblankStatus vblank_status;
    std::vector<Kernel::OrbisKernelEqueue> flip_events;
    std::vector<Kernel::OrbisKernelEqueue> vblank_events;
    // FIX-GT7-271: serialize vblank delivery and subscriptions independently of flip-label waits.
    std::mutex vblank_mutex;
    std::mutex vo_mutex;
    std::mutex port_mutex;
    std::condition_variable vo_cv;
    std::condition_variable vblank_cv;
    std::atomic<int> flip_rate{0};
    int prev_index = -1;
    std::atomic<bool> is_open{false};
    bool is_hdr = false;

    s32 FindFreeGroup() const {
        s32 index = 0;
        while (index < groups.size() && groups[index].is_occupied) {
            index++;
        }
        return index;
    }

    bool IsVoLabel(const u64* address) const {
        const u64* start = &buffer_labels[0];
        const u64* end = &buffer_labels[MaxDisplayBuffers - 1];
        return address >= start && address <= end;
    }

    void WaitVoLabel(auto&& pred, auto&& on_timeout) {
        std::unique_lock lk{vo_mutex};
        while (!pred()) {
            if (vo_cv.wait_for(lk, std::chrono::seconds(5)) == std::cv_status::timeout && !pred()) {
                on_timeout();
            }
        }
    }

    void SignalVoLabel() {
        std::scoped_lock lk{vo_mutex};
        vo_cv.notify_one();
    }

    [[nodiscard]] int NumRegisteredBuffers() const {
        return std::count_if(buffer_slots.cbegin(), buffer_slots.cend(),
                             [](auto& buffer) { return buffer.group_index != -1; });
    }
};

struct ServiceThreadParams {
    u32 unknown;
    bool set_priority;
    u32 priority;
    bool set_affinity;
    u64 affinity;
};

class VideoOutDriver {
public:
    VideoOutDriver(u32 width, u32 height);
    ~VideoOutDriver();

    int Open(const ServiceThreadParams* params);
    void Close(s32 handle);

    VideoOutPort* GetPort(s32 handle);

    int RegisterBuffers(VideoOutPort* port, s32 startIndex, void* const* addresses, s32 bufferNum,
                        const BufferAttribute* attribute);
    int UnregisterBuffers(VideoOutPort* port, s32 attributeIndex);
    int ChangeBufferAttribute(VideoOutPort* port, s32 bufferIndex,
                              const BufferAttribute* attribute);

    u64 AntiLagInput();
    bool SubmitFlip(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop = false,
                    u64 anti_lag_frame = 0);

    /// PERF-111: with SHADGT_FPS_LOCK a game's submit-and-flip returns once the frames it
    /// submitted before are on screen, so it runs one frame ahead of the screen instead of as
    /// many as it has display buffers for (GT7 queued three: ~100 ms more input lag).
    void NoteEopFlipRequested();
    void PaceFlipSubmit();

private:
    struct Request {
        Vulkan::Frame* frame;
        VideoOutPort* port;
        s64 flip_arg;
        s32 index;
        bool eop;
        u64 anti_lag_frame{};
        Common::FrameQueueTrace::Ticket trace{};
#ifndef NDEBUG
        std::chrono::steady_clock::time_point submitted{}; // PERF-DIAG-002
#endif

        operator bool() const noexcept {
            return frame != nullptr;
        }
    };

    void Flip(const Request& req);
    void DrawBlankFrame(); // Video port out not open
    bool DrawLastFrame();  // Used when there is no flip request
    void SubmitFlipInternal(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop,
                            Common::FrameQueueTrace::Ticket trace, u64 anti_lag_frame);
    void PresentThread(std::stop_token token);
    void VblankThread(std::stop_token token, std::chrono::nanoseconds period);
    void DeliverVblank();

    std::mutex mutex;
    std::condition_variable request_cv;
    VideoOutPort main_port{};
    std::jthread present_thread;
    std::queue<Request> requests;
    // PERF-111: EOP flips requested and not shown yet.
    std::atomic<s32> eop_flips_in_flight{0};
    /// PERF-GTS-410: flips queued in `requests` now (read without the mutex for pacing).
    std::atomic<u32> request_depth{0};
    std::mutex pace_mutex;
    std::condition_variable pace_cv;
};

} // namespace Libraries::VideoOut
