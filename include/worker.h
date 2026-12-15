#ifndef NEU_OS_LAB_WORKER_H
#define NEU_OS_LAB_WORKER_H

#include "config.h"
#include "shared.h"

/* Run a producer child process (does not return; exits with 0 or non-zero). */
void run_producer(const SystemConfig *cfg, SharedState *sh, int log_fd,
                  TaskType type, int idx);

/* Run a consumer child process (does not return; exits with 0 or non-zero). */
void run_consumer(const SystemConfig *cfg, SharedState *sh, int log_fd,
                  TaskType type, int idx);

#endif /* NEU_OS_LAB_WORKER_H */
