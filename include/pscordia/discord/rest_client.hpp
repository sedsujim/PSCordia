#pragma once

#include "pscordia/core/config.hpp"
#include "pscordia/discord/auth_profile.hpp"
#include "pscordia/discord/models.hpp"

#include <string>
#include <vector>

namespace pscordia {

class RestClient {
public:
    explicit RestClient(const AppConfig& config);
    ~RestClient();

    RestClient(const RestClient&) = delete;
    RestClient& operator=(const RestClient&) = delete;

    void updateConfig(const AppConfig& config);

    bool getCurrentUser(UserSelf& outUser, std::string& outError);
    bool getGuilds(std::vector<Guild>& outGuilds, std::string& outError);
    bool getDmChannels(std::vector<Channel>& outChannels, std::string& outError);
    bool getGuildChannels(const std::string& guildId, std::vector<Channel>& outChannels, std::string& outError);
    bool getChannelMessages(const std::string& channelId,
                            int limit,
                            std::vector<Message>& outMessages,
                            std::string& outError);
    bool sendMessage(const std::string& channelId, const std::string& content, std::string& outError);

private:
    bool request(const std::string& method,
                 const std::string& endpointPath,
                 const std::string& jsonBody,
                 std::string& outResponseBody,
                 long& outHttpCode,
                 std::string& outError);

    AppConfig config_;
    AuthProfile auth_;
};

}  // namespace pscordia
