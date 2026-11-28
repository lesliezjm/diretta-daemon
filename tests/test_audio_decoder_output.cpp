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
        require(argc < 3 && (selected.empty() || selected == "legacy_output_matches_fixture" ||
                            selected == "decoded_valid_bytes_excludes_dff_scratch" ||
                            selected == "source_distinguishes_short_eof_from_read_error" ||
                            selected == "source_interrupts_http_open" ||
                            selected == "start_publishes_before_consumer_frees_space" ||
                            selected == "start_sends_first_block_before_source_eof"), "unknown decoder output test");
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "Decoder output tests passed\n";
}
