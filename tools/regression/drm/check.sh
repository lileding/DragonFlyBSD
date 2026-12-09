#!/bin/sh
set -eu
tr -d '\r' < "$1" | awk '
/^DRM-TEST-BEGIN$/ { started=1 }
/FAIL|ERROR|panic:|Fatal trap|link_elf:/ { print; bad=1 }
started && / PASS / { print; passed[$1]++ }
started && /drm_WARN_ON|WARNING !list_empty/ { print; bad=1 }
started && /^kms console: xpixels 640 ypixels 480 depth 32$/ { console=1 }
started && /^DUMB scanout frames=17 mismatch=0$/ { pixels=1 }
started && /^([A-Z]+-LOAD|KMSTEST|VMTEST)=0$/ { success[$0]=1 }
started && /^DRM-TEST-END$/ { finished=1 }
END {
    split("DRM-LOAD NVGPU-LOAD PCI-LOAD KMS-LOAD KMSTEST TS-LOAD PROBE-LOAD VMTEST PRIME-LOAD SYNC-LOAD", keys)
    for (i in keys) if (!success[keys[i] "=0"]) {print "Missing", keys[i]; bad=1}
    split("FENCEFD FBTHREAD NVBO FIRMWARE POWER SYSCONS DISPLAYPM BAR INTX MSI DMA PCI PCIINFO KMS NODE GPIO LINK MST EDID HPD DUMB VBL SCHED MOVE TTM VM USER PRIME OPAQUE SYNC_FILE SYNCOBJ", groups)
    for (i in groups) if (!passed[groups[i]]) {print "Missing", groups[i]; bad=1}
    if (!console) {print "Missing syscons framebuffer registration"; bad=1}
    if (!finished || !pixels || passed["TTM"] != 4 || bad) exit 1
    print "DRM regression passed"
}'
