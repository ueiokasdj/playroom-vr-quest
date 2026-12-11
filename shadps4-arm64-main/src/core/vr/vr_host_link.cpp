// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <cstring>

#include "common/logging/log.h"
#include "common/thread.h"
#include "core/vr/vr_host_link.h"
#include "core/vr/vr_runtime.h"

#ifndef _WIN32
#include <cerrno>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace Core::Vr {

HostLink& HostLink::Instance() {
    static HostLink instance;
    return instance;
}

std::optional<HostBuffers> HostLink::TakeBuffers(std::chrono::milliseconds timeout) {
    std::unique_lock lock{mutex};
    buffers_cv.wait_for(lock, timeout, [this] { return buffers.has_value() || !IsConnected(); });
    std::optional<HostBuffers> result;
    result.swap(buffers);
    return result;
}

#ifdef _WIN32

bool HostLink::Start() {
    return false;
}

bool HostLink::SendFrame(const Protocol::Frame&) {
    return false;
}

bool HostLink::SendPadFeedback(const Protocol::PadFeedback&) {
    return false;
}

u8* HostLink::SocialTarget(u32, u32, u32, u32&) {
    return nullptr;
}

bool HostLink::SendSocial(u32, u32, u32, u32) {
    return false;
}

void HostLink::ReadLoop() {}

#else

bool HostLink::Start() {
    if (IsConnected()) {
        return true;
    }
    const char* path = std::getenv("SHADPS4_VR_SOCKET");
    if (path == nullptr || *path == '\0') {
        return false;
    }

    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (std::strlen(path) >= sizeof(address.sun_path)) {
        LOG_ERROR(Core_Vr, "VR host socket path is too long: {}", path);
        return false;
    }
    std::strcpy(address.sun_path, path);

    const int socket_fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (socket_fd < 0) {
        LOG_ERROR(Core_Vr, "Unable to create the VR host socket: {}", std::strerror(errno));
        return false;
    }
    if (::connect(socket_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        LOG_ERROR(Core_Vr, "Unable to connect to the VR host at {}: {}", path,
                  std::strerror(errno));
        ::close(socket_fd);
        return false;
    }

    fd = socket_fd;
    connected = true;
    reader = std::thread{[this] { ReadLoop(); }};
    reader.detach();
    LOG_INFO(Core_Vr, "Connected to the VR host at {}", path);

    // The host owns the real controller: rumble and the light bar go to it.
    Runtime::Instance().SetPadFeedbackListener([this](const PadFeedback& feedback) {
        Protocol::PadFeedback message;
        message.small_motor = feedback.small_motor;
        message.large_motor = feedback.large_motor;
        message.red = feedback.red;
        message.green = feedback.green;
        message.blue = feedback.blue;
        SendPadFeedback(message);
    });
    return true;
}

bool HostLink::SendFrame(const Protocol::Frame& frame) {
    if (!IsConnected()) {
        return false;
    }
    std::scoped_lock lock{send_mutex};
    if (::send(fd, &frame, sizeof(frame), MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(frame))) {
        LOG_ERROR(Core_Vr, "Unable to hand a frame to the VR host: {}", std::strerror(errno));
        return false;
    }
    return true;
}

bool HostLink::SendPadFeedback(const Protocol::PadFeedback& feedback) {
    if (!IsConnected()) {
        return false;
    }
    std::scoped_lock lock{send_mutex};
    // Never worth blocking for: the next change replaces it anyway.
    return ::send(fd, &feedback, sizeof(feedback), MSG_NOSIGNAL | MSG_DONTWAIT) ==
           static_cast<ssize_t>(sizeof(feedback));
}

static constexpr u32 SocialSlots = 3;

u8* HostLink::SocialTarget(u32 width, u32 height, u32 format, u32& slot) {
    if (!IsConnected() || width == 0 || height == 0) {
        return nullptr;
    }
    std::scoped_lock lock{social_mutex};
    const size_t picture = Protocol::SocialBytes(format, width, height);
    if (width != social_width || height != social_height || format != social_format ||
        social_memory == nullptr) {
        if (social_memory != nullptr) {
            ::munmap(social_memory, social_size);
            social_memory = nullptr;
        }
        if (social_fd >= 0) {
            ::close(social_fd);
            social_fd = -1;
        }
        const size_t size = picture * SocialSlots;
        const int memory_fd = ::memfd_create("shadps4-social", MFD_CLOEXEC);
        if (memory_fd < 0 || ::ftruncate(memory_fd, static_cast<off_t>(size)) != 0) {
            LOG_ERROR(Core_Vr, "Unable to make memory for the TV picture: {}",
                      std::strerror(errno));
            if (memory_fd >= 0) {
                ::close(memory_fd);
            }
            return nullptr;
        }
        void* mapped = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, memory_fd, 0);
        if (mapped == MAP_FAILED) {
            ::close(memory_fd);
            return nullptr;
        }
        social_fd = memory_fd;
        social_memory = static_cast<u8*>(mapped);
        social_size = size;
        social_width = width;
        social_height = height;
        social_format = format;
        social_memory_sent = false;
        LOG_INFO(Core_Vr, "TV picture for the VR host: {}x{} {}", width, height,
                 format == Protocol::SocialNv12 ? "NV12" : "RGBA");
    }
    slot = social_next_slot;
    social_next_slot = (social_next_slot + 1) % SocialSlots;
    return social_memory + size_t{slot} * picture;
}

bool HostLink::SendSocial(u32 slot, u32 width, u32 height, u32 format) {
    if (!IsConnected()) {
        return false;
    }
    Protocol::Social message;
    message.slot = slot;
    message.slots = SocialSlots;
    message.width = width;
    message.height = height;
    message.format = format;
    int memory_fd = -1;
    {
        std::scoped_lock lock{social_mutex};
        if (width != social_width || height != social_height || format != social_format) {
            return false;
        }
        message.frame_id = ++social_frame_id;
        if (!social_memory_sent) {
            message.has_memory = 1;
            memory_fd = social_fd;
        }
    }
    iovec io{.iov_base = &message, .iov_len = sizeof(message)};
    msghdr header{};
    header.msg_iov = &io;
    header.msg_iovlen = 1;
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
    if (memory_fd >= 0) {
        header.msg_control = control;
        header.msg_controllen = sizeof(control);
        cmsghdr* cmsg = CMSG_FIRSTHDR(&header);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), &memory_fd, sizeof(int));
    }
    std::scoped_lock lock{send_mutex};
    // A picture the host has no time for is dropped, the next one replaces it.
    const int flags = MSG_NOSIGNAL | (memory_fd >= 0 ? 0 : MSG_DONTWAIT);
    if (::sendmsg(fd, &header, flags) != static_cast<ssize_t>(sizeof(message))) {
        return false;
    }
    if (memory_fd >= 0) {
        std::scoped_lock social_lock{social_mutex};
        social_memory_sent = true;
    }
    return true;
}

void HostLink::ReadLoop() {
    Common::SetCurrentThreadName("shadPS4:VrHostLink");
    auto& runtime = Runtime::Instance();

    union Message {
        Protocol::Header header;
        Protocol::Buffers buffers;
        Protocol::Pose pose;
        Protocol::Optics optics;
        Protocol::PadPose pad_pose;
        Protocol::Refresh refresh;
        Protocol::SocialWanted social_wanted;
    };

    while (true) {
        Message message{};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * Protocol::MaxBuffers)]{};
        iovec io{.iov_base = &message, .iov_len = sizeof(message)};
        msghdr header{};
        header.msg_iov = &io;
        header.msg_iovlen = 1;
        header.msg_control = control;
        header.msg_controllen = sizeof(control);

        const ssize_t size = ::recvmsg(fd, &header, MSG_CMSG_CLOEXEC);
        if (size < 0 && errno == EINTR) {
            continue;
        }
        if (size <= 0) {
            break;
        }

        // Collect file descriptors first so none leak if the message turns out to be malformed.
        HostBuffers received;
        u32 num_fds = 0;
        for (cmsghdr* cmsg = CMSG_FIRSTHDR(&header); cmsg != nullptr;
             cmsg = CMSG_NXTHDR(&header, cmsg)) {
            if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
                continue;
            }
            const size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            for (size_t i = 0; i < count; ++i) {
                int received_fd = -1;
                std::memcpy(&received_fd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(int));
                if (num_fds < Protocol::MaxBuffers) {
                    received.fds[num_fds++] = received_fd;
                } else {
                    ::close(received_fd);
                }
            }
        }
        const auto drop_fds = [&] {
            for (u32 i = 0; i < num_fds; ++i) {
                ::close(received.fds[i]);
            }
        };

        if (size < static_cast<ssize_t>(sizeof(Protocol::Header)) ||
            message.header.magic != Protocol::Magic) {
            drop_fds();
            continue;
        }

        switch (message.header.type) {
        case Protocol::MessageType::Pose: {
            if (size < static_cast<ssize_t>(sizeof(Protocol::Pose))) {
                break;
            }
            const auto& pose = message.pose;
            DeviceState state;
            state.pose.position = {pose.position[0], pose.position[1], pose.position[2]};
            state.pose.orientation = Normalize({pose.orientation[0], pose.orientation[1],
                                                pose.orientation[2], pose.orientation[3]});
            state.linear_velocity = {pose.linear_velocity[0], pose.linear_velocity[1],
                                     pose.linear_velocity[2]};
            state.angular_velocity = {pose.angular_velocity[0], pose.angular_velocity[1],
                                      pose.angular_velocity[2]};
            state.tracked = true;
            runtime.UpdateHead(state);
            break;
        }
        case Protocol::MessageType::SocialWanted: {
            if (size >= static_cast<ssize_t>(sizeof(Protocol::SocialWanted))) {
                const auto& wanted = message.social_wanted;
                social_max_width = wanted.max_width != 0 ? wanted.max_width : 1280;
                social_max_height = wanted.max_height != 0 ? wanted.max_height : 720;
                social_max_rate = wanted.max_rate != 0 ? wanted.max_rate : 30;
                if (social_wanted.exchange(wanted.wanted != 0) != (wanted.wanted != 0)) {
                    LOG_INFO(Core_Vr, "The VR host {} the TV picture ({}x{} at most, {} a second)",
                             wanted.wanted != 0 ? "wants" : "no longer wants",
                             social_max_width.load(), social_max_height.load(),
                             social_max_rate.load());
                }
            }
            break;
        }
        case Protocol::MessageType::Refresh: {
            if (size >= static_cast<ssize_t>(sizeof(Protocol::Refresh))) {
                runtime.NoteDisplayRefresh(message.refresh.rate, message.refresh.time);
            }
            break;
        }
        case Protocol::MessageType::PadPose: {
            if (size < static_cast<ssize_t>(sizeof(Protocol::PadPose))) {
                break;
            }
            const auto& pad = message.pad_pose;
            if ((pad.flags & Protocol::PadPose::RecenterSeat) != 0) {
                runtime.RequestRecenter();
            }
            if ((pad.flags & Protocol::PadPose::RecenterYaw) != 0) {
                runtime.ResetPadYaw();
            }
            if ((pad.flags & Protocol::PadPose::TurnLeft) != 0) {
                runtime.TurnView(-1);
            }
            if ((pad.flags & Protocol::PadPose::TurnRight) != 0) {
                runtime.TurnView(1);
            }
            const Vec3 position{pad.position[0], pad.position[1], pad.position[2]};
            if ((pad.flags & Protocol::PadPose::AssumedOffset) != 0) {
                runtime.SetPadOffset(position);
                break;
            }
            const Vec3 velocity{pad.linear_velocity[0], pad.linear_velocity[1],
                                pad.linear_velocity[2]};
            const Quat orientation = Normalize(
                {pad.orientation[0], pad.orientation[1], pad.orientation[2], pad.orientation[3]});
            const bool held = (pad.flags & Protocol::PadPose::HeldInHands) != 0;
            if (!held && (pad.flags & Protocol::PadPose::OrientationValid) != 0 &&
                (pad.flags & Protocol::PadPose::PositionValid) != 0) {
                // A device fixed to the controller, or one that is the controller, tells
                // everything there is to know.
                DeviceState state;
                state.pose.position = position;
                state.pose.orientation = orientation;
                state.linear_velocity = velocity;
                state.angular_velocity = {pad.angular_velocity[0], pad.angular_velocity[1],
                                          pad.angular_velocity[2]};
                state.tracked = true;
                runtime.UpdatePad(state);
                break;
            }
            // Nothing tells everything (any more): a controller that was a tracked device a
            // moment ago is placed by what else is known of it from here on. Without this it
            // would stay where that device was last seen for as long as no motion sensor of
            // its own speaks up, which for a controller that has none is for good.
            runtime.ReleasePad();
            if (held && (pad.flags & Protocol::PadPose::OrientationValid) != 0) {
                runtime.UpdatePadHeldOrientation(orientation);
            }
            if ((pad.flags & Protocol::PadPose::PositionValid) != 0) {
                runtime.UpdatePadPosition(position, velocity);
            } else {
                runtime.ClearPadPosition();
            }
            if ((pad.flags & Protocol::PadPose::YawValid) != 0) {
                runtime.UpdatePadYawReference(pad.yaw);
            }
            break;
        }
        case Protocol::MessageType::Optics: {
            if (size < static_cast<ssize_t>(sizeof(Protocol::Optics))) {
                break;
            }
            // The guest keeps the field of view of the headset it was written for; only the
            // distance between the eyes follows the wearer.
            if (message.optics.ipd > 0.04f && message.optics.ipd < 0.09f) {
                runtime.UpdateOptics(runtime.GetConfig().fov, message.optics.ipd);
            }
            break;
        }
        case Protocol::MessageType::Buffers: {
            const auto& offer = message.buffers;
            if (size < static_cast<ssize_t>(sizeof(Protocol::Buffers)) || offer.count == 0 ||
                offer.count != num_fds || offer.stride < offer.width) {
                LOG_ERROR(Core_Vr, "Ignoring a malformed buffer offer from the VR host");
                break;
            }
            received.count = offer.count;
            received.width = offer.width;
            received.height = offer.height;
            received.stride = offer.stride;
            LOG_INFO(Core_Vr, "VR host offers {} buffers of {}x{} (stride {})", offer.count,
                     offer.width, offer.height, offer.stride);
            {
                std::scoped_lock lock{mutex};
                if (buffers) {
                    for (u32 i = 0; i < buffers->count; ++i) {
                        ::close(buffers->fds[i]);
                    }
                }
                buffers = received;
            }
            buffers_cv.notify_all();
            num_fds = 0; // now owned by whoever takes the buffers
            break;
        }
        default:
            break;
        }
        drop_fds();
    }

    LOG_WARNING(Core_Vr, "The VR host closed the connection");
    connected = false;
    buffers_cv.notify_all();
}

#endif

} // namespace Core::Vr
