#!/bin/sh
# Builds and runs the library search's host test.
set -e
cd "$(dirname "$0")"
${CXX:-c++} -std=c++11 -Wall -Wextra -o "${TMPDIR:-/tmp}/diis-search-test" main.cpp
"${TMPDIR:-/tmp}/diis-search-test"
