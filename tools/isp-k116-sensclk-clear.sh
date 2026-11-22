#!/bin/bash
# k116: k115 + one controlled intervention: the three iOS zero writes at
# ISP+0xC0214 / 0xC0234 / 0xC0254.
#
# AppleH9CamIn::EnableSensorRefClockForChannel (0x8644), verified from the
# shipped kext (sha256 4ac7bec7...21603):
#   - base: [self+0xd8], the ISP register window VA (same pointer ISP_Init
#     uses with +0xC0100 mailbox / +0x100000 MMU; start() reads the ISP ID
#     through it at +0xA0000).  Our window base is 0x205b00000.
#   - trigger: ISP ID version = *(u32*)(ISP+0xA0000) >> 16, >= 6.
#     Our live ID is 0x00060020 -> 6, so iOS performs the writes here.
#   - which register: the channel's *ref-clock index* ([chanobj+0x3c],
#     0..2) selects 0xC0214 + idx*0x20, so 0xC0214 / 0xC0234 / 0xC0254.
#     The write happens only on the first enable (refcount 0).
#   - width: a single 32-bit store of zero (`str wzr, [x8, x9]`).
#   - order: zero write -> clock-object enable (vtable+0x78) -> IOSleep(1),
#     all inside power_on_hardware, before EnableISPClocksAndPower and
#     ISP_Init.
# The three writes below are done once, before the early PMGR ref-clock
# write (our stand-in for the clock-object enable).  No ISP reads are added:
# Apple never reads these registers, and their read behaviour is unproven.
# Evaluation is from the firmware's own AUX result at sensor 0xB184 (the
# GOL status bytes / "training passed|failed" lines), not 0xB188.
#
# k115 note below (flow unchanged except the three writes).
#
# CAMERA-ISP-BRINGUP 11.1 flagged this and it was never booted: the PMGR
# ISP-ref-clock write in every script since k77 uses
#   new = (old & 0x7CFFFFC0) | 0x80000003
# which *clears* bits 25:24 (arg2) that iBoot leaves as 11 (old=0x83000004).
# The kernelcache decode has configISPRefClock as
#   new = (old & 0x7CFFFFC0) | srcSel[5:0] | (arg2[1:0] << 24) | 0x80000000.
# If arg2 is a divider/output-select field, our sensors have been running on
# the wrong MCLK since k77 - which would fit every symptom exactly: sensor
# I2C works, 0xb188 says ready, but the LPDP TX bit rate is wrong so the
# DSRX never answers AUX.
#
# This run writes 0x83000003 (srcSel=3, arg2=3) instead and logs the full
# readback + bit30 (clock lock) each poll.  Everything else is k114/k112.

set -u
cd "$(dirname "$0")/.." || exit 1
export PATH="/opt/homebrew/bin:$PATH"
mkdir -p /tmp/k116
exec >/tmp/k116/run.log 2>&1
echo "k116 sensclk-clear start $(date)"

if [ "${FORCE:-0}" = 1 ]; then echo "FORCE=1"; else
  # Robust wait: survives a wedged/half-dead adb (every probe is time-boxed)
  # and only starts on a real fresh Android boot (uptime + boot_completed).
  while true; do
    timeout 15 adb wait-for-device >/dev/null 2>&1 || true
    up=$(timeout 5 adb shell cat /proc/uptime 2>/dev/null | awk '{print int($1)}')
    bc=$(timeout 5 adb shell getprop sys.boot_completed 2>/dev/null | tr -d '\r')
    if [ -n "$up" ] && [ "$up" -lt 240 ] && [ "$bc" = "1" ]; then
      echo "fresh Android boot: uptime ${up}s, boot_completed=1"; break
    fi
    sleep 5
  done
fi
adb root >/dev/null 2>&1 || true
sleep 2
adb wait-for-device

PMGR=0x20e000000
rdpm() { adb shell "devmem $(( PMGR + $1 )) 4" </dev/null 2>/dev/null | tr -d '\r'; }
gate_show() {
  local tag=$1
  local vals=""
  for off in 0x84000 0x84008 0x84010 0x84018 0x84020 0x84028; do
    vals="$vals $(rdpm $off)"
  done
  echo "  gates[$tag]:$vals"
}
wrpm() { adb shell "devmem $(( PMGR + $1 )) 4 $2" </dev/null 2>/dev/null | tr -d '\r'; }

echo "== PMGR ref clock regs before =="
for off in 0x40200 0x40204 0x40208 0x4020c 0x40210 0x40214 0x40218 0x4021c; do
  printf "  +0x%05x = %s\n" "$off" "$(rdpm $off)"
done

ISP=0x205b00000
# 32-bit write only; the kext uses `str wzr` (no read of these registers).
wrsp() { adb shell "devmem $(( ISP + $1 )) 4 $2" </dev/null 2>/dev/null | tr -d '\r'; }

# The ISP register window is mapped and clocked from driver probe time (the
# driver reads ISP+0xA0000 there), so the interface is accessible now - before
# the firmware is loaded and before any ref-clock enable, matching the kext's
# power_on_hardware order.  One 32-bit zero store per channel register; no
# readback (Apple never reads them, and read side effects are unproven).
echo "== iOS step: 32-bit zero writes at ISP+0xC0214/0xC0234/0xC0254 =="
for off in 0xc0214 0xc0234 0xc0254; do
  wrsp $off 0x0
  echo "  ISP+0x${off} <- 0 (32-bit)"
done

echo "== EARLY ref clock (iOS ordering: before ISP_Init/FW boot), arg2=3 =="
for off in 0x40210 0x40214 0x40218; do
  v=$(rdpm $off); v=${v:-0x0}
  nv=$(python3 -c "v=int('$v',0); print('0x%08x'%((v & 0x7cffffc0) | 0x83000003))")
  wrpm $off $nv
  echo "  +0x$off old=$v -> $(rdpm $off)"
done

echo "== load firmware =="
tools/isp-fw-test.sh adc-hephaestus-ng10.bin | tail -3
echo "== wait for CISP enumeration =="
ok=0
for i in $(seq 1 160); do
  line=$(adb shell "dmesg | grep 'CISP channel enumeration' | tail -1" </dev/null 2>/dev/null)
  if echo "$line" | grep -q 'count='; then echo "handshake: $line"; ok=1; break; fi
  sleep 3
done
if [ "$ok" = 0 ]; then
  echo "no successful enumeration; last: $(adb shell "dmesg | grep 'CISP channel enumeration' | tail -1" </dev/null)"
fi
sleep 3

echo "== NO lane patch: firmware picks the path (0x5e396 untouched) =="
adb shell 'dd if=/dev/hx-isp-fw bs=1 skip=$((0x5e396)) count=4 2>/dev/null | od -An -tx1' </dev/null | sed 's/^/  /'

echo "== no cave/PHY/tail patches this run =="

echo "== replay captured iOS ch0 setfile stream =="
mkdir -p /tmp/k116/one
n=0
SKIP=""
for f in $(ls upstream/work/kernel/research/ios/captures/v11/v11-*-LOAD-setfile-*.bin | sort); do
  sz=$(stat -f%z "$f" 2>/dev/null || stat -c%s "$f")
  [ "$sz" -ge 8 ] || continue
  read seq op <<EOF2
$(python3 -c "import struct,sys;d=open(sys.argv[1],'rb').read();print('%d 0x%x'%(struct.unpack_from('<I',d,0)[0],struct.unpack_from('<I',d,4)[0]))" "$f")
EOF2
  [ "$seq" = "4294967295" ] && continue
  case " $SKIP " in *" $op "*) continue;; esac
  python3 - "$f" /tmp/k116/one/c.bin <<'PYEOF'
import sys,struct
d=open(sys.argv[1],'rb').read()
open(sys.argv[2],'wb').write(b'\0'*16+struct.pack('<I',1)+struct.pack('<I',len(d))+d)
PYEOF
  tools/isp-first-frame.sh setfile /tmp/k116/one/c.bin 0 >/dev/null 2>&1
  n=$((n+1))
  [ $((n % 30)) -eq 0 ] && echo "  [$n] sent"
done
echo "replay done: $n"
sleep 1

fwcmd() { adb shell "printf '$1' > /sys/kernel/debug/hx-isp/cmdhex" </dev/null; }
echo "== pre-start chain =="
for step in "0x51b 0000000009000000" "0x515 00000000" "0x115 0000000000000000" "0x107 0000000001000000" "0x11b 0000000007000000"; do
  fwcmd "$step"; sleep 0.6
done

echo "== sensor ref clock: srcSel=3 on 0x40210/14/18 =="
for off in 0x40210 0x40214 0x40218; do
  v=$(rdpm $off); v=${v:-0x0}
  nv=$(python3 -c "v=int('$v',0); print('0x%08x'%((v & 0x7cffffc0) | 0x83000003))")
  echo "  +0x$off old=$v new=$nv"
  wrpm $off $nv
  sleep 0.05
done
for round in 1 2 3 4 5 6 7 8; do
  line=""
  for off in 0x40210 0x40214 0x40218; do
    v=$(rdpm $off); line="$line +0x$off=$v"
  done
  echo "  poll $round:$line"
  # stop early when all three have bit30 set
  all=1
  for off in 0x40210 0x40214 0x40218; do
    v=$(rdpm $off)
    if (( (v & 0x40000000) == 0 )); then all=0; fi
  done
  [ "$all" = 1 ] && { echo "  bit30 set on all three"; break; }
  sleep 0.25
done

echo "== restore native SMB timing ch0-2 =="
adb shell "devmem 0x205b80018 4 0x08a20000; devmem 0x205b8001c 4 0x00000102; devmem 0x205b8002c 4 0x51006020; devmem 0x205b80030 4 0x51040020; devmem 0x205b80034 4 0x096004b0; devmem 0x205b80038 4 0x33332229; devmem 0x205b8003c 4 0x000927c0" </dev/null
adb shell "devmem 0x205b81018 4 0x08a20000; devmem 0x205b8101c 4 0x00000104; devmem 0x205b8102c 4 0x46336020; devmem 0x205b81030 4 0x46340020; devmem 0x205b81034 4 0x096004b0; devmem 0x205b81038 4 0x43334209; devmem 0x205b8103c 4 0x000927c0" </dev/null
adb shell "devmem 0x205b82018 4 0x08a20000; devmem 0x205b8201c 4 0x00000104; devmem 0x205b8202c 4 0x46336020; devmem 0x205b82030 4 0x46340020; devmem 0x205b82034 4 0x096004b0; devmem 0x205b82038 4 0x43333209; devmem 0x205b8203c 4 0x000927c0" </dev/null

echo "== LPDP PHY page before CH_START (safe range) =="
timeout 8 adb shell "devmem 0x205E48000 4; devmem 0x205E48004 4; devmem 0x205E48008 4; devmem 0x205E4800c 4; devmem 0x205E48010 4; devmem 0x205E48014 4; devmem 0x205E48018 4; devmem 0x205E4801c 4" </dev/null 2>&1 | tr -d '\r' | sed 's/^/  /'
# PA 0x205e46184 (LPDP status offset 0x6184) is NOT AP-readable: it wedged
# the kernel on 2026-11-21.  Only PA 0x205e48000..0x1c is proven safe.

echo "== PMGR gates before CH_START =="
gate_show before
changed=0
for off in 0x84000 0x84008 0x84010 0x84018 0x84020; do
  v=$(rdpm $off); v=${v:-0x0}
  if [ "$(( v ))" != "$(( 0x100003ff ))" ]; then changed=1; fi
done
v=$(rdpm 0x84028); v=${v:-0x0}
[ "$(( v ))" != "$(( 0x100002ff ))" ] && changed=1
if [ "$changed" = 1 ]; then
  echo "  gates changed by FW -> re-powering to driver values"
  for off in 0x84000 0x84008 0x84010 0x84018 0x84020; do
    wrpm $off 0x100003ff
  done
  wrpm 0x84028 0x100002ff
  gate_show after-repower
else
  echo "  gates still at driver values"
fi
echo "== liveness check before CH_START (0x105) =="
fwcmd "0x105 0000000003000000"; sleep 2
adb shell "dmesg | grep 'cmdhex 0x105' | tail -1" </dev/null | tr -d '\r' | sed 's/^/  /'

echo "== CH_START + read-only SMB sampling =="
fwcmd "0x100 00000000"
for i in $(seq 1 40); do
  tl=$(adb shell "dd if=/dev/hx-isp-fw bs=4 skip=$((0x01080000/4)) count=8 2>/dev/null | od -An -tx4 -v | tr '\n' ' '" </dev/null)
  if [ $(( i % 5 )) -eq 0 ]; then
    g0=$(rdpm 0x84000); g4=$(rdpm 0x84020); g5=$(rdpm 0x84028)
    echo "  t+$i: $tl  gates 0x84000=$g0 0x84020=$g4 0x84028=$g5"
  else
    echo "  t+$i: $tl"
  fi
  sleep 0.25
done
echo "== PMGR ref clock after CH_START =="
for off in 0x40210 0x40214 0x40218; do
  printf "  +0x%05x = %s\n" "$off" "$(rdpm $off)"
done

echo "== GOL =="
adb exec-out dd if=/dev/hx-isp-fw bs=4096 skip=$((0x06000000/4096)) count=16 2>/dev/null > /tmp/k116/gol.bin
python3 - <<'PY'
import re
d=open('/tmp/k116/gol.bin','rb').read().decode('latin1')
lines=[l.strip() for l in d.replace('\x00','').replace('\r','').split('\n') if l.strip()]
print("gol lines:",len(lines))
keys=re.compile(r'(LinkTraining|LPDP|dpcd|DPCD|timed out|streamassign|passed|failed|0x1c0|0x2c0|b188|aux)',re.I)
sel=[l for l in lines if keys.search(l)]
for l in sel[-40:]: print(l[:170])
print("-- unfiltered tail --")
for l in lines[-14:]: print("  ", l[:170])
PY
echo "== health 0x105 =="
adb shell "printf '0x105 0000000003000000' > /sys/kernel/debug/hx-isp/cmdhex" </dev/null
sleep 2
adb shell "dmesg | grep 'cmdhex 0x105' | tail -1" </dev/null
echo "== POST-RUN LPDP views (risky; block base 0x70e40000) =="
# status regs at PA 0x205e46184 are not AP-readable (wedged 2026-11-21)
echo "  PHY page 0x205e48000:"
timeout 8 adb shell "devmem 0x205E48000 4; devmem 0x205E48004 4; devmem 0x205E48018 4; devmem 0x205E4801c 4" </dev/null 2>&1 | tr -d '\r' | sed 's/^/    /'
# No post-run reads of the ISP+0xC02xx registers: Apple never reads them and
# their read side effects are unproven.  Success is judged from the GOL's AUX
# result lines (sensor 0xB184 status) and the training pass/fail line above.
echo "== done $(date) (fwpatch fd still held ~10 min) =="
