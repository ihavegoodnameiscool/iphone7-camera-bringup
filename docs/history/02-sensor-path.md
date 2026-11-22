# D101AP (iPhone 7, t8010) ISP-to-camera-sensor path: ISP SMBSYS I2C masters, sensor power/reset/extclk GPIOs, platform/sensor identification, and Linux bring-up options

Confidence: High for the ISP MMIO/SMBSYS/GPIO/platform-record map (derived from kext instruction addresses 0x10548/0x105c4/0x10790/0x8644/0xe50c/0x196d8, the D101AP ADT, and the 2026-11-08 17:46 kernel log confirming ISP ID 0x00060020 and the PMGR+0x4000 gates); medium for the sensor part identity, I2C addresses, chip-ID value and GPIO/extclk polarity, which are explicitly marked inferred.

## Finding

VERIFIED (MMIO map): ISP MMIO is 0x205B00000..0x205C40000 (ADT isp reg base 0x5b00000 plus the arm-io 0x200000000 offset, size 0x140000; Linux DTS isp@205b00000). The four ISP I2C masters are at ISP+0x80000+0x1000*bus for bus 0..3: AppleH9CamIn::ISP_I2CInit at kext 0x10548 computes w9 = (bus<<12) + (0x80<<12) and ISP_I2CRead/Write use [this+0xd8] (fISPMemory, set at 0xa67c) plus that offset. DisableFHSi re-initializes bus 0 inline at 0x10328-0x10380. The same mapping reads ISP+0xA0000 = 0x00060020 in the 2026-11-08 17:46 boot log, confirming fISPVersion=6 and the base.

## Finding

VERIFIED (SMBSYS register layout): per-bus window offsets observed in ISP_I2CInit (0x10548-0x105b4) and DisableFHSi (0x1030c-0x10380): +0x00 command/data write port; +0x04 RX data port; +0x08 RX status with byte count in bits [15:8]; +0x14 SMSTA with bit 27 = XEN (the strings at 0x3547/0x3590/0x35ce name SMBSYS_REG_SMSTA__XEN), error bits 23/21/17 (mask 0xA20000) and jam bit 24; +0x18 and +0x1c control/error-clear; +0x30/+0x34/+0x3c timing. Init writes: +0x18=0, +0x1c=0x120 (object field [this+0x8c8] first set to 0x20, then OR 0x100), +0x30=0x10a, +0x3c=0x47104e00, +0x34=0x28145028.

## Finding

VERIFIED (SMBSYS read protocol): ISP_I2CRead at 0x105c4 takes (bus w1, addr7 w2, cmd_word w3, cmd_len w4<=2, buf x5, read_len x6<=4) and writes to +0x00 in this order: (addr7<<1)|0x100 (START+W), cmd bytes MSB-first, (addr7<<1)|0x101 (START+R), read_len|0x600 (STOP|LEN_VALID). It then polls +0x14 bit 27 (XEN) for up to 1000 iterations of 10 us (10 ms), treats (status & 0xA20000) as a slave/NACK error, writes 0x720 to +0x1c and W1C-clears +0x14 with the status value, treats bit 24 as bus jam, polls +0x08 bits [15:8] until the received count equals read_len, and reads read_len bytes from +0x04. Important quirk: the kext stores the first FIFO byte at buf[read_len-1] and the last at buf[0] (0x10730-0x10768), so either the hardware returns RX bytes in reverse (LIFO) or multi-byte values are reversed; for chip-ID probing use 1-byte reads or test both byte orders.

## Finding

VERIFIED (SMBSYS write protocol): ISP_I2CWrite at 0x10790 takes (bus, addr7, cmd_word, cmd_len<=2, value, value_len<=4) and writes the same START+W address word and MSB-first command bytes, then value bytes MSB-first with the final byte ORed with 0x200 (STOP). It returns 0 immediately; there is no +0x14 polling or error check (0x10828-0x10844). A Linux driver must add the XEN/error poll after writes because the kext relies on a following read (e.g. the VCM read-back at 0x12238) to complete/drain the transaction.

## Finding

VERIFIED (kext I2C clients and negative result): the kext never probes a camera sensor over I2C; sensor detection lives in Apple CISP firmware. Its only ISP I2C users are (a) DisableFHSi at 0x1030c: bus 0, 7-bit address 0x48, register 0, 1-byte read, accepted when (value & 0xF0)==0x50, called only when fPlatformID ([this+0x174]) == 0xF0 (0xba0c), so not on D101AP whose platform ID is 0x90; and (b) ISP_DriverInitiatedManualFocus_gated at 0x11f68: actuator IDs compared at 0x11fd8 are 0x00005842 (ADI5842, 7-bit address 0x1c, register sequence 0x02=0x05FF, 0x0f=0x0384, 0x04=0, 0x05=0, 0x06=0x400|(pos<<1), 2-byte values, at 0x12134-0x121dc) and 0x43056000 (ROHM 64305, 7-bit address 0x0c, registers 0x02/0x03 at 0x121e0-0x12238). The bus argument is the camera channel index (x24 = channel w27 + w26; x28 advances 0x498 per channel), so camera channel 0 (rear) is on SMBSYS bus 0, channel 1 on bus 1, channel 2 on bus 2.

## Finding

VERIFIED (sensor detection is firmware-side): ISP_InitialSensorDetection at 0x196d8 issues CISP_CMD_CH_INFO_GET, copies a 16-bit sensor ID from response+0x20 ([sp,#0x120]) to channel+0x106 (0x19850) and logs 'AppleH9CamIn::ISP_InitialSensorDetection - found sensor on chan %d: 0x%04X' (format string at 0x48b5). The driver passes fPlatformID [this+0x174] into the firmware init block at 0xec10; ISP_LoadFirmware_gated stores the userspace-supplied platform at 0x18c84 and selects one of eight static platform records at 0x248f8 with stride 0x1a0 (match loop 0x18c94-0x18cd0, then stores the record pointer to [this+0x130] at 0x18cd0).

## Finding

VERIFIED (platform records and D101AP sensor-type 0x90): the static table at kext file 0x248f8 has 8 records of 0x1a0 bytes; each is five 0x50-byte channel descriptors plus a 0x10-byte tail. Record 0 begins with u32 0x90, exactly the ADT isp sensor-type (raw 90 00 00 00, little-endian u32). Its channel 0 is 'rear' (u32 0x72656172), present (+0x08=1), refclock index 0 (+0x3c=0), sensor slot 0 (+0x40=0), strobe 1 (+0x44=1), module-parameter pointer 0x1150 (Apple codename Utah); channel 2 is 'front' (0x66726e74), present, refclock 2, slot 2, module pointer 0x1190 (NewHampshire); channels 1/3/4 are empty. Record 1 at 0x24a98 is platform 0x91 (D111AP iPhone 7 Plus) and adds channel 1 'tele' (0x7265746c), present, refclock 1, slot 1, module pointer 0x11d0 (Nevada). Thus sensor-type 0x90 is a platform/sensor-slot configuration ID, not a sensor part number.

## Finding

VERIFIED dispatch and INFERRED bus mapping: EnableSensor at 0x84f0 reads desc+0x40 and jumps: 0 -> focus_subdev + EnableSensor0; 1 -> EnableSensor1; 2 -> frontcam_forcepwm + EnableSensor2; 3 -> refclock only (jump table at 0x8634 decodes to 0x8544/0x8598/0x85a8/0x85e8). Combining this with the focus code (bus == camera channel): slot 0 / channel 0 (rear) is SMBSYS bus 0, slot 1 / channel 1 (tele) is bus 1, slot 2 / channel 2 (front) is bus 2. This bus assignment is inferred, not stated in the kext, but is strongly supported by the bus=channel arithmetic in the manual-focus path and by the per-channel refclock indices.

## Finding

VERIFIED (GPIO/resource map from ADT plus kext function lookups): slot 0 (rear, channel 0): shutdown GPIO 0x41 (65) via function-sensor_shutdown (kext field 0x598), extclk GPIO 0x42 (66) via function-sensor_extclk (0x5c8), PMGR ISP_SENS0 +0x130, ISP refclock register +0xC0214, PMGR clock id 0x1c. Slot 1 (tele, channel 1): shutdown GPIO 0x45 (69) via function-sensor_shutdown2 (0x5a8), extclk GPIO 0x46 (70) via function-sensor_extclk2 (0x5d0), PMGR +0x138, ISP +0xC0234, clock 0x1d. Slot 2 (front, channel 2): shutdown GPIO 0x2b (43) via function-sensor_shutdown3 (0x5b8), extclk GPIO 0x48 (72) via function-sensor_extclk3 (0x5d8), PMGR +0x140, ISP +0xC0254, clock 0x1e. Torch is GPIO 0xb0 (176) via function-torch_enable (0x630). Note the refclock index comes from desc+0x3c independently of the sensor slot in desc+0x40; they coincide on D101AP (0 and 2) but not on all platforms (e.g. platform 0x95 front uses refclock 1 with slot 1).

## Finding

VERIFIED (GPIO args and sequence, polarity partly inferred): ADT args little-endian are: function-sensor_shutdown 41 00 00 00 01 01 00 02 (pin 65, flags 0x02000101); shutdown2 45... (69); shutdown3 2b... (43); ecxtlk variants 42/46/48 (66/70/72) with the same 0x02000101 flags; function-torch_enable b0 00 00 00 01 01 00 00 (pin 176, flags 0x00000101). Flags byte 0 is 0x01 (GPIO output) for shutdown/extclk/torch versus 0x02 (peripheral) for i2c pins, so shutdown/extclk look like GPIO-mode pads with the ISP choosing one of the mux options; the exact 0x02000101 decode is inferred. EnableSensor0/1/2 (0x87e8, 0x8974, 0x89fc) drive the shutdown functions to 1 and IOSleep(5), while DisableSensor0 (0x8bfc) drives 0; a value of 1 to enable therefore implies active-low shutdown (high = run). The extclk enable path invokes the function with a NULL value pointer and a third argument pointing to constant 3 (0x86f4-0x8708), whereas the disable path drives value 0 (0x8d0c-0x8d28); this looks like a pinmux/clock-output selection rather than a simple level and is inferred. No function-sensor_reset, reset2 or reset3 properties exist in the D101AP ADT, so resetSensors() at 0xdd50 finds null AppleARMFunctions; if they existed, resetSensors(true) is called before sensor power and resetSensors(false) after, which implies active-high reset (1 = assert). resetSensors() only calls reset0 (0x5a0) and reset2 (0x5b0), not reset3 (0x5c0).

## Finding

VERIFIED (power-on sequence): power_on_hardware at 0xe50c runs: LDOControl(1) at 0xe53c; focus_ldo function [0x640] = 1 at 0xe540; EnableISPClocksAndPower at 0xe574 (gate IDs 0x18, 0x5c, 0x5d, 0x5e, optional 0x86, then 0x80..0x85; 0x87 is a fast-performance domain handled elsewhere); DART mapper setActive; setSensorClockDividers at 0xdca8 (calls conf_isp_ref0/1/2 at [0x5e0]/[0x5e8]/[0x5f0] with values from channel descriptor +0x2c, +0x7c and +0xcc, all 0 in this table); resetSensors(1) at 0xe5b4; for each present channel EnableSensorRefClockForChannel at 0x8644 (if fISPVersion >= 6 it writes 0 to ISP+0xC0214/+0xC0234/+0xC0254, then calls the extclk function) and EnableStrobePower if desc+0x44 is set; focus_subdev [0x648] = 1 at 0xe620; EnableSensor0/1/2 unconditionally at 0xe648-0xe65c; resetSensors(0) at 0xe668; enable interrupts; ISP_Init at 0xe744. The unconditional EnableSensor0/1/2 means the kext also drives the tele shutdown GPIO 69 high on D101AP even though channel 1 is absent; extclk for absent slots is not enabled because the refclock loop only visits present channels.

## Finding

VERIFIED ADT, PARTLY INFERRED semantics (PMU/LDO path): LDOControl(true) at 0xdde0 calls the present 'Lump' PMU functions: function-cam_avdd_ldo args 12 02 00 00 (PMU field 0x618), cam_avdd_ldo2 1c 02 00 00 (0x620), cam_avdd_ldo3 07 02 00 00 (0x628), then cam0_ldo 11 02 00 00 (0x5f8), then IOSleep(1); disable reverses the order. function-cam1_ldo, cam_avdd_gpio, cam_dvdd_gpio, focus_ldo and focus_subdev are absent from the D101AP ADT. All four point at /arm-io/i2c1/pmu (pmu,d2333, 7-bit 0x74), which Linux already drives via hx-pmu-i2c (16-bit register addresses, 8-bit values). The repeated XX 02 00 00 pattern suggests a register/value pair (register 0x11/0x12/0x1c/0x07, enable value 0x02, 16-bit padding), but this is inferred; the exact 'Lump' ABI is in AppleARMPlatform, not in this kext, so the PMU registers should be read before writing.

## Finding

VERIFIED on hardware (sub-block gates): the newest boot log (logs/diag-20261108-174636-12961/kernel.log, 17:46:47) shows hx-isp reading PMGR+0x4000..0x4028 as 00000b00/00000b00/00000b00/00000300/00000300/00000244 before power-on and logging successful pwrstate transitions (0x...3ff then 0x1000...ff) for all six; a later dump reads 0x000000ff at each. The older 0x500 offsets were a bug and timed out with reads of 0. The kext itself does not write these gates: start at 0xad08 creates an IOMemoryDescriptor for physical 0x20E084000 (size 0x4000), DART-maps it, and passes the translated address to the firmware at ISP_Init 0xf314; the six registers are normally firmware-owned pipeline-block gates, not SMBSYS I2C prerequisites.

## Finding

PARTLY VERIFIED (sensor parts, addresses, chip IDs): platform ID 0x90 identifies the D101AP iPhone 7 configuration, not the die. Neither the 183-node ADT nor the kext contains sensor nodes, IMX strings, sensor I2C addresses or raw sensor chip-ID constants; the firmware reports an Apple sensor index (the 16-bit value in 'found sensor on chan %d: 0x%04X'), which need not equal the raw chip ID. Public teardown/community data (not local artifacts) identifies the iPhone 7 12 MP rear sensor as Sony IMX315 (1/2.93 inch, 1.22 um, stacked Exmor RS; also used in 6s/8/X) and the 7 MP front as a Sony 1.0 um stacked Exmor RS with no publicly confirmed IMX number; mark both inferred. Plausible probe targets, all inferred: 7-bit addresses 0x10 (8-bit 0x20, most likely), 0x1a (0x34) and 0x36 (0x6c is the 8-bit form of 0x36, do not shift twice), plus module EEPROM 0x50; chip-ID registers 0x0000 and 0x0016, 16-bit MSB-first, with 0x0315 a plausible IMX315 value but not confirmed by any public datasheet. The Sony register map is NDA-only, so the readback value must be interpreted empirically.

## Finding

OPTION (a), CISP firmware path: the kext documents the complete host-side ABI: ISP_LoadFirmware/ISP_LoadSetfile/ISP_LoadDataFile user clients, IPC channels TERMINAL, BUF_H2T, BUF_T2H, IO_T2H, DEBUG and SHAREDMALLOC, shared-memory surfaces, CISP_CMD_START, CISP_CMD_CH_INFO_GET and CISP_CMD_CH_SET_FILE_LOAD, DART-ISP, interrupts 108-111, ISP CPU boot and firmware heap. Missing pieces: the CISP firmware blob and the per-sensor setfiles/data files (they are userspace/iOS filesystem data, not in the kext or ADT), and a Linux port of the CISP host driver. First testable milestone: boot the firmware and observe ISPCPU Ready plus the second interrupt and a successful CH_INFO_GET that returns sensor IDs; this is possible only after the firmware blob and setfiles are obtained (out of scope here because the phone/filesystems must not be touched). The sensor power sequence above must also be replicated before firmware detection.

## Finding

OPTION (b), direct sensor path: missing pieces are an SMBSYS I2C driver (none exists in the tree; the AP i2c0-3 controllers are unrelated), sensor rail/GPIO/extclk control, the IMX315/Apple module register init sequence and calibration, and the hard blocker: programming the ISP's MIPI CSI-2 receiver, pixel pipeline and DART DMA. AppleH9CamIn does not contain CSI receiver or sensor-init register sequences because the CISP firmware owns them; only the firmware-load/IPC/IOMMU plumbing is in the kext. First testable milestone: a read-only chip-ID probe over SMBSYS after powering the sensor, which needs no firmware. Recommendation: run option (b)'s chip-ID probe now as a low-risk diagnostic (it is executable with the current kernel), but treat option (a) as the only realistic route to actual images unless the ISP CSI receiver can be reverse-engineered; option (b) alone cannot reach capture with the current artifacts.

## Finding

VERIFIED current Linux state and probe feasibility: the 17:46 boot already powers ISP_SYS, ISP_SENS0/1/2 and the six PMGR+0x4000 sub-block gates and reads ISP ID 0x00060020; pinctrl-hx-gpio and hx-pmu-i2c are present; AP i2c0-3 are separate from the sensor bus; Android currently runs an emulated/fake camera. There is no SMBSYS I2C driver and no camera power consumer in the DTS. A probe driver can immediately ioremap ISP+0x80000..0x83fff, program bus 0 and/or 2 with the init constants above, and read a candidate address/register without firmware. GPIO 65/69/43 are unused in the DTS and can be driven high; GPIO 66/70/72 can be set to pinctrl 'periph' (the current driver only sets the PERIPH bit, so the iOS config value 3 may also require the GRP bits 16-18, which would need a pinctrl extension). Camera LDOs must be enabled through PMU D2333 at i2c1 0x74 before an ACK is likely; if the sensor NACKs without MCLK, the missing extclk/PMGR CPSI ref-clock PLLs (clk-hx-pmgr implements only simple gates and the touch clock, not ISP_SENSOR0/1/2_REF ids 0x1c/0x1d/0x1e) are the next gap.

## artifacts

work/kernel/research/ios/AppleH9CameraInterface

## artifacts

work/kernel/research/ios/DeviceTree.d101ap.adt

## artifacts

work/kernel/research/ios/adt_dump3.txt

## artifacts

work/kernel/research/ios/isp_node_summary.txt

## artifacts

logs/diag-20261108-174636-12961/kernel.log

## artifacts

upstream/work/kernel/isp/hx-isp.c

## artifacts

sandcastle-src:/src/linux-sandcastle/drivers/platform/hx/hx-isp.c

## artifacts

sandcastle-src:/src/linux-sandcastle/drivers/pinctrl/pinctrl-hx-gpio.c

## artifacts

sandcastle-src:/src/linux-sandcastle/drivers/clk/clk-hx-pmgr.c

## artifacts

sandcastle-src:/src/linux-sandcastle/drivers/iommu/hx-dart-iommu.c

## artifacts

sandcastle-src:/src/linux-sandcastle/arch/arm64/boot/dts/hx/hx-h9p-d101.dts

## next_steps

Implement drivers/i2c/busses/i2c-hx-isp.c (or extend hx-isp) exposing the four SMBSYS buses at ISP+0x80000+0x1000*n with reg window 0x205b80000 size 0x4000 (overlapping ioremap is allowed, as hx-isp already does): per-bus init +0x18=0, +0x1c=0x120, +0x30=0x10a, +0x3c=0x47104e00, +0x34=0x28145028; i2c_algorithm master_xfer using START=0x100, STOP=0x200, length-valid=0x400, read bit 0x1; 7-bit addresses with (addr<<1); up to 2 command bytes and 4 read bytes; poll +0x14 bit 27, decode/clear 0xA20000 and bit 24, and poll +0x08 [15:8] for RX count; add an explicit write-completion poll that the kext lacks.

## next_steps

Add a small camera-power provider or DTS properties: shutdown-gpios = <&gpio 65 0>, <&gpio 69 0>, <&gpio 43 0> (drive all three high to match the kext, even though only 65 and 43 are used on D101AP), extclk pinctrl states for gpio 66/70/72 with function 'periph', and optional PMU LDO children on the d2333 node at i2c1 address 0x74. First read the raw pin registers at 0x20f100000 + pin*4 and the PMU registers to see what iBoot left, then drive only the rear slot (65 for shutdown, 66 for extclk) for the first probe.

## next_steps

Decode the PMU 'Lump' ABI before writing: read D2333 registers 0x11, 0x12, 0x1c, 0x07 (and the related control registers) over i2c1 0x74 read-only; if the pattern matches the inferred register/value pair (value 0x02 enables), add hx,i2c-pmu-switch or a small regmap driver to enable all four present camera rails in the same order as LDOControl: avdd (0x12), avdd2 (0x1c), avdd3 (0x07), then cam0 (0x11), with a 1 ms delay.

## next_steps

Write the read-only probe: for bus 0 (rear, inferred) and bus 2 (front, inferred), scan 7-bit addresses 0x10, 0x1a, 0x36 and 0x50, reading 1 byte at registers 0x00 and 0x16 and also a 2-byte read at 0x0000/0x0016; log raw FIFO bytes and both interpretations (natural and reversed) because the kext fills multi-byte buffers backwards. Include the known-good control transaction bus 0 address 0x48 register 0 (DisableFHSi) to exercise error handling, but note it is only expected on platform 0xF0.

## next_steps

If a stable chip ID is found, record bus/address and compare with the IMX315 expectation 0x0315 (and with any second ID); then perform a harmless register write/read test (e.g. IMX standby/stream control) to prove control, and search for a public or reverse-engineered IMX315 init sequence. If no ID is found, iterate power: first enable the four PMU LDOs, then extclk pinmux (try pinctrl periph, then raw pin register writes with GRP bits 16-18 set to 3), then check whether the PMGR CPSI ref clocks are running by reading ISP+0xC0214/0xC0234/0xC0254 and the PMGR PLL state.

## next_steps

In parallel evaluate option (a): locate the CISP firmware and iPhone 7 setfiles/data files in the user's iOS 15.5 installation (outside this no-touch task), then port the ABI from AppleH9CamIn: ISP_LoadFirmware into a shared surface, ISP_Init/ISP_LoadSetfile, the TERMINAL/BUF_H2T/BUF_T2H/IO_T2H/DEBUG/SHAREDMALLOC IPC queues, CISP_CMD_START/CH_INFO_GET/CH_SET_FILE_LOAD, IRQ 108-111, and the 0x20e084000 sub-block window handoff. First milestone is firmware boot plus a CH_INFO_GET sensor-ID report.

## next_steps

Add the DART-ISP node for the existing hx,dart IOMMU driver (dart-isp at 0x205b28000, size 0x40000, compatible hx,dart) and a media/V4L2 skeleton only after either firmware boot or a sensor init sequence exists; do not spend time programming the undocumented CSI-2 receiver until then.

## next_steps

Keep the sub-block gate writes in hx-isp but make them reversible/optional: the firmware expects to own the 0x20e084000 window, so restore the six PMGR+0x4000 registers or power-cycle before any future CISP firmware load.

## risks

Sensor I2C addresses (0x10/0x1a/0x36) and the IMX315 part number are not verified from local artifacts; NACKs or an unexpected ID are likely, and 0x6c must be treated as the 8-bit form of 7-bit 0x36, not shifted again.

## risks

The SMBSYS read path fills multi-byte buffers in reverse order in the kext; the true FIFO order is unknown until hardware testing, so a 2-byte chip ID could be misread unless both byte orders are checked.

## risks

Extclk generation is not implemented in Linux: clk-hx-pmgr lacks the PMGR CPSI/PLL support for ISP_SENSOR0/1/2_REF (clock ids 0x1c/0x1d/0x1e), and the pinctrl driver only sets the PERIPH bit without the possible GRP function bits; the sensor may not respond to I2C without MCLK.

## risks

The PMU D2333 'Lump' argument encoding (register/value/padding) is inferred; writing guessed camera-LDO registers could disturb unrelated rails, so read-first and narrow switch drivers are required.

## risks

Driving the camera shutdown/extclk GPIOs and PMU rails from Linux can conflict with any future Android camera HAL or iOS-style power management; ownership and cleanup must be defined before enabling them persistently.

## risks

Option (a) is blocked on obtaining Apple's CISP firmware and per-sensor setfiles; extracting them from the phone is outside this task's no-touch constraint and has legal/ethical implications. Without them the firmware path cannot be tested.

## risks

Option (b) cannot reach image capture with the current artifacts: the kext contains no CSI-2 receiver or ISP pipeline register sequences, so the hard blocker is undocumented hardware, not just the sensor driver.

## risks

Enabling the PMGR+0x4000 sub-block gates from Linux while the ISP firmware is not running is safe today, but a later firmware load expects to own that window; leaving the gates in a Linux-forced state could break or confuse the firmware until a reset/power-cycle.
