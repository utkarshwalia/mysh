# mysh — a tiny Unix shell in C

A minimal command-line shell written in C using POSIX system calls.

## Features
- Interactive prompt (`mysh> `), exits on `exit` or Ctrl-D
- Runs any program on your `PATH` (`ls`, `cat`, `grep`, ...)
- Builtins: `cd`, `exit`, `help`
- Pipelines of any length: `ls -l | grep .c | wc -l`
- I/O redirection: `<`, `>`, `>>`
- Ctrl-C stops the running command, not the shell

## Build & run
```sh
make        # compiles shell.c into ./mysh
./mysh      # start the shell
make clean  # remove the binary
```

## Try it
```
mysh> echo hello
mysh> ls | wc -l
mysh> echo one > t.txt
mysh> echo two >> t.txt
mysh> sort -r < t.txt
mysh> cd ..
mysh> pwd
mysh> exit
```

## How it works (system calls used)
| Step | Call | Purpose |
|------|------|---------|
| Read input | `getline` | read one line from the user |
| New process | `fork` | create a child copy of the shell |
| Run program | `execvp` | replace the child with the program |
| Wait | `waitpid` | parent waits so the prompt prints after output |
| Builtin `cd` | `chdir` | must run in the shell itself |
| Pipes | `pipe`, `dup2` | connect one command's stdout to the next one's stdin |
| Redirection | `open`, `dup2` | point stdin/stdout at a file |

## Credits
Inspired by the "Let's build a shell!" workshop by Kamal Marhubi
(https://github.com/kamalmarhubi/shell-workshop).
