#pragma once

#include <cstdint>

#include "coldcore/alert_engine.hpp"
#include "coldcore/config.hpp"
#include "coldcore/flash_log.hpp"
#include "coldcore/record.hpp"
#include "coldcore/sample_validator.hpp"

namespace csm {

// Maps time since boot to wall-clock time.
class WallClock {
public:
    enum class Sync { kRejected, kFirst, kDrift, kStep };

    // A difference is drift, and corrected without an event, if it is below
    // kStepMs or if a crystal that is off by kDriftPpm explains it. Readings taken
    // before a step are dated anew by the receiver, unless their clock was
    // confirmed. Those before drift are not.
    static constexpr int64_t kStepMs = 2000;
    static constexpr int64_t kDriftPpm = 100;
    // 2026-01-01. A server that reports less has no valid time either.
    static constexpr int64_t kMinEpochMs = 1767225600000;

    Sync set(uint64_t up_ms, int64_t epoch_ms, int32_t& step_s);
    uint32_t epoch_s(uint64_t up_ms) const;
    // The time server was asked again since the clock was set, and agreed.
    bool confirmed() const { return confirmed_; }

private:
    int64_t offset_ms_ = 0;
    uint64_t set_at_ms_ = 0;
    bool synced_ = false;
    bool confirmed_ = false;
};

// The sampling side: validates a sample, stores it, applies the alert rules and
// stores an event if something changed. Owned by one task; the logs are shared
// with the uplink.
//
// The logs are the only persistent state. A restart continues from the newest
// event and the readings after it. Those are judged by the rules that the event
// carries, because they were taken under them.
class Monitor {
public:
    struct Options {
        uint32_t boot = 0;
        bool simulated = false;
    };

    Monitor(FlashLog& readings, FlashLog& events) : readings_(readings), events_(events) {}

    // Call once, after both logs are mounted. Returns the number of stored
    // readings that were evaluated again.
    uint32_t start(const Options& options, const Config& config);

    // Returns false if the reading could not be stored. Alerts are evaluated
    // either way.
    bool on_sample(const SensorResult& raw, uint64_t up_ms);
    void on_time_sync(uint64_t up_ms, int64_t epoch_ms);
    // Applies from the next sample on. Stores an event if alerts or the interval
    // are affected.
    void set_config(const Config& config, uint64_t up_ms);

    const Config& config() const { return config_; }
    const AlertState& alerts() const { return state_; }
    const Reading& last_reading() const { return last_; }
    uint32_t unsaved_records() const { return unsaved_; }
    bool has_reading() const { return has_last_; }
    uint32_t epoch_s(uint64_t up_ms) const { return clock_.epoch_s(up_ms); }

    // Highest boot number found in either log. Keeps boot numbers unique if the
    // counter in NVS is lost.
    static uint32_t newest_boot(FlashLog& readings, FlashLog& events);

private:
    void evaluate(const Reading& reading, uint32_t seq);
    void append_config_event(uint64_t up_ms);
    void append_event(Event& event);

    FlashLog& readings_;
    FlashLog& events_;
    Options options_;
    Config config_;
    SampleValidator validator_;
    WallClock clock_;
    AlertState state_;
    Reading last_;
    bool has_last_ = false;
    uint32_t last_seq_ = 0;
    // An event says which interval holds in the present readings log.
    bool log_named_ = false;
    uint32_t unsaved_ = 0;
};

}  // namespace csm
