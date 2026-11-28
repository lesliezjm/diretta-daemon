#include "BufferedAudioTrack.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <system_error>

BufferedAudioTrack::BufferedAudioTrack(std::shared_ptr<DecodedTrackBudget> budget, uint64_t generation,
                                       std::string path, std::string metadata, BlockFrames blockFrames,
                                       size_t reserveForCurrent, double seekSeconds)
    : m_budget(std::move(budget)), m_generation(generation), m_path(std::move(path)),
      m_metadata(std::move(metadata)), m_blockFrames(std::move(blockFrames)),
      m_seekSeconds(seekSeconds), m_reserve(reserveForCurrent) {}

BufferedAudioTrack::~BufferedAudioTrack() {
    cancel();
    if (m_worker.joinable()) m_worker.join();
}

void BufferedAudioTrack::start() {
    try {
        m_worker = std::thread([this] {
            try {
                run();
            } catch (const std::exception& error) {
                publishError(error.what());
            }
            m_finished.store(true);
        });
    } catch (const std::system_error& error) {
        publishError(error.what());
        m_finished.store(true);
    }
}

void BufferedAudioTrack::cancel() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cancelled.store(true);
    if (m_buffer) m_buffer->cancel();
}

bool BufferedAudioTrack::format(TrackInfo& output, uint64_t& firstFrame) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_buffer || m_cancelled.load()) return false;
    output = m_format;
    firstFrame = m_firstFrame;
    return true;
}

DecodedRead BufferedAudioTrack::read(uint64_t frame, size_t count) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_cancelled.load()) return {DecodedReadState::Cancelled, {}, 0, 0, {}};
    if (m_buffer) return m_buffer->readAt(frame, count);
    if (!m_error.empty()) return {DecodedReadState::Failed, {}, 0, 0, m_error};
    return {};
}

void BufferedAudioTrack::consumeThrough(uint64_t frame) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_buffer) m_buffer->consumeThrough(frame);
}

bool BufferedAudioTrack::retainsConsumed() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_buffer && m_buffer->retainsConsumed();
}

void BufferedAudioTrack::promote() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_reserve.store(0);
    if (m_buffer) m_buffer->promote();
}

void BufferedAudioTrack::publishError(std::string error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_cancelled.load()) return;
    if (m_buffer) m_buffer->fail(std::move(error));
    else m_error = std::move(error);
}

void BufferedAudioTrack::run() {
    AudioDecoder decoder;
    decoder.enableBufferedRead(m_cancelled);
    if (!decoder.open(m_path)) {
        auto error = decoder.bufferedReadError();
        publishError(error.empty() ? "could not open audio source" : std::move(error));
        return;
    }

    auto format = decoder.getTrackInfo();
    format.uri = m_path;
    format.metadata = m_metadata;
    const auto blockFrames = m_blockFrames(format);
    const size_t capacity = decodedValidBytes(format, blockFrames);
    if (!format.sampleRate || !capacity || DecodedTrackBuffer::chargeFor(capacity) > m_budget->limitBytes()) {
        publishError("cache cannot hold one output block");
        return;
    }

    uint64_t first = 0;
    if (m_seekSeconds > 0) {
        if (!std::isfinite(m_seekSeconds) || !decoder.seek(m_seekSeconds)) {
            auto error = decoder.bufferedReadError();
            publishError(error.empty() ? "source seek failed" : std::move(error));
            return;
        }
        const auto target = static_cast<long double>(m_seekSeconds) * format.sampleRate;
        if (target >= std::numeric_limits<uint64_t>::max()) {
            publishError("source seek position is too large");
            return;
        }
        first = static_cast<uint64_t>(target);
        if (format.isDSD) first -= first % 8;
    }

    const uint64_t remaining = format.duration > first ? format.duration - first : 0;
    const uint64_t estimatedBlocks = remaining / blockFrames + (remaining % blockFrames != 0);
    std::shared_ptr<DecodedTrackBuffer> buffer;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_cancelled.load()) return;
        const auto reserve = m_reserve.load();
        const size_t available = m_budget->limitBytes() - std::min(m_budget->limitBytes(), reserve);
        const bool retain = estimatedBlocks && estimatedBlocks <= available / DecodedTrackBuffer::chargeFor(capacity);
        buffer = std::make_shared<DecodedTrackBuffer>(m_budget, m_generation, first, retain, reserve);
        m_format = format;
        m_firstFrame = first;
        m_buffer = buffer;
    }

    auto staging = std::make_unique<uint8_t[]>(capacity);
    while (!m_cancelled.load()) {
        const auto read = decoder.readDecodedBlock(staging.get(), blockFrames, format);
        if (read.state == DecoderReadState::Cancelled) return;
        if (read.state == DecoderReadState::End) {
            buffer->finish();
            return;
        }
        if (read.state == DecoderReadState::Failed) {
            buffer->fail(read.error);
            return;
        }
        auto block = buffer->allocate(read.bytes, false);
        if (!block) {
            if (m_reserve.load() == 0) buffer->useRing();
            block = buffer->allocate(read.bytes);
        }
        if (!block) {
            if (!m_cancelled.load()) publishError("could not allocate an audio cache block");
            return;
        }
        block->frameCount = read.frames;
        block->validBytes = read.bytes;
        std::memcpy(block->data.get(), staging.get(), read.bytes);
        if (!buffer->publish(std::move(block))) {
            if (!m_cancelled.load()) publishError("could not publish an audio cache block");
            return;
        }
    }
}
