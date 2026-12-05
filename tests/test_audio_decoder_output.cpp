#include "AudioEngine.h"
#include "BufferedAudioTrack.h"
#include "LogLevel.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <future>
#include <poll.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

bool g_verbose = false;
int g_rtPriority = 0;
LogLevel g_logLevel = LogLevel::ERROR;

namespace {
using Bytes = std::vector<uint8_t>;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void append(Bytes& bytes, const std::string& text) {
    bytes.insert(bytes.end(), text.begin(), text.end());
}

void number(Bytes& bytes, uint64_t value, size_t width, bool bigEndian = false) {
    for (size_t index = 0; index < width; ++index) {
        const auto shift = (bigEndian ? width - index - 1 : index) * 8;
        bytes.push_back(static_cast<uint8_t>(value >> shift));
    }
}

struct Fixture {
    std::string path;

    Fixture(const std::string& extension, const Bytes& bytes) {
        path = "/tmp/diretta-decoder-XXXXXX" + extension;
        const int file = mkstemps(path.data(), extension.size());
        require(file >= 0, "fixture path was not created");
        close(file);
        std::ofstream output(path, std::ios::binary);
        output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        require(output.good(), "fixture bytes were not written");
    }

    ~Fixture() { unlink(path.c_str()); }
};

constexpr size_t pcmFrames = 5;

Bytes waveFixture(uint32_t bitDepth, Bytes& expected, size_t frames = pcmFrames) {
    Bytes samples;
    const auto width = bitDepth / 8;
    for (size_t frame = 0; frame < frames; ++frame) {
        for (const uint32_t base : {0x12000000u, 0xea000000u}) {
            const auto container = base + (frame << 16);
            const auto value = container >> (32 - bitDepth);
            number(samples, value, width);
            if (bitDepth == 24) number(expected, container, 4);
            else number(expected, value, width);
        }
    }
    Bytes file;
    append(file, "RIFF");
    number(file, 36 + samples.size(), 4);
    append(file, "WAVEfmt ");
    number(file, 16, 4);
    number(file, 1, 2);
    number(file, 2, 2);
    number(file, 44100, 4);
    number(file, 44100 * 2 * width, 4);
    number(file, 2 * width, 2);
    number(file, bitDepth, 2);
    append(file, "data");
    number(file, samples.size(), 4);
    file.insert(file.end(), samples.begin(), samples.end());
    return file;
}

constexpr uint32_t dsdRate = 2822400;
const Bytes dsdLeft{0x12, 0x34, 0x56};
const Bytes dsdRight{0x87, 0xa9, 0xcb};

Bytes dsfFixture() {
    constexpr size_t blockBytes = 4096;
    Bytes file;
    append(file, "DSD ");
    number(file, 28, 8);
    number(file, 28 + 52 + 12 + blockBytes * 2, 8);
    number(file, 0, 8);
    append(file, "fmt ");
    for (const auto value : {52u, 0u, 1u, 0u, 2u, 2u, dsdRate, 1u, 24u, 0u, 4096u, 0u}) {
        number(file, value, 4);
    }
    append(file, "data");
    number(file, 12 + blockBytes * 2, 8);
    for (const auto* plane : {&dsdLeft, &dsdRight}) {
        file.insert(file.end(), plane->begin(), plane->end());
        file.resize(file.size() + blockBytes - plane->size());
    }
    return file;
}

void chunk(Bytes& file, const std::string& tag, const Bytes& data) {
    append(file, tag);
    number(file, data.size(), 8, true);
    file.insert(file.end(), data.begin(), data.end());
    if (data.size() % 2) file.push_back(0);
}

Bytes dffFixture() {
    Bytes properties;
    append(properties, "SND ");
    Bytes rate;
    number(rate, dsdRate, 4, true);
    chunk(properties, "FS  ", rate);
    Bytes channels;
    number(channels, 2, 2, true);
    append(channels, "SLFTSRGT");
    chunk(properties, "CHNL", channels);
    chunk(properties, "CMPR", {0x44, 0x53, 0x44, 0x20});
    Bytes payload;
    append(payload, "DSD ");
    chunk(payload, "PROP", properties);
    Bytes samples;
    for (size_t index = 0; index < dsdLeft.size(); ++index) {
        samples.push_back(dsdLeft[index]);
        samples.push_back(dsdRight[index]);
    }
    chunk(payload, "DSD ", samples);
    Bytes file;
    chunk(file, "FRM8", payload);
    return file;
}

void legacyOutputMatchesFixture() {
    for (const uint32_t bits : {16u, 24u, 32u}) {
        Bytes expected;
        const Fixture fixture(".wav", waveFixture(bits, expected));
        AudioDecoder decoder;
        require(decoder.open(fixture.path), "PCM fixture did not open");
        const auto& format = decoder.getTrackInfo();
        require(format.sampleRate == 44100 && format.bitDepth == bits &&
                    format.channels == 2 && !format.isDSD, "PCM fixture format changed");
        AudioBuffer buffer;
        require(decoder.readSamples(buffer, 2048, 44100, bits) == pcmFrames, "PCM tail lost frames");
        require(std::equal(expected.begin(), expected.end(), buffer.data()), "PCM interleaved bytes changed");
        require(decoder.readSamples(buffer, 2048, 44100, bits) == 0 && decoder.isEOF(), "PCM stream did not reach EOF");
    }
    for (const bool isDff : {false, true}) {
        const Fixture fixture(isDff ? ".dff" : ".dsf", isDff ? dffFixture() : dsfFixture());
        AudioDecoder decoder;
        require(decoder.open(fixture.path), "DSD fixture did not open");
        const auto& format = decoder.getTrackInfo();
        require(format.sampleRate == dsdRate && format.channels == 2 && format.isDSD &&
                    format.dsdSourceFormat == (isDff ? TrackInfo::DSDSourceFormat::DFF : TrackInfo::DSDSourceFormat::DSF),
                "DSD track format changed");
        AudioBuffer buffer;
        const auto frames = decoder.readSamples(buffer, 16, dsdRate, format.bitDepth);
        require(frames == 16, "DSD did not return 16 samples per channel");
        const Bytes expected{0x12, 0x34, 0x87, 0xa9};
        require(std::equal(expected.begin(), expected.end(), buffer.data()), "DSD planes changed order or bit order");
        if (isDff) {
            require(decoder.readSamples(buffer, 16, dsdRate, format.bitDepth) == 8, "DFF tail lost samples");
            require(buffer.data()[0] == 0x56 && buffer.data()[1] == 0xcb, "DFF tail planes are not compact");
            require(decoder.readSamples(buffer, 16, dsdRate, format.bitDepth) == 0, "DFF read past EOF");
        }
    }
}

void decodedValidBytesExcludesDffScratch() {
    TrackInfo format;
    format.isDSD = true;
    format.channels = 2;
    format.dsdSourceFormat = TrackInfo::DSDSourceFormat::DFF;
    require(decodedValidBytes(format, 16) == 4, "16 stereo DSD samples must be exactly four valid bytes");
    require(decodedValidBytes(format, 8) == 2, "8 stereo DSD tail samples must be exactly two valid bytes");
    format.isDSD = false;
    for (const uint32_t bits : {16u, 24u, 32u}) {
        format.bitDepth = bits;
        require(decodedValidBytes(format, 5) == (bits == 16 ? 20 : 40), "PCM container width changed");
    }
}

void bufferedSourceDistinguishesShortEofAndError() {
    TrackInfo format;
    const std::atomic<bool> cancelled{false};
    Bytes expected;
    const Fixture fixture(".wav", waveFixture(24, expected));
    auto truncatedBytes = dffFixture();
    truncatedBytes.resize(truncatedBytes.size() - 2);
    const Fixture truncated(".dff", truncatedBytes);
    for (const Fixture* input : {&fixture, &truncated}) {
        AudioDecoder decoder;
        decoder.enableBufferedRead(cancelled);
        require(decoder.open(input->path), "buffered fixture open failed");
        format = decoder.getTrackInfo();
        const size_t frames = format.isDSD ? 32 : 2048;
        Bytes output(decodedValidBytes(format, frames));
        const auto block = decoder.readDecodedBlock(output.data(), frames, format);
        require(block.state == DecoderReadState::Data, "short source must produce its valid tail");
        if (!format.isDSD) {
            require(block.frames == pcmFrames && block.bytes == expected.size(), "short PCM block has wrong size");
            require(std::equal(expected.begin(), expected.end(), output.begin()), "buffered bytes differ from direct read");
        }
        const auto terminal = decoder.readDecodedBlock(output.data(), frames, format);
        require(terminal.state == (format.isDSD ? DecoderReadState::Failed : DecoderReadState::End),
                "truncated DFF and normal PCM EOF must have different terminal states");
        if (format.isDSD) require(!terminal.error.empty(), "read error needs a reason");
    }
}

void bufferedSourceInterruptsHttpOpen() {
    for (const bool dff : {false, true}) {
        const int listener = socket(AF_INET, SOCK_STREAM, 0);
        require(listener >= 0, "socket creation failed");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
                    listen(listener, 1) == 0, "could not listen for stalled HTTP fixture");
        socklen_t length = sizeof(address);
        require(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0, "cannot read fixture port");
        const std::string url = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) +
                                (dff ? "/track.dff" : "/track.wav");
        std::atomic<bool> cancelled{false};
        auto result = std::async(std::launch::async, [&] {
            AudioDecoder decoder;
            decoder.enableBufferedRead(cancelled);
            const bool opened = decoder.open(url);
            return std::make_pair(opened, decoder.bufferedReadError());
        });
        pollfd readable{listener, POLLIN, 0};
        require(poll(&readable, 1, 2000) == 1, "FFmpeg did not open the stalled source");
        const int client = accept(listener, nullptr, nullptr);
        require(client >= 0, "could not accept FFmpeg fixture connection");
        cancelled.store(true);
        const auto readiness = result.wait_for(std::chrono::seconds(1));
        close(client);
        close(listener);
        const auto outcome = result.get();
        require(readiness == std::future_status::ready && !outcome.first && outcome.second == "source read cancelled",
                "cancellation must interrupt stalled HTTP open and identify its cause");
    }
}

void backgroundPublishesBeforeConsumerFreesSpace() {
    Bytes expected;
    const Fixture fixture(".wav", waveFixture(24, expected));
    const auto budget = std::make_shared<DecodedTrackBudget>(DecodedTrackBuffer::chargeFor(16));
    BufferedAudioTrack track(budget, 44, fixture.path, {}, [](const TrackInfo&) { return 2; });
    track.start();
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    Bytes actual;
    uint64_t consumed = 0;
    while (std::chrono::steady_clock::now() < limit) {
        auto read = track.read(consumed, 2);
        if (read.state == DecodedReadState::Waiting) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (read.state == DecodedReadState::End) break;
        require(read.state == DecodedReadState::Data && read.block->generation == 44, "wrong source generation");
        TrackInfo format;
        uint64_t firstFrame = 0;
        require(track.format(format, firstFrame) && firstFrame == 0, "source did not publish format");
        const auto start = actual.size();
        actual.resize(start + decodedValidBytes(format, read.frameCount));
        require(read.copyTo(actual.data() + start, format) == actual.size() - start, "could not read cached PCM");
        consumed += read.frameCount;
        track.consumeThrough(consumed);
        if (consumed == 2) require(!track.finished(), "track must publish the first block before finishing");
    }
    require(consumed == pcmFrames && actual == expected, "threaded cache failed to deliver all source frames");
    require(budget->peakBytes() <= budget->limitBytes(), "cache exceeded its byte budget");
    track.cancel();
    require(budget->usedBytes() == 0, "cancel must free all unreferenced blocks");
}

void startSendsFirstBlockBeforeSourceEof() {
    using Clock = std::chrono::steady_clock;
    for (const size_t budgetMiB : {256u, 2048u}) {
        constexpr size_t chunkFrames = 2048;
        constexpr size_t firstBytes = chunkFrames * 4;
        Bytes expected;
        const auto payload = waveFixture(16, expected, 8 * chunkFrames);
        const int listener = socket(AF_INET, SOCK_STREAM, 0);
        require(listener >= 0, "could not create slow HTTP fixture listener");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
                    listen(listener, 1) == 0, "could not listen for slow HTTP fixture");
        socklen_t length = sizeof(address);
        require(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0, "could not read slow source port");
        const auto budget = std::make_shared<DecodedTrackBudget>(budgetMiB * 1024 * 1024);
        const auto url = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/first-block.wav";
        BufferedAudioTrack track(budget, 77, url, {}, [](const TrackInfo&) { return chunkFrames; });
        track.start();
        pollfd readable{listener, POLLIN, 0};
        const int pending = poll(&readable, 1, 2000);
        const int client = pending == 1 ? accept(listener, nullptr, nullptr) : -1;
        close(listener);
        require(client >= 0, "client did not open the slow source");
        const struct timeval timeout{1, 0};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        char request[1024];
        const auto requestBytes = recv(client, request, sizeof(request), 0);
        const auto headers = "HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: " +
                             std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n";
        const auto headersSent = send(client, headers.data(), headers.size(), MSG_NOSIGNAL);
        const auto payloadSent = send(client, payload.data(), 44 + firstBytes, MSG_NOSIGNAL);
        const auto limit = Clock::now() + std::chrono::seconds(2);
        DecodedRead read;
        while (Clock::now() < limit) {
            read = track.read(0, chunkFrames);
            if (read.state != DecodedReadState::Waiting) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const bool blockedAfterFirst = !track.finished();
        track.cancel();
        close(client);
        require(requestBytes > 0 && headersSent == static_cast<ssize_t>(headers.size()) &&
                    payloadSent == static_cast<ssize_t>(44 + firstBytes), "could not feed the first fixture block");
        require(read.state == DecodedReadState::Data && read.frameCount == chunkFrames && blockedAfterFirst,
                "first 2048 PCM frames must be published with source EOF still blocked");
        require(std::equal(expected.begin(), expected.begin() + firstBytes, read.block->data.get()), "first block changed bytes");
    }
}

void bufferedDisconnectReleasesPausedSession() {
    Bytes expected;
    const Fixture fixture(".wav", waveFixture(16, expected, 8192));
    constexpr size_t budget = 256 * 1024;
    AudioEngine engine;
    engine.setCurrentURI(fixture.path, {});
    engine.setAudioCallback([](const AudioBuffer&, size_t, uint32_t, uint32_t, uint32_t) { return true; });
    const auto generation = engine.startBuffered(budget, [](const TrackInfo&) { return 2048; });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!engine.bufferedStatus().ready && std::chrono::steady_clock::now() < deadline) {
        if (!engine.process(2048)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    engine.pause();
    const auto before = engine.bufferedStatus();
    require(generation && before.ready && before.cacheBytes && engine.getState() == AudioEngine::State::PAUSED,
            "expected an active paused cache before disconnect");

    engine.failBufferedOutput("Diretta Target disconnected");
    const auto after = engine.bufferedStatus();
    require(engine.getState() == AudioEngine::State::STOPPED && !after.ready && !after.eof &&
                after.error == "Diretta Target disconnected", "disconnect did not report an output failure");
    require(after.generation == generation && after.position == before.position && after.cacheBytes == 0,
            "disconnect did not preserve playback identity and release cache");
    require(engine.startBuffered(budget, [](const TrackInfo&) { return 2048; }) > generation,
            "restart must use a new generation");
}

void bufferedFirstOutputHasDeadline() {
    using namespace std::chrono_literals;
    Bytes expected;
    const Fixture fixture(".wav", waveFixture(16, expected, 8192));
    AudioEngine engine;
    engine.setCurrentURI(fixture.path, {});
    std::promise<std::chrono::steady_clock::time_point> entered;
    std::promise<void> release;
    auto releaseOutput = release.get_future();
    engine.setAudioCallback([&](const AudioBuffer&, size_t, uint32_t, uint32_t, uint32_t) {
        entered.set_value(std::chrono::steady_clock::now());
        releaseOutput.wait();
        return true;
    });
    const auto generation = engine.startBuffered(256 * 1024, [](const TrackInfo&) { return 2048; });
    auto firstOutput = entered.get_future();
    auto processing = std::async(std::launch::async, [&] {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!engine.process(2048) && std::chrono::steady_clock::now() < deadline &&
               engine.getState() != AudioEngine::State::STOPPED) std::this_thread::sleep_for(1ms);
    });
    if (firstOutput.wait_for(2s) != std::future_status::ready) {
        release.set_value();
        processing.get();
        require(false, "fixture did not hand audio to output");
    }
    const auto firstBlock = firstOutput.get();
    const bool earlyExpiry = engine.expireBufferedOutput(firstBlock + 11s);
    const bool expired = engine.expireBufferedOutput(firstBlock + 12s);
    const auto expiredStatus = engine.bufferedStatus();
    release.set_value();
    processing.get();
    const auto finalStatus = engine.bufferedStatus();
    require(!earlyExpiry && expired, "first output must time out at 12 seconds");
    require(expiredStatus.generation == generation && expiredStatus.error == "Diretta output did not become ready within 12 seconds" &&
            !expiredStatus.ready && !expiredStatus.eof && expiredStatus.position == 0, "output timeout did not report the pending track failure");
    require(expiredStatus.cacheBytes == 0, "expired output held a cache block after copying it");
    require(!finalStatus.ready && finalStatus.position == 0 && engine.getState() == AudioEngine::State::STOPPED,
            "late output resurrected an expired session");
}

void bufferedOutputMatchesDirectCallback() {
    struct Output {
        Bytes pcm;
        std::vector<Bytes> planes;
        TrackInfo format;
        size_t frames = 0;
        bool ended = false;
    };
    const auto capture = [](const Fixture& fixture, bool buffered, size_t blockFrames, size_t budget) {
        AudioEngine engine;
        Output output;
        engine.setAudioCallback([&](const AudioBuffer& buffer, size_t count, uint32_t rate, uint32_t bits,
                                    uint32_t channels) {
            output.format = engine.getCurrentTrackInfo();
            require(output.format.sampleRate == rate && output.format.bitDepth == bits &&
                output.format.channels == channels, "callback format disagrees with source");
            output.frames += count;
            if (output.format.isDSD) {
                require(count % 8 == 0, "DSD callback lacked a full packed byte");
                output.planes.resize(channels);
                const size_t stride = count / 8;
                for (size_t channel = 0; channel < channels; ++channel) {
                    const auto* start = buffer.data() + channel * stride;
                    output.planes[channel].insert(output.planes[channel].end(), start, start + stride);
                }
            } else {
                const auto bytes = decodedValidBytes(output.format, count);
                output.pcm.insert(output.pcm.end(), buffer.data(), buffer.data() + bytes);
            }
            return true;
        });
        engine.setTrackEndCallback([&](uint64_t) { output.ended = true; });
        engine.setCurrentURI(fixture.path, {});
        if (buffered) {
            require(engine.startBuffered(budget, [blockFrames](const TrackInfo&) { return blockFrames; }) != 0,
                    "buffered callback fixture was rejected");
        } else {
            require(engine.play(), "direct callback fixture was rejected");
        }
        const auto expires = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (engine.getState() != AudioEngine::State::STOPPED && std::chrono::steady_clock::now() < expires) {
            if (!engine.process(blockFrames)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require(output.ended && engine.getState() == AudioEngine::State::STOPPED, "callback did not reach track end");
        if (buffered) {
            const auto status = engine.bufferedStatus();
            require(status.eof && status.error.empty() && status.cacheBytes == 0 && status.peakCacheBytes <= budget,
                    "buffered output did not reach successful EOF inside its budget");
        }
        return output;
    };
    const auto verify = [&](const Fixture& fixture, size_t blockFrames, size_t capacity) {
        const auto direct = capture(fixture, false, blockFrames, 0);
        const auto buffered = capture(fixture, true, blockFrames, DecodedTrackBuffer::chargeFor(capacity));
        require(direct.frames > 0 && direct.frames == buffered.frames, "direct and buffered callback frame counts differ");
        require(direct.pcm == buffered.pcm && direct.planes == buffered.planes, "direct and buffered callback bytes differ");
        require(direct.format.sampleRate == buffered.format.sampleRate && direct.format.channels == buffered.format.channels &&
                direct.format.bitDepth == buffered.format.bitDepth && direct.format.isDSD == buffered.format.isDSD &&
                direct.format.dsdSourceFormat == buffered.format.dsdSourceFormat, "direct and buffered callback formats differ");
    };
    for (const uint32_t bits : {16u, 24u, 32u}) {
        Bytes expected;
        const Fixture fixture(".wav", waveFixture(bits, expected));
        verify(fixture, 2, bits == 16 ? 8 : 16);
    }
    const Fixture dsf(".dsf", dsfFixture());
    const Fixture dff(".dff", dffFixture());
    verify(dsf, 16, 4);
    verify(dff, 16, 4);
}

void bufferedSeekOutputMatchesSource() {
    using namespace std::chrono_literals;
    constexpr size_t blockFrames = 2048;
    constexpr size_t bytesPerFrame = 8;
    constexpr double seekSeconds = 0.5;
    constexpr size_t seekFrame = 22050;
    Bytes expected;
    const Fixture fixture(".wav", waveFixture(24, expected, 44100));

    for (bool retain : {true, false}) {
        const size_t blockCharge = DecodedTrackBuffer::chargeFor(blockFrames * bytesPerFrame);
        const size_t budget = (retain ? 32 : 2) * blockCharge;
        AudioEngine engine;
        Bytes output;
        engine.setCurrentURI(fixture.path, {});
        engine.setAudioCallback([&](const AudioBuffer& buffer, size_t frames, uint32_t, uint32_t, uint32_t) {
            output.assign(buffer.data(), buffer.data() + frames * bytesPerFrame);
            return true;
        });
        bool seekFinished = false;
        engine.setSeekCompleteCallback([&](double, bool ok) { seekFinished = ok; });
        const auto generation = engine.startBuffered(budget, [](const TrackInfo&) { return blockFrames; });
        require(generation > 0, "fixture must start in memory playback mode");
        auto deadline = std::chrono::steady_clock::now() + 2s;
        while (output.empty() && std::chrono::steady_clock::now() < deadline) {
            if (!engine.process(blockFrames)) std::this_thread::sleep_for(1ms);
        }
        require(!output.empty(), "fixture must output audio before pausing");
        engine.pause();

        if (retain) {
            deadline = std::chrono::steady_clock::now() + 2s;
            while (engine.bufferedStatus().cacheBytes < expected.size() &&
                   std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
            require(engine.bufferedStatus().cacheBytes >= expected.size(), "fixture must have a complete retained cache");
        }

        output.clear();
        require(engine.seek(seekSeconds), "paused buffered seek must be accepted");
        deadline = std::chrono::steady_clock::now() + 2s;
        while (!seekFinished && std::chrono::steady_clock::now() < deadline) {
            engine.process(blockFrames);
            if (!seekFinished) std::this_thread::sleep_for(1ms);
        }
        const auto ready = engine.bufferedStatus();
        require(seekFinished && ready.position == seekSeconds && engine.getState() == AudioEngine::State::PAUSED &&
                output.empty(), "seek must move the cursor while preserving pause");
        require((ready.generation == generation) == retain, "only the ring seek must start a replacement generation");
        require(engine.play(), "resume after buffered seek must be accepted");
        require(engine.process(blockFrames) && !output.empty(), "first post-seek output must be available");
        require(std::equal(output.begin(), output.end(), expected.begin() + seekFrame * bytesPerFrame),
                "first post-seek output must match the requested source frame");
        require(engine.bufferedStatus().peakCacheBytes <= budget, "seeking must honor the cache budget");
    }
}
}

int main(int argc, char** argv) {
    const std::string selected = argc == 2 ? argv[1] : "";
    try {
        if (selected.empty() || selected == "legacy_output_matches_fixture") legacyOutputMatchesFixture();
        if (selected.empty() || selected == "decoded_valid_bytes_excludes_dff_scratch") decodedValidBytesExcludesDffScratch();
        if (selected.empty() || selected == "source_distinguishes_short_eof_from_read_error") bufferedSourceDistinguishesShortEofAndError();
        if (selected.empty() || selected == "source_interrupts_http_open") bufferedSourceInterruptsHttpOpen();
        if (selected.empty() || selected == "start_publishes_before_consumer_frees_space") backgroundPublishesBeforeConsumerFreesSpace();
        if (selected.empty() || selected == "start_sends_first_block_before_source_eof") startSendsFirstBlockBeforeSourceEof();
        if (selected.empty() || selected == "buffered_output_matches_direct_callback") bufferedOutputMatchesDirectCallback();
        if (selected.empty() || selected == "buffered_seek_output_matches_source") bufferedSeekOutputMatchesSource();
        if (selected.empty() || selected == "buffered_disconnect_releases_paused_session") bufferedDisconnectReleasesPausedSession();
        if (selected.empty() || selected == "buffered_first_output_has_deadline") bufferedFirstOutputHasDeadline();
        require(argc < 3 && (selected.empty() || selected == "legacy_output_matches_fixture" ||
                            selected == "decoded_valid_bytes_excludes_dff_scratch" ||
                            selected == "source_distinguishes_short_eof_from_read_error" ||
                            selected == "source_interrupts_http_open" ||
                            selected == "start_publishes_before_consumer_frees_space" ||
                            selected == "start_sends_first_block_before_source_eof" ||
                            selected == "buffered_output_matches_direct_callback" ||
                            selected == "buffered_seek_output_matches_source" ||
                            selected == "buffered_disconnect_releases_paused_session" ||
                            selected == "buffered_first_output_has_deadline"), "unknown decoder output test");
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "Decoder output tests passed\n";
}
