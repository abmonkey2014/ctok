UNAME := $(shell uname -s)

ifeq ($(UNAME),Darwin)
CC = clang
CFLAGS = -O2 -Wall -Wextra -std=gnu11 -D_DARWIN_C_SOURCE -fPIC
CPPFLAGS = -I/opt/homebrew/include -I.
LDFLAGS = -L/opt/homebrew/lib -lcurl-impersonate -lpthread
SHLIB_EXT = dylib
SHLIB_FLAGS = -dynamiclib -Wl,-install_name,@rpath/$(notdir $@)
RPATH_FLAGS = -Wl,-rpath,@loader_path/src -Wl,-rpath,@loader_path
else
CC = gcc
CFLAGS = -O2 -Wall -Wextra -std=gnu11 -D_GNU_SOURCE -fPIC \
         -Wno-format-truncation -Wno-unused-result
CPPFLAGS = -Ideps/include -I.
LDFLAGS = -Ldeps/lib -lcurl-impersonate -lssl -lcrypto -lpthread
SHLIB_EXT = so
SHLIB_FLAGS = -shared
RPATH_FLAGS = -Wl,-rpath,'$$ORIGIN/src' -Wl,-rpath,'$$ORIGIN'
endif

OUT = src

CORE_OBJS = $(OUT)/json.o $(OUT)/tok.o $(OUT)/order.o $(OUT)/order_json.o
TAGGED_OBJS = $(OUT)/tagged.o
PROV_OBJS = $(OUT)/pool.o $(OUT)/claude.o $(OUT)/gemini.o $(OUT)/geminiweb.o $(OUT)/acp.o $(OUT)/oauth.o $(OUT)/chatgpt.o $(OUT)/openai.o
PROXY_OBJS = $(OUT)/proxy.o $(OUT)/mcp.o
MAIN_OBJS = $(OUT)/main.o

CORE_LIB = $(OUT)/libctok_core.$(SHLIB_EXT)
TAGGED_LIB = $(OUT)/libctok_tagged.$(SHLIB_EXT)
PROV_LIB = $(OUT)/libctok_providers.$(SHLIB_EXT)
PROXY_LIB = $(OUT)/libctok_proxy.$(SHLIB_EXT)
LIBS = $(CORE_LIB) $(TAGGED_LIB) $(PROV_LIB) $(PROXY_LIB)
OBJS = $(CORE_OBJS) $(TAGGED_OBJS) $(PROV_OBJS) $(PROXY_OBJS) $(MAIN_OBJS)

.DEFAULT_GOAL := ctok

$(OUT):
	mkdir -p $(OUT)

# embed order.json as a C string literal (one literal per line)
$(OUT)/order_json.c: order.json | $(OUT)
	{ printf 'const char ctok_order_json[] =\n'; \
	  awk '{ gsub(/\\/,"\\\\"); gsub(/"/,"\\\""); printf "\"%s\\n\"\n", $$0 }' order.json; \
	  printf ';\n'; } > $@

$(OUT)/order_json.o: $(OUT)/order_json.c | $(OUT)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

$(CORE_LIB): $(CORE_OBJS)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(CORE_OBJS) $(LDFLAGS)

$(TAGGED_LIB): $(TAGGED_OBJS) $(CORE_LIB)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(TAGGED_OBJS) -L$(OUT) -lctok_core $(RPATH_FLAGS)

$(PROV_LIB): $(PROV_OBJS) $(CORE_LIB)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(PROV_OBJS) -L$(OUT) -lctok_core $(LDFLAGS) $(RPATH_FLAGS)

$(PROXY_LIB): $(PROXY_OBJS) $(CORE_LIB) $(TAGGED_LIB) $(PROV_LIB)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(PROXY_OBJS) -L$(OUT) -lctok_core -lctok_tagged -lctok_providers $(LDFLAGS) $(RPATH_FLAGS)

ctok: $(MAIN_OBJS) $(LIBS)
	$(CC) $(CFLAGS) -o $@ $(MAIN_OBJS) -L$(OUT) -lctok_core -lctok_tagged -lctok_providers -lctok_proxy $(LDFLAGS) $(RPATH_FLAGS)

$(OUT)/%.o: %.c | $(OUT)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

clean:
	rm -rf $(OUT) ctok

install: ctok
	rm -f $(HOME)/.claude-pool/bin/ctok $(HOME)/.claude-pool/bin/libctok_*.$(SHLIB_EXT)
	cp ctok $(LIBS) $(HOME)/.claude-pool/bin/

.PHONY: clean install
