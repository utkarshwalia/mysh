/*
 * mysh - a tiny Unix shell written in C.
 *
 * Features:
 *   - prompt + read a line (REPL loop)
 *   - run external programs with fork() + execvp() + waitpid()
 *   - builtins: cd, exit, help
 *   - pipelines of any length:   ls -l | grep .c | wc -l
 *   - redirection:                sort < in.txt > out.txt   /  echo hi >> log.txt
 *   - Ctrl-C kills the running command, not the shell
 *
 * Based on the ideas in the "Let's build a shell!" workshop
 * by Kamal Marhubi (github.com/kamalmarhubi/shell-workshop).
 */

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>

#define MAX_ARGS 64   /* max words in one command          */
#define MAX_CMDS 16   /* max commands in one pipeline      */

/* One command in a pipeline, e.g. "grep foo < in.txt" */
typedef struct {
    char *argv[MAX_ARGS]; /* program name + arguments, NULL-terminated */
    char *in_file;        /* file for "<"  (NULL if none) */
    char *out_file;       /* file for ">" or ">>" (NULL if none) */
    int   append;         /* 1 if ">>", 0 if ">" */
} Command;

/* ---------- Parsing ---------- */

/*
 * Split one pipeline segment (text between '|') into argv words
 * and pick out < > >> redirections.  Returns 0 on success, -1 on error.
 */
static int parse_command(char *segment, Command *cmd) {
    int argc = 0;
    memset(cmd, 0, sizeof *cmd);

    char *saveptr;
    char *tok = strtok_r(segment, " \t\n", &saveptr);
    while (tok != NULL) {
        if (strcmp(tok, "<") == 0 || strcmp(tok, ">") == 0 || strcmp(tok, ">>") == 0) {
            char *file = strtok_r(NULL, " \t\n", &saveptr);
            if (file == NULL) {
                fprintf(stderr, "mysh: missing file name after '%s'\n", tok);
                return -1;
            }
            if (tok[0] == '<') {
                cmd->in_file = file;
            } else {
                cmd->out_file = file;
                cmd->append = (tok[1] == '>');
            }
        } else {
            if (argc >= MAX_ARGS - 1) {
                fprintf(stderr, "mysh: too many arguments\n");
                return -1;
            }
            cmd->argv[argc++] = tok;
        }
        tok = strtok_r(NULL, " \t\n", &saveptr);
    }
    cmd->argv[argc] = NULL;   /* execvp needs a NULL-terminated array */
    return 0;
}

/*
 * Split the whole line on '|' and parse each piece.
 * Returns number of commands, 0 for an empty line, -1 on error.
 */
static int parse_line(char *line, Command cmds[]) {
    int n = 0;
    char *saveptr;
    char *segment = strtok_r(line, "|", &saveptr);
    while (segment != NULL) {
        if (n >= MAX_CMDS) {
            fprintf(stderr, "mysh: pipeline too long\n");
            return -1;
        }
        if (parse_command(segment, &cmds[n]) < 0)
            return -1;
        if (cmds[n].argv[0] == NULL) {          /* e.g. "ls | | wc" */
            if (n == 0 && strtok_r(NULL, "|", &saveptr) == NULL)
                return 0;                       /* just an empty line */
            fprintf(stderr, "mysh: syntax error near '|'\n");
            return -1;
        }
        n++;
        segment = strtok_r(NULL, "|", &saveptr);
    }
    return n;
}

/* ---------- Builtins ---------- */

/*
 * Builtins run INSIDE the shell process (no fork).
 * "cd" must be a builtin: a child process changing its own directory
 * would not change the shell's directory.
 * Returns 1 if the command was a builtin, 0 otherwise.
 */
static int run_builtin(Command *cmd) {
    char *name = cmd->argv[0];

    if (strcmp(name, "exit") == 0) {
        exit(cmd->argv[1] ? atoi(cmd->argv[1]) : 0);
    }
    if (strcmp(name, "cd") == 0) {
        char *dir = cmd->argv[1] ? cmd->argv[1] : getenv("HOME");
        if (dir == NULL || chdir(dir) != 0)
            perror("mysh: cd");
        return 1;
    }
    if (strcmp(name, "help") == 0) {
        printf("mysh - a tiny shell\n"
               "builtins: cd [dir], exit [code], help\n"
               "supports: pipes (|), redirection (<, >, >>)\n");
        return 1;
    }
    return 0;
}

/* ---------- Running commands ---------- */

/* In the child: hook up < and > files to stdin/stdout. */
static void apply_redirections(Command *cmd) {
    if (cmd->in_file) {
        int fd = open(cmd->in_file, O_RDONLY);
        if (fd < 0) { perror(cmd->in_file); _exit(1); }
        dup2(fd, STDIN_FILENO);
        close(fd);
    }
    if (cmd->out_file) {
        int flags = O_WRONLY | O_CREAT | (cmd->append ? O_APPEND : O_TRUNC);
        int fd = open(cmd->out_file, flags, 0644);
        if (fd < 0) { perror(cmd->out_file); _exit(1); }
        dup2(fd, STDOUT_FILENO);
        close(fd);
    }
}

/*
 * Run a pipeline of n commands: cmd0 | cmd1 | ... | cmd(n-1)
 *
 * For each command we fork a child. Between neighbours we create a pipe:
 *   child i writes into pipe i (stdout -> pipe write end)
 *   child i+1 reads from pipe i (stdin <- pipe read end)
 * The parent closes its copies of the pipe ends and waits for everyone.
 */
static void run_pipeline(Command cmds[], int n) {
    pid_t pids[MAX_CMDS];
    int prev_read = -1;               /* read end of the previous pipe */

    for (int i = 0; i < n; i++) {
        int fds[2] = { -1, -1 };
        if (i < n - 1 && pipe(fds) < 0) {   /* need a pipe to the next cmd */
            perror("mysh: pipe");
            return;
        }

        pid_t pid = fork();
        if (pid < 0) {
            perror("mysh: fork");
            return;
        }

        if (pid == 0) {
            /* ----- CHILD ----- */
            signal(SIGINT, SIG_DFL);         /* Ctrl-C should kill the child */

            if (prev_read != -1) {           /* read from previous command */
                dup2(prev_read, STDIN_FILENO);
                close(prev_read);
            }
            if (i < n - 1) {                 /* write to next command */
                close(fds[0]);
                dup2(fds[1], STDOUT_FILENO);
                close(fds[1]);
            }
            apply_redirections(&cmds[i]);

            execvp(cmds[i].argv[0], cmds[i].argv);
            /* execvp only returns if it failed */
            fprintf(stderr, "mysh: %s: %s\n", cmds[i].argv[0], strerror(errno));
            _exit(127);
        }

        /* ----- PARENT ----- */
        pids[i] = pid;
        if (prev_read != -1) close(prev_read);   /* done with old read end */
        if (i < n - 1) {
            close(fds[1]);                        /* parent never writes */
            prev_read = fds[0];                   /* next child reads this */
        }
    }

    /* Wait for all children so the prompt appears after their output. */
    for (int i = 0; i < n; i++) {
        int status;
        while (waitpid(pids[i], &status, 0) < 0 && errno == EINTR)
            ;
    }
}

/* ---------- Main loop (REPL) ---------- */

int main(void) {
    char *line = NULL;
    size_t cap = 0;
    Command cmds[MAX_CMDS];

    signal(SIGINT, SIG_IGN);   /* the shell itself ignores Ctrl-C */

    while (1) {
        printf("mysh> ");
        fflush(stdout);

        if (getline(&line, &cap, stdin) == -1) {   /* Ctrl-D / end of input */
            printf("\n");
            break;
        }

        int n = parse_line(line, cmds);
        if (n <= 0)
            continue;                              /* empty line or error */

        /* A single builtin (like cd) runs in the shell itself. */
        if (n == 1 && run_builtin(&cmds[0]))
            continue;

        run_pipeline(cmds, n);
    }

    free(line);
    return 0;
}
