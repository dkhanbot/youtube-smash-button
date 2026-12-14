#!/bin/sh
# Build and run the host tests for the pure-C firmware parts (needs ESP-IDF for cJSON).
set -e
IDF="${IDF_PATH:-$HOME/esp/esp-idf}"
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${TMPDIR:-/tmp}/smash_host_test"
SAN="-fsanitize=address,undefined -g"
cc -std=c11 $SAN -w -c "$IDF/components/json/cJSON/cJSON.c" -o "$OUT.cjson.o"  # third-party: no -Werror
cc -std=c11 $SAN -Wall -Wextra -Werror -I"$HERE/../main" -I"$IDF/components/json/cJSON" \
   "$HERE/test_host.c" "$HERE/../main/lounge_parse.c" "$HERE/../main/tv_state.c" \
   "$OUT.cjson.o" -o "$OUT"
"$OUT"
