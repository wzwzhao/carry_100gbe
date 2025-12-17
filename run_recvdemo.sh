#!/usr/bin/env bash
set -euo pipefail

# 捕获 Ctrl+C (SIGINT) 和 SIGTERM，优雅地停止所有 RecvDemo 进程
trap 'echo "Caught Ctrl+C, stopping RecvDemo..."; sudo pkill -f RecvDemo || true; exit 130' INT TERM

# ===== Start mode =====
# 用一个简单参数控制开启哪些接收实例：
#   ./run_recvdemo.sh 0     # 只开 NIC0
#   ./run_recvdemo.sh 1     # 只开 NIC1
#   ./run_recvdemo.sh both  # 同时开启 NIC0 和 NIC1（默认）
MODE="${1:-both}"

case "${MODE}" in
  0|nic0)
    RUN_NIC0=1
    RUN_NIC1=0
    ;;
  1|nic1)
    RUN_NIC0=0
    RUN_NIC1=1
    ;;
  both|all)
    RUN_NIC0=1
    RUN_NIC1=1
    ;;
  *)
    echo "Usage: $0 [0|1|both]"
    echo "  0     only start RecvDemo for NIC0"
    echo "  1     only start RecvDemo for NIC1"
    echo "  both  start RecvDemo for NIC0 and NIC1 (default)"
    exit 1
    ;;
esac

# ===== User Configurable Parameters for NIC0 =====
DEV_ID=0
RECV_WR=8192                         # CQ/WR depth
IO_BATCH=10000                       # packets per IO batch for writer thread
IO_CHUNKS=512                         # number of IO chunks (writer buffers)
IO_CORE=6                            # CPU core for IO thread of NIC0 (-1 means no pin)
IO_BUF_MB=64                         # IO buffer size in MB for setvbuf
SMAC="02:a2:02:00:02:fa"
DMAC="10:70:fd:1e:32:c6"
SIP="10.17.16.60"
DIP="10.17.16.11"
SPORT=60000
DPORT=17200
SAVE_PATH="/ob_data/data0_000.bin"    # file prefix; will rotate: packets_0000.bin, packets_0001.bin, ...
CHUNKS_PER_FILE=2500000          # number of IO chunks per file before rotation
LOG_FILE="ibv-info.log"

# Optional CPU pinning for main RecvDemo
# For 16 cores (0-15),我们建议:
#   - NIC0: main threads on cores 0-5, IO thread on core 6
#   - NIC1: main threads on cores 8-13, IO thread on core 14
TASKSET_PREFIX0="taskset -c 0-5"

# ===== Run RecvDemo for NIC0 =====
if [ "${RUN_NIC0}" -eq 1 ]; then
  echo "Starting RecvDemo for NIC0 (mode=${MODE})..."
  $TASKSET_PREFIX0 sudo RecvDemo -d "${DEV_ID}" \
    --recv-wr "${RECV_WR}" \
    --io-batch "${IO_BATCH}" \
    --io-chunks "${IO_CHUNKS}" \
    --io-core "${IO_CORE}" \
    --io-buf-mb "${IO_BUF_MB}" \
    --smac "${SMAC}" \
    --dmac "${DMAC}" \
    --sip "${SIP}" \
    --dip "${DIP}" \
    --sport "${SPORT}" \
    --dport "${DPORT}" \
    --save "${SAVE_PATH}" \
    --pkts-per-file "${CHUNKS_PER_FILE}" \
    2>> "${LOG_FILE}" &
fi


# ===== User Configurable Parameters for NIC1 =====
DEV_ID1=1
RECV_WR1=8192
IO_BATCH1=10000
IO_CHUNKS1=512
IO_CORE1=14                           # IO thread core for NIC1
IO_BUF_MB1=64                         # IO buffer size in MB for setvbuf
SMAC1="02:a2:02:00:02:fb"             # TODO: 替换为第二路实际 SMAC
DMAC1="10:70:fd:1e:32:c7"             # TODO: 替换为第二路实际 DMAC
SIP1="10.17.16.61"                    # 源 IP（发送端）
DIP1="10.17.16.12"                    # 第二路目标 IP（你提供的 IP）
SPORT1=60001
DPORT1=17200
SAVE_PATH1="/home/carrylab/casper_env__47dr/400GbE_Demo/rfsoc_data/data1_000.bin"
CHUNKS_PER_FILE1=2500000         # number of IO chunks per file before rotation
LOG_FILE1="ibv-info-1.log"

TASKSET_PREFIX1="taskset -c 8-13"

# ===== Run RecvDemo for NIC1 =====
if [ "${RUN_NIC1}" -eq 1 ]; then
  echo "Starting RecvDemo for NIC1 (mode=${MODE})..."
  $TASKSET_PREFIX1 sudo RecvDemo -d "${DEV_ID1}" \
    --recv-wr "${RECV_WR1}" \
    --io-batch "${IO_BATCH1}" \
    --io-chunks "${IO_CHUNKS1}" \
    --io-core "${IO_CORE1}" \
    --io-buf-mb "${IO_BUF_MB1}" \
    --smac "${SMAC1}" \
    --dmac "${DMAC1}" \
    --sip "${SIP1}" \
    --dip "${DIP1}" \
    --sport "${SPORT1}" \
    --dport "${DPORT1}" \
    --save "${SAVE_PATH1}" \
    --pkts-per-file "${CHUNKS_PER_FILE1}" \
    2>> "${LOG_FILE1}" &
fi

wait
