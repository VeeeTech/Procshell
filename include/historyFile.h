#ifndef HISTORY_FILE_H
#define HISTORY_FILE_H

/* History that survives between sessions, in ~/.procshell/history (src/historyFile.c). */

void loadHistory(void);

/*
 * Adds a command to the history list and to the file.
 * Skips repeats, and lines that start with a space (for commands with a password in them).
 */
void rememberCommand(char *line);

/* history -c: forgets everything, in memory and on disk. */
int clearHistory(void);

#endif
