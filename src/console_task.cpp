#include "console_task.hpp"

#include <cstdio>
#include <cstring>
#include <string_view>

#include "driver/uart.h"
#include "esp_log.h"
#include "esp_system.h"
#include "sensor_bus.hpp"

namespace {

constexpr char kTag[] = "console";
constexpr uart_port_t kPort = UART_NUM_0;

constexpr char kHelp[] =
    "status                      show the device state\n"
    "set <key>=<value> ...       change the configuration\n"
    "config                      show the configuration\n"
    "wifi <ssid> [password]      quote names with blanks; needs a restart\n"
    "broker mqtt://[user:password@]host[:port]   needs a restart\n"
    "ntp <host>                  time server; needs a restart\n"
    "restart";

// Splits off the next word. A word in double quotes may contain blanks.
char* next_word(char*& cursor) {
    while (*cursor == ' ') ++cursor;
    const char end = *cursor == '"' ? '"' : ' ';
    if (end == '"') ++cursor;
    char* word = cursor;
    while (*cursor != '\0' && *cursor != end) ++cursor;
    if (*cursor != '\0') *cursor++ = '\0';
    return word;
}

void echo(std::string_view text) { uart_write_bytes(kPort, text.data(), text.size()); }

}  // namespace

TaskHandle_t ConsoleTask::start() {
    return storage_.start([](void* self) { static_cast<ConsoleTask*>(self)->run(); }, "console", this,
                          kPriority, kCore);
}

void ConsoleTask::run() {
    if (const esp_err_t err = uart_driver_install(kPort, 512, 0, 0, nullptr, 0); err != ESP_OK) {
        ESP_LOGE(kTag, "no console: %s", esp_err_to_name(err));
        vTaskSuspend(nullptr);
    }
    std::puts("console ready");
    char line[kLineMax];
    size_t used = 0;
    bool too_long = false;
    for (;;) {
        char c;
        if (uart_read_bytes(kPort, &c, 1, portMAX_DELAY) != 1) continue;
        if (c == '\r' || c == '\n') {
            if (used > 0) echo("\r\n");
            line[used] = '\0';
            if (too_long) {
                std::puts("error: line too long");
            } else if (used > 0) {
                execute(line);
            }
            used = 0;
            too_long = false;
        } else if (c == '\b' || c == 0x7F) {
            if (used > 0) {
                --used;
                echo("\b \b");
            }
        } else if (used < sizeof line - 1) {
            line[used++] = c;
            echo({&c, 1});
        } else {
            too_long = true;
        }
    }
}

void ConsoleTask::store(const char* key, const char* value) {
    std::puts(settings_.set(key, value) ? "ok, takes effect after: restart" : "error: not saved");
}

void ConsoleTask::execute(char* line) {
    char* rest = line;
    const char* command = next_word(rest);
    const auto is = [command](const char* name) { return std::strcmp(command, name) == 0; };

    if (is("status")) {
        char text[kStatusMax];
        text[comms_.status(text, sizeof text)] = '\0';
        std::puts(text);
    } else if (is("set")) {
        char error[96];
        const bool ok = config_.apply(rest, error, sizeof error);
        comms_.on_config_changed();  // also if it is in use, but could not be saved
        if (ok) {
            std::puts("ok");
        } else {
            std::printf("error: %s\n", error);
        }
    } else if (is("config")) {
        ConfigText text{};
        csm::format_config(config_.current(), text, sizeof text);
        std::puts(text);
    } else if (is("wifi")) {
        const char* ssid = next_word(rest);
        const char* password = next_word(rest);
        if (*ssid == '\0' || std::strlen(ssid) > 32 || std::strlen(password) > 64) {
            std::puts("usage: wifi <ssid, up to 32 bytes> [password, up to 64]");
        } else if (settings_.set("wifi_pass", password)) {
            store("wifi_ssid", ssid);
        }
    } else if (is("broker")) {
        const char* uri = next_word(rest);
        if (std::strncmp(uri, "mqtt://", 7) != 0 || uri[7] == '\0' || std::strlen(uri) >= Settings::kTextMax) {
            std::puts("usage: broker mqtt://[user:password@]host[:port]");
        } else {
            store("broker", uri);
        }
    } else if (is("ntp")) {
        const char* host = next_word(rest);
        if (*host == '\0' || std::strlen(host) >= Settings::kTextMax) {
            std::puts("usage: ntp <host>");
        } else {
            store("ntp", host);
        }
    } else if (is("restart")) {
        std::puts("restarting");
        esp_restart();
    } else if (const char* reply = is("sim") ? handle_simulation_command(rest) : nullptr) {
        std::puts(reply);
    } else {
        std::puts(kHelp);
    }
}
