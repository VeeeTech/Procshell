#include "procshell.h"

extern ForgettingDoublyLinkedList *history;

/* "<data dir>/history<suffix>", or false when there is no data directory */
static bool historyPath(char *path, size_t size, const char *suffix)
{
  return procshellDataDir &&
         snprintf(path, size, "%s/history%s", procshellDataDir, suffix) < (int)size;
}

/* Private file: commands can contain things other users should not read. */
static FILE *openPrivate(const char *path, int flags)
{
  int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC | flags, 0600);
  if (fd == -1)
    return NULL;
  FILE *f = fdopen(fd, "w");
  if (!f)
    close(fd);
  return f;
}

/* Rewrites the file with only the commands still in memory (rename makes it atomic). */
static void trimHistoryFile(void)
{
  char path[PATH_MAX], temporary[PATH_MAX];
  if (!historyPath(path, sizeof(path), "") || !historyPath(temporary, sizeof(temporary), ".tmp"))
    return;
  FILE *f = openPrivate(temporary, O_TRUNC);
  if (!f)
    return;
  for (ListNode *node = history->head; node; node = node->next)
    fprintf(f, "%s\n", node->command);
  if (fclose(f) != 0 || rename(temporary, path) == -1)
    unlink(temporary);
}

void loadHistory(void)
{
  char path[PATH_MAX];
  if (!history || !historyPath(path, sizeof(path), ""))
    return;
  FILE *f = fopen(path, "r");
  if (!f)
    return; // first run

  char *line = NULL;
  size_t size = 0;
  ssize_t len;
  int lines = 0;
  while ((len = getline(&line, &size, f)) > 0)
  {
    if (line[len - 1] == '\n')
      line[len - 1] = '\0';
    if (line[0])
      insertInFDLL(history, line);
    lines++;
  }
  free(line);
  fclose(f);

  if (lines > 2 * history->capacity)
    trimHistoryFile();
}

void rememberCommand(char *line)
{
  if (!history || line[0] == ' ' || (history->tail && strcmp(history->tail->command, line) == 0))
    return;
  insertInFDLL(history, line);

  char path[PATH_MAX];
  FILE *f = historyPath(path, sizeof(path), "") ? openPrivate(path, O_APPEND) : NULL;
  if (f)
  {
    fprintf(f, "%s\n", line);
    fclose(f);
  }
}

int clearHistory(void)
{
  while (history->head)
  {
    ListNode *next = history->head->next;
    freeListNode(history->head);
    history->head = next;
  }
  history->tail = NULL;
  history->size = 0;

  char path[PATH_MAX];
  if (historyPath(path, sizeof(path), "") && unlink(path) == -1 && errno != ENOENT)
  {
    perror("history");
    return -1;
  }
  return 0;
}
