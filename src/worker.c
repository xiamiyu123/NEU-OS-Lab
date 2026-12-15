#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "worker.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static void sleep_ms(int ms) {
    if (ms <= 0) {
        return;
    }
    struct timespec req;
    struct timespec rem;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&req, &rem) != 0 && errno == EINTR) {
        req = rem;
    }
}

void run_producer(const SystemConfig *cfg, SharedState *sh, int log_fd,
                  TaskType type, int idx) {
    ActorRole role = (type == TASK_TYPE_A) ? ROLE_PA : ROLE_PB;
    ActorDelay delay = cfg->delays[role][idx];
    char actor[16];
    format_actor_name(role, idx, actor, sizeof(actor));
    pid_t pid = getpid();

    sem_t *sem_cap = (type == TASK_TYPE_A) ? &sh->sem_cap_a : &sh->sem_cap_b;
    sem_t *sem_items = (type == TASK_TYPE_A) ? &sh->sem_items_a : &sh->sem_items_b;

    sleep_ms(delay.start_delay_ms);

    int my_task_indices[MAX_TASKS];
    int my_task_count = 0;
    for (int i = 0; i < cfg->task_count; i++) {
        if (cfg->tasks[i].type == type && cfg->tasks[i].producer_idx == idx) {
            my_task_indices[my_task_count++] = i;
        }
    }

    int rc = 0;
    for (int k = 0; k < my_task_count; k++) {
        const Task *task = &cfg->tasks[my_task_indices[k]];

        if (log_req_put(sh, log_fd, actor, pid, task->id, type) != 0) {
            rc = 1;
            break;
        }

        /* Acquire per-type quota BEFORE total empty slot to avoid blocking the other type */
        if (sem_wait_retry(sem_cap) != 0) {
            rc = 1;
            break;
        }
        if (sem_wait_retry(&sh->sem_empty) != 0) {
            sem_post_checked(sem_cap);
            rc = 1;
            break;
        }

        int seq = 0, na = 0, nb = 0;
        if (buffer_put_task(sh, task, &seq, &na, &nb) != 0) {
            sem_post_checked(&sh->sem_empty);
            sem_post_checked(sem_cap);
            rc = 1;
            break;
        }

        if (sem_post_checked(sem_items) != 0) {
            rc = 1;
            break;
        }

        if (log_put(sh, log_fd, seq, actor, pid, task->id, type, na, nb) != 0) {
            rc = 1;
            break;
        }

        if (k + 1 < my_task_count) {
            sleep_ms(delay.work_delay_ms);
        }
    }

    if (buffer_producer_finish(sh, type) != 0) {
        rc = 1;
    }

    close(log_fd);
    _exit(rc);
}

void run_consumer(const SystemConfig *cfg, SharedState *sh, int log_fd,
                  TaskType type, int idx) {
    ActorRole role = (type == TASK_TYPE_A) ? ROLE_CA : ROLE_CB;
    ActorDelay delay = cfg->delays[role][idx];
    char actor[16];
    format_actor_name(role, idx, actor, sizeof(actor));
    pid_t pid = getpid();

    sem_t *sem_cap = (type == TASK_TYPE_A) ? &sh->sem_cap_a : &sh->sem_cap_b;
    sem_t *sem_items = (type == TASK_TYPE_A) ? &sh->sem_items_a : &sh->sem_items_b;

    sleep_ms(delay.start_delay_ms);

    int rc = 0;
    for (;;) {
        int exhausted = buffer_is_type_exhausted(sh, type);
        if (exhausted < 0) {
            rc = 1;
            break;
        }
        if (exhausted == 1) {
            break;
        }

        if (log_req_get(sh, log_fd, actor, pid, type) != 0) {
            rc = 1;
            break;
        }

        if (sem_wait_retry(sem_items) != 0) {
            rc = 1;
            break;
        }

        Task task;
        int seq = 0, na = 0, nb = 0;
        int got = buffer_try_get_task(sh, type, &task, &seq, &na, &nb);
        if (got < 0) {
            rc = 1;
            break;
        }
        if (got == 0) {
            /* Production finished and no items of this type remain */
            break;
        }

        /* Release buffer capacity immediately before work_delay and processing */
        if (sem_post_checked(sem_cap) != 0 ||
            sem_post_checked(&sh->sem_empty) != 0) {
            rc = 1;
            break;
        }

        if (log_get(sh, log_fd, seq, actor, pid, task.id, type, na, nb) != 0) {
            rc = 1;
            break;
        }

        sleep_ms(delay.work_delay_ms);

        int result = 2 * task.value + 1;
        if (log_done(sh, log_fd, actor, pid, task.id, type, result) != 0) {
            rc = 1;
            break;
        }
    }

    close(log_fd);
    _exit(rc);
}
