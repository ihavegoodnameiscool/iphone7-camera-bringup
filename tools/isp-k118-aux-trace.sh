#!/bin/bash
# k118: controlled hardware run for the corrected AUX provenance trace.
#
# This runner is a k117 hardware-configuration clone.  It preserves:
#   - Apple reference clock 0x81000016 (srcSel=1, divider=0x16) at the same
#     early/later points, the three ISP+0xC0214/234/254 zero writes and their
#     ordering, the existing settle delays, the full 164-file iOS ch0 setfile
#     replay, native SMB timing restore, the safe LPDP PHY page reads, PMGR
#     gate checks, the 0x105 liveness check, CH_START, and the read-only SMB
#     timeline sampling.
#   - The host-side single-run lock, generic k-series race guard, fresh-Android
#     boot wait, time-boxed probes, and post-run health checks.
#
# The only hardware-side change is the firmware image: the corrected k118
# image tools/k118/adc-hephaestus-ng10-k118.bin (SHA-256 ce4a0814...).
# No sentinel-prefill, new AUX/SMB/MMIO transaction, speculative register read,
# APFS/iOS access, or additional firmware modification is introduced.
#
# Execution is gated: without K118_GO=1 this script performs local hash checks
# and exits without touching adb or the phone.  Run only after an explicit
# "GO RUN K118" from the maintainer:
#
#   K118_GO=1 tools/isp-k118-aux-trace.sh
#
# The patched image and original firmware are verified read-only before any
# adb call.  The k117 script is verified unchanged.  One run only; no k119.

set -u
cd "$(dirname "$0")/.." || exit 1
export PATH="/opt/homebrew/bin:$PATH"
mkdir -p /tmp/k118
K118_FW=tools/k118/adc-hephaestus-ng10-k118.bin
ORIG_FW=upstream/work/kernel/research/ios/h9isp/adc-hephaestus-ng10.bin
K117_SCRIPT=tools/isp-k117-apple-refclk.sh
K118_SHA=ce4a081484183a9b961f772c5b566b8cb680e22fdbf351805c9be598a446ef46
ORIG_SHA=7ca29e6d519c888901439cc6aa537f3ac094654a85e75cdc2fd42e9423d4df62
K117_SHA=49bb80c897d4501f8edbd691443e32c6cff683cff71f52226e06c9d43d252ffa
LOCAL_SIZE=$(stat -f%z "$K118_FW" 2>/dev/null || stat -c%s "$K118_FW" 2>/dev/null || echo 0)

PF=/tmp/k118/preflight.txt
mkdir -p /tmp/k118
: > "$PF"
pf() { echo "$*" | tee -a "$PF"; }
sha_of() { shasum -a 256 "$1" 2>/dev/null | awk '{print $1}'; }

pf "k118 preflight $(date)"
for f in "$K118_FW" "$ORIG_FW" "$K117_SCRIPT"; do
  [ -f "$f" ] || { pf "FATAL: missing $f"; echo "FATAL: missing $f" >&2; exit 1; }
done
[ -f tools/isp-first-frame.sh ] || { pf "FATAL: missing tools/isp-first-frame.sh"; exit 1; }
[ "$LOCAL_SIZE" = "4575240" ] || { pf "FATAL: k118 image size $LOCAL_SIZE, expected 4575240"; exit 1; }
for f in "$K118_FW" "$ORIG_FW" "$K117_SCRIPT"; do
  pf "  $f sha256=$(sha_of "$f") size=$(stat -f%z "$f" 2>/dev/null || stat -c%s "$f" 2>/dev/null)"
done
[ "$(sha_of "$K118_FW")" = "$K118_SHA" ] || { pf "FATAL: k118 image SHA mismatch"; echo "FATAL: k118 image SHA mismatch" >&2; exit 1; }
[ "$(sha_of "$ORIG_FW")" = "$ORIG_SHA" ] || { pf "FATAL: original image SHA mismatch"; echo "FATAL: original image SHA mismatch" >&2; exit 1; }
[ "$(sha_of "$K117_SCRIPT")" = "$K117_SHA" ] || { pf "FATAL: k117 script SHA mismatch"; echo "FATAL: k117 script SHA mismatch" >&2; exit 1; }
python3 - "$K118_FW" <<'PYEOF'
import sys
p=sys.argv[1]
d=open(p,'rb').read()
assert len(d)==0x45D008, 'size'
assert d[0x1CEE80:0x1CEEA7] == b'K118AUX %08x %08x %08x %08x %08x %08x\n\0', 'format'
assert d[0x5E370:0x5E372] == bytes.fromhex('96b0'), 'frame'
print('patched image sanity: size, format, frame hook OK')
PYEOF
[ $? -eq 0 ] || { pf "FATAL: k118 image sanity check failed"; exit 1; }
SETFILES=$(ls upstream/work/kernel/research/ios/captures/v11/v11-*-LOAD-setfile-*.bin 2>/dev/null | wc -l | tr -d ' ')
pf "  setfile captures: $SETFILES"
[ "$SETFILES" -ge 1 ] || { pf "FATAL: no v11 setfile captures found"; exit 1; }
pf "  k117 script unchanged: $K117_SHA"
pf "  corrected image: $K118_SHA"
pf "  original image: $ORIG_SHA"
pf "PREFLIGHT OK (offline; no adb performed)"

if [ "${K118_GO:-0}" != 1 ]; then
  echo "READINESS ONLY: local hashes and image checks passed; no adb/phone action performed."
  echo "To execute after explicit 'GO RUN K118': K118_GO=1 tools/isp-k118-aux-trace.sh"
  exit 0
fi
echo "K118_GO=1: proceeding to controlled hardware run"


# Host-side single-instance / no-race guard.  This runs before any adb call.
LOCK=/tmp/isp-k118.lock
if ! /usr/bin/shlock -f "$LOCK" -p $$; then
  echo "k118 is already running (lock $LOCK, pid $(cat "$LOCK" 2>/dev/null)); refusing to start" >&2
  exit 1
fi
cleanup() { rm -f "$LOCK"; }
trap cleanup EXIT
trap 'exit 130' INT TERM
# Exclude this script and its launcher (a bash -c wrapper's command line also
# contains the script path).
others=$(pgrep -f 'bash .*isp-k[0-9][0-9][0-9]-' | grep -v -e "^$$\$" -e "^$PPID\$" || true)
if [ -n "$others" ]; then
  echo "another k-series experiment is running (pids: $others); refusing to start k118" >&2
  exit 1
fi

exec >/tmp/k118/run.log 2>&1
echo "k118 aux-trace start $(date)"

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
ndev=$(adb devices 2>/dev/null | awk 'NR>1 && $2=="device"{n++} END{print n+0}')
[ "$ndev" = "1" ] || { echo "FATAL: expected exactly one adb device, found $ndev; refusing to run" >&2; exit 1; }
echo "adb device count: 1"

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

echo "== load patched k118 firmware (only hardware-image change) =="
FW_BASE=$(basename "$K118_FW")
adb shell 'mkdir -p /data/local/tmp/h9isp' || { echo "FATAL: remote mkdir failed" >&2; exit 1; }
adb push "$K118_FW" "/data/local/tmp/h9isp/$FW_BASE" || { echo "FATAL: adb push failed" >&2; exit 1; }
adb shell "sync; ls -la /data/local/tmp/h9isp/$FW_BASE"
adb shell 'ls -la /dev/hx-isp-fw || echo "ERROR: /dev/hx-isp-fw missing"'
adb shell 'getenforce' 2>/dev/null
remote_size=$(adb shell "wc -c < /data/local/tmp/h9isp/$FW_BASE" </dev/null 2>/dev/null | tr -d '\r ')
echo "remote image size: ${remote_size:-unknown} (local $LOCAL_SIZE)"
[ "$remote_size" = "$LOCAL_SIZE" ] || { echo "FATAL: remote image size mismatch; refusing to trigger" >&2; exit 1; }
adb shell dmesg -w > /tmp/k118/fw-dmesg.log 2>&1 &
cap=$!
sleep 1
echo "triggering $FW_BASE"
adb shell "cat /data/local/tmp/h9isp/$FW_BASE > /dev/hx-isp-fw"
rc=$?
sleep 2
kill "$cap" 2>/dev/null
wait "$cap" 2>/dev/null
echo "trigger exit $rc"
echo "---- ISP log ----"
grep -iE "hx-isp|firmware|wake|DART|error|failed" /tmp/k118/fw-dmesg.log | tail -60
echo "== wait for CISP enumeration =="
ok=0
for i in $(seq 1 160); do
  line=$(adb shell "dmesg | grep 'CISP channel enumeration' | tail -1" </dev/null 2>/dev/null)
  if echo "$line" | grep -q 'count='; then echo "handshake: $line"; ok=1; break; fi
  sleep 3
done
if [ "$ok" = 0 ]; then
  last=$(adb shell "dmesg | grep 'CISP channel enumeration' | tail -1" </dev/null)
  echo "no successful enumeration; last: $last"
  echo "FATAL: k118 firmware did not enumerate; aborting before setfile replay" >&2
  exit 1
fi
sleep 3

echo "== NO runtime lane patch: firmware picks the path (0x5e396 untouched) =="
adb shell 'dd if=/dev/hx-isp-fw bs=1 skip=$((0x5e396)) count=4 2>/dev/null | od -An -tx1' </dev/null | sed 's/^/  /'

echo "== no runtime cave/PHY/tail patches; k118 cave is in the loaded image =="

echo "== replay captured iOS ch0 setfile stream =="
mkdir -p /tmp/k118/one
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
  python3 - "$f" /tmp/k118/one/c.bin <<'PYEOF'
import sys,struct
d=open(sys.argv[1],'rb').read()
open(sys.argv[2],'wb').write(b'\0'*16+struct.pack('<I',1)+struct.pack('<I',len(d))+d)
PYEOF
  tools/isp-first-frame.sh setfile /tmp/k118/one/c.bin 0 >/dev/null 2>&1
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
adb exec-out dd if=/dev/hx-isp-fw bs=4096 skip=$((0x06000000/4096)) count=16 2>/dev/null > /tmp/k118/gol.bin
python3 - <<'PY' | tee /tmp/k118/trace.txt
import re, collections
raw=open('/tmp/k118/gol.bin','rb').read()
d=raw.decode('latin1').replace('\x00','').replace('\r','')
lines=[l.strip() for l in d.split('\n') if l.strip()]
print("gol bytes:",len(raw))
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

passed_any=False
failed_any=False
for pat,label in ((r'LPDP full link training passed![^\n]*','passed'),
                  (r'LPDP full link training had failed:[^\n]*','failed'),
                  (r'LPDP full link training error:[^\n]*','error')):
    hits=re.findall(pat,d)
    if label=='passed' and hits: passed_any=True
    if label=='failed' and hits: failed_any=True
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
failed=re.search(r'LPDP full link training had failed:[^\n]*',d)
print("first training-failed line:", failed.group(0)[:200] if failed else "none")

other=[m for m in ms if m[1].lower() not in ('00','01','1','02')]
print("first non-0x00/0x01/0x02 status entries:")
for m in other[:5]:
    print("   0x%s status=0x%s,0x%s,0x%s"%m)

keys=re.compile(r'(LinkTraining|LPDP|dpcd|DPCD|timed out|streamassign|passed|failed|0x1c0|0x2c0|b188|aux|K118AUX)',re.I)
sel=[l for l in lines if keys.search(l)]
print("-- filtered tail --")
for l in sel[-60:]: print(l[:200])
print("-- unfiltered tail --")
for l in lines[-14:]: print("  ", l[:200])

print("")
print("== K118AUX diagnostic ==")
k118_re=re.compile(r'K118AUX\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})')
matches=list(k118_re.finditer(d))
k118_lines=[l for l in lines if 'K118AUX' in l]
print("K118AUX raw lines:",len(k118_lines))
for l in k118_lines: print("  ",l[:220])
print("K118AUX parseable lines:",len(matches))
if not matches:
    if failed_any:
        print("K118AUX classification: TRAINING FAILED BUT NO PARSEABLE TRACE")
        print("  provenance NOT established; check patched-image load, log level, and the 64 KiB GOL window")
    elif passed_any:
        print("K118AUX classification: no terminal failure; training passed; trace not expected")
    else:
        print("K118AUX classification: no K118AUX line and no training outcome found")
else:
    for idx,m in enumerate(matches,1):
        w0,w1,w2,w3,w4,w5=[int(x,16) for x in m.groups()]
        seq=w0 & 0xff
        stage=(w0>>8) & 0xff
        ret=(w0>>16) & 0xff
        req=(w0>>24) & 0xff
        st0=w1 & 0xff
        st1=(w1>>8) & 0xff
        st2=(w1>>16) & 0xff
        st_hi=(w1>>24) & 0xff
        b=[(w3>>(8*i)) & 0xff for i in range(4)] + [(w4>>(8*i)) & 0xff for i in range(2)]
        retry=w5 & 0xff
        lane=(w5>>8) & 0xff
        flags=(w5>>16) & 0xff
        term=(w5>>24) & 0xff
        print("")
        print("K118AUX[%d] raw: %s"%(idx,m.group(0)[:220]))
        print("  w0=0x%08x seq=%d stage=%d wrapper_ret=0x%02x requested_len=%d"%(
            w0,seq,stage,ret,req))
        print("  w1=0x%08x status_snapshot_low24=0x%06x byte0=0x%02x byte1=0x%02x byte2=0x%02x high=0x%02x (high invalid)"%(
            w1,w1 & 0xffffff,st0,st1,st2,st_hi))
        print("  w2=0x%08x copy_callback_return=0x%08x (semantics unknown; not a length)"%(w2,w2))
        print("  w3=0x%08x w4=0x%08x destination_snapshot=%s (not a verified copy)"%(
            w3,w4,' '.join('%02x'%x for x in b)))
        print("  w5=0x%08x retry=%d lane=%d flags=0x%02x terminal=0x%02x"%(
            w5,retry,lane,flags,term))
        print("  flags: captured=%d dest_sampled=%d callback_executed=%d length_verified=%d status_fresh=%d"%(
            flags & 1,(flags>>1)&1,(flags>>2)&1,(flags>>3)&1,(flags>>4)&1))
        seq_ok=(seq == retry+1)
        term_ok=(b[0] == term)
        w4_ok=((w4 & 0xffff0000) == 0)
        cap_ok=((flags & 0x03) == 0x03)
        unk_ok=((flags & 0x18) == 0)
        stage_flag_ok=((stage == 5) == bool(flags & 0x04))
        req_ok=(req == 6)
        print("  checks:")
        print("    seq == retry + 1: %s (seq=%d retry=%d)%s"%(
            'PASS' if seq_ok else 'FAIL',seq,retry,
            '' if seq_ok else ' -- provenance mismatch; do not attribute to terminal attempt'))
        print("    terminal byte matches w3[0]: %s (0x%02x vs 0x%02x)"%(
            'PASS' if term_ok else 'FAIL',b[0],term))
        print("    w4 upper 16 bits zero: %s (0x%08x)"%(
            'PASS' if w4_ok else 'FAIL',w4))
        print("    flags captured+dest_sampled: %s (0x%02x)"%(
            'PASS' if cap_ok else 'FAIL',flags))
        print("    flags length_verified/status_fresh zero: %s (0x%02x)"%(
            'PASS' if unk_ok else 'FAIL',flags))
        print("    stage5 iff flags bit 0x04: %s (stage=%d flags=0x%02x)"%(
            'PASS' if stage_flag_ok else 'FAIL',stage,flags))
        print("    requested_len == 6: %s (%d)"%('PASS' if req_ok else 'FAIL',req))
        if stage == 5:
            cls="COPY_CALLBACK_RETURNED / LENGTH_AND_FRESHNESS_INDETERMINATE"
            note="copy callback returned; not a verified six-byte copy; w3/w4 are a destination snapshot"
        elif stage == 4:
            cls="NO_COPY_OR_OVERSIZE"
            note="copy callback not executed; destination snapshot is not a response"
        elif stage == 3:
            cls="STATUS_FAIL"
            note="status low byte != 1; no copy callback"
        elif stage == 1:
            cls="FIRST_CHECK_FAIL"
            note="no 0x202 status transaction; w1 is synthetic unknown -1"
        else:
            cls="UNKNOWN_STAGE"
            note="unexpected stage; inspect record"
        print("  classification: %s"%cls)
        print("  note: %s"%note)
        if not (seq_ok and term_ok and w4_ok and cap_ok and unk_ok and stage_flag_ok and req_ok):
            print("  RESULT: CHECK FAILURE -- do not claim a valid terminal record")

if failed_any and matches:
    print("")
    print("Correlation: training failed and K118AUX is present; use the last line as the terminal record.")
if passed_any and matches:
    print("")
    print("WARNING: training passed but K118AUX is present; trace is emitted only on terminal failure. Inspect.")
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

echo "== artifacts =="
grep -E '^  t\+[0-9]+:' /tmp/k118/run.log > /tmp/k118/smb-timeline.txt
grep -E '(PMGR|\+0x402|gates\[|poll [0-9])' /tmp/k118/run.log > /tmp/k118/pmgr.txt
grep -A3 'health 0x105' /tmp/k118/run.log > /tmp/k118/health.txt
ls -l /tmp/k118/run.log /tmp/k118/gol.bin /tmp/k118/trace.txt \
      /tmp/k118/smb-timeline.txt /tmp/k118/pmgr.txt /tmp/k118/health.txt \
      /tmp/k118/fw-dmesg.log /tmp/k118/preflight.txt 2>/dev/null
echo "== done $(date) (fwpatch fd still held ~10 min) =="
echo "== one controlled k118 run only; do not start k119 automatically =="
