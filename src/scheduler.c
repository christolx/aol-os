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
    TraceEntry trace[MAX_TRACE_ENTRIES];
    int trace_count;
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

static void record_trace(Scheduler *s, int proc_idx, long end_ms, int finished) {
    if (s->trace_count < MAX_TRACE_ENTRIES) {
        s->trace[s->trace_count++] = (TraceEntry){
            .proc_idx = proc_idx,
            .start_ms = s->slice_start_ms,
            .end_ms = end_ms,
            .finished_in_slice = finished
        };
    }
}

static int find_by_pid(const Scheduler *s, pid_t pid) {
    for (int i = 0; i < s->count; i++) {
        if (s->pcbs[i].pid == pid) {
            return i;
        }
    }
    return -1;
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

/* Install POSIX signal handlers and block managed signals outside sigsuspend() */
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

/* Fork all worker processes and wait for each to hit its initial SIGSTOP */
static int spawn_workers(Scheduler *s, const ProcessSpec *specs, int verbose) {
    for (int i = 0; i < s->count; i++) {
        PCB *p = &s->pcbs[i];
        p->id = i + 1;
        snprintf(p->name, sizeof(p->name), "%s", specs[i].name);
        p->work_units = specs[i].work_units;
        p->state = PROC_NEW;

        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return -1;
        }
        if (pid == 0) {
            run_worker_process(p->name, p->work_units, verbose);
        }

        p->pid = pid;
        int status = 0;
        while (waitpid(pid, &status, WUNTRACED) < 0 && errno == EINTR) {}
        if (!WIFSTOPPED(status)) {
            fprintf(stderr, "Error: worker %s (PID %d) did not stop\n", p->name, (int)pid);
            return -1;
        }

        clock_gettime(CLOCK_MONOTONIC, &p->created_at);
        p->state = PROC_READY;
        rq_push(&s->rq, i);
        printf("[%5ld ms] SPAWN   %-4s (PID %d) | burst=%d units | state=READY\n",
               now_rel_ms(s->sim_start), p->name, (int)pid, p->work_units);
    }
    return 0;
}

static int dispatch_next(Scheduler *s, int quantum_ms) {
    s->current = rq_pop(&s->rq);
    PCB *p = &s->pcbs[s->current];

    clock_gettime(CLOCK_MONOTONIC, &s->slice_start);
    s->slice_start_ms = diff_ms(s->sim_start, s->slice_start);
    if (!p->has_started) {
        p->started_at = s->slice_start;
        p->has_started = 1;
    }
    p->state = PROC_RUNNING;
    p->quanta_used++;

    printf("[%5ld ms] DISPATCH %-4s (PID %d) -> SIGCONT (quantum #%d)\n",
           s->slice_start_ms, p->name, (int)p->pid, p->quanta_used);
    fflush(stdout);

    g_quantum_expired = 0;
    if (set_timer_ms(quantum_ms) < 0 || kill(p->pid, SIGCONT) < 0) {
        perror("dispatch");
        return -1;
    }
    return 0;
}

static void reap_children(Scheduler *s) {
    g_child_event = 0;
    int status = 0;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (!WIFEXITED(status) && !WIFSIGNALED(status)) {
            continue;
        }
        int idx = find_by_pid(s, pid);
        if (idx < 0 || s->pcbs[idx].state == PROC_FINISHED) {
            continue;
        }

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
            record_trace(s, idx, now_ms, 1);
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
    if (kill(p->pid, SIGSTOP) != 0) {
        return;
    }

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
        record_trace(s, s->current, now_ms, 1);
        printf("[%5ld ms] FINISH   %-4s (PID %d) | exited at quantum boundary\n",
               now_ms, p->name, (int)p->pid);
    } else {
        p->state = PROC_READY;
        rq_push(&s->rq, s->current);
        s->context_switches++;
        record_trace(s, s->current, now_ms, 0);
        printf("[%5ld ms] PREEMPT  %-4s (PID %d) -> SIGSTOP (ran %ld ms, re-queued)\n",
               now_ms, p->name, (int)p->pid, ran_ms);
    }
    fflush(stdout);
    s->current = -1;
}

static void print_gantt_chart(const Scheduler *s) {
    printf("\n=== Execution Timeline (Gantt Chart) ===\n");
    if (s->trace_count == 0) {
        printf("(no slices recorded)\n");
        return;
    }

    for (int row = 0; row < s->trace_count; row += 8) {
        int end = (row + 8 < s->trace_count) ? row + 8 : s->trace_count;
        for (int i = row; i < end; i++) printf("+----------");
        printf("+\n");
        for (int i = row; i < end; i++) {
            const char *mark = s->trace[i].finished_in_slice ? "*" : " ";
            printf("|  %-4s%s   ", s->pcbs[s->trace[i].proc_idx].name, mark);
        }
        printf("|\n");
        for (int i = row; i < end; i++) printf("+----------");
        printf("+\n");
        for (int i = row; i < end; i++) printf("%-11ld", s->trace[i].start_ms);
        printf("%ld ms\n\n", s->trace[end - 1].end_ms);
    }
    printf("(* = process completed during this quantum)\n");
}

static void print_summary(const Scheduler *s, int quantum_ms) {
    long total_elapsed = now_rel_ms(s->sim_start);
    double sum_resp = 0.0, sum_turn = 0.0, sum_wait = 0.0;

    printf("\n=== Scheduling Metrics Summary (Quantum = %d ms) ===\n", quantum_ms);
    printf("%-6s %-8s %-7s %-7s %-12s %-14s %-12s %-10s\n",
           "Proc", "PID", "Units", "Quanta", "CPU(ms)", "Turnaround(ms)", "Waiting(ms)", "Response(ms)");
    printf("------------------------------------------------------------------------------------\n");

    for (int i = 0; i < s->count; i++) {
        const PCB *p = &s->pcbs[i];
        long resp = p->has_started ? diff_ms(p->created_at, p->started_at) : 0;
        long turn = diff_ms(p->created_at, p->finished_at);
        long wait = (turn > p->cpu_time_ms) ? (turn - p->cpu_time_ms) : 0;

        sum_resp += (double)resp;
        sum_turn += (double)turn;
        sum_wait += (double)wait;

        printf("%-6s %-8d %-7d %-7d %-12ld %-14ld %-12ld %-10ld\n",
               p->name, (int)p->pid, p->work_units, p->quanta_used,
               p->cpu_time_ms, turn, wait, resp);
    }

    printf("------------------------------------------------------------------------------------\n");
    printf("Average Response Time   : %.1f ms\n", sum_resp / s->count);
    printf("Average Turnaround Time : %.1f ms\n", sum_turn / s->count);
    printf("Average Waiting Time    : %.1f ms\n", sum_wait / s->count);
    printf("Total Context Switches  : %d\n", s->context_switches);
    printf("Total Simulation Time   : %ld ms\n", total_elapsed);
}

int run_timesharing_scheduler(const ProcessSpec *specs, int count, const SchedulerConfig *cfg) {
    if (count <= 0 || count > MAX_PROCESSES) {
        fprintf(stderr, "Error: process count must be between 1 and %d\n", MAX_PROCESSES);
        return 1;
    }

    Scheduler s;
    memset(&s, 0, sizeof(s));
    s.count = count;
    s.current = -1;

    sigset_t suspend_mask;
    if (setup_signals(&suspend_mask) < 0) {
        perror("setup_signals");
        return 1;
    }

    printf("======================================================================\n");
    printf("  POSIX Time-Sharing System Simulator (Round-Robin + Signals/Timers)\n");
    printf("======================================================================\n");
    printf("Workload : %s (%d processes)\n", cfg->workload_name, count);
    printf("Quantum  : %d ms (ITIMER_REAL -> SIGALRM)\n", cfg->quantum_ms);
    printf("Control  : fork() + SIGSTOP / SIGCONT + sigaction() + sigsuspend()\n\n");

    clock_gettime(CLOCK_MONOTONIC, &s.sim_start);
    if (spawn_workers(&s, specs, cfg->verbose) < 0) {
        cleanup_children(&s);
        return 1;
    }

    printf("\n--- Scheduler Loop Started ---\n");
    fflush(stdout);

    /* Main preemptive Round-Robin loop */
    while (s.finished_count < s.count && !g_shutdown_requested) {
        if (s.current < 0 && s.rq.size > 0 && dispatch_next(&s, cfg->quantum_ms) < 0) {
            cleanup_children(&s);
            return 1;
        }
        while (!g_quantum_expired && !g_child_event && !g_shutdown_requested) {
            sigsuspend(&suspend_mask);
        }
        if (g_shutdown_requested) {
            printf("\n[%5ld ms] SIGINT/SIGTERM received -> cleaning up child processes...\n",
                   now_rel_ms(s.sim_start));
            cleanup_children(&s);
            return 130;
        }
        if (g_child_event) {
            reap_children(&s);
        }
        if (g_quantum_expired && s.current >= 0) {
            preempt_current(&s);
        }
    }

    set_timer_ms(0);
    print_gantt_chart(&s);
    print_summary(&s, cfg->quantum_ms);
    sigprocmask(SIG_SETMASK, &suspend_mask, NULL);
    return 0;
}
