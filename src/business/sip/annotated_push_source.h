#ifndef IDGE_ANNOTATED_PUSH_SOURCE_H
#define IDGE_ANNOTATED_PUSH_SOURCE_H

/**
 * @file annotated_push_source.h
 * @brief 把 develop 现有解码链路畫完框的 RGBA 画面送进国标识别流帧邮箱
 *
 * 不改动检测/报警链路：读取 FFmpegVideoDecoder::captureCurrentFramePtr() 的
 * "看一眼最新帧"快照（画面已由 develop 的解码线程画好框/标签），拷贝到私有
 * 缓冲后转 YUV420P。只有国标编码器把 feed 标记为"平台正在观看"时才做事。
 */

#include "gb28181_frame_feed.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>

struct SwsContext;
class FFmpegVideoDecoder;

class AnnotatedPushSource {
public:
    AnnotatedPushSource(FFmpegVideoDecoder *decoder,
                        std::shared_ptr<Gb28181FrameFeed> feed,
                        int fps);
    ~AnnotatedPushSource();

    void start();
    void stop();

private:
    void workerLoop();

    FFmpegVideoDecoder *decoder_ = nullptr;
    std::shared_ptr<Gb28181FrameFeed> feed_;
    int fps_ = 25;
    std::atomic<bool> running_{false};
    std::thread worker_;
    SwsContext *sws_ = nullptr;
};

#endif
