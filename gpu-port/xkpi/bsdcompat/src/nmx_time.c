/*
 * FreeBSD kernel time on xnu. Uptime is mach_absolute_time (monotonic, counts from boot); wall time is xnu's
 * calendar clock. sbintime_t is a 32.32 fixed-point count of seconds.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <kern/clock.h>
#include <mach/mach_time.h>

volatile time_t time_second;

static uint64_t uptime_ns(void)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

/*
 * lnl-0090: userspace CLOCK_MONOTONIC on macOS is gettimeofday() - kern.boottime (libc), not
 * mach_absolute_time: the two drift apart as the calendar clock is slewed (1.36 s after 1 h on the
 * XPS 13 9350). Absolute deadlines that userspace passes to DRM (syncobj/xe waits, built by Mesa from
 * CLOCK_MONOTONIC) must be compared in that base, or every short wait times out at once and the caller
 * spins (Metal plugin: 250 ms vkWaitForFences loop -> ~4k timed-out syncobj waits/s per process).
 */
extern int sysctlbyname(const char *, void *, size_t *, void *, size_t);
/*
 * lnl-0092: no cached boottime. A clock step (timed sync after boot; the RTC on this machine has been years off)
 * moves the calendar and kern.boottime together; a stale cached boottime made "now" jump by the step size for up to
 * a second, so a 250 ms WAIT_FOR_SUBMIT could become a wait of minutes-years and freeze WindowServer (lnl-0091).
 * Read boottime around the calendar read and retry if it changed in between.
 */
static int64_t nmx_boottime_ns(void)
{
    struct { int64_t sec; int32_t usec; int32_t pad; } bt = { 0, 0, 0 };
    size_t len = sizeof(bt);
    if (sysctlbyname("kern.boottime", &bt, &len, NULL, 0) != 0 || bt.sec <= 0)
        return 0;
    return bt.sec * 1000000000LL + (int64_t)bt.usec * 1000LL;
}
int64_t nmx_user_monotonic_ns(void)
{
    for (int tries = 0; tries < 4; tries++) {
        int64_t b0 = nmx_boottime_ns();
        if (b0 == 0)
            break;
        clock_sec_t cs;
        clock_nsec_t cn;
        clock_get_calendar_nanotime(&cs, &cn);
        if (nmx_boottime_ns() == b0)
            return (int64_t)cs * 1000000000LL + (int64_t)cn - b0;
    }
    return (int64_t)uptime_ns(); /* no stable boottime: the previous behaviour (uptime) */
}

sbintime_t sbinuptime(void)
{
    uint64_t ns = uptime_ns();
    return ((sbintime_t)(ns / 1000000000ULL) << 32) + nstosbt((int64_t)(ns % 1000000000ULL));
}

void nanouptime(struct timespec *ts)
{
    uint64_t ns = uptime_ns();
    ts->tv_sec = (time_t)(ns / 1000000000ULL);
    ts->tv_nsec = (long)(ns % 1000000000ULL);
}

void microuptime(struct timeval *tv)
{
    uint64_t ns = uptime_ns();
    tv->tv_sec = (time_t)(ns / 1000000000ULL);
    tv->tv_usec = (suseconds_t)((ns % 1000000000ULL) / 1000);
}

void nanotime(struct timespec *ts)
{
    clock_sec_t s;
    clock_nsec_t n;
    clock_get_calendar_nanotime(&s, &n);
    ts->tv_sec = (time_t)s;
    ts->tv_nsec = (long)n;
    time_second = ts->tv_sec;
}

void nmx_microtime(struct timeval *tv)
{
    struct timespec ts;
    nanotime(&ts);
    tv->tv_sec = ts.tv_sec;
    tv->tv_usec = (suseconds_t)(ts.tv_nsec / 1000);
}

time_t nmx_time_uptime(void)
{
    return (time_t)(uptime_ns() / 1000000000ULL);
}

/* FreeBSD ratecheck(9): true when at least 'mininterval' passed since *lasttime (then updated) */
int ratecheck(struct timeval *lasttime, const struct timeval *mininterval)
{
    struct timeval now, delta;
    microuptime(&now);
    delta.tv_sec = now.tv_sec - lasttime->tv_sec;
    delta.tv_usec = now.tv_usec - lasttime->tv_usec;
    if (delta.tv_usec < 0) { delta.tv_sec--; delta.tv_usec += 1000000; }
    if (timevalcmp(&delta, mininterval, >=) || (lasttime->tv_sec == 0 && lasttime->tv_usec == 0)) {
        *lasttime = now;
        return 1;
    }
    return 0;
}

/* FreeBSD ppsratecheck(9): at most 'maxpps' events per second; maxpps < 0 means unlimited */
int ppsratecheck(struct timeval *lasttime, int *curpps, int maxpps)
{
    struct timeval now;
    microuptime(&now);
    if (now.tv_sec != lasttime->tv_sec || (lasttime->tv_sec == 0 && lasttime->tv_usec == 0)) {
        *lasttime = now;
        *curpps = 1;
        return maxpps != 0;
    }
    (*curpps)++;
    return maxpps < 0 || *curpps <= maxpps;
}

int tvtohz(struct timeval *tv)
{
    int64_t ms = (int64_t)tv->tv_sec * 1000 + (tv->tv_usec + 999) / 1000;
    if (ms > INT32_MAX - 1)
        ms = INT32_MAX - 1;
    return (int)(ms * hz / 1000) + 1;
}
