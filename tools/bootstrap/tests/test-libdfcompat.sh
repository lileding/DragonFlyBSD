#!/bin/sh
# Verify the stage-zero archive in the host-tools test directory.
set -eu
stage=$1
lib=$stage/lib/libdfcompat.a
test -s "$lib"
db_files=
printf '%s\n' pwcache.no getid.no >expected
if [ "$(uname -s)" = Linux ]; then
	grep -q 'lib/libc/db/hash/hash.c' "$stage/obj/hash.d"
	db_files="hash hash_bigkey hash_buf hash_func hash_log2 hash_page getcap dbopen"
	for file in $db_files; do echo "$file.no" >>expected; done
fi
ar -t "$lib" >members
# Darwin ar may also list the archive index.
sed '/^__\.SYMDEF/d' members >objects
diff -u expected objects

nm -g "$lib" >symbols
for name in dfly_user_from_uid dfly_group_from_gid setup_getid; do
	grep -Eq " T _?$name$" symbols
done
if [ "$(uname -s)" = Linux ]; then
	for name in dbopen __hash_open cgetent; do
		grep -Eq " T $name$" symbols
	done
fi

# Only account lookups need the pwcache aliases.
for file in pwcache getid mtree xinstall; do
	grep -q 'compat/pwcache.h' "$stage/obj/$file.d"
done
for file in crunchide exec_elf64 $db_files; do
	test -s "$stage/obj/$file.d"
	if grep -q 'compat/pwcache.h' "$stage/obj/$file.d"; then
		echo "Unexpected pwcache dependency in $file" >&2
		exit 1
	fi
done
grep ' -o crunchide.nx ' build.log >link
if grep -q 'libdfcompat.a' link; then exit 1; fi

# bmake compares timestamps in whole seconds. Only account tools should relink.
sleep 1
touch "$lib"
"$stage/bin/dfmake" -C "$2/tools/bootstrap" -j4 >relink.log
grep -q ' -o mtree.nx ' relink.log
grep -q ' -o install.nx ' relink.log
if grep -Eq ' -c | -o crunchide.nx ' relink.log; then exit 1; fi
