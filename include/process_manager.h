#ifndef PROCESS_MANAGER_H
#define PROCESS_MANAGER_H

#include <stddef.h>
#include <sys/types.h>
#include <time.h>

#define PM_MAX_WORKERS   16
#define PM_NAME_LEN      32
#define PM_MAX_RESTARTS  3   /* restart limit per worker                    */
#define PM_RESTART_DELAY 1   /* seconds to wait before a restart attempt    */

typedef enum {
    WS_IDLE,            /* not started yet                                  */
    WS_RUNNING,         /* child process is alive                           */
    WS_RESTART_PENDING, /* died unexpectedly, restart scheduled             */
    WS_EXITED,          /* finished normally (exit code 0), not restarted   */
    WS_FAILED,          /* restart limit reached, given up                  */
    WS_STOPPING,        /* SIGTERM sent during shutdown, waiting for exit   */
    WS_STOPPED          /* reaped during shutdown                           */
} worker_state_t;

/* Static description of a worker, as given on the command line. */
typedef struct {
    char name[PM_NAME_LEN];
    int  lifetime;     /* seconds; 0 = run until signalled              */
    int  exit_code;    /* exit code used when the lifetime ends         */
    int  ignore_term;  /* 1 = worker ignores SIGTERM (SIGKILL test)     */
} worker_spec_t;

/* Run-time state of one supervised worker slot. */
typedef struct {
    worker_spec_t  spec;
    pid_t          pid;        /* current PID, or -1 when not running   */
    worker_state_t state;
    int            restarts;   /* restarts performed so far             */
    time_t         started_at; /* wall-clock time of the last start     */
    time_t         next_start; /* when a pending restart is due         */
} worker_t;

/* Parses "name:lifetime:exit_code[:ignore]". Returns 0 on success. */
int  pm_parse_spec(const char *text, worker_spec_t *out);

/* Stores the worker table and the path of the worker executable. */
int  pm_init(const worker_spec_t *specs, size_t count, const char *worker_path);

/* fork()+exec() every worker. */
void pm_start_all(void);

/* Reaps every terminated child with waitpid(WNOHANG) and decides on restarts. */
void pm_reap_children(void);

/*
 * Arms the SIGALRM timer with setitimer(): first tick after first_sec,
 * then every interval_sec. (0, 0) disarms it. Returns 0 on success.
 */
int  pm_start_timer(unsigned first_sec, unsigned interval_sec);

/* Periodic check (on SIGALRM): reaps, launches due restarts, checks liveness. */
void pm_periodic_check(void);

/* Stops new launches and sends SIGTERM to every running child. */
void pm_begin_shutdown(void);

/* Sends SIGKILL to every child still alive (shutdown timeout expired). */
void pm_kill_remaining(void);

/* Number of children that are still alive (need reaping). */
size_t pm_alive_count(void);

/* Number of workers that are alive or waiting for a restart. */
size_t pm_active_count(void);

/* Read-only access to the worker table (for status reporting). */
const worker_t *pm_workers(size_t *count);

/* Human readable state name. */
const char *pm_state_name(worker_state_t state);

#endif /* PROCESS_MANAGER_H */
