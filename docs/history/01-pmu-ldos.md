# D2333/ApplePMU camera LDO rails for the iPhone 7 (D101AP, t8010) — ADT function decode, PMU register map, and Linux implementation

Confidence: high for the ADT decode, the D2333 ldo_D2333 table, the four enable registers (0x031a/0x031b/0x0309/0x0311, mask 0x01) and the I2C bus/address (i2c1, 0x74, 16-bit big-endian register, 8-bit data), which are verified by disassembly plus two independent cross-checks and by a live RTC read on the phone; medium-high for runtime iOS-version applicability (PMU kext is iOS 10.0/T8010 and the on-device kext was not readable without touching the phone)

## Finding

ADT function-property encoding (verified from DeviceTree.d101ap.adt): value = 4-byte provider phandle (00 00 00 4f, big-endian, matching the PMU node's AAPL,phandle 0x4f) + 4-byte fourcc stored as a little-endian OSType + args. The camera records are 12 bytes: bytes 4-7 are 4c 75 6d 70 ('Lump' in a byte dump, which is OSType 'pmuL' = 0x706d754c) and bytes 8-11 are the LDO record (u8 index, u8 options, u16 LE voltage).

## Finding

Four D101 camera Lump records, with exact ADT file offsets (property data starts at the listed offset): function-cam_avdd_ldo @0x16a74 = 00 00 00 4f 4c756d70 12 02 00 00 (index 0x12, options 0x02, voltage 0); function-cam_avdd_ldo3 @0x16c04 = ...07 02 00 00 (0x07); function-cam0_ldo @0x16cc4 = ...11 02 00 00 (0x11); function-cam_avdd_ldo2 @0x16f10 = ...1c 02 00 00 (0x1c)./nThese are NOT PMU register addresses: 0x211/0x212/0x21c/0x207 are the packed (index, options=0x02, voltage=0) record. The prior recon's 'register' reading is therefore wrong.

## Finding

The other three names the H9 kext references (function-cam1_ldo, function-cam_avdd_gpio, function-cam_dvdd_gpio) do not exist anywhere in the 144,312-byte D101 AP ADT (searched the whole tree; only the four Lump records above exist). AppleH9CamIn::start creates all seven unconditionally at 0xa880-0xa904 (strings at file offsets 0x1be0/0x1bf2/0x1c04/0x1c1b/0x1c32/0x1c48/0x1c5f), but every use in LDOControl is NULL-guarded (cbz x0 at 0xde0c/0xde2c/0xde4c/0xde6c/0xde8c/0xdeb0/0xdedc in the enable path and 0xdf0c/0xdf2c/0xdf50/0xdf70/0xdf90/0xdfb0/0xdfd0 in the disable path), so on D101 only cam_avdd_ldo, cam_avdd_ldo2, cam_avdd_ldo3 and cam0_ldo are actually driven. Topology of the front camera power is therefore not established by this ADT (inferred: front sensor shares rails or is powered elsewhere).

## Finding

ApplePMU kext is not in the local artifacts. The exact iOS file to read is /System/Library/Extensions/AppleD2333PMU.kext/AppleD2333PMU (Info.plist IONameMatch pmu,d2333). For this analysis I fetched that 172,696-byte iOS 10.0/T8010 unstripped binary read-only from userlandkernel/ios-unstripped-kexts, commit 96ca2b7f012ab20cf0274ea593d0e9a03f576764, path kexts/10.0/T8010/AppleD2333PMU.kext/AppleD2333PMU, git blob e7559d4bb16911147ef7d2e8e02f654c4ed10b0a. The local AppleH9CameraInterface is bit-identical to that repo's e07f0e44a3e7e61d76042250925bf6c21598a2cb (git blob sha of the local file matches), so the PMU driver is from the same kext set.

## Finding

D2333 LDO map (verified disassembly): local symbol __ZL9ldo_D2333 at 0xfa4 (__TEXT,__const, 34 x 12-byte entries, 0xfa4-0x113b). Entry fields: +0 u16 min_mV, +2 u8 step_mV, +3 u8 max_steps, +4 u8 voltage_mask, +5 u8 special (only index 5), +6 u16 voltage_reg, +8 u16 enable_reg, +0xa u8 enable_mask. AppleD2333PMU::_setLDO at 0x8474 bounds index to <=0x21 (cmp at 0x84dc) and uses AppleDialogPMU::_readRegs/_writeRegs via vtable +0x5a8/+0x5b0 (calls at 0x8660/0x86a8).

## Finding

Exact camera-rail map from the table: cam0_ldo index 0x11 (ldo18) -> enable register 0x031a, mask 0x01; voltage register 0x3200, mask 0xff, min 650 mV, step 5 mV, 255 steps. cam_avdd_ldo index 0x12 (ldo19) -> enable 0x031b, mask 0x01; vreg 0x3300, mask 0xff, 650 mV/5 mV. cam_avdd_ldo3 index 0x07 (ldo8) -> enable 0x0311, mask 0x01; vreg 0x2800, mask 0xff, 2400 mV/5 mV. cam_avdd_ldo2 index 0x1c (ldo29) -> enable 0x0309, mask 0x01; vreg 0x1801, mask 0x00, 1600 mV/10 mV (no programmable field). Note the table is not a formula: index 28 uses 0x0309, not 0x030a+28.

## Finding

Enable/disable semantics (verified from _setLDO 0x863c-0x86ac): read one byte from enable_reg, value = (old & ~enable_mask) | (enable ? enable_mask : 0), write one byte back. All four camera rails use mask 0x01, active-high (1 = on, 0 = off). No delay is encoded per rail in the ADT; LDOControl does IOSleep(1) (1 ms) after the group at 0xdef8-0xdefc, and power_on_hardware does a second IOSleep(1) at 0xe56c.

## Finding

ADT options byte 0x02 semantics (verified from AppleD2333PMULDOFunction::callFunction at 0x97d0 and initWithTargetDataAndSymbol at 0x98b0): bit1 = fixed-voltage mode (out must be NULL; a nonzero voltage/default-enable with bit1 set is rejected as 'illegal device tree options'); bit0 = initial enable (0 for these records); bit7 = placeholder (skip hardware). init calls _setLDO(index, 0, 0, 0) at 0x9954, i.e. it actively clears the enable bit at function creation. callFunction reads in[0] as the enable boolean and passes voltage 0 for these records.

## Finding

Cross-validation 1 (touch): function-power_ldo on /device-tree/arm-io/spi2/multi-touch has data at ADT 0x1020c = 00 00 00 4f 4c756d70 1e 02 00 00 (index 0x1e = 30). ldo_D2333[30] gives enable register 0x031f, mask 0x01 - exactly the existing Linux DTS node touch_pwrsw@31f { reg = <0x31f>; mask = <0x1>; enable = <0x1>; } in hx-h9p-d101.dts. This independently validates both the index field and the register table.

## Finding

Cross-validation 2 (PMU GPIO): AppleD2333PMU::index2GPIOAddress at 0x86dc maps index <=0x11 to 0x900+2*index and 0x12..0x14 to 0x8c1+6*index (max 0x14). The existing pmu_gpio@900 node's reg-offs <0x00 0x02 ... 0x20 0x27 0x2d 0x33 0x39> matches exactly (0x27=0x927-0x900 etc.), so the fetched kext is the same register model the Corellium Linux port was built from.

## Finding

I2C bus/address (verified): i2c1 controller at 0x20a111000 (ADT i2c1 reg bytes 00 10 11 0a -> 0x0a111000; Linux i2c1@20a111000). PMU node compatible pmu,d2333 has ADT reg bytes 74 00 00 00 c4 09 00 00, i.e. address 0x74; Linux DTS uses pmu@74. hx-pmu-i2c.c configures hx_pmu_i2c_d2333_info { .reg_bits = 16, .val_bits = 8 }; driver/base/regmap/regmap-i2c.c lines 204-205 default reg/value endianness to REGMAP_ENDIAN_BIG, so register 0x031a goes on the wire as 0x03 0x1a with one data byte, and i2c-hx.c sends (msg->addr << 1) (0xE8). Not 0x34/0x35 - no local evidence supports those addresses.

## Finding

The address and register order are proven on the actual phone: logs/isp-dmesg.txt and logs/diag-20261107-225543-51894/kernel.log show 'rtc-hx-pmu-i2c 20a111000.i2c1:pmu@74:rtc@502: registered as rtc0' and 'setting system clock to 2026-11-08T17:29:05 UTC'. A read of the six-byte RTC at register 0x502 on this exact client produced the correct wall clock, so the 16-bit big-endian register path and the 0x74 client address are working.

## Finding

AppleH9CamIn ordering (verified addresses): LDOControl(true) at 0xdde0 calls the AppleARMFunction vtable+0x78 with a pointer to an int (value = [x19+0x94] XOR 1; [x19+0x94] is set by boot-arg 'camDisableLDO', parsed at 0xaed8-0xaf10). Order is avdd_ldo (ivar 0x618), avdd_ldo2 (0x620), avdd_ldo3 (0x628), avdd_gpio (0x608), dvdd_gpio (0x610), cam0_ldo (0x5f8), cam1_ldo (0x600), then IOSleep(1). Disable order is the reverse: 0x5f8, 0x600, 0x618, 0x620, 0x628, 0x608, 0x610. power_on_hardware (0xe50c) does LDOControl(true) at 0xe53c, then sphere_buck_mode=1 at 0xe540-0xe560, IOSleep(1) at 0xe56c, then EnableISPClocksAndPower at 0xe574, setSensorClockDividers, resetSensors(true). power_off_hardware (0xb9c0) does DisableISPClocksAndPower at 0xbb30, sphere buck off at 0xbb34, LDOControl(false) at 0xbb64.

## Finding

The 'Rump' records decode via AppleD2333PMURegisterAccessFunction (callPlatformFunction selects 'pmuR' = 0x706d7552 at 0x6ad8 and instantiates vtable 0x111a0): u32 at data+8 is (register << 16) | flags; op bits[1:0]=0 means modRegE(reg, value, mask) with byte pairs at +0xc/+0xd (arg 0) and +0xe/+0xf (arg 1). function-sphere_buck_mode data at ADT 0x16ee0 = 00 00 01 19 68 ff c8 ff writes PMU register 0x1901 = 0x68 (off) or 0xc8 (on), mask 0xff; function-frontcam_forcepwm data at 0x16b38 = 00 00 0f 16 03 03 02 03 writes PMU register 0x160f = 0x03 or 0x02, mask 0x03. The former is part of iOS's ISP power-on sequence (0xc8 before gates; 0x68 after gates).

## Finding

Minimal Linux design (proposed): model each rail with the existing hx,i2c-pmu-switch driver under pmu@74 (reg 0x031b/0x0309/0x0311/0x031a, mask 0x01, enable 0x01), not as regulator-fixed (fixed regulators would never touch the PMU bits and would leave the sensors unpowered). Add cam-avdd/cam-avdd2/cam-avdd3/cam0 supply phandles on isp@205b00000, and in hx_isp_probe get them with devm_regulator_bulk_get and enable them in the order cam-avdd, cam-avdd2, cam-avdd3, cam0 before the hx_isp_gate_on loop; add a devm action that disables them after the gates are turned off on teardown. The exact per-rail I2C sequence is: S 0xE8 0x03 0x1a Sr 0xE9 [v] P, then S 0xE8 0x03 0x1a (v & 0xfe) | 0x01 P (regmap_update_bits does exactly this read-modify-write; hx-pmu-i2c-pwrsw.c's regulator_enable_regmap/disable_val already implement it).

## Finding

Polarity/ordering/policy constraints: (a) never write the voltage registers 0x3200/0x3300/0x2800/0x1801 - the DT records mark these rails fixed-voltage (options bit1) and iOS never programs them; the target voltages are board/OTP-defined, and wrong codes can over/under-volt a sensor. (b) active-high enable bit 0; do read-modify-write of bit 0 only (0x030f is shared between LDO6 bit0 and LDO34 bits1-3, but none of the camera rails use it). (c) rails must be on before PMGR gates on power-up and off after gates on power-down; sensor shutdown/extclk GPIOs (SoC GPIO 0x41/0x45/0x2b and extclk 0x42/0x46/0x48, phandle 0x19, not PMU) must be held in shutdown while the rails come up. (d) these are sensor-only rails: do not enable them at boot or leave them on with no sensor attached; gate the enable behind a DT flag or the future sensor driver's probe.

## Finding

Confidence and caveats: the ADT decode, the PMU table, the four enable registers and the I2C address/format are verified by disassembly plus two independent cross-checks (touch 0x31f and the pmu_gpio offsets) and by the live RTC read on the phone. The PMU table used is from the iOS 10.0/T8010 AppleD2333PMU; if the phone's runtime iOS version ships a different PMU kext, re-read /System/Library/Extensions/AppleD2333PMU.kext/AppleD2333PMU (read-only) and re-diff ldo_D2333 at 0xfa4. The rail-to-sensor physical mapping (which AVDD feeds which sensor) and the front-camera topology are inferred from names/absence, not proven by this ADT.

## artifacts

work/kernel/research/ios/DeviceTree.d101ap.adt

## artifacts

work/kernel/research/ios/AppleH9CameraInterface

## artifacts

/tmp/pmu_dl/AppleD2333PMU

## artifacts

/tmp/pmuwork/pmu.dis

## artifacts

/tmp/pmuwork/camera_map.py

## artifacts

/tmp/pmuwork/ldo_table.py

## artifacts

/tmp/pmuwork/adt_offsets.py

## next_steps

Patch /src/linux-sandcastle/arch/arm64/boot/dts/hx/hx-h9p-d101.dts (in the sandcastle-src Docker volume; the file used by the phone build): inside pmu: pmu@74 (line 467, after touch_pwrsw@31f at line 486) add four children exactly like the existing switch nodes: cam_avdd_ldo@31b { compatible = "hx,i2c-pmu-switch"; reg = <0x031b>; mask = <0x01>; enable = <0x01>; }; cam_avdd_ldo2@309 { reg = <0x0309>; mask/enable <0x01>; }; cam_avdd_ldo3@311 { reg = <0x0311>; ... }; cam0_ldo@31a { reg = <0x031a>; ... }. No kernel driver is needed for the regulators themselves - hx-pmu-i2c-pwrsw.c already supports them.

## next_steps

Add supply phandles to isp: isp@205b00000 (line 407): cam-avdd-supply = <&cam_avdd_ldo>; cam-avdd2-supply = <&cam_avdd_ldo2>; cam-avdd3-supply = <&cam_avdd_ldo3>; cam0-supply = <&cam0_ldo>;. These names must match the supply strings used by the consumer (devm_regulator_bulk_get looks up '<name>-supply').

## next_steps

Patch /src/linux-sandcastle/drivers/platform/hx/hx-isp.c: include <linux/regulator/consumer.h>; in hx_isp_probe, after the second devm_ioremap() and before the hx_isp_gate_on loop, allocate a devm_kcalloc'd regulator_bulk_data array with supplies {"cam-avdd","cam-avdd2","cam-avdd3","cam0"}, call devm_regulator_bulk_get() (propagate -EPROBE_DEFER so the PMU pwrsw devices can probe first), and if the ISP node has a new boolean hx,power-sensor-rails, call regulator_bulk_enable() in that order (avdd, avdd2, avdd3, cam0) and register devm_add_action_or_reset(dev, disable_action, supplies). Keep the flag off by default so the rails are not powered with no sensor attached.

## next_steps

Rebuild the D101 DTB and kernel and boot. Verify with dmesg that the four hx,i2c-pmu-switch regulators probe under 20a111000.i2c1/pmu@74 and that hx-isp enables them before the 'gate ISP_SYS ... on' lines. Read back 0x031a/0x031b/0x0309/0x0311 through the PMU regmap (regmap debugfs or a dev_info readback in hx-isp) and expect 0x01 after enable and 0x00 after disable; each register is a 1-byte value with bit0 only.

## next_steps

For full iOS sequence parity, also write PMU register 0x1901 = 0xc8 (via modReg mask 0xff) after the LDOs and before the gates on power-up, and 0x1901 = 0x68 after the gates are off on power-down (decoded from function-sphere_buck_mode / AppleD2333PMURegisterAccessFunction at 0xa3a8-0xa4c8). The sensor shutdown/extclk SoC GPIOs (0x41/0x45/0x2b, 0x42/0x46/0x48) should be driven in the same sequence when the sensor driver is added.

## next_steps

If on-device verification is wanted (the user reports adb works now), extract nothing and write nothing to the phone's filesystems; a read-only readback of the four enable registers after a controlled enable would confirm the map, but this task deliberately did not touch the phone. If a different iOS version is suspected, read /System/Library/Extensions/AppleD2333PMU.kext/AppleD2333PMU read-only from the phone's iOS system partition and diff the 0x198-byte table at 0xfa4 against the iOS 10.0/T8010 copy used here.

## risks

Version mismatch: the ldo_D2333 table used here is from the iOS 10.0/T8010 AppleD2333PMU (git blob e7559d4b...); if the phone's iOS runtime ships a different AppleD2333PMU with a rebuilt table, the index->register mapping could differ. Mitigation: the touch 0x31f and PMU GPIO cross-checks match the Corellium Linux DT, and the D2333 table is chip-specific, but re-diff against the on-device kext if possible.

## risks

Voltage registers 0x3200/0x3300/0x2800/0x1801 must not be written: the ADT records are fixed-voltage (options 0x02) and iOS never programs them; arbitrary codes can over/under-volt the sensor rails or violate the PMU's OTP-defined defaults.

## risks

Enabling these sensor-only rails at boot or with no sensor attached biases the camera flex/connector and wastes power; the kext only enables them inside the ISP power-on sequence. Gate the enable behind a DT flag/sensor probe and disable on ISP power-off or driver unbind (the current hx-isp probe never powers gates off).

## risks

Read-modify-write hazards: preserve the other bits in the enable registers (mask 0x01 only). Registers such as 0x030f are shared between multiple LDOs; the camera registers 0x0309/0x0311/0x031a/0x031b are single-bit but still require RMW, which hx-pmu-i2c-pwrsw.c does via regmap_update_bits.

## risks

Ordering: the kext enables AVDD LDOs before cam0/cam1 and PMGR gates after the rails; on power-down it turns gates off first and disables cam0/cam1 before the AVDDs. regulator_bulk_disable reverses the array (cam0, avdd3, avdd2, avdd), which differs from the kext's AVDD order; if strict sequencing matters, disable individually in the kext order (cam0, avdd, avdd2, avdd3).

## risks

Probe ordering: devm_regulator_bulk_get can return -EPROBE_DEFER because the hx,i2c-pmu-switch platform devices are created by the i2c1 PMU driver; hx_isp_probe must propagate that instead of failing permanently, or the ISP may probe before the regulators exist.

## risks

Front-camera topology remains unresolved: cam1_ldo/cam_avdd_gpio/cam_dvdd_gpio are absent from this D101 ADT, so do not fabricate nodes for them on this product; the front sensor's power source is not established by the local evidence.

## risks

The local ADT is the AP/boot device tree (root /device-tree); if the phone's runtime device tree differs (for example a later iOS DT adds function properties), re-extract and re-check rather than assuming the four-rail set is complete.
