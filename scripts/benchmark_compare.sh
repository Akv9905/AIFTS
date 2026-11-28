#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build"
OUT_DIR="${ROOT_DIR}/transfers"
REPORT_CSV="${OUT_DIR}/performance_report.csv"
TMP_DIR="${OUT_DIR}/bench_tmp"

mkdir -p "${TMP_DIR}/server" "${TMP_DIR}/client"

# Create a real 2 MiB random binary payload for benchmarking
PAYLOAD="${TMP_DIR}/client/benchmark_2mb.bin"
dd if=/dev/urandom of="${PAYLOAD}" bs=1048576 count=2 2>/dev/null

# Start real server
"${BUILD_DIR}/aifts_server" --bind 127.0.0.1 --tcp-port 19000 --udp-port 19001 --storage "${TMP_DIR}/server" >/dev/null 2>&1 &
SRV_PID=$!
cleanup() {
    kill "${SRV_PID}" 2>/dev/null || true
    wait "${SRV_PID}" 2>/dev/null || true
    rm -rf "${TMP_DIR}"
}
trap cleanup EXIT

sleep 0.4

run_condition() {
    local label="$1"
    local proxy_args="$2"
    local csv_part="${TMP_DIR}/${label}.csv"

    if [ -n "${proxy_args}" ]; then
        # shellcheck disable=SC2086
        "${BUILD_DIR}/aifts_netem_proxy" --listen-port 19101 --target-host 127.0.0.1 --target-port 19001 ${proxy_args} >/dev/null 2>&1 &
        local p_pid=$!
        sleep 0.3
        echo "--- Running benchmark: ${label} ---"
        "${BUILD_DIR}/aifts_client" --host 127.0.0.1 --port 19000 --udp-port 19101 --segment-bytes 524288 --benchmark "${PAYLOAD}" --csv "${csv_part}"
        kill "${p_pid}" 2>/dev/null || true
        wait "${p_pid}" 2>/dev/null || true
    else
        echo "--- Running benchmark: ${label} ---"
        "${BUILD_DIR}/aifts_client" --host 127.0.0.1 --port 19000 --segment-bytes 524288 --benchmark "${PAYLOAD}" --csv "${csv_part}"
    fi
}

run_condition "clean_loopback" ""
run_condition "loss_1pct_delay_10ms" "--loss 0.01 --delay-ms 10 --jitter-ms 2"
run_condition "loss_5pct_delay_10ms" "--loss 0.05 --delay-ms 10 --jitter-ms 3"
run_condition "high_jitter_35ms" "--delay-ms 25 --jitter-ms 35"

# Combine per-condition CSVs with condition labels
head -n 1 "${TMP_DIR}/clean_loopback.csv" > "${REPORT_CSV}"
for cond in clean_loopback loss_1pct_delay_10ms loss_5pct_delay_10ms high_jitter_35ms; do
    tail -n +2 "${TMP_DIR}/${cond}.csv" | sed "s/,cli_benchmark$/,${cond}/" >> "${REPORT_CSV}"
done

echo ""
echo "Combined CSV written to: ${REPORT_CSV}"
cat "${REPORT_CSV}"
