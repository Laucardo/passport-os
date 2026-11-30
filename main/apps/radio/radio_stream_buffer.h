#pragma once

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace radio_stream {
// Single producer (HTTP) / single consumer (decoder). Positions are monotonically
// increasing unsigned counters; subtraction remains valid across wraparound.
// Storage is owned by the session and outlives both workers.
class Buffer {
public:
    // An optional equally sized second allocation extends the ring without
    // requiring one large contiguous heap block.
    Buffer(uint8_t *storage, std::size_t segment_bytes, uint8_t *second = nullptr)
        : data_{storage, second ? second : storage}, segment_bytes_(segment_bytes),
          capacity_(second ? 2 * segment_bytes : segment_bytes) {
        assert(storage && segment_bytes && !(segment_bytes & (segment_bytes - 1)));
    }
    std::size_t capacity() const { return capacity_; }
    uint32_t total_written() const { return write_.load(std::memory_order_acquire); }
    std::size_t available() const {
        return write_.load(std::memory_order_acquire) - read_.load(std::memory_order_acquire);
    }
    uint8_t *write_data(std::size_t &contiguous) {
        const auto written = write_.load(std::memory_order_relaxed);
        const auto used = written - read_.load(std::memory_order_acquire);
        const auto offset = written & (segment_bytes_ - 1);
        contiguous = std::min<std::size_t>(capacity_ - used, segment_bytes_ - offset);
        return data_[(written & segment_bytes_) != 0] + offset;
    }
    void commit(std::size_t bytes) {
        write_.fetch_add(static_cast<uint32_t>(bytes), std::memory_order_release);
    }
    std::size_t read(uint8_t *target, std::size_t capacity) {
        const auto consumed = read_.load(std::memory_order_relaxed);
        const auto bytes = std::min<std::size_t>(capacity,
            write_.load(std::memory_order_acquire) - consumed);
        for (std::size_t copied = 0; copied < bytes;) {
            const uint32_t pos = consumed + static_cast<uint32_t>(copied);
            const std::size_t offset = pos & (segment_bytes_ - 1);
            const auto count = std::min(bytes - copied, segment_bytes_ - offset);
            std::memcpy(target + copied, data_[(pos & segment_bytes_) != 0] + offset, count);
            copied += count;
        }
        read_.store(consumed + static_cast<uint32_t>(bytes), std::memory_order_release);
        return bytes;
    }
private:
    uint8_t *data_[2];
    std::size_t segment_bytes_;
    const std::size_t capacity_;
    std::atomic<uint32_t> read_{0}, write_{0};
};

// Some broadcasters send ICY metadata even when the request opts out. Strip it
// before MP3 parsing, including length/data split across reads or FIFO wraps.
class IcyFilter {
public:
    explicit IcyFilter(uint32_t interval = 0) : interval_(interval), audio_left_(interval) {}
    std::size_t filter(uint8_t *data, std::size_t bytes) {
        if (!interval_) return bytes;
        std::size_t out = 0;
        for (std::size_t i = 0; i < bytes; ++i) {
            if (metadata_left_) {
                if (--metadata_left_ == 0) audio_left_ = interval_;
            } else if (audio_left_) {
                data[out++] = data[i];
                --audio_left_;
            } else {
                metadata_left_ = static_cast<uint32_t>(data[i]) * 16;
                if (!metadata_left_) audio_left_ = interval_;
            }
        }
        return out;
    }
private:
    const uint32_t interval_;
    uint32_t audio_left_, metadata_left_{0};
};
}  // namespace radio_stream
