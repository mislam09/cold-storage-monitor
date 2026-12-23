#pragma once

#include <string_view>

#include "coldcore/ds18b20.hpp"

// The 1-Wire bus of this build: the RMT driver, or a simulated DS18B20.
csm::OneWireBus& sensor_bus();

// Controls the simulated sensor. Production builds do not have the command.
// Returns the text to show, or nullptr if the command is not known.
const char* handle_simulation_command(std::string_view arguments);
