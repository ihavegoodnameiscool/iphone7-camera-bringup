# k118 offline instrumentation

The builder, Thumb assembly, linker script, modified ranges, assembly listing and original offline verification report describe the trace used in the [recorded hardware run](../../evidence/k118-terminal.txt). The trace captures the final six-byte destination buffer and wrapper metadata.

| Image | SHA-256 |
|---|---|
| ng10 input, 0x45D008 bytes | `7ca29e6d519c888901439cc6aa537f3ac094654a85e75cdc2fd42e9423d4df62` |
| Corrected k118 output, same size | `ce4a081484183a9b961f772c5b566b8cb680e22fdbf351805c9be598a446ef46` |

Review the [assembly source](k118_cave.s), [linked disassembly](k118-assembly.txt), [hook offsets](k118.diff) and [verification report](k118-verification.md). The builder expects Python 3 with Capstone, Clang with ARM/Thumb assembly support, and LLVM `ld.lld`. With a privately supplied matching ng10 research base at `upstream/work/kernel/research/ios/h9isp/adc-hephaestus-ng10.bin`, its offline entry point is `python3 tools/k118/build_k118.py` from the repository root. The base already contains earlier project changes. A stock Apple image has a different checksum. Build outputs stay local.

| Trace word | Meaning |
|---|---|
| w0 | Sequence, stage, wrapper return low byte and requested length, from least to most significant byte |
| w1 | Status-buffer snapshot. Only the low three bytes were requested. |
| w2 | Copy callback return. Its length semantics are unknown. |
| w3, w4 | Little-endian destination bytes 0–3 and 4–5. |
| w5 | Retry, lane/mode field, record flags and terminal comparison byte. |

Stage 5 and flags `0x07` establish that the callback returned and the destination was sampled. The terminal byte reflects what the firmware actually compared. Freshness and transfer length remain unmeasured.
