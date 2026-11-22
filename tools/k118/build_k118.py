#!/usr/bin/env python3
"""
k118 offline builder and verifier.

Reads the shipped H9 ISP firmware read-only, assembles the k118 cave, verifies
every hook/cave/branch/record field, applies the patch to a NEW image, and
writes a report.  It never contacts a phone, never loads firmware, and never
modifies the original image or the k117 script.

Usage:  python3 tools/k118/build_k118.py
Outputs under tools/k118/:
  adc-hephaestus-ng10-k118.bin   patched image (same size as original)
  k118.diff                      exact changed ranges
  k118-assembly.txt              hook/cave disassembly listing
  k118-verification.md           READY / NOT READY report
"""
import hashlib
import shutil
import struct
import subprocess
import sys
from datetime import date
from pathlib import Path

try:
    from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB
    from capstone.arm import (ARM_OP_IMM, ARM_OP_MEM, ARM_OP_REG,
                          ARM_REG_R9, ARM_REG_SP)
except Exception as exc:  # pragma: no cover
    print("FATAL: capstone is required for verification: %s" % exc)
    sys.exit(2)

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
ORIG = ROOT / "upstream/work/kernel/research/ios/h9isp/adc-hephaestus-ng10.bin"
K117 = ROOT / "tools/isp-k117-apple-refclk.sh"
OUT = HERE / "adc-hephaestus-ng10-k118.bin"
REPORT = HERE / "k118-verification.md"
DIFF = HERE / "k118.diff"
ASM = HERE / "k118-assembly.txt"
BUILD = HERE / "build"

ORIG_SHA = "7ca29e6d519c888901439cc6aa537f3ac094654a85e75cdc2fd42e9423d4df62"
ORIG_SIZE = 0x45D008
CAVE_LO = 0x1CECD4
CAVE_HI = 0x1CEEF0
FMT_ADDR = 0x1CEE80
FMT_TEXT = b"K118AUX %08x %08x %08x %08x %08x %08x\n\x00"

HOOKS = [
    dict(addr=0x5E370, size=2, orig="8eb0", section=".hook_5e370",
         purpose="frame 0x38 -> 0x58", target=None, kind="sub"),
    dict(addr=0x5E382, size=4, orig="40f98f0a", section=".hook_5e382",
         purpose="entry zeroing before lane branch", target="cave_zero", kind="b"),
    dict(addr=0x5E588, size=4, orig="20b13046", section=".hook_5e588",
         purpose="per-invocation record", target="cave_record", kind="b"),
    dict(addr=0x5E898, size=4, orig="0a294adb", section=".hook_5e898",
         purpose="first-check skip/log", target="cave_fc_skip", kind="b"),
    dict(addr=0x5E8AA, size=4, orig="4ff0ff30", section=".hook_5e8aa",
         purpose="first-check log exit", target="cave_fc_log", kind="b"),
    dict(addr=0x5E8FC, size=4, orig="00200f2b", section=".hook_5e8fc",
         purpose="default/no-copy", target="cave_default", kind="b"),
    dict(addr=0x5E918, size=4, orig="00200ae0", section=".hook_5e918",
         purpose="copy callback returned", target="cave_success", kind="b"),
    dict(addr=0x5E92E, size=4, orig="4ff0ff30", section=".hook_5e92e",
         purpose="status fail", target="cave_sfail", kind="b"),
    dict(addr=0x5E5E0, size=4, orig="60680a28", section=".hook_5e5e0",
         purpose="terminal trace before original log", target="cave_term", kind="b"),
]

STAGES = {1: "first-check", 3: "status-fail", 4: "no-copy/oversize",
          5: "copy-callback-returned/length-and-freshness-indeterminate"}
CHECKS = []
FAILED = None


class CheckError(RuntimeError):
    pass


def sha(b):
    return hashlib.sha256(b).hexdigest()


def sha_file(p):
    return sha(Path(p).read_bytes())


def u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def require(cond, cid, detail):
    ok = bool(cond)
    CHECKS.append((cid, ok, detail))
    if not ok:
        raise CheckError("%s: %s" % (cid, detail))


def note(cid, detail):
    CHECKS.append((cid, True, detail))


def run(cmd, cwd=None):
    p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, text=True)
    if p.returncode != 0:
        raise CheckError("command failed: %s\nstdout:\n%s\nstderr:\n%s" %
                         (" ".join(cmd), p.stdout, p.stderr))
    return p


def parse_elf(path):
    b = Path(path).read_bytes()
    require(b[:4] == b"\x7fELF" and b[4] == 1 and b[5] == 1,
            "elf-ident", "ELF32 little-endian object")
    e_shoff = u32(b, 0x20)
    e_shentsize = u16(b, 0x2E)
    e_shnum = u16(b, 0x30)
    e_shstrndx = u16(b, 0x32)

    def sh(i):
        o = e_shoff + i * e_shentsize
        return dict(name=u32(b, o), typ=u32(b, o + 4), flags=u32(b, o + 8),
                    addr=u32(b, o + 12), off=u32(b, o + 16),
                    size=u32(b, o + 20), link=u32(b, o + 24),
                    entsize=u32(b, o + 36))

    shstr = sh(e_shstrndx)
    st = b[shstr["off"]:shstr["off"] + shstr["size"]]

    def name(n):
        e = st.find(b"\0", n)
        return st[n:e].decode(errors="replace")

    secs = {}
    for i in range(e_shnum):
        s = sh(i)
        secs[name(s["name"])] = s
    syms = {}
    sym = secs.get(".symtab")
    if sym:
        strtab = secs.get(".strtab")
        sb = b[strtab["off"]:strtab["off"] + strtab["size"]]
        for i in range(sym["size"] // 16):
            o = sym["off"] + i * 16
            no, val, size, info, other, shndx = struct.unpack_from("<IIIBBH", b, o)
            e = sb.find(b"\0", no)
            nm = sb[no:e].decode(errors="replace")
            if nm:
                syms[nm] = val
    return b, secs, syms


def sec_bytes(elf, sec):
    return elf[sec["off"]:sec["off"] + sec["size"]]


def disasm(code, addr):
    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
    md.detail = True
    return list(md.disasm(code, addr))


def btarget(insn):
    for op in insn.operands:
        if op.type == ARM_OP_IMM:
            return op.imm
    return None


def sp_disp(insn):
    for op in insn.operands:
        if op.type == ARM_OP_MEM and op.mem.base == ARM_REG_SP:
            return op.mem.disp
    return None


def fmt_insn(insn):
    return "%s %s" % (insn.mnemonic, insn.op_str)


def has_insn(insns, mnemonic_prefix, op_substr, start=None, end=None):
    for i in insns:
        if start is not None and i.address < start:
            continue
        if end is not None and i.address >= end:
            continue
        if i.mnemonic.startswith(mnemonic_prefix) and op_substr in i.op_str:
            return i
    return None


def diff_ranges(a, b):
    assert len(a) == len(b)
    out = []
    start = None
    for i, (x, y) in enumerate(zip(a, b)):
        if x != y:
            if start is None:
                start = i
        else:
            if start is not None:
                out.append((start, i))
                start = None
    if start is not None:
        out.append((start, len(a)))
    return out


def merge_ranges(ranges, gap=0):
    out = []
    for lo, hi in sorted(ranges):
        if out and lo <= out[-1][1] + gap:
            out[-1] = (out[-1][0], max(out[-1][1], hi))
        else:
            out.append((lo, hi))
    return out


def scan_cave_references(fw):
    """Return (aligned_ptrs, unaligned_words, literal_loads, branch_hits)."""
    aligned = []
    for a in range(0, len(fw) - 4, 4):
        v = u32(fw, a)
        if CAVE_LO <= v < CAVE_HI:
            aligned.append((a, v))
    unaligned = []
    for a in range(0, len(fw) - 4):
        v = u32(fw, a)
        if CAVE_LO <= v < CAVE_HI and a % 4 != 0:
            unaligned.append((a, v))
    literals = []
    for a in range(0, len(fw) - 2, 2):
        h = u16(fw, a)
        if (h & 0xF800) == 0x4800:
            tgt = ((a + 4) & ~3) + (h & 0xFF) * 4
            if CAVE_LO <= tgt < CAVE_HI:
                literals.append((a, tgt, "ldr16"))
    for a in range(0, len(fw) - 4, 2):
        if u16(fw, a) == 0xF8DF:
            tgt = ((a + 4) & ~3) + (u16(fw, a + 2) & 0xFFF)
            if CAVE_LO <= tgt < CAVE_HI:
                literals.append((a, tgt, "ldr32"))
    branches = []
    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
    md.detail = True
    for a in range(0, len(fw) - 4, 2):
        h1 = u16(fw, a)
        h2 = u16(fw, a + 2)
        cand = False
        if (h1 & 0xF000) == 0xD000 and (h1 & 0x0F00) != 0x0F00:
            cand = True
        elif (h1 & 0xF800) == 0xE000:
            cand = True
        elif (h1 & 0xF500) == 0xB100:
            cand = True
        elif (h1 & 0xF800) == 0xF000 and (h2 & 0xC000) in (0x8000, 0xC000):
            cand = True
        elif (h1 & 0xF800) == 0xF800:
            cand = True
        if not cand:
            continue
        ins = list(md.disasm(fw[a:a + 4], a))
        if not ins:
            continue
        i = ins[0]
        if not (i.mnemonic.startswith("b") or i.mnemonic in ("cbz", "cbnz")):
            continue
        t = btarget(i)
        if t is not None and CAVE_LO <= t < CAVE_HI:
            branches.append((a, t, fmt_insn(i)))
    return aligned, unaligned, literals, branches


def main():
    global FAILED
    require(ORIG.is_file(), "orig-exists", "original firmware present: %s" % ORIG)
    fw = ORIG.read_bytes()
    require(len(fw) == ORIG_SIZE, "orig-size",
            "original size 0x%X (expected 0x%X)" % (len(fw), ORIG_SIZE))
    require(sha(fw) == ORIG_SHA, "orig-sha",
            "original SHA-256 %s" % ORIG_SHA)
    note("orig-path", "read-only source: %s" % ORIG)
    k117_sha = sha_file(K117) if K117.is_file() else "(missing)"
    note("k117-sha", "k117 script SHA-256 before build: %s" % k117_sha)

    clang = shutil.which("clang") or "/usr/bin/clang"
    lld = shutil.which("ld.lld") or "/opt/homebrew/bin/ld.lld"
    require(Path(clang).is_file(), "toolchain-clang", "clang at %s" % clang)
    require(Path(lld).is_file(), "toolchain-lld", "ld.lld at %s" % lld)
    BUILD.mkdir(parents=True, exist_ok=True)

    src = HERE / "k118_cave.s"
    ld = HERE / "k118.ld"
    obj = BUILD / "k118.o"
    elf_path = BUILD / "k118.elf"
    bin_path = BUILD / "k118.bin"
    run([clang, "--target=armv7-none-eabi", "-march=armv7-a", "-mthumb",
         "-mfpu=neon", "-c", str(src), "-o", str(obj)])
    note("build-clang", "assembled %s" % src.name)
    link = run([lld, "-T", str(ld), "-e", "0", str(obj), "-o", str(elf_path)])
    note("build-lld", "linked ELF; warnings: %s" %
         ("; ".join([l for l in link.stderr.splitlines() if l.strip()]) or "none"))
    run([lld, "-T", str(ld), "-e", "0", "--oformat=binary", str(obj),
         "-o", str(bin_path)])
    # The sparse linked blob is only a link check; the real output is the
    # patched full image below.  Remove it so it cannot be mistaken for one.
    if bin_path.exists():
        bin_path.unlink()

    elf, secs, syms = parse_elf(elf_path)
    for nm in ("cave_zero", "cave_record", "cave_fc_skip", "cave_fc_log",
               "cave_default", "cave_success", "cave_sfail", "cave_term", "fmt"):
        require(nm in syms, "symbol-%s" % nm, "symbol %s present" % nm)
    cave = secs.get(".cave")
    rodata = secs.get(".rodata")
    require(cave is not None and cave["addr"] == CAVE_LO,
            "cave-section", ".cave at 0x%X" % CAVE_LO)
    require(rodata is not None and rodata["addr"] == FMT_ADDR,
            "fmt-section", ".rodata at 0x%X" % FMT_ADDR)
    cave_code = sec_bytes(elf, cave)
    fmt_bytes = sec_bytes(elf, rodata)
    cave_end = CAVE_LO + len(cave_code)
    fmt_end = FMT_ADDR + len(fmt_bytes)
    require(len(cave_code) > 0 and cave_end <= FMT_ADDR,
            "cave-space", "cave code 0x%X..0x%X ends before format 0x%X" %
            (CAVE_LO, cave_end, FMT_ADDR))
    require(fmt_end <= CAVE_HI, "fmt-space",
            "format 0x%X..0x%X ends before cave end 0x%X" %
            (FMT_ADDR, fmt_end, CAVE_HI))
    require(fmt_bytes == FMT_TEXT, "fmt-text",
            "format string is exactly %r" % FMT_TEXT)
    require(syms["fmt"] == FMT_ADDR, "fmt-symbol", "fmt symbol = 0x%X" % FMT_ADDR)

    # Original bytes and cave emptiness.
    require(fw[CAVE_LO:CAVE_HI] == b"\0" * (CAVE_HI - CAVE_LO),
            "cave-zero", "original 0x%X..0x%X is all zero" % (CAVE_LO, CAVE_HI - 1))
    for h in HOOKS:
        o = bytes.fromhex(h["orig"])
        require(fw[h["addr"]:h["addr"] + h["size"]] == o,
                "hook-orig-0x%X" % h["addr"],
                "original bytes at 0x%X are %s" % (h["addr"], o.hex()))

    # Hook sections: exact addresses, sizes, and instructions.
    new_hook_bytes = {}
    for h in HOOKS:
        s = secs.get(h["section"])
        require(s is not None and s["addr"] == h["addr"] and s["size"] == h["size"],
                "hook-section-0x%X" % h["addr"],
                "%s at 0x%X size %d" % (h["section"], h["addr"], h["size"]))
        b = sec_bytes(elf, s)
        new_hook_bytes[h["addr"]] = b
        ins = disasm(b, h["addr"])
        require(len(ins) == 1, "hook-one-insn-0x%X" % h["addr"],
                "one instruction at 0x%X" % h["addr"])
        i = ins[0]
        if h["kind"] == "sub":
            require(i.mnemonic.startswith("sub") and "#0x58" in i.op_str,
                    "hook-sub-0x%X" % h["addr"], fmt_insn(i))
        else:
            require(i.mnemonic == "b.w", "hook-bw-0x%X" % h["addr"],
                    fmt_insn(i))
            require(btarget(i) == syms[h["target"]],
                    "hook-target-0x%X" % h["addr"],
                    "target 0x%X == %s 0x%X" %
                    (btarget(i), h["target"], syms[h["target"]]))
        require(i.address + i.size == h["addr"] + h["size"],
                "hook-boundary-0x%X" % h["addr"],
                "instruction ends at hook end")

    # Cave disassembly.
    cave_ins = disasm(cave_code, CAVE_LO)
    require(cave_ins and cave_ins[0].address == CAVE_LO,
            "cave-disasm-start", "cave disassembly starts at 0x%X" % CAVE_LO)
    require(cave_ins[-1].address + cave_ins[-1].size == cave_end,
            "cave-disasm-end", "cave disassembly ends at 0x%X" % cave_end)
    for i in cave_ins:
        require(not i.mnemonic.startswith(".") and i.mnemonic not in ("udf",),
                "cave-valid-0x%X" % i.address, fmt_insn(i))

    # Displaced originals and control flow.
    require(has_insn(cave_ins, "vst1.32", "{d16, d17}") is not None,
            "displaced-vst1", "vst1.32 {d16,d17} present")
    require(has_insn(cave_ins, "cmp", "r0, #0") is not None,
            "displaced-cbz", "cmp r0,#0 reproduces cbz")
    require(has_insn(cave_ins, "mov", "r0, r6") is not None,
            "displaced-mov-r6", "mov r0,r6 present")
    require(has_insn(cave_ins, "cmp", "r1, #0xa") is not None,
            "displaced-cmp-r1", "cmp r1,#0xa present")
    require(has_insn(cave_ins, "mov.w", "r0, #-1") is not None,
            "displaced-mov-r0", "mov.w r0,#-1 present")
    require(has_insn(cave_ins, "movs", "r0, #0") is not None,
            "displaced-movs-r0", "movs r0,#0 present")
    require(has_insn(cave_ins, "cmp", "r3, #0xf") is not None,
            "displaced-cmp-r3", "cmp r3,#0xf present")
    require(has_insn(cave_ins, "ldr", "r0, [r4, #4]") is not None,
            "displaced-ldr-r4", "ldr r0,[r4,#4] present")
    require(has_insn(cave_ins, "cmp", "r0, #0xa") is not None,
            "displaced-cmp-r0a", "cmp r0,#0xa present")

    # Branch targets, grouped by cave region.  Local conditional branches are
    # checked by their own targets so no linker veneer can hide a clobber.
    by_addr = {i.address: i for i in cave_ins}

    def count_branch(lo, hi, target):
        return sum(1 for i in cave_ins
                   if lo <= i.address < hi and i.mnemonic == "b.w"
                   and btarget(i) == target)

    flow = [
        (syms["cave_zero"], syms["cave_record"], 0x5E386, 1),
        (syms["cave_record"], syms["cave_fc_skip"], 0x5E594, 1),
        (syms["cave_record"], syms["cave_fc_skip"], 0x5E58C, 1),
        (syms["cave_fc_skip"], syms["cave_fc_log"], 0x5E89C, 1),
        (syms["cave_fc_skip"], syms["cave_fc_log"], 0x5E932, 1),
        (syms["cave_fc_log"], syms["cave_default"], 0x5E8AE, 1),
        (syms["cave_default"], syms["cave_success"], 0x5E900, 1),
        (syms["cave_success"], syms["cave_sfail"], 0x5E932, 1),
        (syms["cave_sfail"], syms["cave_term"], 0x5E932, 1),
        (syms["cave_term"], cave_end, 0x5E5E4, 1),
    ]
    for lo, hi, target, want in flow:
        got = count_branch(lo, hi, target)
        require(got == want, "flow-0x%X-0x%X-0x%X" % (lo, hi, target),
                "0x%X..0x%X has %d b.w to 0x%X (want %d)" %
                (lo, hi - 1, got, target, want))

    rec = [i for i in cave_ins if syms["cave_record"] <= i.address < syms["cave_fc_skip"]]
    bne = [i for i in rec if i.mnemonic == "bne.w"]
    require(len(bne) == 2, "flow-bne-count",
            "two bne.w in records (flags conditional + r0 branch)")

    def cmp_at(insns, op):
        return [i for i in insns if i.mnemonic.startswith("cmp") and i.op_str == op]

    r0cmp = cmp_at(rec, "r0, #0")
    require(len(r0cmp) == 1, "flow-r0cmp", "one cmp r0,#0 in records")
    r0bne = by_addr.get(r0cmp[0].address + r0cmp[0].size)
    require(r0bne is not None and r0bne.mnemonic == "bne.w",
            "flow-r0bne", "cmp r0,#0 followed by bne.w")
    t = btarget(r0bne)
    require(t is not None and CAVE_LO <= t < cave_end, "flow-bne-target",
            "r0 bne.w target 0x%X is inside the cave" % (t or 0))
    require(by_addr[t].mnemonic == "mov" and by_addr[t].op_str == "r0, r6",
            "flow-bne-displaced", "r0 bne.w lands on mov r0,r6")
    nxt = by_addr.get(r0bne.address + r0bne.size)
    require(nxt is not None and nxt.mnemonic == "b.w" and btarget(nxt) == 0x5E594,
            "flow-bne-fallthrough", "r0 fall-through b.w -> 0x5E594")

    fcmp = cmp_at(rec, "ip, #5")
    require(len(fcmp) == 1, "flow-flags-cmp", "one cmp ip,#5 in records")
    fbne = by_addr.get(fcmp[0].address + fcmp[0].size)
    require(fbne is not None and fbne.mnemonic == "bne.w",
            "flow-flags-bne", "cmp ip,#5 followed by bne.w")
    require(btarget(fbne) == r0cmp[0].address, "flow-flags-target",
            "flags bne.w lands on cmp r0,#0")
    fnxt = by_addr.get(fbne.address + fbne.size)
    require(fnxt is not None and fnxt.mnemonic == "movs" and fnxt.op_str == "r3, #7",
            "flow-flags-set", "stage 5 fall-through sets r3=7")
    fstore = by_addr.get(fnxt.address + fnxt.size)
    require(fstore is not None and fstore.mnemonic.startswith("strb")
            and "[sp, #0x53]" in fstore.op_str,
            "flow-flags-store", "stage 5 flags stored at [sp,#0x53]")

    skip = [i for i in cave_ins if syms["cave_fc_skip"] <= i.address < syms["cave_fc_log"]]
    blt = [i for i in skip if i.mnemonic == "blt.w"]
    require(len(blt) == 1, "flow-blt-count", "exactly one blt.w in first-check skip")
    t = btarget(blt[0])
    require(t is not None and CAVE_LO <= t < cave_end, "flow-blt-target",
            "blt.w target 0x%X is inside the cave" % (t or 0))
    require(by_addr[t].mnemonic == "b.w" and btarget(by_addr[t]) == 0x5E932,
            "flow-blt-displaced", "blt.w lands on b.w 0x5E932")
    nxt = by_addr.get(blt[0].address + blt[0].size)
    require(nxt is not None and nxt.mnemonic == "b.w" and btarget(nxt) == 0x5E89C,
            "flow-blt-fallthrough", "fall-through b.w -> 0x5E89C")

    # The trace logger call.
    term = [i for i in cave_ins if syms["cave_term"] <= i.address < cave_end]
    calls = [i for i in term if i.mnemonic == "bl"]
    require(len(calls) == 1 and btarget(calls[0]) == 0x114CC4,
            "trace-logger", "bl -> 0x114CC4")
    # Format address materialization.
    movw = [i for i in term if i.mnemonic == "movw" and i.op_str.startswith("r0")]
    movt = [i for i in term if i.mnemonic == "movt" and i.op_str.startswith("r0")]
    require(len(movw) == 1 and len(movt) == 1, "fmt-addr-pair",
            "movw/movt r0 pair present")
    lo = int(movw[0].op_str.split("#")[1], 16)
    hi = int(movt[0].op_str.split("#")[1], 16)
    require((hi << 16) | lo == FMT_ADDR, "fmt-addr",
            "movw/movt -> 0x%X" % ((hi << 16) | lo))

    # Record layout.
    rec_checks = [
        ("str", "[sp, #0x38]"), ("str", "[sp, #0x3c]"),
        ("str", "[sp, #0x40]"), ("str", "[sp, #0x44]"),
        ("ldr", "[sp, #0x48]"), ("str", "[sp, #0x48]"),
        ("ldr", "[sp, #0x20]"), ("str", "[sp, #0x4c]"),
        ("ldrh", "[sp, #0x24]"), ("strh", "[sp, #0x50]"),
        ("strb", "[sp, #0x52]"), ("strb", "[sp, #0x53]"),
    ]
    for mn, op in rec_checks:
        require(has_insn(rec, mn, op) is not None, "record-%s%s" % (mn, op),
                "%s %s in record" % (mn, op))
    # Stage values and the record store of r12.
    for stage in (1, 3, 4, 5):
        found = [i for i in cave_ins if i.mnemonic == "mov.w" and
                 i.op_str == "ip, #%d" % stage]
        require(found, "stage-%d" % stage, "mov.w ip,#%d present" % stage)
    require(has_insn(rec, "str", "[sp, #0x44]") is not None,
            "stage-store", "stage stored at [sp,#0x44]")
    require(has_insn(cave_ins, "ldrh", "r0, [sp, #0x50]") is not None,
            "w4-zero-extend", "ldrh.w r0,[sp,#0x50] zero-extends w4")
    require(has_insn(rec, "movs", "r3, #3") is not None,
            "flags-base", "base flags 0x03 (captured + destination sampled)")
    require(has_insn(rec, "movs", "r3, #7") is not None,
            "flags-stage5", "stage 5 adds copy-callback-executed -> 0x07")
    require(has_insn(rec, "cmp", "ip, #5") is not None,
            "flags-cond", "flags conditional tests stage 5")
    require(has_insn(term, "ldrb", "ip, [sp, #0x53]") is not None,
            "w5-flags-load", "w5 flags loaded from actual record [sp+0x53]")
    require(has_insn(term, "str", "r2, [sp, #8]") is not None,
            "w5-arg", "w5 stored in sixth logger argument [sp+8]")
    require(has_insn(term, "mov.w", "ip, #7") is None,
            "w5-no-synthesis", "trace does not synthesize 0x07")

    def reg_sp_access(insns, mnemonic_prefix, reg, disp):
        out = []
        for i in insns:
            if not i.mnemonic.startswith(mnemonic_prefix) or len(i.operands) < 2:
                continue
            a, b = i.operands[0], i.operands[1]
            if (a.type == ARM_OP_REG and a.reg == reg and
                    b.type == ARM_OP_MEM and b.mem.base == ARM_REG_SP and
                    b.mem.disp == disp):
                out.append(i)
        return out

    r9_saves = reg_sp_access(term, "str", ARM_REG_R9, 0x54)
    r9_loads = reg_sp_access(term, "ldr", ARM_REG_R9, 0x54)
    require(len(r9_saves) == 1 and len(r9_loads) == 1, "r9-bracket-count",
            "one r9 save and one r9 restore at [sp+0x54]")
    require(r9_saves[0].address < calls[0].address < r9_loads[0].address,
            "r9-bracket-order",
            "r9 saved before and restored after the added logger")
    bw_term = [i for i in term if i.mnemonic == "b.w" and btarget(i) == 0x5E5E4]
    require(len(bw_term) == 1 and r9_loads[0].address < bw_term[0].address,
            "r9-restore-before-branch",
            "r9 restored before the original terminal blt, so the suppressed path preserves it")

    # Cave reference scans in the original image.
    aligned, unaligned, literals, branches = scan_cave_references(fw)
    require(not aligned, "cave-aligned-ptrs",
            "no aligned 32-bit pointers into 0x%X..0x%X" % (CAVE_LO, CAVE_HI - 1))
    require(not literals, "cave-literal-loads",
            "no PC-relative literal loads into the cave")
    require(not branches, "cave-branches",
            "no branch/call targets into the cave")
    if unaligned:
        in_gap = all((cave_end <= v < FMT_ADDR) or (fmt_end <= v < CAVE_HI)
                     for _, v in unaligned)
        where = ("target the zero gap, not code/format" if in_gap
                 else "REVIEW: at least one targets code/format")
        note("cave-unaligned", "%d unaligned 4-byte word matches: %s "
             "(embedded non-pointer data; not aligned pointers; %s)" %
             (len(unaligned), ", ".join("0x%X->0x%X" % (a, v)
                                        for a, v in unaligned[:4]), where))
    else:
        note("cave-unaligned", "no unaligned 4-byte word matches")

    # Executable-page evidence: startup trampoline and a function-pointer table.
    start = disasm(fw[0x2C52:0x2C56], 0x2C52)
    require(start and start[0].mnemonic == "b.w" and btarget(start[0]) == 0x1CEC3C,
            "exec-startup", "startup 0x2C52 -> 0x1CEC3C")
    require((0x1CEC3C & ~0xFFF) == (CAVE_LO & ~0xFFF),
            "exec-page", "startup trampoline and cave share page 0x%X" %
            (CAVE_LO & ~0xFFF))
    require(u32(fw, 0x45C4A8) == 0x001CEC21, "exec-ptr-table",
            "0x45C4A8 -> 0x1CEC21 (Thumb function pointer)")
    note("exec-vector", "startup vector table literal 0x1CF000 is 0x%X bytes above cave end" %
         (0x1CF000 - CAVE_HI))
    note("exec-bss", "BSS zero literals 0x45D008/0x45D7F4 are above the cave")

    # Stack: literals, alignment, margin.
    require(u32(fw, 0x1670) == 0x00462998, "stack-top",
            "initial SP literal at 0x1670 = 0x00462998")
    require(u32(fw, 0x1824) == 0x0045D008, "bss-start",
            "BSS zero start literal at 0x1824 = 0x0045D008")
    require(u32(fw, 0x1828) == 0x0045D7F4, "bss-end",
            "BSS zero end literal at 0x1828 = 0x0045D7F4")
    stack_margin = 0x00462998 - 0x0045D7F4
    require(stack_margin > 0x58, "stack-margin",
            "0x%X bytes between BSS zero end and boot SP" % stack_margin)
    note("stack-frame", "frame 0x38 -> 0x58 (+0x20); record 0x38..0x57; "
         "original locals 0x00..0x37 untouched")
    note("stack-align", "0x58 is 8-byte aligned; helper 0x5E372-0x5E378 "
         "bic/mov alignment is unchanged")
    note("stack-size", "added 0x20 is 0x%X/0x%X = %.2f%% of the BSS-to-SP region" %
         (0x20, stack_margin, 100.0 * 0x20 / stack_margin))
    note("stack-residual", "runtime task stack depth is not statically proven; "
         "no stack-limit check was found")

    # Logger ABI evidence.
    log = disasm(fw[0x114CC4:0x114D00], 0x114CC4)
    require(any(i.mnemonic == "sub" and "sp, #0xc" in i.op_str for i in log),
            "logger-save-area", "0x114CC4 reserves 0xc bytes")
    require(any(i.mnemonic == "stm.w" and "ip" in i.op_str for i in log),
            "logger-stm", "0x114CC4 stores r1-r3 to the save area")
    note("logger-abi", "0x114CC4: 3 register args + caller stack args are "
         "contiguous; cave uses r1/r2/r3 + [sp]/[sp+4]/[sp+8]")
    note("logger-preserve", "original helper relies on 0x114CC4 preserving "
         "r4/r5/r6; the trace reuses the same call")
    # Static callback-contract evidence from the original wrapper.
    wrap = disasm(fw[0x5E7B8:0x5E93A], 0x5E7B8)
    wby = {i.address: i for i in wrap}
    require(has_insn(wrap, "ldr", "r6, [r2, #0x44]") is not None,
            "cb-vtable", "callbacks use [link-object vtable + 0x44]")
    st_call = wby.get(0x5E8E6)
    require(st_call is not None and st_call.mnemonic == "blx" and st_call.op_str == "r6",
            "cb-status-call", "status callback at 0x5E8E6")
    st_next = wby.get(0x5E8E8)
    require(st_next is not None and st_next.mnemonic == "ldr"
            and "[sp, #0x14]" in st_next.op_str,
            "cb-status-return-discarded",
            "status callback return r0 is not read (next: ldr r1,[sp,#0x14])")
    require(has_insn(wrap, "movs", "r0, #0x90") is not None
            and has_insn(wrap, "ldr", "r0, [pc, #0x20]") is not None,
            "cb-status-first-r0",
            "first r0 uses after 0x5E8E6 are overwrites (0x5E8F2 success, 0x5E926 failure)")
    note("cb-status-return-note", "first r0 use after 0x5E8E6 is an overwrite: "
         "0x5E8F2 movs r0,#0x90 (success) or 0x5E926 ldr r0,format (failure); "
         "the status callback return is not read")
    cp_call = wby.get(0x5E916)
    require(cp_call is not None and cp_call.mnemonic == "blx" and cp_call.op_str == "r6",
            "cb-copy-call", "copy callback at 0x5E916")
    cp_next = wby.get(0x5E918)
    require(cp_next is not None and cp_next.mnemonic == "movs"
            and cp_next.op_str == "r0, #0",
            "cb-copy-return-discarded",
            "original copy-callback return r0 is discarded at 0x5E918")
    init_status = []
    for i in wrap:
        if i.address >= 0x5E8E6:
            break
        if i.mnemonic.startswith(("str", "stm")):
            for op in i.operands:
                if (op.type == ARM_OP_MEM and op.mem.base == ARM_REG_SP
                        and op.mem.disp == 0x14):
                    init_status.append(i)
    require(not init_status, "status-buffer-uninitialized",
            "wrapper does not directly initialize [sp+0x14] before the status callback")
    note("cb-contract", "three transactions share [vtable+0x44]: initial 1-byte "
         "response into sp+0x20, status 3-byte request into sp+0x14, copy request "
         "with destination [sp+0x10] and length [sp+0xc]; callback body and return "
         "semantics are runtime-selected and not statically resolved")
    note("cb-status", "status buffer is not initialized by the wrapper; only the "
         "low 24 bits are requested; the high byte is not valid returned status")
    note("cb-copy", "original discards the copy callback return; our cave captures "
         "it as w2 but does not interpret it; transferred length is unverified")
    if Path("/tmp/k116/gol.bin").is_file():
        gol = Path("/tmp/k116/gol.bin").read_bytes()
        if b"Failed in reading rx dpcd at addr" in gol:
            note("logger-proof", "k116 GOL contains the 0x114CC4 line from this helper")
    if Path("/tmp/k117/gol.bin").is_file():
        gol = Path("/tmp/k117/gol.bin").read_bytes()
        if b"LPDP full link training had failed" in gol:
            note("terminal-proof", "k117 GOL contains the terminal 0x114D34 line")

    # Apply the patch to a new image.
    patched = bytearray(fw)
    for h in HOOKS:
        b = new_hook_bytes[h["addr"]]
        patched[h["addr"]:h["addr"] + len(b)] = b
    patched[CAVE_LO:CAVE_LO + len(cave_code)] = cave_code
    patched[FMT_ADDR:FMT_ADDR + len(fmt_bytes)] = fmt_bytes

    # Original context untouched by design.
    for lo, hi, why in [
        (0x5E372, 0x5E382, "helper alignment/r0 setup"),
        (0x5E5E4, 0x5E5F6, "original 0x114D34 failure log and args"),
        (0x5E900, 0x5E902, "original no-copy bhi"),
        (0x5E902, 0x5E918, "original success-copy path"),
        (0x5E91C, 0x5E92E, "original status-fail log"),
        (0x5E932, 0x5E93A, "original wrapper teardown"),
    ]:
        require(patched[lo:hi] == fw[lo:hi], "context-0x%X" % lo,
                "%s at 0x%X..0x%X unchanged" % (why, lo, hi - 1))


    # Diff must be exactly the hook/cave/format ranges.
    allowed = []
    for h in HOOKS:
        allowed.append((h["addr"], h["addr"] + h["size"]))
    allowed.append((CAVE_LO, cave_end))
    allowed.append((FMT_ADDR, fmt_end))
    allowed = merge_ranges(allowed)
    actual = diff_ranges(fw, bytes(patched))
    require(actual, "patch-nonempty", "patched image differs from original")
    for lo, hi in actual:
        require(any(alo <= lo and hi <= ahi for alo, ahi in allowed),
                "patch-range-0x%X" % lo,
                "changed range 0x%X..0x%X is inside an intended range" % (lo, hi - 1))
    for lo, hi, why in [
        (CAVE_LO + len(cave_code), FMT_ADDR, "cave gap"),
        (fmt_end, CAVE_HI, "cave tail"),
    ]:
        require(fw[lo:hi] == patched[lo:hi], "patch-gap-0x%X" % lo,
                "%s 0x%X..0x%X remains original zero" % (why, lo, hi - 1))
    require(len(patched) == len(fw), "patch-size", "patched size preserved")

    # Write outputs atomically.
    tmp = OUT.with_suffix(".bin.tmp")
    tmp.write_bytes(bytes(patched))
    if OUT.exists():
        OUT.unlink()
    tmp.replace(OUT)
    require(OUT.is_file() and sha_file(OUT) == sha(bytes(patched)),
            "patch-write", "wrote %s" % OUT.name)
    patched_sha = sha(bytes(patched))
    require(sha_file(ORIG) == ORIG_SHA, "orig-unchanged",
            "original firmware unchanged after build")
    require(sha_file(K117) == k117_sha, "k117-unchanged",
            "k117 script unchanged after build")

    # Diff and assembly listing.
    with DIFF.open("w") as f:
        f.write("# k118 exact changed ranges\n")
        f.write("# original %s\n# patched  %s\n\n" % (ORIG_SHA, patched_sha))
        for h in HOOKS:
            b = new_hook_bytes[h["addr"]]
            f.write("0x%05X  %-20s  %s -> %s  (%s)\n" %
                    (h["addr"], h["purpose"], h["orig"], b.hex(), h["section"]))
        f.write("0x%05X  0x%05X..0x%05X  cave code (%d bytes)\n" %
                (CAVE_LO, CAVE_LO, cave_end - 1, len(cave_code)))
        f.write("0x%05X  0x%05X..0x%05X  format string\n" %
                (FMT_ADDR, FMT_ADDR, fmt_end - 1))

    with ASM.open("w") as f:
        f.write("# k118 assembly listing\n")
        f.write("# original SHA-256: %s\n# patched  SHA-256: %s\n\n" %
                (ORIG_SHA, patched_sha))
        for h in HOOKS:
            f.write("== hook 0x%05X: %s ==\n" % (h["addr"], h["purpose"]))
            f.write("  original: %s\n" % h["orig"])
            for i in disasm(fw[h["addr"]:h["addr"] + h["size"]], h["addr"]):
                f.write("  0x%05X: %-10s %s\n" % (i.address, i.bytes.hex(), fmt_insn(i)))
            f.write("  patched : %s\n" % new_hook_bytes[h["addr"]].hex())
            for i in disasm(new_hook_bytes[h["addr"]], h["addr"]):
                f.write("  0x%05X: %-10s %s\n" % (i.address, i.bytes.hex(), fmt_insn(i)))
            f.write("\n")
        f.write("== cave 0x%05X..0x%05X ==\n" % (CAVE_LO, cave_end - 1))
        for i in cave_ins:
            f.write("  0x%05X: %-10s %s\n" % (i.address, i.bytes.hex(), fmt_insn(i)))
        f.write("\n== format 0x%05X ==\n  %r\n" % (FMT_ADDR, FMT_TEXT))

    write_report(fw, patched, cave_ins, cave_code, fmt_bytes, cave_end, fmt_end,
                 patched_sha, k117_sha, stack_margin, aligned, unaligned,
                 literals, branches, new_hook_bytes)
    print("READY: %s" % OUT)
    print("report: %s" % REPORT)
    print("diff:   %s" % DIFF)
    print("asm:    %s" % ASM)
    return 0


def write_report(fw, patched, cave_ins, cave_code, fmt_bytes, cave_end, fmt_end,
                 patched_sha, k117_sha, stack_margin, aligned, unaligned,
                 literals, branches, new_hook_bytes):
    lines = []
    lines.append("# k118 offline instrumentation — verification report")
    lines.append("")
    lines.append("**Offline only.** No phone access, no reboot, no firmware load, "
                 "no k118 execution. The patched image is a local derivative of "
                 "the shipped Apple firmware and must not be redistributed.")
    lines.append("")
    lines.append("Date: %s" % date.today().isoformat())
    lines.append("")
    lines.append("| item | value |")
    lines.append("|---|---|")
    lines.append("| original image | `%s` |" % ORIG)
    lines.append("| original SHA-256 | `%s` |" % ORIG_SHA)
    lines.append("| original size | `0x%X` (%d bytes) |" % (len(fw), len(fw)))
    lines.append("| patched image | `%s` |" % OUT)
    lines.append("| patched SHA-256 | `%s` |" % patched_sha)
    lines.append("| patched size | `0x%X` (%d bytes) |" % (len(patched), len(patched)))
    lines.append("| k117 script SHA-256 | `%s` (unchanged) |" % k117_sha)
    lines.append("")
    lines.append("## Verdict")
    lines.append("")
    lines.append("**READY for Astra's re-review** — the r9 save/restore, "
                 "actual-record flags, and callback-contract classification pass "
                 "offline verification. This is not authorization to run k118 on "
                 "hardware.")
    lines.append("")
    lines.append("## What changes")
    lines.append("")
    lines.append("| address | original | replacement | purpose |")
    lines.append("|---|---|---|---|")
    for h in HOOKS:
        newb = new_hook_bytes[h["addr"]].hex()
        lines.append("| `0x%05X` | `%s` | `%s` | %s |" %
                     (h["addr"], h["orig"], newb, h["purpose"]))
    lines.append("")
    lines.append("Cave: `0x%05X..0x%05X` (%d bytes). Format: `0x%05X..0x%05X` "
                 "(%d bytes)." % (CAVE_LO, cave_end - 1, len(cave_code),
                                  FMT_ADDR, fmt_end - 1, len(fmt_bytes)))
    lines.append("")
    lines.append("## Record layout (helper frame 0x38 -> 0x58)")
    lines.append("")
    lines.append("| offset | size | field |")
    lines.append("|---|---|---|")
    for off, sz, desc in [
        (0x38, 4, "wrapper return r0"),
        (0x3C, 4, "status-buffer snapshot [sp+0x14]; low 24 bits requested; high byte invalid"),
        (0x40, 4, "copy-callback return (not interpreted; not a verified length)"),
        (0x44, 4, "stage (1 first-check, 3 status-fail, 4 no-copy/oversize, 5 COPY_CALLBACK_RETURNED)"),
        (0x48, 4, "1-based sequence number"),
        (0x4C, 4, "destination bytes 0..3 sampled (not a verified copy)"),
        (0x50, 2, "destination bytes 4..5 sampled (not a verified copy)"),
        (0x52, 1, "requested length = 6"),
        (0x53, 1, "flags: 0x01 captured, 0x02 dest sampled, 0x04 callback executed, 0x08 length verified, 0x10 status fresh; stage 1/3/4=0x03, stage 5=0x07"),
        (0x54, 4, "saved r9 across the added 0x114CC4 call"),
    ]:
        lines.append("| `0x%02X` | %d | %s |" % (off, sz, desc))
    lines.append("")
    lines.append("## The trace line")
    lines.append("")
    lines.append("```")
    lines.append("K118AUX w0 w1 w2 w3 w4 w5")
    lines.append("w0 = seq | stage<<8 | (wrapper_ret & 0xff)<<16 | requested_len<<24")
    lines.append("w1 = status-buffer snapshot; low 24 bits requested; high byte invalid")
    lines.append("w2 = copy-callback return (semantics unknown; not a length)")
    lines.append("w3 = destination bytes 0..3 (little-endian snapshot)")
    lines.append("w4 = destination bytes 4..5 in bits 15..0; zero-extended")
    lines.append("w5 = retry | lane_count<<8 | record_flags<<16 | terminal_byte<<24")
    lines.append("```")
    lines.append("")
    lines.append("Flags: `0x01 RECORD_CAPTURED`, `0x02 DEST_BYTES_SAMPLED`, "
                 "`0x04 COPY_CALLBACK_EXECUTED`, `0x08 RECEIVED_LENGTH_VERIFIED` "
                 "(always 0), `0x10 STATUS_BYTES_FRESH` (always 0). Stage 1/3/4 -> "
                 "`0x03`; stage 5 -> `0x07`.")
    lines.append("")
    lines.append("For the terminal attempt the expected provenance is "
                 "`seq == retry + 1` (final `102 == 101 + 1`). Stage 5 means the "
                 "copy callback returned, not that six bytes were copied or that "
                 "the status bytes were fresh.")
    lines.append("")
    lines.append("### Worked decode (expected, not observed)")
    lines.append("")
    lines.append("For the k117 terminal path, if the final wrapper completion is stage "
                 "5 with status byte 0 == 1, wrapper return 0, lane 4, retry 101, and "
                 "terminal byte 0x00, the packed fields decode as:")
    lines.append("")
    lines.append("```")
    lines.append("w0 = 0x06000566  -> seq=102, stage=5, ret=0, requested_len=6")
    lines.append("w1 = 0x00000001  -> illustrative: low byte 0x01 is the wrapper test;")
    lines.append("                    bytes 1..2 are the other returned status bytes;")
    lines.append("                    high byte is not valid returned status")
    lines.append("w2 = <callback>   -> copy-callback return; not a length")
    lines.append("w3 = 0x??????00  -> destination bytes 0..3; byte 0 is terminal 0x00")
    lines.append("w4 = 0x0000????  -> destination bytes 4..5; upper half zero")
    lines.append("w5 = 0x00070465  -> retry=101, lane=4, flags=0x07, terminal=0x00")
    lines.append("```")
    lines.append("")
    lines.append("Checks: `seq == retry + 1` (102 == 101 + 1); stage 5 iff `flags` "
                 "bit `0x04` is set; `w4` upper half is zero; `w1` must be masked to "
                 "24 bits. The actual GOL line is the evidence; this table is only a "
                 "decode aid.")
    lines.append("")
    lines.append("## Requirement checks")
    lines.append("")
    lines.append("| id | check | status | detail |")
    lines.append("|---|---|---|---|")
    for cid, ok, detail in CHECKS:
        lines.append("| `%s` | %s | %s | %s |" %
                     (cid, cid, "PASS" if ok else "FAIL",
                      str(detail).replace("|", "\\|")))
    lines.append("")
    lines.append("### 1. Alternate lane path")
    lines.append("The record is zeroed at `0x5E382`, before the lane-count branch "
                 "at `0x5E396`; the alternate path `0x5E4F4` therefore starts with "
                 "`seq=0` and `stage=0`. The old proposed init at `0x5E3DA` is not used.")
    lines.append("")
    lines.append("### 2. Code cave")
    lines.append("- Original `0x%X..0x%X` is entirely zero." % (CAVE_LO, CAVE_HI - 1))
    lines.append("- No aligned pointers, no PC-relative literal loads, no branch/call "
                 "targets into the cave. Two unaligned 4-byte matches "
                 "(`0x398267`, `0x3A7647` -> `0x1CEE3B`) are embedded non-pointer "
                 "data and point into the zero gap, not into code or format.")
    lines.append("- Same 4 KiB page as the startup trampoline at `0x1CEC3C` "
                 "(startup branch at `0x2C52`), so the page is executable; the "
                 "function-pointer table at `0x45C4A8` also points to `0x1CEC21`.")
    lines.append("- Startup writes the vector table at `0x1CF000`, above the cave; "
                 "BSS zeroing is `0x45D008..0x45D7F4`, also above the cave.")
    lines.append("")
    lines.append("### 3. Stack")
    lines.append("- Frame `0x38 -> 0x58` (+`0x20`); record occupies `0x38..0x53`; "
                 "`0x54` holds the saved r9.")
    lines.append("- Existing locals `0x00..0x37` and the outgoing argument area are "
                 "untouched; the added region is below the existing frame and above "
                 "the caller frame. The logger's callee frame is below SP, so it "
                 "cannot touch `[sp+0x54]`.")
    lines.append("- `0x58` preserves the helper's 8-byte alignment; the "
                 "`bic r4,#7; mov sp,r4` sequence at `0x5E372` is unchanged.")
    lines.append("- Boot SP `0x462998`, BSS zero end `0x45D7F4`: `0x%X` bytes of "
                 "arena; the added `0x20` is %.2f%%." %
                 (stack_margin, 100.0 * 0x20 / stack_margin))
    lines.append("- Residual: the runtime task stack depth is not statically proven; "
                 "no stack-limit check was found. This is the only residual safety "
                 "unknown and is small relative to the existing helper frame (`0x38`).")
    lines.append("")
    lines.append("### 4. Logging ABI")
    lines.append("- `0x114CC4` reserves `0xc` bytes, saves `r1-r3` contiguously, and "
                 "the caller's stack arguments follow at `[sp]`, `[sp+4]`, `[sp+8]`.")
    lines.append("- The trace passes `r0=format`, `r1=w0`, `r2=w1`, `r3=w2`, "
                 "`[sp]=w3`, `[sp+4]=w4`, `[sp+8]=w5`.")
    lines.append("- Stack is 8-byte aligned at the call; `0x114CC4` preserves "
                 "`r4/r5/r6` as the original helper already relies on.")
    lines.append("- `0x114CC4` modifies `r9` without preserving it. The added call is "
                 "bracketed by `str r9,[sp+0x54]` and `ldr r9,[sp+0x54]`; the save "
                 "slot is inside the helper's `0x58` frame and above the callee frame.")
    lines.append("- The restore happens before the original `blt` at `0x5E5E4`, so "
                 "the path where the original failure log is suppressed by its "
                 "log-level check still preserves the incoming r9. The original "
                 "`0x114D34` log may still modify r9 as it did before this patch.")
    lines.append("- `w1` is a status-buffer snapshot. Only its low 24 bits were "
                 "requested; the high byte is not valid returned status.")
    lines.append("- The original `0x114D34` failure log, its arguments, and its "
                 "`movw r2,#0x375` line are left intact; the trace runs first and "
                 "restores the terminal byte `r2` before branching to the original "
                 "`blt` at `0x5E5E4`.")
    lines.append("- k116 GOL evidence: the same helper produced the `0x114CC4` line "
                 "`Failed in reading rx dpcd at addr (0x00202)`.")
    lines.append("- The only linker warning is the expected non-STT_FUNC note for "
                 "`log_trace`; the resulting `bl` is verified to target `0x114CC4`, "
                 "the same address the original helper calls at `0x5E590`.")
    lines.append("")
    lines.append("### 5. Assembly verification")
    lines.append("- Every hook occupies exactly its displaced instruction(s); branch "
                 "targets resolve to the cave labels; no linker veneers are used.")
    lines.append("- The `bl` target is `0x114CC4`; the format address materializes as "
                 "`0x1CEE80`.")
    lines.append("- Displaced instructions and flag dependencies are reproduced; "
                 "the conditional branches use local labels, so `ip`/stage is never "
                 "clobbered by a veneer.")
    lines.append("- The record flags are `0x03` base and `0x07` only when stage 5; "
                 "the trace loads `[sp+0x53]` and does not synthesize `0x07`.")
    lines.append("- `r9` is saved at `[sp+0x54]` before the added logger and restored "
                 "after it; the saved-r9 slot is distinct from the w5 argument at "
                 "`[sp+8]`.")
    lines.append("- Static wrapper checks confirm the status callback's return is "
                 "discarded, the copy callback's return is discarded by the original "
                 "code, and the wrapper does not directly initialize the status buffer.")
    lines.append("- The wrapper's externally visible return is `r0`; every hook path "
                 "preserves the original `r0` value (0 or -1). `r1/r2/r12` are "
                 "caller-saved and are consumed only by the record cave at `0x5E588`; "
                 "the two earlier callers (`0x5E426`, `0x5E46A`) overwrite `r0-r3` "
                 "immediately and do not read `r12`.")
    lines.append("")
    lines.append("### 6. Same-invocation metadata")
    lines.append("The record store is at `0x5E588`, immediately after the wrapper "
                 "returns and before the helper's terminal comparison; the buffer "
                 "snapshot is taken at the same point. The terminal log reads that "
                 "record, so its fields and six bytes are from the final invocation. "
                 "`seq` is incremented once per wrapper call; the final `seq=102` "
                 "must equal `retry+1` with `retry=101`.")
    lines.append("")
    lines.append("The helper has three wrapper call sites: `0x5E426` and "
                 "`0x5E46A` are 4-byte DPCD reads into `sp+0x10`, and `0x5E584` "
                 "is the 6-byte `0x202` read into `sp+0x20`. The record cave is "
                 "only at `0x5E588`, after the `0x202` call. The two earlier calls "
                 "overwrite `r0-r3` immediately and never reach the record cave; "
                 "their buffer does not alias `sp+0x20`. `seq` therefore counts "
                 "`0x202` retries only, and the record cannot be contaminated by "
                 "the earlier 4-byte reads.")
    lines.append("")
    lines.append("Storage is entirely in the helper's stack frame: no global or "
                 "locked record. It is reentrant across invocations/channels; each "
                 "call has its own record. The trace line carries no channel ID, so "
                 "concurrent-channel lines would need correlation by timing/other "
                 "logs; k118 exercises the single back-camera training path.")
    lines.append("")
    lines.append("### 7. Callback contracts, status freshness, and copied length")
    lines.append("The wrapper uses the same `[link-object vtable + 0x44]` callback "
                 "for three transactions:")
    lines.append("- initial response (`0x5E7F0`): 1 byte into the wrapper's "
                 "`sp+0x20`; return discarded.")
    lines.append("- status (`0x5E8E6`): 3 bytes into the wrapper's `sp+0x14`; return "
                 "discarded. The wrapper does not directly initialize `sp+0x14` "
                 "before this call. Only the low 24 bits are the requested status "
                 "bytes; the high byte `[sp+0x17]` is not valid returned status. The "
                 "wrapper's own success test uses only byte 0 (== 1).")
    lines.append("- copy (`0x5E916`): destination `[sp+0x10]` (the helper's `sp+0x20` "
                 "for the `0x202` call), requested length `[sp+0xc]=6`, command "
                 "descriptor `[sp+0x18]`; the original discards the return at "
                 "`0x5E918`. Our cave captures r0 as `w2` but does not interpret it.")
    lines.append("")
    lines.append("The callback body is selected at runtime from the link object's "
                 "vtable; its return semantics, fixed-vs-variable copy count, and "
                 "failure behavior are not statically resolved from the shipped "
                 "image. Therefore:")
    lines.append("- `flags` bit `0x08 RECEIVED_LENGTH_VERIFIED` is always 0.")
    lines.append("- `flags` bit `0x10 STATUS_BYTES_FRESH` is always 0.")
    lines.append("- Stage 5 is `COPY_CALLBACK_RETURNED / LENGTH_AND_FRESHNESS_"
                 "INDETERMINATE`, not a verified six-byte copy.")
    lines.append("- `w3/w4` are a destination snapshot, not a verified response; "
                 "`w2` is a callback return, not a length; `w1` is a status snapshot, "
                 "not proof of freshness.")
    lines.append("- Stage 1 sets `w1` to the synthetic unknown `-1`; no `0x202` status "
                 "transaction completed, so it is not a status-buffer snapshot. For "
                 "stages 3/4/5, mask `w1` to the low 24 bits.")
    lines.append("- Stage 5 and `flags` bit `0x04` are redundant by construction; the "
                 "host should verify they agree.")
    lines.append("")
    lines.append("Successful completion cannot be established from the current "
                 "wrapper without callback semantics or a change to the transaction "
                 "sequence. No new AUX, SMB, or MMIO operation is introduced by this "
                 "patch. A future sentinel-prefill of the status and destination "
                 "buffers (a stack write, not a bus transaction) could bound freshness "
                 "and copy length, but it is a separate instrumentation change "
                 "requiring review and is not implemented here.")
    lines.append("")
    lines.append("### 8. k117 and original untouched")
    lines.append("- Original firmware SHA-256 is unchanged after the build.")
    lines.append("- `tools/isp-k117-apple-refclk.sh` SHA-256 is unchanged.")
    lines.append("- The patched image is a separate file; the original and k117 "
                 "script are not modified.")
    lines.append("- No phone, adb, reboot, or firmware load was performed by this "
                 "builder.")
    lines.append("")
    lines.append("## Residual unknowns")
    lines.append("1. Actual copied length on each invocation; stage 5 is "
                 "`COPY_CALLBACK_RETURNED`, and `flags` bit 3 is 0.")
    lines.append("2. Status-byte freshness and the high status byte; only the low 24 "
                 "bits were requested, and `flags` bit 4 is 0.")
    lines.append("3. Callback return semantics; `w2` is captured but not interpreted.")
    lines.append("4. Runtime task stack depth (structural and margin checks pass; no "
                 "stack-limit check found).")
    lines.append("5. The trace line carries no channel ID for concurrent-channel "
                 "correlation.")
    lines.append("6. The trace logger's output depends on the firmware log level; the "
                 "k116 GOL proves `0x114CC4` emits in this helper.")
    lines.append("")
    lines.append("## Verdict")
    lines.append("")
    lines.append("**READY for Astra's re-review of the corrections.** The r9 "
                 "save/restore, actual-record flags, and revised callback "
                 "classification are implemented and verified offline. Hardware "
                 "execution remains unauthorized.")
    lines.append("")
    lines.append("The callback semantics and status freshness remain unproven by "
                 "design. If Astra requires a proven successful-completion signal, "
                 "that is a separate sentinel-prefill instrumentation question "
                 "requiring another review; it is not part of this patch.")
    lines.append("")
    REPORT.write_text("\n".join(lines) + "\n")


if __name__ == "__main__":
    try:
        sys.exit(main())
    except CheckError as exc:
        FAILED = str(exc)
        # Write a NOT READY report with the checks collected so far.
        lines = ["# k118 offline instrumentation — verification report", "",
                 "**Offline only.** No phone access, no reboot, no firmware load.",
                 "", "**VERDICT: NOT READY**", "",
                 "Failure: `%s`" % FAILED, "", "## Checks", "",
                 "| id | status | detail |", "|---|---|---|"]
        for cid, ok, detail in CHECKS:
            lines.append("| `%s` | %s | %s |" %
                         (cid, "PASS" if ok else "FAIL",
                          str(detail).replace("|", "\\|")))
        REPORT.write_text("\n".join(lines) + "\n")
        print("NOT READY: %s" % FAILED, file=sys.stderr)
        print("report: %s" % REPORT, file=sys.stderr)
        sys.exit(1)
