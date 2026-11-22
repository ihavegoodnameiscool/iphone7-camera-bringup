# What k118 establishes

## Sensor clock and AUX

The k117 host configured the sensor reference clock with `0x81000016` (source 1, divider 22). The k118 runner keeps that value. It identifies a sensor reference clock. The LPDP main-link rate, its parent and the effective FAST/SBR gate state remain separate questions.

The Android GOL captures for k115 and k116 show 88 and 83 AUX-read failures respectively. k117 and k118 show zero AUX-read failures and zero not-ready messages. All four record a training failure. These counts come from one saved ring per run. Retries in a ring share the same boot and hardware state. [Run counts](../evidence/training-runs.csv)

The terminal k118 attempt is sequence 102, retry 101, stage 5. The wrapper returned zero, the data-copy callback returned zero and the requested length was six. The sampled destination was `00 00 80 00 33 00`. The first byte equals the failure log's `0x00`. The callback can complete a short copy. A nonzero byte at offset four on a reused destination cannot establish which attempt wrote it. Flags `0x07` record capture, destination sampling and callback execution. The trace did not measure transferred length. The pre-start config query completed. A post-failure `0x105` timed out with Linux error `-110` on this baseline. [Terminal trace](../evidence/k118-terminal.txt)

## iOS comparisons

Both rear-channel config-1 iOS windows reach a training pass. The first start selected MIPI index 0 after two separated config selections. The streaming capture selected index 7. Both issued `0x115` after the applicable `0x11B` and before `CH_START`. Intervening commands matter. Neither firmware log prints the pixel-format payload for that invocation.

Separate v11 capture records contain `0x11B {0,7}` and `0x115 {channel 0, RAW10, packing 0}`. The capture deduplicates by contents. The Android runner wraps saved records in setfile commands and skips records with sequence `0xFFFFFFFF`. Its replay count does not certify that each inner command succeeded or reconstruct a single cold start. The explicit k118 tail sends `0x51B {0,9}`, `0x515 {0}`, `0x115 {0,0}`, `0x107 {0,1}`, then `0x11B {0,7}`. An isolated swap of index 7 for 0 would leave the pixel-format question unanswered. [iOS excerpts](../evidence/ios-starts.txt) · [Android sequence](../tools/isp-k118-aux-trace.sh)

## Does pixel format reach link training?

These locations are raw offsets in the ng10 Hephaestus image identified in the [k118 build notes](../tools/k118/README.md).

| Offset | Finding |
|---|---|
| `0x1A52A–0x1A54E` | CISP `0x115` reads byte `+0x0C` as raw format and byte `+0x0D` as packing. It forwards the pair using `0x122008`, then stores both in channel words `+0x450/+0x454`, even when the call returns an error. A later dispatched command replaces the cached pair. |
| `0xC0E7C–0xC0EA8` | An internal `0x2A` consumer sets format in bits 23–16 of `object+0x184` and packing in bits 3–0 of `object+0x188`. |
| `0xB5DF6–0xB5E1A`, `0x12608` | The buffer-capacity check maps format 0 to RAW8 and 1 to RAW10. With packing zero and width 4032, the aligned row sizes are 4032 and 5056 bytes. |
| `0xB70B2–0xB70EE` | A second consumer loads the object at `+0x37C` and passes dimensions, a translated format and packing fields to virtual slot `+0x44`. The runtime target and its order relative to training are open. |
| `0x5E368`, `0x5E584`, `0x5E5A8` | Training helper, six-byte DPCD `0x202` call, and first-byte comparison against `0x77`. |

A convincing connection would identify the concrete receiver on the IMX303 path, an actual configuration write or prerequisite, and its order before training. Identifying a consumer reached only after training would eliminate that path as an explanation. Whether config selection resets the downstream value is also open.

## Two-lane mode and PHY tables

The mode index of 1, the table field `0x511=2`, the minimum-two clamp and the two status nibbles in `0x77` support a two-lane interpretation. The captured mode field alone does not measure active lanes. Both candidate PHY tables contain `0x5AF=0x0F`. A conditional four-lane path writes `0x0B`. Runtime application of a particular table and the electrical meaning of the field remain unverified.

## Reading the command map

The source image contains 665 unique pairs at file offset `0x1EAB3C`. Each pair comprises a little-endian 32-bit wire opcode and a 32-bit offset to its name. The CSV is sorted by wire opcode. A name at `0x1EAB40` is followed by the **next row's opcode**. Subtracting one from that following word appears to work within consecutive runs and fails at gaps. For example, `CH_LPDP_HS_RECEIVER_TUNING_SET` is `0x51B`; using the next row would give `0x6FF`. A name in this table identifies a protocol label. Handler availability and input contracts require separate evidence. [Command map](../evidence/cisp-opcodes.csv)
