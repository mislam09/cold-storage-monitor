#pragma once

#include <array>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <string>

#include "coldcore/monitor.hpp"
#include "coldcore/uplink.hpp"
#include "sim_flash.hpp"

namespace csm::test {

// The far end of the MQTT connection. Keeps the first copy of every record and
// notices a second copy with different content.
class Broker {
public:
    std::map<uint32_t, std::string> readings;
    std::map<uint32_t, std::string> events;
    uint32_t duplicates = 0;
    uint32_t conflicts = 0;

    void receive(Stream stream, const std::string& payload) {
        unsigned log = 0;
        unsigned seq = 0;
        if (std::sscanf(payload.c_str(), "{\"log\":\"%8x\",\"seq\":%u", &log, &seq) != 2) {
            ++conflicts;
            return;
        }
        auto& store = stream == Stream::kEvent ? events : readings;
        const auto [it, inserted] = store.emplace(seq, payload);
        if (!inserted) {
            ++duplicates;
            if (it->second != payload) ++conflicts;
        }
    }

    uint32_t count_events(const std::string& fragment) const {
        uint32_t n = 0;
        for (const auto& [seq, text] : events) n += text.find(fragment) != std::string::npos;
        return n;
    }
};

class FakeTransport final : public Transport {
public:
    explicit FakeTransport(Broker& broker) : broker_(broker) {}

    bool open() override {
        ++opens;
        return reachable;
    }
    void close() override {
        ++closes;
        acks.clear();
    }
    int publish(Stream stream, const char* payload, size_t len) override {
        if (refuse_publish) return -1;
        sent.emplace_back(stream, std::string(payload, len));
        broker_.receive(stream, sent.back().second);
        acks.push_back(++last_token_);
        return last_token_;
    }

    void publish_unreadable(const char* payload, size_t len) override { unreadable.emplace_back(payload, len); }

    bool reachable = true;
    bool refuse_publish = false;
    int opens = 0;
    int closes = 0;
    std::deque<int> acks;  // acknowledgements on their way back
    std::deque<std::pair<Stream, std::string>> sent;
    std::deque<std::string> unreadable;

private:
    Broker& broker_;
    int last_token_ = 0;
};

class SeededRandom final : public Random {
public:
    explicit SeededRandom(uint32_t seed) : engine_(seed) {}
    uint32_t next() override { return static_cast<uint32_t>(engine_()); }

private:
    std::minstd_rand engine_;
};

// What survives a power cut.
struct World {
    explicit World(uint32_t reading_sectors = 6, uint32_t event_sectors = 3)
        : reading_flash(reading_sectors, power, 1), event_flash(event_sectors, power, 2) {}

    PowerSupply power;
    SimFlash reading_flash;
    SimFlash event_flash;
    Broker broker;
    uint32_t boots = 0;
};

// What does not: everything in RAM. Construct one per boot.
struct Device {
    Device(World& world, const Config& config)
        : readings(reading_lock, sizeof(ReadingBytes), reading_table),
          events(event_lock, sizeof(EventBytes), event_table),
          monitor(readings, events),
          transport(world.broker),
          random(world.boots + 1),
          uplink(transport, events, readings, random) {
        ++world.boots;
        readings.mount(world.reading_flash, 0x1000 + world.boots);
        events.mount(world.event_flash, 0x2000 + world.boots);
        boot = Monitor::newest_boot(readings, events) + 1;
        replayed = monitor.start({boot, true}, config);
    }

    // Runs the uplink until nothing moves any more. Every acknowledgement
    // arrives.
    void pump(uint64_t now_ms) {
        uplink.tick(now_ms, true);
        uplink.on_connected(now_ms);
        uplink.tick(now_ms, true);
        while (!transport.acks.empty()) {
            const int token = transport.acks.front();
            transport.acks.pop_front();
            uplink.on_ack(token);
            uplink.tick(now_ms, true);
        }
    }

    StdLock reading_lock;
    StdLock event_lock;
    std::array<FlashLog::Sector, 256> reading_table;
    std::array<FlashLog::Sector, 16> event_table;
    FlashLog readings;
    FlashLog events;
    Monitor monitor;
    FakeTransport transport;
    SeededRandom random;
    Uplink uplink;
    uint32_t boot = 0;
    uint32_t replayed = 0;
};

}  // namespace csm::test
