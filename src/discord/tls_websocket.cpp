#include "pscordia/discord/tls_websocket.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/discord/auth_profile.hpp"
#include "pscordia/platform/ps4_random.hpp"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/sha1.h>
#include <mbedtls/ssl.h>
#include <mbedtls/version.h>
#include <mbedtls/x509_crt.h>

#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace pscordia {

struct TlsWebSocket::Impl {
    mbedtls_net_context net;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt cacert;
    mbedtls_ctr_drbg_context ctrDrbg;
    mbedtls_entropy_context entropy;
    bool initialized = false;

    void initStructs() {
        mbedtls_net_init(&net);
        mbedtls_ssl_init(&ssl);
        mbedtls_ssl_config_init(&conf);
        mbedtls_x509_crt_init(&cacert);
        mbedtls_ctr_drbg_init(&ctrDrbg);
        mbedtls_entropy_init(&entropy);
        mbedtls_entropy_add_source(&entropy, &mbedtlsPs4EntropySource, nullptr, 32, MBEDTLS_ENTROPY_SOURCE_STRONG);
        initialized = true;
    }

    void freeStructs() {
        if (!initialized) {
            return;
        }
        mbedtls_net_free(&net);
        mbedtls_ssl_free(&ssl);
        mbedtls_ssl_config_free(&conf);
        mbedtls_x509_crt_free(&cacert);
        mbedtls_ctr_drbg_free(&ctrDrbg);
        mbedtls_entropy_free(&entropy);
        initialized = false;
    }
};

namespace {

bool fileExists(const std::string& path) {
    struct stat st {};
    return !path.empty() && stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool connectTcpIpv4(const std::string& host,
                    const std::string& port,
                    int& outFd,
                    std::string& outResolvedIp,
                    std::string& outError) {
    outFd = -1;
    outResolvedIp.clear();

    addrinfo hints {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* res = nullptr;
    const int gaiRc = getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
    if (gaiRc != 0 || !res) {
        outError = "getaddrinfo(" + host + ":" + port + ") failed rc=" + std::to_string(gaiRc);
        return false;
    }

    int lastErr = 0;
    for (addrinfo* cur = res; cur != nullptr; cur = cur->ai_next) {
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            lastErr = errno;
            continue;
        }
        timeval tv { 8, 0 };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        if (connect(fd, cur->ai_addr, cur->ai_addrlen) == 0) {
            int nodelay = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
            char ipBuf[INET_ADDRSTRLEN] {};
            const auto* sin = reinterpret_cast<const sockaddr_in*>(cur->ai_addr);
            if (inet_ntop(AF_INET, &sin->sin_addr, ipBuf, sizeof(ipBuf))) {
                outResolvedIp = ipBuf;
            }
            outFd = fd;
            freeaddrinfo(res);
            return true;
        }
        lastErr = errno;
        close(fd);
    }

    freeaddrinfo(res);
    outError = "TCP connect (" + host + ":" + port + ") failed errno=" + std::to_string(lastErr);
    return false;
}

bool connectTcpViaHttpProxy(const std::string& proxyUrl,
                            const std::string& targetHost,
                            const std::string& targetPort,
                            int& outFd,
                            std::string& outResolvedIp,
                            std::string& outError) {
    std::string rest = proxyUrl;
    if (rest.rfind("http://", 0) == 0) rest = rest.substr(7);
    else if (rest.rfind("https://", 0) == 0) rest = rest.substr(8);
    const size_t slash = rest.find('/');
    if (slash != std::string::npos) rest = rest.substr(0, slash);
    // Strip optional user:pass@ (basic auth could be added later if needed)
    std::string authHeader;
    const size_t at = rest.rfind('@');
    if (at != std::string::npos) {
        const std::string creds = rest.substr(0, at);
        rest = rest.substr(at + 1);
        authHeader = "Proxy-Authorization: Basic " + AuthProfile::base64Encode(creds) + "\r\n";
    }
    const size_t colon = rest.rfind(':');
    const std::string pHost = (colon != std::string::npos) ? rest.substr(0, colon) : rest;
    const std::string pPort = (colon != std::string::npos) ? rest.substr(colon + 1) : "8080";
    if (pHost.empty() || pPort.empty()) {
        outError = "Invalid proxy_url: " + proxyUrl;
        return false;
    }

    if (!connectTcpIpv4(pHost, pPort, outFd, outResolvedIp, outError)) {
        return false;
    }

    const std::string req =
        "CONNECT " + targetHost + ":" + targetPort + " HTTP/1.1\r\n"
        "Host: " + targetHost + ":" + targetPort + "\r\n" +
        authHeader + "\r\n";
    size_t sent = 0;
    while (sent < req.size()) {
        const ssize_t n = send(outFd, req.data() + sent, req.size() - sent, 0);
        if (n <= 0) {
            close(outFd);
            outFd = -1;
            outError = "Failed sending HTTP CONNECT to proxy";
            return false;
        }
        sent += static_cast<size_t>(n);
    }

    std::string resp;
    resp.reserve(256);
    char ch = 0;
    while (resp.size() < 4096) {
        const ssize_t n = recv(outFd, &ch, 1, 0);
        if (n <= 0) break;
        resp.push_back(ch);
        if (resp.size() >= 4 && resp.compare(resp.size() - 4, 4, "\r\n\r\n") == 0) break;
    }
    if (resp.find(" 200 ") == std::string::npos) {
        close(outFd);
        outFd = -1;
        outError = "Proxy CONNECT rejected: " + resp.substr(0, resp.find("\r\n"));
        return false;
    }
    return true;
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string computeWsAccept(const std::string& keyB64) {
    static constexpr const char* kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    const std::string concat = keyB64 + kGuid;
    unsigned char hash[20] {};
#if MBEDTLS_VERSION_MAJOR >= 3
    mbedtls_sha1(reinterpret_cast<const unsigned char*>(concat.data()), concat.size(), hash);
#else
    mbedtls_sha1_ret(reinterpret_cast<const unsigned char*>(concat.data()), concat.size(), hash);
#endif
    return AuthProfile::base64Encode(std::string(reinterpret_cast<const char*>(hash), sizeof(hash)));
}

}  // namespace

TlsWebSocket::~TlsWebSocket() {
    close(1000);
    if (impl_) {
        impl_->freeStructs();
        delete impl_;
        impl_ = nullptr;
    }
}

bool TlsWebSocket::parseWssUrl(const std::string& url,
                               std::string& host,
                               std::string& port,
                               std::string& pathAndQuery) {
    std::string rest = url;
    if (rest.rfind("wss://", 0) == 0) {
        rest = rest.substr(6);
    } else if (rest.rfind("https://", 0) == 0) {
        rest = rest.substr(8);
    } else {
        return false;
    }

    const size_t slashPos = rest.find('/');
    std::string authority = (slashPos == std::string::npos) ? rest : rest.substr(0, slashPos);
    pathAndQuery = (slashPos == std::string::npos) ? "/" : rest.substr(slashPos);

    const size_t colonPos = authority.rfind(':');
    if (colonPos != std::string::npos) {
        host = authority.substr(0, colonPos);
        port = authority.substr(colonPos + 1);
    } else {
        host = authority;
        port = "443";
    }
    return !host.empty() && !port.empty();
}

bool TlsWebSocket::connect(const std::string& wssUrl,
                           const std::string& caBundlePath,
                           bool verifyTls,
                           const std::string& userAgent,
                           std::string& outError,
                           const std::string& httpProxyUrl) {
    close(1000);
    if (!impl_) {
        impl_ = new Impl();
    } else {
        impl_->freeStructs();
    }

    std::string host;
    std::string port;
    std::string path;
    if (!parseWssUrl(wssUrl, host, port, path)) {
        outError = "URL WebSocket invalida: " + wssUrl;
        return false;
    }

    PSC_LOG_INFO("WS", "[1/7] initStructs + ctr_drbg_seed");
    impl_->initStructs();

    const char* pers = "pscordia_ws";
    int rc = mbedtls_ctr_drbg_seed(
        &impl_->ctrDrbg,
        mbedtls_entropy_func,
        &impl_->entropy,
        reinterpret_cast<const unsigned char*>(pers),
        std::strlen(pers));
    if (rc != 0) {
        outError = "mbedtls_ctr_drbg_seed failed";
        return false;
    }

    int tcpFd = -1;
    std::string resolvedIp;
    const bool useHttpProxy = !httpProxyUrl.empty() &&
                              (httpProxyUrl.rfind("http://", 0) == 0 || httpProxyUrl.rfind("https://", 0) == 0 ||
                               httpProxyUrl.find("://") == std::string::npos);
    if (useHttpProxy) {
        PSC_LOG_INFO("WS", "[2/7] HTTP CONNECT proxy " + httpProxyUrl + " -> " + host + ":" + port);
        if (!connectTcpViaHttpProxy(httpProxyUrl, host, port, tcpFd, resolvedIp, outError)) {
            return false;
        }
    } else {
        PSC_LOG_INFO("WS", "[2/7] IPv4 DNS + TCP connect to " + host + ":" + port);
        if (!connectTcpIpv4(host, port, tcpFd, resolvedIp, outError)) {
            return false;
        }
    }
    impl_->net.fd = tcpFd;
    PSC_LOG_INFO("WS", "[2/7] TCP connected ip=" + resolvedIp + " fd=" + std::to_string(tcpFd));

    PSC_LOG_INFO("WS", "[3/7] ssl_config_defaults");
    rc = mbedtls_ssl_config_defaults(
        &impl_->conf,
        MBEDTLS_SSL_IS_CLIENT,
        MBEDTLS_SSL_TRANSPORT_STREAM,
        MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0) {
        outError = "mbedtls_ssl_config_defaults failed";
        return false;
    }

    PSC_LOG_INFO("WS", "[4/7] loading CA bundle " + caBundlePath);
    if (verifyTls && fileExists(caBundlePath)) {
        std::ifstream caFile(caBundlePath, std::ios::binary | std::ios::ate);
        const std::streamsize caSize = caFile.is_open() ? static_cast<std::streamsize>(caFile.tellg()) : 0;
        if (caSize > 0) {
            std::vector<unsigned char> pem(static_cast<size_t>(caSize) + 1u, 0);
            caFile.seekg(0, std::ios::beg);
            if (caFile.read(reinterpret_cast<char*>(pem.data()), caSize)) {
                rc = mbedtls_x509_crt_parse(&impl_->cacert, pem.data(), pem.size());
                PSC_LOG_INFO("WS", "[4/7] CA parse rc=" + std::to_string(rc));
            } else {
                rc = -1;
            }
        } else {
            rc = -1;
        }
        if (rc >= 0) {
            mbedtls_ssl_conf_authmode(&impl_->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
            mbedtls_ssl_conf_ca_chain(&impl_->conf, &impl_->cacert, nullptr);
        } else {
            PSC_LOG_WARN("WS", "CA parse failed rc=" + std::to_string(rc) + ", falling back to unverified TLS");
            mbedtls_ssl_conf_authmode(&impl_->conf, MBEDTLS_SSL_VERIFY_NONE);
        }
    } else {
        mbedtls_ssl_conf_authmode(&impl_->conf, MBEDTLS_SSL_VERIFY_NONE);
    }

    mbedtls_ssl_conf_rng(&impl_->conf, mbedtls_ctr_drbg_random, &impl_->ctrDrbg);
    mbedtls_ssl_conf_read_timeout(&impl_->conf, 5000);

    PSC_LOG_INFO("WS", "[5/7] ssl_setup + set_hostname");
    rc = mbedtls_ssl_setup(&impl_->ssl, &impl_->conf);
    if (rc != 0) {
        outError = "mbedtls_ssl_setup failed";
        return false;
    }

    rc = mbedtls_ssl_set_hostname(&impl_->ssl, host.c_str());
    if (rc != 0) {
        outError = "mbedtls_ssl_set_hostname failed";
        return false;
    }

    mbedtls_ssl_set_bio(&impl_->ssl, &impl_->net, mbedtls_net_send, mbedtls_net_recv, mbedtls_net_recv_timeout);

    PSC_LOG_INFO("WS", "[6/7] mbedtls_ssl_handshake");
    while ((rc = mbedtls_ssl_handshake(&impl_->ssl)) != 0) {
        if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
            char buf[96];
            mbedtls_strerror(rc, buf, sizeof(buf));
            outError = std::string("TLS handshake failed: ") + buf;
            return false;
        }
    }

    PSC_LOG_INFO("WS", "[7/7] HTTP 101 WebSocket Upgrade");
    unsigned char rawKey[16] {};
    mbedtls_ctr_drbg_random(&impl_->ctrDrbg, rawKey, sizeof(rawKey));
    const std::string wsKey = AuthProfile::base64Encode(
        std::string(reinterpret_cast<const char*>(rawKey), sizeof(rawKey)));

    std::string req =
        "GET " + path + " HTTP/1.1\r\n"
        "Host: " + host + "\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: " + wsKey + "\r\n"
        "Sec-WebSocket-Version: 13\r\n";
    if (host.find("discord.gg") != std::string::npos || host.find("discord.com") != std::string::npos) {
        req += "Origin: https://discord.com\r\n";
    }
    req += "User-Agent: " + userAgent + "\r\n\r\n";

    if (!sendAll(reinterpret_cast<const uint8_t*>(req.data()), req.size())) {
        outError = "Error enviando HTTP Upgrade WebSocket";
        return false;
    }

    std::string respHeader;
    respHeader.reserve(1024);
    char ch = 0;
    while (respHeader.size() < 8192) {
        const int n = mbedtls_ssl_read(&impl_->ssl, reinterpret_cast<unsigned char*>(&ch), 1);
        if (n <= 0) {
            if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) {
                continue;
            }
            outError = "Timeout leyendo HTTP 101 de WebSocket";
            return false;
        }
        respHeader.push_back(ch);
        if (respHeader.size() >= 4 &&
            respHeader.compare(respHeader.size() - 4, 4, "\r\n\r\n") == 0) {
            break;
        }
    }

    if (respHeader.find("101") == std::string::npos) {
        outError = "WebSocket rechazo Upgrade: " + respHeader.substr(0, respHeader.find("\r\n"));
        return false;
    }

    const std::string expectedAccept = computeWsAccept(wsKey);
    if (toLowerAscii(respHeader).find(toLowerAscii(expectedAccept)) == std::string::npos) {
        outError = "Sec-WebSocket-Accept invalido";
        return false;
    }

    connected_ = true;
    PSC_LOG_INFO("WS", "WebSocket connected!");
    return true;
}

void TlsWebSocket::close(uint16_t code) {
    if (connected_ && impl_ && impl_->initialized) {
        uint8_t payload[2] = {
            static_cast<uint8_t>((code >> 8) & 0xFF),
            static_cast<uint8_t>(code & 0xFF)
        };
        sendRawFrame(WsOpcode::Close, payload, sizeof(payload));
        mbedtls_ssl_close_notify(&impl_->ssl);
    }
    connected_ = false;
    if (impl_ && impl_->initialized) {
        impl_->freeStructs();
    }
}

bool TlsWebSocket::sendAll(const uint8_t* data, size_t len) {
    if (!impl_ || !impl_->initialized) {
        return false;
    }
    size_t sent = 0;
    while (sent < len) {
        const int n = mbedtls_ssl_write(&impl_->ssl, data + sent, len - sent);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n != MBEDTLS_ERR_SSL_WANT_READ && n != MBEDTLS_ERR_SSL_WANT_WRITE) {
            return false;
        }
    }
    return true;
}

bool TlsWebSocket::sendRawFrame(WsOpcode opcode, const uint8_t* data, size_t len) {
    if (!impl_ || !impl_->initialized) {
        return false;
    }
    std::vector<uint8_t> frame;
    frame.reserve(14 + len);

    frame.push_back(static_cast<uint8_t>(0x80u | static_cast<uint8_t>(opcode)));

    if (len <= 125) {
        frame.push_back(static_cast<uint8_t>(0x80u | len));
    } else if (len <= 65535) {
        frame.push_back(static_cast<uint8_t>(0x80u | 126u));
        frame.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
        frame.push_back(static_cast<uint8_t>(len & 0xFF));
    } else {
        frame.push_back(static_cast<uint8_t>(0x80u | 127u));
        const uint64_t len64 = static_cast<uint64_t>(len);
        for (int shift = 56; shift >= 0; shift -= 8) {
            frame.push_back(static_cast<uint8_t>((len64 >> shift) & 0xFF));
        }
    }

    uint8_t mask[4] {};
    mbedtls_ctr_drbg_random(&impl_->ctrDrbg, mask, sizeof(mask));
    frame.insert(frame.end(), mask, mask + 4);

    const size_t payloadOffset = frame.size();
    frame.resize(payloadOffset + len);
    for (size_t i = 0; i < len; ++i) {
        frame[payloadOffset + i] = data[i] ^ mask[i & 3];
    }

    if (!sendAll(frame.data(), frame.size())) {
        connected_ = false;
        return false;
    }
    return true;
}

bool TlsWebSocket::sendText(const std::string& text) {
    if (!connected_) {
        return false;
    }
    return sendRawFrame(WsOpcode::Text, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

bool TlsWebSocket::sendBinary(const uint8_t* data, size_t len) {
    if (!connected_) {
        return false;
    }
    return sendRawFrame(WsOpcode::Binary, data, len);
}

int TlsWebSocket::recvExact(uint8_t* dst, size_t len, int firstByteTimeoutMs) {
    if (!impl_ || !impl_->initialized) {
        return -1;
    }
    mbedtls_ssl_conf_read_timeout(&impl_->conf, static_cast<uint32_t>(firstByteTimeoutMs));

    size_t got = 0;
    while (got < len) {
        const int n = mbedtls_ssl_read(&impl_->ssl, dst + got, len - got);
        if (n > 0) {
            got += static_cast<size_t>(n);
            mbedtls_ssl_conf_read_timeout(&impl_->conf, 5000);
            continue;
        }
        if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_TIMEOUT) {
            if (got == 0) {
                return 0;
            }
            continue;
        }
        return -1;
    }
    return 1;
}

int TlsWebSocket::pollFrame(WsFrame& outFrame, int timeoutMs) {
    if (!connected_) {
        return -1;
    }

    WsOpcode assembledOpcode = WsOpcode::Text;
    std::vector<uint8_t> assembled;
    bool firstFragment = true;

    while (true) {
        uint8_t hdr[2] {};
        const int rc = recvExact(hdr, 2, firstFragment ? timeoutMs : 5000);
        if (rc == 0) {
            return firstFragment ? 0 : -1;
        }
        if (rc < 0) {
            connected_ = false;
            return -1;
        }

        const bool fin = (hdr[0] & 0x80u) != 0;
        const WsOpcode op = static_cast<WsOpcode>(hdr[0] & 0x0Fu);
        const bool masked = (hdr[1] & 0x80u) != 0;
        uint64_t len = (hdr[1] & 0x7Fu);

        if (len == 126) {
            uint8_t ext[2] {};
            if (recvExact(ext, 2, 5000) <= 0) {
                connected_ = false;
                return -1;
            }
            len = (static_cast<uint64_t>(ext[0]) << 8) | ext[1];
        } else if (len == 127) {
            uint8_t ext[8] {};
            if (recvExact(ext, 8, 5000) <= 0) {
                connected_ = false;
                return -1;
            }
            len = 0;
            for (int i = 0; i < 8; ++i) {
                len = (len << 8) | ext[i];
            }
        }

        if (len > 16u * 1024u * 1024u) {
            connected_ = false;
            return -1;
        }

        uint8_t maskKey[4] {};
        if (masked && recvExact(maskKey, 4, 5000) <= 0) {
            connected_ = false;
            return -1;
        }

        const bool isControl = (op == WsOpcode::Ping || op == WsOpcode::Pong || op == WsOpcode::Close);
        if (isControl) {
            std::vector<uint8_t> ctrl(static_cast<size_t>(len));
            if (len > 0 && recvExact(ctrl.data(), ctrl.size(), 5000) <= 0) {
                connected_ = false;
                return -1;
            }
            if (masked) {
                for (size_t i = 0; i < ctrl.size(); ++i) {
                    ctrl[i] ^= maskKey[i & 3];
                }
            }
            if (op == WsOpcode::Ping) {
                sendRawFrame(WsOpcode::Pong, ctrl.data(), ctrl.size());
                if (firstFragment) {
                    return 0;
                }
                continue;
            }
            if (op == WsOpcode::Pong) {
                if (firstFragment) {
                    return 0;
                }
                continue;
            }
            // Close frame
            outFrame.opcode = WsOpcode::Close;
            outFrame.payload = std::move(ctrl);
            outFrame.closeCode = 0;
            outFrame.closeReason.clear();
            if (outFrame.payload.size() >= 2) {
                outFrame.closeCode = static_cast<uint16_t>(
                    (static_cast<uint16_t>(outFrame.payload[0]) << 8) | outFrame.payload[1]);
                if (outFrame.payload.size() > 2) {
                    outFrame.closeReason.assign(
                        reinterpret_cast<const char*>(outFrame.payload.data() + 2),
                        outFrame.payload.size() - 2);
                }
            }
            connected_ = false;
            return -1;
        }

        if (assembled.size() + static_cast<size_t>(len) > 16u * 1024u * 1024u) {
            connected_ = false;
            return -1;
        }

        if (op != WsOpcode::Continuation) {
            assembledOpcode = op;
        }

        // Read directly into `assembled` to avoid allocating a duplicate multi-MB chunk buffer.
        const size_t offset = assembled.size();
        assembled.resize(offset + static_cast<size_t>(len));
        if (len > 0 && recvExact(assembled.data() + offset, static_cast<size_t>(len), 5000) <= 0) {
            connected_ = false;
            return -1;
        }
        if (masked) {
            for (size_t i = 0; i < static_cast<size_t>(len); ++i) {
                assembled[offset + i] ^= maskKey[i & 3];
            }
        }
        firstFragment = false;

        if (fin) {
            outFrame.opcode = assembledOpcode;
            outFrame.payload = std::move(assembled);
            outFrame.closeCode = 0;
            outFrame.closeReason.clear();
            return 1;
        }
    }
}

}  // namespace pscordia
