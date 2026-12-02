#include "minirtc.h"
/* Protocol integration fixture: synthetic data only, no desktop capture.
 * Run with a dedicated test TURN account; never pass production credentials.
 * SDP files stand in for signaling, so this is not a full application test. */
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <nice/agent.h>
#include <stdio.h>

constexpr guint MESSAGE_COUNT = 64u;
constexpr guint PAYLOAD_BYTES = 1200u;
constexpr guint TURN_PORT = 3478u;

struct Peer {
    NiceAgent *agent;
    GMainLoop *loop;
    guint stream;
    guint role;
    guint sent;
    guint received;
    gboolean ready;
    gboolean remoteSet;
    gboolean failed;
    gboolean closed;
    gboolean expectDirect;
    gboolean seen[MESSAGE_COUNT];
    gchar *localPath;
    gchar *remotePath;
};

namespace {

static void FailPeer(Peer *peer, const gchar *message)
{
    g_printerr("ERROR: %s\n", message);
    peer->failed = TRUE;
    g_main_loop_quit(peer->loop);
}

static gboolean ExpirePeer(gpointer data)
{
    FailPeer(static_cast<Peer *>(data), "ICE operation exceeded fixture deadline");
    return G_SOURCE_REMOVE;
}

static void GatherDone(NiceAgent *agent, guint stream, gpointer data)
{
    Peer *peer = static_cast<Peer *>(data);
    GError *error = NULL;
    gboolean forced = FALSE;
    g_object_get(agent, "force-relay", &forced, NULL);
    gchar *sdp = nice_agent_generate_local_sdp(agent);
    gchar *temporary = g_strconcat(peer->localPath, ".pending", NULL);
    (void)stream;
    if (!sdp || (!peer->expectDirect && !g_strstr_len(sdp, -1, "typ relay")) ||
        (forced && g_strstr_len(sdp, -1, "typ host"))) {
        FailPeer(peer, "Missing TURN relay or unexpected direct candidates");
    } else if (!g_file_set_contents(temporary, sdp, -1, &error) || g_rename(temporary, peer->localPath)) {
        FailPeer(peer, error ? error->message : "Cannot publish ICE SDP");
    } else {
        g_print("GATHERED SDP (contains TURN relay)\n%s\n", sdp);
    }
    g_clear_error(&error);
    g_free(temporary);
    g_free(sdp);
}

static bool CheckSelectedRelayProtocol(Peer *peer, const NiceCandidate *local, const NiceCandidate *remote)
{
    NiceRelayType relay_type = NICE_RELAY_TYPE_TURN_TLS;
    const bool has_relay = nice_candidate_relay_type(local, &relay_type);
    NiceRelayType remote_type;
    if (has_relay == peer->expectDirect || nice_candidate_relay_type(remote, &remote_type)) {
        FailPeer(peer, "TURN transport availability differs from the selected allocation");
        return false;
    }
    g_print("TURN_PROTOCOL %s\n", !has_relay ? "none" : relay_type == NICE_RELAY_TYPE_TURN_UDP ? "UDP" : "TCP");
    return true;
}

static void StateChanged(NiceAgent *agent, guint stream, guint component, guint state, gpointer data)
{
    Peer *peer = static_cast<Peer *>(data);
    NiceCandidate *local = NULL;
    NiceCandidate *remote = NULL;
    g_print("STATE %s\n", nice_component_state_to_string(static_cast<NiceComponentState>(state)));
    if (state == NICE_COMPONENT_STATE_FAILED) {
        FailPeer(peer, "ICE component failed");
    }
    if (state != NICE_COMPONENT_STATE_READY) {
        return;
    }
    if (!nice_agent_get_selected_pair(agent, stream, component, &local, &remote)) {
        FailPeer(peer, "READY without selected pair");
        return;
    }
    g_print("SELECTED local=%u remote=%u transport=%u local_priority=%u remote_priority=%u\n", local->type,
            remote->type, local->transport, local->priority, remote->priority);
    if (!CheckSelectedRelayProtocol(peer, local, remote)) {
        return;
    }
    const auto expected = peer->expectDirect ? NICE_CANDIDATE_TYPE_HOST : NICE_CANDIDATE_TYPE_RELAYED;
    if (local->type != expected || remote->type != expected) {
        FailPeer(peer, "Selected pair does not match the expected route");
        return;
    }
    peer->ready = TRUE;
}

/* Six parameters are fixed by the external NiceAgentRecvFunc callback ABI. */
static void ReceiveData(NiceAgent *agent, guint stream, guint component, guint length, gchar *buffer, gpointer data)
{
    Peer *peer = static_cast<Peer *>(data);
    const auto *payload = reinterpret_cast<const guchar *>(buffer);
    guint sequence = length > 1 ? payload[1] : MESSAGE_COUNT;
    (void)agent;
    (void)stream;
    (void)component;
    if (length != PAYLOAD_BYTES || payload[0] != 3 - peer->role || sequence >= MESSAGE_COUNT) {
        FailPeer(peer, "Unexpected peer/payload/sequence");
        return;
    }
    for (guint index = 2; index < length; index++) {
        if (payload[index] != (sequence * 17 + index + payload[0]) % 251) {
            FailPeer(peer, "Payload integrity mismatch");
            return;
        }
    }
    if (peer->seen[sequence]) {
        FailPeer(peer, "Duplicate payload");
        return;
    }
    peer->seen[sequence] = TRUE;
    peer->received++;
}

static void ApplyRemoteSdp(Peer *peer)
{
    gchar *sdp = NULL;
    GError *error = NULL;
    if (!peer->remoteSet && g_file_test(peer->remotePath, G_FILE_TEST_EXISTS)) {
        if (!g_file_get_contents(peer->remotePath, &sdp, NULL, &error) ||
            nice_agent_parse_remote_sdp(peer->agent, sdp) < 1) {
            FailPeer(peer, error ? error->message : "Remote SDP rejected");
        } else {
            peer->remoteSet = nice_agent_peer_candidate_gathering_done(peer->agent, peer->stream);
            if (!peer->remoteSet) {
                FailPeer(peer, "Remote gathering completion was rejected");
            }
        }
        g_clear_error(&error);
        g_free(sdp);
    }
}

static gboolean ExchangeData(gpointer data)
{
    Peer *peer = static_cast<Peer *>(data);
    ApplyRemoteSdp(peer);
    if (peer->ready && peer->sent < MESSAGE_COUNT) {
        guchar payload[PAYLOAD_BYTES];
        payload[0] = peer->role;
        payload[1] = peer->sent;
        for (guint index = 2; index < PAYLOAD_BYTES; index++) {
            payload[index] = (peer->sent * 17 + index + peer->role) % 251;
        }
        if (nice_agent_send(peer->agent, peer->stream, 1, PAYLOAD_BYTES, reinterpret_cast<const gchar *>(payload)) !=
            PAYLOAD_BYTES) {
            FailPeer(peer, "ICE send did not accept a complete message");
        } else {
            peer->sent++;
        }
    }
    if (peer->sent == MESSAGE_COUNT && peer->received == MESSAGE_COUNT) {
        g_print("COMPLETE sent=%u received=%u bytes=%u\n", peer->sent, peer->received, peer->received * PAYLOAD_BYTES);
        g_main_loop_quit(peer->loop);
    }
    return !peer->failed;
}

static gboolean RegisterRelays(Peer *peer, const gchar *address, char **argv)
{
    peer->stream = nice_agent_add_stream(peer->agent, 1);
    if (!peer->stream || !nice_agent_set_stream_name(peer->agent, peer->stream, "application")) {
        return FALSE;
    }
    gboolean success = TRUE;
    if (!g_str_equal(argv[7], "tcp")) {
        success &= nice_agent_set_relay_info(peer->agent, peer->stream, 1, address, TURN_PORT, argv[3], argv[4],
                                             NICE_RELAY_TYPE_TURN_UDP);
    }
    if (!g_str_equal(argv[7], "udp")) {
        success &= nice_agent_set_relay_info(peer->agent, peer->stream, 1, address, TURN_PORT, argv[3], argv[4],
                                             NICE_RELAY_TYPE_TURN_TCP);
    }
    return success;
}

static gboolean SetupRelay(Peer *peer, char **argv)
{
    NiceAddress local;
    GError *error = NULL;
    GResolver *resolver = g_resolver_get_default();
    GList *addresses = g_resolver_lookup_by_name(resolver, argv[8], NULL, &error);
    gchar *address = addresses ? g_inet_address_to_string(G_INET_ADDRESS(addresses->data)) : NULL;
    gboolean success = FALSE;
    nice_address_init(&local);
    if (!address) {
        FailPeer(peer, error ? error->message : "TURN DNS returned no address");
    } else if (!nice_address_set_from_string(&local, argv[5])) {
        FailPeer(peer, "Invalid fixture client address");
    } else {
        g_print("TURN DNS %s\n", address);
        success = nice_agent_add_local_address(peer->agent, &local) && RegisterRelays(peer, address, argv);
    }
    if (addresses) {
        g_resolver_free_addresses(addresses);
    }
    g_clear_error(&error);
    g_object_unref(resolver);
    g_free(address);
    return success;
}

static void RelayClosed(GObject *object, GAsyncResult *result, gpointer data)
{
    Peer *peer = static_cast<Peer *>(data);
    (void)object;
    (void)result;
    peer->closed = TRUE;
    g_print("CLOSED relay allocations\n");
    g_main_loop_quit(peer->loop);
}

static void CloseRelay(Peer *peer)
{
    guint deadline = g_timeout_add_seconds(3, ExpirePeer, peer);
    nice_agent_close_async(peer->agent, RelayClosed, peer);
    if (!peer->closed) {
        g_main_loop_run(peer->loop);
    }
    if (g_main_context_find_source_by_id(NULL, deadline)) {
        g_source_remove(deadline);
    }
}

static void InitializePeer(Peer *peer, char **argv)
{
    peer->loop = g_main_loop_new(NULL, FALSE);
    peer->agent = nice_agent_new_full(
        g_main_loop_get_context(peer->loop), NICE_COMPATIBILITY_RFC5245,
        static_cast<NiceAgentOption>(NICE_AGENT_OPTION_REGULAR_NOMINATION | NICE_AGENT_OPTION_SUPPORT_RENOMINATION |
                                     NICE_AGENT_OPTION_CONSENT_FRESHNESS | NICE_AGENT_OPTION_ICE_TRICKLE));
    peer->localPath = g_strdup_printf("%s/peer-%u.sdp", argv[1], peer->role);
    peer->remotePath = g_strdup_printf("%s/peer-%u.sdp", argv[1], 3 - peer->role);
    g_object_set(peer->agent, "controlling-mode", peer->role == 1, "force-relay",
                 MiniRtcIsRelayOnly(g_str_equal(argv[6], "auto") ? MiniRtcTurnAutoUdpTcp : MiniRtcTurnForceUdpTcp),
                 "upnp", FALSE, "max-connectivity-checks", 512u, NULL);
}

static void RunPeer(Peer *peer, char **argv)
{
    if (!SetupRelay(peer, argv)) {
        FailPeer(peer, "TURN relay setup failed");
        return;
    }
    if (!g_signal_connect(peer->agent, "candidate-gathering-done", G_CALLBACK(GatherDone), peer) ||
        !g_signal_connect(peer->agent, "component-state-changed", G_CALLBACK(StateChanged), peer) ||
        !nice_agent_attach_recv(peer->agent, peer->stream, 1, g_main_loop_get_context(peer->loop), ReceiveData, peer)) {
        FailPeer(peer, "ICE receive callbacks could not be installed");
        return;
    }
    guint timeout = g_timeout_add_seconds(15, ExpirePeer, peer);
    guint ticker = g_timeout_add(20, ExchangeData, peer);
    if (nice_agent_gather_candidates(peer->agent, peer->stream)) {
        g_main_loop_run(peer->loop);
    } else {
        FailPeer(peer, "ICE candidate gathering was rejected");
    }
    if (g_main_context_find_source_by_id(NULL, timeout)) {
        g_source_remove(timeout);
    }
    if (g_main_context_find_source_by_id(NULL, ticker)) {
        g_source_remove(ticker);
    }
}

static bool ValidateArguments(int argc, char **argv)
{
    if (argc != 9 && argc != 10) {
        return false;
    }
    if ((!g_str_equal(argv[6], "auto") && !g_str_equal(argv[6], "relay")) ||
        (!g_str_equal(argv[7], "udp") && !g_str_equal(argv[7], "tcp") && !g_str_equal(argv[7], "both"))) {
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char **argv)
{
    Peer peer{};
    if (!ValidateArguments(argc, argv)) {
        g_printerr(
            "Usage: turn_relay_probe exchange_dir role test_user test_password local_ip auto|relay udp|tcp|both "
            "turn_host [direct|relay]\n");
        return 2;
    }
    peer.role = g_ascii_strtoull(argv[2], NULL, 10);
    if (peer.role != 1 && peer.role != 2) {
        return 2;
    }
    peer.expectDirect = argc == 10 && g_str_equal(argv[9], "direct");
    InitializePeer(&peer, argv);
    RunPeer(&peer, argv);
    CloseRelay(&peer);
    int result = !peer.failed && peer.sent == MESSAGE_COUNT && peer.received == MESSAGE_COUNT ? 0 : 1;
    g_object_unref(peer.agent);
    g_main_loop_unref(peer.loop);
    g_free(peer.localPath);
    g_free(peer.remotePath);
    return result;
}
