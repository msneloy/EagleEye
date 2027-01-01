# Host tests: builds the pure logic in components/eagle_core for this computer
# and tests it with GoogleTest and GoogleMock. No board, no ESP-IDF.
#   ./test/host/run.sh
cmake_minimum_required(VERSION 3.16)
project(eagleeye_host_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)
FetchContent_Declare(googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
  URL_HASH SHA256=65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c
  DOWNLOAD_EXTRACT_TIMESTAMP ON)
# A JSON parser that is not ours checks the JSON that is.
FetchContent_Declare(json
  URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
  URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
  DOWNLOAD_EXTRACT_TIMESTAMP ON)
FetchContent_MakeAvailable(googletest json)

set(CORE ${CMAKE_CURRENT_SOURCE_DIR}/../../components/eagle_core)
add_library(eagle_core ${CORE}/clip_store.cpp ${CORE}/http_request.cpp ${CORE}/json_writer.cpp
            ${CORE}/metrics_writer.cpp ${CORE}/health_metrics.cpp ${CORE}/mqtt_messages.cpp)
target_include_directories(eagle_core PUBLIC ${CORE}/include)

# The firmware reads bytes that came from a card or the network, so the tests
# also run with the address and undefined-behaviour checkers on.
add_library(checks INTERFACE)
target_compile_options(checks INTERFACE -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
target_link_options(checks INTERFACE -fsanitize=address,undefined)
target_link_libraries(eagle_core PUBLIC checks)

enable_testing()
include(GoogleTest)
add_executable(host_tests test_clip_store.cpp test_http_request.cpp test_json_writer.cpp test_frame_pacer.cpp
               test_update_trial.cpp test_health_metrics.cpp test_mqtt_messages.cpp)
target_link_libraries(host_tests eagle_core GTest::gmock_main nlohmann_json::nlohmann_json)
gtest_discover_tests(host_tests)
