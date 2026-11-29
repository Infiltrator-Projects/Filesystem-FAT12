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
	$(PYTHON) standalone/release.py release
clean:
	rm -rf build dist

# Independent oracles are test-only tools. Run explicitly on disposable images.
interoperability: check
	bash tests/independent_exchange.sh build/$(MODULE) $(WIDTH) build/fat$(WIDTH)-independent-test

# Separate differential corruption gate; never reports missed damage as success.
namespace-audit: check
	bash tests/independent_namespace.sh build/$(MODULE) $(WIDTH) build/fat$(WIDTH)-independent-test
