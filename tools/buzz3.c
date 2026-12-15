// buzz3: play a sampled sound on the Goggles 3 piezo (PWM channel 1), PC-speaker style.
//
//   buzz3 MODE RATE FILE [CARRIER_HZ]
//     MODE 1bit  the buzzer is fully on or fully off, following the sample's sign (loudest)
//     MODE pcm   a fast carrier whose duty follows the sample (smoother, quieter)
//     RATE       samples per second in FILE (raw signed 8-bit, mono)
//     CARRIER_HZ pcm only, default 31250
//
// Build: clang --target=aarch64-linux-android28 -O2 -o buzz3 buzz3.c
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BUZZ "/sys/class/pwm/pwmchip0/pwm1"
static int fe, fp, fd;
static void w(int f, unsigned long v) {
    char t[24]; int n = snprintf(t, sizeof t, "%lu", v);
    if (pwrite(f, t, (size_t)n, 0) < 0) { /* nothing to do */ }
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: buzz3 1bit|pcm RATE FILE [CARRIER_HZ]\n"); return 1; }
    int onebit = !strcmp(argv[1], "1bit"), rate = atoi(argv[2]);
    int spin = !getenv("NOSPIN");
    unsigned long carrier = argc > 4 ? strtoul(argv[4], NULL, 10) : 31250;
    FILE *f = fopen(argv[3], "rb");
    if (!f || rate < 100) { perror(argv[3]); return 1; }
    static signed char s[1 << 20]; size_t n = fread(s, 1, sizeof s, f); fclose(f);
    // real-time priority on one core: a late update smears the waveform into static
    prctl(PR_SET_TIMERSLACK, 1);
    struct sched_param sp = { .sched_priority = 80 }; sched_setscheduler(0, SCHED_FIFO, &sp);
    mlockall(MCL_CURRENT | MCL_FUTURE);
    cpu_set_t cs; CPU_ZERO(&cs); CPU_SET(3, &cs); sched_setaffinity(0, sizeof cs, &cs);
    if (access(BUZZ, F_OK) != 0) { FILE *e = fopen("/sys/class/pwm/pwmchip0/export", "w"); if (e) { fputs("1", e); fclose(e); } }
    fe = open(BUZZ "/enable", O_WRONLY); fp = open(BUZZ "/period", O_WRONLY); fd = open(BUZZ "/duty_cycle", O_WRONLY);
    if (fe < 0 || fp < 0 || fd < 0) { perror("pwm"); return 1; }
    unsigned long per = onebit ? 20000 : 1000000000UL / carrier;     // 1bit: 50 kHz, duty 0 or full
    w(fd, 0); w(fp, per); w(fe, 1);
    double t0 = now(), at = t0, worst = 0; long late = 0; int last = -1;
    for (size_t i = 0; i < n; i++) {
        unsigned long d;
        if (onebit) d = s[i] > 0 ? per : 0;
        else d = (unsigned long)((s[i] + 128) * (per - 1) / 255);
        if ((int)d != last) { w(fd, d); last = (int)d; }
        at += 1.0 / rate;
        double lt = now() - at; if (lt > 0) { late++; if (lt > worst) worst = lt; }
        // sleep through most of the gap (a pure busy loop hits the kernel's real-time limit
        // and stalls about 20 ms each second), then spin the last few microseconds
        double left = at - now();
        if (left > (spin ? 60e-6 : 0)) {
            struct timespec ts; double t = at - (spin ? 40e-6 : 0);
            ts.tv_sec = (time_t)t; ts.tv_nsec = (long)((t - (double)ts.tv_sec) * 1e9);
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        }
        if (spin) while (now() < at) { }
    }
    w(fd, 0); w(fe, 0);
    printf("%zu samples in %.3f s (%.3f s wanted), %ld late, worst %.0f us\n", n, now() - t0, (double)n / rate, late, worst * 1e6);
    return 0;
}
