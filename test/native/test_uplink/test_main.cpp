#include <unity.h>

#include <memory>

#include "coldcore/monitor.hpp"
#include "coldcore/uplink.hpp"
#include "world.hpp"

using namespace csm;
using namespace csm::test;

namespace {

struct Rig {
    World world;
    Config config;
    std::unique_ptr<Device> d;
    uint64_t now_ms = 1000;

    Rig() {
        config.delay_s = 0;
        config.stuck_after_s = 0;
        config.max_rate_per_min = 600000;
        d = std::make_unique<Device>(world, config);
        // Every new device begins with an event that holds its configuration.
        d->events.ack(1);
    }

    void sample(MilliC temp = 4000) {
        now_ms += 1000;
        TEST_ASSERT_TRUE(d->monitor.on_sample({SensorStatus::kOk, temp}, now_ms));
    }
    void connect() {
        d->uplink.tick(now_ms, true);
        d->uplink.on_connected(now_ms);
        TEST_ASSERT_TRUE(d->uplink.online());
    }
    void tick(uint32_t advance_ms = 0) {
        now_ms += advance_ms;
        d->uplink.tick(now_ms, true);
    }
    void ack_one() {
        const int token = d->transport.acks.front();
        d->transport.acks.pop_front();
        d->uplink.on_ack(token);
    }
    uint32_t seq_of(size_t i) const {
        unsigned seq = 0;
        std::sscanf(d->transport.sent.at(i).second.c_str(), "{\"log\":\"%*8x\",\"seq\":%u", &seq);
        return seq;
    }
};

void test_window_is_bounded_and_refilled_by_acks() {
    Rig r;
    for (int i = 0; i < 50; ++i) r.sample();
    r.connect();
    r.tick();
    r.tick();
    // One live reading and as much backlog as may be used without the reserve.
    TEST_ASSERT_EQUAL(Uplink::kWindow - Uplink::kReserved, r.d->uplink.in_flight());
    TEST_ASSERT_EQUAL_UINT32(50, r.seq_of(0));
    for (uint32_t i = 1; i < 6; ++i) TEST_ASSERT_EQUAL_UINT32(i, r.seq_of(i));
    r.ack_one();
    r.tick();
    TEST_ASSERT_EQUAL_UINT32(6, r.seq_of(6));
    TEST_ASSERT_EQUAL(7, r.d->transport.sent.size());
}

void test_event_and_live_reading_pass_a_full_backlog() {
    Rig r;
    for (int i = 0; i < 100; ++i) r.sample();
    r.connect();
    r.tick();
    const size_t before = r.d->transport.sent.size();
    r.sample(9000);  // raises an alert; no acknowledgement has arrived yet
    r.tick();
    TEST_ASSERT_EQUAL(before + 2, r.d->transport.sent.size());
    TEST_ASSERT_TRUE(r.d->transport.sent[before].first == Stream::kEvent);
    TEST_ASSERT_EQUAL_UINT32(101, r.seq_of(before + 1));
}

void test_nothing_is_released_without_ack() {
    Rig r;
    for (int i = 0; i < 5; ++i) r.sample();
    r.connect();
    r.tick();
    TEST_ASSERT_EQUAL(5, r.d->transport.sent.size());
    r.ack_one();
    r.d->uplink.on_closed(r.now_ms);  // four acknowledgements are lost
    TEST_ASSERT_EQUAL_UINT32(4, r.d->readings.stats().pending);

    r.tick(2000);
    r.d->uplink.on_connected(r.now_ms);
    r.d->pump(r.now_ms);
    TEST_ASSERT_EQUAL_UINT32(0, r.d->readings.stats().pending);
    TEST_ASSERT_EQUAL_UINT32(5, r.world.broker.readings.size());
    TEST_ASSERT_EQUAL_UINT32(4, r.world.broker.duplicates);
    TEST_ASSERT_EQUAL_UINT32(0, r.world.broker.conflicts);
}

void test_late_ack_of_an_old_session_is_ignored() {
    Rig r;
    r.sample();
    r.connect();
    r.tick();
    const int old_token = r.d->transport.acks.front();
    r.d->uplink.on_closed(r.now_ms);
    r.d->uplink.on_ack(old_token);
    TEST_ASSERT_EQUAL_UINT32(1, r.d->readings.stats().pending);
}

void test_missing_ack_ends_the_session() {
    Rig r;
    r.sample();
    r.connect();
    r.tick();
    r.tick(Uplink::kAckTimeoutMs);
    TEST_ASSERT_TRUE(r.d->uplink.online());
    r.tick(1);
    TEST_ASSERT_FALSE(r.d->uplink.online());
    TEST_ASSERT_EQUAL(1, r.d->transport.closes);
    TEST_ASSERT_EQUAL_UINT32(1, r.d->uplink.counters().ack_timeouts);
}

void test_connect_that_never_answers_is_abandoned() {
    Rig r;
    r.tick();
    TEST_ASSERT_EQUAL(1, r.d->transport.opens);
    r.tick(Uplink::kConnectTimeoutMs + 1);
    TEST_ASSERT_EQUAL(1, r.d->transport.closes);
    r.d->uplink.on_connected(r.now_ms);  // too late
    TEST_ASSERT_FALSE(r.d->uplink.online());
}

void test_refused_publish_rebuilds_the_session() {
    Rig r;
    r.sample();
    r.connect();
    r.d->transport.refuse_publish = true;
    r.tick();
    TEST_ASSERT_FALSE(r.d->uplink.online());
    r.d->transport.refuse_publish = false;
    r.tick(5000);
    r.d->uplink.on_connected(r.now_ms);
    r.d->pump(r.now_ms);
    TEST_ASSERT_EQUAL_UINT32(1, r.world.broker.readings.size());
}

void test_no_attempt_while_the_link_is_down() {
    Rig r;
    for (int i = 0; i < 100; ++i) r.d->uplink.tick(r.now_ms += 1000, false);
    TEST_ASSERT_EQUAL(0, r.d->transport.opens);
}

void test_backoff_grows_is_capped_and_resets_only_on_an_ack() {
    Rig r;
    r.sample();
    const auto retry_delay = [&r] {
        r.d->uplink.on_closed(r.now_ms);
        const int opens = r.d->transport.opens;
        const uint64_t from = r.now_ms;
        while (r.d->transport.opens == opens) r.tick(10);
        return static_cast<uint32_t>(r.now_ms - from);
    };
    r.tick();
    uint32_t ceiling = Uplink::kFirstRetryMs;
    for (int i = 0; i < 12; ++i) {
        // Accepting the connection and closing it again must not reset the delay.
        r.d->uplink.on_connected(r.now_ms);
        const uint32_t delay = retry_delay();
        TEST_ASSERT_GREATER_OR_EQUAL_UINT32(ceiling / 2, delay);
        TEST_ASSERT_LESS_OR_EQUAL_UINT32(ceiling + 10, delay);
        ceiling = ceiling * 2 > Uplink::kMaxRetryMs ? Uplink::kMaxRetryMs : ceiling * 2;
    }
    TEST_ASSERT_EQUAL_UINT32(Uplink::kMaxRetryMs, ceiling);
    r.d->uplink.on_connected(r.now_ms);
    r.tick();
    r.ack_one();
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(Uplink::kFirstRetryMs + 10, retry_delay());
}

void test_overwritten_while_in_flight() {
    Rig r;
    r.sample();
    r.connect();
    r.tick();
    for (int i = 0; i < 127 * 7; ++i) r.sample();
    r.ack_one();  // the record is gone; the acknowledgement must hit nothing else
    const auto stats = r.d->readings.stats();
    TEST_ASSERT_GREATER_THAN_UINT32(1, stats.oldest_seq);
    TEST_ASSERT_EQUAL_UINT32(stats.next_seq - stats.oldest_seq, stats.pending);
}

void test_records_lost_by_the_broker_are_sent_again() {
    Rig r;
    for (int i = 0; i < 20; ++i) r.sample(i == 7 ? 9000 : 4000);
    r.d->pump(r.now_ms);
    Broker& broker = r.world.broker;
    TEST_ASSERT_EQUAL_UINT32(0, r.d->readings.stats().pending);
    const auto readings = broker.readings;
    const auto events = broker.events;
    TEST_ASSERT_EQUAL_UINT32(2, events.size());
    for (uint32_t seq = 5; seq <= 12; ++seq) broker.readings.erase(seq);
    broker.readings.erase(16);
    broker.events.erase(2);

    r.d->uplink.resend({Stream::kReading, r.d->readings.log_id(), {{{5, 12}, {16, 16}}}});
    r.d->uplink.resend({Stream::kEvent, r.d->events.log_id(), {{{2, 2}}}});
    r.d->pump(r.now_ms);
    TEST_ASSERT_TRUE(readings == broker.readings);
    TEST_ASSERT_TRUE(events == broker.events);
    TEST_ASSERT_EQUAL_UINT32(0, broker.duplicates);
    TEST_ASSERT_EQUAL_UINT32(0, r.world.reading_flash.illegal_writes);
}

void test_resend_requests_are_limited_to_what_exists() {
    Rig r;
    for (int i = 0; i < 6; ++i) r.sample();
    r.d->pump(r.now_ms);
    const size_t before = r.d->transport.sent.size();
    r.d->uplink.resend({Stream::kReading, r.d->readings.log_id() + 1, {{{1, 6}}}});
    r.tick();
    TEST_ASSERT_EQUAL(before, r.d->transport.sent.size());
    r.d->uplink.resend({Stream::kReading, r.d->readings.log_id(), {{{5, 2}}}});
    r.d->uplink.resend({Stream::kEvent, r.d->events.log_id(), {{{2, 6}}}});
    r.tick();
    TEST_ASSERT_EQUAL(before, r.d->transport.sent.size());
    r.d->uplink.resend({Stream::kReading, r.d->readings.log_id(), {{{0, UINT32_MAX}}}});
    r.d->pump(r.now_ms);
    TEST_ASSERT_EQUAL(before + 6, r.d->transport.sent.size());
}

// A receiver that gets no answer would ask for these records for ever.
void test_requested_records_that_cannot_be_read_are_named() {
    Rig r;
    for (int i = 0; i < 9; ++i) r.sample();
    r.d->pump(r.now_ms);
    for (const uint32_t slot : {1, 4, 5, 9}) r.world.reading_flash.cells()[slot * 32 + 9] ^= 1;
    const size_t before = r.d->transport.sent.size();
    r.d->uplink.resend({Stream::kReading, r.d->readings.log_id(), {{{1, 6}, {8, 9}}}});
    r.d->pump(r.now_ms);
    TEST_ASSERT_EQUAL(before + 4, r.d->transport.sent.size());  // 2, 3, 6 and 8
    char expected[96];
    const auto& reports = r.d->transport.unreadable;
    TEST_ASSERT_EQUAL(3, reports.size());
    const struct {
        unsigned first, last;
    } ranges[] = {{1, 1}, {4, 5}, {9, 9}};
    for (size_t i = 0; i < 3; ++i) {
        std::snprintf(expected, sizeof expected, "{\"stream\":\"reading\",\"log\":\"%08x\",\"first\":%u,\"last\":%u}",
                      static_cast<unsigned>(r.d->readings.log_id()), ranges[i].first, ranges[i].last);
        TEST_ASSERT_EQUAL_STRING(expected, reports[i].c_str());
    }
}

void test_resend_waits_for_the_backlog_and_ends_with_the_session() {
    Rig r;
    for (int i = 0; i < 4; ++i) r.sample();
    r.d->pump(r.now_ms);
    r.d->uplink.on_closed(r.now_ms);
    for (int i = 0; i < 9; ++i) r.sample();
    r.tick(2000);
    r.d->uplink.on_connected(r.now_ms);
    r.d->uplink.resend({Stream::kReading, r.d->readings.log_id(), {{{1, 4}}}});
    const size_t before = r.d->transport.sent.size();
    r.tick();
    for (int i = 0; i < 9; ++i) {
        r.ack_one();
        r.tick();
    }
    // Newest reading, backlog 5 to 12, then the first requested ones.
    TEST_ASSERT_EQUAL_UINT32(13, r.seq_of(before));
    for (uint32_t i = 1; i <= 8; ++i) TEST_ASSERT_EQUAL_UINT32(4 + i, r.seq_of(before + i));
    TEST_ASSERT_EQUAL_UINT32(1, r.seq_of(before + 9));

    r.d->uplink.on_closed(r.now_ms);
    const size_t closed_at = r.d->transport.sent.size();
    r.tick(5000);
    r.d->uplink.on_connected(r.now_ms);
    r.tick();
    TEST_ASSERT_EQUAL(closed_at, r.d->transport.sent.size());
}

void test_resend_text() {
    ResendRequest q;
    TEST_ASSERT_TRUE(parse_resend("event 098932b7 8-12 20-20", q));
    TEST_ASSERT_TRUE(q.stream == Stream::kEvent);
    TEST_ASSERT_EQUAL_HEX32(0x098932b7, q.log_id);
    TEST_ASSERT_EQUAL_UINT32(8, q.ranges[0].first);
    TEST_ASSERT_EQUAL_UINT32(12, q.ranges[0].last);
    TEST_ASSERT_EQUAL_UINT32(20, q.ranges[1].first);
    TEST_ASSERT_GREATER_THAN_UINT32(q.ranges[2].last, q.ranges[2].first);
    TEST_ASSERT_TRUE(parse_resend("reading aa 1-1 2-2 3-3 4-4 5-5 6-6 7-7 8-8", q));
    for (const char* text : {"", "reading", "reading aa", "reading aa 1", "reading aa 1-", "reading aa -1-2", "reading aa 1-2-3",
                             "reading aa  1-2", "status aa 1-2", "reading xy 1-2", "reading aa 1-4294967296",
                             "reading 1aaaaaaaa 1-2", "reading aa 1-1 2-2 3-3 4-4 5-5 6-6 7-7 8-8 9-9"}) {
        TEST_ASSERT_FALSE_MESSAGE(parse_resend(text, q), text);
    }
}

void test_largest_messages_fit() {
    Reading reading{{UINT32_MAX, (1ull << 48) - 1, UINT32_MAX}, SensorStatus::kImplausibleRate, 0, true};
    Event event;
    event.at = reading.at;
    event.raised = 7;
    event.cleared = 7;
    event.state.raise_id = {1, 1, 1};
    event.state.peak = {-125000, -125000};
    event.rules = {-125000, -125000, 10000, 43200, 100};
    event.interval_s = 3600;
    event.readings_log = UINT32_MAX;
    event.status = SensorStatus::kImplausibleRate;
    event.reading_seq = UINT32_MAX;
    event.simulated = true;
    char out[kMessageMax];
    TEST_ASSERT_GREATER_THAN(0, encode_reading(UINT32_MAX, UINT32_MAX, reading, out, sizeof out));
    TEST_ASSERT_GREATER_THAN(0, encode_event(UINT32_MAX, UINT32_MAX, event, out, sizeof out));
    TEST_ASSERT_EQUAL(0, encode_event(UINT32_MAX, UINT32_MAX, event, out, 100));
    for (const EventKind kind : {EventKind::kConfig, EventKind::kTimeSync}) {
        event.kind = kind;
        event.clock_step_s = INT32_MIN;
        event.clock_was_confirmed = true;
        TEST_ASSERT_GREATER_THAN(0, encode_event(UINT32_MAX, UINT32_MAX, event, out, sizeof out));
    }
}

void test_message_format() {
    char out[kMessageMax];
    encode_reading(0xAB, 7, {{3, 61000, 0}, SensorStatus::kOk, -62, false}, out, sizeof out);
    TEST_ASSERT_EQUAL_STRING("{\"log\":\"000000ab\",\"seq\":7,\"boot\":3,\"up_ms\":61000,\"temp_c\":-0.062}", out);
    encode_reading(0xAB, 8, {{3, 62000, 1790000000}, SensorStatus::kStuck, 4000, true}, out, sizeof out);
    TEST_ASSERT_EQUAL_STRING(
        "{\"log\":\"000000ab\",\"seq\":8,\"boot\":3,\"up_ms\":62000,\"ts\":1790000000,\"sim\":true,\"fault\":\"stuck\"}", out);
}

}  // namespace

void setUp() {}
void tearDown() {}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_window_is_bounded_and_refilled_by_acks);
    RUN_TEST(test_event_and_live_reading_pass_a_full_backlog);
    RUN_TEST(test_nothing_is_released_without_ack);
    RUN_TEST(test_late_ack_of_an_old_session_is_ignored);
    RUN_TEST(test_missing_ack_ends_the_session);
    RUN_TEST(test_connect_that_never_answers_is_abandoned);
    RUN_TEST(test_refused_publish_rebuilds_the_session);
    RUN_TEST(test_no_attempt_while_the_link_is_down);
    RUN_TEST(test_backoff_grows_is_capped_and_resets_only_on_an_ack);
    RUN_TEST(test_overwritten_while_in_flight);
    RUN_TEST(test_records_lost_by_the_broker_are_sent_again);
    RUN_TEST(test_resend_requests_are_limited_to_what_exists);
    RUN_TEST(test_requested_records_that_cannot_be_read_are_named);
    RUN_TEST(test_resend_waits_for_the_backlog_and_ends_with_the_session);
    RUN_TEST(test_resend_text);
    RUN_TEST(test_largest_messages_fit);
    RUN_TEST(test_message_format);
    return UNITY_END();
}
