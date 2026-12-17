#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

/**
 * @file main.c
 * @brief 父进程主入口：负责信号初始化、输入解析、输出安全打开、子进程创建、回收与资源销毁。
 *
 * 命令行接口：./shared_buffer <input.txt> <output.csv>
 * 退出码规范：全部流程与子进程均正常完成返回 0；参数错误、解析失败或任意运行错误返回非 0。
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "config.h"
#include "shared.h"
#include "worker.h"

#define MAX_TOTAL_CHILDREN (MAX_ACTORS * 4) /* 四类子进程总上限：8 * 4 = 32 */

/* 父进程本地维护的子进程登记表，用于按 PID 反查逻辑标识并过滤非本程序子进程 */
typedef struct {
    pid_t pid;       /* 子进程真实 Linux PID */
    char actor[16];  /* 子进程逻辑标识（如 PA1、CA3） */
    int reaped;      /* 是否已被父进程 waitpid() 回收（0/1） */
} ChildRecord;

/**
 * @brief 按指定角色与数量批量 fork() 创建一类子进程，并将 PID 登记到 children 表中。
 * @param cfg         只读系统配置
 * @param sh          共享内存指针
 * @param log_fd      共享 CSV 输出文件描述符
 * @param role        要创建的角色（ROLE_PA / ROLE_PB / ROLE_CA / ROLE_CB）
 * @param count       要创建的实例数量（1..8）
 * @param children    父进程子进程登记表
 * @param child_count 当前已登记子进程总数（输入输出参数）
 * @return 全部创建成功返回 0；任一 fork() 失败返回 -1
 */
static int spawn_role_group(const SystemConfig *cfg, SharedState *sh, int log_fd,
                            ActorRole role, int count,
                            ChildRecord *children, int *child_count) {
    for (int i = 1; i <= count; i++) {
        /* fork 前刷新所有 stdio 缓冲区，避免父进程残留缓冲在子进程中被重复输出 */
        fflush(NULL);
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return -1;
        }
        if (pid == 0) {
            /* 子进程分支：进入对应生产或消费主循环并在内部 _exit()，不再返回创建循环 */
            if (role == ROLE_PA) {
                run_producer(cfg, sh, log_fd, TASK_TYPE_A, i);
            } else if (role == ROLE_PB) {
                run_producer(cfg, sh, log_fd, TASK_TYPE_B, i);
            } else if (role == ROLE_CA) {
                run_consumer(cfg, sh, log_fd, TASK_TYPE_A, i);
            } else {
                run_consumer(cfg, sh, log_fd, TASK_TYPE_B, i);
            }
            _exit(1);
        }

        /* 父进程分支：登记新建子进程 PID 与逻辑标识，继续并发创建其余子进程 */
        ChildRecord *rec = &children[(*child_count)++];
        rec->pid = pid;
        format_actor_name(role, i, rec->actor, sizeof(rec->actor));
        rec->reaped = 0;
    }
    return 0;
}

/**
 * @brief 主进程入口函数。
 *
 * 完整生命周期：
 * 1. 恢复 SIGCHLD=SIG_DFL，忽略 SIGXFSZ/SIGPIPE，确保回收与写错误可控；
 * 2. 打开并解析输入文件，保持输入 fd 打开直至输出 CSV 完成同 inode 检查，消除 TOCTOU；
 * 3. 创建匿名共享内存与跨进程信号量，按 CONFIG 一次性并发 fork 全部四类子进程；
 * 4. 循环 waitpid(-1) 回收所有登记子进程并写 REAP 日志；若遇异常则 SIGKILL 其余存活子进程防挂起；
 * 5. 销毁信号量、解除共享内存映射并关闭日志文件，返回最终退出码。
 */
int main(int argc, char *argv[]) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <input.txt> <output.csv>\n", argv[0]);
        return 1;
    }

    /*
     * 信号环境初始化：
     * - 恢复 SIGCHLD 为 SIG_DFL：防止启动环境继承 SIG_IGN 导致内核自动收割、waitpid 报 ECHILD；
     * - 忽略 SIGXFSZ/SIGPIPE：使写满 RLIMIT_FSIZE 或管道断开时 write() 通过 errno 返回失败，
     *   而不是直接杀死父进程绕过子进程清理。
     */
    if (signal(SIGCHLD, SIG_DFL) == SIG_ERR ||
        signal(SIGXFSZ, SIG_IGN) == SIG_ERR ||
        signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("signal");
        return 1;
    }

    int in_fd = open(argv[1], O_RDONLY);
    if (in_fd < 0) {
        fprintf(stderr, "Error: cannot open input file '%s': %s\n",
                argv[1], strerror(errno));
        return 1;
    }
    struct stat in_st;
    if (fstat(in_fd, &in_st) != 0) {
        perror("fstat input");
        close(in_fd);
        return 1;
    }
    FILE *in_fp = fdopen(in_fd, "rb");
    if (in_fp == NULL) {
        perror("fdopen input");
        close(in_fd);
        return 1;
    }

    SystemConfig cfg;
    if (parse_input_stream(in_fp, argv[1], &cfg) != 0) {
        fclose(in_fp);
        return 1;
    }

    /* 保持 in_fp 打开直至 log_open_csv() 完成 fstat 同文件比对，钉住输入文件 inode 防 TOCTOU */
    int log_fd = log_open_csv(argv[2], &in_st);
    fclose(in_fp);
    if (log_fd < 0) {
        return 1;
    }

    SharedState *sh = shared_create(&cfg);
    if (sh == NULL) {
        close(log_fd);
        return 1;
    }

    ChildRecord children[MAX_TOTAL_CHILDREN];
    int child_count = 0;
    int spawn_failed = 0;

    /* 依次并发创建 PA、PB、CA、CB 四类子进程；任一失败立即用 SIGKILL 清理已创建子进程 */
    if (spawn_role_group(&cfg, sh, log_fd, ROLE_PA, cfg.pa, children, &child_count) != 0 ||
        spawn_role_group(&cfg, sh, log_fd, ROLE_PB, cfg.pb, children, &child_count) != 0 ||
        spawn_role_group(&cfg, sh, log_fd, ROLE_CA, cfg.ca, children, &child_count) != 0 ||
        spawn_role_group(&cfg, sh, log_fd, ROLE_CB, cfg.cb, children, &child_count) != 0) {
        spawn_failed = 1;
        for (int i = 0; i < child_count; i++) {
            kill(children[i].pid, SIGKILL);
        }
    }

    int aborting = spawn_failed;
    int exit_code = spawn_failed ? 1 : 0;
    int remaining = child_count;

    /* 阻塞回收全部已登记子进程，并按真实回收顺序记录 REAP 事件 */
    while (remaining > 0) {
        int status = 0;
        pid_t wpid = waitpid(-1, &status, 0);
        if (wpid < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("waitpid");
            exit_code = 1;
            break;
        }

        /* 仅对本程序登记且尚未回收的子进程计数与记日志，忽略 exec 继承的外来子进程 */
        int match_idx = -1;
        for (int i = 0; i < child_count; i++) {
            if (children[i].pid == wpid && !children[i].reaped) {
                match_idx = i;
                break;
            }
        }
        if (match_idx < 0) {
            continue;
        }

        children[match_idx].reaped = 1;
        const char *actor = children[match_idx].actor;

        /* 解码真实退出状态：正常退出取退出码，信号终止记为负信号编号 */
        int child_status = -1;
        if (WIFEXITED(status)) {
            child_status = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            child_status = -WTERMSIG(status);
        }

        if (child_status != 0) {
            exit_code = 1;
            if (!aborting) {
                aborting = 1;
                /* 任一子进程异常时用不可忽略的 SIGKILL 终止其余存活同伴，避免死等 */
                for (int i = 0; i < child_count; i++) {
                    if (!children[i].reaped) {
                        kill(children[i].pid, SIGKILL);
                    }
                }
            }
        }

        /* log_reap 采用无锁原子序号与 O_APPEND 单次原子写，即使在故障路径也永不死锁 */
        if (log_reap(sh, log_fd, actor, wpid, child_status) != 0) {
            exit_code = 1;
            if (!aborting) {
                aborting = 1;
                for (int i = 0; i < child_count; i++) {
                    if (!children[i].reaped) {
                        kill(children[i].pid, SIGKILL);
                    }
                }
            }
        }

        remaining--;
    }

    shared_destroy(sh);
    if (close(log_fd) != 0) {
        exit_code = 1;
    }

    return exit_code;
}
