#pragma once

#include "DecodedTrackBuffer.h"

class BufferedAudioTrack {
public:
    using BlockFrames = std::function<size_t(const TrackInfo&)>;

    BufferedAudioTrack(std::shared_ptr<DecodedTrackBudget> budget, uint64_t generation,
                       std::string path, std::string metadata, BlockFrames blockFrames,
                       size_t reserveForCurrent = 0, double seekSeconds = 0);
    ~BufferedAudioTrack();

    void start();
    void cancel();
    bool finished() const { return m_finished.load(); }
    uint64_t generation() const { return m_generation; }
    const std::string& path() const { return m_path; }
    const std::string& metadata() const { return m_metadata; }
    bool format(TrackInfo& output, uint64_t& firstFrame) const;
    DecodedRead read(uint64_t frame, size_t count) const;
    void consumeThrough(uint64_t frame);
    bool retainsConsumed() const;
    void promote();

private:
    void run();
    void publishError(std::string error);

    const std::shared_ptr<DecodedTrackBudget> m_budget;
    const uint64_t m_generation;
    const std::string m_path;
    const std::string m_metadata;
    const BlockFrames m_blockFrames;
    const double m_seekSeconds;
    std::atomic<size_t> m_reserve;
    std::atomic<bool> m_cancelled{false};
    std::atomic<bool> m_finished{false};
    mutable std::mutex m_mutex;
    std::shared_ptr<DecodedTrackBuffer> m_buffer;
    TrackInfo m_format;
    uint64_t m_firstFrame = 0;
    std::string m_error;
    std::thread m_worker;
};
