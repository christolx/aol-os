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
static volatile sig_atomic_t g_shutdown_requested = 0;

static void handle_sigalrm(int signo)  { (void)signo; g_quantum_expired = 1; }
static void handle_sigchld(int signo)  { (void)signo; g_child_event = 1; }
static void handle_shutdown(int signo) { (void)signo; g_shutdown_requested = 1; }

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
    g_shutdown_requested = 0;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);

    sa.sa_handler = handle_sigalrm;
    if (sigaction(SIGALRM, &sa, NULL) < 0) return -1;
    sa.sa_handler = handle_sigchld;
    if (sigaction(SIGCHLD, &sa, NULL) < 0) return -1;
    sa.sa_handler = handle_shutdown;
    if (sigaction(SIGINT, &sa, NULL) < 0 || sigaction(SIGTERM, &sa, NULL) < 0) return -1;

    sigset_t block_mask;
    sigemptyset(&block_mask);
    sigaddset(&block_mask, SIGALRM);
    sigaddset(&block_mask, SIGCHLD);
    sigaddset(&block_mask, SIGINT);
    sigaddset(&block_mask, SIGTERM);

    if (sigprocmask(SIG_BLOCK, &block_mask, suspend_mask) < 0) return -1;
    sigdelset(suspend_mask, SIGALRM);
    sigdelset(suspend_mask, SIGCHLD);
    sigdelset(suspend_mask, SIGINT);
    sigdelset(suspend_mask, SIGTERM);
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

static void cleanup_children(Scheduler *s) {
    set_timer_ms(0);
    for (int i = 0; i < s->count; i++) {
        if (s->pcbs[i].pid > 0 && s->pcbs[i].state != PROC_FINISHED) {
            kill(s->pcbs[i].pid, SIGCONT);
            kill(s->pcbs[i].pid, SIGTERM);
        }
    }
    for (int i = 0; i < s->count; i++) {
        if (s->pcbs[i].pid > 0 && s->pcbs[i].state != PROC_FINISHED) {
            int status = 0;
            while (waitpid(s->pcbs[i].pid, &status, 0) < 0 && errno == EINTR) {}
            s->pcbs[i].state = PROC_FINISHED;
        }
    }
}

static int find_by_pid(const Scheduler *s, pid_t pid) {
    for (int i = 0; i < s->count; i++) {
        if (s->pcbs[i].pid == pid) return i;
    }
    return -1;
}

static int dispatch_next(Scheduler *s, int quantum_ms) {
    s->current = rq_pop(&s->rq);
    PCB *p = &s->pcbs[s->current];
    clock_gettime(CLOCK_MONOTONIC, &s->slice_start);
    s->slice_start_ms = diff_ms(s->sim_start, s->slice_start);
    if (!p->has_started) { p->started_at = s->slice_start; p->has_started = 1; }
    p->state = PROC_RUNNING;
    p->quanta_used++;
    printf("[%5ld ms] DISPATCH %-4s (PID %d) -> SIGCONT (quantum #%d)\n",
           s->slice_start_ms, p->name, (int)p->pid, p->quanta_used);
    fflush(stdout);
    g_quantum_expired = 0;
    if (set_timer_ms(quantum_ms) < 0 || kill(p->pid, SIGCONT) < 0) return -1;
    return 0;
}

static void reap_children(Scheduler *s) {
    g_child_event = 0;
    g_shutdown_requested = 0;
    int status = 0;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (!WIFEXITED(status) && !WIFSIGNALED(status)) continue;
        int idx = find_by_pid(s, pid);
        if (idx < 0 || s->pcbs[idx].state == PROC_FINISHED) continue;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long now_ms = diff_ms(s->sim_start, now);
        s->pcbs[idx].finished_at = now;
        s->pcbs[idx].state = PROC_FINISHED;
        s->finished_count++;
        if (idx == s->current) {
            set_timer_ms(0);
            g_quantum_expired = 0;
            long ran_ms = diff_ms(s->slice_start, now);
            s->pcbs[idx].cpu_time_ms += ran_ms;
            printf("[%5ld ms] FINISH   %-4s (PID %d) | exited cleanly after %ld ms slice\n",
                   now_ms, s->pcbs[idx].name, (int)pid, ran_ms);
            fflush(stdout);
            s->current = -1;
        }
    }
}

static void preempt_current(Scheduler *s) {
    g_quantum_expired = 0;
    PCB *p = &s->pcbs[s->current];
    if (kill(p->pid, SIGSTOP) != 0) return;
    int status = 0;
    pid_t r = waitpid(p->pid, &status, WUNTRACED);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long now_ms = diff_ms(s->sim_start, now);
    long ran_ms = diff_ms(s->slice_start, now);
    p->cpu_time_ms += ran_ms;
    if (r > 0 && (WIFEXITED(status) || WIFSIGNALED(status))) {
        p->finished_at = now;
        p->state = PROC_FINISHED;
        s->finished_count++;
        printf("[%5ld ms] FINISH   %-4s (PID %d) | exited at quantum boundary\n",
               now_ms, p->name, (int)p->pid);
    } else {
        p->state = PROC_READY;
        rq_push(&s->rq, s->current);
        s->context_switches++;
        printf("[%5ld ms] PREEMPT  %-4s (PID %d) -> SIGSTOP (ran %ld ms, re-queued)\n",
               now_ms, p->name, (int)p->pid, ran_ms);
    }
    fflush(stdout);
    s->current = -1;
}

int run_timesharing_scheduler(const ProcessSpec *specs, int count, const SchedulerConfig *cfg) {
    if (count <= 0 || count > MAX_PROCESSES) return 1;
    Scheduler s;
    memset(&s, 0, sizeof(s));
    s.count = count;
    s.current = -1;
    sigset_t suspend_mask;
    if (setup_signals(&suspend_mask) < 0) return 1;
    clock_gettime(CLOCK_MONOTONIC, &s.sim_start);
    if (spawn_workers(&s, specs, cfg->verbose) < 0) { cleanup_children(&s); return 1; }
    while (s.finished_count < s.count && !g_shutdown_requested) {
        if (s.current < 0 && s.rq.size > 0 && dispatch_next(&s, cfg->quantum_ms) < 0) {
            cleanup_children(&s);
            return 1;
        }
        while (!g_quantum_expired && !g_child_event && !g_shutdown_requested) sigsuspend(&suspend_mask);
        if (g_shutdown_requested) {
            printf("\n[%5ld ms] SIGINT/SIGTERM received -> cleaning up child processes...\n",
                   now_rel_ms(s.sim_start));
            cleanup_children(&s);
            return 130;
        }
        if (g_child_event) reap_children(&s);
        if (g_quantum_expired && s.current >= 0) preempt_current(&s);
    }
    set_timer_ms(0);
    sigprocmask(SIG_SETMASK, &suspend_mask, NULL);
    return 0;
}
