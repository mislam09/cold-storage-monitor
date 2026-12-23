#include "settings.hpp"

#include <algorithm>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

namespace {
constexpr char kTag[] = "settings";
constexpr char kConfigKey[] = "config";
constexpr char kBootKey[] = "boot";
constexpr char kCrashesKey[] = "crashes";
}  // namespace

void Settings::open() {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_OK) err = nvs_open("csm", NVS_READWRITE, &handle_);
    if (err == ESP_OK) return;

    ESP_LOGE(kTag, "NVS unusable (%s), erasing it", esp_err_to_name(err));
    was_reset_ = true;
    nvs_flash_deinit();
    err = nvs_flash_erase();
    if (err == ESP_OK) err = nvs_flash_init();
    if (err == ESP_OK) err = nvs_open("csm", NVS_READWRITE, &handle_);
    if (err != ESP_OK) {
        handle_ = 0;
        ESP_LOGE(kTag, "running without persistent settings: %s", esp_err_to_name(err));
    }
}

uint32_t Settings::next_boot(uint32_t newest_boot_in_logs) {
    uint32_t boot = 0;
    nvs_get_u32(handle_, kBootKey, &boot);
    boot = std::max(boot, newest_boot_in_logs) + 1;
    if (nvs_set_u32(handle_, kBootKey, boot) != ESP_OK || nvs_commit(handle_) != ESP_OK) {
        ESP_LOGW(kTag, "boot counter not saved");
    }
    return boot;
}

uint32_t Settings::count_crashes(bool crashed) {
    if (!crashed) {
        forget_crashes();
        return 0;
    }
    uint32_t crashes = 0;
    nvs_get_u32(handle_, kCrashesKey, &crashes);
    ++crashes;
    if (nvs_set_u32(handle_, kCrashesKey, crashes) != ESP_OK || nvs_commit(handle_) != ESP_OK) {
        ESP_LOGW(kTag, "crash counter not saved");
    }
    return crashes;
}

void Settings::forget_crashes() {
    // Writes only if there is something to forget.
    if (nvs_erase_key(handle_, kCrashesKey) == ESP_OK) nvs_commit(handle_);
}

csm::Config Settings::load_config() {
    csm::Config config;
    char text[csm::kConfigTextMax];
    size_t size = sizeof text;
    if (nvs_get_str(handle_, kConfigKey, text, &size) != ESP_OK) return config;
    char error[96];
    if (!csm::apply_config(text, config, error, sizeof error)) {
        ESP_LOGE(kTag, "stored configuration rejected (%s), using defaults", error);
        was_reset_ = true;
    }
    return config;
}

bool Settings::save_config(const csm::Config& config) {
    char text[csm::kConfigTextMax];
    return csm::format_config(config, text, sizeof text) > 0 && set(kConfigKey, text);
}

bool Settings::get(const char* key, char (&out)[kTextMax]) {
    size_t size = sizeof out;
    if (nvs_get_str(handle_, key, out, &size) == ESP_OK) return true;
    out[0] = '\0';
    return false;
}

bool Settings::set(const char* key, const char* value) {
    return nvs_set_str(handle_, key, value) == ESP_OK && nvs_commit(handle_) == ESP_OK;
}
