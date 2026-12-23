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
# rc.subr looks for the process name, which changes with exec.
until ps -o ucomm= -p $! | grep -q sleep; do
	sleep 0.1
done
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

echo "--- 7. svc killed, signalled, and unusual services"
mount -u -o rw / || fail "jailfs is mistaken for the root file system"
svcpid() { cat "/var/run/service.$1.pid"; }
no_node() { [ -z "$(ls "${NS}/services" | grep "^service\.$1")" ]; }
clean() { no_service "$1" && no_node "$1" && [ ! -L "/var/run/service.$1.ns" ]; }
# A killed svc: both stop and init get rid of what it left behind.
"${RCD}/rsone" start >/dev/null 2>&1
expect_eq "namespace link" "$(readlink /var/run/service.rsone.ns)" "${NS}/services/service.rsone"
helper=$(cat "${work}/rsone.helper")
kill -9 "$(svcpid rsone)"
"${RCD}/rsone" stop >/dev/null 2>&1 || fail "stop without svc"
gone "${helper}" || fail "stop without svc left the helper behind"
clean rsone || fail "stop without svc left something behind"
/sbin/svc init rwkill /bin/sh -c 'trap "echo > '"${work}"'/term; exit" TERM; while :; do sleep 0.2; done' >/dev/null
sleep 1
main=$(pgrep -P "$(svcpid rwkill)")
kill -9 "$(svcpid rwkill)"
/sbin/svc init rwkill /bin/sleep 600 >/dev/null || fail "init after svc was killed"
gone "${main}" || fail "init left the old service running"
[ -e "${work}/term" ] || fail "the old service was not asked to terminate"
sleep 0.5
expect_eq "namespace is reused" "$(ns_of "$(pgrep -P "$(svcpid rwkill)")")" "${NS}/services/service.rwkill"
# A live svc whose socket is gone keeps its files.
rm /var/run/service.rwkill.sk
/sbin/svc -e exit rwkill >/dev/null 2>&1 && fail "exit without a socket succeeded"
kill -0 "$(svcpid rwkill)" || fail "exit without a socket removed the pid file"
kill -TERM "$(svcpid rwkill)"
wait_for 50 clean rwkill || fail "SIGTERM left something behind"
# Signals, also when the caller ignores SIGHUP, and with -x.
(trap '' HUP; "${RCD}/rsone" start >/dev/null 2>&1)
main=$(svcpid rsone)
helper=$(cat "${work}/rsone.helper")
old=$(cat "${work}/rsone.pid")
kill -HUP "${main}"
wait_for 100 gone "${old}" || fail "SIGHUP did not stop the service"
wait_for 100 sh -c 'kill -0 "$(cat "$0")"' "${work}/rsone.pid" || fail "SIGHUP did not restart the service"
gone "${helper}" || fail "SIGHUP left the helper behind"
expect_eq "SIGHUP keeps svc" "$(svcpid rsone)" "${main}"
helper=$(cat "${work}/rsone.helper")
kill -TERM "${main}"
wait_for 150 clean rsone || fail "SIGTERM left something behind"
gone "${helper}" || fail "SIGTERM left the helper behind"
/sbin/svc -x init rwrest /bin/sleep 600 >/dev/null
sleep 0.5
main=$(svcpid rwrest)
old=$(pgrep -P "${main}")
/sbin/svc -e restart rwrest >/dev/null || fail "restart with -x"
gone "${old}" || fail "restart with -x left the old process"
expect_match "restart with -x" "$(/sbin/svc status rwrest)" "*running*"
/sbin/svc -e stop rwrest >/dev/null
wait_for 50 clean rwrest || fail "stop with -x"
# The service still starts with the signals its caller had set up.
/sbin/svc init rwsigs /bin/sh -c 'kill -TERM $$; echo survived' >/dev/null
sleep 1
expect_match "service signal mask" "$(/sbin/svc log rwsigs; echo end)" "*end*"
/sbin/svc log rwsigs | grep -q survived && fail "SIGTERM is blocked in the service"
/sbin/svc -e exit rwsigs >/dev/null
# The socket mode does not depend on the umask.
cp "${JFTEST}" "${work}/jftest"
chmod 0755 "${work}/jftest"
chroot -u nobody -g nobody / "${work}/jftest" readlink /proc/curproc/jail >/dev/null ||
    fail "nobody cannot run jftest"
for mask in 0 077; do
	(umask "${mask}"; "${RCD}/rsone" start >/dev/null 2>&1)
	expect_eq "socket mode, umask ${mask}" "$(stat -f %Lp /var/run/service.rsone.sk)" "644"
	"${JFTEST}" unix-connect stream /var/run/service.rsone.sk || fail "root cannot connect, umask ${mask}"
	chroot -u nobody -g nobody / "${work}/jftest" unix-connect stream /var/run/service.rsone.sk 2>/dev/null &&
	    fail "nobody connects, umask ${mask}"
	"${RCD}/rsone" stop >/dev/null 2>&1
done
# Namespaces that the service made for itself.
/sbin/svc init rwnest /bin/sh -c 'cd '"${NS}"'/services/service.rwnest &&
    mkdir a a/b a/b/c b c d e f && echo 0 > a/b/c/jail.pids && exec sleep 600' >/dev/null
wait_for 50 grep -q . "${NS}/services/service.rwnest/a/b/c/jail.pids" || fail "nested namespace"
/sbin/svc -e exit rwnest >/dev/null || fail "exit with nested namespaces"
clean rwnest || fail "nested namespaces left behind"
# Output that fills the log pipe must not block the service demon.
i=0
while [ "${i}" -lt 25 ]; do
	/sbin/svc init rwloud /bin/sh -c 'while :; do echo 0123456789012345678901234567890123456789; done' >/dev/null
	sleep 0.1
	timeout --foreground 20 /sbin/svc -t 1 -e exit rwloud >/dev/null 2>&1 || break
	timeout --foreground 20 /sbin/svc -w -x -R 0 init rwbulk /usr/bin/jot 40000 >/dev/null || break
	wait_for 200 no_service rwbulk || break
	i=$((i + 1))
done
expect_eq "rounds with much output" "${i}" "25"
/sbin/svc init rwtail /bin/sh -c 'while :; do echo 0123456789; done' >/dev/null
/sbin/svc -e tailf rwtail > /dev/null 2>&1 &
tail_pid=$!
sleep 0.5
/sbin/svc -e logfile rwtail "${work}/tail.log" >/dev/null
expect_match "status during tailf" "$(timeout --foreground 20 /sbin/svc status rwtail)" "*running*"
timeout --foreground 20 /sbin/svc -e exit rwtail >/dev/null || fail "exit during tailf"
wait_for 100 gone "${tail_pid}" || fail "tailf outlives the service"
[ -s "${work}/tail.log" ] || fail "nothing in the new log file"
# The longest label whose socket path fits, and the first that does not.
long=rw$(jot -b x -s '' 81)
/sbin/svc init "${long}" /bin/sleep 600 >/dev/null || fail "83 character label"
/sbin/svc -e exit "${long}" >/dev/null || fail "exit of the 83 character label"
clean "${long}" || fail "83 character label left something behind"
out=$(/sbin/svc init "${long}x" /bin/sleep 600 2>&1) && fail "84 character label accepted"
expect_match "84 character label" "${out}" "*too long*"
[ -z "$(ls /var/run | grep "${long}")" ] || fail "84 character label left something behind"

echo "--- 8. without svcd"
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
	echo "--- 9. boot with rc_svc_enable=YES"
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
