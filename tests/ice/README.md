# TURN policy regression tests

`turn_policy_test` tests the server-issued UDP-only, TCP-only and UDP/TCP lists,
relay-only versus automatic candidate policy, explicit legacy transport policies,
and integer validation before narrowing an IPC value to the public enum.

```sh
xmake build turn_policy_test
xmake run turn_policy_test
xmake build turn_relay_probe
```

`turn_relay_probe` uses the actual patched libnice and the public relay-only
policy. It sends and verifies 64 datagrams of 1200 bytes in each direction,
checks the selected candidate types, and asynchronously releases TURN allocations.
It exchanges SDP through fixture files: it does **not** replace a complete
CrossDesk signaling, desktop capture, or Windows application acceptance test.
The callback with six parameters is required by `NiceAgentRecvFunc`.

Run the loopback protocol matrix in an isolated Linux user/network namespace:

```sh
# Requirements: coturn, iproute2, iptables, util-linux and GNU timeout.
unshare -Urnm bash tests/ice/run_turn_relay_tests.sh \
  "$(realpath build/linux/x86_64/release/turn_relay_probe)" \
  "$(command -v turnserver)" "$(mktemp -d)"
```

Each case has a hard timeout. The matrix checks UDP-only, TCP-only, both with UDP
preferred, both with UDP packets dropped (TCP fallback), automatic direct
selection, UDP-only failure without inventing a TCP endpoint, recovery after that failure,
and TURN ALTERNATE-SERVER redirection. Output and
cleanup failures remain visible. The credentials are deliberately synthetic and
valid only for the isolated test server; do not pass a production account.

## Policy and proxy routing

- The UI's force-relay switch maps to `MiniRtcTurnForceUdpTcp`, not to the
  diagnostic `MiniRtcTurnForceUdp` or `MiniRtcTurnForceTcp` policies.
- The signaling list remains authoritative. Relay-only never adds a transport
  that was not issued by the server. An empty or expired list remains an error.
- ICE collects/checks candidates concurrently. UDP relay candidates have higher
  priority than TCP relay candidates; this is not a new fixed sequence of
  application-level timeout/retry timers.
- A relay-only peer can interoperate with an automatic peer through a viable
  host/relay or relay/relay pair. It does not offer a host/host direct path.
- TURN/UDP uses a separate socket following the system route. Direct/STUN host
  sockets remain bound to their candidate interfaces. A VPN/TUN default route
  therefore no longer gets ignored simply because the original host candidate
  belongs to a physical NIC.
- This socket fix does not supply missing proxy DNS or rewrite proxy rules.
  Some TUIC clients resolve UDP destination hostnames to real IPs before sending
  them. A fake-IP-only hostname without a real/local DNS answer can still fail;
  the proxy-side DNS answer and exact server-side destination route must agree.
  Verify this separately from client UDP routing and TURN authentication.
