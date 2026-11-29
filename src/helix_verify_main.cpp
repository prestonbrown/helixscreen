// SPDX-License-Identifier: GPL-3.0-or-later
// Entry point of helix-verify (mk/verify.mk); the command line lives in
// src/update/helix_verify.cpp.

#include "system/helix_verify.h"

int main(int argc, char** argv) {
    return helix::verify_cli::helix_verify_main(argc, argv);
}
