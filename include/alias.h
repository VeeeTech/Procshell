#ifndef ALIAS_H
#define ALIAS_H
#include "types/parser.h"

/* Aliases (src/alias.c): short names for longer command lines. */

int commandAlias(char **args);   /* alias [name[=value]]...  - define, show or list aliases */
int commandUnalias(char **args); /* unalias <name>...        - remove aliases               */

/* Name of alias number i, or NULL when there are no more. Used by tab completion. */
const char *aliasNameAt(int i);

/*
 * Replaces every alias found in command position (first word, or after | && || ; &).
 * Takes ownership of tokens. Returns the new vector (caller frees), or NULL on error.
 */
VectorToken *expandAliases(VectorToken *tokens);

#endif
