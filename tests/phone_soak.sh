#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Long fault series on the phone: RUNS drains of the bench journal, each with
# FAULTS_PER_RUN faults of random kinds at random points (tests/phone_fault.sh
# random). Keeps going after a failed run and prints a summary at the end.
#
#   tests/phone_soak.sh            # needs tests/phone_bench.sh running
#
# Variables: RUNS (10), FAULTS_PER_RUN (4), SEED (first run's seed, default 100;
# run i uses SEED + i), plus those of phone_fault.sh (PHONE_IP, PRIORITY, PHY).

set -uo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
RUNS=${RUNS:-10}
SEED=${SEED:-100}
export FAULTS_PER_RUN=${FAULTS_PER_RUN:-4}
pass=0
fail=0
for ((i = 0; i < RUNS; i++)); do
    seed=$((SEED + i))
    echo "=== run $((i + 1))/$RUNS, seed $seed, $(date +%H:%M:%S)"
    SEED=$seed "$REPO/tests/phone_fault.sh" random
    rc=$?
    if ((rc == 0)); then
        pass=$((pass + 1)); echo "=== run $((i + 1)): PASS"
    else
        fail=$((fail + 1)); echo "=== run $((i + 1)): FAIL (exit $rc)"
    fi
done
echo "=== summary: $pass passed, $fail failed, $((RUNS * FAULTS_PER_RUN)) faults injected"
((fail == 0))
