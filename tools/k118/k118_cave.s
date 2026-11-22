@ ============================================================================
@ k118 offline instrumentation for AppleH9CameraInterface (H9 7.4.0)
@ Target: iPhone 7 D101AP / T8010, firmware adc-hephaestus-ng10.bin
@ Original SHA-256: 7ca29e6d519c888901439cc6aa537f3ac094654a85e75cdc2fd42e9423d4df62
@
@ PURPOSE
@   Record the provenance of the final DPCD 0x202 response consumed by the
@   LPDP training-failure comparison at CImageSensorIMX303.cpp:885.
@
@   The original helper (0x5E368) zeroes a 16-byte buffer once at entry,
@   calls the AUX wrapper (0x5E7B8) up to 102 times, and compares byte 0 of
@   that buffer with 0x77.  A failed, short, or no-copy invocation leaves the
@   buffer stale or zero, so the terminal failure log alone cannot prove that
@   a six-byte 0x202 response was copied on the same attempt.  This patch
@   records one completion record per wrapper invocation and emits one
@   terminal log line.  It does not change the wrapper's return value, the
@   retry decision, or any PMGR/sensor/LPDP configuration.
@
@ RECORD LAYOUT (helper frame extended 0x38 -> 0x58; all offsets from SP)
@   0x38  u32  wrapper return r0                  (-1 = failure paths)
@   0x3C  u32  wrapper transaction status [sp+14] (low byte == 1 for success)
@   0x40  u32  copy-callback return r0             (not interpreted as length)
@   0x44  u32  stage: 1 first-check, 3 status-fail, 4 no-copy/oversize,
@                    5 COPY_CALLBACK_RETURNED (length/freshness indeterminate)
@   0x48  u32  sequence number, 1-based; incremented after every wrapper call
@   0x4C  u32  buffer bytes 0..3 of the same invocation
@   0x50  u16  buffer bytes 4..5 of the same invocation (upper half stays 0)
@   0x52  u8   requested length (always 6)
@   0x53  u8   flags:
@              0x01 RECORD_CAPTURED
@              0x02 DEST_BYTES_SAMPLED (snapshot, not a verified copy)
@              0x04 COPY_CALLBACK_EXECUTED (stage 5 only)
@              0x08 RECEIVED_LENGTH_VERIFIED (always 0; unproven)
@              0x10 STATUS_BYTES_FRESH (always 0; unproven)
@              stage 1/3/4 -> 0x03; stage 5 -> 0x07
@   0x54  u32  saved r9 across the added 0x114CC4 call
@
@   The record is zeroed at function entry (0x5E382), before the lane-count
@   branch at 0x5E396, so the alternate lane path 0x5E4F4 also starts with
@   seq=0 and stage=0.
@
@ TERMINAL LOG (one line, after the final mismatch, before the original
@ training-failed line):
@   K118AUX w0 w1 w2 w3 w4 w5
@   w0 = seq | stage<<8 | (wrapper_ret & 0xff)<<16 | requested_len<<24
@   w1 = status-buffer snapshot: low 24 bits are the three requested status
@        bytes; the high byte is not valid returned status
@   w2 = copy-callback return (semantics not established; not a length)
@   w3 = destination buffer bytes 0..3, little-endian
@   w4 = destination buffer bytes 4..5 in bits 15..0, zero-extended
@   w5 = retry | lane_count<<8 | record_flags<<16 | terminal_byte<<24
@        record_flags is loaded from [sp+0x53], not synthesized
@   For the terminal attempt: seq == retry + 1 (102 == 101 + 1).
@
@   The actual number of bytes copied remains UNKNOWN: the callback return is
@   captured but not interpreted, and the six bytes are a snapshot of the
@   destination buffer at wrapper completion, not proof of a six-byte transfer.
@   Stage 5 means the copy callback returned, not that six bytes were copied
@   or that the three status bytes were fresh.
@
@ SAFETY
@   - The patch is placed in zero padding 0x1CECD4..0x1CEEEF. The same 4 KiB
@     page contains the startup trampoline at 0x1CEC3C, so the page is
@     executable; the range has no aligned pointers, no PC-relative literal
@     loads, and no branch/call targets.
@   - The record lives on the helper's stack; no global storage, no locking.
@   - The helper's frame alignment code (0x5E372-0x5E378) is unchanged; 0x58
@     preserves the 8-byte alignment.  The added 0x20 bytes are below the
@     existing frame and above the caller frame.
@   - The original 0x114D34 failure log and its arguments are untouched.  The
@     trace uses the existing 0x114CC4 variadic logger, which the original
@     helper already calls; r4/r5/r6 preservation is relied on by the original
@     code as well.
@   - r9 is saved at [sp+0x54] before the added 0x114CC4 call and restored
@     immediately after it, including the path where the original failure log
@     is suppressed by its log-level check.
@ ============================================================================

.syntax unified
.thumb
.type log_trace, %function

@ ---------------------------------------------------------------------------
@ Hook sites (each occupies exactly the displaced original instruction(s))
@ ---------------------------------------------------------------------------
.section .hook_5e370,"ax"
sub sp, #0x58                 @ replaces sub sp,#0x38 (16-bit, 2 bytes)

.section .hook_5e382,"ax"
b.w cave_zero                 @ replaces vst1.32 {d16,d17},[r0]

.section .hook_5e588,"ax"
b.w cave_record               @ replaces cbz r0,0x5e594 ; mov r0,r6

.section .hook_5e898,"ax"
b.w cave_fc_skip              @ replaces cmp r1,#0xa ; blt 0x5e932

.section .hook_5e8aa,"ax"
b.w cave_fc_log               @ replaces mov.w r0,#-1 after the first-check log

.section .hook_5e8fc,"ax"
b.w cave_default              @ replaces movs r0,#0 ; cmp r3,#0xf

.section .hook_5e918,"ax"
b.w cave_success              @ replaces movs r0,#0 ; b 0x5e932

.section .hook_5e92e,"ax"
b.w cave_sfail                @ replaces mov.w r0,#-1 after the status-fail log

.section .hook_5e5e0,"ax"
b.w cave_term                 @ replaces ldr r0,[r4,#4] ; cmp r0,#0xa

@ ---------------------------------------------------------------------------
@ Code cave, 0x1CECD4. All instruction boundaries are explicit; no veneers.
@ ---------------------------------------------------------------------------
.section .cave,"ax"
.thumb

@ Entry zeroing.  Executed at 0x5E382 on every lane path, before 0x5E396.
@ r0 = sp+0x20 (original buffer), q8 = 0 from 0x5E37A.
cave_zero:
  vst1.32 {d16,d17}, [r0]     @ displaced original: zero 0x20..0x2F
  add.w r0, sp, #0x38
  vst1.32 {d16,d17}, [r0]     @ zero record 0x38..0x47
  add.w r0, sp, #0x48
  vst1.32 {d16,d17}, [r0]     @ zero record 0x48..0x57
  b.w t_5e386

@ Per-invocation record.  Entered immediately after the wrapper returns.
@ r0=wrapper return, r1=status, r2=cb_ret, r12=stage.
cave_record:
  str r0, [sp, #0x38]
  str r1, [sp, #0x3c]
  str r2, [sp, #0x40]
  str r12, [sp, #0x44]        @ ip == r12
  ldr r3, [sp, #0x48]
  adds r3, r3, #1
  str r3, [sp, #0x48]         @ seq = seq + 1
  ldr r3, [sp, #0x20]
  str r3, [sp, #0x4c]         @ bytes 0..3
  ldrh r3, [sp, #0x24]
  strh r3, [sp, #0x50]        @ bytes 4..5
  movs r3, #6
  strb r3, [sp, #0x52]        @ requested length
  movs r3, #3
  strb r3, [sp, #0x53]        @ flags: record captured + dest sampled
  cmp r12, #5
  bne.w 1f
  movs r3, #7
  strb r3, [sp, #0x53]        @ + copy callback executed (stage 5)
1:
  cmp r0, #0
  bne.w 2f
  b.w t_5e594                 @ wrapper return 0: original cbz path
2:
  mov r0, r6                  @ displaced original failure-log context
  b.w t_5e58c

@ First-check path (initial transaction byte == 0), log-level test.
@ Displaced: cmp r1,#0xa ; blt 0x5E932.  mov.w does not touch flags.
cave_fc_skip:
  cmp r1, #0xa
  mov.w r1, #0xffffffff       @ status unknown (no 0x202 transaction completed)
  mov.w r2, #0
  mov.w r12, #1               @ stage 1
  blt.w 1f
  b.w t_5e89c                 @ log-level >= 0xA: original first-check log path
1:
  b.w t_5e932                 @ log-level < 0xA: original return path

@ First-check log path, after the original 0x114D34 call.  The original
@ b 0x5E932 is at 0x5E8AE and is left intact.
cave_fc_log:
  mov.w r0, #0xffffffff
  mov.w r1, #0xffffffff       @ status unknown
  mov.w r2, #0
  mov.w r12, #1
  b.w t_5e8ae

@ Status byte == 1 but length > 0xF (no copy) or length <= 0xF (copy).
@ The original bhi 0x5E932 at 0x5E900 is left intact.
cave_default:
  movs r0, #0                 @ displaced original
  ldr r1, [sp, #0x14]         @ transaction status
  mov.w r2, #0
  mov.w r12, #4               @ default stage: no copy / oversize
  cmp r3, #0xf                @ displaced original
  b.w t_5e900

@ Copy callback returned.  Capture cb_ret but do not treat it as a length.
cave_success:
  mov.w r2, r0                @ callback return
  ldr r1, [sp, #0x14]         @ transaction status
  mov.w r12, #5               @ success-copy stage
  movs r0, #0
  b.w t_5e932

@ Status failed (low byte != 1), after the original 0x114CC4 status log.
cave_sfail:
  mov.w r0, #0xffffffff
  ldr r1, [sp, #0x14]
  mov.w r2, #0
  mov.w r12, #3               @ status-fail stage
  b.w t_5e932

@ Terminal failure path.  Runs before the original log-level test so the
@ trace is unconditional; then restores the terminal byte, reproduces the
@ displaced ldr/cmp, and lets the original blt at 0x5E5E4 decide whether the
@ original training-failed log runs.
cave_term:
  @ w5 = retry | lane<<8 | record_flags<<16 | terminal<<24.
  @ Load the flags from the actual record at [sp+0x53]; do not synthesize.
  @ Use r2/r12 as scratch only.  r0/r1/r3 are not live here.
  and r2, r5, #0xff
  ldrb.w r12, [r4, #0x84]
  lsl r12, r12, #8
  orr r2, r2, r12
  ldrb.w r12, [sp, #0x53]
  lsl r12, r12, #16
  orr r2, r2, r12
  ldrb r12, [sp, #0x20]
  lsl r12, r12, #24
  orr r2, r2, r12
  str r2, [sp, #8]            @ sixth logger argument = w5
  @ w0 = seq | stage<<8 | wrapper_ret&0xff<<16 | requested_len<<24
  ldr r1, [sp, #0x48]
  and r1, r1, #0xff
  ldr r2, [sp, #0x44]
  lsl r2, r2, #8
  orr r1, r1, r2
  ldr r2, [sp, #0x38]
  and r2, r2, #0xff
  lsl r2, r2, #16
  orr r1, r1, r2
  ldrb r2, [sp, #0x52]
  lsl r2, r2, #24
  orr r1, r1, r2
  @ w1 = status snapshot (low 24 bits requested), w2 = cb_ret,
  @ w3/w4 = destination snapshot, w5 already at [sp+8].
  ldr r2, [sp, #0x3c]
  ldr r3, [sp, #0x40]
  ldr r0, [sp, #0x4c]
  str r0, [sp]
  ldrh.w r0, [sp, #0x50]
  str r0, [sp, #4]
  str r9, [sp, #0x54]         @ save incoming r9 across the added logger
  movw r0, #:lower16:fmt
  movt r0, #:upper16:fmt
  bl log_trace
  ldr r9, [sp, #0x54]         @ restore incoming r9
  @ Restore r2 (the terminal byte, the only live displaced value), reproduce
  @ the displaced ldr/cmp, and branch to the original blt with its flags.
  ldrb r2, [sp, #0x20]
  ldr r0, [r4, #4]
  cmp r0, #0xa
  b.w t_5e5e4

@ One line per terminal failure.  The existing logger prefixes/locates it.
.section .rodata,"a"
.align 2
fmt: .asciz "K118AUX %08x %08x %08x %08x %08x %08x\n"
