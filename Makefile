.DEFAULT_GOAL := all
PYTHON ?= python3
WIDTH := $(shell cat standalone/WIDTH)
MODULE := FAT$(WIDTH).so
.PHONY: all check interoperability namespace-audit release clean
all:
	$(PYTHON) standalone/build.py --profile portable --output build/$(MODULE)
check:
	$(PYTHON) standalone/build.py --profile portable --output build/$(MODULE) --check
release:
	bash standalone/native-package.sh release
clean:
	rm -rf build dist

# Independent oracles are test-only tools. Run explicitly on disposable images.
interoperability: check
	$(PYTHON) tests/oracle.py build/$(MODULE) $(WIDTH) build/fat$(WIDTH)-qualification exchange

# Separate differential corruption gate; never reports missed damage as success.
namespace-audit: check
	$(PYTHON) tests/oracle.py build/$(MODULE) $(WIDTH) build/fat$(WIDTH)-qualification corruption

.PHONY: qualify-new stress-new concurrent-new exchange-new
build/qualify_fat: tests/qualify_fat.c
	mkdir -p build
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 -I src/infiltratr-common/include -o $@ $< -ldl -pthread
qualify-new: all build/qualify_fat
	build/qualify_fat ./build/$(MODULE) $(WIDTH) --check
stress-new: build/qualify_fat
	build/qualify_fat ./build/$(MODULE) $(WIDTH) --stress
concurrent-new: build/qualify_fat
	build/qualify_fat ./build/$(MODULE) $(WIDTH) --concurrent
exchange-new: build/qualify_fat
	sh tests/exchange-new.sh $(WIDTH) build/qualify_fat build/$(MODULE)
