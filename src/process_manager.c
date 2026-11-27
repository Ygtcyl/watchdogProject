#include "process_manager.h"
#include "logger.h"
#include "signal_manager.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

static worker_t workers[PM_MAX_WORKERS];
static size_t   n_workers = 0;
static char     worker_path[PATH_MAX];
static int      shutting_down = 0;

/* ------------------------------------------------------------------ */

const char *pm_state_name(worker_state_t state)
{
    switch (state) {
    case WS_IDLE:            return "IDLE";
    case WS_RUNNING:         return "RUNNING";
    case WS_RESTART_PENDING: return "RESTART_PENDING";
    case WS_EXITED:          return "EXITED";
    case WS_FAILED:          return "FAILED";
    case WS_STOPPING:        return "STOPPING";
    case WS_STOPPED:         return "STOPPED";
    }
    return "UNKNOWN";
}

static int parse_nonneg(const char *s, size_t len, int max, int *out)
{
    long v = 0;
    size_t i;

    if (len == 0 || len > 9)
        return -1;
    for (i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        v = v * 10 + (s[i] - '0');
    }
    if (v > max)
        return -1;
    *out = (int)v;
    return 0;
}

int pm_parse_spec(const char *text, worker_spec_t *out)
{
    const char *c1, *c2, *c3, *end;
    size_t name_len, i;

    memset(out, 0, sizeof *out);
    c1 = strchr(text, ':');
    if (c1 == NULL)
        return -1;
    c2 = strchr(c1 + 1, ':');
    if (c2 == NULL)
        return -1;
    c3 = strchr(c2 + 1, ':');
    end = c3 ? c3 : c2 + strlen(c2);

    name_len = (size_t)(c1 - text);
    if (name_len == 0 || name_len >= PM_NAME_LEN)
        return -1;
    for (i = 0; i < name_len; i++)
        if (text[i] == ' ' || text[i] == '\t')
            return -1;
    memcpy(out->name, text, name_len);
    out->name[name_len] = '\0';

    if (parse_nonneg(c1 + 1, (size_t)(c2 - c1 - 1), 1000000, &out->lifetime) < 0)
        return -1;
    if (parse_nonneg(c2 + 1, (size_t)(end - c2 - 1), 255, &out->exit_code) < 0)
        return -1;
    if (c3 != NULL) {
        if (strcmp(c3 + 1, "ignore") != 0)
            return -1;
        out->ignore_term = 1;
    }
    return 0;
}

int pm_init(const worker_spec_t *specs, size_t count, const char *path)
{
    size_t i;

    if (count == 0 || count > PM_MAX_WORKERS)
        return -1;
    if (strlen(path) >= sizeof worker_path)
        return -1;
    strcpy(worker_path, path);

    for (i = 0; i < count; i++) {
        workers[i].spec       = specs[i];
        workers[i].pid        = -1;
        workers[i].state      = WS_IDLE;
        workers[i].restarts   = 0;
        workers[i].started_at = 0;
        workers[i].next_start = 0;
    }
    n_workers = count;
    shutting_down = 0;
    return 0;
}

const worker_t *pm_workers(size_t *count)
{
    *count = n_workers;
    return workers;
}

/* ------------------------------------------------------------------ */
/* Starting and restarting                                             */

static void schedule_restart(worker_t *w);

/* Runs in the child: never returns. */
static void exec_worker(worker_t *w)
{
    char lifetime[16], code[16];
    char ignore_opt[] = "--ignore-term";
    char *argv[6];
    int argc = 0;

    sm_child_reset();         /* default dispositions + original mask     */
    (void)setpgid(0, 0);      /* own process group: terminal Ctrl+C only  */
                              /* reaches the watchdog, which then decides */

    snprintf(lifetime, sizeof lifetime, "%d", w->spec.lifetime);
    snprintf(code, sizeof code, "%d", w->spec.exit_code);
    argv[argc++] = worker_path;
    argv[argc++] = w->spec.name;
    argv[argc++] = lifetime;
    argv[argc++] = code;
    if (w->spec.ignore_term)
        argv[argc++] = ignore_opt;
    argv[argc] = NULL;

    execv(worker_path, argv);

    /* Only reached when exec failed. */
    {
        char msg[PATH_MAX + 64];
        int len = snprintf(msg, sizeof msg, "worker: exec '%s' failed: %s\n",
                           worker_path, strerror(errno));
        if (len > 0)
            (void)!write(STDERR_FILENO, msg, (size_t)len);
    }
    _exit(127);
}

/* fork()+exec() one worker. Returns 0 on success, -1 if fork failed. */
static int spawn_worker(worker_t *w)
{
    pid_t pid = fork();

    if (pid < 0) {
        log_event("ERROR", "fork() failed for worker %s: %s",
                  w->spec.name, strerror(errno));
        return -1;
    }
    if (pid == 0)
        exec_worker(w);       /* does not return */

    /* Parent: also set the group here to avoid a race with the child.
     * EACCES (child already exec'd) or ESRCH are harmless.            */
    (void)setpgid(pid, pid);

    w->pid        = pid;
    w->state      = WS_RUNNING;
    w->started_at = time(NULL);
    log_event("SPAWN", "worker %s started: pid=%ld (restarts so far %d/%d)",
              w->spec.name, (long)pid, w->restarts, PM_MAX_RESTARTS);
    return 0;
}

void pm_start_all(void)
{
    size_t i;

    for (i = 0; i < n_workers && !shutting_down; i++)
        if (spawn_worker(&workers[i]) < 0)
            schedule_restart(&workers[i]);
}

/* Decide what happens after an unexpected termination. */
static void schedule_restart(worker_t *w)
{
    if (w->restarts >= PM_MAX_RESTARTS) {
        w->state = WS_FAILED;
        log_event("LIMIT", "worker %s reached the restart limit (%d); "
                  "it will not be restarted again",
                  w->spec.name, PM_MAX_RESTARTS);
        return;
    }
    w->state      = WS_RESTART_PENDING;
    w->next_start = time(NULL) + PM_RESTART_DELAY;
    log_event("SCHEDULE", "worker %s will be restarted in %ds (restart %d/%d)",
              w->spec.name, PM_RESTART_DELAY, w->restarts + 1, PM_MAX_RESTARTS);
}

/* Launches every pending restart whose delay has elapsed. */
static void launch_due_restarts(void)
{
    time_t now = time(NULL);
    size_t i;

    if (shutting_down)
        return;
    for (i = 0; i < n_workers; i++) {
        worker_t *w = &workers[i];
        if (w->state != WS_RESTART_PENDING || now < w->next_start)
            continue;
        w->restarts++;
        log_event("RESTART", "restarting worker %s (restart %d/%d)",
                  w->spec.name, w->restarts, PM_MAX_RESTARTS);
        if (spawn_worker(w) < 0)
            schedule_restart(w);
    }
}

/* ------------------------------------------------------------------ */
/* Reaping                                                             */

static worker_t *find_by_pid(pid_t pid)
{
    size_t i;
    for (i = 0; i < n_workers; i++)
        if (workers[i].pid == pid)
            return &workers[i];
    return NULL;
}

static void describe_status(int status, char *buf, size_t len)
{
    if (WIFEXITED(status)) {
        snprintf(buf, len, "exited with code %d", WEXITSTATUS(status));
    } else if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        const char *name = strsignal(sig);
        snprintf(buf, len, "killed by signal %d (%s)%s", sig,
                 name ? name : "?",
#ifdef WCOREDUMP
                 WCOREDUMP(status) ? ", core dumped" :
#endif
                 "");
    } else {
        snprintf(buf, len, "changed state (raw status 0x%x)", status);
    }
}

static void handle_termination(worker_t *w, int status)
{
    char how[96];
    long uptime = (long)(time(NULL) - w->started_at);
    pid_t pid = w->pid;

    describe_status(status, how, sizeof how);
    w->pid = -1;

    if (shutting_down) {
        w->state = WS_STOPPED;
        log_event("STOPPED", "worker %s (pid=%ld) %s during shutdown; reaped",
                  w->spec.name, (long)pid, how);
        return;
    }

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        w->state = WS_EXITED;
        log_event("EXIT", "worker %s (pid=%ld) finished normally (%s) after "
                  "%lds; not restarted", w->spec.name, (long)pid, how, uptime);
        return;
    }

    log_event("CRASH", "worker %s (pid=%ld) terminated unexpectedly: %s "
              "after %lds", w->spec.name, (long)pid, how, uptime);
    schedule_restart(w);
}

void pm_reap_children(void)
{
    for (;;) {
        int status;
        pid_t pid = waitpid(-1, &status, WNOHANG);

        if (pid == 0)
            break;                      /* children exist, none finished */
        if (pid < 0) {
            if (errno == EINTR)
                continue;
            if (errno != ECHILD)
                log_event("ERROR", "waitpid() failed: %s", strerror(errno));
            break;                      /* ECHILD: no children at all    */
        }

        {
            worker_t *w = find_by_pid(pid);
            if (w == NULL)
                log_event("WARN", "reaped unknown child pid=%ld", (long)pid);
            else
                handle_termination(w, status);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Periodic check (SIGALRM via setitimer)                              */

int pm_start_timer(unsigned first_sec, unsigned interval_sec)
{
    struct itimerval it;

    it.it_value.tv_sec     = (time_t)first_sec;
    it.it_value.tv_usec    = 0;
    it.it_interval.tv_sec  = (time_t)interval_sec;
    it.it_interval.tv_usec = 0;
    return setitimer(ITIMER_REAL, &it, NULL);
}

void pm_periodic_check(void)
{
    size_t i;

    /* Safety net: reap anything whose SIGCHLD we might have coalesced. */
    pm_reap_children();
    launch_due_restarts();

    /* Liveness check of every child we believe is running. */
    for (i = 0; i < n_workers; i++) {
        worker_t *w = &workers[i];
        if (w->pid > 0 && kill(w->pid, 0) < 0 && errno == ESRCH)
            log_event("WARN", "worker %s (pid=%ld) no longer exists",
                      w->spec.name, (long)w->pid);
    }
}

/* ------------------------------------------------------------------ */
/* Shutdown                                                            */

void pm_begin_shutdown(void)
{
    size_t i;

    shutting_down = 1;
    for (i = 0; i < n_workers; i++) {
        worker_t *w = &workers[i];

        if (w->state == WS_RUNNING && w->pid > 0) {
            if (kill(w->pid, SIGTERM) < 0 && errno != ESRCH)
                log_event("ERROR", "kill(SIGTERM) to %s (pid=%ld) failed: %s",
                          w->spec.name, (long)w->pid, strerror(errno));
            else
                log_event("STOP", "sent SIGTERM to worker %s (pid=%ld)",
                          w->spec.name, (long)w->pid);
            w->state = WS_STOPPING;
        } else if (w->state == WS_RESTART_PENDING || w->state == WS_IDLE) {
            w->state = WS_STOPPED;
            log_event("STOP", "pending start of worker %s cancelled",
                      w->spec.name);
        }
    }
}

void pm_kill_remaining(void)
{
    size_t i;

    for (i = 0; i < n_workers; i++) {
        worker_t *w = &workers[i];
        if (w->pid <= 0)
            continue;
        if (kill(w->pid, SIGKILL) < 0 && errno != ESRCH)
            log_event("ERROR", "kill(SIGKILL) to %s (pid=%ld) failed: %s",
                      w->spec.name, (long)w->pid, strerror(errno));
        else
            log_event("KILL", "worker %s (pid=%ld) did not stop in time; "
                      "sent SIGKILL", w->spec.name, (long)w->pid);
    }
}

size_t pm_alive_count(void)
{
    size_t i, n = 0;
    for (i = 0; i < n_workers; i++)
        if (workers[i].pid > 0)
            n++;
    return n;
}

size_t pm_active_count(void)
{
    size_t i, n = 0;
    for (i = 0; i < n_workers; i++)
        if (workers[i].pid > 0 || workers[i].state == WS_RESTART_PENDING)
            n++;
    return n;
}
