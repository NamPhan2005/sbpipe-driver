#!/usr/bin/env bash
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
LOG_DIR="${ROOT_DIR}/logs"
BUG_LOG="${LOG_DIR}/buggy_demo.log"

if [[ "${EUID}" -ne 0 ]]; then
	echo "[ERROR] Please run this script with sudo: sudo $0"
	exit 1
fi

mkdir -p "${LOG_DIR}"
: > "${BUG_LOG}"
exec > >(tee -a "${BUG_LOG}") 2>&1

echo "================================================================"
echo "  Intentional Bug Demo: sbpipe WITHOUT lock (-DSBPIPE_BUG_NOLOCK)"
echo "================================================================"

if lsmod | awk '{print $1}' | grep -qx "sbpipe"; then
	rmmod sbpipe || true
fi

make -C "${ROOT_DIR}/driver" clean
make -C "${ROOT_DIR}/driver" buggy
make -C "${ROOT_DIR}/tests"

insmod "${ROOT_DIR}/driver/sbpipe.ko"
sleep 0.2

echo ""
echo ">>> Running TC-15 stress test (10s, 4W+4R) against BUGGY driver..."
timeout 25s "${ROOT_DIR}/tests/test_stress" 10 4 4 /dev/sbpipe0
RC=$?

rmmod sbpipe || true

echo ""
echo ">>> Restoring clean (locked) driver build..."
make -C "${ROOT_DIR}/driver" clean
make -C "${ROOT_DIR}/driver"

echo "----------------------------------------------------------------"
if [[ "${RC}" -ne 0 ]]; then
	echo "[VERIFIED] Test suite successfully caught the concurrency bug (exit=${RC})!"
	echo "Log saved to: ${BUG_LOG}"
	exit 0
else
	echo "[UNEXPECTED] Buggy driver passed! Try increasing load or duration."
	exit 1
fi