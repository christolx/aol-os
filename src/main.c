#include "timeshare.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void print_usage(const char *prog) {
    printf("Usage: %s [-q quantum_ms] [-w workload] [-v] [-h]\n"
           "\n"
           "Options:\n"
           "  -q <ms>       Time quantum in milliseconds (50..5000, default: 250)\n"
           "  -w <preset>   Workload preset: default | short | equal | stress\n"
           "  -v            Verbose worker progress output\n"
           "  -h            Show this help message\n",
           prog);
}

int main(int argc, char *argv[]) {
    SchedulerConfig cfg = {
        .quantum_ms = 250,
        .verbose = 0,
        .workload_name = "default"
    };

    int opt;
    while ((opt = getopt(argc, argv, "q:w:vh")) != -1) {
        switch (opt) {
            case 'q':
                cfg.quantum_ms = atoi(optarg);
                if (cfg.quantum_ms < 50 || cfg.quantum_ms > 5000) {
                    fprintf(stderr, "Error: quantum must be between 50 and 5000 ms\n");
                    return 1;
                }
                break;
            case 'w':
                cfg.workload_name = optarg;
                break;
            case 'v':
                cfg.verbose = 1;
                break;
            case 'h':
                print_usage(argv[0]);
                return 0;
            default:
                print_usage(argv[0]);
                return 1;
        }
    }

    static const ProcessSpec workload_default[] = {
        { "P1", 6 },
        { "P2", 4 },
        { "P3", 8 },
        { "P4", 3 }
    };
    static const ProcessSpec workload_short[] = {
        { "P1", 3 },
        { "P2", 2 },
        { "P3", 4 }
    };
    static const ProcessSpec workload_equal[] = {
        { "P1", 5 },
        { "P2", 5 },
        { "P3", 5 }
    };
    static const ProcessSpec workload_stress[] = {
        { "P1", 5 },
        { "P2", 3 },
        { "P3", 7 },
        { "P4", 2 },
        { "P5", 6 },
        { "P6", 4 }
    };

    const ProcessSpec *specs = workload_default;
    int count = (int)(sizeof(workload_default) / sizeof(workload_default[0]));

    if (strcmp(cfg.workload_name, "default") == 0) {
        specs = workload_default;
        count = (int)(sizeof(workload_default) / sizeof(workload_default[0]));
    } else if (strcmp(cfg.workload_name, "short") == 0) {
        specs = workload_short;
        count = (int)(sizeof(workload_short) / sizeof(workload_short[0]));
    } else if (strcmp(cfg.workload_name, "equal") == 0) {
        specs = workload_equal;
        count = (int)(sizeof(workload_equal) / sizeof(workload_equal[0]));
    } else if (strcmp(cfg.workload_name, "stress") == 0) {
        specs = workload_stress;
        count = (int)(sizeof(workload_stress) / sizeof(workload_stress[0]));
    } else {
        fprintf(stderr, "Error: unknown workload '%s' (use default|short|equal|stress)\n",
                cfg.workload_name);
        return 1;
    }

    return run_timesharing_scheduler(specs, count, &cfg);
}
