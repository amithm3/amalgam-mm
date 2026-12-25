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
PLUGINS_BUNDLED := amalgam-mm vi-patch vicetuner amalgam lpz-framegen ps5-mvfg
AMM_VERSION     ?= $(shell git describe --tags --always --dirty 2>/dev/null || echo dev)
host/ps5/bundle.h: registry/builds.json registry/features.json $(foreach p,$(PLUGINS_BUNDLED),plugins/$(p)/manifest.json) tools/bundle.py
	python3 tools/bundle.py $@ registry/builds.json=registry/builds.json registry/features.json=registry/features.json \
	  $(foreach p,$(PLUGINS_BUNDLED),plugins/$(p)/manifest.json=plugins/$(p)/manifest.json)
# gk's frame-generation engine: Amalgam v0.10.6, fetched from its release and checked
ENGINE_URL    := https://github.com/amithm3/amalgam/releases/download/v0.10.6/amalgam.elf
ENGINE_SHA256 := 1090cdc4033a7cfd6c673b8903ce14490814a0823955a61c34c24b6fe0cce6c5
engines/amalgam-engine.elf:
	@mkdir -p engines
	curl -sL -o $@.tmp $(ENGINE_URL)
	@echo "$(ENGINE_SHA256)  $@.tmp" | shasum -a 256 -c - >/dev/null || (rm -f $@.tmp; echo "engine checksum mismatch"; exit 1)
	mv $@.tmp $@

# The same engine for GTA VI 01.003.001: Amalgam v0.10.6 with patches/amalgam-01.003.001.patch, built with its
# build_amalgam.sh and attached to this repo's v0.3.0 release
ENGINE3_SHA256 := 2e1d0bd107d1ba730baf09c3218906ad1a9435c388fd570c1ddc9ca8bb62e96e
engines/amalgam-engine-01.003.001.elf:
	@mkdir -p engines
	gh release download v0.3.0 -R amithm3/amalgam-mm -p $(notdir $@) -O $@.tmp   # gh: this repo is private
	@echo "$(ENGINE3_SHA256)  $@.tmp" | shasum -a 256 -c - >/dev/null || (rm -f $@.tmp; echo "engine checksum mismatch"; exit 1)
	mv $@.tmp $@

# LPZ's frame-generation engine: LPZ Framegen v1.3.3, fetched from its release and checked
LPZ_URL    := https://github.com/Lilpez/LPZ-Framegen/releases/download/v1.3.3/lpz_framegen.elf
LPZ_SHA256 := 5eec7e41b02d955b07a0c2c146a424a6ba47f5770d4c8f8e2ed782cbdfada04b
engines/lpz-engine.elf:
	@mkdir -p engines
	curl -sL -o $@.tmp $(LPZ_URL)
	@echo "$(LPZ_SHA256)  $@.tmp" | shasum -a 256 -c - >/dev/null || (rm -f $@.tmp; echo "engine checksum mismatch"; exit 1)
	mv $@.tmp $@

# ps5-mvfg's frame-generation engine: v0.9 auto-mvfg120.elf (one file for PS5 and PS5 Pro), fetched and checked
MVFG_URL    := https://github.com/Swordpdf/ps5-mvfg/releases/download/v0.9/auto-mvfg120.elf
MVFG_SHA256 := b951778e8807ce9f00bb077ce418446aa9c10b4f4e3f8f6ddc8b99704ecd514e
engines/mvfg-engine.elf:
	@mkdir -p engines
	curl -sL -o $@.tmp $(MVFG_URL)
	@echo "$(MVFG_SHA256)  $@.tmp" | shasum -a 256 -c - >/dev/null || (rm -f $@.tmp; echo "engine checksum mismatch"; exit 1)
	mv $@.tmp $@

# ViceTuner's frame-generation engine: ViceTuner v2.1.0, fetched from its release and checked
VICETUNER_URL    := https://github.com/HSgod/ps5-fpsunlocker-gta6/releases/download/v2.1.0/ViceTuner_v2.1.0.elf
VICETUNER_SHA256 := 96fa56c7915721136f6270efa15aefb833fe765363f57b12b42246f78c16a505
engines/vicetuner-engine.elf:
	@mkdir -p engines
	curl -sL -o $@.tmp $(VICETUNER_URL)
	@echo "$(VICETUNER_SHA256)  $@.tmp" | shasum -a 256 -c - >/dev/null || (rm -f $@.tmp; echo "engine checksum mismatch"; exit 1)
	mv $@.tmp $@

host/ps5/tab_code.h: tools/mktab_code.py
	python3 tools/mktab_code.py $@
ps5: $(CORE) $(HDRS) host/server.c host/server.h host/ui_html.h host/ps5/main.c host/ps5/bundle.h host/ps5/tab.c host/ps5/tab.h host/ps5/tab_code.h host/ps5/engine.c host/ps5/engine.h host/ps5/engine.S host/ps5/xmem.c host/ps5/xmem.h engines/amalgam-engine.elf engines/amalgam-engine-01.003.001.elf engines/lpz-engine.elf engines/vicetuner-engine.elf
	@test -n "$(PS5_PAYLOAD_SDK)" || (echo "set PS5_PAYLOAD_SDK"; exit 1)
	@mkdir -p bin
	clang --sysroot=$(PS5_PAYLOAD_SDK) -target x86_64-sie-ps5 -isysroot $(PS5_PAYLOAD_SDK) -isystem $(PS5_PAYLOAD_SDK)/target/include \
	  -L $(PS5_PAYLOAD_SDK)/target/lib -fno-stack-protector -fno-plt -femulated-tls -std=c11 -O2 -Wall -Wextra -Werror \
	  -DAMM_VERSION='"$(AMM_VERSION)"' -o bin/amalgam-mm.elf $(CORE) host/server.c host/ps5/main.c host/ps5/tab.c host/ps5/engine.c host/ps5/xmem.c host/ps5/engine.S \
	  $(PS5_PAYLOAD_SDK)/target/lib/crt1.o -lc -lkernel_web -lSceLibcInternal -lSceNet -lSceNotification

# UI preview on this machine, over a scratch copy of the plugins and a scratch settings file
serve: bin/ammserve
	@mkdir -p .serve && cp -R plugins .serve/ 2>/dev/null; bin/ammserve -p .serve/plugins -s .serve/settings.json

test: bin/ammcheck bin/ammserve
	tests/run.sh
	tests/api.sh
	tests/engine_test.sh

clean:
	rm -rf bin host/ui_html.h host/ps5/bundle.h host/ps5/tab_code.h .serve

.PHONY: all ps5 ps5-core serve test clean
