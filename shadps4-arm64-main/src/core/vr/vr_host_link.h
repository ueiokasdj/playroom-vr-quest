// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

#include "common/types.h"
#include "core/vr/vr_protocol.h"

namespace Core::Vr {

/// The images the host wants frames delivered in. The file descriptors belong to the receiver.
struct HostBuffers {
    std::array<int, Protocol::MaxBuffers> fds{-1, -1, -1, -1};
    u32 count{};
    u32 width{};
    u32 height{};
    u32 stride{};
};

/// Connection to the application that owns the real headset: head poses come in, finished
/// frames go out.
class HostLink {
public:
    static HostLink& Instance();

    /// Connects to the host named by SHADPS4_VR_SOCKET. Returns false when there is none.
    bool Start();

    bool IsConnected() const {
        return connected.load(std::memory_order_relaxed);
    }

    /// Waits for the host to offer its buffers. They are handed out once.
    std::optional<HostBuffers> TakeBuffers(std::chrono::milliseconds timeout);

    bool SendFrame(const Protocol::Frame& frame);

    /// The TV picture: whether the host wants it, and the size and rate it wants at most.
    bool SocialWanted() const {
        return social_wanted.load(std::memory_order_relaxed) && IsConnected();
    }
    u32 SocialMaxWidth() const {
        return social_max_width.load(std::memory_order_relaxed);
    }
    u32 SocialMaxHeight() const {
        return social_max_height.load(std::memory_order_relaxed);
    }
    u32 SocialMaxRate() const {
        return social_max_rate.load(std::memory_order_relaxed);
    }
    /// Where the next TV picture of `width` by `height` RGBA pixels goes, or null. Hand it over
    /// with SendSocial once written.
    u8* SocialTarget(u32 width, u32 height, u32 format, u32& slot);
    bool SendSocial(u32 slot, u32 width, u32 height, u32 format);
    bool SendPadFeedback(const Protocol::PadFeedback& feedback);

private:
    HostLink() = default;

    void ReadLoop();

    int fd{-1};
    std::mutex send_mutex;
    std::atomic<bool> connected{};
    std::thread reader;
    std::mutex mutex;
    std::condition_variable buffers_cv;
    std::optional<HostBuffers> buffers;

    std::atomic<bool> social_wanted{};
    std::atomic<u32> social_max_width{1280};
    std::atomic<u32> social_max_height{720};
    std::atomic<u32> social_max_rate{30};
    std::mutex social_mutex;
    int social_fd{-1};
    u8* social_memory{};
    size_t social_size{};
    u32 social_width{};
    u32 social_height{};
    u32 social_format{};
    u32 social_next_slot{};
    u32 social_frame_id{};
    bool social_memory_sent{};
};

} // namespace Core::Vr
