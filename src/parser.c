#include <glob.h>
#include "procshell.h"

/*
 * Words are kept in a "raw" form until the command runs, because their value can depend on
 * the commands before them (cd src; echo *.c   or   export A=1; echo $A).
 *
 * In raw text a backslash always means "the next character is literal". The tokenizer
 * translates quotes into that form, so quoting works per character, not per word:
 *   '$HOME'x      ->  \$\H\O\M\Ex
 *   "$HOME/a b"   ->  ${HOME}\/\a\ \b
 */

static bool isNameChar(char c)
{
  return isalnum((unsigned char)c) || c == '_';
}

/*
 * If text starts a variable ($NAME, ${NAME} or $?), returns its length and sets the name's
 * position. Returns 0 if the '$' is just a dollar sign.
 */
static int variableAt(const char *text, const char **name, int *nameLen)
{
  bool braces = text[1] == '{';
  const char *start = text + (braces ? 2 : 1);
  int len = 0;
  if (start[0] == '?')
    len = 1;
  else
    while (isNameChar(start[len]))
      len++;
  if (len == 0 || (braces && start[len] != '}'))
    return 0;
  *name = start;
  *nameLen = len;
  return (int)(start - text) + len + (braces ? 1 : 0);
}

static int insertLiteral(Token *token, char c)
{
  return insertInTokenChar(token, '\\') == -1 ? -1 : insertInTokenChar(token, c);
}

/* Copies a quoted section into raw form. Returns the index after the closing quote, or -1. */
static int readQuoted(const char *input, int i, Token *token)
{
  char quote = input[i++];
  while (input[i] && input[i] != quote)
  {
    if (quote == '"' && input[i] == '\\' && input[i + 1] && strchr("$`\"\\", input[i + 1]))
    {
      i++; // inside "" a backslash only escapes these four characters
    }
    else if (quote == '"' && input[i] == '$')
    {
      const char *name;
      int nameLen;
      int len = variableAt(&input[i], &name, &nameLen);
      if (len > 0)
      {
        // braces keep "$A"b from being read as $Ab
        if (insertInTokenStr(token, "${") == -1)
          return -1;
        for (int k = 0; k < nameLen; k++)
          if (insertInTokenChar(token, name[k]) == -1)
            return -1;
        if (insertInTokenChar(token, '}') == -1)
          return -1;
        i += len;
        continue;
      }
    }
    if (insertLiteral(token, input[i++]) == -1)
      return -1;
  }
  if (!input[i])
  {
    fprintf(stderr, "syntax error expected a %c\n", quote);
    return -1;
  }
  return i + 1;
}

/* Length of the operator at the start of text, or 0. */
static int operatorLength(const char *text, bool atWordStart)
{
  static const char *operators[] = {"2>&1", "2>>", "2>", "1>&2", ">&2", ">>", "&&", "||", ">", "<", ";", "&", "|"};
  for (size_t i = 0; i < sizeof(operators) / sizeof(operators[0]); i++)
  {
    size_t len = strlen(operators[i]);
    if (isdigit((unsigned char)operators[i][0]) && !atWordStart) // file2>x is the word "file2", then >
      continue;
    if (strncmp(text, operators[i], len) == 0)
      return (int)len;
  }
  return 0;
}

static int finishWord(VectorToken *tokens, Token **current)
{
  if ((*current)->len == 0 && !(*current)->isQuoted)
    return 0;
  if (pushVecToken(tokens, *current) == -1)
    return -1;
  *current = createToken(NULL, 0, false, 8);
  return *current ? 0 : -1;
}

VectorToken *getTokens(const char *input)
{
  VectorToken *tokens = malloc(sizeof(VectorToken));
  if (!tokens)
    return NULL;
  if (initVecToken(tokens, 16) == -1)
  {
    free(tokens);
    return NULL;
  }
  Token *current = createToken(NULL, 0, false, 8);
  if (!current)
    goto errorHandle;

  int i = 0;
  while (input[i])
  {
    char c = input[i];
    int operatorLen;
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') // whitespace ends a word
    {
      if (finishWord(tokens, &current) == -1)
        goto errorHandle;
      i++;
    }
    else if (c == '"' || c == '\'')
    {
      // a quote inside a word continues the same word: --msg="a b" is ONE argument
      current->isQuoted = true;
      i = readQuoted(input, i, current);
      if (i == -1)
        goto errorHandle;
    }
    else if (c == '\\')
    {
      if (!input[i + 1])
      {
        fprintf(stderr, "syntax error near \\\n");
        goto errorHandle;
      }
      if (insertLiteral(current, input[i + 1]) == -1)
        goto errorHandle;
      i += 2;
    }
    else if ((operatorLen = operatorLength(&input[i], current->len == 0 && !current->isQuoted)) > 0)
    {
      if (finishWord(tokens, &current) == -1)
        goto errorHandle;
      Token *operator = createToken((char *)&input[i], operatorLen, true, operatorLen);
      if (!operator || pushVecToken(tokens, operator) == -1)
      {
        freeToken(operator);
        goto errorHandle;
      }
      i += operatorLen;
    }
    else
    {
      if (insertInTokenChar(current, c) == -1)
        goto errorHandle;
      i++;
    }
  }
  if (finishWord(tokens, &current) == -1)
    goto errorHandle;

  freeToken(current);
  return tokens;

errorHandle:
  freeVecToken(tokens);
  freeToken(current);
  return NULL;
}

/* Adds text to the word, and to the glob pattern with its special characters switched off. */
static int insertExpanded(Token *word, Token *pattern, const char *text, int len)
{
  for (int i = 0; i < len; i++)
  {
    if (insertInTokenChar(word, text[i]) == -1)
      return -1;
    if (strchr("*?[]\\", text[i]) && insertInTokenChar(pattern, '\\') == -1)
      return -1;
    if (insertInTokenChar(pattern, text[i]) == -1)
      return -1;
  }
  return 0;
}

Token *expandToken(const Token *token, char **env, Token **patternOut)
{
  const char *raw = token->token;
  bool hasWildcard = false;
  Token *word = createToken(NULL, 0, false, 8);
  Token *pattern = createToken(NULL, 0, false, 8);
  if (!word || !pattern)
    goto errorHandle;
  word->isQuoted = token->isQuoted;

  int i = 0;
  if (raw[0] == '~' && (raw[1] == '/' || raw[1] == '\0')) // ~ and ~/folder
  {
    char *home = myGetenv("HOME", env);
    int status = insertExpanded(word, pattern, home ? home : "~", home ? myStrlen(home) : 1);
    free(home);
    if (status == -1)
      goto errorHandle;
    i = 1;
  }

  while (raw[i])
  {
    const char *name;
    int nameLen, variableLen;
    if (raw[i] == '\\' && raw[i + 1])
    {
      if (insertExpanded(word, pattern, &raw[i + 1], 1) == -1)
        goto errorHandle;
      i += 2;
    }
    else if (raw[i] == '$' && (variableLen = variableAt(&raw[i], &name, &nameLen)) > 0)
    {
      char *value;
      if (name[0] == '?')
      {
        char number[16];
        snprintf(number, sizeof(number), "%d", lastExitStatus);
        value = strdup(number);
      }
      else
      {
        char *key = strndup(name, nameLen);
        value = key ? myGetenv(key, env) : NULL;
        free(key);
      }
      int status = value ? insertExpanded(word, pattern, value, myStrlen(value)) : 0;
      free(value);
      if (status == -1)
        goto errorHandle;
      i += variableLen;
    }
    else if (strchr("*?[]", raw[i])) // an unquoted wildcard
    {
      if (raw[i] != ']')
        hasWildcard = true;
      if (insertInTokenChar(word, raw[i]) == -1 || insertInTokenChar(pattern, raw[i]) == -1)
        goto errorHandle;
      i++;
    }
    else
    {
      if (insertExpanded(word, pattern, &raw[i], 1) == -1)
        goto errorHandle;
      i++;
    }
  }

  if (patternOut && hasWildcard)
    *patternOut = pattern;
  else
    freeToken(pattern);
  return word;

errorHandle:
  freeToken(word);
  freeToken(pattern);
  return NULL;
}

/* Adds every file that matches the pattern. Returns how many were added, or -1. */
static int pushMatches(VectorToken *out, const char *pattern)
{
  glob_t found;
  if (glob(pattern, 0, NULL, &found) != 0)
    return 0;
  int added = 0;
  for (size_t i = 0; i < found.gl_pathc && added != -1; i++)
  {
    int len = myStrlen(found.gl_pathv[i]);
    Token *match = createToken(found.gl_pathv[i], len, false, len);
    if (!match || pushVecToken(out, match) == -1)
    {
      freeToken(match);
      added = -1;
    }
    else
      added++;
  }
  globfree(&found);
  return added;
}

int expandComponent(PipelineComponent *pc, char **env)
{
  VectorToken *out = malloc(sizeof(VectorToken));
  if (!out)
    return -1;
  if (initVecToken(out, 8) == -1)
  {
    free(out);
    return -1;
  }

  bool wildcards = true;
  for (size_t i = 0; i < pc->tokens->size; i++)
  {
    Token *token = pc->tokens->data[i];
    if (token->isOperator)
    {
      Token *copy = copyToken(token);
      if (!copy || pushVecToken(out, copy) == -1)
      {
        freeToken(copy);
        goto errorHandle;
      }
      continue;
    }

    Token *pattern = NULL;
    Token *word = expandToken(token, env, &pattern);
    if (!word)
      goto errorHandle;
    bool isRedirectTarget = i > 0 && isFileRedirect(pc->tokens->data[i - 1]);

    int matches = 0;
    if (pattern && wildcards && !isRedirectTarget)
      matches = pushMatches(out, pattern->token);
    freeToken(pattern);

    // like bash: no match keeps the word as typed, an empty unquoted variable disappears
    bool keep = matches == 0 && (word->len > 0 || word->isQuoted || isRedirectTarget);
    if (matches == -1 || (keep && pushVecToken(out, word) == -1))
    {
      freeToken(word);
      goto errorHandle;
    }
    if (!keep)
      freeToken(word);

    // "ai what is *.c" is a sentence, and timeit parses its command line again by itself
    if (i == 0 && out->size == 1 &&
        (strcmp(out->data[0]->token, "ai") == 0 || strcmp(out->data[0]->token, "timeit") == 0))
      wildcards = false;
  }

  freeVecToken(pc->tokens);
  pc->tokens = out;
  return 0;

errorHandle:
  freeVecToken(out);
  return -1;
}

Commands *splitCommands(VectorToken *tokenVec)
{
  PipelineComponent *pc = NULL; // pipeline component
  Pipeline *p = NULL;           // pipeline
  Command *fc = NULL;           // full command

  Commands *ac = createCommands();
  if (!ac)
    goto errorHandler;

  Token **allTokens = tokenVec->data;

  int i = 0;
  while (allTokens[i])
  {
    Token *token = allTokens[i];

    if (isRedirect(token))
    {
      Token *nextToken = allTokens[i + 1];
      if (!pc || (isFileRedirect(token) && (nextToken == NULL || nextToken->isOperator)))
      {
        // if first token or next commnad is not a file then throw an error
        fprintf(stderr, "error near %s\n", token->token);
        goto errorHandler;
      }
    }
    else if (isPipe(token))
    {
      if (!pc)
      {
        fprintf(stderr, "error near %s\n", token->token);
        goto errorHandler;
      }

      if (!p)
      {
        p = createPipeline();
        if (!p)
          goto errorHandler;
      }

      if (pushVecPipelineComponent(p->components, pc) == -1)
      {
        goto errorHandler;
      }
      pc = NULL;
      i++;
      continue;
    }
    else if (isLogicalOp(token))
    {
      if (!pc)
      {
        fprintf(stderr, "error near %s\n", token->token);
        goto errorHandler;
      }

      if (!p)
      {
        p = createPipeline();
        if (!p)
          goto errorHandler;
      }

      if (!fc)
      {
        fc = createCommand();
        if (!fc)
          goto errorHandler;
      }

      if (pushVecPipelineComponent(p->components, pc) == -1)
      {
        goto errorHandler;
      }
      if (pushVecPipeline(fc->pipelines, p) == -1)
      {
        goto errorHandler;
      }

      if (strcmp(token->token, "&&") == 0)
      {
        p->separator = AND;
      }
      else if (strcmp(token->token, "||") == 0)
      {
        p->separator = OR;
      }

      pc = NULL;
      p = NULL;
      i++;
      continue;
    }
    else if (isSemicolon(token) || isBackground(token))
    {
      if (!pc)
      {
        fprintf(stderr, "error near %s\n", token->token);
        goto errorHandler;
      }

      if (!p)
      {
        p = createPipeline();
        if (!p)
          goto errorHandler;
      }

      if (!fc)
      {
        fc = createCommand();
        if (!fc)
          goto errorHandler;
      }

      if (pushVecPipelineComponent(p->components, pc) == -1)
      {
        goto errorHandler;
      }
      if (pushVecPipeline(fc->pipelines, p) == -1)
      {
        goto errorHandler;
      }

      if (isBackground(token))
      {
        fc->isBackground = true;
      }
      if (pushVecCommand(ac->commands, fc) == -1)
      {
        goto errorHandler;
      }

      p->separator = -1; // not real separator it just ;
      pc = NULL;
      p = NULL;
      fc = NULL;
      i++;
      continue;
    }

    if (!pc)
    {
      pc = createPipelineComponent();
      if (!pc)
        goto errorHandler;
    }

    Token *newToken = copyToken(token);
    if (!newToken)
    {
      fprintf(stdout, "new token creation failed\n");
      goto errorHandler;
    }
    if (pushVecToken(pc->tokens, newToken) == -1)
    {
      goto errorHandler;
    }
    i++;
  }

  // if there is no ; or & at the end of the input it won't be added in the Commmands *
  // so manually adding it
  if (i > 0 && !isSemicolon(allTokens[i - 1]) && !isBackground(allTokens[i - 1]))
  {
    if (!pc)
    {
      fprintf(stderr, "error: Invalid input near 'EOF'\n");
      goto errorHandler;
    }

    if (!p)
    {
      p = createPipeline();
      if (!p)
        goto errorHandler;
    }

    if (!fc)
    {
      fc = createCommand();
      if (!fc)
        goto errorHandler;
    }

    if (pushVecPipelineComponent(p->components, pc) == -1)
    {
      goto errorHandler;
    }
    if (pushVecPipeline(fc->pipelines, p) == -1)
    {
      goto errorHandler;
    }
    if (pushVecCommand(ac->commands, fc) == -1)
    {
      goto errorHandler;
    }
  }

  return ac;

errorHandler:
  if (pc)
    freePipelineComponent(pc);
  if (p)
    freePipeline(p);
  if (fc)
    freeCommand(fc);
  freeCommands(ac);

  return NULL;
}
