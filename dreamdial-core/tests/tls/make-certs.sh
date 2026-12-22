#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# make-certs.sh - the TEST-ONLY certificates for tests/test_https.c (the keys
# are public on purpose; nothing trusts this CA outside the tests).
# Run from this folder; needs OpenSSL 3.4+ (for -not_before/-not_after).
set -e
SAN="subjectAltName=DNS:localhost,DNS:dpc.test,IP:127.0.0.1"
EXT="basicConstraints=critical,CA:FALSE"
ec() { openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$1"; }

ec ca.key
openssl req -x509 -new -key ca.key -subj "/CN=dreamdial-core test CA" -days 36500 \
    -addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign" -out ca.crt

sign() {  # name key san [not_before not_after]
    openssl req -new -key "$2" -subj "/CN=$1" -out "$1.csr"
    if [ -n "$4" ]; then
        openssl x509 -req -in "$1.csr" -CA ca.crt -CAkey ca.key -not_before "$4" -not_after "$5" \
            -extfile /dev/stdin -out "$1.crt" <<X
$3
$EXT
X
    else
        openssl x509 -req -in "$1.csr" -CA ca.crt -CAkey ca.key -days 36500 \
            -extfile /dev/stdin -out "$1.crt" <<X
$3
$EXT
X
    fi
    rm -f "$1.csr"
}

ec server-ec.key;  sign server-ec  server-ec.key  "$SAN"
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out server-rsa.key
sign server-rsa server-rsa.key "$SAN"
ec expired.key;    sign expired    expired.key    "$SAN" 20200101000000Z 20210101000000Z
ec wrongname.key;  sign wrongname  wrongname.key  "subjectAltName=DNS:other.test"
ec self.key
openssl req -x509 -new -key self.key -subj "/CN=localhost" -days 36500 -addext "$SAN" -out self.crt
rm -f ca.srl
