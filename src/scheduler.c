#include "timeshare.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Async-signal-safe flags set strictly inside signal handlers */
static volatile sig_atomic_t g_quantum_expired = 0;
static volatile sig_atomic_t g_child_event = 0;

static void handle_sigalrm(int signo) { (void)signo; g_quantum_expired = 1; }
static void handle_sigchld(int signo) { (void)signo; g_child_event = 1; }

/* Circular FIFO ready queue */
typedef struct {
    int items[MAX_PROCESSES + 1];
    int head, tail, size;
} ReadyQueue;

typedef struct {
    PCB pcbs[MAX_PROCESSES];
    int count;
    ReadyQueue rq;
    struct timespec sim_start;
    struct timespec slice_start;
    long slice_start_ms;
    int current;
    int finished_count;
    int context_switches;
} Scheduler;

static void rq_push(ReadyQueue *q, int idx) {
    q->items[q->tail] = idx;
    q->tail = (q->tail + 1) % (MAX_PROCESSES + 1);
    q->size++;
}

static int rq_pop(ReadyQueue *q) {
    int idx = q->items[q->head];
    q->head = (q->head + 1) % (MAX_PROCESSES + 1);
    q->size--;
    return idx;
}

static long diff_ms(struct timespec a, struct timespec b) {
    return (b.tv_sec - a.tv_sec) * 1000L + (b.tv_nsec - a.tv_nsec) / 1000000L;
}

static long now_rel_ms(struct timespec origin) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return diff_ms(origin, now);
}

/* Arm one-shot ITIMER_REAL for ms milliseconds (ms == 0 cancels the timer) */
static int set_timer_ms(int ms) {
    struct itimerval it;
    memset(&it, 0, sizeof(it));
    it.it_value.tv_sec = ms / 1000;
    it.it_value.tv_usec = (ms % 1000) * 1000;
    return setitimer(ITIMER_REAL, &it, NULL);
}

static int setup_signals(sigset_t *suspend_mask) {
    g_quantum_expired = 0;
    g_child_event = 0;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);

    sa.sa_handler = handle_sigalrm;
    if (sigaction(SIGALRM, &sa, NULL) < 0) return -1;
    sa.sa_handler = handle_sigchld;
    if (sigaction(SIGCHLD, &sa, NULL) < 0) return -1;

    sigset_t block_mask;
    sigemptyset(&block_mask);
    sigaddset(&block_mask, SIGALRM);
    sigaddset(&block_mask, SIGCHLD);

    if (sigprocmask(SIG_BLOCK, &block_mask, suspend_mask) < 0) return -1;
    sigdelset(suspend_mask, SIGALRM);
    sigdelset(suspend_mask, SIGCHLD);
    return 0;
}

static int spawn_workers(Scheduler *s, const ProcessSpec *specs, int verbose) {
    for (int i = 0; i < s->count; i++) {
        PCB *p = &s->pcbs[i];
        p->id = i + 1;
        snprintf(p->name, sizeof(p->name), "%s", specs[i].name);
        p->work_units = specs[i].work_units;
        p->state = PROC_NEW;

        pid_t pid = fork();
        if (pid < 0) { perror("fork"); return -1; }
        if (pid == 0) { run_worker_process(p->name, p->work_units, verbose); }

        p->pid = pid;
        int status = 0;
        while (waitpid(pid, &status, WUNTRACED) < 0 && errno == EINTR) {}
        if (!WIFSTOPPED(status)) return -1;

        clock_gettime(CLOCK_MONOTONIC, &p->created_at);
        p->state = PROC_READY;
        rq_push(&s->rq, i);
        printf("[%5ld ms] SPAWN   %-4s (PID %d) | burst=%d units | state=READY\n",
               now_rel_ms(s->sim_start), p->name, (int)pid, p->work_units);
    }
    return 0;
}
