# iPhone 7 camera bring-up on Android 17

The goal is a first frame from the rear Sony IMX303 on an iPhone 7 (D101AP, Apple A10/T8010) running Android 17 with Project Sandcastle. Linux boots the H9 ISP, communicates with the sensor and reaches LPDP link training. **Android has yet to produce a camera frame.**

On k118 the firmware requested six DPCD bytes at `0x202`, reached the AUX copy callback and compared a first byte of zero with `0x77`. Training failed. The trace records the destination bytes and the callback return. It leaves the actual transfer length unknown. [Terminal trace](evidence/k118-terminal.txt) · [Current findings](docs/findings.md)

## Where to help

**Does the raw pixel format reach the receiver before link training?** The Android host sends RAW8 in its explicit startup sequence. A captured iOS packet requests RAW10. The firmware uses this field to size raw buffers. A useful next result is the concrete receiver target at the virtual call at `0xB70EE`, its caller on IMX303 start and its execution order relative to the training helper at `0x5E368`. Both positive and negative findings are useful. [Evidence and offsets](docs/findings.md#does-pixel-format-reach-link-training) · [Open issues](https://github.com/ihavegoodnameiscool/iphone7-camera-bringup/issues)

## Repository guide

| Material | Entry point |
|---|---|
| Linux host driver, D101 device tree and DART IOMMU source | [Kernel integration](kernel/README.md) |
| Training results across k115–k118 and matched iOS start windows | [Run counts](evidence/training-runs.csv) · [iOS excerpts](evidence/ios-starts.txt) |
| 665 wire opcodes and their firmware names | [Command map](evidence/cisp-opcodes.csv) |
| k118 trace assembly, linker layout, builder, disassembly and verification | [Instrumentation](tools/k118/README.md) |
| Actual Android host ordering, clock configuration and replay loop | [k117 runner](tools/isp-k117-apple-refclk.sh) · [k118 runner](tools/isp-k118-aux-trace.sh) |
| Earlier driver, sensor, rail, mailbox and firmware work | [Lab notebook through k77](docs/history/k33-k77.md) · [Early research](docs/history/) |

Most review can be done from the text and source here without a phone. The host runners are records of experiments with a prepared lab device, kernel, firmware and private setfile collection. Some register reads previously stalled the application processor. Contributors can compare the supplied traces and file an issue with the image hash, file offsets, observations and the conclusion they support.

This repository contains source and selected diagnostic evidence. Apple firmware, kernelcaches, setfile blobs, device images and private dumps are excluded. See [provenance and licensing](NOTICE.md).
