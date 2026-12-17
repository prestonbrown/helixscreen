# SPDX-License-Identifier: GPL-3.0-or-later
# What the HelixScreen app and the recovery app in the `factory` partition
# (firmware/helixscreen-recovery) share: the install request the app leaves in NVS and the switch
# into recovery, the release keys and mirror they trust (Kconfig), and the streaming HTTP source
# an image is installed from. Both apps link it.
idf_component_register(SRCS "recovery_handoff.cpp"
                       INCLUDE_DIRS "."
                       REQUIRES app_update esp_partition nvs_flash esp_http_client esp_timer
                                plain_tcp_transport)
