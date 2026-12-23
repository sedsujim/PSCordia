#include "pscordia/discord/remote_auth.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/discord/auth_profile.hpp"
#include "pscordia/discord/qrcodegen.hpp"

#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <curl/curl.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __PS4__
#include <orbis/NetCtl.h>
#endif

namespace pscordia {

namespace {

constexpr uint16_t kSetupPorts[] = { 8088, 8089, 8090 };

std::string detectLocalLanIp() {
#ifdef __PS4__
    OrbisNetCtlInfo info {};
    if (sceNetCtlGetInfo(ORBIS_NET_CTL_INFO_IP_ADDRESS, &info) == 0) {
        std::string ip(info.ip_address);
        if (!ip.empty() && ip != "0.0.0.0" && ip.rfind("127.", 0) != 0) {
            return ip;
        }
    }
#endif
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return {};
    }
    sockaddr_in remote {};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(53);
    inet_pton(AF_INET, "1.1.1.1", &remote.sin_addr);

    std::string result;
    if (connect(fd, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) == 0) {
        sockaddr_in local {};
        socklen_t len = sizeof(local);
        if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            char ipBuf[INET_ADDRSTRLEN] {};
            if (inet_ntop(AF_INET, &local.sin_addr, ipBuf, sizeof(ipBuf))) {
                std::string ip(ipBuf);
                if (!ip.empty() && ip != "0.0.0.0" && ip.rfind("127.", 0) != 0) {
                    result = ip;
                }
            }
        }
    }
    close(fd);
    return result;
}

std::string trimAndCleanToken(std::string tok) {
    auto isTrim = [](unsigned char c) {
        return std::isspace(c) || c == '"' || c == '\'';
    };
    while (!tok.empty() && isTrim(static_cast<unsigned char>(tok.front()))) {
        tok.erase(tok.begin());
    }
    while (!tok.empty() && isTrim(static_cast<unsigned char>(tok.back()))) {
        tok.pop_back();
    }
    if (tok.rfind("Bot ", 0) == 0 || tok.rfind("bot ", 0) == 0) {
        tok = tok.substr(4);
        while (!tok.empty() && isTrim(static_cast<unsigned char>(tok.front()))) {
            tok.erase(tok.begin());
        }
    }
    return tok;
}

void sendHttpResponse(int clientFd, int statusCode, const char* statusText,
                      const char* contentType, const std::string& body) {
    std::string resp =
        "HTTP/1.1 " + std::to_string(statusCode) + " " + statusText + "\r\n"
        "Content-Type: " + contentType + "\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n" + body;
    size_t sent = 0;
    while (sent < resp.size()) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(clientFd, &wfds);
        timeval tv { 3, 0 };
        const int r = select(clientFd + 1, nullptr, &wfds, nullptr, &tv);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            break;
        }
        const ssize_t n = send(clientFd, resp.data() + sent, resp.size() - sent, 0);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        } else {
            break;
        }
    }
    shutdown(clientFd, SHUT_WR);
}

bool readHttpRequest(int clientFd, std::string& outRaw) {
    outRaw.clear();
    outRaw.reserve(4096);
    char buf[1024];
    size_t headerEnd = std::string::npos;
    size_t contentLength = 0;

    while (outRaw.size() < 16384) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(clientFd, &rfds);
        timeval tv { 3, 0 };
        const int r = select(clientFd + 1, &rfds, nullptr, nullptr, &tv);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            break;
        }
        const ssize_t n = recv(clientFd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        if (n == 0) {
            break;
        }
        outRaw.append(buf, static_cast<size_t>(n));
        if (headerEnd == std::string::npos) {
            headerEnd = outRaw.find("\r\n\r\n");
            if (headerEnd != std::string::npos) {
                std::string hdrLower = outRaw.substr(0, headerEnd);
                for (char& c : hdrLower) {
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
                const size_t clPos = hdrLower.find("content-length:");
                if (clPos != std::string::npos) {
                    size_t vPos = clPos + 15;
                    while (vPos < hdrLower.size() && hdrLower[vPos] == ' ') ++vPos;
                    contentLength = static_cast<size_t>(std::strtoul(hdrLower.c_str() + vPos, nullptr, 10));
                    if (contentLength > 12288) {
                        contentLength = 12288;
                    }
                }
            }
        }
        if (headerEnd != std::string::npos && outRaw.size() >= headerEnd + 4 + contentLength) {
            break;
        }
    }
    return !outRaw.empty();
}

const std::string& setupHtmlPage() {
    static const std::string kHtml = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<title>PSCordia PS4 Wi-Fi Setup</title>
<style>
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;background:#0e1017;color:#eef1f8;min-height:100vh;display:flex;align-items:center;justify-content:center;padding:18px}
.card{width:100%;max-width:460px;background:#171a24;border:1px solid #2b3042;border-radius:16px;padding:24px;box-shadow:0 18px 48px rgba(0,0,0,.45)}
.top{display:flex;justify-content:space-between;align-items:center;margin-bottom:14px}
h1{font-size:21px;font-weight:700;color:#fff}
.badge{font-size:11px;font-weight:700;background:#242b47;color:#8fa3ff;border:1px solid #5865f2;border-radius:999px;padding:4px 10px}
.sub{font-size:13.5px;color:#9da5bc;line-height:1.45;margin-bottom:18px}
label{display:block;font-size:12px;font-weight:700;text-transform:uppercase;letter-spacing:.05em;color:#9da5bc;margin-bottom:6px;margin-top:14px}
select,input{width:100%;background:#0e1017;color:#fff;border:1px solid #2e3448;border-radius:10px;padding:12px 14px;font-size:15px;outline:none}
select:focus,input:focus{border-color:#5865f2}
.row{display:flex;gap:8px;align-items:center}
.row input{flex:1}
.ghost{background:#232736;color:#cfd5e6;border:1px solid #32384d;border-radius:10px;padding:12px 13px;font-size:13px;cursor:pointer;white-space:nowrap}
.btn{width:100%;margin-top:20px;background:#5865f2;color:#fff;border:none;border-radius:10px;padding:14px;font-size:15px;font-weight:700;cursor:pointer}
.btn:active{transform:scale(.99)}
.btn:disabled{opacity:.6;cursor:wait}
.msg{margin-top:14px;padding:12px 14px;border-radius:10px;font-size:13.5px;display:none;line-height:1.4}
.msg.ok{display:block;background:#132b1e;border:1px solid #23a55a;color:#7ef0ab}
.msg.err{display:block;background:#2e1619;border:1px solid #f23f42;color:#ff9b9d}
details{margin-top:18px;background:#11141d;border:1px solid #262b3d;border-radius:10px;padding:12px 14px;font-size:13px;color:#b8c0d6}
summary{cursor:pointer;font-weight:600;color:#8fa3ff}
details ol{margin-top:10px;padding-left:18px;line-height:1.6}
code{background:#1e2333;padding:2px 5px;border-radius:5px;font-size:12px;color:#e4e9ff;word-break:break-all}
.lang{background:none;border:1px solid #2e3448;color:#9da5bc;border-radius:8px;padding:4px 9px;font-size:12px;cursor:pointer}
</style>
</head>
<body>
<div class="card">
  <div class="top">
    <h1>PSCordia PS4</h1>
    <div style="display:flex;gap:8px;align-items:center">
      <span class="badge">Wi-Fi Setup</span>
      <button class="lang" id="langBtn" type="button">ES</button>
    </div>
  </div>
  <p class="sub" id="subTxt">Send your Discord token directly to your PS4 over local Wi-Fi. No FTP, no USB, and no login CAPTCHA.</p>

  <form id="f">
    <label for="acct" id="acctLbl">Account Type</label>
    <select id="acct">
      <option value="user" id="optUser">User Account (Personal / Alt)</option>
      <option value="bot" id="optBot">Bot Token</option>
    </select>

    <label for="tok" id="tokLbl">Discord Token</label>
    <div class="row">
      <input id="tok" type="password" autocomplete="off" spellcheck="false" placeholder="Paste your Discord token here..." required>
      <button class="ghost" type="button" id="toggleBtn">Show</button>
    </div>

    <button class="btn" id="saveBtn" type="submit">Save &amp; Connect to PS4</button>
  </form>

  <div class="msg" id="msg"></div>

  <details>
    <summary id="helpSum">How do I get my Discord token?</summary>
    <ol id="helpList">
      <li>Open <code>discord.com/app</code> in Chrome/Edge/Firefox on PC (or desktop mode) and sign in.</li>
      <li>Press <code>F12</code> &rarr; <b>Network</b> tab &rarr; filter by <code>api/v9</code> (or <code>messages</code>).</li>
      <li>Click any channel or request, scroll to <b>Request Headers</b>, and copy the <code>Authorization</code> value.</li>
      <li>Paste it above and tap <b>Save &amp; Connect to PS4</b>. Your token stays strictly on your local LAN.</li>
    </ol>
  </details>
</div>
<script>
let es = (navigator.language || "").toLowerCase().startsWith("es");
const T = {
  en: {
    btnLang: "ES",
    sub: "Send your Discord token directly to your PS4 over local Wi-Fi. No FTP, no USB, and no login CAPTCHA.",
    acct: "Account Type", optUser: "User Account (Personal / Alt)", optBot: "Bot Token",
    tok: "Discord Token", ph: "Paste your Discord token here...", show: "Show", hide: "Hide",
    save: "Save & Connect to PS4", saving: "Sending to PS4...",
    ok: "Saved on PS4! Check your TV — PSCordia is connecting to Discord now.",
    help: "How do I get my Discord token?"
  },
  es: {
    btnLang: "EN",
    sub: "Envia tu token de Discord directo a tu PS4 por Wi-Fi local. Sin FTP, sin USB y sin CAPTCHA.",
    acct: "Tipo de Cuenta", optUser: "Cuenta de Usuario (Personal / Alt)", optBot: "Token de Bot",
    tok: "Token de Discord", ph: "Pega tu token de Discord aqui...", show: "Ver", hide: "Ocultar",
    save: "Guardar y Conectar en PS4", saving: "Enviando a la PS4...",
    ok: "Guardado en la PS4! Mira tu TV — PSCordia se esta conectando a Discord ahora.",
    help: "Como saco mi token de Discord?"
  }
};
const el = id => document.getElementById(id);
function applyLang(){
  const t = es ? T.es : T.en;
  el("langBtn").textContent = t.btnLang;
  el("subTxt").textContent = t.sub;
  el("acctLbl").textContent = t.acct;
  el("optUser").textContent = t.optUser;
  el("optBot").textContent = t.optBot;
  el("tokLbl").textContent = t.tok;
  el("tok").placeholder = t.ph;
  el("toggleBtn").textContent = el("tok").type === "password" ? t.show : t.hide;
  el("saveBtn").textContent = t.save;
  el("helpSum").textContent = t.help;
}
el("langBtn").onclick = () => { es = !es; applyLang(); };
el("toggleBtn").onclick = () => {
  const inp = el("tok");
  inp.type = inp.type === "password" ? "text" : "password";
  applyLang();
};
applyLang();
el("f").onsubmit = async (e) => {
  e.preventDefault();
  const t = es ? T.es : T.en;
  const msg = el("msg");
  const btn = el("saveBtn");
  msg.className = "msg";
  btn.disabled = true;
  btn.textContent = t.saving;
  try {
    const r = await fetch("/save", {
      method: "POST",
      headers: {"Content-Type": "application/json"},
      body: JSON.stringify({
        token: el("tok").value,
        account_type: el("acct").value,
        user_agent: navigator.userAgent || ""
      })
    });
    const j = await r.json();
    if (r.ok && j.ok) {
      msg.className = "msg ok";
      msg.textContent = t.ok;
    } else {
      msg.className = "msg err";
      msg.textContent = j.error || ("HTTP " + r.status);
    }
  } catch (err) {
    msg.className = "msg err";
    msg.textContent = String(err);
  }
  btn.disabled = false;
  btn.textContent = t.save;
};
</script>
</body>
</html>
)HTML";
    return kHtml;
}

}  // namespace

RemoteAuthClient::~RemoteAuthClient() {
    stop();
}

void RemoteAuthClient::start(const AppConfig& baseConfig) {
    stop();
    {
        std::lock_guard<std::mutex> lk(mutex_);
        snap_ = RemoteAuthSnapshot{};
        snap_.status = RemoteAuthStatus::Connecting;
        snap_.statusDetail = "Starting local PS4 Wi-Fi setup server...";
        snap_.accountType = baseConfig.accountType;
    }
    running_.store(true, std::memory_order_relaxed);
    if (!worker_.start([this, baseConfig]() { workerLoop(baseConfig); }, 512u * 1024u)) {
        running_.store(false, std::memory_order_relaxed);
        setState(RemoteAuthStatus::Error, "Failed to start Wi-Fi setup server thread");
    }
}

void RemoteAuthClient::stop() {
    running_.store(false, std::memory_order_relaxed);
    if (worker_.joinable()) {
        worker_.join();
    }
}

RemoteAuthSnapshot RemoteAuthClient::snapshot() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return snap_;
}

std::string RemoteAuthClient::consumeToken() {
    std::lock_guard<std::mutex> lk(mutex_);
    std::string out = std::move(snap_.token);
    snap_.token.clear();
    return out;
}

AccountType RemoteAuthClient::consumeAccountType() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return snap_.accountType;
}

std::string RemoteAuthClient::consumeUserAgent() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return snap_.userAgent;
}

void RemoteAuthClient::setState(RemoteAuthStatus st, const std::string& detail) {
    std::lock_guard<std::mutex> lk(mutex_);
    snap_.status = st;
    if (!detail.empty()) {
        snap_.statusDetail = detail;
    }
}

void RemoteAuthClient::workerLoop(AppConfig /*baseConfig*/) {
    int listenFd = -1;
    uint16_t boundPort = 0;

    try {
        for (uint16_t port : kSetupPorts) {
            const int fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0) {
                continue;
            }
            int yes = 1;
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#ifdef SO_NOSIGPIPE
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
            sockaddr_in addr {};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(port);
            addr.sin_addr.s_addr = htonl(INADDR_ANY);

            if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 && listen(fd, 8) == 0) {
                listenFd = fd;
                boundPort = port;
                break;
            }
            close(fd);
        }

        if (listenFd < 0) {
            PSC_LOG_ERROR("WIFI-AUTH", "Could not bind local setup HTTP server on ports 8088-8090");
            setState(RemoteAuthStatus::Error, "Could not open local Wi-Fi setup port (8088-8090)");
            running_.store(false, std::memory_order_relaxed);
            return;
        }

        const int fl = fcntl(listenFd, F_GETFL, 0);
        if (fl >= 0) {
            fcntl(listenFd, F_SETFL, fl | O_NONBLOCK);
        }

        const std::string lanIp = detectLocalLanIp();
        const std::string setupUrl = lanIp.empty()
            ? ("http://<PS4-IP>:" + std::to_string(boundPort))
            : ("http://" + lanIp + ":" + std::to_string(boundPort));

        const auto qr = qrcodegen::QrCode::encodeText(setupUrl.c_str(), qrcodegen::QrCode::Ecc::LOW);
        const int sz = qr.getSize();
        std::vector<uint8_t> mods(static_cast<size_t>(sz * sz), 0);
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                mods[static_cast<size_t>(y * sz + x)] = qr.getModule(x, y) ? 1u : 0u;
            }
        }

        {
            std::lock_guard<std::mutex> lk(mutex_);
            snap_.status = RemoteAuthStatus::ReadyForScan;
            snap_.qrUrl = setupUrl;
            snap_.qrSize = sz;
            snap_.qrModules = std::move(mods);
            snap_.statusDetail = "Open " + setupUrl + " on your phone or PC (same Wi-Fi)";
        }
        PSC_LOG_INFO("WIFI-AUTH", "Local Wi-Fi setup page ready at " + setupUrl);

        while (running_.load(std::memory_order_relaxed)) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listenFd, &rfds);
            timeval tv { 0, 150000 };  // 150 ms poll
            const int ready = select(listenFd + 1, &rfds, nullptr, nullptr, &tv);
            if (ready <= 0) {
                continue;
            }

            sockaddr_in cliAddr {};
            socklen_t cliLen = sizeof(cliAddr);
            const int cliFd = accept(listenFd, reinterpret_cast<sockaddr*>(&cliAddr), &cliLen);
            if (cliFd < 0) {
                continue;
            }

            // On FreeBSD / PS4 Orbis, accept() inherits O_NONBLOCK from listenFd!
            // Clear O_NONBLOCK so blocking/select-guarded HTTP reads & writes never abort with EAGAIN.
            const int cfl = fcntl(cliFd, F_GETFL, 0);
            if (cfl >= 0 && (cfl & O_NONBLOCK)) {
                fcntl(cliFd, F_SETFL, cfl & ~O_NONBLOCK);
            }

            timeval ioTv { 3, 0 };
            setsockopt(cliFd, SOL_SOCKET, SO_RCVTIMEO, &ioTv, sizeof(ioTv));
            setsockopt(cliFd, SOL_SOCKET, SO_SNDTIMEO, &ioTv, sizeof(ioTv));
#ifdef SO_NOSIGPIPE
            int yes = 1;
            setsockopt(cliFd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif

            std::string rawReq;
            if (readHttpRequest(cliFd, rawReq)) {
                const size_t lineEnd = rawReq.find("\r\n");
                const std::string reqLine = (lineEnd == std::string::npos) ? rawReq : rawReq.substr(0, lineEnd);

                if (reqLine.rfind("GET /favicon.ico", 0) == 0) {
                    sendHttpResponse(cliFd, 204, "No Content", "text/plain", "");
                } else if (reqLine.rfind("POST /save", 0) == 0) {
                    const size_t bodyPos = rawReq.find("\r\n\r\n");
                    const std::string body = (bodyPos == std::string::npos) ? "" : rawReq.substr(bodyPos + 4);
                    try {
                        auto j = nlohmann::json::parse(body);
                        const std::string tok = trimAndCleanToken(j.value("token", ""));
                        const std::string acctStr = j.value("account_type", "user");
                        const std::string uaStr = j.value("user_agent", "");
                        const AccountType acct = (acctStr == "bot") ? AccountType::Bot : AccountType::User;

                        if (tok.size() < 20) {
                            sendHttpResponse(cliFd, 400, "Bad Request", "application/json",
                                             "{\"ok\":false,\"error\":\"Token looks too short. Copy the full Discord token.\"}");
                        } else {
                            sendHttpResponse(cliFd, 200, "OK", "application/json", "{\"ok\":true}");
                            {
                                std::lock_guard<std::mutex> lk(mutex_);
                                snap_.token = tok;
                                snap_.accountType = acct;
                                snap_.userAgent = uaStr;
                                snap_.status = RemoteAuthStatus::Success;
                                snap_.statusDetail = "Token received! Saving & connecting to Discord...";
                            }
                            PSC_LOG_INFO("WIFI-AUTH", "Received Discord token via Wi-Fi setup page (ua_len=" +
                                                      std::to_string(uaStr.size()) + ")");
                            close(cliFd);
                            break;
                        }
                    } catch (...) {
                        sendHttpResponse(cliFd, 400, "Bad Request", "application/json",
                                         "{\"ok\":false,\"error\":\"Invalid request payload\"}");
                    }
                } else {
                    setState(RemoteAuthStatus::ReadyForScan, "Page opened on phone/PC — paste your token and tap Save");
                    sendHttpResponse(cliFd, 200, "OK", "text/html; charset=utf-8", setupHtmlPage());
                }
            }

            close(cliFd);
        }
    } catch (const std::exception& ex) {
        PSC_LOG_ERROR("WIFI-AUTH", std::string("Exception: ") + ex.what());
        setState(RemoteAuthStatus::Error, ex.what());
    } catch (...) {
        PSC_LOG_ERROR("WIFI-AUTH", "Unknown exception in Wi-Fi setup server");
        setState(RemoteAuthStatus::Error, "Unexpected Wi-Fi setup server error");
    }

    if (listenFd >= 0) {
        close(listenFd);
    }
    running_.store(false, std::memory_order_relaxed);
}

namespace {

size_t authCurlWriteCb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    const size_t total = size * nmemb;
    out->append(ptr, total);
    return total;
}

DirectLoginResult performDiscordAuthPost(const AppConfig& baseCfg,
                                         const char* url,
                                         const nlohmann::json& payload) {
    DirectLoginResult result;
    CURL* curl = curl_easy_init();
    if (!curl) {
        result.error = "curl_easy_init failed";
        return result;
    }

    AppConfig userCfg = baseCfg;
    userCfg.accountType = AccountType::User;
    AuthProfile auth(userCfg);
    const std::string locale = userCfg.locale.empty() ? std::string("en-US") : userCfg.locale;
    const std::string caPath = resolveCaBundlePath();

    curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &authCurlWriteCb);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (!userCfg.proxyUrl.empty()) {
        curl_easy_setopt(curl, CURLOPT_PROXY, userCfg.proxyUrl.c_str());
    }
    if (userCfg.verifyTls && !caPath.empty()) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_CAINFO, caPath.c_str());
    } else {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }

    // Pre-flight GET /api/v9/experiments for X-Fingerprint + __dcfduid/__sdcfduid cookies
    std::string fingerprint;
    {
        std::string expResp;
        curl_slist* expHdr = nullptr;
        expHdr = curl_slist_append(expHdr, "Accept: */*");
        expHdr = curl_slist_append(expHdr, "Accept-Language: en-US,en;q=0.9");
        expHdr = curl_slist_append(expHdr, ("User-Agent: " + auth.userAgent()).c_str());
        expHdr = curl_slist_append(expHdr, ("X-Super-Properties: " + auth.superPropertiesBase64()).c_str());
        expHdr = curl_slist_append(expHdr, ("X-Discord-Locale: " + locale).c_str());
        expHdr = curl_slist_append(expHdr, "Referer: https://discord.com/login");
        expHdr = curl_slist_append(expHdr, "Sec-Fetch-Dest: empty");
        expHdr = curl_slist_append(expHdr, "Sec-Fetch-Mode: cors");
        expHdr = curl_slist_append(expHdr, "Sec-Fetch-Site: same-origin");

        curl_easy_setopt(curl, CURLOPT_URL, "https://discord.com/api/v9/experiments");
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, expHdr);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &expResp);

        const CURLcode er = curl_easy_perform(curl);
        long expCode = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &expCode);
        curl_slist_free_all(expHdr);
        if (er == CURLE_OK && expCode >= 200 && expCode < 300) {
            try {
                auto ej = nlohmann::json::parse(expResp);
                fingerprint = ej.value("fingerprint", "");
            } catch (...) {
            }
        }
    }

    const std::string bodyStr = payload.dump();
    std::string response;
    curl_slist* hdr = nullptr;
    hdr = curl_slist_append(hdr, "Content-Type: application/json");
    hdr = curl_slist_append(hdr, "Accept: */*");
    hdr = curl_slist_append(hdr, "Accept-Language: en-US,en;q=0.9");
    hdr = curl_slist_append(hdr, ("User-Agent: " + auth.userAgent()).c_str());
    hdr = curl_slist_append(hdr, ("X-Super-Properties: " + auth.superPropertiesBase64()).c_str());
    hdr = curl_slist_append(hdr, ("X-Discord-Locale: " + locale).c_str());
    hdr = curl_slist_append(hdr, "X-Discord-Timezone: UTC");
    if (!fingerprint.empty()) {
        hdr = curl_slist_append(hdr, ("X-Fingerprint: " + fingerprint).c_str());
    }
    hdr = curl_slist_append(hdr, "Origin: https://discord.com");
    hdr = curl_slist_append(hdr, "Referer: https://discord.com/login");
    hdr = curl_slist_append(hdr, "Sec-Fetch-Dest: empty");
    hdr = curl_slist_append(hdr, "Sec-Fetch-Mode: cors");
    hdr = curl_slist_append(hdr, "Sec-Fetch-Site: same-origin");

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, bodyStr.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(bodyStr.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);

    const CURLcode rc = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_slist_free_all(hdr);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK) {
        result.error = std::string("Network error: ") + curl_easy_strerror(rc);
        return result;
    }

    try {
        auto j = nlohmann::json::parse(response);
        if (httpCode >= 200 && httpCode < 300) {
            if (j.contains("token") && j["token"].is_string() && !j["token"].get<std::string>().empty()) {
                result.outcome = DirectLoginOutcome::Success;
                result.token = j["token"].get<std::string>();
                PSC_LOG_INFO("AUTH", "Direct Discord login succeeded");
                return result;
            }
            if (j.value("mfa", false) && j.contains("ticket") && j["ticket"].is_string()) {
                result.outcome = DirectLoginOutcome::NeedsMfa;
                result.mfaTicket = j["ticket"].get<std::string>();
                PSC_LOG_INFO("AUTH", "Direct Discord login requires 2FA TOTP code");
                return result;
            }
            result.error = "Unexpected Discord login response";
            return result;
        }

        PSC_LOG_WARN("AUTH", "Discord auth HTTP " + std::to_string(httpCode) + " body=" + response.substr(0, 260));
        if (j.contains("captcha_key") || j.contains("captcha_service")) {
            result.outcome = DirectLoginOutcome::CaptchaRequired;
            result.error = "Discord requested CAPTCHA on this account/IP. Use the Wi-Fi QR code on the left instead.";
            return result;
        }
        if (j.contains("errors") && j["errors"].is_object()) {
            for (auto it = j["errors"].begin(); it != j["errors"].end(); ++it) {
                if (it.value().is_object() && it.value().contains("_errors") &&
                    it.value()["_errors"].is_array() && !it.value()["_errors"].empty()) {
                    const auto& first = it.value()["_errors"][0];
                    if (first.is_object() && first.contains("message") && first["message"].is_string()) {
                        result.error = first["message"].get<std::string>();
                        return result;
                    }
                }
            }
        }
        if (j.contains("message") && j["message"].is_string() && !j["message"].get<std::string>().empty()) {
            result.error = j["message"].get<std::string>();
            return result;
        }
        result.error = "Discord login failed (HTTP " + std::to_string(httpCode) + ")";
        return result;
    } catch (...) {
        result.error = "Discord login HTTP " + std::to_string(httpCode);
        return result;
    }
}

}  // namespace

DirectLoginResult loginWithEmailPassword(const AppConfig& cfg,
                                         const std::string& email,
                                         const std::string& password) {
    nlohmann::json body = {
        {"login", email},
        {"password", password},
        {"undelete", false},
        {"login_source", nullptr},
        {"gift_code_sku_id", nullptr}
    };
    return performDiscordAuthPost(cfg, "https://discord.com/api/v9/auth/login", body);
}

DirectLoginResult submitMfaTotpCode(const AppConfig& cfg,
                                    const std::string& mfaTicket,
                                    const std::string& totpCode) {
    nlohmann::json body = {
        {"code", totpCode},
        {"ticket", mfaTicket},
        {"login_source", nullptr},
        {"gift_code_sku_id", nullptr}
    };
    return performDiscordAuthPost(cfg, "https://discord.com/api/v9/auth/mfa/totp", body);
}

}  // namespace pscordia
