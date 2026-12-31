#!/usr/bin/env bash
# OpenWSG symmetric P-Core partitioning and first-boot auto-calibration helper.
# Baseline policy: BIOS E-Cores disabled (pure symmetric P-Cores).
set -euo pipefail

BIN="${OPENWSG_BIN:-/usr/local/bin/openwsg-acceld}"
ENGINES="${OPENWSG_ENGINES:-/etc/openwsg/engines.json}"
QUOTA="${OPENWSG_QUOTA:-/etc/openwsg/board_quota.json}"
PUBKEY="${OPENWSG_PUBLIC_KEY:-/etc/openwsg/board_quota.pub}"
PRIVKEY="${OPENWSG_PRIVATE_KEY:-/etc/openwsg/board_quota.pem}"
ENV_OUT="${OPENWSG_ENV_OUT:-/run/openwsg/acceld.env}"

if [ ! -f "$ENGINES" ]; then
  echo "openwsg-prepare: missing engines manifest: $ENGINES" >&2
  exit 1
fi

# 1. Symmetric P-Core baseline check (warn explicitly if hybrid E-Cores are online).
if [ -r /sys/devices/cpu_atom/cpus ]; then
  atom_cpus="$(tr -d '[:space:]' < /sys/devices/cpu_atom/cpus || true)"
  if [ -n "$atom_cpus" ]; then
    echo "openwsg-prepare: WARNING: hybrid E-Cores detected ($atom_cpus); disable E-Cores in BIOS for symmetric P-Core baseline." >&2
  fi
fi

# 2. Discover unique physical-core primary thread IDs (skip SMT siblings).
discover_primary_cores() {
  local seen=","
  local out=()
  local cpu sib primary
  for cpu in /sys/devices/system/cpu/cpu[0-9]*; do
    [ -r "$cpu/topology/thread_siblings_list" ] || continue
    sib="$(cat "$cpu/topology/thread_siblings_list")"
    primary="${sib%%[,-]*}"
    case "$seen" in
      *",$primary,"*) ;;
      *) seen="${seen}${primary},"; out+=("$primary") ;;
    esac
  done
  if [ "${#out[@]}" -eq 0 ]; then
    local n
    n="$(nproc)"
    local i
    for ((i = 0; i < n; ++i)); do out+=("$i"); done
  fi
  printf '%s\n' "${out[@]}" | sort -n
}

DISPATCH_CPU="${OPENWSG_DISPATCH_CPU:-}"
WORKER_CPUS="${OPENWSG_WORKER_CPUS:-}"

if [ -z "$DISPATCH_CPU" ] || [ -z "$WORKER_CPUS" ]; then
  mapfile -t CORES < <(discover_primary_cores)
  N="${#CORES[@]}"
  if [ "$N" -lt 3 ]; then
    echo "openwsg-prepare: need at least 3 physical cores (found $N)" >&2
    exit 1
  fi
  if [ -n "${OPENWSG_SGS_CORES:-}" ]; then
    SGS="$OPENWSG_SGS_CORES"
  elif [ "$N" -ge 8 ]; then
    SGS=$((N / 2))
  else
    SGS=2
  fi
  if [ "$SGS" -ge $((N - 1)) ]; then
    SGS=$((N - 2))
  fi
  DISPATCH_CPU="${CORES[$SGS]}"
  WORKER_SLICE=("${CORES[@]:$((SGS + 1)):8}")
  if [ "${#WORKER_SLICE[@]}" -eq 0 ]; then
    echo "openwsg-prepare: no worker cores left after reserving $SGS SGS + 1 dispatcher core" >&2
    exit 1
  fi
  WORKER_CPUS="$(IFS=,; echo "${WORKER_SLICE[*]}")"
fi

mkdir -p "$(dirname "$ENV_OUT")"
cat > "$ENV_OUT" <<EOF
OPENWSG_ENGINES=${ENGINES}
OPENWSG_QUOTA=${QUOTA}
OPENWSG_PUBLIC_KEY=${PUBKEY}
OPENWSG_DISPATCH_CPU=${DISPATCH_CPU}
OPENWSG_WORKER_CPUS=${WORKER_CPUS}
EOF

# 3. Verify existing signed board_quota.json; auto-calibrate on first boot or config change.
if "$BIN" --verify --engines "$ENGINES" --quota "$QUOTA" --public-key "$PUBKEY" \
     --dispatch-cpu "$DISPATCH_CPU" --cpu-affinity "$WORKER_CPUS" >/dev/null 2>&1; then
  exit 0
fi

echo "openwsg-prepare: board_quota.json missing or stale; running automatic calibration..." >&2
if [ ! -f "$PRIVKEY" ] || [ ! -f "$PUBKEY" ]; then
  if [ "${OPENWSG_AUTO_KEYGEN:-1}" = "1" ]; then
    mkdir -p "$(dirname "$PRIVKEY")" "$(dirname "$PUBKEY")"
    "$BIN" --keygen "$PRIVKEY" "$PUBKEY"
    chmod 600 "$PRIVKEY"
  else
    echo "openwsg-prepare: missing signing keypair ($PRIVKEY / $PUBKEY)" >&2
    exit 1
  fi
fi

"$BIN" --calibrate --engines "$ENGINES" --quota "$QUOTA" \
  --private-key "$PRIVKEY" --public-key "$PUBKEY" \
  --dispatch-cpu "$DISPATCH_CPU" --cpu-affinity "$WORKER_CPUS"
