#!/usr/bin/env bash
#
# host_latency_tune.sh - Apply/revert host-side latency tuning for the
# AXKU15 RoCEv2 on-silicon measurement bench.
#
# Applies the top apples-to-apples host optimizations from the host-side
# research (options O1, O2, O4, O5) and documents O7 (tshark capture buffer).
# It does NOT change the measurement methodology: the tshark timestamp point
# (NAPI softirq ingress, frame.time_epoch) is preserved so the resulting
# observed_oneway numbers remain comparable to the champion CSVs.
#
# Research source:
#   docs/axku15/ethernet/phase1_bench/notes/latency_opt_research_host.md
# Measurement harness (NIC + CPU pin defaults):
#   docs/axku15/ethernet/phase1_bench/build/measure_oneway_latency.py
#     --netdev enp10s0  --cpu-pin 30  (matches IRQ pinning done by host-prep)
#
# Options applied:
#   O1  ethtool -C <nic> adaptive-rx off rx-usecs 0 rx-frames 1   (disable RX coalescing)
#   O2  pin NIC RX IRQ(s) to CPU 30 + stop irqbalance             (IRQ affinity)
#   O4  echo 120 > net.core.busy_poll / busy_read                 (NAPI busy-poll)
#   O5  cpufreq governor=performance + disable C-states           (CPU power)
#   O7  (documented) pass -B 64 to the tshark measurement script  (capture fidelity)
#
# Usage:
#   sudo ./host_latency_tune.sh                 # apply all
#   sudo ./host_latency_tune.sh --revert        # undo all
#   sudo ./host_latency_tune.sh --nic enp10s0 --cpu 30
#   sudo ./host_latency_tune.sh --only o1,o2    # apply a subset
#   sudo ./host_latency_tune.sh --status        # show current state, no changes
#
# Constraints:
#   - Requires root (sudo).
#   - Does NOT touch JTAG or silicon. Host-only.
#   - Does NOT git commit (other agents may be using git).
#   - Every change is reversible; prior state is saved to $STATE_FILE.
#   - Idempotent: re-running apply is safe and reports [skip] for already-set knobs.
#
# Exit codes: 0 success (or all-skipped), 1 fatal/usage error, 2 partial failure.

set -u

# ---------------------------------------------------------------------------
# Defaults (match measure_oneway_latency.py: --netdev enp10s0 --cpu-pin 30)
# ---------------------------------------------------------------------------
NIC="${NIC:-enp10s0}"
PIN_CPU="${PIN_CPU:-30}"
BUSY_POLL_TARGET=120
BUSY_POLL_REVERT=50          # baseline per research doc section 1 (already-applied)
TSHARK_BUF_MIB=64            # O7: -B 64 MiB (research recommended 50-100 MiB)
TSHARK_SNAPLEN=128           # O7: -s 128 B (header only; research recommendation)
STATE_FILE="${STATE_FILE:-/tmp/axku15_host_tune_state}"

MODE="apply"
ONLY=""                      # empty = all; else comma-separated subset of o1,o2,o4,o5

# ---------------------------------------------------------------------------
# Logging helpers
# ---------------------------------------------------------------------------
log()  { printf '%s\n' "$*"; }
ok()   { printf '[ok]   %s\n' "$*"; }
skip() { printf '[skip] %s\n' "$*"; }
fail() { printf '[fail] %s\n' "$*" >&2; }
info() { printf '[info] %s\n' "$*"; }

FAILURES=0
note_fail() { FAILURES=$((FAILURES + 1)); }

need_root() {
    if [ "$(id -u)" -ne 0 ]; then
        fail "must be run as root (use sudo)"
        exit 1
    fi
}

want() {
    # Returns 0 (true) if option $1 should run given $ONLY filter.
    [ -z "$ONLY" ] && return 0
    case ",$ONLY," in *",$1,"*) return 0;; esac
    return 1
}

# ---------------------------------------------------------------------------
# State file helpers (simple key=value, sectioned)
# ---------------------------------------------------------------------------
state_reset() { : > "$STATE_FILE"; }
state_set() { printf '%s=%s\n' "$1" "$2" >> "$STATE_FILE"; }
state_get() {
    [ -f "$STATE_FILE" ] || return 1
    grep -m1 -E "^${1}=" "$STATE_FILE" 2>/dev/null | cut -d= -f2-
}
state_has() { [ -f "$STATE_FILE" ] && grep -q -E "^${1}=" "$STATE_FILE" 2>/dev/null; }

# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------
usage() {
    cat <<'EOF'
host_latency_tune.sh - AXKU15 RoCEv2 host-side latency tuning (apples-to-apples)

Usage: sudo ./host_latency_tune.sh [options]

Modes (mutually exclusive):
  (default)      Apply O1, O2, O4, O5 (and print O7 reminder)
  --revert       Undo all changes (restore saved state / sensible defaults)
  --status       Print current host state, make no changes

Options:
  --nic IFACE     NIC interface (default: enp10s0)
  --cpu N         Dedicated high CPU for IRQ/process affinity (default: 30)
  --only o1,o2    Subset to apply (o1,o2,o4,o5); ignored for --revert/--status
  --state-file F  Path to state file (default: /tmp/axku15_host_tune_state)
  -h, --help      Show this help

Environment overrides: NIC, PIN_CPU, STATE_FILE
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --revert)  MODE="revert"; shift ;;
        --status)  MODE="status"; shift ;;
        --nic)     NIC="$2"; shift 2 ;;
        --cpu)     PIN_CPU="$2"; shift 2 ;;
        --only)    ONLY="$2"; shift 2 ;;
        --state-file) STATE_FILE="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) fail "unknown argument: $1"; usage; exit 1 ;;
    esac
done

# Validate --only tokens
if [ -n "$ONLY" ]; then
    IFS=',' read -ra _tok <<< "$ONLY"
    for t in "${_tok[@]}"; do
        case "$t" in o1|o2|o4|o5) ;; *) fail "invalid --only token: $t (use o1,o2,o4,o5)"; exit 1 ;; esac
    done
fi

info "NIC=$NIC  PIN_CPU=$PIN_CPU  MODE=$MODE  ONLY=${ONLY:-all}  STATE_FILE=$STATE_FILE"

# ===========================================================================
# O1 - ethtool RX interrupt coalescing off (lowest-latency RX IRQ)
#   Mechanism: rx-usecs 0 rx-frames 1 + adaptive-rx off makes the hardirq fire
#   immediately on the first frame, pulling the NAPI softirq/tshark timestamp
#   earlier by up to the prior coalesce budget (often 50-250 us).
#   Expected improvement: ~50-250 us. Rank 1. Risk: LOW.
# ===========================================================================

ethtool_avail() { command -v ethtool >/dev/null 2>&1; }

get_coal_field() {
    # $1 = field name (e.g. rx-usecs); echoes value or empty
    ethtool -c "$NIC" 2>/dev/null | awk -v k="$1" '$1==k":" {print $2; found=1} END{if(!found)exit 1}'
}

apply_o1_coalescing() {
    log "=== O1: disable RX coalescing on $NIC ==="
    if ! ethtool_avail; then
        fail "ethtool not installed; cannot tune coalescing"; note_fail; return
    fi
    if ! ip link show "$NIC" >/dev/null 2>&1; then
        fail "NIC $NIC not found"; note_fail; return
    fi

    # Save current values for revert (idempotent: only save if not already saved)
    if ! state_has "o1_rx_usecs"; then
        state_set "o1_rx_usecs" "$(get_coal_field rx-usecs || true)"
        state_set "o1_rx_frames" "$(get_coal_field rx-frames || true)"
        state_set "o1_adaptive_rx" "$(get_coal_field adaptive-rx || true)"
    fi

    cur_rx_usecs=$(get_coal_field rx-usecs || true)
    cur_rx_frames=$(get_coal_field rx-frames || true)
    cur_adp=$(get_coal_field adaptive-rx || true)

    # Idempotency: if already at target, skip
    if [ "${cur_adp:-}" = "off" ] && [ "${cur_rx_usecs:-}" = "0" ] && [ "${cur_rx_frames:-}" = "1" ]; then
        skip "O1 already applied (rx-usecs=0 rx-frames=1 adaptive-rx=off)"
        return
    fi

    # adaptive-rx off first (some drivers reject rx-usecs while adaptive is on)
    if ethtool -C "$NIC" adaptive-rx off 2>/dev/null; then
        ok "adaptive-rx off"
    else
        info "adaptive-rx off not supported by driver (continuing with rx-usecs/frames)"
    fi

    if ethtool -C "$NIC" rx-usecs 0 rx-frames 1 2>/tmp/ethtool_o1.err; then
        ok "rx-usecs=0 rx-frames=1 on $NIC"
    else
        err=$(cat /tmp/ethtool_o1.err 2>/dev/null | head -1)
        case "$err" in
            *"Operation not supported"*|*"Operation not permitted"*|*"No data available"*)
                skip "driver does not support rx coalescing change ($err)"
                ;;
            *)
                fail "ethtool -C rx-usecs 0 rx-frames 1: $err"; note_fail
                ;;
        esac
    fi

    # Verify
    new_rx_usecs=$(get_coal_field rx-usecs || true)
    new_rx_frames=$(get_coal_field rx-frames || true)
    if [ "${new_rx_usecs:-?}" = "0" ] && [ "${new_rx_frames:-?}" = "1" ]; then
        ok "O1 verified: rx-usecs=0 rx-frames=1"
    else
        info "O1 post-state: rx-usecs=${new_rx_usecs:-?} rx-frames=${new_rx_frames:-?}"
    fi
}

revert_o1_coalescing() {
    log "=== O1: revert RX coalescing on $NIC ==="
    if ! ethtool_avail; then
        skip "ethtool not installed; nothing to revert"; return
    fi
    if ! ip link show "$NIC" >/dev/null 2>&1; then
        skip "NIC $NIC not found; nothing to revert"; return
    fi

    saved_usecs=$(state_get o1_rx_usecs 2>/dev/null || true)
    saved_frames=$(state_get o1_rx_frames 2>/dev/null || true)
    saved_adp=$(state_get o1_adaptive_rx 2>/dev/null || true)

    # Restore adaptive-rx first if it was on (common default)
    if [ -n "${saved_adp:-}" ]; then
        if ethtool -C "$NIC" "adaptive-rx" "$saved_adp" 2>/dev/null; then
            ok "restored adaptive-rx=$saved_adp"
        else
            info "could not restore adaptive-rx=$saved_adp (driver may not support)"
        fi
    fi

    # Restore rx-usecs / rx-frames if we have them
    args=""
    [ -n "${saved_usecs:-}" ] && args="$args rx-usecs $saved_usecs"
    [ -n "${saved_frames:-}" ] && args="$args rx-frames $saved_frames"
    if [ -n "$args" ]; then
        if ethtool -C "$NIC" $args 2>/dev/null; then
            ok "restored coalescing:$args"
        else
            info "could not restore coalescing ($args) - driver may not support; defaults will apply on link reset"
        fi
    else
        # No saved state: best-effort restore to a common default
        if ethtool -C "$NIC" adaptive-rx on 2>/dev/null; then
            ok "no saved state; restored adaptive-rx=on (common default)"
        else
            skip "no saved state and adaptive-rx not supported; coalescing left as-is"
        fi
    fi
}

# ===========================================================================
# O2 - Lock NIC RX IRQ(s) to CPU 30 + stop irqbalance
#   Mechanism: if the NIC RX IRQ fires on a different CPU than the pinned
#   measurement process (CPU 30), the softirq/tshark timestamp is taken on
#   another core; cache warmth + IPI add tens-hundreds of us of jitter.
#   Pinning the RX IRQ to CPU 30 minimizes the hardirq->softirq->timestamp gap.
#   irqbalance must be stopped or it overwrites the pin.
#   Expected improvement: ~20-200 us (jitter). Rank 2. Risk: LOW.
# ===========================================================================

find_nic_irqs() {
    # Echo IRQ numbers associated with $NIC. Matches "enp10s0" and "enp10s0-rx-0"
    # style names in /proc/interrupts.
    grep -E "(${NIC}[-. ]|${NIC}$)" /proc/interrupts 2>/dev/null \
        | awk -F: '{gsub(/ /,"",$1); print $1}' | sort -u
}

irq_affinity_list() {
    # $1 = irq number; echoes current smp_affinity_list (e.g. "30" or "0-15")
    cat "/proc/irq/$1/smp_affinity_list" 2>/dev/null
}

apply_o2_irq_affinity() {
    log "=== O2: pin $NIC RX IRQ(s) to CPU $PIN_CPU + stop irqbalance ==="
    irqs=$(find_nic_irqs)
    if [ -z "$irqs" ]; then
        fail "no IRQs found for $NIC in /proc/interrupts"; note_fail; return
    fi

    # Save irqbalance prior state once
    if ! state_has "o2_irqbalance_was_active"; then
        if systemctl is-active --quiet irqbalance 2>/dev/null; then
            state_set "o2_irqbalance_was_active" "yes"
        else
            state_set "o2_irqbalance_was_active" "no"
        fi
    fi

    pinned_any=0
    for irq in $irqs; do
        aff_file="/proc/irq/$irq/smp_affinity_list"
        if [ ! -w "$aff_file" ]; then
            skip "IRQ $irq: smp_affinity_list not writable (shared/non-MSI?)"
            continue
        fi
        cur=$(irq_affinity_list "$irq" | tr -d '[:space:]')
        if [ "$cur" = "$PIN_CPU" ]; then
            skip "IRQ $irq already pinned to CPU $PIN_CPU"
            pinned_any=1
            continue
        fi
        # Save prior affinity for revert (one key per irq)
        if ! state_has "o2_irq_${irq}_aff"; then
            state_set "o2_irq_${irq}_aff" "${cur:-unknown}"
        fi
        if echo "$PIN_CPU" > "$aff_file" 2>/dev/null; then
            ok "IRQ $irq pinned to CPU $PIN_CPU (was: ${cur:-?})"
            pinned_any=1
        else
            fail "IRQ $irq: failed to set smp_affinity_list=$PIN_CPU"; note_fail
        fi
    done

    # Stop irqbalance so it does not overwrite the pin
    if systemctl is-active --quiet irqbalance 2>/dev/null; then
        if systemctl stop irqbalance >/dev/null 2>&1; then
            ok "irqbalance stopped"
        else
            fail "could not stop irqbalance"; note_fail
        fi
    else
        skip "irqbalance not active (already stopped or not installed)"
    fi

    [ "$pinned_any" = "1" ] || note_fail
}

revert_o2_irq_affinity() {
    log "=== O2: revert IRQ affinity + restart irqbalance ==="
    irqs=$(find_nic_irqs)
    for irq in $irqs; do
        aff_file="/proc/irq/$irq/smp_affinity_list"
        [ -w "$aff_file" ] || continue
        saved=$(state_get "o2_irq_${irq}_aff" 2>/dev/null || true)
        if [ -n "${saved:-}" ] && [ "$saved" != "unknown" ]; then
            if echo "$saved" > "$aff_file" 2>/dev/null; then
                ok "IRQ $irq affinity restored to $saved"
            else
                info "IRQ $irq: could not restore affinity=$saved"
            fi
        else
            # No saved state: restore to all-online-cpus mask (common default)
            all_cpus=$(getconf LONG_BIT 2>/dev/null)
            # Best-effort: write a broad mask via smp_affinity (hex) fallback
            if echo "ff" > "/proc/irq/$irq/smp_affinity" 2>/dev/null; then
                ok "IRQ $irq no saved state; restored to broad mask (ff)"
            else
                skip "IRQ $irq no saved state; left as-is"
            fi
        fi
    done

    # Restart irqbalance if it was active before apply (or always restart per task)
    was_active=$(state_get o2_irqbalance_was_active 2>/dev/null || true)
    if [ "${was_active:-yes}" = "yes" ]; then
        if systemctl start irqbalance >/dev/null 2>&1; then
            ok "irqbalance restarted"
        else
            info "irqbalance start failed (may not be installed); affinity pins remain"
        fi
    else
        skip "irqbalance was not active before apply; not restarting"
    fi
}

# ===========================================================================
# O4 - Bump net.core.busy_poll / busy_read 50 -> 120 us
#   Mechanism: keeps the NAPI context hot longer, reducing the probability
#   that the first RoCE frame arrives during a yielded (non-polling) window.
#   The sideband TCP socket already sets SO_BUSY_POLL=50; raising the global
#   sysctl to 120 us is incremental and mainly reduces p99 jitter.
#   Expected improvement: ~20-100 us (marginal over the already-applied 50 us).
#   Rank 4. Risk: LOW.
# ===========================================================================

apply_o4_busy_poll() {
    log "=== O4: bump busy_poll/busy_read to ${BUSY_POLL_TARGET} us ==="
    for key in busy_poll busy_read; do
        f="/proc/sys/net/core/$key"
        if [ ! -w "$f" ]; then
            skip "$key not writable (kernel may not support NAPI busy-poll)"
            continue
        fi
        cur=$(cat "$f" 2>/dev/null | tr -d '[:space:]')
        if [ "${cur:-?}" = "$BUSY_POLL_TARGET" ]; then
            skip "$key already $BUSY_POLL_TARGET"
            continue
        fi
        if ! state_has "o4_${key}"; then
            state_set "o4_${key}" "${cur:-50}"
        fi
        if echo "$BUSY_POLL_TARGET" > "$f" 2>/dev/null; then
            ok "$key = $BUSY_POLL_TARGET (was ${cur:-?})"
        else
            fail "could not set $key=$BUSY_POLL_TARGET"; note_fail
        fi
    done
}

revert_o4_busy_poll() {
    log "=== O4: revert busy_poll/busy_read to ${BUSY_POLL_REVERT} us ==="
    for key in busy_poll busy_read; do
        f="/proc/sys/net/core/$key"
        if [ ! -w "$f" ]; then
            skip "$key not writable; nothing to revert"; continue
        fi
        # Prefer saved value; fall back to the documented baseline (50 us)
        saved=$(state_get "o4_${key}" 2>/dev/null || true)
        target="${saved:-$BUSY_POLL_REVERT}"
        cur=$(cat "$f" 2>/dev/null | tr -d '[:space:]')
        if [ "${cur:-?}" = "$target" ]; then
            skip "$key already $target"
            continue
        fi
        if echo "$target" > "$f" 2>/dev/null; then
            ok "$key = $target (was ${cur:-?})"
        else
            fail "could not set $key=$target"; note_fail
        fi
    done
}

# ===========================================================================
# O5 - CPU governor=performance + disable C-states
#   Mechanism: performance governor pins frequency; disabling C-states keeps
#   the core in C0/C1 so wake is near-instant, removing deep-C-state wake
#   latency (tens->100+ us) from the hardirq->softirq path that the tshark
#   timestamp captures.
#   Expected improvement: ~10-100 us (jitter/p99 more than median).
#   Rank 5. Risk: LOW (governor reversible; C-state cap needs reboot to fully
#   undo if set via grub, but the runtime knob here is reversible).
# ===========================================================================

cpus_with_governor() {
    # Echo cpuN indices that have a writable scaling_governor
    for d in /sys/devices/system/cpu/cpu[0-9]*; do
        [ -w "$d/cpufreq/scaling_governor" ] || continue
        basename "$d" | sed 's/cpu//'
    done
}

apply_o5_governor() {
    log "=== O5: set cpufreq governor=performance + disable C-states ==="
    cpus=$(cpus_with_governor)
    if [ -z "$cpus" ]; then
        skip "no CPUs expose a writable scaling_governor (cpufreq driver inactive?)"
    fi
    for cpu in $cpus; do
        g="/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor"
        cur=$(cat "$g" 2>/dev/null | tr -d '[:space:]')
        if [ "${cur:-?}" = "performance" ]; then
            skip "cpu${cpu} governor already performance"
        else
            if ! state_has "o5_governor_cpu${cpu}"; then
                state_set "o5_governor_cpu${cpu}" "${cur:-powersave}"
            fi
            if echo performance > "$g" 2>/dev/null; then
                ok "cpu${cpu} governor=performance (was ${cur:-?})"
            else
                fail "cpu${cpu}: could not set governor=performance"; note_fail
            fi
        fi
    done

    # Optional: try cpupower as a single-shot for all CPUs (informational only;
    # the per-CPU sysfs path above is authoritative and used for revert).
    if command -v cpupower >/dev/null 2>&1; then
        if cpupower frequency-set -g performance >/dev/null 2>&1; then
            ok "cpupower frequency-set -g performance (all CPUs)"
        else
            info "cpupower frequency-set failed (per-CPU sysfs already applied above)"
        fi
    else
        info "cpupower not installed; used per-CPU sysfs scaling_governor"
    fi

    # C-states: global disable knob (reversible; does not require reboot)
    cstate_global="/sys/devices/system/cpu/cpuidle/disable"
    if [ -w "$cstate_global" ]; then
        cur=$(cat "$cstate_global" 2>/dev/null | tr -d '[:space:]')
        if [ "${cur:-?}" = "1" ]; then
            skip "C-states already disabled (cpuidle/disable=1)"
        else
            if ! state_has "o5_cstate_disabled"; then
                state_set "o5_cstate_disabled" "${cur:-0}"
            fi
            if echo 1 > "$cstate_global" 2>/dev/null; then
                ok "C-states disabled (cpuidle/disable=1)"
            else
                fail "could not write cpuidle/disable=1"; note_fail
            fi
        fi
    else
        # Per-state disable fallback (research doc O5 mentions per-state knobs)
        any_state=0
        for s in /sys/devices/system/cpu/cpu*/cpuidle/state[0-9]/disable; do
            [ -w "$s" ] || continue
            any_state=1
            cur=$(cat "$s" 2>/dev/null | tr -d '[:space:]')
            if [ "${cur:-?}" = "1" ]; then continue; fi
            echo 1 > "$s" 2>/dev/null && ok "disabled $s" || info "could not disable $s"
        done
        [ "$any_state" = "1" ] || skip "no writable cpuidle disable knob (C-states not tunable at runtime; use intel_idle.max_cstate=1 grub param)"
    fi
}

revert_o5_governor() {
    log "=== O5: revert cpufreq governor + re-enable C-states ==="
    cpus=$(cpus_with_governor)
    for cpu in $cpus; do
        g="/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor"
        saved=$(state_get "o5_governor_cpu${cpu}" 2>/dev/null || true)
        target="${saved:-powersave}"
        cur=$(cat "$g" 2>/dev/null | tr -d '[:space:]')
        if [ "${cur:-?}" = "$target" ]; then
            skip "cpu${cpu} governor already $target"
            continue
        fi
        if echo "$target" > "$g" 2>/dev/null; then
            ok "cpu${cpu} governor=$target (was ${cur:-?})"
        else
            fail "cpu${cpu}: could not restore governor=$target"; note_fail
        fi
    done

    # Re-enable C-states
    cstate_global="/sys/devices/system/cpu/cpuidle/disable"
    if [ -w "$cstate_global" ]; then
        saved=$(state_get o5_cstate_disabled 2>/dev/null || true)
        target="${saved:-0}"
        if echo "$target" > "$cstate_global" 2>/dev/null; then
            ok "C-states re-enabled (cpuidle/disable=$target)"
        else
            fail "could not restore cpuidle/disable=$target"; note_fail
        fi
    else
        for s in /sys/devices/system/cpu/cpu*/cpuidle/state[0-9]/disable; do
            [ -w "$s" ] || continue
            echo 0 > "$s" 2>/dev/null && ok "re-enabled $s" || info "could not re-enable $s"
        done
    fi
}

# ===========================================================================
# O7 - tshark capture buffer + snaplen (MEASUREMENT FIDELITY, not latency)
#   Mechanism: tshark/dumpcap use AF_PACKET + TPACKET_V3 mmap ring. The
#   default 2 MiB buffer can drop frames under a burst (32 frames/ROI, or
#   73,728 frames for full-frame proxy), which biases wire_per_frame and can
#   lose the first frame (corrupting observed_oneway). Raising -B to 64 MiB
#   prevents drops; reducing -s to 128 B (we only need frame.time_epoch +
#   frame.len + udp.dstport, all in the header) cuts per-frame copy cost.
#   Expected improvement: 0 us on the latency value (skb->tstamp is taken at
#   kernel ingress regardless), but PREVENTS drop-induced bias and timestamp
#   jitter. Rank 7. Risk: NONE for apples-to-apples (timestamp point/semantics
#   unchanged). Record the -B/-s values in CSV metadata (contract N5).
#
#   This script does NOT modify the measurement harness. It only prints the
#   exact flags to pass to the tshark-based measurement script
#   (measure_wire_latency.py) so the operator can apply them at run time.
# ===========================================================================

print_o7_reminder() {
    log "=== O7: tshark capture fidelity (manual flag) ==="
    info "O7 is a measurement-script flag, not a host sysfs knob."
    info "Pass these to the tshark-based measurement harness on the next sweep:"
    info "    -B ${TSHARK_BUF_MIB}   (capture buffer, MiB; default 2 -> ${TSHARK_BUF_MIB})"
    info "    -s ${TSHARK_SNAPLEN}   (snaplen, bytes; default 262144 -> ${TSHARK_SNAPLEN})"
    info "If measure_wire_latency.py exposes -B/-s passthrough, use:"
    info "    python3 measure_wire_latency.py ... -B ${TSHARK_BUF_MIB} -s ${TSHARK_SNAPLEN}"
    info "Otherwise edit start_tshark() cmd list to include \"-B\",\"${TSHARK_BUF_MIB}\",\"-s\",\"${TSHARK_SNAPLEN}\"."
    info "Record -B/-s in the CSV metadata (measurement contract N5) for reproducibility."
    ok "O7 reminder printed (no host change made)"
}

# ===========================================================================
# Status (read-only) - print current host state for all knobs
# ===========================================================================

show_status() {
    log "=== host latency-tune status (read-only) ==="
    log "NIC=$NIC  PIN_CPU=$PIN_CPU  STATE_FILE=$STATE_FILE"

    # O1
    log "--- O1: RX coalescing ---"
    if ethtool_avail && ip link show "$NIC" >/dev/null 2>&1; then
        printf '  rx-usecs:    %s\n' "$(get_coal_field rx-usecs || echo '?')"
        printf '  rx-frames:   %s\n' "$(get_coal_field rx-frames || echo '?')"
        printf '  adaptive-rx: %s\n' "$(get_coal_field adaptive-rx || echo '?')"
    else
        log "  (ethtool or NIC unavailable)"
    fi

    # O2
    log "--- O2: IRQ affinity ---"
    irqs=$(find_nic_irqs)
    if [ -n "$irqs" ]; then
        for irq in $irqs; do
            printf '  IRQ %s -> cpu %s\n' "$irq" "$(irq_affinity_list "$irq" | tr -d '[:space:]' || echo '?')"
        done
    else
        log "  (no IRQs found for $NIC)"
    fi
    if systemctl is-active --quiet irqbalance 2>/dev/null; then
        log "  irqbalance: active"
    else
        log "  irqbalance: inactive/not-installed"
    fi

    # O4
    log "--- O4: busy_poll / busy_read ---"
    printf '  busy_poll:  %s\n' "$(cat /proc/sys/net/core/busy_poll 2>/dev/null || echo '?')"
    printf '  busy_read:  %s\n' "$(cat /proc/sys/net/core/busy_read 2>/dev/null || echo '?')"

    # O5
    log "--- O5: governor / C-states ---"
    c0=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || echo '?')
    c30=$(cat /sys/devices/system/cpu/cpu${PIN_CPU}/cpufreq/scaling_governor 2>/dev/null || echo '?')
    printf '  cpu0 governor:  %s\n' "$c0"
    printf '  cpu%s governor: %s\n' "$PIN_CPU" "$c30"
    if [ -r /sys/devices/system/cpu/cpuidle/disable ]; then
        printf '  cpuidle/disable: %s\n' "$(cat /sys/devices/system/cpu/cpuidle/disable 2>/dev/null || echo '?')"
    else
        log "  cpuidle/disable: not present"
    fi

    # State file
    log "--- saved state ($STATE_FILE) ---"
    if [ -f "$STATE_FILE" ]; then
        sed 's/^/  /' "$STATE_FILE"
    else
        log "  (no state file - apply has not run, or state was cleared)"
    fi
}

# ---------------------------------------------------------------------------
# Apply / revert orchestration
# ---------------------------------------------------------------------------
apply_all() {
    log "############################################"
    log "# host_latency_tune.sh - APPLY (NIC=$NIC, CPU=$PIN_CPU)"
    log "############################################"
    [ -f "$STATE_FILE" ] || state_reset
    want o1 && apply_o1_coalescing
    want o2 && apply_o2_irq_affinity
    want o4 && apply_o4_busy_poll
    want o5 && apply_o5_governor
    # O7 is always printed (fidelity reminder); not gated by --only
    print_o7_reminder
    log "############################################"
    log "# apply complete. failures=$FAILURES"
    log "# revert with: sudo $0 --revert"
    log "############################################"
}

revert_all() {
    log "############################################"
    log "# host_latency_tune.sh - REVERT (NIC=$NIC, CPU=$PIN_CPU)"
    log "############################################"
    if [ ! -f "$STATE_FILE" ]; then
        info "no state file ($STATE_FILE); reverting to documented baselines"
    fi
    revert_o1_coalescing
    revert_o2_irq_affinity
    revert_o4_busy_poll
    revert_o5_governor
    log "############################################"
    log "# revert complete. failures=$FAILURES"
    log "############################################"
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
need_root

case "$MODE" in
    status) show_status ;;
    apply)  apply_all ;;
    revert) revert_all ;;
    *)      fail "unknown mode: $MODE"; exit 1 ;;
esac

if [ "$FAILURES" -gt 0 ]; then
    fail "$FAILURES step(s) failed (see [fail] lines above)"
    exit 2
fi
exit 0
