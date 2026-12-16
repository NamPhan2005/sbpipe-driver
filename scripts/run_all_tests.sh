#!/usr/bin/env bash
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
LOG_DIR="${ROOT_DIR}/logs"
TEST_LOG="${LOG_DIR}/test_output.log"
DMESG_LOG="${LOG_DIR}/dmesg_output.log"

STRESS_DURATION="${STRESS_DURATION:-60}"
OVERALL_RC=0

if [[ "${EUID}" -ne 0 ]]; then
	echo "[ERROR] Please run this script with sudo: sudo $0"
	exit 1
fi

mkdir -p "${LOG_DIR}"
: > "${TEST_LOG}"

# Ghi toàn bộ stdout & stderr ra màn hình đồng thời lưu vào logs/test_output.log
exec > >(tee -a "${TEST_LOG}") 2>&1

cleanup_module() {
	if lsmod | awk '{print $1}' | grep -qx "sbpipe"; then
		rmmod sbpipe 2>/dev/null || true
	fi
}

echo "================================================================"
echo "  sbpipe Automated Verification Suite"
echo "  Date   : $(date -Is)"
echo "  Kernel : $(uname -r) ($(uname -m))"
echo "  CPUs   : $(nproc)"
echo "================================================================"

if [[ "$(nproc)" -lt 2 ]]; then
	echo "[WARN] System has only 1 CPU! Spec requires >= 2 CPUs for concurrency tests."
fi

# 1. Biên dịch sạch driver (không cảnh báo) và bộ test
echo ""
echo ">>> [BUILD] Compiling driver (normal mode) and tests..."
make -C "${ROOT_DIR}/driver" clean
if ! make -C "${ROOT_DIR}/driver"; then
	echo "[FAIL] Driver compilation failed"
	exit 1
fi
make -C "${ROOT_DIR}/tests" clean
if ! make -C "${ROOT_DIR}/tests"; then
	echo "[FAIL] Test suite compilation failed"
	exit 1
fi

# 2. Xóa bộ đệm dmesg cũ để log chỉ chứa dữ liệu của phiên chạy này
cleanup_module
dmesg -C

# 3. Nạp module với tham số mặc định (capacity=4096)
echo ""
echo ">>> [LOAD] Inserting sbpipe.ko (default capacity=4096)..."
if ! insmod "${ROOT_DIR}/driver/sbpipe.ko"; then
	echo "[FAIL] insmod sbpipe.ko failed"
	exit 1
fi
sleep 0.2

# 4. Chạy TC-01 .. TC-13
echo ""
if ! "${ROOT_DIR}/tests/test_basic" 4096; then
	OVERALL_RC=1
fi

# 5. Chạy TC-14: Kiểm tra rmmod bị từ chối khi còn file mở, gỡ sạch khi đóng hết
echo ""
echo "================================================================"
echo "[RUN ] TC-14  : rmmod refused while open, clean removal after close"
echo "================================================================"
TC14_OK=1
exec 9<>/dev/sbpipe0
if rmmod sbpipe 2>/dev/null; then
	echo "    [FAIL] rmmod succeeded even though /dev/sbpipe0 was still open!"
	TC14_OK=0
else
	echo "    [OK  ] rmmod correctly refused while /dev/sbpipe0 is open"
fi
exec 9>&-

if ! rmmod sbpipe; then
	echo "    [FAIL] rmmod failed after closing all file descriptors!"
	TC14_OK=0
else
	echo "    [OK  ] rmmod succeeded after closing all file descriptors"
fi
sleep 0.2

if [[ -e /dev/sbpipe0 || -e /dev/sbpipe1 ]]; then
	echo "    [FAIL] Device nodes still exist after rmmod!"
	TC14_OK=0
fi
if lsmod | awk '{print $1}' | grep -qx "sbpipe"; then
	echo "    [FAIL] sbpipe still present in lsmod!"
	TC14_OK=0
fi

if [[ "${TC14_OK}" -eq 1 ]]; then
	echo "[PASS] TC-14"
else
	echo "[FAIL] TC-14"
	OVERALL_RC=1
fi

# 6. Kiểm tra tham số module capacity tùy chỉnh (capacity=256)
echo ""
echo ">>> [PARAM] Testing custom module parameter capacity=256..."
if insmod "${ROOT_DIR}/driver/sbpipe.ko" capacity=256; then
	sleep 0.2
	SYS_CAP="$(cat /sys/module/sbpipe/parameters/capacity)"
	if [[ "${SYS_CAP}" != "256" ]]; then
		echo "[FAIL] Expected sysfs capacity=256, got ${SYS_CAP}"
		OVERALL_RC=1
	elif ! "${ROOT_DIR}/tests/test_basic" 256; then
		echo "[FAIL] Functional tests failed with capacity=256"
		OVERALL_RC=1
	fi
	rmmod sbpipe || OVERALL_RC=1
else
	echo "[FAIL] insmod with capacity=256 failed"
	OVERALL_RC=1
fi

# 7. Nạp lại module mặc định và chạy TC-15: Stress test 4 writers + 4 readers (>= 60s)
echo ""
echo ">>> [STRESS] Reloading sbpipe.ko and running TC-15 (${STRESS_DURATION}s)..."
if ! insmod "${ROOT_DIR}/driver/sbpipe.ko"; then
	echo "[FAIL] insmod for stress test failed"
	exit 1
fi
sleep 0.2

if ! "${ROOT_DIR}/tests/test_stress" "${STRESS_DURATION}" 4 4 /dev/sbpipe0; then
	OVERALL_RC=1
fi

# 8. Gỡ module sạch sẽ
if ! rmmod sbpipe; then
	echo "[FAIL] Final rmmod failed"
	OVERALL_RC=1
fi

# 9. Kiểm tra dmesg: bất kỳ Oops / BUG / WARNING / Call Trace nào đều FAIL
echo ""
echo "================================================================"
echo "[RUN ] DMESG  : Checking kernel log for Oops / BUG / WARNING"
echo "================================================================"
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
echo "================================================================"
echo "Logs saved to:"
echo "  - ${TEST_LOG}"
echo "  - ${DMESG_LOG}"
if [[ "${OVERALL_RC}" -eq 0 ]]; then
	echo "FINAL VERDICT: ALL TESTS PASSED (exit 0)"
else
	echo "FINAL VERDICT: SOME TESTS FAILED (exit 1)"
fi
echo "================================================================"

exit "${OVERALL_RC}"