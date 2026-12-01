#!/bin/bash
# run_dma_tests.sh - co-processor (DMA) test matrix with automatic checking.
#
#   ./run_dma_tests.sh              build (make all, make dma) and run everything
#   NO_BUILD=1 ./run_dma_tests.sh   skip the build (binaries ./os and ./dma_testbench exist)
#   DMA_TRACE=1 ./run_dma_tests.sh  also write rtl_trace.vcd (big; off by default)
#
# Every run is saved in output/dma/<test>.log - attach these logs to the report.
# Exit status: 0 = every check passed, 1 = something failed.

cd "$(dirname "$0")" || exit 1
LOGDIR=output/dma
mkdir -p "$LOGDIR"
export DMA_TRACE=${DMA_TRACE:-0}
TIMEOUT=${TIMEOUT:-120}

pass=0; fail=0
declare -a ROWS

report() {   # name status detail
    ROWS+=("$(printf '%-26s %-5s %s' "$1" "$2" "$3")")
    if [ "$2" = PASS ]; then pass=$((pass + 1)); else fail=$((fail + 1)); fi
}

if [ -z "$NO_BUILD" ]; then
    echo "== build =="
    make all > "$LOGDIR/build_all.log" 2>&1 || { echo "make all FAILED, see $LOGDIR/build_all.log"; exit 1; }
    make dma > "$LOGDIR/build_dma.log" 2>&1 || { echo "make dma FAILED, see $LOGDIR/build_dma.log"; exit 1; }
fi

# ---------------------------------------------------------------- stand-alone
standalone() {   # name, expected word in the output, args...
    local name=$1; shift
    local log="$LOGDIR/$name.log"
    timeout "$TIMEOUT" ./dma_testbench "$@" > "$log" 2>&1
    local rc=$?
    if [ $rc -eq 0 ] && grep -q "PASS" "$log" && ! grep -q "\[TB\] FAIL" "$log"; then
        report "$name" PASS "$(grep -c 'TB\] PASS' "$log") case(s) verified"
    else
        report "$name" FAIL "exit=$rc, see $log"
    fi
}

standalone tb_spec        0x1000 0x2000 1024                  # the command of the assignment
standalone tb_async       0x1000 0x2000 4096 async            # CPU keeps working until the IRQ
standalone tb_selftest    --selftest                          # sizes/alignments + overlap refusal
DMA_LATENCY_US=3000 standalone tb_async_latency 0x1000 0x2000 4096 async

# ------------------------------------------------------------------ OS tests
# os_test <name> <sorted values the READ instructions must produce> <extra env>
os_test() {
    local name=$1 expect=$2 lat=$3
    local log="$LOGDIR/$name.log"
    local detail=""
    DMA_LATENCY_US=$lat timeout "$TIMEOUT" ./os "$name" > "$log" 2>&1
    local rc=$?
    local problems=""

    [ $rc -eq 0 ] || problems="$problems exit=$rc"

    local got
    got=$(grep '\[CPU\] pid=.* READ' "$log" | sed 's/.*value=\([0-9]*\).*/\1/' | sort -n | tr '\n' ' ')
    [ "$got" = "$expect" ] || problems="$problems values='$got' expected='$expect'"

    grep -q "interrupts: .* 0 still pending" "$log" || problems="$problems irq-left-pending"
    local raised serviced
    raised=$(grep -o "interrupts: [0-9]* raised" "$log" | grep -o "[0-9]*")
    serviced=$(grep -o "raised, [0-9]* serviced" "$log" | grep -o "[0-9]*")
    [ -n "$raised" ] && [ "$raised" = "$serviced" ] || problems="$problems irq($raised/$serviced)"

    local subs dones
    subs=$(grep -c "SUBMIT desc#" "$log")
    dones=$(grep -c "DONE   desc#.* rc=0" "$log")
    { [ "$subs" -gt 0 ] && [ "$subs" = "$dones" ]; } || problems="$problems descriptors($subs submitted/$dones done)"

    grep -q "FAILED\|ERROR\|FAULT" "$log" && problems="$problems error-line"
    local verified
    verified=$(grep -c "DONE .* verify=OK" "$log")
    [ "$verified" = "$dones" ] || problems="$problems verify($verified/$dones descriptors OK)"

    # asynchronous proof: with bus latency the CPU must run instructions while the engine is busy
    if [ "$lat" != 0 ]; then
        local busy
        busy=$(grep -c "executed '.*' while DMA is busy" "$log")
        [ "$busy" -gt 0 ] || problems="$problems cpu-was-blocked"
        [ "$busy" -gt 0 ] && detail="$busy instruction(s) ran while the DMA was busy, "
    fi
    if [ -z "$problems" ]; then
        report "$name" PASS "${detail}$subs descriptor(s) verified, $raised IRQ(s)"
    else
        report "$name" FAIL "$problems  (see $log)"
    fi
}

# no latency: pure functional checks (the old tests of the group)
os_test tdma        "9 "                 0
os_test tdma2       "9 "                 0
os_test tdma_sync   "77 "                0
os_test tdma_tail   "9 100 101 102 "     0
os_test tdma_pages  "11 22 33 44 "       0
# with bus latency: proves CPU/co-processor overlap and the interrupt path
os_test tdma_async  "5 7 9 "             2000
os_test tdma_burst  "21 22 22 "          1500
os_test tdma_2cpu   "5 7 9 31 32 "       1500
os_test tdma_big    "41 42 43 "          0

# ------------------------------------------------------------------- summary
echo
echo "== co-processor test matrix (logs in $LOGDIR/) =="
printf '%-26s %-5s %s\n' TEST RESULT DETAIL
for r in "${ROWS[@]}"; do echo "$r"; done
echo
echo "passed: $pass   failed: $fail"
[ $fail -eq 0 ]
