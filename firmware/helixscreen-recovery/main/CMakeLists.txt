# SPDX-License-Identifier: GPL-3.0-or-later
#
# The recovery app compiles the shared update decisions from the repository's src/ (the same
# files the HelixScreen app and the host tests compile) and the board's panel bring-up from the
# app's main/, so neither is copied.
set(REPO_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)
cmake_path(NORMAL_PATH REPO_ROOT)
set(HELIX_APP_DIR ${REPO_ROOT}/firmware/helixscreen-esp32)
set(HELIXNET_SHIM ${HELIX_APP_DIR}/components/helixnet/shim)

idf_component_register(
    SRCS "recovery_main.cpp" "recovery_display.c" "recovery_wifi.cpp" "recovery_install.cpp"
         "${HELIX_APP_DIR}/main/board_display.c"
         "${REPO_ROOT}/src/update/ota_update.cpp"
         "${REPO_ROOT}/src/update/release_signature.cpp"
         "${REPO_ROOT}/src/update/recovery_plan.cpp"
         "${REPO_ROOT}/src/update/request_note.cpp"
         "${REPO_ROOT}/src/core/sha256_util.cpp"
         "${REPO_ROOT}/src/core/json_utils.cpp"
         "${REPO_ROOT}/src/core/version.cpp"
         "${REPO_ROOT}/lib/monocypher/monocypher.c"
         "${REPO_ROOT}/lib/monocypher/monocypher-ed25519.c"
         "${REPO_ROOT}/lib/mldsa-native/mldsa/mldsa_native.c"
         "${REPO_ROOT}/lib/slhdsa-c/slh_dsa.c"
         "${REPO_ROOT}/lib/slhdsa-c/slh_shake.c"
         "${REPO_ROOT}/lib/slhdsa-c/sha3_api.c"
         "${REPO_ROOT}/lib/slhdsa-c/sha3_f1600.c"
    INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS "${HELIX_APP_DIR}/main" "${HELIX_APP_DIR}/boards"
    PRIV_REQUIRES recovery_handoff plain_tcp_transport app_update bootloader_support
                  esp_partition esp_lcd driver esp_timer esp_wifi esp_netif esp_event nvs_flash
                  esp_http_server esp_http_client)

target_include_directories(${COMPONENT_LIB} PRIVATE
    ${REPO_ROOT}/include
    ${HELIXNET_SHIM}/include    # <hv/json.hpp>
    ${HELIXNET_SHIM})           # hv_json_shim.h, nlohmann/
target_include_directories(${COMPONENT_LIB} SYSTEM PRIVATE
    ${REPO_ROOT}/lib
    ${REPO_ROOT}/lib/monocypher)
target_compile_options(${COMPONENT_LIB} PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++17>)
# mldsa-native reads its options (ML-DSA-87, verify only, working memory on the heap) from one
# header, in the library and in release_signature.cpp alike.
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    "MLD_CONFIG_FILE=\"mldsa-native/helix_mldsa_config.h\"")
# The shared sources are compiled with the HelixScreen app's settings, which silence warnings
# (components/helixapp/CMakeLists.txt); the recovery app's own files keep IDF's -Werror=all.
set_source_files_properties(
    "${REPO_ROOT}/src/update/ota_update.cpp"
    "${REPO_ROOT}/src/update/release_signature.cpp"
    "${REPO_ROOT}/src/update/recovery_plan.cpp"
    "${REPO_ROOT}/src/update/request_note.cpp"
    "${REPO_ROOT}/src/core/sha256_util.cpp"
    "${REPO_ROOT}/src/core/json_utils.cpp"
    "${REPO_ROOT}/src/core/version.cpp"
    "${REPO_ROOT}/lib/monocypher/monocypher.c"
    "${REPO_ROOT}/lib/monocypher/monocypher-ed25519.c"
    "${REPO_ROOT}/lib/mldsa-native/mldsa/mldsa_native.c"
    "${REPO_ROOT}/lib/slhdsa-c/slh_dsa.c"
    "${REPO_ROOT}/lib/slhdsa-c/slh_shake.c"
    "${REPO_ROOT}/lib/slhdsa-c/sha3_api.c"
    "${REPO_ROOT}/lib/slhdsa-c/sha3_f1600.c"
    PROPERTIES COMPILE_OPTIONS "-w")

# The plain-TCP transport's object goes into the link directly. As an archive member it is only
# extracted if the linker meets a reference to it before reaching tcp_transport's archive, whose
# transport_ssl.c defines the same functions and pulls in the TLS stack; this app's link order
# reaches esp_http_client's reference first.
idf_component_get_property(plain_tcp_lib plain_tcp_transport COMPONENT_LIB)
target_link_libraries(${COMPONENT_LIB} INTERFACE $<TARGET_OBJECTS:${plain_tcp_lib}>)
