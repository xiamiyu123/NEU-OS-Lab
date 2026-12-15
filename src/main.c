#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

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

#define MAX_TOTAL_CHILDREN (MAX_ACTORS * 4)

typedef struct {
    pid_t pid;
    char actor[16];
    int reaped;
} ChildRecord;

static int spawn_role_group(const SystemConfig *cfg, SharedState *sh, int log_fd,
                            ActorRole role, int count,
                            ChildRecord *children, int *child_count) {
    for (int i = 1; i <= count; i++) {
        fflush(NULL);
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return -1;
        }
        if (pid == 0) {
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

        ChildRecord *rec = &children[(*child_count)++];
        rec->pid = pid;
        format_actor_name(role, i, rec->actor, sizeof(rec->actor));
        rec->reaped = 0;
    }
    return 0;
}

int main(int argc, char *argv[]) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <input.txt> <output.csv>\n", argv[0]);
        return 1;
    }

    /*
     * Ensure waitpid() can reap children even if SIGCHLD was inherited as SIG_IGN,
     * and ignore SIGXFSZ/SIGPIPE so write() fails cleanly with EFBIG/EPIPE instead
     * of terminating the parent before cleanup.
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

    /* Keep in_fp open while opening output so in_st's inode stays pinned against TOCTOU */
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

        /* Only count and log children actually spawned by this process */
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
                /* Use SIGKILL so ignored/masked SIGTERM cannot stall cleanup */
                for (int i = 0; i < child_count; i++) {
                    if (!children[i].reaped) {
                        kill(children[i].pid, SIGKILL);
                    }
                }
            }
        }

        /* log_reap is lock-free (atomic seq + O_APPEND single write), always safe to call */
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
