# SPDX-License-Identifier: GPL-2.0-only
obj-m += fki.o
fki-y := fki_common.o fki_hostcall.o fki_chan.o
fki-$(CONFIG_ARM64) += fki_arm64.o
fki-$(CONFIG_X86_64) += fki_x86_64.o fki_x86_stack.o fki_foreign.o
# fki_run_on_stack switches stacks on purpose
OBJECT_FILES_NON_STANDARD_fki_x86_stack.o := y
