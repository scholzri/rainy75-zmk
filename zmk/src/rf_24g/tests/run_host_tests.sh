#!/bin/bash
set -e
cd "$(dirname "$0")"
CC=${CC:-gcc}
echo "== test_proto (rf_24g) =="
$CC -std=c11 -Wall -Wextra -Werror -O1 -o "${TMPDIR:-/tmp}/test_rf24g_proto" test_proto.c ../proto.c
"${TMPDIR:-/tmp}/test_rf24g_proto"
