#!/bin/sh
# Run lib/libssh beforedepend before building libssh.a and the clients.
set -eu
for header in config.h sys/tree.h sys/queue.h glob.h netgroup.h net/if_tun.h; do
	test -f "$2/lib/libssh/$header" || { echo "Missing $header" >&2; exit 1; }
done
exec sh "$(dirname "$0")/test-aarch64-static.sh" "$1" "$2" \
    usr.bin/ssh/ssh usr.bin/scp/scp usr.bin/sftp/sftp usr.bin/ssh-add/ssh-add \
    usr.bin/ssh-agent/ssh-agent usr.bin/ssh-keygen/ssh-keygen \
    usr.bin/ssh-keyscan/ssh-keyscan
