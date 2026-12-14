/*-
 * Copyright (c) 2026 The DragonFly Project.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <sys/param.h>
#include <sys/efi.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <machine/efi.h>

/* First second beyond the last year representable by EFI_TIME. */
#define EFI_TIME_LIMIT	253402300800LL

static int
efi_is_leap_year(int year)
{
	return ((year % 4 == 0 && year % 100 != 0) || (year % 400 == 0));
}

static int
efi_days_in_month(int year, int month)
{
	static const int dm[12] = {
		31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
	};

	if (month == 2 && efi_is_leap_year(year))
		return (29);
	return (dm[month - 1]);
}

static int
efi_tm_to_timespec(const struct efi_tm *tm, struct timespec *ts)
{
	int64_t days = 0;
	int y, m;

	if (tm->tm_year < 1970 || tm->tm_year > 9999 ||
	    tm->tm_mon < 1 || tm->tm_mon > 12 ||
	    tm->tm_mday < 1 ||
	    tm->tm_mday > efi_days_in_month(tm->tm_year, tm->tm_mon) ||
	    tm->tm_hour >= 24 || tm->tm_min >= 60 || tm->tm_sec >= 60 ||
	    tm->tm_nsec >= 1000000000U ||
	    (tm->tm_tz != 2047 && (tm->tm_tz < -1440 || tm->tm_tz > 1440)))
		return (EINVAL);

	for (y = 1970; y < tm->tm_year; y++)
		days += 365 + efi_is_leap_year(y);
	for (m = 1; m < tm->tm_mon; m++)
		days += efi_days_in_month(tm->tm_year, m);
	days += tm->tm_mday - 1;

	ts->tv_sec = (((days * 24 + tm->tm_hour) * 60 + tm->tm_min) * 60) +
	    tm->tm_sec;
	if (tm->tm_tz != 2047)
		ts->tv_sec += (int64_t)tm->tm_tz * 60;
	if (ts->tv_sec < 0 || ts->tv_sec >= EFI_TIME_LIMIT)
		return (EINVAL);
	ts->tv_nsec = tm->tm_nsec;
	return (0);
}

static void
timespec_to_efi_tm(const struct timespec *ts, struct efi_tm *tm)
{
	int64_t sec, days;
	int y, m, dy, dm;

	bzero(tm, sizeof(*tm));
	sec = ts->tv_sec;
	tm->tm_sec = (uint8_t)(sec % 60);
	sec /= 60;
	tm->tm_min = (uint8_t)(sec % 60);
	sec /= 60;
	tm->tm_hour = (uint8_t)(sec % 24);
	days = sec / 24;

	y = 1970;
	while (days >= (dy = 365 + efi_is_leap_year(y))) {
		days -= dy;
		y++;
	}
	m = 1;
	while (days >= (dm = efi_days_in_month(y, m))) {
		days -= dm;
		m++;
	}
	tm->tm_year = (uint16_t)y;
	tm->tm_mon = (uint8_t)m;
	tm->tm_mday = (uint8_t)(days + 1);
	tm->tm_nsec = (uint32_t)ts->tv_nsec;
	tm->tm_tz = 0;
	tm->tm_dst = 0;
}

void
inittodr(time_t base)
{
	struct efi_tm tm;
	struct timespec ts;

	if (efi_get_time(&tm) == 0 && efi_tm_to_timespec(&tm, &ts) == 0) {
		set_timeofday(&ts);
		timespec_to_efi_tm(&ts, &tm);
		kprintf("UEFI RTC: %04u-%02u-%02u %02u:%02u:%02u UTC\n",
		    tm.tm_year, tm.tm_mon, tm.tm_mday,
		    tm.tm_hour, tm.tm_min, tm.tm_sec);
		return;
	}

	kprintf("UEFI RTC: time unavailable\n");
	if (base > 0) {
		ts.tv_sec = base;
		ts.tv_nsec = 0;
		set_timeofday(&ts);
	}
}

void
resettodr(void)
{
	struct timespec ts;
	struct efi_tm tm;
	int error;

	/* The cached tick time can predate the set_timeofday() just done. */
	nanotime(&ts);
	if (ts.tv_sec < 0 || ts.tv_sec >= EFI_TIME_LIMIT)
		return;
	timespec_to_efi_tm(&ts, &tm);
	error = efi_set_time(&tm);
	if (error && error != ENXIO)
		kprintf("UEFI RTC: SetTime failed (%d)\n", error);
}
