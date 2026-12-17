#ifndef NEU_OS_LAB_SHARED_H
#define NEU_OS_LAB_SHARED_H

/**
 * @file shared.h
 * @brief 匿名共享内存状态、非固定分区共享缓冲区、跨进程信号量及原子 CSV 日志接口。
 *
 * 核心设计要点：
 * 1. 所有跨进程共享数据集中在单一连续结构体 SharedState（由 mmap MAP_SHARED 映射），
 *    仅使用数组下标组织队列，避免跨进程指针失效。
 * 2. 物理槽位 slots[0..k-1] 统一共享（非固定分区），queue_a/queue_b 仅存槽位下标以保证同类 FIFO。
 * 3. 6 个 POSIX 跨进程信号量保证：0<=Na<=K-1、0<=Nb<=K-1、Na+Nb<=K、A 满 K-1 不阻塞 B、零忙等。
 * 4. 全局事件序号采用 C11 无锁 _Atomic int，日志写入采用 O_APPEND 单次原子 write()，
 *    避免子进程持日志锁异常退出导致父进程回收死锁。
 */

#include <semaphore.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "config.h"

/* 共享缓冲区的单个物理槽位：任意槽位均可动态存放 A 类或 B 类任务 */
typedef struct {
    int used;   /* 0 表示空闲，1 表示已被占用 */
    Task task;  /* 当前存放的任务载荷 */
} BufferSlot;

/* 跨父子进程共享的完整状态结构体（驻留于 mmap 匿名共享内存） */
typedef struct {
    int k;      /* 缓冲区总容量 K */
    int pa;     /* A 类生产者总数 */
    int pb;     /* B 类生产者总数 */
    int ca;     /* A 类消费者总数 */
    int cb;     /* B 类消费者总数 */

    /* 统一共享的物理槽位池（仅使用前 k 个槽位，不固定分区） */
    BufferSlot slots[MAX_K];

    /* A 类任务 FIFO 循环队列：存放已占用槽位在 slots[] 中的下标 */
    int queue_a[MAX_K];
    int head_a; /* A 类队头下标（下一次出队位置） */
    int tail_a; /* A 类队尾下标（下一次入队位置） */
    int na;     /* 当前缓冲区中 A 类任务数量 */

    /* B 类任务 FIFO 循环队列：存放已占用槽位在 slots[] 中的下标 */
    int queue_b[MAX_K];
    int head_b; /* B 类队头下标（下一次出队位置） */
    int tail_b; /* B 类队尾下标（下一次入队位置） */
    int nb;     /* 当前缓冲区中 B 类任务数量 */

    /* 独立结束通知状态（不占用物理缓冲槽位） */
    int alive_pa; /* 尚未结束生产的 A 类生产者剩余数量 */
    int alive_pb; /* 尚未结束生产的 B 类生产者剩余数量 */
    int done_a;   /* 1 表示全部 A 类生产者已完成生产 */
    int done_b;   /* 1 表示全部 B 类生产者已完成生产 */

    /* 全局单调递增事件序号（无锁原子变量，从 1 开始分配） */
    _Atomic int next_seq;

    /* 6 个跨进程共享（pshared=1）POSIX 匿名信号量 */
    sem_t sem_empty;   /* 初值 K：共享缓冲总空槽数，约束 Na + Nb <= K */
    sem_t sem_cap_a;   /* 初值 K-1：A 类可用配额，约束 Na <= K - 1 */
    sem_t sem_cap_b;   /* 初值 K-1：B 类可用配额，约束 Nb <= K - 1 */
    sem_t sem_items_a; /* 初值 0：可消费的 A 类任务数 + 结束唤醒许可 */
    sem_t sem_items_b; /* 初值 0：可消费的 B 类任务数 + 结束唤醒许可 */
    sem_t sem_mutex;   /* 初值 1：互斥保护 slots、queue_a/b、na/nb 与结束标志 */
} SharedState;

/**
 * @brief 分配匿名共享内存并初始化 SharedState 及其全部跨进程信号量。
 * @param cfg 已校验的系统配置
 * @return 成功返回映射地址；失败返回 NULL（已回滚已初始化的信号量与映射）
 */
SharedState *shared_create(const SystemConfig *cfg);

/**
 * @brief 销毁全部跨进程信号量并解除 SharedState 内存映射（由父进程在回收全部子进程后调用）。
 */
void shared_destroy(SharedState *sh);

/**
 * @brief 封装 sem_wait()，自动忽略 EINTR 信号中断并重试。
 * @return 成功返回 0，其他错误返回 -1
 */
int sem_wait_retry(sem_t *sem);

/**
 * @brief 封装 sem_post()，便于统一检查错误返回码。
 */
int sem_post_checked(sem_t *sem);

/**
 * @brief 安全打开输出 CSV 文件并写入固定表头。
 *
 * 先以不带 O_TRUNC 的方式打开输出文件并通过 fstat() 与输入文件 in_st 比对 (st_dev, st_ino)，
 * 防止输入输出指向同一文件（含硬链接）时误截断输入；确认不同后再 ftruncate 截断并写入表头。
 *
 * @param path  输出 CSV 路径
 * @param in_st 输入文件的 stat 信息（可为 NULL）
 * @return 成功返回已打开的 O_APPEND 文件描述符，失败返回 -1
 */
int log_open_csv(const char *path, const struct stat *in_st);

/* ==================== 事件 CSV 日志写入接口（均为无锁原子追加） ==================== */

/* 记录生产者申请放入事件（REQ_PUT）：在申请缓冲信号量之前调用 */
int log_req_put(SharedState *sh, int log_fd, const char *actor, pid_t pid,
                int task_id, TaskType type);

/* 记录生产者成功放入事件（PUT）：使用在互斥区内原子确定的 seq、na、nb 快照 */
int log_put(SharedState *sh, int log_fd, int seq, const char *actor, pid_t pid,
            int task_id, TaskType type, int na, int nb);

/* 记录消费者申请取出事件（REQ_GET）：在等待 sem_items 之前调用 */
int log_req_get(SharedState *sh, int log_fd, const char *actor, pid_t pid,
                TaskType type);

/* 记录消费者成功取出事件（GET）：使用在互斥区内原子确定的 seq、na、nb 快照 */
int log_get(SharedState *sh, int log_fd, int seq, const char *actor, pid_t pid,
            int task_id, TaskType type, int na, int nb);

/* 记录消费者加工完成事件（DONE）：在临界区外计算 2*value+1 后调用 */
int log_done(SharedState *sh, int log_fd, const char *actor, pid_t pid,
             int task_id, TaskType type, int result_value);

/* 记录父进程回收子进程事件（REAP）：在 waitpid() 返回后调用 */
int log_reap(SharedState *sh, int log_fd, const char *actor, pid_t child_pid,
             int exit_status);

/* ==================== 共享缓冲区核心操作接口 ==================== */

/**
 * @brief 在互斥保护下将任务放入空闲物理槽位、入队同类 FIFO 并原子抓取序号与计数快照。
 * @note 调用前必须已依次通过 P(sem_cap_x) 与 P(sem_empty)。
 * @param sh      共享状态指针
 * @param task    待放入的任务
 * @param out_seq 输出参数：本次 PUT 对应的逻辑序号
 * @param out_na  输出参数：放入后缓冲区内 A 类任务数
 * @param out_nb  输出参数：放入后缓冲区内 B 类任务数
 * @return 成功返回 0，失败返回 -1（失败时保证未修改缓冲区状态）
 */
int buffer_put_task(SharedState *sh, const Task *task,
                    int *out_seq, int *out_na, int *out_nb);

/**
 * @brief 在互斥保护下尝试按 FIFO 取出一个指定类型的任务，并立即释放对应物理槽位。
 * @note 调用前必须已通过 P(sem_items_x)。
 * @param sh       共享状态指针
 * @param type     消费者所属任务类型（A 或 B）
 * @param out_task 输出参数：取出的任务副本
 * @param out_seq  输出参数：本次 GET 对应的逻辑序号
 * @param out_na   输出参数：取出后缓冲区内 A 类任务数
 * @param out_nb   输出参数：取出后缓冲区内 B 类任务数
 * @return 1 表示成功取出任务；0 表示队列已空且该类生产已全部结束；-1 表示发生错误
 */
int buffer_try_get_task(SharedState *sh, TaskType type, Task *out_task,
                        int *out_seq, int *out_na, int *out_nb);

/**
 * @brief 在互斥保护下快速检查某类任务是否已彻底耗尽（队列为空且 done==1）。
 * @return 1 表示已耗尽可退出，0 表示仍可能有任务，-1 表示锁操作失败
 */
int buffer_is_type_exhausted(SharedState *sh, TaskType type);

/**
 * @brief 登记一名指定类型的生产者已完成全部生产任务。
 *
 * 当该类最后一名存活生产者退出（alive 归零）时，置对应 done 标志为 1，
 * 并在解锁后向同类 sem_items 连续执行 CA（或 CB）次 sem_post，确保唤醒全部同类消费者。
 *
 * @return 成功返回 0，失败返回 -1
 */
int buffer_producer_finish(SharedState *sh, TaskType type);

#endif /* NEU_OS_LAB_SHARED_H */
