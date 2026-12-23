# COMP6697001 – Operating Systems AOL: Time-Sharing System Simulator

Preemptive Round-Robin **time-sharing system simulator** written in C11 using POSIX processes, signals, and interval timers on Linux.

## Authors (Group 5)
- **Course:** COMP6697001 – Operating Systems (2026–2027 / Semester 1)

| Name | Student ID | Program |
|---|---|---|
| Darris Felicio Hartanto | `2802494490` | Computer Science |
| Giswa Abiyyu Fawwaz | `2802482004` | Computer Science |
| Clarissa Djukiatmodjo | `2802425644` | Computer Science |
| Christofle Tjhai | `2802398914` | Computer Science |
| Nayla Karimah Jamil | `2802529582` | Computer Science |
| Hani Huwaida Arista | `2802547862` | Computer Science |
| Kenrick Yovan | `2802517784` | Computer Science |
| Al Fatih Miftahul Bilad | `2802483972` | Binus Cross Institutional Malang-Jakarta |

## Environment
- **OS:** Arch Linux (`x86_64`)
- **Compiler:** GCC (`gcc -Wall -Wextra -Werror -std=c11`)
- **Build:** GNU Make

## Architecture

```
                 +--------------------------------------------+
                 |     Parent Scheduler (src/scheduler.c)     |
                 |  - Round-Robin FIFO Ready Queue            |
                 |  - setitimer(ITIMER_REAL) -> SIGALRM       |
                 |  - sigaction() + sigprocmask + sigsuspend  |
                 +------+--------------+--------------+-------+
                        | SIGCONT /    | SIGCONT /    | SIGCONT /
                        | SIGSTOP      | SIGSTOP      | SIGSTOP
                        v              v              v
                 +-----------+  +-----------+  +-----------+
                 | Worker P1 |  | Worker P2 |  | Worker P3 |
                 | (fork)    |  | (fork)    |  | (fork)    |
                 +-----------+  +-----------+  +-----------+
                   CPU-bound prime-counting units (~100 ms each)
```

### Key OS Concepts Implemented
1. **Process Creation & Lifecycle (`fork`, `waitpid`):** Each simulated task is a real OS child process tracked by a Process Control Block (`PCB` in `src/pcb.h`) transitioning through `NEW -> READY -> RUNNING -> FINISHED`.
2. **Synchronized Start (`raise(SIGSTOP)` + `WUNTRACED`):** Workers immediately stop themselves after `fork()` so the scheduler controls exact dispatch order with zero race conditions.
3. **Timer-Driven Preemption (`setitimer(ITIMER_REAL)` -> `SIGALRM`):** A one-shot interval timer fires when the current process exhausts its time quantum, triggering `kill(pid, SIGSTOP)` and re-queuing the process at the tail of the circular FIFO ready queue.
4. **Async-Signal-Safe Synchronization (`sigaction`, `sigprocmask`, `sigsuspend`):** Signal handlers only set `volatile sig_atomic_t` flags. The scheduler blocks managed signals outside `sigsuspend()`, preventing lost wakeups and busy-waiting.
5. **Graceful Cleanup (`SIGINT` / `SIGTERM`):** Interrupting the simulator wakes and terminates all remaining child processes and reaps them with `waitpid()` so zero zombie or orphan processes remain.
6. **Scheduling Analytics:** Prints a timestamped dispatch/preemption log, an ASCII Gantt chart, and per-process CPU, Turnaround, Waiting, and Response times.

## Project Structure
```
.
├── Makefile            # Build, sanitizer debug, demo, and test targets
├── README.md           # Project documentation
└── src/
    ├── timeshare.h     # Shared types (PCB, TraceEntry, ProcessSpec) & APIs
    ├── worker.c        # Child process CPU-bound workload
    ├── scheduler.c     # Round-Robin scheduler, POSIX signals & timers
    └── main.c          # CLI argument parsing and workload presets
```

## Build & Run

```bash
# Compile release binary
make

# Run default mixed workload (quantum = 250 ms, verbose worker output)
make run

# Run quick demo (quantum = 200 ms, short workload, verbose)
make demo

# Run test suite (short, equal, default workloads)
make test

# Build with AddressSanitizer + UndefinedBehaviorSanitizer
make debug

# Custom invocation
./timeshare -q 150 -w stress -v
./timeshare -h
```

### CLI Options
| Flag | Description | Default |
|---|---|---|
| `-q <ms>` | Time quantum in milliseconds (`50`–`5000`) | `250` |
| `-w <preset>` | Workload preset: `default`, `short`, `equal`, `stress` | `default` |
| `-v` | Verbose per-unit worker progress output | off |
| `-h` | Display usage help | — |
