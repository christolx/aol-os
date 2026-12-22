#ifndef TIMESHARE_H
#define TIMESHARE_H

#include <sys/types.h>
#include <time.h>

#define MAX_PROCESSES 16
#define MAX_TRACE_ENTRIES 512

typedef enum {
    PROC_NEW = 0,
    PROC_READY,
    PROC_RUNNING,
    PROC_FINISHED
} ProcessState;

typedef struct {
    int id;
    char name[32];
    pid_t pid;
    int work_units;          /* Simulated CPU burst (~100 ms real CPU per unit) */
    ProcessState state;
    struct timespec created_at;
    struct timespec started_at;
    struct timespec finished_at;
    int has_started;
    int quanta_used;
    long cpu_time_ms;
} PCB;

typedef struct {
    int proc_idx;
    long start_ms;
    long end_ms;
    int finished_in_slice;
} TraceEntry;

typedef struct {
    const char *name;
    int work_units;
} ProcessSpec;

typedef struct {
    int quantum_ms;
    int verbose;
    const char *workload_name;
} SchedulerConfig;

/* Child worker entry point (src/worker.c) */
void run_worker_process(const char *name, int work_units, int verbose);

/* Preemptive Round-Robin scheduler entry point (src/scheduler.c) */
int run_timesharing_scheduler(const ProcessSpec *specs, int count, const SchedulerConfig *cfg);

#endif /* TIMESHARE_H */
