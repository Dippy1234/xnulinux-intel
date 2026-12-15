# SPDX-License-Identifier: GPL-2.0-only
# Build: make -C /lib/modules/$(uname -r)/build M=$PWD KBUILD_EXTRA_SYMBOLS=$PWD/../../fki-ko/Module.symvers
obj-m += xnu86.o
xnu86-y := xnu86_main.o xnu86_foreign.o fxk_world.o
ccflags-y += -I$(src)/../../fki-ko -I$(src)/../fxk -I$(src)/../include
asflags-y += -I$(src)/../../fki-ko -I$(src)/../fxk

# xnu86_foreign.c runs in the foreign world (GS is not Linux's): nothing in it may reach for Linux's %gs
CFLAGS_xnu86_foreign.o += -fno-stack-protector
CFLAGS_REMOVE_xnu86_foreign.o += $(CC_FLAGS_FTRACE) $(PADDING_CFLAGS)
KASAN_SANITIZE_xnu86_foreign.o := n
KCSAN_SANITIZE_xnu86_foreign.o := n
KMSAN_SANITIZE_xnu86_foreign.o := n
UBSAN_SANITIZE_xnu86_foreign.o := n
KCOV_INSTRUMENT_xnu86_foreign.o := n
OBJECT_FILES_NON_STANDARD_fxk_world.o := y
