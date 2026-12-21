#include "timeshare.h"

#include <signal.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

/*
 * Burn ~target_cpu_ms of real process CPU time by counting primes.
 * CLOCK_PROCESS_CPUTIME_ID pauses automatically while SIGSTOP freezes the child.
 */
static unsigned long burn_cpu_unit_ms(long target_cpu_ms) {
    struct timespec start, now;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &start);

    unsigned long primes = 0;
    for (unsigned long n = 2;; n++) {
        int is_prime = 1;
        for (unsigned long d = 2; d * d <= n; d++) {
            if (n % d == 0) {
                is_prime = 0;
                break;
            }
        }
        primes += (unsigned long)is_prime;

        if ((n & 255UL) == 0) {
            clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &now);
            long elapsed_ms = (now.tv_sec - start.tv_sec) * 1000L +
                              (now.tv_nsec - start.tv_nsec) / 1000000L;
            if (elapsed_ms >= target_cpu_ms) {
                return primes;
            }
        }
    }
}

void run_worker_process(const char *name, int work_units, int verbose) {
    /* Restore default signal handling and unmask signals inherited from parent */
    signal(SIGALRM, SIG_DFL);
    signal(SIGCHLD, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);

    sigset_t empty;
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, NULL);

    /* Stop immediately so parent scheduler controls exact dispatch start */
    raise(SIGSTOP);

    pid_t self_pid = getpid();
    unsigned long checksum = 0;

    for (int unit = 1; unit <= work_units; unit++) {
        checksum += burn_cpu_unit_ms(100);
        if (verbose) {
            char buf[160];
            int len = snprintf(buf, sizeof(buf),
                               "    [Worker %-4s | PID %d] completed CPU unit %d/%d\n",
                               name, (int)self_pid, unit, work_units);
            if (len > 0) {
                ssize_t ignored = write(STDOUT_FILENO, buf, (size_t)len);
                (void)ignored;
            }
        }
    }

    (void)checksum;
    _exit(0);
}
