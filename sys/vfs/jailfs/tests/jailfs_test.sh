#!/bin/sh
#
# jailfs Stage 1 regression test suite.
# Runs as root inside a guest kernel with jailfs and mount_jailfs installed.

set -eu

JFTEST=${JFTEST:-/root/jftest}
mountpoint=$(mktemp -d /tmp/jailfs.XXXXXX)
other=$(mktemp -d /tmp/jailfs.XXXXXX)
submnt=$(mktemp -d /tmp/jailfs.XXXXXX)
errfile=$(mktemp /tmp/jailfs-err.XXXXXX)
failures=0

is_mounted() {
	mount | grep -q " on $1 "
}

cleanup() {
	exec 3<&- 4<&- 2>/dev/null || true
	for dir in "${mountpoint}" "${other}"; do
		is_mounted "${dir}" || continue
		"${JFTEST}" write "${dir}/jail.pids" "$$" 2>/dev/null && break
	done
	for dir in "${submnt}" "${other}" "${mountpoint}"; do
		is_mounted "${dir}" && umount -f "${dir}" 2>/dev/null || true
	done
	if mount -t jailfs / "${mountpoint}" 2>/dev/null; then
		"${JFTEST}" write "${mountpoint}/jail.pids" "$$" 2>/dev/null || true
		for ns in a/b a/c a/z a b c del/sub del d e svc/w svc x y z; do
			[ -d "${mountpoint}/${ns}" ] &&
			    rmdir "${mountpoint}/${ns}" 2>/dev/null || true
		done
		umount "${mountpoint}" 2>/dev/null || true
	fi
	rmdir "${mountpoint}" "${other}" "${submnt}" 2>/dev/null || true
	rm -f "${errfile}" "${errfile}".*
}
trap cleanup EXIT INT TERM

fail() {
	echo "FAIL: $*" >&2
	failures=$((failures + 1))
}

expect_eq() {
	if [ "$2" != "$3" ]; then
		fail "$1: got '$2', expected '$3'"
	fi
}

expect_error() {
	description=$1
	message=$2
	shift 2
	if "$@" 2>"${errfile}"; then
		fail "${description}: unexpectedly succeeded"
	elif ! grep -q "${message}" "${errfile}"; then
		fail "${description}: expected '${message}', got '$(cat "${errfile}")'"
	fi
}

expect_exists() {
	[ -e "$1" ] || fail "$1 should exist"
}

expect_absent() {
	[ ! -e "$1" ] || fail "$1 should not exist"
}

listing() {
	ls "$1" | tr '\n' ' ' | sed 's/ $//'
}

expect_member() {
	grep -qx "$2" "$1/jail.pids" || fail "pid $2 not in $1"
}

expect_not_member() {
	! grep -qx "$2" "$1/jail.pids" || fail "pid $2 unexpectedly in $1"
}

unmount_checked() {
	if ! umount "$1" 2>"${errfile}"; then
		cat "${errfile}" >&2
		fstat -f "$1" >&2 || true
		fail "unmount $1"
		return 1
	fi
}

malloc_count() {
	out=$(vmstat -m | awk -v type="$1" \
	    '$1 == type { found = 1; count = $2 } END { if (!found) exit 1; print count + 0 }') || {
		fail "malloc type $1 missing from vmstat -m"
		echo -1
		return 1
	}
	echo "${out}"
}

malloc_count_init() {
	vmstat -m | awk -v type="$1" \
	    '$1 == type { count = $2 } END { print count + 0 }'
}

wait_populated() {
	dir=$1
	want=$2
	tries=0
	while [ "${tries}" -lt 50 ]; do
		cur=$(cat "${dir}/jail.events")
		if [ "${cur}" = "populated ${want}" ]; then
			return 0
		fi
		sleep 0.1
		tries=$((tries + 1))
	done
	fail "${dir}/jail.events stayed '$(cat "${dir}/jail.events")', expected 'populated ${want}'"
	return 1
}

initial_ns=$(malloc_count_init jailns)
unmounted_views=$(malloc_count_init jailfs)

echo "--- 1. basic mount and unmount"
mount -t jailfs / "${mountpoint}"
root=${mountpoint}
expect_eq "root listing" "$(listing "${root}")" "jail.pids"
expect_exists "${root}/jail.pids"
expect_absent "${root}/jail.kill"
expect_absent "${root}/jail.events"
expect_member "${root}" "$$"
unmount_checked "${root}"
expect_eq "jailfs allocs after initial unmount" "$(malloc_count jailfs)" "${unmounted_views}"

mount -t jailfs jailfs "${root}"
expect_eq "jailfs alias mount listing" "$(listing "${root}")" "jail.pids"

echo "--- 2. mkdir / lsdir / rmdir"
mkdir "${root}/a"
mkdir "${root}/a/b"
mkdir "${root}/c"
expect_eq "root with children" "$(listing "${root}")" "a c jail.pids"
expect_eq "a listing" "$(listing "${root}/a")" "b jail.events jail.kill jail.pids"
expect_eq "a/b listing" "$(listing "${root}/a/b")" "jail.events jail.kill jail.pids"
expect_eq "a/b events initial" "$(cat "${root}/a/b/jail.events")" "populated 0"
expect_error "mkdir existing ns" "File exists" mkdir "${root}/a"
expect_error "mkdir over controller file" "File exists" mkdir "${root}/jail.pids"
expect_error "mkdir over child controller file" "File exists" mkdir "${root}/a/jail.kill"
expect_error "rmdir non-empty" "Device busy" rmdir "${root}/a"
expect_error "rmdir controller file" "Not a directory" rmdir "${root}/jail.pids"
expect_error "rmdir missing" "No such file or directory" rmdir "${root}/missing"
expect_error "touch unknown file" "not supported" touch "${root}/a/unknown"
expect_error "rm core controller" "not supported" rm "${root}/a/jail.pids"
expect_error "rm directory" "is a directory" rm "${root}/c"
[ "$(stat -f %i "${root}/a")" != "$(stat -f %i "${root}/c")" ] ||
    fail "distinct directory inodes"
expect_eq "dotdot inside tree" "$(cd "${root}/a/b/.." && pwd -P)" "${root}/a"

# Dead open fd and dead cwd behavior
exec 3<"${root}/c/jail.pids"
rmdir "${root}/c"
expect_error "read dead open fd" "No such file or directory" sh -c 'cat <&3'
exec 3<&-

mkdir "${root}/c"
if dead_out=$(sh -c "cd '${root}/c' && rmdir '${root}/c' && ls . && cat jail.pids" 2>"${errfile}"); then
	fail "lookup in removed cwd unexpectedly succeeded"
elif ! grep -q "No such file or directory" "${errfile}"; then
	fail "lookup in removed cwd: got '$(cat "${errfile}")'"
fi
expect_eq "listing of removed cwd" "${dead_out}" ""
expect_absent "${root}/c"

echo "--- 3. multi-view and mount subns"
expect_error "mount missing subns" "No such file or directory" \
    mount -t jailfs /nonexistent "${submnt}"
expect_error "mount relative subns" "must be absolute" \
    mount -t jailfs a "${submnt}"
expect_error "mount dotdot subns" "Invalid argument" \
    mount -t jailfs /a/../a "${submnt}"

mount -t jailfs / "${other}"
mount -t jailfs /a "${submnt}"

expect_eq "submnt listing" "$(listing "${submnt}")" "b jail.events jail.kill jail.pids"
expect_absent "${other}/a/c"
mkdir "${submnt}/c"
expect_exists "${root}/a/c"
expect_exists "${other}/a/c"
expect_eq "submnt dotdot escapes to host" \
    "$(cd "${submnt}/.." && pwd -P)" "$(dirname "${submnt}")"
expect_eq "submnt child dotdot" \
    "$(cd "${submnt}/b/.." && pwd -P)" "${submnt}"

rmdir "${submnt}/c"
expect_absent "${root}/a/c"
expect_absent "${other}/a/c"
rmdir "${root}/a/b"
expect_absent "${submnt}/b"
expect_error "rmdir pinned subns mount root" "Device busy" rmdir "${root}/a"

unmount_checked "${submnt}"
unmount_checked "${other}"
mkdir "${root}/a/b"

echo "--- 4. chown and chmod (delegated permissions across views)"
mount -t jailfs /a "${submnt}"
chown 65534:65534 "${root}/a"
chmod 0750 "${root}/a"
expect_eq "a uid in root view" "$(stat -f %u "${root}/a")" "65534"
expect_eq "a gid in root view" "$(stat -f %g "${root}/a")" "65534"
expect_eq "a mode in root view" "$(stat -f %Lp "${root}/a")" "750"
expect_eq "a uid in subns view" "$(stat -f %u "${submnt}")" "65534"
expect_eq "a mode in subns view" "$(stat -f %Lp "${submnt}")" "750"

chown 65534:65534 "${root}/a/jail.pids"
chmod 0660 "${root}/a/jail.pids"
expect_eq "jail.pids uid in subns" "$(stat -f %u "${submnt}/jail.pids")" "65534"
expect_eq "jail.pids mode in subns" "$(stat -f %Lp "${submnt}/jail.pids")" "660"

su -m nobody -c "mkdir '${submnt}/sub'"
expect_eq "delegated child uid" "$(stat -f %u "${root}/a/sub")" "65534"
expect_eq "delegated child jail.pids uid" "$(stat -f %u "${root}/a/sub/jail.pids")" "65534"
expect_eq "delegated child jail.kill uid" "$(stat -f %u "${root}/a/sub/jail.kill")" "65534"
su -m nobody -c "ls '${submnt}/sub' >/dev/null"
chown 0:0 "${root}/a"
chmod 0700 "${root}/a"
expect_error "cross-view chmod invalidates traversal cache" "Permission denied" \
    su -m nobody -c "ls '${submnt}/sub'"
chown 65534:65534 "${root}/a"
chmod 0750 "${root}/a"
su -m nobody -c "echo 0 > '${submnt}/sub/jail.pids' && grep -qx \$\$ '${submnt}/sub/jail.pids'"
su -m nobody -c "echo \$\$ > '${submnt}/sub/jail.pids' && grep -qx \$\$ '${submnt}/sub/jail.pids'"
expect_error "nobody external migrate from root ns" "Operation not permitted" \
    su -m nobody -c "'${JFTEST}' write '${submnt}/sub/jail.pids' \"\$\$\""
su -m nobody -c "/bin/sh -e -c 'mkdir \"${submnt}/sub2\"; echo \$\$ > \"${submnt}/sub/jail.pids\"; sleep 30 & p=\$!; \"${JFTEST}\" write \"${submnt}/sub2/jail.pids\" \"\$p\"; grep -qx \"\$p\" \"${submnt}/sub2/jail.pids\"; \"${JFTEST}\" write \"${submnt}/sub2/jail.kill\" 1; wait \"\$p\" 2>/dev/null || true'"
wait_populated "${root}/a/sub2" 0
su -m nobody -c "rmdir '${submnt}/sub2'"
su -m nobody -c "chmod 0700 '${submnt}/sub'"
expect_eq "delegated chmod" "$(stat -f %Lp "${root}/a/sub")" "700"
su -m nobody -c "rmdir '${submnt}/sub'"
expect_absent "${root}/a/sub"

expect_error "nobody mkdir under root" "Permission denied" \
    su -m nobody -c "mkdir '${root}/unpriv'"
expect_error "nobody chmod root dir" "Operation not permitted" \
    su -m nobody -c "chmod 0777 '${root}'"
expect_error "nobody write root jail.pids" "Permission denied" \
    su -m nobody -c "'${JFTEST}' write '${root}/jail.pids' \"\$\$\""

sleep 60 &
root_sleeper=$!
expect_error "nobody migrate root process" "Operation not permitted" \
    su -m nobody -c "'${JFTEST}' write '${submnt}/jail.pids' '${root_sleeper}'"
kill "${root_sleeper}" 2>/dev/null || true
wait "${root_sleeper}" 2>/dev/null || true

unmount_checked "${submnt}"
chown 0:0 "${root}/a" "${root}/a/jail.pids"
chmod 0755 "${root}/a"
chmod 0644 "${root}/a/jail.pids"

echo "--- 5. always close-to-commit (load / store)"
sleep 60 &
worker=$!

"${JFTEST}" split-commit "${root}/a/b/jail.pids" "${worker}" "${root}/a/b/jail.pids"
expect_member "${root}/a/b" "${worker}"
expect_eq "a/b events populated" "$(cat "${root}/a/b/jail.events")" "populated 1"
expect_eq "a ancestor events populated" "$(cat "${root}/a/jail.events")" "populated 1"

"${JFTEST}" append "${root}/a/jail.pids" "${worker}
"
expect_member "${root}/a" "${worker}"
expect_not_member "${root}/a/b" "${worker}"

expect_error "invalid pid on close" "Invalid argument" \
    "${JFTEST}" write "${root}/a/jail.pids" "notapid"
expect_error "nonexistent pid on close" "No such process" \
    "${JFTEST}" write "${root}/a/jail.pids" "99999"
expect_error "invalid kill value on close" "Invalid argument" \
    "${JFTEST}" write "${root}/a/jail.kill" "2"
expect_error "empty write to kill on close" "Invalid argument" \
    "${JFTEST}" write "${root}/a/jail.kill" ""
expect_error "write to read-only events" "Operation not permitted" \
    "${JFTEST}" write "${root}/a/jail.events" "1"

"${JFTEST}" open-close "${root}/a/jail.kill"
kill -0 "${worker}" || fail "worker killed by open-close without write"

"${JFTEST}" read-reload "${root}/a/b/jail.pids" "${worker}" "${root}/a/b/jail.pids"
expect_member "${root}/a/b" "${worker}"

# Normal unmount succeeds immediately even while processes live inside the ns.
mount -t jailfs /a "${submnt}"
unmount_checked "${submnt}"
kill -0 "${worker}" || fail "worker affected by unmounting a view"
expect_member "${root}/a/b" "${worker}"

# Forced unmount must revoke an open dirty fd instead of committing on close.
mount -t jailfs /a "${submnt}"
hold_fifo=$(mktemp -u /tmp/jailfs-fifo.XXXXXX)
mkfifo "${hold_fifo}"
hold_err=$(mktemp /tmp/jailfs-herr.XXXXXX)
"${JFTEST}" write-hold "${submnt}/jail.pids" "${worker}" <"${hold_fifo}" 2>"${hold_err}" &
hold_pid=$!
exec 4>"${hold_fifo}"
tries=0
while [ "${tries}" -lt 50 ] && ! grep -q '^ready$' "${hold_err}"; do
	sleep 0.05
	tries=$((tries + 1))
done
grep -q '^ready$' "${hold_err}" ||
    fail "write-hold helper never became ready: '$(cat "${hold_err}")'"
umount -f "${submnt}"
exec 4>&-
if wait "${hold_pid}"; then
	fail "dirty fd after forced unmount unexpectedly committed"
fi
expect_not_member "${root}/a" "${worker}"
expect_member "${root}/a/b" "${worker}"
rm -f "${hold_fifo}" "${hold_err}"

kill "${worker}" 2>/dev/null || true
wait "${worker}" 2>/dev/null || true
wait_populated "${root}/a/b" 0
wait_populated "${root}/a" 0

echo "--- 6. fork inheritance, daemonization, jail.kill, and jail.events"
mkdir "${root}/svc"
mkdir "${root}/svc/w"
mkdir "${root}/d"

sleep 60 &
sibling=$!
"${JFTEST}" write "${root}/d/jail.pids" "${sibling}"
expect_member "${root}/d" "${sibling}"

kq_out=$(mktemp /tmp/jailfs-kq.XXXXXX)
kq_rdy=$(mktemp /tmp/jailfs-kqr.XXXXXX)
poll_out=$(mktemp /tmp/jailfs-poll.XXXXXX)
poll_rdy=$(mktemp /tmp/jailfs-pollr.XXXXXX)

"${JFTEST}" wait kqueue "${root}/svc/jail.events" 5 >"${kq_out}" 2>"${kq_rdy}" &
kq_pid=$!
"${JFTEST}" wait poll "${root}/svc/jail.events" 5 >"${poll_out}" 2>"${poll_rdy}" &
poll_pid=$!
tries=0
while [ "${tries}" -lt 50 ]; do
	if [ -s "${kq_rdy}" ] && [ -s "${poll_rdy}" ]; then
		break
	fi
	sleep 0.05
	tries=$((tries + 1))
done
sleep 0.1

sh -c '
	echo "$$" > "'"${root}"'/svc/jail.pids"
	sleep 60 &
	sh -c '\''
		echo "$$" > "'"${root}"'/svc/w/jail.pids"
		sleep 60 &
		sleep 60 &
		exit 0
	'\'' &
	exit 0
'
sleep 0.3

wait "${kq_pid}" || fail "kqueue waiter failed"
wait "${poll_pid}" || fail "poll waiter failed"
expect_eq "kqueue populated event" "$(cat "${kq_out}")" "write"
expect_eq "poll populated event" "$(cat "${poll_out}")" "pri"
expect_eq "svc populated with daemons" "$(cat "${root}/svc/jail.events")" "populated 1"
expect_eq "svc/w populated with daemons" "$(cat "${root}/svc/w/jail.events")" "populated 1"

: > "${kq_rdy}"
: > "${kq_out}"
"${JFTEST}" wait kqueue "${root}/svc/jail.events" 5 >"${kq_out}" 2>"${kq_rdy}" &
kq_pid=$!
tries=0
while [ "${tries}" -lt 50 ] && [ ! -s "${kq_rdy}" ]; do
	sleep 0.05
	tries=$((tries + 1))
done

"${JFTEST}" write "${root}/svc/jail.kill" "1"
wait "${kq_pid}" || fail "kqueue empty waiter failed"
expect_eq "kqueue empty event" "$(cat "${kq_out}")" "write"
wait_populated "${root}/svc" 0
wait_populated "${root}/svc/w" 0

kill -0 "${sibling}" || fail "sibling was killed"
kill "${sibling}" 2>/dev/null || true
wait "${sibling}" 2>/dev/null || true
wait_populated "${root}/d" 0

sh -c '
	"'"${JFTEST}"'" write "'"${root}"'/svc/jail.pids" "$$"
	while :; do
		sleep 5 &
		sleep 5 &
		sleep 0.02
	done
' >/dev/null 2>&1 &
storm_pid=$!
sleep 0.2
"${JFTEST}" write "${root}/svc/jail.kill" "1"
wait "${storm_pid}" 2>/dev/null || true
wait_populated "${root}/svc" 0

: > "${kq_rdy}"
: > "${kq_out}"
"${JFTEST}" wait kqueue "${root}/svc/w/jail.events" 5 >"${kq_out}" 2>"${kq_rdy}" &
kq_pid=$!
tries=0
while [ "${tries}" -lt 50 ] && [ ! -s "${kq_rdy}" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
rmdir "${root}/svc/w"
wait "${kq_pid}" || fail "kqueue delete waiter failed"
expect_eq "kqueue delete event" "$(cat "${kq_out}")" "delete"
rm -f "${kq_out}" "${kq_rdy}" "${poll_out}" "${poll_rdy}"

rmdir "${root}/svc"
rmdir "${root}/d"
rmdir "${root}/a/b"
rmdir "${root}/a"

echo "--- 7. leak check"
baseline_ns=$(malloc_count jailns)
baseline_fs=$(malloc_count jailfs)
i=0
while [ "${i}" -lt 30 ]; do
	mkdir "${root}/x" "${root}/x/y"
	chown 65534:65534 "${root}/x" "${root}/x/jail.pids"
	chmod 0750 "${root}/x"
	cat "${root}/x/jail.events" "${root}/x/y/jail.pids" >/dev/null
	ls "${root}/x" >/dev/null
	mount -t jailfs /x "${submnt}"
	ls "${submnt}" >/dev/null
	unmount_checked "${submnt}"
	rmdir "${root}/x/y" "${root}/x"
	i=$((i + 1))
done
expect_eq "jailns allocs after churn" "$(malloc_count jailns)" "${baseline_ns}"
expect_eq "jailfs allocs after churn" "$(malloc_count jailfs)" "${baseline_fs}"

echo "--- 8. unmount"
unmount_checked "${root}"
expect_eq "jailns allocs after unmount" "$(malloc_count jailns)" "${initial_ns}"
expect_eq "jailfs allocs after unmount" "$(malloc_count jailfs)" "${unmounted_views}"

if [ "${failures}" -ne 0 ]; then
	echo "jailfs: ${failures} failure(s)"
	exit 1
fi
echo "jailfs: all checks passed"
