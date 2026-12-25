#include <sys/resource.h>
#include <time.h>
#include "procshell.h"

RunStats runStats = {0, 0, 0, 0, 0};

/* "SIGINT" for 2, etc. - used by trace output */
static const char *signalName(int sig)
{
  switch (sig)
  {
  case SIGINT: return "SIGINT (Ctrl+C)";
  case SIGTERM: return "SIGTERM";
  case SIGKILL: return "SIGKILL";
  case SIGSEGV: return "SIGSEGV (segmentation fault)";
  case SIGPIPE: return "SIGPIPE (broken pipe)";
  case SIGABRT: return "SIGABRT";
  case SIGQUIT: return "SIGQUIT";
  default: return "signal";
  }
}

static double timevalSeconds(struct timeval tv)
{
  return tv.tv_sec + tv.tv_usec / 1e6;
}

/* ru_maxrss is in kilobytes on Linux but in bytes on macOS */
static double maxrssMegabytes(long maxrss)
{
#ifdef __APPLE__
  return maxrss / (1024.0 * 1024.0);
#else
  return maxrss / 1024.0;
#endif
}

/*
 * Runs every pipeline of a command, honouring && and ||.
 * Like bash, a pipeline whose condition fails is SKIPPED (not the whole chain):
 *   false && echo a || echo b   ->  prints b
 *   true  || echo a && echo c   ->  prints c
 * Returns the status of the last pipeline that ran.
 */
int executeAllPipelines(Command *command, char ***env, char *initialDirectory, int *laststatus)
{
  int last = 0;
  for (size_t i = 0; i < command->pipelines->size; i++)
  {
    if (i > 0)
    {
      int sep = command->pipelines->data[i - 1]->separator;
      if ((sep == AND && last != 0) || (sep == OR && last == 0))
        continue; // skip this pipeline, keep the previous status
    }

    last = executePipeline(command->pipelines->data[i], env, initialDirectory, command->isBackground);
    lastExitStatus = last;    // so that  false || echo $?  prints 1
    if (STOPS_THE_LINE(last)) // Ctrl+C or Ctrl+Z stops the rest of the chain
      break;
  }

  *laststatus = last;
  return last;
}

/* Adds a word to a job description, without the backslashes of the raw form. */
static void appendWord(Token *text, const Token *word)
{
  if (text->len > 0)
    insertInTokenChar(text, ' ');
  for (int i = 0; i < word->len; i++)
  {
    if (word->token[i] == '\\' && !word->isOperator && word->token[i + 1])
      i++;
    insertInTokenChar(text, word->token[i]);
  }
}

static void appendPipeline(Token *text, const Pipeline *pipeline)
{
  for (size_t i = 0; i < pipeline->components->size; i++)
  {
    if (i > 0)
      insertInTokenStr(text, " |");
    VectorToken *tokens = pipeline->components->data[i]->tokens;
    for (size_t j = 0; j < tokens->size; j++)
      appendWord(text, tokens->data[j]);
  }
}

/* The command as text, for the job list. Free with freeToken(). */
static Token *describePipeline(const Pipeline *pipeline)
{
  Token *text = createToken(NULL, 0, false, 32);
  if (text)
    appendPipeline(text, pipeline);
  return text;
}

static Token *describeCommand(const Command *command)
{
  Token *text = createToken(NULL, 0, false, 32);
  for (size_t i = 0; text && i < command->pipelines->size; i++)
  {
    appendPipeline(text, command->pipelines->data[i]);
    if (i + 1 < command->pipelines->size)
      insertInTokenStr(text, command->pipelines->data[i]->separator == AND ? " &&" : " ||");
  }
  if (text)
    insertInTokenStr(text, " &");
  return text;
}

int executeCommand(Command *command, char ***env, char *initialDirectory)
{
  int laststatus = 0;
  if (command->isBackground)
  {
    // the child must be in the job table before the SIGCHLD handler can hear about it
    sigset_t chldMask, prevMask;
    sigemptyset(&chldMask);
    sigaddset(&chldMask, SIGCHLD);
    sigprocmask(SIG_BLOCK, &chldMask, &prevMask);

    fflush(stdout);
    pid_t backgroundShell = fork();
    if (backgroundShell == -1)
    {
      perror("fork");
      sigprocmask(SIG_SETMASK, &prevMask, NULL);
      return STATUS_FAILURE;
    }

    if (backgroundShell == 0) // child process
    {
      setpgid(0, 0);

      // reset the signals for the child terminal
      signal(SIGCHLD, SIG_DFL);
      signal(SIGINT, SIG_DFL);
      signal(SIGTSTP, SIG_DFL); // so Ctrl+Z works after "fg"
      sigprocmask(SIG_SETMASK, &prevMask, NULL);

      // executes all the pipelines
      executeAllPipelines(command, env, initialDirectory, &laststatus);

      fflush(stdout);
      _exit(laststatus);
    }
    else
    {
      // make the background shell it's own process group
      setpgid(backgroundShell, backgroundShell);
      traceLog("fork", "background job: child %d in its own process group %d (shell does not wait)", backgroundShell, backgroundShell);

      Token *text = describeCommand(command);
      int job = addJob(backgroundShell, &backgroundShell, 1, text ? text->token : NULL, -1);
      freeToken(text);
      if (job != -1)
        printf("[%d] %d\n", job, backgroundShell);
      fflush(stdout);
      sigprocmask(SIG_SETMASK, &prevMask, NULL);
      return 0;
    }
  }

  // foreground process
  return executeAllPipelines(command, env, initialDirectory, &laststatus);
}

/* Give the terminal back to the shell and restore raw mode (foreground only). */
static void reclaimTerminal(bool isBackground)
{
  if (isBackground) // a background job never owns the terminal
    return;
  tcsetpgrp(STDIN_FILENO, getpgrp());
  enableRawMode();
}

/* Exit status of the last builtin that ran inside the shell (fg returns the status of its job). */
static int builtinStatus = 0;

int executePipeline(Pipeline *pipeline, char ***env, char *initialDirectory, bool isBackground)
{
  int pipelineComponentCount = pipeline->components->size;
  if (pipelineComponentCount == 0)
    return 0;

  int pipeCount = pipelineComponentCount - 1;
  int fds[pipeCount > 0 ? pipeCount : 1][2];
  int pids[pipelineComponentCount];
  for (int i = 0; i < pipelineComponentCount; i++)
    pids[i] = -1;

  traceLog("parse", "pipeline with %d command%s%s", pipelineComponentCount, pipelineComponentCount == 1 ? "" : "s",
           isBackground ? " (background)" : "");
  struct timespec startTime;
  clock_gettime(CLOCK_MONOTONIC, &startTime);

  // the job list shows the command as typed, so describe it before expanding it
  Token *jobText = isBackground ? NULL : describePipeline(pipeline);
  for (int i = 0; i < pipelineComponentCount; i++)
  {
    PipelineComponent *pc = pipeline->components->data[i];
    if (expandComponent(pc, *env) == -1)
    {
      freeToken(jobText);
      return STATUS_FAILURE;
    }
    if (pc->tokens->size == 0 || pc->tokens->data[0]->isOperator) // e.g. a line with only an unset $VAR
    {
      freeToken(jobText);
      if (pipelineComponentCount == 1 && pc->tokens->size == 0)
        return 0;
      fprintf(stderr, "procshell: empty command\n");
      return STATUS_FAILURE;
    }
  }

  // builtins that change shell state (cd, export, ...) and ai can't be part of a pipe
  PipelineComponent *first = pipeline->components->data[0];
  char *firstCommand = first->tokens->data[0]->token;
  if ((isBuiltin(firstCommand) || strcmp(firstCommand, "ai") == 0) && pipelineComponentCount > 1)
  {
    if (strcmp(firstCommand, "timeit") == 0)
      fprintf(stderr, "timeit: put a pipeline in quotes, e.g. timeit \"ls | wc -l\"\n");
    else
      fprintf(stderr, "%s: cannot be used in a pipeline\n", firstCommand);
    freeToken(jobText);
    return STATUS_FAILURE;
  }

  /*
   * Block SIGCHLD while we start and wait for this pipeline.
   * Otherwise the SIGCHLD handler could reap one of our children first,
   * and waitpid() below would lose its exit status.
   */
  sigset_t chldMask, prevMask;
  sigemptyset(&chldMask);
  sigaddset(&chldMask, SIGCHLD);
  sigprocmask(SIG_BLOCK, &chldMask, &prevMask);

  // set up pipes for IPC
  for (int i = 0; i < pipeCount; i++)
  {
    if (pipe(fds[i]) == -1)
    {
      perror("pipe");
      closePipes(fds, i);
      freeToken(jobText);
      sigprocmask(SIG_SETMASK, &prevMask, NULL);
      return STATUS_FAILURE;
    }
    traceLog("pipe", "pipe %d created: read end fd %d, write end fd %d", i + 1, fds[i][0], fds[i][1]);
  }

  // A background job already has its own process group (its subshell): every process of the job
  // joins it, so one signal to that group (signal -g <pgid> stop) reaches the whole job.
  builtinStatus = 0;
  int processGroup = isBackground ? (int)getpgrp() : INT_MIN;
  for (int i = 0; i < pipelineComponentCount; i++)
  {
    int status = executePipelineComponent(pipeline->components->data[i], env, fds, pipeCount, i, pids, initialDirectory, &processGroup, isBackground);
    if (i == 0 && !isBackground && processGroup != INT_MIN)
    {
      tcsetpgrp(STDIN_FILENO, processGroup); // the job's process group gets the terminal
      traceLog("terminal", "terminal given to process group %d (Ctrl+C now goes to it, not the shell)", processGroup);
    }

    if (status == -1)
    {
      // starting this pipeline failed: close pipes, kill and reap what already started
      closePipes(fds, pipeCount);
      killPids(0, i, pids);
      for (int j = 0; j < i; j++)
        if (pids[j] > 0)
          while (waitpid(pids[j], NULL, 0) == -1 && errno == EINTR)
            ;
      reclaimTerminal(isBackground);
      freeToken(jobText);
      sigprocmask(SIG_SETMASK, &prevMask, NULL);
      return builtinStatus > 0 ? builtinStatus : STATUS_FAILURE;
    }
  }

  // close parent pipes
  closePipes(fds, pipeCount);

  int lastStatus = 0;
  int waitedChildren = 0;
  double userSeconds = 0, systemSeconds = 0, peakMemoryMB = 0;
  // wait for child processes - the pipeline's status is the last command's status
  for (int j = 0; j < pipelineComponentCount; ++j)
  {
    if (pids[j] == -1)
      continue;

    pid_t w;
    int s;
    struct rusage usage;
    // wait4 = waitpid + the child's CPU time and memory usage
    while ((w = wait4(pids[j], &s, isBackground ? 0 : WUNTRACED, &usage)) == -1 && errno == EINTR)
      ;
    if (w == pids[j])
    {
      const char *name = pipeline->components->data[j]->tokens->data[0]->token;
      if (WIFSTOPPED(s)) // Ctrl+Z: the processes still alive become a stopped job
      {
        write(STDOUT_FILENO, "\n", 1);
        traceLog("signal", "child %d (%s) was stopped by signal %d - use fg or bg to continue it", w, name, WSTOPSIG(s));
        addJob(processGroup, &pids[j], pipelineComponentCount - j, jobText ? jobText->token : NULL, 0);
        lastStatus = STATUS_STOPPED;
        break;
      }
      waitedChildren++;
      userSeconds += timevalSeconds(usage.ru_utime);
      systemSeconds += timevalSeconds(usage.ru_stime);
      peakMemoryMB = MAX(peakMemoryMB, maxrssMegabytes(usage.ru_maxrss));

      if (WIFEXITED(s))
      {
        lastStatus = WEXITSTATUS(s);
        traceLog("wait", "child %d (%s) exited with status %d - reaped, no zombie left", w, name, lastStatus);
      }
      else if (WIFSIGNALED(s))
      {
        lastStatus = STATUS_SIGNAL_BASE + WTERMSIG(s);
        write(STDOUT_FILENO, "\n", 1);
        traceLog("signal", "child %d (%s) was killed by %s", w, name, signalName(WTERMSIG(s)));
      }
    }
  }

  freeToken(jobText);
  reclaimTerminal(isBackground);
  if (!isBackground && processGroup != INT_MIN)
    traceLog("terminal", "terminal returned to the shell (process group %d)", (int)getpgrp());

  if (waitedChildren > 0)
  {
    struct timespec endTime;
    clock_gettime(CLOCK_MONOTONIC, &endTime);
    double realSeconds = (endTime.tv_sec - startTime.tv_sec) + (endTime.tv_nsec - startTime.tv_nsec) / 1e9;
    traceLog("stats", "real %.3fs | user CPU %.3fs | system CPU %.3fs | peak memory %.1f MB",
             realSeconds, userSeconds, systemSeconds, peakMemoryMB);

    // running totals, read by the timeit command
    runStats.realSeconds += realSeconds;
    runStats.userSeconds += userSeconds;
    runStats.systemSeconds += systemSeconds;
    runStats.peakMemoryMB = MAX(runStats.peakMemoryMB, peakMemoryMB);
    runStats.processes += waitedChildren;
  }
  sigprocmask(SIG_SETMASK, &prevMask, NULL);
  return lastStatus;
}

/* One dup2() to make in the child: source becomes target. */
typedef struct
{
  int target;
  int source;
  bool opened; // source is a file we opened, so we also close it
} Redirection;

static void closeRedirections(Redirection *redirections, int count)
{
  for (int i = 0; i < count; i++)
    if (redirections[i].opened)
      close(redirections[i].source);
}

/*
 * Copies the words of a command into args and opens the files of its redirections.
 * *count is always the number of valid entries, so the caller can close them.
 */
static int openRedirections(PipelineComponent *pc, char **args, Redirection *redirections, int *count)
{
  Token **tokens = pc->tokens->data;
  int argCount = 0;
  args[0] = NULL;
  for (size_t i = 0; i < pc->tokens->size; i++)
  {
    if (!tokens[i]->isOperator)
    {
      args[argCount++] = tokens[i]->token;
      args[argCount] = NULL;
      continue;
    }

    const char *op = tokens[i]->token;
    if (!isFileRedirect(tokens[i])) // 2>&1 or >&2
    {
      bool errorToOutput = strcmp(op, "2>&1") == 0;
      redirections[(*count)++] = errorToOutput ? (Redirection){STDERR_FILENO, STDOUT_FILENO, false}
                                               : (Redirection){STDOUT_FILENO, STDERR_FILENO, false};
      traceLog("redirect", "%s", errorToOutput ? "stderr (fd 2) will go wherever stdout (fd 1) goes"
                                               : "stdout (fd 1) will go wherever stderr (fd 2) goes");
      continue;
    }

    const char *file = tokens[++i]->token;
    bool append = strstr(op, ">>") != NULL;
    int target = op[0] == '<' ? STDIN_FILENO : op[0] == '2' ? STDERR_FILENO : STDOUT_FILENO;
    int flags = target == STDIN_FILENO ? O_RDONLY : O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);
    int fd = open(file, flags | O_CLOEXEC, 0666);
    if (fd == -1)
    {
      perror(file);
      return -1;
    }
    redirections[(*count)++] = (Redirection){target, fd, true};
    traceLog("redirect", "opened %s as fd %d%s -> will become %s (fd %d)", file, fd,
             target == STDIN_FILENO ? "" : append ? " (append)" : " (overwrite)",
             target == STDIN_FILENO ? "stdin" : target == STDOUT_FILENO ? "stdout" : "stderr", target);
  }
  return 0;
}

/* "history -c" changes the shell's own list, so it can't run in a child like plain "history" */
static bool isHistoryClear(char **args)
{
  return strcmp(args[0], "history") == 0 && args[1] && strcmp(args[1], "-c") == 0;
}

int executePipelineComponent(PipelineComponent *pc, char ***env, int fds[][2], int pipeCount, int i, int pids[], char *initialDirectory, int *processGroup, bool isBackground)
{
  int commandCount = pipeCount + 1;
  int parentRetValue = 0;
  fflush(stdout);

  // split the tokens into the arguments for execve and the redirections
  char **args = malloc(sizeof(char *) * (pc->tokens->size + 1));
  Redirection *redirections = malloc(sizeof(Redirection) * (pc->tokens->size + 1));
  int redirectionCount = 0;
  if (!args || !redirections)
  {
    parentRetValue = -1;
    goto cleanUp;
  }
  if (openRedirections(pc, args, redirections, &redirectionCount) == -1)
  {
    parentRetValue = -1;
    goto cleanUp;
  }

  // if it's the only builtin then execute it. no need to fork
  if (i == 0 && (isBuiltin(args[0]) || (pipeCount == 0 && isHistoryClear(args))))
  {
    traceLog("builtin", "'%s' runs inside the shell itself - no fork, because it changes the shell's own state", args[0]);
    int savedOutput = -1, savedError = -1;
    if (redirectionCount > 0) // no child to redirect, so redirect the shell itself for a moment
    {
      savedOutput = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 10);
      savedError = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 10);
      for (int k = 0; k < redirectionCount; k++)
        if (redirections[k].target != STDIN_FILENO) // stdin stays the terminal
          dup2(redirections[k].source, redirections[k].target);
    }
    int status = handleBuiltin(args, env, initialDirectory);
    fflush(stdout);
    if (savedOutput != -1)
    {
      dup2(savedOutput, STDOUT_FILENO);
      close(savedOutput);
    }
    if (savedError != -1)
    {
      dup2(savedError, STDERR_FILENO);
      close(savedError);
    }
    builtinStatus = status;
    parentRetValue = status == 0 ? 0 : -1;
    goto cleanUp;
  }

  pid_t pid = fork();
  if (pid == -1)
  {
    perror("fork");
    parentRetValue = -1;
    goto cleanUp;
  }
  else if (pid == 0)
  {
    if (*processGroup == INT_MIN) // first process in the pipeline
      setpgid(0, 0);
    else
      setpgid(0, *processGroup); // following processes added to previous group

    if (!isBackground) // background processes won't have access to terminal
    {
      if (i == 0) // the parent does this too: whoever runs first wins, so there is no race
        tcsetpgrp(STDIN_FILENO, getpgrp());
      disableRawMode();
    }
    signal(SIGINT, SIG_DFL);
    signal(SIGTSTP, SIG_DFL); // Ctrl+Z pauses the job
    signal(SIGTTOU, SIG_DFL);

    // connect the pipes first, then the redirections in the order they were typed:
    // an explicit redirect wins over the pipe, and  2>&1 | grep  sends errors into the pipe
    bool connected = true;
    if (i != 0 && dup2(fds[i - 1][0], STDIN_FILENO) == -1)
      connected = false;
    if (i != commandCount - 1 && dup2(fds[i][1], STDOUT_FILENO) == -1)
      connected = false;
    for (int k = 0; k < redirectionCount; k++)
      if (dup2(redirections[k].source, redirections[k].target) == -1)
        connected = false;

    // the originals are not needed any more, they are already duped above
    closePipes(fds, pipeCount);
    closeRedirections(redirections, redirectionCount);
    if (!connected)
    {
      perror("dup2");
      _exit(STATUS_FAILURE);
    }

    // handle builtins
    if (isBuiltin(args[0]))
    {
      int status = handleBuiltin(args, env, initialDirectory);
      fflush(stdout);
      _exit(status == 0 ? 0 : STATUS_FAILURE);
    }

    // handle my implemented builtins
    if (isMyImplementedBuiltin(args[0]))
    {
      traceLog("builtin", "child %d runs Procshell's own '%s' (our C code, no exec)", (int)getpid(), args[0]);
      int status = handleMyImplementedBuiltin(args, env, initialDirectory);
      fflush(stdout);
      _exit(status == 0 ? 0 : STATUS_FAILURE);
    }

    // external program: a name with '/' is a path (./a.out, /bin/ls, ../x), otherwise search PATH
    char *path = NULL;
    if (myStrchr(args[0], '/'))
    {
      if (access(args[0], X_OK) == 0)
        path = myStrdup(args[0]);
    }
    else
    {
      path = getFullPathOfWhich(args[0], *env);
    }

    if (!path) // command not found
    {
      fprintf(stderr, "%s: command not found\n", args[0]);
      _exit(127); // command not found code
    }

    traceLog("exec", "child %d replaces itself with %s", (int)getpid(), path);
    // the new program must start with a normal signal mask
    sigprocmask(SIG_SETMASK, &shellOrigMask, NULL);
    execve(path, args, *env); // if it returns then that's an error
    perror(args[0]);

    _exit(126); // command found but couldn't execute
  }
  else // parent
  {
    // from the parent side also set up the process group to avoid race condition
    if (*processGroup == INT_MIN)
    {
      setpgid(pid, pid);
      *processGroup = pid;
    }
    else
    {
      setpgid(pid, *processGroup);
    }
    // give the parent the process id of the child
    pids[i] = pid;
    traceLog("fork", "child %d created for '%s' -> process group %d", pid, args[0], *processGroup);
  }

cleanUp:
  closeRedirections(redirections, redirectionCount);
  free(redirections);
  free(args);
  return parentRetValue;
}
