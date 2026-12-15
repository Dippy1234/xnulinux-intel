# SPDX-License-Identifier: GPL-2.0-only
# Build: make -C /lib/modules/$(uname -r)/build M=$PWD KBUILD_EXTRA_SYMBOLS=$PWD/../../fki-ko/Module.symvers
obj-m += fxk.o
fxk-y := fxk_main.o fxk_foreign.o fxk_world.o fxk_user.o
ccflags-y += -I$(src)/../../fki-ko
asflags-y += -I$(src)/../../fki-ko

# fxk_foreign.c runs with GS = the foreign kernel's own per-CPU data: nothing in it may reach for Linux's %gs
CFLAGS_fxk_foreign.o += -fno-stack-protector
CFLAGS_REMOVE_fxk_foreign.o += $(CC_FLAGS_FTRACE) $(PADDING_CFLAGS)
KASAN_SANITIZE_fxk_foreign.o := n
KCSAN_SANITIZE_fxk_foreign.o := n
KMSAN_SANITIZE_fxk_foreign.o := n
UBSAN_SANITIZE_fxk_foreign.o := n
KCOV_INSTRUMENT_fxk_foreign.o := n

# Stack switches, iretq to another privilege level, and a user program in .rodata
OBJECT_FILES_NON_STANDARD_fxk_world.o := y
OBJECT_FILES_NON_STANDARD_fxk_user.o := y
