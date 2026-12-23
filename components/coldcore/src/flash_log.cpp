#include "coldcore/flash_log.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>

#include "coldcore/crc.hpp"

namespace csm {
namespace {

constexpr uint32_t kMagic = 0x474C5343;  // "CSLG"
constexpr uint32_t kErasedWord = 0xFFFFFFFF;
constexpr uint32_t kDeliveredWord = 0;
constexpr uint32_t kMinSectors = 3;
constexpr uint32_t kMaxOpenAttempts = 4;

struct Header {
    uint32_t magic;
    uint16_t version;
    uint16_t slot_size;
    uint32_t log_id;
    uint32_t generation;
    uint32_t first_seq;
    uint32_t erase_count;
    uint32_t crc;
};
static_assert(sizeof(Header) == 28);

constexpr uint16_t kVersion = 2;

uint32_t header_crc(const Header& h) { return crc32(&h, offsetof(Header, crc)); }

uint32_t get_u32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

void put_u32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, sizeof v); }

bool is_erased(const uint8_t* p, uint32_t len) {
    return std::all_of(p, p + len, [](uint8_t b) { return b == 0xFF; });
}

}  // namespace

FlashLog::FlashLog(Lock& lock, uint32_t payload_size, std::span<Sector> table)
    : lock_(lock),
      payload_size_(std::min(payload_size, kMaxPayload)),
      slot_size_(payload_size_ + kSlotOverhead),
      slots_per_sector_(Flash::kSectorSize / slot_size_),
      table_(table) {}

uint32_t FlashLog::slot_addr(uint32_t sector, uint32_t slot) const {
    return sector * Flash::kSectorSize + slot * slot_size_;
}

FlashLog::Slot FlashLog::load(uint32_t sector, uint32_t slot) {
    uint8_t raw[kMaxSlot];
    if (!flash_->read(slot_addr(sector, slot), raw, slot_size_)) {
        ++io_failures_;
        return {SlotState::kDamaged, 0, {}};
    }
    return parse(raw);
}

uint32_t FlashLog::record_crc(const uint8_t* record) const {
    return crc32(record, 4 + payload_size_, crc32(&log_id_, sizeof log_id_));
}

FlashLog::Slot FlashLog::parse(const uint8_t* raw) const {
    Slot out{SlotState::kDamaged, 0, {}};
    if (is_erased(raw, slot_size_)) {
        out.state = SlotState::kErased;
        return out;
    }
    const uint32_t covered = 4 + payload_size_;
    if (get_u32(raw + covered) != record_crc(raw)) {
        // append() never touches this word, so it was not a torn write.
        if (get_u32(raw + covered + 4) != kErasedWord) out.state = SlotState::kDeliveredLost;
        return out;
    }
    out.seq = get_u32(raw);
    std::memcpy(out.payload, raw + 4, payload_size_);
    // A torn acknowledgement leaves some bits set. Reading it as "not
    // delivered" costs a duplicate; the other way round could lose a record.
    out.state = get_u32(raw + covered + 4) == kDeliveredWord ? SlotState::kDelivered
                                                             : SlotState::kPending;
    return out;
}

bool FlashLog::mount(Flash& flash, uint32_t fresh_log_id) {
    std::lock_guard guard(lock_);
    flash_ = &flash;
    sectors_ = flash.sector_count();
    has_head_ = false;
    head_ = 0;
    log_id_ = fresh_log_id;
    next_seq_ = 1;
    overwritten_ = damaged_ = io_failures_ = 0;
    if (sectors_ < kMinSectors || sectors_ > table_.size()) {
        sectors_ = 0;
        return false;
    }

    uint32_t newest_generation = 0;
    for (uint32_t i = 0; i < sectors_; ++i) {
        table_[i] = Sector{};
        uint8_t start[2 * kMaxSlot];
        if (!flash.read(slot_addr(i, 0), start, 2 * slot_size_)) {
            ++io_failures_;
            continue;
        }
        // A sector without header and first record stays at `used` = 0. In a new
        // log that is most of them, and reading them all would take time.
        if (is_erased(start, 2 * slot_size_)) continue;
        table_[i].used = 1;
        Header h;
        std::memcpy(&h, start, sizeof h);
        if (h.magic != kMagic || h.version != kVersion || h.slot_size != slot_size_ ||
            h.generation == 0 || h.crc != header_crc(h)) {
            continue;
        }
        table_[i].generation = h.generation;
        table_[i].first_seq = h.first_seq;
        table_[i].erase_count = h.erase_count;
        if (h.generation > newest_generation) {
            newest_generation = h.generation;
            head_ = i;
            has_head_ = true;
            log_id_ = h.log_id;
            next_seq_ = h.first_seq;
        }
    }
    if (!has_head_) return true;
    for (uint32_t i = 0; i < sectors_; ++i) {
        if (table_[i].generation == 0) continue;
        const Contents c = scan_sector(i);
        next_seq_ = std::max(next_seq_, c.next_seq);
        damaged_ += c.damaged;
    }
    rebuild_headers();
    return true;
}

// Finds the place of sectors whose header is damaged. The numbers in their
// records and the generation of a neighbour are enough. Without this, damage to
// the newest header would hand out its numbers a second time.
void FlashLog::rebuild_headers() {
    const uint32_t newest = head_;
    for (uint32_t k = 1; k < sectors_; ++k) {
        const uint32_t i = (newest + k) % sectors_;
        Sector& sector = table_[i];
        if (sector.generation != 0) continue;
        const Contents c = sector.used == 0 ? Contents{} : scan_sector(i);
        const Sector& before = table_[(i + sectors_ - 1) % sectors_];
        const Sector& after = table_[(i + 1) % sectors_];
        uint32_t generation = 0;
        if (c.first_seq != 0) {
            if (before.generation != 0 && before.first_seq < c.first_seq) {
                generation = before.generation + 1;
            } else if (c.first_seq < after.first_seq &&
                       (before.generation == 0 || before.generation > after.generation)) {
                generation = after.generation - 1;
            }
        }
        // The count went with the header. The ring erases evenly, so the newest
        // sector is a fair estimate.
        const uint32_t erase_count = table_[newest].erase_count;
        // An interrupted erase leaves records whose place is taken already.
        if (generation == 0 || generation == after.generation) {
            sector = Sector{};
            sector.erase_count = erase_count;
            continue;
        }
        sector.generation = generation;
        sector.first_seq = c.first_seq;
        sector.erase_count = erase_count;
        next_seq_ = std::max(next_seq_, c.next_seq);
        damaged_ += c.damaged;
        if (generation > table_[head_].generation) head_ = i;
    }
}

FlashLog::Contents FlashLog::scan_sector(uint32_t index) {
    Sector& sector = table_[index];
    Contents out;
    out.next_seq = sector.first_seq;
    sector.used = 1;
    sector.pending = 0;
    // A flash read stops the cache on both cores for a moment. Reading slot by
    // slot would do that 32,000 times in a full partition.
    uint8_t chunk[1024];
    const uint32_t slots_per_chunk = sizeof chunk / slot_size_;
    for (uint32_t first = 1; first < slots_per_sector_; first += slots_per_chunk) {
        const uint32_t count = std::min(slots_per_chunk, slots_per_sector_ - first);
        const bool readable = flash_->read(slot_addr(index, first), chunk, count * slot_size_);
        if (!readable) ++io_failures_;
        for (uint32_t i = 0; i < count; ++i) {
            const Slot s = readable ? parse(chunk + i * slot_size_) : Slot{SlotState::kDamaged, 0, {}};
            if (s.state == SlotState::kErased) continue;
            // Everything up to the last touched slot counts as used, so a slot
            // that was hit by a torn write is never programmed a second time.
            sector.used = static_cast<uint16_t>(first + i + 1);
            if (s.state == SlotState::kDamaged || s.state == SlotState::kDeliveredLost) {
                ++out.damaged;
                if (s.state == SlotState::kDeliveredLost) ++out.next_seq;
                continue;
            }
            if (s.state == SlotState::kPending) ++sector.pending;
            if (out.first_seq == 0) out.first_seq = s.seq;
            out.next_seq = s.seq + 1;
        }
    }
    return out;
}

bool FlashLog::open_next_sector() {
    const uint32_t generation = has_head_ ? table_[head_].generation + 1 : 1;
    const uint32_t attempts = std::min(kMaxOpenAttempts, sectors_ - 1);
    const uint32_t start = has_head_ ? head_ + 1 : 0;
    for (uint32_t i = 0; i < attempts; ++i) {
        const uint32_t index = (start + i) % sectors_;
        Sector& sector = table_[index];
        overwritten_ += sector.pending;
        const uint32_t erase_count = sector.erase_count + 1;
        sector = Sector{};
        sector.erase_count = erase_count;

        // Always erase, even if the sector reads as blank: an interrupted erase
        // can leave cells that read 0xFF now and flip later.
        if (!flash_->erase_sector(index)) {
            ++io_failures_;
            continue;
        }
        Header h{kMagic, kVersion, static_cast<uint16_t>(slot_size_), log_id_, generation,
                 next_seq_, erase_count, 0};
        h.crc = header_crc(h);
        Header check{};
        if (!flash_->write(slot_addr(index, 0), &h, sizeof h) ||
            !flash_->read(slot_addr(index, 0), &check, sizeof check) ||
            std::memcmp(&h, &check, sizeof h) != 0) {
            ++io_failures_;
            continue;
        }
        sector.generation = generation;
        sector.first_seq = next_seq_;
        sector.used = 1;
        head_ = index;
        has_head_ = true;
        return true;
    }
    return false;
}

uint32_t FlashLog::append(const void* payload) {
    std::lock_guard guard(lock_);
    if (sectors_ == 0) return 0;

    uint8_t record[kMaxSlot];
    const uint32_t covered = 4 + payload_size_;
    put_u32(record, next_seq_);
    std::memcpy(record + 4, payload, payload_size_);
    put_u32(record + covered, record_crc(record));

    for (uint32_t attempt = 0; attempt < kMaxOpenAttempts; ++attempt) {
        if (!has_head_ || table_[head_].used >= slots_per_sector_) {
            if (!open_next_sector()) return 0;
        }
        Sector& sector = table_[head_];
        const uint32_t addr = slot_addr(head_, sector.used++);
        uint8_t check[kMaxSlot];
        if (flash_->write(addr, record, covered + 4) && flash_->read(addr, check, slot_size_) &&
            std::memcmp(record, check, covered + 4) == 0 &&
            get_u32(check + covered + 4) == kErasedWord) {
            ++sector.pending;
            return next_seq_++;
        }
        ++io_failures_;
        // The record may be readable next to a worn cell. Void it, or its number
        // would exist twice and only one of the two could be acknowledged.
        std::memset(check, 0, sizeof check);
        flash_->write(addr, check, covered + 4);
    }
    return 0;
}

bool FlashLog::find(uint32_t seq, uint32_t& sector, uint32_t& slot, Slot& out) {
    if (seq == 0 || seq >= next_seq_) return false;
    uint32_t best = sectors_;
    for (uint32_t i = 0; i < sectors_; ++i) {
        const Sector& s = table_[i];
        if (s.generation == 0 || s.first_seq > seq) continue;
        if (best == sectors_ || s.generation > table_[best].generation) best = i;
    }
    if (best == sectors_) return false;
    // Dead slots only push records towards the end of the sector, so the record
    // can never sit before its nominal position.
    for (uint32_t i = 1 + seq - table_[best].first_seq; i < table_[best].used; ++i) {
        const Slot s = load(best, i);
        if (s.state != SlotState::kPending && s.state != SlotState::kDelivered) continue;
        if (s.seq > seq) return false;
        if (s.seq == seq) {
            sector = best;
            slot = i;
            out = s;
            return true;
        }
    }
    return false;
}

bool FlashLog::read(uint32_t seq, void* payload) {
    std::lock_guard guard(lock_);
    uint32_t sector, slot;
    Slot s;
    if (!find(seq, sector, slot, s)) return false;
    std::memcpy(payload, s.payload, payload_size_);
    return true;
}

uint32_t FlashLog::next_pending(uint32_t from, void* payload) {
    std::lock_guard guard(lock_);
    uint32_t floor_generation = 0;
    for (;;) {
        // The oldest sector that has undelivered records and has not been
        // looked at yet. Fully delivered sectors cost no flash reads.
        uint32_t index = sectors_;
        for (uint32_t i = 0; i < sectors_; ++i) {
            const Sector& s = table_[i];
            if (s.generation <= floor_generation || s.pending == 0) continue;
            if (index == sectors_ || s.generation < table_[index].generation) index = i;
        }
        if (index == sectors_) return 0;
        const Sector& sector = table_[index];
        floor_generation = sector.generation;

        const uint32_t start = from > sector.first_seq ? 1 + from - sector.first_seq : 1;
        for (uint32_t i = start; i < sector.used; ++i) {
            const Slot s = load(index, i);
            if (s.state != SlotState::kPending || s.seq < from) continue;
            std::memcpy(payload, s.payload, payload_size_);
            return s.seq;
        }
    }
}

bool FlashLog::ack(uint32_t seq) {
    std::lock_guard guard(lock_);
    uint32_t sector, slot;
    Slot s;
    if (!find(seq, sector, slot, s)) return false;
    if (s.state == SlotState::kDelivered) return true;
    const uint32_t word = kDeliveredWord;
    if (!flash_->write(slot_addr(sector, slot) + slot_size_ - 4, &word, sizeof word)) {
        ++io_failures_;
        return false;
    }
    if (table_[sector].pending > 0) --table_[sector].pending;
    return true;
}

uint32_t FlashLog::log_id() {
    std::lock_guard guard(lock_);
    return log_id_;
}

uint32_t FlashLog::next_seq() {
    std::lock_guard guard(lock_);
    return next_seq_;
}

uint32_t FlashLog::oldest_seq() {
    std::lock_guard guard(lock_);
    return oldest_seq_locked();
}

uint32_t FlashLog::oldest_seq_locked() const {
    uint32_t oldest = next_seq_;
    for (uint32_t i = 0; i < sectors_; ++i) {
        if (table_[i].generation != 0) oldest = std::min(oldest, table_[i].first_seq);
    }
    return oldest;
}

FlashLog::Stats FlashLog::stats() {
    std::lock_guard guard(lock_);
    Stats out;
    out.log_id = log_id_;
    out.oldest_seq = oldest_seq_locked();
    out.next_seq = next_seq_;
    // Opening a sector erases it first, so one sector never counts.
    out.capacity = sectors_ > 0 ? (sectors_ - 1) * (slots_per_sector_ - 1) : 0;
    out.overwritten = overwritten_;
    out.damaged = damaged_;
    out.io_failures = io_failures_;
    for (uint32_t i = 0; i < sectors_; ++i) {
        out.pending += table_[i].pending;
        out.max_erase_count = std::max(out.max_erase_count, table_[i].erase_count);
    }
    return out;
}

}  // namespace csm
