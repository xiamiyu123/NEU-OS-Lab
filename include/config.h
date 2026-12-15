#ifndef NEU_OS_LAB_CONFIG_H
#define NEU_OS_LAB_CONFIG_H

#include <stddef.h>
#include <stdio.h>

#define MIN_K 2
#define MAX_K 32
#define MIN_ACTORS 1
#define MAX_ACTORS 8
#define MAX_DELAY_MS 3000
#define MIN_TASK_VALUE (-1000)
#define MAX_TASK_VALUE 1000
#define MAX_TASKS 100

typedef enum {
    TASK_TYPE_A = 0,
    TASK_TYPE_B = 1
} TaskType;

typedef enum {
    ROLE_PA = 0,
    ROLE_PB = 1,
    ROLE_CA = 2,
    ROLE_CB = 3
} ActorRole;

typedef struct {
    int start_delay_ms;
    int work_delay_ms;
} ActorDelay;

typedef struct {
    int id;
    TaskType type;
    int producer_idx; /* 1-based index within PA or PB */
    int value;
} Task;

typedef struct {
    int k;
    int pa;
    int pb;
    int ca;
    int cb;

    /* Indexed by [role][1..MAX_ACTORS] */
    ActorDelay delays[4][MAX_ACTORS + 1];

    Task tasks[MAX_TASKS];
    int task_count;
} SystemConfig;

/* Parse input from an already-opened FILE stream into cfg. Returns 0 on success, -1 on error. */
int parse_input_stream(FILE *fp, const char *display_path, SystemConfig *cfg);

/* Parse input file into cfg. Returns 0 on success, -1 on error. */
int parse_input_file(const char *path, SystemConfig *cfg);

/* Format actor name such as "PA1", "CB2" into buf. */
void format_actor_name(ActorRole role, int idx, char *buf, size_t buf_size);

/* Return 'A' or 'B' for a TaskType. */
char task_type_char(TaskType type);

#endif /* NEU_OS_LAB_CONFIG_H */
