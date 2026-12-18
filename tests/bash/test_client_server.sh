#!/usr/bin/env bash
# Usage: test_client_server.sh <server> <client> <iterations> <timeout seconds>
# Runs the server and the client of a test together, <iterations> times. Both must exit with 0.
server="$1"
client="$2"
iterations="$3"
timeout_s="$4"

for ((i = 1; i <= iterations; i++)); do
    timeout "$timeout_s" "$server" &
    server_pid=$!
    timeout "$timeout_s" "$client"
    client_rc=$?
    wait "$server_pid"
    server_rc=$?
    if [[ $client_rc -ne 0 || $server_rc -ne 0 ]]; then
        echo "Iteration $i failed: client exit $client_rc, server exit $server_rc"
        exit 1
    fi
done
echo "All $iterations iterations passed"
