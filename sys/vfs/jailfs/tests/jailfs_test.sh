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
	exec 3<&- 4<&- 5<&- 6<&- 2>/dev/null || true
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

start_probe() {
	sp_nthreads=$1
	sp_selfcap=$2
	pw_in=$(mktemp -u /tmp/jfpw-in.XXXXXX)
	pw_out=$(mktemp -u /tmp/jfpw-out.XXXXXX)
	pw_err=$(mktemp /tmp/jfpw-err.XXXXXX)
	mkfifo "${pw_in}" "${pw_out}"
	"${JFTEST}" probe-worker "${sp_nthreads}" "${sp_selfcap}" \
	    <"${pw_in}" >"${pw_out}" 2>"${pw_err}" &
	pw_pid=$!
	exec 5>"${pw_in}"
	exec 6<"${pw_out}"
	tries=0
	while [ "${tries}" -lt 50 ] && ! grep -q '^ready$' "${pw_err}"; do
		sleep 0.05
		tries=$((tries + 1))
	done
	grep -q '^ready$' "${pw_err}" ||
	    fail "probe-worker (${sp_nthreads} ${sp_selfcap}) failed to start: '$(cat "${pw_err}")'"
}

probe_cmd() {
	pc_label=$1
	pc_cmd=$2
	pc_want=$3
	printf '%s\n' "${pc_cmd}" >&5
	if ! IFS= read -r pc_got <&6; then
		fail "${pc_label}: probe-worker EOF"
		return 1
	fi
	expect_eq "${pc_label}" "${pc_got}" "${pc_want}"
}

stop_probe() {
	printf 'quit\n' >&5 2>/dev/null || true
	IFS= read -r _ <&6 2>/dev/null || true
	exec 5>&- 6<&- 2>/dev/null || true
	wait "${pw_pid}" 2>/dev/null || true
	rm -f "${pw_in}" "${pw_out}" "${pw_err}"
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
expect_error "nobody self migrate 0 from root ns without source write perm" \
    "Operation not permitted" \
    su -m nobody -c "'${JFTEST}' write '${submnt}/sub/jail.pids' 0"
expect_error "nobody external migrate from root ns" "Operation not permitted" \
    su -m nobody -c "'${JFTEST}' write '${submnt}/sub/jail.pids' \"\$\$\""
"${JFTEST}" enter-as 65534 65534 "${root}/a/jail.pids" /bin/sh -e -c "
	echo 0 > '${submnt}/sub/jail.pids'
	grep -qx \$\$ '${submnt}/sub/jail.pids'
	mkdir '${submnt}/sub2'
	sleep 30 &
	p=\$!
	'${JFTEST}' write '${submnt}/sub2/jail.pids' \"\$p\"
	grep -qx \"\$p\" '${submnt}/sub2/jail.pids'
	'${JFTEST}' write '${submnt}/jail.pids' \"\$p\"
	grep -qx \"\$p\" '${submnt}/jail.pids'
	'${JFTEST}' write '${submnt}/sub2/jail.pids' \"\$p\"
	'${JFTEST}' write '${submnt}/sub2/jail.kill' 1
	wait \"\$p\" 2>/dev/null || true
"
expect_error "nobody migrate out to unowned root ns denied" \
    "Permission denied" \
    "${JFTEST}" enter-as 65534 65534 "${root}/a/jail.pids" \
    "${JFTEST}" write "${root}/jail.pids" 0
wait_populated "${root}/a/sub2" 0
wait_populated "${root}/a/sub" 0
wait_populated "${root}/a" 0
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

echo "--- 6b. seal-on-first-use and transient jail.conf"
expect_error "jail.conf on root" "Operation not supported" \
    touch "${root}/jail.conf"
mkdir "${root}/cfg"
expect_absent "${root}/cfg/jail.conf"
expect_eq "cfg default listing" "$(listing "${root}/cfg")" \
    "jail.events jail.kill jail.pids"
touch "${root}/cfg/jail.conf"
expect_exists "${root}/cfg/jail.conf"
expect_eq "cfg empty conf" "$(cat "${root}/cfg/jail.conf")" ""
printf '# comment\ntransient = 0\n' > "${root}/cfg/jail.conf"
expect_eq "cfg transient=0" "$(cat "${root}/cfg/jail.conf")" ""
printf 'transient = 1\n' >> "${root}/cfg/jail.conf"
expect_eq "cfg append transient=1" "$(cat "${root}/cfg/jail.conf")" \
    "transient = 1"
expect_error "conf bad key" "Invalid argument" \
    "${JFTEST}" write "${root}/cfg/jail.conf" "unknown = 1"
expect_error "conf bad value" "Invalid argument" \
    "${JFTEST}" write "${root}/cfg/jail.conf" "transient = 2"
expect_eq "cfg preserved after error" "$(cat "${root}/cfg/jail.conf")" \
    "transient = 1"
rm "${root}/cfg/jail.conf"
expect_absent "${root}/cfg/jail.conf"

# Failed admission must not seal the node.
expect_error "failed admit does not seal" "No such process" \
    "${JFTEST}" write "${root}/cfg/jail.pids" "99999"
printf 'transient = 0\n' > "${root}/cfg/jail.conf"
expect_exists "${root}/cfg/jail.conf"

# First child mkdir permanently seals static config.
mkdir "${root}/cfg/child"
expect_error "write sealed conf" "Read-only file system" \
    "${JFTEST}" write "${root}/cfg/jail.conf" "transient = 1"
expect_error "remove sealed conf" "Read-only file system" \
    rm -f "${root}/cfg/jail.conf"
expect_eq "read sealed conf" "$(cat "${root}/cfg/jail.conf")" ""
rmdir "${root}/cfg/child"
# Remains sealed even after child is removed.
expect_error "still sealed after rmdir child" "Read-only file system" \
    rm -f "${root}/cfg/jail.conf"
rmdir "${root}/cfg"

# Node without jail.conf also rejects creating jail.conf after seal.
mkdir "${root}/sealed_empty"
sh -c 'echo "$$" > "'"${root}"'/sealed_empty/jail.pids"'
expect_error "create conf after seal" "Read-only file system" \
    touch "${root}/sealed_empty/jail.conf"
rmdir "${root}/sealed_empty"

# Transient auto-eviction across views + kqueue NOTE_DELETE.
mount -t jailfs / "${other}"
mkdir "${root}/tr"
printf 'transient = 1\n' > "${root}/tr/jail.conf"
expect_exists "${root}/tr"
expect_exists "${other}/tr"
sleep 60 &
tr_pid=$!
"${JFTEST}" write "${root}/tr/jail.pids" "${tr_pid}"
kq_out=$(mktemp /tmp/jailfs-tkq.XXXXXX)
kq_rdy=$(mktemp /tmp/jailfs-tkqr.XXXXXX)
"${JFTEST}" wait kqueue "${root}/tr/jail.events" 5 >"${kq_out}" 2>"${kq_rdy}" &
kq_pid=$!
tries=0
while [ "${tries}" -lt 50 ] && [ ! -s "${kq_rdy}" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
kill "${tr_pid}" 2>/dev/null || true
wait "${tr_pid}" 2>/dev/null || true
tries=0
while [ "${tries}" -lt 50 ] && [ -e "${root}/tr" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_absent "${root}/tr"
expect_absent "${other}/tr"
wait "${kq_pid}" || fail "transient kqueue waiter failed"
case "$(cat "${kq_out}")" in
write|delete) ;;
*) fail "transient kqueue event: got '$(cat "${kq_out}")'" ;;
esac
rm -f "${kq_out}" "${kq_rdy}"
unmount_checked "${other}"

# Transient cascade: parent and child both transient -> both auto-evict.
mkdir "${root}/tp"
printf 'transient = 1\n' > "${root}/tp/jail.conf"
mkdir "${root}/tp/tc"
printf 'transient = 1\n' > "${root}/tp/tc/jail.conf"
sh -c 'echo "$$" > "'"${root}"'/tp/tc/jail.pids"'
tries=0
while [ "${tries}" -lt 50 ] && [ -e "${root}/tp" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_absent "${root}/tp/tc"
expect_absent "${root}/tp"

# Transient node pinned by subtree mount evicts once unmounted.
mkdir "${root}/tp2"
printf 'transient = 1\n' > "${root}/tp2/jail.conf"
mount -t jailfs /tp2 "${submnt}"
sh -c 'echo "$$" > "'"${root}"'/tp2/jail.pids"'
sleep 0.1
expect_exists "${root}/tp2"
unmount_checked "${submnt}"
expect_absent "${root}/tp2"

echo "--- 6c. jail.capability and security-boundary migration"
expect_error "jail.capability on root" "Operation not supported" \
    touch "${root}/jail.capability"
mkdir "${root}/cap"
expect_absent "${root}/cap/jail.capability"
printf '# deny net\nnonet\n' > "${root}/cap/jail.capability"
expect_eq "cap nonet read" "$(cat "${root}/cap/jail.capability")" "nonet"
printf 'noexec_suid\n' >> "${root}/cap/jail.capability"
expect_eq "cap append read" "$(cat "${root}/cap/jail.capability")" \
    "nonet
noexec_suid"
expect_error "cap unknown name" "Invalid argument" \
    "${JFTEST}" write "${root}/cap/jail.capability" "not_a_real_cap"
rm "${root}/cap/jail.capability"
expect_absent "${root}/cap/jail.capability"

# nonet blocks AF_INET for root and non-root, keeps AF_LOCAL, does not jail.
printf 'nonet\n' > "${root}/cap/jail.capability"
"${JFTEST}" socket inet || fail "host AF_INET socket unexpectedly failed"
expect_error "nonet blocks AF_INET" "Operation not permitted" \
    "${JFTEST}" enter "${root}/cap/jail.pids" "${JFTEST}" socket inet
"${JFTEST}" enter "${root}/cap/jail.pids" "${JFTEST}" socket local ||
    fail "nonet unexpectedly blocked AF_LOCAL"
expect_eq "nonet keeps jailed=0" \
    "$("${JFTEST}" enter "${root}/cap/jail.pids" /sbin/sysctl -n jail.jailed)" \
    "0"
expect_error "nonet blocks AF_INET for nobody" "Operation not permitted" \
    "${JFTEST}" enter-as 65534 65534 "${root}/cap/jail.pids" "${JFTEST}" socket inet

# Immediate noexec enforcement (no implicit exec exemption) + nested narrowing.
mkdir "${root}/cap/sub"
expect_absent "${root}/cap/sub/jail.capability"
expect_error "inherited nonet blocks AF_INET" "Operation not permitted" \
    "${JFTEST}" enter "${root}/cap/sub/jail.pids" "${JFTEST}" socket inet
mkdir "${root}/cap/strict"
printf 'noexec\n' > "${root}/cap/strict/jail.capability"
expect_error "noexec blocks immediate exec" "Permission denied" \
    "${JFTEST}" enter "${root}/cap/strict/jail.pids" /bin/echo hi

# 1) External forced migration of a 2-LWP process across capability boundaries:
#    / -> /cap (nonet) -> / -> /cap_alt (noexec)
mkdir "${root}/cap_alt"
printf 'noexec\n' > "${root}/cap_alt/jail.capability"
child_pidfile=$(mktemp /tmp/jfchild.XXXXXX)
start_probe 2 none
probe_cmd "host main inet" "inet" "ok"
probe_cmd "host worker inet" "w-inet" "ok"
probe_cmd "host worker fork-inet" "w-fork-inet" "ok"
probe_cmd "host fork-child" "fork-child ${child_pidfile}" "ok"
child_pid=$(cat "${child_pidfile}")
expect_member "${root}" "${child_pid}"

"${JFTEST}" write "${root}/cap/jail.pids" "${pw_pid}" ||
    fail "root forced push into cap failed"
expect_member "${root}/cap" "${pw_pid}"
expect_not_member "${root}" "${pw_pid}"
expect_member "${root}" "${child_pid}"
expect_not_member "${root}/cap" "${child_pid}"

probe_cmd "cap main inet blocked" "inet" "err 1"
probe_cmd "cap worker inet blocked" "w-inet" "err 1"
probe_cmd "cap worker fork-inet blocked" "w-fork-inet" "err 1"
probe_cmd "cap main local allowed" "local" "ok"

# 2) Forced migration /cap (nonet) -> / restores AF_INET on both LWPs.
"${JFTEST}" write "${root}/jail.pids" "${pw_pid}" ||
    fail "root forced pull out of cap to root failed"
expect_member "${root}" "${pw_pid}"
expect_not_member "${root}/cap" "${pw_pid}"
probe_cmd "root restored main inet" "inet" "ok"
probe_cmd "root restored worker inet" "w-inet" "ok"
probe_cmd "root restored worker fork-inet" "w-fork-inet" "ok"

# 3) Forced migration /cap (nonet) -> /cap_alt (noexec) switches caps.
"${JFTEST}" write "${root}/cap/jail.pids" "${pw_pid}"
probe_cmd "re-entered cap blocks inet" "inet" "err 1"
"${JFTEST}" write "${root}/cap_alt/jail.pids" "${pw_pid}" ||
    fail "root switch /cap -> /cap_alt failed"
expect_member "${root}/cap_alt" "${pw_pid}"
expect_not_member "${root}/cap" "${pw_pid}"
probe_cmd "cap_alt restores main inet" "inet" "ok"
probe_cmd "cap_alt restores worker inet" "w-inet" "ok"
probe_cmd "cap_alt enforces noexec" "fork-exec" "err 13"
stop_probe
kill "${child_pid}" 2>/dev/null || true
rm -f "${child_pidfile}"
wait_populated "${root}/cap" 0
wait_populated "${root}/cap_alt" 0

# 4) Process-own syscap_set(SYSCAP_NONET) is preserved across jailns moves.
start_probe 1 nonet
probe_cmd "self nonet blocks inet in root" "inet" "err 1"
"${JFTEST}" write "${root}/cap_alt/jail.pids" "${pw_pid}"
probe_cmd "self nonet preserved in cap_alt" "inet" "err 1"
probe_cmd "cap_alt adds noexec over self nonet" "fork-exec" "err 13"
"${JFTEST}" write "${root}/jail.pids" "${pw_pid}"
probe_cmd "self nonet preserved after return to root" "inet" "err 1"
stop_probe
wait_populated "${root}/cap_alt" 0

# 5) Delegated non-root migration between A (nonet) and B (unrestricted).
mkdir "${root}/del_a" "${root}/del_b"
printf 'nonet\n' > "${root}/del_a/jail.capability"
chown 65534:65534 "${root}/del_a/jail.pids" "${root}/del_b/jail.pids"
"${JFTEST}" enter-as 65534 65534 "${root}/del_a/jail.pids" /bin/sh -e -c "
	if '${JFTEST}' socket inet 2>/dev/null; then
		echo 'unexpected inet success in del_a' >&2
		exit 1
	fi
	echo 0 > '${root}/del_b/jail.pids'
	'${JFTEST}' socket inet
	echo 0 > '${root}/del_a/jail.pids'
	if '${JFTEST}' socket inet 2>/dev/null; then
		echo 'unexpected inet success back in del_a' >&2
		exit 1
	fi
	if '${JFTEST}' write '${root}/jail.pids' 0 2>/dev/null; then
		echo 'unexpected escape to root by nobody' >&2
		exit 1
	fi
" || fail "delegated migration between del_a and del_b failed"
wait_populated "${root}/del_a" 0
wait_populated "${root}/del_b" 0
rmdir "${root}/del_b" "${root}/del_a" "${root}/cap_alt"
rmdir "${root}/cap/sub" "${root}/cap/strict" "${root}/cap"

echo "--- 6d. jail.visibility path sandboxing"
expect_error "jail.visibility on root" "Operation not supported" \
    touch "${root}/jail.visibility"
mkdir "${root}/vis"
expect_absent "${root}/vis/jail.visibility"
printf '# normalize + last wins\n//tmp///x/ r\n/tmp/x rwc\n' \
    > "${root}/vis/jail.visibility"
expect_eq "vis normalized read" "$(cat "${root}/vis/jail.visibility")" \
    "/tmp/x rwc"
expect_error "vis relative path" "Invalid argument" \
    "${JFTEST}" write "${root}/vis/jail.visibility" "tmp/x r"
expect_error "vis dotdot path" "Invalid argument" \
    "${JFTEST}" write "${root}/vis/jail.visibility" "/tmp/../etc r"
expect_error "vis bad perms" "Invalid argument" \
    "${JFTEST}" write "${root}/vis/jail.visibility" "/tmp rxz"
rm "${root}/vis/jail.visibility"
expect_absent "${root}/vis/jail.visibility"

# Empty jail.visibility exposes nothing (exec fails with ENOENT).
mkdir "${root}/vis_empty"
touch "${root}/vis_empty/jail.visibility"
expect_error "empty visibility denies exec" "No such file or directory" \
    "${JFTEST}" enter "${root}/vis_empty/jail.pids" /bin/echo hi
rmdir "${root}/vis_empty"

# Build test sandbox workspace.
vws=$(mktemp -d /tmp/jvis.XXXXXX)
chmod 0755 "${vws}"
mkdir "${vws}/ro" "${vws}/rw" "${vws}/work" "${vws}/work/locked" "${vws}/priv"
printf 'hello\n' > "${vws}/ro/file"
printf 'init\n' > "${vws}/rw/existing"
printf 'locked\n' > "${vws}/work/locked/f"
printf 'secret\n' > "${vws}/priv/secret"
chmod 0700 "${vws}/priv"
ln -s /etc/passwd "${vws}/link_to_etc"
cp /bin/echo "${vws}/work/myecho"
chmod 0755 "${vws}/work/myecho"

cat > "${root}/vis/jail.visibility" <<EOF
/bin rx
/usr rx
/lib rx
/libexec rx
/root rx
${vws}/ro r
${vws}/rw rw
${vws}/work rwc
${vws}/work/locked r
${vws}/link_to_etc r
EOF

# Unexposed paths return ENOENT (including .., /, and escaping symlinks).
expect_error "vis hides /etc/passwd" "No such file or directory" \
    "${JFTEST}" enter "${root}/vis/jail.pids" /bin/cat /etc/passwd
expect_error "vis hides /" "No such file or directory" \
    "${JFTEST}" enter "${root}/vis/jail.pids" /bin/ls /
expect_error "vis hides trailing slash on hidden file" \
    "No such file or directory" \
    "${JFTEST}" enter "${root}/vis/jail.pids" /bin/cat /etc/passwd/
expect_error "vis denies chdir without x" "Permission denied" \
    "${JFTEST}" enter "${root}/vis/jail.pids" /bin/sh -c "cd '${vws}/ro'"
expect_error "vis denies chroot while active" "Operation not permitted" \
    "${JFTEST}" enter "${root}/vis/jail.pids" /usr/sbin/chroot /bin /bin/echo hi
expect_error "vis blocks dotdot escape" "No such file or directory" \
    "${JFTEST}" enter "${root}/vis/jail.pids" /bin/cat \
    "${vws}/work/../../../etc/passwd"
expect_error "vis blocks symlink escape" "No such file or directory" \
    "${JFTEST}" enter "${root}/vis/jail.pids" /bin/cat "${vws}/link_to_etc"
expect_eq "vis allows readlink on exposed symlink" \
    "$("${JFTEST}" enter "${root}/vis/jail.pids" /usr/bin/readlink "${vws}/link_to_etc")" \
    "/etc/passwd"

# Unexposed 0700 dir for nobody must return ENOENT (not EACCES).
expect_error "vis hides unexposed 0700 dir as ENOENT" \
    "No such file or directory" \
    "${JFTEST}" enter-as 65534 65534 "${root}/vis/jail.pids" /bin/cat "${vws}/priv/secret"

# Exposed paths enforce r / w / x / c with EACCES when missing perms.
expect_eq "vis allows reading ro/file" \
    "$("${JFTEST}" enter "${root}/vis/jail.pids" /bin/cat "${vws}/ro/file")" \
    "hello"
expect_error "vis denies write on r" "Permission denied" \
    "${JFTEST}" enter "${root}/vis/jail.pids" "${JFTEST}" write \
    "${vws}/ro/file" "nope"
expect_error "vis denies chmod on r" "Permission denied" \
    "${JFTEST}" enter "${root}/vis/jail.pids" /bin/chmod 0600 "${vws}/ro/file"
"${JFTEST}" enter "${root}/vis/jail.pids" "${JFTEST}" write \
    "${vws}/rw/existing" "updated" || fail "vis write to existing rw failed"
expect_eq "vis updated rw/existing" "$(cat "${vws}/rw/existing")" "updated"
expect_error "vis denies create without c" "Permission denied" \
    "${JFTEST}" enter "${root}/vis/jail.pids" /usr/bin/touch "${vws}/rw/new"
"${JFTEST}" enter "${root}/vis/jail.pids" /bin/sh -c \
    "echo ok > '${vws}/work/a' && mv '${vws}/work/a' '${vws}/work/b' && rm '${vws}/work/b'" ||
    fail "vis rwc create/rename/unlink failed"
expect_error "vis denies exec without x" "Permission denied" \
    "${JFTEST}" enter "${root}/vis/jail.pids" "${vws}/work/myecho" hi
expect_error "vis longest-prefix denies write on work/locked" \
    "Permission denied" \
    "${JFTEST}" enter "${root}/vis/jail.pids" "${JFTEST}" write \
    "${vws}/work/locked/f" "nope"

# Nested transient child: intersection narrows work to r and cannot expand /etc.
mkdir "${root}/vis/inv"
printf 'transient = 1\n' > "${root}/vis/inv/jail.conf"
cat > "${root}/vis/inv/jail.visibility" <<EOF
/bin rx
/usr rx
/lib rx
/libexec rx
/root rx
${vws}/work r
/etc r
EOF
expect_error "child vis cannot relax ancestor /etc" \
    "No such file or directory" \
    "${JFTEST}" enter "${root}/vis/inv/jail.pids" /bin/cat /etc/passwd
tries=0
while [ "${tries}" -lt 50 ] && [ -e "${root}/vis/inv" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_absent "${root}/vis/inv"

mkdir "${root}/vis/inv2"
printf 'transient = 1\n' > "${root}/vis/inv2/jail.conf"
cat > "${root}/vis/inv2/jail.visibility" <<EOF
/bin rx
/usr rx
/lib rx
/libexec rx
/root rx
${vws}/work r
EOF
expect_error "child vis narrows work to read-only" "Permission denied" \
    "${JFTEST}" enter "${root}/vis/inv2/jail.pids" /usr/bin/touch \
    "${vws}/work/narrow_fail"
tries=0
while [ "${tries}" -lt 50 ] && [ -e "${root}/vis/inv2" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_absent "${root}/vis/inv2"

# External forced push of 2-LWP process into /vis and pull back to /.
start_probe 2 none
probe_cmd "host main read /etc/passwd" "read /etc/passwd" "ok"
probe_cmd "host worker read /etc/passwd" "w-read /etc/passwd" "ok"
probe_cmd "host main read ro/file" "read ${vws}/ro/file" "ok"
probe_cmd "host worker read ro/file" "w-read ${vws}/ro/file" "ok"

"${JFTEST}" write "${root}/vis/jail.pids" "${pw_pid}" ||
    fail "root forced push into vis failed"
expect_member "${root}/vis" "${pw_pid}"
probe_cmd "vis hides /etc/passwd on main" "read /etc/passwd" "err 2"
probe_cmd "vis hides /etc/passwd on worker" "w-read /etc/passwd" "err 2"
probe_cmd "vis exposes ro/file on main" "read ${vws}/ro/file" "ok"
probe_cmd "vis exposes ro/file on worker" "w-read ${vws}/ro/file" "ok"

"${JFTEST}" write "${root}/jail.pids" "${pw_pid}" ||
    fail "root forced pull out of vis failed"
expect_member "${root}" "${pw_pid}"
probe_cmd "restored /etc/passwd on main" "read /etc/passwd" "ok"
probe_cmd "restored /etc/passwd on worker" "w-read /etc/passwd" "ok"
stop_probe
wait_populated "${root}/vis" 0

# rfork shared filedesc (fd_refcnt > 1) cannot migrate across differing visibility.
rf_fifo=$(mktemp -u /tmp/jfrf-in.XXXXXX)
rf_err=$(mktemp /tmp/jfrf-err.XXXXXX)
mkfifo "${rf_fifo}"
"${JFTEST}" rfork-hold <"${rf_fifo}" 2>"${rf_err}" &
rf_pid=$!
exec 4>"${rf_fifo}"
tries=0
while [ "${tries}" -lt 50 ] && ! grep -q '^ready ' "${rf_err}"; do
	sleep 0.05
	tries=$((tries + 1))
done
grep -q '^ready ' "${rf_err}" ||
    fail "rfork-hold failed to start: '$(cat "${rf_err}")'"
expect_error "rfork shared fd denied vis migration" "Device busy" \
    "${JFTEST}" write "${root}/vis/jail.pids" "${rf_pid}"
exec 4>&-
wait "${rf_pid}" 2>/dev/null || true
rm -f "${rf_fifo}" "${rf_err}"
wait_populated "${root}/vis" 0

rm -rf "${vws}"
rmdir "${root}/vis"

echo "--- 6e. jail.visibility rename & hardlink invariants"
vws2=$(mktemp -d /tmp/jvis2.XXXXXX)
chmod 0755 "${vws2}"
mkdir -p "${vws2}/rc_zone" "${vws2}/sub/secret" "${vws2}/evil" \
    "${vws2}/empty_dst" "${vws2}/free_dir"
printf 'ro\n' > "${vws2}/rc_zone/f"
printf 'sec\n' > "${vws2}/sub/secret/data"
printf 'rw\n' > "${vws2}/plain"
printf 'spoof\n' > "${vws2}/evil/secret"

mkdir "${root}/vis2"
cat > "${root}/vis2/jail.visibility" <<EOF
/bin rx
/usr rx
/lib rx
/libexec rx
/root rx
${vws2} rwc
${vws2}/rc_zone rc
${vws2}/sub/secret r
${vws2}/absent_dir/secret r
${vws2}/empty_dst/secret r
EOF

# Directory rename across/onto sub-rules must fail with EXDEV.
expect_error "vis blocks dir rename escaping sub-rule" "Cross-device link" \
    "${JFTEST}" enter "${root}/vis2/jail.pids" "${JFTEST}" rename \
    "${vws2}/sub" "${vws2}/sub2"
expect_error "vis blocks dir rename onto absent sub-rule prefix" \
    "Cross-device link" \
    "${JFTEST}" enter "${root}/vis2/jail.pids" "${JFTEST}" rename \
    "${vws2}/evil" "${vws2}/absent_dir"
expect_error "vis blocks dir rename onto empty sub-rule prefix" \
    "Cross-device link" \
    "${JFTEST}" enter "${root}/vis2/jail.pids" "${JFTEST}" rename \
    "${vws2}/evil" "${vws2}/empty_dst"

# File rename and hardlink across differing masks must fail with EXDEV.
expect_error "vis blocks file rename rc -> rwc" "Cross-device link" \
    "${JFTEST}" enter "${root}/vis2/jail.pids" "${JFTEST}" rename \
    "${vws2}/rc_zone/f" "${vws2}/f_esc"
expect_error "vis blocks file rename rwc -> rc" "Cross-device link" \
    "${JFTEST}" enter "${root}/vis2/jail.pids" "${JFTEST}" rename \
    "${vws2}/plain" "${vws2}/rc_zone/f2"
expect_error "vis blocks hardlink rc -> rwc" "Cross-device link" \
    "${JFTEST}" enter "${root}/vis2/jail.pids" "${JFTEST}" link \
    "${vws2}/rc_zone/f" "${vws2}/hl_esc"
expect_error "vis blocks hardlink rwc -> rc" "Cross-device link" \
    "${JFTEST}" enter "${root}/vis2/jail.pids" "${JFTEST}" link \
    "${vws2}/plain" "${vws2}/rc_zone/hl_alias"

# Authorized same-mask rename/link, same-name no-op, and clean dir rename work.
"${JFTEST}" enter "${root}/vis2/jail.pids" "${JFTEST}" rename \
    "${vws2}/sub" "${vws2}/sub" || fail "same-name dir rename no-op failed"
"${JFTEST}" enter "${root}/vis2/jail.pids" "${JFTEST}" rename \
    "${vws2}/plain" "${vws2}/plain2" || fail "same-mask file rename failed"
"${JFTEST}" enter "${root}/vis2/jail.pids" "${JFTEST}" link \
    "${vws2}/plain2" "${vws2}/plain_hl" || fail "same-mask hardlink failed"
"${JFTEST}" enter "${root}/vis2/jail.pids" "${JFTEST}" rename \
    "${vws2}/free_dir" "${vws2}/free_dir2" || fail "clean dir rename failed"

# Child-layer sub-rule blocks dir rename even though parent has no sub-rule.
mkdir "${root}/vis2/child"
printf 'transient = 1\n' > "${root}/vis2/child/jail.conf"
cat > "${root}/vis2/child/jail.visibility" <<EOF
/bin rx
/usr rx
/lib rx
/libexec rx
/root rx
${vws2} rwc
${vws2}/free_dir2/guard r
${vws2}/child_dst/guard r
EOF
expect_error "child sub-rule blocks dir rename out" "Cross-device link" \
    "${JFTEST}" enter "${root}/vis2/child/jail.pids" "${JFTEST}" rename \
    "${vws2}/free_dir2" "${vws2}/free_dir3"
tries=0
while [ "${tries}" -lt 50 ] && [ -e "${root}/vis2/child" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_absent "${root}/vis2/child"

mkdir "${root}/vis2/child2"
printf 'transient = 1\n' > "${root}/vis2/child2/jail.conf"
cat > "${root}/vis2/child2/jail.visibility" <<EOF
/bin rx
/usr rx
/lib rx
/libexec rx
/root rx
${vws2} rwc
${vws2}/child_dst/guard r
EOF
expect_error "child sub-rule blocks dir rename onto absent dst" \
    "Cross-device link" \
    "${JFTEST}" enter "${root}/vis2/child2/jail.pids" "${JFTEST}" rename \
    "${vws2}/evil" "${vws2}/child_dst"
tries=0
while [ "${tries}" -lt 50 ] && [ -e "${root}/vis2/child2" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_absent "${root}/vis2/child2"

rm -rf "${vws2}"
rmdir "${root}/vis2"

# Exercise nullfs backing-mount renlock serialization (sandboxed & unsandboxed).
vws_nb=$(mktemp -d /tmp/jvis_nb.XXXXXX)
vws_nm=$(mktemp -d /tmp/jvis_nm.XXXXXX)
chmod 0755 "${vws_nb}" "${vws_nm}"
mkdir -p "${vws_nb}/sub/secret" "${vws_nb}/rc" "${vws_nb}/free" "${vws_nb}/hostd"
printf 'x\n' > "${vws_nb}/rc/f"
printf 'y\n' > "${vws_nb}/p"
mount -t null "${vws_nb}" "${vws_nm}"
mkdir "${root}/vis_null"
cat > "${root}/vis_null/jail.visibility" <<EOF
/bin rx
/usr rx
/lib rx
/libexec rx
/root rx
${vws_nm} rwc
${vws_nm}/rc rc
${vws_nm}/sub/secret r
EOF
expect_error "nullfs vis blocks dir rename escaping sub-rule" \
    "Cross-device link" \
    "${JFTEST}" enter "${root}/vis_null/jail.pids" "${JFTEST}" rename \
    "${vws_nm}/sub" "${vws_nm}/sub2"
expect_error "nullfs vis blocks hardlink rc -> rwc" "Cross-device link" \
    "${JFTEST}" enter "${root}/vis_null/jail.pids" "${JFTEST}" link \
    "${vws_nm}/rc/f" "${vws_nm}/hl"
"${JFTEST}" enter "${root}/vis_null/jail.pids" "${JFTEST}" rename \
    "${vws_nm}/free" "${vws_nm}/free2" || fail "nullfs clean dir rename failed"
"${JFTEST}" rename "${vws_nm}/hostd" "${vws_nm}/hostd2" ||
    fail "nullfs unsandboxed dir rename failed"
unmount_checked "${vws_nm}"
rm -rf "${vws_nb}" "${vws_nm}"
rmdir "${root}/vis_null"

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
