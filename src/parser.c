#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

/**
 * @file parser.c
 * @brief 输入文件解析与合法性校验模块。
 *
 * 关键防错设计：
 * 1. 使用 getline() 按行动态读取，不受固定行长限制，并通过 memchr() 拒绝内嵌 NUL 字节。
 * 2. 手工按空白字符切分字段，彻底杜绝 scanf("%d") 允许“零空白粘连”（如 TASK 1A 1 0）的漏洞。
 * 3. 所有整数字段统一经 parse_strict_int() 解析，结合 strtol() 与 errno 检查，防止 32 位整数溢出回绕。
 * 4. 读循环结束后检查 ferror()，避免将 I/O 读取失败误判为正常文件结束（EOF）。
 */

#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * @brief 严格解析十进制有符号整数并校验取值范围。
 * @param tok     待解析的单个非空字段字符串（允许可选 +/- 号，其余必须全为数字）
 * @param min_val 允许的最小值（含）
 * @param max_val 允许的最大值（含）
 * @param out     输出参数，解析合法时写入结果
 * @return 合法返回 0；包含非法字符、溢出或超出范围返回 -1
 */
static int parse_strict_int(const char *tok, int min_val, int max_val, int *out) {
    if (tok == NULL || tok[0] == '\0') {
        return -1;
    }

    /* 先逐字符校验格式，防止 strtol 接受前导空白、十六进制或尾部垃圾字符 */
    const char *p = tok;
    if (*p == '+' || *p == '-') {
        p++;
    }
    if (!isdigit((unsigned char)*p)) {
        return -1;
    }
    while (*p != '\0') {
        if (!isdigit((unsigned char)*p)) {
            return -1;
        }
        p++;
    }

    char *endptr = NULL;
    errno = 0;
    long val = strtol(tok, &endptr, 10);
    /* 检查 errno==ERANGE（超出 long 范围）以及是否落入指定 [min_val, max_val] 区间 */
    if (errno != 0 || endptr == tok || *endptr != '\0') {
        return -1;
    }
    if (val < (long)min_val || val > (long)max_val) {
        return -1;
    }
    *out = (int)val;
    return 0;
}

/**
 * @brief 原地按空白字符（空格、制表符、CR/LF 等）切分一行文本为字段指针数组。
 * @param line       可修改的行缓冲区（切分时会在字段末尾写入 '\0'）
 * @param tokens     输出参数，存放各字段首地址的数组
 * @param max_tokens 数组可容纳的最大字段数，超过则判为多余字段错误
 * @return 返回切分出的字段数量（空行返回 0）；超过 max_tokens 返回 -1
 */
static int split_whitespace_tokens(char *line, char *tokens[], int max_tokens) {
    int count = 0;
    char *p = line;
    while (*p != '\0') {
        while (*p != '\0' && isspace((unsigned char)*p)) {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        if (count >= max_tokens) {
            return -1;
        }
        tokens[count++] = p;
        while (*p != '\0' && !isspace((unsigned char)*p)) {
            p++;
        }
        if (*p != '\0') {
            *p = '\0';
            p++;
        }
    }
    return count;
}

/**
 * @brief 解析 DELAY 记录中的逻辑进程标识（如 PA1、PB2、CA3、CB1）。
 * @param tok      字段字符串
 * @param cfg      已解析的 CONFIG 配置，用于校验编号不超过对应角色数量上限
 * @param out_role 输出参数：解析出的角色枚举
 * @param out_idx  输出参数：1-based 进程编号
 * @return 合法返回 0，前缀非法或编号越界返回 -1
 */
static int parse_actor_token(const char *tok, const SystemConfig *cfg,
                             ActorRole *out_role, int *out_idx) {
    if (tok == NULL || strlen(tok) < 3) {
        return -1;
    }

    ActorRole role;
    int limit = 0;
    if (tok[0] == 'P' && tok[1] == 'A') {
        role = ROLE_PA;
        limit = cfg->pa;
    } else if (tok[0] == 'P' && tok[1] == 'B') {
        role = ROLE_PB;
        limit = cfg->pb;
    } else if (tok[0] == 'C' && tok[1] == 'A') {
        role = ROLE_CA;
        limit = cfg->ca;
    } else if (tok[0] == 'C' && tok[1] == 'B') {
        role = ROLE_CB;
        limit = cfg->cb;
    } else {
        return -1;
    }

    /* 逻辑标识后的编号必须为纯数字，不允许出现前导 +/- 号（如 PA+1） */
    const char *num_str = tok + 2;
    if (!isdigit((unsigned char)num_str[0])) {
        return -1;
    }
    int idx = 0;
    if (parse_strict_int(num_str, 1, limit, &idx) != 0) {
        return -1;
    }

    *out_role = role;
    *out_idx = idx;
    return 0;
}

/**
 * @brief 从已打开的 FILE 流逐行解析 CONFIG、DELAY、TASK 指令。
 *
 * 校验规则：
 * - 文件中必须有且仅有一条 CONFIG，且必须出现在任何 DELAY / TASK 之前；
 * - 同一进程若有多条 DELAY 记录，后者覆盖前者；未指定者保持默认 0；
 * - TASK 总数不超过 MAX_TASKS(100)，任务 ID 全局唯一且为正整数。
 */
int parse_input_stream(FILE *fp, const char *display_path, SystemConfig *cfg) {
    if (fp == NULL || cfg == NULL) {
        return -1;
    }
    memset(cfg, 0, sizeof(*cfg));

    char *line = NULL;
    size_t cap = 0;
    ssize_t nread = 0;
    size_t line_no = 0; /* 使用无符号 size_t 避免超多空行时行号有符号溢出 UB */
    int seen_config = 0;
    int parse_err = 0;

    while ((nread = getline(&line, &cap, fp)) != -1) {
        line_no++;
        /* 检查行内是否夹带二进制 NUL 字节，防止截断隐藏非法尾部内容 */
        if (memchr(line, '\0', (size_t)nread) != NULL) {
            fprintf(stderr, "Error: embedded NUL byte at line %zu\n", line_no);
            parse_err = 1;
            break;
        }

        char *tokens[8];
        int ntok = split_whitespace_tokens(line, tokens, 7);
        if (ntok < 0) {
            fprintf(stderr, "Error: too many fields at line %zu\n", line_no);
            parse_err = 1;
            break;
        }
        if (ntok == 0) {
            continue; /* 忽略纯空白行 */
        }

        const char *cmd = tokens[0];
        if (strcmp(cmd, "CONFIG") == 0) {
            /* 解析 CONFIG K PA PB CA CB：全局只允许出现一次 */
            if (seen_config) {
                fprintf(stderr, "Error: duplicate CONFIG at line %zu\n", line_no);
                parse_err = 1;
                break;
            }
            if (ntok != 6) {
                fprintf(stderr, "Error: invalid CONFIG format at line %zu\n", line_no);
                parse_err = 1;
                break;
            }
            int k, pa, pb, ca, cb;
            if (parse_strict_int(tokens[1], MIN_K, MAX_K, &k) != 0 ||
                parse_strict_int(tokens[2], MIN_ACTORS, MAX_ACTORS, &pa) != 0 ||
                parse_strict_int(tokens[3], MIN_ACTORS, MAX_ACTORS, &pb) != 0 ||
                parse_strict_int(tokens[4], MIN_ACTORS, MAX_ACTORS, &ca) != 0 ||
                parse_strict_int(tokens[5], MIN_ACTORS, MAX_ACTORS, &cb) != 0) {
                fprintf(stderr, "Error: CONFIG values invalid or out of range at line %zu\n",
                        line_no);
                parse_err = 1;
                break;
            }
            cfg->k = k;
            cfg->pa = pa;
            cfg->pb = pb;
            cfg->ca = ca;
            cfg->cb = cb;
            seen_config = 1;
        } else if (strcmp(cmd, "DELAY") == 0) {
            /* 解析 DELAY actor start_delay work_delay：必须在 CONFIG 之后 */
            if (!seen_config) {
                fprintf(stderr, "Error: DELAY before CONFIG at line %zu\n", line_no);
                parse_err = 1;
                break;
            }
            if (ntok != 4) {
                fprintf(stderr, "Error: invalid DELAY format at line %zu\n", line_no);
                parse_err = 1;
                break;
            }
            ActorRole role;
            int idx = 0;
            int start_ms = 0;
            int work_ms = 0;
            if (parse_actor_token(tokens[1], cfg, &role, &idx) != 0 ||
                parse_strict_int(tokens[2], 0, MAX_DELAY_MS, &start_ms) != 0 ||
                parse_strict_int(tokens[3], 0, MAX_DELAY_MS, &work_ms) != 0) {
                fprintf(stderr, "Error: invalid DELAY parameters at line %zu\n", line_no);
                parse_err = 1;
                break;
            }
            cfg->delays[role][idx].start_delay_ms = start_ms;
            cfg->delays[role][idx].work_delay_ms = work_ms;
        } else if (strcmp(cmd, "TASK") == 0) {
            /* 解析 TASK id type producer value：必须在 CONFIG 之后 */
            if (!seen_config) {
                fprintf(stderr, "Error: TASK before CONFIG at line %zu\n", line_no);
                parse_err = 1;
                break;
            }
            if (ntok != 5) {
                fprintf(stderr, "Error: invalid TASK format at line %zu\n", line_no);
                parse_err = 1;
                break;
            }
            if (cfg->task_count >= MAX_TASKS) {
                fprintf(stderr, "Error: too many TASK entries (max %d)\n", MAX_TASKS);
                parse_err = 1;
                break;
            }

            /* 任务 ID 必须为 32 位正整数且全局不重复（跨 A/B 两类唯一） */
            int id = 0;
            if (parse_strict_int(tokens[1], 1, INT_MAX, &id) != 0) {
                fprintf(stderr, "Error: invalid TASK id at line %zu\n", line_no);
                parse_err = 1;
                break;
            }
            for (int i = 0; i < cfg->task_count; i++) {
                if (cfg->tasks[i].id == id) {
                    fprintf(stderr, "Error: duplicate TASK id %d at line %zu\n", id, line_no);
                    parse_err = 1;
                    break;
                }
            }
            if (parse_err) {
                break;
            }

            TaskType ttype;
            int max_prod = 0;
            if (strcmp(tokens[2], "A") == 0) {
                ttype = TASK_TYPE_A;
                max_prod = cfg->pa;
            } else if (strcmp(tokens[2], "B") == 0) {
                ttype = TASK_TYPE_B;
                max_prod = cfg->pb;
            } else {
                fprintf(stderr, "Error: invalid TASK type '%s' at line %zu\n",
                        tokens[2], line_no);
                parse_err = 1;
                break;
            }

            int producer = 0;
            int value = 0;
            if (parse_strict_int(tokens[3], 1, max_prod, &producer) != 0 ||
                parse_strict_int(tokens[4], MIN_TASK_VALUE, MAX_TASK_VALUE, &value) != 0) {
                fprintf(stderr, "Error: TASK producer/value out of range at line %zu\n",
                        line_no);
                parse_err = 1;
                break;
            }

            Task *t = &cfg->tasks[cfg->task_count++];
            t->id = id;
            t->type = ttype;
            t->producer_idx = producer;
            t->value = value;
        } else {
            fprintf(stderr, "Error: unknown directive '%s' at line %zu\n", cmd, line_no);
            parse_err = 1;
            break;
        }
    }

    /* 区分正常到达 EOF 与底层读错误 */
    if (!parse_err && ferror(fp)) {
        fprintf(stderr, "Error: failed reading input file '%s'\n",
                display_path ? display_path : "<stream>");
        parse_err = 1;
    }

    free(line);

    if (parse_err) {
        return -1;
    }
    if (!seen_config) {
        fprintf(stderr, "Error: missing CONFIG record\n");
        return -1;
    }
    return 0;
}

/**
 * @brief 按路径打开输入文件并调用 parse_input_stream() 完成解析。
 */
int parse_input_file(const char *path, SystemConfig *cfg) {
    if (path == NULL || cfg == NULL) {
        return -1;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        fprintf(stderr, "Error: cannot open input file '%s': %s\n",
                path, strerror(errno));
        return -1;
    }
    int rc = parse_input_stream(fp, path, cfg);
    fclose(fp);
    return rc;
}

/**
 * @brief 将逻辑角色与编号格式化为规范标识名（PAi / PBi / CAi / CBi）。
 */
void format_actor_name(ActorRole role, int idx, char *buf, size_t buf_size) {
    const char *prefix = "";
    switch (role) {
        case ROLE_PA: prefix = "PA"; break;
        case ROLE_PB: prefix = "PB"; break;
        case ROLE_CA: prefix = "CA"; break;
        case ROLE_CB: prefix = "CB"; break;
    }
    snprintf(buf, buf_size, "%s%d", prefix, idx);
}

/**
 * @brief 将任务类型枚举转为单字符表示（'A' 或 'B'）。
 */
char task_type_char(TaskType type) {
    return (type == TASK_TYPE_A) ? 'A' : 'B';
}
