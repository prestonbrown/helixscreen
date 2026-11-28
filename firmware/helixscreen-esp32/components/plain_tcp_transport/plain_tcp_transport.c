// SPDX-License-Identifier: GPL-3.0-or-later
//
// Plain-TCP esp_transport, defining the four functions IDF's tcp_transport
// component otherwise takes from transport_ssl.c. That file builds plain TCP
// on an esp-tls session, so linking it links the whole TLS stack (mbedtls ssl,
// x509, pk) for a firmware that never speaks TLS. These definitions resolve
// every reference the websocket and HTTP clients make, so the linker never
// extracts transport_ssl.c.obj; check_esp32_size.py fails the build if it does.
//
// The connect step is esp_tls_plain_tcp_connect(), which is the socket path of
// esp-tls (DNS, non-blocking connect with timeout, keep-alive, interface bind)
// and reaches no TLS code. Read, write, poll and close are plain socket calls.
// Behavior matches IDF's tcp transport, including its error capture, so the
// websocket client's error reporting reads the same fields. One gap: there is
// no async connect, so esp_transport_connect_async() returns -1. Neither
// client here asks for one (esp_http_client only with is_async set).

#include "esp_log.h"
#include "esp_tls.h"
#include "esp_transport.h"
#include "esp_transport_internal.h"
#include "esp_transport_ssl.h"
#include "esp_transport_tcp.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

#define INVALID_SOCKET (-1)

static const char* TAG = "plain_tcp";

typedef struct {
    esp_tls_cfg_t cfg; // only the plain-TCP fields: timeout, keep-alive, interface, family
    int sockfd;
} plain_tcp_t;

static plain_tcp_t* ctx_of(esp_transport_handle_t t) {
    return t ? (plain_tcp_t*)t->data : NULL;
}

static int tcp_connect(esp_transport_handle_t t, const char* host, int port, int timeout_ms) {
    plain_tcp_t* ctx = ctx_of(t);
    esp_tls_last_error_t* err_handle = esp_transport_get_error_handle(t);
    if (!ctx || !err_handle) {
        return -1;
    }
    ctx->cfg.timeout_ms = timeout_ms;
    esp_err_t err =
        esp_tls_plain_tcp_connect(host, strlen(host), port, &ctx->cfg, err_handle, &ctx->sockfd);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open a new connection: %d", err);
        err_handle->last_error = err;
        ctx->sockfd = INVALID_SOCKET;
        return -1;
    }
    return 0;
}

// select() on one socket for read or write readiness.
static int poll_socket(esp_transport_handle_t t, int timeout_ms, bool for_write) {
    plain_tcp_t* ctx = ctx_of(t);
    if (!ctx) {
        return -1;
    }
    struct timeval timeout;
    fd_set ioset;
    fd_set errset;
    FD_ZERO(&ioset);
    FD_ZERO(&errset);
    FD_SET(ctx->sockfd, &ioset);
    FD_SET(ctx->sockfd, &errset);
    int ret = select(ctx->sockfd + 1, for_write ? NULL : &ioset, for_write ? &ioset : NULL, &errset,
                     esp_transport_utils_ms_to_timeval(timeout_ms, &timeout));
    // A read poll fails only when the error set is the one ready set, so data
    // that arrived with the error is read first; a write poll fails on any error.
    const bool in_error = for_write ? (ret > 0 && FD_ISSET(ctx->sockfd, &errset))
                                    : (ret == 1 && FD_ISSET(ctx->sockfd, &errset));
    if (in_error) {
        int sock_errno = 0;
        socklen_t optlen = sizeof(sock_errno);
        getsockopt(ctx->sockfd, SOL_SOCKET, SO_ERROR, &sock_errno, &optlen);
        esp_transport_capture_errno(t, sock_errno);
        ESP_LOGE(TAG, "poll_%s select error %d, errno = %s, fd = %d", for_write ? "write" : "read",
                 sock_errno, strerror(sock_errno), ctx->sockfd);
        ret = -1;
    }
    return ret;
}

static int tcp_poll_read(esp_transport_handle_t t, int timeout_ms) {
    return poll_socket(t, timeout_ms, false);
}

static int tcp_poll_write(esp_transport_handle_t t, int timeout_ms) {
    return poll_socket(t, timeout_ms, true);
}

static int tcp_write(esp_transport_handle_t t, const char* buffer, int len, int timeout_ms) {
    plain_tcp_t* ctx = ctx_of(t);
    if (!ctx) {
        return -1;
    }
    int poll = esp_transport_poll_write(t, timeout_ms);
    if (poll <= 0) {
        ESP_LOGW(TAG, "Poll timeout or error, errno=%s, fd=%d, timeout_ms=%d", strerror(errno),
                 ctx->sockfd, timeout_ms);
        return poll;
    }
    int ret = send(ctx->sockfd, buffer, len, 0);
    if (ret < 0) {
        ESP_LOGE(TAG, "tcp_write error, errno=%s", strerror(errno));
        esp_transport_capture_errno(t, errno);
    }
    return ret;
}

static int tcp_read(esp_transport_handle_t t, char* buffer, int len, int timeout_ms) {
    plain_tcp_t* ctx = ctx_of(t);
    if (!ctx) {
        return -1;
    }
    int poll = esp_transport_poll_read(t, timeout_ms);
    if (poll == -1) {
        return ERR_TCP_TRANSPORT_CONNECTION_FAILED;
    }
    if (poll == 0) {
        return ERR_TCP_TRANSPORT_CONNECTION_TIMEOUT;
    }
    int ret = recv(ctx->sockfd, buffer, len, 0);
    if (ret < 0) {
        ESP_LOGE(TAG, "tcp_read error, errno=%s", strerror(errno));
        esp_transport_capture_errno(t, errno);
        ret = errno == EAGAIN ? ERR_TCP_TRANSPORT_CONNECTION_TIMEOUT
                              : ERR_TCP_TRANSPORT_CONNECTION_FAILED;
    } else if (ret == 0) {
        // Readable but zero bytes: the peer closed the connection cleanly.
        capture_tcp_transport_error(t, ERR_TCP_TRANSPORT_CONNECTION_CLOSED_BY_FIN);
        ret = ERR_TCP_TRANSPORT_CONNECTION_CLOSED_BY_FIN;
    }
    return ret;
}

static int tcp_close(esp_transport_handle_t t) {
    plain_tcp_t* ctx = ctx_of(t);
    int ret = -1;
    if (ctx && ctx->sockfd >= 0) {
        ret = close(ctx->sockfd);
        ctx->sockfd = INVALID_SOCKET;
    }
    return ret;
}

static int tcp_destroy(esp_transport_handle_t t) {
    if (ctx_of(t)) {
        esp_transport_close(t);
        esp_transport_destroy_foundation_transport(t->foundation);
        free(t->data);
    }
    return 0;
}

static int tcp_get_socket(esp_transport_handle_t t) {
    plain_tcp_t* ctx = ctx_of(t);
    return ctx ? ctx->sockfd : INVALID_SOCKET;
}

esp_transport_handle_t esp_transport_tcp_init(void) {
    esp_transport_handle_t t = esp_transport_init();
    if (!t) {
        return NULL;
    }
    t->foundation = esp_transport_init_foundation_transport();
    plain_tcp_t* ctx = calloc(1, sizeof(plain_tcp_t));
    if (!t->foundation || !ctx) {
        ESP_LOGE(TAG, "Memory exhausted");
        esp_transport_destroy_foundation_transport(t->foundation);
        free(ctx);
        free(t);
        return NULL;
    }
    ctx->sockfd = INVALID_SOCKET;
    ctx->cfg.is_plain_tcp = true;
    t->data = ctx;
    esp_transport_set_func(t, tcp_connect, tcp_read, tcp_write, tcp_close, tcp_poll_read,
                           tcp_poll_write, tcp_destroy);
    t->_get_socket = tcp_get_socket;
    return t;
}

void esp_transport_tcp_set_keep_alive(esp_transport_handle_t t,
                                      esp_transport_keep_alive_t* keep_alive_cfg) {
    plain_tcp_t* ctx = ctx_of(t);
    if (ctx) {
        ctx->cfg.keep_alive_cfg = (tls_keep_alive_cfg_t*)keep_alive_cfg;
    }
}

void esp_transport_tcp_set_interface_name(esp_transport_handle_t t, struct ifreq* if_name) {
    plain_tcp_t* ctx = ctx_of(t);
    if (ctx) {
        ctx->cfg.if_name = if_name;
    }
}

// esp_http_client sets the address family on its TCP transport through the
// SSL-named setter, so this transport answers to it too.
void esp_transport_ssl_set_addr_family(esp_transport_handle_t t,
                                       esp_tls_addr_family_t addr_family) {
    plain_tcp_t* ctx = ctx_of(t);
    if (ctx) {
        ctx->cfg.addr_family = addr_family;
    }
}
