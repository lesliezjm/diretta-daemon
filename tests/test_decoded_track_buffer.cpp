#include "DecodedTrackBuffer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <stdexcept>

namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void publish(DecodedTrackBuffer& track, size_t frames, std::initializer_list<uint8_t> bytes) {
    auto block = track.allocate(bytes.size(), false);
    require(bool(block), "expected cache allocation");
    std::copy(bytes.begin(), bytes.end(), block->data.get());
    block->frameCount = frames;
    block->validBytes = bytes.size();
    require(track.publish(std::move(block)), "expected cache publication");
}

void retainsCancelledReaderCharge() {
    const size_t charge = DecodedTrackBuffer::chargeFor(1);
    const auto budget = std::make_shared<DecodedTrackBudget>(charge * 2);
    DecodedTrackBuffer next(budget, 2, 0, false, charge);
    publish(next, 1, {5});
    auto reader = next.readAt(0, 1);
    require(reader.state == DecodedReadState::Data, "next block is readable");
    next.cancel();
    require(budget->usedBytes() == charge, "cancelled block remains charged while a reader holds it");
    require(next.readAt(0, 1).state == DecodedReadState::Cancelled, "cancelled slot must not publish data");
    reader.block.reset();
    require(budget->usedBytes() == 0 && budget->peakBytes() == charge, "last reader releases the charge");
}

void reservesOneCurrentOutputBlock() {
    const size_t charge = DecodedTrackBuffer::chargeFor(1);
    const auto budget = std::make_shared<DecodedTrackBudget>(2 * charge);
    DecodedTrackBuffer next(budget, 2, 0, false, charge);
    publish(next, 1, {9});
    require(!next.allocate(1, false), "next slot cannot spend current reserve");
    DecodedTrackBuffer current(budget, 1, 0, false);
    publish(current, 1, {3});
    require(budget->peakBytes() == 2 * charge, "budget high-water mark includes both slots");
}

void ringWrapsWithoutDroppingUnread() {
    const auto budget = std::make_shared<DecodedTrackBudget>(2 * DecodedTrackBuffer::chargeFor(1));
    DecodedTrackBuffer track(budget, 1, 0, false);
    require(track.readAt(0, 1).state == DecodedReadState::Waiting, "empty active buffer waits");
    for (uint8_t start : {0, 2, 4}) {
        publish(track, 1, {start});
        publish(track, 1, {static_cast<uint8_t>(start + 1)});
        for (uint64_t index = start; index < start + 2u; ++index) {
            const auto read = track.readAt(index, 1);
            require(read.state == DecodedReadState::Data && read.block->data[0] == index, "ring changed frame sequence");
            track.consumeThrough(index + 1);
        }
        require(budget->usedBytes() == 0, "consumed ring entries must free their charges");
    }
    track.finish();
    require(track.readAt(6, 1).state == DecodedReadState::End, "finished ring reached terminal EOF");
}

void switchesToRingWithoutLosingUnread() {
    const auto budget = std::make_shared<DecodedTrackBudget>(2 * DecodedTrackBuffer::chargeFor(1));
    DecodedTrackBuffer track(budget, 2, 0, true);
    publish(track, 1, {1});
    publish(track, 1, {2});
    track.consumeThrough(1);
    require(track.retainsConsumed() && track.readAt(0, 1).state == DecodedReadState::Data, "whole track supports backseek");
    track.useRing();
    require(!track.retainsConsumed() && track.readAt(0, 1).state != DecodedReadState::Data, "downgrade discards consumed data");
    require(track.readAt(1, 1).block->data[0] == 2, "downgrade must preserve unread data");
    publish(track, 1, {3});
}

void wakesWaiterOnCancel() {
    const auto budget = std::make_shared<DecodedTrackBudget>(DecodedTrackBuffer::chargeFor(1));
    DecodedTrackBuffer track(budget, 1, 0, true);
    publish(track, 1, {1});
    std::promise<void> trying;
    auto reader = std::async(std::launch::async, [&] {
        trying.set_value();
        return track.allocate(1);
    });
    trying.get_future().wait();
    require(reader.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout, "producer must wait for budget");
    track.cancel();
    if (reader.wait_for(std::chrono::seconds(1)) != std::future_status::ready) std::abort();
    require(!reader.get(), "cancelled waiter must not reserve a block");
}

void reportsFailureWhenNoBlockCanFit() {
    const auto budget = std::make_shared<DecodedTrackBudget>(DecodedTrackBuffer::chargeFor(1));
    DecodedTrackBuffer track(budget, 1, 0, true);
    require(!track.allocate(2), "allocation larger than budget must return immediately");
    track.fail("too little buffer memory");
    const auto read = track.readAt(0, 1);
    require(read.state == DecodedReadState::Failed && read.error == "too little buffer memory", "preserve terminal error");
}

void slicesDsdPlanesAtSameOffset() {
    const auto budget = std::make_shared<DecodedTrackBudget>(DecodedTrackBuffer::chargeFor(6));
    DecodedTrackBuffer track(budget, 1, 0, true);
    publish(track, 24, {11, 12, 13, 21, 22, 23});
    TrackInfo format;
    format.isDSD = true;
    std::array<uint8_t, 2> output{};
    require(track.readAt(8, 8).copyTo(output.data(), format) == 2 && output == std::array<uint8_t, 2>{12, 22},
            "DSD slices must copy the same time interval from each plane");
}
}

int main(int argc, char** argv) {
    const std::pair<const char*, void (*)()> cases[] = {
        {"buffer_retains_cancelled_reader_charge", retainsCancelledReaderCharge},
        {"buffer_reserves_one_current_output_block", reservesOneCurrentOutputBlock},
        {"buffer_ring_wraps_without_dropping_unread", ringWrapsWithoutDroppingUnread},
        {"buffer_switches_to_ring_on_unknown_or_underestimated_length", switchesToRingWithoutLosingUnread},
        {"buffer_wakes_waiter_on_cancel", wakesWaiterOnCancel},
        {"buffer_reports_failure_when_no_block_can_fit", reportsFailureWhenNoBlockCanFit},
        {"buffer_slices_dsd_planes_at_the_same_offset", slicesDsdPlanesAtSameOffset},
    };
    try {
        bool matched = false;
        for (const auto& test : cases) {
            if (argc == 1 || (argc == 2 && std::string(argv[1]) == test.first)) {
                matched = true;
                test.second();
            }
        }
        require(matched, "unknown decoded buffer test");
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "Decoded track buffer tests passed\n";
}
