#include "timeshare.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static void print_usage(const char *prog) {
    printf("Usage: %s [-q quantum_ms] [-v] [-h]\n", prog);
}

int main(int argc, char *argv[]) {
    SchedulerConfig cfg = { .quantum_ms = 250, .verbose = 0, .workload_name = "default" };
    int opt;
    while ((opt = getopt(argc, argv, "q:vh")) != -1) {
        switch (opt) {
            case 'q':
                cfg.quantum_ms = atoi(optarg);
                if (cfg.quantum_ms < 50 || cfg.quantum_ms > 5000) {
                    fprintf(stderr, "Error: quantum must be between 50 and 5000 ms\n");
                    return 1;
                }
                break;
            case 'v': cfg.verbose = 1; break;
            case 'h': print_usage(argv[0]); return 0;
            default:  print_usage(argv[0]); return 1;
        }
    }
    static const ProcessSpec workload_default[] = {
        { "P1", 6 }, { "P2", 4 }, { "P3", 8 }, { "P4", 3 }
    };
    int count = (int)(sizeof(workload_default) / sizeof(workload_default[0]));
    return run_timesharing_scheduler(workload_default, count, &cfg);
}
