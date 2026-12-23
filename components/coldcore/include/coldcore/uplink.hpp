#pragma once

#include <array>
#include <cstdint>
#include <string_view>

#include "coldcore/backoff.hpp"
#include "coldcore/flash_log.hpp"
#include "coldcore/json.hpp"

namespace csm {

enum class Stream : uint8_t { kEvent, kReading };

// Sequence numbers from first to last. Empty if first > last.
struct SeqRange {
    uint32_t first = 1;
    uint32_t last = 0;
};

// A receiver asks for records that the broker acknowledged and then lost.
struct ResendRequest {
    using Ranges = std::array<SeqRange, 8>;
    Stream stream = Stream::kReading;
    uint32_t log_id = 0;
    Ranges ranges{};
};

// Text form: "reading 098932b7 8-12 20-20", with the log id in hexadecimal and
// one to eight ranges. Returns false if `text` is anything else.
bool parse_resend(std::string_view text, ResendRequest& out);

// One broker session at a time. open() only starts the attempt; the owner
// reports the outcome through Uplink::on_connected or on_closed. After close()
// no acknowledgement of that session may be reported any more.
class Transport {
public:
    virtual ~Transport() = default;
    virtual bool open() = 0;
    virtual void close() = 0;
    // QoS 1. Returns a positive token that the acknowledgement will carry, or
    // -1 if the message was not accepted.
    virtual int publish(Stream stream, const char* payload, size_t len) = 0;
    // QoS 0. Answers a request for records that the log can no longer read. If
    // the answer is lost, the receiver asks again.
    virtual void publish_unreadable(const char* payload, size_t len) = 0;
};

// Delivers both logs at least once. A record is marked as delivered only after
// the broker acknowledged it; everything else is sent again in the next
// session. The receiver drops duplicates by (log id, sequence number).
//
// Order of service: events, then the newest reading, then the backlog from the
// oldest reading up, then records that a receiver asked for again. The last two
// may not use the last kReserved places in the window, so an event or a live
// reading never waits behind them.
class Uplink {
public:
    static constexpr size_t kWindow = 8;
    static constexpr size_t kReserved = 2;
    static constexpr uint32_t kAckTimeoutMs = 20000;
    static constexpr uint32_t kConnectTimeoutMs = 30000;
    static constexpr uint32_t kFirstRetryMs = 1000;
    static constexpr uint32_t kMaxRetryMs = 60000;

    struct Counters {
        uint32_t sessions = 0;
        uint32_t published = 0;
        uint32_t acknowledged = 0;
        uint32_t ack_timeouts = 0;
    };

    Uplink(Transport& transport, FlashLog& events, FlashLog& readings, Random& random)
        : transport_(transport), events_(events), readings_(readings), random_(random) {}

    void on_connected(uint64_t now_ms);
    void on_closed(uint64_t now_ms);
    void on_ack(int token);
    // Sends the requested records again and names those that cannot be read. A
    // new request for the same stream replaces the old one. A request ends with
    // the session; the receiver repeats it if something is still missing.
    void resend(const ResendRequest& request);

    // Opens a session when one is due, detects a stalled one and fills the
    // window. Call after every event and at least once a second.
    void tick(uint64_t now_ms, bool link_up);

    bool online() const { return state_ == State::kOnline; }
    size_t in_flight() const;
    const Counters& counters() const { return counters_; }

private:
    enum class State { kWaiting, kConnecting, kOnline };
    struct InFlight {
        int token = 0;  // 0: free
        Stream stream = Stream::kEvent;
        uint32_t seq = 0;
        uint64_t sent_ms = 0;
    };

    void drop_session(uint64_t now_ms);
    void fill_window(uint64_t now_ms);
    bool send_event(uint64_t now_ms);
    bool send_requested(uint64_t now_ms);
    bool send_requested(Stream stream, ResendRequest::Ranges& ranges, uint64_t now_ms);
    void report_unreadable(Stream stream, const SeqRange& range);
    bool send_event(uint32_t seq, const EventBytes& bytes, uint64_t now_ms);
    bool send_reading(uint32_t seq, const ReadingBytes& bytes, uint64_t now_ms);
    bool send(Stream stream, uint32_t seq, size_t len, uint64_t now_ms);
    bool is_in_flight(Stream stream, uint32_t seq) const;

    Transport& transport_;
    FlashLog& events_;
    FlashLog& readings_;
    Random& random_;
    Backoff backoff_{kFirstRetryMs, kMaxRetryMs};
    State state_ = State::kWaiting;
    uint64_t retry_at_ms_ = 0;
    uint64_t opened_at_ms_ = 0;
    std::array<InFlight, kWindow> window_{};
    // Next numbers to look at in this session.
    uint32_t event_cursor_ = 0;
    uint32_t backlog_cursor_ = 0;
    uint32_t live_cursor_ = 0;
    ResendRequest::Ranges requested_events_{};
    ResendRequest::Ranges requested_readings_{};
    Counters counters_;
    std::array<char, kMessageMax> message_{};
};

}  // namespace csm
