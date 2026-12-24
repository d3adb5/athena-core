#!/usr/bin/env bash
# SANITIZE=thread looks for races instead of memory errors.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
out="${OUT:-build/tests}"
mkdir -p "$out"
sources=()
for f in src/*.c; do [ "$f" = src/Connection.c ] || sources+=("$f"); done
"${CC:-cc}" -std=gnu11 -g -O1 -DHAS_SOCKLEN_T=1 -DHAVE_CLOCK_GETTIME=1 \
    -fsanitize="${SANITIZE:-address,undefined}" -fno-omit-frame-pointer \
    -I src -I enet/include -I nanors -I nanors/deps/obl \
    -Wl,--wrap=PltCreateThread,--wrap=PltDetachThread,--wrap=queueRtpPacket \
    tests/test_hardening.c "${sources[@]}" \
    nanors/rs.c nanors/deps/obl/oblas_common.c nanors/deps/obl/oblas_lite.c \
    enet/{callbacks,compress,host,list,packet,peer,protocol,unix}.c \
    -lcrypto -pthread -o "$out/hardening"
"$out/hardening"
