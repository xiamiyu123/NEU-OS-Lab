#ifndef NEU_OS_LAB_SHARED_H
#define NEU_OS_LAB_SHARED_H

#include <semaphore.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "config.h"

typedef struct {
    int used;
    Task task;
} BufferSlot;

typedef struct {
    int k;
    int pa;
    int pb;
    int ca;
    int cb;

    /* Shared physical buffer slots (no fixed partition between A and B) */
    BufferSlot slots[MAX_K];

    /* Per-type FIFO queues storing indices into slots[0..k-1] */
    int queue_a[MAX_K];
    int head_a;
    int tail_a;
    int na;

    int queue_b[MAX_K];
    int head_b;
    int tail_b;
    int nb;

    /* Termination coordination (independent notification, no buffer slot used) */
    int alive_pa;
    int alive_pb;
    int done_a;
    int done_b;

    /* Global monotonically increasing event sequence number (lock-free atomic) */
    _Atomic int next_seq;

    /* Process-shared POSIX semaphores */
    sem_t sem_empty;
    sem_t sem_cap_a;
    sem_t sem_cap_b;
    sem_t sem_items_a;
    sem_t sem_items_b;
    sem_t sem_mutex;
} SharedState;

/* Create and initialize SharedState in anonymous shared memory. */
SharedState *shared_create(const SystemConfig *cfg);

/* Destroy semaphores and unmap SharedState. */
void shared_destroy(SharedState *sh);

/* Semaphore helpers that automatically retry on EINTR. */
int sem_wait_retry(sem_t *sem);
int sem_post_checked(sem_t *sem);

/*
 * Open output CSV file safely without truncating `in_st` (if non-NULL),
 * then truncate and write the fixed header row. Returns fd or -1.
 */
int log_open_csv(const char *path, const struct stat *in_st);

/* Event logging helpers (thread/process safe). */
int log_req_put(SharedState *sh, int log_fd, const char *actor, pid_t pid,
                int task_id, TaskType type);
int log_put(SharedState *sh, int log_fd, int seq, const char *actor, pid_t pid,
            int task_id, TaskType type, int na, int nb);
int log_req_get(SharedState *sh, int log_fd, const char *actor, pid_t pid,
                TaskType type);
int log_get(SharedState *sh, int log_fd, int seq, const char *actor, pid_t pid,
            int task_id, TaskType type, int na, int nb);
int log_done(SharedState *sh, int log_fd, const char *actor, pid_t pid,
             int task_id, TaskType type, int result_value);
int log_reap(SharedState *sh, int log_fd, const char *actor, pid_t child_pid,
             int exit_status);

/*
 * Buffer operations (caller handles sem_cap_x/sem_empty/sem_items_x).
 * Both acquire sem_mutex internally, update buffer/queues, and atomically
 * allocate seq and capture post-operation (na, nb).
 */
int buffer_put_task(SharedState *sh, const Task *task,
                    int *out_seq, int *out_na, int *out_nb);

/*
 * Try to pop a task of `type`.
 * Returns:
 *   1 if a task was popped (out_task, out_seq, out_na, out_nb filled)
 *   0 if no task remains and production for `type` has finished
 *  -1 on error
 */
int buffer_try_get_task(SharedState *sh, TaskType type, Task *out_task,
                        int *out_seq, int *out_na, int *out_nb);

/* Quick check under sem_mutex: returns 1 if type has no items and is done. */
int buffer_is_type_exhausted(SharedState *sh, TaskType type);

/* Mark one producer of `type` as finished; last one wakes all consumers of `type`. */
int buffer_producer_finish(SharedState *sh, TaskType type);

#endif /* NEU_OS_LAB_SHARED_H */
