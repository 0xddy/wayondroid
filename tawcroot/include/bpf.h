/* File-backed, guest-only network statistics maps for --init --fake-net. */
#pragma once
#include "dispatch.h"

long tawcroot_bpf_synchronize(void);
long tawcroot_bpf_setup(void);
long tawcroot_bpf(const tawcroot_syscall_args *args, ucontext_t *uc);
