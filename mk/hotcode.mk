# SPDX-License-Identifier: GPL-3.0-or-later
#
# Hot-code ordering (docs/devel/BUILD_SYSTEM.md, "Hot-code ordering").
#
# On a 110-128 MB board our text competes with Klipper for page cache. The idle
# loop touches a few MB of code scattered over the whole segment, and fault-around
# keeps the 64 kB window around each touched page mapped. The platform block in
# mk/cross.mk names a hot list (HOTCODE_LIST, traced on a device); its sections are
# linked first, in .text.helix_hot and .rodata.helix_hot, so after reclaim only the
# hot region comes back.
#
# The generated script uses INSERT, so bfd keeps its built-in default script and a
# name the list holds that no longer exists matches nothing: a stale list costs
# part of the saving, never the link. HOTCODE=0 links in the default order.
#
# Only the main binary's link takes these flags. splash and watchdog inherit
# TARGET_LDFLAGS, and a map path there would be written by three links at once.

HOTCODE ?= 1
HOTCODE_WARN_BELOW ?= 85

ifneq ($(HOTCODE_LIST),)
HOTCODE_DIR := $(BUILD_DIR)/hotcode
HOTCODE_MAP := $(HOTCODE_DIR)/helix-screen.map
# The map is written with HOTCODE=0 too: a refresh traces a binary linked in the
# default order, and turns its trace into a list with that link's map.
HOTCODE_LINK_FLAGS := -Wl,-Map,$(HOTCODE_MAP)

ifeq ($(HOTCODE),1)
HOTCODE_LD := $(HOTCODE_DIR)/hotcode.ld
HOTCODE_COVERAGE := $(HOTCODE_DIR)/coverage.txt
HOTCODE_LINK_FLAGS += -Wl,-T,$(HOTCODE_LD)

$(HOTCODE_LD): $(HOTCODE_LIST) scripts/hotcode.py
	$(Q)mkdir -p $(@D)
	$(Q)python3 scripts/hotcode.py gen-ld $< > $@.tmp && mv -f $@.tmp $@

# Runs inside the link recipe, after the link: never fails the build.
hotcode-coverage = python3 scripts/hotcode.py coverage $(HOTCODE_LIST) $(HOTCODE_MAP) \
	--warn-below $(HOTCODE_WARN_BELOW) --out $(HOTCODE_COVERAGE) || true
endif

# The link flags change with HOTCODE, and the link has no object that moves with
# them: this stamp, rewritten only when the flag text differs, makes the main
# binary relink when HOTCODE flips over an existing build dir.
HOTCODE_LINK_STAMP := $(HOTCODE_DIR)/.link-flags
HOTCODE_LINK_STAMP_TEXT := $(HOTCODE_LINK_FLAGS)
$(eval $(call write_flags_stamp,$(HOTCODE_LINK_STAMP),HOTCODE_LINK_STAMP_TEXT))
endif
