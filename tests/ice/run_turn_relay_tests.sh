#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 3 ]]; then
    echo "Usage: $0 PROBE_BINARY TURNSERVER_BINARY OUTPUT_DIRECTORY" >&2
    exit 2
fi
if [[ $(readlink /proc/self/ns/net) == $(readlink /proc/1/ns/net) ]]; then
    echo "Run in an isolated network namespace, for example unshare -Urnm." >&2
    exit 2
fi
probe=$(realpath "$1")
turnserver=$(realpath "$2")
output=$(realpath "$3")
[[ -x "$probe" && -x "$turnserver" && -d "$output" ]]
pids=()
cleanup() {
    local failed=0 pid
    for pid in "${pids[@]}"; do
        if kill -0 "$pid" 2>/dev/null; then
            kill -TERM "$pid" || failed=1
        fi
    done
    for pid in "${pids[@]}"; do
        if ! timeout 10 tail --pid="$pid" -f /dev/null; then
            echo "Fixture process did not stop: $pid" >&2
            kill -KILL "$pid" || true
            failed=1
        fi
        wait "$pid" 2>/dev/null || true
    done
    return "$failed"
}
trap 'status=$?; cleanup || status=1; exit "$status"' EXIT
ip link set lo up
start_server() {
    local port=$1 alternate=${2:-} pid
    local args=(--no-cli --no-tls --no-dtls --no-stdout-log
        --log-file="$output/turn-$port.log" --pidfile="$output/turn-$port.pid"
        --listening-ip=127.0.0.1 --relay-ip=127.0.0.1 --listening-port="$port"
        --min-port=50000 --max-port=50100 --realm=relay-fixture --lt-cred-mech
        --user=fixture:fixture-only-password --allow-loopback-peers --no-multicast-peers
        --no-tcp-relay --relay-threads=0)
    if [[ -n $alternate ]]; then
        args+=(--alternate-server="$alternate")
    fi
    "$turnserver" "${args[@]}" >> "$output/turn-$port-console.log" 2>&1 &
    pid=$!
    pids+=("$pid")
    for attempt in {1..50}; do
        if ss -lnt | grep -q ":$port "; then
            return 0
        fi
        kill -0 "$pid"
        sleep 0.1
    done
    echo "TURN fixture did not start on $port; see $output" >&2
    return 1
}
start_server 3478

run_case() {
    local name=$1 protocols=$2 mode=$3 path=$4 expected=$5
    local directory="$output/$name" left right left_status=0 right_status=0
    local server_count=${#pids[@]}
    mkdir "$directory"
    timeout -k 3 25 "$probe" "$directory" 1 fixture fixture-only-password \
        127.0.0.1 "$mode" "$protocols" 127.0.0.1 "$path" > "$directory/left.log" 2>&1 &
    left=$!
    timeout -k 3 25 "$probe" "$directory" 2 fixture fixture-only-password \
        127.0.0.1 "$mode" "$protocols" 127.0.0.1 "$path" > "$directory/right.log" 2>&1 &
    right=$!
    pids+=("$left" "$right")
    wait "$left" || left_status=$?
    wait "$right" || right_status=$?
    pids=("${pids[@]:0:server_count}")
    if [[ $left_status != "$expected" || $right_status != "$expected" ]]; then
        echo "FAIL $name: exits=$left_status/$right_status; expected=$expected; see $directory" >&2
        return 1
    fi
    if [[ $expected == 0 ]]; then
        grep -q 'COMPLETE sent=64 received=64' "$directory/left.log"
        grep -q 'COMPLETE sent=64 received=64' "$directory/right.log"
    fi
    echo "PASS $name"
}

run_case udp-only udp relay relay 0
run_case tcp-only tcp relay relay 0
run_case udp-preferred both relay relay 0
for peer in left right; do
    grep -q 'TURN_PROTOCOL UDP' "$output/udp-only/$peer.log"
    grep -q 'TURN_PROTOCOL TCP' "$output/tcp-only/$peer.log"
    grep -q 'TURN_PROTOCOL UDP' "$output/udp-preferred/$peer.log"
done
run_case automatic-direct both auto direct 0
iptables -A OUTPUT -p udp --dport 3478 -j DROP
run_case tcp-fallback both relay relay 0
for peer in left right; do
    grep -q 'TURN_PROTOCOL none' "$output/automatic-direct/$peer.log"
    grep -q 'TURN_PROTOCOL TCP' "$output/tcp-fallback/$peer.log"
done
run_case udp-only-failure udp relay relay 1
iptables -D OUTPUT -p udp --dport 3478 -j DROP
run_case recovery-after-udp-failure udp relay relay 0

# A connected UDP relay socket would reject replies from the redirected port.
cleanup
pids=()
start_server 3479
start_server 3478 127.0.0.1:3479
run_case alternate-server udp relay relay 0
