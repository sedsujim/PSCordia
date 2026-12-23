#include "pscordia/discord/auth_profile.hpp"

#include <cstring>

namespace pscordia {

namespace {

constexpr const char* kDesktopUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/134.0.0.0 Safari/537.36";

constexpr const char* kBotUserAgent = "DiscordBot (https://github.com/pscordia, 0.1.0)";

struct ParsedUa {
    std::string os = "Windows";
    std::string osVersion = "10";
    std::string browser = "Chrome";
    std::string browserVersion = "134.0.0.0";
    std::string device;
};

std::string extractVersionAfter(const std::string& ua, const char* marker) {
    const size_t pos = ua.find(marker);
    if (pos == std::string::npos) {
        return {};
    }
    size_t i = pos + std::strlen(marker);
    std::string out;
    while (i < ua.size()) {
        const char c = ua[i];
        if ((c >= '0' && c <= '9') || c == '.' || c == '_') {
            out.push_back(c == '_' ? '.' : c);
            ++i;
        } else {
            break;
        }
    }
    return out;
}

ParsedUa parseUserAgentProfile(const std::string& ua) {
    ParsedUa p;
    if (ua.empty()) {
        return p;
    }

    // OS detection matching Discord web's platform.js
    if (ua.find("Android") != std::string::npos) {
        p.os = "Android";
        p.osVersion = extractVersionAfter(ua, "Android ");
        if (p.osVersion.empty()) p.osVersion = "10";
    } else if (ua.find("iPhone") != std::string::npos || ua.find("iPad") != std::string::npos) {
        p.os = "iOS";
        p.osVersion = extractVersionAfter(ua, "OS ");
        if (p.osVersion.empty()) p.osVersion = "17.0";
    } else if (ua.find("Mac OS X") != std::string::npos) {
        p.os = "Mac OS X";
        p.osVersion = extractVersionAfter(ua, "Mac OS X ");
        if (p.osVersion.empty()) p.osVersion = "10.15.7";
    } else if (ua.find("Windows NT") != std::string::npos) {
        p.os = "Windows";
        p.osVersion = "10";
    } else if (ua.find("Linux") != std::string::npos) {
        p.os = "Linux";
        p.osVersion = "";
    }

    // Browser detection
    if (ua.find("Edg/") != std::string::npos) {
        p.browser = "Edge";
        p.browserVersion = extractVersionAfter(ua, "Edg/");
    } else if (ua.find("EdgA/") != std::string::npos) {
        p.browser = "Edge";
        p.browserVersion = extractVersionAfter(ua, "EdgA/");
    } else if (ua.find("Firefox/") != std::string::npos) {
        p.browser = "Firefox";
        p.browserVersion = extractVersionAfter(ua, "Firefox/");
    } else if (ua.find("Chrome/") != std::string::npos) {
        p.browser = "Chrome";
        p.browserVersion = extractVersionAfter(ua, "Chrome/");
    } else if (ua.find("CriOS/") != std::string::npos) {
        p.browser = "Chrome";
        p.browserVersion = extractVersionAfter(ua, "CriOS/");
    } else if (ua.find("Version/") != std::string::npos && ua.find("Safari/") != std::string::npos) {
        p.browser = "Safari";
        p.browserVersion = extractVersionAfter(ua, "Version/");
    }

    if (p.browserVersion.empty()) {
        p.browserVersion = "134.0.0.0";
    }
    return p;
}

}  // namespace

std::string AuthProfile::base64Encode(const std::string& input) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);

    size_t i = 0;
    while (i + 2 < input.size()) {
        const uint32_t triple =
            (static_cast<uint32_t>(static_cast<uint8_t>(input[i])) << 16) |
            (static_cast<uint32_t>(static_cast<uint8_t>(input[i + 1])) << 8) |
            static_cast<uint32_t>(static_cast<uint8_t>(input[i + 2]));
        out.push_back(kTable[(triple >> 18) & 0x3F]);
        out.push_back(kTable[(triple >> 12) & 0x3F]);
        out.push_back(kTable[(triple >> 6) & 0x3F]);
        out.push_back(kTable[triple & 0x3F]);
        i += 3;
    }

    const size_t rem = input.size() - i;
    if (rem == 1) {
        const uint32_t v = static_cast<uint32_t>(static_cast<uint8_t>(input[i])) << 16;
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2) {
        const uint32_t v =
            (static_cast<uint32_t>(static_cast<uint8_t>(input[i])) << 16) |
            (static_cast<uint32_t>(static_cast<uint8_t>(input[i + 1])) << 8);
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(kTable[(v >> 6) & 0x3F]);
        out.push_back('=');
    }

    return out;
}

AuthProfile::AuthProfile(const AppConfig& config) : config_(config) {
    superPropertiesB64_ = base64Encode(buildClientPropertiesJson().dump());
}

std::string AuthProfile::authorizationHeaderValue() const {
    if (config_.accountType == AccountType::Bot) {
        if (config_.token.rfind("Bot ", 0) == 0) {
            return config_.token;
        }
        return "Bot " + config_.token;
    }
    return config_.token;
}

std::string AuthProfile::userAgent() const {
    if (config_.accountType == AccountType::Bot) {
        return kBotUserAgent;
    }
    return config_.userAgent.empty() ? std::string(kDesktopUserAgent) : config_.userAgent;
}

std::string AuthProfile::superPropertiesBase64() const {
    return superPropertiesB64_;
}

nlohmann::json AuthProfile::buildClientPropertiesJson() const {
    const std::string ua = config_.userAgent.empty() ? std::string(kDesktopUserAgent) : config_.userAgent;
    const ParsedUa parsed = parseUserAgentProfile(ua);
    return nlohmann::json{
        {"os", parsed.os},
        {"browser", parsed.browser},
        {"device", parsed.device},
        {"system_locale", config_.locale},
        {"browser_user_agent", ua},
        {"browser_version", parsed.browserVersion},
        {"os_version", parsed.osVersion},
        {"referrer", ""},
        {"referring_domain", ""},
        {"referrer_current", ""},
        {"referring_domain_current", ""},
        {"release_channel", "stable"},
        {"client_build_number", config_.clientBuildNumber},
        {"client_event_source", nullptr}
    };
}

std::vector<std::string> AuthProfile::buildRestHeaders() const {
    std::vector<std::string> headers;
    headers.push_back("Authorization: " + authorizationHeaderValue());
    headers.push_back("User-Agent: " + userAgent());
    headers.push_back("Content-Type: application/json");
    headers.push_back("Accept: application/json");

    if (config_.accountType == AccountType::User) {
        headers.push_back("X-Super-Properties: " + superPropertiesB64_);
        headers.push_back("X-Discord-Locale: " + config_.locale);
        headers.push_back("Origin: https://discord.com");
        headers.push_back("Referer: https://discord.com/channels/@me");
    }
    return headers;
}

nlohmann::json AuthProfile::buildGatewayIdentifyPayload() const {
    if (config_.accountType == AccountType::Bot) {
        const int intents = (1 << 0) | (1 << 7) | (1 << 9) | (1 << 15);
        return nlohmann::json{
            {"op", 2},
            {"d", {
                {"token", config_.token},
                {"intents", intents},
                {"properties", {
                    {"os", "orbis"},
                    {"browser", "pscordia"},
                    {"device", "ps4"}
                }}
            }}
        };
    }

    return nlohmann::json{
        {"op", 2},
        {"d", {
            {"token", config_.token},
            // Omit AUTH_TOKEN_REFRESH (1<<8) & USER_SETTINGS_PROTO (1<<9) so Discord does not
            // rotate & revoke the user's active browser token on Gateway Identify.
            {"capabilities", 29949},
            {"properties", buildClientPropertiesJson()},
            {"presence", {
                {"status", "online"},
                {"since", 0},
                {"activities", nlohmann::json::array()},
                {"afk", false}
            }},
            {"compress", false},
            {"client_state", {
                {"guild_versions", nlohmann::json::object()}
            }}
        }}
    };
}

}  // namespace pscordia
