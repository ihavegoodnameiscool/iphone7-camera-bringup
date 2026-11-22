# AppleH9CamIn ISP firmware load + CISP bring-up, reconstructed instruction-by-instruction from AppleH9CameraInterface 2.24.0 (arm64, arm64e-free), for a Linux t8010 (D101AP) driver

Confidence: high for the host-side reconstruction: every MMIO offset/value, instruction address, mailbox magic, SHA-256 constant, parameter-block field, channel-table field and IOProcessorChannel algorithm was read directly from the instruction stream of the supplied kext (addresses == file offsets in this Mach-O). The IOProcessor and DeviceMemoryManager implementations turned out to be statically linked into the kext (0x1d1fc-0x1dd58), so the transport is not an AppleARMPlatform unknown. Confidence is medium for the semantic names of CISP opcodes 0x03/0x10/0x11 and for the exact meaning of the 0x100000 MMU register values, and medium for the firmware-side half of the slot-parity/index protocol (inferred from the symmetric host implementation). Everything marked [I] is explicitly inferred.

## Finding

[V] Method/artifact: all numbers below were read from work/kernel/research/ios/AppleH9CameraInterface with llvm-objdump -d --macho --arch=arm64 --no-show-raw-insn. This Mach-O has __TEXT_EXEC __text VMA 0x8000..0x1ddc4 and VMA==file offset for the whole __TEXT, so every instruction 'address' cited is also a file offset. [V]=verified in the instruction stream, [I]=inferred from strings/context.

## Finding

[V] Object field map used throughout (this=AppleH9CamIn): 0x89=powered, 0x8b='FirmwareStarted', 0x8c='IRQ processing enabled during init', 0x8d='deInit in progress', 0x90=u32 camLogging/debug-flags word (byte 0x91 is its second byte; bit 0x400 in the word = firmware-logging surface), 0x95=camDisableTimeouts, 0x96=camISPInitFailDebug, 0x97=camDebug, 0x98=amfi_allow_any_signature, 0x99=IPC channels valid, 0x9a=camPanicOnISPOverflow, 0x9c=fISPVersion=(readl(ISP+0xA0000)>>16), 0xa0=camFWArg0, 0xd8=ISP MMIO base VA, 0xe0=ISP window length, 0xe8=firmware buffer size (default 0x600000, only raisable via boot-arg camFWBufSize), 0xec=logging surface size 0x10000, 0x10c=DeviceMemoryManager offset of IPC queue, 0x110=offset of the 0x74 init-params block, 0x130=platform-info table entry, 0x138=firmware IOSurface params, 0x140=full-res lens-shading surface params, 0x148=firmware-logging surface params, 0x150=0x18000 IPC arena params, 0x158/0x160/0x168=PMGR+0x4000 sub-block window descriptor/DMACommand/DART address, 0x174=platformID, 0x178/#channels and 0x180=channel array (stride 0x498), 0x728=OSSet pending command descriptors, 0x740=OSArray override-NVM entries, 0x764=unit-test-firmware flag, 0x765=fullStatsMode flag, 0x768/0x770=firmware channel-table host copy/size, 0x778..0x877=IOProcessorChannel*[32], 0x878=numIPCChannels, 0x87c=ipcQueueSize, 0x880..0x898=named channel indices.

## Finding

[V] H9ISPSharedMemorySurfaceParams (built in AppleH9CamIn::AllocateSharedMemorySurface, 0x9750-0x9c6c, returned at *pp): +0x00 u32 size; +0x08 IOSurface*; +0x10 u64 DART/ISP address (32-bit value zero-extended, produced by IODMACommand OutputLittle32); +0x28 u64 host VA of the mapping; +0x30 IODMACommand*; +0x38 u32 tag; +0x3C =1. IOSurface dictionary (keys at __cstring 0x13b6/0x13c5/0x13d5/0x13ea/0x13fd/0x1402/0x1417/0x142a/0x143c): IOSurfaceWidth=0x40, Height=0x40, BytesPerRow=0x40, AllocSize=requested size, PixelFormat='yuvs', CacheMode=0, optional IOSurfaceIsGlobal and IOSurfaceUseReserve. DART mapping via IODMACommand::withSpecification(maxAddressBits=0x20, mapper=[0xf8]); on failure it calls IOMapper 'cacheFlushInactive' and retries (0x9d68-0x9df0). The 0x20000/0x201e8 IOProcessor and 0x1d8e8 DeviceMemoryManager code are *inside this kext*, not the provider.

## Finding

[V] start() (0xa280-0xb158): reads ID reg (0xa698-0xa6a4) readl(ISP+0xA0000)>>16 -> [0x9c] (t8010=6); sets fw size 0x600000 (0xa6b8), camFWBufSize can only raise it (0xa6c0-0xa6fc); allocates the firmware surface with AllocateSharedMemorySurface(size=[0xe8], &[0x138], persistent=1, tag=0, isGlobal=0, useReserve=0) at 0xa71c-0xa738 and bzeros it (0xa778-0xa784); allocates the 0x18000 IPC arena (&[0x150], persistent=1) at 0xac7c-0xac98 and bzeros 0x18000 at 0xacc0-0xacc8; constructs DeviceMemoryManager(0x18000,0) at 0xacc8-0xace0; for fISPVersion==6 only (0xacfc-0xad04) builds IOMemoryDescriptor::withPhysicalAddress(0x20E084000,0x4000,3) -> [0x158], prepares it and DART-maps it returning [0x168] (0xad08-0xad54; debug string 'ispSubBlockPowerRegs mapped - 0x%08x'), i.e. the PMGR+0x4000 page (PMGR=0x20E080000 per DTS) is put into ISP address space for the firmware; finally power_off_hardware() is called (0xb0b8). Power-on path: setPowerState -> power_on_hardware (0xe50c) -> LDOControl(1), EnableISPClocksAndPower, setSensorClockDividers, resetSensors, sensor ref clocks, EnableSensor0/1/2, then ISP_Init at 0xe740-0xe744; on failure ISP_deInit + power_off_hardware.

## Finding

[V] ISP_LoadFirmware (user client method; gated function 0x18bf0-0x18fc4): rejects if [0x89] powered (0xE00002E2), if [0x120] already loaded (0xE00002EB), if len-1 >= [0xe8] (0xE00002DB); stores platformID arg into [0x174] and looks it up in the 8-entry platform table at 0x248f8 stride 0x1a0 (IDs 0x90,0x91,0x92,0x95,0x96,0x9c,0x9d,0xb0; entry+0x18 points at the camera-module params e.g. 0x1150), defaulting to entry 0 if not found (0x18c70-0x18cd4); pins the user buffer with IOMemoryDescriptor::withAddressRange(buf,len,kIODirectionOut,task) and maps it with kIOMapReadOnly (0x1000) at 0x18cd4-0x18d50; bzero(fwSurface->hostVA, [0xe8]) then bcopy(mapVA, hostVA, len) (0x18d58-0x18d84); sets property 'FirmwareLoaded'=true, [0x120]=1, [0x124]=len; computes SHA-256 with corecrypto ccsha256_di/ccdigest_init/update/final over exactly [fwSurface host VA, len] (0x18db0-0x18e38); compares the 32-byte digest with two constants (below); on mismatch unless ([0x97]|amfi_allow_any_signature[0x98]) it prints 'Illegal ISPCPU firmware', bzeroes the firmware buffer and returns 0xE00002C1; on success returns 0 and [this+0x124] stays the loaded length.

## Finding

[V] SHA-256 expected constants, stored as ccsha256 big-endian digest bytes at __const/file 0x10d0 and 0x10f0: (A) 2c4094f15e7d257f34123889e961ef68ccfa5722180765d9ff4fe380cdf2ee63  (B) 7649fb4edeb478c62564be2b6fd6959f982e031be1299536b9c57e70ba324ee3. The loop at 0x18e40-0x18e7c bcmp's the candidate against both 32-byte values (bcmp(candidate, digest, 0x20); 0 = accepted). The hash input is the whole loaded image length, not the whole 0x600000 surface.

## Finding

[V] Firmware image header/entry point: the driver parses nothing except two 3-byte magics in the copied image: bytes at image+0x80..0x82 and image+0x1040..0x1042 must be 'dsc' (0x64,0x73,0x63) or 'adc' (0x61,0x64,0x63) (power_on_hardware 0xe688-0xe720, comparing [0x138]->[0x28]+0x80 and +0x1040). If absent it prints the string at 0x2d2b ('Firmware Unit Test Mode!'), sets [0x764]=1 and [0x90]|=1. No entry point and no load address are taken from the image; the image base is whatever address the host programs into ISP+0x100008 and the ISP CPU boot ROM consumes the image itself.

## Finding

[V] ISP_Init ordered MMIO sequence (instruction addresses, MMIO offsets relative to the ISP window base; DT reg 0x05b00000 size 0x1400000, A10 alias 0x205b00000): (1) 0xe8ac readl(0xC0104); if ==0xFEEDBABE call PerformPowerGatingDisabledReset (0xe8cc) — sentinel means the ISP was not power-cycled since the last deInit; (2) 0xe8e0/e8ec/e8f8/e904/e910/e91c/e928/e934 writel(0) to 0xC0100,0xC0104,0xC0108,0xC010C,0xC0110,0xC0114,0xC0118,0xC011C in that order; (3) 0xe938-0xe95c IOProcessorInit(ffw_calloc@0x1bffc, ffw_free@0x1c058, 0,0,0,0,0); (4) 0xe960-0xe974 initialize this+0x778..0x877 with 0x00000000FFFFFFFF; (5) if fISPVersion>5 (0xe990): 0xe9b0 writel(fwSurface DART addr,0x100008), 0xe9b8 0x100010=0, 0xe9c4 0x100018=0, 0xe9d0 0x100020=0, 0xe9e0 0x100028=0xFFFFF000, 0xe9ec 0x100030=0, 0xe9f8 0x10003C=0, 0xea08 0x100044=0x30; (6) 0xea20-0xea64 poll readl(0xC011C)==0x08042006 every 10 ms up to 1001 times ('wake signal'; 0xE00002D6 timeout unless [0x95]); (7) 0xea70 readl(0xC0100)->[0x878] numIPCChannels, 0xea80 readl(0xC0104)+1->[0x87c] ipcQueueSize (must be <=0x20 channels); (8) 0xeac0 DeviceMemoryManager::Allocate(ipcQueueSize)->[0x10c]; (9) 0xead4-0xeae0 readl(0xC010C) = firmware heap size request; if nonzero allocate IOSurface max(size,0x1000), tag 0x48454150 'HEAP', into stack params (0xeb04-0xeb4c, error 0xE00002E9); (10) 0xeb94 Allocate(0x74)->[0x110], fill params block; (11) 0xed1c DSB; 0xed4c writel(encoded params address,0xC0100); 0xed60 writel(0xF7FBDFF9,0xC011C) kick; (12) 0xed64-0xed a4 poll readl(0xC011C)==0x08042006 every 10 ms up to 1001 ('second int', 0xE00002D6 on timeout); (13) 0xedbc-0xee50 free/alloc [0x768]=numChannels*0x100, 0xedfc readl(0xC0100)=channel-table offset, bcopy table; (14) 0xee5c-0xf0a8 create IOProcessorChannel per entry; (15) 0xf0b8 writel(0x08042006,0xC010C), 0xf0bc-0xf0f4 poll until readl(0xC010C)==0 (10 ms x1001, 'No magic nubmer 1', 0xE00002D6); (16) 0xf0f8-0xf1b8 channel-name resolution; (17) 0xf1f4 [0x99]=1, 0xf210 [0x8b]=[0x8c]=1, 0xf218-0xf228 writel(0xF,0x40104) (enable IRQ bits 0-3); (18) CISP command phase (see CISP finding); (19) 0xf5b0 GetISPTimeToSystemTimeSync reads ISP+0xA0050 high, ISP+0xA004C low, ISP+0xA0050 high again, retrying up to 101 times until the high word is stable; (20) 0xf708 clear [0x8c]; return IOReturn.

## Finding

[V] ISP CPU 'MMU/boot' block 0x100000-0x100058: this kext writes ONLY 0x100008=fw DART address, 0x100010=0, 0x100018=0, 0x100020=0, 0x100028=0xFFFFF000, 0x100030=0, 0x10003C=0, 0x100044=0x30 (all at ISP_Init 0xe9b0-0xea08; 0x100044 is also written 0 once by PerformPowerGatingDisabledReset at 0x1bf58). 0x100000,0x100004,0x10000C,0x100014,0x10001C,0x100024,0x10002C,0x100034,0x100038,0x100040,0x100048..0x100058 are never touched anywhere in the kext (verified by scanning all mov/movk-offset idioms); the 0x100A00-0x100A08 and 0x10081C accesses exist only in PerformPowerGatingDisabledReset (below). The meaning of 0x100028/0x100044 is not encoded in the kext; a Linux driver must reproduce these exact values.

## Finding

[V] Mailbox register semantics (all 32-bit, ISP window): 0xC0100 R/W: cleared at init; after the wake signal read as numIPCChannels; before the kick the host writes the encoded ISP address of the 0x74 params block; after the kick the firmware rewrites it with the firmware-buffer-relative offset of the 0x100-byte channel description table; at deInit the host reuses it as the power-down kick register and expects 0x08042006 there. 0xC0104 R/W: holds 0xFEEDBABE sentinel when the last deInit completed without a power cycle; after wake read as (ipcQueueSize-1); deInit writes 0xFEEDBABE at the very end (0x100e8). 0xC0108/0xC0110/0xC0114/0xC0118: cleared only. 0xC010C: after wake read as requested firmware heap size; later the host writes 0x08042006 and waits for the firmware to clear it to 0. 0xC011C: boot/wake status register: host polls for 0x08042006 (wake), writes the 0xF7FBDFF9 kick, then polls for 0x08042006 again (second interrupt / channel table ready). Kicks are exactly 0xF7FBDFF9 (built at 0xed58-0xed5c and 0x10170-0x10174); status magic is exactly 0x08042006 (0xea10-0xea14, 0x101b8-0x101bc).

## Finding

[V] The 0x74-byte init-params block written into the IPC arena (fill code 0xebb0-0xecfc; block host VA = [0x150]->0x28 + [0x110]; buffer is zero from the arena bzero): +0x00 u32 fwSurface DART address ([0x138]->0x10); +0x04 u32 (ipcArena DART address - fwSurface DART address) + [0x10c] (i.e. ISP-relative address of the IPC queue allocation; with the first-fit allocator [0x10c]=0, so this is ipcDart-fwDart); +0x08 u32 firmware size 0x600000; +0x0C u32 0x10000000 - firmware size (0x0FA00000 for 0x600000); +0x10 u32 heap DART addr - fwDart (or 0); +0x14 u32 heap size max(request,0x1000) (or 0); +0x18 u32 platformID ([0x174], e.g. 0x90 for D101 'sensor-type'); +0x1C u32 logSurface dart - fwDart (or 0); +0x20 u32 logSurface size (or 0); +0x24 u32 0x80 when logging surface present else 0; +0x28..+0x3B zero; +0x3C u32 0xC; +0x40 u32 camFWArg0 ([0xa0]); +0x44 u32 fullStatsMode ([0x765], set by ISP_SetFullStatsMode_gated at 0x1ab5c); +0x48..+0x73 u32 per-channel override-NVM ISP-relative addresses written at +0x40+4*boot_arg_channel_map[channel] for each entry in OSArray [0x740] (0xec7c-0xed18, map = static array at file 0x1110 = {3,4,6,7,8,9,10,11}; the check allows channel<9 so channel 8 reads the adjacent constant 0x14 and writes block+0x90, which is outside the 0x74 allocation — a latent Apple bug/never-hit case).

## Finding

[V] Address encoding rule: every ISP address handed to the firmware is expressed relative to the firmware surface's DART base. The code computes u32 addr = ipcDart + (hostVA - ipcHostVA) - fwDart (mod 2^32) at 0xed20-0xed3c (params) and 0x9220-0x925c (ispCmdSend), and entries in the firmware channel table are interpreted as fwDart + entry[0x4C]: if that is below fwDart+fwSize the buffer is in the firmware image (host VA = fwHost + entry[0x4C]), otherwise it is an absolute ISP address in the IPC arena (host VA = ipcHost + fwDart + entry[0x4C] - ipcDart) (0xeecc-0xef28, 0xef8c-0xef9c). FreeSharedMemorySurface and SharedMemorySurfaceTargetPhysicalAddressToHostVirtualAddress (0x9ea0-0xa010) resolve ISP addresses by scanning the surface tables [0x730] (persistent) then [0x738] (non-persistent), matching dart <= addr < dart+size and returning hostVA + (addr-dart); the not-found sentinel is 0x00BADADD.

## Finding

[V] Firmware channel description table: after the second interrupt, readl(0xC0100) is a byte offset into the firmware image; numChannels*0x100 bytes are copied to a fresh IOMalloc'ed [0x768] (0xedbc-0xee54). Each 0x100-byte entry: +0x00 ASCII channel name (compared with up to 0x20 bytes by channelNameToIndex 0x1b988), +0x40 u32 'Source' (0 => host is producer/initiator; printed as Source=%d), +0x44 u32 type 0..3 (selects doorbell bit and IRQ bit), +0x48 u32 number of 0x40-byte message slots, +0x4C u32 slot-array address relative to fwDart (see encoding). The host creates one IOProcessorChannel per entry: IOProcessorChannelCreate((entry[0x40]==0), hostVA, entry[0x48], doorBellRing{type}, this) (0xee5c-0xf0a8), storing the object in this+0x778+8*i. Only the 7 names SHAREDMALLOC(0x880), TERMINAL(0x884), BUF_H2T(0x888), BUF_T2H(0x88c), IO(0x890), IO_T2H(0x894), DEBUG(0x898) are required; failure returns 0xE00002DA. ispCmdSend selector 0 uses the 'IO' channel [0x890]; selector 1 uses 'DEBUG' [0x898].

## Finding

[V] IOProcessorChannel protocol is fully contained in this kext (contrary to the assumption that it lives in AppleARMPlatform): _IOProcessorInit 0x1d1fc, _IOProcessorChannelCreate 0x1d238, _IOProcessorChannelDelete 0x1d300, _IOProcessorChannelStats 0x1d30c, _IOProcessorChannelMessageAvailable 0x1d3bc, _IOProcessorChannelSend 0x1d45c, _IOProcessorChannelReceive 0x1d570, _IOProcessorChannelUnidirectionalSend 0x1d69c, _IOProcessorChannelUnidirectionalReceive 0x1d7c0. IOProcessorInit stores 7 global callbacks at 0x201e8(alloc),0x201f0(free),0x20208(lock),0x20210(unlock),0x20218(lock ctx),0x201f8(cache-clean/flush hook),0x20200(cache-invalidate hook); this kext passes only ffw_calloc/ffw_free and NULL for the rest, so no locking and no cache maintenance (memory is treated as coherent).

## Finding

[V] IOProcessorChannel object (0x30 bytes, ffw_calloc(1,0x30)): +0x00 callback (doorbell function), +0x08 owner (AppleH9CamIn*), +0x10 u32 dir/flag = Create arg0 = (entry[0x40]==0), +0x14 u32 numSlots = Create arg2 (entry[0x48]), +0x18 void *slotArray = Create arg1, +0x20 u32 readIndex, +0x24 u32 writeIndex, +0x28 u32 rxCount, +0x2C u32 txCount. If flag bit0 is set, Create initializes every slot to hdr=flag, size=0, tag=0 and sets readIndex=-1, writeIndex=0; if flag bit0 is clear it leaves the slots untouched and sets readIndex=0, writeIndex=-1 (1d238-1d2e4).

## Finding

[V] IOProcessor slot = 0x40 bytes: +0x00 u32 header = (dir^1) | (slotAddress & ~3), +0x04 u32 size, +0x08 u32 tag/ref; +0x0C..+0x3F unused by the host. IOProcessorChannelSend(channel,addr,size,tag) (0x1d45c): if writeIndex==-1 return -1; slot = base + writeIndex*0x40; slot[4]=size; slot[8]=tag; slot[0]=(dir^1)|addr; DSB; call cache-clean hook(slot,0x40); if readIndex==-1 set readIndex=writeIndex; newWrite = (writeIndex==numSlots-1)?0:writeIndex+1; writeIndex = (readIndex==newWrite)? -1 : newWrite; txCount++; call channel->callback(channel->owner) — this is the doorbell ring (doorBellRingN writes 1<<type to ISP+0xC0500). Returns 0 on success, -1 on full. Send is only valid on channels whose Source==0 (host producer).

## Finding

[V] IOProcessorChannelReceive(channel,&addr,&size,&tag) (0x1d570): if readIndex==-1 return -1; slot=base+readIndex*0x40; call cache-invalidate hook(slot,0x40); accept only if (slot[0] ^ dir) bit0 == 0; *addr=slot[0]&~3, *size=slot[4], *tag=slot[8]; then (if writeIndex==-1 set writeIndex=readIndex); newRead=(readIndex==numSlots-1)?0:readIndex+1; readIndex=(writeIndex==newRead)? -1 : newRead; rxCount++; return 0. Receive never modifies the slot. The bit0 parity is the direction tag: a channel with dir=1 accepts messages whose header bit is 1 (written by the peer with dir=0 as dir^1), while its own sends carry bit 0. This request/response model means a command occupies slot k and the firmware's response is written into the same slot k with the opposite parity bit; the host's readIndex is seeded by the preceding Send (readIndex==-1 => set to writeIndex). UnidirectionalReceive (0x1d7c0, used by the ISR for channels of type 2) behaves the same but additionally rewrites slot[0] = dir^1 after consuming (freeing the slot) and does not require/seed a write index.

## Finding

[V] DeviceMemoryManager is also local (ctor 0x1d8e8/0x1d93c, Allocate 0x1d9b0, Free 0x1dc28, DebugPrint 0x1daa0): constructor(size,flags) creates one free segment {start=0,size=size}; Allocate rounds the request up to a multiple of 0x40 and does first-fit with front-splitting; Free(addr) finds the segment by start offset and coalesces adjacent free segments; Allocate returns -1 when the arena is exhausted. Consequence for the boot sequence: the first allocation (ipcQueueSize) returns offset 0, the second allocation (0x74, rounded to 0x80) returns offset round_up(ipcQueueSize,0x40). ispCmdSend allocates per-command buffers from the same arena (round_up(len,0x40)) and frees them after completion.

## Finding

[V] ispCmdSend (0x9020-0x9554) packet and matching: caller packet layout is {+0 u32 (unused/pad), +4 u16 opcode, +6 u16 ack (cleared by the driver before send, written by firmware), +8.. payload}; each command is described by a 0x28-byte OSData descriptor {+0 u64 host buffer pointer, +8 u32 len, +0x10 u64 start mach_absolute_time, +0x18 u64 completion time, +0x20 u32 encoded ISP address}. In copy mode (flag bit0 clear) the payload is copied into a fresh arena allocation (hostVA=ipcHost+offset) and copied back after wakeup; in zero-copy mode (flag bit0 set, used for the full-res LSC surface) the caller's buffer already is ISP memory and its address is passed via arg6 (encoded = arg6 - fwDart). After writing the slot via IOProcessorChannelSend, the function sleeps on IOCommandGate::commandSleep(event=encoded ISP address, deadline = timeout seconds (default 2, deInit 1), 0) (0x9318-0x936c); processCommandResponse(channel, addr, size, ref) (0xd3dc-0xd434) calls IOCommandGate::commandWakeup(addr,0), so responses are matched solely by the u32 encoded ISP address echoed in the response tuple. On wakeup the ack at packet+6 is checked: 0 = success, nonzero = 0xE00002BC with debug log 'ack %d error on command' (0x94d8-0x9504).

## Finding

[V] CISP command opcodes observed (u16 at packet+4; names from __cstring, opcodes inferred from the call sites): 0x0000 CISP_CMD_START (len 8, no args; ISP_Init 0xf2b4-0xf30c, string 0x6023); 0x0001 CISP_CMD_POWER_DOWN (len 8; deInit 0x10120-0x10158, string 0x6528); 0x0003 channel enumeration (len 0x1c; response count at payload+0xC; used by ISP_InitialSensorDetection 0x19720-0x19768 and ISP_Init 0xf538, and camPanicOnISPOverflow re-reads it at 0xf67c); 0x0004 CISP_CMD_PRINT_ENABLE (len 0xc, arg 1; ISP_Init 0xf248-0xf288, string 0x5fd5); 0x0010 unknown post-shutdown notification (len 8, sent async after the deInit kick; 0x1017c-0x101b0); 0x0011 unknown, arg = [0x168]-fwDart = ISP address of the DART-mapped PMGR+0x4000 sub-block power-register page (len 0xc; ISP_Init 0xf314-0xf374) — inferred to tell the firmware where its power-gating registers are; 0x0101 CISP_CMD_CH_STOP (len 0xc, arg channel; deInit 0xfb58-0xfbcc); 0x010D CISP_CMD_CH_INFO_GET (len 0xc8, arg channel, response fills the packet; ISP_Init 0xf3d4-0xf408, string 0x60bf); 0x0111 CISP_CMD_CH_SET_FILE_LOAD (len 0x14, {channel,setfileAddrRel,setfileSize}; SendSetfileToFirmware 0x8f3c-0x9004, string 0x130a); 0x0122 CISP_CMD_CH_PROPERTY_WRITE ({channel,property=0x5A0,value=1}, len 0x14; camPanicOnISPOverflow path 0xf6ac-0xf704, string 0x6240); 0x0127 back-camera tilt-and-rotation data (len data+0x10, {0,dataLen,data}; SendBCTR 0x1ba1c); 0x0137 sphere extended-stroke-range (len 0x10, {0,enable}; 0x1bddc); 0x013D back-camera autofocus recal data, sent twice with index 0 and 1 (0x1bb28); 0x051B LPDPrx phy efuse ({channel,efuse}, len 0x10; 0x1bca8); 0x0A11 CISP_CMD_CH_COLOR_FULL_RES_LSC_ENABLE (len 0xc, arg 0; 0xf4b0-0xf4ec, string 0x6166). The full-res lens-shading surface ([0x140], loaded by ISP_LoadFullResLensShadingTable_gated 0x1b490) is sent verbatim as one command with len=surface size, so its first 8 bytes must already be a valid CISP header (opcode at +4) built by user space.

## Finding

[V] ISP_Init command order after the mailbox/channel setup: (a) 0xf248 opcode 4 arg 1; (b) 0xf2b4 opcode 0 len 8; (c) 0xf314 if [0x168]!=0 opcode 0x11 arg [0x168]-fwDart; (d) 0xf388 ISP_InitialSensorDetection (only if [0x121]==0), which itself sends opcode 3 and derives channel count from response+0xC (capped at 5) and allocates the channel array; (e) 0xf398-0xf448 for each channel: SendSetfileToFirmware (opcode 0x111) then opcode 0x10D len 0xc8, checking response+0x60 and channel+0xf0 for the 'expected camera sensor not detected' warning (0x606a); (f) 0xf450 if [0x140]!=0 send the lens-shading surface zero-copy; (g) 0xf4b0 opcode 0x0A11 arg 0; (h) 0xf518-0xf534 SendBCTR/SendBCAR/SendSphere/SendLPDPRx (all use AppleARMFunction-provided DT data: 'back-camera-tilt-and-rotation', 'back-camera-autofocus-recal', 'sphere-extended-stroke-range', 'lpdprx_phy_efuse'); (i) 0xf538 opcode 3 len 0x1c (result unused); (j) 0xf5a4 GetISPTimeToSystemTimeSync and timestamp-scale computation stored at [0x8c0]; (k) 0xf5fc EnableISPCPUMotionDataProcessing (opcode 0x4602, 0x20 bytes) if [0x6f0] and [0x678]; (l) 0xf624 if camPanicOnISPOverflow send opcode 3 and then opcode 0x122 property 0x5A0 for each channel index below the returned count. Unit-test firmware ([0x764]) skips all of (a)-(l).

## Finding

[V] Interrupts/doorbells: start() registers an IOFilterInterruptEventSource with handler 0xb32c and filter 0xb50c (always true) on the provider's interrupt index 0 (0xac14), which is DT interrupt 108 per the DTS (interrupts 108,109,110,111). Handler 0xb32c reads readl(ISP+0x40100), writes the same value to readl target ISP+0xC050C (doorbell acknowledge), then for every channel i with ((1<<entry[0x44]) & status) calls IOProcessorChannelUnidirectionalReceive for type 2 or IOProcessorChannelReceive otherwise (0xb3b0-0xb418), dispatching by channel index to processSharedMallocRequest ([0x880] low), processDebugLoggingRequest ([0x880] high/TERMINAL), a command-gate wakeup for BUF_H2T ([0x888] low), processTargetToHostBufferNotification (BUF_T2H high), processTargetToHostIOCommand ([0x894]=IO_T2H) and otherwise processCommandResponse. Doorbell rings: doorBellRing0/1/2/3 at 0x1b928/0x1b940/0x1b958/0x1b970 write 0x1/0x2/0x4/0x8 to ISP+0xC0500; IRQ enable mask is ISP+0x40104 (0xF written at 0xf228, 0 at 0xfc94); status is ISP+0x40100; ack is ISP+0xC050C. 0xC0504 and 0xC0508 are never accessed.

## Finding

[V] ISP_deInit ordered sequence (0xf798-0x10228): [0x8d]=1; unregister FW work processors and release shared surfaces; delete each IOProcessorChannel at [0x778] via IOProcessorChannelDelete (0x10058-0x10068); DeviceMemoryManager::Free([0x10c]) and Free([0x110]); then if [0x8b]!=0 and [0x764]==0: (1) for each of [0x178] sensor channels send CISP opcode 0x101 (CH_STOP) len 0xc with timeout 1 s and deinitOk=1 (0xfb58-0xfbcc); (2) send CISP opcode 1 (POWER_DOWN) len 8 timeout 1 s (0x10120-0x10158); (3) writel(0xF7FBDFF9, ISP+0xC0100) (0x10164-0x10178); (4) send CISP opcode 0x10 len 8 with async=1 (0x1017c-0x101b0); (5) poll readl(0xC0100)==0x08042006 every 1 ms up to 1001 times; on timeout print 'Timedout waiting for ISPCPU to write to IGP0RR register after CISP_CMD_POWER_DOWN.. Continue with power down' and continue with 0xE00002D6 (0x101b8-0x10220). All paths then: (6) IODelay(10000)=10 ms (0xfae4-0xfaec); (7) if fISPVersion&~1==6: writel(0) to ISP+0x14,0x18,0x20,0x24 (table at file 0x1130 = {0x14,0x18,0x20,0x24}, 0xfb00-0xfb20); poll readl(ISP+0x1C)==0 every 1 ms up to 100 times and readl(ISP+0x28)==0 every 1 ms up to 100 times, printing TLIMIT0/TLIMIT1 leftover counts (0x6576/0x65ce) on timeout; (8) writel(0, ISP+0x40104) (0xfc88-0xfc94); (9) release remaining surfaces/arrays; (10) writel(0xFEEDBABE, ISP+0xC0104) (0x100d4-0x100e8) and [0x8d]=0. The unit-test path skips the CISP commands but still performs steps 6-10.

## Finding

[V] PerformPowerGatingDisabledReset (0x1bf2c-0x1bff8), called from ISP_Init when readl(0xC0104)==0xFEEDBABE: if fISPVersion in {6,7}: writel(0, ISP+0x100044); IOSleep(50 ms); if version in {6,7}: writel(0xFFFF) to ISP+0x14,0x18,0x20,0x24; writel(0xFFFFFFFF) to ISP+0x100A00,0x100A04,0x100A08; perform 8 dummy reads of ISP+0x10081C; IOSleep(50 ms). This is the only place the kext touches 0x100A00-0x100A08 and 0x10081C; it therefore must be reproduced (or deliberately bypassed) before every re-init that follows a deInit without a real power cycle.

## Finding

[V] Clock/power gates are controlled through the provider object [0xa8] (AppleARMFunction/AppleARMIODevice) with two 3-arg methods: vtable+0x560(w1=enable, w2=gateIndex) and vtable+0x568(w1=enable, x2=&status, w3=gateIndex). EnableISPClocksAndPower (0xdffc-0xe274) enables indices 0..0xA in ascending order; DisableISPClocksAndPower (0xe278-0xe508) disables in the order 0xA,9,8,7,6,5,4,0xB,3,2,1,0. start() also enables index 0 early. The DT power-gates/clock-gates arrays (isp_node_summary.txt) are, by index: 0=0x18 ISP_SYS (PMGR+0x2d0), 1=0x5c,2=0x5d,3=0x5e (ISP_SENS0..2, PMGR+0x130/0x138/0x140), 4=0x86 ISP-SOC-FAST, 5=0x80 RSTS0 (PMGR+0x4000), 6=0x81 RSTS1 (+0x4008), 7=0x82 VIS (+0x4010), 8=0x83 BE (+0x4018), 9=0x84 PEARL (+0x4020), 10=0x85 DPRX (+0x4028), 11=0x87 ISP-MEM-FAST. So the six sub-block gates are in fact powered by the host in EnableISPClocksAndPower (indices 5-10) as well as handed to the firmware through the DART-mapped PMGR+0x4000 page; the two FAST domains are enabled on demand (EnableFastISPClockAndPower uses index 4 at 0xd1cc; EnableFastMemory uses index 0xB at 0xd238, called when the firmware requests fast clock/memory via processTargetToHostIOCommand at 0xcf9c/0xcfa4).

## Finding

[V] ISP sensor I2C block (used by ISP_InitialSensorDetection inside ISP_Init): per-instance block at ISP+0x80000 + (instance<<12) (0x80000/0x81000/0x82000/0x83000), registers +0x00 command/data FIFO, +0x04 RX data, +0x08 status (byte count in [15:8]), +0x14 status/irq (bit27 done, error bits 0x0A20000, jam bit24), +0x18=0, +0x1C=0x120, +0x30=0x10A, +0x34=0x50282814, +0x3C=0x004E4710 written by ISP_I2CInit (0x10548); ISP_I2CRead polls +0x14 and +0x08 (0x105c4-0x1078c). EnableSensorRefClockForChannel additionally clears ISP+0x214/0x234/0x254 (refclk 0/1/2) for fISPVersion>=6 before invoking the provider's sensor-refclock function (0x86d0-0x8788). DisableFHSi (0x1030c, only when platformID==0xF0) reprograms the 0x800xx I2C0 block and reads PMU register 0x48 over it.

## Finding

[V] PlatformID and platform table: ISP_LoadFirmware's third argument becomes [0x174] and params+0x18; start() preloads [0x130] with entry 0 of the 8-entry table at file 0x248f8 (stride 0x1a0, platform IDs 0x90,0x91,0x92,0x95,0x96,0x9c,0x9d,0xb0; entry+0x18 points to camera-module parameter blocks 0x1150 Utah / 0x1190 NewHampshire / 0x11d0 Nevada). The D101 DeviceTree isp node has sensor-type=0x90, matching entry 0, which is almost certainly the correct platformID for this iPhone 7. The platform entry also carries the 5 per-channel descriptors (0x50 bytes each) used to enable sensor refclocks/strobes in power_on_hardware (0xe5cc-0xe61c).

## Finding

[V] The firmware buffer is an IOSurface of AllocSize 0x600000 (page-aligned by construction), DART-mapped with a 32-bit IOVA; there is no explicit alignment requirement in the kext beyond the DART page granularity and the requirement that addresses placed in slot headers are 4-byte aligned (slot header uses bit0 as parity and Receive masks bits 0-1). The loaded length is the only size used for hashing/copying; the rest of the 0x600000 surface stays zero.

## Finding

[V] Mailbox polling/timing parameters: the three ISP_Init handshakes (wake 0xC011C, second int 0xC011C, magic-1-clear 0xC010C) each poll every IOSleep(10) with up to 1001 iterations (~10 s); camDisableTimeouts ([0x95]) makes them poll forever instead of failing. The deInit power-down handshake (0xC0100) polls every IOSleep(1) with up to 1001 iterations (~1 s). ISP_Init returns 0xE00002D6 (kIOReturnTimeout) on wake/second-int/magic timeouts; other error codes are 0xE00002BE (logging surface alloc), 0xE00002BC (too many IPC channels or IPC queue alloc), 0xE00002E9 (heap alloc), 0xE00002DA (channel name lookup).

## Finding

[I] What is needed for a Linux driver and what is genuinely iOS-only: DIRECTLY PORTABLE from this kext alone: the entire mailbox/MMU sequence, the 0x74 params layout, the channel-table parsing, the whole IOProcessorChannel implementation (create/send/receive/message-available/unidirectional), DeviceMemoryManager, ispCmdSend's descriptor/matching logic, the ISR/doorbell logic and the deInit sequence. REPLACEABLE with standard Linux primitives: IOSurface+IOMemoryDescriptor+IOMapper/IODMACommand (use dma_alloc_coherent or the dart-isp IOMMU driver for one or two 32-bit IOVAs; all ISP-visible addresses must live below 4 GiB), corecrypto SHA-256 (crypto_shash), IOKit pinning of the userspace firmware blob (copy_from_user into a DMA buffer), AppleARMFunction gate control (direct PMGR pwrstate writes per the DT gate arrays as already done in hx-isp.c), and the workloop/command gate (spinlock + completion keyed by the encoded ISP address). NOT A BLOCKER anymore: IOProcessorChannel was assumed to require AppleARMPlatform, but it is statically linked at 0x1d1fc-0x1d8e4 and can be ported. The only true external dependency left is the ISP CPU firmware image itself (matched by the two SHA-256 digests) plus the DART/IOVA path.

## Finding

[I] Remaining uncertainties and latent hazards: (a) the exact semantics of ISP+0x100028 (0xFFFFF000) and ISP+0x100044 (0x30) are not encoded in the kext; they must be reproduced verbatim, and any additional CPU-reset/MMU setup performed by iBoot or the boot ROM is invisible here; (b) the first 0x08042006 'wake signal' is emitted by the ISP CPU boot ROM after the host clears the mailbox and programs 0x100008, but the exact trigger/timing is not visible in kext code — reproduce the exact write order and do not insert extra resets; (c) opcodes 0x03, 0x10 and 0x11 have no naming string and their meanings are inferred only; (d) the 0x74 params channel table index boot_arg_channel_map has 8 entries but the code accepts channel 8, reading the adjacent constant 0x14 and writing 0x74-block+0x90 — if a 9th override NVM is ever loaded this is an out-of-bounds write; (e) this kext is AppleH9CameraInterface 2.24.0 built for iOS 10.0 (plist BuildMachineOSBuild 15A284, platform 10.0) and matches iPhone 7's isp,t8010/s5l8960x node, but a device running a different iOS could carry a different firmware ABI/digest pair.

## artifacts

work/kernel/research/ios/AppleH9CameraInterface

## artifacts

work/kernel/research/ios/AppleH9CameraInterface.plist

## artifacts

work/kernel/research/ios/isp_node_summary.txt

## artifacts

work/kernel/research/ios/adt_dump3.txt

## artifacts

work/kernel/research/ios/adt_dump2.txt

## artifacts

work/kernel/isp/hx-isp.c

## artifacts

work/kernel/isp/hx-h9p-d101.dts

## artifacts

/tmp/h9cam.dis

## next_steps

In hx-isp.c add hx_isp_cpu_boot(): after the PMGR gates are on (all 12 gate IDs from hx,power-gates, including 0x80..0x85; treat 0x86/0x87 FAST domains as optional/per-DT), program the ISP CPU block exactly: writel(fw_iova, base+0x100008); writel(0, base+0x100010); writel(0, base+0x100018); writel(0, base+0x100020); writel(0xFFFFF000, base+0x100028); writel(0, base+0x100030); writel(0, base+0x10003C); writel(0x30, base+0x100044).

## next_steps

Allocate two DMA-coherent buffers (or two dart-isp mappings): a 0x600000-byte firmware buffer and a 0x18000-byte IPC arena, both with 32-bit ISP-visible addresses fw_iova/ipc_iova. Compute every firmware-visible address as ipc_iova - fw_iova + offset (mod 2^32) and treat channel-table addresses as fw_iova + entry[0x4C], switching to the IPC arena when fw_iova+off >= fw_iova+fw_size exactly as the kext does at 0xeecc-0xef9c.

## next_steps

Implement the firmware loader: copy the user-supplied blob into the firmware buffer (zero the whole 0x600000 first), enforce length < 0x600000, compute SHA-256 over exactly the loaded length and accept only 2c4094f15e7d257f34123889e961ef68ccfa5722180765d9ff4fe380cdf2ee63 or 7649fb4edeb478c62564be2b6fd6959f982e031be1299536b9c57e70ba324ee3 (the kernel's own boot-arg bypass flags camDebug/amfi_allow_any_signature can be mirrored as module parameters). Verify the image contains 'dsc' or 'adc' at +0x80 and +0x1040; otherwise treat it as unit-test firmware and skip the CISP start sequence.

## next_steps

Implement the boot handshake with the exact order and timing: clear 0xC0100..0xC011C (8 registers); wait for readl(0xC011C)==0x08042006 with 10 ms x up to 1001 polls; read numIPCChannels from 0xC0100 (must be <=0x20) and ipcQueueSize-1 from 0xC0104; read the heap request from 0xC010C; allocate a heap surface max(size,0x1000) if requested (tag 'HEAP', tag value only matters to iOS); allocate the IPC queue at arena offset 0 (size round_up(ipcQueueSize,0x40)) and the 0x74 params block at offset round_up(ipcQueueSize,0x40) using a port of DeviceMemoryManager.

## next_steps

Fill and kick: build the 0x74-byte params block per the recovered layout (+0=fw_iova, +4=(ipc_iova-fw_iova)+queue_offset, +8=fw_size, +0xC=0x10000000-fw_size, +0x10/+0x14=heap iova-fw_iova/size, +0x18=platformID (use DT sensor-type 0x90 for D101), +0x1C/+0x20/+0x24=logging or 0, +0x3C=0xC, +0x40=camFWArg0, +0x44=fullStatsMode, +0x48..=override-NVM addresses); DSB; writel(encoded params address, base+0xC0100); writel(0xF7FBDFF9, base+0xC011C); poll 0xC011C for 0x08042006.

## next_steps

Read the channel table: readl(0xC0100) as a firmware-buffer offset, copy numChannels*0x100 bytes to kernel memory (from fw buffer if offset < fw_size else translate through the IPC arena), log entries {name, source, type, num_slots, slot_iova}. Then port IOProcessorChannelCreate/Send/Receive/UnidirectionalReceive/MessageAvailable verbatim: 0x30-byte channel object, 0x40-byte slots, dir=(entry[0x40]==0), slot init only when dir bit0 set, readIndex/writeIndex at +0x20/+0x24, parity bit0 in slot[0] = dir^1 on send, callback on successful send.

## next_steps

Implement the doorbell/IRQ path: request the ISP IRQ (DT interrupt 0, AIC 108), ISR reads base+0x40100, writes it back to base+0xC050C, and for each channel whose type bit is set calls Receive (or UnidirectionalReceive for type 2), dispatching by channel name; the Send callback writes (1<<type) to base+0xC0500. Enable all four bits with writel(0xF, base+0x40104) only after the channel table is parsed, exactly like 0xf218-0xf228.

## next_steps

Port ispCmdSend: build {u32 pad, u16 opcode, u16 ack=0, payload...}, copy into an arena slot (or use zero-copy with an ISP address), compute the encoded address, send the {addr,len,tag} triple through the ported IOProcessorChannelSend, wait on a completion keyed by the encoded addr with a 2 s (deInit 1 s) timeout, then read ack at packet+6 and return kIOReturnError if nonzero. ProcessCommandResponse is simply 'complete(addr)'.

## next_steps

Reproduce the CISP bring-up order: PRINT_ENABLE(4,arg=1,12B) -> START(0,8B) -> optional 0x11 with the DART-mapped PMGR+0x4000 page address -> sensor enumeration(3,28B; response+0xC = channel count) -> per channel SET_FILE_LOAD(0x111) + CH_INFO_GET(0x10D,200B) -> optional lens-shading surface command -> COLOR_FULL_RES_LSC_ENABLE(0xA11,arg=0) -> BCTR/BCAR/sphere/LPDPRx (only if the corresponding DT data is available) -> 3 (28B) -> time sync from 0xA004C/0xA0050. Reproduce the exact 0x74/0xC0100/0xC011C/0xC010C handshake first, since none of this works without it.

## next_steps

Implement hx_isp_deinit() in the exact reverse order: CISP CH_STOP(0x101) per sensor channel, POWER_DOWN(1), kick 0xF7FBDFF9 to 0xC0100, async opcode 0x10, poll 0xC0100 for 0x08042006 (1 ms x1001), 10 ms delay, then for ISP version 6/7 writel(0) to 0x14/0x18/0x20/0x24 and poll 0x1C and 0x28 to zero, disable IRQ at 0x40104, free channels/arena, and finally writel(0xFEEDBABE, 0xC0104). Optionally implement PerformPowerGatingDisabledReset (0x100044=0, 50 ms, 0x14/0x18/0x20/0x24=0xFFFF, 0x100A00/04/08=0xFFFFFFFF, 8 reads of 0x10081C, 50 ms) when the sentinel is seen.

## next_steps

Add bring-up instrumentation matching the kext: print fISPVersion (0xA0000>>16), the three handshake milestones (wake, second int, magic-1 clear), numIPCChannels/ipcQueueSize/heap request, the full channel table, and the doorbell/IRQ counts. This makes it possible to distinguish 'CPU never woke' (no 0x08042006 on 0xC011C) from 'firmware booted but channel table/transport broken'.

## next_steps

Before touching the phone, validate the IOProcessor port in user space (or a KUnit-style test): two software endpoints over one 0x40-byte-slot array, one with dir=1 and one with dir=0, sending/receiving request/response tuples, must reproduce the exact index/parity behavior (slot k request bit 0, response bit 1, readIndex seeded by Send). Only then wire it to the device.

## risks

The ISP CPU firmware image is not present in the local tree or the kext; without an image hashing to one of the two constants the CPU will not boot. The digests identify the exact supported firmwares, so an image from a different iOS build may fail.

## risks

The firmware buffer and IPC arena are passed to the ISP CPU as 32-bit DART IOVAs. On Linux this requires the dart-isp IOMMU (DT iommu-parent phandle 0x71, ISP+0x28000 dart window) or a physical-address/bypass scheme that the kext does not exercise; using arbitrary DMA addresses will make 0x100008 point at unmapped memory and the CPU will hang.

## risks

The 0x100000 CPU/MMU register block is only partially configured by the kext (0x100008/10/18/20/28/30/3C/44); any additional setup normally done by iBoot, the ISP boot ROM or AppleARMPlatform is not observable in this binary, so the exact register semantics (0x100028=0xFFFFF000, 0x100044=0x30) are reproduced blind.

## risks

The first 0x08042006 wake signal is produced by the ISP CPU boot ROM; the trigger conditions (power sequencing, clock/gate order, mailbox clearing) are inferred. If Linux reaches the poll and times out, the cause will be power/clock/DART rather than the handshake code itself.

## risks

The IOProcessorChannel protocol is fully recovered from this kext (host side), but the firmware-side implementation is not in the binary. The request/response slot-parity model and index seeding are inferred from the host code and are self-consistent, yet must be validated against real firmware; an off-by-one in readIndex seeding will drop the first response or deadlock the ring.

## risks

The CISP opcodes 0x03, 0x10 and 0x11 have no naming strings; their payloads are recovered exactly, but their semantics are inferred. Sending them in the right order with the right addresses matters (especially 0x11, which hands the firmware the DART-mapped PMGR+0x4000 page).

## risks

The kext writes the 0x74 params block into an allocation of exactly 0x74 bytes (rounded to 0x80 by its allocator) but the override-NVM channel map permits channel 8, which writes at block+0x90; a Linux port should allocate at least 0x100 bytes for the block and replicate the map to avoid a heap overflow if a 9th NVM override is ever loaded.

## risks

This binary is AppleH9CameraInterface 2.24.0 (iOS 10.0 era) matched to the isp,t8010/s5l8960x node. A different iOS build on the device could change the firmware digests, channel-table layout or handshake magic; all recovered constants must be re-validated against the actual kext/firmware flashed on the phone.

## risks

The shared-memory transports assume cache coherency: the kext installs NULL IOProcessor cache hooks and relies on IOSurface/IOMMU coherency plus a DSB. On Linux use dma_alloc_coherent (or explicit clean/invalidate by VA) for the firmware buffer, IPC arena and all channel slot arrays, or the firmware will see stale slots.
