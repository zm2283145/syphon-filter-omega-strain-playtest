#!/bin/sh
set -eu
for name in cert-us.pem cert-us-key.pem ca-cert.pem; do
    test -s "/etc/dnas/$name" || { echo "Missing mounted DNAS certificate: $name" >&2; exit 1; }
done
if ! openssl x509 -in /etc/dnas/cert-us.pem -noout -checkend 0; then
    echo 'DNAS certificate is expired. Real PS2 acceptance is unverified; see the integration README.' >&2
fi
# Debian's envvars intentionally references optional unset variables.
set +u
. /etc/apache2/envvars
set -u
mkdir -p "$APACHE_RUN_DIR" "$APACHE_LOCK_DIR"
apache2 -t
exec apache2 -DFOREGROUND
