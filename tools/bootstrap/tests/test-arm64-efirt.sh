#!/bin/sh
# Usage: test-arm64-efirt.sh serial.log YYYY-MM-DD [date-after-reboot]
# For a writeback check, boot with -rtc base=2028-02-29T12:34:00, run
# date -u 202803011234.00 and reboot. Expect 2028-02-29 then 2028-03-01.
set -eu
awk -v first="${2:?expected UTC date}" -v second="${3-}" '
/^efi0: UEFI Runtime Services initialized/ { boot++; root = rtc = 0 }
/^Mounting root from ufs:serno\/dfly-root-1/ { root = 1 }
/^UEFI RTC: / { rtc = (root && $3 == (boot == 1 ? first : second)) }
/^Enter full pathname of shell/ { if (rtc) passed++ }
/^panic:|^UEFI RTC: SetTime failed/ { failed = 1 }
END { exit (failed || passed != boot || boot != (second == "" ? 1 : 2)) }
' "$1"
