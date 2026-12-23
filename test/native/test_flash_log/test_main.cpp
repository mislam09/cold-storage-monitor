#include <unity.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <random>
#include <vector>

#include "coldcore/flash_log.hpp"
#include "sim_flash.hpp"

using namespace csm;
using namespace csm::test;

namespace {

constexpr uint32_t kPayload = 20;
constexpr uint32_t kSlots = 127;  // records per sector with a 32 byte slot

using Payload = std::array<uint8_t, kPayload>;

Payload payload_for(uint32_t value) {
    Payload p{};
    for (size_t i = 0; i < p.size(); ++i) p[i] = static_cast<uint8_t>(value * 31 + i * 7 + (value >> 8));
    return p;
}

struct Device {
    explicit Device(uint32_t sectors) : flash(sectors, power) {}

    FlashLog& boot(uint32_t fresh_id = 0xABCD) {
        log = std::make_unique<FlashLog>(lock, kPayload, table);
        TEST_ASSERT_TRUE(log->mount(flash, fresh_id));
        return *log;
    }

    PowerSupply power;
    SimFlash flash;
    StdLock lock;
    std::array<FlashLog::Sector, 256> table;
    std::unique_ptr<FlashLog> log;
};

std::vector<uint32_t> pending(FlashLog& log) {
    std::vector<uint32_t> out;
    Payload p;
    for (uint32_t seq = 0; (seq = log.next_pending(seq, p.data())) != 0; ++seq) {
        TEST_ASSERT_TRUE_MESSAGE(p == payload_for(seq), "payload does not belong to this number");
        out.push_back(seq);
    }
    return out;
}

void append_n(FlashLog& log, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t seq = log.next_seq();
        TEST_ASSERT_EQUAL_UINT32(seq, log.append(payload_for(seq).data()));
    }
}

void test_records_and_acks_survive_restart() {
    Device d(4);
    append_n(d.boot(), 200);
    for (uint32_t seq = 1; seq <= 200; seq += 2) TEST_ASSERT_TRUE(d.log->ack(seq));
    const uint32_t id = d.log->log_id();

    FlashLog& log = d.boot(0x9999);
    TEST_ASSERT_EQUAL_HEX32(id, log.log_id());
    TEST_ASSERT_EQUAL_UINT32(201, log.next_seq());
    const auto left = pending(log);
    TEST_ASSERT_EQUAL_UINT32(100, left.size());
    for (size_t i = 0; i < left.size(); ++i) TEST_ASSERT_EQUAL_UINT32(2 * (i + 1), left[i]);
    TEST_ASSERT_EQUAL_UINT32(0, d.flash.illegal_writes);
}

void test_numbering_continues_when_everything_was_delivered_and_erased() {
    Device d(3);
    append_n(d.boot(), 5 * kSlots);
    for (uint32_t seq = d.log->oldest_seq(); seq < d.log->next_seq(); ++seq) d.log->ack(seq);
    TEST_ASSERT_EQUAL_UINT32(5 * kSlots + 1, d.boot().next_seq());
}

// The newest sector was opened, but the power failed before its first record,
// and every older sector has become unreadable. Only the header still knows the
// next number.
void test_numbering_survives_in_the_header_alone() {
    Device d(3);
    append_n(d.boot(), 2 * kSlots);
    d.power.cut_at(d.power.operations() + 3, PowerSupply::Tear::kNotStarted);  // erase, header, record
    bool cut = false;
    try {
        append_n(*d.log, 1);
    } catch (const PowerCut&) {
        cut = true;
    }
    TEST_ASSERT_TRUE(cut);
    for (uint32_t i = 0; i < 2 * Flash::kSectorSize; ++i) d.flash.cells()[i] = 0;
    TEST_ASSERT_EQUAL_UINT32(2 * kSlots + 1, d.boot().next_seq());
}

// An interrupted erase can blank the header and leave old records behind it.
void test_sector_with_blank_header_is_erased_before_use() {
    Device d(4);
    append_n(d.boot(), kSlots);
    std::vector<uint8_t>& cells = d.flash.cells();
    std::copy_n(cells.begin() + 32, Flash::kSectorSize - 32, cells.begin() + Flash::kSectorSize + 32);
    append_n(d.boot(), kSlots);
    TEST_ASSERT_EQUAL_UINT32(0, d.flash.illegal_writes);
    TEST_ASSERT_EQUAL_UINT32(0, d.log->stats().io_failures);
    TEST_ASSERT_EQUAL_UINT32(2 * kSlots, pending(d.boot()).size());
}

// The receiver has all of these numbers already, so none may be used again.
void test_damaged_header_costs_no_record_and_no_number() {
    constexpr size_t kHeaderBytes = 28;
    for (size_t byte = 0; byte < kHeaderBytes; ++byte) {
        for (int bit = 0; bit < 8; ++bit) {
            Device d(4);
            append_n(d.boot(), kSlots + 20);
            d.flash.cells()[Flash::kSectorSize + byte] ^= static_cast<uint8_t>(1 << bit);
            FlashLog& log = d.boot();
            TEST_ASSERT_EQUAL_UINT32(1, log.oldest_seq());
            TEST_ASSERT_EQUAL_UINT32(kSlots + 21, log.next_seq());
            append_n(log, 1);
            TEST_ASSERT_EQUAL_UINT32(kSlots + 21, pending(log).size());
        }
    }
}

void test_damaged_headers_anywhere_in_a_full_ring() {
    constexpr uint32_t kSectors = 6;
    for (uint32_t laps = 0; laps < 2; ++laps) {
        for (uint32_t first = 0; first < kSectors; ++first) {
            for (uint32_t count = 1; count <= 2; ++count) {
                Device d(kSectors);
                const uint32_t written = (laps * kSectors + kSectors - 2) * kSlots + 50;
                append_n(d.boot(), written);
                const uint32_t oldest = d.log->oldest_seq();
                const uint32_t id = d.log->log_id();
                for (uint32_t i = 0; i < count; ++i) {
                    d.flash.cells()[(first + i) % kSectors * Flash::kSectorSize] ^= 1;
                }
                FlashLog& log = d.boot(0x9999);
                TEST_ASSERT_EQUAL_HEX32(id, log.log_id());
                TEST_ASSERT_EQUAL_UINT32(written + 1, log.next_seq());
                // Of two neighbours at the old end, only one borders on a sector
                // that tells its place.
                const size_t lost = count == 2 ? kSlots : 0;
                TEST_ASSERT_GREATER_OR_EQUAL(written + 1 - oldest - lost, pending(log).size());
                append_n(log, 3 * kSectors * kSlots);
                TEST_ASSERT_EQUAL_UINT32(0, d.flash.illegal_writes);
                const auto left = pending(d.boot());
                TEST_ASSERT_EQUAL_UINT32(left.back() - left.front() + 1, left.size());
            }
        }
    }
}

void test_number_of_a_delivered_record_is_not_reused_after_damage() {
    Device d(4);
    append_n(d.boot(), 10);
    TEST_ASSERT_TRUE(d.log->ack(9));
    TEST_ASSERT_TRUE(d.log->ack(10));
    for (const uint32_t slot : {9, 10}) d.flash.cells()[slot * 32 + 7] ^= 0x10;
    TEST_ASSERT_EQUAL_UINT32(11, d.boot().next_seq());
}

// Records of an abandoned log stay in flash until the ring reaches them.
void test_records_of_an_older_log_are_not_taken_over() {
    Device d(4);
    append_n(d.boot(0x1111), 3 * kSlots);
    for (uint32_t i = 0; i < 4; ++i) d.flash.cells()[i * Flash::kSectorSize] ^= 1;
    append_n(d.boot(0x2222), 5);
    FlashLog& log = d.boot(0x3333);
    TEST_ASSERT_EQUAL_HEX32(0x2222, log.log_id());
    TEST_ASSERT_EQUAL_UINT32(6, log.next_seq());
    TEST_ASSERT_EQUAL_UINT32(5, pending(log).size());
}

void test_full_log_drops_oldest_and_says_so() {
    Device d(4);
    append_n(d.boot(), 10 * kSlots + 5);
    const auto stats = d.log->stats();
    TEST_ASSERT_EQUAL_UINT32(3 * kSlots, stats.capacity);
    TEST_ASSERT_EQUAL_UINT32(3 * kSlots + 5, stats.pending);
    TEST_ASSERT_EQUAL_UINT32(7 * kSlots, stats.overwritten);
    TEST_ASSERT_EQUAL_UINT32(7 * kSlots + 1, stats.oldest_seq);
    const auto left = pending(*d.log);
    TEST_ASSERT_EQUAL_UINT32(stats.oldest_seq, left.front());
    TEST_ASSERT_EQUAL_UINT32(10 * kSlots + 5, left.back());
    TEST_ASSERT_EQUAL_UINT32(stats.pending, left.size());
}

void test_wear_is_even() {
    Device d(8);
    append_n(d.boot(), 100 * 8 * kSlots);
    for (const uint32_t erases : d.flash.erases()) TEST_ASSERT_UINT32_WITHIN(1, 100, erases);
    TEST_ASSERT_UINT32_WITHIN(1, 100, d.boot().stats().max_erase_count);
}

void test_corrupt_record_is_never_returned() {
    Device d(4);
    append_n(d.boot(), 10);
    d.flash.cells()[5 * 32 + 9] ^= 0x04;  // record 5
    FlashLog& log = d.boot();
    TEST_ASSERT_EQUAL_UINT32(1, log.stats().damaged);
    Payload p;
    TEST_ASSERT_FALSE(log.read(5, p.data()));
    const auto left = pending(log);
    TEST_ASSERT_EQUAL_UINT32(9, left.size());
    for (const uint32_t seq : left) TEST_ASSERT_NOT_EQUAL(5, seq);
    // Records after the damage stay reachable by number.
    TEST_ASSERT_TRUE(log.ack(9));
    TEST_ASSERT_EQUAL_UINT32(8, pending(log).size());
}

void test_partial_ack_means_not_delivered() {
    Device d(4);
    append_n(d.boot(), 1);
    d.flash.cells()[32 + 28] = 0x00;
    d.flash.cells()[32 + 29] = 0x1F;
    FlashLog& log = d.boot();
    TEST_ASSERT_EQUAL_UINT32(1, pending(log).size());
    TEST_ASSERT_TRUE(log.ack(1));
    TEST_ASSERT_EQUAL_UINT32(0, pending(d.boot()).size());
}

void test_any_garbage_mounts_and_works() {
    std::minstd_rand random(7);
    for (int round = 0; round < 200; ++round) {
        Device d(4);
        for (uint8_t& cell : d.flash.cells()) cell = static_cast<uint8_t>(random());
        FlashLog& log = d.boot();
        TEST_ASSERT_EQUAL_UINT32(1, log.next_seq());
        append_n(log, 5 * kSlots);
        TEST_ASSERT_EQUAL_UINT32(5 * kSlots + 1, d.boot().next_seq());
    }
}

void test_random_bit_rot_yields_no_wrong_record_and_no_number_twice() {
    std::minstd_rand random(11);
    for (int round = 0; round < 300; ++round) {
        Device d(4);
        append_n(d.boot(), 3 * kSlots + round);
        for (uint32_t seq = 1; seq < d.log->next_seq(); ++seq) d.log->ack(seq);
        const uint32_t next = d.log->next_seq();
        for (int flips = 0; flips < 40; ++flips) {
            d.flash.cells()[random() % d.flash.cells().size()] ^= static_cast<uint8_t>(1u << (random() % 8));
        }
        FlashLog& log = d.boot();
        TEST_ASSERT_GREATER_OR_EQUAL_UINT32(next, log.next_seq());
        pending(log);  // checks every payload
        const uint32_t seq = log.append(payload_for(log.next_seq()).data());
        TEST_ASSERT_NOT_EQUAL(0, seq);
        pending(log);
    }
}

void test_worn_cell_is_skipped() {
    Device d(4);
    d.flash.stuck_low_bytes = {3 * 32 + 6, 4096 + 2, 2 * 4096 + 10 * 32 + 30};
    append_n(d.boot(), 6 * kSlots);
    const auto left = pending(d.boot());
    for (size_t i = 1; i < left.size(); ++i) TEST_ASSERT_EQUAL_UINT32(left[i - 1] + 1, left[i]);
    TEST_ASSERT_EQUAL_UINT32(6 * kSlots, left.back());
    TEST_ASSERT_GREATER_THAN_UINT32(0, d.log->stats().damaged);
}

// Cells of the word that marks a record as delivered no longer erase. The record
// must not count as delivered, and must not come back after it was.
void test_worn_delivered_mark() {
    for (const uint32_t worn : {1, 4}) {
        Device d(4);
        for (uint32_t i = 0; i < worn; ++i) d.flash.stuck_low_bytes.push_back(5 * 32 + 28 + i);
        append_n(d.boot(), 10);
        TEST_ASSERT_EQUAL_UINT32(10, pending(d.boot()).size());
        for (uint32_t seq = 1; seq <= 10; ++seq) TEST_ASSERT_TRUE(d.log->ack(seq));
        TEST_ASSERT_EQUAL_UINT32(0, pending(d.boot()).size());
        TEST_ASSERT_EQUAL_UINT32(11, d.log->next_seq());
    }
}

void test_dead_flash_reports_failure_and_returns() {
    Device d(4);
    append_n(d.boot(), 10);
    d.flash.fail_writes = d.flash.fail_erases = true;
    TEST_ASSERT_EQUAL_UINT32(0, d.log->append(payload_for(11).data()));
    TEST_ASSERT_GREATER_THAN_UINT32(0, d.log->stats().io_failures);
    TEST_ASSERT_EQUAL_UINT32(10, pending(*d.log).size());
    d.flash.fail_writes = d.flash.fail_erases = false;
    TEST_ASSERT_EQUAL_UINT32(11, d.log->append(payload_for(11).data()));
}

void test_unusable_geometry_is_refused() {
    PowerSupply power;
    StdLock lock;
    std::array<FlashLog::Sector, 4> table;
    FlashLog log(lock, kPayload, table);
    SimFlash small(2, power);
    SimFlash large(5, power);
    TEST_ASSERT_FALSE(log.mount(small, 1));
    TEST_ASSERT_EQUAL_UINT32(0, log.append(payload_for(1).data()));
    TEST_ASSERT_FALSE(log.mount(large, 1));
    TEST_ASSERT_EQUAL_UINT32(0, log.append(payload_for(1).data()));
}

// The geometry of the shipped partition table, filled to the end.
void test_shipped_capacity() {
    Device d(256);
    append_n(d.boot(), 256 * kSlots + 1);
    const auto stats = d.log->stats();
    TEST_ASSERT_EQUAL_UINT32(255 * kSlots, stats.capacity);
    TEST_ASSERT_EQUAL_UINT32(255 * kSlots + 1, pending(*d.log).size());
    char line[96];
    std::snprintf(line, sizeof line, "readings kept: %u, at one per minute: %.1f h",
                  static_cast<unsigned>(stats.capacity), stats.capacity / 60.0);
    TEST_MESSAGE(line);
}

}  // namespace

void setUp() {}
void tearDown() {}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_records_and_acks_survive_restart);
    RUN_TEST(test_numbering_continues_when_everything_was_delivered_and_erased);
    RUN_TEST(test_numbering_survives_in_the_header_alone);
    RUN_TEST(test_sector_with_blank_header_is_erased_before_use);
    RUN_TEST(test_damaged_header_costs_no_record_and_no_number);
    RUN_TEST(test_damaged_headers_anywhere_in_a_full_ring);
    RUN_TEST(test_number_of_a_delivered_record_is_not_reused_after_damage);
    RUN_TEST(test_records_of_an_older_log_are_not_taken_over);
    RUN_TEST(test_full_log_drops_oldest_and_says_so);
    RUN_TEST(test_wear_is_even);
    RUN_TEST(test_corrupt_record_is_never_returned);
    RUN_TEST(test_partial_ack_means_not_delivered);
    RUN_TEST(test_any_garbage_mounts_and_works);
    RUN_TEST(test_random_bit_rot_yields_no_wrong_record_and_no_number_twice);
    RUN_TEST(test_worn_cell_is_skipped);
    RUN_TEST(test_worn_delivered_mark);
    RUN_TEST(test_dead_flash_reports_failure_and_returns);
    RUN_TEST(test_unusable_geometry_is_refused);
    RUN_TEST(test_shipped_capacity);
    return UNITY_END();
}
