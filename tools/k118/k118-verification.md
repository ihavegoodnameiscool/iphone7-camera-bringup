# k118 offline instrumentation — verification report

**Offline only.** No phone access, no reboot, no firmware load, no k118 execution. The patched image is a local derivative of the shipped Apple firmware and must not be redistributed.

Date: 2026-11-21

| item | value |
|---|---|
| original image | `upstream/work/kernel/research/ios/h9isp/adc-hephaestus-ng10.bin` |
| original SHA-256 | `7ca29e6d519c888901439cc6aa537f3ac094654a85e75cdc2fd42e9423d4df62` |
| original size | `0x45D008` (4575240 bytes) |
| patched image | `tools/k118/adc-hephaestus-ng10-k118.bin` |
| patched SHA-256 | `ce4a081484183a9b961f772c5b566b8cb680e22fdbf351805c9be598a446ef46` |
| patched size | `0x45D008` (4575240 bytes) |
| k117 script SHA-256 | `49bb80c897d4501f8edbd691443e32c6cff683cff71f52226e06c9d43d252ffa` (unchanged) |

## Verdict

**READY for Astra's re-review** — the r9 save/restore, actual-record flags, and callback-contract classification pass offline verification. This is not authorization to run k118 on hardware.

## What changes

| address | original | replacement | purpose |
|---|---|---|---|
| `0x5E370` | `8eb0` | `96b0` | frame 0x38 -> 0x58 |
| `0x5E382` | `40f98f0a` | `70f1a7bc` | entry zeroing before lane branch |
| `0x5E588` | `20b13046` | `70f1b0bb` | per-invocation record |
| `0x5E898` | `0a294adb` | `70f14bba` | first-check skip/log |
| `0x5E8AA` | `4ff0ff30` | `70f14fba` | first-check log exit |
| `0x5E8FC` | `00200f2b` | `70f130ba` | default/no-copy |
| `0x5E918` | `00200ae0` | `70f12bba` | copy callback returned |
| `0x5E92E` | `4ff0ff30` | `70f128ba` | status fail |
| `0x5E5E0` | `60680a28` | `70f1d8bb` | terminal trace before original log |

Cave: `0x1CECD4..0x1CEE15` (322 bytes). Format: `0x1CEE80..0x1CEEA6` (39 bytes).

## Record layout (helper frame 0x38 -> 0x58)

| offset | size | field |
|---|---|---|
| `0x38` | 4 | wrapper return r0 |
| `0x3C` | 4 | status-buffer snapshot [sp+0x14]; low 24 bits requested; high byte invalid |
| `0x40` | 4 | copy-callback return (not interpreted; not a verified length) |
| `0x44` | 4 | stage (1 first-check, 3 status-fail, 4 no-copy/oversize, 5 COPY_CALLBACK_RETURNED) |
| `0x48` | 4 | 1-based sequence number |
| `0x4C` | 4 | destination bytes 0..3 sampled (not a verified copy) |
| `0x50` | 2 | destination bytes 4..5 sampled (not a verified copy) |
| `0x52` | 1 | requested length = 6 |
| `0x53` | 1 | flags: 0x01 captured, 0x02 dest sampled, 0x04 callback executed, 0x08 length verified, 0x10 status fresh; stage 1/3/4=0x03, stage 5=0x07 |
| `0x54` | 4 | saved r9 across the added 0x114CC4 call |

## The trace line

```
K118AUX w0 w1 w2 w3 w4 w5
w0 = seq | stage<<8 | (wrapper_ret & 0xff)<<16 | requested_len<<24
w1 = status-buffer snapshot; low 24 bits requested; high byte invalid
w2 = copy-callback return (semantics unknown; not a length)
w3 = destination bytes 0..3 (little-endian snapshot)
w4 = destination bytes 4..5 in bits 15..0; zero-extended
w5 = retry | lane_count<<8 | record_flags<<16 | terminal_byte<<24
```

Flags: `0x01 RECORD_CAPTURED`, `0x02 DEST_BYTES_SAMPLED`, `0x04 COPY_CALLBACK_EXECUTED`, `0x08 RECEIVED_LENGTH_VERIFIED` (always 0), `0x10 STATUS_BYTES_FRESH` (always 0). Stage 1/3/4 -> `0x03`; stage 5 -> `0x07`.

For the terminal attempt the expected provenance is `seq == retry + 1` (final `102 == 101 + 1`). Stage 5 means the copy callback returned, not that six bytes were copied or that the status bytes were fresh.

### Worked decode (expected, not observed)

For the k117 terminal path, if the final wrapper completion is stage 5 with status byte 0 == 1, wrapper return 0, lane 4, retry 101, and terminal byte 0x00, the packed fields decode as:

```
w0 = 0x06000566  -> seq=102, stage=5, ret=0, requested_len=6
w1 = 0x00000001  -> illustrative: low byte 0x01 is the wrapper test;
                    bytes 1..2 are the other returned status bytes;
                    high byte is not valid returned status
w2 = <callback>   -> copy-callback return; not a length
w3 = 0x??????00  -> destination bytes 0..3; byte 0 is terminal 0x00
w4 = 0x0000????  -> destination bytes 4..5; upper half zero
w5 = 0x00070465  -> retry=101, lane=4, flags=0x07, terminal=0x00
```

Checks: `seq == retry + 1` (102 == 101 + 1); stage 5 iff `flags` bit `0x04` is set; `w4` upper half is zero; `w1` must be masked to 24 bits. The actual GOL line is the evidence; this table is only a decode aid.

## Requirement checks

| id | check | status | detail |
|---|---|---|---|
| `orig-exists` | orig-exists | PASS | original firmware present: upstream/work/kernel/research/ios/h9isp/adc-hephaestus-ng10.bin |
| `orig-size` | orig-size | PASS | original size 0x45D008 (expected 0x45D008) |
| `orig-sha` | orig-sha | PASS | original SHA-256 7ca29e6d519c888901439cc6aa537f3ac094654a85e75cdc2fd42e9423d4df62 |
| `orig-path` | orig-path | PASS | read-only source: upstream/work/kernel/research/ios/h9isp/adc-hephaestus-ng10.bin |
| `k117-sha` | k117-sha | PASS | k117 script SHA-256 before build: 49bb80c897d4501f8edbd691443e32c6cff683cff71f52226e06c9d43d252ffa |
| `toolchain-clang` | toolchain-clang | PASS | clang at /usr/bin/clang |
| `toolchain-lld` | toolchain-lld | PASS | ld.lld at /opt/homebrew/bin/ld.lld |
| `build-clang` | build-clang | PASS | assembled k118_cave.s |
| `build-lld` | build-lld | PASS | linked ELF; warnings: ld.lld: warning: tools/k118/build/k118.o:(.cave+0x12e): branch and link relocation: R_ARM_THM_CALL to non STT_FUNC symbol: log_trace interworking not performed; consider using directive '.type log_trace, %function' to give symbol type STT_FUNC if interworking between ARM and Thumb is required |
| `elf-ident` | elf-ident | PASS | ELF32 little-endian object |
| `symbol-cave_zero` | symbol-cave_zero | PASS | symbol cave_zero present |
| `symbol-cave_record` | symbol-cave_record | PASS | symbol cave_record present |
| `symbol-cave_fc_skip` | symbol-cave_fc_skip | PASS | symbol cave_fc_skip present |
| `symbol-cave_fc_log` | symbol-cave_fc_log | PASS | symbol cave_fc_log present |
| `symbol-cave_default` | symbol-cave_default | PASS | symbol cave_default present |
| `symbol-cave_success` | symbol-cave_success | PASS | symbol cave_success present |
| `symbol-cave_sfail` | symbol-cave_sfail | PASS | symbol cave_sfail present |
| `symbol-cave_term` | symbol-cave_term | PASS | symbol cave_term present |
| `symbol-fmt` | symbol-fmt | PASS | symbol fmt present |
| `cave-section` | cave-section | PASS | .cave at 0x1CECD4 |
| `fmt-section` | fmt-section | PASS | .rodata at 0x1CEE80 |
| `cave-space` | cave-space | PASS | cave code 0x1CECD4..0x1CEE16 ends before format 0x1CEE80 |
| `fmt-space` | fmt-space | PASS | format 0x1CEE80..0x1CEEA7 ends before cave end 0x1CEEF0 |
| `fmt-text` | fmt-text | PASS | format string is exactly b'K118AUX %08x %08x %08x %08x %08x %08x\n\x00' |
| `fmt-symbol` | fmt-symbol | PASS | fmt symbol = 0x1CEE80 |
| `cave-zero` | cave-zero | PASS | original 0x1CECD4..0x1CEEEF is all zero |
| `hook-orig-0x5E370` | hook-orig-0x5E370 | PASS | original bytes at 0x5E370 are 8eb0 |
| `hook-orig-0x5E382` | hook-orig-0x5E382 | PASS | original bytes at 0x5E382 are 40f98f0a |
| `hook-orig-0x5E588` | hook-orig-0x5E588 | PASS | original bytes at 0x5E588 are 20b13046 |
| `hook-orig-0x5E898` | hook-orig-0x5E898 | PASS | original bytes at 0x5E898 are 0a294adb |
| `hook-orig-0x5E8AA` | hook-orig-0x5E8AA | PASS | original bytes at 0x5E8AA are 4ff0ff30 |
| `hook-orig-0x5E8FC` | hook-orig-0x5E8FC | PASS | original bytes at 0x5E8FC are 00200f2b |
| `hook-orig-0x5E918` | hook-orig-0x5E918 | PASS | original bytes at 0x5E918 are 00200ae0 |
| `hook-orig-0x5E92E` | hook-orig-0x5E92E | PASS | original bytes at 0x5E92E are 4ff0ff30 |
| `hook-orig-0x5E5E0` | hook-orig-0x5E5E0 | PASS | original bytes at 0x5E5E0 are 60680a28 |
| `hook-section-0x5E370` | hook-section-0x5E370 | PASS | .hook_5e370 at 0x5E370 size 2 |
| `hook-one-insn-0x5E370` | hook-one-insn-0x5E370 | PASS | one instruction at 0x5E370 |
| `hook-sub-0x5E370` | hook-sub-0x5E370 | PASS | sub sp, #0x58 |
| `hook-boundary-0x5E370` | hook-boundary-0x5E370 | PASS | instruction ends at hook end |
| `hook-section-0x5E382` | hook-section-0x5E382 | PASS | .hook_5e382 at 0x5E382 size 4 |
| `hook-one-insn-0x5E382` | hook-one-insn-0x5E382 | PASS | one instruction at 0x5E382 |
| `hook-bw-0x5E382` | hook-bw-0x5E382 | PASS | b.w #0x1cecd4 |
| `hook-target-0x5E382` | hook-target-0x5E382 | PASS | target 0x1CECD4 == cave_zero 0x1CECD4 |
| `hook-boundary-0x5E382` | hook-boundary-0x5E382 | PASS | instruction ends at hook end |
| `hook-section-0x5E588` | hook-section-0x5E588 | PASS | .hook_5e588 at 0x5E588 size 4 |
| `hook-one-insn-0x5E588` | hook-one-insn-0x5E588 | PASS | one instruction at 0x5E588 |
| `hook-bw-0x5E588` | hook-bw-0x5E588 | PASS | b.w #0x1cecec |
| `hook-target-0x5E588` | hook-target-0x5E588 | PASS | target 0x1CECEC == cave_record 0x1CECEC |
| `hook-boundary-0x5E588` | hook-boundary-0x5E588 | PASS | instruction ends at hook end |
| `hook-section-0x5E898` | hook-section-0x5E898 | PASS | .hook_5e898 at 0x5E898 size 4 |
| `hook-one-insn-0x5E898` | hook-one-insn-0x5E898 | PASS | one instruction at 0x5E898 |
| `hook-bw-0x5E898` | hook-bw-0x5E898 | PASS | b.w #0x1ced32 |
| `hook-target-0x5E898` | hook-target-0x5E898 | PASS | target 0x1CED32 == cave_fc_skip 0x1CED32 |
| `hook-boundary-0x5E898` | hook-boundary-0x5E898 | PASS | instruction ends at hook end |
| `hook-section-0x5E8AA` | hook-section-0x5E8AA | PASS | .hook_5e8aa at 0x5E8AA size 4 |
| `hook-one-insn-0x5E8AA` | hook-one-insn-0x5E8AA | PASS | one instruction at 0x5E8AA |
| `hook-bw-0x5E8AA` | hook-bw-0x5E8AA | PASS | b.w #0x1ced4c |
| `hook-target-0x5E8AA` | hook-target-0x5E8AA | PASS | target 0x1CED4C == cave_fc_log 0x1CED4C |
| `hook-boundary-0x5E8AA` | hook-boundary-0x5E8AA | PASS | instruction ends at hook end |
| `hook-section-0x5E8FC` | hook-section-0x5E8FC | PASS | .hook_5e8fc at 0x5E8FC size 4 |
| `hook-one-insn-0x5E8FC` | hook-one-insn-0x5E8FC | PASS | one instruction at 0x5E8FC |
| `hook-bw-0x5E8FC` | hook-bw-0x5E8FC | PASS | b.w #0x1ced60 |
| `hook-target-0x5E8FC` | hook-target-0x5E8FC | PASS | target 0x1CED60 == cave_default 0x1CED60 |
| `hook-boundary-0x5E8FC` | hook-boundary-0x5E8FC | PASS | instruction ends at hook end |
| `hook-section-0x5E918` | hook-section-0x5E918 | PASS | .hook_5e918 at 0x5E918 size 4 |
| `hook-one-insn-0x5E918` | hook-one-insn-0x5E918 | PASS | one instruction at 0x5E918 |
| `hook-bw-0x5E918` | hook-bw-0x5E918 | PASS | b.w #0x1ced72 |
| `hook-target-0x5E918` | hook-target-0x5E918 | PASS | target 0x1CED72 == cave_success 0x1CED72 |
| `hook-boundary-0x5E918` | hook-boundary-0x5E918 | PASS | instruction ends at hook end |
| `hook-section-0x5E92E` | hook-section-0x5E92E | PASS | .hook_5e92e at 0x5E92E size 4 |
| `hook-one-insn-0x5E92E` | hook-one-insn-0x5E92E | PASS | one instruction at 0x5E92E |
| `hook-bw-0x5E92E` | hook-bw-0x5E92E | PASS | b.w #0x1ced82 |
| `hook-target-0x5E92E` | hook-target-0x5E92E | PASS | target 0x1CED82 == cave_sfail 0x1CED82 |
| `hook-boundary-0x5E92E` | hook-boundary-0x5E92E | PASS | instruction ends at hook end |
| `hook-section-0x5E5E0` | hook-section-0x5E5E0 | PASS | .hook_5e5e0 at 0x5E5E0 size 4 |
| `hook-one-insn-0x5E5E0` | hook-one-insn-0x5E5E0 | PASS | one instruction at 0x5E5E0 |
| `hook-bw-0x5E5E0` | hook-bw-0x5E5E0 | PASS | b.w #0x1ced94 |
| `hook-target-0x5E5E0` | hook-target-0x5E5E0 | PASS | target 0x1CED94 == cave_term 0x1CED94 |
| `hook-boundary-0x5E5E0` | hook-boundary-0x5E5E0 | PASS | instruction ends at hook end |
| `cave-disasm-start` | cave-disasm-start | PASS | cave disassembly starts at 0x1CECD4 |
| `cave-disasm-end` | cave-disasm-end | PASS | cave disassembly ends at 0x1CEE16 |
| `cave-valid-0x1CECD4` | cave-valid-0x1CECD4 | PASS | vst1.32 {d16, d17}, [r0] |
| `cave-valid-0x1CECD8` | cave-valid-0x1CECD8 | PASS | add.w r0, sp, #0x38 |
| `cave-valid-0x1CECDC` | cave-valid-0x1CECDC | PASS | vst1.32 {d16, d17}, [r0] |
| `cave-valid-0x1CECE0` | cave-valid-0x1CECE0 | PASS | add.w r0, sp, #0x48 |
| `cave-valid-0x1CECE4` | cave-valid-0x1CECE4 | PASS | vst1.32 {d16, d17}, [r0] |
| `cave-valid-0x1CECE8` | cave-valid-0x1CECE8 | PASS | b.w #0x5e386 |
| `cave-valid-0x1CECEC` | cave-valid-0x1CECEC | PASS | str r0, [sp, #0x38] |
| `cave-valid-0x1CECEE` | cave-valid-0x1CECEE | PASS | str r1, [sp, #0x3c] |
| `cave-valid-0x1CECF0` | cave-valid-0x1CECF0 | PASS | str r2, [sp, #0x40] |
| `cave-valid-0x1CECF2` | cave-valid-0x1CECF2 | PASS | str.w ip, [sp, #0x44] |
| `cave-valid-0x1CECF6` | cave-valid-0x1CECF6 | PASS | ldr r3, [sp, #0x48] |
| `cave-valid-0x1CECF8` | cave-valid-0x1CECF8 | PASS | adds r3, r3, #1 |
| `cave-valid-0x1CECFA` | cave-valid-0x1CECFA | PASS | str r3, [sp, #0x48] |
| `cave-valid-0x1CECFC` | cave-valid-0x1CECFC | PASS | ldr r3, [sp, #0x20] |
| `cave-valid-0x1CECFE` | cave-valid-0x1CECFE | PASS | str r3, [sp, #0x4c] |
| `cave-valid-0x1CED00` | cave-valid-0x1CED00 | PASS | ldrh.w r3, [sp, #0x24] |
| `cave-valid-0x1CED04` | cave-valid-0x1CED04 | PASS | strh.w r3, [sp, #0x50] |
| `cave-valid-0x1CED08` | cave-valid-0x1CED08 | PASS | movs r3, #6 |
| `cave-valid-0x1CED0A` | cave-valid-0x1CED0A | PASS | strb.w r3, [sp, #0x52] |
| `cave-valid-0x1CED0E` | cave-valid-0x1CED0E | PASS | movs r3, #3 |
| `cave-valid-0x1CED10` | cave-valid-0x1CED10 | PASS | strb.w r3, [sp, #0x53] |
| `cave-valid-0x1CED14` | cave-valid-0x1CED14 | PASS | cmp.w ip, #5 |
| `cave-valid-0x1CED18` | cave-valid-0x1CED18 | PASS | bne.w #0x1ced22 |
| `cave-valid-0x1CED1C` | cave-valid-0x1CED1C | PASS | movs r3, #7 |
| `cave-valid-0x1CED1E` | cave-valid-0x1CED1E | PASS | strb.w r3, [sp, #0x53] |
| `cave-valid-0x1CED22` | cave-valid-0x1CED22 | PASS | cmp r0, #0 |
| `cave-valid-0x1CED24` | cave-valid-0x1CED24 | PASS | bne.w #0x1ced2c |
| `cave-valid-0x1CED28` | cave-valid-0x1CED28 | PASS | b.w #0x5e594 |
| `cave-valid-0x1CED2C` | cave-valid-0x1CED2C | PASS | mov r0, r6 |
| `cave-valid-0x1CED2E` | cave-valid-0x1CED2E | PASS | b.w #0x5e58c |
| `cave-valid-0x1CED32` | cave-valid-0x1CED32 | PASS | cmp r1, #0xa |
| `cave-valid-0x1CED34` | cave-valid-0x1CED34 | PASS | mov.w r1, #-1 |
| `cave-valid-0x1CED38` | cave-valid-0x1CED38 | PASS | mov.w r2, #0 |
| `cave-valid-0x1CED3C` | cave-valid-0x1CED3C | PASS | mov.w ip, #1 |
| `cave-valid-0x1CED40` | cave-valid-0x1CED40 | PASS | blt.w #0x1ced48 |
| `cave-valid-0x1CED44` | cave-valid-0x1CED44 | PASS | b.w #0x5e89c |
| `cave-valid-0x1CED48` | cave-valid-0x1CED48 | PASS | b.w #0x5e932 |
| `cave-valid-0x1CED4C` | cave-valid-0x1CED4C | PASS | mov.w r0, #-1 |
| `cave-valid-0x1CED50` | cave-valid-0x1CED50 | PASS | mov.w r1, #-1 |
| `cave-valid-0x1CED54` | cave-valid-0x1CED54 | PASS | mov.w r2, #0 |
| `cave-valid-0x1CED58` | cave-valid-0x1CED58 | PASS | mov.w ip, #1 |
| `cave-valid-0x1CED5C` | cave-valid-0x1CED5C | PASS | b.w #0x5e8ae |
| `cave-valid-0x1CED60` | cave-valid-0x1CED60 | PASS | movs r0, #0 |
| `cave-valid-0x1CED62` | cave-valid-0x1CED62 | PASS | ldr r1, [sp, #0x14] |
| `cave-valid-0x1CED64` | cave-valid-0x1CED64 | PASS | mov.w r2, #0 |
| `cave-valid-0x1CED68` | cave-valid-0x1CED68 | PASS | mov.w ip, #4 |
| `cave-valid-0x1CED6C` | cave-valid-0x1CED6C | PASS | cmp r3, #0xf |
| `cave-valid-0x1CED6E` | cave-valid-0x1CED6E | PASS | b.w #0x5e900 |
| `cave-valid-0x1CED72` | cave-valid-0x1CED72 | PASS | mov.w r2, r0 |
| `cave-valid-0x1CED76` | cave-valid-0x1CED76 | PASS | ldr r1, [sp, #0x14] |
| `cave-valid-0x1CED78` | cave-valid-0x1CED78 | PASS | mov.w ip, #5 |
| `cave-valid-0x1CED7C` | cave-valid-0x1CED7C | PASS | movs r0, #0 |
| `cave-valid-0x1CED7E` | cave-valid-0x1CED7E | PASS | b.w #0x5e932 |
| `cave-valid-0x1CED82` | cave-valid-0x1CED82 | PASS | mov.w r0, #-1 |
| `cave-valid-0x1CED86` | cave-valid-0x1CED86 | PASS | ldr r1, [sp, #0x14] |
| `cave-valid-0x1CED88` | cave-valid-0x1CED88 | PASS | mov.w r2, #0 |
| `cave-valid-0x1CED8C` | cave-valid-0x1CED8C | PASS | mov.w ip, #3 |
| `cave-valid-0x1CED90` | cave-valid-0x1CED90 | PASS | b.w #0x5e932 |
| `cave-valid-0x1CED94` | cave-valid-0x1CED94 | PASS | and r2, r5, #0xff |
| `cave-valid-0x1CED98` | cave-valid-0x1CED98 | PASS | ldrb.w ip, [r4, #0x84] |
| `cave-valid-0x1CED9C` | cave-valid-0x1CED9C | PASS | lsl.w ip, ip, #8 |
| `cave-valid-0x1CEDA0` | cave-valid-0x1CEDA0 | PASS | orr.w r2, r2, ip |
| `cave-valid-0x1CEDA4` | cave-valid-0x1CEDA4 | PASS | ldrb.w ip, [sp, #0x53] |
| `cave-valid-0x1CEDA8` | cave-valid-0x1CEDA8 | PASS | lsl.w ip, ip, #0x10 |
| `cave-valid-0x1CEDAC` | cave-valid-0x1CEDAC | PASS | orr.w r2, r2, ip |
| `cave-valid-0x1CEDB0` | cave-valid-0x1CEDB0 | PASS | ldrb.w ip, [sp, #0x20] |
| `cave-valid-0x1CEDB4` | cave-valid-0x1CEDB4 | PASS | lsl.w ip, ip, #0x18 |
| `cave-valid-0x1CEDB8` | cave-valid-0x1CEDB8 | PASS | orr.w r2, r2, ip |
| `cave-valid-0x1CEDBC` | cave-valid-0x1CEDBC | PASS | str r2, [sp, #8] |
| `cave-valid-0x1CEDBE` | cave-valid-0x1CEDBE | PASS | ldr r1, [sp, #0x48] |
| `cave-valid-0x1CEDC0` | cave-valid-0x1CEDC0 | PASS | and r1, r1, #0xff |
| `cave-valid-0x1CEDC4` | cave-valid-0x1CEDC4 | PASS | ldr r2, [sp, #0x44] |
| `cave-valid-0x1CEDC6` | cave-valid-0x1CEDC6 | PASS | lsl.w r2, r2, #8 |
| `cave-valid-0x1CEDCA` | cave-valid-0x1CEDCA | PASS | orr.w r1, r1, r2 |
| `cave-valid-0x1CEDCE` | cave-valid-0x1CEDCE | PASS | ldr r2, [sp, #0x38] |
| `cave-valid-0x1CEDD0` | cave-valid-0x1CEDD0 | PASS | and r2, r2, #0xff |
| `cave-valid-0x1CEDD4` | cave-valid-0x1CEDD4 | PASS | lsl.w r2, r2, #0x10 |
| `cave-valid-0x1CEDD8` | cave-valid-0x1CEDD8 | PASS | orr.w r1, r1, r2 |
| `cave-valid-0x1CEDDC` | cave-valid-0x1CEDDC | PASS | ldrb.w r2, [sp, #0x52] |
| `cave-valid-0x1CEDE0` | cave-valid-0x1CEDE0 | PASS | lsl.w r2, r2, #0x18 |
| `cave-valid-0x1CEDE4` | cave-valid-0x1CEDE4 | PASS | orr.w r1, r1, r2 |
| `cave-valid-0x1CEDE8` | cave-valid-0x1CEDE8 | PASS | ldr r2, [sp, #0x3c] |
| `cave-valid-0x1CEDEA` | cave-valid-0x1CEDEA | PASS | ldr r3, [sp, #0x40] |
| `cave-valid-0x1CEDEC` | cave-valid-0x1CEDEC | PASS | ldr r0, [sp, #0x4c] |
| `cave-valid-0x1CEDEE` | cave-valid-0x1CEDEE | PASS | str r0, [sp] |
| `cave-valid-0x1CEDF0` | cave-valid-0x1CEDF0 | PASS | ldrh.w r0, [sp, #0x50] |
| `cave-valid-0x1CEDF4` | cave-valid-0x1CEDF4 | PASS | str r0, [sp, #4] |
| `cave-valid-0x1CEDF6` | cave-valid-0x1CEDF6 | PASS | str.w sb, [sp, #0x54] |
| `cave-valid-0x1CEDFA` | cave-valid-0x1CEDFA | PASS | movw r0, #0xee80 |
| `cave-valid-0x1CEDFE` | cave-valid-0x1CEDFE | PASS | movt r0, #0x1c |
| `cave-valid-0x1CEE02` | cave-valid-0x1CEE02 | PASS | bl #0x114cc4 |
| `cave-valid-0x1CEE06` | cave-valid-0x1CEE06 | PASS | ldr.w sb, [sp, #0x54] |
| `cave-valid-0x1CEE0A` | cave-valid-0x1CEE0A | PASS | ldrb.w r2, [sp, #0x20] |
| `cave-valid-0x1CEE0E` | cave-valid-0x1CEE0E | PASS | ldr r0, [r4, #4] |
| `cave-valid-0x1CEE10` | cave-valid-0x1CEE10 | PASS | cmp r0, #0xa |
| `cave-valid-0x1CEE12` | cave-valid-0x1CEE12 | PASS | b.w #0x5e5e4 |
| `displaced-vst1` | displaced-vst1 | PASS | vst1.32 {d16,d17} present |
| `displaced-cbz` | displaced-cbz | PASS | cmp r0,#0 reproduces cbz |
| `displaced-mov-r6` | displaced-mov-r6 | PASS | mov r0,r6 present |
| `displaced-cmp-r1` | displaced-cmp-r1 | PASS | cmp r1,#0xa present |
| `displaced-mov-r0` | displaced-mov-r0 | PASS | mov.w r0,#-1 present |
| `displaced-movs-r0` | displaced-movs-r0 | PASS | movs r0,#0 present |
| `displaced-cmp-r3` | displaced-cmp-r3 | PASS | cmp r3,#0xf present |
| `displaced-ldr-r4` | displaced-ldr-r4 | PASS | ldr r0,[r4,#4] present |
| `displaced-cmp-r0a` | displaced-cmp-r0a | PASS | cmp r0,#0xa present |
| `flow-0x1CECD4-0x1CECEC-0x5E386` | flow-0x1CECD4-0x1CECEC-0x5E386 | PASS | 0x1CECD4..0x1CECEB has 1 b.w to 0x5E386 (want 1) |
| `flow-0x1CECEC-0x1CED32-0x5E594` | flow-0x1CECEC-0x1CED32-0x5E594 | PASS | 0x1CECEC..0x1CED31 has 1 b.w to 0x5E594 (want 1) |
| `flow-0x1CECEC-0x1CED32-0x5E58C` | flow-0x1CECEC-0x1CED32-0x5E58C | PASS | 0x1CECEC..0x1CED31 has 1 b.w to 0x5E58C (want 1) |
| `flow-0x1CED32-0x1CED4C-0x5E89C` | flow-0x1CED32-0x1CED4C-0x5E89C | PASS | 0x1CED32..0x1CED4B has 1 b.w to 0x5E89C (want 1) |
| `flow-0x1CED32-0x1CED4C-0x5E932` | flow-0x1CED32-0x1CED4C-0x5E932 | PASS | 0x1CED32..0x1CED4B has 1 b.w to 0x5E932 (want 1) |
| `flow-0x1CED4C-0x1CED60-0x5E8AE` | flow-0x1CED4C-0x1CED60-0x5E8AE | PASS | 0x1CED4C..0x1CED5F has 1 b.w to 0x5E8AE (want 1) |
| `flow-0x1CED60-0x1CED72-0x5E900` | flow-0x1CED60-0x1CED72-0x5E900 | PASS | 0x1CED60..0x1CED71 has 1 b.w to 0x5E900 (want 1) |
| `flow-0x1CED72-0x1CED82-0x5E932` | flow-0x1CED72-0x1CED82-0x5E932 | PASS | 0x1CED72..0x1CED81 has 1 b.w to 0x5E932 (want 1) |
| `flow-0x1CED82-0x1CED94-0x5E932` | flow-0x1CED82-0x1CED94-0x5E932 | PASS | 0x1CED82..0x1CED93 has 1 b.w to 0x5E932 (want 1) |
| `flow-0x1CED94-0x1CEE16-0x5E5E4` | flow-0x1CED94-0x1CEE16-0x5E5E4 | PASS | 0x1CED94..0x1CEE15 has 1 b.w to 0x5E5E4 (want 1) |
| `flow-bne-count` | flow-bne-count | PASS | two bne.w in records (flags conditional + r0 branch) |
| `flow-r0cmp` | flow-r0cmp | PASS | one cmp r0,#0 in records |
| `flow-r0bne` | flow-r0bne | PASS | cmp r0,#0 followed by bne.w |
| `flow-bne-target` | flow-bne-target | PASS | r0 bne.w target 0x1CED2C is inside the cave |
| `flow-bne-displaced` | flow-bne-displaced | PASS | r0 bne.w lands on mov r0,r6 |
| `flow-bne-fallthrough` | flow-bne-fallthrough | PASS | r0 fall-through b.w -> 0x5E594 |
| `flow-flags-cmp` | flow-flags-cmp | PASS | one cmp ip,#5 in records |
| `flow-flags-bne` | flow-flags-bne | PASS | cmp ip,#5 followed by bne.w |
| `flow-flags-target` | flow-flags-target | PASS | flags bne.w lands on cmp r0,#0 |
| `flow-flags-set` | flow-flags-set | PASS | stage 5 fall-through sets r3=7 |
| `flow-flags-store` | flow-flags-store | PASS | stage 5 flags stored at [sp,#0x53] |
| `flow-blt-count` | flow-blt-count | PASS | exactly one blt.w in first-check skip |
| `flow-blt-target` | flow-blt-target | PASS | blt.w target 0x1CED48 is inside the cave |
| `flow-blt-displaced` | flow-blt-displaced | PASS | blt.w lands on b.w 0x5E932 |
| `flow-blt-fallthrough` | flow-blt-fallthrough | PASS | fall-through b.w -> 0x5E89C |
| `trace-logger` | trace-logger | PASS | bl -> 0x114CC4 |
| `fmt-addr-pair` | fmt-addr-pair | PASS | movw/movt r0 pair present |
| `fmt-addr` | fmt-addr | PASS | movw/movt -> 0x1CEE80 |
| `record-str[sp, #0x38]` | record-str[sp, #0x38] | PASS | str [sp, #0x38] in record |
| `record-str[sp, #0x3c]` | record-str[sp, #0x3c] | PASS | str [sp, #0x3c] in record |
| `record-str[sp, #0x40]` | record-str[sp, #0x40] | PASS | str [sp, #0x40] in record |
| `record-str[sp, #0x44]` | record-str[sp, #0x44] | PASS | str [sp, #0x44] in record |
| `record-ldr[sp, #0x48]` | record-ldr[sp, #0x48] | PASS | ldr [sp, #0x48] in record |
| `record-str[sp, #0x48]` | record-str[sp, #0x48] | PASS | str [sp, #0x48] in record |
| `record-ldr[sp, #0x20]` | record-ldr[sp, #0x20] | PASS | ldr [sp, #0x20] in record |
| `record-str[sp, #0x4c]` | record-str[sp, #0x4c] | PASS | str [sp, #0x4c] in record |
| `record-ldrh[sp, #0x24]` | record-ldrh[sp, #0x24] | PASS | ldrh [sp, #0x24] in record |
| `record-strh[sp, #0x50]` | record-strh[sp, #0x50] | PASS | strh [sp, #0x50] in record |
| `record-strb[sp, #0x52]` | record-strb[sp, #0x52] | PASS | strb [sp, #0x52] in record |
| `record-strb[sp, #0x53]` | record-strb[sp, #0x53] | PASS | strb [sp, #0x53] in record |
| `stage-1` | stage-1 | PASS | mov.w ip,#1 present |
| `stage-3` | stage-3 | PASS | mov.w ip,#3 present |
| `stage-4` | stage-4 | PASS | mov.w ip,#4 present |
| `stage-5` | stage-5 | PASS | mov.w ip,#5 present |
| `stage-store` | stage-store | PASS | stage stored at [sp,#0x44] |
| `w4-zero-extend` | w4-zero-extend | PASS | ldrh.w r0,[sp,#0x50] zero-extends w4 |
| `flags-base` | flags-base | PASS | base flags 0x03 (captured + destination sampled) |
| `flags-stage5` | flags-stage5 | PASS | stage 5 adds copy-callback-executed -> 0x07 |
| `flags-cond` | flags-cond | PASS | flags conditional tests stage 5 |
| `w5-flags-load` | w5-flags-load | PASS | w5 flags loaded from actual record [sp+0x53] |
| `w5-arg` | w5-arg | PASS | w5 stored in sixth logger argument [sp+8] |
| `w5-no-synthesis` | w5-no-synthesis | PASS | trace does not synthesize 0x07 |
| `r9-bracket-count` | r9-bracket-count | PASS | one r9 save and one r9 restore at [sp+0x54] |
| `r9-bracket-order` | r9-bracket-order | PASS | r9 saved before and restored after the added logger |
| `r9-restore-before-branch` | r9-restore-before-branch | PASS | r9 restored before the original terminal blt, so the suppressed path preserves it |
| `cave-aligned-ptrs` | cave-aligned-ptrs | PASS | no aligned 32-bit pointers into 0x1CECD4..0x1CEEEF |
| `cave-literal-loads` | cave-literal-loads | PASS | no PC-relative literal loads into the cave |
| `cave-branches` | cave-branches | PASS | no branch/call targets into the cave |
| `cave-unaligned` | cave-unaligned | PASS | 2 unaligned 4-byte word matches: 0x398267->0x1CEE3B, 0x3A7647->0x1CEE3B (embedded non-pointer data; not aligned pointers; target the zero gap, not code/format) |
| `exec-startup` | exec-startup | PASS | startup 0x2C52 -> 0x1CEC3C |
| `exec-page` | exec-page | PASS | startup trampoline and cave share page 0x1CE000 |
| `exec-ptr-table` | exec-ptr-table | PASS | 0x45C4A8 -> 0x1CEC21 (Thumb function pointer) |
| `exec-vector` | exec-vector | PASS | startup vector table literal 0x1CF000 is 0x110 bytes above cave end |
| `exec-bss` | exec-bss | PASS | BSS zero literals 0x45D008/0x45D7F4 are above the cave |
| `stack-top` | stack-top | PASS | initial SP literal at 0x1670 = 0x00462998 |
| `bss-start` | bss-start | PASS | BSS zero start literal at 0x1824 = 0x0045D008 |
| `bss-end` | bss-end | PASS | BSS zero end literal at 0x1828 = 0x0045D7F4 |
| `stack-margin` | stack-margin | PASS | 0x51A4 bytes between BSS zero end and boot SP |
| `stack-frame` | stack-frame | PASS | frame 0x38 -> 0x58 (+0x20); record 0x38..0x57; original locals 0x00..0x37 untouched |
| `stack-align` | stack-align | PASS | 0x58 is 8-byte aligned; helper 0x5E372-0x5E378 bic/mov alignment is unchanged |
| `stack-size` | stack-size | PASS | added 0x20 is 0x20/0x51A4 = 0.15% of the BSS-to-SP region |
| `stack-residual` | stack-residual | PASS | runtime task stack depth is not statically proven; no stack-limit check was found |
| `logger-save-area` | logger-save-area | PASS | 0x114CC4 reserves 0xc bytes |
| `logger-stm` | logger-stm | PASS | 0x114CC4 stores r1-r3 to the save area |
| `logger-abi` | logger-abi | PASS | 0x114CC4: 3 register args + caller stack args are contiguous; cave uses r1/r2/r3 + [sp]/[sp+4]/[sp+8] |
| `logger-preserve` | logger-preserve | PASS | original helper relies on 0x114CC4 preserving r4/r5/r6; the trace reuses the same call |
| `cb-vtable` | cb-vtable | PASS | callbacks use [link-object vtable + 0x44] |
| `cb-status-call` | cb-status-call | PASS | status callback at 0x5E8E6 |
| `cb-status-return-discarded` | cb-status-return-discarded | PASS | status callback return r0 is not read (next: ldr r1,[sp,#0x14]) |
| `cb-status-first-r0` | cb-status-first-r0 | PASS | first r0 uses after 0x5E8E6 are overwrites (0x5E8F2 success, 0x5E926 failure) |
| `cb-status-return-note` | cb-status-return-note | PASS | first r0 use after 0x5E8E6 is an overwrite: 0x5E8F2 movs r0,#0x90 (success) or 0x5E926 ldr r0,format (failure); the status callback return is not read |
| `cb-copy-call` | cb-copy-call | PASS | copy callback at 0x5E916 |
| `cb-copy-return-discarded` | cb-copy-return-discarded | PASS | original copy-callback return r0 is discarded at 0x5E918 |
| `status-buffer-uninitialized` | status-buffer-uninitialized | PASS | wrapper does not directly initialize [sp+0x14] before the status callback |
| `cb-contract` | cb-contract | PASS | three transactions share [vtable+0x44]: initial 1-byte response into sp+0x20, status 3-byte request into sp+0x14, copy request with destination [sp+0x10] and length [sp+0xc]; callback body and return semantics are runtime-selected and not statically resolved |
| `cb-status` | cb-status | PASS | status buffer is not initialized by the wrapper; only the low 24 bits are requested; the high byte is not valid returned status |
| `cb-copy` | cb-copy | PASS | original discards the copy callback return; our cave captures it as w2 but does not interpret it; transferred length is unverified |
| `logger-proof` | logger-proof | PASS | k116 GOL contains the 0x114CC4 line from this helper |
| `terminal-proof` | terminal-proof | PASS | k117 GOL contains the terminal 0x114D34 line |
| `context-0x5E372` | context-0x5E372 | PASS | helper alignment/r0 setup at 0x5E372..0x5E381 unchanged |
| `context-0x5E5E4` | context-0x5E5E4 | PASS | original 0x114D34 failure log and args at 0x5E5E4..0x5E5F5 unchanged |
| `context-0x5E900` | context-0x5E900 | PASS | original no-copy bhi at 0x5E900..0x5E901 unchanged |
| `context-0x5E902` | context-0x5E902 | PASS | original success-copy path at 0x5E902..0x5E917 unchanged |
| `context-0x5E91C` | context-0x5E91C | PASS | original status-fail log at 0x5E91C..0x5E92D unchanged |
| `context-0x5E932` | context-0x5E932 | PASS | original wrapper teardown at 0x5E932..0x5E939 unchanged |
| `patch-nonempty` | patch-nonempty | PASS | patched image differs from original |
| `patch-range-0x5E370` | patch-range-0x5E370 | PASS | changed range 0x5E370..0x5E370 is inside an intended range |
| `patch-range-0x5E382` | patch-range-0x5E382 | PASS | changed range 0x5E382..0x5E385 is inside an intended range |
| `patch-range-0x5E588` | patch-range-0x5E588 | PASS | changed range 0x5E588..0x5E58B is inside an intended range |
| `patch-range-0x5E5E0` | patch-range-0x5E5E0 | PASS | changed range 0x5E5E0..0x5E5E3 is inside an intended range |
| `patch-range-0x5E898` | patch-range-0x5E898 | PASS | changed range 0x5E898..0x5E89B is inside an intended range |
| `patch-range-0x5E8AA` | patch-range-0x5E8AA | PASS | changed range 0x5E8AA..0x5E8AD is inside an intended range |
| `patch-range-0x5E8FC` | patch-range-0x5E8FC | PASS | changed range 0x5E8FC..0x5E8FF is inside an intended range |
| `patch-range-0x5E918` | patch-range-0x5E918 | PASS | changed range 0x5E918..0x5E91B is inside an intended range |
| `patch-range-0x5E92E` | patch-range-0x5E92E | PASS | changed range 0x5E92E..0x5E931 is inside an intended range |
| `patch-range-0x1CECD4` | patch-range-0x1CECD4 | PASS | changed range 0x1CECD4..0x1CECDA is inside an intended range |
| `patch-range-0x1CECDC` | patch-range-0x1CECDC | PASS | changed range 0x1CECDC..0x1CECE2 is inside an intended range |
| `patch-range-0x1CECE4` | patch-range-0x1CECE4 | PASS | changed range 0x1CECE4..0x1CED21 is inside an intended range |
| `patch-range-0x1CED23` | patch-range-0x1CED23 | PASS | changed range 0x1CED23..0x1CED39 is inside an intended range |
| `patch-range-0x1CED3B` | patch-range-0x1CED3B | PASS | changed range 0x1CED3B..0x1CED55 is inside an intended range |
| `patch-range-0x1CED57` | patch-range-0x1CED57 | PASS | changed range 0x1CED57..0x1CED5F is inside an intended range |
| `patch-range-0x1CED61` | patch-range-0x1CED61 | PASS | changed range 0x1CED61..0x1CED65 is inside an intended range |
| `patch-range-0x1CED67` | patch-range-0x1CED67 | PASS | changed range 0x1CED67..0x1CED73 is inside an intended range |
| `patch-range-0x1CED75` | patch-range-0x1CED75 | PASS | changed range 0x1CED75..0x1CED7B is inside an intended range |
| `patch-range-0x1CED7D` | patch-range-0x1CED7D | PASS | changed range 0x1CED7D..0x1CED89 is inside an intended range |
| `patch-range-0x1CED8B` | patch-range-0x1CED8B | PASS | changed range 0x1CED8B..0x1CEDED is inside an intended range |
| `patch-range-0x1CEDEF` | patch-range-0x1CEDEF | PASS | changed range 0x1CEDEF..0x1CEDF2 is inside an intended range |
| `patch-range-0x1CEDF4` | patch-range-0x1CEDF4 | PASS | changed range 0x1CEDF4..0x1CEE00 is inside an intended range |
| `patch-range-0x1CEE02` | patch-range-0x1CEE02 | PASS | changed range 0x1CEE02..0x1CEE15 is inside an intended range |
| `patch-range-0x1CEE80` | patch-range-0x1CEE80 | PASS | changed range 0x1CEE80..0x1CEEA5 is inside an intended range |
| `patch-gap-0x1CEE16` | patch-gap-0x1CEE16 | PASS | cave gap 0x1CEE16..0x1CEE7F remains original zero |
| `patch-gap-0x1CEEA7` | patch-gap-0x1CEEA7 | PASS | cave tail 0x1CEEA7..0x1CEEEF remains original zero |
| `patch-size` | patch-size | PASS | patched size preserved |
| `patch-write` | patch-write | PASS | wrote adc-hephaestus-ng10-k118.bin |
| `orig-unchanged` | orig-unchanged | PASS | original firmware unchanged after build |
| `k117-unchanged` | k117-unchanged | PASS | k117 script unchanged after build |

### 1. Alternate lane path
The record is zeroed at `0x5E382`, before the lane-count branch at `0x5E396`; the alternate path `0x5E4F4` therefore starts with `seq=0` and `stage=0`. The old proposed init at `0x5E3DA` is not used.

### 2. Code cave
- Original `0x1CECD4..0x1CEEEF` is entirely zero.
- No aligned pointers, no PC-relative literal loads, no branch/call targets into the cave. Two unaligned 4-byte matches (`0x398267`, `0x3A7647` -> `0x1CEE3B`) are embedded non-pointer data and point into the zero gap, not into code or format.
- Same 4 KiB page as the startup trampoline at `0x1CEC3C` (startup branch at `0x2C52`), so the page is executable; the function-pointer table at `0x45C4A8` also points to `0x1CEC21`.
- Startup writes the vector table at `0x1CF000`, above the cave; BSS zeroing is `0x45D008..0x45D7F4`, also above the cave.

### 3. Stack
- Frame `0x38 -> 0x58` (+`0x20`); record occupies `0x38..0x53`; `0x54` holds the saved r9.
- Existing locals `0x00..0x37` and the outgoing argument area are untouched; the added region is below the existing frame and above the caller frame. The logger's callee frame is below SP, so it cannot touch `[sp+0x54]`.
- `0x58` preserves the helper's 8-byte alignment; the `bic r4,#7; mov sp,r4` sequence at `0x5E372` is unchanged.
- Boot SP `0x462998`, BSS zero end `0x45D7F4`: `0x51A4` bytes of arena; the added `0x20` is 0.15%.
- Residual: the runtime task stack depth is not statically proven; no stack-limit check was found. This is the only residual safety unknown and is small relative to the existing helper frame (`0x38`).

### 4. Logging ABI
- `0x114CC4` reserves `0xc` bytes, saves `r1-r3` contiguously, and the caller's stack arguments follow at `[sp]`, `[sp+4]`, `[sp+8]`.
- The trace passes `r0=format`, `r1=w0`, `r2=w1`, `r3=w2`, `[sp]=w3`, `[sp+4]=w4`, `[sp+8]=w5`.
- Stack is 8-byte aligned at the call; `0x114CC4` preserves `r4/r5/r6` as the original helper already relies on.
- `0x114CC4` modifies `r9` without preserving it. The added call is bracketed by `str r9,[sp+0x54]` and `ldr r9,[sp+0x54]`; the save slot is inside the helper's `0x58` frame and above the callee frame.
- The restore happens before the original `blt` at `0x5E5E4`, so the path where the original failure log is suppressed by its log-level check still preserves the incoming r9. The original `0x114D34` log may still modify r9 as it did before this patch.
- `w1` is a status-buffer snapshot. Only its low 24 bits were requested; the high byte is not valid returned status.
- The original `0x114D34` failure log, its arguments, and its `movw r2,#0x375` line are left intact; the trace runs first and restores the terminal byte `r2` before branching to the original `blt` at `0x5E5E4`.
- k116 GOL evidence: the same helper produced the `0x114CC4` line `Failed in reading rx dpcd at addr (0x00202)`.
- The only linker warning is the expected non-STT_FUNC note for `log_trace`; the resulting `bl` is verified to target `0x114CC4`, the same address the original helper calls at `0x5E590`.

### 5. Assembly verification
- Every hook occupies exactly its displaced instruction(s); branch targets resolve to the cave labels; no linker veneers are used.
- The `bl` target is `0x114CC4`; the format address materializes as `0x1CEE80`.
- Displaced instructions and flag dependencies are reproduced; the conditional branches use local labels, so `ip`/stage is never clobbered by a veneer.
- The record flags are `0x03` base and `0x07` only when stage 5; the trace loads `[sp+0x53]` and does not synthesize `0x07`.
- `r9` is saved at `[sp+0x54]` before the added logger and restored after it; the saved-r9 slot is distinct from the w5 argument at `[sp+8]`.
- Static wrapper checks confirm the status callback's return is discarded, the copy callback's return is discarded by the original code, and the wrapper does not directly initialize the status buffer.
- The wrapper's externally visible return is `r0`; every hook path preserves the original `r0` value (0 or -1). `r1/r2/r12` are caller-saved and are consumed only by the record cave at `0x5E588`; the two earlier callers (`0x5E426`, `0x5E46A`) overwrite `r0-r3` immediately and do not read `r12`.

### 6. Same-invocation metadata
The record store is at `0x5E588`, immediately after the wrapper returns and before the helper's terminal comparison; the buffer snapshot is taken at the same point. The terminal log reads that record, so its fields and six bytes are from the final invocation. `seq` is incremented once per wrapper call; the final `seq=102` must equal `retry+1` with `retry=101`.

The helper has three wrapper call sites: `0x5E426` and `0x5E46A` are 4-byte DPCD reads into `sp+0x10`, and `0x5E584` is the 6-byte `0x202` read into `sp+0x20`. The record cave is only at `0x5E588`, after the `0x202` call. The two earlier calls overwrite `r0-r3` immediately and never reach the record cave; their buffer does not alias `sp+0x20`. `seq` therefore counts `0x202` retries only, and the record cannot be contaminated by the earlier 4-byte reads.

Storage is entirely in the helper's stack frame: no global or locked record. It is reentrant across invocations/channels; each call has its own record. The trace line carries no channel ID, so concurrent-channel lines would need correlation by timing/other logs; k118 exercises the single back-camera training path.

### 7. Callback contracts, status freshness, and copied length
The wrapper uses the same `[link-object vtable + 0x44]` callback for three transactions:
- initial response (`0x5E7F0`): 1 byte into the wrapper's `sp+0x20`; return discarded.
- status (`0x5E8E6`): 3 bytes into the wrapper's `sp+0x14`; return discarded. The wrapper does not directly initialize `sp+0x14` before this call. Only the low 24 bits are the requested status bytes; the high byte `[sp+0x17]` is not valid returned status. The wrapper's own success test uses only byte 0 (== 1).
- copy (`0x5E916`): destination `[sp+0x10]` (the helper's `sp+0x20` for the `0x202` call), requested length `[sp+0xc]=6`, command descriptor `[sp+0x18]`; the original discards the return at `0x5E918`. Our cave captures r0 as `w2` but does not interpret it.

The callback body is selected at runtime from the link object's vtable; its return semantics, fixed-vs-variable copy count, and failure behavior are not statically resolved from the shipped image. Therefore:
- `flags` bit `0x08 RECEIVED_LENGTH_VERIFIED` is always 0.
- `flags` bit `0x10 STATUS_BYTES_FRESH` is always 0.
- Stage 5 is `COPY_CALLBACK_RETURNED / LENGTH_AND_FRESHNESS_INDETERMINATE`, not a verified six-byte copy.
- `w3/w4` are a destination snapshot, not a verified response; `w2` is a callback return, not a length; `w1` is a status snapshot, not proof of freshness.
- Stage 1 sets `w1` to the synthetic unknown `-1`; no `0x202` status transaction completed, so it is not a status-buffer snapshot. For stages 3/4/5, mask `w1` to the low 24 bits.
- Stage 5 and `flags` bit `0x04` are redundant by construction; the host should verify they agree.

Successful completion cannot be established from the current wrapper without callback semantics or a change to the transaction sequence. No new AUX, SMB, or MMIO operation is introduced by this patch. A future sentinel-prefill of the status and destination buffers (a stack write, not a bus transaction) could bound freshness and copy length, but it is a separate instrumentation change requiring review and is not implemented here.

### 8. k117 and original untouched
- Original firmware SHA-256 is unchanged after the build.
- `tools/isp-k117-apple-refclk.sh` SHA-256 is unchanged.
- The patched image is a separate file; the original and k117 script are not modified.
- No phone, adb, reboot, or firmware load was performed by this builder.

## Residual unknowns
1. Actual copied length on each invocation; stage 5 is `COPY_CALLBACK_RETURNED`, and `flags` bit 3 is 0.
2. Status-byte freshness and the high status byte; only the low 24 bits were requested, and `flags` bit 4 is 0.
3. Callback return semantics; `w2` is captured but not interpreted.
4. Runtime task stack depth (structural and margin checks pass; no stack-limit check found).
5. The trace line carries no channel ID for concurrent-channel correlation.
6. The trace logger's output depends on the firmware log level; the k116 GOL proves `0x114CC4` emits in this helper.

## Verdict

**READY for Astra's re-review of the corrections.** The r9 save/restore, actual-record flags, and revised callback classification are implemented and verified offline. Hardware execution remains unauthorized.

The callback semantics and status freshness remain unproven by design. If Astra requires a proven successful-completion signal, that is a separate sentinel-prefill instrumentation question requiring another review; it is not part of this patch.

