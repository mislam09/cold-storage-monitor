#include "coldcore/uplink.hpp"

#include <algorithm>

namespace csm {

size_t Uplink::in_flight() const {
    return static_cast<size_t>(
        std::count_if(window_.begin(), window_.end(), [](const InFlight& f) { return f.token != 0; }));
}

bool Uplink::is_in_flight(Stream stream, uint32_t seq) const {
    return std::any_of(window_.begin(), window_.end(), [&](const InFlight& f) {
        return f.token != 0 && f.stream == stream && f.seq == seq;
    });
}

void Uplink::on_connected(uint64_t now_ms) {
    if (state_ != State::kConnecting) return;
    state_ = State::kOnline;
    opened_at_ms_ = now_ms;
    ++counters_.sessions;
    window_.fill({});
    event_cursor_ = backlog_cursor_ = live_cursor_ = 0;
}

void Uplink::on_closed(uint64_t now_ms) {
    if (state_ != State::kWaiting) drop_session(now_ms);
}

void Uplink::drop_session(uint64_t now_ms) {
    transport_.close();
    window_.fill({});
    state_ = State::kWaiting;
    retry_at_ms_ = now_ms + backoff_.next_delay_ms(random_);
}

void Uplink::on_ack(int token) {
    if (token <= 0) return;
    for (InFlight& f : window_) {
        if (f.token != token) continue;
        (f.stream == Stream::kEvent ? events_ : readings_).ack(f.seq);
        ++counters_.acknowledged;
        f = {};
        // Only an acknowledgement proves that the broker works. A broker that
        // accepts connections and then drops them must not reset the delay.
        backoff_.reset();
        return;
    }
}

void Uplink::tick(uint64_t now_ms, bool link_up) {
    switch (state_) {
        case State::kWaiting:
            if (!link_up || now_ms < retry_at_ms_) return;
            opened_at_ms_ = now_ms;
            state_ = State::kConnecting;
            if (!transport_.open()) drop_session(now_ms);
            return;
        case State::kConnecting:
            if (now_ms - opened_at_ms_ > kConnectTimeoutMs) drop_session(now_ms);
            return;
        case State::kOnline:
            for (const InFlight& f : window_) {
                if (f.token != 0 && now_ms - f.sent_ms > kAckTimeoutMs) {
                    ++counters_.ack_timeouts;
                    drop_session(now_ms);
                    return;
                }
            }
            fill_window(now_ms);
            return;
    }
}

void Uplink::fill_window(uint64_t now_ms) {
    while (state_ == State::kOnline && in_flight() < kWindow) {
        if (send_event(now_ms)) continue;
        if (state_ != State::kOnline) return;

        ReadingBytes bytes;
        const uint32_t newest = readings_.next_seq() - 1;
        if (newest > live_cursor_) {
            const uint32_t seq = readings_.next_pending(newest, bytes.data());
            live_cursor_ = newest;
            if (seq != 0 && !is_in_flight(Stream::kReading, seq)) {
                live_cursor_ = seq;
                if (send_reading(seq, bytes, now_ms)) continue;
                return;
            }
        }

        if (in_flight() >= kWindow - kReserved) return;
        uint32_t seq;
        while ((seq = readings_.next_pending(backlog_cursor_, bytes.data())) != 0 &&
               is_in_flight(Stream::kReading, seq)) {
            backlog_cursor_ = seq + 1;
        }
        if (seq == 0) return;
        if (!send_reading(seq, bytes, now_ms)) return;
        backlog_cursor_ = seq + 1;
    }
}

bool Uplink::send_event(uint64_t now_ms) {
    EventBytes bytes;
    const uint32_t seq = events_.next_pending(event_cursor_, bytes.data());
    if (seq == 0) return false;
    const size_t len =
        encode_event(events_.log_id(), seq, unpack(bytes), message_.data(), message_.size());
    if (!send(Stream::kEvent, seq, len, now_ms)) return false;
    event_cursor_ = seq + 1;
    return true;
}

bool Uplink::send_reading(uint32_t seq, const ReadingBytes& bytes, uint64_t now_ms) {
    const size_t len =
        encode_reading(readings_.log_id(), seq, unpack(bytes), message_.data(), message_.size());
    return send(Stream::kReading, seq, len, now_ms);
}

bool Uplink::send(Stream stream, uint32_t seq, size_t len, uint64_t now_ms) {
    const int token = len > 0 ? transport_.publish(stream, message_.data(), len) : -1;
    if (token <= 0) {
        // The session is gone or its buffer is full. Either way it has to be
        // rebuilt; the record is still in the log.
        drop_session(now_ms);
        return false;
    }
    ++counters_.published;
    const auto free = std::find_if(window_.begin(), window_.end(),
                                   [](const InFlight& f) { return f.token == 0; });
    *free = {token, stream, seq, now_ms};
    return true;
}

}  // namespace csm
