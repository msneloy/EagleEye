# Pure logic: no ESP-IDF, FreeRTOS, file or socket calls in here, so the same
# files also build on a PC (see test/host/).
idf_component_register(
    SRCS "json_writer.cpp" "http_request.cpp"
    INCLUDE_DIRS "include"
)
