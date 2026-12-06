UNAME := $(shell uname -s)

ifeq ($(UNAME),Darwin)
CC = clang
CFLAGS = -O2 -Wall -Wextra -std=gnu11 -D_DARWIN_C_SOURCE
CPPFLAGS = -I/opt/homebrew/include -I.
LDFLAGS = -L/opt/homebrew/lib -lcurl-impersonate -lpthread
else
CC = gcc
CFLAGS = -O2 -Wall -Wextra -std=gnu11 -D_GNU_SOURCE \
         -Wno-format-truncation -Wno-unused-result
CPPFLAGS = -Ideps/include -I.
LDFLAGS = -Ldeps/lib -lcurl-impersonate -lssl -lcrypto -lpthread
endif

SRCS = main.c json.c tok.c pool.c claude.c gemini.c geminiweb.c acp.c oauth.c chatgpt.c tagged.c proxy.c order.c mcp.c
OBJS = $(SRCS:.c=.o) order_json.o
.DEFAULT_GOAL := ctok

# embed order.json as a C string literal (one literal per line)
order_json.c: order.json
	{ printf 'const char ctok_order_json[] =\n'; \
	  awk '{ gsub(/\\/,"\\\\"); gsub(/"/,"\\\""); printf "\"%s\\n\"\n", $$0 }' order.json; \
	  printf ';\n'; } > $@

ctok: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) order_json.c ctok

install: ctok
	rm -f $(HOME)/.claude-pool/bin/ctok
	cp ctok $(HOME)/.claude-pool/bin/ctok

.PHONY: clean install
