CC     = cc
CFLAGS = -Wall -Wextra -std=c99 -O2

evote: server.c
	$(CC) $(CFLAGS) -o evote server.c

run: evote
	./evote

# wipe saved votes/voters/log to start a fresh demo
clean-data:
	rm -f voting_data.txt audit_log.txt

clean:
	rm -f evote

.PHONY: run clean clean-data
