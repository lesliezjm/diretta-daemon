#ifndef AUDIO_ENGINE_H
#define AUDIO_ENGINE_H

#include <string>
#include <memory>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <thread>
#include <cstdint>
#include <chrono>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
#include <libavutil/audio_fifo.h>
}

/**
 * @brief Audio track information
 */
struct TrackInfo {
    std::string uri;
    std::string metadata;
    uint32_t sampleRate;
    uint32_t bitDepth;
    uint32_t channels;
    std::string codec;
    uint64_t duration; // in samples
    bool isDSD;        // true if DSD format
    int dsdRate;       // DSD rate (64, 128, 256, 512, 1024)
    bool isCompressed; // true if format requires decoding (FLAC/ALAC), false for WAV/AIFF
    bool isRemoteStream; // true if streaming from internet (Qobuz/Tidal/remote)

    // DSD source format detection (for correct bit ordering)
    enum class DSDSourceFormat { Unknown, DSF, DFF };
    DSDSourceFormat dsdSourceFormat;

    // 24-bit alignment hint from FFmpeg (for S24_P32 packing)
    // This is a HINT only - sample-based detection in ring buffer takes priority
    enum class S24Alignment { Unknown, LsbAligned, MsbAligned };
    S24Alignment s24Alignment;

    TrackInfo() : sampleRate(0), bitDepth(0), channels(2), duration(0),
                  isDSD(false), dsdRate(0), isCompressed(true), isRemoteStream(false),
                  dsdSourceFormat(DSDSourceFormat::Unknown),
                  s24Alignment(S24Alignment::Unknown) {}
};

size_t decodedValidBytes(const TrackInfo& format, size_t frames);

enum class DecoderReadState { Data, End, Failed, Cancelled };

struct DecoderReadResult {
    DecoderReadState state = DecoderReadState::Failed;
    size_t frames = 0;
    size_t bytes = 0;
    std::string error;
};

/**
 * @brief Audio buffer for streaming
 */
class AudioBuffer {
public:
    AudioBuffer(size_t size = 0);
    ~AudioBuffer();

    // Prevent copying (would cause double-delete of m_data)
    AudioBuffer(const AudioBuffer&) = delete;
    AudioBuffer& operator=(const AudioBuffer&) = delete;

    // Allow moving
    AudioBuffer(AudioBuffer&& other) noexcept;
    AudioBuffer& operator=(AudioBuffer&& other) noexcept;

    void resize(size_t size);
    size_t size() const { return m_size; }
    uint8_t* data() { return m_data; }
    const uint8_t* data() const { return m_data; }

private:
    uint8_t* m_data;
    size_t m_size;
};

/**
 * @brief Audio decoder for a single track
 */
class AudioDecoder {
public:
    AudioDecoder();
    ~AudioDecoder();

    /**
     * @brief Open and decode a URL
     * @param url Audio file URL
     * @return true if successful, false otherwise
     */
    bool open(const std::string& url);
    void enableBufferedRead(const std::atomic<bool>& cancelled,
                            std::chrono::milliseconds idleTimeout = std::chrono::seconds(10));
    DecoderReadResult readDecodedBlock(uint8_t* output, size_t maxFrames, const TrackInfo& format);
    std::string bufferedReadError() const;

    /**
     * @brief Close the decoder
     */
    void close();

    /**
     * @brief Get track information
     * @return Track info
     */
    const TrackInfo& getTrackInfo() const { return m_trackInfo; }

    /**
     * @brief Read and decode audio samples
     * @param buffer Output buffer
     * @param numSamples Number of samples to read
     * @param outputRate Target sample rate
     * @param outputBits Target bit depth
     * @return Number of samples actually read (0 = EOF)
     */
    size_t readSamples(AudioBuffer& buffer, size_t numSamples,
                      uint32_t outputRate, uint32_t outputBits);

    /**
     * @brief Check if EOF reached
     * @return true if at end of file
     */
    bool isEOF() const { return m_eof; }

    /**
     * @brief Seek to a specific position in the audio file
     * @param seconds Position in seconds
     * @return true if successful, false otherwise
     */
    bool seek(double seconds);

private:
    static int interruptInput(void* context);
    void beginInputOperation();
    void noteInputProgress();
    void recordInputError(int code);
    bool openBufferedWave(const std::string& url);
    DecoderReadResult readBufferedWave(uint8_t* output, size_t frames);
    const std::atomic<bool>* m_inputCancelled = nullptr;
    std::chrono::milliseconds m_inputIdleTimeout{10000};
    std::chrono::steady_clock::time_point m_inputDeadline{};
    int64_t m_lastInputBytes = 0;
    int m_inputError = 0;
    bool m_inputTimedOut = false;
    bool m_producedBufferedAudio = false;
    AudioBuffer m_bufferedReadScratch;
    AVIOContext* m_waveIO = nullptr;
    uint64_t m_waveDataSize = 0;
    uint64_t m_waveRead = 0;
    int64_t m_waveDataOffset = 0;
    AVFormatContext* m_formatContext;
    AVCodecContext* m_codecContext;
    SwrContext* m_swrContext;
    int m_audioStreamIndex;
    TrackInfo m_trackInfo;
    bool m_eof;

    // DSD Native Mode
    bool m_rawDSD;           // True if reading raw DSD packets (no decoding)
    AVPacket* m_packet;      // Reusable for raw packet reading (DSD and PCM)
    AVFrame* m_frame;        // Reusable for decoded frames (PCM) - eliminates per-call alloc

    // DFF/DSDIFF direct mode (bypasses FFmpeg demuxer which lacks DSDIFF support)
    // Uses FFmpeg's avio for HTTP I/O but parses DSDIFF container manually
    bool m_dffMode = false;          // True when using custom DSDIFF parser
    AVIOContext* m_dffIO = nullptr;  // FFmpeg I/O context for HTTP reading
    int64_t m_dffDataRemaining = 0;  // Bytes of DSD audio data left to read
    int64_t m_dffDataOffset = 0;
    int64_t m_dffDataSize = 0;
    bool openDFF(const std::string& url);  // Custom DSDIFF parser

    // DSD packet remainder ring buffer (O(1) push/pop, replaces O(n) memmove)
    // Stores leftover bytes when DSD packets don't align with request size
    // Layout: [leftChannel bytes][rightChannel bytes] - each channel has same count
    static constexpr size_t DSD_REMAINDER_SIZE = 4096;  // Power of 2, per channel
    static constexpr size_t DSD_REMAINDER_MASK = DSD_REMAINDER_SIZE - 1;
    alignas(64) uint8_t m_dsdRemainderLeft[DSD_REMAINDER_SIZE];
    alignas(64) uint8_t m_dsdRemainderRight[DSD_REMAINDER_SIZE];
    size_t m_dsdRemainderReadPos = 0;   // Read position (both channels)
    size_t m_dsdRemainderWritePos = 0;  // Write position (both channels)

    // PCM FIFO for sample overflow (O(1) circular buffer)
    // Replaces memmove-based overflow handling with efficient FIFO
    AVAudioFifo* m_pcmFifo = nullptr;

    // Reusable resample buffer (eliminates per-call allocation)
    AudioBuffer m_resampleBuffer;
    size_t m_resampleBufferCapacity = 0;

    // Pre-allocated DSD channel buffers (eliminates per-call std::vector allocation)
    // Uses per-channel separation for optimal cache behavior
    AudioBuffer m_dsdLeftBuffer;
    AudioBuffer m_dsdRightBuffer;
    size_t m_dsdBufferCapacity = 0;

    // Debug/diagnostic counters (instance variables, NOT static!)
    // These were previously static variables causing race conditions when
    // multiple AudioDecoder instances run concurrently (e.g., gapless preload)
    int m_readCallCount = 0;              // readSamples() call counter
    int m_packetCount = 0;                // DSD packet counter
    bool m_resamplerInitLogged = false;   // Resampler init logged (open())

    // PCM bypass mode - skip resampler when formats match exactly
    // Enables bit-perfect playback for matching integer formats
    bool m_bypassMode = false;
    bool m_resamplerInitialized = false;

    // D2: Cached resampler delay (avoids swr_get_delay() call every frame)
    // Delay stabilizes after first few frames, refresh periodically
    int64_t m_cachedResamplerDelay = 0;
    int m_delayRefreshCounter = 0;
    static constexpr int DELAY_REFRESH_INTERVAL = 100;  // Refresh every 100 frames

    bool initResampler(uint32_t outputRate, uint32_t outputBits);
    bool canBypass(uint32_t outputRate, uint32_t outputBits) const;

    // DSD remainder ring buffer helpers (O(1) operations)
    size_t dsdRemainderAvailable() const {
        return (m_dsdRemainderWritePos - m_dsdRemainderReadPos) & DSD_REMAINDER_MASK;
    }

    size_t dsdRemainderFree() const {
        return (m_dsdRemainderReadPos - m_dsdRemainderWritePos - 1) & DSD_REMAINDER_MASK;
    }

    // Push stereo remainder data (left and right channels, same size each)
    // Returns bytes actually written per channel
    size_t dsdRemainderPush(const uint8_t* leftData, const uint8_t* rightData, size_t bytesPerChannel) {
        size_t free = dsdRemainderFree();
        if (bytesPerChannel > free) bytesPerChannel = free;
        if (bytesPerChannel == 0) return 0;

        size_t wp = m_dsdRemainderWritePos;
        size_t firstChunk = std::min(bytesPerChannel, DSD_REMAINDER_SIZE - wp);

        // Copy left channel
        memcpy(m_dsdRemainderLeft + wp, leftData, firstChunk);
        if (firstChunk < bytesPerChannel) {
            memcpy(m_dsdRemainderLeft, leftData + firstChunk, bytesPerChannel - firstChunk);
        }

        // Copy right channel
        memcpy(m_dsdRemainderRight + wp, rightData, firstChunk);
        if (firstChunk < bytesPerChannel) {
            memcpy(m_dsdRemainderRight, rightData + firstChunk, bytesPerChannel - firstChunk);
        }

        m_dsdRemainderWritePos = (wp + bytesPerChannel) & DSD_REMAINDER_MASK;
        return bytesPerChannel;
    }

    // Pop stereo remainder data (left and right channels, same size each)
    // Returns bytes actually read per channel
    size_t dsdRemainderPop(uint8_t* leftDest, uint8_t* rightDest, size_t bytesPerChannel) {
        size_t avail = dsdRemainderAvailable();
        if (bytesPerChannel > avail) bytesPerChannel = avail;
        if (bytesPerChannel == 0) return 0;

        size_t rp = m_dsdRemainderReadPos;
        size_t firstChunk = std::min(bytesPerChannel, DSD_REMAINDER_SIZE - rp);

        // Copy left channel
        memcpy(leftDest, m_dsdRemainderLeft + rp, firstChunk);
        if (firstChunk < bytesPerChannel) {
            memcpy(leftDest + firstChunk, m_dsdRemainderLeft, bytesPerChannel - firstChunk);
        }

        // Copy right channel
        memcpy(rightDest, m_dsdRemainderRight + rp, firstChunk);
        if (firstChunk < bytesPerChannel) {
            memcpy(rightDest + firstChunk, m_dsdRemainderRight, bytesPerChannel - firstChunk);
        }

        m_dsdRemainderReadPos = (rp + bytesPerChannel) & DSD_REMAINDER_MASK;
        return bytesPerChannel;
    }

    void dsdRemainderClear() {
        m_dsdRemainderReadPos = 0;
        m_dsdRemainderWritePos = 0;
    }
};

/**
 * @brief Audio Engine with gapless playback support
 *
 * Manages audio decoding, buffering, and gapless transitions.
 * Supports pre-loading next track for seamless playback.
 */
class BufferedAudioTrack;
class DecodedTrackBudget;

class AudioEngine {
public:
    /**
     * @brief Playback state
     */
    enum class State {
        STOPPED,
        PLAYING,
        PAUSED
    };

    /**
     * @brief Callback for audio data ready
     * @param buffer Audio buffer
     * @param samples Number of samples
     * @param sampleRate Sample rate
     * @param bitDepth Bit depth
     * @param channels Number of channels
     * @return true to continue, false to stop
     */
    using AudioCallback = std::function<bool(const AudioBuffer&, size_t,
                                            uint32_t, uint32_t, uint32_t)>;

    /**
     * @brief Callback for track change
     * @param trackNumber New track number
     * @param trackInfo Track information
     * @param uri Track URI
     * @param metadata Track metadata
     */
    using TrackChangeCallback = std::function<void(int, const TrackInfo&, const std::string&, const std::string&)>;

    /**
     * @brief Callback for track end
     */
    using TrackEndCallback = std::function<void(uint64_t)>;

    /**
     * @brief Callback after an asynchronous seek has actually completed.
     */
    using SeekCompleteCallback = std::function<void(double, bool)>;

    /**
     * @brief Constructor
     */
    AudioEngine();

    /**
     * @brief Destructor
     */
    ~AudioEngine();

    /**
     * @brief Set audio callback
     * @param callback Callback function
     */
    void setAudioCallback(const AudioCallback& callback);

    /**
     * @brief Set track change callback
     * @param callback Callback function
     */
    void setTrackChangeCallback(const TrackChangeCallback& callback);

    /**
     * @brief Set track end callback
     * @param callback Callback function
     */
    void setTrackEndCallback(const TrackEndCallback& callback);

    void setSeekCompleteCallback(const SeekCompleteCallback& callback);

    /**
     * @brief Set current track URI
     * @param uri Track URI
     * @param metadata Track metadata (optional)
     */
    void setCurrentURI(const std::string& uri, const std::string& metadata, bool forceReopen = false);

    // Invalidates an EOF callback that has already left the audio mutex but is
    // still waiting for renderer lifecycle ownership.
    void invalidateTrackEnd() { m_trackGeneration.fetch_add(1, std::memory_order_acq_rel); }
    uint64_t getTrackGeneration() const { return m_trackGeneration.load(std::memory_order_acquire); }

    /**
     * @brief Set next track URI for gapless playback
     * @param uri Track URI
     * @param metadata Track metadata (optional)
     */
    void setNextURI(const std::string& uri, const std::string& metadata = "");

    /**
     * @brief Cancel any pending or already-preloaded next track.
     */
    void clearNextURI();

    /**
     * @brief Start playback
     * @return true if successful, false otherwise
     */
    bool play();

    /**
     * @brief Stop playback
     */
    void stop();

    /**
     * @brief Pause playback
     */
    void pause();

    /**
     * @brief Get current state
     * @return Current playback state
     */
    State getState() const { return m_state; }

    /**
     * @brief Get current track number
     * @return Track number (1-based)
     */
    int getTrackNumber() const { return m_trackNumber; }

    /**
     * @brief Get current track info
     * @return Track information
     */
    const TrackInfo& getCurrentTrackInfo() const { return m_currentTrackInfo; }

    /**
     * @brief Get playback position in seconds
     * @return Position in seconds
     */
    double getPosition() const;

    /**
     * @brief Seek to a specific position (in seconds)
     * @param seconds Position in seconds
     * @return true if successful, false otherwise
     */
    bool seek(double seconds);

    /**
     * @brief Seek to a specific position (time string format)
     * @param timeStr Time string in format "HH:MM:SS", "MM:SS", or seconds as string
     * @return true if successful, false otherwise
     */
    bool seek(const std::string& timeStr);

    /**
     * @brief Get current sample rate
     */
    uint32_t getCurrentSampleRate() const;


    /**
     * @brief Main processing loop (called from audio thread)
     * @param samplesNeeded Number of samples needed
     * @return true if data produced, false if stopped
     */
    bool process(size_t samplesNeeded);

    struct BufferedStatus {
        uint64_t generation = 0;
        std::string path;
        double position = 0;
        bool ready = false;
        bool eof = false;
        std::string error;
        TrackInfo format;
        bool finalizing = false;
        uint64_t cacheBytes = 0;
        uint64_t peakCacheBytes = 0;
    };

    uint64_t startBuffered(size_t limitBytes, std::function<size_t(const TrackInfo&)> blockFrames);
    uint64_t queueBuffered(const std::string& path, const std::string& metadata);
    void setBufferedTransitionReady(std::function<bool(const TrackInfo&, const TrackInfo&)> callback);
    void failBufferedOutput(std::string reason);
    bool expireBufferedOutput(std::chrono::steady_clock::time_point now);
    BufferedStatus bufferedStatus() const;
    bool hasBufferedSession() const { return m_buffered.load(); }
    bool bufferedOutputInFlight() const { return m_bufferedOutput.load(); }
    uint64_t bufferedOutputGeneration() const { return m_bufferedOutputGeneration.load(); }

private:
    bool processBuffered();
    void retireBufferedLocked(std::unique_ptr<BufferedAudioTrack>& track);
    void stopBufferedLocked();
    void failBufferedOutputLocked(std::string reason);
    std::atomic<bool> m_buffered{false};
    std::atomic<bool> m_bufferedOutput{false};
    std::atomic<uint64_t> m_bufferedOutputGeneration{0};
    std::chrono::steady_clock::time_point m_bufferedOutputDeadline{};
    std::unique_ptr<BufferedAudioTrack> m_bufferedCurrent;
    std::unique_ptr<BufferedAudioTrack> m_bufferedNext;
    std::vector<std::unique_ptr<BufferedAudioTrack>> m_retiredBuffered;
    std::shared_ptr<DecodedTrackBudget> m_bufferedBudget;
    std::function<size_t(const TrackInfo&)> m_bufferedBlockFrames;
    std::function<bool(const TrackInfo&, const TrackInfo&)> m_bufferedTransitionReady;
    BufferedStatus m_bufferedStatus;
    bool m_bufferedFormatReady = false;
    bool m_bufferedAnnounced = false;
    bool m_bufferedSeekPending = false;
    bool m_bufferedNextRetried = false;
    bool m_bufferedFromQueue = false;
    bool m_bufferedAtBoundary = false;
    uint64_t m_bufferedCursor = 0;
    uint64_t m_nextBufferedGeneration = 0;
    std::atomic<State> m_state;
    std::atomic<int> m_trackNumber;
    std::atomic<uint64_t> m_trackGeneration{0};

    // Current and next track
    std::string m_currentURI;
    std::string m_currentMetadata;
    std::string m_nextURI;
    std::string m_nextMetadata;
    TrackInfo m_currentTrackInfo;
    TrackEndCallback m_trackEndCallback;
    SeekCompleteCallback m_seekCompleteCallback;

    // Decoders
    std::unique_ptr<AudioDecoder> m_currentDecoder;
    std::unique_ptr<AudioDecoder> m_nextDecoder;

    // Callbacks
    AudioCallback m_audioCallback;
    TrackChangeCallback m_trackChangeCallback;

    // Synchronization
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;

    // Buffer
    AudioBuffer m_buffer;

    // Playback tracking
    uint64_t m_samplesPlayed;
    int m_silenceCount;  // Pour drainage du buffer Diretta
    bool m_isDraining;   // Flag pour éviter de re-logger "Track finished"
    std::atomic<bool> m_formatChangePending{false};  // Preload detected format change, don't re-preload

    // Helper functions
    bool openCurrentTrack();
    bool preloadNextTrack();
    void transitionToNextTrack();

    // Thread-safe pending next track mechanism
    mutable std::mutex m_pendingMutex;
    std::atomic<bool> m_pendingNextTrack{false};
    std::string m_pendingNextURI;
    std::string m_pendingNextMetadata;

    // Preload thread management (replaces detached thread)
    std::thread m_preloadThread;
    std::atomic<bool> m_preloadRunning{false};
    void waitForPreloadThread();

    // Async seek mechanism to avoid deadlock
    // The UPnP thread sets these flags, the audio thread processes the seek
    std::atomic<bool> m_seekRequested{false};
    std::atomic<double> m_seekTarget{0.0};

    // Prevent copying
    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;
};

#endif // AUDIO_ENGINE_H
