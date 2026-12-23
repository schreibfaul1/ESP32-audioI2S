// tcp_client.cpp

#include "tcp_client.h"
#include "../Audio.h"

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// 📌📌📌  T C P - C L I E N T   📌📌📌
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool TCP_Client::connect(const char* host, uint16_t port, uint32_t timeoutMs) {

    if (!host || host[0] == '\0') {
        AUDIO_LOG_ERROR("connect without host name");
        return false;
    }

    stop();


    char      portStr[PORT_STR_LEN];
    const int written = snprintf(portStr, sizeof(portStr), "%u", static_cast<unsigned>(port));
    if (written < 0 || static_cast<size_t>(written) >= sizeof(portStr)) {
        AUDIO_LOG_ERROR("Port {} is invalid", port);
        return false;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* res = nullptr;
    if (lwip_getaddrinfo(host, portStr, &hints, &res) != 0 || !res) {
        AUDIO_LOG_ERROR("unknown host: {}", host);
        return false;
    }

    m_fd = lwip_socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (m_fd == SOCKET_INVALID) {
        AUDIO_LOG_ERROR("socket error, errno {}", errno);
        lwip_freeaddrinfo(res);
        return false;
    }

    const int savedFlags = lwip_fcntl(m_fd, F_GETFL, 0);
    lwip_fcntl(m_fd, F_SETFL, savedFlags | O_NONBLOCK);

    int rc = lwip_connect(m_fd, res->ai_addr, res->ai_addrlen);
    lwip_freeaddrinfo(res);

    if (rc < 0 && errno != EINPROGRESS) {
        AUDIO_LOG_ERROR("connection to \"{}:{}\" failed, errno {}", host, port, errno);
        stop();
        return false;
    }

    if (rc < 0) {
        fd_set writeSet;
        FD_ZERO(&writeSet);
        FD_SET(m_fd, &writeSet);

        struct timeval tv;
        tv.tv_sec = timeoutMs / MS_PER_SECOND;
        tv.tv_usec = (timeoutMs % MS_PER_SECOND) * US_PER_MS;

        rc = lwip_select(m_fd + 1, nullptr, &writeSet, nullptr, &tv);
        if (rc <= 0) {
            AUDIO_LOG_ERROR("timeout, host \"{}:{}\" ist not responding after {} ms", host, port, timeoutMs);
            stop();
            return false;
        }

        int       soError = 0;
        socklen_t soErrorLen = sizeof(soError);
        if (lwip_getsockopt(m_fd, SOL_SOCKET, SO_ERROR, &soError, &soErrorLen) < 0 || soError != 0) {
            AUDIO_LOG_ERROR("connection to {}:{} rejected, SO_ERROR {}", host, static_cast<unsigned>(port), soError);
            stop();
            return false;
        }
    }

    lwip_fcntl(m_fd, F_SETFL, savedFlags);

    if (!applySocketOptions()) {
        stop();
        return false;
    }
    AUDIO_LOG_INFO("connected with {}:{}", host, port);
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int TCP_Client::release() {
    const int fd = m_fd;
    m_fd = SOCKET_INVALID;
    return fd;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void TCP_Client::stop() {
    if (m_fd == SOCKET_INVALID) return;

    lwip_shutdown(m_fd, SHUT_RDWR);
    uint8_t drainBuf[64];
    int     guard = 0;
    while (lwip_recv(m_fd, drainBuf, sizeof(drainBuf), MSG_DONTWAIT) > 0 && ++guard < 512) {}

    lwip_close(m_fd);
    m_fd = SOCKET_INVALID;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int TCP_Client::available() {
    if (m_fd == SOCKET_INVALID) return 0;

    int count = 0;
    if (lwip_ioctl(m_fd, FIONREAD, &count) < 0) return 0;

    return count;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int TCP_Client::read() {
    uint8_t   b = 0;
    const int rc = read(&b, 1);
    if (rc != 1) return -1;

    return static_cast<int>(b);
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int TCP_Client::read(uint8_t* buf, size_t len) {
    if (m_fd == SOCKET_INVALID || !buf || len == 0) return 0;

    if (len > RECV_CHUNK_MAX) len = RECV_CHUNK_MAX;

    const int rc = lwip_recv(m_fd, buf, len, MSG_DONTWAIT);
    if (rc >= 0) return rc;

    if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;

    AUDIO_LOG_ERROR("recv failed, errno {}", errno);
    return -1;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int TCP_Client::print(const char* str) {
    if (m_fd == SOCKET_INVALID || !str) return -1;

    const size_t total = strlen(str);
    size_t       sent = 0;

    while (sent < total) {
        const int rc = lwip_send(m_fd, str + sent, total - sent, 0);
        if (rc > 0) {
            sent += static_cast<size_t>(rc);
            continue;
        }

        if (rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            AUDIO_LOG_ERROR("send timeout after {} from {} bytes", sent, total);
            return -1;
        }

        AUDIO_LOG_ERROR("send failed, errno {}", errno);
        return -1;
    }

    return static_cast<int>(sent);
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void TCP_Client::setTimeout(uint32_t ms) {
    m_timeoutMs = ms;

    if (m_fd != SOCKET_INVALID) applySocketOptions();
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool TCP_Client::applySocketOptions() {
    if (m_fd == SOCKET_INVALID) return false;

    struct timeval tv;
    tv.tv_sec = m_timeoutMs / MS_PER_SECOND;
    tv.tv_usec = (m_timeoutMs % MS_PER_SECOND) * US_PER_MS;

    if (lwip_setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        AUDIO_LOG_ERROR("SO_RCVTIMEO failed, errno {}", errno);
        return false;
    }

    if (lwip_setsockopt(m_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0) {
        AUDIO_LOG_ERROR("SO_SNDTIMEO failed, errno {}", errno);
        return false;
    }

    // Without TCP_NODELAY, the stack aggregates short request headers and delays them by up to 200 ms
    int flag = 1;
    if (lwip_setsockopt(m_fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag)) < 0) { //
        AUDIO_LOG_ERROR("TCP_NODELAY failed, errno {}", errno);
    }

    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool TCP_Client::connected() {
    if (m_fd == SOCKET_INVALID) return false;

    uint8_t   dummy = 0;
    const int rc = lwip_recv(m_fd, &dummy, 1, MSG_DONTWAIT | MSG_PEEK);
    if (rc > 0) return true;
    if (rc == 0) return false; // the peer closed the connection and everything has been read

    switch (errno) {
        case ENOTCONN:
        case EPIPE:
        case ECONNRESET:
        case ECONNREFUSED:
        case ECONNABORTED: return false;
        default: return true;
    }
}

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// 📌📌📌  T C P - C L I E N T S E C U R E   📌📌📌
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// esp-tls insists on a way to check the server; this one sets "no check". It takes the place of esp_crt_bundle_attach.
static esp_err_t attachNoCertCheck(void* conf) {
    mbedtls_ssl_conf_authmode(static_cast<mbedtls_ssl_config*>(conf), MBEDTLS_SSL_VERIFY_NONE);
    return ESP_OK;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool TCP_ClientSecure::connect(const char* host, uint16_t port, uint32_t timeoutMs) {

    if (!host || host[0] == '\0') {
        AUDIO_LOG_ERROR("connect without host name");
        return false;
    }

    bool certRefused = false;
    if (connectOnce(host, port, timeoutMs, m_certCheck != CertCheck::NONE, &certRefused)) return true;

    // the certificate was refused (not a timeout or a network error): with LOG the connection is made anyway
    if (m_certCheck == CertCheck::LOG && certRefused) {
        AUDIO_LOG_WARN("certificate of {}:{} did not pass the check, connecting without a check", host, port);
        return connectOnce(host, port, timeoutMs, false, &certRefused);
    }
    return false;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool TCP_ClientSecure::connectOnce(const char* host, uint16_t port, uint32_t timeoutMs, bool verify, bool* certRefused) {

    stop();

    m_tls = esp_tls_init();
    if (!m_tls) {
        AUDIO_LOG_ERROR("esp_tls_init out of memory");
        return false;
    }

    esp_tls_cfg_t cfg = {};
    cfg.crt_bundle_attach = verify ? esp_crt_bundle_attach : attachNoCertCheck;
    cfg.timeout_ms = static_cast<int>(timeoutMs);

    if (m_proxyHost[0]) {
        // TLS over the tunnel's socket in place of a connection of our own. Without a tunnel there is no connection: an
        // application that sets a proxy means its streams to go through it.
        const int fd = openTunnel(host, port, timeoutMs);
        if (fd == SOCKET_INVALID) {
            stop();
            return false;
        }
        esp_tls_set_conn_sockfd(m_tls, fd); // esp-tls closes it from here on
        esp_tls_set_conn_state(m_tls, ESP_TLS_CONNECTING);
    }

    const int rc = esp_tls_conn_new_sync(host, static_cast<int>(strlen(host)), port, &cfg, m_tls);
    if (rc != 1) {
        int                    tlsCode = 0;
        int                    certFlags = 0;
        esp_tls_error_handle_t errHandle = nullptr;
        if (esp_tls_get_error_handle(m_tls, &errHandle) == ESP_OK && errHandle) esp_tls_get_and_clear_last_error(errHandle, &tlsCode, &certFlags);
        AUDIO_LOG_ERROR("Failed to establish a TLS connection to {}:{}, mbedtls -0x{:04x}, Certificate Flags 0x{:x}", host, port, -tlsCode, certFlags);
        *certRefused = certFlags != 0 || tlsCode == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED || tlsCode == -MBEDTLS_ERR_X509_CERT_VERIFY_FAILED; // esp-tls stores the code without its sign
        stop();
        return false;
    }

    int fd = -1;
    if (esp_tls_get_conn_sockfd(m_tls, &fd) != ESP_OK || fd < 0) {
        AUDIO_LOG_ERROR("TLS socket descriptor cannot be queried");
        stop();
        return false;
    }
    const int flags = lwip_fcntl(fd, F_GETFL, 0);
    lwip_fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    m_net.fd = fd;
    mbedtls_ssl_set_bio(static_cast<mbedtls_ssl_context*>(esp_tls_get_ssl_context(m_tls)), &m_net, mbedtls_net_send, recvWholeHeader, nullptr);

    AUDIO_LOG_INFO("connected with {}:{}", host, port);
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void TCP_ClientSecure::setProxy(const char* host, uint16_t port) {
    snprintf(m_proxyHost, sizeof(m_proxyHost), "%s", host ? host : "");
    m_proxyPort = port;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// Asks the proxy for a tunnel to host:port and returns its socket, ready for the TLS handshake, or SOCKET_INVALID.
int TCP_ClientSecure::openTunnel(const char* host, uint16_t port, uint32_t timeoutMs) {

    TCP_Client tunnel;
    if (!tunnel.connect(m_proxyHost, m_proxyPort, timeoutMs)) return SOCKET_INVALID;

    char request[400];
    snprintf(request, sizeof(request), "CONNECT %s:%u HTTP/1.1\r\nHost: %s:%u\r\n\r\n", host, static_cast<unsigned>(port), host, static_cast<unsigned>(port));
    if (tunnel.print(request) < 0) return SOCKET_INVALID;

    // the answer is a status line and headers up to an empty line; the server behind the tunnel says nothing before we do
    char           reply[512];
    size_t         got = 0;
    bool           complete = false;
    const uint32_t start = millis();
    while (!complete && got < sizeof(reply) - 1 && millis() - start < timeoutMs) {
        const int b = tunnel.read();
        if (b < 0) {
            if (!tunnel.connected()) break;
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        reply[got++] = static_cast<char>(b);
        complete = got >= 4 && memcmp(reply + got - 4, "\r\n\r\n", 4) == 0;
    }
    reply[got] = '\0';
    if (!complete || strncmp(reply, "HTTP/1.", 7) != 0 || strncmp(reply + 9, "200", 3) != 0) {
        if (char* eol = strchr(reply, '\r')) *eol = '\0';
        AUDIO_LOG_ERROR("The proxy {}:{} did not open a tunnel to {}:{}: {}", m_proxyHost, m_proxyPort, host, port, got ? reply : "no answer");
        return SOCKET_INVALID;
    }

    // From here the socket is as esp-tls would have made it for a connection of its own: blocking, and waiting for the server
    // as long as the connection may take. With the short waits of the plain client a slow server would fail the handshake.
    const int fd = tunnel.release();
    const int flags = lwip_fcntl(fd, F_GETFL, 0);
    lwip_fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    struct timeval tv;
    tv.tv_sec = static_cast<time_t>(timeoutMs / 1000);
    tv.tv_usec = static_cast<suseconds_t>((timeoutMs % 1000) * 1000);
    lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// A record header that has arrived only in part stays in the socket until it is complete. The socket does not block, and with
// CONFIG_MBEDTLS_DYNAMIC_BUFFER mbedtls reads the header into a temporary buffer: the part read before "no data yet" would be lost.
int TCP_ClientSecure::recvWholeHeader(void* ctx, unsigned char* buf, size_t len) {
    if (len <= TLS_RECORD_HEADER_LEN) {
        int count = 0;
        if (lwip_ioctl(static_cast<mbedtls_net_context*>(ctx)->fd, FIONREAD, &count) == 0 && count > 0 && static_cast<size_t>(count) < len) return MBEDTLS_ERR_SSL_WANT_READ;
    }
    return mbedtls_net_recv(ctx, buf, len);
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void TCP_ClientSecure::stop() {

    if (!m_tls) { return; }

    esp_tls_conn_destroy(m_tls);
    m_tls = nullptr;
    m_fatalError = false;
    m_peerClosed = false;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int TCP_ClientSecure::available() {

    if (!m_tls) return 0;

    auto* ssl = static_cast<mbedtls_ssl_context*>(esp_tls_get_ssl_context(m_tls));
    if (!ssl) return 0;

    unsigned char dummy = 0;
    const int     rc = mbedtls_ssl_read(ssl, &dummy, 0);
    if(rc == MBEDTLS_ERR_NET_RECV_FAILED){ // .g. https://streams.90s90s.de/rock/mp3-192/streams.90s90s.de/play.m3u8
        return 0; // connection terminated by peer
    }
    if (rc < 0 && rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE && rc != MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
        if (!m_fatalError) AUDIO_LOG_ERROR("TLS read error, mbedtls -0x{:04x}", -rc);
        m_fatalError = true;
        return 0;
    }
    if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) m_peerClosed = true;

    return static_cast<int>(mbedtls_ssl_get_bytes_avail(ssl));
}

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int TCP_ClientSecure::read() {
    uint8_t   b = 0;
    const int rc = read(&b, 1);
    if (rc != 1) return -1;

    return static_cast<int>(b);
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int TCP_ClientSecure::read(uint8_t* buf, size_t len) {
    if (!m_tls || !buf || len == 0) return 0;

    const ssize_t rc = esp_tls_conn_read(m_tls, buf, len);
    if (rc > 0) return static_cast<int>(rc);

    if (rc == 0 || rc == ESP_TLS_ERR_SSL_WANT_READ || rc == ESP_TLS_ERR_SSL_WANT_WRITE || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) { //
        if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) m_peerClosed = true; // end of the connection, not "no data yet"
        return 0;
    }
    if (!m_fatalError) { //
        AUDIO_LOG_ERROR("TLS read error, mbedtls -0x{:04x}", -rc);
    }
    m_fatalError = true;
    return -1;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int TCP_ClientSecure::print(const char* str) {

    if (!m_tls || !str) return -1;

    const size_t  total = strlen(str);
    size_t        sent = 0;
    const int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(m_timeoutMs) * US_PER_MS;

    while (sent < total) {
        const ssize_t rc = esp_tls_conn_write(m_tls, str + sent, total - sent);
        if (rc > 0) {
            sent += static_cast<size_t>(rc);
            continue;
        }

        if (rc == 0 || rc == ESP_TLS_ERR_SSL_WANT_READ || rc == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (esp_timer_get_time() >= deadline) {
                AUDIO_LOG_ERROR("send timeout after {} from {} bytes", sent, total);
                return -1;
            }
            vTaskDelay(SEND_RETRY_DELAY / portTICK_PERIOD_MS);
            continue;
        }

        if (!m_fatalError) { //
            AUDIO_LOG_ERROR("TLS send error, mbedtls -0x{:04x}", -rc);
        }
        m_fatalError = true;
        return -1;
    }

    return static_cast<int>(sent);
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void TCP_ClientSecure::setTimeout(uint32_t ms) { //
    m_timeoutMs = ms;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————

bool TCP_ClientSecure::connected() { //
    return m_tls != nullptr && !m_fatalError && !m_peerClosed;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
