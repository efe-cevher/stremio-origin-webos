#!/bin/bash
set -eu
cd "$(dirname "$0")/../.."
O="${TMPDIR:-/tmp}/sb-hproxy-test"
mkdir -p "$O"

CC_FLAGS="-std=c11 -g -O1 -fsanitize=address,undefined -Wall -Wextra -DSB_MAC=1"

cc $CC_FLAGS -shared -fPIC -Isrc tests/hproxy/mock_sbdts.c -o "$O/libsbdts.dylib"

cc $CC_FLAGS -D_GNU_SOURCE \
  -Itests/hproxy/fakesdl -Isrc -Ithird_party/cjson \
  tests/hproxy/test_hproxy.c \
  src/core/hproxy.c src/core/net.c third_party/cjson/cJSON.c \
  -lcurl -lz -lpthread -o "$O/test_hproxy"

HPROXY_LIB_DIR="$O/" "$O/test_hproxy"
