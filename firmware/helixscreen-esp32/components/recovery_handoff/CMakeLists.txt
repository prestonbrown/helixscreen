# SPDX-License-Identifier: GPL-3.0-or-later
# What the HelixScreen app and the recovery app in the `factory` partition
# (firmware/helixscreen-recovery) share: the install request the app leaves in NVS and the switch
# into recovery, the release keys and mirror they trust (Kconfig), the streaming HTTP source
# an image is installed from, and the pieces of a WiFi setup portal. Both apps link it.
idf_component_register(SRCS "recovery_handoff.cpp" "portal_common.cpp"
                       INCLUDE_DIRS "."
                       REQUIRES app_update esp_partition nvs_flash esp_http_client esp_timer
                                plain_tcp_transport
                       PRIV_REQUIRES esp_http_server lwip esp_hw_support esp_netif)
