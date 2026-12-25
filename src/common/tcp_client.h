#pragma once

#include <esp_crt_bundle.h>
#include <esp_timer.h>
#include <esp_tls.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <stdio.h>

#ifdef INADDR_NONE
    #undef INADDR_NONE
#endif

namespace {
constexpr int        SOCKET_INVALID = -1;       ///< parameter for "no descriptor open"
constexpr size_t     PORT_STR_LEN = 8;          ///< buffer for the port as text during name resolution
constexpr uint32_t   MS_PER_SECOND = 1000;      ///< milliseconds per second
constexpr uint32_t   US_PER_MS = 1000;          ///< microseconds per millisecond
constexpr size_t     RECV_CHUNK_MAX = 1436;     ///< upper limit per recv call; a TCP segment size similar to that of Arduino
constexpr TickType_t SEND_RETRY_DELAY = 1;      ///< wait time in ticks between two transmission attempts when the buffer is full
constexpr size_t     TLS_RECORD_HEADER_LEN = 5; ///< length of a TLS record header

#define ANSI_ESC_RESET   "\033[0m"
#define ANSI_ESC_BLACK   "\033[30m"
#define ANSI_ESC_RED     "\033[31m"
#define ANSI_ESC_GREEN   "\033[32m"
#define ANSI_ESC_YELLOW  "\033[33m"
#define ANSI_ESC_BLUE    "\033[34m"
#define ANSI_ESC_MAGENTA "\033[35m"
#define ANSI_ESC_CYAN    "\033[36m"
#define ANSI_ESC_WHITE   "\033[37m"
} // namespace

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// 📌📌📌  N E T W O R K - C L I E N T   📌📌📌
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————

class Network_Client {
  public:
    virtual ~Network_Client() = default;
    virtual bool connect(const char* host, uint16_t port, uint32_t timeoutMs) = 0;
    virtual void stop() = 0;
    virtual bool connected() = 0;
    virtual int  available() = 0;
    virtual int  read() = 0;
    virtual int  read(uint8_t* buf, size_t len) = 0;
    virtual int  print(const char* str) = 0;
    virtual void setTimeout(uint32_t ms) = 0;
};

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// 📌📌📌  T C P - C L I E N T   📌📌📌
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————

class TCP_Client : public Network_Client {
  private:
    int      m_fd = -1;         ///< Socket-Deskriptor, -1 wenn keine Verbindung offen ist
    uint32_t m_timeoutMs = 250; ///< Zeitgrenze für Lesen und Schreiben in Millisekunden

  public:
    TCP_Client() = default;
    ~TCP_Client() override { stop(); };

    TCP_Client(const TCP_Client&) = delete;
    TCP_Client& operator=(const TCP_Client&) = delete;
    TCP_Client(TCP_Client&&) = delete;
    TCP_Client& operator=(TCP_Client&&) = delete;

    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool connect(const char* host, uint16_t port, uint32_t timeoutMs) override;
    // ———————————————————————————————————————————————————————————————————————————————————————————————
    /// hands the open socket to the caller, who closes it from then on; SOCKET_INVALID when there is none
    int release();
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void stop() override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    int available() override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    int read() override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    int read(uint8_t* buf, size_t len) override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    int print(const char* str) override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void setTimeout(uint32_t ms) override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
  private:
    bool applySocketOptions();
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
  public:
    bool connected() override;
};
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// 📌📌📌  T C P - C L I E N T S E C U R E   📌📌📌
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————

class TCP_ClientSecure : public Network_Client {
  public:
    /// How the server certificate is checked: VERIFY against the built-in bundle (a server that fails is refused),
    /// NONE not at all, LOG against the bundle, but a server that fails is still connected to, with a warning in the log
    enum class CertCheck : uint8_t { VERIFY, NONE, LOG };

  private:
    CertCheck m_certCheck = CertCheck::VERIFY;
    uint32_t m_timeoutMs = 250;    ///< Zeitgrenze für Lesen und Schreiben in Millisekunden
    esp_tls* m_tls = nullptr;      ///< esp-tls-Handle, nullptr wenn keine Verbindung offen ist
    bool     m_fatalError = false; ///< true nach einem harten TLS-Fehler, connected() meldet dann false
    bool     m_peerClosed = false; ///< true, wenn die Gegenseite die Verbindung geschlossen hat, connected() meldet dann false
    mbedtls_net_context m_net = {SOCKET_INVALID}; ///< socket of the TLS connection, for the receive callback

    char     m_proxyHost[64] = ""; ///< HTTP proxy to connect through, empty for a direct connection
    uint16_t m_proxyPort = 3128;

    static int recvWholeHeader(void* ctx, unsigned char* buf, size_t len);
    int        openTunnel(const char* host, uint16_t port, uint32_t timeoutMs);

  public:
    TCP_ClientSecure() = default;
    ~TCP_ClientSecure() override { stop(); };

    TCP_ClientSecure(const TCP_ClientSecure&) = delete;
    TCP_ClientSecure& operator=(const TCP_ClientSecure&) = delete;
    TCP_ClientSecure(TCP_ClientSecure&&) = delete;
    TCP_ClientSecure& operator=(TCP_ClientSecure&&) = delete;

    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool connect(const char* host, uint16_t port, uint32_t timeoutMs) override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void stop() override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    int available() override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    int read() override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    int read(uint8_t* buf, size_t len) override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    int print(const char* str) override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void setTimeout(uint32_t ms) override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    bool connected() override;
    // —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    void setCertCheck(CertCheck mode) { m_certCheck = mode; }
    // ———————————————————————————————————————————————————————————————————————————————————————————————
    /// An HTTP proxy for the connections that follow: a CONNECT request opens a tunnel through it, and the TLS handshake and the
    /// certificate check are with the server itself. nullptr or an empty host: connect directly.
    void setProxy(const char* host, uint16_t port);

  private:
    bool connectOnce(const char* host, uint16_t port, uint32_t timeoutMs, bool verify, bool* certRefused);
    inline uint32_t IRAM_ATTR millis() { return (uint32_t)(esp_timer_get_time() / 1000ULL); }
};
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
