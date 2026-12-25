#ifndef JOBS_H
#define JOBS_H
#include <stdbool.h>
#include <sys/types.h>

/*
 * Job control (src/jobs.c).
 *
 * A job is one process group: a background command ("sleep 10 &") or a
 * foreground pipeline that was paused with Ctrl+Z.
 *
 * The SIGCHLD handler updates the job table, so the shell only touches the
 * table while SIGCHLD is blocked.
 */

/* Remembers the shell's own pid: only that process may use fg / bg. */
void initJobs(void);

/* true in the interactive shell, false in any child forked from it */
bool inMainShell(void);

/*
 * Adds a job and returns its number, or -1 if it could not be stored.
 * stoppedIndex is the index of a process already known to be stopped, or -1.
 * Call it with SIGCHLD blocked.
 */
int addJob(pid_t pgid, const pid_t *pids, int count, const char *text, int stoppedIndex);

/* Records what waitpid() reported about a child. Async-signal-safe. */
void updateJobProcess(pid_t pid, int status);

/* true when a job finished or stopped and the user has not been told yet */
bool jobsNeedNotice(void);

/* Prints those notices and forgets finished jobs. */
void notifyJobs(void);

bool hasStoppedJobs(void);

int commandJobs(char **args); /* jobs          - list background and stopped jobs   */
int commandFg(char **args);   /* fg [%n]       - continue a job in the foreground   */
int commandBg(char **args);   /* bg [%n]       - continue a stopped job in background */

#endif
