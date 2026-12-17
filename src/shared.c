#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

/**
 * @file shared.c
 * @brief 共享内存生命周期管理、非固定分区分类 FIFO 缓冲区、信号量封装与无锁原子 CSV 日志实现。
 *
 * 重要同步与一致性说明：
 * 1. 信号量初始化失败时按序回滚已初始化的信号量并 munmap，防止资源泄漏。
 * 2. buffer_put_task / buffer_try_get_task 在 sem_mutex 临界区内先原子分配 seq，再更新槽位与计数，
 *    保证 PUT/GET 的逻辑序号与 (na, nb) 快照 100% 原子一致，且出错时不破坏缓冲区不变量。
 * 3. 日志采用 _Atomic 序号 + O_APPEND 单次原子 write()，无额外日志锁，从根源消除子进程异常退出导致
 *    父进程记录 REAP 时死锁的风险。
 */

#include "shared.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/**
 * @brief 阻塞等待信号量（P 操作），若被信号中断（EINTR）则自动重试。
 * @return 成功返回 0，发生不可恢复错误返回 -1
 */
int sem_wait_retry(sem_t *sem) {
    while (sem_wait(sem) != 0) {
        if (errno == EINTR) {
            continue;
        }
        return -1;
    }
    return 0;
}

/**
 * @brief 释放信号量（V 操作），直接返回 sem_post() 结果供调用方检查。
 */
int sem_post_checked(sem_t *sem) {
    return sem_post(sem);
}

/**
 * @brief 在 O_APPEND 文件描述符上以单次 write() 原子写入一整行 CSV 记录。
 *
 * 仅在写入前被信号中断（EINTR）时重试；若发生正数短写（0 < n < len），
 * 不循环续写（避免并发进程插入碎片导致 CSV 行损坏），而是设置 errno = EIO 并返回 -1。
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

/**
 * @brief 无锁原子分配全局单调递增事件序号（从 1 开始连续递增）。
 * @note 使用 memory_order_acq_rel 确保跨进程对共享状态与序号的可见性顺序。
 */
static int alloc_seq(SharedState *sh, int *out_seq) {
    *out_seq = atomic_fetch_add_explicit(&sh->next_seq, 1, memory_order_acq_rel) + 1;
    return 0;
}

/**
 * @brief 统一封装单行 CSV 日志写入入口。
 */
static int write_log_line(SharedState *sh, int log_fd, const char *line, size_t len) {
    (void)sh;
    return write_atomic_line(log_fd, line, len);
}

/**
 * @brief 映射匿名共享内存并初始化共享缓冲区与 6 个跨进程信号量。
 *
 * 信号量初值对应关系：
 * - sem_empty = K（总空闲槽位）
 * - sem_cap_a = K - 1, sem_cap_b = K - 1（单类上限，保证 A 满 K-1 时至少留 1 槽给 B）
 * - sem_items_a = 0, sem_items_b = 0（初始无待消费任务）
 * - sem_mutex = 1（缓冲区与结束状态的互斥锁）
 */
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

    /* 逐个初始化跨进程信号量（pshared=1），若中途失败则回滚此前成功项 */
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

/**
 * @brief 销毁全部 6 个 POSIX 信号量并解除共享内存映射。
 */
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

/**
 * @brief 安全打开输出 CSV 文件，校验不与输入文件同 inode 后清空并写入固定表头。
 *
 * 防 TOCTOU 原理：先不带 O_TRUNC 打开输出文件，用 fstat() 与已持有的输入 fd 的 stat 对比
 * (st_dev, st_ino)；确认不是同一文件后，才对普通文件执行 ftruncate(fd, 0)。
 */
int log_open_csv(const char *path, const struct stat *in_st) {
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

/**
 * @brief 写入 REQ_PUT 事件（格式：seq,REQ_PUT,actor,pid,id,type,-,-,-）。
 */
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

/**
 * @brief 写入 PUT 事件（格式：seq,PUT,actor,pid,id,type,na,nb,-）。
 * @note seq、na、nb 由 buffer_put_task() 在 sem_mutex 内原子确定后传入。
 */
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

/**
 * @brief 写入 REQ_GET 事件（格式：seq,REQ_GET,actor,pid,-,type,-,-,-）。
 */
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

/**
 * @brief 写入 GET 事件（格式：seq,GET,actor,pid,id,type,na,nb,-）。
 * @note seq、na、nb 由 buffer_try_get_task() 在 sem_mutex 内原子确定后传入。
 */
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

/**
 * @brief 写入 DONE 事件（格式：seq,DONE,actor,pid,id,type,-,-,result）。
 */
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

/**
 * @brief 写入 REAP 事件（格式：seq,REAP,actor,child_pid,-,-,-,-,exit_status）。
 * @note 正常退出时 exit_status 为 0，被信号终止时为负的信号编号（-sig）。
 */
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

/**
 * @brief 互斥放入一条任务到统一物理槽位池，并将其槽位下标入队同类 FIFO 队列。
 *
 * 实现细节：
 * - 在 slots[0..k-1] 中查找任意空闲槽位，不区分 A/B 物理区域（非固定分区）；
 * - 先完成 alloc_seq() 再修改槽位与 na/nb，确保失败时缓冲区状态保持原样；
 * - 释放 sem_mutex 前抓取 (na, nb) 快照，保证 CSV 中记录的状态与逻辑序号严格对应。
 */
int buffer_put_task(SharedState *sh, const Task *task,
                    int *out_seq, int *out_na, int *out_nb) {
    if (sem_wait_retry(&sh->sem_mutex) != 0) {
        return -1;
    }

    /* 扫描统一共享槽位数组找到首个空闲槽位（K<=32，开销极小） */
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

    /* 写入物理槽位并将槽位下标压入同类 FIFO 队尾 */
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

/**
 * @brief 互斥尝试从同类 FIFO 队头取出一个任务并立即释放物理槽位。
 *
 * 判定顺序：
 * - 优先判断队列中是否仍有待消费任务（na > 0 或 nb > 0），确保即使生产已结束也不漏掉积压任务；
 * - 仅当队列为空且对应 done 标志已置 1 时，返回 0 通知消费者正常退出；
 * - 取出任务拷贝到 out_task 后立即清零 slots[slot_idx].used，随后由调用方归还容量信号量。
 */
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

    /* 从同类 FIFO 队头出队物理槽位下标并递减计数 */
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

    /* 拷贝任务数据并立即释放该物理槽位，绝不占用槽位等待加工延迟 */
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

/**
 * @brief 在互斥保护下快速判断指定类型任务是否已全部结束且缓冲为空。
 * @note 用于消费者每轮循环开始前快速退出，减少无意义的 REQ_GET。
 */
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

/**
 * @brief 生产者退出前调用，维护同类存活生产者数并在全部结束时广播唤醒同类消费者。
 *
 * 唤醒次数正确性说明：
 * - 每类共有 CA（或 CB）个消费者，每个消费者最多因发现“队列空且 done==1”消耗 1 次额外唤醒许可；
 * - 当最后一名同类生产者将 alive 减至 0 时，置 done=1 并在释放 sem_mutex 后执行 CA（或 CB）次
 *   V(sem_items)，即使部分消费者尚未进入 sem_wait()，预存许可也能保证所有消费者无死锁退出。
 */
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
