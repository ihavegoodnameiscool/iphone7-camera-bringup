#!/bin/bash
# k117: k116 + one controlled hardware variable: Apple's verified sensor
# reference-clock configuration, source 1 / divider 0x16 (22), instead of the
# previous source 3 / divider 3.
#
# Evidence (iOS 15.5 kernelcache H9 build, 7.4.0, iphoneos15.5.internal):
#   - D101AP isp node sensor-type = 0x90; H9 selects its static per-sensor
#     channel table entry 0 at kernelcache VA 0x6f78938.
#   - Entry 0, channel 0 (rear IMX303): clock-selection field +0x2c = 0.
#   - function-conf_isp_ref0_clk_freq payload byte[0] = 0x56:
#       srcSel = 0x56 >> 6 = 1, divider = 0x56 & 0x3f = 0x16 (22).
#   - ApplePMGRFunctionISPRefClock::callFunction applies that byte via
#     ApplePMGR::configISPRefClock(index, srcSel, divider):
#       new = (old & 0x7CFFFFC0) | ((srcSel & 3) << 24)
#             | (divider & 0x3f) | 0x80000000
#     With the observed pre-state 0x83000004 this yields 0x81000016 on
#     PMGR 0x40210 / 0x40214 / 0x40218.
#   - ApplePMGR::waitReg32 waits for bit 30 to be CLEAR (expected 0), up to
#     0x2EE00 absolute-time ticks.  Bit 30 is NOT a sensor PLL-lock bit.
#
# Flow is k116 unchanged: the three ISP+0xC0214/234/254 zero writes and their
# ordering, the existing settle delays, firmware image/patches, iOS
# setfile replay, SMB timing restore, pre-start chain, CH_START, and GOL
# capture are all unchanged.  The only hardware variable changed here is the
# PMGR ref-clock source/divider written by the two ref-clock steps.
#
# Safety: a host-side lock prevents a second k117; the script refuses to start
# if any other k-series experiment is alive.  No new ISP MMIO reads are
# introduced.  Success is judged from the firmware's own AUX result at sensor
# 0xB184 and a "LPDP full link training passed!" line, not from an error-count
# change.

set -u
cd "$(dirname "$0")/.." || exit 1
export PATH="/opt/homebrew/bin:$PATH"
mkdir -p /tmp/k117
FW=work/kernel/research/ios/h9isp/adc-hephaestus-ng10.bin
[ -f "$FW" ] || { echo "FATAL: missing firmware image $FW" >&2; exit 1; }
echo "firmware image: $FW sha256=$(shasum -a 256 "$FW" 2>/dev/null | awk '{print $1}') size=$(stat -f%z "$FW" 2>/dev/null || stat -c%s "$FW" 2>/dev/null)"

# Host-side single-instance / no-race guard.  This runs before any adb call.
LOCK=/tmp/isp-k117.lock
if ! /usr/bin/shlock -f "$LOCK" -p $$; then
  echo "k117 is already running (lock $LOCK, pid $(cat "$LOCK" 2>/dev/null)); refusing to start" >&2
  exit 1
fi
cleanup() { rm -f "$LOCK"; }
trap cleanup EXIT
trap 'exit 130' INT TERM
# Exclude this script and its launcher (a bash -c wrapper's command line also
# contains the script path).
others=$(pgrep -f 'bash .*isp-k[0-9][0-9][0-9]-' | grep -v -e "^$$\$" -e "^$PPID\$" || true)
if [ -n "$others" ]; then
  echo "another k-series experiment is running (pids: $others); refusing to start k117" >&2
  exit 1
fi

exec >/tmp/k117/run.log 2>&1
echo "k117 apple-refclk start $(date)"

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
# Apple's verified entry-0 ref-clock fields (kernelcache H9, sensor-type 0x90).
SRCSEL=1
DIVIDER=0x16
ref_fields() { [ -n "${1:-}" ] || { echo "read-failed"; return; }; python3 -c "v=int('$1',0); print('hex=0x%08x srcSel=%d divider=%d bit31=%d bit30=%d'%(v,((v>>24)&3),(v&0x3f),((v>>31)&1),((v>>30)&1)))" 2>/dev/null || echo "decode-failed"; }
ref_ok() { [ -n "${1:-}" ] || return 1; python3 -c "import sys; v=int(sys.argv[1],0); raise SystemExit(0 if (((v>>24)&3)==$SRCSEL and (v&0x3f)==$DIVIDER and ((v>>31)&1)==1) else 1)" "$1" 2>/dev/null; }
bit30_state() { [ -n "${1:-}" ] || { echo unknown; return; }; python3 -c "import sys; v=int(sys.argv[1],0); print('set' if (v & 0x40000000) else 'clear')" "$1" 2>/dev/null || echo unknown; }
pmgr_ok() { [ -n "${1:-}" ] || return 1; python3 -c "import sys; int(sys.argv[1],0)" "$1" 2>/dev/null; }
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
  v=$(rdpm $off)
  case "$off" in
    0x40210|0x40214|0x40218) printf "  +0x%05x = %s [%s]\n" "$off" "$v" "$(ref_fields "$v")";;
    *) printf "  +0x%05x = %s\n" "$off" "$v";;
  esac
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

echo "== EARLY ref clock: Apple entry0 srcSel=$SRCSEL divider=$DIVIDER (before ISP_Init/FW boot) =="
for off in 0x40210 0x40214 0x40218; do
  v=$(rdpm $off)
  if ! pmgr_ok "$v"; then
    echo "FATAL: PMGR +$off read failed ('$v'); refusing blind RMW" >&2; exit 1
  fi
  nv=$(python3 -c "v=int('$v',0); print('0x%08x'%((v & 0x7cffffc0) | (($SRCSEL & 3) << 24) | ($DIVIDER & 0x3f) | 0x80000000))")
  wrpm $off $nv
  rb=$(rdpm $off)
  ref_ok "$rb" && acc=ACCEPTED || acc=NOT-ACCEPTED
  echo "  +$off old=$v [$(ref_fields "$v")] -> $rb [intended $nv: $(ref_fields "$nv")] $acc"
  if [ "$acc" != ACCEPTED ]; then
    echo "FATAL: PMGR +$off not accepted (readback $rb); aborting before firmware load" >&2
    exit 1
  fi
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
mkdir -p /tmp/k117/one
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
  python3 - "$f" /tmp/k117/one/c.bin <<'PYEOF'
import sys,struct
d=open(sys.argv[1],'rb').read()
open(sys.argv[2],'wb').write(b'\0'*16+struct.pack('<I',1)+struct.pack('<I',len(d))+d)
PYEOF
  tools/isp-first-frame.sh setfile /tmp/k117/one/c.bin 0 >/dev/null 2>&1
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

echo "== sensor ref clock: Apple entry0 srcSel=$SRCSEL divider=$DIVIDER on 0x40210/14/18 =="
for off in 0x40210 0x40214 0x40218; do
  v=$(rdpm $off)
  if ! pmgr_ok "$v"; then
    echo "FATAL: PMGR +$off read failed ('$v'); refusing blind RMW" >&2; exit 1
  fi
  nv=$(python3 -c "v=int('$v',0); print('0x%08x'%((v & 0x7cffffc0) | (($SRCSEL & 3) << 24) | ($DIVIDER & 0x3f) | 0x80000000))")
  echo "  +$off old=$v [$(ref_fields "$v")] new=$nv [$(ref_fields "$nv")]"
  wrpm $off $nv
  sleep 0.05
done
clearcount=0
for round in 1 2 3 4 5 6 7 8; do
  line=""
  for off in 0x40210 0x40214 0x40218; do
    v=$(rdpm $off); line="$line +$off=$v"
  done
  echo "  poll $round:$line"
  # ApplePMGR::waitReg32(mask=0x40000000, expected=0): bit30 must be CLEAR.
  # Keep k116's eight rounds and 0.25 s cadence; this is observation only.
  all=1; unread=0
  for off in 0x40210 0x40214 0x40218; do
    v=$(rdpm $off); st=$(bit30_state "$v")
    case "$st" in
      clear) ;;
      set) all=0;;
      *) all=0; unread=1;;
    esac
  done
  [ "$all" = 1 ] && clearcount=$((clearcount+1))
  [ "$unread" = 1 ] && echo "  poll $round: unreadable register(s); not counted as clear"
  sleep 0.25
done
echo "  bit30 clear on all three in $clearcount/8 rounds (Apple waitReg32 expects 0; not a PLL lock)"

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
  v=$(rdpm $off)
  ref_ok "$v" && acc=ACCEPTED || acc=NOT-ACCEPTED
  printf "  +0x%05x = %s [%s] %s\n" "$off" "$v" "$(ref_fields "$v")" "$acc"
done

echo "== GOL =="
adb exec-out dd if=/dev/hx-isp-fw bs=4096 skip=$((0x06000000/4096)) count=16 2>/dev/null > /tmp/k117/gol.bin
python3 - <<'PY'
import re, collections
d=open('/tmp/k117/gol.bin','rb').read().decode('latin1')
d=d.replace('\x00','').replace('\r','')
lines=[l.strip() for l in d.split('\n') if l.strip()]
print("gol lines:",len(lines))

aux=re.compile(r'LPDPAuxRead2:\s*0x([0-9a-fA-F]+)\s+failed,\s*status \(0x6184-0x6186\)\s*---\s*0x([0-9a-fA-F]{2}),\s*0x([0-9a-fA-F]{2}),\s*0x([0-9a-fA-F]{2})')
ms=aux.findall(d)
print("LPDPAuxRead2 entries:",len(ms))
first=collections.Counter(m[1].lower() for m in ms)
print("  first-status distribution:",dict(sorted(first.items())))
addrs=collections.Counter(m[0].lower() for m in ms)
print("  AUX address distribution:",dict(sorted(addrs.items())))
full=collections.Counter(tuple(x.lower() for x in m[1:4]) for m in ms)
print("  full status tuples:",dict(sorted(full.items())))
firstline={}
for m in aux.finditer(d):
    k=tuple(x.lower() for x in m.groups()[1:4])
    firstline.setdefault(k,m.group(0))
print("  first line per status tuple:")
for k in sorted(firstline):
    print("   ",k,"->",firstline[k][:200])

nr=re.findall(r'LPDP:AUX channel is not ready for aux (read|write)!',d)
print("AUX not-ready: total=%d read=%d write=%d"%(len(nr),nr.count('read'),nr.count('write')))

for pat,label in ((r'LPDP full link training passed![^\n]*','passed'),
                  (r'LPDP full link training had failed:[^\n]*','failed'),
                  (r'LPDP full link training error:[^\n]*','error')):
    hits=re.findall(pat,d)
    print("training %s lines: %d"%(label,len(hits)))
    for h in hits[:3]: print("   ",h[:200])

for pat,label in ((r'CLPDP:LinkTraining[^\n]*','LinkTraining'),
                  (r'CH = 0 CMD = 0x051b[^\n]*','LPDP tuning command'),
                  (r'CISP channel enumeration[^\n]*','CISP enumeration')):
    hits=re.findall(pat,d)
    print("%s lines: %d"%(label,len(hits)))
    for h in hits[:3]: print("   ",h[:200])

succ=[m for m in ms if m[1].lower() in ('01','1')]
if succ:
    m=succ[0]
    print("first LPDPAuxRead2 with status byte 0x01: 0x%s status=(0x%s,0x%s,0x%s)"%m)
else:
    print("first LPDPAuxRead2 with status byte 0x01: none")
passed=re.search(r'LPDP full link training passed!:[^\n]*',d)
print("first training-passed line:", passed.group(0)[:200] if passed else "none")

other=[m for m in ms if m[1].lower() not in ('00','01','1','02')]
print("first non-0x00/0x01/0x02 status entries:")
for m in other[:5]:
    print("   0x%s status=0x%s,0x%s,0x%s"%m)

keys=re.compile(r'(LinkTraining|LPDP|dpcd|DPCD|timed out|streamassign|passed|failed|0x1c0|0x2c0|b188|aux)',re.I)
sel=[l for l in lines if keys.search(l)]
print("-- filtered tail --")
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
