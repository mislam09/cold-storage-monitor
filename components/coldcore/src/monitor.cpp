#include "coldcore/monitor.hpp"

#include <algorithm>

namespace csm {
namespace {

// Time between two consecutive readings. Across a restart it is known only if
// both have wall-clock time. Otherwise the outage counts as zero, which can
// delay an alert but never invents an excursion.
uint32_t seconds_between(const Reading& earlier, const Reading& later) {
    if (earlier.at.boot == later.at.boot) {
        // Rounded: sampling jitter of a few ms must not lose a second each time.
        return static_cast<uint32_t>((later.at.up_ms - earlier.at.up_ms + 500) / 1000);
    }
    if (earlier.at.epoch_s == 0 || later.at.epoch_s <= earlier.at.epoch_s) return 0;
    return later.at.epoch_s - earlier.at.epoch_s;
}

}  // namespace

WallClock::Sync WallClock::set(uint64_t up_ms, int64_t epoch_ms, int32_t& step_s) {
    step_s = 0;
    if (epoch_ms < kMinEpochMs) return Sync::kRejected;
    const int64_t offset = epoch_ms - static_cast<int64_t>(up_ms);
    const int64_t change = offset - offset_ms_;
    const int64_t drift = static_cast<int64_t>(up_ms - set_at_ms_) * kDriftPpm / 1000000;
    const int64_t explained = std::max(kStepMs, drift);
    const bool first = !synced_;
    offset_ms_ = offset;
    set_at_ms_ = up_ms;
    synced_ = true;
    confirmed_ = !first && change > -explained && change < explained;
    if (first) return Sync::kFirst;
    if (confirmed_) return Sync::kDrift;
    step_s = static_cast<int32_t>(std::clamp<int64_t>(change / 1000, INT32_MIN, INT32_MAX));
    return Sync::kStep;
}

uint32_t WallClock::epoch_s(uint64_t up_ms) const {
    if (!synced_) return 0;
    return static_cast<uint32_t>((offset_ms_ + static_cast<int64_t>(up_ms)) / 1000);
}

uint32_t Monitor::newest_boot(FlashLog& readings, FlashLog& events) {
    uint32_t boot = 0;
    ReadingBytes r;
    if (readings.read(readings.next_seq() - 1, r.data())) boot = unpack(r).at.boot;
    EventBytes e;
    if (events.read(events.next_seq() - 1, e.data())) boot = std::max(boot, unpack(e).at.boot);
    return boot;
}

uint32_t Monitor::start(const Options& options, const Config& config) {
    options_ = options;
    config_ = config;
    bool has_event = false;

    uint32_t from = readings_.oldest_seq();
    const uint32_t end = readings_.next_seq();
    EventBytes bytes;
    // Skip back over an event that no longer reads correctly.
    for (uint32_t seq = events_.next_seq() - 1; seq >= events_.oldest_seq() && seq > 0; --seq) {
        if (!events_.read(seq, bytes.data())) continue;
        const Event newest = unpack(bytes);
        has_event = true;
        state_ = newest.state;
        static_cast<AlertRules&>(config_) = newest.rules;
        config_.interval_s = newest.interval_s;
        // Otherwise the readings partition was lost, and everything in the
        // present log is newer than the event.
        log_named_ = newest.readings_log == readings_.log_id();
        if (log_named_) {
            from = std::max(from, newest.reading_seq);
            last_seq_ = newest.reading_seq;
        }
        break;
    }
    if (end - from > kMaxReplay) from = end - kMaxReplay;

    // Readings stored after the newest event have not been applied to the state
    // it carries. This also covers a power cut between a reading and the event
    // it should have caused.
    uint32_t replayed = 0;
    for (uint32_t seq = from; seq < end; ++seq) {
        ReadingBytes raw;
        if (!readings_.read(seq, raw.data())) continue;
        const Reading reading = unpack(raw);
        if (seq > last_seq_) {
            evaluate(reading, seq);
            ++replayed;
        }
        last_ = reading;
        has_last_ = true;
    }
    if (has_event) {
        set_config(config, 0);
    } else {
        append_config_event(0);
    }
    return replayed;
}

void Monitor::set_config(const Config& config, uint64_t up_ms) {
    const bool changed = static_cast<const AlertRules&>(config) != config_ ||
                         config.interval_s != config_.interval_s;
    config_ = config;
    if (changed) append_config_event(up_ms);
}

void Monitor::append_config_event(uint64_t up_ms) {
    Event event;
    event.at = {options_.boot, up_ms, clock_.epoch_s(up_ms)};
    event.kind = EventKind::kConfig;
    append_event(event);
}

bool Monitor::on_sample(const SensorResult& raw, uint64_t up_ms) {
    const SensorResult checked = validator_.check(raw, up_ms, config_);
    const Reading reading{{options_.boot, up_ms, clock_.epoch_s(up_ms)},
                          checked.status, checked.temp, options_.simulated};
    const ReadingBytes bytes = pack(reading);
    const uint32_t seq = readings_.append(bytes.data());
    if (seq == 0) ++unsaved_;
    // The first reading of a new log. Not done at start-up, because an empty log
    // has another id after every restart.
    if (seq != 0 && !log_named_) append_config_event(up_ms);
    evaluate(reading, seq == 0 ? last_seq_ : seq);
    last_ = reading;
    has_last_ = true;
    return seq != 0;
}

void Monitor::evaluate(const Reading& reading, uint32_t seq) {
    const uint32_t elapsed_s = has_last_ ? seconds_between(last_, reading) : 0;
    const Transitions change = evaluate_alerts(reading, elapsed_s, config_, state_);
    last_seq_ = seq;
    if (!change.any()) return;

    Event event;
    event.at = reading.at;
    event.kind = EventKind::kAlert;
    event.raised = change.raised;
    event.cleared = change.cleared;
    event.status = reading.status;
    event.temp = reading.temp;
    append_event(event);
}

void Monitor::on_time_sync(uint64_t up_ms, int64_t epoch_ms) {
    int32_t step_s;
    const bool was_confirmed = clock_.confirmed();
    const WallClock::Sync result = clock_.set(up_ms, epoch_ms, step_s);
    if (result != WallClock::Sync::kFirst && result != WallClock::Sync::kStep) return;
    Event event;
    event.at = {options_.boot, up_ms, clock_.epoch_s(up_ms)};
    event.kind = EventKind::kTimeSync;
    event.clock_step_s = step_s;
    event.clock_was_confirmed = was_confirmed;
    append_event(event);
}

void Monitor::append_event(Event& event) {
    // This task is the only writer, so the number of the next event is known
    // before it is written and can serve as the id of the alerts it raises.
    const uint32_t id = events_.next_seq();
    for (size_t i = 0; i < kConditions; ++i) {
        if (event.raised & (1u << i)) state_.raise_id[i] = id;
    }
    event.rules = config_;
    event.interval_s = config_.interval_s;
    event.readings_log = readings_.log_id();
    event.reading_seq = last_seq_;
    event.state = state_;
    event.simulated = options_.simulated;
    if (events_.append(pack(event).data()) == 0) ++unsaved_;
    log_named_ = true;
}

}  // namespace csm
