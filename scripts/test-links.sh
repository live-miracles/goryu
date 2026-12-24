#!/usr/bin/env bash
# Bonded input over bad links: loss on one leg and on both, a link that goes dead and comes
# back, jitter within the latency and beyond it. The scenarios are the bonded_link_* ones of
# scripts/test-e2e.sh. Each runs in a container without a network of its own but loopback, and
# `tc netem` impairs that, so this machine's network is not touched. Needs what test-e2e.sh needs
# but no ffmpeg, and the kernel module sch_netem; without it every scenario fails.
#
#   bash scripts/test-links.sh [scenario ...]    (default: all, at the same time)
#
# E2E_JOBS and E2E_KEEP work as in test-e2e.sh.
set -euo pipefail
E2E="$(cd "$(dirname "$0")" && pwd)/test-e2e.sh"
if (($# == 0)); then
    mapfile -t names < <(sed -n 's/^scenario_\(bonded_link_[a-z_]*\)().*/\1/p' "$E2E")
    set -- "${names[@]}"
fi
E2E_LINKS_ONLY=1 E2E_JOBS="${E2E_JOBS:-$#}" exec bash "$E2E" "$@"
