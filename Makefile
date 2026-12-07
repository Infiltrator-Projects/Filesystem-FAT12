.DEFAULT_GOAL := all
PYTHON ?= python3
WIDTH := $(shell cat standalone/WIDTH)
MODULE := FAT$(WIDTH).so
QUALIFY := build/fat$(WIDTH)-qualification
.PHONY: all check interoperability namespace-audit release clean qualify-new stress-new concurrent-new exchange-new
all:
	CC="$(CC)" bash standalone/native-package.sh compile portable build/$(MODULE)
$(QUALIFY): tests/qualify_fat.c | all
	mkdir -p build
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 -I src/infiltratr-common/include -o $@ $< -ldl -pthread
check: $(QUALIFY)
	$(QUALIFY) ./build/$(MODULE) $(WIDTH) --check
release:
	bash standalone/native-package.sh release
clean:
	rm -rf build dist

# Independent oracles are test-only tools. Run explicitly on disposable images.
interoperability: $(QUALIFY)
	$(PYTHON) tests/oracle.py build/$(MODULE) $(WIDTH) $(QUALIFY) exchange
namespace-audit: $(QUALIFY)
	$(PYTHON) tests/oracle.py build/$(MODULE) $(WIDTH) $(QUALIFY) corruption
qualify-new: check
stress-new: $(QUALIFY)
	$(QUALIFY) ./build/$(MODULE) $(WIDTH) --stress
concurrent-new: $(QUALIFY)
	$(QUALIFY) ./build/$(MODULE) $(WIDTH) --concurrent
exchange-new: $(QUALIFY)
	sh tests/exchange-new.sh $(WIDTH) $(QUALIFY) build/$(MODULE)
