CC      ?= cc
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE
CORE    := core/json.c core/load.c core/resolve.c core/layout.c core/apply.c

all: bin/ammcheck

bin/ammcheck: $(CORE) core/amm.h core/json.h tools/ammcheck.c
	@mkdir -p bin
	$(CC) $(CFLAGS) -o $@ $(CORE) tools/ammcheck.c

# The core must also build for the PS5 host: PS5_PAYLOAD_SDK=/path make ps5-core
ps5-core: $(CORE)
	@test -n "$(PS5_PAYLOAD_SDK)" || (echo "set PS5_PAYLOAD_SDK"; exit 1)
	@mkdir -p bin/ps5
	for f in $(CORE); do clang -target x86_64-sie-ps5 -isysroot $(PS5_PAYLOAD_SDK) -isystem $(PS5_PAYLOAD_SDK)/target/include \
	  -std=c11 -O2 -Wall -Wextra -Werror -fno-stack-protector -fno-plt -c $$f -o bin/ps5/$$(basename $$f .c).o || exit 1; done

test: bin/ammcheck
	tests/run.sh

clean:
	rm -rf bin

.PHONY: all ps5-core test clean
