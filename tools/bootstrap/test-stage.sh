#!/bin/sh
# Check the staged Darwin tools without falling back to the host PATH.
set -eu
tools=$1
bin=$tools/usr/bin
sbin=$tools/usr/sbin
for tool in uname chflags xargs tail grep sort; do
	test "$bin/$tool" -ef "/usr/bin/$tool"
done
"$bin/uname" -r >release
test -s release
"$bin/chflags" -R noschg release
printf 'b\na\nb\n' >input
"$bin/sort" -u input >sorted
"$bin/tail" -n 1 sorted >last
"$bin/grep" -Ex b last >match
"$bin/xargs" -n 1 /bin/echo <match >output
cmp last output

mkdir tree database
printf '/set type=dir\n.\n    obj nochange\n    ..\n..\n' >spec
mkdir tree/obj
"$sbin/mtree" -deU -p tree -f spec
printf 'root:*:0:0::0:0:Test:/:/bin/sh\n' >database/input
"$sbin/pwd_mkdb" -p -d database database/input
printf 'root:*:0:0:Test:/:/bin/sh\n' >expected
cmp expected database/passwd
test -s database/pwd.db
test -s database/spwd.db
test -x "$bin/crunchgen"
nm "$bin/crunchide" >symbols
grep -q ' _hide_elf64$' symbols
