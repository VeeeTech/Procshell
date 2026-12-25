#include <dirent.h>
#include <sys/stat.h>
#include "procshell.h"

#define MAX_LISTED 200

typedef struct
{
  char *word;     // the word before the cursor, without quotes and backslashes
  char quote;     // ' or " if the cursor is inside quotes, else 0
  bool isCommand; // the word is the name of a command
  bool foldersOnly;
} Context;

static int addMatch(Completion *result, const char *name, bool folder)
{
  char **grown = realloc(result->names, sizeof(char *) * (result->count + 1));
  if (!grown)
    return -1;
  result->names = grown;
  size_t len = strlen(name) + 2;
  char *copy = malloc(len);
  if (!copy)
    return -1;
  snprintf(copy, len, "%s%s", name, folder ? "/" : "");
  result->names[result->count++] = copy;
  return 0;
}

/* Reads the line up to the cursor and works out what is being completed. */
static int readContext(const char *buffer, size_t cursor, Context *context)
{
  char *word = malloc(cursor + 1);
  char *command = malloc(cursor + 1);
  if (!word || !command)
  {
    free(word);
    free(command);
    return -1;
  }
  command[0] = '\0';
  size_t len = 0;
  char quote = 0;
  bool inWord = false, commandPosition = true, isFile = false;

  for (size_t i = 0; i < cursor; i++)
  {
    char c = buffer[i];
    if (quote)
    {
      if (c == quote)
        quote = 0;
      else if (quote == '"' && c == '\\' && i + 1 < cursor && strchr("$`\"\\", buffer[i + 1]))
        word[len++] = buffer[++i];
      else
        word[len++] = c;
    }
    else if (c == '\\')
    {
      inWord = true;
      if (i + 1 < cursor)
        word[len++] = buffer[++i];
    }
    else if (c == '\'' || c == '"')
    {
      quote = c;
      inWord = true;
    }
    else if (strchr(" \t;|&<>", c))
    {
      if (inWord && isFile)
        isFile = false;
      else if (inWord && commandPosition)
      {
        word[len] = '\0';
        strcpy(command, word);
        commandPosition = false;
      }
      len = 0;
      inWord = false;
      if (strchr(";|&", c))
      {
        commandPosition = true;
        isFile = false;
      }
      else if (c == '<' || c == '>')
        isFile = true;
    }
    else
    {
      word[len++] = c;
      inWord = true;
    }
  }
  word[len] = '\0';
  context->word = word;
  context->quote = quote;
  context->isCommand = commandPosition && !isFile;
  context->foldersOnly = !commandPosition && !isFile &&
                         (strcmp(command, "cd") == 0 || strcmp(command, "goto") == 0);
  free(command);
  return 0;
}

/* Adds the entries of a folder that start with prefix. */
static int matchFolder(Completion *result, const char *folder, const char *prefix,
                       bool programsOnly, bool foldersOnly, bool markFolders)
{
  DIR *dir = opendir(folder);
  if (!dir)
    return 0;
  size_t prefixLen = strlen(prefix);
  int status = 0;
  struct dirent *entry;
  while (status == 0 && (entry = readdir(dir)) != NULL)
  {
    const char *name = entry->d_name;
    if (strncmp(name, prefix, prefixLen) != 0 || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
      continue;
    if (name[0] == '.' && prefix[0] != '.')
      continue;

    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%s", folder, name) >= (int)sizeof(path))
      continue;
    struct stat st;
    bool isFolder = stat(path, &st) == 0 && S_ISDIR(st.st_mode);
    if ((foldersOnly && !isFolder) || (isFolder && !markFolders) ||
        (programsOnly && !isFolder && access(path, X_OK) != 0))
      continue;
    status = addMatch(result, name, isFolder);
  }
  closedir(dir);
  return status;
}

static int matchCommands(Completion *result, const char *prefix)
{
  size_t len = strlen(prefix);
  for (int i = 0; shellCommandNames[i]; i++)
    if (strncmp(shellCommandNames[i], prefix, len) == 0 && addMatch(result, shellCommandNames[i], false) == -1)
      return -1;
  const char *alias;
  for (int i = 0; (alias = aliasNameAt(i)) != NULL; i++)
    if (strncmp(alias, prefix, len) == 0 && addMatch(result, alias, false) == -1)
      return -1;

  char *path = myGetenv("PATH", *shellEnvironment);
  int status = 0;
  for (char *dir = path ? strtok(path, SEP) : NULL; dir && status == 0; dir = strtok(NULL, SEP))
    status = matchFolder(result, dir, prefix, true, false, false);
  free(path);
  return status;
}

static int matchFiles(Completion *result, const Context *context, const char *word)
{
  const char *slash = strrchr(word, '/');
  if (!slash)
    return matchFolder(result, ".", word, context->isCommand, context->foldersOnly, true);

  char folder[PATH_MAX];
  int dirLen = (int)(slash - word) + 1;
  if (strncmp(word, "~/", 2) == 0 && !context->quote)
  {
    char *home = myGetenv("HOME", *shellEnvironment);
    snprintf(folder, sizeof(folder), "%s%.*s", home ? home : "~", dirLen - 1, word + 1);
    free(home);
  }
  else
    snprintf(folder, sizeof(folder), "%.*s", dirLen, word);
  return matchFolder(result, folder, slash + 1, context->isCommand, context->foldersOnly, true);
}

static int compareNames(const void *a, const void *b)
{
  return strcmp(*(char *const *)a, *(char *const *)b);
}

int completeLine(const char *buffer, size_t cursor, Completion *result)
{
  memset(result, 0, sizeof(*result));
  Context context;
  if (readContext(buffer, cursor, &context) == -1)
    return -1;

  const char *slash = strrchr(context.word, '/');
  const char *prefix = slash ? slash + 1 : context.word;
  int status = 0;
  if (context.isCommand && !slash)
    status = context.word[0] ? matchCommands(result, context.word) : 0;
  else
    status = matchFiles(result, &context, context.word);

  // sort and drop duplicates (the same program can be in two PATH folders)
  if (result->count > 1)
  {
    qsort(result->names, result->count, sizeof(char *), compareNames);
    int kept = 1;
    for (int i = 1; i < result->count; i++)
    {
      if (strcmp(result->names[i], result->names[kept - 1]) == 0)
        free(result->names[i]);
      else
        result->names[kept++] = result->names[i];
    }
    result->count = kept;
  }

  // the part every match has in common, minus what is already typed
  size_t typed = strlen(prefix), common = typed;
  if (result->count > 0)
  {
    common = strlen(result->names[0]);
    for (int i = 1; i < result->count; i++)
    {
      size_t k = 0;
      while (k < common && result->names[i][k] == result->names[0][k])
        k++;
      common = k;
    }
  }

  result->insertion = malloc((common - typed) * 2 + 3);
  if (!result->insertion || status == -1)
  {
    free(context.word);
    freeCompletion(result);
    return -1;
  }
  const char *special = context.quote == '"' ? "$`\"\\" : context.quote ? "" : " \t\\'\"$`&|;<>*?[]()~#";
  size_t out = 0;
  for (size_t i = typed; i < common; i++)
  {
    char c = result->names[0][i];
    if (strchr(special, c))
      result->insertion[out++] = '\\';
    result->insertion[out++] = c;
  }
  if (result->count == 1 && result->names[0][common - 1] != '/') // complete word: move on to the next
  {
    if (context.quote)
      result->insertion[out++] = context.quote;
    result->insertion[out++] = ' ';
  }
  result->insertion[out] = '\0';
  free(context.word);
  return 0;
}

void printCompletions(const Completion *completion, int width)
{
  int shown = MIN(completion->count, MAX_LISTED);
  int column = 0;
  for (int i = 0; i < shown; i++)
    column = MAX(column, (int)strlen(completion->names[i]) + 2);
  int perRow = MAX(1, width / MAX(column, 1));
  int rows = (shown + perRow - 1) / perRow;
  for (int r = 0; r < rows; r++)
  {
    for (int i = r; i < shown; i += rows)
      printf("%-*s", i + rows < shown ? column : 0, completion->names[i]);
    printf("\n");
  }
  if (completion->count > shown)
    printf("... and %d more\n", completion->count - shown);
}

void freeCompletion(Completion *completion)
{
  for (int i = 0; i < completion->count; i++)
    free(completion->names[i]);
  free(completion->names);
  free(completion->insertion);
  memset(completion, 0, sizeof(*completion));
}
