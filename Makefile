CC = clang
CFLAGS = -O2 -Wall -Wextra -std=gnu11 -D_DARWIN_C_SOURCE
CPPFLAGS = -I/opt/homebrew/include -I.
LDFLAGS = -L/opt/homebrew/lib -lcurl-impersonate -lpthread

SRCS = main.c json.c tok.c pool.c claude.c tagged.c proxy.c
OBJS = $(SRCS:.c=.o)

ctok: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) ctok

.PHONY: clean
