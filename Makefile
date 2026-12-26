CC := cc
CFLAGS := -Wall -Wextra

echo: src/main.c
	$(CC) $^ -o $@ $(CFLAGS)
