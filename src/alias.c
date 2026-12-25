#include "procshell.h"

#define MAX_ALIAS_DEPTH 16

typedef struct Alias
{
  char *name;
  char *value;
  struct Alias *next;
} Alias;

static Alias *aliases = NULL; // sorted by name

static Alias *findAlias(const char *name)
{
  for (Alias *a = aliases; a; a = a->next)
    if (strcmp(a->name, name) == 0)
      return a;
  return NULL;
}

const char *aliasNameAt(int i)
{
  Alias *a = aliases;
  while (a && i-- > 0)
    a = a->next;
  return a ? a->name : NULL;
}

/* 'value' with every ' written as '\'' so the line can be pasted back into a shell */
static void printAlias(const Alias *a)
{
  printf("alias %s='", a->name);
  for (const char *p = a->value; *p; p++)
  {
    if (*p == '\'')
      printf("'\\''");
    else
      putchar(*p);
  }
  printf("'\n");
}

static int setAlias(const char *name, size_t nameLen, const char *value)
{
  char *nameCopy = strndup(name, nameLen);
  char *valueCopy = strdup(value);
  if (!nameCopy || !valueCopy)
  {
    free(nameCopy);
    free(valueCopy);
    return -1;
  }

  Alias *existing = findAlias(nameCopy);
  if (existing)
  {
    free(nameCopy);
    free(existing->value);
    existing->value = valueCopy;
    return 0;
  }

  Alias *a = malloc(sizeof(Alias));
  if (!a)
  {
    free(nameCopy);
    free(valueCopy);
    return -1;
  }
  a->name = nameCopy;
  a->value = valueCopy;
  Alias **link = &aliases;
  while (*link && strcmp((*link)->name, nameCopy) < 0)
    link = &(*link)->next;
  a->next = *link;
  *link = a;
  return 0;
}

int commandAlias(char **args)
{
  if (!args[1])
  {
    for (Alias *a = aliases; a; a = a->next)
      printAlias(a);
    return 0;
  }

  int result = 0;
  for (int i = 1; args[i]; i++)
  {
    char *equals = strchr(args[i], '=');
    if (equals)
    {
      size_t len = (size_t)(equals - args[i]);
      if (len == 0 || strcspn(args[i], " \t|&;<>/$'\"\\") < len)
      {
        fprintf(stderr, "alias: invalid name in '%s'\n", args[i]);
        result = -1;
      }
      else if (setAlias(args[i], len, equals + 1) == -1)
        result = -1;
      continue;
    }

    Alias *a = findAlias(args[i]);
    if (a)
      printAlias(a);
    else
    {
      fprintf(stderr, "alias: %s: not found\n", args[i]);
      result = -1;
    }
  }
  return result;
}

int commandUnalias(char **args)
{
  if (!args[1])
  {
    fprintf(stderr, "usage: unalias <name>...\n");
    return -1;
  }
  int result = 0;
  for (int i = 1; args[i]; i++)
  {
    Alias **link = &aliases;
    while (*link && strcmp((*link)->name, args[i]) != 0)
      link = &(*link)->next;
    if (!*link)
    {
      fprintf(stderr, "unalias: %s: not found\n", args[i]);
      result = -1;
      continue;
    }
    Alias *a = *link;
    *link = a->next;
    free(a->name);
    free(a->value);
    free(a);
  }
  return result;
}

/*
 * Appends tokens to out, expanding aliases. active[] holds the aliases being expanded,
 * so alias ls='ls -l' uses the real ls and two aliases can't loop forever.
 */
static int appendExpanded(VectorToken *out, VectorToken *in, const char *active[], int depth)
{
  bool commandPosition = true;
  for (size_t i = 0; i < in->size; i++)
  {
    Token *token = in->data[i];
    if (commandPosition && !token->isOperator && !token->isQuoted && depth < MAX_ALIAS_DEPTH)
    {
      Alias *a = findAlias(token->token);
      for (int d = 0; a && d < depth; d++)
        if (strcmp(active[d], a->name) == 0)
          a = NULL;
      if (a)
      {
        VectorToken *value = getTokens(a->value);
        if (!value)
          return -1;
        active[depth] = a->name;
        int status = appendExpanded(out, value, active, depth + 1);
        freeVecToken(value);
        if (status == -1)
          return -1;
        commandPosition = false;
        continue;
      }
    }

    Token *copy = copyToken(token);
    if (!copy || pushVecToken(out, copy) == -1)
    {
      freeToken(copy);
      return -1;
    }
    commandPosition = isPipe(token) || isLogicalOp(token) || isSemicolon(token) || isBackground(token);
  }
  return 0;
}

VectorToken *expandAliases(VectorToken *tokens)
{
  if (!tokens || !aliases)
    return tokens;

  VectorToken *out = malloc(sizeof(VectorToken));
  if (out && initVecToken(out, 16) == -1)
  {
    free(out);
    out = NULL;
  }
  const char *active[MAX_ALIAS_DEPTH];
  if (out && appendExpanded(out, tokens, active, 0) == -1)
  {
    freeVecToken(out);
    out = NULL;
  }
  freeVecToken(tokens);
  return out;
}
