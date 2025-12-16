#!/usr/bin/env bash
set -euo pipefail

# ===== User Configurable Parameters for NIC0 =====
DEV_ID=0
RECV_WR=8192                         # CQ/WR depth
IO_BATCH=10000                       # packets per IO batch for writer thread
IO_CHUNKS=512                         # number of IO chunks (writer buffers)
IO_CORE=6                            # CPU core for IO thread of NIC0 (-1 means no pin)
SMAC="02:a2:02:00:02:fa"
DMAC="10:70:fd:1e:32:c6"
SIP="10.17.16.60"
DIP="10.17.16.11"
SPORT=60000
DPORT=17200
SAVE_PATH="/ob_data/data0_000.bin"    # file prefix; will rotate: packets_0000.bin, packets_0001.bin, ...
PKTS_PER_FILE=2500000            # packets per file before rotation
LOG_FILE="ibv-info.log"

# Optional CPU pinning for main RecvDemo
# For 16 cores (0-15), we建议:
#   - NIC0: main threads on cores 0-5, IO thread on core 6
#   - NIC1: main threads on cores 8-13, IO thread on core 14
TASKSET_PREFIX0="taskset -c 0-5"

# ===== Run RecvDemo for NIC0 =====
$TASKSET_PREFIX0 sudo RecvDemo -d "${DEV_ID}" \
  --recv-wr "${RECV_WR}" \
  --io-batch "${IO_BATCH}" \
  --io-chunks "${IO_CHUNKS}" \
  --io-core "${IO_CORE}" \
  --smac "${SMAC}" \
  --dmac "${DMAC}" \
  --sip "${SIP}" \
  --dip "${DIP}" \
  --sport "${SPORT}" \
  --dport "${DPORT}" \
  --save "${SAVE_PATH}" \
  --pkts-per-file "${PKTS_PER_FILE}" \
  2>> "${LOG_FILE}" &


# ===== User Configurable Parameters for NIC1 =====
DEV_ID1=1
RECV_WR1=8192
IO_BATCH1=10000
IO_CHUNKS1=512
IO_CORE1=14                           # IO thread core for NIC1
SMAC1="02:a2:02:00:02:fb"             # TODO: 替换为第二路实际 SMAC
DMAC1="10:70:fd:1e:32:c7"             # TODO: 替换为第二路实际 DMAC
SIP1="10.17.16.61"                    # 源 IP（发送端）
DIP1="10.17.16.12"                    # 第二路目标 IP（你提供的 IP）
SPORT1=60000
DPORT1=17200
SAVE_PATH1="/ob_data/data1_000.bin"
LOG_FILE1="ibv-info-1.log"

TASKSET_PREFIX1="taskset -c 8-13"

# ===== Run RecvDemo for NIC1 =====
$TASKSET_PREFIX1 sudo RecvDemo -d "${DEV_ID1}" \
  --recv-wr "${RECV_WR1}" \
  --io-batch "${IO_BATCH1}" \
  --io-chunks "${IO_CHUNKS1}" \
  --io-core "${IO_CORE1}" \
  --smac "${SMAC1}" \
  --dmac "${DMAC1}" \
  --sip "${SIP1}" \
  --dip "${DIP1}" \
  --sport "${SPORT1}" \
  --dport "${DPORT1}" \
  --save "${SAVE_PATH1}" \
  --pkts-per-file "${PKTS_PER_FILE}" \
  2>> "${LOG_FILE1}" &

wait

