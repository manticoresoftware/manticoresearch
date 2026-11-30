#!/usr/bin/env bash
# Run the concurrent part of #3247 without relying on process-name matching.
set -euo pipefail

donor_log=/var/log/manticore-1/searchd.log
joiner_log=/var/log/manticore-2/searchd.log
load_log=$(mktemp)
load_pid=

stop_load() {
    if [[ -n "$load_pid" ]]; then
        # The loader forks workers; stop its private process group, not just
        # the parent. It is intentional to stop the load after JOIN.
        kill -TERM -- "-$load_pid" 2>/dev/null || true
        wait "$load_pid" 2>/dev/null || true
        load_pid=
    fi
}

cleanup() {
    local rc=$?
    trap - EXIT
    stop_load
    if (( rc != 0 )); then
        echo "--- manticore-load ---"
        tail -n 100 "$load_log"
        echo "--- donor searchd ---"
        tail -n 150 "$donor_log"
        echo "--- joiner searchd ---"
        tail -n 150 "$joiner_log"
    fi
    rm -f "$load_log"
    exit "$rc"
}
trap cleanup EXIT

donor() { timeout 15 mysql -h0 -P1306 -e "$1"; }
joiner() { timeout 10 mysql -sN -h0 -P2306 -e "$1"; }

# The test-kit mysql defaults can produce table output even with -N/-B.
# Use the same vertical output convention as the original CLT and validate
# the single count row, ignoring only the vertical row separator.
wait_for_document() {
    local id=$1 phase=$2 output count deadline
    deadline=$((SECONDS + 30))
    while :; do
        if output=$(joiner "SELECT COUNT(*) FROM t2 WHERE id=$id AND idd=$id AND tag=777\G" 2>&1); then
            count=$(printf '%s\n' "$output" | awk '/^[[:space:]]*[0-9]+[[:space:]]*$/ {print $1}')
            if [[ "$count" == 1 ]]; then
                return 0
            fi
        fi
        if (( SECONDS >= deadline )); then
            printf '%s: expected one document (id=%s), got:\n%s\n' "$phase" "$id" "$output"
            return 1
        fi
        sleep 0.1
    done
}

# A known document must survive the state transfer, not just subsequent writes.
donor "INSERT INTO test:t2(id,idd,tag,f1) VALUES(900000000,900000000,777,'before-sst')"

# Keep the original four concurrent streams. There is no separate bulk warm-up:
# the same load creates disk chunks and keeps writing during JOIN CLUSTER.
args=()
for stream in 1 2 3 4; do
    if (( stream > 1 )); then args+=(--together); fi
    args+=(--batch-size=1000 --threads=2 --total=500000
        "--load=replace INTO test:t2(idd,tag,f1) VALUES(<increment>,<int/1/100>,'<text/10/100>')")
done
setsid manticore-load --quiet --port=1306 "${args[@]}" >"$load_log" 2>&1 &
load_pid=$!

# RTSAVEDIAG is enabled only for the donor. Wait for a real non-empty
# disk save, not merely for the loader process to exist. Wait and JOIN
# run in the same script so the CLT command delay cannot separate them.
deadline=$((SECONDS + 90))
while ! grep -qE 'SaveDiskData to .*/t2/t2\.' "$donor_log"; do
    if ! kill -0 "$load_pid" 2>/dev/null; then
        echo "Loader exited before an RT disk save started"
        exit 1
    fi
    if (( SECONDS >= deadline )); then
        echo "Timed out waiting for an RT disk save"
        exit 1
    fi
    sleep 0.02
done
kill -0 "$load_pid"
echo "RT disk save started during load"

# Never retry JOIN: an SST error must fail the test.
timeout 120 mysql -h0 -P2306 -e "JOIN CLUSTER test AT '127.0.0.1:1312'"
echo "Cluster joined"

# The concurrent workload is needed until JOIN, not for the assertions.
# Galera can abort an in-flight load transaction during the view change.
stop_load

# Confirm the existing document before issuing any new writes. Use the
# actual SHOW TABLES vertical output instead of an assumed TSV layout.
wait_for_document 900000000 SST
tables=$(timeout 10 mysql -h0 -P2306 -e "SHOW TABLES LIKE 't2'\G")
if ! grep -Eq '^[[:space:]]*Table:[[:space:]]+t2[[:space:]]*$' <<< "$tables" ||
   ! grep -Eq '^[[:space:]]*Type:[[:space:]]+rt[[:space:]]*$' <<< "$tables"; then
    printf 'Expected RT table t2 on joiner, got:\n%s\n' "$tables"
    exit 1
fi
echo "SST transferred the existing document"

# Check that new writes still replicate. Report the last actual result
# if the document does not appear within the deadline.
donor "INSERT INTO test:t2(id,idd,tag,f1) VALUES(900000001,900000001,777,'after-sst')"
wait_for_document 900000001 replication
echo "Replication works after SST"
