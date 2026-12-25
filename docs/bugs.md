# Known bugs

1. Multi-byte (UTF-8) characters confuse the cursor position in the line editor.
2. An unquoted variable is always one word: `export L="-a -l"; ls $L` passes a single argument
   (bash splits it into two). Wildcards inside a variable's value are not expanded either.
3. `timeit` joins its arguments and parses them again, so quotes inside need a second pair:
   `timeit "echo 'a  b'"`.
4. Aliases are replaced when a line is parsed, so one defined on a line works from the next line on
   (bash does the same).

# Fixed (Dec 2026)

- Quotes and backslashes inside double quotes follow bash rules
- Mixed quoting in one word (`echo $HOME'x'`) no longer disables expansion
- `2>`, `2>>`, `2>&1` and `>&2` work, in the order they are written
- `jobs`, `fg`, `bg` and Ctrl+Z
- `~` is expanded
- `export A=1; echo $A` prints the new value (words are expanded when their command runs)
- `echo ""` passes an empty argument instead of dropping it
- Redirecting a built-in works (`alias > file`, `cd x 2> file`)
- `echo a > file b` keeps the `b`
- The prompt was sometimes lost when a background process changed state while it was printed
- Buffer overflow when recalling a very long command from history

# Fixed (Oct 2026)

- `false; echo hi` now runs `echo` (a failing command no longer stops a `;` list)
- `&&` / `||` chains follow bash rules (`false && a || b` runs `b`)
- Ctrl+C now stops the rest of the line
- Exit statuses lost randomly (SIGCHLD handler race)
- Ctrl+Z made the shell hang
- `/bin/ls`, `../script.sh` reported "command not found"
- Out-of-bounds read in PATH lookup
- `export path=x` deleted `PATH` (env names were case-insensitive)
- `source` failed on every external command (kept the trailing newline)
- `--msg="a b"` was split into two arguments
- A lone `$` disappeared
- Background jobs discarded what you were typing
- `ai` only worked from the project folder; temp files cluttered the current folder
- AI ran commands on Enter by default (now `[y/N]`, default No)
- AI retry only noticed if the *last* command failed (now `set -e`)
- Buffer overflow on long `ai` queries
- Memory leaks in vectors and AI structs
