#!/usr/bin/env bash
# Builds and runs the same protocol tests with both RPCrypt backends on the host.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TEMP="$(mktemp -d)"
trap 'rm -rf "$TEMP"' EXIT

cp -R "$ROOT/vendor/chiaki-ng/lib/src" "$ROOT/vendor/chiaki-ng/lib/include" "$TEMP/"
for change in "$ROOT"/ChiakiKit/patches/*.patch; do
	(cd "$TEMP" && patch -p1 --batch --forward --fuzz=0 --no-backup-if-mismatch -i "$change")
done

MBEDTLS_INCLUDE="${MBEDTLS_INCLUDE:-$ROOT/vendor/mbedtls/include}"
if [ -z "${MBEDCRYPTO_LIB:-}" ]; then
	cmake -S "$ROOT/vendor/mbedtls" -B "$TEMP/mbedtls" -G Ninja \
		-DCMAKE_BUILD_TYPE=Release -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF \
		-DUSE_STATIC_MBEDTLS_LIBRARY=ON -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
		-DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
		-DCMAKE_C_FLAGS="-DMBEDTLS_USER_CONFIG_FILE=\\\"$ROOT/ChiakiKit/shim/mbedtls_user_config.h\\\""
	cmake --build "$TEMP/mbedtls" --target mbedcrypto
	MBEDCRYPTO_LIB="$TEMP/mbedtls/library/libmbedcrypto.a"
fi

OPENSSL_FLAGS=()
if [ -n "${OPENSSL_ROOT:-}" ]; then
	OPENSSL_FLAGS+=("-I$OPENSSL_ROOT/include" "-L$OPENSSL_ROOT/lib")
fi
# Use the host's libcurl for a real loopback POST. The curl compatibility shim
# is only for transport-disabled builds and must not be on this include path.
JSON_FLAGS=()
if [ -n "${JSON_C_ROOT:-}" ]; then
	JSON_FLAGS+=("-I$JSON_C_ROOT/include" "-L$JSON_C_ROOT/lib")
fi
"${CC:-cc}" -std=gnu11 -O2 -fstack-protector-all -pthread \
	-I"$TEMP/include" "${JSON_FLAGS[@]}" "$ROOT/ChiakiKit/tests/psn_start.c" \
	"$TEMP"/src/{base64,log,time}.c -lcurl -ljson-c -o "$TEMP/start-tests"
"$TEMP/start-tests"

CORE=("-I$TEMP/include" "-I$TEMP/src" "$ROOT/ChiakiKit/tests/psn_protocol.c" "$TEMP/src/rpcrypt.c")
"${CC:-cc}" -std=gnu11 -O2 -fstack-protector-all \
	"${CORE[@]}" "${OPENSSL_FLAGS[@]}" -lcrypto -o "$TEMP/openssl-tests"
"${CC:-cc}" -std=gnu11 -O2 -fstack-protector-all \
	"${CORE[@]}" -DCHIAKI_LIB_ENABLE_MBEDTLS -I"$MBEDTLS_INCLUDE" \
	"$MBEDCRYPTO_LIB" -o "$TEMP/mbedtls-tests"
"$TEMP/openssl-tests" > "$TEMP/openssl-results"
"$TEMP/mbedtls-tests" > "$TEMP/mbedtls-results"
cmp "$TEMP/openssl-results" "$TEMP/mbedtls-results"
echo "PS4/PS5 registration IVs, PSN ciphertext parity and registration key encoding passed"

"${CC:-cc}" -std=gnu11 -O2 -fstack-protector-all -pthread \
	-I"$TEMP/include" -I"$TEMP/src" -I"$ROOT/ChiakiKit/shim" \
	"$ROOT/ChiakiKit/tests/psn_stun.c" "$TEMP/src/log.c" "$TEMP/src/random.c" \
	"${OPENSSL_FLAGS[@]}" -lcrypto -o "$TEMP/stun-tests"
"$TEMP/stun-tests"

# Link the production CTRL, RPCrypt and RUDP paths used by the socket fixture.
# Dead stripping keeps unrelated video and discovery entry points out of this host test.
if [ "$(uname -s)" = Darwin ]; then
	strip_unused=-Wl,-dead_strip
else
	strip_unused=-Wl,--gc-sections
fi
third_party="$ROOT/vendor/chiaki-ng/third-party"
"${CC:-cc}" -std=gnu11 -O2 -pthread -ffunction-sections -fdata-sections "$strip_unused" \
	-I"$TEMP/include" -I"$TEMP/src" -I"$ROOT/ChiakiKit/shim" \
	-I"$third_party/jerasure/include" -I"$third_party/gf-complete/include" \
	"$ROOT/ChiakiKit/tests/psn_stream_switch.c" \
	"$TEMP"/src/{common,ctrl,session,rpcrypt,log,random,sock,stoppipe,thread,time}.c \
	"$TEMP"/src/remote/{rudp,rudpsendbuffer}.c "${OPENSSL_FLAGS[@]}" -lcrypto -o "$TEMP/stream-switch-tests"
"$TEMP/stream-switch-tests"

"${CC:-cc}" -std=gnu11 -O2 -pthread -ffunction-sections -fdata-sections "$strip_unused" \
	-I"$TEMP/include" -I"$TEMP/src" -I"$ROOT/ChiakiKit/shim" \
	-I"$ROOT/ChiakiKit/generated" -I"$third_party/nanopb" "${OPENSSL_FLAGS[@]}" \
	-I"$third_party/jerasure/include" -I"$third_party/gf-complete/include" \
	"$ROOT/ChiakiKit/tests/psn_media_startup.c" "$TEMP"/src/{common,thread,time,log}.c \
	-o "$TEMP/media-startup-tests"
"$TEMP/media-startup-tests"
