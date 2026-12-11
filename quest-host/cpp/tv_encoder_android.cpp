// SPDX-License-Identifier: GPL-2.0-or-later
// TV mode's H.264 encoder on Android: the hardware encoder through MediaCodec, fed NV12 bytes.

#include <cstring>
#include <deque>

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include "log.h"
#include "tv_server.h"

namespace {

constexpr int32_t ColorFormatYuv420SemiPlanar = 21; // MediaCodecInfo.CodecCapabilities
constexpr int32_t ProfileBaseline = 1;              // AVCProfileBaseline: no B frames
constexpr int32_t BitrateModeCbr = 2;
constexpr uint32_t BufferFlagKeyFrame = 1;
constexpr uint32_t BufferFlagCodecConfig = 2;

class MediaCodecEncoder final : public TvEncoder {
public:
    ~MediaCodecEncoder() override {
        Stop();
    }

    bool Start(uint32_t width_, uint32_t height_, uint32_t rate, uint32_t bitrate) override {
        width = width_;
        height = height_;
        codec = AMediaCodec_createEncoderByType("video/avc");
        if (!codec) {
            LOGE("tv: no video/avc encoder");
            return false;
        }
        AMediaFormat* format = AMediaFormat_new();
        AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "video/avc");
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, int32_t(width));
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, int32_t(height));
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, ColorFormatYuv420SemiPlanar);
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_BIT_RATE, int32_t(bitrate));
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_FRAME_RATE, int32_t(rate));
        // A key frame every 2 s, and on request whenever somebody joins or lost data.
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 2);
        AMediaFormat_setInt32(format, "bitrate-mode", BitrateModeCbr);
        AMediaFormat_setInt32(format, "profile", ProfileBaseline);
        AMediaFormat_setInt32(format, "level", 0x200); // AVCLevel31: 1280x720 at 30
        AMediaFormat_setInt32(format, "latency", 1);
        AMediaFormat_setInt32(format, "priority", 0); // real time
        AMediaFormat_setInt32(format, "max-bframes", 0);
        AMediaFormat_setInt32(format, "prepend-sps-pps-to-idr-frames", 1);
        // What PlayStation titles hand the TV: BT.709, limited range. Said in the stream, so
        // that the TV shows the colours the game meant.
        AMediaFormat_setInt32(format, "color-standard", 1); // COLOR_STANDARD_BT709
        AMediaFormat_setInt32(format, "color-range", 2);    // COLOR_RANGE_LIMITED
        AMediaFormat_setInt32(format, "color-transfer", 3); // COLOR_TRANSFER_SDR_VIDEO
        media_status_t status = AMediaCodec_configure(codec, format, nullptr, nullptr,
                                                      AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
        if (status != AMEDIA_OK) {
            // Some encoders refuse keys they do not know: try again with only the plain ones.
            LOGW("tv: encoder configure %d, retrying with fewer settings", status);
            AMediaFormat_delete(format);
            format = AMediaFormat_new();
            AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "video/avc");
            AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, int32_t(width));
            AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, int32_t(height));
            AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT,
                                  ColorFormatYuv420SemiPlanar);
            AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_BIT_RATE, int32_t(bitrate));
            AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_FRAME_RATE, int32_t(rate));
            AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 2);
            status = AMediaCodec_configure(codec, format, nullptr, nullptr,
                                           AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
        }
        AMediaFormat_delete(format);
        if (status != AMEDIA_OK) {
            LOGE("tv: encoder configure failed: %d", status);
            AMediaCodec_delete(codec);
            codec = nullptr;
            return false;
        }
        if (AMediaCodec_start(codec) != AMEDIA_OK) {
            LOGE("tv: encoder start failed");
            AMediaCodec_delete(codec);
            codec = nullptr;
            return false;
        }
        stride = int32_t(width);
        slice_height = int32_t(height);
        if (AMediaFormat* input = AMediaCodec_getInputFormat(codec)) {
            int32_t value = 0;
            if (AMediaFormat_getInt32(input, "stride", &value) && value >= int32_t(width)) {
                stride = value;
            }
            if (AMediaFormat_getInt32(input, "slice-height", &value) && value >= int32_t(height)) {
                slice_height = value;
            }
            AMediaFormat_delete(input);
        }
        LOGI("tv: MediaCodec H.264 %ux%u, input stride %d slice height %d", width, height, stride,
             slice_height);
        return true;
    }

    void Stop() override {
        if (codec) {
            AMediaCodec_stop(codec);
            AMediaCodec_delete(codec);
            codec = nullptr;
        }
    }

    bool Encode(const uint8_t* nv12, int64_t time_us) override {
        if (!codec) {
            return false;
        }
        const ssize_t index = AMediaCodec_dequeueInputBuffer(codec, 2000);
        if (index < 0) {
            return false;
        }
        size_t capacity = 0;
        uint8_t* buffer = AMediaCodec_getInputBuffer(codec, size_t(index), &capacity);
        const size_t needed = size_t(stride) * slice_height + size_t(stride) * height / 2;
        if (!buffer || capacity < needed) {
            LOGE("tv: encoder input buffer too small (%zu < %zu)", capacity, needed);
            AMediaCodec_queueInputBuffer(codec, size_t(index), 0, 0, time_us, 0);
            return false;
        }
        for (uint32_t row = 0; row < height; ++row) {
            std::memcpy(buffer + size_t(row) * stride, nv12 + size_t(row) * width, width);
        }
        const uint8_t* chroma = nv12 + size_t(width) * height;
        uint8_t* chroma_out = buffer + size_t(stride) * slice_height;
        for (uint32_t row = 0; row < height / 2; ++row) {
            std::memcpy(chroma_out + size_t(row) * stride, chroma + size_t(row) * width, width);
        }
        AMediaCodec_queueInputBuffer(codec, size_t(index), 0, needed, uint64_t(time_us), 0);
        return true;
    }

    void Drain(std::vector<Unit>& out) override {
        if (!codec) {
            return;
        }
        for (;;) {
            AMediaCodecBufferInfo info{};
            const ssize_t index = AMediaCodec_dequeueOutputBuffer(codec, &info, 0);
            if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED ||
                index == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
                continue;
            }
            if (index < 0) {
                return;
            }
            size_t capacity = 0;
            const uint8_t* buffer = AMediaCodec_getOutputBuffer(codec, size_t(index), &capacity);
            if (buffer && info.size > 0) {
                Unit unit;
                unit.data.assign(buffer + info.offset, buffer + info.offset + info.size);
                unit.key = (info.flags & BufferFlagKeyFrame) != 0;
                unit.config = (info.flags & BufferFlagCodecConfig) != 0;
                unit.time_us = info.presentationTimeUs;
                out.push_back(std::move(unit));
            }
            AMediaCodec_releaseOutputBuffer(codec, size_t(index), false);
        }
    }

    void SetBitrate(uint32_t bitrate) override {
        if (!codec) {
            return;
        }
        AMediaFormat* params = AMediaFormat_new();
        AMediaFormat_setInt32(params, "video-bitrate", int32_t(bitrate));
        AMediaCodec_setParameters(codec, params);
        AMediaFormat_delete(params);
    }

    void RequestKeyFrame() override {
        if (!codec) {
            return;
        }
        AMediaFormat* params = AMediaFormat_new();
        AMediaFormat_setInt32(params, "request-sync", 0);
        AMediaCodec_setParameters(codec, params);
        AMediaFormat_delete(params);
    }

private:
    AMediaCodec* codec{};
    uint32_t width{};
    uint32_t height{};
    int32_t stride{};
    int32_t slice_height{};
};

} // namespace

std::unique_ptr<TvEncoder> TvEncoder::Create() {
    return std::make_unique<MediaCodecEncoder>();
}
