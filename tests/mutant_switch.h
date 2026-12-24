// SPDX-License-Identifier: GPL-3.0-or-later
//
// Force-included by make MUTANTS=1 into a tree scripts/mutant_switches.py rewrote.
#pragma once
inline constexpr int kMutantSlots = 200000;
extern unsigned char helix_mutant_hits[kMutantSlots];
extern int helix_mutant_active;
#define HM(n) (helix_mutant_hits[n] = 1, helix_mutant_active == (n))
