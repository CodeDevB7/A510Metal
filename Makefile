# SPDX-License-Identifier: MIT
CC ?= clang
CFLAGS = -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -O2

KERNEL_SRCS = \
	kernel/Msm8956GpuPower.c \
	kernel/Msm8956GpuSmmu.c \
	kernel/NativeAdrenoA510Core.c \
	kernel/NativeAdrenoA510Dispatch.c

VULKAN_SRCS = \
	vulkan-a510/a510_knl.c \
	vulkan-a510/a510_knl_darwin.c \
	vulkan-a510/a510_compute_pm4.c

.PHONY: test clean

test: build/test_a510_kernel build/test_a510_e2e
	./build/test_a510_kernel
	./build/test_a510_e2e

build/test_a510_kernel: tests/test_a510_kernel_host.c $(KERNEL_SRCS)
	@mkdir -p build
	$(CC) $(CFLAGS) $^ -o $@

build/test_a510_e2e: tests/test_a510_end_to_end_host.c $(KERNEL_SRCS) $(VULKAN_SRCS)
	@mkdir -p build
	$(CC) $(CFLAGS) $^ -o $@

clean:
	rm -rf build/test_a510_kernel build/test_a510_e2e
