#pragma once

#include "base.h"

// Fast-boot BIOS patching.
//
// The PS1 kernel boot path copies the intro/bootmenu image from BFC18000h to
// 80030000h and jumps to it (ps1_docs/kernelbios/memory-map.md,
// ps1_docs/kernelbios/patches.md). The routine that performs that copy and
// launch matches the pattern searched here. Replacing its prologue with a
// short stub issues GP1(03h)=0 to enable the display
// (ps1_docs/gpu/display-control-commands-gp1.md) and returns to the kernel
// bootstrap, so the shell logo and license screens never run.
//
// These helpers only inspect and patch a caller-owned BIOS copy; the BIOS file
// on disk is never modified.

// Finds the shell-launch routine in a BIOS image and returns its ROM offset.
// Returns false when the expected pattern is not present.
bool fast_boot_find_shell_routine(u8 const* bios, iz len, iz* offset);

// Replaces the shell-launch routine at `offset` with the fast-boot stub.
// `offset` must come from fast_boot_find_shell_routine for the same image.
void fast_boot_patch_shell_routine(u8* bios, iz len, iz offset);
