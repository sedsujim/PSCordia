#pragma once

#include "pscordia/core/config.hpp"

#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace pscordia {

class AuthProfile {
public:
    explicit AuthProfile(const AppConfig& config);

    AccountType accountType() const { return config_.accountType; }
    std::string authorizationHeaderValue() const;
    std::string userAgent() const;
    std::string superPropertiesBase64() const;

    std::vector<std::string> buildRestHeaders() const;
    nlohmann::json buildGatewayIdentifyPayload() const;

    static std::string base64Encode(const std::string& input);

private:
    nlohmann::json buildClientPropertiesJson() const;

    AppConfig config_;
    std::string superPropertiesB64_;
};

}  // namespace pscordia
