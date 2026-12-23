#pragma once

#include <cstdint>
#include <span>

#include "coldcore/flash.hpp"

namespace csm {

// Append-only record log over a ring of NOR flash sectors.
//
// Sector: one header slot, then fixed-size record slots.
// Slot:   seq | payload | crc32(log id, seq, payload) | delivered
//
// `delivered` stays 0xFFFFFFFF until the record has been acknowledged and is
// then programmed to zero in place, so an acknowledgement costs no erase.
//
// Guarantees:
//  - append() returns a sequence number only after the record was read back
//    from flash and compared.
//  - Sequence numbers increase by one per record and survive restarts. A write
//    torn by a power cut leaves a dead slot, not a hole in the numbering. The
//    number of a record that was delivered is never used again, even if the
//    record or the header of its sector is damaged later.
//  - A record is returned only if its CRC matches.
//  - Each sector is erased once per trip round the ring.
//  - When the ring is full the oldest sector is erased, delivered or not. The
//    newest readings are worth more than the oldest, and oldest_seq() tells the
//    receiver which numbers can no longer arrive.
//  - mount() accepts any flash content. A damaged header is rebuilt from the
//    records behind it, which carry the log id in their CRC. If no header is
//    left at all, a new log with a new id begins.
class FlashLog {
public:
    // One entry per sector, provided by the caller so that nothing is allocated.
    struct Sector {
        uint32_t generation = 0;  // 0: not part of the log
        uint32_t first_seq = 0;
        uint32_t erase_count = 0;
        uint16_t used = 0;     // next free slot; slot 0 is the header
        uint16_t pending = 0;  // valid records not yet delivered
    };

    struct Stats {
        uint32_t log_id = 0;
        uint32_t oldest_seq = 0;
        uint32_t next_seq = 0;
        uint32_t pending = 0;
        uint32_t capacity = 0;      // records that are always retained
        uint32_t overwritten = 0;   // undelivered records erased since mount
        uint32_t damaged = 0;       // slots that failed their CRC at mount
        uint32_t io_failures = 0;   // erase, write or read-back failures
        uint32_t max_erase_count = 0;
    };

    static constexpr uint32_t kMaxPayload = 68;
    static constexpr uint32_t kSlotOverhead = 12;

    FlashLog(Lock& lock, uint32_t payload_size, std::span<Sector> table);

    // Scans `flash` and positions the log after the newest valid record.
    // `fresh_log_id` names the log if nothing valid is found. Sequence numbers
    // are unique only within one log id. Returns false if the region is too
    // small or larger than the sector table.
    bool mount(Flash& flash, uint32_t fresh_log_id);

    // Returns the new sequence number, or 0 if the flash refused the write.
    uint32_t append(const void* payload);

    bool read(uint32_t seq, void* payload);

    // Finds the first undelivered record with a number >= from. Returns 0 if
    // there is none.
    uint32_t next_pending(uint32_t from, void* payload);

    // Marks a record as delivered. Safe to repeat.
    bool ack(uint32_t seq);

    uint32_t log_id();
    uint32_t next_seq();
    uint32_t oldest_seq();
    Stats stats();

private:
    static constexpr uint32_t kMaxSlot = kMaxPayload + kSlotOverhead;

    enum class SlotState {
        kErased,
        kPending,
        kDelivered,
        kDamaged,        // torn write, or a record that no longer reads correctly
        kDeliveredLost,  // the same, but it had been delivered
    };
    struct Slot {
        SlotState state;
        uint32_t seq;
        uint8_t payload[kMaxPayload];
    };
    struct Contents {
        uint32_t first_seq = 0;  // first valid record; 0: none
        uint32_t next_seq = 0;
        uint32_t damaged = 0;
    };

    uint32_t slot_addr(uint32_t sector, uint32_t slot) const;
    Slot load(uint32_t sector, uint32_t slot);
    Slot parse(const uint8_t* raw) const;
    uint32_t record_crc(const uint8_t* record) const;
    Contents scan_sector(uint32_t index);
    void rebuild_headers();
    bool open_next_sector();
    bool find(uint32_t seq, uint32_t& sector, uint32_t& slot, Slot& out);
    uint32_t oldest_seq_locked() const;

    Lock& lock_;
    Flash* flash_ = nullptr;
    const uint32_t payload_size_;
    const uint32_t slot_size_;
    const uint32_t slots_per_sector_;  // including the header slot
    std::span<Sector> table_;
    uint32_t sectors_ = 0;
    uint32_t head_ = 0;
    bool has_head_ = false;
    uint32_t log_id_ = 0;
    uint32_t next_seq_ = 1;
    uint32_t overwritten_ = 0;
    uint32_t damaged_ = 0;
    uint32_t io_failures_ = 0;
};

}  // namespace csm
