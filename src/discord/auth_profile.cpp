#include "pscordia/discord/auth_profile.hpp"

namespace pscordia {

namespace {

constexpr const char* kDesktopUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/134.0.0.0 Safari/537.36";

constexpr const char* kBotUserAgent = "DiscordBot (https://github.com/pscordia, 0.1.0)";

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
    return config_.accountType == AccountType::Bot ? kBotUserAgent : kDesktopUserAgent;
}

std::string AuthProfile::superPropertiesBase64() const {
    return superPropertiesB64_;
}

nlohmann::json AuthProfile::buildClientPropertiesJson() const {
    return nlohmann::json{
        {"os", "Windows"},
        {"browser", "Chrome"},
        {"device", ""},
        {"system_locale", config_.locale},
        {"browser_user_agent", kDesktopUserAgent},
        {"browser_version", "134.0.0.0"},
        {"os_version", "10"},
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
