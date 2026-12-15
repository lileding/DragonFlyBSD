#!/usr/bin/env python3
"""Boot an aarch64 DragonFly UEFI image and run the DPorts proof commands.

The serial console is driven through pipes (no pty is needed).  The output
is logged verbatim; exit status of every proof command is checked as part of
the marker line emitted by the shell.
"""
import os, re, selectors, subprocess, sys, time

EFI = os.environ.get('QEMU_EFI', '/opt/homebrew/share/qemu/edk2-aarch64-code.fd')

def main():
    if len(sys.argv) != 3:
        print('usage: dports-qemu.py UEFI_IMG SERIAL_LOG', file=sys.stderr)
        return 2
    image, logpath = sys.argv[1], sys.argv[2]
    log = open(logpath, 'wb')
    args = ['qemu-system-aarch64', '-M', 'virt,gic-version=2',
            '-cpu', 'cortex-a72', '-accel', 'tcg', '-m', '512',
            '-bios', EFI,
            '-device', 'pcie-root-port,id=rp1,bus=pcie.0,chassis=1',
            '-device', 'qemu-xhci,id=xhci,bus=rp1',
            '-drive', 'file=%s,format=raw,if=none,id=root,snapshot=on' % image,
            '-device', 'nvme,drive=root,serial=dfly-root', '-device', 'ramfb',
            '-device', 'pcie-root-port,id=rp2,bus=pcie.0,chassis=2',
            '-netdev', 'user,id=lan',
            '-device', 'e1000e,bus=rp2,netdev=lan,romfile=',
            '-display', 'none', '-serial', 'stdio', '-monitor', 'none']
    p = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    sel = selectors.DefaultSelector()
    sel.register(p.stdout, selectors.EVENT_READ)
    buf = bytearray()
    pos = 0

    def pump(wait):
        for _key, _ev in sel.select(timeout=wait):
            data = os.read(p.stdout.fileno(), 4096)
            if not data:
                return False
            log.write(data)
            log.flush()
            buf.extend(data)
        return True

    def wait_for(pattern, timeout):
        nonlocal pos
        rx = re.compile(pattern)
        deadline = time.time() + timeout
        while time.time() < deadline:
            s = bytes(buf[pos:]).decode('latin1')
            m = rx.search(s)
            if m:
                pos += m.end()
                return m
            if p.poll() is not None:
                raise SystemExit('qemu exited before ' + pattern)
            pump(1)
        tail = bytes(buf[-3000:]).decode('latin1', 'replace').replace('\r', '\n')
        raise SystemExit('timeout waiting for %s\n%s' % (pattern, tail))

    def send(text):
        p.stdin.write(text.encode())
        p.stdin.flush()

    try:
        wait_for('login: ', 600)
        send('root\r')
        wait_for(r'#\s*$', 300)
        tcl_lines = [
            'puts "tcl-version=[info patchlevel]"',
            'puts "tcl-ok-[expr {6*7}]"',
            'set f /tmp/tcl-dports-test.txt',
            'set o [open $f w]',
            'puts -nonewline $o "hello-from-tcl"',
            'close $o',
            'set i [open $f r]',
            'set d [read $i]',
            'close $i',
            'puts "tcl-file=$d"',
            'puts "tcl-http=[package require http]"',
            'puts "tcl-library=[info library]"',
        ]
        tcl_words = " ".join("'" + line + "'" for line in tcl_lines)
        tcl_cmd = ("printf '%s\\n' " + tcl_words +
                   " > /tmp/tcltest.tcl; /usr/local/bin/tclsh8.6 /tmp/tcltest.tcl")
        steps = [
            ('uname -a', 'uname'),
            ('id -u', 'id'),
            ('mount', 'mount'),
            ('/usr/local/bin/gmake --version', 'gmake'),
            ('/usr/local/bin/zstd --version', 'zstd'),
            ('/usr/local/sbin/pkg-static --version', 'pkgver'),
            ('/usr/local/sbin/pkg-static info', 'pkginfo'),
            ("mkdir -p /tmp/gmtest; echo 'all:;@echo gmake-ok-42' "
             "> /tmp/gmtest/Makefile; /usr/local/bin/gmake -C /tmp/gmtest", 'gmaketest'),
            ('echo hello-from-dports > /tmp/hello; /usr/local/bin/zstd -q -c '
             '/tmp/hello | /usr/local/bin/zstd -q -d', 'zstdtest'),
            (tcl_cmd, 'tcltest'),
        ]
        for cmd, name in steps:
            send(cmd + '; echo __DPORTS_' + name + '=$?\r')
            m = wait_for(r'\n__DPORTS_' + name + r'=(\d+)\r?\n', 180)
            if m.group(1) != '0':
                raise SystemExit('command failed: %s (%s)' % (cmd, m.group(1)))
        send('echo __DPORTS_DONE__\r')
        wait_for(r'\n__DPORTS_DONE__\r?\n', 120)
        send('sync; shutdown -p now\r')
        deadline = time.time() + 90
        while time.time() < deadline and p.poll() is None:
            pump(1)
        if p.poll() is None:
            p.kill()
        rc = p.wait()
        print('QEMU_RC', rc, 'log', logpath)
        return 0 if rc == 0 else 1
    finally:
        try: p.kill()
        except Exception: pass
        log.close()

if __name__ == '__main__':
    sys.exit(main())
