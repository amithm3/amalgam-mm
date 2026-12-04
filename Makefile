CC      ?= cc
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE
CORE    := core/json.c core/load.c core/resolve.c core/layout.c core/apply.c core/library.c core/state.c
HDRS    := core/amm.h core/json.h

all: bin/ammcheck bin/ammserve

bin/ammcheck: $(CORE) $(HDRS) tools/ammcheck.c
	@mkdir -p bin
	$(CC) $(CFLAGS) -o $@ $(CORE) tools/ammcheck.c

host/ui_html.h: ui/index.html tools/embed.py
	python3 tools/embed.py ui/index.html $@ UI_HTML

bin/ammserve: $(CORE) $(HDRS) host/server.c host/server.h host/ui_html.h tools/ammserve.c
	@mkdir -p bin
	$(CC) $(CFLAGS) -o $@ $(CORE) host/server.c tools/ammserve.c

# The core and server must also build for the PS5 host: PS5_PAYLOAD_SDK=/path make ps5-core
ps5-core: $(CORE) host/server.c host/ui_html.h
	@test -n "$(PS5_PAYLOAD_SDK)" || (echo "set PS5_PAYLOAD_SDK"; exit 1)
	@mkdir -p bin/ps5
	for f in $(CORE) host/server.c; do clang -target x86_64-sie-ps5 -isysroot $(PS5_PAYLOAD_SDK) -isystem $(PS5_PAYLOAD_SDK)/target/include \
	  -std=c11 -O2 -Wall -Wextra -Werror -fno-stack-protector -fno-plt -c $$f -o bin/ps5/$$(basename $$f .c).o || exit 1; done

# UI preview on this machine, over a scratch copy of the plugins and a scratch settings file
serve: bin/ammserve
	@mkdir -p .serve && cp -R plugins .serve/ 2>/dev/null; bin/ammserve -p .serve/plugins -s .serve/settings.json

test: bin/ammcheck bin/ammserve
	tests/run.sh
	tests/api.sh

clean:
	rm -rf bin host/ui_html.h .serve

.PHONY: all ps5-core serve test clean
