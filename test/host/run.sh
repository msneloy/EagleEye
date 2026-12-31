#!/bin/sh
# Builds and runs the host tests. The JUnit report goes to test/host/build/report.xml.
set -eu
cd "$(dirname "$0")"
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug >/dev/null
cmake --build build --parallel "$(nproc)"
./build/host_tests --gtest_brief=1 --gtest_output=xml:build/report.xml "$@"
