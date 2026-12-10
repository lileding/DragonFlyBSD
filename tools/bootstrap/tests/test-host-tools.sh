#!/bin/sh
# Build outside the source tree and use only the staged tools under test.
set -eu
root=$(CDPATH= cd -P "$(dirname "$0")/../../.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/dfhost.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
cd -P "$work"
export MAKEOBJDIRPREFIX="$PWD/obj"
make=$("$root/tools/bootstrap/build.sh")
stage=${make%/bin/dfmake}
(cd "$root" && "$make" -C tools/bootstrap -j4) >build.log || { cat build.log; exit 1; }
grep -q "mtree/mtree.h" "$stage/obj/mtree.d"
"$make" -C "$root/tools/bootstrap" -j4 >rebuild.log
if grep -q " -c " rebuild.log; then
	echo "Unchanged objects were rebuilt" >&2
	exit 1
fi
sh "$root/tools/bootstrap/tests/test-libdfcompat.sh" "$stage" "$root"

# Use the real nochange entry that the Darwin mtree cannot parse.
mkdir tree
"$stage/bin/mtree" -N "$root/etc" -WdeU -p tree \
    -f "$root/etc/mtree/BSD.usr.dist" >log
test -d tree/include
test -d tree/obj

# The account names exist only in the supplied database.
mkdir accounts
uid=$(id -u)
gid=$(id -g)
printf 'dflyuser:*:%s:%s::0:0:Test:/:/bin/sh\n' "$uid" "$gid" >accounts/master.passwd
printf 'dflygroup:*:%s:\n' "$gid" >accounts/group
echo bootstrap >source
"$stage/bin/install" -N accounts -o dflyuser -g dflygroup -m 640 source installed
cmp source installed
test "$(LC_ALL=C ls -ld installed | cut -c1-10)" = -rw-r-----
for account in '-o root' '-g wheel'; do
	set -- $account
	if "$stage/bin/install" -N accounts "$@" source rejected 2>error; then
		echo "install accepted an unknown account: $2" >&2
		exit 1
	fi
	grep -Eq "unknown (user|group) $2" error
	test ! -e rejected
done
