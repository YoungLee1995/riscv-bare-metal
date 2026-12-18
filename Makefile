# SPDX-License-Identifier: GPL-2.0-or-later
.PHONY: all test
all:
	./build.sh

test: all
	./tests/run.sh
