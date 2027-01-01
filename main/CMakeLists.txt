idf_component_register(
    SRCS
        "../src/main.cpp"
        "../src/camera_service.cpp"
        "../src/clip_crypto.cpp"
        "../src/device_settings.cpp"
        "../src/flash_led.cpp"
        "../src/frame_hub.cpp"
        "../src/health.cpp"
        "../src/http_common.cpp"
        "../src/https_server.cpp"
        "../src/lan_stream.cpp"
        "../src/mjpeg_stream.cpp"
        "../src/mqtt_service.cpp"
        "../src/sd_recording.cpp"
        "../src/tls_identity.cpp"
        "../src/tls_memory.cpp"
        "../src/ml_service.cpp"
        "../src/wifi_service.cpp"
        "../src/app_desc.c"
        "../src/app_httpd.cpp"
    INCLUDE_DIRS
        "../include"
        "../src"
        "../generated"
    REQUIRES
        eagle_core
        esp32-camera
        esp_event
        esp_driver_gpio
        esp_driver_ledc
        esp_http_server
        esp-tls
        app_update
        esp_timer
        spi_flash
        heap
        esp_netif
        esp_wifi
        esp_jpeg
        nvs_flash
        fatfs
        esp_driver_sdmmc
        sdmmc
        mbedtls
        esp-tflite-micro
        net_logging
        mqtt
)

# src/https_server.cpp takes over one function inside ESP-IDF's web server, and
# needs its private header for that.
idf_component_get_property(httpd_dir esp_http_server COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE
    "${httpd_dir}/src" "${httpd_dir}/src/util" "${httpd_dir}/src/port/esp32")
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=httpd_sess_process")
