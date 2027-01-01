# Pure logic: no ESP-IDF, FreeRTOS, file or socket calls in here, so the same
# files also build on a PC (see test/host/).
idf_component_register(
    SRCS "clip_store.cpp" "json_writer.cpp" "http_request.cpp"
         "metrics_writer.cpp" "health_metrics.cpp" "mqtt_messages.cpp"
    INCLUDE_DIRS "include"
)
