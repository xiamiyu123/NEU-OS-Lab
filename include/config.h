#ifndef NEU_OS_LAB_CONFIG_H
#define NEU_OS_LAB_CONFIG_H

/**
 * @file config.h
 * @brief 系统配置、任务记录与延迟参数的数据结构定义及输入解析接口。
 *
 * 约定与边界（严格对应课程设计任务书第四节）：
 * - 共享缓冲区总容量 K：2..32
 * - 四类进程数量 PA/PB/CA/CB：每类 1..8
 * - 延迟参数 start_delay/work_delay：0..3000 ms
 * - 普通任务总数：0..100，任务编号 id 为 32 位正整数且全局唯一，产品编号 value 为 -1000..1000
 */

#include <stddef.h>
#include <stdio.h>

#define MIN_K 2                 /* 共享缓冲区最小容量 */
#define MAX_K 32                /* 共享缓冲区最大容量 */
#define MIN_ACTORS 1            /* 每类进程最少实例数 */
#define MAX_ACTORS 8            /* 每类进程最多实例数 */
#define MAX_DELAY_MS 3000       /* 启动/处理延迟上限（毫秒） */
#define MIN_TASK_VALUE (-1000)  /* 产品编号最小值 */
#define MAX_TASK_VALUE 1000     /* 产品编号最大值 */
#define MAX_TASKS 100           /* 单次运行允许的普通任务最大数量 */

/* 任务类型枚举：系统区分 A、B 两类任务与对应进程 */
typedef enum {
    TASK_TYPE_A = 0,
    TASK_TYPE_B = 1
} TaskType;

/* 逻辑进程角色枚举：用于在延迟配置表与进程命名中索引四类子进程 */
typedef enum {
    ROLE_PA = 0,  /* A 类生产者 */
    ROLE_PB = 1,  /* B 类生产者 */
    ROLE_CA = 2,  /* A 类消费者 */
    ROLE_CB = 3   /* B 类消费者 */
} ActorRole;

/* 单个逻辑进程的延迟配置（未在输入中指定的进程默认全为 0） */
typedef struct {
    int start_delay_ms; /* 进程启动后、首次申请缓冲或任务前的单次等待时间（ms） */
    int work_delay_ms;  /* 生产者相邻任务间隔 / 消费者取出并释槽后的模拟加工耗时（ms） */
} ActorDelay;

/* 单条普通任务记录（不是进程，而是放入共享缓冲区的数据载荷） */
typedef struct {
    int id;             /* 全局唯一的正整数任务 ID，用于追踪 PUT/GET/DONE */
    TaskType type;      /* 任务类型：A 或 B */
    int producer_idx;   /* 负责生产该任务的同类生产者编号（1..PA 或 1..PB） */
    int value;          /* 产品编号（整数，-1000..1000，可重复），消费者计算 2*value+1 */
} Task;

/* 父进程解析输入文件后生成的只读系统配置，fork 后供所有子进程继承 */
typedef struct {
    int k;              /* 共享缓冲区总容量 K */
    int pa;             /* A 类生产者进程数量 */
    int pb;             /* B 类生产者进程数量 */
    int ca;             /* A 类消费者进程数量 */
    int cb;             /* B 类消费者进程数量 */

    /* 四类进程的延迟配置表，按 delays[role][1..count] 下标访问 */
    ActorDelay delays[4][MAX_ACTORS + 1];

    Task tasks[MAX_TASKS]; /* 按输入出现顺序保存的全部普通任务 */
    int task_count;        /* 实际读取到的普通任务条数（0..MAX_TASKS） */
} SystemConfig;

/**
 * @brief 从已打开的 FILE 流解析输入配置，并做全字段语法与范围校验。
 * @param fp           已以只读二进制模式打开的输入流
 * @param display_path 用于错误提示的文件路径名（可为 NULL）
 * @param cfg          输出参数，解析成功时填充完整配置
 * @return 成功返回 0；格式错误、范围越界或读 I/O 错误返回 -1
 */
int parse_input_stream(FILE *fp, const char *display_path, SystemConfig *cfg);

/**
 * @brief 按路径打开并解析输入文件（内部复用 parse_input_stream）。
 * @param path 输入文件路径
 * @param cfg  输出参数，解析成功时填充完整配置
 * @return 成功返回 0，失败返回 -1
 */
int parse_input_file(const char *path, SystemConfig *cfg);

/**
 * @brief 将逻辑角色与 1-based 编号格式化为规范标识串（如 "PA1"、"CB2"）。
 * @param role     逻辑角色枚举
 * @param idx      同类内部编号（从 1 开始）
 * @param buf      输出缓冲区
 * @param buf_size 输出缓冲区字节长度
 */
void format_actor_name(ActorRole role, int idx, char *buf, size_t buf_size);

/**
 * @brief 将 TaskType 转换为字符 'A' 或 'B'。
 */
char task_type_char(TaskType type);

#endif /* NEU_OS_LAB_CONFIG_H */
