#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

/**
 * @file worker.c
 * @brief A/B 两类生产者进程与 A/B 两类消费者进程的主执行逻辑。
 *
 * 严格遵循课程设计任务书中的并发与延迟规范：
 * 1. 进程与任务分离：每个生产者/消费者实例在单一进程内循环处理任务，不为单个任务创建进程。
 * 2. 所有延迟（start_delay、work_delay）均在临界区外通过 nanosleep() 执行，且不依赖延迟保证正确性。
 * 3. 生产者严格按“先 P(sem_cap_x) 再 P(sem_empty)”申请资源，确保一类占满 K-1 时不阻塞另一类。
 * 4. 消费者取出任务后立即释放容量信号量（sem_cap_x 与 sem_empty），再执行模拟加工并计算 2*value+1。
 */

#include "worker.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/**
 * @brief 毫秒级休眠封装，使用 nanosleep() 并在被信号中断（EINTR）时继续等待剩余时间。
 * @param ms 等待毫秒数（<= 0 时直接返回）
 */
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

/**
 * @brief 生产者子进程主流程（PAi 或 PBi）。
 *
 * 执行步骤：
 * 1. 仅在启动时执行一次 start_delay；
 * 2. 筛选出输入文件中分配给本生产者的全部任务（保持原输入先后顺序，可能为 0 个）；
 * 3. 对每条任务依次执行：记录 REQ_PUT -> P(sem_cap) -> P(sem_empty) -> 互斥放入并取 seq ->
 *    V(sem_items) -> 写 PUT 日志 -> 若还有后续任务则执行 work_delay；
 * 4. 调用 buffer_producer_finish() 宣告本生产者结束，关闭日志 fd 并通过 _exit() 退出。
 */
void run_producer(const SystemConfig *cfg, SharedState *sh, int log_fd,
                  TaskType type, int idx) {
    ActorRole role = (type == TASK_TYPE_A) ? ROLE_PA : ROLE_PB;
    ActorDelay delay = cfg->delays[role][idx];
    char actor[16];
    format_actor_name(role, idx, actor, sizeof(actor));
    pid_t pid = getpid();

    sem_t *sem_cap = (type == TASK_TYPE_A) ? &sh->sem_cap_a : &sh->sem_cap_b;
    sem_t *sem_items = (type == TASK_TYPE_A) ? &sh->sem_items_a : &sh->sem_items_b;

    /* 启动延迟仅在首次申请任务前执行一次 */
    sleep_ms(delay.start_delay_ms);

    /* 收集属于本生产者的任务下标，保留其在输入文件中的先后顺序 */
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

        /* 申请任何缓冲信号量之前先记录 REQ_PUT */
        if (log_req_put(sh, log_fd, actor, pid, task->id, type) != 0) {
            rc = 1;
            break;
        }

        /* 关键：必须先申请同类配额 sem_cap（初值 K-1），再申请总空槽 sem_empty（初值 K）。
         * 这样当 A 已占满 K-1 时，后续 A 阻塞在 sem_cap_a 上，不会抢占最后一个总空槽，
         * 从而保证 B 类生产者仍可顺利利用剩余空间且无死锁。 */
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

        /* 释放互斥锁后再 V(sem_items) 唤醒同类消费者，减少锁竞争 */
        if (sem_post_checked(sem_items) != 0) {
            rc = 1;
            break;
        }

        if (log_put(sh, log_fd, seq, actor, pid, task->id, type, na, nb) != 0) {
            rc = 1;
            break;
        }

        /* 仅在还有下一条任务时执行生产间隔延迟，最后一条放完后立即结束 */
        if (k + 1 < my_task_count) {
            sleep_ms(delay.work_delay_ms);
        }
    }

    /* 无论是否有任务（含 0 任务生产者），退出前均需登记结束以触发同类消费者唤醒 */
    if (buffer_producer_finish(sh, type) != 0) {
        rc = 1;
    }

    close(log_fd);
    _exit(rc);
}

/**
 * @brief 消费者子进程主流程（CAi 或 CBi）。
 *
 * 执行步骤：
 * 1. 仅在启动时执行一次 start_delay；
 * 2. 循环：先快速检查同类是否已耗尽 -> 记录 REQ_GET -> 阻塞等待 P(sem_items) ->
 *    互斥尝试出队（若返回 0 说明生产已结束且无余量，跳出退出）；
 * 3. 成功取出后立即归还 sem_cap 与 sem_empty 释放缓冲容量，写 GET 日志；
 * 4. 在临界区外执行 work_delay 模拟加工，计算 result = 2 * value + 1 并记录 DONE。
 */
void run_consumer(const SystemConfig *cfg, SharedState *sh, int log_fd,
                  TaskType type, int idx) {
    ActorRole role = (type == TASK_TYPE_A) ? ROLE_CA : ROLE_CB;
    ActorDelay delay = cfg->delays[role][idx];
    char actor[16];
    format_actor_name(role, idx, actor, sizeof(actor));
    pid_t pid = getpid();

    sem_t *sem_cap = (type == TASK_TYPE_A) ? &sh->sem_cap_a : &sh->sem_cap_b;
    sem_t *sem_items = (type == TASK_TYPE_A) ? &sh->sem_items_a : &sh->sem_items_b;

    /* 启动延迟仅在首次申请任务前执行一次 */
    sleep_ms(delay.start_delay_ms);

    int rc = 0;
    for (;;) {
        /* 若本类已无任务且全部同类生产者已结束，直接退出 */
        int exhausted = buffer_is_type_exhausted(sh, type);
        if (exhausted < 0) {
            rc = 1;
            break;
        }
        if (exhausted == 1) {
            break;
        }

        /* 在等待 sem_items 之前记录 REQ_GET（若随后生产结束可合法地无对应 GET） */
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
            /* 被结束唤醒且队列已空，正常退出消费循环 */
            break;
        }

        /* 取出任务后立即释放同类配额与总空槽，不占着缓冲位置等待加工延迟 */
        if (sem_post_checked(sem_cap) != 0 ||
            sem_post_checked(&sh->sem_empty) != 0) {
            rc = 1;
            break;
        }

        if (log_get(sh, log_fd, seq, actor, pid, task.id, type, na, nb) != 0) {
            rc = 1;
            break;
        }

        /* 临界区外模拟产品加工耗时与确定性计算 */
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
