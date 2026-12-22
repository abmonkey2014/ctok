UNAME := $(shell uname -s)

# Android NDK cross build:
#   make TARGET=android ANDROID_ABI=arm64 ANDROID_NDK_HOME=/path/to/ndk
# ANDROID_ABI: arm32 (armeabi-v7a) | arm64 (arm64-v8a) | x86 | x64
ifeq ($(TARGET),android)
NDK_ROOT := $(or $(ANDROID_NDK_HOME),$(ANDROID_NDK_ROOT),$(firstword $(wildcard $(HOME)/Library/Android/sdk/ndk/* $(HOME)/Android/Sdk/ndk/*)))
ifeq ($(strip $(NDK_ROOT)),)
$(error ANDROID_NDK_HOME must point at an Android NDK install)
endif
NDK_HOST := $(firstword $(wildcard $(NDK_ROOT)/toolchains/llvm/prebuilt/*))
ANDROID_API ?= 24
ifeq ($(ANDROID_ABI),arm32)
ANDROID_TRIPLE = armv7a-linux-androideabi
else ifeq ($(ANDROID_ABI),arm64)
ANDROID_TRIPLE = aarch64-linux-android
else ifeq ($(ANDROID_ABI),x86)
ANDROID_TRIPLE = i686-linux-android
else ifeq ($(ANDROID_ABI),x64)
ANDROID_TRIPLE = x86_64-linux-android
else
$(error ANDROID_ABI must be arm32, arm64, x86 or x64)
endif
CC = $(NDK_HOST)/bin/$(ANDROID_TRIPLE)$(ANDROID_API)-clang
ANDROID_LDFLAGS = -Wl,-z,max-page-size=16384
CFLAGS = -O2 -Wall -Wextra -std=gnu11 -D_GNU_SOURCE -fPIC \
         -Wno-format-truncation -Wno-unused-result -DCTOK_MIN_CRYPTO
CPPFLAGS = -Ideps/include -I.
LDFLAGS = -Ldeps/lib -lcurl-impersonate -ldl -lm $(ANDROID_LDFLAGS)
SHLIB_EXT = so
SHLIB_FLAGS = -shared -Wl,-soname,$(notdir $@) $(ANDROID_LDFLAGS)
EXE_FLAGS = -pie $(ANDROID_LDFLAGS)
RPATH_FLAGS = -Wl,-rpath,'$$ORIGIN/src' -Wl,-rpath,'$$ORIGIN'
PROV_RPATH = -Wl,-rpath,'$$ORIGIN/..' -Wl,-rpath,'$$ORIGIN/../src'
RUNTIME_LIBS =
else ifeq ($(UNAME),Darwin)
CC = clang
CFLAGS = -O2 -Wall -Wextra -std=gnu11 -D_DARWIN_C_SOURCE -fPIC
CPPFLAGS = -I/opt/homebrew/include -I.
LDFLAGS = -L/opt/homebrew/lib -lcurl-impersonate -lpthread -lssl -lcrypto -Wl,-rpath,/opt/homebrew/lib
OPENSSL_PREFIX := $(firstword $(wildcard /opt/homebrew/opt/openssl@3 /usr/local/opt/openssl@3))
ifneq ($(OPENSSL_PREFIX),)
CPPFLAGS += -I$(OPENSSL_PREFIX)/include
LDFLAGS += -L$(OPENSSL_PREFIX)/lib -Wl,-rpath,$(OPENSSL_PREFIX)/lib
endif
SHLIB_EXT = dylib
SHLIB_FLAGS = -dynamiclib -Wl,-install_name,@rpath/$(notdir $@)
EXE_FLAGS =
RPATH_FLAGS = -Wl,-rpath,@loader_path/src -Wl,-rpath,@loader_path
# provider dylibs live in libs/; core lives in src/ (repo) or bin/ (installed)
PROV_RPATH = -Wl,-rpath,@loader_path/.. -Wl,-rpath,@loader_path/../src
RUNTIME_LIBS =
else
CC = gcc
CFLAGS = -O2 -Wall -Wextra -std=gnu11 -D_GNU_SOURCE -fPIC \
         -Wno-format-truncation -Wno-unused-result
CPPFLAGS = -Ideps/include -I.
LDFLAGS = -Ldeps/lib -lcurl-impersonate -lssl -lcrypto -lpthread
SHLIB_EXT = so
SHLIB_FLAGS = -shared
EXE_FLAGS =
RPATH_FLAGS = -Wl,-rpath,'$$ORIGIN/src' -Wl,-rpath,'$$ORIGIN'
PROV_RPATH = -Wl,-rpath,'$$ORIGIN/..' -Wl,-rpath,'$$ORIGIN/../src'
RUNTIME_LIBS = runtime-libs
runtime-libs:
	cp -n deps/lib/libcurl-impersonate* $(OUT)/ 2>/dev/null || true
endif

OUT = src
LIBS_DIR = libs

# SwiftUI frontend (optional — needs swiftc from Xcode CLT)
SWIFTC := $(shell command -v swiftc 2>/dev/null)
GUI_LIB = macos/libctok_gui.dylib
APP = CtOk.app

CORE_OBJS = $(OUT)/json.o $(OUT)/tok.o $(OUT)/crypto_min.o $(OUT)/order.o $(OUT)/order_json.o \
            $(OUT)/pool.o $(OUT)/acct.o $(OUT)/prov.o $(OUT)/guard.o
TAGGED_OBJS = $(OUT)/tagged.o
PROXY_OBJS = $(OUT)/proxy.o $(OUT)/mcp.o $(OUT)/toolbridge.o $(OUT)/toolkit.o
MAIN_OBJS = $(OUT)/main.o

# translator providers: each builds its own dylib under libs/, dlopen'd by prov.c
PROV_NAMES = claude gemini acp oauth chatgpt openai aimode
PROV_OBJS_claude = $(OUT)/claude.o
PROV_OBJS_gemini = $(OUT)/gemini.o $(OUT)/geminiweb.o
PROV_OBJS_acp = $(OUT)/acp.o
PROV_OBJS_oauth = $(OUT)/oauth.o
PROV_OBJS_chatgpt = $(OUT)/chatgpt.o
PROV_OBJS_openai = $(OUT)/openai.o
PROV_OBJS_aimode = $(OUT)/aimode.o

HTTPSERV_LIB = $(OUT)/libctok_httpserv.$(SHLIB_EXT)
CORE_LIB = $(OUT)/libctok_core.$(SHLIB_EXT)
TAGGED_LIB = $(OUT)/libctok_tagged.$(SHLIB_EXT)
PROXY_LIB = $(OUT)/libctok_proxy.$(SHLIB_EXT)
PROV_LIBS = $(addprefix $(LIBS_DIR)/libctok_prov_,$(addsuffix .$(SHLIB_EXT),$(PROV_NAMES)))
LIBS = $(HTTPSERV_LIB) $(CORE_LIB) $(TAGGED_LIB) $(PROXY_LIB)
OBJS = $(CORE_OBJS) $(TAGGED_OBJS) $(PROXY_OBJS) $(MAIN_OBJS) \
       $(PROV_OBJS_claude) $(PROV_OBJS_gemini) $(PROV_OBJS_acp) \
       $(PROV_OBJS_oauth) $(PROV_OBJS_chatgpt) $(PROV_OBJS_openai) \
       $(PROV_OBJS_aimode)

.DEFAULT_GOAL := ctok

$(OUT) $(LIBS_DIR):
	mkdir -p $@

# embed order.json as a C string literal (one literal per line)
$(OUT)/order_json.c: order.json | $(OUT)
	{ printf 'const char ctok_order_json[] =\n'; \
	  awk '{ gsub(/\\/,"\\\\"); gsub(/"/,"\\\""); printf "\"%s\\n\"\n", $$0 }' order.json; \
	  printf ';\n'; } > $@

$(OUT)/order_json.o: $(OUT)/order_json.c | $(OUT)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

# raw HTTP/1.1 server core — standalone, no ctok deps, rarely rebuilt
$(OUT)/httpserv.o: httpserver/httpserv.c httpserver/httpserv.h | $(OUT)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

$(HTTPSERV_LIB): $(OUT)/httpserv.o | $(OUT)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(OUT)/httpserv.o $(LDFLAGS) $(RPATH_FLAGS)

$(CORE_LIB): $(CORE_OBJS)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(CORE_OBJS) $(LDFLAGS)

$(TAGGED_LIB): $(TAGGED_OBJS) $(CORE_LIB)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(TAGGED_OBJS) -L$(OUT) -lctok_core $(RPATH_FLAGS)

$(PROXY_LIB): $(PROXY_OBJS) $(CORE_LIB) $(TAGGED_LIB) $(HTTPSERV_LIB)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(PROXY_OBJS) -L$(OUT) -lctok_core -lctok_tagged -lctok_httpserv $(LDFLAGS) $(RPATH_FLAGS)

$(LIBS_DIR)/libctok_prov_claude.$(SHLIB_EXT): $(PROV_OBJS_claude) $(CORE_LIB) | $(LIBS_DIR)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(PROV_OBJS_claude) -L$(OUT) -lctok_core $(LDFLAGS) $(PROV_RPATH)

$(LIBS_DIR)/libctok_prov_gemini.$(SHLIB_EXT): $(PROV_OBJS_gemini) $(CORE_LIB) | $(LIBS_DIR)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(PROV_OBJS_gemini) -L$(OUT) -lctok_core $(LDFLAGS) $(PROV_RPATH)

$(LIBS_DIR)/libctok_prov_acp.$(SHLIB_EXT): $(PROV_OBJS_acp) $(CORE_LIB) | $(LIBS_DIR)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(PROV_OBJS_acp) -L$(OUT) -lctok_core $(LDFLAGS) $(PROV_RPATH)

$(LIBS_DIR)/libctok_prov_oauth.$(SHLIB_EXT): $(PROV_OBJS_oauth) $(CORE_LIB) | $(LIBS_DIR)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(PROV_OBJS_oauth) -L$(OUT) -lctok_core $(LDFLAGS) $(PROV_RPATH)

$(LIBS_DIR)/libctok_prov_chatgpt.$(SHLIB_EXT): $(PROV_OBJS_chatgpt) $(CORE_LIB) | $(LIBS_DIR)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(PROV_OBJS_chatgpt) -L$(OUT) -lctok_core $(LDFLAGS) $(PROV_RPATH)

$(LIBS_DIR)/libctok_prov_openai.$(SHLIB_EXT): $(PROV_OBJS_openai) $(CORE_LIB) | $(LIBS_DIR)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(PROV_OBJS_openai) -L$(OUT) -lctok_core $(LDFLAGS) $(PROV_RPATH)

$(LIBS_DIR)/libctok_prov_aimode.$(SHLIB_EXT): $(PROV_OBJS_aimode) $(CORE_LIB) | $(LIBS_DIR)
	$(CC) $(CFLAGS) $(SHLIB_FLAGS) -o $@ $(PROV_OBJS_aimode) -L$(OUT) -lctok_core $(LDFLAGS) $(PROV_RPATH)

ctok: $(MAIN_OBJS) $(LIBS) $(PROV_LIBS) $(RUNTIME_LIBS)
	$(CC) $(CFLAGS) -o $@ $(MAIN_OBJS) -L$(OUT) -lctok_core -lctok_tagged -lctok_proxy -lctok_httpserv $(LDFLAGS) $(RPATH_FLAGS) $(EXE_FLAGS)

$(OUT)/%.o: %.c | $(OUT)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

clean:
	rm -rf $(OUT) $(LIBS_DIR) ctok

install: ctok $(PROV_LIBS)
	rm -rf $(HOME)/.claude-pool/bin/libs
	mkdir -p $(HOME)/.claude-pool/bin/libs
	rm -f $(HOME)/.claude-pool/bin/ctok $(HOME)/.claude-pool/bin/libctok_*.$(SHLIB_EXT)
	cp ctok $(LIBS) $(HOME)/.claude-pool/bin/
	cp $(PROV_LIBS) $(HOME)/.claude-pool/bin/libs/
	if [ -f $(GUI_LIB) ]; then cp $(GUI_LIB) $(HOME)/.claude-pool/bin/; fi
ifneq ($(TARGET),android)
ifeq ($(UNAME),Linux)
	cp deps/lib/libcurl-impersonate* $(HOME)/.claude-pool/bin/
endif
endif

# calm build: compiles out the guard protections (anti-debug, injector
# scanner, self-integrity, __RESTRICT); pool key machine-binding stays on.
# `make calm` cleans and rebuilds everything with -DCTOK_CALM.
calm: CFLAGS += -DCTOK_CALM
calm: clean ctok

# SwiftUI frontend dylib — dlopen'd by `ctok gui`; only built on demand
gui: $(GUI_LIB)

$(GUI_LIB): macos/CtOkGUI.swift
	@if [ -z "$(SWIFTC)" ]; then echo "swiftc not found — install Xcode CLT (xcode-select --install)"; exit 1; fi
	$(SWIFTC) -O -emit-library -emit-module -module-name CtOkGUI \
	  -o $@ macos/CtOkGUI.swift \
	  -Xlinker -install_name -Xlinker @rpath/libctok_gui.dylib

# CtOk.app — self-contained macOS app: launcher execs `ctok gui`, which
# loads the bundled libctok_gui.dylib. All dylibs sit under Contents/MacOS
# so the guard's image audit accepts them wherever the app is installed.
app: ctok $(PROV_LIBS) $(GUI_LIB)
	rm -rf $(APP)
	mkdir -p $(APP)/Contents/MacOS/src $(APP)/Contents/MacOS/libs
	cp ctok $(APP)/Contents/MacOS/ctok
	cp $(GUI_LIB) $(APP)/Contents/MacOS/
	cp $(OUT)/libctok_httpserv.$(SHLIB_EXT) $(OUT)/libctok_core.$(SHLIB_EXT) \
	   $(OUT)/libctok_tagged.$(SHLIB_EXT) $(OUT)/libctok_proxy.$(SHLIB_EXT) \
	   $(APP)/Contents/MacOS/src/
	cp $(PROV_LIBS) $(APP)/Contents/MacOS/libs/
	$(CC) -O2 -o $(APP)/Contents/MacOS/ctok-gui macos/app_launcher.c
	cp macos/Info.plist $(APP)/Contents/Info.plist
	@echo "built $(APP) — run: open $(APP)"

.PHONY: clean install calm runtime-libs gui app
