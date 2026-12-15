#include "pscordia/core/config.hpp"
#include "pscordia/core/spsc_ring_buffer.hpp"
#include "pscordia/ipc/ipc_protocol.hpp"

#include <cassert>
#include <cstring>
#include <iostream>

int main() {
    using namespace pscordia;

    // 1. SpscRingBuffer round-trip
    SpscRingBuffer<int16_t, 1024> rb;
    int16_t in[256];
    int16_t out[256];
    for (int i = 0; i < 256; ++i) in[i] = static_cast<int16_t>(i - 128);
    assert(rb.push(in, 256) == 256);
    assert(rb.availableRead() == 256);
    assert(rb.pop(out, 256) == 256);
    assert(std::memcmp(in, out, sizeof(in)) == 0);

    // 2. IPC State Snapshot round-trip
    DaemonStateSnapshot s;
    s.configLoaded = true;
    s.gatewayStatus = ConnectionStatus::Connected;
    s.voiceStatus = VoiceStatus::Connected;
    s.daveEnabled = true;
    s.daveActive = true;
    s.selfUser.id = "123";
    s.selfUser.username = "ps4player";
    s.guilds.push_back(Guild{"1", "PSCordia Guild"});
    s.channels.push_back(Channel{"10", "1", "general", ChannelType::GuildText, 0});
    s.channels.push_back(Channel{"20", "1", "Sala PS4", ChannelType::GuildVoice, 1});

    const auto jsonSnap = ipc::makeEventStateSnapshot(s);
    const auto parsed = ipc::parseStateSnapshot(jsonSnap);
    assert(parsed.configLoaded == true);
    assert(parsed.gatewayStatus == ConnectionStatus::Connected);
    assert(parsed.voiceStatus == VoiceStatus::Connected);
    assert(parsed.guilds.size() == 1 && parsed.guilds[0].name == "PSCordia Guild");
    assert(parsed.channels.size() == 2 && parsed.channels[1].isVoiceLike());

    std::cout << "PSCordia core & IPC tests passed!" << std::endl;
    return 0;
}
