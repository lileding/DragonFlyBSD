#!/bin/sh
#
# Tests for services that rc.subr(8) starts through svc(8).  Runs as root from
# the root namespace of a guest that has reached multi-user mode.  If the guest
# booted with rc_svc_enable=YES, the placement of the boot services is checked
# as well.

set -u

PATH=/sbin:/bin:/usr/sbin:/usr/bin
export PATH

JFTEST=${JFTEST:-/root/jftest}
NS=/var/run/jailfs
SESS="${NS}/users/rcsvctest"
RCD=/usr/local/etc/rc.d
work=$(mktemp -d /tmp/rcsvc.XXXXXX)
chmod 0755 "${work}"
failures=0

fail() {
	echo "FAIL: $*"
	failures=$((failures + 1))
}

expect_eq() {
	[ "$2" = "$3" ] || fail "$1: got '$2', expected '$3'"
}

expect_match() {
	case "$2" in
	$3) ;;
	*) fail "$1: got '$2', expected match '$3'" ;;
	esac
}

# wait_for <tenths of a second> <command...>
wait_for() {
	wf_left=$1
	shift
	while ! "$@" >/dev/null 2>&1; do
		[ "${wf_left}" -gt 0 ] || return 1
		sleep 0.1
		wf_left=$((wf_left - 1))
	done
}

ns_of() {
	"${JFTEST}" readlink "/proc/$1/jail"
}

in_sess() {
	sh -c 'echo 0 > "$0/jail.pids" && exec "$@"' "${SESS}" "$@"
}

gone() {
	! kill -0 "$1" 2>/dev/null
}

no_service() {
	[ ! -e "/var/run/service.$1.sk" ] && [ ! -e "/var/run/service.$1.pid" ]
}

# strays: list the processes that do not belong into the root namespace
strays() {
	while read -r pid; do
		[ "${pid}" -gt 1 ] || continue
		set -- $(ps -o ppid=,ucomm= -p "${pid}")
		[ $# -ge 2 ] || continue
		case "$2" in
		svcd|sshd|cron|inetd|ftpd|devd|getty|login) continue ;;
		esac
		[ "$1" != 0 ] || continue	# kernel
		# This test and its children were started by rc.local.
		anc=${pid}
		while [ "${anc}" -gt 1 ] && [ "${anc}" != "$$" ]; do
			anc=$(ps -o ppid= -p "${anc}" | tr -d ' ')
			anc=${anc:-0}
		done
		[ "${anc}" != "$$" ] || continue
		[ "${pid}" != "${PPID}" ] || continue
		ps -o pid=,ppid=,command= -p "${pid}"
	done < "${NS}/jail.pids"
}

# script <name> <extra lines>: an rc.d script for the daemon in ${work}
script() {
	cat > "${RCD}/$1" <<EOF
#!/bin/sh
. /etc/rc.subr
name="$1"
rcvar="\${name}_enable"
command="/bin/sh"
procname="/bin/sleep"
pidfile="${work}/$1.pid"
command_args="${work}/daemon.sh ${work}/$1"
load_rc_config "\$name"
$1_enable="YES"
$2
run_rc_command "\$1"
EOF
	chmod 0755 "${RCD}/$1"
}

# Forks like a real daemon: it is ready when the start command returns.
cat > "${work}/daemon.sh" <<'EOF'
#!/bin/sh
echo "output of $1"
echo "errors of $1" >&2
[ ! -e "$1.fail" ] || exit 7
sleep 1
/bin/sleep 600 </dev/null >/dev/null 2>&1 &
echo $! > "$1.helper"
/bin/sleep 601 </dev/null >/dev/null 2>&1 &
echo $! > "$1.pid"
exit 0
EOF
mkdir -p "${RCD}"

echo "=== rc through svc tests ==="
wait_for 300 "${JFTEST}" unix-connect stream /var/run/svcd.sk || fail "svcd is not running"

echo "--- 1. svc -w and -e"
rc=0
out=$(/sbin/svc -w -x -R 0 init rwfail /bin/sh -c 'echo out; echo err >&2; exit 7' 2>&1) || rc=$?
expect_eq "-w exit code" "${rc}" "7"
expect_eq "-w output" "${out}" "out
err"
wait_for 30 no_service rwfail || fail "-x left a failed service behind"
rc=0
/sbin/svc -w -x -R 0 init rwsig /bin/sh -c 'kill -9 $$' || rc=$?
expect_eq "-w killed by a signal" "${rc}" "137"
rc=0
out=$(/sbin/svc -w -x -R 0 init rwexec /nonexistent 2>&1) || rc=$?
expect_eq "-w missing command" "${rc}" "99"
expect_match "-w missing command" "${out}" "*unable to exec*"
expect_eq "-w large output" "$(/sbin/svc -w -x -R 0 init rwbig /bin/sh -c 'jot 40000' | cksum)" "$(jot 40000 | cksum)"
begin=$(date +%s)
out=$(/sbin/svc -w -x -R 0 init rwnoisy /bin/sh -c '(while :; do echo noise; done) & echo $!' | wc -c)
[ $(($(date +%s) - begin)) -lt 10 ] || fail "-w waits for a noisy daemon"
/sbin/svc kill rwnoisy >/dev/null
out=$(/sbin/svc -w -f init rwfg /bin/sleep 1 2>&1) && fail "-w -f accepted"
expect_match "-w -f" "${out}" "*-w*"
begin=$(date +%s)
/sbin/svc -w -x -R 0 init rwdaemon /bin/sh -c 'sleep 2; sleep 600 & echo ready' > "${work}/w.out" || fail "-w daemon"
[ $(($(date +%s) - begin)) -ge 2 ] || fail "-w did not wait"
expect_eq "-w daemon output" "$(cat "${work}/w.out")" "ready"
expect_match "-w service keeps running" "$(/sbin/svc status rwdaemon)" "*running*"
expect_match "-w output is logged" "$(/sbin/svc log rwdaemon)" "*ready*"
/sbin/svc init rwdaemon6 /bin/sleep 600 >/dev/null
/sbin/svc -e exit rwdaemo >/dev/null 2>&1 && fail "-e accepted a prefix"
/sbin/svc -e exit rwdaemon >/dev/null || fail "-e exit"
no_service rwdaemon || fail "-e exit left the service"
expect_match "-e spares longer labels" "$(/sbin/svc status rwdaemon6)" "*running*"
/sbin/svc -e kill rwdaemon6 >/dev/null
mkdir "${SESS}"
out=$(in_sess /sbin/svc -w -x -R 0 init rwsess /bin/sh -c 'echo hi; exit 5' 2>&1)
expect_eq "-w through svcd: exit code" "$?" "5"
expect_eq "-w through svcd: output" "${out}" "hi"

echo "--- 2. default start and stop"
script rsone 'rsone_svc="YES"'
out=$("${RCD}/rsone" start 2>&1) || fail "rsone start"
expect_eq "start output" "${out}" "Starting rsone.
output of ${work}/rsone
errors of ${work}/rsone"
main=$(cat "${work}/rsone.pid")
helper=$(cat "${work}/rsone.helper")
expect_eq "daemon namespace" "$(ns_of "${main}")" "${NS}/services/service.rsone"
expect_eq "svc namespace" "$(ns_of "$(cat /var/run/service.rsone.pid)")" "${NS}/services"
expect_match "rc status" "$("${RCD}/rsone" status)" "*running as pid ${main}*"
expect_match "second start" "$("${RCD}/rsone" start 2>&1)" "*already running*"
kill "${main}"
wait_for 50 gone "${main}"
kill -0 "${helper}" || fail "helper died with the main process"
"${RCD}/rsone" start >/dev/null 2>&1 || fail "start after the main process died"
gone "${helper}" || fail "start left the old helper behind"
helper=$(cat "${work}/rsone.helper")
"${RCD}/rsone" stop >/dev/null 2>&1 || fail "rsone stop"
gone "${helper}" || fail "stop left the helper behind"
no_service rsone || fail "stop left svc behind"
[ ! -e "${NS}/services/service.rsone" ] || fail "stop left the namespace behind"
"${RCD}/rsone" start >/dev/null 2>&1
kill "$(cat "${work}/rsone.pid")"
helper=$(cat "${work}/rsone.helper")
wait_for 50 gone "$(cat "${work}/rsone.pid")"
"${RCD}/rsone" stop >/dev/null 2>&1 || fail "stop after the main process died"
gone "${helper}" || fail "stop after the main process died left the helper behind"

echo "--- 3. failing start"
: > "${work}/rsone.fail"
out=$("${RCD}/rsone" start 2>&1)
expect_match "failed start output" "${out}" "*errors of*"
wait_for 30 no_service rsone || fail "failed start left svc behind"
rm "${work}/rsone.fail"
script rsthree "rsthree_svc=YES
start_postcmd='touch ${work}/post'"
: > "${work}/rsthree.fail"
"${RCD}/rsthree" start >/dev/null 2>&1
[ ! -e "${work}/post" ] || fail "postcmd ran after a failed start"

echo "--- 4. prefixes, user, environment, disabled"
script rstwo 'rstwo_svc="YES"'
script rstwo6 'rstwo6_svc="YES"
rstwo6_env="MARK=seen"
rstwo6_chdir="/usr"'
"${RCD}/rstwo" start >/dev/null 2>&1
"${RCD}/rstwo6" start >/dev/null 2>&1
other=$(cat "${work}/rstwo6.pid")
"${RCD}/rstwo" stop >/dev/null 2>&1
kill -0 "${other}" || fail "stop rstwo hit rstwo6"
expect_match "env" "$(ps -e -ww -o command= -p "${other}")" "*MARK=seen*"
"${RCD}/rstwo6" stop >/dev/null 2>&1
script rsuser 'rsuser_svc="YES"
rsuser_user="nobody"'
: > "${work}/rsuser.pid"; : > "${work}/rsuser.helper"
chown nobody "${work}/rsuser.pid" "${work}/rsuser.helper"
"${RCD}/rsuser" start >/dev/null 2>&1 || fail "rsuser start"
main=$(cat "${work}/rsuser.pid")
expect_eq "user" "$(ps -o user= -p "${main}" | tr -d ' ')" "nobody"
expect_eq "user service namespace" "$(ns_of "${main}")" "${NS}/services/service.rsuser"
"${RCD}/rsuser" stop >/dev/null 2>&1
script rsoff 'rsoff_svc="NO"'
"${RCD}/rsoff" start >/dev/null 2>&1
expect_eq "svc=NO" "$(ns_of "$(cat "${work}/rsoff.pid")")" "${NS}"
no_service rsoff || fail "svc=NO used svc"
"${RCD}/rsoff" stop >/dev/null 2>&1
kill "$(cat "${work}/rsoff.helper")"

echo "--- 5. custom start_cmd"
script rscust 'rscust_svc="YES"
start_precmd="rscust_pre"
start_cmd="rscust_start"
stop_cmd="rscust_stop"
rscust_pre() { "'"${JFTEST}"'" readlink /proc/curproc/jail > "'"${work}"'/rscust.pre"; }
rscust_start() {
	echo "custom start"
	echo "mark=${_rc_svc_start-unset}" > "'"${work}"'/rscust.env"
	/bin/sh "'"${work}"'/daemon.sh" "'"${work}"'/rscust"
}
rscust_stop() { kill "$(cat "'"${work}"'/rscust.pid")"; }'
out=$("${RCD}/rscust" start 2>&1) || fail "rscust start"
expect_match "custom start output" "${out}" "*custom start*"
expect_eq "precmd stays in the root namespace" "$(cat "${work}/rscust.pre")" "${NS}"
expect_eq "custom start namespace" "$(ns_of "$(cat "${work}/rscust.pid")")" "${NS}/services/service.rscust"
expect_eq "marker is not passed on" "$(cat "${work}/rscust.env")" "mark=unset"
helper=$(cat "${work}/rscust.helper")
"${RCD}/rscust" stop >/dev/null 2>&1 || fail "rscust stop"
gone "${helper}" || fail "custom stop left the helper behind"
script rscustno 'start_cmd="/bin/sh '"${work}/daemon.sh ${work}/rscustno"'"'
"${RCD}/rscustno" start >/dev/null 2>&1
expect_eq "custom start is opt-in" "$(ns_of "$(cat "${work}/rscustno.pid")")" "${NS}"
kill "$(cat "${work}/rscustno.pid")" "$(cat "${work}/rscustno.helper")"
# Several services in one script, and one instance per argument.
cat > "${RCD}/rsmulti" <<EOF
#!/bin/sh
. /etc/rc.subr
load_rc_config rsmulti
for name in rsmulti rsmulti_a; do
	rcvar="\${name}_enable"
	eval \${name}_enable=YES \${name}_svc=YES
	svc_label="\${name}\${2:+.\$2}"
	pidfile="${work}/\${svc_label}.pid"
	procname=/bin/sleep
	start_cmd="/bin/sh ${work}/daemon.sh ${work}/\${svc_label}"
	stop_cmd="kill \\\$(cat \${pidfile})"
	run_rc_command "\$1"
done
EOF
chmod 0755 "${RCD}/rsmulti"
"${RCD}/rsmulti" start if0 >/dev/null 2>&1
"${RCD}/rsmulti" start if1 >/dev/null 2>&1
for label in rsmulti.if0 rsmulti_a.if0 rsmulti.if1 rsmulti_a.if1; do
	expect_eq "instance ${label}" "$(ns_of "$(cat "${work}/${label}.pid")")" \
	    "${NS}/services/service.${label}"
done
"${RCD}/rsmulti" stop if0 >/dev/null 2>&1
no_service rsmulti.if0 || fail "stop if0"
kill -0 "$(cat "${work}/rsmulti.if1.pid")" || fail "stop if0 hit if1"
"${RCD}/rsmulti" stop if1 >/dev/null 2>&1

echo "--- 6. started from a session"
for how in "${RCD}/rsone restart" "service rsone restart" "service rsone forcerestart"; do
	in_sess ${how} > "${work}/how.out" 2>&1 || fail "${how}: $(cat "${work}/how.out")"
	expect_match "${how}: output" "$(cat "${work}/how.out")" "*output of*"
	expect_eq "${how}: namespace" "$(ns_of "$(cat "${work}/rsone.pid")")" "${NS}/services/service.rsone"
done
(cd "${RCD}" && in_sess ./rsone restart >/dev/null 2>&1) || fail "relative script path"
expect_match "status in a session" "$(in_sess service rsone status)" "*running as pid*"
in_sess service rsone stop >/dev/null 2>&1 || fail "stop in a session"
no_service rsone || fail "stop in a session left svc behind"
in_sess service rsoff start >/dev/null 2>&1 || fail "rsoff from a session"
expect_eq "svc=NO from a session" "$(ns_of "$(cat "${work}/rsoff.pid")")" "${NS}"
"${RCD}/rsoff" stop >/dev/null 2>&1
kill "$(cat "${work}/rsoff.helper")"
in_sess "${RCD}/rsmulti" start if2 >/dev/null 2>&1 || fail "instance from a session"
for label in rsmulti.if2 rsmulti_a.if2; do
	expect_eq "session instance ${label}" "$(ns_of "$(cat "${work}/${label}.pid")")" \
	    "${NS}/services/service.${label}"
done
"${RCD}/rsmulti" stop if2 >/dev/null 2>&1
script rshere 'rc_session="YES"
start_cmd="'"${JFTEST}"' readlink /proc/curproc/jail"'
expect_eq "rc_session keeps the script here" "$(in_sess "${RCD}/rshere" start)" "${SESS}"
# A daemon that keeps the output of its start script must survive writing to it.
script rswriter 'start_cmd="rswriter_start"
rswriter_start() { (trap - PIPE; while sleep 0.2; do echo tick; done) & echo $! > "'"${work}"'/rswriter.pid"; }'
in_sess service rswriter start >/dev/null 2>&1 || fail "rswriter start"
sleep 1
kill "$(cat "${work}/rswriter.pid")" || fail "daemon died of its closed output"
chroot -u nobody -g nobody / "${RCD}/rsone" start 2>&1 | grep -q svcd &&
    fail "unprivileged start went to svcd"
out=$(in_sess /sbin/svc rc relative start 2>&1) && fail "relative rc script accepted"
expect_match "relative rc script" "${out}" "*absolute*"
out=$(in_sess /sbin/svc rc /etc/rc.d/none start 2>&1)
expect_eq "missing rc script" "$?" "127"
in_sess /sbin/svc init rsprobe /bin/sleep 600 >/dev/null
out=$(printf 'rc /usr/bin/touch %s\n' "${work}/evil" |
    "${JFTEST}" unix-request /var/run/service.rsprobe.sk 2>&1)
expect_match "rc through a service socket" "${out}" "*not accepted*"
[ ! -e "${work}/evil" ] || fail "a service socket ran a script"
/sbin/svc -e kill rsprobe >/dev/null

echo "--- 7. without svcd"
cp -p /etc/ttys "${work}/ttys"
sed 's|^\(svcd.*\)[[:space:]]on|\1 off|' "${work}/ttys" > /etc/ttys
last=$(cat /var/run/svcd.pid)
kill -HUP 1
wait_for 100 gone "${last}" || fail "init did not stop svcd"
out=$(in_sess service rsone start 2>&1) && fail "start without svcd succeeded"
expect_match "start without svcd" "${out}" "*svcd*"
no_service rsone || fail "start without svcd started something"
"${RCD}/rsone" start >/dev/null 2>&1 || fail "start in the root namespace needs svcd"
"${RCD}/rsone" stop >/dev/null 2>&1
cp -p "${work}/ttys" /etc/ttys
kill -HUP 1

if grep -qs 'rc_svc_enable="YES"' /etc/rc.conf.local; then
	echo "--- 8. boot with rc_svc_enable=YES"
	wait_for 400 "${JFTEST}" unix-connect stream /var/run/svcd.sk || fail "svcd did not return"
	for s in syslogd rpcbind mountd nfsd dntpd sendmail_submit sendmail_clientmqueue; do
		if [ -d "${NS}/services/service.${s}" ]; then
			grep -q . "${NS}/services/service.${s}/jail.pids" || fail "${s}: empty namespace"
		else
			fail "${s} is not a service"
		fi
	done
	for s in sshd cron inetd devd; do
		[ ! -e "${NS}/services/service.${s}" ] || fail "${s} must stay in the root namespace"
		pgrep -x "${s}" >/dev/null || fail "${s} is not running"
	done
	strays > "${work}/strays"
	[ ! -s "${work}/strays" ] ||
	    fail "unexpected in the root namespace: $(cat "${work}/strays")"
	# Make sure that the check does find something.
	/usr/sbin/daemon /bin/sleep 603
	wait_for 50 pgrep -f 'sleep 603' || fail "no stray process"
	expect_match "stray process" "$(strays)" "*sleep 603*"
	pkill -f 'sleep 603'
	for s in syslogd rpcbind; do
		service "${s}" restart >/dev/null 2>&1
		grep -q . "${NS}/services/service.${s}/jail.pids" || fail "${s} restart"
	done
	/bin/sh /etc/rc.shutdown >/dev/null 2>&1
fi

rm -f "${RCD}"/rs*
rmdir "${SESS}" || fail "session namespace is busy"
expect_eq "no namespaces left" "$(ls "${NS}/services" | grep -c 'service\.r[sw]')" "0"
rm -rf "${work}"
if [ "${failures}" -ne 0 ]; then
	echo "rcsvc: ${failures} failure(s)"
	exit 1
fi
echo "rcsvc: all checks passed"
