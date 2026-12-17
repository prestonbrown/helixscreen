# SPDX-License-Identifier: GPL-3.0-or-later
#
# Plain-TCP esp_transport (plain_tcp_transport.c): the websocket and HTTP
# clients' TCP transport without IDF's esp-tls-based one, so no TLS code links.
# It builds on tcp_transport's internal transport struct, so it reads that
# component's private header.
idf_component_register(SRCS "plain_tcp_transport.c"
                       REQUIRES tcp_transport esp-tls lwip)

idf_component_get_property(tcp_transport_dir tcp_transport COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE ${tcp_transport_dir}/private_include)
