# SPDX-License-Identifier: GPL-2.0-only
CC ?= cc
CLANG ?= clang
CFLAGS := -std=gnu17 -O2 -Wall -Wextra
BTF := build/$(shell uname -r)/vmlinux.h
BPF_FLAGS := -target bpf -g -O2 -Wall -Wextra -Wno-unused-parameter -mcpu=v3

.PHONY: all check variants
all: build/full/sched.bpf.o build/measure

$(BTF): /sys/kernel/btf/vmlinux
	@mkdir -p $(@D)
	bpftool btf dump file $< format c > $@.tmp
	mv $@.tmp $@

build/full/sched.bpf.o: src/policy.bpf.c src/job.h src/fair.h $(BTF)
	@mkdir -p $(@D)
	$(CLANG) $(BPF_FLAGS) -isystem $(dir $(BTF)) -c $< -o $@

build/measure: src/measure.c src/job.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $< -o $@ -lbpf

build/test: src/test.c src/job.h src/fair.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $< -o $@

check: build/test
	./build/test
	python3 bench/report.py

variants: all
	python3 bench/variants.py
	@set -e; for p in baseline proportional no_predict no_pref no_borrow no_serial no_retain no_local; do \
		$(CLANG) $(BPF_FLAGS) -isystem $(dir $(BTF)) -Isrc -c build/$$p/policy.bpf.c -o build/$$p/sched.bpf.o; \
	done
