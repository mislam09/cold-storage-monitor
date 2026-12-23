set(sources
    main.cpp
    comms_task.cpp
    config_service.cpp
    console_task.cpp
    mqtt_transport.cpp
    partition_flash.cpp
    sampler_task.cpp
    settings.cpp
    status.cpp)

if(CONFIG_CSM_SIMULATION)
    list(APPEND sources network_openeth.cpp sensor_bus_simulated.cpp)
    set(platform_requires coldsim)
else()
    list(APPEND sources network_wifi.cpp sensor_bus_uart.cpp)
    set(platform_requires onewire_bus esp_driver_gpio esp_wifi)
endif()

idf_component_register(
    SRCS ${sources}
    REQUIRES coldcore mqtt nvs_flash esp_partition esp_netif esp_event esp_timer
             esp_eth esp_driver_uart esp_app_format ${platform_requires})
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
