#!/bin/sh
set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
MODE="${1:-normal}"
STRESS_DURATION="${STRESS_DURATION:-60}"

TEST_LOG="${SCRIPT_DIR}/qemu_test_output.log"
DMESG_LOG="${SCRIPT_DIR}/qemu_dmesg_output.log"
BUG_LOG="${SCRIPT_DIR}/qemu_buggy_demo.log"
RC_FILE="/tmp/sbpipe_test_rc"

unload_sbpipe() {
	if lsmod 2>/dev/null | grep -q '^sbpipe '; then
		rmmod sbpipe 2>/dev/null || true
	fi
}

clear_dmesg() {
	dmesg -C 2>/dev/null || dmesg -c >/dev/null 2>&1 || true
}

get_cpus() {
	if command -v nproc >/dev/null 2>&1; then
		nproc
	else
		grep -c '^processor' /proc/cpuinfo 2>/dev/null || echo 1
	fi
}

run_buggy_mode() {
	echo ""
	echo "  Intentional Bug Demo in QEMU (sbpipe_buggy.ko - NO LOCK)"
	echo "  Date   : $(date)"
	echo "  Kernel : $(uname -r) ($(uname -m))"
	echo "  CPUs   : $(get_cpus)"
	echo ""

	unload_sbpipe
	if [ ! -f "${SCRIPT_DIR}/sbpipe_buggy.ko" ]; then
		echo "[ERROR] Missing ${SCRIPT_DIR}/sbpipe_buggy.ko"
		echo 1 > "${RC_FILE}"
		return
	fi

	insmod "${SCRIPT_DIR}/sbpipe_buggy.ko" || {
		echo "[ERROR] insmod sbpipe_buggy.ko failed"
		echo 1 > "${RC_FILE}"
		return
	}
	sleep 1

	echo ">>> Running TC-15 stress test (10s, 4W+4R) against BUGGY driver..."
	"${SCRIPT_DIR}/test_stress" 10 4 4 /dev/sbpipe0
	STRESS_RC=$?

	unload_sbpipe
	echo " "
	if [ "${STRESS_RC}" -ne 0 ]; then
		echo "[VERIFIED] Stress test successfully caught the concurrency bug (rc=${STRESS_RC})!"
		echo 0 > "${RC_FILE}"
	else
		echo "[UNEXPECTED] Buggy driver passed! Try increasing duration."
		echo 1 > "${RC_FILE}"
	fi
}

run_normal_mode() {
	OVERALL_RC=0
	CPUS="$(get_cpus)"

	echo ""
	echo "  sbpipe QEMU Automated Verification Suite"
	echo "  Date   : $(date)"
	echo "  Kernel : $(uname -r) ($(uname -m))"
	echo "  CPUs   : ${CPUS}"
	echo ""

	if [ "${CPUS}" -lt 2 ]; then
		echo "[WARN] Only 1 CPU detected! Spec requires >= 2 CPUs (-smp 2 or -smp 4)."
	fi

	unload_sbpipe
	clear_dmesg

	# 1. Nap module mac dinh (capacity=4096) & chay TC-01..TC-13
	echo ""
	echo ">>> [LOAD] insmod sbpipe.ko (default capacity=4096)"
	if ! insmod "${SCRIPT_DIR}/sbpipe.ko"; then
		echo "[FAIL] insmod sbpipe.ko failed"
		echo 1 > "${RC_FILE}"
		return
	fi
	sleep 1

	if ! "${SCRIPT_DIR}/test_basic" 4096; then
		OVERALL_RC=1
	fi

	# 2. TC-14: rmmod bi tu choi khi con fd mo, go sach sau khi dong het
	echo ""
	echo "[RUN ] TC-14  : rmmod refused while open, clean removal after close"
	TC14_OK=1
	sleep 30 < /dev/sbpipe0 &
	HOLDER_PID=$!
	sleep 1

	if rmmod sbpipe 2>/dev/null; then
		echo "    [FAIL] rmmod succeeded while /dev/sbpipe0 was still open!"
		TC14_OK=0
	else
		echo "    [OK  ] rmmod correctly refused while /dev/sbpipe0 is open"
	fi

	kill "${HOLDER_PID}" 2>/dev/null || true
	wait "${HOLDER_PID}" 2>/dev/null || true

	if ! rmmod sbpipe; then
		echo "    [FAIL] rmmod failed after closing all file descriptors!"
		TC14_OK=0
	else
		echo "    [OK  ] rmmod succeeded cleanly after closing all file descriptors"
	fi
	sleep 1

	if [ -e /dev/sbpipe0 ] || [ -e /dev/sbpipe1 ]; then
		echo "    [FAIL] Device nodes still exist after rmmod!"
		TC14_OK=0
	fi
	if lsmod 2>/dev/null | grep -q '^sbpipe '; then
		echo "    [FAIL] sbpipe still present in lsmod!"
		TC14_OK=0
	fi

	if [ "${TC14_OK}" -eq 1 ]; then
		echo "[PASS] TC-14"
	else
		echo "[FAIL] TC-14"
		OVERALL_RC=1
	fi

	# 3. Kiem tra tham so module capacity tuy chinh (capacity=256)
	echo ""
	echo ">>> [PARAM] Testing custom capacity=256..."
	if insmod "${SCRIPT_DIR}/sbpipe.ko" capacity=256; then
		sleep 1
		if [ -f /sys/module/sbpipe/parameters/capacity ]; then
			SYS_CAP="$(cat /sys/module/sbpipe/parameters/capacity)"
			if [ "${SYS_CAP}" != "256" ]; then
				echo "[FAIL] Expected sysfs capacity=256, got ${SYS_CAP}"
				OVERALL_RC=1
			fi
		fi
		if ! "${SCRIPT_DIR}/test_basic" 256; then
			OVERALL_RC=1
		fi
		rmmod sbpipe || OVERALL_RC=1
	else
		echo "[FAIL] insmod capacity=256 failed"
		OVERALL_RC=1
	fi

	# 4. TC-15: Stress test 4 writers + 4 readers trong 60 giay
	echo ""
	echo ">>> [STRESS] Reloading sbpipe.ko and running TC-15 (${STRESS_DURATION}s)..."
	if ! insmod "${SCRIPT_DIR}/sbpipe.ko"; then
		echo "[FAIL] insmod for stress test failed"
		echo 1 > "${RC_FILE}"
		return
	fi
	sleep 1

	if ! "${SCRIPT_DIR}/test_stress" "${STRESS_DURATION}" 4 4 /dev/sbpipe0; then
		OVERALL_RC=1
	fi

	if ! rmmod sbpipe; then
		echo "[FAIL] Final rmmod failed"
		OVERALL_RC=1
	fi

	# 5. Kiem tra dmesg (khong duoc co Oops, BUG, WARNING hay canh bao debug)
	echo ""
	echo "[RUN ] DMESG  : Checking kernel log for Oops / BUG / WARNING"
	dmesg > "${DMESG_LOG}"
	cat "${DMESG_LOG}"

	BAD_PATTERN='Oops|BUG:|WARNING:|Call Trace|sleeping function called from invalid context|KASAN|UBSAN|possible deadlock|lockdep'
	if grep -Eiq "${BAD_PATTERN}" "${DMESG_LOG}"; then
		echo "[FAIL] DMESG  : Kernel error/warning detected in dmesg!"
		grep -Ein "${BAD_PATTERN}" "${DMESG_LOG}"
		OVERALL_RC=1
	else
		echo "[PASS] DMESG  : Clean kernel log (no Oops/BUG/WARNING)"
	fi

	echo ""
	if [ "${OVERALL_RC}" -eq 0 ]; then
		echo "FINAL VERDICT: ALL TESTS PASSED (exit 0)"
	else
		echo "FINAL VERDICT: SOME TESTS FAILED (exit 1)"
	fi
	echo "${OVERALL_RC}" > "${RC_FILE}"
}

rm -f "${RC_FILE}"
if [ "${MODE}" = "buggy" ]; then
	run_buggy_mode 2>&1 | tee "${BUG_LOG}"
else
	run_normal_mode 2>&1 | tee "${TEST_LOG}"
fi

FINAL_RC="$(cat "${RC_FILE}" 2>/dev/null || echo 1)"
rm -f "${RC_FILE}"
exit "${FINAL_RC}"
