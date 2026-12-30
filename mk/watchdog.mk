# SPDX-License-Identifier: GPL-3.0-or-later
# Watchdog supervisor build rules
#
# Builds helix-watchdog, an ultra-stable crash recovery supervisor.
# This binary monitors helix-screen and displays a recovery dialog on crash.
#
# Only built for embedded Linux targets (not macOS/desktop).
# Pattern follows mk/splash.mk for minimal dependencies.

WATCHDOG_SRC := src/helix_watchdog.cpp
WATCHDOG_OBJ := $(BUILD_DIR)/watchdog/helix_watchdog.o
WATCHDOG_BIN := $(BUILD_DIR)/bin/helix-watchdog

# Watchdog needs LVGL, display library, project includes, spdlog for logging
# Use -isystem lib for "lvgl/lvgl.h" include pattern (same as main build's INCLUDES)
WATCHDOG_CXXFLAGS := $(CXXFLAGS) -I$(INC_DIR) -isystem lib $(LVGL_INC) $(SPDLOG_INC) $(LIBHV_INC) -DHELIX_WATCHDOG
# Note: LVGL is compiled as objects, not a library - link directly against LVGL_OBJS
# COMPANION_LDFLAGS (mk/cross.mk): the target's flags, -static for AD5M (glibc 2.25) among them
WATCHDOG_LDFLAGS := $(COMPANION_LDFLAGS) -lm -lpthread
# Yocto: preserve bitbake's env LDFLAGS (--hash-style=gnu, relro, etc.) so
# do_package_qa [ldflags] passes on the watchdog binary.
ifeq ($(YOCTO_BUILD),yes)
    WATCHDOG_LDFLAGS := $(LDFLAGS) $(WATCHDOG_LDFLAGS)
endif

# Strip binary for embedded targets (matches main binary behavior)
ifeq ($(STRIP_BINARY),yes)
    WATCHDOG_LDFLAGS += -s
endif

# AddressSanitizer linker flags must reach watchdog too — its .o files were
# compiled with -fsanitize=address (via CXXFLAGS) so the ASAN runtime needs
# to be linked in. Static so the binary is self-contained on the target.
ifeq ($(SANITIZE),address)
    WATCHDOG_LDFLAGS += $(SANITIZE_FLAGS)
    ifneq ($(CROSS_COMPILE),)
        WATCHDOG_LDFLAGS += -static-libasan
    endif
endif

# Add platform-specific libraries for display backend
ifneq ($(UNAME_S),Darwin)
    # Linux: may need DRM/input libraries
    ifeq ($(DISPLAY_BACKEND)-$(DLOPEN_GPU_LIBS),drm-)
        WATCHDOG_LDFLAGS += -ldrm -linput
        ifneq ($(filter yes,$(ENABLE_OPENGLES) $(ENABLE_GLES_3D)),)
            WATCHDOG_LDFLAGS += -lEGL -lGLESv2 -lgbm -ldl
        endif
    endif
endif

# Add systemd library if available (for journal logging)
ifdef HELIX_HAS_SYSTEMD
    WATCHDOG_LDFLAGS += -lsystemd
endif

# Only build watchdog for embedded targets (DRM or fbdev backends)
# On macOS and SDL desktop builds, developers use terminal for debugging
WATCHDOG_BUILD :=
ifeq ($(DISPLAY_BACKEND),drm)
    WATCHDOG_BUILD := yes
endif
ifeq ($(DISPLAY_BACKEND),fbdev)
    WATCHDOG_BUILD := yes
endif

ifdef WATCHDOG_BUILD

# Compile watchdog source (with dependency tracking for header changes)
# Depends on LIBHV_LIB to ensure libhv headers are installed before compilation
$(BUILD_DIR)/watchdog/%.o: src/%.cpp lv_conf.h $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Watchdog needs config.o (for reading settings.json), backlight_backend.o,
# logging_init.o (for spdlog journal/syslog detection), and notification stub.
# Note: config.o must be compiled separately with HELIX_WATCHDOG to skip runtime_config dependency.
#
# Display backends (via DISPLAY_LIB, linked with --whole-archive) reference
# drm_mode_matching.o, fbdev_size_helper.o, and pending_startup_warnings.o
# (added for #766 -s resolution support). These are small, dependency-free
# modules that can be linked into watchdog as extra objects.
WATCHDOG_EXTRA_OBJS := $(BUILD_DIR)/watchdog/config.o \
                       $(BUILD_DIR)/watchdog/config_migrations.o \
                       $(BUILD_DIR)/watchdog/config_backup.o \
                       $(BUILD_DIR)/watchdog/config_storage_file.o \
                       $(BUILD_DIR)/watchdog/backlight_backend.o \
                       $(BUILD_DIR)/watchdog/data_root_resolver.o \
                       $(BUILD_DIR)/watchdog/helix_paths.o \
                       $(BUILD_DIR)/watchdog/crash_record.o \
                       $(BUILD_DIR)/watchdog/kernel_log.o \
                       $(BUILD_DIR)/watchdog/text_io.o \
                       $(BUILD_DIR)/watchdog/helix_fs.o \
                       $(BUILD_DIR)/watchdog/logging_init.o \
                       $(BUILD_DIR)/watchdog/compressed_record_log.o \
                       $(BUILD_DIR)/watchdog/platform_capabilities.o \
                       $(BUILD_DIR)/watchdog/helix_regex.o \
                       $(BUILD_DIR)/watchdog/ui_notification_stub.o \
                       $(BUILD_DIR)/watchdog/notice.o \
                       $(BUILD_DIR)/watchdog/drm_mode_matching.o \
                       $(BUILD_DIR)/watchdog/fbdev_size_helper.o \
                       $(BUILD_DIR)/watchdog/fbdev_signal_clear.o \
                       $(BUILD_DIR)/watchdog/render_scale.o \
                       $(BUILD_DIR)/watchdog/pending_startup_warnings.o \
                       $(BUILD_DIR)/watchdog/log_redact.o \
                       $(BUILD_DIR)/watchdog/platform_info.o \
                       $(BUILD_DIR)/watchdog/board_identity.o \
                       $(BUILD_DIR)/watchdog/json_utils.o \
                       $(BUILD_DIR)/watchdog/install_root_cwd.o \
                       $(BUILD_DIR)/watchdog/display_metrics.o \
                       $(BUILD_DIR)/watchdog/platform_table.o \
                       $(BUILD_DIR)/watchdog/helix_lvgl_anomaly_stub.o

# Display and GPU libraries load at runtime in a DLOPEN_GPU_LIBS build (mk/implib.mk).
ifeq ($(DLOPEN_GPU_LIBS),yes)
    WATCHDOG_EXTRA_OBJS += $(IMPLIB_OBJS)
    WATCHDOG_LDFLAGS += -ldl
endif

# Compile config for watchdog (with HELIX_WATCHDOG to guard get_runtime_config dependency)
$(BUILD_DIR)/watchdog/config.o: src/settings/config.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Compile config_migrations for watchdog (config.cpp runs the migration ladder)
$(BUILD_DIR)/watchdog/config_migrations.o: src/settings/config_migrations.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Compile config_backup for watchdog (config.cpp references it)
$(BUILD_DIR)/watchdog/config_backup.o: src/settings/config_backup.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Compile config_storage_file for watchdog (config.cpp's default ConfigStorage backend)
$(BUILD_DIR)/watchdog/config_storage_file.o: src/settings/config_storage_file.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Compile backlight backend for watchdog (with HELIX_WATCHDOG to skip runtime_config dependency)
$(BUILD_DIR)/watchdog/backlight_backend.o: src/platform/display/backlight_backend.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Compile data_root_resolver for watchdog (zero deps; provides writable_path,
# get_user_config_dir, etc. for HELIX_CONFIG_DIR-aware path resolution)
$(BUILD_DIR)/watchdog/data_root_resolver.o: src/core/data_root_resolver.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Compile helix_paths for watchdog (pure path primitives; data_root_resolver.cpp
# calls helix::paths::strip_trailing_slash).
$(BUILD_DIR)/watchdog/helix_paths.o: src/core/helix_paths.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# The record the watchdog writes for a child killed by a signal it did not handle
$(BUILD_DIR)/watchdog/crash_record.o: src/diagnostics/crash_record.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# The kernel log, read after an OOM kill for the report that names its invoker
$(BUILD_DIR)/watchdog/kernel_log.o: src/diagnostics/kernel_log.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Compile text_io for watchdog (config_storage_file.cpp reads and writes through it).
# Large-file offsets, as in the app build (mk/rules.mk).
$(BUILD_DIR)/watchdog/text_io.o: src/core/text_io.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) -D_FILE_OFFSET_BITS=64 $(DEPFLAGS) -c $< -o $@

# Compile helix_fs for watchdog (config, config_backup, config_storage_file and
# helix_paths query and copy files through it). Large-file offsets, as text_io.
$(BUILD_DIR)/watchdog/helix_fs.o: src/core/helix_fs.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) -D_FILE_OFFSET_BITS=64 $(DEPFLAGS) -c $< -o $@

# Compile logging_init for watchdog
$(BUILD_DIR)/watchdog/logging_init.o: src/diagnostics/logging_init.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# logging_init's debug ring stores its lines in a CompressedRecordLog. Its LZ4
# calls resolve to the copy LVGL builds (LV_USE_LZ4_INTERNAL).
$(BUILD_DIR)/watchdog/compressed_record_log.o: src/diagnostics/compressed_record_log.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# logging_init sizes the debug ring from total RAM, so the watchdog links this too.
$(BUILD_DIR)/watchdog/platform_capabilities.o: src/core/platform_capabilities.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Regex engine; platform_capabilities.cpp parses /proc/cpuinfo with it.
$(BUILD_DIR)/watchdog/helix_regex.o: src/core/helix_regex.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# config.cpp reports errors through NOTIFY_*, which publish a Notice (src/core/notice.cpp).
# The watchdog has no subscriber, so a published notice is logged.
$(BUILD_DIR)/watchdog/notice.o: src/core/notice.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Compile notification stub for watchdog (with dependency tracking)
$(BUILD_DIR)/watchdog/ui_notification_stub.o: tools/ui_notification_stub.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog stub)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Compile log_redact for watchdog. Watchdog calls none of it; input_device_scanner.cpp
# does, and DISPLAY_LIB is linked --whole-archive (see the link rule below), so every
# object in that archive becomes a hard link dependency whether or not this binary
# reaches it. Without this the non-LTO targets (pi, pi32, x86) fail to link while the
# -flto ones drop the unreachable caller and link clean.
$(BUILD_DIR)/watchdog/log_redact.o: src/core/log_redact.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# No-op stub for helix_lvgl_anomaly() — patched LVGL references it but watchdog
# has no telemetry pipeline. Real impl lives in src/diagnostics/helix_lvgl_anomaly.cpp.
$(BUILD_DIR)/watchdog/helix_lvgl_anomaly_stub.o: tools/helix_lvgl_anomaly_stub.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog stub)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# DRM mode-matching helper (pure, referenced by display_backend_drm.cpp). Added for #766.
$(BUILD_DIR)/watchdog/drm_mode_matching.o: src/platform/display/drm_mode_matching.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Fbdev kernel-size helper (pure, referenced by display_backend_fbdev.cpp). Added for #766.
$(BUILD_DIR)/watchdog/fbdev_size_helper.o: src/platform/display/fbdev_size_helper.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Render-scale blit and logical size (called by the fbdev and DRM drivers and backends)
$(BUILD_DIR)/watchdog/render_scale.o: src/platform/render_scale.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Signal-safe framebuffer blank (registered by display_backend_fbdev.cpp)
$(BUILD_DIR)/watchdog/fbdev_signal_clear.o: src/platform/display/fbdev_signal_clear.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# PendingStartupWarnings queue (referenced by both display backends). Added for #766.
$(BUILD_DIR)/watchdog/pending_startup_warnings.o: src/core/pending_startup_warnings.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# touch_calibration.cpp (in DISPLAY_LIB, linked --whole-archive) picks its
# default fit via the mod-layout probe on the unified MIPS build, so the probe
# implementation is a hard link dependency here too. Zero deps beyond spdlog.
$(BUILD_DIR)/watchdog/platform_info.o: src/platform/platform_info.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# platform_info.cpp answers board questions through board_identity, which keys on the
# platform table, so both are link dependencies of every binary that links it.
# It parses release_info.json with hv/json.hpp, which the libhv build installs.
$(BUILD_DIR)/watchdog/board_identity.o: src/platform/board_identity.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# board_identity.cpp reads release_info.json through json_util, whose lookups
# are compiled once in json_utils.cpp, so it links with every binary that does.
$(BUILD_DIR)/watchdog/json_utils.o: src/core/json_utils.cpp $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# The watchdog runs from the install root (chdir_to_install_root).
$(BUILD_DIR)/watchdog/install_root_cwd.o: src/platform/install_root_cwd.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# standalone_rotation() falls back to the board's known panel mount.
$(BUILD_DIR)/watchdog/display_metrics.o: src/application/display_metrics.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(BUILD_DIR)/watchdog/platform_table.o: src/platform/platform_table.cpp $(ABI_STAMP) | $(BUILD_DIR)/watchdog
	@echo "[CXX] $< (watchdog)"
	$(Q)$(CXX) $(WATCHDOG_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Link watchdog binary
# Dependencies: watchdog object, display library, LVGL objects (compiled from source), fonts
# Note: Use --whole-archive for DISPLAY_LIB to prevent LTO from stripping create_auto()
$(WATCHDOG_BIN): $(WATCHDOG_OBJ) $(DISPLAY_LIB) $(LVGL_OBJS) $(LVGL_OPENGLES_OBJS) $(THORVG_OBJS) $(SPDLOG_OBJS) $(FONT_OBJS) $(WATCHDOG_EXTRA_OBJS) | $(BUILD_DIR)/bin
	@echo "[LD] $@"
	$(Q)$(CXX) $(WATCHDOG_OBJ) -Wl,--whole-archive $(DISPLAY_LIB) -Wl,--no-whole-archive $(LVGL_OBJS) $(LVGL_OPENGLES_OBJS) $(THORVG_OBJS) $(SPDLOG_OBJS) $(FONT_OBJS) $(WATCHDOG_EXTRA_OBJS) -o $@ $(WATCHDOG_LDFLAGS)

# Create build directories
$(BUILD_DIR)/watchdog:
	$(Q)mkdir -p $@

# Build watchdog binary
.PHONY: watchdog
watchdog: $(WATCHDOG_BIN)
	@echo "Built: $(WATCHDOG_BIN)"

# Clean watchdog build artifacts
.PHONY: clean-watchdog
clean-watchdog:
	$(Q)rm -rf $(BUILD_DIR)/watchdog $(WATCHDOG_BIN)

# Include dependency files for header tracking
-include $(call depfiles,$(BUILD_DIR)/watchdog/*.d)

else
# No watchdog for SDL/desktop builds

.PHONY: watchdog clean-watchdog
watchdog:
	@echo "Watchdog binary not built (SDL/desktop build)"

clean-watchdog:
	@true

endif  # WATCHDOG_BUILD

# Help text
.PHONY: help-watchdog
help-watchdog:
	@echo "Watchdog supervisor targets:"
	@echo "  watchdog        - Build helix-watchdog binary (embedded only)"
	@echo "  clean-watchdog  - Remove watchdog build artifacts"
