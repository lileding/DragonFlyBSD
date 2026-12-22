#!/bin/sh
#
# jailfs Stage 4 system integration regression test suite.
# Exercises /etc/rc.d/jailfs, /etc/rc.subr, libutil setusercontext(),
# and /sbin/svc inside a booted DragonFly guest kernel.

set -eu

PATH=/sbin:/bin:/usr/sbin:/usr/bin
SHELL=/bin/sh
export PATH SHELL

JFTEST_ORIG=${JFTEST:-/root/jftest}
SETUSERCTX_ORIG=${SETUSERCTX:-/root/stage4_setuserctx}

workdir=$(mktemp -d /tmp/stage4.XXXXXX)
chmod 0755 "${workdir}"
JFTEST="${workdir}/jftest"
SETUSERCTX="${workdir}/stage4_setuserctx"
cp "${JFTEST_ORIG}" "${JFTEST}"
cp "${SETUSERCTX_ORIG}" "${SETUSERCTX}"
chmod 0755 "${JFTEST}" "${SETUSERCTX}"

svc_piddir="${workdir}/svc-root"
user_piddir="${workdir}/svc-user"
rwdir="${workdir}/rw"
mkdir -p "${svc_piddir}" "${user_piddir}" "${rwdir}"
chmod 0755 "${svc_piddir}"
chmod 1777 "${user_piddir}" "${rwdir}"

jroot=""
svc_piddir2=""
failures=0

fail() {
	echo "FAIL: $*" >&2
	failures=$((failures + 1))
}

expect_eq() {
	if [ "$2" != "$3" ]; then
		fail "$1: got '$2', expected '$3'"
	fi
}

expect_match() {
	case "$2" in
	$3) ;;
	*) fail "$1: got '$2', expected match '$3'" ;;
	esac
}

wait_file_nonempty() {
	wfn_path=$1
	wfn_i=0
	while [ "${wfn_i}" -lt 100 ] && [ ! -s "${wfn_path}" ]; do
		sleep 0.05
		wfn_i=$((wfn_i + 1))
	done
	[ -s "${wfn_path}" ]
}

wait_gone() {
	wg_path=$1
	wg_i=0
	while [ "${wg_i}" -lt 100 ] && [ -e "${wg_path}" ]; do
		sleep 0.05
		wg_i=$((wg_i + 1))
	done
	[ ! -e "${wg_path}" ]
}

malloc_count() {
	vmstat -m | awk -v k="$1" '$1 == k { print $2; found = 1 } END { if (!found) print 0 }'
}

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
}

teardown_jroot() {
	tr_dir=$1
	[ -n "${tr_dir}" ] || return 0
	for sub in dev bin sbin usr lib libexec root; do
		mount | grep -q " on ${tr_dir}/${sub} " &&
		    umount -f "${tr_dir}/${sub}" 2>/dev/null || true
	done
	rm -rf "${tr_dir}" 2>/dev/null || true
}

cleanup() {
	/sbin/svc -p "${svc_piddir}" kill all >/dev/null 2>&1 || true
	[ -n "${svc_piddir2}" ] && /sbin/svc -p "${svc_piddir2}" kill all >/dev/null 2>&1 || true
	/sbin/svc -p "${user_piddir}" kill all >/dev/null 2>&1 || true
	teardown_jroot "${jroot}"
	for d in /var/run/jailfs/services/s4daemon \
	    /var/run/jailfs/services/s4user \
	    /var/run/jailfs/services/s4kill \
	    /var/run/jailfs/services/s4dead \
	    /var/run/jailfs/services/s4cust \
	    /var/run/jailfs/services/s4custno \
	    /var/run/jailfs/services/s4umask \
	    /var/run/jailfs/services/s4disp \
	    /var/run/jailfs/services/s4other \
	    /var/run/jailfs/services/s4same \
	    /var/run/jailfs/services/service.s4* \
	    /var/run/jailfs/s4slice \
	    /var/run/jailfs/s4denied \
	    /var/run/jailfs/custom_u; do
		[ -d "${d}" ] && rmdir "${d}" 2>/dev/null || true
	done
	rm -rf "${workdir}" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

echo "=== Stage 4 integration tests ==="
base_ns=$(malloc_count jailns)
base_pr=$(malloc_count prison)
base_reaper=$(malloc_count reaper)

echo "--- 4.1 boot-time /etc/rc.d/jailfs"
mount | grep -q ' on /var/run/jailfs (jailfs' ||
    fail "/var/run/jailfs was not mounted at boot by /etc/rc.d/jailfs"
[ -d /var/run/jailfs/services ] || fail "/var/run/jailfs/services missing"
[ -d /var/run/jailfs/users ] || fail "/var/run/jailfs/users missing"
expect_eq "services dir mode" "$(stat -f '%OLp' /var/run/jailfs/services)" "755"
expect_eq "users dir mode" "$(stat -f '%OLp' /var/run/jailfs/users)" "755"
expect_eq "root shell starts on /var/run/jailfs" \
    "$("${JFTEST}" readlink /proc/curproc/jail)" "/var/run/jailfs"
[ -d /var/run/jailfs/services/devd ] &&
    grep -q 'populated 1' /var/run/jailfs/services/devd/jail.events ||
    fail "boot daemon devd not tracked in /var/run/jailfs/services/devd"

/etc/rc.d/jailfs start >/dev/null || fail "rc.d/jailfs idempotent start failed"
expect_eq "single /var/run/jailfs mount after restart" \
    "$(mount | grep -c ' on /var/run/jailfs ')" "1"
/etc/rc.d/jailfs stop >/dev/null || fail "rc.d/jailfs stop failed"
mount | grep -q ' on /var/run/jailfs (jailfs' ||
    fail "rc.d/jailfs stop unmounted /var/run/jailfs"

echo "--- 4.2 rc.subr daemon placement and dispatcher opt-outs"
for disp in sshd cron inetd ftpd jail; do
	grep -q "${disp}_jailfs" "/etc/rc.d/${disp}" ||
	    fail "/etc/rc.d/${disp} missing ${disp}_jailfs opt-out"
done

cat > "${workdir}/s4_worker.sh" <<EOF
#!/bin/sh
out=\$1
pidf=\$2
spawn_bg=\${3:-0}
echo \$\$ > "\${pidf}"
printf '%s:%s\n' "\$(id -u)" "\$("${JFTEST}" readlink /proc/curproc/jail)" > "\${out}"
if [ "\${spawn_bg}" = "1" ]; then
	/bin/sleep 60 &
	echo \$! > "\${out}.bgpid"
fi
exec /bin/sleep 60
EOF
chmod 0755 "${workdir}/s4_worker.sh"

# Helper to invoke a synthetic rc.d script through /etc/rc.subr
run_rc_daemon() {
	rrd_name=$1
	rrd_extra=$2
	rrd_arg=$3
	rrd_script="${workdir}/rc_${rrd_name}"
	cat > "${rrd_script}" <<EOF
#!/bin/sh
. /etc/rc.subr
name="${rrd_name}"
rcvar="${rrd_name}_enable"
command="/bin/sh"
procname="/bin/sleep"
pidfile="${rwdir}/${rrd_name}.pid"
${rrd_extra}
load_rc_config "\$name"
${rrd_name}_enable="YES"
run_rc_command "\$1"
EOF
	chmod 0755 "${rrd_script}"
	"${rrd_script}" "${rrd_arg}"
}

# Normal rc.d daemon -> /var/run/jailfs/services/s4daemon
run_rc_daemon s4daemon \
    "command_args=\"${workdir}/s4_worker.sh ${rwdir}/d1.out ${rwdir}/s4daemon.pid &\"" \
    start >/dev/null
wait_file_nonempty "${rwdir}/d1.out" || fail "s4daemon did not write output"
expect_eq "rc.subr daemon namespace" "$(cat "${rwdir}/d1.out")" \
    "0:/var/run/jailfs/services/s4daemon"
expect_eq "parent shell still on root orbit after rc.subr start" \
    "$("${JFTEST}" readlink /proc/curproc/jail)" "/var/run/jailfs"
run_rc_daemon s4daemon "" stop >/dev/null
rmdir /var/run/jailfs/services/s4daemon

# Daemon with _user="nobody" stays inside /services/s4user (no /users/nobody)
run_rc_daemon s4user \
    "s4user_user=\"nobody\"
command_args=\"${workdir}/s4_worker.sh ${rwdir}/d2.out ${rwdir}/s4user.pid &\"" \
    start >/dev/null
wait_file_nonempty "${rwdir}/d2.out" || fail "s4user did not write output"
expect_eq "rc.subr _user daemon stays in /services/s4user" \
    "$(cat "${rwdir}/d2.out")" "65534:/var/run/jailfs/services/s4user"
[ ! -e /var/run/jailfs/users/nobody ] ||
    fail "rc.subr _user daemon unexpectedly created /var/run/jailfs/users/nobody"
run_rc_daemon s4user "s4user_user=\"nobody\"" stop >/dev/null
rmdir /var/run/jailfs/services/s4user

# Daemon with _jailfs_kill="YES" cleans up leftover background child on stop
run_rc_daemon s4kill \
    "s4kill_jailfs_kill=\"YES\"
command_args=\"${workdir}/s4_worker.sh ${rwdir}/d3.out ${rwdir}/s4kill.pid 1 &\"" \
    start >/dev/null
wait_file_nonempty "${rwdir}/d3.out.bgpid" || fail "s4kill bgpid missing"
bgpid=$(cat "${rwdir}/d3.out.bgpid")
kill -0 "${bgpid}" 2>/dev/null || fail "s4kill bg child not running"
run_rc_daemon s4kill "s4kill_jailfs_kill=\"YES\"" stop >/dev/null
i=0
while [ "${i}" -lt 40 ] && kill -0 "${bgpid}" 2>/dev/null; do
	sleep 0.05
	i=$((i + 1))
done
if kill -0 "${bgpid}" 2>/dev/null; then
	kill -9 "${bgpid}" 2>/dev/null || true
	fail "rc.subr _jailfs_kill did not kill background child ${bgpid}"
fi
rmdir /var/run/jailfs/services/s4kill

# Multi-tenant dispatcher with _jailfs="NO" stays on root orbit
run_rc_daemon s4disp \
    "s4disp_jailfs=\"NO\"
command_args=\"${workdir}/s4_worker.sh ${rwdir}/d4.out ${rwdir}/s4disp.pid &\"" \
    start >/dev/null
wait_file_nonempty "${rwdir}/d4.out" || fail "s4disp did not write output"
expect_eq "rc.subr _jailfs=NO stays on root orbit" \
    "$(cat "${rwdir}/d4.out")" "0:/var/run/jailfs"
[ ! -e /var/run/jailfs/services/s4disp ] ||
    fail "_jailfs=NO unexpectedly created /services/s4disp"
run_rc_daemon s4disp "s4disp_jailfs=\"NO\"" stop >/dev/null

# Starting an rc.d daemon from a non-root orbit warns and degrades cleanly
mkdir /var/run/jailfs/services/s4other
(
	echo 0 > /var/run/jailfs/services/s4other/jail.pids
	run_rc_daemon s4daemon \
	    "command_args=\"${workdir}/s4_worker.sh ${rwdir}/d5.out ${rwdir}/s4daemon.pid &\"" \
	    start >"${rwdir}/d5.log" 2>&1
)
wait_file_nonempty "${rwdir}/d5.out" || fail "non-root-orbit rc.subr start failed"
expect_eq "non-root-orbit rc.subr degrades to current ns" \
    "$(cat "${rwdir}/d5.out")" "0:/var/run/jailfs/services/s4other"
grep -q "starting in current namespace" "${rwdir}/d5.log" ||
    fail "non-root-orbit rc.subr missing degradation warning"
run_rc_daemon s4daemon "" stop >/dev/null
rmdir /var/run/jailfs/services/s4other

# umask independence (000 and 077 both create mode 0755 service dirs)
(
	umask 000
	run_rc_daemon s4umask \
	    "command_args=\"${workdir}/s4_worker.sh ${rwdir}/du1.out ${rwdir}/s4umask.pid &\"" \
	    start >/dev/null
)
wait_file_nonempty "${rwdir}/du1.out" || fail "s4umask (000) did not start"
expect_eq "rc.subr dir mode under umask 000" \
    "$(stat -f '%OLp' /var/run/jailfs/services/s4umask)" "755"
run_rc_daemon s4umask "" stop >/dev/null
rmdir /var/run/jailfs/services/s4umask
(
	umask 077
	run_rc_daemon s4umask \
	    "command_args=\"${workdir}/s4_worker.sh ${rwdir}/du2.out ${rwdir}/s4umask.pid &\"" \
	    start >/dev/null
)
wait_file_nonempty "${rwdir}/du2.out" || fail "s4umask (077) did not start"
expect_eq "rc.subr dir mode under umask 077" \
    "$(stat -f '%OLp' /var/run/jailfs/services/s4umask)" "755"
run_rc_daemon s4umask "" stop >/dev/null
rmdir /var/run/jailfs/services/s4umask

# _jailfs_kill=YES cleans up leftover children even after main PID already exited
cat > "${workdir}/s4_deadmain.sh" <<EOF
#!/bin/sh
/bin/sleep 60 &
echo \$! > "${rwdir}/dead.bgpid"
echo \$\$ > "${rwdir}/s4dead.pid"
exit 0
EOF
chmod 0755 "${workdir}/s4_deadmain.sh"
run_rc_daemon s4dead \
    "s4dead_jailfs_kill=\"YES\"
command_args=\"${workdir}/s4_deadmain.sh\"" \
    start >/dev/null
wait_file_nonempty "${rwdir}/dead.bgpid" || fail "s4dead bgpid missing"
dead_bg=$(cat "${rwdir}/dead.bgpid")
kill -0 "${dead_bg}" 2>/dev/null || fail "s4dead bg child not running"
run_rc_daemon s4dead "s4dead_jailfs_kill=\"YES\"" stop >/dev/null
i=0
while [ "${i}" -lt 40 ] && kill -0 "${dead_bg}" 2>/dev/null; do
	sleep 0.05
	i=$((i + 1))
done
if kill -0 "${dead_bg}" 2>/dev/null; then
	kill -9 "${dead_bg}" 2>/dev/null || true
	fail "rc.subr _jailfs_kill with dead main PID left ${dead_bg} alive"
fi
rmdir /var/run/jailfs/services/s4dead

# Custom start_cmd/stop_cmd with _jailfs=YES and _jailfs_kill=YES
cat > "${workdir}/rc_s4cust" <<EOF
#!/bin/sh
. /etc/rc.subr
name="s4cust"
rcvar="s4cust_enable"
start_cmd="s4cust_start"
stop_cmd="s4cust_stop"
s4cust_start() {
	"${JFTEST}" readlink /proc/curproc/jail > "${rwdir}/cust.ns"
	/bin/sleep 60 &
	echo \$! > "${rwdir}/cust.bgpid"
}
s4cust_stop() {
	return 0
}
load_rc_config "\$name"
s4cust_enable="YES"
s4cust_jailfs="YES"
s4cust_jailfs_kill="YES"
run_rc_command "\$1"
EOF
chmod 0755 "${workdir}/rc_s4cust"
"${workdir}/rc_s4cust" start >/dev/null
wait_file_nonempty "${rwdir}/cust.bgpid" || fail "s4cust bgpid missing"
cust_bg=$(cat "${rwdir}/cust.bgpid")
expect_eq "custom start_cmd with _jailfs=YES enters /services/s4cust" \
    "$(cat "${rwdir}/cust.ns")" "/var/run/jailfs/services/s4cust"
"${workdir}/rc_s4cust" stop >/dev/null
i=0
while [ "${i}" -lt 40 ] && kill -0 "${cust_bg}" 2>/dev/null; do
	sleep 0.05
	i=$((i + 1))
done
if kill -0 "${cust_bg}" 2>/dev/null; then
	kill -9 "${cust_bg}" 2>/dev/null || true
	fail "custom stop_cmd with _jailfs_kill=YES left ${cust_bg} alive"
fi
rmdir /var/run/jailfs/services/s4cust

cat > "${workdir}/rc_s4custno" <<EOF
#!/bin/sh
. /etc/rc.subr
name="s4custno"
rcvar="s4custno_enable"
start_cmd="s4custno_start"
s4custno_start() {
	"${JFTEST}" readlink /proc/curproc/jail > "${rwdir}/custno.ns"
}
load_rc_config "\$name"
s4custno_enable="YES"
run_rc_command "\$1"
EOF
chmod 0755 "${workdir}/rc_s4custno"
"${workdir}/rc_s4custno" start >/dev/null
expect_eq "custom start_cmd without explicit _jailfs stays on /" \
    "$(cat "${rwdir}/custno.ns")" "/var/run/jailfs"
[ ! -e /var/run/jailfs/services/s4custno ] ||
    fail "custom start_cmd without _jailfs created /services/s4custno"

echo "--- 4.3 libutil setusercontext() user sessions"
# Real su -m nobody enters /var/run/jailfs/users/nobody/s-<pid> with 0700
cat > "${workdir}/su_probe.sh" <<EOF
#!/bin/sh
set -eu
cur=\$("${JFTEST}" readlink /proc/curproc/jail)
um=\$(stat -f '%OLp:%u:%g' /var/run/jailfs/users/nobody)
sm=\$(stat -f '%OLp:%u:%g' "\${cur}")
pm=\$(stat -f '%OLp:%u:%g' "\${cur}/jail.pids")
km=\$(stat -f '%OLp:%u:%g' "\${cur}/jail.kill")
em=\$(stat -f '%OLp:%u:%g' "\${cur}/jail.events")
uc=\$(grep -c 'transient = 1' /var/run/jailfs/users/nobody/jail.conf)
sc=\$(grep -c 'transient = 1' "\${cur}/jail.conf")
printf '%s|%s|%s|%s|%s|%s|%s|%s\n' "\${cur}" "\${um}" "\${sm}" "\${pm}" "\${km}" "\${em}" "\${uc}" "\${sc}"
EOF
chmod 0755 "${workdir}/su_probe.sh"
su_info=$(/usr/bin/su -m nobody -c "/bin/sh ${workdir}/su_probe.sh")
su_cur=$(printf '%s' "${su_info}" | cut -d'|' -f1)
expect_match "su nobody session path" "${su_cur}" "/var/run/jailfs/users/nobody/s-*"
expect_eq "users/nobody mode:uid:gid" "$(printf '%s' "${su_info}" | cut -d'|' -f2)" "755:0:0"
expect_eq "s-<pid> mode:uid:gid" "$(printf '%s' "${su_info}" | cut -d'|' -f3)" "700:65534:65534"
expect_eq "jail.pids mode:uid:gid" "$(printf '%s' "${su_info}" | cut -d'|' -f4)" "600:65534:65534"
expect_eq "jail.kill mode:uid:gid" "$(printf '%s' "${su_info}" | cut -d'|' -f5)" "200:65534:65534"
expect_eq "jail.events mode:uid:gid" "$(printf '%s' "${su_info}" | cut -d'|' -f6)" "400:65534:65534"
expect_eq "users/nobody transient" "$(printf '%s' "${su_info}" | cut -d'|' -f7)" "1"
expect_eq "s-<pid> transient" "$(printf '%s' "${su_info}" | cut -d'|' -f8)" "1"
wait_gone /var/run/jailfs/users/nobody ||
    fail "users/nobody did not auto-evict after su exit"

# Immediate unprivileged Codex-style sandbox directly after su -m nobody
codex_ws="${workdir}/codex-ws"
mkdir -p "${codex_ws}"
chmod 1777 "${codex_ws}"
cat > "${workdir}/codex_probe.sh" <<EOF
#!/bin/sh
set -eu
cur=\$("${JFTEST}" readlink /proc/curproc/jail)
sb="\${cur}/codex"
mkdir "\${sb}"
printf 'transient = 1\ninit = 1\n' > "\${sb}/jail.conf"
printf 'proc\n' > "\${sb}/jail.isolation"
printf 'nonet\n' > "\${sb}/jail.capability"
printf '/bin rx\n/usr rx\n/lib rx\n/libexec rx\n/dev/null rw\n/tmp rx\n${workdir} rx\n${codex_ws} rwcx\n' > "\${sb}/jail.visibility"
"${JFTEST}" exec-enter "\${sb}/jail.exec" /bin/sh -c '
    echo ok > "${codex_ws}/wrote"
    net_ok=0
    case \$("${JFTEST}" socket inet 2>&1 || true) in
    *"Operation not permitted"*|*"Permission denied"*) net_ok=1 ;;
    esac
    etc_ok=0
    case \$(cat /etc/passwd 2>&1 || true) in
    *"No such file"*) etc_ok=1 ;;
    esac
    p1_ok=0
    case \$(kill -0 1 2>&1 || true) in
    *"Operation not permitted"*)
        case \$("${JFTEST}" proc-probe prio 1 2>&1 || true) in
        *"No such process"*) p1_ok=1 ;;
        esac
        ;;
    esac
    printf "%s:%s:%s:%s\n" "\$(cat "${codex_ws}/wrote")" "\${net_ok}" "\${etc_ok}" "\${p1_ok}"
'
EOF
chmod 0755 "${workdir}/codex_probe.sh"
codex_res=$(/usr/bin/su -m nobody -c "/bin/sh ${workdir}/codex_probe.sh")
expect_eq "unprivileged codex sandbox post-su" "${codex_res}" "ok:1:1:1"
wait_gone /var/run/jailfs/users/nobody ||
    fail "users/nobody did not auto-evict after codex sandbox"

# Root stays on / by default
expect_eq "root stays on / by default" \
    "$("${SETUSERCTX}" root - "${JFTEST}" readlink /proc/curproc/jail)" \
    "/var/run/jailfs"
[ ! -e /var/run/jailfs/users/root ] ||
    fail "default root setusercontext created /var/run/jailfs/users/root"

# login.conf capability overrides: root :jailfs=session:, nobody :jailfs=none:, custom :jailfs_base=:
expect_match "root :jailfs=session: enters users/root/s-*" \
    "$("${SETUSERCTX}" root ":jailfs=session:" "${JFTEST}" readlink /proc/curproc/jail)" \
    "/var/run/jailfs/users/root/s-*"
wait_gone /var/run/jailfs/users/root ||
    fail "users/root did not auto-evict"

expect_eq "nobody :jailfs=none: stays on /" \
    "$("${SETUSERCTX}" nobody ":jailfs=none:" "${JFTEST}" readlink /proc/curproc/jail)" \
    "/var/run/jailfs"

mkdir /var/run/jailfs/custom_u
expect_match "custom :jailfs_base=:" \
    "$("${SETUSERCTX}" nobody ":jailfs=session:jailfs_base=/var/run/jailfs/custom_u:" "${JFTEST}" readlink /proc/curproc/jail)" \
    "/var/run/jailfs/custom_u/nobody/s-*"
wait_gone /var/run/jailfs/custom_u/nobody ||
    fail "custom_u/nobody did not auto-evict"
rmdir /var/run/jailfs/custom_u

# Concurrent dual/6x logins race test
c_i=0
c_pids=""
while [ "${c_i}" -lt 6 ]; do
	"${SETUSERCTX}" nobody - /bin/sh -c \
	    "\"${JFTEST}\" readlink /proc/curproc/jail > \"${rwdir}/conc_${c_i}\"; sleep 0.2" &
	c_pids="${c_pids} $!"
	c_i=$((c_i + 1))
done
for cp in ${c_pids}; do
	wait "${cp}" || fail "concurrent setuserctx pid ${cp} failed"
done
c_i=0
while [ "${c_i}" -lt 6 ]; do
	expect_match "concurrent login ${c_i}" "$(cat "${rwdir}/conc_${c_i}")" \
	    "/var/run/jailfs/users/nobody/s-*"
	c_i=$((c_i + 1))
done
expect_eq "concurrent logins got 6 distinct s-<pid> dirs" \
    "$(cat "${rwdir}"/conc_* | sort -u | wc -l | tr -d ' ')" "6"
wait_gone /var/run/jailfs/users/nobody ||
    fail "users/nobody did not auto-evict after concurrent logins"

# Non-root orbit skip (e.g. su inside existing session)
mkdir /var/run/jailfs/services/s4other
nested_ns=$(
	echo 0 > /var/run/jailfs/services/s4other/jail.pids
	"${SETUSERCTX}" nobody - "${JFTEST}" readlink /proc/curproc/jail
)
expect_eq "setusercontext skips when already in non-root orbit" \
    "${nested_ns}" "/var/run/jailfs/services/s4other"
rmdir /var/run/jailfs/services/s4other

# ChrootDirectory skip and unmounted/non-jailfs base skip
jroot=$(mktemp -d /tmp/s4jroot.XXXXXX)
chmod 0755 "${jroot}"
setup_jroot "${jroot}" "svc-jroot"
expect_eq "setusercontext chroot skip" \
    "$("${SETUSERCTX}" -c "${jroot}" nobody - /bin/sh -c 'printf "%s:%s\n" "$(id -u)" "$(cat /marker)"')" \
    "65534:svc-jroot"
mkdir -p "${workdir}/not_jailfs"
expect_eq "setusercontext non-jailfs base skip" \
    "$("${SETUSERCTX}" nobody ":jailfs=session:jailfs_base=${workdir}/not_jailfs:" "${JFTEST}" readlink /proc/curproc/jail)" \
    "/var/run/jailfs"

echo "--- 4.4 sbin/svc jailfs tracking, kill, sandbox, jail.root, and unprivileged svc"
# Services left stopped for over a minute; checked in 4.5b
for idle in s4idle1 s4idle2; do
	/sbin/svc -p "${svc_piddir}" init "${idle}" /bin/sh -c \
	    "[ ! -e '${workdir}/crash' ] || exit 1; exec /bin/sleep 600" >/dev/null
	/sbin/svc -p "${svc_piddir}" -t 1 stop "${idle}" >/dev/null
done
idle_since=$(date +%s)

# 4.4a Bare tracking + nested sub-reaper + jail.kill
cat > "${workdir}/subreap_svc.sh" <<EOF
#!/bin/sh
printf '%s\n' "\$("${JFTEST}" readlink /proc/curproc/jail)" > "${workdir}/s4bare.ns"
"${JFTEST}" reap-acquire /bin/sh -c '
    trap "" TERM
    /bin/sleep 60 &
    echo \$! > "${workdir}/s4bare.gcpid"
    exec /bin/sleep 60
'
EOF
chmod 0755 "${workdir}/subreap_svc.sh"

/sbin/svc -p "${svc_piddir}" init s4bare /bin/sh "${workdir}/subreap_svc.sh" >/dev/null
wait_file_nonempty "${workdir}/s4bare.gcpid" || fail "s4bare did not start grandchild"
expect_eq "svc bare tracking namespace" "$(cat "${workdir}/s4bare.ns")" \
    "/var/run/jailfs/services/service.s4bare"
svcpid=$(cat "${svc_piddir}/service.s4bare.pid")
expect_eq "svc supervisor stays above the service namespace" \
    "$("${JFTEST}" readlink "/proc/${svcpid}/jail")" "/var/run/jailfs/services"
st_out=$(/sbin/svc -p "${svc_piddir}" status s4bare)
expect_match "svc status reports jailfs populated=1" "${st_out}" \
    "*running*jailfs=/var/run/jailfs/services/service.s4bare populated=1*"
gcpid=$(cat "${workdir}/s4bare.gcpid")
kill -0 "${gcpid}" 2>/dev/null || fail "s4bare grandchild not running"
/sbin/svc -p "${svc_piddir}" kill s4bare >/dev/null
wait_gone /var/run/jailfs/services/service.s4bare ||
    fail "svc kill did not clean up /var/run/jailfs/services/service.s4bare"
if kill -0 "${gcpid}" 2>/dev/null; then
	kill -9 "${gcpid}" 2>/dev/null || true
	fail "svc kill left sub-reaper grandchild ${gcpid} alive"
fi

# 4.4b Stubborn SIGTERM-ignoring child with -t 1 stop
cat > "${workdir}/stubborn.sh" <<'EOF'
#!/bin/sh
trap '' TERM
echo ready > "$1"
exec /bin/sleep 60
EOF
chmod 0755 "${workdir}/stubborn.sh"
/sbin/svc -p "${svc_piddir}" init s4stub /bin/sh "${workdir}/stubborn.sh" "${workdir}/s4stub.ready" >/dev/null
wait_file_nonempty "${workdir}/s4stub.ready" || fail "s4stub not ready"
t0=$(date +%s)
/sbin/svc -p "${svc_piddir}" -t 1 stop s4stub >/dev/null
t1=$(date +%s)
dt=$((t1 - t0))
[ "${dt}" -le 6 ] || fail "svc -t 1 stop took too long (${dt}s)"
st_out=$(/sbin/svc -p "${svc_piddir}" status s4stub)
expect_match "s4stub stopped populated=0" "${st_out}" "*stopped*populated=0*"
/sbin/svc -p "${svc_piddir}" exit s4stub >/dev/null
wait_gone /var/run/jailfs/services/service.s4stub ||
    fail "s4stub dir not cleaned on exit"

# 4.4c Sandboxed svc (-I proc -C nonet -V ... -O init=1) + restart rollover run-1 -> run-2
sb_ws="${workdir}/svcsb-ws"
mkdir -p "${sb_ws}"
chmod 1777 "${sb_ws}"
cat > "${workdir}/sb_probe.sh" <<EOF
#!/bin/sh
out=\$1
net_ok=0
case \$("${JFTEST}" socket inet 2>&1 || true) in
*"Operation not permitted"*|*"Permission denied"*) net_ok=1 ;;
esac
etc_ok=0
case \$(cat /etc/passwd 2>&1 || true) in
*"No such file"*) etc_ok=1 ;;
esac
p1_ok=0
case \$(kill -0 1 2>&1 || true) in
*"Operation not permitted"*)
	case \$("${JFTEST}" proc-probe prio 1 2>&1 || true) in
	*"No such process"*) p1_ok=1 ;;
	esac
	;;
esac
printf '%s:%s:%s:%s\n' "\$("${JFTEST}" readlink /proc/curproc/jail)" "\${net_ok}" "\${etc_ok}" "\${p1_ok}" > "\${out}"
exec /bin/sleep 60
EOF
chmod 0755 "${workdir}/sb_probe.sh"

/sbin/svc -p "${svc_piddir}" -I proc -C nonet \
    -V /bin:rx -V /usr:rx -V /lib:rx -V /libexec:rx -V /dev/null:rw \
    -V /tmp:rx -V "${workdir}:rx" -V "${sb_ws}:rwcx" \
    -V /proc:rx -V /var/run/jailfs:rx \
    -O init=1 init s4sb /bin/sh "${workdir}/sb_probe.sh" "${sb_ws}/run1.out" >/dev/null
wait_file_nonempty "${sb_ws}/run1.out" || fail "s4sb run-1 did not start"
expect_eq "s4sb run-1 sandbox checks" "$(cat "${sb_ws}/run1.out")" \
    "/var/run/jailfs/services/service.s4sb/run-1:1:1:1"

rm -f "${sb_ws}/run1.out"
/sbin/svc -p "${svc_piddir}" -t 0 restart s4sb >/dev/null
wait_file_nonempty "${sb_ws}/run1.out" || fail "s4sb run-2 did not start after restart"
expect_eq "s4sb run-2 rollover checks" "$(cat "${sb_ws}/run1.out")" \
    "/var/run/jailfs/services/service.s4sb/run-2:1:1:1"
wait_gone /var/run/jailfs/services/service.s4sb/run-1 ||
    fail "s4sb run-1 did not auto-evict after restart"
/sbin/svc -p "${svc_piddir}" kill s4sb >/dev/null
wait_gone /var/run/jailfs/services/service.s4sb ||
    fail "s4sb did not clean up after kill"

# 4.4d Failed execvp cleans up unpopulated run-1 and leaks no FDs across retries
/sbin/svc -p "${svc_piddir}" -I proc -C nonet init s4bad /nonexistent/svc_bin >/dev/null
bad_stopped=0
i=0
while [ "${i}" -lt 60 ]; do
	if /sbin/svc -p "${svc_piddir}" status s4bad | grep -q "stopped"; then
		bad_stopped=1
		break
	fi
	sleep 0.05
	i=$((i + 1))
done
expect_eq "s4bad reached stopped state" "${bad_stopped}" "1"
/sbin/svc -p "${svc_piddir}" log s4bad | grep -q 'unable to exec "/nonexistent/svc_bin"' ||
    fail "s4bad child never reached execvp"
[ ! -e /var/run/jailfs/services/service.s4bad/run-1 ] ||
    fail "failed execvp leaked unpopulated run-1"
bad_svcpid=$(cat "${svc_piddir}/service.s4bad.pid")
fd_before=$(fstat -p "${bad_svcpid}" | wc -l | tr -d ' ')
ri=0
while [ "${ri}" -lt 5 ]; do
	/sbin/svc -p "${svc_piddir}" start s4bad >/dev/null ||
	    fail "s4bad retry ${ri} start failed"
	r_stopped=0
	j=0
	while [ "${j}" -lt 60 ]; do
		if /sbin/svc -p "${svc_piddir}" status s4bad | grep -q "stopped"; then
			r_stopped=1
			break
		fi
		sleep 0.05
		j=$((j + 1))
	done
	expect_eq "s4bad retry ${ri} reached stopped" "${r_stopped}" "1"
	ri=$((ri + 1))
done
expect_eq "s4bad recorded 6 execvp failures" \
    "$(/sbin/svc -p "${svc_piddir}" log s4bad | grep -c 'unable to exec "/nonexistent/svc_bin"' || true)" "6"
fd_after=$(fstat -p "${bad_svcpid}" | wc -l | tr -d ' ')
expect_eq "s4bad supervisor open FD count stable across failed starts" \
    "${fd_after}" "${fd_before}"
expect_eq "s4bad has zero leaked run-* dirs" \
    "$(ls /var/run/jailfs/services/service.s4bad | grep -c '^run-' || true)" "0"
/sbin/svc -p "${svc_piddir}" exit s4bad >/dev/null
wait_gone /var/run/jailfs/services/service.s4bad ||
    fail "s4bad dir not cleaned on exit"

# 4.4e jail.root + -k clean,ip=127.0.0.1 + -O hostname=svcbox + -u nobody + -C nonet
S4_LEAK_ENV="should_not_leak"
export S4_LEAK_ENV
cat > "${jroot}/tmp/jprobe.sh" <<'EOF'
#!/bin/sh
net_ok=0
case $(/jftest socket inet 2>&1 || true) in
*"Operation not permitted"*|*"Permission denied"*) net_ok=1 ;;
esac
printf '%s:%s:%s:%s:%s\n' \
    "$(cat /marker)" "$(hostname)" "$(id -u)" "${S4_LEAK_ENV:-clean}" "${net_ok}" \
    > /tmp/jprobe.out
exec /bin/sleep 60
EOF
chmod 0755 "${jroot}/tmp/jprobe.sh"
/sbin/svc -p "${svc_piddir}" -m -j "${jroot}" -k clean,ip=127.0.0.1 \
    -O hostname=svcbox -u nobody -C nonet \
    init s4jail /bin/sh /tmp/jprobe.sh >/dev/null
wait_file_nonempty "${jroot}/tmp/jprobe.out" || fail "s4jail did not start"
expect_eq "svc jail.root + clean + ip + hostname + nobody + nonet" \
    "$(cat "${jroot}/tmp/jprobe.out")" "svc-jroot:svcbox:65534:clean:1"
/sbin/svc -p "${svc_piddir}" kill s4jail >/dev/null
wait_gone /var/run/jailfs/services/service.s4jail ||
    fail "s4jail did not clean up after kill"

# Verify -k ip=127.0.0.1 actually restricts bind() (without -C nonet)
cat > "${jroot}/tmp/jipprobe.sh" <<'EOF'
#!/bin/sh
b1=0; /jftest bind inet 127.0.0.1 >/dev/null 2>&1 && b1=1
b2=0; /jftest bind inet 127.0.0.2 >/dev/null 2>&1 || b2=1
printf '%s:%s\n' "${b1}" "${b2}" > /tmp/jipprobe.out
exec /bin/sleep 60
EOF
chmod 0755 "${jroot}/tmp/jipprobe.sh"
/sbin/svc -p "${svc_piddir}" -m -j "${jroot}" -k ip=127.0.0.1 \
    -O hostname=ipbox init s4jailip /bin/sh /tmp/jipprobe.sh >/dev/null
wait_file_nonempty "${jroot}/tmp/jipprobe.out" || fail "s4jailip did not start"
expect_eq "svc -k ip=127.0.0.1 bind allow/deny" \
    "$(cat "${jroot}/tmp/jipprobe.out")" "1:1"
/sbin/svc -p "${svc_piddir}" kill s4jailip >/dev/null
wait_gone /var/run/jailfs/services/service.s4jailip ||
    fail "s4jailip did not clean up after kill"

# 4.4f -J none fallback and option validation
/sbin/svc -p "${svc_piddir}" -J none init s4nojail /bin/sleep 30 >/dev/null
expect_eq "-J none supervisor stays in the caller's namespace" \
    "$("${JFTEST}" readlink "/proc/$(cat "${svc_piddir}/service.s4nojail.pid")/jail")" \
    "/var/run/jailfs"
st_out=$(/sbin/svc -p "${svc_piddir}" status s4nojail)
case "${st_out}" in
*jailfs=*) fail "-J none unexpectedly enabled jailfs: ${st_out}" ;;
esac
/sbin/svc -p "${svc_piddir}" kill s4nojail >/dev/null
if /sbin/svc -p "${svc_piddir}" -J none -C nonet init s4rej /bin/true >/dev/null 2>&1; then
	/sbin/svc -p "${svc_piddir}" kill s4rej >/dev/null 2>&1 || true
	fail "-J none -C nonet should have been rejected"
fi
if /sbin/svc -p "${svc_piddir}" -J none -j "${jroot}" -k ip=127.0.0.1 init s4rejip /bin/true >/dev/null 2>&1; then
	/sbin/svc -p "${svc_piddir}" kill s4rejip >/dev/null 2>&1 || true
	fail "-J none -k ip= should have been rejected"
fi
badopt_rc=0
badopt_out=$(/sbin/svc -p "${svc_piddir}" -k clean -C "" init s4badopt /bin/true 2>&1) || badopt_rc=$?
expect_eq "-k clean -C '' exits with parser status 1" "${badopt_rc}" "1"
expect_match "-k clean -C '' prints parser diagnostic" "${badopt_out}" "*-C requires a non-empty value*"

# Verify -x supervisor delivers clean exit 0 on stop before exiting
/sbin/svc -p "${svc_piddir}" -x init s4xstop /bin/sleep 60 >/dev/null
xstop_rc=0
/sbin/svc -p "${svc_piddir}" stop s4xstop >/dev/null || xstop_rc=$?
expect_eq "svc -x + svc stop returns 0 cleanly" "${xstop_rc}" "0"
wait_gone /var/run/jailfs/services/service.s4xstop ||
    fail "s4xstop did not clean up after -x stop"

# Verify svc and rc.d with the same service name use disjoint namespaces
/sbin/svc -p "${svc_piddir}" init s4same /bin/sleep 60 >/dev/null
run_rc_daemon s4same \
    "command_args=\"${workdir}/s4_worker.sh ${rwdir}/same.out ${rwdir}/s4same.pid &\"" \
    start >/dev/null
wait_file_nonempty "${rwdir}/same.out" || fail "rc.d s4same did not start"
expect_eq "rc.d s4same uses /services/s4same disjoint from svc" \
    "$(cat "${rwdir}/same.out")" "0:/var/run/jailfs/services/s4same"
/sbin/svc -p "${svc_piddir}" kill s4same >/dev/null
wait_gone /var/run/jailfs/services/service.s4same ||
    fail "svc s4same did not clean up"
kill -0 "$(cat "${rwdir}/s4same.pid")" 2>/dev/null ||
    fail "killing svc s4same affected rc.d s4same"
run_rc_daemon s4same "" stop >/dev/null
rmdir /var/run/jailfs/services/s4same

# 4.4g Exclusive namespace ownership across two supervisors (auto and explicit -J)
svc_piddir2="${workdir}/svc-root2"
mkdir -p "${svc_piddir2}"
chmod 0755 "${svc_piddir2}"
/sbin/svc -p "${svc_piddir}" init s4dup /bin/sh -c \
    "echo \$\$ > \"${workdir}/dup1.pid\"; \"${JFTEST}\" readlink /proc/curproc/jail > \"${workdir}/dup1.ns\"; exec /bin/sleep 60" >/dev/null
wait_file_nonempty "${workdir}/dup1.ns" || fail "s4dup #1 did not start"
/sbin/svc -p "${svc_piddir2}" init s4dup /bin/sh -c \
    "echo \$\$ > \"${workdir}/dup2.pid\"; \"${JFTEST}\" readlink /proc/curproc/jail > \"${workdir}/dup2.ns\"; exec /bin/sleep 60" >/dev/null
wait_file_nonempty "${workdir}/dup2.ns" || fail "s4dup #2 did not start"
dup1_ns=$(cat "${workdir}/dup1.ns")
dup2_ns=$(cat "${workdir}/dup2.ns")
[ "${dup1_ns}" != "${dup2_ns}" ] ||
    fail "two svc supervisors shared namespace ${dup1_ns}"
/sbin/svc -p "${svc_piddir2}" kill s4dup >/dev/null
wait_gone "${dup2_ns}" || fail "s4dup #2 ns not cleaned"
sleep 0.2
kill -0 "$(cat "${workdir}/dup1.pid")" 2>/dev/null ||
    fail "killing s4dup #2 also killed s4dup #1!"
/sbin/svc -p "${svc_piddir}" kill s4dup >/dev/null
wait_gone "${dup1_ns}" || fail "s4dup #1 ns not cleaned"

# -J names an existing parent; the supervisor runs there, the service below it
mkdir /var/run/jailfs/s4slice
/sbin/svc -p "${svc_piddir}" -J /var/run/jailfs/s4slice/ init s4ex /bin/sh -c \
    "\"${JFTEST}\" readlink /proc/curproc/jail > \"${workdir}/ex.ns\"; exec /bin/sleep 60" >/dev/null
wait_file_nonempty "${workdir}/ex.ns" || fail "s4ex did not start"
expect_eq "-J service namespace" "$(cat "${workdir}/ex.ns")" \
    "/var/run/jailfs/s4slice/service.s4ex"
expect_eq "-J supervisor namespace" \
    "$("${JFTEST}" readlink "/proc/$(cat "${svc_piddir}/service.s4ex.pid")/jail")" \
    "/var/run/jailfs/s4slice"
/sbin/svc -p "${svc_piddir}" kill s4ex >/dev/null
[ ! -e /var/run/jailfs/s4slice/service.s4ex ] ||
    fail "service.s4ex not cleaned after kill"
rmdir /var/run/jailfs/s4slice || fail "s4slice still in use after kill"

for bad_jpath in /var/run/jailfs/s4missing "${workdir}" services /; do
	if /sbin/svc -p "${svc_piddir}" -J "${bad_jpath}" init s4exbad /bin/sleep 60 >/dev/null 2>&1; then
		/sbin/svc -p "${svc_piddir}" kill s4exbad >/dev/null 2>&1 || true
		fail "-J ${bad_jpath} should be rejected"
	fi
done
[ ! -e /var/run/jailfs/s4missing ] || fail "-J created its parent"

# init fails and leaves nothing behind if the supervisor cannot enter the parent
mkdir /var/run/jailfs/s4denied
echo nonet > /var/run/jailfs/s4denied/jail.capability
if /sbin/svc -p "${svc_piddir}" -J /var/run/jailfs/s4denied init s4den \
    /usr/bin/touch "${workdir}/s4den.ran" >/dev/null 2>&1; then
	/sbin/svc -p "${svc_piddir}" kill s4den >/dev/null 2>&1 || true
	fail "init should fail when the supervisor cannot enter its parent"
fi
[ ! -e "${workdir}/s4den.ran" ] || fail "s4den ran outside its namespace"
expect_eq "failed init leaves no pid or socket" \
    "$(ls "${svc_piddir}" | grep -c s4den || true)" "0"
rmdir /var/run/jailfs/s4denied || fail "failed init left a namespace behind"

# Verify -x -r issues stopall for surviving descendants before exiting
cat > "${workdir}/xr_desc.sh" <<'EOF'
#!/bin/sh
/bin/sh -c 'trap "" TERM; exec /bin/sleep 60' &
echo $! > "$1"
exit 0
EOF
chmod 0755 "${workdir}/xr_desc.sh"
/sbin/svc -p "${svc_piddir}" -x -r 0 -t 1 init s4xr /bin/sh "${workdir}/xr_desc.sh" "${workdir}/xr.bgpid" >/dev/null
wait_file_nonempty "${workdir}/xr.bgpid" || fail "s4xr bgpid missing"
xr_bg=$(cat "${workdir}/xr.bgpid")
wait_gone /var/run/jailfs/services/service.s4xr ||
    fail "s4xr did not stopall and clean up on -x -r exit"
if kill -0 "${xr_bg}" 2>/dev/null; then
	kill -9 "${xr_bg}" 2>/dev/null || true
	fail "svc -x -r exited leaving descendant ${xr_bg} alive"
fi

# 4.4h -r main-process-only stop preserves child, stopall/kill kills all
cat > "${workdir}/rsome.sh" <<EOF
#!/bin/sh
/bin/sh -c 'trap "" TERM; exec /bin/sleep 60' &
echo \$! > "\$1"
exec /bin/sleep 60
EOF
chmod 0755 "${workdir}/rsome.sh"
/sbin/svc -p "${svc_piddir}" -r 60 init s4rsome /bin/sh "${workdir}/rsome.sh" "${workdir}/rsome.bgpid" >/dev/null
wait_file_nonempty "${workdir}/rsome.bgpid" || fail "s4rsome bgpid missing"
rs_bg=$(cat "${workdir}/rsome.bgpid")
/sbin/svc -p "${svc_piddir}" -t 0 stop s4rsome >/dev/null
sleep 0.2
kill -0 "${rs_bg}" 2>/dev/null ||
    fail "svc -r stop killed background child ${rs_bg}"
/sbin/svc -p "${svc_piddir}" kill s4rsome >/dev/null
wait_gone /var/run/jailfs/services/service.s4rsome ||
    fail "s4rsome not cleaned after kill"
if kill -0 "${rs_bg}" 2>/dev/null; then
	kill -9 "${rs_bg}" 2>/dev/null || true
	fail "svc kill left s4rsome background child ${rs_bg} alive"
fi

# Live -r service + stopall with grace period kills TERM-ignoring descendant too
/sbin/svc -p "${svc_piddir}" -r 60 init s4rsome2 /bin/sh "${workdir}/rsome.sh" "${workdir}/rsome2.bgpid" >/dev/null
wait_file_nonempty "${workdir}/rsome2.bgpid" || fail "s4rsome2 bgpid missing"
rs2_bg=$(cat "${workdir}/rsome2.bgpid")
/sbin/svc -p "${svc_piddir}" -t 1 stopall s4rsome2 >/dev/null
sleep 0.2
if kill -0 "${rs2_bg}" 2>/dev/null; then
	kill -9 "${rs2_bg}" 2>/dev/null || true
	fail "svc stopall on live -r service left descendant ${rs2_bg} alive"
fi
/sbin/svc -p "${svc_piddir}" exit s4rsome2 >/dev/null
wait_gone /var/run/jailfs/services/service.s4rsome2 ||
    fail "s4rsome2 not cleaned after exit"

# 4.4i Unprivileged svc run by nobody inside its own session
u_out="${rwdir}/usvc.out"
cat > "${workdir}/usvc_child.sh" <<EOF
#!/bin/sh
net_ok=0
case \$("${JFTEST}" socket inet 2>&1 || true) in
*"Operation not permitted"*|*"Permission denied"*) net_ok=1 ;;
esac
p1_ok=0
case \$(kill -0 1 2>&1 || true) in
*"Operation not permitted"*)
	case \$("${JFTEST}" proc-probe prio 1 2>&1 || true) in
	*"No such process"*) p1_ok=1 ;;
	esac
	;;
esac
printf '%s:%s:%s\n' "\$("${JFTEST}" readlink /proc/curproc/jail)" "\${net_ok}" "\${p1_ok}" > "${u_out}"
exec /bin/sleep 60
EOF
cat > "${workdir}/usvc_runner.sh" <<EOF
#!/bin/sh
set -eu
cur=\$("${JFTEST}" readlink /proc/curproc/jail)
/sbin/svc -p "${user_piddir}" init uplain /bin/sleep 60 >/dev/null
sup=\$("${JFTEST}" readlink "/proc/\$(cat "${user_piddir}/service.uplain.pid")/jail")
[ "\${sup}" = "\${cur}" ] || exit 43
/sbin/svc -p "${user_piddir}" kill uplain >/dev/null
[ ! -e "\${cur}/service.uplain" ] || exit 44
/sbin/svc -p "${user_piddir}" -I proc -C nonet -O init=1 \
    init uwork /bin/sh "${workdir}/usvc_child.sh" >/dev/null
i=0
while [ "\${i}" -lt 100 ] && [ ! -s "${u_out}" ]; do
    sleep 0.05
    i=\$((i + 1))
done
st=\$(/sbin/svc -p "${user_piddir}" status uwork)
printf '%s\n' "\${st}" > "${u_out}.status"
/sbin/svc -p "${user_piddir}" kill uwork >/dev/null
i=0
while [ "\${i}" -lt 100 ] && [ -e "\${cur}/service.uwork" ]; do
    sleep 0.05
    i=\$((i + 1))
done
[ ! -e "\${cur}/service.uwork" ] || exit 42
EOF
chmod 0755 "${workdir}/usvc_child.sh" "${workdir}/usvc_runner.sh"
/usr/bin/su -m nobody -c "/bin/sh ${workdir}/usvc_runner.sh" ||
    fail "unprivileged svc session flow failed"
expect_match "unprivileged svc child in user session run-1" \
    "$(cat "${u_out}")" "/var/run/jailfs/users/nobody/s-*/service.uwork/run-1:1:1"
expect_match "unprivileged svc status" \
    "$(cat "${u_out}.status")" "*running*jailfs=/var/run/jailfs/users/nobody/s-*/service.uwork/run-1 populated=1*"
wait_gone /var/run/jailfs/users/nobody ||
    fail "users/nobody did not auto-evict after unprivileged svc"

echo "--- 4.5 svc independence, exit completion, and wakeups"
rsvc() {
	/sbin/svc -p "${svc_piddir}" "$@"
}
expect_released() {
	[ ! -e "${svc_piddir}/service.$1.pid" ] &&
	    [ ! -e "${svc_piddir}/service.$1.sk" ] &&
	    [ ! -e "/var/run/jailfs/services/service.$1" ] ||
	    fail "$2 returned before $1 was cleaned up"
}

# 4.5a Killing one service leaves its neighbours and their supervisors alone
rsvc init s4one /bin/sleep 600 >/dev/null
rsvc -r 0 init s4two /bin/sleep 600 >/dev/null
one_sup=$(cat "${svc_piddir}/service.s4one.pid")
sleep 0.5
one_svc=$(cat /var/run/jailfs/services/service.s4one/jail.pids)
rsvc kill s4two >/dev/null
expect_released s4two kill
sleep 2
expect_released s4two "kill of an auto-restarting service"
kill -0 "${one_sup}" 2>/dev/null || fail "kill s4two hit the s4one supervisor"
kill -0 "${one_svc}" 2>/dev/null || fail "kill s4two hit the s4one service"
expect_match "s4one unaffected" "$(rsvc status s4one)" "*running*populated=1*"
rsvc kill s4one >/dev/null

# The same label can be reused as soon as kill or exit returns
for how in kill exit; do
	i=0
	while [ "${i}" -lt 20 ]; do
		rsvc init s4again /bin/sleep 600 >/dev/null ||
		    fail "init after ${how} ${i} failed"
		expect_match "run ${i} before ${how}" "$(rsvc status s4again)" \
		    "*running*jailfs=/var/run/jailfs/services/service.s4again populated=*"
		rsvc "${how}" s4again >/dev/null
		expect_released s4again "${how}"
		i=$((i + 1))
	done
done

# 4.5b A supervisor idle for over a minute still reacts at once
while [ $(($(date +%s) - idle_since)) -lt 65 ]; do
	sleep 1
done
t0=$(date +%s)
rsvc exit s4idle1 >/dev/null
expect_released s4idle1 "exit of an idle service"
dt=$(($(date +%s) - t0))
[ "${dt}" -le 3 ] || fail "exit of an idle service took ${dt}s"

touch "${workdir}/crash"
rsvc start s4idle2 >/dev/null
sleep 2
expect_match "crash after a long idle period is noticed" \
    "$(rsvc status s4idle2)" "*stopped*populated=0*"
rm "${workdir}/crash"
rsvc start s4idle2 >/dev/null
sleep 1
expect_match "idle service can be started again" \
    "$(rsvc status s4idle2)" "*running*populated=1*"
rsvc kill s4idle2 >/dev/null
expect_released s4idle2 kill

# Tear down jroot and verify zero kernel leaks
teardown_jroot "${jroot}"
jroot=""
sleep 0.2
expect_eq "users dir empty after Stage 4" \
    "$(ls /var/run/jailfs/users | grep -v '^jail\.' | wc -l | tr -d ' ')" "0"
expect_eq "no leftover s4 services after Stage 4" \
    "$(ls /var/run/jailfs/services | grep -cE '^(s4|service\.s4)' || true)" "0"
expect_eq "Stage 4 jailns allocs" "$(malloc_count jailns)" "${base_ns}"
expect_eq "Stage 4 prison allocs" "$(malloc_count prison)" "${base_pr}"
expect_eq "Stage 4 reaper allocs" "$(malloc_count reaper)" "${base_reaper}"

if [ "${failures}" -ne 0 ]; then
	echo "stage4: ${failures} failure(s)"
	exit 1
fi
echo "stage4: all checks passed"
