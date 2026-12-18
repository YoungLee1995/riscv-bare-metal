# SPDX-License-Identifier: GPL-2.0-or-later
.PHONY: all test numen numen-test
ifneq ($(wildcard config-host.mak),)
all:
	ninja qemu-system-riscv32 qemu-system-riscv64
else
all:
	./build.sh

test: all
	./bare-tests/run.sh

numen: all
	./integration/build-bridge.sh

numen-test:
	./integration/run-tests.sh
endif
