#ifndef NEU_OS_LAB_WORKER_H
#define NEU_OS_LAB_WORKER_H

/**
 * @file worker.h
 * @brief 生产者与消费者子进程的主入口函数声明。
 *
 * 两个入口均由父进程 fork() 后的子进程分支调用，内部完成工作循环与资源关闭后
 * 直接调用 _exit() 终止子进程，永不返回父进程的创建循环。
 */

#include "config.h"
#include "shared.h"

/**
 * @brief 生产者子进程主流程（PAi 或 PBi）。
 * @param cfg    父进程解析好的只读系统配置
 * @param sh     共享内存中的 SharedState 指针
 * @param log_fd 输出 CSV 的 O_APPEND 文件描述符
 * @param type   生产者类型（TASK_TYPE_A 或 TASK_TYPE_B）
 * @param idx    同类内部编号（1..PA 或 1..PB）
 */
void run_producer(const SystemConfig *cfg, SharedState *sh, int log_fd,
                  TaskType type, int idx);

/**
 * @brief 消费者子进程主流程（CAi 或 CBi）。
 * @param cfg    父进程解析好的只读系统配置
 * @param sh     共享内存中的 SharedState 指针
 * @param log_fd 输出 CSV 的 O_APPEND 文件描述符
 * @param type   消费者类型（TASK_TYPE_A 或 TASK_TYPE_B）
 * @param idx    同类内部编号（1..CA 或 1..CB）
 */
void run_consumer(const SystemConfig *cfg, SharedState *sh, int log_fd,
                  TaskType type, int idx);

#endif /* NEU_OS_LAB_WORKER_H */
