#!/bin/sh
#
# svcd(8) regression tests.  Runs as root from the root namespace of a guest
# that has reached multi-user mode, because init(8) starts svcd from ttys(5).

set -u

PATH=/sbin:/bin:/usr/sbin:/usr/bin
export PATH

JFTEST=${JFTEST:-/root/jftest}
NS=/var/run/jailfs
SK=/var/run/svcd.sk
SESS="${NS}/users/svcdtest"
work=$(mktemp -d /tmp/svcd.XXXXXX)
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

svcd_pid() {
	cat /var/run/svcd.pid
}

svcd_answers() {
	"${JFTEST}" unix-connect stream "${SK}" && kill -0 "$(svcd_pid)"
}

# Run a command as root inside a session namespace.
in_sess() {
	sh -c 'echo 0 > "$0/jail.pids" && exec "$@"' "${SESS}" "$@"
}

# expect_refused <description> <pattern> <command...>
expect_refused() {
	er_desc=$1
	er_pattern=$2
	shift 2
	er_rc=0
	er_out=$("$@" 2>&1) || er_rc=$?
	expect_eq "${er_desc}: exit code" "${er_rc}" "1"
	expect_match "${er_desc}" "${er_out}" "${er_pattern}"
}

echo "=== svcd tests ==="
echo "--- 1. started by init in the root namespace"
wait_for 300 svcd_answers || fail "init did not start svcd"
first=$(svcd_pid)
expect_eq "svcd namespace" "$(ns_of "${first}")" "${NS}"
expect_eq "svcd parent" "$(ps -o ppid= -p "${first}" | tr -d ' ')" "1"
expect_eq "socket owner and mode" "$(stat -f '%u:%g:%OLp' "${SK}")" "0:0:644"
expect_refused "second instance" "*already running*" /sbin/svcd
expect_eq "second instance left the first alone" "$(svcd_pid)" "${first}"
svcd_answers || fail "second instance broke the socket"

echo "--- 2. root in a session starts a system service"
mkdir "${SESS}"
expect_eq "session helper" "$(in_sess "${JFTEST}" readlink /proc/curproc/jail)" "${SESS}"
expect_refused "svcd outside the root namespace" "*root namespace*" in_sess /sbin/svcd
cat > "${work}/probe.sh" <<'EOS'
#!/bin/sh
env | sort > "$1.env"
pwd > "$1.pwd"
umask > "$1.umask"
ulimit -a > "$1.limits"
fstat -p $$ | awk 'NR > 1 && $4 ~ /^[0-9]+$/ && $4 > 2 && !/probe.sh/' > "$1.fds"
echo done > "$1.done"
exec sleep 600
EOS
cat > "${work}/caller.sh" <<EOS
#!/bin/sh
cd "${work}" && exec 7</etc/passwd && umask 077 && ulimit -n 100 &&
LEAK=yes HOME=/leak PATH=/leak:\$PATH /sbin/svc init sdone /bin/sh "${work}/probe.sh" "${work}/fwd"
EOS
out=$(in_sess sh "${work}/caller.sh" 2>&1)
expect_eq "forwarded init: exit code" "$?" "0"
expect_match "forwarded init: output" "${out}" "*initializing new service: sdone*"
wait_for 50 test -s "${work}/fwd.done" || fail "forwarded service did not run"
sup=$(cat /var/run/service.sdone.pid)
expect_eq "service demon namespace" "$(ns_of "${sup}")" "${NS}/services"
svc=$(cat "${NS}/services/service.sdone/jail.pids")
expect_eq "service namespace" "$(ns_of "${svc}")" "${NS}/services/service.sdone"
expect_eq "environment" "$(grep -vE '^(PWD|OLDPWD|SHLVL|_)=' "${work}/fwd.env" | tr '\n' ' ')" \
    "HOME=/ PATH=/sbin:/bin:/usr/sbin:/usr/bin:/usr/local/sbin "
expect_eq "working directory" "$(cat "${work}/fwd.pwd")" "/"
expect_eq "umask" "$(cat "${work}/fwd.umask")" "0022"
expect_eq "no inherited descriptors" "$(cat "${work}/fwd.fds")" ""
# This script was started by rc, so a direct init shows the boot limits.
/sbin/svc init sdboot /bin/sh "${work}/probe.sh" "${work}/boot" >/dev/null
wait_for 50 test -s "${work}/boot.done" || fail "direct service did not run"
expect_eq "direct init uses the services directory" \
    "$(ns_of "$(cat /var/run/service.sdboot.pid)")" "${NS}/services"
expect_eq "limits match services started at boot" \
    "$(cat "${work}/fwd.limits")" "$(cat "${work}/boot.limits")"

echo "--- 3. the service does not depend on the session or on svcd"
in_sess sleep 600 &
wait_for 50 grep -q . "${SESS}/jail.pids" || fail "session is empty"
echo 1 > "${SESS}/jail.kill"
wait 2>/dev/null
wait_for 50 grep -q "populated 0" "${SESS}/jail.events" || fail "session survived"
kill -9 "${first}"
respawned() {
	[ "$(svcd_pid)" != "${first}" ] && svcd_answers
}
wait_for 100 respawned || fail "init did not restart svcd"
expect_eq "new svcd namespace" "$(ns_of "$(svcd_pid)")" "${NS}"
expect_eq "service demon survived" "$(cat /var/run/service.sdone.pid)" "${sup}"
expect_eq "service survived" "$(cat "${NS}/services/service.sdone/jail.pids")" "${svc}"
kill -0 "${svc}" || fail "service process is gone"
expect_match "status from a session" "$(in_sess /sbin/svc status sdone)" "*running*"
in_sess /sbin/svc kill sdone >/dev/null || fail "kill from a session failed"
[ ! -e /var/run/service.sdone.sk ] || fail "kill left the service behind"

echo "--- 4. results and arguments"
expect_refused "duplicate label" "*already active*" in_sess /sbin/svc init sdboot /bin/sleep 60
expect_refused "missing command" "*requires a label and command*" in_sess /sbin/svc init sdnone
expect_refused "bad parent" "*not a jailfs*" in_sess /sbin/svc -J /tmp init sdnone /bin/sleep 60
[ ! -e /var/run/service.sdnone.sk ] || fail "failed init left a socket"
cat > "${work}/args.sh" <<'EOS'
#!/bin/sh
out=$1
shift
{ echo "$#"; for a in "$@"; do printf '<%s>\n' "$a"; done; } > "${out}.tmp"
mv "${out}.tmp" "${out}"
sleep 600
EOS
in_sess /sbin/svc init sdargs /bin/sh "${work}/args.sh" "${work}/args" \
    'a b' 'two
lines' '' 'back\slash \' '-x' '' >/dev/null || fail "init with unusual arguments"
wait_for 50 test -s "${work}/args" || fail "sdargs did not run"
expect_eq "arguments arrive unchanged" "$(cat "${work}/args")" "6
<a b>
<two
lines>
<>
<back\\slash \\>
<-x>
<>"
/sbin/svc kill sdargs >/dev/null

echo "--- 5. refused requests"
expect_refused "foreground mode" "*-f*" in_sess /sbin/svc -f init sdbad /bin/sleep 60
expect_refused "debug mode" "*-f*" in_sess /sbin/svc -d init sdbad /bin/sleep 60
for opt in -p -l -c -j; do
	expect_refused "relative ${opt}" "*absolute*" \
	    in_sess /sbin/svc "${opt}" rel/path init sdbad /bin/sleep 60
done
expect_refused "relative command" "*absolute*" in_sess /sbin/svc init sdbad ./sleep 60
expect_eq "refused requests start nothing" "$(ls /var/run | grep -c sdbad)" "0"
chroot -u nobody -g nobody / "${JFTEST}" unix-connect stream "${SK}" 2>/dev/null &&
    fail "nobody can connect"
chroot -u nobody -g wheel / "${JFTEST}" unix-connect stream "${SK}" 2>/dev/null &&
    fail "wheel member can connect"
# request <argument...>: a raw svcd request
request() {
	{ printf '%s\0' "$#" "$@"; }
}
chmod 0666 "${SK}"
request svc init sdbad /bin/sleep 60 > "${work}/req"
out=$(chroot -u nobody -g nobody / "${JFTEST}" unix-request "${SK}" < "${work}/req" 2>&1 | tr '\0' '|')
expect_match "uid check" "${out}" "*Permission denied*|1"
chmod 0644 "${SK}"
out=$(request reboot now | "${JFTEST}" unix-request "${SK}" 2>&1 | tr '\0' '|')
expect_match "unknown request" "${out}" "*unknown request*|1"
# A truncated request must not run, whatever the cut-off point.
size=$(stat -f %z "${work}/req")
out=$("${JFTEST}" unix-request "${SK}" </dev/null 2>&1 | tr '\0' '|')
expect_match "empty request" "${out}" "*malformed request*|1"
cut=1
while [ "${cut}" -lt "${size}" ]; do
	out=$(dd if="${work}/req" bs=1 count="${cut}" 2>/dev/null | "${JFTEST}" unix-request "${SK}" 2>&1 | tr '\0' '|')
	expect_match "request cut after ${cut} bytes" "${out}" "*malformed request*|1"
	cut=$((cut + 1))
done
[ ! -e /var/run/service.sdbad.sk ] || fail "a refused request started a service"
out=$(printf 'init sdevil /usr/bin/touch %s\n' "${work}/evil" |
    "${JFTEST}" unix-request /var/run/service.sdboot.sk 2>&1)
expect_match "init through a service socket" "${out}" "*init is not accepted*"
sleep 0.5
[ ! -e "${work}/evil" ] || fail "a service socket ran init"
expect_match "service survives remote init" "$(/sbin/svc status sdboot)" "*running*"

echo "--- 6. concurrent requests"
i=0
while [ "${i}" -lt 20 ]; do
	(in_sess /sbin/svc init "sdpar${i}" /bin/sleep 600 >/dev/null 2>&1; echo $? > "${work}/par.${i}") &
	i=$((i + 1))
done
wait
expect_eq "all concurrent requests succeed" "$(cat "${work}"/par.* | sort | uniq -c | tr -s ' ')" " 20 0"
sleep 0.5
expect_eq "all concurrent services run" \
    "$(/sbin/svc status sdpar | grep -c running)" "20"
/sbin/svc kill sdpar >/dev/null

echo "--- 7. without svcd"
cp -p /etc/ttys "${work}/ttys"
sed 's|^\(svcd.*\)[[:space:]]on|\1 off|' "${work}/ttys" > /etc/ttys
last=$(svcd_pid)
kill -HUP 1
wait_for 100 sh -c "! kill -0 ${last}" || fail "init did not stop svcd"
expect_refused "init without svcd" "*svcd*" in_sess /sbin/svc init sdlost /bin/sleep 60
[ ! -e /var/run/service.sdlost.sk ] || fail "service started without svcd"
expect_eq "nothing left in the session" "$(ls "${SESS}" | grep -vc '^jail\.')" "0"
/sbin/svc init sddirect /bin/sleep 60 >/dev/null || fail "direct init needs svcd"
/sbin/svc kill sddirect >/dev/null
cp -p "${work}/ttys" /etc/ttys
kill -HUP 1
wait_for 400 svcd_answers || fail "init did not start svcd again"
in_sess /sbin/svc init sdlost /bin/sleep 60 >/dev/null || fail "svcd does not work after its return"

/sbin/svc kill sd >/dev/null
expect_eq "no namespaces left" "$(ls "${NS}/services" | grep -c 'service\.sd')" "0"
rmdir "${SESS}" || fail "session namespace is busy"
rm -rf "${work}"
if [ "${failures}" -ne 0 ]; then
	echo "svcd: ${failures} failure(s)"
	exit 1
fi
echo "svcd: all checks passed"
