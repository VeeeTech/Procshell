#ifndef COMPLETE_H
#define COMPLETE_H
#include <stddef.h>

/* Tab completion (src/complete.c). */

typedef struct
{
  char *insertion; /* text to type at the cursor, "" if nothing can be added */
  char **names;    /* every match, sorted */
  int count;
} Completion;

/*
 * Completes the word that ends at the cursor: a command name in command position,
 * otherwise a file (only folders after cd / goto). Returns 0, or -1 if out of memory.
 */
int completeLine(const char *buffer, size_t cursor, Completion *result);

/* Prints the matches in columns. */
void printCompletions(const Completion *completion, int width);

void freeCompletion(Completion *completion);

#endif
