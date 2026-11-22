#!/bin/bash
# Post-boot first-frame sequence for the H9 FFW on Android.
# Run AFTER the boot script has staged the firmware and the CISP handshake
# ("CISP channel enumeration: count=3") has appeared in dmesg.
#
# Usage: isp-first-frame.sh [wait|init|buffers|start|watch|snap <dir>]
set -u
ADB=${ADB:-adb}
CMDHEX=/sys/kernel/debug/hx-isp/cmdhex
SMB=/sys/kernel/debug/hx-isp/smb
H2T=/sys/kernel/debug/hx-isp/h2t
FW=/data/local/tmp/h9isp/adc-hephaestus-ng10.bin
TOOLS=$(cd "$(dirname "$0")" && pwd)

send() { $ADB shell "printf '$1' > $CMDHEX" || echo "send failed: $1" >&2; sleep 1; }

# little-endian byte string for a 32-bit value, as cmdhex expects
le32() { local v=$1; printf '%02x%02x%02x%02x' $((v & 255)) $(((v >> 8) & 255)) $(((v >> 16) & 255)) $(((v >> 24) & 255)); }

wait_root() { $ADB wait-for-device; $ADB root >/dev/null 2>&1; sleep 1; $ADB wait-for-device; }

cmd_wait() { # wait for fresh CISP enumeration after the current boot
  wait_root
  for i in $(seq 1 90); do
    if $ADB shell "dmesg | grep -q 'CISP channel enumeration: count=3'" | grep -q .; then
      echo "handshake line present"; $ADB shell "dmesg | grep 'CISP channel enumeration' | tail -1"; return 0
    fi
    sleep 2
  done
  echo "no handshake yet" >&2; return 1
}

cmd_init() {
  wait_root
  echo "== RPC enable =="
  send "0x13 00000000"
  echo "== iOS captured init replay =="
  "$TOOLS/ios-replay.sh" || return 1
  echo "== explicit mode 3 select (2048x1152) =="
  send "0x107 0000000003000000"
  echo "== dimensions =="
  send "0x105 0000000003000000"
}

cmd_setfile() { # setfile <blob> [chan] [offset-in-buffer]
  local blob=${1:?blob path}
  local chan=${2:-0}
  local off=${3:-0x1000}
  wait_root
  local sz line nfw fwpa idx
  sz=$(stat -f%z "$blob" 2>/dev/null || stat -c%s "$blob")
  # pick the largest FW-requested shared buffer the debug window can reach
  # (driver keeps only the first 32: shm_va[32], window idx = N-1)
  line=$($ADB shell "dmesg | grep -oE 'shm\[[0-9]+\]: [0-9]+ bytes tag [^ ]+ -> fw PA 0x[0-9a-f]+' | tail -60" \
         | awk '{n=$1; sub(/shm\[/,"",n); sub(/\]/,"",n); if (n+0 <= 32) print}' \
         | sort -t' ' -k2 -n | tail -1)
  [ -n "$line" ] || { echo "no shm buffers in dmesg" >&2; return 1; }
  nfw=$(echo "$line" | sed -E 's/shm\[([0-9]+)\].*/\1/')
  fwpa=$(echo "$line" | sed -E 's/.*fw PA (0x[0-9a-f]+).*/\1/')
  idx=$((nfw - 1))
  local pos=$((0x06000000 + (idx << 24) + off))
  local fwaddr=$((fwpa + off))
  echo "shm[$nfw] ($line) -> window idx $idx, writing $sz bytes at +$off (fw 0x$(printf %x $fwaddr))"
  $ADB shell "dd of=/dev/hx-isp-fw bs=1 seek=$pos conv=notrunc 2>/dev/null" < "$blob" || return 1
  echo "send 0x111 chan=$chan addr=0x$(printf %x $fwaddr) size=$sz"
  send "0x111 00000000$(le32 $fwaddr)$(le32 $sz)"
}

send_blob() { # send a captured iOS wire-command blob: opcode at +4, payload at +8
  local blob=$1 op payload
  op=$(python3 -c "import struct,sys;d=open(sys.argv[1],'rb').read();print('0x%03x'%struct.unpack_from('<I',d,4)[0])" "$blob")
  payload=$(xxd -p -s 8 "$blob" | tr -d '\n')
  echo "send_blob $blob -> $op (${#payload} hex chars)"
  send "$op $payload"
}

cmd_matchtest() { # k40: iOS order — setfile load BEFORE any config select
  wait_root
  local blob=${1:-/tmp/container-ch0-full.bin} i
  echo "== k40.1: 0x111 full container with NO prior 0x107 =="
  cmd_setfile "$blob" 0 || return 1
  sleep 10
  for i in $(seq 1 5); do
    $ADB shell "dmesg | grep -E 'Matched|No sensor|Invalid Actuator|NVM|ERR:' | tail -3"
    sleep 2
  done
  echo "== health check =="
  send "0x105 0000000003000000"
  echo "== k40.2: select mode 3, then 0x111 again =="
  send "0x107 0000000003000000"
  cmd_setfile "$blob" 0
  sleep 10
  $ADB shell "dmesg | grep -E 'Matched|No sensor|Invalid Actuator|NVM|ERR:' | tail -3"
  echo "== k40.3: buffers + CH_START (proven k39 recipe) =="
  cmd_buffers
  cmd_start
  echo "== k40.4: 0b01 preview config as probe trigger, sensor in standby =="
  send_blob /tmp/v11-077-0b01.bin
  for i in $(seq 1 10); do
    $ADB shell "dmesg | grep -E 'Matched|No sensor|Invalid Actuator|NVM|LinkTraining|TERMINAL|ERR:' | tail -3"
    sleep 2
  done
}

cmd_detect() { # trigger the FW's sensor detection while the sensor is in standby
  wait_root
  echo "== trigger detection via FW I2C chip-ID read (expect -110; probe runs) =="
  send "0x10b 000000001000000000000000020000000000000002000000"
  echo "== waiting for probe output =="
  local i
  for i in $(seq 1 12); do
    $ADB shell "dmesg | grep -E 'TERMINAL|Matched|IMX314|No sensor|ERR' | tail -2"
    sleep 2
  done
  echo "== sensor registers (0x0342 mode, 0x0100 streaming) =="
  send "0x10b 000000001000000042030000020000000000000002000000"
  send "0x10b 000000001000000000010000020000000000000002000000"
  $ADB shell "dmesg | grep 'cmdhex 0x10b' | tail -2"
}

cmd_buffers() {
  wait_root
  echo "== pool descriptors (mode 3) =="
  send "0x116 0000000040000000"
  echo "== submit two RAW16 buffers, pool 3 =="
  $ADB shell "echo '0x1b40000 0x480000 0x3' > $H2T"
  $ADB shell "echo '0x1fc0000 0x480000 0x3' > $H2T"
  echo "== raw buffer count =="
  send "0x14c 0000000040000000"
}

cmd_start() {
  wait_root
  echo "== CH_START =="
  send "0x100 00000000"
  echo "== raw frame process start =="
  send "0x109 00000000"
  echo "== status =="
  send "0x105 0000000003000000"
}

cmd_smb() { # smb: read IMX314 streaming register via Linux
  wait_root
  $ADB shell "echo 'r 2 0x10 0x0100 2 1' > $SMB"
  sleep 1
  $ADB shell "dmesg | grep 'smb read' | tail -2"
}

cmd_watch() {
  wait_root
  for i in $(seq 1 20); do
    $ADB shell "dmesg | grep -E 'BUF_T2H|Sending out|IMX314|No sensor' | tail -3"
    sleep 2
  done
}

cmd_snap() {
  local out=${1:-/tmp/ispframes/snap}
  mkdir -p "$out"
  echo "snapshot -> $out"
  $ADB exec-out dd if=/dev/hx-isp-fw bs=1048576 skip=6 count=10 2>/dev/null > "$out/heaphi.bin"
  $ADB exec-out dd if=/dev/hx-isp-fw bs=4096 skip=8192 count=24 2>/dev/null > "$out/ipc.bin"
  $ADB shell 'dmesg | grep -E "cmdhex|TERMINAL|T2H" | tail -20' > "$out/dmesg-tail.txt"
  ls -l "$out"
}

case "${1:-}" in
  wait) cmd_wait ;;
  matchtest) shift; cmd_matchtest "$@" ;;
  setfile) shift; cmd_setfile "$@" ;;
  detect) cmd_detect ;;
  init) cmd_init ;;
  buffers) cmd_buffers ;;
  start) cmd_start ;;
  watch) cmd_watch ;;
  smb) cmd_smb ;;
  snap) shift; cmd_snap "${1:-/tmp/ispframes/snap}" ;;
  *) echo "usage: $0 {wait|init|setfile <blob> [chan]|detect|buffers|start|watch|smb|snap <dir>}" >&2; exit 2 ;;
esac
