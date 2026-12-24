# SPDX-License-Identifier: GPL-3.0-or-later
# helix-verify build rules
#
# helix-verify checks a channel manifest's signatures for install.sh on printers that
# have no minisign (docs/devel/RELEASE_SIGNING.md § "install.sh"). It is the app's own verifier
# (src/update/release_signature.cpp + Monocypher, mldsa-native and slhdsa-c, and helix::version's semver precedence for
# install.sh's downgrade guard) behind a stdio command line: no LVGL, no
# spdlog, no libhv, so it builds in seconds for every target and links with the target's
# static flags.
#
#   make verify                          # host build: build/bin/helix-verify
#   make PLATFORM_TARGET=mips verify     # build/mips/bin/helix-verify, inside the toolchain
#
# The release workflow's build-verify job builds one per release platform; install.sh pins each
# by SHA-256 (scripts/helix-verify-pins.sh, bundle-installer.sh HELIX_VERIFY_PINS).

VERIFY_BIN := $(BUILD_DIR)/bin/helix-verify
VERIFY_OBJ_DIR := $(BUILD_DIR)/verify
VERIFY_OBJS := $(VERIFY_OBJ_DIR)/helix_verify_main.o \
               $(VERIFY_OBJ_DIR)/helix_verify.o \
               $(VERIFY_OBJ_DIR)/release_signature.o \
               $(VERIFY_OBJ_DIR)/version.o \
               $(VERIFY_OBJ_DIR)/monocypher.o \
               $(VERIFY_OBJ_DIR)/monocypher-ed25519.o \
               $(addprefix $(VERIFY_OBJ_DIR)/,$(notdir $(PQ_SRCS:.c=.o)))

VERIFY_CFLAGS := $(TARGET_CFLAGS) -Os -ffunction-sections -fdata-sections
VERIFY_CXXFLAGS := $(VERIFY_CFLAGS) -std=c++17 -fno-exceptions -fno-rtti -I$(INC_DIR) $(MONOCYPHER_INC) -isystem lib
# Fully static on every target, the Pi and x86 glibc builds included, so the binary needs no
# loader or libstdc++ on the printer.
VERIFY_LDFLAGS := $(TARGET_LDFLAGS) -static -Wl,--gc-sections
# Yocto: keep bitbake's env LDFLAGS so do_package_qa [ldflags] passes, as for the watchdog.
ifeq ($(YOCTO_BUILD),yes)
    VERIFY_LDFLAGS := $(LDFLAGS) $(VERIFY_LDFLAGS)
endif
ifeq ($(STRIP_BINARY),yes)
    VERIFY_LDFLAGS += -s
endif

$(VERIFY_OBJ_DIR):
	$(Q)mkdir -p $@

$(VERIFY_OBJ_DIR)/helix_verify_main.o: src/helix_verify_main.cpp | $(VERIFY_OBJ_DIR)
	@echo "[CXX] $< (verify)"
	$(Q)$(CXX) $(VERIFY_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(VERIFY_OBJ_DIR)/version.o: src/core/version.cpp | $(VERIFY_OBJ_DIR)
	@echo "[CXX] $< (verify)"
	$(Q)$(CXX) $(VERIFY_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(VERIFY_OBJ_DIR)/%.o: src/update/%.cpp | $(VERIFY_OBJ_DIR)
	@echo "[CXX] $< (verify)"
	$(Q)$(CXX) $(VERIFY_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(VERIFY_OBJ_DIR)/%.o: $(MONOCYPHER_DIR)/%.c | $(VERIFY_OBJ_DIR)
	@echo "[CC] $< (verify)"
	$(Q)$(CC) $(VERIFY_CFLAGS) $(MONOCYPHER_INC) $(DEPFLAGS) -c $< -o $@

$(VERIFY_OBJ_DIR)/%.o: $(MLDSA_DIR)/%.c | $(VERIFY_OBJ_DIR)
	@echo "[CC] $< (verify)"
	$(Q)$(CC) $(VERIFY_CFLAGS) $(PQ_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(VERIFY_OBJ_DIR)/%.o: $(SLHDSA_DIR)/%.c | $(VERIFY_OBJ_DIR)
	@echo "[CC] $< (verify)"
	$(Q)$(CC) $(VERIFY_CFLAGS) $(PQ_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(VERIFY_BIN): $(VERIFY_OBJS)
	$(Q)mkdir -p $(@D)
	@echo "[LD] $@"
	$(Q)$(CXX) $(VERIFY_OBJS) -o $@ $(VERIFY_LDFLAGS)

.PHONY: verify clean-verify
verify: $(VERIFY_BIN)
	@echo "Built: $(VERIFY_BIN) ($$(wc -c < $(VERIFY_BIN) | tr -d ' ') bytes)"

clean-verify:
	$(Q)rm -rf $(VERIFY_OBJ_DIR) $(VERIFY_BIN)

-include $(call depfiles,$(VERIFY_OBJ_DIR)/*.d)
