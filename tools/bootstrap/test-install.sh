#!/bin/sh
# Test install -N without changing ownership or consulting host account names.
set -eu
install=$1
uid=$(id -u)
gid=$(id -g)
mkdir accounts
printf 'dflyuser:*:%s:%s::0:0:Bootstrap:/:/bin/sh\n' "$uid" "$gid" \
    >accounts/master.passwd
printf 'dflygroup:*:%s:\n' "$gid" >accounts/group
echo bootstrap >source
"$install" -N accounts -o dflyuser -g dflygroup source installed
cmp source installed

# Do not fall back to the host's root or wheel when the database omits them.
if "$install" -N accounts -o root source rejected 2>error; then
	echo "install accepted an unknown user" >&2
	exit 1
fi
grep -q 'unknown user root' error
if "$install" -N accounts -g wheel source rejected 2>error; then
	echo "install accepted an unknown group" >&2
	exit 1
fi
grep -q 'unknown group wheel' error
