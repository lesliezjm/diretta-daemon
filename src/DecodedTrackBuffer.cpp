#include "DecodedTrackBuffer.h"

#include <algorithm>
#include <cstring>
#include <limits>

DecodedTrackBudget::DecodedTrackBudget(size_t limitBytes) : m_limit(limitBytes) {}

size_t DecodedTrackBudget::usedBytes() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_used;
}

size_t DecodedTrackBudget::peakBytes() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_peak;
}

bool DecodedTrackBudget::reserve(size_t bytes, const std::atomic<size_t>& reserveForCurrent,
                                 const std::atomic<bool>& cancelled, bool wait) {
    if (bytes > m_limit) return false;
    std::unique_lock<std::mutex> lock(m_mutex);
    const auto fits = [&] {
        const auto remaining = m_limit - m_used;
        return bytes <= remaining && reserveForCurrent.load() <= remaining - bytes;
    };
    if (wait) m_changed.wait(lock, [&] { return cancelled.load() || fits(); });
    if (cancelled.load() || !fits()) return false;
    m_used += bytes;
    m_peak = std::max(m_peak, m_used);
    return true;
}

void DecodedTrackBudget::release(size_t bytes) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_used -= bytes;
    }
    m_changed.notify_all();
}

void DecodedTrackBudget::wake() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_changed.notify_all();
}

DecodedTrackBuffer::DecodedTrackBuffer(std::shared_ptr<DecodedTrackBudget> budget, uint64_t generation,
                                       uint64_t firstFrame, bool retain, size_t reserveForCurrent)
    : m_budget(std::move(budget)), m_generation(generation), m_reserveForCurrent(reserveForCurrent),
      m_written(firstFrame), m_consumed(firstFrame), m_retain(retain) {}
DecodedTrackBuffer::~DecodedTrackBuffer() { cancel(); }

size_t DecodedTrackBuffer::chargeFor(size_t capacity) {
    constexpr size_t overhead = sizeof(DecodedBlock) + 128;
    return capacity > std::numeric_limits<size_t>::max() - overhead
        ? std::numeric_limits<size_t>::max() : capacity + overhead;
}

std::shared_ptr<DecodedBlock> DecodedTrackBuffer::allocate(size_t capacity, bool wait) {
    const size_t charge = chargeFor(capacity);
    if (!m_budget->reserve(charge, m_reserveForCurrent, m_cancelled, wait)) return {};
    const auto deleter = [budget = m_budget, charge](DecodedBlock* block) {
        delete block;
        budget->release(charge);
    };
    auto* raw = new (std::nothrow) DecodedBlock;
    if (!raw) {
        m_budget->release(charge);
        return {};
    }
    try {
        std::shared_ptr<DecodedBlock> block(raw, deleter);
        block->data = std::make_unique<uint8_t[]>(capacity);
        block->capacity = capacity;
        block->generation = m_generation;
        return block;
    } catch (const std::bad_alloc&) {
        return {};
    }
}

bool DecodedTrackBuffer::publish(std::shared_ptr<DecodedBlock> block) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!block || block->generation != m_generation || block->frameCount == 0 ||
        block->validBytes > block->capacity || m_cancelled.load() || m_terminal != DecodedReadState::Waiting ||
        block->frameCount > std::numeric_limits<uint64_t>::max() - m_written) return false;
    block->firstFrame = m_written;
    const auto frames = block->frameCount;
    try {
        m_blocks.emplace(m_written, std::move(block));
    } catch (const std::bad_alloc&) {
        return false;
    }
    m_written += frames;
    return true;
}

DecodedRead DecodedTrackBuffer::readAt(uint64_t firstFrame, size_t maxFrames) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_terminal == DecodedReadState::Cancelled) return {m_terminal, {}, 0, 0, {}};
    auto entry = m_blocks.upper_bound(firstFrame);
    if (entry != m_blocks.begin()) {
        const auto& block = std::prev(entry)->second;
        const uint64_t offset = firstFrame - block->firstFrame;
        if (offset < block->frameCount) {
            return {DecodedReadState::Data, block, static_cast<size_t>(offset),
                    std::min(maxFrames, block->frameCount - static_cast<size_t>(offset)), {}};
        }
    }
    if (firstFrame < m_written) return {};
    return {m_terminal, {}, 0, 0, m_error};
}

void DecodedTrackBuffer::consumeThrough(uint64_t endFrameExclusive) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_consumed = std::max(m_consumed, std::min(endFrameExclusive, m_written));
    trim();
}

void DecodedTrackBuffer::trim() {
    if (m_retain) return;
    while (!m_blocks.empty()) {
        const auto& block = m_blocks.begin()->second;
        if (block->firstFrame + block->frameCount > m_consumed) break;
        m_blocks.erase(m_blocks.begin());
    }
}

void DecodedTrackBuffer::useRing() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_retain = false;
    trim();
}

void DecodedTrackBuffer::promote() {
    m_reserveForCurrent.store(0);
    m_budget->wake();
}

void DecodedTrackBuffer::finish() { end(DecodedReadState::End); }
void DecodedTrackBuffer::fail(std::string reason) { end(DecodedReadState::Failed, std::move(reason)); }

void DecodedTrackBuffer::end(DecodedReadState state, std::string error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_terminal != DecodedReadState::Waiting) return;
    m_terminal = state;
    m_error = std::move(error);
}

void DecodedTrackBuffer::cancel() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cancelled.store(true);
        m_terminal = DecodedReadState::Cancelled;
        m_error.clear();
        m_blocks.clear();
    }
    m_budget->wake();
}

bool DecodedTrackBuffer::retainsConsumed() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_retain;
}

size_t DecodedRead::copyTo(uint8_t* output, const TrackInfo& format) const {
    if (state != DecodedReadState::Data || !block || !output || !format.channels || !frameCount) return 0;
    if (!format.isDSD) {
        const size_t stride = (format.bitDepth == 16 ? 2u : 4u) * format.channels;
        const size_t bytes = frameCount * stride;
        if (offsetFrames * stride + bytes > block->validBytes) return 0;
        std::memcpy(output, block->data.get() + offsetFrames * stride, bytes);
        return bytes;
    }
    if ((offsetFrames | frameCount) % 8 != 0) return 0;
    const size_t plane = block->validBytes / format.channels;
    const size_t bytes = frameCount / 8;
    const size_t offset = offsetFrames / 8;
    if (offset + bytes > plane) return 0;
    for (size_t channel = 0; channel < format.channels; ++channel) {
        std::memcpy(output + channel * bytes, block->data.get() + channel * plane + offset, bytes);
    }
    return bytes * format.channels;
}
