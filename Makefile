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

# The PS5 host payload: PS5_PAYLOAD_SDK=/path make ps5   ->   bin/amalgam-mm.elf
PLUGINS_BUNDLED := amalgam-mm vi-patch hsgod-unlocker amalgam gk-lsfg lpz-framegen
AMM_VERSION     ?= $(shell git describe --tags --always --dirty 2>/dev/null || echo dev)
host/ps5/bundle.h: registry/builds.json registry/features.json $(foreach p,$(PLUGINS_BUNDLED),plugins/$(p)/manifest.json) tools/bundle.py
	python3 tools/bundle.py $@ registry/builds.json=registry/builds.json registry/features.json=registry/features.json \
	  $(foreach p,$(PLUGINS_BUNDLED),plugins/$(p)/manifest.json=plugins/$(p)/manifest.json)
host/ps5/tab_code.h: tools/mktab_code.py
	python3 tools/mktab_code.py $@
ps5: $(CORE) $(HDRS) host/server.c host/server.h host/ui_html.h host/ps5/main.c host/ps5/bundle.h host/ps5/tab.c host/ps5/tab.h host/ps5/tab_code.h
	@test -n "$(PS5_PAYLOAD_SDK)" || (echo "set PS5_PAYLOAD_SDK"; exit 1)
	@mkdir -p bin
	clang --sysroot=$(PS5_PAYLOAD_SDK) -target x86_64-sie-ps5 -isysroot $(PS5_PAYLOAD_SDK) -isystem $(PS5_PAYLOAD_SDK)/target/include \
	  -L $(PS5_PAYLOAD_SDK)/target/lib -fno-stack-protector -fno-plt -femulated-tls -std=c11 -O2 -Wall -Wextra -Werror \
	  -DAMM_VERSION='"$(AMM_VERSION)"' -o bin/amalgam-mm.elf $(CORE) host/server.c host/ps5/main.c host/ps5/tab.c \
	  $(PS5_PAYLOAD_SDK)/target/lib/crt1.o -lc -lkernel_web -lSceLibcInternal -lSceNet -lSceNotification

# UI preview on this machine, over a scratch copy of the plugins and a scratch settings file
serve: bin/ammserve
	@mkdir -p .serve && cp -R plugins .serve/ 2>/dev/null; bin/ammserve -p .serve/plugins -s .serve/settings.json

test: bin/ammcheck bin/ammserve
	tests/run.sh
	tests/api.sh

clean:
	rm -rf bin host/ui_html.h host/ps5/bundle.h host/ps5/tab_code.h .serve

.PHONY: all ps5 ps5-core serve test clean
