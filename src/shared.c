#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "shared.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int sem_wait_retry(sem_t *sem) {
    while (sem_wait(sem) != 0) {
        if (errno == EINTR) {
            continue;
        }
        return -1;
    }
    return 0;
}

int sem_post_checked(sem_t *sem) {
    return sem_post(sem);
}

/*
 * Perform a single atomic write() of a complete CSV line on an O_APPEND fd.
 * Retries only when interrupted before writing any bytes (EINTR).
 * Any positive short write is treated as an error rather than looping,
 * preventing interleaved fragments from concurrent writers.
 */
static int write_atomic_line(int fd, const char *buf, size_t len) {
    for (;;) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if ((size_t)n != len) {
            errno = EIO;
            return -1;
        }
        return 0;
    }
}

static int alloc_seq(SharedState *sh, int *out_seq) {
    *out_seq = atomic_fetch_add_explicit(&sh->next_seq, 1, memory_order_acq_rel) + 1;
    return 0;
}

static int write_log_line(SharedState *sh, int log_fd, const char *line, size_t len) {
    (void)sh;
    return write_atomic_line(log_fd, line, len);
}

SharedState *shared_create(const SystemConfig *cfg) {
    SharedState *sh = mmap(NULL, sizeof(SharedState),
                           PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED) {
        perror("mmap");
        return NULL;
    }
    memset(sh, 0, sizeof(*sh));

    sh->k = cfg->k;
    sh->pa = cfg->pa;
    sh->pb = cfg->pb;
    sh->ca = cfg->ca;
    sh->cb = cfg->cb;
    sh->alive_pa = cfg->pa;
    sh->alive_pb = cfg->pb;
    sh->done_a = 0;
    sh->done_b = 0;
    atomic_init(&sh->next_seq, 0);

    sem_t *sems[6] = {
        &sh->sem_empty, &sh->sem_cap_a, &sh->sem_cap_b,
        &sh->sem_items_a, &sh->sem_items_b, &sh->sem_mutex
    };
    unsigned int init_vals[6] = {
        (unsigned int)cfg->k,
        (unsigned int)(cfg->k - 1),
        (unsigned int)(cfg->k - 1),
        0, 0, 1
    };

    for (int i = 0; i < 6; i++) {
        if (sem_init(sems[i], 1, init_vals[i]) != 0) {
            perror("sem_init");
            for (int j = 0; j < i; j++) {
                sem_destroy(sems[j]);
            }
            munmap(sh, sizeof(SharedState));
            return NULL;
        }
    }

    return sh;
}

void shared_destroy(SharedState *sh) {
    if (sh == NULL) {
        return;
    }
    sem_destroy(&sh->sem_empty);
    sem_destroy(&sh->sem_cap_a);
    sem_destroy(&sh->sem_cap_b);
    sem_destroy(&sh->sem_items_a);
    sem_destroy(&sh->sem_items_b);
    sem_destroy(&sh->sem_mutex);
    munmap(sh, sizeof(SharedState));
}

int log_open_csv(const char *path, const struct stat *in_st) {
    /* Open WITHOUT O_TRUNC first so we can fstat() and verify it is not the input file */
    int fd = open(path, O_CREAT | O_WRONLY | O_APPEND, 0644);
    if (fd < 0) {
        fprintf(stderr, "Error: cannot open output file '%s': %s\n",
                path, strerror(errno));
        return -1;
    }

    struct stat out_st;
    if (fstat(fd, &out_st) != 0) {
        perror("fstat output");
        close(fd);
        return -1;
    }
    if (in_st != NULL &&
        in_st->st_dev == out_st.st_dev &&
        in_st->st_ino == out_st.st_ino) {
        fprintf(stderr, "Error: input and output refer to the same file\n");
        close(fd);
        return -1;
    }

    if (S_ISREG(out_st.st_mode)) {
        if (ftruncate(fd, 0) != 0) {
            perror("ftruncate output");
            close(fd);
            return -1;
        }
    }

    static const char header[] = "seq,event,actor,pid,id,type,na,nb,value\n";
    if (write_atomic_line(fd, header, sizeof(header) - 1) != 0) {
        perror("write header");
        close(fd);
        return -1;
    }
    return fd;
}

int log_req_put(SharedState *sh, int log_fd, const char *actor, pid_t pid,
                int task_id, TaskType type) {
    int seq = 0;
    if (alloc_seq(sh, &seq) != 0) {
        return -1;
    }
    char buf[128];
    int len = snprintf(buf, sizeof(buf), "%d,REQ_PUT,%s,%ld,%d,%c,-,-,-\n",
                       seq, actor, (long)pid, task_id, task_type_char(type));
    if (len < 0 || (size_t)len >= sizeof(buf)) {
        return -1;
    }
    return write_log_line(sh, log_fd, buf, (size_t)len);
}

int log_put(SharedState *sh, int log_fd, int seq, const char *actor, pid_t pid,
            int task_id, TaskType type, int na, int nb) {
    char buf[128];
    int len = snprintf(buf, sizeof(buf), "%d,PUT,%s,%ld,%d,%c,%d,%d,-\n",
                       seq, actor, (long)pid, task_id, task_type_char(type),
                       na, nb);
    if (len < 0 || (size_t)len >= sizeof(buf)) {
        return -1;
    }
    return write_log_line(sh, log_fd, buf, (size_t)len);
}

int log_req_get(SharedState *sh, int log_fd, const char *actor, pid_t pid,
                TaskType type) {
    int seq = 0;
    if (alloc_seq(sh, &seq) != 0) {
        return -1;
    }
    char buf[128];
    int len = snprintf(buf, sizeof(buf), "%d,REQ_GET,%s,%ld,-,%c,-,-,-\n",
                       seq, actor, (long)pid, task_type_char(type));
    if (len < 0 || (size_t)len >= sizeof(buf)) {
        return -1;
    }
    return write_log_line(sh, log_fd, buf, (size_t)len);
}

int log_get(SharedState *sh, int log_fd, int seq, const char *actor, pid_t pid,
            int task_id, TaskType type, int na, int nb) {
    char buf[128];
    int len = snprintf(buf, sizeof(buf), "%d,GET,%s,%ld,%d,%c,%d,%d,-\n",
                       seq, actor, (long)pid, task_id, task_type_char(type),
                       na, nb);
    if (len < 0 || (size_t)len >= sizeof(buf)) {
        return -1;
    }
    return write_log_line(sh, log_fd, buf, (size_t)len);
}

int log_done(SharedState *sh, int log_fd, const char *actor, pid_t pid,
             int task_id, TaskType type, int result_value) {
    int seq = 0;
    if (alloc_seq(sh, &seq) != 0) {
        return -1;
    }
    char buf[128];
    int len = snprintf(buf, sizeof(buf), "%d,DONE,%s,%ld,%d,%c,-,-,%d\n",
                       seq, actor, (long)pid, task_id, task_type_char(type),
                       result_value);
    if (len < 0 || (size_t)len >= sizeof(buf)) {
        return -1;
    }
    return write_log_line(sh, log_fd, buf, (size_t)len);
}

int log_reap(SharedState *sh, int log_fd, const char *actor, pid_t child_pid,
             int exit_status) {
    int seq = 0;
    if (alloc_seq(sh, &seq) != 0) {
        return -1;
    }
    char buf[128];
    int len = snprintf(buf, sizeof(buf), "%d,REAP,%s,%ld,-,-,-,-,%d\n",
                       seq, actor, (long)child_pid, exit_status);
    if (len < 0 || (size_t)len >= sizeof(buf)) {
        return -1;
    }
    return write_log_line(sh, log_fd, buf, (size_t)len);
}

int buffer_put_task(SharedState *sh, const Task *task,
                    int *out_seq, int *out_na, int *out_nb) {
    if (sem_wait_retry(&sh->sem_mutex) != 0) {
        return -1;
    }

    int slot_idx = -1;
    for (int i = 0; i < sh->k; i++) {
        if (!sh->slots[i].used) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx < 0) {
        sem_post_checked(&sh->sem_mutex);
        return -1;
    }

    int seq = 0;
    if (alloc_seq(sh, &seq) != 0) {
        sem_post_checked(&sh->sem_mutex);
        return -1;
    }

    sh->slots[slot_idx].used = 1;
    sh->slots[slot_idx].task = *task;

    if (task->type == TASK_TYPE_A) {
        sh->queue_a[sh->tail_a] = slot_idx;
        sh->tail_a = (sh->tail_a + 1) % sh->k;
        sh->na++;
    } else {
        sh->queue_b[sh->tail_b] = slot_idx;
        sh->tail_b = (sh->tail_b + 1) % sh->k;
        sh->nb++;
    }

    int snap_na = sh->na;
    int snap_nb = sh->nb;

    if (sem_post_checked(&sh->sem_mutex) != 0) {
        return -1;
    }

    *out_seq = seq;
    *out_na = snap_na;
    *out_nb = snap_nb;
    return 0;
}

int buffer_try_get_task(SharedState *sh, TaskType type, Task *out_task,
                        int *out_seq, int *out_na, int *out_nb) {
    if (sem_wait_retry(&sh->sem_mutex) != 0) {
        return -1;
    }

    int has_item = (type == TASK_TYPE_A) ? (sh->na > 0) : (sh->nb > 0);
    if (!has_item) {
        int done = (type == TASK_TYPE_A) ? sh->done_a : sh->done_b;
        sem_post_checked(&sh->sem_mutex);
        return done ? 0 : -1;
    }

    int seq = 0;
    if (alloc_seq(sh, &seq) != 0) {
        sem_post_checked(&sh->sem_mutex);
        return -1;
    }

    int slot_idx = -1;
    if (type == TASK_TYPE_A) {
        slot_idx = sh->queue_a[sh->head_a];
        sh->head_a = (sh->head_a + 1) % sh->k;
        sh->na--;
    } else {
        slot_idx = sh->queue_b[sh->head_b];
        sh->head_b = (sh->head_b + 1) % sh->k;
        sh->nb--;
    }

    *out_task = sh->slots[slot_idx].task;
    sh->slots[slot_idx].used = 0;

    int snap_na = sh->na;
    int snap_nb = sh->nb;

    if (sem_post_checked(&sh->sem_mutex) != 0) {
        return -1;
    }

    *out_seq = seq;
    *out_na = snap_na;
    *out_nb = snap_nb;
    return 1;
}

int buffer_is_type_exhausted(SharedState *sh, TaskType type) {
    if (sem_wait_retry(&sh->sem_mutex) != 0) {
        return -1;
    }
    int exhausted = (type == TASK_TYPE_A)
                        ? (sh->na == 0 && sh->done_a)
                        : (sh->nb == 0 && sh->done_b);
    if (sem_post_checked(&sh->sem_mutex) != 0) {
        return -1;
    }
    return exhausted;
}

int buffer_producer_finish(SharedState *sh, TaskType type) {
    if (sem_wait_retry(&sh->sem_mutex) != 0) {
        return -1;
    }

    int wake_count = 0;
    sem_t *wake_sem = NULL;

    if (type == TASK_TYPE_A) {
        sh->alive_pa--;
        if (sh->alive_pa == 0) {
            sh->done_a = 1;
            wake_count = sh->ca;
            wake_sem = &sh->sem_items_a;
        }
    } else {
        sh->alive_pb--;
        if (sh->alive_pb == 0) {
            sh->done_b = 1;
            wake_count = sh->cb;
            wake_sem = &sh->sem_items_b;
        }
    }

    if (sem_post_checked(&sh->sem_mutex) != 0) {
        return -1;
    }

    for (int i = 0; i < wake_count; i++) {
        if (sem_post_checked(wake_sem) != 0) {
            return -1;
        }
    }
    return 0;
}
