#!/bin/sh
# Unprivileged client. The server keeps NoNewPrivileges and never executes sudo.
set -eu
[ "$#" -eq 1 ] || { echo 'unavailable: exactly one action required'; exit 2; }
case "$1" in status|start|stop|restart) ;; *) echo 'unavailable: unsupported action'; exit 2;; esac
exec /usr/bin/python3 - "$1" <<'PY'
import socket, sys
try:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as conn:
        conn.settimeout(4)
        conn.connect('/run/omega-dnas-control.sock')
        conn.sendall(sys.argv[1].encode('ascii') + b'\n')
        response = bytearray()
        while b'\n' not in response and len(response) < 4096:
            part = conn.recv(min(1024, 4096-len(response)))
            if not part:
                break
            response.extend(part)
    text = response.decode('utf-8', errors='replace').strip()
    if not text:
        raise RuntimeError('empty response')
    print(text)
    sys.exit(1 if text.startswith('error:') else 0)
except (OSError, RuntimeError) as error:
    print('error: DNAS control unavailable (' + str(error) + ')')
    sys.exit(1)
PY
