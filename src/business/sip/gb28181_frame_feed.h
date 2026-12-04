#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

// One YUV420P frame produced by the annotated push source. Planes are stored
// contiguously: Y then U then V, with the usual 2x2 chroma subsampling.
struct Gb28181YuvFrame {
    std::vector<uint8_t> data;
    int width = 0;
    int height = 0;
    int strideY = 0;
    int strideUv = 0;
    uint32_t pts90k = 0;

    bool valid() const { return width > 0 && height > 0 && strideY > 0 && !data.empty(); }
};

// Latest-frame mailbox shared between the app compositor and the GB28181
// encoder. push() overwrites an unread frame; waitNext() returns the newest.
class Gb28181FrameFeed {
public:
    void push(Gb28181YuvFrame frame) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) return;
        latest_ = std::move(frame);
        hasFrame_ = true;
        condition_.notify_all();
    }

    bool waitNext(Gb28181YuvFrame& frame, int timeoutMs) {
        std::unique_lock<std::mutex> lock(mutex_);
        const bool ready = condition_.wait_for(
            lock, std::chrono::milliseconds(timeoutMs),
            [this]() { return hasFrame_ || closed_; });
        if (!ready || closed_) return false;
        frame = std::move(latest_);
        latest_ = {};
        hasFrame_ = false;
        return true;
    }

    void close() {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
        condition_.notify_all();
    }

    bool closed() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return closed_;
    }

    // The GB28181 encoder marks the feed while a platform play session is
    // active. The compositor skips GPU/CPU work until then.
    void setConsumerActive(bool active) {
        std::lock_guard<std::mutex> lock(mutex_);
        consumerActive_ = active;
    }

    bool consumerActive() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return consumerActive_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    Gb28181YuvFrame latest_;
    bool hasFrame_ = false;
    bool closed_ = false;
    bool consumerActive_ = false;
};
