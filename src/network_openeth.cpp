#include <atomic>

#include "esp_eth.h"
#include "esp_eth_mac_openeth.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "network.hpp"

namespace {
std::atomic<bool> s_up{false};
}

// Exists only in the emulator, so an error here is a mistake in the build.
esp_err_t network_start(Settings&) {
    const esp_netif_config_t netif_config = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t* netif = esp_netif_new(&netif_config);

    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.autonego_timeout_ms = 100;
    esp_eth_config_t config = ETH_DEFAULT_CONFIG(esp_eth_mac_new_openeth(&mac_config),
                                                 esp_eth_phy_new_generic(&phy_config));
    esp_eth_handle_t eth = nullptr;
    ESP_ERROR_CHECK(esp_eth_driver_install(&config, &eth));
    ESP_ERROR_CHECK(esp_netif_attach(netif, esp_eth_new_netif_glue(eth)));

    ESP_ERROR_CHECK(esp_event_handler_register(
        IP_EVENT, IP_EVENT_ETH_GOT_IP, [](void*, esp_event_base_t, int32_t, void*) { s_up = true; },
        nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(
        ETH_EVENT, ETHERNET_EVENT_DISCONNECTED,
        [](void*, esp_event_base_t, int32_t, void*) { s_up = false; }, nullptr));
    ESP_ERROR_CHECK(esp_eth_start(eth));
    return ESP_OK;
}

bool network_up() { return s_up; }

void network_tick(uint64_t) {}
