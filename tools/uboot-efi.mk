# SPDX-License-Identifier: MPL-2.0
# Supplement scripts/Makefile.build in U-Boot 2025.01. See
# docs/incremental-generators.md for the invocation and supported layout.
ifeq ($(obj),lib/efi_selftest)
# The .efi targets are registered, but the .o files that produce them are
# missing from targets. Let Kbuild evaluate its own flags and prerequisites.
omktr_efi_cmds := $(foreach app,return exit exception,$(obj)/.efi_selftest_miniapp_$(app).o.cmd)
include $(filter-out $(cmd_files),$(wildcard $(omktr_efi_cmds)))
endif
