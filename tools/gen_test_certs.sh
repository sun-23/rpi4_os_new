#!/bin/sh
# Generate a local CA, a server certificate for HOST_IP, and a wrong-host
# certificate for testhttps.elf.
#
# Usage: tools/gen_test_certs.sh 192.168.1.100
set -eu

HOST_IP="${1:-}"
if [ -z "$HOST_IP" ]; then
    echo "usage: $0 <host-lan-ip>" >&2
    exit 1
fi

DIR="testcerts"
mkdir -p "$DIR"
cd "$DIR"

openssl req -x509 -newkey rsa:2048 -nodes -keyout ca.key -out ca.pem \
    -days 3650 -sha256 -subj "/CN=rpi4-test-ca" >/dev/null 2>&1

openssl req -newkey rsa:2048 -nodes -keyout server.key -out server.csr \
    -subj "/CN=$HOST_IP" >/dev/null 2>&1
printf "subjectAltName=IP:%s,DNS:rpi4-test\n" "$HOST_IP" > server.ext
openssl x509 -req -in server.csr -CA ca.pem -CAkey ca.key -CAcreateserial \
    -out server.pem -days 3650 -sha256 -extfile server.ext >/dev/null 2>&1

openssl req -newkey rsa:2048 -nodes -keyout wrong.key -out wrong.csr \
    -subj "/CN=wrong.host" >/dev/null 2>&1
printf "subjectAltName=DNS:wrong.host\n" > wrong.ext
openssl x509 -req -in wrong.csr -CA ca.pem -CAkey ca.key -CAcreateserial \
    -out wrong.pem -days 3650 -sha256 -extfile wrong.ext >/dev/null 2>&1

cd - >/dev/null
echo "Generated $DIR/ca.pem, server.pem/server.key, wrong.pem/wrong.key"
cp testcerts/ca.pem TESTCA.PEM
echo "Copy $DIR/ca.pem to the SD root as TESTCA.PEM"
