#pragma once

#include "AudioEngine.h"

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>

class DecodedTrackBudget {
public:
    explicit DecodedTrackBudget(size_t limitBytes);
    size_t usedBytes() const;
    size_t peakBytes() const;
    size_t limitBytes() const { return m_limit; }

private:
    friend class DecodedTrackBuffer;
    bool reserve(size_t bytes, const std::atomic<size_t>& reserveForCurrent,
                 const std::atomic<bool>& cancelled, bool wait);
    void release(size_t bytes);
    void wake();

    const size_t m_limit;
    mutable std::mutex m_mutex;
    std::condition_variable m_changed;
    size_t m_used = 0;
    size_t m_peak = 0;
};

struct DecodedBlock {
    uint64_t generation = 0;
    uint64_t firstFrame = 0;
    size_t frameCount = 0;
    size_t validBytes = 0;
    size_t capacity = 0;
    std::unique_ptr<uint8_t[]> data;

};

enum class DecodedReadState { Data, Waiting, End, Failed, Cancelled };

struct DecodedRead {
    DecodedReadState state = DecodedReadState::Waiting;
    std::shared_ptr<const DecodedBlock> block;
    size_t offsetFrames = 0;
    size_t frameCount = 0;
    std::string error;

    size_t copyTo(uint8_t* output, const TrackInfo& format) const;
};

class DecodedTrackBuffer {
public:
    DecodedTrackBuffer(std::shared_ptr<DecodedTrackBudget> budget, uint64_t generation, uint64_t firstFrame,
                       bool retain, size_t reserveForCurrent = 0);
    ~DecodedTrackBuffer();
    static size_t chargeFor(size_t capacity);
    std::shared_ptr<DecodedBlock> allocate(size_t capacity, bool wait = true);
    bool publish(std::shared_ptr<DecodedBlock> block);
    DecodedRead readAt(uint64_t firstFrame, size_t maxFrames) const;
    void consumeThrough(uint64_t endFrameExclusive);
    void useRing();
    void promote();
    void finish();
    void fail(std::string reason);
    void cancel();
    bool retainsConsumed() const;

private:
    void trim();
    void end(DecodedReadState state, std::string error = {});

    const std::shared_ptr<DecodedTrackBudget> m_budget;
    const uint64_t m_generation;
    std::atomic<bool> m_cancelled{false};
    std::atomic<size_t> m_reserveForCurrent;
    mutable std::mutex m_mutex;
    std::map<uint64_t, std::shared_ptr<DecodedBlock>> m_blocks;
    uint64_t m_written;
    uint64_t m_consumed;
    bool m_retain;
    DecodedReadState m_terminal = DecodedReadState::Waiting;
    std::string m_error;
};
