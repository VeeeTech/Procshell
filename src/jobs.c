/*
 * ProcShell job control.
 *
 *   Ctrl+Z  -> the terminal sends SIGTSTP to the foreground process group;
 *              wait4(WUNTRACED) in executor.c notices and calls addJob()
 *   fg      -> tcsetpgrp() + kill(-pgid, SIGCONT) + wait
 *   bg      -> kill(-pgid, SIGCONT) without giving the job the terminal
 *   jobs    -> prints the table that the SIGCHLD handler keeps up to date
 */

#include "procshell.h"

#define MAX_JOBS 64

typedef enum
{
  PROCESS_RUNNING,
  PROCESS_STOPPED,
  PROCESS_DONE
} ProcessState;

typedef struct
{
  int id; // 0 = free slot
  pid_t pgid;
  int count;
  pid_t *pids;
  volatile sig_atomic_t *states;
  volatile sig_atomic_t lastStatus; // wait status of the last process: the job's own status
  volatile sig_atomic_t changed;    // the user has not been told about the new state yet
  int order;                        // higher = used more recently (the "+" job)
  char *text;
  bool hasModes;
  struct termios modes; // terminal settings the job had when it was stopped (e.g. vim)
} Job;

static Job jobs[MAX_JOBS];
static volatile sig_atomic_t noticePending = 0;
static int orderCounter = 0;
static pid_t mainShellPid = 0;

extern struct termios orig_termios;

void initJobs(void) { mainShellPid = getpid(); }

bool inMainShell(void) { return getpid() == mainShellPid; }

static void blockChild(sigset_t *previous)
{
  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGCHLD);
  sigprocmask(SIG_BLOCK, &mask, previous);
}

static ProcessState jobState(const Job *job)
{
  bool alive = false;
  for (int i = 0; i < job->count; i++)
  {
    if (job->states[i] == PROCESS_STOPPED)
      return PROCESS_STOPPED;
    if (job->states[i] == PROCESS_RUNNING)
      alive = true;
  }
  return alive ? PROCESS_RUNNING : PROCESS_DONE;
}

static void removeJob(Job *job)
{
  free(job->pids);
  free((void *)job->states);
  free(job->text);
  memset(job, 0, sizeof(*job));
}

int addJob(pid_t pgid, const pid_t *pids, int count, const char *text, int stoppedIndex)
{
  Job *job = NULL;
  int id = 1;
  for (int i = 0; i < MAX_JOBS; i++)
  {
    if (jobs[i].id == 0)
      job = job ? job : &jobs[i];
    else
      id = MAX(id, jobs[i].id + 1);
  }
  pid_t *pidCopy = malloc(sizeof(pid_t) * count);
  volatile sig_atomic_t *states = malloc(sizeof(sig_atomic_t) * count);
  char *textCopy = strdup(text ? text : "?");
  if (!job || !pidCopy || !states || !textCopy)
  {
    fprintf(stderr, "procshell: could not track job (process group %d)\n", (int)pgid);
    free(pidCopy);
    free((void *)states);
    free(textCopy);
    return -1;
  }

  for (int i = 0; i < count; i++)
  {
    pidCopy[i] = pids[i];
    states[i] = i == stoppedIndex ? PROCESS_STOPPED : PROCESS_RUNNING;
  }
  job->pgid = pgid;
  job->count = count;
  job->pids = pidCopy;
  job->states = states;
  job->text = textCopy;
  job->order = ++orderCounter;
  job->id = id;
  if (stoppedIndex >= 0)
  {
    job->changed = 1;
    noticePending = 1;
    job->hasModes = tcgetattr(STDIN_FILENO, &job->modes) == 0;
  }
  return id;
}

static void recordProcess(Job *job, int index, int status)
{
  ProcessState before = jobState(job);
  if (WIFSTOPPED(status))
    job->states[index] = PROCESS_STOPPED;
  else if (WIFCONTINUED(status))
    job->states[index] = PROCESS_RUNNING;
  else
  {
    job->states[index] = PROCESS_DONE;
    if (index == job->count - 1)
      job->lastStatus = status;
  }

  ProcessState after = jobState(job);
  if (after != before)
  {
    job->changed = after != PROCESS_RUNNING;
    if (job->changed)
      noticePending = 1;
  }
}

void updateJobProcess(pid_t pid, int status)
{
  for (int i = 0; i < MAX_JOBS; i++)
  {
    if (jobs[i].id == 0)
      continue;
    for (int j = 0; j < jobs[i].count; j++)
    {
      if (jobs[i].pids[j] == pid && jobs[i].states[j] != PROCESS_DONE)
      {
        recordProcess(&jobs[i], j, status);
        return;
      }
    }
  }
}

/* The "+" job: the most recent stopped one, otherwise the most recent one. */
static Job *currentJob(const Job *except)
{
  Job *best = NULL;
  for (int i = 0; i < MAX_JOBS; i++)
  {
    Job *job = &jobs[i];
    if (job->id == 0 || job == except || jobState(job) == PROCESS_DONE)
      continue;
    bool stopped = jobState(job) == PROCESS_STOPPED;
    bool bestStopped = best && jobState(best) == PROCESS_STOPPED;
    if (!best || (stopped && !bestStopped) || (stopped == bestStopped && job->order > best->order))
      best = job;
  }
  return best;
}

static void printJob(const Job *job, bool withPid)
{
  char state[32];
  switch (jobState(job))
  {
  case PROCESS_RUNNING:
    snprintf(state, sizeof(state), "Running");
    break;
  case PROCESS_STOPPED:
    snprintf(state, sizeof(state), "Stopped");
    break;
  default:
    if (WIFSIGNALED(job->lastStatus))
      snprintf(state, sizeof(state), "Killed (signal %d)", WTERMSIG(job->lastStatus));
    else if (WEXITSTATUS(job->lastStatus) != 0)
      snprintf(state, sizeof(state), "Exit %d", WEXITSTATUS(job->lastStatus));
    else
      snprintf(state, sizeof(state), "Done");
  }

  const Job *current = currentJob(NULL);
  char mark = job == current ? '+' : (current && job == currentJob(current)) ? '-' : ' ';
  if (withPid)
    printf("[%d]%c  %-8d %-20s %s\n", job->id, mark, (int)job->pgid, state, job->text);
  else
    printf("[%d]%c  %-20s %s\n", job->id, mark, state, job->text);
}

/* Next job in number order after the given id, or NULL. */
static Job *nextJob(int afterId)
{
  Job *next = NULL;
  for (int i = 0; i < MAX_JOBS; i++)
    if (jobs[i].id > afterId && (!next || jobs[i].id < next->id))
      next = &jobs[i];
  return next;
}

bool jobsNeedNotice(void) { return noticePending != 0; }

void notifyJobs(void)
{
  sigset_t previous;
  blockChild(&previous);
  noticePending = 0;
  int id = 0;
  for (Job *job = nextJob(0); job; job = nextJob(id))
  {
    id = job->id;
    if (job->changed)
      printJob(job, false);
    job->changed = 0;
    if (jobState(job) == PROCESS_DONE)
      removeJob(job);
  }
  fflush(stdout);
  sigprocmask(SIG_SETMASK, &previous, NULL);
}

bool hasStoppedJobs(void)
{
  sigset_t previous;
  blockChild(&previous);
  bool found = false;
  for (int i = 0; i < MAX_JOBS; i++)
    if (jobs[i].id != 0 && jobState(&jobs[i]) == PROCESS_STOPPED)
      found = true;
  sigprocmask(SIG_SETMASK, &previous, NULL);
  return found;
}

int commandJobs(char **args)
{
  (void)args;
  int id = 0;
  for (Job *job = nextJob(0); job; job = nextJob(id))
  {
    id = job->id;
    printJob(job, true);
  }
  return 0;
}

/* Finds the job named by "%2", "2" or nothing (the current job); prints an error if there is none. */
static Job *findJob(const char *command, const char *text)
{
  if (!inMainShell())
  {
    fprintf(stderr, "%s: no job control in a child process\n", command);
    return NULL;
  }
  if (!text)
  {
    Job *job = currentJob(NULL);
    if (!job)
      fprintf(stderr, "%s: no current job\n", command);
    return job;
  }

  char *end;
  const char *digits = text[0] == '%' ? text + 1 : text;
  long id = strtol(digits, &end, 10);
  if (*digits && *end == '\0' && id > 0)
    for (int i = 0; i < MAX_JOBS; i++)
      if (jobs[i].id == id && jobState(&jobs[i]) != PROCESS_DONE)
        return &jobs[i];
  fprintf(stderr, "%s: %s: no such job (see: jobs)\n", command, text);
  return NULL;
}

static int continueJob(Job *job)
{
  for (int i = 0; i < job->count; i++)
    if (job->states[i] == PROCESS_STOPPED)
      job->states[i] = PROCESS_RUNNING;
  job->changed = 0;
  job->order = ++orderCounter;
  return kill(-job->pgid, SIGCONT);
}

int commandFg(char **args)
{
  sigset_t previous;
  blockChild(&previous); // we wait for the job ourselves, the handler must not reap it
  int result = STATUS_FAILURE;

  Job *job = findJob("fg", args[1]);
  if (!job)
    goto done;

  printf("%s\n", job->text);
  fflush(stdout);

  tcsetattr(STDIN_FILENO, TCSADRAIN, job->hasModes ? &job->modes : &orig_termios);
  tcsetpgrp(STDIN_FILENO, job->pgid);
  traceLog("terminal", "terminal given to process group %d", (int)job->pgid);
  if (continueJob(job) == -1)
  {
    perror("fg");
    goto done;
  }
  traceLog("signal", "SIGCONT sent to process group %d", (int)job->pgid);

  for (int i = 0; i < job->count; i++)
  {
    if (job->states[i] == PROCESS_DONE)
      continue;
    int status;
    pid_t waited;
    while ((waited = waitpid(job->pids[i], &status, WUNTRACED)) == -1 && errno == EINTR)
      ;
    if (waited == -1)
    {
      job->states[i] = PROCESS_DONE;
      continue;
    }
    recordProcess(job, i, status);
    if (WIFSTOPPED(status)) // Ctrl+Z again: it stays in the table
    {
      job->hasModes = tcgetattr(STDIN_FILENO, &job->modes) == 0;
      job->changed = 1;
      noticePending = 1;
      printf("\n");
      result = STATUS_STOPPED;
      goto done;
    }
  }

  int status = job->lastStatus;
  if (WIFSIGNALED(status))
  {
    printf("\n");
    result = STATUS_SIGNAL_BASE + WTERMSIG(status);
  }
  else
  {
    result = WEXITSTATUS(status);
  }
  removeJob(job);

done:
  fflush(stdout);
  sigprocmask(SIG_SETMASK, &previous, NULL);
  return result; // executePipeline() takes the terminal back
}

int commandBg(char **args)
{
  sigset_t previous;
  blockChild(&previous);
  int result = STATUS_FAILURE;

  Job *job = findJob("bg", args[1]);
  if (job && jobState(job) != PROCESS_STOPPED)
  {
    fprintf(stderr, "bg: job %d is already running\n", job->id);
  }
  else if (job)
  {
    if (continueJob(job) == -1)
      perror("bg");
    else
    {
      traceLog("signal", "SIGCONT sent to process group %d", (int)job->pgid);
      printJob(job, false);
      result = 0;
    }
  }

  fflush(stdout);
  sigprocmask(SIG_SETMASK, &previous, NULL);
  return result;
}
