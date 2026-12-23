#!/bin/sh
#
# jailfs Stage 1 regression test suite.
# Runs as root inside a guest kernel with jailfs and mount_jailfs installed.

set -eu

JFTEST_ORIG=${JFTEST:-/root/jftest}
JAILFS_MAN=${JAILFS_MAN:-/root/jailfs.5}
jftest_dir=$(mktemp -d /tmp/jftest-bin.XXXXXX)
chmod 0755 "${jftest_dir}"
JFTEST="${jftest_dir}/jftest"
cp "${JFTEST_ORIG}" "${JFTEST}"
chmod 0755 "${JFTEST}"
mountpoint=$(mktemp -d /tmp/jailfs.XXXXXX)
other=$(mktemp -d /tmp/jailfs.XXXXXX)
submnt=$(mktemp -d /tmp/jailfs.XXXXXX)
errfile=$(mktemp /tmp/jailfs-err.XXXXXX)
failures=0

is_mounted() {
	mount | grep -q " on $1 "
}

cleanup() {
	exec 3<&- 4<&- 5<&- 6<&- || true
	for dir in "${mountpoint}" "${other}"; do
		is_mounted "${dir}" || continue
		"${JFTEST}" write "${dir}/jail.pids" "$$" 2>/dev/null && break
	done
	for dir in "${inacc_dir:+${inacc_dir}/sub}" "${submnt}" "${other}" "${mountpoint}"; do
		[ -n "${dir}" ] || continue
		is_mounted "${dir}" && umount -f "${dir}" 2>/dev/null || true
	done
	[ -n "${inacc_dir:-}" ] && rm -rf "${inacc_dir}" 2>/dev/null || true
	[ -n "${sigio_dir:-}" ] && rm -rf "${sigio_dir}" 2>/dev/null || true
	if [ "${showall_saved:-0}" -eq 1 ]; then
		sysctl "security.ps_showallprocs=${orig_showall}" >/dev/null 2>&1 || true
	fi
	if [ "${showthreads_saved:-0}" -eq 1 ]; then
		sysctl "security.ps_showallthreads=${orig_showthreads}" >/dev/null 2>&1 || true
	fi
	if [ "${argsopen_saved:-0}" -eq 1 ]; then
		sysctl "kern.ps_argsopen=${orig_argsopen}" >/dev/null 2>&1 || true
	fi
	for jdir in "${jroot:-}" "${jroot2:-}"; do
		[ -n "${jdir}" ] || continue
		for sub in proc bin sbin usr lib libexec root; do
			is_mounted "${jdir}/${sub}" &&
			    umount -f "${jdir}/${sub}" 2>/dev/null || true
		done
		rm -rf "${jdir}" 2>/dev/null || true
	done
	[ -n "${codex_tmp:-}" ] && rm -rf "${codex_tmp}" 2>/dev/null || true
	[ -n "${init_tmp:-}" ] && rm -rf "${init_tmp}" 2>/dev/null || true
	for bg_pid in "${us_stream_pid:-}" "${us_dgram_pid:-}"; do
		[ -n "${bg_pid}" ] && kill "${bg_pid}" 2>/dev/null || true
	done
	[ -n "${sb_tmp:-}" ] && rm -rf "${sb_tmp}" 2>/dev/null || true
	[ -n "${sb_usr:-}" ] && rm -rf "${sb_usr}" 2>/dev/null || true
	if [ "${mounted_proc:-0}" -eq 1 ]; then
		is_mounted /proc && umount -f /proc 2>/dev/null || true
	fi
	if [ "${legacy_parent_saved:-0}" -eq 1 ]; then
		sysctl "kern.jailns.legacy_parent=${orig_legacy_parent}" \
		    >/dev/null 2>&1 || true
	fi
	if mount -t jailfs / "${mountpoint}" 2>/dev/null; then
		"${JFTEST}" write "${mountpoint}/jail.pids" "$$" 2>/dev/null || true
		for ns in a/b a/c a/z a b c del/sub del d e svc/w svc x y z \
		    ${created_leg_parents:-}; do
			[ -d "${mountpoint}/${ns}" ] &&
			    rmdir "${mountpoint}/${ns}" 2>/dev/null || true
		done
		umount "${mountpoint}" 2>/dev/null || true
	fi
	rmdir "${mountpoint}" "${other}" "${submnt}" 2>/dev/null || true
	[ -n "${jftest_dir:-}" ] && rm -rf "${jftest_dir}" 2>/dev/null || true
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

wait_file_nonempty() {
	wf_tries=0
	while [ "${wf_tries}" -lt 80 ] && [ ! -s "$1" ]; do
		sleep 0.05
		wf_tries=$((wf_tries + 1))
	done
	[ -s "$1" ] || fail "timeout waiting for $1"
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
	exec 5>&- 6<&- || true
	wait "${pw_pid}" 2>/dev/null || true
	rm -f "${pw_in}" "${pw_out}" "${pw_err}"
}

initial_ns=$(malloc_count_init jailns)
unmounted_views=$(malloc_count_init jailfs)
initial_pr=$(malloc_count_init prison)
initial_reaper=$(malloc_count_init reaper)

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

# The source must not look like a path: mount(8) and umount(8) search it for
# mount points as well.
expect_eq "root view source" \
    "$(mount -p | awk -v mp="${other}" '$2 == mp { print $1 }')" "jailfs"
expect_eq "sub view source" \
    "$(mount -p | awk -v mp="${submnt}" '$2 == mp { print $1 }')" "jailfs:/a"
unmount_checked "${submnt}"
mount -t jailfs jailfs:/a "${submnt}"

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
	mkdir '${submnt}/sub/leaf' '${submnt}/sub2'
	sleep 30 &
	p=\$!
	'${JFTEST}' write '${submnt}/sub/jail.pids' \"\$p\"
	grep -qx \"\$p\" '${submnt}/sub/jail.pids'
	'${JFTEST}' write '${submnt}/sub/leaf/jail.pids' \"\$p\"
	grep -qx \"\$p\" '${submnt}/sub/leaf/jail.pids'
	if '${JFTEST}' write '${submnt}/sub/jail.pids' \"\$p\" 2>/dev/null; then
		echo 'unexpected upward move leaf -> sub' >&2
		exit 1
	fi
	if '${JFTEST}' write '${submnt}/sub2/jail.pids' \"\$p\" 2>/dev/null; then
		echo 'unexpected sibling move leaf -> sub2' >&2
		exit 1
	fi
	'${JFTEST}' write '${submnt}/sub/leaf/jail.kill' 1
	wait \"\$p\" 2>/dev/null || true
	echo 0 > '${submnt}/sub/jail.pids'
	grep -qx \$\$ '${submnt}/sub/jail.pids'
	if '${JFTEST}' write '${submnt}/jail.pids' 0 2>/dev/null; then
		echo 'unexpected self upward move sub -> a' >&2
		exit 1
	fi
" || fail "delegated outward orbit migration failed"
expect_error "nobody migrate out to unowned root ns denied" \
    "Permission denied" \
    "${JFTEST}" enter-as 65534 65534 "${root}/a/jail.pids" \
    "${JFTEST}" write "${root}/jail.pids" 0
wait_populated "${root}/a/sub/leaf" 0
wait_populated "${root}/a/sub" 0
wait_populated "${root}/a" 0
su -m nobody -c "rmdir '${submnt}/sub/leaf' '${submnt}/sub2'"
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

echo "--- 5. always close-to-commit and concentric outward jail.pids"
mkdir "${root}/a/b/c" "${root}/a/sib"
sleep 60 &
worker=$!

"${JFTEST}" split-commit "${root}/a/jail.pids" "${worker}" "${root}/a/jail.pids"
expect_member "${root}/a" "${worker}"
expect_eq "a events populated" "$(cat "${root}/a/jail.events")" "populated 1"

"${JFTEST}" append "${root}/a/b/jail.pids" "${worker}
"
expect_member "${root}/a/b" "${worker}"
expect_not_member "${root}/a" "${worker}"
expect_eq "a/b events populated" "$(cat "${root}/a/b/jail.events")" "populated 1"
expect_eq "a ancestor events populated" "$(cat "${root}/a/jail.events")" "populated 1"

# Concentric orbit invariants: no upward, sibling, out-of-subtree, shared-zero,
# or delayed-close migration via jail.pids (even as root).
expect_error "root upward move a/b -> a denied" "Operation not permitted" \
    "${JFTEST}" write "${root}/a/jail.pids" "${worker}"
expect_error "root upward move a/b -> root denied" "Operation not permitted" \
    "${JFTEST}" write "${root}/jail.pids" "${worker}"
expect_error "root sibling move a/b -> a/sib denied" "Operation not permitted" \
    "${JFTEST}" write "${root}/a/sib/jail.pids" "${worker}"
expect_error "out-of-subtree supervisor denied" "Operation not permitted" \
    "${JFTEST}" enter "${root}/a/sib/jail.pids" \
    "${JFTEST}" write "${root}/a/b/c/jail.pids" "${worker}"
expect_error "shared-zero across two processes denied" \
    "Operation not permitted" \
    "${JFTEST}" shared-zero "${root}/a/jail.pids"
expect_error "delayed-close from narrower orbit denied" \
    "Operation not permitted" \
    "${JFTEST}" delayed-close "${root}/a/b/c/jail.pids" "${worker}" \
    "${root}/a/sib/jail.pids"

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

"${JFTEST}" read-reload "${root}/a/b/c/jail.pids" "${worker}" "${root}/a/b/c/jail.pids"
expect_member "${root}/a/b/c" "${worker}"

# Normal unmount succeeds immediately even while processes live inside the ns.
mount -t jailfs /a "${submnt}"
unmount_checked "${submnt}"
kill -0 "${worker}" || fail "worker affected by unmounting a view"
expect_member "${root}/a/b/c" "${worker}"

# Forced unmount must revoke an open dirty fd instead of committing on close.
mkdir "${root}/a/b/c/d"
mount -t jailfs /a "${submnt}"
hold_fifo=$(mktemp -u /tmp/jailfs-fifo.XXXXXX)
mkfifo "${hold_fifo}"
hold_err=$(mktemp /tmp/jailfs-herr.XXXXXX)
"${JFTEST}" write-hold "${submnt}/b/c/d/jail.pids" "${worker}" <"${hold_fifo}" 2>"${hold_err}" &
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
expect_not_member "${root}/a/b/c/d" "${worker}"
expect_member "${root}/a/b/c" "${worker}"
rm -f "${hold_fifo}" "${hold_err}"

kill "${worker}" 2>/dev/null || true
wait "${worker}" 2>/dev/null || true
wait_populated "${root}/a/b/c" 0
wait_populated "${root}/a/b" 0
wait_populated "${root}/a" 0
rmdir "${root}/a/b/c/d" "${root}/a/b/c" "${root}/a/sib"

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

echo "--- 6c. jail.capability and volunteer jail.exec boundary entry"
expect_error "jail.capability on root" "Operation not supported" \
    touch "${root}/jail.capability"
expect_error "jail.exec cannot be touched on plain node" \
    "Operation not supported" touch "${root}/jail.exec"
mount -t jailfs / "${other}"
mkdir "${root}/cap"
expect_absent "${root}/cap/jail.capability"
expect_absent "${root}/cap/jail.exec"
expect_error "touch jail.exec on plain child" "Operation not supported" \
    touch "${root}/cap/jail.exec"
touch "${root}/cap/jail.capability"
expect_absent "${root}/cap/jail.exec"
printf '# deny net\nnonet\n' > "${root}/cap/jail.capability"
expect_exists "${root}/cap/jail.exec"
expect_exists "${other}/cap/jail.exec"
expect_eq "cap listing with jail.exec" "$(listing "${root}/cap")" \
    "jail.capability jail.events jail.exec jail.kill jail.pids"
expect_error "rm jail.exec unsupported" "Operation not supported" \
    rm "${root}/cap/jail.exec"
expect_eq "cap nonet read" "$(cat "${root}/cap/jail.capability")" "nonet"
printf 'noexec_suid\n' >> "${root}/cap/jail.capability"
expect_eq "cap append read" "$(cat "${root}/cap/jail.capability")" \
    "nonet
noexec_suid"
expect_error "cap unknown name" "Invalid argument" \
    "${JFTEST}" write "${root}/cap/jail.capability" "not_a_real_cap"
printf '\n' > "${root}/cap/jail.capability"
expect_absent "${root}/cap/jail.exec"
expect_absent "${other}/cap/jail.exec"
printf 'nonet\n' > "${root}/cap/jail.capability"
expect_exists "${root}/cap/jail.exec"
rm "${root}/cap/jail.capability"
expect_absent "${root}/cap/jail.capability"
expect_absent "${root}/cap/jail.exec"
expect_absent "${other}/cap/jail.exec"
unmount_checked "${other}"

# nonet boundary: jail.pids denied (EPERM), jail.exec enters cleanly.
printf 'nonet\n' > "${root}/cap/jail.capability"
expect_error "jail.pids cannot cross cap boundary" "Operation not permitted" \
    "${JFTEST}" enter "${root}/cap/jail.pids" "${JFTEST}" socket inet
"${JFTEST}" socket inet || fail "host AF_INET socket unexpectedly failed"
expect_error "nonet blocks AF_INET via jail.exec" "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/cap/jail.exec" "${JFTEST}" socket inet
"${JFTEST}" exec-enter "${root}/cap/jail.exec" "${JFTEST}" socket local ||
    fail "nonet unexpectedly blocked AF_LOCAL"
expect_eq "nonet keeps jailed=0" \
    "$("${JFTEST}" exec-enter "${root}/cap/jail.exec" /sbin/sysctl -n jail.jailed)" \
    "0"
expect_error "nonet blocks AF_INET for nobody" "Operation not permitted" \
    "${JFTEST}" exec-enter-as 65534 65534 "${root}/cap/jail.exec" \
    "${JFTEST}" socket inet

# Plain child under cap inherits nonet without exposing jail.exec; members of
# cap can move outward into cap/sub via jail.pids, while host processes cannot.
mkdir "${root}/cap/sub"
expect_absent "${root}/cap/sub/jail.capability"
expect_absent "${root}/cap/sub/jail.exec"
expect_error "host jail.pids into cap/sub denied" "Operation not permitted" \
    "${JFTEST}" enter "${root}/cap/sub/jail.pids" "${JFTEST}" socket inet
"${JFTEST}" exec-enter "${root}/cap/jail.exec" /bin/sh -e -c "
	echo 0 > '${root}/cap/sub/jail.pids'
	grep -qx \$\$ '${root}/cap/sub/jail.pids'
	if '${JFTEST}' socket inet 2>/dev/null; then
		echo 'unexpected inet in cap/sub' >&2
		exit 1
	fi
" || fail "same-env outward jail.pids inside cap failed"
wait_populated "${root}/cap/sub" 0

# noexec boundary: launching execve succeeds, subsequent execve fails EACCES.
mkdir "${root}/cap/strict"
printf 'noexec\n' > "${root}/cap/strict/jail.capability"
expect_exists "${root}/cap/strict/jail.exec"
expect_error "jail.pids into strict denied" "Operation not permitted" \
    "${JFTEST}" enter "${root}/cap/strict/jail.pids" /bin/echo hi
noexec_out=$(mktemp /tmp/jf-noexec.XXXXXX)
if "${JFTEST}" exec-enter "${root}/cap/strict/jail.exec" \
    "${JFTEST}" try-exec /usr/bin/true >"${noexec_out}" 2>"${errfile}"; then
	fail "noexec second exec unexpectedly succeeded"
elif ! grep -q "Permission denied" "${errfile}"; then
	fail "noexec second exec expected Permission denied, got '$(cat "${errfile}")'"
fi
expect_eq "noexec launching exec ran" "$(cat "${noexec_out}")" "entered-noexec"
rm -f "${noexec_out}"

# Volunteer switch semantics: read 0|1, unique target replace, 0 on other is
# no-op, arming does not seal, fork does not inherit, failed exec preserves 1,
# passed dirty fd fails EPERM, shell workflow works, self-caps preserved.
mkdir "${root}/cap_alt"
printf 'noexec\n' > "${root}/cap_alt/jail.capability"
sh -e -c "
	read v < '${root}/cap/jail.exec' && [ \"\$v\" = '0' ]
	echo 1 > '${root}/cap/jail.exec'
	read v < '${root}/cap/jail.exec' && [ \"\$v\" = '1' ]
	[ \"\$(cat '${root}/cap/jail.exec')\" = '0' ]
	read v < '${root}/cap_alt/jail.exec' && [ \"\$v\" = '0' ]
	echo 1 > '${root}/cap_alt/jail.exec'
	read v < '${root}/cap/jail.exec' && [ \"\$v\" = '0' ]
	read v < '${root}/cap_alt/jail.exec' && [ \"\$v\" = '1' ]
	echo 0 > '${root}/cap/jail.exec'
	read v < '${root}/cap_alt/jail.exec' && [ \"\$v\" = '1' ]
	echo 0 > '${root}/cap_alt/jail.exec'
	read v < '${root}/cap_alt/jail.exec' && [ \"\$v\" = '0' ]
" || fail "jail.exec toggle/replace/no-op semantics failed"
# Arming and disarming cap_alt must NOT have sealed it.
printf 'noexec\n' > "${root}/cap_alt/jail.capability" ||
    fail "arming jail.exec prematurely sealed cap_alt"
expect_eq "exec-fail-keep preserves target and clears after success" \
    "$("${JFTEST}" exec-fail-keep "${root}/cap/jail.exec" \
    /nonexistent/bin/nope /bin/cat "${root}/cap/jail.exec")" "0"
"${JFTEST}" exec-passed-fd "${root}/cap/jail.exec" ||
    fail "exec-passed-fd did not reject cross-process close with EPERM"
expect_error "shell echo 1 > jail.exec && exec enforces nonet" \
    "Operation not permitted" \
    sh -c "echo 1 > '${root}/cap/jail.exec' && exec '${JFTEST}' socket inet"
expect_error "inside cap arming sibling cap_alt denied" \
    "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/cap/jail.exec" \
    "${JFTEST}" write "${root}/cap_alt/jail.exec" "1"
expect_error "self nonet preserved across jail.exec into cap_alt" \
    "Operation not permitted" \
    "${JFTEST}" exec-self-nonet "${root}/cap_alt/jail.exec" \
    "${JFTEST}" socket inet
mkdir "${root}/cap_disarm"
printf 'nonet\n' > "${root}/cap_disarm/jail.capability"
sh -e -c "
	exec 3>'${root}/cap_disarm/jail.exec'
	echo 1 > '${root}/cap_disarm/jail.exec'
	rm '${root}/cap_disarm/jail.capability'
	echo 0 >&3
	exec 3>&-
	exec /usr/bin/true
" || fail "open jail.exec fd disarm after boundary removal failed"
rmdir "${root}/cap_disarm"
wait_populated "${root}/cap_alt" 0

# Unprivileged volunteer jail.exec + OpenBSD-style SUID suppression.
suid_bin=$(mktemp /tmp/jf-suid.XXXXXX)
cp "${JFTEST}" "${suid_bin}"
chown 0:0 "${suid_bin}"
chmod 4755 "${suid_bin}"
expect_eq "host suid binary elevates nobody to euid 0" \
    "$(su -m nobody -c "'${suid_bin}' suid-check")" \
    "euid=0 ruid=65534 egid=65534 rgid=65534"
mkdir "${root}/cap_pub"
printf 'nonet\n' > "${root}/cap_pub/jail.capability"
chmod 0666 "${root}/cap_pub/jail.exec"
expect_eq "jail.exec suppresses suid for nobody entering sandbox" \
    "$(su -m nobody -c "echo 1 > '${root}/cap_pub/jail.exec' && exec '${suid_bin}' suid-check")" \
    "euid=65534 ruid=65534 egid=65534 rgid=65534"
expect_eq "already-sandboxed nobody has suid suppressed" \
    "$("${JFTEST}" exec-enter-as 65534 65534 "${root}/cap/jail.exec" \
    /bin/sh -c "'${suid_bin}' suid-check")" \
    "euid=65534 ruid=65534 egid=65534 rgid=65534"
rm -f "${suid_bin}"
wait_populated "${root}/cap_pub" 0
wait_populated "${root}/cap" 0

# 2-LWP outward same-env move via jail.pids (no boundary crossing).
mkdir "${root}/grp" "${root}/grp/leaf"
start_probe 2 none
probe_cmd "host main inet" "inet" "ok"
probe_cmd "host worker inet" "w-inet" "ok"
"${JFTEST}" write "${root}/grp/jail.pids" "${pw_pid}" ||
    fail "2-LWP outward move / -> /grp failed"
expect_member "${root}/grp" "${pw_pid}"
"${JFTEST}" write "${root}/grp/leaf/jail.pids" "${pw_pid}" ||
    fail "2-LWP outward move /grp -> /grp/leaf failed"
expect_member "${root}/grp/leaf" "${pw_pid}"
expect_error "2-LWP upward move /grp/leaf -> /grp denied" \
    "Operation not permitted" \
    "${JFTEST}" write "${root}/grp/jail.pids" "${pw_pid}"
probe_cmd "grp/leaf main inet" "inet" "ok"
probe_cmd "grp/leaf worker inet" "w-inet" "ok"
stop_probe
wait_populated "${root}/grp/leaf" 0
wait_populated "${root}/grp" 0
rmdir "${root}/grp/leaf" "${root}/grp" "${root}/cap_pub" "${root}/cap_alt"
rmdir "${root}/cap/sub" "${root}/cap/strict" "${root}/cap"

echo "--- 6d. jail.visibility path sandboxing"
expect_error "jail.visibility on root" "Operation not supported" \
    touch "${root}/jail.visibility"
mount -t jailfs / "${other}"
mkdir "${root}/vis"
expect_absent "${root}/vis/jail.visibility"
expect_absent "${root}/vis/jail.exec"
printf '# normalize + last wins\n//tmp///x/ r\n/tmp/x rwc\n' \
    > "${root}/vis/jail.visibility"
expect_exists "${root}/vis/jail.exec"
expect_exists "${other}/vis/jail.exec"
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
expect_absent "${root}/vis/jail.exec"
expect_absent "${other}/vis/jail.exec"
unmount_checked "${other}"

# Empty jail.visibility exposes nothing: exec fails ENOENT without mutating
# caller visibility or sealing vis_empty, and jail.pids is denied (EPERM).
mkdir "${root}/vis_empty"
touch "${root}/vis_empty/jail.visibility"
expect_exists "${root}/vis_empty/jail.exec"
expect_error "jail.pids cannot cross vis_empty" "Operation not permitted" \
    "${JFTEST}" enter "${root}/vis_empty/jail.pids" /bin/echo hi
expect_error "empty visibility denies exec via jail.exec" \
    "No such file or directory" \
    "${JFTEST}" exec-enter "${root}/vis_empty/jail.exec" /bin/echo hi
# Failed execve did not seal vis_empty, so jail.visibility can still be removed.
rm "${root}/vis_empty/jail.visibility"
expect_absent "${root}/vis_empty/jail.exec"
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
${jftest_dir} rx
${vws}/ro r
${vws}/rw rw
${vws}/work rwc
${vws}/work/locked r
${vws}/link_to_etc r
EOF

# Unexposed paths return ENOENT (including .., /, and escaping symlinks).
expect_error "vis hides /etc/passwd" "No such file or directory" \
    "${JFTEST}" exec-enter "${root}/vis/jail.exec" /bin/cat /etc/passwd
expect_error "vis hides /" "No such file or directory" \
    "${JFTEST}" exec-enter "${root}/vis/jail.exec" /bin/ls /
expect_error "vis hides trailing slash on hidden file" \
    "No such file or directory" \
    "${JFTEST}" exec-enter "${root}/vis/jail.exec" /bin/cat /etc/passwd/
expect_error "vis denies chdir without x" "Permission denied" \
    "${JFTEST}" exec-enter "${root}/vis/jail.exec" /bin/sh -c "cd '${vws}/ro'"
expect_error "vis denies chroot while active" "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/vis/jail.exec" /usr/sbin/chroot /bin /bin/echo hi
expect_error "vis blocks dotdot escape" "No such file or directory" \
    "${JFTEST}" exec-enter "${root}/vis/jail.exec" /bin/cat \
    "${vws}/work/../../../etc/passwd"
expect_error "vis blocks symlink escape" "No such file or directory" \
    "${JFTEST}" exec-enter "${root}/vis/jail.exec" /bin/cat "${vws}/link_to_etc"
expect_eq "vis allows readlink on exposed symlink" \
    "$("${JFTEST}" exec-enter "${root}/vis/jail.exec" /usr/bin/readlink "${vws}/link_to_etc")" \
    "/etc/passwd"

# Unexposed 0700 dir for nobody must return ENOENT (not EACCES).
expect_error "vis hides unexposed 0700 dir as ENOENT" \
    "No such file or directory" \
    "${JFTEST}" exec-enter-as 65534 65534 "${root}/vis/jail.exec" /bin/cat "${vws}/priv/secret"

# Exposed paths enforce r / w / x / c with EACCES when missing perms.
expect_eq "vis allows reading ro/file" \
    "$("${JFTEST}" exec-enter "${root}/vis/jail.exec" /bin/cat "${vws}/ro/file")" \
    "hello"
expect_error "vis denies write on r" "Permission denied" \
    "${JFTEST}" exec-enter "${root}/vis/jail.exec" "${JFTEST}" write \
    "${vws}/ro/file" "nope"
expect_error "vis denies chmod on r" "Permission denied" \
    "${JFTEST}" exec-enter "${root}/vis/jail.exec" /bin/chmod 0600 "${vws}/ro/file"
"${JFTEST}" exec-enter "${root}/vis/jail.exec" "${JFTEST}" write \
    "${vws}/rw/existing" "updated" || fail "vis write to existing rw failed"
expect_eq "vis updated rw/existing" "$(cat "${vws}/rw/existing")" "updated"
expect_error "vis denies create without c" "Permission denied" \
    "${JFTEST}" exec-enter "${root}/vis/jail.exec" /usr/bin/touch "${vws}/rw/new"
"${JFTEST}" exec-enter "${root}/vis/jail.exec" /bin/sh -c \
    "echo ok > '${vws}/work/a' && mv '${vws}/work/a' '${vws}/work/b' && rm '${vws}/work/b'" ||
    fail "vis rwc create/rename/unlink failed"
expect_error "vis denies exec without x" "Permission denied" \
    "${JFTEST}" exec-enter "${root}/vis/jail.exec" "${vws}/work/myecho" hi
expect_error "vis longest-prefix denies write on work/locked" \
    "Permission denied" \
    "${JFTEST}" exec-enter "${root}/vis/jail.exec" "${JFTEST}" write \
    "${vws}/work/locked/f" "nope"

# Nested transient child: intersection narrows work to r and cannot expand /etc.
mkdir "${root}/vis/inv"
printf 'transient = 1\n' > "${root}/vis/inv/jail.conf"
cat > "${root}/vis/inv/jail.visibility" <<EOF
/bin rx
/usr rx
/lib rx
/libexec rx
${jftest_dir} rx
${vws}/work r
/etc r
EOF
expect_error "child vis cannot relax ancestor /etc" \
    "No such file or directory" \
    "${JFTEST}" exec-enter "${root}/vis/inv/jail.exec" /bin/cat /etc/passwd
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
${jftest_dir} rx
${vws}/work r
EOF
expect_error "child vis narrows work to read-only" "Permission denied" \
    "${JFTEST}" exec-enter "${root}/vis/inv2/jail.exec" /usr/bin/touch \
    "${vws}/work/narrow_fail"
tries=0
while [ "${tries}" -lt 50 ] && [ -e "${root}/vis/inv2" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_absent "${root}/vis/inv2"

# jail.pids cannot cross into a visibility boundary (even as root).
sleep 60 &
vis_sleeper=$!
expect_error "root jail.pids into vis denied" "Operation not permitted" \
    "${JFTEST}" write "${root}/vis/jail.pids" "${vis_sleeper}"
kill "${vis_sleeper}" 2>/dev/null || true
wait "${vis_sleeper}" 2>/dev/null || true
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
${jftest_dir} rx
${vws2} rwc
${vws2}/rc_zone rc
${vws2}/sub/secret r
${vws2}/absent_dir/secret r
${vws2}/empty_dst/secret r
EOF

# Directory rename across/onto sub-rules must fail with EXDEV.
expect_error "vis blocks dir rename escaping sub-rule" "Cross-device link" \
    "${JFTEST}" exec-enter "${root}/vis2/jail.exec" "${JFTEST}" rename \
    "${vws2}/sub" "${vws2}/sub2"
expect_error "vis blocks dir rename onto absent sub-rule prefix" \
    "Cross-device link" \
    "${JFTEST}" exec-enter "${root}/vis2/jail.exec" "${JFTEST}" rename \
    "${vws2}/evil" "${vws2}/absent_dir"
expect_error "vis blocks dir rename onto empty sub-rule prefix" \
    "Cross-device link" \
    "${JFTEST}" exec-enter "${root}/vis2/jail.exec" "${JFTEST}" rename \
    "${vws2}/evil" "${vws2}/empty_dst"

# File rename and hardlink across differing masks must fail with EXDEV.
expect_error "vis blocks file rename rc -> rwc" "Cross-device link" \
    "${JFTEST}" exec-enter "${root}/vis2/jail.exec" "${JFTEST}" rename \
    "${vws2}/rc_zone/f" "${vws2}/f_esc"
expect_error "vis blocks file rename rwc -> rc" "Cross-device link" \
    "${JFTEST}" exec-enter "${root}/vis2/jail.exec" "${JFTEST}" rename \
    "${vws2}/plain" "${vws2}/rc_zone/f2"
expect_error "vis blocks hardlink rc -> rwc" "Cross-device link" \
    "${JFTEST}" exec-enter "${root}/vis2/jail.exec" "${JFTEST}" link \
    "${vws2}/rc_zone/f" "${vws2}/hl_esc"
expect_error "vis blocks hardlink rwc -> rc" "Cross-device link" \
    "${JFTEST}" exec-enter "${root}/vis2/jail.exec" "${JFTEST}" link \
    "${vws2}/plain" "${vws2}/rc_zone/hl_alias"

# Authorized same-mask rename/link, same-name no-op, and clean dir rename work.
"${JFTEST}" exec-enter "${root}/vis2/jail.exec" "${JFTEST}" rename \
    "${vws2}/sub" "${vws2}/sub" || fail "same-name dir rename no-op failed"
"${JFTEST}" exec-enter "${root}/vis2/jail.exec" "${JFTEST}" rename \
    "${vws2}/plain" "${vws2}/plain2" || fail "same-mask file rename failed"
"${JFTEST}" exec-enter "${root}/vis2/jail.exec" "${JFTEST}" link \
    "${vws2}/plain2" "${vws2}/plain_hl" || fail "same-mask hardlink failed"
"${JFTEST}" exec-enter "${root}/vis2/jail.exec" "${JFTEST}" rename \
    "${vws2}/free_dir" "${vws2}/free_dir2" || fail "clean dir rename failed"

# Child-layer sub-rule blocks dir rename even though parent has no sub-rule.
mkdir "${root}/vis2/child"
printf 'transient = 1\n' > "${root}/vis2/child/jail.conf"
cat > "${root}/vis2/child/jail.visibility" <<EOF
/bin rx
/usr rx
/lib rx
/libexec rx
${jftest_dir} rx
${vws2} rwc
${vws2}/free_dir2/guard r
${vws2}/child_dst/guard r
EOF
expect_error "child sub-rule blocks dir rename out" "Cross-device link" \
    "${JFTEST}" exec-enter "${root}/vis2/child/jail.exec" "${JFTEST}" rename \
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
${jftest_dir} rx
${vws2} rwc
${vws2}/child_dst/guard r
EOF
expect_error "child sub-rule blocks dir rename onto absent dst" \
    "Cross-device link" \
    "${JFTEST}" exec-enter "${root}/vis2/child2/jail.exec" "${JFTEST}" rename \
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
${jftest_dir} rx
${vws_nm} rwc
${vws_nm}/rc rc
${vws_nm}/sub/secret r
EOF
expect_error "nullfs vis blocks dir rename escaping sub-rule" \
    "Cross-device link" \
    "${JFTEST}" exec-enter "${root}/vis_null/jail.exec" "${JFTEST}" rename \
    "${vws_nm}/sub" "${vws_nm}/sub2"
expect_error "nullfs vis blocks hardlink rc -> rwc" "Cross-device link" \
    "${JFTEST}" exec-enter "${root}/vis_null/jail.exec" "${JFTEST}" link \
    "${vws_nm}/rc/f" "${vws_nm}/hl"
"${JFTEST}" exec-enter "${root}/vis_null/jail.exec" "${JFTEST}" rename \
    "${vws_nm}/free" "${vws_nm}/free2" || fail "nullfs clean dir rename failed"
"${JFTEST}" rename "${vws_nm}/hostd" "${vws_nm}/hostd2" ||
    fail "nullfs unsandboxed dir rename failed"
unmount_checked "${vws_nm}"
rm -rf "${vws_nb}" "${vws_nm}"
rmdir "${root}/vis_null"

echo "--- 6f. Stage 3A: jail.root, jail.conf, jail.id, and jail(2)/jexec"
setup_jroot() {
	sr_dir=$1
	sr_mark=$2
	mkdir -p "${sr_dir}/bin" "${sr_dir}/sbin" "${sr_dir}/usr" \
	    "${sr_dir}/lib" "${sr_dir}/libexec" "${sr_dir}/root" \
	    "${sr_dir}/tmp" "${sr_dir}/etc" "${sr_dir}/dev"
	chmod 1777 "${sr_dir}/tmp"
	for sub in bin sbin usr lib libexec root; do
		mount -t null -o ro "/${sub}" "${sr_dir}/${sub}"
	done
	cp "${JFTEST}" "${sr_dir}/jftest"
	chmod 0755 "${sr_dir}/jftest"
	printf '%s\n' "${sr_mark}" > "${sr_dir}/marker"
	printf '#!/bin/sh\ncat /marker\n' > "${sr_dir}/tmp/jscript"
	chmod 0755 "${sr_dir}/tmp/jscript"
}

teardown_jroot() {
	tr_dir=$1
	for sub in bin sbin usr lib libexec root; do
		unmount_checked "${tr_dir}/${sub}"
	done
	rm -rf "${tr_dir}"
}

jroot=$(mktemp -d /tmp/jroot1.XXXXXX)
jroot2=$(mktemp -d /tmp/jroot2.XXXXXX)
chmod 0755 "${jroot}" "${jroot2}"
setup_jroot "${jroot}" "in-jroot-1"
setup_jroot "${jroot2}" "in-jroot-2"

# Early JID lifecycle: touch -> write -> rewrite -> clear -> rm.
expect_error "jail.root on root" "Operation not supported" \
    touch "${root}/jail.root"
expect_error "jail.id on root" "Operation not supported" \
    touch "${root}/jail.id"
mount -t jailfs / "${other}"
mkdir "${root}/j1"
expect_error "touch jail.id denied" "Operation not supported" \
    touch "${root}/j1/jail.id"
chmod 0777 "${root}/j1"
expect_error "nobody touch jail.root denied" "Operation not permitted" \
    su -m nobody -c "touch '${root}/j1/jail.root'"
chmod 0755 "${root}/j1"
touch "${root}/j1/jail.root"
expect_exists "${root}/j1/jail.root"
expect_eq "empty jail.root read" "$(cat "${root}/j1/jail.root")" ""
expect_absent "${root}/j1/jail.id"
expect_absent "${root}/j1/jail.exec"
expect_error "seal empty jail.root via mkdir denied" "Invalid argument" \
    mkdir "${root}/j1/bad"
expect_error "seal empty jail.root via jail.pids denied" "Invalid argument" \
    "${JFTEST}" enter "${root}/j1/jail.pids" /usr/bin/true
expect_error "relative jail.root rejected" "Invalid argument" \
    "${JFTEST}" write "${root}/j1/jail.root" "tmp/nope"
expect_error "file jail.root rejected" "Not a directory" \
    "${JFTEST}" write "${root}/j1/jail.root" "${jroot}/marker"

printf '%s\n' "${jroot}" > "${root}/j1/jail.root"
expect_eq "jail.root read" "$(cat "${root}/j1/jail.root")" "${jroot}"
expect_exists "${root}/j1/jail.id"
expect_exists "${other}/j1/jail.id"
expect_exists "${root}/j1/jail.exec"
expect_exists "${other}/j1/jail.exec"
jid1=$(cat "${root}/j1/jail.id")
expect_error "rm jail.id unsupported" "Operation not supported" \
    rm "${root}/j1/jail.id"
expect_error "write jail.id denied" "Operation not permitted" \
    "${JFTEST}" write "${root}/j1/jail.id" "99"
jls | grep -q "^ *${jid1} .*j1 .*${jroot} " ||
    fail "jls missing early jid ${jid1}: $(jls)"
"${JFTEST}" jail-list-nul || fail "jail.list missing terminating NUL"

# Rewriting jail.root before seal keeps same JID and updates root.
printf '%s\n' "${jroot2}" > "${root}/j1/jail.root"
expect_eq "rewritten jail.root keeps jid" "$(cat "${root}/j1/jail.id")" "${jid1}"
jls | grep -q "^ *${jid1} .*j1 .*${jroot2} " ||
    fail "jls did not update rewritten root: $(jls)"

# Clearing jail.root before seal reclaims prison and hides jail.id/jail.exec.
printf '\n' > "${root}/j1/jail.root"
expect_absent "${root}/j1/jail.id"
expect_absent "${other}/j1/jail.id"
expect_absent "${root}/j1/jail.exec"
expect_absent "${other}/j1/jail.exec"
! jls | grep -q "^ *${jid1} " || fail "cleared jid ${jid1} still in jls"

# Removing jail.root before seal also reclaims prison.
printf '%s\n' "${jroot}" > "${root}/j1/jail.root"
jid1b=$(cat "${root}/j1/jail.id")
rm "${root}/j1/jail.root"
expect_absent "${root}/j1/jail.root"
expect_absent "${root}/j1/jail.id"
expect_absent "${root}/j1/jail.exec"
! jls | grep -q "^ *${jid1b} " || fail "removed jid ${jid1b} still in jls"
unmount_checked "${other}"

# Stage jail.conf BEFORE jail.root; sealing without jail.root fails EINVAL.
cat > "${root}/j1/jail.conf" <<EOF
hostname = web01.test
ipv4 = 127.0.0.1
ipv6 = ::1
allow_set_hostname = 0
allow_sysvipc = 1
allow_raw_sockets = 1
allow_listen_override = 1
allow_chflags = 1
allow_mount_nullfs = 1
allow_mount_tmpfs = 1
allow_mount_devfs = 1
allow_mount_procfs = 1
allow_mount_fusefs = 1
socket_unixiproute_only = 1
EOF
expect_error "seal staged jail.conf without jail.root via mkdir" \
    "Invalid argument" mkdir "${root}/j1/bad"
expect_error "seal staged jail.conf without jail.root via pids" \
    "Invalid argument" "${JFTEST}" enter "${root}/j1/jail.pids" /usr/bin/true
expect_error "bad hostname space" "Invalid argument" \
    "${JFTEST}" write "${root}/j1/jail.conf" "hostname = bad host"
expect_error "bad ipv4 octet" "Invalid argument" \
    "${JFTEST}" write "${root}/j1/jail.conf" "ipv4 = 999.1.1.1"
expect_error "bad ipv4 leading zero" "Invalid argument" \
    "${JFTEST}" write "${root}/j1/jail.conf" "ipv4 = 01.2.3.4"
expect_error "bad ipv6 triple colon" "Invalid argument" \
    "${JFTEST}" write "${root}/j1/jail.conf" "ipv6 = 1:::2"
expect_error "bad cap bool" "Invalid argument" \
    "${JFTEST}" write "${root}/j1/jail.conf" "allow_raw_sockets = 2"

printf '%s\n' "${jroot}" > "${root}/j1/jail.root"
jid1=$(cat "${root}/j1/jail.id")
jls | grep -q "^ *${jid1} .*web01\.test .*${jroot} .*127\.0\.0\.1" ||
    fail "jls missing staged conf for jid ${jid1}: $(jls)"
expect_eq "cap set_hostname=0" "$(sysctl -n jail.${jid1}.sys_set_hostname)" "0"
expect_eq "cap sysvipc=1" "$(sysctl -n jail.${jid1}.sys_sysvipc)" "1"
expect_eq "cap raw_sockets=1" "$(sysctl -n jail.${jid1}.net_raw_sockets)" "1"
expect_eq "cap listen_override=1" "$(sysctl -n jail.${jid1}.allow_listen_override)" "1"
expect_eq "cap chflags=1" "$(sysctl -n jail.${jid1}.vfs_chflags)" "1"
expect_eq "cap mount_nullfs=1" "$(sysctl -n jail.${jid1}.vfs_mount_nullfs)" "1"
expect_eq "cap mount_tmpfs=1" "$(sysctl -n jail.${jid1}.vfs_mount_tmpfs)" "1"
expect_eq "cap mount_devfs=1" "$(sysctl -n jail.${jid1}.vfs_mount_devfs)" "1"
expect_eq "cap mount_procfs=1" "$(sysctl -n jail.${jid1}.vfs_mount_procfs)" "1"
expect_eq "cap mount_fusefs=1" "$(sysctl -n jail.${jid1}.vfs_mount_fusefs)" "1"
expect_eq "cap unixiproute=1" "$(sysctl -n jail.${jid1}.net_unixiproute)" "1"

# Unsealed append to jail.conf syncs live prison caps immediately.
printf 'allow_set_hostname = 1\n' >> "${root}/j1/jail.conf"
expect_eq "cap set_hostname updated=1" \
    "$(sysctl -n jail.${jid1}.sys_set_hostname)" "1"

# jail.pids cannot cross into jail.root; jail.exec enters atomically.
expect_error "jail.pids cannot cross into jail.root" "Operation not permitted" \
    "${JFTEST}" enter "${root}/j1/jail.pids" /usr/bin/true
chmod 0666 "${root}/j1/jail.exec"
expect_error "nobody cannot cross jail.root via jail.exec" \
    "Operation not permitted" \
    su -m nobody -c "echo 1 > '${root}/j1/jail.exec' && exec /bin/cat /marker"
chmod 0644 "${root}/j1/jail.exec"

expect_eq "jail.exec jailed=1" \
    "$("${JFTEST}" exec-enter "${root}/j1/jail.exec" /sbin/sysctl -n jail.jailed)" "1"
expect_eq "jail.exec hostname" \
    "$("${JFTEST}" exec-enter "${root}/j1/jail.exec" /bin/hostname)" "web01.test"
expect_eq "jail.exec root marker" \
    "$("${JFTEST}" exec-enter "${root}/j1/jail.exec" /bin/cat /marker)" "in-jroot-1"
expect_eq "jail.exec cwd switched to /" \
    "$("${JFTEST}" exec-enter "${root}/j1/jail.exec" /bin/pwd)" "/"
expect_eq "jail.exec dotdot confined" \
    "$("${JFTEST}" exec-enter "${root}/j1/jail.exec" /bin/cat /../../marker)" "in-jroot-1"
expect_eq "jail.exec shebang script in jail" \
    "$("${JFTEST}" exec-enter "${root}/j1/jail.exec" /tmp/jscript)" "in-jroot-1"
"${JFTEST}" exec-enter "${root}/j1/jail.exec" /jftest bind inet 127.0.0.1 ||
    fail "jail ipv4 bind 127.0.0.1 failed"
expect_error "jail ipv4 bind disallowed ip" "Invalid argument" \
    "${JFTEST}" exec-enter "${root}/j1/jail.exec" /jftest bind inet 127.0.0.2
"${JFTEST}" exec-enter "${root}/j1/jail.exec" /jftest bind inet6 ::1 ||
    fail "jail ipv6 bind ::1 failed"

# Security hardening on jail.exec crossing jail.root.
expect_error "jail.exec rejects fexecve across jail.root" \
    "Operation not permitted" \
    "${JFTEST}" exec-fexec "${root}/j1/jail.exec" /usr/bin/true
expect_error "jail.exec rejects non-CLOEXEC dir fd" \
    "Operation not permitted" \
    "${JFTEST}" exec-dirfd "${root}/j1/jail.exec" 0 /bin/cat /marker
expect_eq "jail.exec allows O_CLOEXEC dir fd" \
    "$("${JFTEST}" exec-dirfd "${root}/j1/jail.exec" 1 /bin/cat /marker)" \
    "in-jroot-1"

# Sealed jail.root / jail.conf are read-only.
expect_error "sealed jail.root RO" "Read-only file system" \
    "${JFTEST}" write "${root}/j1/jail.root" "${jroot2}"
expect_error "sealed jail.root rm RO" "Read-only file system" \
    rm -f "${root}/j1/jail.root"

# Single-level enforcement + inherited jail.id + persistent re-entry via jexec.
mkdir "${root}/j1/sub"
expect_exists "${root}/j1/sub/jail.id"
expect_eq "inherited child jail.id" "$(cat "${root}/j1/sub/jail.id")" "${jid1}"
expect_absent "${root}/j1/sub/jail.exec"
expect_error "nested jail.root rejected" "Operation not supported" \
    touch "${root}/j1/sub/jail.root"
expect_error "host jail.pids into j1/sub denied" "Operation not permitted" \
    "${JFTEST}" enter "${root}/j1/sub/jail.pids" /usr/bin/true
expect_error "multi-threaded jail_attach returns EINVAL" "Invalid argument" \
    "${JFTEST}" jail-attach-mt "${jid1}"
expect_error "jail_attach rejects open dirfd" "Operation not permitted" \
    "${JFTEST}" jail-dirfd attach "${jid1}" 0
expect_error "jail_attach rejects O_CLOEXEC dirfd" "Operation not permitted" \
    "${JFTEST}" jail-dirfd attach "${jid1}" 1
expect_eq "jail_attach switches cwd atomically" \
    "$("${JFTEST}" jail-attach "${jid1}" /bin/pwd)" "/"
# Descendant of jail.root can add jail.visibility relative to jail.root.
mkdir "${root}/j1/vis_sub"
cat > "${root}/j1/vis_sub/jail.visibility" <<EOF
/bin rx
/lib rx
/libexec rx
/marker r
EOF
expect_exists "${root}/j1/vis_sub/jail.id"
expect_exists "${root}/j1/vis_sub/jail.exec"
expect_eq "j1/vis_sub reads /marker relative to jail.root" \
    "$("${JFTEST}" exec-enter "${root}/j1/vis_sub/jail.exec" /bin/cat /marker)" \
    "in-jroot-1"
expect_error "j1/vis_sub hides /tmp relative to jail.root" \
    "No such file or directory" \
    "${JFTEST}" exec-enter "${root}/j1/vis_sub/jail.exec" /bin/ls /tmp
rmdir "${root}/j1/vis_sub"
# Persistent jail stays alive after all members exit; jexec re-enters cleanly.
wait_populated "${root}/j1" 0
jls | grep -q "^ *${jid1} " || fail "persistent jid ${jid1} vanished after exit"
expect_eq "jexec re-enter persistent jail" \
    "$(/usr/sbin/jexec "${jid1}" /bin/cat /marker)" "in-jroot-1"
# Move jailed worker outward into j1/sub via host supervisor jail.pids.
/usr/sbin/jexec "${jid1}" /bin/sleep 30 &
jw_pid=$!
tries=0
while [ "${tries}" -lt 50 ] && ! grep -qx "${jw_pid}" "${root}/j1/jail.pids"; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_member "${root}/j1" "${jw_pid}"
"${JFTEST}" write "${root}/j1/sub/jail.pids" "${jw_pid}" ||
    fail "supervisor outward jail.pids inside same jail failed"
expect_member "${root}/j1/sub" "${jw_pid}"
"${JFTEST}" write "${root}/j1/jail.kill" "1"
wait "${jw_pid}" 2>/dev/null || true
wait_populated "${root}/j1" 0
rmdir "${root}/j1/sub" "${root}/j1"
! jls | grep -q "^ *${jid1} " || fail "rmdir j1 did not destroy jid ${jid1}"

# Traditional 0-IP jail + allow_set_hostname = 0.
mkdir "${root}/j0ip"
printf 'allow_set_hostname = 0\n' > "${root}/j0ip/jail.conf"
printf '%s\n' "${jroot}" > "${root}/j0ip/jail.root"
expect_error "0-IP jail denies AF_INET bind" \
    "Address family not supported by protocol family" \
    "${JFTEST}" exec-enter "${root}/j0ip/jail.exec" /jftest bind inet 127.0.0.1
expect_error "0-IP jail denies AF_INET6 bind" \
    "Address family not supported by protocol family" \
    "${JFTEST}" exec-enter "${root}/j0ip/jail.exec" /jftest bind inet6 ::1
"${JFTEST}" exec-enter "${root}/j0ip/jail.exec" /jftest socket local ||
    fail "0-IP jail unexpectedly blocked AF_LOCAL"
expect_error "allow_set_hostname=0 denies sethostname" "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/j0ip/jail.exec" /bin/hostname forbidden.host
rmdir "${root}/j0ip"

# Ancestor jail.visibility forbids child jail.root; same-node combo works!
mkdir "${root}/vpar"
printf '/bin rx\n' > "${root}/vpar/jail.visibility"
mkdir "${root}/vpar/ch"
expect_error "jail.root under ancestor vis denied" "Operation not permitted" \
    touch "${root}/vpar/ch/jail.root"
rmdir "${root}/vpar/ch" "${root}/vpar"

mkdir "${root}/jcombo"
printf '%s\n' "${jroot}" > "${root}/jcombo/jail.root"
printf 'nonet\n' > "${root}/jcombo/jail.capability"
cat > "${root}/jcombo/jail.visibility" <<EOF
/bin rx
/lib rx
/usr/lib rx
/libexec rx
/jftest rx
/marker r
EOF
expect_eq "jcombo reads exposed /marker" \
    "$("${JFTEST}" exec-enter "${root}/jcombo/jail.exec" /bin/cat /marker)" "in-jroot-1"
expect_error "jcombo hides /tmp relative to jail.root" \
    "No such file or directory" \
    "${JFTEST}" exec-enter "${root}/jcombo/jail.exec" /bin/ls /tmp
expect_error "jcombo enforces nonet" "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/jcombo/jail.exec" /jftest socket inet
rmdir "${root}/jcombo"

# transient = 1 auto-teardown detaches prison immediately even while zombie unreaped.
mkdir "${root}/jtr"
printf 'transient = 1\n' > "${root}/jtr/jail.conf"
printf '%s\n' "${jroot}" > "${root}/jtr/jail.root"
jid_tr=$(cat "${root}/jtr/jail.id")
"${JFTEST}" jail-zombie "${root}/jtr/jail.exec" "${root}/jtr" "${jid_tr}" \
    /usr/bin/true || fail "transient jail immediate teardown failed"
expect_absent "${root}/jtr"

# jexec into unsealed jailfs node seals it on first use.
mkdir "${root}/junsealed"
printf '%s\n' "${jroot}" > "${root}/junsealed/jail.root"
jid_u=$(cat "${root}/junsealed/jail.id")
expect_eq "jexec seals unsealed jailfs node" \
    "$(/usr/sbin/jexec "${jid_u}" /bin/cat /marker)" "in-jroot-1"
expect_error "jail.root sealed after jexec" "Read-only file system" \
    "${JFTEST}" write "${root}/junsealed/jail.root" "${jroot2}"
rmdir "${root}/junsealed"

# jail(2): placement below legacy_parent, also from other namespaces,
# jail.kill, and jail_attach(2) from other namespaces.
pick_absent_ns() {
	pan_base=$1
	pan_n=0
	while [ -e "${root}/${pan_base}_${pan_n}" ]; do
		pan_n=$((pan_n + 1))
	done
	printf '%s_%d' "${pan_base}" "${pan_n}"
}
find_jid_by_pid() {
	fjp_dir=$1
	fjp_pid=$2
	for fjp_d in "${fjp_dir}/"*; do
		[ -d "${fjp_d}" ] || continue
		if grep -qx "${fjp_pid}" "${fjp_d}/jail.pids" 2>/dev/null; then
			cat "${fjp_d}/jail.id"
			return 0
		fi
	done
	return 1
}
orig_legacy_parent=$(sysctl -n kern.jailns.legacy_parent)
expect_eq "default legacy_parent" "${orig_legacy_parent}" "/legacy/jails"
legacy_parent_saved=1
created_leg_parents=""
if [ ! -e "${root}/legacy" ]; then
	leg_base="legacy"
else
	leg_base=$(pick_absent_ns "legacy_test_$$")
fi
created_leg_parents="${leg_base}"
sysctl "kern.jailns.legacy_parent=/${leg_base}" >/dev/null
expect_error "jail(2) rejects open dirfd" "Operation not permitted" \
    "${JFTEST}" jail-dirfd call "${jroot}" 0
expect_error "jail(2) rejects O_CLOEXEC dirfd" "Operation not permitted" \
    "${JFTEST}" jail-dirfd call "${jroot}" 1
# Failed 0-IP v1 jail(2) with vis-bearing legacy_parent exercises child!=NULL,
# conf_ips==NULL cleanup path (must return EPERM without kfree(NULL) panic).
mkdir "${root}/vfail"
printf '/bin rx\n' > "${root}/vfail/jail.visibility"
sysctl kern.jailns.legacy_parent=/vfail >/dev/null
expect_error "0-IP v1 jail(2) under vis parent fails EPERM cleanly" \
    "Operation not permitted" \
    "${JFTEST}" jail-call v1 "${jroot}" "fail0.test" "none" /usr/bin/true
sysctl "kern.jailns.legacy_parent=/${leg_base}" >/dev/null
rmdir "${root}/vfail"
# Multi-IP v1 jail(2) preserves legacy SLIST_INSERT_HEAD ordering.
"${JFTEST}" jail-call v1 "${jroot}" "multiip.test" "10.20.30.1,10.20.30.2" \
    /bin/sleep 30 &
mip_pid=$!
tries=0
mip_jid=""
while [ "${tries}" -lt 50 ]; do
	mip_jid=$(find_jid_by_pid "${root}/${leg_base}" "${mip_pid}" || true)
	[ -n "${mip_jid}" ] && break
	sleep 0.05
	tries=$((tries + 1))
done
mip_line=$(jls | awk -v id="${mip_jid}" '$1 == id { print; exit }')
printf '%s\n' "${mip_line}" | grep -q "10\.20\.30\.2 10\.20\.30\.1" ||
    fail "v1 multi-IP order mismatch: '${mip_line}'"
[ -n "${mip_jid}" ] && "${JFTEST}" write "${root}/${leg_base}/${mip_jid}/jail.kill" "1"
wait "${mip_pid}" 2>/dev/null || true
tries=0
while [ "${tries}" -lt 50 ] && [ -n "${mip_jid}" ] && \
    [ -e "${root}/${leg_base}/${mip_jid}" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
"${JFTEST}" jail-call v1 "${jroot}" "legv1.test" "127.0.0.1" \
    /bin/sleep 30 &
leg_pid=$!
tries=0
leg_jid=""
while [ "${tries}" -lt 50 ]; do
	leg_jid=$(find_jid_by_pid "${root}/${leg_base}" "${leg_pid}" || true)
	[ -n "${leg_jid}" ] && break
	sleep 0.05
	tries=$((tries + 1))
done
[ -n "${leg_jid}" ] || fail "jail(2) v1 did not appear under /${leg_base}"
expect_exists "${root}/${leg_base}/${leg_jid}"
expect_eq "legacy jail.id" "$(cat "${root}/${leg_base}/${leg_jid}/jail.id")" "${leg_jid}"
expect_eq "legacy jail.root" "$(cat "${root}/${leg_base}/${leg_jid}/jail.root")" "${jroot}"
grep -q '^transient = 1$' "${root}/${leg_base}/${leg_jid}/jail.conf" ||
    fail "legacy jail.conf missing transient = 1"
grep -q '^hostname = legv1\.test$' "${root}/${leg_base}/${leg_jid}/jail.conf" ||
    fail "legacy jail.conf missing hostname"
grep -q '^ipv4 = 127\.0\.0\.1$' "${root}/${leg_base}/${leg_jid}/jail.conf" ||
    fail "legacy jail.conf missing ipv4"
expect_member "${root}/${leg_base}/${leg_jid}" "${leg_pid}"
"${JFTEST}" write "${root}/${leg_base}/${leg_jid}/jail.kill" "1"
wait "${leg_pid}" 2>/dev/null || true
tries=0
while [ "${tries}" -lt 50 ] && [ -e "${root}/${leg_base}/${leg_jid}" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_absent "${root}/${leg_base}/${leg_jid}"

# jail(2) v1 with >1024 IPs (1025 addresses) succeeds via batched copyin.
expect_eq "jail(2) v1 accepts 1025 IPs" \
    "$("${JFTEST}" jail-manyip "${jroot}" 1025 /bin/cat /marker)" "in-jroot-1"
# Reversible escaping for hostnames containing '#', newline, and backslash.
special_host=$(printf 'foo#bar\ntransient = 0\\end')
"${JFTEST}" jail-call v1 "${jroot}" "${special_host}" "none" /bin/sleep 30 &
sh_pid=$!
tries=0
sh_jid=""
while [ "${tries}" -lt 50 ]; do
	sh_jid=$(find_jid_by_pid "${root}/${leg_base}" "${sh_pid}" || true)
	[ -n "${sh_jid}" ] && break
	sleep 0.05
	tries=$((tries + 1))
done
[ -n "${sh_jid}" ] || fail "special-hostname legacy jail did not appear"
expect_eq "escaped special hostname in jail.conf" \
    "$(grep '^hostname = ' "${root}/${leg_base}/${sh_jid}/jail.conf")" \
    'hostname = foo\x23bar\x0atransient\x20=\x200\\end'
# Round-trip escaped hostname back into a fresh jail.conf.
mkdir "${root}/jhost_rt"
grep '^hostname = ' "${root}/${leg_base}/${sh_jid}/jail.conf" \
    > "${root}/jhost_rt/jail.conf"
printf '%s\n' "${jroot}" > "${root}/jhost_rt/jail.root"
expect_eq "round-tripped escaped hostname in jail.conf" \
    "$(cat "${root}/jhost_rt/jail.conf")" \
    'hostname = foo\x23bar\x0atransient\x20=\x200\\end'
expect_eq "round-tripped hostname inside jail" \
    "$("${JFTEST}" exec-enter "${root}/jhost_rt/jail.exec" /bin/hostname)" \
    "${special_host}"
rmdir "${root}/jhost_rt"
"${JFTEST}" write "${root}/${leg_base}/${sh_jid}/jail.kill" "1"
wait "${sh_pid}" 2>/dev/null || true
tries=0
while [ "${tries}" -lt 50 ] && [ -e "${root}/${leg_base}/${sh_jid}" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_absent "${root}/${leg_base}/${sh_jid}"

# jail(2) v0 + custom kern.jailns.legacy_parent (verified absent names).
cleg=$(pick_absent_ns "customleg_$$")
rleg=$(pick_absent_ns "raceleg_$$")
created_leg_parents="${created_leg_parents} ${cleg} ${rleg}"
sysctl "kern.jailns.legacy_parent=/${cleg}" >/dev/null
expect_eq "jail(2) v0 under custom legacy_parent" \
    "$("${JFTEST}" jail-call v0 "${jroot}" "legv0.test" "127.0.0.1" /bin/cat /marker)" \
    "in-jroot-1"
expect_exists "${root}/${cleg}"
rmdir "${root}/${cleg}"
# Concurrent first-use race on a brand-new legacy_parent path.
sysctl "kern.jailns.legacy_parent=/${rleg}" >/dev/null
"${JFTEST}" jail-call v1 "${jroot}" "race1.test" "none" /bin/cat /marker >/dev/null &
rp1=$!
"${JFTEST}" jail-call v1 "${jroot}" "race2.test" "none" /bin/cat /marker >/dev/null &
rp2=$!
"${JFTEST}" jail-call v1 "${jroot}" "race3.test" "none" /bin/cat /marker >/dev/null &
rp3=$!
"${JFTEST}" jail-call v1 "${jroot}" "race4.test" "none" /bin/cat /marker >/dev/null &
rp4=$!
wait "${rp1}" || fail "concurrent legacy_parent jail 1 failed"
wait "${rp2}" || fail "concurrent legacy_parent jail 2 failed"
wait "${rp3}" || fail "concurrent legacy_parent jail 3 failed"
wait "${rp4}" || fail "concurrent legacy_parent jail 4 failed"
tries=0
while [ "${tries}" -lt 50 ] && [ -n "$(ls "${root}/${rleg}" | grep -v '^jail\.')" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
rmdir "${root}/${rleg}"
sysctl "kern.jailns.legacy_parent=/${leg_base}" >/dev/null

# jail(2) and jail_attach(2) enter the children of legacy_parent from anywhere.
leg="${root}/${leg_base}"
wait_absent() {
	tries=0
	while [ "${tries}" -lt 50 ] && [ -e "$1" ]; do
		sleep 0.05
		tries=$((tries + 1))
	done
	expect_absent "$1"
}
wait_jid() {
	tries=0
	while [ "${tries}" -lt 50 ]; do
		find_jid_by_pid "$1" "$2" && return 0
		sleep 0.05
		tries=$((tries + 1))
	done
	return 1
}
from() {
	from_ns=$1
	shift
	"${JFTEST}" enter "${root}/${from_ns}/jail.pids" "${JFTEST}" "$@"
}
[ -d "${leg}" ] && rmdir "${leg}"
mkdir "${root}/orb" "${root}/orb/sub" "${root}/orb2" "${root}/orb2/j" "${root}/orbt"
printf 'transient = 1\n' > "${root}/orbt/jail.conf"
printf '%s\n' "${jroot}" > "${root}/orb2/j/jail.root"
jid_o2=$(cat "${root}/orb2/j/jail.id")
expect_error "sideways jail_attach orb -> orb2/j denied" \
    "Operation not permitted" from orb jail-attach "${jid_o2}" /bin/cat /marker

# Creation leaves the caller's namespace, whose counts and events follow.
from orb/sub jail-call v1 "${jroot}" "orbleg.test" "127.0.0.1" /bin/sleep 60 &
orb_pid=$!
orb_jid=$(wait_jid "${leg}" "${orb_pid}") || fail "jail(2) from orb/sub not below legacy_parent"
expect_eq "orb/sub listing after jail(2)" \
    "$(ls "${root}/orb/sub" | grep -v '^jail\.')" ""
wait_populated "${root}/orb/sub" 0
wait_populated "${root}/orb" 0
wait_populated "${leg}/${orb_jid}" 1
wait_populated "${leg}" 1
"${JFTEST}" write "${root}/orb/jail.kill" "1"
rmdir "${root}/orb/sub" || fail "orb/sub still in use"
kill -0 "${orb_pid}" || fail "jail.kill on the old namespace hit the jail"

# A transient namespace goes away when its last process leaves for a jail.
from orbt jail-attach "${orb_jid}" /bin/sleep 61 &
att_pid=$!
wait_absent "${root}/orbt"
expect_member "${leg}/${orb_jid}" "${att_pid}"
kill "${att_pid}"
wait "${att_pid}" 2>/dev/null || true
expect_eq "jail_attach from orb2" "$(from orb2 jail-attach "${orb_jid}" /bin/cat /marker)" "in-jroot-1"
wait_populated "${root}/orb2" 0

# Both sides report the move.
pw_go=$(mktemp -u /tmp/m5go.XXXXXX)
mkfifo "${pw_go}"
"${JFTEST}" enter "${root}/orb/jail.pids" /bin/sh -c \
    'read -r _; exec "$0" jail-attach "$1" /bin/sleep 62' "${JFTEST}" "${orb_jid}" < "${pw_go}" &
att_pid=$!
exec 7> "${pw_go}"
wait_populated "${root}/orb" 1
: > "${kq_rdy}"
: > "${kq_out}"
"${JFTEST}" wait kqueue "${root}/orb/jail.events" 5 >"${kq_out}" 2>"${kq_rdy}" &
kq_pid=$!
wait_file_nonempty "${kq_rdy}"
echo go >&7
exec 7>&-
rm "${pw_go}"
wait "${kq_pid}" || fail "no event for a process that left for a jail"
expect_eq "event of the old namespace" "$(cat "${kq_out}")" "write"
wait_populated "${root}/orb" 0
kill "${att_pid}"
wait "${att_pid}" 2>/dev/null || true

# Only direct children of legacy_parent, whoever made them.
mkdir "${leg}/hand" "${leg}/deep" "${leg}/deep/j"
printf '%s\n' "${jroot2}" > "${leg}/hand/jail.root"
printf '%s\n' "${jroot2}" > "${leg}/deep/j/jail.root"
hand_jid=$(cat "${leg}/hand/jail.id")
deep_jid=$(cat "${leg}/deep/j/jail.id")
expect_eq "jail_attach to a jail made by hand" \
    "$(from orb jail-attach "${hand_jid}" /bin/cat /marker)" "in-jroot-2"
expect_error "jail_attach below a child of legacy_parent" "Operation not permitted" \
    from orb jail-attach "${deep_jid}" /bin/cat /marker
expect_error "jail.pids stays downward" "Operation not permitted" \
    from orb write "${leg}/deep/jail.pids" 0
expect_error "jail.exec stays downward" "Operation not permitted" \
    from orb exec-enter "${leg}/hand/jail.exec" /bin/cat /marker
rmdir "${leg}/hand" "${leg}/deep/j" "${leg}/deep"

# The exception follows the setting.
sysctl kern.jailns.legacy_parent=/elsewhere >/dev/null
expect_error "jail below the previous legacy_parent" "Operation not permitted" \
    from orb jail-attach "${orb_jid}" /bin/cat /marker
expect_eq "jail_attach from the root namespace" \
    "$(/usr/sbin/jexec "${orb_jid}" /bin/cat /marker)" "in-jroot-1"
sysctl "kern.jailns.legacy_parent=/${leg_base}" >/dev/null

# Restricted processes.
expect_error "jail_attach inside a jail" "Operation not permitted" \
    /usr/sbin/jexec "${orb_jid}" /jftest jail-attach "${orb_jid}" /bin/cat /marker
expect_error "jail(2) inside a jail" "Operation not permitted" \
    /usr/sbin/jexec "${orb_jid}" /jftest jail-call v1 / nested none /bin/cat /marker
mkdir "${root}/riso" "${root}/rvis" "${root}/rnoj" "${root}/rnet"
printf 'proc\n' > "${root}/riso/jail.isolation"
printf 'nojail\n' > "${root}/rnoj/jail.capability"
printf 'nonet\n' > "${root}/rnet/jail.capability"
for dir in /bin /lib /libexec /usr /etc "$(dirname "$(realpath "${JFTEST}")")" "$(realpath "${jroot}")"; do
	printf '%s rx\n' "${dir}"
done > "${root}/rvis/jail.visibility"
for ns in riso rvis rnoj; do
	"${JFTEST}" exec-enter "${root}/${ns}/jail.exec" "${JFTEST}" readlink /nonexistent 2>&1 |
	    grep -q nonexistent || fail "${ns}: cannot run jftest"
	expect_error "jail_attach from ${ns}" "Operation not permitted" \
	    "${JFTEST}" exec-enter "${root}/${ns}/jail.exec" \
	    "${JFTEST}" jail-attach "${orb_jid}" /bin/cat /marker
done
for ns in rvis rnoj; do
	expect_error "jail(2) from ${ns}" "Operation not permitted" \
	    "${JFTEST}" exec-enter "${root}/${ns}/jail.exec" \
	    "${JFTEST}" jail-call v1 "${jroot}" "${ns}.test" none /bin/cat /marker
done
"${JFTEST}" exec-enter "${root}/riso/jail.exec" \
    "${JFTEST}" jail-call v1 "${jroot}" "riso.test" none /bin/sleep 63 &
iso_pid=$!
iso_jid=$(wait_jid "${root}/riso" "${iso_pid}") || fail "isolated jail(2) left its domain"
"${JFTEST}" write "${root}/riso/jail.kill" 1
wait "${iso_pid}" 2>/dev/null || true
wait_absent "${root}/riso/${iso_jid}"
expect_error "nonet is kept in the jail" "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/rnet/jail.exec" \
    "${JFTEST}" jail-attach "${orb_jid}" /jftest socket inet
from orb jail-attach "${orb_jid}" /jftest socket inet || fail "jail has no network"
rmdir "${root}/riso" "${root}/rvis" "${root}/rnoj" "${root}/rnet"

# Creation, attach, exit, and jail.kill at the same time.
m5_worker() {
	mw_i=0
	while [ "${mw_i}" -lt 25 ]; do
		mw_ns="${root}/m5_$1_${mw_i}"
		mkdir "${mw_ns}" || return 1
		printf 'transient = 1\n' > "${mw_ns}/jail.conf"
		from "m5_$1_${mw_i}" jail-call v1 "${jroot}" "m5.test" none /usr/bin/true 2>/dev/null &
		from "m5_$1_${mw_i}" jail-attach "${orb_jid}" /usr/bin/true 2>/dev/null &
		[ $((mw_i % 2)) -eq 0 ] ||
		    "${JFTEST}" write "${mw_ns}/jail.kill" 1 2>/dev/null || true
		wait
		mw_i=$((mw_i + 1))
	done
}
for n in 1 2 3 4; do
	m5_worker "${n}" 2>/dev/null &
	eval "m5_${n}=\$!"
done
for n in 1 2 3 4; do
	eval "wait \${m5_${n}}" || fail "concurrent jail worker ${n}"
done
# A worker's namespace is only evicted if a process got there before a kill.
rmdir "${root}"/m5_* 2>/dev/null || true
expect_eq "namespaces after concurrent jails" "$(ls "${root}" | grep -c '^m5_')" "0"
kill -0 "${orb_pid}" || fail "jail died during concurrent use"
"${JFTEST}" write "${leg}/${orb_jid}/jail.kill" "1"
wait "${orb_pid}" 2>/dev/null || true
wait_absent "${leg}/${orb_jid}"
expect_eq "jails after concurrent use" "$(ls "${leg}" | grep -v '^jail\.')" ""
wait_populated "${leg}" 0
rmdir "${root}/orb" "${root}/orb2/j" "${root}/orb2" "${leg}"

# 2-CPU concurrent jail.root / jail.conf / jail.exec / jls churn stress.
stress_worker() {
	sw_name=$1
	sw_i=0
	while [ "${sw_i}" -lt 12 ]; do
		mkdir "${root}/${sw_name}_${sw_i}" || return 1
		printf 'transient = 1\nhostname = %s-%d\n' "${sw_name}" "${sw_i}" \
		    > "${root}/${sw_name}_${sw_i}/jail.conf" || return 1
		printf '%s\n' "${jroot}" > "${root}/${sw_name}_${sw_i}/jail.root" ||
		    return 1
		jls >/dev/null || return 1
		"${JFTEST}" exec-enter "${root}/${sw_name}_${sw_i}/jail.exec" \
		    /bin/cat /marker >/dev/null || return 1
		sw_i=$((sw_i + 1))
	done
}
stress_worker s1 &
sw1=$!
stress_worker s2 &
sw2=$!
wait "${sw1}" || fail "concurrent jail stress worker 1 failed"
wait "${sw2}" || fail "concurrent jail stress worker 2 failed"
tries=0
while [ "${tries}" -lt 80 ]; do
	rem=$(ls "${root}" | grep -c '^s[12]_' || true)
	[ "${rem}" -eq 0 ] && break
	sleep 0.05
	tries=$((tries + 1))
done
expect_eq "all transient stress jails evicted" \
    "$(ls "${root}" | grep -c '^s[12]_' || true)" "0"

echo "--- 6g. Stage 3B: noipc, novarsym_user, and jail.isolation = proc"
mounted_proc=0
if [ ! -e /proc/curproc ]; then
	mount -t procfs procfs /proc
	mounted_proc=1
fi

# Host IPC / varsym baseline (root + unprivileged nobody for __SYSCAP_NOROOTTEST).
for kind in shm sem msg; do
	"${JFTEST}" sysv "${kind}" || fail "host sysv ${kind} failed"
	"${JFTEST}" run-as 65534 65534 "${JFTEST}" sysv "${kind}" ||
	    fail "nobody host sysv ${kind} failed"
done
"${JFTEST}" mqueue "/jftest_mq_$$" || fail "host mqueue failed"
"${JFTEST}" run-as 65534 65534 "${JFTEST}" mqueue "/jftest_mq_nb_$$" ||
    fail "nobody host mqueue failed"
"${JFTEST}" shm-open "/jftest_shm_$$" || fail "host shm-open failed"
"${JFTEST}" varsym sys "jf_s_$$" "1" || fail "host varsym sys failed"
"${JFTEST}" varsym user "jf_u_$$" "1" || fail "host varsym user failed"
"${JFTEST}" run-as 65534 65534 "${JFTEST}" varsym user "jf_un_$$" "1" ||
    fail "nobody host varsym user failed"
"${JFTEST}" varsym proc "jf_p_$$" "1" || fail "host varsym proc failed"

# jail.capability: noipc, noipc_sysv, noipc_mqueue, novarsym_user.
mkdir "${root}/noipc_all" "${root}/noipc_s" "${root}/noipc_m" "${root}/novs"
printf 'noipc\n' > "${root}/noipc_all/jail.capability"
expect_eq "noipc readback" "$(cat "${root}/noipc_all/jail.capability")" "noipc"
for kind in shm sem msg; do
	expect_error "noipc blocks sysv ${kind}" "Operation not permitted" \
	    "${JFTEST}" exec-enter "${root}/noipc_all/jail.exec" \
	    "${JFTEST}" sysv "${kind}"
done
expect_error "noipc blocks mqueue" "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/noipc_all/jail.exec" \
    "${JFTEST}" mqueue "/jftest_mq_no_$$"
"${JFTEST}" exec-enter "${root}/noipc_all/jail.exec" \
    "${JFTEST}" shm-open "/jftest_shm_ok_$$" ||
    fail "noipc unexpectedly blocked filesystem-backed shm_open"

printf 'noipc_sysv\n' > "${root}/noipc_s/jail.capability"
expect_error "noipc_sysv blocks sysv shm" "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/noipc_s/jail.exec" "${JFTEST}" sysv shm
"${JFTEST}" exec-enter "${root}/noipc_s/jail.exec" \
    "${JFTEST}" mqueue "/jftest_mq_s_$$" || fail "noipc_sysv blocked mqueue"
# Non-creation SysV ops on fixture-owned objects must also fail EPERM.
fix_shm=$("${JFTEST}" sysv-mk shm)
fix_sem=$("${JFTEST}" sysv-mk sem)
fix_msg=$("${JFTEST}" sysv-mk msg)
for sop in shmat shmctl rmshm; do
	expect_error "noipc_sysv blocks ${sop}" "Operation not permitted" \
	    "${JFTEST}" exec-enter "${root}/noipc_s/jail.exec" \
	    "${JFTEST}" sysv-op "${sop}" "${fix_shm}"
done
for sop in semop semctl rmsem; do
	expect_error "noipc_sysv blocks ${sop}" "Operation not permitted" \
	    "${JFTEST}" exec-enter "${root}/noipc_s/jail.exec" \
	    "${JFTEST}" sysv-op "${sop}" "${fix_sem}"
done
for sop in msgsnd msgrcv msgctl rmmsg; do
	expect_error "noipc_sysv blocks ${sop}" "Operation not permitted" \
	    "${JFTEST}" exec-enter "${root}/noipc_s/jail.exec" \
	    "${JFTEST}" sysv-op "${sop}" "${fix_msg}"
done
"${JFTEST}" sysv-op rmshm "${fix_shm}"
"${JFTEST}" sysv-op rmsem "${fix_sem}"
"${JFTEST}" sysv-op rmmsg "${fix_msg}"

printf 'noipc_mqueue\n' > "${root}/noipc_m/jail.capability"
expect_error "noipc_mqueue blocks mqueue" "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/noipc_m/jail.exec" \
    "${JFTEST}" mqueue "/jftest_mq_m_$$"
"${JFTEST}" mqueue-op create "/jftest_mq_fix_$$"
expect_error "noipc_mqueue blocks open existing" "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/noipc_m/jail.exec" \
    "${JFTEST}" mqueue-op open "/jftest_mq_fix_$$"
expect_error "noipc_mqueue blocks unlink existing" "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/noipc_m/jail.exec" \
    "${JFTEST}" mqueue-op unlink "/jftest_mq_fix_$$"
"${JFTEST}" mqueue-op unlink "/jftest_mq_fix_$$"
"${JFTEST}" exec-enter "${root}/noipc_m/jail.exec" "${JFTEST}" sysv shm ||
    fail "noipc_mqueue blocked sysv shm"

printf 'novarsym_user\n' > "${root}/novs/jail.capability"
expect_error "novarsym_user blocks VARSYM_USER" "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/novs/jail.exec" \
    "${JFTEST}" varsym user "jf_u2_$$" "1"
"${JFTEST}" exec-enter "${root}/novs/jail.exec" \
    "${JFTEST}" varsym sys "jf_s2_$$" "1" ||
    fail "novarsym_user unexpectedly blocked VARSYM_SYS"
"${JFTEST}" exec-enter "${root}/novs/jail.exec" \
    "${JFTEST}" varsym proc "jf_p2_$$" "1" ||
    fail "novarsym_user blocked VARSYM_PROC"

mkdir "${root}/noipc_vis"
printf 'noipc\n' > "${root}/noipc_vis/jail.capability"
printf '/bin rx\n/lib rx\n/usr/lib rx\n/libexec rx\n%s rx\n' "${jftest_dir}" \
    > "${root}/noipc_vis/jail.visibility"
expect_error "vis hiding /var/run/shm blocks shm_open" \
    "No such file or directory" \
    "${JFTEST}" exec-enter "${root}/noipc_vis/jail.exec" \
    "${JFTEST}" shm-open "/jftest_shm_hid_$$"
rmdir "${root}/noipc_all" "${root}/noipc_s" "${root}/noipc_m" \
    "${root}/novs" "${root}/noipc_vis"

# jail.isolation = proc lifecycle & seal semantics.
expect_error "jail.isolation on root" "Operation not supported" \
    touch "${root}/jail.isolation"
mount -t jailfs / "${other}"
mkdir "${root}/piso"
touch "${root}/piso/jail.isolation"
expect_absent "${root}/piso/jail.exec"
expect_error "invalid isolation token foo" "Invalid argument" \
    "${JFTEST}" write "${root}/piso/jail.isolation" "foo"
expect_error "unsupported isolation token uts" "Invalid argument" \
    "${JFTEST}" write "${root}/piso/jail.isolation" "uts"
printf 'proc\n' > "${root}/piso/jail.isolation"
expect_eq "isolation readback" "$(cat "${root}/piso/jail.isolation")" "proc"
expect_exists "${root}/piso/jail.exec"
expect_exists "${other}/piso/jail.exec"
printf '\n' > "${root}/piso/jail.isolation"
expect_absent "${root}/piso/jail.exec"
expect_absent "${other}/piso/jail.exec"
printf 'proc\n' > "${root}/piso/jail.isolation"
rm "${root}/piso/jail.isolation"
expect_absent "${root}/piso/jail.isolation"
expect_absent "${root}/piso/jail.exec"
unmount_checked "${other}"

printf 'proc\n' > "${root}/piso/jail.isolation"
expect_error "jail.pids cannot cross proc isolation" "Operation not permitted" \
    "${JFTEST}" enter "${root}/piso/jail.pids" /usr/bin/true
"${JFTEST}" exec-enter "${root}/piso/jail.exec" /usr/bin/true ||
    fail "jail.exec into proc isolation failed"
expect_error "sealed jail.isolation write RO" "Read-only file system" \
    "${JFTEST}" write "${root}/piso/jail.isolation" ""
expect_error "sealed jail.isolation rm RO" "Read-only file system" \
    rm -f "${root}/piso/jail.isolation"
# Even root inside proc isolation cannot setaffinity on host PID.
expect_error "root proc iso blocks lwp_setaffinity on host" "No such process" \
    "${JFTEST}" exec-enter "${root}/piso/jail.exec" \
    "${JFTEST}" proc-probe setaff "$$"
mkdir "${root}/piso/sub"
expect_absent "${root}/piso/sub/jail.exec"
"${JFTEST}" exec-enter "${root}/piso/jail.exec" \
    "${JFTEST}" enter "${root}/piso/sub/jail.pids" /usr/bin/true ||
    fail "outward jail.pids within same proc domain failed"
rmdir "${root}/piso/sub" "${root}/piso"

# Unprivileged nobody proc isolation: same-UID & same-session SIGCONT isolation.
mkdir "${root}/uproc"
chown 65534:65534 "${root}/uproc" "${root}/uproc/jail.pids"
"${JFTEST}" run-as 65534 65534 /bin/sh -e -c "
	mkdir '${root}/uproc/sub1' '${root}/uproc/sub2'
	printf 'proc\n' > '${root}/uproc/sub1/jail.isolation'
	printf 'proc\n' > '${root}/uproc/sub2/jail.isolation'
" || fail "nobody failed to create jail.isolation = proc children"
expect_exists "${root}/uproc/sub1/jail.exec"
"${JFTEST}" enter-as 65534 65534 "${root}/uproc/jail.pids" /bin/sleep 30 &
host_npid=$!
"${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
    "${root}/uproc/sub2/jail.exec" /bin/sleep 30 &
sib_npid=$!
tries=0
while [ "${tries}" -lt 50 ] && \
    ! { grep -qx "${host_npid}" "${root}/uproc/jail.pids" && \
        grep -qx "${sib_npid}" "${root}/uproc/sub2/jail.pids"; }; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_member "${root}/uproc" "${host_npid}"
expect_member "${root}/uproc/sub2" "${sib_npid}"
# Warm positive procfs namecache for host_npid; sub1 must still get ENOENT.
"${JFTEST}" readlink "/proc/${host_npid}/file" >/dev/null ||
    fail "warm /proc/host_npid/file failed"

for tpid in "${host_npid}" "${sib_npid}"; do
	expect_error "proc iso blocks kill(${tpid})" "Operation not permitted" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe kill "${tpid}"
	expect_error "proc iso blocks same-session SIGCONT(${tpid})" \
	    "Operation not permitted" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe sigcont "${tpid}"
	expect_error "proc iso blocks ptrace(${tpid})" "No such process" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe ptrace "${tpid}"
	expect_error "proc iso blocks getpriority(${tpid})" "No such process" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe prio "${tpid}"
	expect_error "proc iso blocks EVFILT_PROC(${tpid})" "Permission denied" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe kqueue "${tpid}"
	expect_error "proc iso blocks sysctl(${tpid})" "No such process" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe sysctl "${tpid}"
	expect_error "proc iso blocks kern.proc.args(${tpid})" "No such process" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe args "${tpid}"
	expect_error "proc iso blocks kern.proc.cwd(${tpid})" "No such process" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe cwd "${tpid}"
	expect_error "proc iso blocks kern.proc.pathname(${tpid})" "No such process" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe pathname "${tpid}"
	expect_error "proc iso blocks getpgid(${tpid})" "No such process" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe getpgid "${tpid}"
	expect_error "proc iso blocks getsid(${tpid})" "No such process" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe getsid "${tpid}"
	expect_error "proc iso blocks lwp_getaffinity(${tpid})" "No such process" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe getaff "${tpid}"
	expect_error "proc iso blocks fsetown(${tpid})" "Operation not permitted" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe fsetown "${tpid}"
	expect_error "proc iso hides /proc/${tpid} stat" \
	    "No such file or directory" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" /usr/bin/stat "/proc/${tpid}"
	expect_error "proc iso hides /proc/${tpid}/file" \
	    "No such file or directory" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" readlink "/proc/${tpid}/file"
	expect_error "proc iso hides /proc/${tpid}/jail" \
	    "No such file or directory" \
	    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
	    "${root}/uproc/sub1/jail.exec" "${JFTEST}" readlink "/proc/${tpid}/jail"
done
# Verify LWKT kernel threads visible on host, hidden in proc domain.
orig_showthreads=$(sysctl -n security.ps_showallthreads)
showthreads_saved=1
sysctl security.ps_showallthreads=1 >/dev/null
"${JFTEST}" proc-probe lwkt 0 || fail "host should see LWKT threads"
expect_error "proc iso hides LWKT kernel threads" "No kernel threads" \
    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe lwkt 0
sysctl "security.ps_showallthreads=${orig_showthreads}" >/dev/null
showthreads_saved=0
# Verify kern.proc.args/cwd/pathname also blocked when kern.ps_argsopen=0.
orig_argsopen=$(sysctl -n kern.ps_argsopen)
argsopen_saved=1
sysctl kern.ps_argsopen=0 >/dev/null
expect_error "proc iso blocks args (ps_argsopen=0)" "No such process" \
    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe args "${host_npid}"
expect_error "proc iso blocks cwd (ps_argsopen=0)" "No such process" \
    "${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe cwd "${host_npid}"
sysctl "kern.ps_argsopen=${orig_argsopen}" >/dev/null
argsopen_saved=0
# Same-pgrp/session SIGIO delivery must not cross proc domain boundary.
sigio_dir=$(mktemp -d /tmp/jfsigio.XXXXXX)
chown 65534:65534 "${sigio_dir}"
sigio_ready="${sigio_dir}/ready"
sigio_hit="${sigio_dir}/hit"
"${JFTEST}" enter-as 65534 65534 "${root}/uproc/jail.pids" \
    "${JFTEST}" sigio-wait "${sigio_ready}" "${sigio_hit}" &
sigio_pid=$!
tries=0
while [ "${tries}" -lt 50 ] && [ ! -e "${sigio_ready}" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_exists "${sigio_ready}"
my_pgrp=$(ps -o pgid= -p "${sigio_pid}" | tr -d ' ')
"${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
    "${root}/uproc/sub1/jail.exec" "${JFTEST}" proc-probe sigio-pgrp "${my_pgrp}" ||
    fail "sigio-pgrp inside sub1 failed"
expect_absent "${sigio_hit}"
"${JFTEST}" enter-as 65534 65534 "${root}/uproc/jail.pids" \
    "${JFTEST}" proc-probe sigio-pgrp "${my_pgrp}" ||
    fail "sigio-pgrp in same domain failed"
tries=0
while [ "${tries}" -lt 40 ] && [ ! -e "${sigio_hit}" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_exists "${sigio_hit}"
kill "${sigio_pid}" 2>/dev/null || true
wait "${sigio_pid}" 2>/dev/null || true
rm -rf "${sigio_dir}"
sigio_dir=""
# Cached procfs access must still respect security.ps_showallprocs=0 across UIDs.
orig_showall=$(sysctl -n security.ps_showallprocs)
showall_saved=1
sysctl security.ps_showallprocs=0 >/dev/null
"${JFTEST}" readlink "/proc/$$/file" >/dev/null || fail "root warm /proc/self/file failed"
"${JFTEST}" readlink "/proc/$$/jail" >/dev/null || fail "root warm /proc/self/jail failed"
expect_error "ps_showallprocs=0 hides warmed /proc/root stat from nobody" \
    "No such file or directory" \
    "${JFTEST}" run-as 65534 65534 /usr/bin/stat "/proc/$$"
expect_error "ps_showallprocs=0 hides warmed /proc/root/file from nobody" \
    "No such file or directory" \
    "${JFTEST}" run-as 65534 65534 "${JFTEST}" readlink "/proc/$$/file"
expect_error "ps_showallprocs=0 hides warmed /proc/root/jail from nobody" \
    "No such file or directory" \
    "${JFTEST}" run-as 65534 65534 "${JFTEST}" readlink "/proc/$$/jail"
sysctl "security.ps_showallprocs=${orig_showall}" >/dev/null
showall_saved=0
# Outer parent nobody can still inspect and kill child domain process.
"${JFTEST}" enter-as 65534 65534 "${root}/uproc/jail.pids" \
    "${JFTEST}" proc-probe kill "${sib_npid}" || fail "outer nobody kill child failed"
"${JFTEST}" enter-as 65534 65534 "${root}/uproc/jail.pids" \
    "${JFTEST}" proc-probe sysctl "${sib_npid}" || fail "outer nobody sysctl child failed"
expect_eq "outer nobody reads child /proc/pid/jail" \
    "$("${JFTEST}" enter-as 65534 65534 "${root}/uproc/jail.pids" \
       "${JFTEST}" readlink "/proc/${sib_npid}/jail")" \
    "${root}/uproc/sub2"
# Invisible parent PID is masked to 0 in getppid(), ps/kinfo_proc, and /proc/status.
expect_eq "proc iso masks outer getppid() to 0" \
    "$("${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
       "${root}/uproc/sub1/jail.exec" "${JFTEST}" ppid)" "0"
expect_eq "proc iso masks outer ps ppid and /proc/status ppid to 0" \
    "$("${JFTEST}" run-as 65534 65534 "${JFTEST}" exec-enter \
       "${root}/uproc/sub1/jail.exec" /bin/sh -c \
       'p1=$(ps -o ppid= -p $$ | tr -d " "); p2=$(awk "{print \$3}" /proc/$$/status); c1=$('"'${JFTEST}'"' ppid); [ "$c1" = "$$" ] && echo "$p1:$p2:child-ok"')" \
    "0:0:child-ok"
# Outer domain still sees real non-zero ppid of child domain process.
sib_outer_ppid=$(ps -o ppid= -p "${sib_npid}" | tr -d ' ')
sib_status_ppid=$(awk '{print $3}' "/proc/${sib_npid}/status")
[ "${sib_outer_ppid}" -gt 0 ] || fail "outer ps ppid for sub2 should be >0, got '${sib_outer_ppid}'"
expect_eq "outer /proc/status ppid matches ps" "${sib_status_ppid}" "${sib_outer_ppid}"
"${JFTEST}" run-as 65534 65534 "${JFTEST}" write "${root}/uproc/sub2/jail.kill" "1"
kill "${host_npid}" 2>/dev/null || true
wait "${sib_npid}" "${host_npid}" 2>/dev/null || true
wait_populated "${root}/uproc" 0
rmdir "${root}/uproc/sub1" "${root}/uproc/sub2" "${root}/uproc"

# Multi-level proc nesting & max depth 32 (33rd returns ELOOP).
mkdir "${root}/dp"
dp_cur="${root}/dp"
i=1
while [ "${i}" -le 32 ]; do
	dp_cur="${dp_cur}/l${i}"
	mkdir "${dp_cur}"
	printf 'proc\n' > "${dp_cur}/jail.isolation"
	i=$((i + 1))
done
"${JFTEST}" exec-enter "${dp_cur}/jail.exec" /usr/bin/true ||
    fail "32-level nested proc domain failed"
mkdir "${dp_cur}/l33"
touch "${dp_cur}/l33/jail.isolation"
expect_error "33-level proc domain returns ELOOP" \
    "Too many levels of symbolic links" \
    "${JFTEST}" write "${dp_cur}/l33/jail.isolation" "proc"
# Verify l1 sees l2 sleeper while l2 cannot see l1 sleeper.
"${JFTEST}" exec-enter "${root}/dp/l1/jail.exec" /bin/sleep 30 &
d1_pid=$!
"${JFTEST}" exec-enter "${root}/dp/l1/l2/jail.exec" /bin/sleep 30 &
d2_pid=$!
tries=0
while [ "${tries}" -lt 50 ] && \
    ! { grep -qx "${d1_pid}" "${root}/dp/l1/jail.pids" && \
        grep -qx "${d2_pid}" "${root}/dp/l1/l2/jail.pids"; }; do
	sleep 0.05
	tries=$((tries + 1))
done
"${JFTEST}" exec-enter "${root}/dp/l1/jail.exec" \
    "${JFTEST}" proc-probe sysctl "${d2_pid}" || fail "l1 could not see child l2"
expect_error "l2 cannot see ancestor l1" "No such process" \
    "${JFTEST}" exec-enter "${root}/dp/l1/l2/jail.exec" \
    "${JFTEST}" proc-probe sysctl "${d1_pid}"
"${JFTEST}" write "${root}/dp/jail.kill" "1"
wait "${d1_pid}" "${d2_pid}" 2>/dev/null || true
wait_populated "${root}/dp" 0
rmdir "${dp_cur}/l33"
i=32
while [ "${i}" -ge 1 ]; do
	rmdir "${dp_cur}"
	dp_cur="${dp_cur%/l${i}}"
	i=$((i - 1))
done
rmdir "${root}/dp"

# Composition with jail.root: allow_sysvipc preserved unless noipc; + proc child.
mkdir "${root}/j3b"
printf 'allow_sysvipc = 1\n' > "${root}/j3b/jail.conf"
printf '%s\n' "${jroot}" > "${root}/j3b/jail.root"
"${JFTEST}" exec-enter "${root}/j3b/jail.exec" /jftest sysv shm ||
    fail "traditional jail with allow_sysvipc=1 blocked sysv shm"
mkdir "${root}/j3b/noipc_c" "${root}/j3b/novs_c" "${root}/j3b/pchild"
printf 'noipc\n' > "${root}/j3b/noipc_c/jail.capability"
expect_error "jail.root + noipc blocks sysv shm" "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/j3b/noipc_c/jail.exec" /jftest sysv shm
printf 'novarsym_user\n' > "${root}/j3b/novs_c/jail.capability"
"${JFTEST}" exec-enter "${root}/j3b/novs_c/jail.exec" \
    /jftest varsym prison "jf_pr_$$" "1" ||
    fail "novarsym_user unexpectedly blocked VARSYM_PRISON in jail"
expect_error "jail.root + novarsym_user blocks VARSYM_USER" \
    "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/j3b/novs_c/jail.exec" \
    /jftest varsym user "jf_pu_$$" "1"
printf 'proc\n' > "${root}/j3b/pchild/jail.isolation"
"${JFTEST}" exec-enter "${root}/j3b/jail.exec" /bin/sleep 30 &
j3b_pid=$!
tries=0
while [ "${tries}" -lt 50 ] && ! grep -qx "${j3b_pid}" "${root}/j3b/jail.pids"; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_eq "jail.root + proc child sees jail marker" \
    "$("${JFTEST}" exec-enter "${root}/j3b/pchild/jail.exec" /bin/cat /marker)" \
    "in-jroot-1"
expect_error "jail.root + proc child isolated from parent jail proc" \
    "Operation not permitted" \
    "${JFTEST}" exec-enter "${root}/j3b/pchild/jail.exec" \
    /jftest proc-probe kill "${j3b_pid}"
"${JFTEST}" write "${root}/j3b/jail.kill" "1"
wait "${j3b_pid}" 2>/dev/null || true
wait_populated "${root}/j3b" 0
rmdir "${root}/j3b/noipc_c" "${root}/j3b/novs_c" "${root}/j3b/pchild" "${root}/j3b"

echo "--- 6h. Stage 3B: /proc/<pid>/jail, Codex sandbox, and 3B stress"
expect_eq "/proc/curproc/jail in root ns" \
    "$("${JFTEST}" readlink /proc/curproc/jail)" "${root}"
expect_eq "/proc/self/jail in root ns" \
    "$("${JFTEST}" readlink "/proc/$$/jail")" "${root}"

mkdir "${root}/pns" "${root}/pns/deep"
expect_eq "/proc/curproc/jail in pns" \
    "$("${JFTEST}" enter "${root}/pns/jail.pids" "${JFTEST}" readlink /proc/curproc/jail)" \
    "${root}/pns"

# Tie-break at same depth: oldest mount wins.
mount -t jailfs / "${other}"
expect_eq "same-depth tie keeps oldest mount" \
    "$("${JFTEST}" readlink /proc/curproc/jail)" "${root}"
unmount_checked "${other}"

# Deeper subtree mount wins and is directly usable; unmount reverts cleanly.
mount -t jailfs /pns "${submnt}"
expect_eq "deeper mount wins for pns" \
    "$("${JFTEST}" enter "${root}/pns/jail.pids" "${JFTEST}" readlink /proc/curproc/jail)" \
    "${submnt}"
expect_eq "deeper mount wins for pns/deep" \
    "$("${JFTEST}" enter "${root}/pns/deep/jail.pids" "${JFTEST}" readlink /proc/curproc/jail)" \
    "${submnt}/deep"
expect_eq "root ns still uses root mount" \
    "$("${JFTEST}" readlink /proc/curproc/jail)" "${root}"
"${JFTEST}" enter "${root}/pns/jail.pids" /bin/mkdir /proc/curproc/jail/via_proc ||
    fail "mkdir via /proc/curproc/jail failed"
expect_exists "${root}/pns/via_proc"
rmdir "${root}/pns/via_proc"
unmount_checked "${submnt}"
expect_eq "unmount deeper mount reverts to root mount" \
    "$("${JFTEST}" enter "${root}/pns/jail.pids" "${JFTEST}" readlink /proc/curproc/jail)" \
    "${root}/pns"
# Deeper mount behind 0700 dir wins for root, falls back to shallower for nobody.
inacc_dir=$(mktemp -d /tmp/jfinacc.XXXXXX)
chmod 0700 "${inacc_dir}"
mkdir "${inacc_dir}/sub"
mount -t jailfs /pns "${inacc_dir}/sub"
chown 65534:65534 "${root}/pns" "${root}/pns/jail.pids"
expect_eq "deeper mount in 0700 dir wins for root" \
    "$("${JFTEST}" enter "${root}/pns/jail.pids" "${JFTEST}" readlink /proc/curproc/jail)" \
    "${inacc_dir}/sub"
expect_eq "deeper mount in 0700 dir falls back for nobody" \
    "$("${JFTEST}" enter-as 65534 65534 "${root}/pns/jail.pids" "${JFTEST}" readlink /proc/curproc/jail)" \
    "${root}/pns"
unmount_checked "${inacc_dir}/sub"
rm -rf "${inacc_dir}"
inacc_dir=""
rmdir "${root}/pns/deep" "${root}/pns"

# /proc/<pid>/jail respects jail.visibility on target path.
mkdir "${root}/pvis" "${root}/pvis_ok"
cat > "${root}/pvis/jail.visibility" <<EOF
/bin rx
/lib rx
/usr/lib rx
/libexec rx
${jftest_dir} rx
/proc r
EOF
"${JFTEST}" exec-enter "${root}/pvis/jail.exec" \
    /bin/sh -c '[ -L /proc/curproc/jail ]' ||
    fail "lstat /proc/curproc/jail failed under visibility"
expect_error "/proc/curproc/jail hidden by vis" "No such file or directory" \
    "${JFTEST}" exec-enter "${root}/pvis/jail.exec" \
    "${JFTEST}" readlink /proc/curproc/jail
cat > "${root}/pvis_ok/jail.visibility" <<EOF
/bin rx
/lib rx
/usr/lib rx
/libexec rx
${jftest_dir} rx
/proc r
${root}/pvis_ok rw
EOF
expect_eq "/proc/curproc/jail visible when target exposed" \
    "$("${JFTEST}" exec-enter "${root}/pvis_ok/jail.exec" \
       "${JFTEST}" readlink /proc/curproc/jail)" \
    "${root}/pvis_ok"
rmdir "${root}/pvis" "${root}/pvis_ok"

# Inside jail.root without inner jailfs mount: lstat succeeds, readlink ENOENT.
mkdir -p "${jroot}/proc"
mount -t procfs procfs "${jroot}/proc"
mkdir "${root}/jproc"
printf '%s\n' "${jroot}" > "${root}/jproc/jail.root"
"${JFTEST}" exec-enter "${root}/jproc/jail.exec" \
    /bin/sh -c '[ -L /proc/curproc/jail ]' ||
    fail "lstat /proc/curproc/jail failed in jail.root"
expect_error "/proc/curproc/jail ENOENT inside jail.root" \
    "No such file or directory" \
    "${JFTEST}" exec-enter "${root}/jproc/jail.exec" \
    /jftest readlink /proc/curproc/jail
rmdir "${root}/jproc"
unmount_checked "${jroot}/proc"
rmdir "${jroot}/proc"

# End-to-end unprivileged Codex sandbox via /proc/curproc/jail.
codex_tmp=$(mktemp -d /tmp/codex_sb.XXXXXX)
chmod 0755 "${codex_tmp}"
mkdir -p "${codex_tmp}/ws/.git" "${codex_tmp}/tmp"
printf 'ok\n' > "${codex_tmp}/ws/ok.txt"
printf 'ref: refs/heads/main\n' > "${codex_tmp}/ws/.git/HEAD"
printf 'top-secret\n' > "${codex_tmp}/secret.txt"
chown -R 65534:65534 "${codex_tmp}"
mkdir "${root}/codex_u"
chown 65534:65534 "${root}/codex_u" "${root}/codex_u/jail.pids"
"${JFTEST}" enter-as 65534 65534 "${root}/codex_u/jail.pids" /bin/sleep 30 &
outer_npid=$!
tries=0
while [ "${tries}" -lt 50 ] && ! grep -qx "${outer_npid}" "${root}/codex_u/jail.pids"; do
	sleep 0.05
	tries=$((tries + 1))
done
cat > "${codex_tmp}/inner.sh" <<IEOF
#!/bin/sh
set -eu
must_fail() {
	mf_desc=\$1
	mf_want=\$2
	shift 2
	mf_err='${codex_tmp}/tmp/err.txt'
	if "\$@" 2>"\${mf_err}"; then
		echo "FAIL: \${mf_desc}: unexpectedly succeeded" >&2
		exit 1
	fi
	if ! grep -q "\${mf_want}" "\${mf_err}"; then
		echo "FAIL: \${mf_desc}: expected '\${mf_want}', got '\$(cat "\${mf_err}")'" >&2
		exit 1
	fi
}
echo edited > '${codex_tmp}/ws/new.txt'
must_fail "codex .git/HEAD RO" "Permission denied" \
    /bin/sh -c "echo bad > '${codex_tmp}/ws/.git/HEAD'"
must_fail "codex secret hidden" "No such file or directory" \
    /bin/cat '${codex_tmp}/secret.txt'
must_fail "codex nonet" "Operation not permitted" \
    '${JFTEST}' socket inet
must_fail "codex noipc sysv" "Operation not permitted" \
    '${JFTEST}' sysv shm
must_fail "codex noipc mqueue" "Operation not permitted" \
    '${JFTEST}' mqueue "/cx_mq_$$"
must_fail "codex shm_open hidden" "No such file or directory" \
    '${JFTEST}' shm-open "/cx_shm_$$"
must_fail "codex novarsym_user" "Operation not permitted" \
    '${JFTEST}' varsym user "cx_u_$$" 1
must_fail "codex proc kill" "Operation not permitted" \
    '${JFTEST}' proc-probe kill '${outer_npid}'
must_fail "codex proc sigcont" "Operation not permitted" \
    '${JFTEST}' proc-probe sigcont '${outer_npid}'
must_fail "codex proc ptrace" "No such process" \
    '${JFTEST}' proc-probe ptrace '${outer_npid}'
must_fail "codex proc sysctl" "No such process" \
    '${JFTEST}' proc-probe sysctl '${outer_npid}'
must_fail "codex proc args" "No such process" \
    '${JFTEST}' proc-probe args '${outer_npid}'
must_fail "codex proc pathname" "No such process" \
    '${JFTEST}' proc-probe pathname '${outer_npid}'
must_fail "codex proc getaff" "No such process" \
    '${JFTEST}' proc-probe getaff '${outer_npid}'
must_fail "codex proc fsetown" "Operation not permitted" \
    '${JFTEST}' proc-probe fsetown '${outer_npid}'
must_fail "codex /proc/curproc/jail hidden" "No such file or directory" \
    '${JFTEST}' readlink /proc/curproc/jail
IEOF
chmod 0755 "${codex_tmp}/inner.sh"
chown 65534:65534 "${codex_tmp}/inner.sh"
"${JFTEST}" enter-as 65534 65534 "${root}/codex_u/jail.pids" /bin/sh -e -c "
	myns=\$('${JFTEST}' readlink /proc/curproc/jail)
	[ \"\${myns}\" = '${root}/codex_u' ]
	mkdir \"\${myns}/run1\"
	printf 'transient = 1\n' > \"\${myns}/run1/jail.conf\"
	printf 'proc\n' > \"\${myns}/run1/jail.isolation\"
	printf 'nonet noipc novarsym_user\n' > \"\${myns}/run1/jail.capability\"
	cat > \"\${myns}/run1/jail.visibility\" <<VEOF
/bin rx
/usr/bin rx
/lib rx
/usr/lib rx
/libexec rx
${jftest_dir} rx
/proc r
/dev/null rw
${codex_tmp}/inner.sh rx
${codex_tmp}/ws rwc
${codex_tmp}/ws/.git r
${codex_tmp}/tmp rwc
VEOF
	'${JFTEST}' exec-enter \"\${myns}/run1/jail.exec\" '${codex_tmp}/inner.sh'
	t=0
	while [ \"\${t}\" -lt 50 ] && [ -e \"\${myns}/run1\" ]; do
		sleep 0.05; t=\$((t + 1))
	done
	[ ! -e \"\${myns}/run1\" ]
	mkdir \"\${myns}/run2\"
	printf 'transient = 1\n' > \"\${myns}/run2/jail.conf\"
	printf 'proc\n' > \"\${myns}/run2/jail.isolation\"
	'${JFTEST}' exec-enter \"\${myns}/run2/jail.exec\" /bin/sleep 30 &
	r2_pid=\$!
	t=0
	while [ \"\${t}\" -lt 50 ] && ! grep -qx \"\${r2_pid}\" \"\${myns}/run2/jail.pids\" 2>/dev/null; do
		sleep 0.05; t=\$((t + 1))
	done
	echo 1 > \"\${myns}/run2/jail.kill\"
	wait \"\${r2_pid}\" 2>/dev/null || true
	t=0
	while [ \"\${t}\" -lt 50 ] && [ -e \"\${myns}/run2\" ]; do
		sleep 0.05; t=\$((t + 1))
	done
	[ ! -e \"\${myns}/run2\" ]
" || fail "unprivileged Codex sandbox workflow failed"
expect_eq "Codex sandbox allowed workspace write" \
    "$(cat "${codex_tmp}/ws/new.txt")" "edited"
expect_eq "Codex sandbox protected .git/HEAD" \
    "$(cat "${codex_tmp}/ws/.git/HEAD")" "ref: refs/heads/main"
kill "${outer_npid}" 2>/dev/null || true
wait "${outer_npid}" 2>/dev/null || true
wait_populated "${root}/codex_u" 0
rmdir "${root}/codex_u"
rm -rf "${codex_tmp}"
codex_tmp=""

# 2-CPU concurrent Stage 3B stress: proc isolation + /proc/curproc/jail + mount churn.
mkdir "${root}/stress3b"
stress3b_worker() {
	s3_tag=$1
	s3_i=0
	while [ "${s3_i}" -lt 15 ]; do
		s3_d="${root}/stress3b/${s3_tag}_${s3_i}"
		mkdir "${s3_d}" || return 1
		printf 'transient = 1\n' > "${s3_d}/jail.conf" || return 1
		printf 'proc\n' > "${s3_d}/jail.isolation" || return 1
		"${JFTEST}" exec-enter "${s3_d}/jail.exec" \
		    "${JFTEST}" readlink /proc/curproc/jail >/dev/null || return 1
		s3_i=$((s3_i + 1))
	done
}
stress3b_mounter() {
	s3_m=0
	while [ "${s3_m}" -lt 15 ]; do
		mount -t jailfs /stress3b "${submnt}" || return 1
		umount "${submnt}" || return 1
		s3_m=$((s3_m + 1))
	done
}
stress3b_worker p1 &
s3_w1=$!
stress3b_worker p2 &
s3_w2=$!
stress3b_mounter &
s3_wm=$!
wait "${s3_w1}" || fail "Stage 3B stress worker 1 failed"
wait "${s3_w2}" || fail "Stage 3B stress worker 2 failed"
wait "${s3_wm}" || fail "Stage 3B stress mounter failed"
tries=0
while [ "${tries}" -lt 80 ]; do
	rem=$(ls "${root}/stress3b" | grep -c '^p[12]_' || true)
	[ "${rem}" -eq 0 ] && break
	sleep 0.05
	tries=$((tries + 1))
done
expect_eq "all Stage 3B stress transient nodes evicted" \
    "$(ls "${root}/stress3b" | grep -c '^p[12]_' || true)" "0"
rmdir "${root}/stress3b"

echo "--- 6i. init = 1 domain reaper, orphan reparenting, and ESHUTDOWN"
wait_line_in() {
	wl_tries=0
	while [ "${wl_tries}" -lt 80 ] && ! grep -qx "$1" "$2" 2>/dev/null; do
		sleep 0.05
		wl_tries=$((wl_tries + 1))
	done
	grep -qx "$1" "$2" 2>/dev/null || fail "timeout waiting for '$1' in $2"
}

init_tmp=$(mktemp -d /tmp/jfinit.XXXXXX)
chmod 0755 "${init_tmp}"

# jail.conf init=0|1 parsing & non-isolation-root rejection (not a boundary).
mkdir "${root}/init_plain" "${root}/init_cap"
printf 'init = 0\n' > "${root}/init_plain/jail.conf"
expect_eq "init=0 omitted on read" "$(cat "${root}/init_plain/jail.conf")" ""
printf 'init = 1\n' > "${root}/init_plain/jail.conf"
expect_eq "init=1 read back" "$(cat "${root}/init_plain/jail.conf")" "init = 1"
expect_error "init=2 rejected" "Invalid argument" \
    "${JFTEST}" write "${root}/init_plain/jail.conf" "init = 2"
expect_eq "init=1 preserved after error" "$(cat "${root}/init_plain/jail.conf")" \
    "init = 1"
expect_absent "${root}/init_plain/jail.exec"
expect_error "plain init=1 seal via mkdir EINVAL" "Invalid argument" \
    mkdir "${root}/init_plain/sub"
expect_error "plain init=1 seal via pids EINVAL" "Invalid argument" \
    "${JFTEST}" write "${root}/init_plain/jail.pids" "0"
rmdir "${root}/init_plain"

printf 'init = 1\n' > "${root}/init_cap/jail.conf"
printf 'nonet\n' > "${root}/init_cap/jail.capability"
expect_exists "${root}/init_cap/jail.exec"
expect_error "cap-only init=1 exec EINVAL" "Invalid argument" \
    "${JFTEST}" exec-enter "${root}/init_cap/jail.exec" /usr/bin/true
rm "${root}/init_cap/jail.conf"
rmdir "${root}/init_cap"

# proc + init=1: init moves outward into capsub, orphan reparents & is reaped,
# worker exit status preserved, init exit SIGKILLs survivors -> ESHUTDOWN.
mkdir "${root}/init_p"
printf 'init = 1\n' > "${root}/init_p/jail.conf"
printf 'proc\n' > "${root}/init_p/jail.isolation"
mkdir "${root}/init_p/capsub"
printf 'nonet\n' > "${root}/init_p/capsub/jail.capability"
"${JFTEST}" exec-enter "${root}/init_p/jail.exec" \
    "${JFTEST}" exec-enter "${root}/init_p/capsub/jail.exec" \
    "${JFTEST}" init-reap "${init_tmp}/a.ready" "${init_tmp}/a.reaped" \
    "${init_tmp}/a.stop" &
a_pid=$!
wait_file_nonempty "${init_tmp}/a.ready"
expect_eq "init pid matches launcher child" "$(cat "${init_tmp}/a.ready")" "${a_pid}"
expect_member "${root}/init_p/capsub" "${a_pid}"
expect_error "existing reaper owner blocked from init=1" \
    "Operation not permitted" \
    "${JFTEST}" reap-acquire-exec "${root}/init_p/jail.exec" /usr/bin/true
expect_error "unrelated supervisor child blocked from init=1" \
    "Operation not permitted" \
    "${JFTEST}" reap-fork-exec "${root}/init_p/jail.exec" /usr/bin/true

"${JFTEST}" exec-enter "${root}/init_p/jail.exec" \
    "${JFTEST}" orphan-spawn "${init_tmp}/c.info" "${a_pid}" 42 &
b1_pid=$!
rc=0
wait "${b1_pid}" || rc=$?
expect_eq "worker B1 outer waitpid exit status" "${rc}" "42"
wait_file_nonempty "${init_tmp}/c.info"
c_pid=$(awk '{print $1}' "${init_tmp}/c.info")
expect_eq "orphan C reparented to domain init A" \
    "$(awk '{print $2}' "${init_tmp}/c.info")" "${a_pid}"
wait_line_in "${c_pid}" "${init_tmp}/a.reaped"

"${JFTEST}" exec-enter "${root}/init_p/jail.exec" \
    /bin/sh -c 'sleep 60 & exec sleep 60' &
b2_pid=$!
wait_line_in "${b2_pid}" "${root}/init_p/jail.pids"
touch "${init_tmp}/a.stop"
wait "${a_pid}" || fail "init A exited non-zero"
rc=0
wait "${b2_pid}" || rc=$?
expect_eq "worker B2 SIGKILLed when init A exited" "${rc}" "137"
wait_populated "${root}/init_p" 0
expect_error "dead init domain rejects jail.exec ESHUTDOWN" \
    "Can't send after socket shutdown" \
    "${JFTEST}" write "${root}/init_p/jail.exec" "1"
expect_error "dead init domain rejects mkdir ESHUTDOWN" \
    "Can't send after socket shutdown" \
    mkdir "${root}/init_p/after_dead"
rmdir "${root}/init_p/capsub" "${root}/init_p"

# Nested init=1 domains (ni1 -> ni2): skipping unstarted outer fails EINVAL;
# inner init death kills only inner, outer init death kills outer.
mkdir "${root}/ni1"
printf 'init = 1\n' > "${root}/ni1/jail.conf"
printf 'proc\n' > "${root}/ni1/jail.isolation"
mkdir "${root}/ni1/ni2"
printf 'init = 1\n' > "${root}/ni1/ni2/jail.conf"
printf 'proc\n' > "${root}/ni1/ni2/jail.isolation"
expect_error "crossing two unstarted init=1 domains EINVAL" "Invalid argument" \
    "${JFTEST}" exec-enter "${root}/ni1/ni2/jail.exec" /usr/bin/true
"${JFTEST}" exec-enter "${root}/ni1/jail.exec" \
    "${JFTEST}" init-reap "${init_tmp}/n1.ready" "${init_tmp}/n1.reaped" \
    "${init_tmp}/n1.stop" &
n1_pid=$!
wait_file_nonempty "${init_tmp}/n1.ready"
"${JFTEST}" exec-enter "${root}/ni1/jail.exec" /bin/sleep 60 &
w1_pid=$!
"${JFTEST}" exec-enter "${root}/ni1/ni2/jail.exec" \
    "${JFTEST}" init-reap "${init_tmp}/n2.ready" "${init_tmp}/n2.reaped" \
    "${init_tmp}/n2.stop" &
n2_pid=$!
wait_file_nonempty "${init_tmp}/n2.ready"
"${JFTEST}" exec-enter "${root}/ni1/ni2/jail.exec" /bin/sleep 60 &
w2_pid=$!
wait_line_in "${w2_pid}" "${root}/ni1/ni2/jail.pids"
touch "${init_tmp}/n2.stop"
wait "${n2_pid}" || fail "nested init A2 failed"
rc=0
wait "${w2_pid}" || rc=$?
expect_eq "nested W2 SIGKILLed on A2 exit" "${rc}" "137"
wait_populated "${root}/ni1/ni2" 0
expect_error "dead nested ni2 rejects jail.exec ESHUTDOWN" \
    "Can't send after socket shutdown" \
    "${JFTEST}" write "${root}/ni1/ni2/jail.exec" "1"
kill -0 "${n1_pid}" 2>/dev/null || fail "outer init A1 killed by inner exit"
kill -0 "${w1_pid}" 2>/dev/null || fail "outer worker W1 killed by inner exit"
touch "${init_tmp}/n1.stop"
wait "${n1_pid}" || fail "outer init A1 failed"
rc=0
wait "${w1_pid}" || rc=$?
expect_eq "outer W1 SIGKILLed on A1 exit" "${rc}" "137"
wait_populated "${root}/ni1" 0
rmdir "${root}/ni1/ni2" "${root}/ni1"

# Unprivileged (nobody) proc + init=1 + transient=1 auto-evict.
mkdir "${root}/init_u" "${init_tmp}/u"
chown 65534:65534 "${root}/init_u" "${init_tmp}/u"
"${JFTEST}" run-as 65534 65534 /bin/sh -eu -c "
	mkdir '${root}/init_u/run'
	printf 'transient = 1\ninit = 1\n' > '${root}/init_u/run/jail.conf'
	printf 'proc\n' > '${root}/init_u/run/jail.isolation'
	'${JFTEST}' exec-enter '${root}/init_u/run/jail.exec' \
	    '${JFTEST}' init-reap '${init_tmp}/u/r' '${init_tmp}/u/rp' \
	    '${init_tmp}/u/st' &
	ua=\$!
	t=0; while [ \"\$t\" -lt 80 ] && [ ! -s '${init_tmp}/u/r' ]; do sleep 0.05; t=\$((t+1)); done
	[ -s '${init_tmp}/u/r' ]
	'${JFTEST}' exec-enter '${root}/init_u/run/jail.exec' /bin/sleep 60 &
	ub=\$!
	t=0; while [ \"\$t\" -lt 80 ] && ! grep -qx \"\$ub\" '${root}/init_u/run/jail.pids'; do sleep 0.05; t=\$((t+1)); done
	touch '${init_tmp}/u/st'
	wait \"\$ua\"
	rc=0; wait \"\$ub\" || rc=\$?
	[ \"\$rc\" -eq 137 ]
" || fail "unprivileged init=1 + transient=1 workflow failed"
tries=0
while [ "${tries}" -lt 80 ] && [ -e "${root}/init_u/run" ]; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_absent "${root}/init_u/run"
rmdir "${root}/init_u"

# Traditional jail.root + init=1 via jail-attach (jexec) & first-entry race.
mkdir "${root}/jinit"
printf '%s\n' "${jroot}" > "${root}/jinit/jail.root"
printf 'init = 1\n' > "${root}/jinit/jail.conf"
ji_jid=$(cat "${root}/jinit/jail.id")
"${JFTEST}" jail-attach "${ji_jid}" \
    /jftest init-reap /tmp/ji.ready /tmp/ji.reaped /tmp/ji.stop &
ja_pid=$!
wait_file_nonempty "${jroot}/tmp/ji.ready"
"${JFTEST}" jail-attach "${ji_jid}" /bin/sleep 60 &
jb_pid=$!
wait_line_in "${jb_pid}" "${root}/jinit/jail.pids"
touch "${jroot}/tmp/ji.stop"
wait "${ja_pid}" || fail "jail.root init A failed"
rc=0
wait "${jb_pid}" || rc=$?
expect_eq "jail.root worker B SIGKILLed on init exit" "${rc}" "137"
wait_populated "${root}/jinit" 0
expect_error "dead jail.root init rejects jail-attach ESHUTDOWN" \
    "Can't send after socket shutdown" \
    "${JFTEST}" jail-attach "${ji_jid}" /bin/sh -c 'exit 0'
rm -f "${jroot}/tmp/ji.ready" "${jroot}/tmp/ji.reaped" "${jroot}/tmp/ji.stop"
rmdir "${root}/jinit"

mkdir "${root}/init_pjoin" "${root}/init_leg"
printf 'init = 1\n' > "${root}/init_pjoin/jail.conf"
printf 'proc\n' > "${root}/init_pjoin/jail.isolation"
rm -f "${init_tmp}/pj.ack"
"${JFTEST}" parent-join-ebusy "${root}/init_pjoin/jail.exec" \
    "${init_tmp}/pj.ready" "${init_tmp}/pj.stop" >"${init_tmp}/pj.ack" || true
touch "${init_tmp}/pj.stop"
expect_eq "parent-of-init join rejected EBUSY" \
    "$(cat "${init_tmp}/pj.ack" 2>/dev/null || true)" "ebusy-ok"
echo 1 > "${root}/init_pjoin/jail.kill"
wait_populated "${root}/init_pjoin" 0
rmdir "${root}/init_pjoin"

# Legacy jail(2) entering an init=1 legacy_parent installs init & enforces ESHUTDOWN.
printf 'init = 1\n' > "${root}/init_leg/jail.conf"
printf 'proc\n' > "${root}/init_leg/jail.isolation"
sysctl kern.jailns.legacy_parent=/init_leg >/dev/null
"${JFTEST}" jail-call v1 "${jroot}" leginit1 none \
    /jftest init-reap /tmp/li.ready /tmp/li.reaped /tmp/li.stop &
li_a=$!
wait_file_nonempty "${jroot}/tmp/li.ready"
"${JFTEST}" jail-call v1 "${jroot}" leginit2 none /bin/sleep 60 &
li_b=$!
tries=0
while [ "${tries}" -lt 80 ] && [ "$(ls "${root}/init_leg" | grep -c '^[0-9]' || true)" -lt 2 ]; do
	sleep 0.05
	tries=$((tries + 1))
done
touch "${jroot}/tmp/li.stop"
wait "${li_a}" || fail "legacy init=1 first jail(2) failed"
rc=0
wait "${li_b}" || rc=$?
expect_eq "legacy init=1 second jail(2) SIGKILLed on init exit" "${rc}" "137"
wait_populated "${root}/init_leg" 0
expect_error "dead legacy_parent init=1 rejects jail(2) ESHUTDOWN" \
    "Can't send after socket shutdown" \
    "${JFTEST}" jail-call v1 "${jroot}" leginit3 none /bin/sh -c 'exit 0'
sysctl "kern.jailns.legacy_parent=${orig_legacy_parent}" >/dev/null
rm -f "${jroot}/tmp/li.ready" "${jroot}/tmp/li.reaped" "${jroot}/tmp/li.stop"
tries=0
while [ "${tries}" -lt 80 ] && [ "$(ls "${root}/init_leg" | grep -c '^[0-9]' || true)" -gt 0 ]; do
	sleep 0.05
	tries=$((tries + 1))
done
rmdir "${root}/init_leg"

mkdir "${root}/init_race"
ri=0
while [ "${ri}" -lt 6 ]; do
	rd="${root}/init_race/r_${ri}"
	mkdir "${rd}"
	printf 'transient = 1\ninit = 1\n' > "${rd}/jail.conf"
	printf 'proc\n' > "${rd}/jail.isolation"
	rm -f "${init_tmp}/r1" "${init_tmp}/r2" "${init_tmp}/rstop"
	"${JFTEST}" exec-enter "${rd}/jail.exec" \
	    "${JFTEST}" init-contend "${init_tmp}/r1" "${init_tmp}/rstop" &
	rp1=$!
	"${JFTEST}" exec-enter "${rd}/jail.exec" \
	    "${JFTEST}" init-contend "${init_tmp}/r2" "${init_tmp}/rstop" &
	rp2=$!
	wait_file_nonempty "${init_tmp}/r1"
	wait_file_nonempty "${init_tmp}/r2"
	r1=$(cat "${init_tmp}/r1")
	r2=$(cat "${init_tmp}/r2")
	roles=$(printf '%s\n%s\n' "${r1}" "${r2}" | sort | tr '\n' ' ' | sed 's/ $//')
	expect_eq "race ${ri} exactly one init and one worker" "${roles}" "init worker"
	touch "${init_tmp}/rstop"
	rc1=0; wait "${rp1}" || rc1=$?
	rc2=0; wait "${rp2}" || rc2=$?
	if [ "${r1}" = "init" ]; then
		expect_eq "race ${ri} init exit 0" "${rc1}" "0"
		expect_eq "race ${ri} worker SIGKILL" "${rc2}" "137"
	else
		expect_eq "race ${ri} worker SIGKILL" "${rc1}" "137"
		expect_eq "race ${ri} init exit 0" "${rc2}" "0"
	fi
	ri=$((ri + 1))
done
tries=0
while [ "${tries}" -lt 80 ] && [ "$(ls "${root}/init_race" | grep -c '^r_' || true)" -gt 0 ]; do
	sleep 0.05
	tries=$((tries + 1))
done
expect_eq "all init_race transient nodes evicted" \
    "$(ls "${root}/init_race" | grep -c '^r_' || true)" "0"
rmdir "${root}/init_race"
rm -rf "${init_tmp}"
init_tmp=""

teardown_jroot "${jroot}"
teardown_jroot "${jroot2}"
jroot=""
jroot2=""

sb_tmp=$(mktemp -d /tmp/jsbox.XXXXXX)
chmod 0755 "${sb_tmp}"

# sb_run <extra visibility rules> <command...>: run in a fresh sandbox that
# exposes the base system plus the given rules.
sb_run() {
	sb_rules=$1
	shift
	mkdir "${root}/sbox"
	cat > "${root}/sbox/jail.visibility" <<EOF
/bin rx
/usr rx
/lib rx
/libexec rx
${jftest_dir} rx
${sb_rules}
EOF
	sb_rc=0
	"${JFTEST}" exec-enter "${root}/sbox/jail.exec" "$@" || sb_rc=$?
	wait_populated "${root}/sbox" 0
	rmdir "${root}/sbox"
	return "${sb_rc}"
}

echo "--- 6j. unix socket access requires w visibility"
mkdir "${sb_tmp}/s"
"${JFTEST}" unix-serve stream "${sb_tmp}/s/stream" 2>"${sb_tmp}/stream.rdy" &
us_stream_pid=$!
"${JFTEST}" unix-serve dgram "${sb_tmp}/s/dgram" 2>"${sb_tmp}/dgram.rdy" &
us_dgram_pid=$!
for us_kind in stream dgram; do
	us_sock="${sb_tmp}/s/${us_kind}"
	tries=0
	while [ "${tries}" -lt 50 ] && ! grep -q '^ready$' "${sb_tmp}/${us_kind}.rdy"; do
		sleep 0.05
		tries=$((tries + 1))
	done
	grep -q '^ready$' "${sb_tmp}/${us_kind}.rdy" ||
	    fail "${us_kind} server: $(cat "${sb_tmp}/${us_kind}.rdy")"
	"${JFTEST}" unix-connect "${us_kind}" "${us_sock}" ||
	    fail "${us_kind} connect without visibility policy failed"
	expect_error "${us_kind} connect with r only" "Permission denied" \
	    sb_run "${sb_tmp}/s r" "${JFTEST}" unix-connect "${us_kind}" "${us_sock}"
	expect_error "${us_kind} connect with rxc" "Permission denied" \
	    sb_run "${sb_tmp}/s rxc" "${JFTEST}" unix-connect "${us_kind}" "${us_sock}"
	expect_error "${us_kind} connect to hidden socket" \
	    "No such file or directory" \
	    sb_run "" "${JFTEST}" unix-connect "${us_kind}" "${us_sock}"
	sb_run "${sb_tmp}/s rw" "${JFTEST}" unix-connect "${us_kind}" "${us_sock}" ||
	    fail "${us_kind} connect with rw failed"
done
kill "${us_stream_pid}" "${us_dgram_pid}" 2>/dev/null || true
wait "${us_stream_pid}" 2>/dev/null || true
wait "${us_dgram_pid}" 2>/dev/null || true
us_stream_pid=""
us_dgram_pid=""

echo "--- 6k. ancestors of visible paths can be stat'ed but not opened"
mkdir -p "${sb_tmp}/a/b/c" "${sb_tmp}/a/hidden" "${sb_tmp}/ab"
echo data > "${sb_tmp}/a/b/c/file"
chmod 0711 "${sb_tmp}/a"
anc="${sb_tmp}/a/b/c r"
for anc_dir in / /tmp "${sb_tmp}" "${sb_tmp}/a" "${sb_tmp}/a/b"; do
	anc_mode=$(stat -f %p "${anc_dir}")
	sb_run "${anc}" /usr/bin/stat -f %i "${anc_dir}" >"${errfile}" 2>&1 ||
	    fail "lstat ancestor ${anc_dir}: $(cat "${errfile}")"
	sb_run "${anc}" /usr/bin/stat -L -f %i "${anc_dir}" >/dev/null 2>&1 ||
	    fail "stat ancestor ${anc_dir}"
	sb_run "${anc}" "${JFTEST}" access exists "${anc_dir}" 2>/dev/null ||
	    fail "access F_OK ancestor ${anc_dir}"
	expect_eq "realpath ancestor ${anc_dir}" \
	    "$(sb_run "${anc}" "${JFTEST}" realpath "${anc_dir}" 2>&1)" "${anc_dir}"
	expect_error "access R_OK ancestor ${anc_dir}" "No such file or directory" \
	    sb_run "${anc}" "${JFTEST}" access read "${anc_dir}"
	expect_error "access X_OK ancestor ${anc_dir}" "No such file or directory" \
	    sb_run "${anc}" "${JFTEST}" access exec "${anc_dir}"
	expect_error "list ancestor ${anc_dir}" "No such file or directory" \
	    sb_run "${anc}" /bin/ls "${anc_dir}"
	expect_error "read ancestor ${anc_dir}" "No such file or directory" \
	    sb_run "${anc}" /bin/cat "${anc_dir}"
	expect_error "chdir ancestor ${anc_dir}" "" \
	    sb_run "${anc}" /bin/sh -c "cd '${anc_dir}'"
	expect_error "chmod ancestor ${anc_dir}" "No such file or directory" \
	    sb_run "${anc}" /bin/chmod 0700 "${anc_dir}"
	expect_eq "mode of ancestor ${anc_dir}" \
	    "$(stat -f %p "${anc_dir}")" "${anc_mode}"
done
expect_eq "relative stat of ancestor through .." \
    "$(sb_run "${anc}x" /bin/sh -c "cd '${sb_tmp}/a/b/c' && stat -f %i ../..")" \
    "$(stat -f %i "${sb_tmp}/a")"
# Siblings, including those sharing a name prefix, stay hidden.
for path in "${sb_tmp}/a/hidden" "${sb_tmp}/ab" "${sb_tmp}/s" /etc \
    "${sb_tmp}/a/nonexistent"; do
	expect_error "stat hidden ${path}" "No such file or directory" \
	    sb_run "${anc}" /usr/bin/stat -f %i "${path}"
	expect_error "access hidden ${path}" "No such file or directory" \
	    sb_run "${anc}" "${JFTEST}" access exists "${path}"
	expect_error "realpath hidden ${path}" "No such file or directory" \
	    sb_run "${anc}" "${JFTEST}" realpath "${path}"
done
sb_run "${sb_tmp}/a/b rwc" /bin/mkdir -p "${sb_tmp}/a/b/new/deep" ||
    fail "mkdir -p below ancestors failed"
expect_exists "${sb_tmp}/a/b/new/deep"

# Every layer has to expose the path or something below it.
mkdir "${root}/outer"
cat > "${root}/outer/jail.visibility" <<EOF
/bin rx
/usr rx
/lib rx
/libexec rx
${jftest_dir} rx
${sb_tmp}/a/b r
EOF
mkdir "${root}/outer/inner"
cat > "${root}/outer/inner/jail.visibility" <<EOF
/bin rx
/usr rx
/lib rx
/libexec rx
${jftest_dir} rx
${sb_tmp}/a/b/c r
${sb_tmp}/ab/x r
EOF
for path in "${sb_tmp}/a" "${sb_tmp}/a/b" "${sb_tmp}/a/b/c/file"; do
	"${JFTEST}" exec-enter "${root}/outer/inner/jail.exec" \
	    /usr/bin/stat -f %i "${path}" >/dev/null 2>&1 ||
	    fail "nested stat ${path}"
done
expect_error "nested open of path narrowed to ancestor" \
    "No such file or directory" "${JFTEST}" exec-enter \
    "${root}/outer/inner/jail.exec" /bin/ls "${sb_tmp}/a/b"
expect_error "inner ancestor hidden by outer policy" \
    "No such file or directory" "${JFTEST}" exec-enter \
    "${root}/outer/inner/jail.exec" /usr/bin/stat -f %i "${sb_tmp}/ab"
wait_populated "${root}/outer" 0
rmdir "${root}/outer/inner" "${root}/outer"

echo "--- 6l. isolated processes cannot type into an outer terminal"
mkdir "${root}/tty" "${root}/ttyfree"
echo proc > "${root}/tty/jail.isolation"
echo noipc > "${root}/ttyfree/jail.capability"
# The outer shell reads whatever the inner command typed into its terminal.
cat > "${sb_tmp}/outer.sh" <<'EOF'
#!/bin/sh
"$@"
echo "inject rc=$?"
if read -t 2 line; then
	echo "outer shell got <${line}>"
else
	echo "outer shell got nothing"
fi
EOF
chmod 0755 "${sb_tmp}/outer.sh"
tty_run() {
	"${JFTEST}" pty-run "${sb_tmp}/outer.sh" "$@" 2>&1 | tr -d '\r'
}
tty_expect() {
	case "$2" in
	*"$3"*) ;;
	*) fail "$1: expected '$3', got '$2'" ;;
	esac
}
tty_expect "injection outside any namespace works" \
    "$(tty_run "${JFTEST}" tty-inject evil)" "outer shell got <evil>"
tty_expect "injection without process isolation is unchanged" \
    "$(tty_run "${JFTEST}" exec-enter "${root}/ttyfree/jail.exec" \
    "${JFTEST}" tty-inject evil)" "outer shell got <evil>"
tty_out=$(tty_run "${JFTEST}" exec-enter "${root}/tty/jail.exec" \
    "${JFTEST}" tty-inject evil)
tty_expect "isolated root cannot inject" "${tty_out}" "TIOCSTI: Operation not permitted"
tty_expect "isolated root injection is not delivered" "${tty_out}" "outer shell got nothing"
tty_out=$(tty_run "${JFTEST}" exec-enter-as 65534 65534 "${root}/tty/jail.exec" \
    "${JFTEST}" tty-inject evil)
tty_expect "isolated user cannot inject" "${tty_out}" "TIOCSTI: Operation not permitted"
tty_expect "isolated user injection is not delivered" "${tty_out}" "outer shell got nothing"
tty_expect "isolated session may use its own terminal" \
    "$("${JFTEST}" exec-enter "${root}/tty/jail.exec" "${JFTEST}" pty-run \
    "${sb_tmp}/outer.sh" "${JFTEST}" tty-inject own 2>&1 | tr -d '\r')" \
    "outer shell got <own>"
mkdir "${root}/tty/in"
echo proc > "${root}/tty/in/jail.isolation"
tty_out=$("${JFTEST}" exec-enter "${root}/tty/jail.exec" "${JFTEST}" pty-run \
    "${sb_tmp}/outer.sh" "${JFTEST}" exec-enter "${root}/tty/in/jail.exec" \
    "${JFTEST}" tty-inject evil 2>&1 | tr -d '\r')
tty_expect "nested domain cannot inject into its parent" "${tty_out}" \
    "TIOCSTI: Operation not permitted"
wait_populated "${root}/tty" 0
wait_populated "${root}/ttyfree" 0
rmdir "${root}/tty/in" "${root}/tty" "${root}/ttyfree"

echo "--- 6m. sandbox script from jailfs(5)"
if [ -r "${JAILFS_MAN}" ]; then
	sed -n '/^\.\\" BEGIN sandbox$/,/^\.\\" END sandbox$/p' "${JAILFS_MAN}" |
	    grep -v '^\.' > "${sb_tmp}/sandbox"
else
	fail "manual page ${JAILFS_MAN} is missing"
fi
[ -s "${sb_tmp}/sandbox" ] || fail "no sandbox script in ${JAILFS_MAN}"
chmod 0755 "${sb_tmp}/sandbox"
mkdir "${sb_tmp}/work" "${root}/sess"
cp "${JFTEST}" "${sb_tmp}/work/jftest"
sb_usr=$(mktemp -d /usr/jsbox.XXXXXX)
chmod 0777 "${sb_usr}"
echo old > "${sb_usr}/old"
chmod 0666 "${sb_usr}/old"
echo secret > "${sb_tmp}/secret"
chmod 0644 "${sb_tmp}/secret"
chown -R 65534:65534 "${sb_tmp}/work" "${root}/sess"
chown 65534:65534 "${root}/sess/jail.pids"
# man_run <shell script>: run it as nobody in the documented sandbox, from
# a namespace owned by nobody, with the work directory as cwd.
man_run() {
	(cd "${3:-${sb_tmp}/work}" && "${JFTEST}" enter-as 65534 65534 \
	    "${root}/sess/jail.pids" "${sb_tmp}/sandbox" "${2:-/bin/sh}" -c "$1")
}
expect_eq "sandbox runs a command in the work directory" \
    "$(man_run 'echo hello > out && cat out && pwd' 2>&1)" "hello
${sb_tmp}/work"
expect_error "sandbox has no network" "Operation not permitted" \
    man_run "./jftest socket inet"
mr_rc=0
man_run 'exit 7' || mr_rc=$?
expect_eq "sandbox returns the exit status" "${mr_rc}" "7"
expect_error "sandbox hides other files" "No such file or directory" \
    man_run "cat '${sb_tmp}/secret'"
expect_error "sandbox keeps the system read-only" "Permission denied" \
    man_run "./jftest write '${sb_usr}/old' x"
expect_error "sandbox cannot create system files" "Permission denied" \
    man_run "touch '${sb_usr}/file'"
rm -rf "${sb_usr}"
sb_usr=""
expect_error "sandbox cannot signal outside processes" "Operation not permitted" \
    man_run "kill -0 $$"
expect_error "sandbox hides the namespace tree" "No such file or directory" \
    man_run "cat '${root}/jail.pids'"
man_run "sleep 987 & exit 0" || fail "sandbox with a background process failed"
sleep 0.5
! pgrep -f "sleep 987" >/dev/null || fail "background process outlived the sandbox"
expect_error "sandbox reports a missing command" "" man_run : /nonexistent
mkdir "${sb_tmp}/has space"
chown 65534:65534 "${sb_tmp}/has space"
expect_error "sandbox refuses an unusable path" "Invalid argument" \
    man_run "echo ran > ran" /bin/sh "${sb_tmp}/has space"
expect_absent "${sb_tmp}/has space/ran"
wait_populated "${root}/sess" 0
expect_eq "sandbox leaves no namespace behind" \
    "$(ls "${root}/sess" | grep -v '^jail\.' || true)" ""
rmdir "${root}/sess"
rm -rf "${sb_tmp}"
sb_tmp=""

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
[ -L /proc/curproc/jail ] || fail "lstat /proc/curproc/jail failed with no mounts"
expect_error "/proc/curproc/jail ENOENT with no mounts" \
    "No such file or directory" "${JFTEST}" readlink /proc/curproc/jail
expect_eq "jailns allocs after unmount" "$(malloc_count jailns)" "${initial_ns}"
expect_eq "jailfs allocs after unmount" "$(malloc_count jailfs)" "${unmounted_views}"
expect_eq "prison allocs after unmount" "$(malloc_count_init prison)" "${initial_pr}"
expect_eq "reaper allocs after unmount" "$(malloc_count_init reaper)" "${initial_reaper}"

if [ "${failures}" -ne 0 ]; then
	echo "jailfs: ${failures} failure(s)"
	exit 1
fi
echo "jailfs: all checks passed"
