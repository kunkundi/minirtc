#include "ice_server_config.h"

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace minirtc;

void Require(bool condition, const char *message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

IceServerConfiguration ServerConfiguration(const std::vector<std::string> &urls)
{
    const auto expiry = IceUnixTime() + 3600;
    const nlohmann::json ice = {
        {"version", 1},
        {"id", "abcdef01"},
        {"expires_at", expiry},
        {"servers",
         {{{"urls", urls}, {"username", "fixture-user"}, {"credential", "fixture-password"}, {"expires_at", expiry}}}}};
    IceServerConfiguration config;
    Require(ParseIceServerConfiguration(ice, config), "Server-issued ICE was rejected");
    return config;
}

void CheckServerTransports()
{
    const std::string udp = "turn:127.0.0.1:3478?transport=udp";
    const std::string tcp = "turn:127.0.0.1:3478?transport=tcp";
    for (const auto &urls : {std::vector<std::string>{udp}, {tcp}, {tcp, udp}}) {
        const auto config = ServerConfiguration(urls);
        for (auto mode : {MiniRtcTurnAutoUdpTcp, MiniRtcTurnForceUdpTcp}) {
            for (const auto &server : config.servers) {
                Require(IceTurnTransportAllowed(server, mode), "Policy discarded a server-issued TURN transport");
            }
        }
        Require(config.servers.size() == urls.size(), "Client synthesized an unadvertised transport");
    }
}

void CheckLegacyTransportPolicies()
{
    const auto config = ServerConfiguration({"turn:127.0.0.1?transport=udp", "turn:127.0.0.1?transport=tcp"});
    const auto &udp = config.servers.front();
    const auto &tcp = config.servers.back();
    Require(IceTurnTransportAllowed(udp, MiniRtcTurnForceUdp), "Explicit UDP lost its relay");
    Require(!IceTurnTransportAllowed(tcp, MiniRtcTurnForceUdp), "Explicit UDP unexpectedly enabled TCP");
    Require(IceTurnTransportAllowed(tcp, MiniRtcTurnForceTcp), "Explicit TCP lost its relay");
    Require(!IceTurnTransportAllowed(udp, MiniRtcTurnForceTcp), "Explicit TCP unexpectedly enabled UDP");
    Require(!IceTurnTransportAllowed(udp, MiniRtcTurnDisabled), "Disabled TURN accepted a relay");
    Require(!IceTurnTransportAllowed(tcp, static_cast<MiniRtcTurnMode>(255)), "Invalid mode accepted a relay");
}

void CheckCandidatePolicy()
{
    Require(!MiniRtcIsRelayOnly(MiniRtcTurnDisabled), "Direct-only mode became relay-only");
    Require(!MiniRtcIsRelayOnly(MiniRtcTurnAutoUdpTcp), "Auto mode lost P2P");
    for (auto mode : {MiniRtcTurnForceUdp, MiniRtcTurnForceTcp, MiniRtcTurnForceUdpTcp}) {
        Require(MiniRtcIsRelayOnly(mode), "Forced mode allows local direct candidates");
    }
    IceServerEndpoint stun;
    Require(!IceTurnTransportAllowed(stun, MiniRtcTurnForceUdpTcp), "STUN was mistaken for TURN");
    Require(!MiniRtcIsValidTurnMode(-1), "Negative IPC policy accepted");
    Require(!MiniRtcIsValidTurnMode(256), "IPC policy was narrowed before validation");
    Require(MiniRtcIsValidTurnMode(MiniRtcTurnForceUdpTcp), "New relay policy rejected");
    Require(std::string(MiniRtcTurnModeName(MiniRtcTurnForceUdpTcp)) == "force_udp_tcp", "Wrong mode diagnostic");
}
} // namespace

int main()
{
    try {
        CheckServerTransports();
        CheckLegacyTransportPolicies();
        CheckCandidatePolicy();
        std::cout << "PASS: server UDP/TCP matrix, relay-only and explicit legacy policies\n";
    } catch (const std::exception &error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
