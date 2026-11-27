#include "annotated_push_source.h"

#include "ffmpeg_video_decoder.h"

extern "C" {
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

#include <QDebug>

#include <algorithm>
#include <cstring>
#include <vector>

AnnotatedPushSource::AnnotatedPushSource(FFmpegVideoDecoder *decoder,
                                         std::shared_ptr<Gb28181FrameFeed> feed,
                                         int fps)
    : decoder_(decoder), feed_(std::move(feed)), fps_(fps > 0 ? fps : 25) {}

AnnotatedPushSource::~AnnotatedPushSource() { stop(); }

void AnnotatedPushSource::start() {
    if (running_.exchange(true)) return;
    worker_ = std::thread(&AnnotatedPushSource::workerLoop, this);
}

void AnnotatedPushSource::stop() {
    running_ = false;
    if (worker_.joinable()) worker_.join();
    if (sws_) {
        sws_freeContext(sws_);
        sws_ = nullptr;
    }
}

void AnnotatedPushSource::workerLoop() {
    using clock = std::chrono::steady_clock;
    const auto interval = std::chrono::milliseconds(1000 / fps_);
    clock::time_point startTime{};
    std::vector<uint8_t> rgba;

    while (running_) {
        const auto tick = clock::now();
        if (!feed_ || !feed_->consumerActive()) {
            // 平台没有点播：不占 CPU，下一次点播从 PTS 0 重新开始。
            startTime = {};
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        if (!decoder_) {
            std::this_thread::sleep_for(interval);
            continue;
        }

        int width = 0;
        int height = 0;
        int stride = 0;
        if (decoder_->getCurrentFrameInfo(width, height, stride) &&
            width > 0 && height > 0 && stride >= width * 4) {
            const uint8_t *ptr = decoder_->captureCurrentFramePtr();
            if (ptr) {
                rgba.resize(static_cast<size_t>(stride) * height);
                std::memcpy(rgba.data(), ptr, rgba.size());

                const int chromaWidth = (width + 1) / 2;
                const int chromaHeight = (height + 1) / 2;
                const size_t ySize = static_cast<size_t>(width) * height;
                const size_t uvSize = static_cast<size_t>(chromaWidth) * chromaHeight;
                Gb28181YuvFrame yuv;
                yuv.width = width;
                yuv.height = height;
                yuv.strideY = width;
                yuv.strideUv = chromaWidth;
                yuv.data.resize(ySize + 2 * uvSize);
                uint8_t *dst[4] = {yuv.data.data(), yuv.data.data() + ySize,
                                   yuv.data.data() + ySize + uvSize, nullptr};
                const int dstStride[4] = {width, chromaWidth, chromaWidth, 0};
                sws_ = sws_getCachedContext(sws_, width, height, AV_PIX_FMT_RGBA,
                                            width, height, AV_PIX_FMT_YUV420P,
                                            SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
                if (sws_) {
                    const uint8_t *src[4] = {rgba.data(), nullptr, nullptr, nullptr};
                    const int srcStride[4] = {stride, 0, 0, 0};
                    sws_scale(sws_, src, srcStride, 0, height, dst, dstStride);
                    const auto now = clock::now();
                    if (startTime == clock::time_point{}) startTime = now;
                    const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(now - startTime).count();
                    yuv.pts90k = static_cast<uint32_t>(std::max<int64_t>(0, micros) * 9 / 100);
                    feed_->push(std::move(yuv));
                }
            }
        }
        std::this_thread::sleep_until(tick + interval);
    }
}
