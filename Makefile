CC      = cc
CFLAGS  = -Wall -Wextra -std=c99 -g

mysh: shell.c
	$(CC) $(CFLAGS) -o mysh shell.c

run: mysh
	./mysh

clean:
	rm -f mysh

.PHONY: run clean
