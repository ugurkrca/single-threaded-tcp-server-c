CC=gcc
CFLAGS=-Wall -Wextra -std=c11 -pedantic
TARGETS=hogwarts wizard professor

all: $(TARGETS)

hogwarts: hogwarts.c
	$(CC) $(CFLAGS) -o hogwarts hogwarts.c

wizard: wizard.c
	$(CC) $(CFLAGS) -o wizard wizard.c

professor: professor.c
	$(CC) $(CFLAGS) -o professor professor.c

clean:
	rm -f $(TARGETS) *.o server.log
