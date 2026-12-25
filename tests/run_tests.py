#!/usr/bin/env python3
"""
ProcShell test suite. Run it with:  make test

ProcShell needs a real terminal, so every test starts it on a pseudo-terminal (pty),
types into it like a user would, and checks what it prints. Each test gets its own
empty home folder, so your history and ~/.procshellrc are never touched.

Only the Python standard library is used.
"""

import fcntl
import os
import pty
import re
import select
import shutil
import signal
import struct
import sys
import tempfile
import termios
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SHELL = os.environ.get("PROCSHELL", os.path.join(ROOT, "procshell"))
PROMPT = b"]> \x1b[0m\r\n$ "
TIMEOUT = 10
CTRL_C, CTRL_Z = "\x03", "\x1a"


class Shell:
    def __init__(self, home=None, files=(), rc=None):
        self.owns_home = home is None
        self.home = home or os.path.realpath(tempfile.mkdtemp(prefix="procshell-test-"))
        for name in files:
            path = os.path.join(self.home, name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            open(path, "w").close()
        if rc:
            with open(os.path.join(self.home, ".procshellrc"), "w") as f:
                f.write(rc)
        env = {"HOME": self.home, "PATH": os.environ["PATH"], "TERM": "xterm", "LOGNAME": "tester", "LC_ALL": "C"}
        self.unread = b""  # output read by drain() that no test has looked at yet
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.chdir(self.home)
            command = os.environ.get("TEST_WRAPPER", "").split() + [SHELL]
            os.execvpe(command[0], command, env)
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 200, 0, 0))
        self.start = self.read_until(PROMPT)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()
        if self.owns_home:
            shutil.rmtree(self.home, ignore_errors=True)

    def close(self):
        if self.pid:
            os.close(self.fd)
            try:
                os.kill(self.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            os.waitpid(self.pid, 0)
            self.pid = 0

    def read_until(self, wanted, timeout=TIMEOUT):
        """Reads until the bytes appear. Raises if they don't."""
        data, self.unread = self.unread, b""
        end = time.time() + timeout
        while wanted not in data:
            left = end - time.time()
            if left <= 0 or not select.select([self.fd], [], [], left)[0]:
                raise AssertionError(f"timed out waiting for {wanted!r}, got {data!r}")
            try:
                chunk = os.read(self.fd, 65536)
            except OSError:
                chunk = b""
            if not chunk:
                raise AssertionError(f"shell exited while waiting for {wanted!r}, got {data!r}")
            data += chunk
        return data

    def drain(self, seconds):
        """
        Waits while reading, like a real terminal window. On macOS tcsetattr(TCSADRAIN / TCSAFLUSH)
        blocks until all output has been read, so just sleeping here would freeze the shell.
        """
        end = time.time() + seconds
        while (left := end - time.time()) > 0:
            if select.select([self.fd], [], [], left)[0]:
                self.unread += os.read(self.fd, 65536)

    def send(self, text):
        os.write(self.fd, text.encode())

    def type(self, text):
        """Types without pressing Enter, and waits until the shell has shown it all."""
        self.send(text)
        time.sleep(0.15)
        shown = b""
        while select.select([self.fd], [], [], 0.05)[0]:
            shown += os.read(self.fd, 65536)
        return shown

    def enter(self):
        self.send("\n")
        return self.clean(self.read_until(PROMPT))

    def run(self, line):
        """Runs a line and returns its output."""
        self.type(line)
        return self.enter()

    @staticmethod
    def clean(data):
        text = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", data.decode(errors="replace")).replace("\r", "")
        lines = text.split("\n")[:-2]  # drop the next prompt (two lines)
        return "\n".join(lines).strip("\n")


def expect(actual, wanted):
    assert actual == wanted, f"expected {wanted!r}, got {actual!r}"


def expect_in(wanted, actual):
    assert wanted in actual, f"expected {wanted!r} in {actual!r}"


def check(sh, cases):
    for line, wanted in cases:
        actual = sh.run(line)
        assert actual == wanted, f"{line!r}: expected {wanted!r}, got {actual!r}"


# ---------- parsing ----------

def test_quoting():
    with Shell() as sh:
        check(sh, [
            ("echo hello \\ world", "hello  world"),
            ("""echo "hello 'world \\n' world'" """, "hello 'world \\n' world'"),
            ("""echo $LOGNAME'x' '$HOME'""", "testerx $HOME"),
            ('echo "$LOGNAME"b "${LOGNAME}b" ${LOGNAME}b', "testerb testerb testerb"),
            ('echo "\\$LOGNAME \\" \\\\"', '$LOGNAME " \\'),
            ("echo 'a\\'b", "a\\b"),
            ('echo --msg="a b"', "--msg=a b"),
            ("echo $ cost $5", "$ cost"),
            ('printf "[%s]" a "" b; echo', "[a][][b]"),
            ('printf "[%s]" a $UNSET b; echo', "[a][b]"),
        ])
        expect_in("syntax error", sh.run("echo 'open"))


def test_variables_expand_when_the_command_runs():
    with Shell() as sh:
        check(sh, [
            ("export A=1; echo $A", "1"),
            ("false; echo $?", "1"),
            ("true; echo $?", "0"),
            ("false || echo $?", "1"),
            ("nosuchcommand; echo $?", "nosuchcommand: command not found\n127"),
            ("$UNSET", ""),
        ])


def test_chaining_and_pipes():
    with Shell() as sh:
        check(sh, [
            ("false && echo a || echo b", "b"),
            ("true || echo a && echo c", "c"),
            ("false; echo hi", "hi"),
            ("printf 'b\\na\\n' | sort | tr a-z A-Z", "A\nB"),
        ])
        for line in ("| ls", "echo >", "echo > ;", "echo 2>", "ls &&", "> f"):
            expect_in("error", sh.run(line))
        expect(sh.run("echo alive"), "alive")


# ---------- wildcards ----------

def test_wildcards():
    with Shell(files=["a.c", "b.c", "c.h", ".hidden.c", "src/x.c", "src/y.c", "two words.txt"]) as sh:
        check(sh, [
            ("echo *.c", "a.c b.c"),
            ("echo ?.h [ab].c", "c.h a.c b.c"),
            ("echo src/*.c", "src/x.c src/y.c"),
            ("echo *.zip", "*.zip"),
            ("echo '*.c' \"*.c\" \\*.c", "*.c *.c *.c"),
            ('echo "sr"c/*.c', "src/x.c src/y.c"),
            ("printf '[%s]' *.txt; echo", "[two words.txt]"),
            ("cd src; echo *.c", "x.c y.c"),
            ("cd", ""),
            ("export P='*.c'; echo $P", "*.c"),
            ("echo ~ ~/x a~ '~'", f"{sh.home} {sh.home}/x a~ ~"),
            ("cd ~/src && where", f"{sh.home}/src"),
        ])


# ---------- redirection ----------

def test_redirection():
    with Shell() as sh:
        check(sh, [
            ("echo one > f; echo two >> f; show f", "one\ntwo"),
            ("sort -r < f > g; show g", "two\none"),
            ("sh -c 'echo out; echo err >&2' 2> e", "out"),
            ("show e", "err"),
            ("sh -c 'echo err2 >&2' 2>> e; show e", "err\nerr2"),
            ("sh -c 'echo out; echo err >&2' > both 2>&1; show both", "out\nerr"),
            ("sh -c 'echo out; echo err >&2' 2>&1 > only; echo -; show only", "err\n-\nout"),
            ("sh -c 'echo err >&2' 2>&1 | tr a-z A-Z", "ERR"),
            ("echo file2> n; show n", "file2"),
            ("echo a > h b; show h", "a b"),
            ("cd nowhere 2> e; show e", "cd: No such file or directory"),
            ("alias zz=ls; alias > al; show al", "alias zz='ls'"),
            ("echo still here", "still here"),
        ])


# ---------- aliases, startup file, history ----------

def test_aliases():
    with Shell(files=["a.txt"]) as sh:
        check(sh, [
            ("alias hi='echo hello'", ""),
            ("hi there", "hello there"),
            ("echo hi; true && hi", "hi\nhello"),
            ("alias n='ls | wc -l'; echo -", "-"),
            ("alias echo='echo +'; echo -", "-"),   # aliases are read when the line is parsed
            ("echo -", "+ -"),                      # an alias can use its own name
            ("\\echo -", "-"),
            ("unalias echo", ""),
            ("alias a=b; alias b=a", ""),
            ("a", "a: command not found"),
        ])
        expect(sh.run("n").strip(), "1")
        expect_in("alias hi='echo hello'", sh.run("alias"))
        sh.run("unalias hi")
        expect(sh.run("hi"), "hi: command not found")
        expect_in("not found", sh.run("unalias nope"))


def test_startup_file():
    with Shell(rc="# comment\nalias hi='echo from rc'\nexport COLOR=blue\n") as sh:
        expect(sh.run("hi $COLOR"), "from rc blue")


def test_history_is_saved():
    with Shell() as sh:
        sh.run("echo first")
        sh.run("echo second")
        sh.run("echo second")
        sh.run(" echo secret")
        sh.close()
        path = os.path.join(sh.home, ".procshell", "history")
        expect(open(path).read(), "echo first\necho second\n")
        expect(os.stat(path).st_mode & 0o777, 0o600)

        with Shell(home=sh.home) as again:
            expect(again.run("\x1b[A"), "second")
            expect_in("echo first", again.run("history"))
            again.run("history -c")
            expect(again.run("history"), "    1  history")
            expect(open(path).read(), "history\n")


def test_long_history_entry():
    with Shell() as sh:
        sh.close()
        line = "echo " + "x" * 5000
        with open(os.path.join(sh.home, ".procshell", "history"), "w") as f:
            f.write(line + "\n")
        with Shell(home=sh.home) as again:
            expect(again.run("\x1b[A"), "x" * 5000)


# ---------- job control ----------

def test_background_job():
    with Shell() as sh:
        expect(re.sub(r"\d+$", "PID", sh.run("sleep 0.6 &")), "[1] PID")
        expect_in("Running", sh.run("jobs"))
        shown = sh.type("echo half")          # the notice must not eat what is being typed
        shown += sh.read_until(b"half", 5) if b"Done" not in shown else b""
        expect_in(b"Done", shown)
        expect(sh.enter(), "half")
        expect(sh.run("jobs"), "")


def test_background_status():
    with Shell() as sh:
        sh.type("sh -c 'sleep 0.3; exit 4' &")
        sh.send("\n")
        sh.read_until(PROMPT)
        sh.read_until(b"Exit 4")  # reported while the shell is idle
        expect(sh.run("jobs"), "")


def wait_foreground(sh):
    """Waits until a job owns the terminal."""
    end = time.time() + 5
    while os.tcgetpgrp(sh.fd) == sh.pid:
        assert time.time() < end, "no foreground job"
        sh.drain(0.02)
    sh.drain(0.2)


def test_ctrl_z_fg_bg():
    with Shell() as sh:
        sh.type("sh -c 'sleep 1.5; echo finished' | cat; echo no")
        sh.send("\n")
        wait_foreground(sh)
        sh.send(CTRL_Z)
        out = sh.clean(sh.read_until(PROMPT))
        expect_in("[1]+  Stopped", out)
        assert "\nno" not in out, out
        expect(sh.run("echo $?"), str(128 + signal.SIGTSTP))
        expect_in("Stopped", sh.run("jobs"))
        expect_in("Running", sh.run("bg"))
        expect_in("already running", sh.run("bg %1"))
        out = sh.run("fg %1")
        expect_in("finished", out)
        expect(sh.run("jobs"), "")


def test_fg_background_job_then_ctrl_z_and_ctrl_c():
    with Shell() as sh:
        sh.run("sleep 30 &")
        for _ in range(2):
            sh.type("fg")
            sh.send("\n")
            wait_foreground(sh)
            sh.send(CTRL_Z)
            expect_in("Stopped", sh.clean(sh.read_until(PROMPT)))
        sh.type("fg; echo no")
        sh.send("\n")
        wait_foreground(sh)
        sh.send(CTRL_C)
        out = sh.clean(sh.read_until(PROMPT))
        assert "no" not in out.split("\n"), out
        check(sh, [("echo $?", "130"), ("jobs", ""), ("fg", "fg: no current job")])
        expect_in("no such job", sh.run("fg %7"))


def test_two_jobs_and_exit_warning():
    with Shell() as sh:
        sh.run("sleep 31 &")
        sh.run("sleep 32 &")
        jobs = sh.run("jobs")
        assert re.search(r"\[1\]-.*31", jobs) and re.search(r"\[2\]\+.*32", jobs), jobs
        group = re.search(r"\[1\]-\s+(\d+)", jobs).group(1)
        expect_in("SIGSTOP", sh.run(f"signal -g {group} stop"))
        time.sleep(0.2)
        assert re.search(r"\[1\]\+.*Stopped", sh.run("jobs"))
        expect_in("stopped jobs", sh.run("exit"))
        sh.run(f"signal -g {group} kill")
        sh.run("fg %2 | cat")
        sh.type("fg %2")
        sh.send("\n")
        wait_foreground(sh)
        sh.send(CTRL_C)
        sh.read_until(PROMPT)


def test_prompt_survives_child_signals():
    """A child changing state while the prompt is printed used to swallow the prompt."""
    with Shell() as sh:
        for _ in range(25):
            sh.send("sleep 1")
            sh.read_until(b"sleep 1\x1b[0m")
            sh.send("\n")
            wait_foreground(sh)
            sh.send(CTRL_Z)
            sh.read_until(PROMPT)
            expect_in("Running", sh.run("bg"))
        sh.drain(1.2)
        sh.run("")
        expect(sh.run("jobs"), "")


def test_terminal_program_after_stop():
    """
    A program waiting for the keyboard must go on reading after Ctrl+Z and fg.
    Not tested with cat: on macOS its read() fails with EINTR when it is resumed, and cat then
    quits with "Interrupted system call". Python retries the read, as most programs do.
    """
    reader = "import sys\nprint('ready', flush=True)\nprint('got', sys.stdin.readline().strip())\n"
    with Shell() as sh:
        with open(os.path.join(sh.home, "reader.py"), "w") as f:
            f.write(reader)
        sh.type(f"'{sys.executable}' reader.py")
        sh.send("\n")
        sh.read_until(b"ready")
        sh.drain(0.2)
        sh.send(CTRL_Z)
        expect_in("Stopped", sh.clean(sh.read_until(PROMPT)))
        sh.type("fg")
        sh.send("\n")
        wait_foreground(sh)
        sh.send("typed\n")
        expect_in("got typed", sh.clean(sh.read_until(PROMPT)))
        check(sh, [("echo $?", "0"), ("jobs", ""), ("echo ok", "ok")])


# ---------- tab completion ----------

def test_tab_completion():
    files = ["report.txt", "notes one.md", "main.c", "main.h", "folder/inner.txt", "fold.txt"]
    with Shell(files=files) as sh:
        sh.run("alias zebra='echo stripes'")
        for typed, wanted in [
            ("echo rep\t", "report.txt"),
            ("echo no\t", "notes one.md"),
            ("echo 'no\t", "notes one.md"),
            ("echo mai\t", "main."),
            ("echo folder/i\tx", "folder/inner.txt x"),
            ("echo ~/rep\t", f"{sh.home}/report.txt"),
            ("zeb\t", "stripes"),
            ("true; zeb\t", "stripes"),
            ("cd fol\t; where", f"{sh.home}/folder"),
        ]:
            sh.type(typed)
            out = sh.enter()
            assert out == wanted, f"{typed!r}: expected {wanted!r}, got {out!r}"
        sh.run("cd")
        listed = sh.type("echo main.\t")
        assert b"main.c" in listed and b"main.h" in listed, listed
        expect(sh.enter(), "main.")
        # in the middle of a line
        sh.type("echo rep end")
        for _ in range(4):
            sh.type("\x1b[D")
        sh.type("\t")
        expect(sh.enter(), "report.txt end")


def main():
    if not os.path.exists(SHELL):
        sys.exit("build ProcShell first: make")
    wanted = sys.argv[1:]
    tests = [(n, f) for n, f in globals().items() if n.startswith("test_") and callable(f)]
    tests = [(n, f) for n, f in tests if not wanted or any(w in n for w in wanted)]
    failed = 0
    for name, test in tests:
        try:
            test()
            print(f"  ok    {name}")
        except AssertionError as error:
            failed += 1
            print(f"  FAIL  {name}\n        {error}")
    print(f"\n{len(tests) - failed} of {len(tests)} tests passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
