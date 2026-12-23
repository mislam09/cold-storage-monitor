#pragma once

#include <cstdint>

#include "esp_err.h"
#include "settings.hpp"

// The link of this build: Wi-Fi station, or the Ethernet controller that QEMU
// emulates. Everything above it is identical.
// Returns ESP_OK if there is nothing left to do, also when no network is
// configured. After an error it can be called again.
esp_err_t network_start(Settings& settings);

// True while the interface has an IP address.
bool network_up();

// Retries a lost link. Call at least once a second. Does nothing before
// network_start() has succeeded.
void network_tick(uint64_t now_ms);
