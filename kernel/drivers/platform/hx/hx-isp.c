// SPDX-License-Identifier: GPL-2.0
/*
 * Hx / Apple t8010 ISP bring-up driver
 *
 * Minimal driver for the ISP block found on Apple A10 (t8010) devices.
 * It maps the ISP register window and the PMGR window, enables the
 * power/clock gates listed in the device tree, and logs the ISP ID /
 * revision register plus a few status registers.  There is no camera
 * capture support here yet: this exists to prove that Linux can reach
 * and power the ISP, and to read fISPVersion (ISP base + 0xA0000 >> 16)
 * the same way AppleH9CamIn::start does.
 *
 * Gate mapping recovered from the AppleH9CamIn kext and the iOS device
 * tree; offsets cross-checked against the PMGR device table and
 * mainline t8010-pmgr.dtsi (15/15 known gates match).
 */

#include <linux/delay.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

/* Register offsets inside the ISP window (verified from AppleH9CamIn). */
#define ISP_ID_REG		0x000a0000u
#define ISP_TIME_LO_REG		0x000a004cu
#define ISP_TIME_HI_REG		0x000a0050u
#define ISP_IRQ_STATUS_REG	0x00040100u
#define ISP_IRQ_ENABLE_REG	0x00040104u
#define ISP_MAILBOX_REG		0x000c0100u
#define ISP_MAILBOX_COUNT	8

/* ISP CPU / firmware handshake (AppleH9CamIn ISP_Init). */
#define ISP_MAILBOX_FLAGS	0x000c0104u
#define ISP_MAILBOX_HEAP	0x000c010cu
#define ISP_WAKE_STATUS		0x000c011cu
#define ISP_WAKE_MAGIC		0x08042006u
#define ISP_SENTINEL		0xfeedbabeu

#define ISP_CPU_BASE_REG	0x00100008u	/* firmware DART base */
#define ISP_CPU_MMU_MASK	0x00100028u
#define ISP_CPU_CTRL_44		0x00100044u

#define ISP_FW_SIZE		0x00600000u	/* 6 MiB firmware buffer */
#define ISP_IPC_SIZE		0x00018000u	/* 96 KiB IPC arena */
#define ISP_PLATFORM_ID		0x90u		/* D101AP sensor-type */

/*
 * Firmware heap base, published in the parameter block at +0x10.  The FFW
 * copies it into its device object (+0xc0) and uses it two ways: its
 * page-table code maps [base|0x80000000] -> [base] (the 0x80000000 window is
 * its RAM view), and the allocator runs at the same base|0x80000000 VA.
 * Both resolve to physical base, which is therefore also the DART IOVA every
 * heap access uses.
 *
 * iOS 15.5 places this heap at phy 0x00640000, not at the end of main memory
 * (0x00600000): the FFW keeps its shared-memory window base and static
 * bookkeeping in 0x600000..0x640000, and its banner reports
 * "Extra heap : base : 0x80640000 [phy = 0x00640000]".  With the heap at
 * 0x600000 that window overlapped the allocator's free list; new(0x68)
 * returned NULL during CISP START.  Match Apple: heap at 0x640000 and a
 * host-backed 0x40000 scratch region at the shared window base.
 */
#define HX_ISP_FW_BASE		0x02000000u
#define HX_ISP_FW_HEAP_REL	0x00640000u	/* iOS heap base, above 0x600000 */
#define HX_ISP_SHWIN_REL	0x00600000u	/* shared-window head (iOS keeps
						 * its static shared state here) */
#define HX_ISP_SHWIN_SIZE	0x00040000u
#define HX_ISP_IPC_REL		0x007e0000u	/* IPC arena, fw-relative */

/* CISP IPC transport (AppleH9CamIn IOProcessorChannel). */
#define ISP_DOORBELL_RING	0x000c0500u
#define ISP_DOORBELL_ACK	0x000c050cu
/* AP->ISP doorbell: bits 1/2/4/8 (Apple's four ping stubs). */
#define ISP_AP_DOORBELL		0x000c0500u
/*
 * Firmware-visible bump area for host shared buffers (above the heap).
 * 0x2d00000..0x2e00000 is reserved for the channel boot-argument buffers so
 * the upward-growing bump can never collide with them.
 */
#define HX_ISP_SHM_BASE		0x02e00000u
#define ISP_MAX_CHANNELS	32
#define ISP_SLOT_SIZE		0x40
#define ISP_CHAN_TABLE_ENTRY	0x100
#define ISP_CMD_ARENA_OFF	0x16000u	/* free area above the channel slots */
/*
 * Each CISP command gets its own arena slot.  The firmware replies in the
 * buffer named by the request's address, so unique addresses make a late
 * reply to an earlier command distinguishable from this command's reply
 * (with one shared buffer, a 30-40 s late reply was regularly misread as
 * the result of whatever command the driver had just sent).
 */
#define ISP_CMD_SLOTS		4
#define ISP_CMD_SLOT_SIZE	0x400
#define ISP_CMD_ARENA_SIZE	(ISP_CMD_SLOTS * ISP_CMD_SLOT_SIZE)

#define CISP_CMD_START		0x0000
#define CISP_CMD_PRINT_ENABLE	0x0004
#define CISP_CMD_CH_ENUM	0x0003
#define CISP_CMD_SET_ISP_PMU_BASE 0x0011

/*
 * The FFW services CISP commands on its own task schedule; on hephaestus the
 * replies arrive well after 2 s (the shared-buffer burst and the boot-time
 * sensor scan run first).  A short timeout made the driver consume replies
 * out of order via the 250 ms poll and report -110 even though the command
 * ran.  Wait long enough for the in-order reply.
 */
#define CISP_CMD_TIMEOUT_MS	180000    /* FFW takes ~60 s to reach command processing */

/*
 * Boot-argument array, 12 dwords at parameter block +0x40 (iOS kext
 * ISP_Init): entry [0] is the camFWArg0 property, [1] a flag byte, and the
 * per-channel entries are (channel buffer address - surface base), i.e. an
 * FFW-relative address in the shared-memory window (base 0x00600000).  On
 * iPhone9,3 the kext publishes ch0 at index 3 and ch2 at index 6; index 4
 * (ch1) stays zero because that channel has no set-file.  iOS places them at
 * 0x04aa8000/0x04ab0000, beyond the 0x06000000 ISP DART ceiling for our
 * 0x02000000 firmware base, so use equivalent addresses inside the shared
 * window that our DART can translate.  The buffers sit in the 1 MiB hole
 * between the heap top (0x2d00000) and the shared-buffer bump area (moved to
 * 0x2e00000), clear of the ISP register aliases at 0x3b00000/0x3d40000.
 * They are 0x8000 apart, matching the iOS channel-buffer stride.
 */
#define HX_ISP_ARG_CH0_REL	0x02d00000u
#define HX_ISP_ARG_CH2_REL	0x02d08000u
#define HX_ISP_ARG_BUF_SIZE	0x00008000u
#define HX_ISP_BOOTARG_BASE	0x40u
#define HX_ISP_BOOTARG_CH0_IDX	3
#define HX_ISP_BOOTARG_CH2_IDX	6
#define ISP_PMU_BASE		0x00620000u

/*
 * Camera rail switch, settable on the kernel command line as hx_isp.rails=1.
 * The firmware wake is triggered from user space through /dev/hx-isp-fw
 * instead, so it can run after Android is up with a live dmesg capture.
 */
static bool hx_isp_enable_rails = true;
module_param_named(rails, hx_isp_enable_rails, bool, 0644);
MODULE_PARM_DESC(rails, "Enable the four D2333 camera power rails");

/*
 * The magic-1 mailbox clear does not complete on this firmware even with the
 * kext's ~10 s window.  Default to continuing into the CISP phase anyway so
 * the firmware can prove whether it is alive; set hx_isp.strict_magic=1 to
 * abort exactly like the kext.
 */
static int hx_isp_strict_magic;
module_param_named(strict_magic, hx_isp_strict_magic, int, 0644);
MODULE_PARM_DESC(strict_magic, "Abort ISP init if the magic-1 clear times out");

/*
 * Controlled boot: writing "hold" to /sys/kernel/debug/hx-isp/cisp suppresses
 * the automatic CISP init, so the firmware can be started with zero host
 * commands and observed; "init" runs the sequence by hand; "auto" restores
 * the default.  This separates a firmware-side boot failure from one caused
 * by a host command.
 */
static int hx_isp_cisp_hold;

/*
 * The FFW application is linked at ISP address 0 and, once it enables its
 * MMU (ARM helper 0x1690 sets SCTLR.M from inside 0x1fa4), it installs an
 * identity map for its whole low address space (VA 0 - 0x6F600000 ->
 * PA 0 - 0x6F600000) and switches TTBR0 to page tables that live at image
 * offsets (TTBR0 = 0x464000, level-2 tables at 0x46b000).  Its IPC arena is
 * addressed at the firmware-relative offset 0x7e0000.  Every one of those
 * addresses must therefore be a valid DART IOVA after the MMU switch, while
 * the boot ROM still needs the real firmware base in its base-offset window
 * before it.  Keep fw_base as programmed and alias the same pages at the
 * addresses the identity map will produce; hx_isp.identity_alias=0 disables
 * the aliases for experiments.
 */
static int hx_isp_identity_alias = 1;
module_param_named(identity_alias, hx_isp_identity_alias, int, 0644);
MODULE_PARM_DESC(identity_alias, "Alias firmware buffers where the FFW identity map expects them");

/* PMGR pwrstate register bits (Apple pwrstate ABI). */
#define PMGR_PS_TARGET		0x0000000fu
#define PMGR_PS_ACTIVE		0x000000f0u
#define PMGR_PWRDN_BITS		(3u << 8)	/* bits 8/9: power down */
#define PMGR_CLK_ON		(1u << 28)	/* bit 28: keep clock on */

#define ISP_GATE_SYS_ID		0x18

struct hx_isp_gate {
	u16 id;
	u32 off;
	const char *name;
};

static const struct hx_isp_gate hx_isp_gate_table[] = {
	{ 0x18, 0x802d0, "isp-sys" },
	{ 0x5c, 0x80130, "isp-sens0" },
	{ 0x5d, 0x80138, "isp-sens1" },
	{ 0x5e, 0x80140, "isp-sens2" },
	/*
	 * The six sub-block gates live in the 0x4000 page that the iOS kext
	 * maps as "ispSubBlockPowerRegs" (physical 0x20e084000), not in the
	 * 0x2c0/0x130 bank.  Offsets decoded from the pmgr device table and
	 * cross-checked against the kext window.  All offsets are from the
	 * PMGR base (0x20e000000), so the gate bank at 0x20e080000 is 0x80xxx.
	 */
	{ 0x80, 0x84000, "isp-rsts0" },
	{ 0x81, 0x84008, "isp-rsts1" },
	{ 0x82, 0x84010, "isp-vis" },
	{ 0x83, 0x84018, "isp-be" },
	{ 0x84, 0x84020, "isp-pearl" },
	{ 0x85, 0x84028, "dprx" },
	/* 0x86/0x87 are ISP-SOC-FAST/ISP-MEM-FAST performance domains,
	 * pmgr descriptor 0: there is no gate register to poke. */
};

struct hx_isp_channel {
	char name[0x20];
	u8 *slots;
	u32 num_slots;
	u32 dir;	/* 1 = host is the producer (Source == 0) */
	u32 type;	/* doorbell/IRQ bit */
	u32 read_idx;
	u32 write_idx;
	u32 rx_count;
	u32 tx_count;
};

struct hx_isp {
	struct device *dev;
	void __iomem *base;
	void __iomem *pmgr;
	struct miscdevice mdev;
	void *fw_va;
	void *ipc_va;
	struct page *fw_pages;
	dma_addr_t fw_dma;	/* DMA-API IOVA of the firmware buffer */
	dma_addr_t fw_base;	/* ISP-visible firmware base (0 = linked addr) */
	dma_addr_t ipc_dma;
	void *heap_va;		/* firmware heap (params block +0x10/+0x14) */
	dma_addr_t heap_dma;
	u32 heap_size;
	void *shwin_va;		/* shared-window head (0x600000..0x640000) */
	dma_addr_t shwin_dma;
	/* Per-channel boot-argument buffers (params +0x40 [3]/[6]). */
	void *argbuf_va[2];
	dma_addr_t argbuf_dma[2];
	size_t fw_len;
	bool fw_ready;

	int irq;
	u32 nchans;
	struct hx_isp_channel chans[ISP_MAX_CHANNELS];
	spinlock_t cmd_lock;
	wait_queue_head_t cmd_wait;
	u32 cmd_addr;
	u32 cmd_slot;		/* rotating arena slot for the next command */
	u32 cmd_op;		/* opcode of the command awaiting its reply */
	bool cmd_done;
	u16 cmd_ack;
	u8 *cmd_buf;
	u32 cmd_len;

	struct delayed_work shm_work;
	struct delayed_work cam_work;
	void __iomem *gpio_base;	/* SoC pinctrl block (camera pins) */
	u64 shm_next;		/* fw-PA bump for shared buffers */
	u32 shm_count;
	u32 shm_poll;
	bool cisp_ready;	/* full PRINT_ENABLE->START->CH_ENUM completed */
	void *shm_va[32];
	u32 shm_len[32];
	u64 shm_fw[32];		/* firmware-relative base of each shared buffer */
};

/* Read a little-endian u32 at an unaligned-safe offset in DMA memory. */
static inline u32 hx_isp_rd32(const void *p)
{
	return *(const u32 *)p;
}

static inline void hx_isp_wr32(void *p, u32 v)
{
	*(u32 *)p = v;
}

static void hx_isp_dump_subblock(struct hx_isp *isp)
{
	dev_info(isp->dev,
		 "PMGR+0x84000 sub-block window: %08x %08x %08x %08x %08x %08x %08x %08x\n",
		 readl(isp->pmgr + 0x84000), readl(isp->pmgr + 0x84004),
		 readl(isp->pmgr + 0x84008), readl(isp->pmgr + 0x8400c),
		 readl(isp->pmgr + 0x84010), readl(isp->pmgr + 0x84014),
		 readl(isp->pmgr + 0x84018), readl(isp->pmgr + 0x8401c));
	dev_info(isp->dev,
		 "PMGR+0x84020 sub-block window: %08x %08x %08x %08x\n",
		 readl(isp->pmgr + 0x84020), readl(isp->pmgr + 0x84024),
		 readl(isp->pmgr + 0x84028), readl(isp->pmgr + 0x8402c));
}

static void hx_isp_dump_cpu(struct hx_isp *isp)
{
	dev_info(isp->dev,
		 "ISP CPU block: 0x100000=%08x 0x100004=%08x 0x100008=%08x 0x10000c=%08x\n",
		 readl(isp->base + 0x100000), readl(isp->base + 0x100004),
		 readl(isp->base + 0x100008), readl(isp->base + 0x10000c));
	dev_info(isp->dev,
		 "ISP CPU block: 0x100010=%08x 0x100028=%08x 0x100044=%08x 0x10081c=%08x\n",
		 readl(isp->base + 0x100010), readl(isp->base + 0x100028),
		 readl(isp->base + 0x100044), readl(isp->base + 0x10081c));
	dev_info(isp->dev,
		 "ISP CPU block: 0x100a00=%08x 0x100a04=%08x 0x100a08=%08x\n",
		 readl(isp->base + 0x100a00), readl(isp->base + 0x100a04),
		 readl(isp->base + 0x100a08));
}

/* PerformPowerGatingDisabledReset from AppleH9CamIn. */
static void hx_isp_cpu_reset(struct hx_isp *isp)
{
	void __iomem *b = isp->base;
	int i;

	writel(0, b + ISP_CPU_CTRL_44);
	msleep(50);
	writel(0xffff, b + 0x14);
	writel(0xffff, b + 0x18);
	writel(0xffff, b + 0x20);
	writel(0xffff, b + 0x24);
	writel(0xffffffff, b + 0x100a00);
	writel(0xffffffff, b + 0x100a04);
	writel(0xffffffff, b + 0x100a08);
	for (i = 0; i < 8; i++)
		readl(b + 0x10081c);
	msleep(50);
}

/* Wait for the ISP CPU boot ROM to publish its wake magic. */
static int hx_isp_wait_wake(struct hx_isp *isp, const char *what)
{
	u32 val = 0;
	int i;

	for (i = 0; i < 1001; i++) {
		val = readl(isp->base + ISP_WAKE_STATUS);
		if (val == ISP_WAKE_MAGIC) {
			dev_info(isp->dev, "ISP CPU %s: 0xC011C=0x%08x\n",
				 what, val);
			return 0;
		}
		msleep(10);
	}

	dev_err(isp->dev, "ISP CPU %s timeout: 0xC011C=0x%08x "
		"0xC0100=0x%08x 0xC0104=0x%08x 0xC010C=0x%08x 0x40100=0x%08x\n",
		what, val, readl(isp->base + ISP_MAILBOX_REG),
		readl(isp->base + ISP_MAILBOX_FLAGS),
		readl(isp->base + ISP_MAILBOX_HEAP),
		readl(isp->base + ISP_IRQ_STATUS_REG));
	return -ETIMEDOUT;
}

/*
 * Translate a firmware-relative offset to a kernel address in one of the two
 * DMA buffers.  Returns NULL when the range does not fit either buffer.
 */
static u8 *hx_isp_rel_to_va(struct hx_isp *isp, u32 off, u32 len)
{
	u32 fw_rel = HX_ISP_IPC_REL;
	int i;

	if ((u64)off + len <= ISP_FW_SIZE)
		return (u8 *)isp->fw_va + off;
	if (off >= fw_rel && (u64)off + len <= (u64)fw_rel + ISP_IPC_SIZE)
		return (u8 *)isp->ipc_va + (off - fw_rel);
	/* The firmware logs and command payloads also live in the extra heap
	 * and in the host-provided shared buffers; map those too so TERMINAL
	 * messages print their text instead of a bare address. */
	if (isp->heap_va && off >= HX_ISP_FW_HEAP_REL &&
	    (u64)off + len <= (u64)HX_ISP_FW_HEAP_REL + isp->heap_size)
		return (u8 *)isp->heap_va + (off - HX_ISP_FW_HEAP_REL);
	for (i = 0; i < 32; i++) {
		if (!isp->shm_va[i] || !isp->shm_fw[i])
			continue;
		if (off >= isp->shm_fw[i] &&
		    (u64)off + len <= isp->shm_fw[i] + isp->shm_len[i])
			return (u8 *)isp->shm_va[i] + (off - isp->shm_fw[i]);
	}
	return NULL;
}

static struct hx_isp_channel *hx_isp_chan_by_name(struct hx_isp *isp,
						  const char *name)
{
	int i;

	for (i = 0; i < isp->nchans; i++)
		if (!strcmp(isp->chans[i].name, name))
			return &isp->chans[i];
	return NULL;
}

/*
 * The firmware writes its log/status text into message buffers in the fw or
 * IPC arena: print the printable prefix of any message we consume.
 */
static void hx_isp_log_msg(struct hx_isp *isp, const char *what, u32 addr,
			   u32 size, u32 tag)
{
	u8 *m;
	u32 n;

	m = hx_isp_rel_to_va(isp, addr, min_t(u32, size, 0x400));
	if (m && size) {
		n = min_t(u32, size, 0xc0);
		dev_info(isp->dev, "channel %s: msg addr=0x%08x size=0x%x tag=0x%x text='%.*s'\n",
			 what, addr, size, tag, n, m);
	} else {
		dev_info(isp->dev,
			 "channel %s: msg addr=0x%08x size=0x%x tag=0x%x\n",
			 what, addr, size, tag);
	}
}

/* Producer path: publish a message in the next free slot and ring the bell. */
static int hx_isp_chan_send(struct hx_isp *isp, struct hx_isp_channel *ch,
			    u32 addr, u32 size, u32 tag)
{
	unsigned long flags;
	u8 *slot;
	u32 newwrite;
	int ret = -1;

	spin_lock_irqsave(&isp->cmd_lock, flags);
	if (ch->write_idx != (u32)-1) {
		slot = ch->slots + ch->write_idx * ISP_SLOT_SIZE;
		*(u32 *)(slot + 4) = size;
		*(u32 *)(slot + 8) = tag;
		wmb();
		*(u32 *)slot = (ch->dir ^ 1) | addr;
		if (ch->read_idx == (u32)-1)
			ch->read_idx = ch->write_idx;
		newwrite = (ch->write_idx == ch->num_slots - 1) ?
			0 : ch->write_idx + 1;
		ch->write_idx = (ch->read_idx == newwrite) ? (u32)-1 : newwrite;
		ch->tx_count++;
		ret = 0;
	}
	spin_unlock_irqrestore(&isp->cmd_lock, flags);

	if (ret == 0)
		writel(1u << ch->type, isp->base + ISP_DOORBELL_RING);
	return ret;
}

/* Consumer path: take one message from the ring if its parity matches. */
static int hx_isp_chan_receive(struct hx_isp *isp, struct hx_isp_channel *ch,
			       u32 *addr, u32 *size, u32 *tag)
{
	unsigned long flags;
	u8 *slot;
	u32 hdr, newread;
	int ret = -1;

	spin_lock_irqsave(&isp->cmd_lock, flags);
	if (ch->read_idx != (u32)-1) {
		slot = ch->slots + ch->read_idx * ISP_SLOT_SIZE;
		hdr = *(u32 *)slot;
		if (((hdr ^ ch->dir) & 1) == 0) {
			*addr = hdr & ~3u;
			*size = *(u32 *)(slot + 4);
			*tag = *(u32 *)(slot + 8);
			if (ch->write_idx == (u32)-1)
				ch->write_idx = ch->read_idx;
			newread = (ch->read_idx == ch->num_slots - 1) ?
				0 : ch->read_idx + 1;
			ch->read_idx = (ch->write_idx == newread) ?
				(u32)-1 : newread;
			ch->rx_count++;
			ret = 0;
		}
	}
	spin_unlock_irqrestore(&isp->cmd_lock, flags);
	return ret;
}

/* Type-2 channels are consumed and immediately freed in the ISR. */
static int hx_isp_chan_rx_unidir(struct hx_isp *isp,
				 struct hx_isp_channel *ch,
				 u32 *addr, u32 *size, u32 *tag)
{
	unsigned long flags;
	u8 *slot;
	u32 hdr, newread;
	int ret = -1;

	spin_lock_irqsave(&isp->cmd_lock, flags);
	if (ch->read_idx != (u32)-1) {
		slot = ch->slots + ch->read_idx * ISP_SLOT_SIZE;
		hdr = *(u32 *)slot;
		if (((hdr ^ ch->dir) & 1) == 0) {
			*addr = hdr & ~3u;
			*size = *(u32 *)(slot + 4);
			*tag = *(u32 *)(slot + 8);
			newread = (ch->read_idx == ch->num_slots - 1) ?
				0 : ch->read_idx + 1;
			ch->read_idx = newread;
			*(u32 *)slot = ch->dir ^ 1;
			ch->rx_count++;
			ret = 0;
		}
	}
	spin_unlock_irqrestore(&isp->cmd_lock, flags);
	return ret;
}

static void hx_isp_shm_work(struct work_struct *w);
static int hx_isp_io_pending(struct hx_isp *isp);
static int hx_isp_cmd_poll(struct hx_isp *isp);

static irqreturn_t hx_isp_irq(int irq, void *devid)
{
	struct hx_isp *isp = devid;
	u32 status;
	int i;

	status = readl(isp->base + ISP_IRQ_STATUS_REG);
	if (!status)
		return IRQ_NONE;
	writel(status, isp->base + ISP_DOORBELL_ACK);

	for (i = 0; i < isp->nchans; i++) {
		struct hx_isp_channel *ch = &isp->chans[i];
		u32 addr, size, tag;

		if (!(status & (1u << ch->type)))
			continue;
		if (ch->type == 2) {
			if (hx_isp_chan_rx_unidir(isp, ch, &addr, &size, &tag) == 0)
				hx_isp_log_msg(isp, ch->name, addr, size, tag);
			continue;
		}
		if (hx_isp_chan_receive(isp, ch, &addr, &size, &tag) == 0) {
			if (ch->dir && !strcmp(ch->name, "IO") &&
			    addr == isp->cmd_addr) {
				u32 rop = isp->cmd_buf ?
					*(u32 *)(isp->cmd_buf + 4) : 0xffffffffu;

				/*
				 * Every CISP command reuses the same arena
				 * buffer, and the firmware echoes the command
				 * opcode at +4.  A late reply to an earlier
				 * command arrives with that earlier opcode:
				 * never credit it to the command we are
				 * waiting for.
				 */
				if (rop != isp->cmd_op) {
					dev_info(isp->dev,
						 "IO: stale reply op 0x%x (waiting 0x%x)\n",
						 rop, isp->cmd_op);
					continue;
				}
				isp->cmd_ack = isp->cmd_buf ?
					*(u16 *)(isp->cmd_buf + 6) : 0;
				isp->cmd_len = size;
				isp->cmd_done = true;
				wake_up(&isp->cmd_wait);
			} else {
				hx_isp_log_msg(isp, ch->name, addr, size, tag);
			}
			if (!strcmp(ch->name, "SHAREDMALLOC"))
				schedule_work(&isp->shm_work.work);
		}
	}

	return IRQ_HANDLED;
}

/*
 * Send one CISP command over the IO channel and wait for the firmware's
 * response in the same slot (the response lands in the arena buffer).
 */
static int hx_isp_cmd_send(struct hx_isp *isp, u32 opcode,
			   const void *payload, u32 payload_len,
			   unsigned long timeout_ms, void *resp,
			   u32 resp_len)
{
	struct hx_isp_channel *io;
	unsigned long flags;
	u32 len = 8 + payload_len, enc, off;
	long left;
	int ret;

	io = hx_isp_chan_by_name(isp, "IO");
	if (!io || !io->dir) {
		dev_err(isp->dev, "no host-producer IO channel\n");
		return -ENODEV;
	}
	off = ISP_CMD_ARENA_OFF +
	      (isp->cmd_slot++ % ISP_CMD_SLOTS) * ISP_CMD_SLOT_SIZE;
	if (off + ALIGN(len, 0x40) > ISP_IPC_SIZE ||
	    off + ALIGN(len, 0x40) > ISP_CMD_ARENA_OFF + ISP_CMD_ARENA_SIZE) {
		dev_err(isp->dev, "command does not fit the IPC arena\n");
		return -ENOSPC;
	}

	isp->cmd_buf = isp->ipc_va + off;
	memset(isp->cmd_buf, 0, ALIGN(len, 0x40));
	*(u32 *)(isp->cmd_buf + 4) = opcode;
	if (payload && payload_len)
		memcpy(isp->cmd_buf + 8, payload, payload_len);
	wmb();

	enc = HX_ISP_IPC_REL + off;
	spin_lock_irqsave(&isp->cmd_lock, flags);
	isp->cmd_addr = enc;
	isp->cmd_op = opcode;
	isp->cmd_done = false;
	isp->cmd_ack = 0xffff;
	isp->cmd_len = len;
	spin_unlock_irqrestore(&isp->cmd_lock, flags);

	ret = hx_isp_chan_send(isp, io, enc, len, 0);
	if (ret) {
		dev_err(isp->dev, "IO channel full for opcode 0x%x\n", opcode);
		return -EBUSY;
	}
	/* timeout_ms == 0: fire-and-forget (iOS does not block on these). */
	if (!timeout_ms)
		return 0;

	{
		unsigned long deadline = jiffies +
					 msecs_to_jiffies(timeout_ms);

		while (time_before(jiffies, deadline)) {
			if (isp->cmd_done)
				break;
			if (hx_isp_cmd_poll(isp))
				break;
			msleep(5);
		}
		left = isp->cmd_done ? 1 : 0;
	}
	if (!left) {
		dev_err(isp->dev,
			"CISP opcode 0x%x timed out (0xC011C=0x%08x 0x40100=0x%08x)\n",
			opcode, readl(isp->base + ISP_WAKE_STATUS),
			readl(isp->base + ISP_IRQ_STATUS_REG));
		return -ETIMEDOUT;
	}
	if (isp->cmd_ack) {
		dev_err(isp->dev, "CISP opcode 0x%x ack=0x%x\n", opcode,
			isp->cmd_ack);
		return -EIO;
	}
	if (resp && resp_len) {
		/*
		 * The firmware can answer with a short reply slot while still
		 * writing results into the request buffer (CH_I2C_READ puts
		 * the data at +0x18).  Copy back at least our whole request
		 * payload, not just the reported reply size.
		 */
		u32 want = len > 0x20 ? len : 0x20;
		u32 n = min(resp_len, want - 8);

		memcpy(resp, isp->cmd_buf + 8, n);
		memset((u8 *)resp + n, 0, resp_len - n);
	}
	return 0;
}

/*
 * Parse the channel description table published by the IPC firmware into
 * hx_isp_channel objects and initialize each ring the way the kext's
 * IOProcessorChannel::Create does (Source 0 = host producer).
 */
static int hx_isp_chan_parse(struct hx_isp *isp, u32 ch_off, u32 num)
{
	struct device *dev = isp->dev;
	u32 i;

	isp->nchans = 0;
	for (i = 0; i < min_t(u32, num, ISP_MAX_CHANNELS); i++) {
		struct hx_isp_channel *ch = &isp->chans[i];
		u32 off = ch_off + i * ISP_CHAN_TABLE_ENTRY;
		u8 *rec, *slots;
		u32 source, type, nslots, slotoff, j;

		rec = hx_isp_rel_to_va(isp, off, ISP_CHAN_TABLE_ENTRY);
		if (!rec) {
			dev_err(dev, "channel %u record at 0x%x outside buffers\n",
				i, off);
			continue;
		}
		source = hx_isp_rd32(rec + 0x40);
		type = hx_isp_rd32(rec + 0x44);
		nslots = hx_isp_rd32(rec + 0x48);
		slotoff = hx_isp_rd32(rec + 0x4c);

		slots = hx_isp_rel_to_va(isp, slotoff,
					 nslots > 0x4000 ? 0x4001 * ISP_SLOT_SIZE :
					 nslots * ISP_SLOT_SIZE);
		if (!nslots || nslots > 0x4000 || !slots) {
			dev_err(dev, "channel %u slots bad (n=%u off=0x%x)\n",
				i, nslots, slotoff);
			continue;
		}

		memcpy(ch->name, rec, 0x1f);
		ch->name[0x1f] = 0;
		ch->slots = slots;
		ch->num_slots = nslots;
		ch->type = type;
		ch->dir = (source == 0);
		ch->rx_count = 0;
		ch->tx_count = 0;

		if (ch->dir) {
			for (j = 0; j < nslots; j++) {
				u8 *s = slots + j * ISP_SLOT_SIZE;

				*(u32 *)(s + 0) = ch->dir;
				*(u32 *)(s + 4) = 0;
				*(u32 *)(s + 8) = 0;
			}
			ch->read_idx = (u32)-1;
			ch->write_idx = 0;
		} else {
			ch->read_idx = 0;
			ch->write_idx = (u32)-1;
		}

		dev_info(dev,
			 "channel %u '%s': type=%u source=%u slots=%u at +0x%x (host %s)\n",
			 i, ch->name, type, source, nslots, slotoff,
			 ch->dir ? "producer" : "consumer");
		isp->nchans = i + 1;
	}

	return isp->nchans ? 0 : -ENODEV;
}

/*
 * The firmware publishes a magic-1 mailbox write once its channels exist;
 * clear it (poll back to zero), then unmask the ISP doorbell IRQs.
 */
/* Peek at the firmware's rings without consuming anything. */
static void hx_isp_dump_terminal(struct hx_isp *isp)
{
	u32 c;

	for (c = 0; c < isp->nchans; c++) {
		struct hx_isp_channel *t = &isp->chans[c];
		u32 i;

		if (t->dir)
			continue;
		dev_info(isp->dev, "%s ring: %u slots, read_idx=%d write_idx=%d rx=%u\n",
			 t->name, t->num_slots, (int)t->read_idx,
			 (int)t->write_idx, t->rx_count);
		for (i = 0; i < min_t(u32, t->num_slots, 4); i++) {
			u32 hdr = *(u32 *)(t->slots + i * ISP_SLOT_SIZE);
			u32 size = *(u32 *)(t->slots + i * ISP_SLOT_SIZE + 4);
			u32 addr = hdr & ~3u;

			dev_info(isp->dev, "%s slot %u: hdr=0x%08x size=%u\n",
				 t->name, i, hdr, size);
			if (size && size < 0x1000)
				hx_isp_log_msg(isp, t->name, addr, size, 0);
		}
	}
	dev_info(isp->dev, "mailbox now: 0xC0100=%08x 0xC0104=%08x 0xC0108=%08x 0xC010C=%08x 0xC0110=%08x 0xC0114=%08x 0xC0118=%08x 0xC011C=%08x\n",
		 readl(isp->base + 0xc0100), readl(isp->base + 0xc0104),
		 readl(isp->base + 0xc0108), readl(isp->base + 0xc010c),
		 readl(isp->base + 0xc0110), readl(isp->base + 0xc0114),
		 readl(isp->base + 0xc0118), readl(isp->base + 0xc011c));
	dev_info(isp->dev, "IRQ now: status=0x%08x enable=0x%08x\n",
		 readl(isp->base + ISP_IRQ_STATUS_REG),
		 readl(isp->base + ISP_IRQ_ENABLE_REG));
}

static int hx_isp_magic1_poll(struct hx_isp *isp, const char *what, int ms)
{
	int i;

	writel(ISP_WAKE_MAGIC, isp->base + ISP_MAILBOX_HEAP);
	for (i = 0; i < ms / 10; i++) {
		if (!readl(isp->base + ISP_MAILBOX_HEAP)) {
			dev_info(isp->dev, "magic-1 cleared (%s) after %d ms\n",
				 what, i * 10);
			return 0;
		}
		msleep(10);
	}
	dev_warn(isp->dev, "magic-1 still set (%s): 0xC010C=0x%08x\n",
		 what, readl(isp->base + ISP_MAILBOX_HEAP));
	return -ETIMEDOUT;
}

static int hx_isp_magic1_clear(struct hx_isp *isp)
{
	/*
	 * Kext-faithful: exactly one magic write with the CPU IRQs still
	 * masked, and a 10 s poll window.  Re-writing the magic (and, worse,
	 * enabling CPU IRQs) before the firmware has acknowledged it changes
	 * the handshake the app sees and can hide a late clear.
	 */
	if (!hx_isp_magic1_poll(isp, "kext order", 10000))
		return 0;

	dev_err(isp->dev, "magic-1 clear never completed\n");

	dev_info(isp->dev, "CPU window: 0x100000=%08x 0x100004=%08x 0x100008=%08x 0x10000c=%08x\n",
		 readl(isp->base + 0x100000), readl(isp->base + 0x100004),
		 readl(isp->base + 0x100008), readl(isp->base + 0x10000c));
	dev_info(isp->dev, "CPU window: 0x100010=%08x 0x100014=%08x 0x100018=%08x 0x10001c=%08x\n",
		 readl(isp->base + 0x100010), readl(isp->base + 0x100014),
		 readl(isp->base + 0x100018), readl(isp->base + 0x10001c));
	dev_info(isp->dev, "CPU window: 0x100020=%08x 0x100024=%08x 0x100028=%08x 0x10002c=%08x\n",
		 readl(isp->base + 0x100020), readl(isp->base + 0x100024),
		 readl(isp->base + 0x100028), readl(isp->base + 0x10002c));
	dev_info(isp->dev, "CPU window: 0x100030=%08x 0x100034=%08x 0x10003c=%08x 0x100044=%08x\n",
		 readl(isp->base + 0x100030), readl(isp->base + 0x100034),
		 readl(isp->base + 0x10003c), readl(isp->base + 0x100044));
	dev_info(isp->dev, "CPU window: 0x14=%08x 0x18=%08x 0x1c=%08x 0x20=%08x 0x24=%08x 0x28=%08x 0x10081c=%08x\n",
		 readl(isp->base + 0x14), readl(isp->base + 0x18),
		 readl(isp->base + 0x1c), readl(isp->base + 0x20),
		 readl(isp->base + 0x24), readl(isp->base + 0x28),
		 readl(isp->base + 0x10081c));
	dev_info(isp->dev, "CPU window: 0x100a00=%08x 0x100a04=%08x 0x100a08=%08x\n",
		 readl(isp->base + 0x100a00), readl(isp->base + 0x100a04),
		 readl(isp->base + 0x100a08));
	dev_info(isp->dev, "ISP time: hi=%08x lo=%08x\n",
		 readl(isp->base + ISP_TIME_HI_REG),
		 readl(isp->base + ISP_TIME_LO_REG));

	/*
	 * The firmware RTOS writes an exception table at image offset
	 * 0x1CF000 (8x E59FF018 + absolute handler pointers).  The image is
	 * zero there, so anything non-zero proves the app executed.
	 */
	{
		u8 *w = (u8 *)isp->fw_va + 0x1cf000;

		dev_info(isp->dev, "fw+0x1CF000: %08x %08x %08x %08x %08x %08x %08x %08x\n",
			 hx_isp_rd32(w + 0x00), hx_isp_rd32(w + 0x04),
			 hx_isp_rd32(w + 0x08), hx_isp_rd32(w + 0x0c),
			 hx_isp_rd32(w + 0x10), hx_isp_rd32(w + 0x14),
			 hx_isp_rd32(w + 0x18), hx_isp_rd32(w + 0x1c));
		dev_info(isp->dev, "fw+0x1CF020: %08x %08x %08x %08x %08x %08x %08x %08x\n",
			 hx_isp_rd32(w + 0x20), hx_isp_rd32(w + 0x24),
			 hx_isp_rd32(w + 0x28), hx_isp_rd32(w + 0x2c),
			 hx_isp_rd32(w + 0x30), hx_isp_rd32(w + 0x34),
			 hx_isp_rd32(w + 0x38), hx_isp_rd32(w + 0x3c));
	}

	hx_isp_dump_terminal(isp);
	if (hx_isp_strict_magic)
		return -ETIMEDOUT;
	dev_warn(isp->dev, "continuing without the clear (strict_magic=0)\n");
	return 0;
}

/* PRINT_ENABLE -> START -> SET_ISP_PMU_BASE -> enumeration -> CH_INFO_GET. */
static void hx_isp_cisp_init(struct hx_isp *isp)
{
	struct device *dev = isp->dev;
	u8 resp[0x100];
	u8 cbuf[0xc0];
	u32 arg = 1, count = 0, i;
	int ret, ok = 1;

	/*
	 * Match the iOS 15.5 host order (mediaserverd + AppleH9CamIn): the
	 * FFW sees CISP_CMD_PRINT_ENABLE, then START, then
	 * CISP_CMD_SET_ISP_PMU_BASE (0x620000) before any channel command.
	 * PRINT_ENABLE reaches the DEBUG AGENT task; the host-producer slots
	 * are pre-seeded before the doorbell, which is what prevented the
	 * earlier NULL-message dispatch crash at 0x112248.
	 */
	/*
	 * iOS sends PRINT_ENABLE, START and SET_ISP_PMU_BASE back-to-back and
	 * does not block on a per-command reply.  Match that, then wait for
	 * the channel-enumeration reply alone; it can take tens of seconds
	 * while the FFW finishes its boot-time sensor scan and drains its
	 * command queue.  Replies echo the command opcode at +4, so a late
	 * reply to an earlier command can no longer be misread as this one's.
	 */
	msleep(50);
	ret = hx_isp_cmd_send(isp, CISP_CMD_PRINT_ENABLE, &arg, 4, 0,
			      NULL, 0);
	dev_info(dev, "CISP PRINT_ENABLE queued: %d\n", ret);
	if (ret)
		ok = 0;

	ret = hx_isp_cmd_send(isp, CISP_CMD_START, NULL, 0, 0, NULL, 0);
	dev_info(dev, "CISP START queued: %d\n", ret);
	if (ret)
		ok = 0;

	arg = ISP_PMU_BASE;
	ret = hx_isp_cmd_send(isp, CISP_CMD_SET_ISP_PMU_BASE, &arg, 4, 0,
			      NULL, 0);
	dev_info(dev, "CISP SET_ISP_PMU_BASE(0x%x) queued: %d\n",
		 ISP_PMU_BASE, ret);
	if (ret)
		ok = 0;

	msleep(200);
	memset(resp, 0, sizeof(resp));
	ret = hx_isp_cmd_send(isp, CISP_CMD_CH_ENUM, NULL, 0x14,
			      CISP_CMD_TIMEOUT_MS,
			      resp, sizeof(resp));
	if (!ret) {
		count = *(u32 *)(resp + 4);
		dev_info(dev,
			 "CISP channel enumeration: count=%u resp=%08x %08x %08x %08x %08x %08x\n",
			 count, *(u32 *)(resp + 0), *(u32 *)(resp + 4),
			 *(u32 *)(resp + 8), *(u32 *)(resp + 0xc),
			 *(u32 *)(resp + 0x10), *(u32 *)(resp + 0x14));
	} else {
		ok = 0;
		dev_err(dev, "CISP channel enumeration failed: %d\n", ret);
	}
	/*
	 * Latch once every command has been answered: the firmware buffers
	 * its own log, and re-firing the trio every poll floods and wraps it.
	 */
	isp->cisp_ready = ok;

	for (i = 0; i < min_t(u32, count, 5); i++) {
		memset(cbuf, 0, sizeof(cbuf));
		*(u32 *)cbuf = i;
		memset(resp, 0, sizeof(resp));
		ret = hx_isp_cmd_send(isp, 0x010d, cbuf, sizeof(cbuf),
				      CISP_CMD_TIMEOUT_MS,
				      resp, sizeof(resp));
		if (!ret)
			dev_info(dev,
				 "CISP CH_INFO_GET ch%u: %08x %08x %08x %08x %08x %08x %08x %08x\n",
				 i, *(u32 *)(resp + 0x50), *(u32 *)(resp + 0x54),
				 *(u32 *)(resp + 0x58), *(u32 *)(resp + 0x5c),
				 *(u32 *)(resp + 0x60), *(u32 *)(resp + 0x64),
				 *(u32 *)(resp + 0x68), *(u32 *)(resp + 0x6c));
		else
			dev_err(dev, "CISP CH_INFO_GET ch%u failed: %d\n", i,
				ret);
	}
}

static int hx_isp_alias_range(struct hx_isp *isp, u64 iova, dma_addr_t src,
			      u32 size, const char *what);
static int hx_isp_map_pmgr_page(struct hx_isp *isp);
static void *hx_isp_alloc_low(struct hx_isp *isp, size_t size,
			      dma_addr_t *dma_out, phys_addr_t *pa_out,
			      const char *what);
static u32 __maybe_unused hx_isp_app_to_pa(u32 addr);

/*
 * Race elimination, take two: the firmware starts its command tasks as soon
 * as the doorbell handshake completes and pops host-producer slots.  A slot
 * whose header is still zero can pass the firmware's empty test in the
 * direction that expects a message and is dispatched with a NULL payload,
 * killing the command task (PC 0x112248).  The channel layout is fixed
 * (channel table at arena+0, per-channel slot arrays at the offsets below),
 * so put the host-producer empty marker in place *before* the CPU is told to
 * go instead of racing the firmware after it publishes the table.
 */
static void hx_isp_preseed_slots(struct hx_isp *isp)
{
	static const struct { u32 off, slots; } prod[] = {
		{ 0x8700, 8 },	/* IO */
		{ 0x8900, 8 },	/* DEBUG */
		{ 0x8b00, 64 },	/* BUF_H2T */
	};
	unsigned int i;
	u32 j;

	for (i = 0; i < ARRAY_SIZE(prod); i++) {
		u8 *base;

		if (prod[i].off + prod[i].slots * ISP_SLOT_SIZE > ISP_IPC_SIZE)
			continue;
		base = (u8 *)isp->ipc_va + prod[i].off;
		for (j = 0; j < prod[i].slots; j++) {
			u8 *s = base + j * ISP_SLOT_SIZE;

			*(u32 *)(s + 0) = 1;
			*(u32 *)(s + 4) = 0;
			*(u32 *)(s + 8) = 0;
		}
	}
	wmb();
	dev_info(isp->dev,
		 "pre-seeded host-producer slots (IO/DEBUG/BUF_H2T) before doorbell\n");
}

/*
 * Stage B: the boot ROM has woken and published the IPC channel count,
 * queue size and heap request.  Build the 0x74-byte parameter block in the
 * IPC arena, point the firmware at it through 0xC0100 and ring the doorbell
 * (0xF7FBDFF9 on 0xC011C).  Then read the channel description table.
 */
static int hx_isp_stage_b(struct hx_isp *isp)
{
	struct device *dev = isp->dev;
	void __iomem *b = isp->base;
	void *heap_va = NULL;
	dma_addr_t heap_dma = 0;
	u32 heap_size = 0;
	u32 num, qsz, heap, fw_rel, params_off, ch_off;
	u8 *p;
	int ret;

	num = readl(b + ISP_MAILBOX_REG);
	qsz = readl(b + ISP_MAILBOX_FLAGS) + 1;
	heap = readl(b + ISP_MAILBOX_HEAP);

	dev_info(dev,
		 "post-wake: channels=%u queue=%u heap=0x%x 0xC0108=0x%08x 0xC0110=0x%08x 0xC0114=0x%08x 0xC0118=0x%08x\n",
		 num, qsz, heap, readl(b + 0xc0108), readl(b + 0xc0110),
		 readl(b + 0xc0114), readl(b + 0xc0118));

	if (num > 0x20) {
		dev_err(dev, "boot ROM reported %u channels (max 32)\n", num);
		return -EINVAL;
	}
	if (qsz < 0x40)
		qsz = 0x40;
	params_off = ALIGN(qsz, 0x40);
	if (params_off + 0x74 > ISP_IPC_SIZE) {
		dev_err(dev, "parameter block does not fit the IPC arena\n");
		return -EINVAL;
	}

	if (heap) {
		phys_addr_t heap_pa = 0;

		heap_size = max_t(u32, heap, 0x1000);
		heap_va = hx_isp_alloc_low(isp, heap_size, &heap_dma,
					   &heap_pa, "firmware heap");
		if (!heap_va) {
			dev_err(dev, "failed to allocate firmware heap\n");
			return -ENOMEM;
		}
		dev_info(dev, "firmware heap: %u bytes at IOVA 0x%08x PA 0x%llx\n",
			 heap_size, (u32)heap_dma, (unsigned long long)heap_pa);
		isp->heap_va = heap_va;
		isp->heap_dma = heap_dma;
		isp->heap_size = heap_size;
		/*
		 * Coherence canary: the instrumented free-list add reads these
		 * words back through the FFW's own mapping (VA base+0x20).  The
		 * allocator's block header lives at offset 0x00..0x0f, so these
		 * survive a successful run.
		 */
		((u32 *)heap_va)[8] = 0xfeedf00d;
		((u32 *)heap_va)[9] = 0x0badcafe;

		/*
		 * The FFW reads the heap base from the parameter block and
		 * reaches it through its own page tables, which translate the
		 * VA window down to [base].  Only the physical base ever hits
		 * the DART, so alias the heap there.
		 */
		if (hx_isp_identity_alias)
			hx_isp_alias_range(isp, HX_ISP_FW_BASE + HX_ISP_FW_HEAP_REL,
					   heap_dma, heap_size,
					   "firmware heap (fw_base window)");
	}

	fw_rel = HX_ISP_IPC_REL;

	/*
	 * The heap window (rel 0x600000 .. +size) spans the arena's PA range
	 * (rel 0x7e0000), inside the heap window; re-establish the arena mapping
	 * after the heap alias so its pages win the overlap.
	 */
	if (isp->heap_va && hx_isp_identity_alias) {
		hx_isp_alias_range(isp, HX_ISP_FW_BASE + HX_ISP_IPC_REL,
				   isp->ipc_dma, ISP_IPC_SIZE,
				   "IPC arena (over heap)");
		/*
		 * The ISP CPU is already running when this runs; drop any
		 * stale translations it may hold for the new windows.
		 */
		writel(0x0f02, isp->base + 0x28000);
		for (ret = 0; ret < 1000; ret++) {
			if (!(readl(isp->base + 0x28000) & 0x8))
				break;
		}
		ret = 0;
	}

	/*
	 * The FFW's shared window starts at VA 0x600000, 0x40000 before the
	 * heap; iOS backs that head with its shared-memory surface.  Give it a
	 * zeroed host buffer too, so the firmware's static shared bookkeeping
	 * lands there instead of on top of the heap (which is what corrupted the
	 * allocator with the old 0x600000 heap base).
	 */
	if (hx_isp_identity_alias) {
		phys_addr_t spa = 0;

		isp->shwin_va = hx_isp_alloc_low(isp, HX_ISP_SHWIN_SIZE,
						 &isp->shwin_dma, &spa,
						 "shared window head");
		if (!isp->shwin_va) {
			dev_err(dev, "shared window head allocation failed\n");
			return -ENOMEM;
		}
		dev_info(dev,
			 "shared window head: IOVA 0x%08x PA 0x%llx, fw rel 0x%08x\n",
			 (u32)isp->shwin_dma, (unsigned long long)spa,
			 HX_ISP_SHWIN_REL);
		ret = hx_isp_alias_range(isp,
					 HX_ISP_FW_BASE + HX_ISP_SHWIN_REL,
					 isp->shwin_dma, HX_ISP_SHWIN_SIZE,
					 "shared window head");
		if (ret)
			return ret;
		/*
		 * Where the kext puts the DART-mapped PMGR+0x4000 page, which
		 * CISP 0x11 hands to the firmware as fw rel 0x620000.
		 */
		ret = hx_isp_map_pmgr_page(isp);
		if (ret)
			return ret;
	}

	/*
	 * Per-channel boot-argument buffers.  The FFW's parameter block carries
	 * a 12-entry boot-argument array at +0x40; the iOS kext publishes each
	 * channel's shared-memory buffer address there (ch0 -> [3], ch2 -> [6]
	 * on this platform).  Allocate two 0x8000 buffers and alias them into
	 * the FFW's shared window at fixed firmware-relative addresses so the
	 * array points at memory the DART can translate.
	 */
	if (heap_size && HX_ISP_FW_HEAP_REL + heap_size > HX_ISP_ARG_CH0_REL) {
		dev_err(dev,
			"heap 0x%x+0x%x would overlap boot-arg buffers at 0x%x\n",
			HX_ISP_FW_HEAP_REL, heap_size, HX_ISP_ARG_CH0_REL);
		return -EINVAL;
	}
	{
		static const u32 arg_rel[2] = {
			HX_ISP_ARG_CH0_REL, HX_ISP_ARG_CH2_REL
		};
		static const char * const arg_what[2] = {
			"ch0 boot-arg buffer", "ch2 boot-arg buffer"
		};
		u32 ai;

		for (ai = 0; ai < 2; ai++) {
			phys_addr_t apa = 0;

			isp->argbuf_va[ai] = hx_isp_alloc_low(isp,
					HX_ISP_ARG_BUF_SIZE,
					&isp->argbuf_dma[ai], &apa,
					arg_what[ai]);
			if (!isp->argbuf_va[ai]) {
				dev_err(dev, "%s allocation failed\n",
					arg_what[ai]);
				return -ENOMEM;
			}
			dev_info(dev,
				 "%s: IOVA 0x%08x PA 0x%llx, fw rel 0x%08x\n",
				 arg_what[ai], (u32)isp->argbuf_dma[ai],
				 (unsigned long long)apa, arg_rel[ai]);
			if (hx_isp_identity_alias) {
				ret = hx_isp_alias_range(isp,
						HX_ISP_FW_BASE + arg_rel[ai],
						isp->argbuf_dma[ai],
						HX_ISP_ARG_BUF_SIZE,
						arg_what[ai]);
				if (ret)
					return ret;
			}
		}
	}

	p = isp->ipc_va + params_off;
	memset(p, 0, 0x74);
	hx_isp_wr32(p + 0x00, (u32)isp->fw_base);
	/* +0x04 is the ISP-relative address of the IPC queue (arena offset 0). */
	hx_isp_wr32(p + 0x04, HX_ISP_IPC_REL);
	hx_isp_wr32(p + 0x08, ISP_FW_SIZE);
	hx_isp_wr32(p + 0x0c, 0x10000000u - ISP_FW_SIZE);
	hx_isp_wr32(p + 0x10, heap_size ? HX_ISP_FW_HEAP_REL : 0);
	hx_isp_wr32(p + 0x14, heap_size);
	hx_isp_wr32(p + 0x18, ISP_PLATFORM_ID);
	hx_isp_wr32(p + 0x3c, 0x0c);
	/* Boot-argument entries: [0] camFWArg0, [1] flag -- both zero on
	 * iPhone9,3 like iOS.  [3]/[6] are the ch0/ch2 buffer addresses. */
	hx_isp_wr32(p + HX_ISP_BOOTARG_BASE + HX_ISP_BOOTARG_CH0_IDX * 4,
		    HX_ISP_ARG_CH0_REL);
	hx_isp_wr32(p + HX_ISP_BOOTARG_BASE + HX_ISP_BOOTARG_CH2_IDX * 4,
		    HX_ISP_ARG_CH2_REL);
	wmb();

	hx_isp_preseed_slots(isp);

	dev_info(dev,
		 "param block: 00=%08x 04=%08x 08=%08x 0c=%08x 10=%08x 14=%08x 18=%08x 3c=%08x 40=%08x 4c=%08x 58=%08x\n",
		 hx_isp_rd32(p + 0x00), hx_isp_rd32(p + 0x04),
		 hx_isp_rd32(p + 0x08), hx_isp_rd32(p + 0x0c),
		 hx_isp_rd32(p + 0x10), hx_isp_rd32(p + 0x14),
		 hx_isp_rd32(p + 0x18), hx_isp_rd32(p + 0x3c),
		 hx_isp_rd32(p + 0x40), hx_isp_rd32(p + 0x4c),
		 hx_isp_rd32(p + 0x58));
	writel(fw_rel + params_off, b + ISP_MAILBOX_REG);
	wmb();
	dev_info(dev, "parameter block at +0x%x (rel 0x%08x), ringing doorbell\n",
		 params_off, fw_rel + params_off);
	writel(0xf7fbdff9, b + ISP_WAKE_STATUS);

	ret = hx_isp_wait_wake(isp, "handshake");
	if (ret)
		return ret;

	/*
	 * Race fix, first thing after the wake magic: the firmware publishes
	 * the channel description table as soon as its IPC channels exist and
	 * then starts its tasks.  Every host-producer channel's slots must
	 * carry hdr=dir(1) before a firmware consumer pops them: a zeroed
	 * slot passes the consumer's empty test ((hdr ^ expected) & 1 == 0)
	 * and is dispatched as a message with a NULL payload.  That killed
	 * the FFW's DEBUG AGENT at PC 0x112248 (DFAR 0x4) on three boots --
	 * and the IO command task dies the same way, which is why every
	 * command then timed out.  Previously the table was parsed only
	 * after a 50 ms settle plus several log lines, losing that race.
	 */
	{
		u32 spin, want = fw_rel + params_off;

		ch_off = 0;
		for (spin = 0; spin < 4000; spin++) {
			u32 v = readl(b + ISP_MAILBOX_REG);

			/* Not our own parameter-block pointer, and inside
			 * the arena with room for every channel record. */
			if (v != want && v >= HX_ISP_IPC_REL &&
			    v + num * ISP_CHAN_TABLE_ENTRY <=
					HX_ISP_IPC_REL + ISP_IPC_SIZE) {
				ch_off = v;
				break;
			}
			usleep_range(500, 1000);
		}
		if (!ch_off) {
			dev_err(dev, "channel table never published (mailbox 0x%08x)\n",
				readl(b + ISP_MAILBOX_REG));
			return -ETIMEDOUT;
		}
		ret = hx_isp_chan_parse(isp, ch_off, num);
		if (ret) {
			dev_err(dev, "no usable IPC channels\n");
			return ret;
		}
	}

	/*
	 * Progress report: give the FFW a moment to run its post-wake
	 * constructor, then read the marker slots the instrumented image
	 * writes, the device object fields it fills from the parameter block
	 * and the first words of the heap (the allocator writes its free-list
	 * header at the base).
	 */
	msleep(50);
	{
		u8 *m = (u8 *)isp->fw_va + 0x1cef00;
		u32 *d = (u32 *)((u8 *)isp->fw_va + 0x462a00);
		u32 *h = isp->heap_va;

		dev_info(dev, "markers: M1=%02x M2=%02x M3=%02x M4=%02x M5=%02x M6=%02x M7=%02x M8=%02x M9=%02x M10=%02x read=%08x/%u\n",
			 hx_isp_rd32(m + 0x00), hx_isp_rd32(m + 0x04),
			 hx_isp_rd32(m + 0x08), hx_isp_rd32(m + 0x0c),
			 hx_isp_rd32(m + 0x10), hx_isp_rd32(m + 0x14),
			 hx_isp_rd32(m + 0x18), hx_isp_rd32(m + 0x1c),
			 hx_isp_rd32(m + 0x20), hx_isp_rd32(m + 0x24),
			 hx_isp_rd32(m + 0x40), hx_isp_rd32(m + 0x44));
		dev_info(dev, "FFW dev: b0=%08x b4=%08x b8=%08x bc=%08x c0=%08x c4=%08x\n",
			 d[0xb0 / 4], d[0xb4 / 4], d[0xb8 / 4], d[0xbc / 4],
			 d[0xc0 / 4], d[0xc4 / 4]);
		if (h)
			dev_info(dev, "heap[0..11]: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
				 h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7],
				 h[8], h[9], h[10], h[11]);
	}

	dev_info(dev, "channel table offset 0x%08x (%u channels), parsed early\n",
		 ch_off, num);
	{
		u32 ci, wi;

		/* Raw table records: compare against the iOS 15.5 kext's
		 * per-entry fields (name at +0, source/type/slots/offset at
		 * +0x40.. and whatever state the firmware keeps beyond). */
		for (ci = 0; ci < min_t(u32, num, ISP_MAX_CHANNELS); ci++) {
			u8 *r = hx_isp_rel_to_va(isp,
						 ch_off + ci * ISP_CHAN_TABLE_ENTRY,
						 ISP_CHAN_TABLE_ENTRY);

			if (!r)
				continue;
			dev_info(dev, "chan%u rec:", ci);
			for (wi = 0; wi < 0x1c; wi += 7)
				dev_info(dev, "  +%02x: %08x %08x %08x %08x %08x %08x %08x",
					 wi * 4,
					 hx_isp_rd32(r + wi * 4 + 0x00),
					 hx_isp_rd32(r + wi * 4 + 0x04),
					 hx_isp_rd32(r + wi * 4 + 0x08),
					 hx_isp_rd32(r + wi * 4 + 0x0c),
					 hx_isp_rd32(r + wi * 4 + 0x10),
					 hx_isp_rd32(r + wi * 4 + 0x14),
					 hx_isp_rd32(r + wi * 4 + 0x18));
		}
	}

	ret = hx_isp_magic1_clear(isp);
	if (ret)
		return ret;

	/*
	 * Late report: the FFW has had its whole post-wake run by now.  The
	 * instrumented free-list add leaves markers M11/M12 and seven probe
	 * slots showing what it read and wrote through both heap VA windows.
	 */
	{
		u8 *m = (u8 *)isp->fw_va + 0x1cef00;
		u32 *d = (u32 *)((u8 *)isp->fw_va + 0x462a00);
		u32 *h = isp->heap_va;
		struct iommu_domain *ldom = iommu_get_dma_domain(dev);
		phys_addr_t ha = ldom ?
			iommu_iova_to_phys(ldom, HX_ISP_FW_HEAP_REL) : 0;
		phys_addr_t hp = ldom ? iommu_iova_to_phys(ldom, heap_dma) : 0;

		dev_info(dev, "late markers: M5=%02x M6=%02x M7=%02x M8=%02x M9=%02x M10=%02x M11=%02x M12=%02x\n",
			 hx_isp_rd32(m + 0x10), hx_isp_rd32(m + 0x14),
			 hx_isp_rd32(m + 0x18), hx_isp_rd32(m + 0x1c),
			 hx_isp_rd32(m + 0x20), hx_isp_rd32(m + 0x24),
			 hx_isp_rd32(m + 0x28), hx_isp_rd32(m + 0x2c));
		dev_info(dev, "late ladder: %08x %08x %08x %08x %08x %08x %08x\n",
			 hx_isp_rd32(m + 0x60), hx_isp_rd32(m + 0x64),
			 hx_isp_rd32(m + 0x68), hx_isp_rd32(m + 0x6c),
			 hx_isp_rd32(m + 0x70), hx_isp_rd32(m + 0x74),
			 hx_isp_rd32(m + 0x78));
		dev_info(dev, "late M12 slots: %08x %08x %08x %08x %08x\n",
			 hx_isp_rd32(m + 0x80), hx_isp_rd32(m + 0x84),
			 hx_isp_rd32(m + 0x88), hx_isp_rd32(m + 0x8c),
			 hx_isp_rd32(m + 0x90));
		dev_info(dev, "late dev: c0=%08x c4=%08x e8=%08x\n",
			 d[0xc0 / 4], d[0xc4 / 4], d[0xe8 / 4]);
		if (h)
			dev_info(dev, "late heap[0..11]: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
				 h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7],
				 h[8], h[9], h[10], h[11]);
		dev_info(dev, "heap IOVA 0x%x -> %llx (buffer IOVA 0x%x -> %llx)\n",
			 HX_ISP_FW_BASE + HX_ISP_FW_HEAP_REL,
			 (unsigned long long)ha, (u32)heap_dma,
			 (unsigned long long)hp);
	}

	dev_info(dev, "enabling ISP doorbell IRQs (0x40104=0xf), IRQ %d\n",
		 isp->irq);
	writel(0xf, b + ISP_IRQ_ENABLE_REG);
	wmb();

	schedule_work(&isp->shm_work.work);
	return 0;
}

/*
 * Stage A: program the ISP CPU boot registers with the DART address of the
 * user-supplied firmware buffer and wait for the boot ROM's 0x08042006 wake
 * signal on 0xC011C, then run stage B.
 */
static int hx_isp_firmware(struct hx_isp *isp)
{
	struct device *dev = isp->dev;
	const u8 *data = isp->fw_va;
	size_t len = isp->fw_len;
	u32 off;

	if (!isp->fw_ready || len < 0x1100 || len > ISP_FW_SIZE) {
		dev_err(dev, "no usable firmware image (%zu bytes)\n", len);
		return -EINVAL;
	}

	dev_info(dev, "ADC firmware image: %zu bytes, fw IOVA 0x%08x, IPC IOVA 0x%08x\n",
		 len, (u32)isp->fw_base, (u32)isp->ipc_dma);

	if (!(((data[0x80] == 'd') && (data[0x81] == 's') && (data[0x82] == 'c')) ||
	      ((data[0x80] == 'a') && (data[0x81] == 'd') && (data[0x82] == 'c'))))
		dev_warn(dev, "firmware magic at +0x80 is not adc/dsc\n");

	if (data[0x1040] != 'a' || data[0x1041] != 'd' || data[0x1042] != 'c')
		dev_warn(dev, "firmware has no 'adc' tag at +0x1040\n");

	if (readl(isp->base + ISP_MAILBOX_FLAGS) == ISP_SENTINEL) {
		dev_info(dev, "ISP power-gating sentinel found, resetting CPU\n");
		hx_isp_cpu_reset(isp);
	}

	for (off = ISP_MAILBOX_REG; off <= ISP_WAKE_STATUS; off += 4)
		writel(0, isp->base + off);

	writel((u32)isp->fw_base, isp->base + ISP_CPU_BASE_REG);
	writel(0, isp->base + 0x100010);
	writel(0, isp->base + 0x100018);
	writel(0, isp->base + 0x100020);
	writel(0xfffff000, isp->base + ISP_CPU_MMU_MASK);
	writel(0, isp->base + 0x100030);
	writel(0, isp->base + 0x10003c);
	writel(0x30, isp->base + ISP_CPU_CTRL_44);
	wmb();

	dev_info(dev, "ISP CPU programmed (fw base 0x%08x), waiting for wake magic\n",
		 (u32)isp->fw_base);
	if (hx_isp_wait_wake(isp, "wake"))
		return -ETIMEDOUT;
	return hx_isp_stage_b(isp);
}

/*
 * Map a page-by-page DART alias for a coherent buffer at an address the FFW
 * will use after it switches to its own page tables.  The coherent buffers
 * are not guaranteed to be physically contiguous, so map one page at a time.
 */
static int hx_isp_alias_range(struct hx_isp *isp, u64 iova, dma_addr_t src,
			      u32 size, const char *what)
{
	struct device *dev = isp->dev;
	struct iommu_domain *dom = iommu_get_dma_domain(dev);
	u32 off;

	if (!dom)
		return -ENODEV;

	for (off = 0; off < size; off += PAGE_SIZE) {
		phys_addr_t pa = iommu_iova_to_phys(dom, src + off);
		int ret;

		if (!pa) {
			dev_err(dev, "no PA for %s+0x%x\n", what, off);
			return -EINVAL;
		}
		ret = iommu_map(dom, iova + off, pa, PAGE_SIZE,
				IOMMU_READ | IOMMU_WRITE);
		if (ret) {
			dev_err(dev, "%s alias at 0x%llx failed: %d\n", what,
				(unsigned long long)(iova + off), ret);
			return ret;
		}
	}
	dev_info(dev, "%s aliased at DART IOVA 0x%llx (%u bytes)\n", what,
		 (unsigned long long)iova, size);
	return 0;
}

/*
 * Large DMA buffers land wherever the buddy allocator has free contiguous
 * pages, and the ISP DART then has to translate whatever PA it got.  The
 * FFW booted cleanly on every 2026-11-15 boot, when its heap and shared
 * buffers sat in the low part of DRAM, and crashed in its own early boot on
 * 2026-11-16, when they landed above DRAM+0x40000000.  Try a few candidate
 * allocations and keep the lowest physical address.
 */
#define HX_ISP_LOW_PA_TARGET	0x840000000ull

static void *hx_isp_alloc_low(struct hx_isp *isp, size_t size,
			      dma_addr_t *dma_out, phys_addr_t *pa_out,
			      const char *what)
{
	struct device *dev = isp->dev;
	struct iommu_domain *dom = iommu_get_dma_domain(dev);
	void *best_va = NULL;
	dma_addr_t best_dma = 0;
	phys_addr_t best_pa = 0;
	int i;

	for (i = 0; i < 3; i++) {
		dma_addr_t dma;
		phys_addr_t pa;
		void *va = dma_alloc_coherent(dev, size, &dma, GFP_KERNEL);

		if (!va)
			break;
		pa = dom ? iommu_iova_to_phys(dom, dma) : 0;
		if (!best_va || (pa && !best_pa) || (pa && best_pa && pa < best_pa)) {
			if (best_va)
				dma_free_coherent(dev, size, best_va, best_dma);
			best_va = va;
			best_dma = dma;
			best_pa = pa;
		} else {
			dma_free_coherent(dev, size, va, dma);
		}
		if (best_pa && best_pa < HX_ISP_LOW_PA_TARGET)
			break;
	}
	if (best_va)
		dev_info(dev, "%s: %zu bytes, PA 0x%llx (best of %d)\n",
			 what, size, (unsigned long long)best_pa, i + 1);
	*dma_out = best_dma;
	*pa_out = best_pa;
	return best_va;
}

/*
 * Shared-memory bootstrap.  The firmware requests buffers on the
 * SHAREDMALLOC channel as {hdr=addr(0), size, tag}; the host allocates a
 * DMA buffer, maps it at a firmware-visible PA above the heap, and writes
 * the reply back into the same slot: hdr = fw_pa | 1, size, tag.  The AP
 * doorbell (0xC0500) carries bits 1/2/4/8; ring all of them after replying.
 */
static int hx_isp_shm_sweep(struct hx_isp *isp)
{
	struct device *dev = isp->dev;
	struct hx_isp_channel *ch = hx_isp_chan_by_name(isp, "SHAREDMALLOC");
	u32 i, done = 0;

	if (!ch || ch->dir)
		return -ENODEV;

	for (i = 0; i < ch->num_slots; i++) {
		u8 *slot = ch->slots + i * ISP_SLOT_SIZE;
		u32 hdr = *(u32 *)slot;
		u32 size = *(u32 *)(slot + 4);
		u32 tag = *(u32 *)(slot + 8);
		u64 fw_pa;
		dma_addr_t dma;
		u32 sz;
		u8 *va;

		/* Pending request: no address yet but a size/tag. */
		if ((hdr & ~3u) || !size)
			continue;
		if (size > 0x1000000) {
			dev_warn(dev, "shm: rejecting size 0x%x\n", size);
			continue;
		}
		/* Apple clamps the allocation (and the reply window) to 4 KiB. */
		if (size < 0x1000)
			size = 0x1000;
		sz = PAGE_SIZE << get_order(size);
		{
			phys_addr_t pa;

			va = hx_isp_alloc_low(isp, sz, &dma, &pa,
					      "shared buffer");
			if (!va) {
				dev_err(dev, "shm: alloc of 0x%x failed\n", sz);
				continue;
			}
		}
		if (!isp->shm_next)
			isp->shm_next = HX_ISP_SHM_BASE;
		fw_pa = isp->shm_next;
		if (hx_isp_alias_range(isp, HX_ISP_FW_BASE + fw_pa, dma, sz,
				       "shared buffer")) {
			dma_free_coherent(dev, sz, va, dma);
			continue;
		}
		isp->shm_next = fw_pa + sz;
		if (isp->shm_count < 32) {
			isp->shm_va[isp->shm_count] = va;
			isp->shm_len[isp->shm_count] = sz;
			isp->shm_fw[isp->shm_count] = fw_pa;
		}
		isp->shm_count++;
		dev_info(dev,
			 "shm[%u]: %u bytes tag %c%c%c%c -> fw PA 0x%llx (dma 0x%llx)\n",
			 isp->shm_count, size,
			 (char)(tag & 0xff), (char)((tag >> 8) & 0xff),
			 (char)((tag >> 16) & 0xff), (char)((tag >> 24) & 0xff),
			 (unsigned long long)fw_pa, (unsigned long long)dma);
		/*
		 * Reply in the form the firmware demonstrably accepts
		 * (kernel #30 boot): hdr = fw_relative_addr | 1 (the
		 * direction bit flipped from the request's 0), size and tag
		 * echoed.  0x02D00000 without bit 0 is ignored by the FFW.
		 */
		*(u32 *)(slot + 4) = size;
		*(u32 *)(slot + 8) = tag;
		wmb();
		*(u32 *)slot = (u32)fw_pa | 1;
		wmb();
		done++;
	}

	if (done) {
		writel(0xf, isp->base + ISP_AP_DOORBELL);
		dev_info(dev, "shm: replied %u request(s), rang 0xC0500=0xf\n",
			 done);
		msleep(50);
	}
	return done;
}

/*
 * Our CISP command is still sitting in the IO ring when the firmware has
 * not consumed it; count those so retries do not flood the 8-slot ring.
 */
static int hx_isp_io_pending(struct hx_isp *isp)
{
	struct hx_isp_channel *io = hx_isp_chan_by_name(isp, "IO");
	u32 i, n = 0;

	if (!io || !io->dir)
		return 0;
	for (i = 0; i < io->num_slots; i++) {
		u32 hdr = *(u32 *)(io->slots + i * ISP_SLOT_SIZE);

		if ((hdr & ~3u) == HX_ISP_IPC_REL + ISP_CMD_ARENA_OFF &&
		    !(hdr & 1))
			n++;
	}
	return n;
}

/*
 * The firmware may not raise an interrupt for a channel reply; it writes
 * the response into the command buffer and flips the slot's direction bit.
 * Poll the IO ring for that and consume it into the cmd_* state.
 */
static int hx_isp_cmd_poll(struct hx_isp *isp)
{
	struct hx_isp_channel *io = hx_isp_chan_by_name(isp, "IO");
	unsigned long flags;
	int found = 0;
	u32 i;

	if (!io || !io->dir || !isp->cmd_addr)
		return 0;
	spin_lock_irqsave(&isp->cmd_lock, flags);
	for (i = 0; i < io->num_slots; i++) {
		u8 *slot = io->slots + i * ISP_SLOT_SIZE;
		u32 hdr = *(u32 *)slot;

		if (!(hdr & 1))
			continue;
		if ((hdr & ~3u) != isp->cmd_addr) {
			u32 a = hdr & ~3u;

			/* A late reply to an earlier command's arena slot:
			 * acknowledge it so it cannot fill the ring. */
			if (a >= HX_ISP_IPC_REL + ISP_CMD_ARENA_OFF &&
			    a < HX_ISP_IPC_REL + ISP_CMD_ARENA_OFF +
					ISP_CMD_ARENA_SIZE)
				*(u32 *)slot = io->dir;
			continue;
		}
		{
			u32 rop = isp->cmd_buf ?
				*(u32 *)(isp->cmd_buf + 4) : 0xffffffffu;

			if (rop != isp->cmd_op) {
				dev_info(isp->dev,
					 "IO: stale reply op 0x%x (waiting 0x%x)\n",
					 rop, isp->cmd_op);
				/* Ack the slot so the poll does not hit it
				 * again; the command we wait for is elsewhere. */
				*(u32 *)slot = io->dir;
				continue;
			}
		}
		isp->cmd_len = *(u32 *)(slot + 4);
		isp->cmd_ack = isp->cmd_buf ?
			*(u16 *)(isp->cmd_buf + 6) : 0;
		isp->cmd_done = true;
		found = 1;
		/* Hand the slot back empty (host-producer init value). */
		*(u32 *)slot = io->dir;
		break;
	}
	spin_unlock_irqrestore(&isp->cmd_lock, flags);
	return found;
}

static void hx_isp_shm_work(struct work_struct *w)
{
	struct hx_isp *isp = container_of(w, struct hx_isp, shm_work.work);
	struct hx_isp_channel *shm = hx_isp_chan_by_name(isp, "SHAREDMALLOC");
	struct hx_isp_channel *io = hx_isp_chan_by_name(isp, "IO");
	struct iommu_domain *dom = iommu_get_dma_domain(isp->dev);

	dev_info(isp->dev, "shm work: sweep\n");
	/*
	 * The firmware posts its buffer set in a burst (LOG, then CCMD ~20ms
	 * later, then the rest).  Keep sweeping until a round serves nothing so
	 * CISP is only retried against a firmware that has all its buffers.
	 */
	{
		int served, rounds = 0;

		do {
			served = hx_isp_shm_sweep(isp);
			if (served)
				msleep(30);
		} while (served && ++rounds < 20);
		if (rounds > 1)
			dev_info(isp->dev, "shm burst: %d sweep rounds\n", rounds);
	}

	if (shm && shm->num_slots) {
		u8 *s0 = shm->slots;

		dev_info(isp->dev, "shm slot0 now: hdr=%08x size=%08x tag=%08x\n",
			 *(u32 *)s0, *(u32 *)(s0 + 4), *(u32 *)(s0 + 8));
	}
	if (io) {
		u8 *s0 = io->slots;

		dev_info(isp->dev, "io slot0 now: hdr=%08x size=%08x\n",
			 *(u32 *)s0, *(u32 *)(s0 + 4));
	}
	if (isp->shm_count && dom) {
		phys_addr_t pa = iommu_iova_to_phys(dom,
					HX_ISP_FW_BASE + HX_ISP_SHM_BASE);

		dev_info(isp->dev, "shm first buffer IOVA %llx -> PA %llx\n",
			 (unsigned long long)(HX_ISP_FW_BASE + HX_ISP_SHM_BASE),
			 (unsigned long long)pa);
	}

	/*
	 * The firmware pumps IO once its shared buffers exist: retry CISP,
	 * but never stack commands while an earlier one is still pending.
	 */
	if (hx_isp_cmd_poll(isp))
		dev_info(isp->dev,
			 "CISP response consumed (len %u): %08x %08x %08x %08x %08x %08x %08x %08x\n",
			 isp->cmd_len,
			 *(u32 *)(isp->cmd_buf + 0), *(u32 *)(isp->cmd_buf + 4),
			 *(u32 *)(isp->cmd_buf + 8), *(u32 *)(isp->cmd_buf + 0xc),
			 *(u32 *)(isp->cmd_buf + 0x10), *(u32 *)(isp->cmd_buf + 0x14),
			 *(u32 *)(isp->cmd_buf + 0x18), *(u32 *)(isp->cmd_buf + 0x1c));
	if (isp->cisp_ready) {
		/* Init already answered; do not re-fire it on every poll. */
	} else if (hx_isp_cisp_hold) {
		/* Held: no host command until the cisp debugfs asks. */
	} else if (!hx_isp_io_pending(isp)) {
		dev_info(isp->dev, "shm work: CISP retry\n");
		hx_isp_cisp_init(isp);
	} else {
		dev_info(isp->dev, "shm work: CISP pending, not resending\n");
	}

	/*
	 * Requests may arrive while the CISP wait blocks this work; sweep
	 * once more so a mid-wait request is not stranded until the next
	 * interrupt (which may never come).
	 */
	if (hx_isp_shm_sweep(isp) > 0)
		dev_info(isp->dev, "shm work: late request serviced\n");

	/*
	 * The firmware does not always raise an interrupt per request; poll
	 * for a while so a posted request is never stranded.
	 */
	if (isp->shm_poll++ < 240)
		schedule_delayed_work(&isp->shm_work,
				      msecs_to_jiffies(250));
}

/*
 * Map a physical MMIO window into the ISP DART.  The FFW reaches its own
 * register block through its device window (VA 0x70000000 -> PA
 * 0x05000000), so the ISP CPU's register accesses are DART-translated like
 * any other memory access and need an IOVA that points at the block.
 */
static int hx_isp_alias_mmio(struct hx_isp *isp, u64 iova, phys_addr_t pa,
			     u32 size, const char *what)
{
	struct device *dev = isp->dev;
	struct iommu_domain *dom = iommu_get_dma_domain(dev);
	u32 off;

	if (!dom)
		return -ENODEV;

	for (off = 0; off < size; off += PAGE_SIZE) {
		int ret = iommu_map(dom, iova + off, pa + off, PAGE_SIZE,
				    IOMMU_READ | IOMMU_WRITE);

		if (ret) {
			dev_err(dev, "%s MMIO map at 0x%llx failed: %d\n",
				what, (unsigned long long)(iova + off), ret);
			return ret;
		}
	}
	dev_info(dev, "%s MMIO mapped at DART IOVA 0x%llx (%u bytes)\n",
		 what, (unsigned long long)iova, size);
	return 0;
}

/*
 * Map the FFW's whole 16 MiB device window.
 *
 * The firmware image's supersections translate VA 0x70000000..0x71000000 to
 * PA 0x2_05000000..; the DART then sees the low 32 bits, i.e. IOVA
 * 0x05000000..0x06000000.  Mapping only the ISP register block is not
 * enough: the LPDP/DPRX PHY the firmware configures during link training is
 * a separate block in this window (0x2_05e48000), as are the CSI/LPDP
 * auxiliary blocks at 0x2_05c00000..0x2_05f80000.  Pages that are already
 * mapped by an earlier alias are counted and skipped.
 */
static int hx_isp_map_device_window(struct hx_isp *isp)
{
	struct device *dev = isp->dev;
	struct iommu_domain *dom = iommu_get_dma_domain(dev);
	const u64 iova = 0x05000000u;
	const phys_addr_t pa = 0x205000000u;
	const u32 size = 0x01000000u;
	u32 off, mapped = 0, skipped = 0, failed = 0;

	if (!dom)
		return -ENODEV;

	for (off = 0; off < size; off += PAGE_SIZE) {
		int ret = iommu_map(dom, iova + off, pa + off, PAGE_SIZE,
				    IOMMU_READ | IOMMU_WRITE);

		if (!ret) {
			mapped++;
		} else if (ret == -EEXIST) {
			skipped++;
		} else {
			failed++;
		}
	}

	dev_info(dev,
		 "device window 0x%llx..0x%llx -> PA 0x%llx: %u pages mapped, %u already present, %u failed\n",
		 (unsigned long long)iova,
		 (unsigned long long)(iova + size),
		 (unsigned long long)pa, mapped, skipped, failed);

	return failed ? -EIO : 0;
}

/*
 * Give the firmware the real PMGR sub-block page where iOS does.
 *
 * AppleH9CamIn maps physical 0x20E084000 (PMGR+0x4000, the ispSubBlockPowerRegs
 * window that holds the isp-rsts/vis/be/pearl/dprx gates) into the ISP address
 * space for fISPVersion 6 and passes its ISP-relative address to the firmware
 * through CISP 0x11.  With HX_ISP_FW_BASE as the firmware-surface IOVA that
 * relative address is 0x620000, so the page has to be reachable at IOVA
 * fw_base + 0x620000.  The shared-window alias currently backs that range
 * with host scratch, which is why the firmware's rail routine logs
 * "Get Currenet status of the Power : 0x0" where iOS logs 0x3ff (k40 GOL).
 * Replace those four scratch pages with the real PMGR page.
 */
static int hx_isp_map_pmgr_page(struct hx_isp *isp)
{
	struct device *dev = isp->dev;
	struct iommu_domain *dom = iommu_get_dma_domain(dev);
	const u64 iova = HX_ISP_FW_BASE + ISP_PMU_BASE;	/* 0x02620000 */
	const phys_addr_t pa = 0x20e084000ull;
	const u32 size = 0x4000;
	u32 off;

	if (!dom)
		return -ENODEV;

	/* The shared-window alias covers this range with scratch; drop it. */
	iommu_unmap(dom, iova, size);
	for (off = 0; off < size; off += PAGE_SIZE) {
		int ret = iommu_map(dom, iova + off, pa + off, PAGE_SIZE,
				    IOMMU_READ | IOMMU_WRITE);

		if (ret) {
			dev_err(dev, "PMGR page map at 0x%llx failed: %d\n",
				(unsigned long long)(iova + off), ret);
			return ret;
		}
	}

	dev_info(dev,
		 "PMGR+0x4000 page mapped at DART IOVA 0x%llx (fw rel 0x%x)\n",
		 (unsigned long long)iova, ISP_PMU_BASE);
	return 0;
}

/*
 * Translate an address the FFW uses into the physical address its installed
 * page tables produce: VA 0 - 0x6F600000 is identity, while VA 0x80600000 -
 * 0xEF600000 and VA 0xF0600000 - 0x100000000 both alias physical 0x600000
 * upward.  Return 0 when the address falls outside those windows.
 */
static u32 __maybe_unused hx_isp_app_to_pa(u32 addr)
{
	if (addr < 0x6F600000u)
		return addr;
	if (addr >= 0xF0600000u)
		return 0x00600000u + (addr - 0xF0600000u);
	if (addr >= 0x80600000u && addr < 0xEF600000u)
		return 0x00600000u + (addr - 0x80600000u);
	return 0;
}

/* Lazily allocate the 6 MiB firmware buffer and the IPC arena (DART-mapped). */
static int hx_isp_fw_alloc(struct hx_isp *isp)
{
	struct device *dev = isp->dev;
	int ret;

	if (isp->fw_ready)
		return 0;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret) {
		dev_err(dev, "failed to set DMA mask: %d\n", ret);
		return ret;
	}

	/*
	 * Allocate the IPC arena first: iommu-dma hands out IOVAs from the top
	 * of the aperture downwards, so this leaves the firmware buffer below
	 * the arena, matching the kext's layout (firmware base < IPC base) and
	 * keeping the firmware-relative IPC address positive.
	 */
	isp->ipc_va = dma_alloc_coherent(dev, ISP_IPC_SIZE, &isp->ipc_dma,
					 GFP_KERNEL);
	if (!isp->ipc_va) {
		dev_err(dev, "failed to allocate IPC arena\n");
		return -ENOMEM;
	}

	isp->fw_va = dma_alloc_coherent(dev, ISP_FW_SIZE, &isp->fw_dma,
					GFP_KERNEL);
	if (!isp->fw_va) {
		dev_err(dev, "failed to allocate firmware buffer\n");
		return -ENOMEM;
	}
	isp->fw_base = HX_ISP_FW_BASE;
	isp->fw_ready = true;

	/*
	 * The FFW builds identity page tables covering its whole low address
	 * space and points TTBR0 at a table inside the firmware image.  Keep
	 * fw_base as programmed for the boot ROM's base-offset window, but map
	 * the same pages at the addresses the identity map will produce, so
	 * the app's first post-MMU fetch and its arena accesses resolve.
	 */
	if (hx_isp_identity_alias) {
		ret = hx_isp_alias_range(isp, 0, isp->fw_dma, ISP_FW_SIZE,
					 "firmware");
		if (ret)
			dev_warn(dev, "firmware identity alias failed: %d\n",
				 ret);
		ret = hx_isp_alias_range(isp, HX_ISP_FW_BASE, isp->fw_dma,
					 ISP_FW_SIZE, "firmware (base-offset)");
		if (ret)
			dev_warn(dev, "firmware base-offset alias failed: %d\n",
				 ret);
		ret = hx_isp_alias_range(isp,
					 HX_ISP_FW_BASE + HX_ISP_IPC_REL,
					 isp->ipc_dma, ISP_IPC_SIZE,
					 "IPC arena");
		if (ret)
			dev_warn(dev, "IPC arena alias failed: %d\n", ret);

		/*
		 * The FFW's device window maps VA 0x70000000..0x71000000 to
		 * PA 0x2_05000000.. via 16 MiB supersection entries whose
		 * descriptor stores PA[31:24] in bits [31:24] and PA[35:32]
		 * in bits [23:20] (entry 0x05240c16).  The DART sees only the
		 * low 32 bits of the translated address, so the whole 16 MiB
		 * window has to exist at IOVA 0x05000000..0x06000000.
		 *
		 * The ISP register block (0x70b00000 -> PA 0x2_05b00000) is
		 * just one block inside it.  A bare-audit of the firmware
		 * image shows it also touches blocks at 0x70c00000, 0x70cc0000,
		 * 0x70cee000, 0x70e40000..0x70e4a000 and 0x70f17000..0x70f80000.
		 * The LPDP/DPRX PHY it programs for link training is the one
		 * at 0x70e48000 (PA 0x2_05e48000): with only the register block
		 * mapped those writes fell into a stale partial alias that
		 * pointed back at the ISP registers, so the receiver was never
		 * configured and the sensor's AUX reads timed out.
		 */
		ret = hx_isp_map_device_window(isp);
		if (ret)
			dev_warn(dev, "device window map failed: %d\n", ret);
	}

	dev_info(dev, "firmware buffers ready: fw base 0x%08x IPC IOVA 0x%08x\n",
		 (u32)isp->fw_base, (u32)isp->ipc_dma);
	return 0;
}

static struct hx_isp *hx_isp_from_file(struct file *file)
{
	return container_of(file->private_data, struct hx_isp, mdev);
}

static int hx_isp_fw_open(struct inode *inode, struct file *file)
{
	struct hx_isp *isp = hx_isp_from_file(file);
	int ret;

	ret = hx_isp_fw_alloc(isp);
	if (ret)
		return ret;
	/*
	 * A read-only open must not disturb a running firmware's memory.
	 * The buffer is cleared on the first write at offset 0 instead of
	 * here, so opening the device for a debug register write no longer
	 * wipes a running firmware's memory.
	 */
	if (file->f_mode & FMODE_WRITE)
		isp->fw_len = 0;
	return 0;
}

/*
 * Debug windows on /dev/hx-isp-fw reads: offsets below ISP_FW_SIZE read the
 * firmware buffer; ISP_DBG_REG_BASE+n returns the 4-byte ISP register at n;
 * ISP_DBG_IPC_BASE+n reads the IPC arena; ISP_DBG_PMGR_BASE+n reads a PMGR
 * register; ISP_DBG_HEAP_BASE+n reads the firmware heap; ISP_DBG_DART_BASE+n
 * returns the 4-byte register at n in the ISP DART window (ISP+0x28000), so
 * an AP-side probe can see the DART error status/address and the TLB/ST
 * hit-miss counters while the ISP CPU is running.  Read-only.
 */
#define ISP_DBG_REG_BASE	0x01000000u
#define ISP_DBG_IPC_BASE	0x02000000u
#define ISP_DBG_PMGR_BASE	0x03000000u
#define ISP_DBG_HEAP_BASE	0x04000000u
#define ISP_DBG_DART_BASE	0x05000000u
/* 0x06000000 + idx*0x1000000 + n reads shared-memory buffer idx (now all
 * 32 allocations the SHAREDMALLOC sweep stores, not just the first 8). */
#define ISP_DBG_SHM_BASE	0x06000000u
/* 0x00600000 + n reads the heap's last 10 MiB (the HEAP window above only
 * reaches the first 16 MiB because the DART window starts at 0x05000000).
 * File offset n maps to heap offset heap_size - 10 MiB + n. */
#define ISP_DBG_HEAPHI_BASE	0x00600000u
#define ISP_DBG_HEAPHI_SIZE	0x00a00000u

static ssize_t hx_isp_fw_read(struct file *file, char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	struct hx_isp *isp = hx_isp_from_file(file);
	loff_t pos = *ppos;

	if (!isp->fw_ready)
		return -EIO;

	if (pos >= ISP_DBG_SHM_BASE) {
		loff_t off = pos - ISP_DBG_SHM_BASE;
		u32 idx = off >> 24;
		u32 o = off & 0xffffff;

		if (idx >= 32 || !isp->shm_va[idx] || o >= isp->shm_len[idx])
			return 0;
		if (count > isp->shm_len[idx] - o)
			count = isp->shm_len[idx] - o;
		if (copy_to_user(ubuf, (u8 *)isp->shm_va[idx] + o, count))
			return -EFAULT;
		*ppos = pos + count;
		return count;
	}

	if (pos >= ISP_DBG_DART_BASE) {
		loff_t off = pos - ISP_DBG_DART_BASE;
		u32 v;

		if (off < 0 || off >= 0x4000 || (off & 3))
			return -EINVAL;
		if (count < 4)
			return -EINVAL;
		v = readl(isp->base + 0x28000 + off);
		if (copy_to_user(ubuf, &v, 4))
			return -EFAULT;
		*ppos = pos + 4;
		return 4;
	}

	if (pos >= ISP_DBG_HEAP_BASE) {
		loff_t off = pos - ISP_DBG_HEAP_BASE;

		if (!isp->heap_va || off < 0 || off >= isp->heap_size)
			return 0;
		if (count > isp->heap_size - off)
			count = isp->heap_size - off;
		if (copy_to_user(ubuf, (u8 *)isp->heap_va + off, count))
			return -EFAULT;
		*ppos = pos + count;
		return count;
	}

	if (pos >= ISP_DBG_PMGR_BASE) {
		loff_t off = pos - ISP_DBG_PMGR_BASE;
		u32 v;

		if (off < 0 || off >= 0x100000 || (off & 3))
			return -EINVAL;
		if (count < 4)
			return -EINVAL;
		v = readl(isp->pmgr + off);
		if (copy_to_user(ubuf, &v, 4))
			return -EFAULT;
		*ppos = pos + 4;
		return 4;
	}

	if (pos >= ISP_DBG_IPC_BASE) {
		loff_t off = pos - ISP_DBG_IPC_BASE;

		if (!isp->ipc_va || off < 0 || off >= ISP_IPC_SIZE)
			return 0;
		if (count > ISP_IPC_SIZE - off)
			count = ISP_IPC_SIZE - off;
		if (copy_to_user(ubuf, isp->ipc_va + off, count))
			return -EFAULT;
		*ppos = pos + count;
		return count;
	}

	if (pos >= ISP_DBG_REG_BASE) {
		loff_t off = pos - ISP_DBG_REG_BASE;
		u32 v;

		if (off < 0 || off >= 0x140000 || (off & 3))
			return -EINVAL;
		if (count < 4)
			return -EINVAL;
		v = readl(isp->base + off);
		if (copy_to_user(ubuf, &v, 4))
			return -EFAULT;
		*ppos = pos + 4;
		return 4;
	}

	if (pos >= ISP_DBG_HEAPHI_BASE &&
	    pos < ISP_DBG_HEAPHI_BASE + ISP_DBG_HEAPHI_SIZE) {
		loff_t off = pos - ISP_DBG_HEAPHI_BASE;
		loff_t ho;

		if (!isp->heap_va || isp->heap_size <= ISP_DBG_HEAPHI_SIZE)
			return 0;
		ho = (loff_t)isp->heap_size - ISP_DBG_HEAPHI_SIZE + off;
		if (count > isp->heap_size - ho)
			count = isp->heap_size - ho;
		if (copy_to_user(ubuf, (u8 *)isp->heap_va + ho, count))
			return -EFAULT;
		*ppos = pos + count;
		return count;
	}

	if (pos < 0 || pos >= ISP_FW_SIZE)
		return 0;
	if (count > ISP_FW_SIZE - pos)
		count = ISP_FW_SIZE - pos;
	if (copy_to_user(ubuf, isp->fw_va + pos, count))
		return -EFAULT;
	*ppos = pos + count;
	return count;
}

static ssize_t hx_isp_fw_write(struct file *file, const char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct hx_isp *isp = hx_isp_from_file(file);
	loff_t pos = *ppos;

	if (!isp->fw_ready)
		return -EIO;

	if (pos >= ISP_DBG_SHM_BASE) {
		loff_t off = pos - ISP_DBG_SHM_BASE;
		u32 idx = off >> 24;
		u32 o = off & 0xffffff;

		if (idx >= 32 || !isp->shm_va[idx] || o >= isp->shm_len[idx])
			return -EINVAL;
		if (count > isp->shm_len[idx] - o)
			count = isp->shm_len[idx] - o;
		if (copy_from_user((u8 *)isp->shm_va[idx] + o, ubuf, count))
			return -EFAULT;
		*ppos = pos + count;
		return count;
	}

	if (pos >= ISP_DBG_PMGR_BASE || pos >= ISP_DBG_REG_BASE) {
		u32 v;
		loff_t off;

		if (count < 4 || (pos & 3))
			return -EINVAL;
		if (copy_from_user(&v, ubuf, 4))
			return -EFAULT;
		off = (pos >= ISP_DBG_PMGR_BASE) ?
			pos - ISP_DBG_PMGR_BASE : pos - ISP_DBG_REG_BASE;
		if (pos >= ISP_DBG_PMGR_BASE) {
			if (off >= 0x100000)
				return -EINVAL;
			writel(v, isp->pmgr + off);
		} else {
			if (off >= 0x140000)
				return -EINVAL;
			writel(v, isp->base + off);
		}
		*ppos = pos + 4;
		return 4;
	}

	if (pos < 0 || pos >= ISP_FW_SIZE)
		return -ENOSPC;
	if (count > ISP_FW_SIZE - pos)
		count = ISP_FW_SIZE - pos;
	/* A new image starts at offset 0: drop stale bytes before copying. */
	if (pos == 0)
		memset(isp->fw_va, 0, ISP_FW_SIZE);
	if (copy_from_user(isp->fw_va + pos, ubuf, count))
		return -EFAULT;
	*ppos = pos + count;
	if (pos + count > isp->fw_len)
		isp->fw_len = pos + count;
	return count;
}

static int hx_isp_fw_release(struct inode *inode, struct file *file)
{
	struct hx_isp *isp = hx_isp_from_file(file);

	/* Only a writer closes into a firmware boot; debug readers never do. */
	if ((file->f_mode & FMODE_WRITE) && isp->fw_len)
		hx_isp_firmware(isp);
	return 0;
}

static const struct file_operations hx_isp_fw_fops = {
	.owner = THIS_MODULE,
	.open = hx_isp_fw_open,
	.read = hx_isp_fw_read,
	.write = hx_isp_fw_write,
	.release = hx_isp_fw_release,
	.llseek = default_llseek,
};

static int hx_isp_gate_on(struct hx_isp *isp, u32 off, const char *name)
{
	void __iomem *reg = isp->pmgr + off;
	u32 orig = readl(reg);
	u32 val;
	int i;

	if ((orig & PMGR_PS_ACTIVE) == PMGR_PS_ACTIVE &&
	    (orig & PMGR_CLK_ON)) {
		dev_info(isp->dev,
			 "gate %-10s pmgr+0x%03x already on: 0x%08x\n",
			 name, off, orig);
		return 0;
	}

	val = orig & ~(PMGR_PWRDN_BITS | PMGR_CLK_ON);
	writel(val, reg);
	writel(val | PMGR_PS_TARGET, reg);

	for (i = 0; i < 5000; i++) {
		val = readl(reg);
		if ((val & PMGR_PS_ACTIVE) == PMGR_PS_ACTIVE) {
			writel(val | PMGR_CLK_ON, reg);
			dev_info(isp->dev,
				 "gate %-10s pmgr+0x%03x on: 0x%08x -> 0x%08x -> 0x%08x\n",
				 name, off, orig, val, val | PMGR_CLK_ON);
			return 0;
		}
		udelay(10);
	}

	dev_err(isp->dev,
		"gate %-10s pmgr+0x%03x timeout: orig=0x%08x now=0x%08x\n",
		name, off, orig, readl(reg));
	return -ETIMEDOUT;
}

/*
 * Camera sensor pin sequencing, from the iOS device tree's isp node:
 *   function-sensor_shutdown / _shutdown2 / _shutdown3 -> GPIO outputs
 *     (pins 0x41, 0x45, 0x2b) released high, and
 *   function-sensor_extclk / _extclk2 / _extclk3 -> peripheral function 2
 *     (camera MCLK) on pins 0x42, 0x46, 0x48.
 * AppleH9CamIn runs this before ISP_Init so the sensors are powered,
 * clocked and out of reset when the firmware probes its SMB buses.
 *
 * Register layout decoded from AppleS5L8960XGPIOIC::setPinConfig (the
 * OIPG function handler): DATA bit0, output-enable bit1, IRQ bits1-3,
 * function select bits4-6, CFG_DONE bit9.  A peripheral function n is
 * selected by writing n in bits4-6, and Apple's own mask is 0x27f, so
 * drive/pull fields above bit9 must be left untouched.  The old code
 * OR'ed function 2 into bits16-18 instead, which produced function 7
 * (an invalid mux) and cleared the drive field: with that mux the
 * sensors did not ACK at all.  Function 2 = 0x220 is what keeps the
 * camera I2C blocks alive.
 */
#define HX_GPIO_BASE_PA   0x20f100000ull
#define HX_GPIO_SIZE      0x1000u
#define HX_GPIOx_DATA     (1u << 0)
#define HX_GPIOx_IRQ_MASK (7u << 1)
#define HX_GPIOx_IRQ_OUT  (2u << 1)
#define HX_GPIOx_FUNC(s)  (((s) & 7u) << 4)
#define HX_GPIOx_FUNC_MASK HX_GPIOx_FUNC(7)
#define HX_GPIOx_CFG_DONE (1u << 9)

/*
 * Read-modify-write exactly like pinctrl-hx-gpio's hx_gpio_set_reg so we
 * only touch the fields we mean to (the hardware keeps drive/pull bits in
 * the untouched part of the register).
 */
static void hx_isp_gpio_rmw(void __iomem *base, unsigned int pin, u32 clr,
			    u32 set)
{
	void __iomem *reg = base + 4 * pin;
	u32 prev = readl(reg);
	u32 cfg = (prev & ~clr) | set;

	if (cfg & HX_GPIOx_CFG_DONE) {
		if (!(prev & HX_GPIOx_CFG_DONE))
			writel(cfg & ~HX_GPIOx_CFG_DONE, reg);
	} else {
		writel(prev & ~HX_GPIOx_CFG_DONE, reg);
	}
	writel(cfg, reg);
}

static const unsigned int hx_isp_shutdown_pins[] = { 0x41, 0x45, 0x2b };
static const unsigned int hx_isp_extclk_pins[] = { 0x42, 0x46, 0x48 };

static void hx_isp_cam_pins(struct hx_isp *isp)
{
	static const unsigned int *shutdown_pins = hx_isp_shutdown_pins;
	static const unsigned int *extclk_pins = hx_isp_extclk_pins;
	void __iomem *base = isp->gpio_base;
	unsigned int i;

	if (!base) {
		dev_warn(isp->dev, "camera pins: ioremap failed\n");
		return;
	}
	/* Shutdown released: plain GPIO output driven high. */
	for (i = 0; i < ARRAY_SIZE(hx_isp_shutdown_pins); i++) {
		hx_isp_gpio_rmw(base, shutdown_pins[i],
				HX_GPIOx_IRQ_MASK | HX_GPIOx_DATA |
				HX_GPIOx_FUNC_MASK,
				HX_GPIOx_CFG_DONE | HX_GPIOx_IRQ_OUT |
				HX_GPIOx_DATA);
		dev_info(isp->dev, "camera shutdown pin 0x%x released: %08x\n",
			 shutdown_pins[i],
			 readl(base + 4 * shutdown_pins[i]));
	}
	/* Sensor MCLK: peripheral function group 2 on the extclk pins. */
	for (i = 0; i < ARRAY_SIZE(hx_isp_extclk_pins); i++) {
		hx_isp_gpio_rmw(base, extclk_pins[i],
				HX_GPIOx_IRQ_MASK | HX_GPIOx_DATA |
				HX_GPIOx_FUNC_MASK,
				HX_GPIOx_CFG_DONE | HX_GPIOx_FUNC(2));
		dev_info(isp->dev, "camera extclk pin 0x%x muxed: %08x\n",
			 extclk_pins[i], readl(base + 4 * extclk_pins[i]));
	}
}

/*
 * Late pin pass: at probe time the pinctrl block may still be power-gated,
 * and raw register writes are then silently dropped (observed on #44: DATA
 * bit never latched, while the pinctrl driver's own path later drives the
 * pin fine).  So once the pinctrl driver is certainly alive, claim the
 * shutdown lines through gpiolib -- which orders against the driver and
 * shows up in /sys/kernel/debug/gpio as "out hi" -- and re-apply the
 * extclk peripheral mux with a readback.
 */
/* Sensor ref-clock pages (read path for the debugfs "pmgr" dump). */
#define HX_PMGR_SENS_CLK_BASE	0xc0200
#define HX_PMGR_SENS_CLK_STRIDE	0x20

static void hx_isp_cam_pins_late(struct work_struct *work)
{
	struct hx_isp *isp = container_of(to_delayed_work(work),
					  struct hx_isp, cam_work);
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(hx_isp_shutdown_pins); i++) {
		unsigned int pin = hx_isp_shutdown_pins[i];

		ret = gpio_request_one(pin, GPIOF_OUT_INIT_HIGH,
				       "cam-shutdown");
		if (ret) {
			dev_warn(isp->dev,
				 "camera shutdown gpio %u request failed: %d\n",
				 pin, ret);
			continue;
		}
		dev_info(isp->dev,
			 "camera shutdown gpio %u claimed, level %d\n",
			 pin, gpio_get_value(pin));
	}

	if (!isp->gpio_base)
		return;
	for (i = 0; i < ARRAY_SIZE(hx_isp_extclk_pins); i++) {
		unsigned int pin = hx_isp_extclk_pins[i];

		hx_isp_gpio_rmw(isp->gpio_base, pin,
				HX_GPIOx_IRQ_MASK | HX_GPIOx_DATA |
				HX_GPIOx_FUNC_MASK,
				HX_GPIOx_CFG_DONE | HX_GPIOx_FUNC(2));
		dev_info(isp->dev, "camera extclk pin 0x%x late mux: %08x\n",
			 pin, readl(isp->gpio_base + 4 * pin));
	}
}

/*
 * Debugfs command pipe: echo "0x10c 0 0x34 0x0" > /sys/kernel/debug/hx-isp/cmd
 * sends an arbitrary CISP command (opcode + up to 7 u32 words) through the
 * IO ring and logs the response words.  Used to drive the firmware's sensor
 * I2C (CH_I2C_READ/WRITE) and other channel commands interactively.
 */
static struct hx_isp *hx_isp_global;

static ssize_t hx_isp_dbg_cmd_write(struct file *file, const char __user *ubuf,
				    size_t len, loff_t *off)
{
	struct hx_isp *isp = hx_isp_global;
	char buf[160];
	u32 w[8];
	u8 cbuf[0x40] = {0}, resp[0x40] = {0};
	int n = 0, ret;
	char *p = buf;

	if (!isp)
		return -ENODEV;
	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = 0;
	while (n < 8) {
		char *end;

		while (*p == ' ' || *p == '\t' || *p == ',' || *p == '\n')
			p++;
		if (!*p)
			break;
		w[n] = simple_strtoul(p, &end, 0);
		if (end == p)
			break;
		n++;
		p = end;
	}
	if (n < 1)
		return -EINVAL;
	memcpy(cbuf, &w[1], min_t(int, (n - 1) * 4, (int)sizeof(cbuf)));
	ret = hx_isp_cmd_send(isp, w[0], n > 1 ? cbuf : NULL,
			      (n - 1) * 4, 2000, resp, sizeof(resp));
	dev_info(isp->dev,
		 "dbg cmd 0x%x (%d words) -> %d resp %08x %08x %08x %08x %08x %08x %08x %08x\n",
		 w[0], n - 1, ret,
		 ((u32 *)resp)[0], ((u32 *)resp)[1], ((u32 *)resp)[2],
		 ((u32 *)resp)[3], ((u32 *)resp)[4], ((u32 *)resp)[5],
		 ((u32 *)resp)[6], ((u32 *)resp)[7]);
	return len;
}

static const struct file_operations hx_isp_dbg_cmd_fops = {
	.owner = THIS_MODULE,
	.write = hx_isp_dbg_cmd_write,
};

static ssize_t hx_isp_dbg_pins_read(struct file *file, char __user *ubuf,
				    size_t len, loff_t *off)
{
	struct hx_isp *isp = hx_isp_global;
	char buf[256];
	int n = 0, i;

	if (!isp || !isp->gpio_base)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(hx_isp_shutdown_pins); i++) {
		unsigned int pin = hx_isp_shutdown_pins[i];

		n += scnprintf(buf + n, sizeof(buf) - n,
			       "shutdown 0x%02x = %08x\n", pin,
			       readl(isp->gpio_base + 4 * pin));
	}
	for (i = 0; i < ARRAY_SIZE(hx_isp_extclk_pins); i++) {
		unsigned int pin = hx_isp_extclk_pins[i];

		n += scnprintf(buf + n, sizeof(buf) - n,
			       "extclk   0x%02x = %08x\n", pin,
			       readl(isp->gpio_base + 4 * pin));
	}
	return simple_read_from_buffer(ubuf, len, off, buf, n);
}

/*
 * Pin control: echo "c <pin> <val>" > /sys/kernel/debug/hx-isp/pins
 * drives one of the six camera pins (0x41/0x45/0x2b shutdown,
 * 0x42/0x46/0x48 extclk) via gpiolib, so polarity questions can be
 * settled without rebuilding the pin setup.
 */
static ssize_t hx_isp_dbg_pins_write(struct file *file,
				     const char __user *ubuf, size_t len,
				     loff_t *off)
{
	struct hx_isp *isp = hx_isp_global;
	char buf[80];
	u32 w[2];
	int n = 0, ret;
	char *p = buf;

	if (!isp)
		return -ENODEV;
	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = 0;
	while (*p == ' ' || *p == '\t')
		p++;
	if (*p != 'c')
		return -EINVAL;
	p++;
	while (n < 2) {
		char *end;

		while (*p == ' ' || *p == '\t' || *p == ',' || *p == '\n')
			p++;
		if (!*p)
			break;
		w[n] = simple_strtoul(p, &end, 0);
		if (end == p)
			break;
		n++;
		p = end;
	}
	if (n < 2)
		return -EINVAL;
	ret = gpio_request_one(w[0], GPIOF_OUT_INIT_LOW, "cam-dbg");
	if (ret)
		gpio_direction_output(w[0], w[1] ? 1 : 0);
	gpio_set_value(w[0], w[1] ? 1 : 0);
	dev_info(isp->dev, "pin 0x%x -> %u (ret %d, level %d)\n",
		 w[0], w[1] ? 1 : 0, ret, gpio_get_value(w[0]));
	return len;
}

static const struct file_operations hx_isp_dbg_pins_fops = {
	.owner = THIS_MODULE,
	.read = hx_isp_dbg_pins_read,
	.write = hx_isp_dbg_pins_write,
};

/*
 * PMGR debug: cat shows the three sensor ref-clock config pages; writing
 * "<offset> <value>" pokes any aligned word in the PMGR window.  Used to
 * mirror and tune AppleH9CamIn's EnableSensorRefClockForChannel sequence
 * without rebuilding the kernel.
 */
static ssize_t hx_isp_dbg_pmgr_read(struct file *file, char __user *ubuf,
				    size_t len, loff_t *off)
{
	struct hx_isp *isp = hx_isp_global;
	char buf[512];
	int n = 0;
	unsigned int i, j;

	if (!isp || !isp->pmgr)
		return -ENODEV;
	for (i = 0; i < 3; i++) {
		u32 page = HX_PMGR_SENS_CLK_BASE + i * HX_PMGR_SENS_CLK_STRIDE;

		n += scnprintf(buf + n, sizeof(buf) - n,
			       "sens%d page 0x%05x:", i, page);
		for (j = 0; j < 8; j++)
			n += scnprintf(buf + n, sizeof(buf) - n,
				       " %08x",
				       readl(isp->pmgr + page + 4 * j));
		n += scnprintf(buf + n, sizeof(buf) - n, "\n");
	}
	return simple_read_from_buffer(ubuf, len, off, buf, n);
}

static ssize_t hx_isp_dbg_pmgr_write(struct file *file,
				     const char __user *ubuf, size_t len,
				     loff_t *off)
{
	struct hx_isp *isp = hx_isp_global;
	char buf[80];
	char *p = buf;
	char *end;
	u32 off32 = 0, val = 0;
	int n = 0;

	if (!isp || !isp->pmgr)
		return -ENODEV;
	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = 0;
	while (n < 2) {
		u32 v;

		while (*p == ' ' || *p == '\t' || *p == ',' || *p == '\n')
			p++;
		if (!*p)
			break;
		v = simple_strtoul(p, &end, 0);
		if (end == p)
			break;
		if (n == 0)
			off32 = v;
		else
			val = v;
		n++;
		p = end;
	}
	if (n < 2)
		return -EINVAL;
	if (off32 >= 0x100000 || (off32 & 3))
		return -EINVAL;
	writel(val, isp->pmgr + off32);
	dev_info(isp->dev, "pmgr+0x%05x = 0x%08x (readback 0x%08x)\n",
		 off32, val, readl(isp->pmgr + off32));
	return len;
}

static const struct file_operations hx_isp_dbg_pmgr_fops = {
	.owner = THIS_MODULE,
	.read = hx_isp_dbg_pmgr_read,
	.write = hx_isp_dbg_pmgr_write,
};

/*
 * ISP SMBSYS sensor I2C, recovered from AppleH9CamIn::ISP_I2CRead
 * (VA fffffff0068c93a4) and ::ISP_I2CWrite (VA fffffff0068c95cc):
 * per-channel block at ISP+0x80000+chan*0x1000,
 *   +0x00 address/command/data FIFO, +0x04 read FIFO,
 *   +0x08 status (bits 8-15 = received byte count),
 *   +0x14 status (bit27 done, 0xa20000 error bits),
 *   +0x1c error/config, +0x18/+0x30/+0x34/+0x3c config.
 * Read:  FIFO gets (addr<<1)|0x100, n_cmd bytes MSB-first,
 *        (addr<<1)|0x101, then n_read|0x600; poll +0x14 bit27;
 *        clear by writing status back; poll +0x08 count; read +0x04.
 * Write: FIFO gets (addr<<1)|0x100, n_cmd bytes, n_data bytes,
 *        last data byte | 0x200 (fires the transfer).
 */
#define HX_SMB_CHAN(isp, chan) \
	((isp)->base + 0x80000 + ((chan) << 12))

static void hx_isp_smb_init_chan(struct hx_isp *isp, u32 chan)
{
	void __iomem *p = HX_SMB_CHAN(isp, chan);

	writel(0, p + 0x18);
	writel(0x120, p + 0x1c);
	writel(0x10a, p + 0x30);
	writel(0x004e4710, p + 0x3c);
	writel(0x50282814, p + 0x34);
}

static int hx_isp_smb_read(struct hx_isp *isp, u32 chan, u32 addr,
			   u32 cmd, u32 ncmd, u8 *buf, u32 nread)
{
	void __iomem *p = HX_SMB_CHAN(isp, chan);
	u32 status = 0;
	int i, timeout;

	if (chan > 3 || ncmd > 2 || nread > 4 || !nread)
		return -EINVAL;
	writel((addr << 1) | 0x100, p + 0);
	for (i = ncmd; i > 0; i--)
		writel((cmd >> ((i - 1) * 8)) & 0xff, p + 0);
	writel((addr << 1) | 0x101, p + 0);
	writel(nread | 0x600, p + 0);
	for (timeout = 1000; timeout; timeout--) {
		status = readl(p + 0x14);
		if (status & (1u << 27))
			break;
		udelay(10);
	}
	if (!timeout)
		return -ETIMEDOUT;
	if (status & 0xa20000) {
		writel(0x720, p + 0x1c);
		writel(status, p + 0x14);
		return -EIO;
	}
	writel(status, p + 0x14);
	for (timeout = 1000; timeout; timeout--) {
		status = readl(p + 0x08);
		if (((status >> 8) & 0xff) == nread)
			break;
		udelay(10);
	}
	if (!timeout)
		return -ETIMEDOUT;
	for (i = 0; i < nread; i++)
		buf[nread - 1 - i] = readl(p + 4) & 0xff;
	return 0;
}

static int hx_isp_smb_write(struct hx_isp *isp, u32 chan, u32 addr,
			    u32 cmd, u32 ncmd, u32 data, u32 ndata)
{
	void __iomem *p = HX_SMB_CHAN(isp, chan);
	int i;

	if (chan > 3 || ncmd > 2 || ndata > 4)
		return -EINVAL;
	writel((addr << 1) | 0x100, p + 0);
	for (i = ncmd; i > 0; i--)
		writel((cmd >> ((i - 1) * 8)) & 0xff, p + 0);
	for (i = ndata; i > 1; i--)
		writel((data >> ((i - 1) * 8)) & 0xff, p + 0);
	writel(0x200 | (data & 0xff), p + 0);
	return 0;
}

static ssize_t hx_isp_dbg_smb_write(struct file *file,
				    const char __user *ubuf, size_t len,
				    loff_t *off)
{
	struct hx_isp *isp = hx_isp_global;
	char buf[160];
	u32 w[8];
	int n = 0, ret;
	char *p = buf;
	u8 data[4] = {0};
	char op;

	if (!isp)
		return -ENODEV;
	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = 0;
	while (*p == ' ' || *p == '\t')
		p++;
	op = *p++;
	while (*p == ' ' || *p == '\t')
		p++;
	while (n < 8) {
		char *end;

		while (*p == ' ' || *p == '\t' || *p == ',' || *p == '\n')
			p++;
		if (!*p)
			break;
		w[n] = simple_strtoul(p, &end, 0);
		if (end == p)
			break;
		n++;
		p = end;
	}
	if (op == 'i' && n >= 1) {
		hx_isp_smb_init_chan(isp, w[0]);
		dev_info(isp->dev, "smb init chan %u\n", w[0]);
	} else if (op == 'd' && n >= 1) {
		void __iomem *q = HX_SMB_CHAN(isp, w[0]);
		int r;

		dev_info(isp->dev, "smb dump chan %u:", w[0]);
		for (r = 0; r < 0x40; r += 4)
			dev_info(isp->dev, "smb   +0x%02x = %08x\n", r,
				 readl(q + r));
	} else if (op == 'r' && n >= 5) {
		hx_isp_smb_init_chan(isp, w[0]);
		ret = hx_isp_smb_read(isp, w[0], w[1], w[2], w[3],
				      data, w[4]);
		dev_info(isp->dev,
			 "smb read ch=%u addr=0x%02x cmd=0x%x ncmd=%u n=%u -> %d data=%02x %02x %02x %02x\n",
			 w[0], w[1], w[2], w[3], w[4], ret,
			 data[0], data[1], data[2], data[3]);
	} else if (op == 'w' && n >= 6) {
		hx_isp_smb_init_chan(isp, w[0]);
		ret = hx_isp_smb_write(isp, w[0], w[1], w[2], w[3],
				       w[4], w[5]);
		dev_info(isp->dev,
			 "smb write ch=%u addr=0x%02x cmd=0x%x ncmd=%u data=0x%x ndata=%u -> %d\n",
			 w[0], w[1], w[2], w[3], w[4], w[5], ret);
	} else {
		return -EINVAL;
	}
	return len;
}

static const struct file_operations hx_isp_dbg_smb_fops = {
	.owner = THIS_MODULE,
	.write = hx_isp_dbg_smb_write,
};

/*
 * Controlled CISP boot: echo "hold" > cisp suppresses the automatic init so
 * the firmware can be observed with zero host commands; "init" sends the
 * sequence manually; "auto" restores the default.
 */
static ssize_t hx_isp_dbg_cisp_write(struct file *file, const char __user *ubuf,
				     size_t len, loff_t *off)
{
	struct hx_isp *isp = hx_isp_global;
	char buf[16];

	if (!isp)
		return -ENODEV;
	if (!len || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = 0;
	if (!strncmp(buf, "hold", 4)) {
		hx_isp_cisp_hold = 1;
		dev_info(isp->dev, "cisp: held (automatic init suppressed)\n");
	} else if (!strncmp(buf, "init", 4)) {
		dev_info(isp->dev, "cisp: manual init\n");
		hx_isp_cisp_init(isp);
	} else if (!strncmp(buf, "auto", 4)) {
		hx_isp_cisp_hold = 0;
		dev_info(isp->dev, "cisp: automatic init restored\n");
	} else {
		return -EINVAL;
	}
	return len;
}

static const struct file_operations hx_isp_dbg_cisp_fops = {
	.owner = THIS_MODULE,
	.write = hx_isp_dbg_cisp_write,
};

/*
 * Raw hex pipe: echo "<opcode> <hexbytes>" > /sys/kernel/debug/hx-isp/cmdhex
 * sends an arbitrary CISP command with a byte-exact payload, e.g.
 *   echo "0x10c 002000100001" > cmdhex
 * logs the channel byte for I2C opcodes (a channel byte >= 4 crashed the
 * firmware once; keep it 0..2).
 */
static ssize_t hx_isp_dbg_cmdhex_write(struct file *file,
				       const char __user *ubuf, size_t len,
				       loff_t *off)
{
	struct hx_isp *isp = hx_isp_global;
	char buf[256];
	u8 payload[64] = {0};
	u8 resp[0x40] = {0};
	u32 opcode;
	int payload_len = 0, ret, hi = -1;
	char *p = buf, *end;

	if (!isp)
		return -ENODEV;
	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = 0;
	while (*p == ' ' || *p == '\t')
		p++;
	opcode = simple_strtoul(p, &end, 0);
	if (end == p)
		return -EINVAL;
	p = end;
	while (*p) {
		char c = *p++;
		int v;

		if (c == ' ' || c == '\t' || c == '\n' || c == ',' || c == ':')
			continue;
		if (c >= '0' && c <= '9')
			v = c - '0';
		else if (c >= 'a' && c <= 'f')
			v = c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			v = c - 'A' + 10;
		else
			return -EINVAL;
		if (hi < 0) {
			hi = v;
		} else {
			if (payload_len >= sizeof(payload))
				return -EINVAL;
			payload[payload_len++] = (hi << 4) | v;
			hi = -1;
		}
	}
	if (hi >= 0)
		return -EINVAL;
	if ((opcode & 0xffff) == 0x10c || (opcode & 0xffff) == 0x10d)
		dev_info(isp->dev, "cmdhex 0x%x: channel byte %u\n",
			 opcode, payload[0]);
	ret = hx_isp_cmd_send(isp, opcode, payload, payload_len, 2000,
			      resp, sizeof(resp));
	dev_info(isp->dev,
		 "cmdhex 0x%x (%d bytes) -> %d resp %08x %08x %08x %08x %08x %08x %08x %08x\n",
		 opcode, payload_len, ret,
		 ((u32 *)resp)[0], ((u32 *)resp)[1], ((u32 *)resp)[2],
		 ((u32 *)resp)[3], ((u32 *)resp)[4], ((u32 *)resp)[5],
		 ((u32 *)resp)[6], ((u32 *)resp)[7]);
	return len;
}

static const struct file_operations hx_isp_dbg_cmdhex_fops = {
	.owner = THIS_MODULE,
	.write = hx_isp_dbg_cmdhex_write,
};

/*
 * Push one BUF_H2T work item: "<addr> <size> <tag>".
 * addr is a firmware-relative buffer address; tag carries the pool id (or
 * pool id | 0x10000000 for the packed {1,count,entries...} batch form that
 * the FFW's CBufferPoolDynamicManagerSynch expects).
 */
static ssize_t hx_isp_dbg_h2t_write(struct file *file, const char __user *ubuf,
				    size_t len, loff_t *off)
{
	struct hx_isp *isp = hx_isp_global;
	struct hx_isp_channel *ch;
	char buf[96];
	unsigned long addr = 0, size = 0, tag = 0;
	int n, ret;

	if (!isp)
		return -ENODEV;
	if (!len || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = 0;
	n = sscanf(buf, "%li %li %li", &addr, &size, &tag);
	if (n < 3)
		return -EINVAL;
	ch = hx_isp_chan_by_name(isp, "BUF_H2T");
	if (!ch)
		return -ENODEV;
	ret = hx_isp_chan_send(isp, ch, (u32)addr, (u32)size, (u32)tag);
	if (ret)
		return -EBUSY;
	dev_info(isp->dev, "h2t: addr=0x%08x size=0x%x tag=0x%x (tx %u)\n",
		 (u32)addr, (u32)size, (u32)tag, ch->tx_count);
	return len;
}

static const struct file_operations hx_isp_dbg_h2t_fops = {
	.owner = THIS_MODULE,
	.write = hx_isp_dbg_h2t_write,
};

static int hx_isp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct hx_isp *isp;
	struct regulator_bulk_data *supplies;
	struct resource *r;
	u32 gates[16];
	u32 id, lo, hi;
	int n, i, j, ret;

	isp = devm_kzalloc(dev, sizeof(*isp), GFP_KERNEL);
	if (!isp)
		return -ENOMEM;
	isp->dev = dev;
	spin_lock_init(&isp->cmd_lock);
	init_waitqueue_head(&isp->cmd_wait);
	INIT_DELAYED_WORK(&isp->shm_work, hx_isp_shm_work);

	/*
	 * Use devm_ioremap(), not devm_ioremap_resource(): the PMGR page is
	 * already partially reserved by hx-mipi-dsi, and the ISP window covers
	 * the dart-isp registers at +0x28000, so reserving is both unnecessary
	 * and would fail with -EBUSY.  Overlapping mappings are fine here.
	 */
	r = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!r)
		return -ENODEV;
	isp->base = devm_ioremap(dev, r->start, resource_size(r));
	if (!isp->base) {
		dev_err(dev, "failed to map ISP registers\n");
		return -ENOMEM;
	}

	/*
	 * Map the full PMGR block (physical 0x20e000000, 1 MiB) by address
	 * instead of the DT "pmgr" window: the sensor ref-clock registers live
	 * at PMGR+0xC02xx, outside the 0x8000 gate window the DT carries.
	 * The mapping is passive; nothing reads or writes it at probe time.
	 */
	isp->pmgr = devm_ioremap(dev, 0x20e000000, 0x100000);
	if (!isp->pmgr) {
		dev_err(dev, "failed to map PMGR registers\n");
		return -ENOMEM;
	}

	n = of_property_count_elems_of_size(np, "hx,power-gates", sizeof(u32));
	if (n <= 0) {
		dev_err(dev, "no hx,power-gates property\n");
		return -EINVAL;
	}
	if (n > ARRAY_SIZE(gates))
		n = ARRAY_SIZE(gates);
	ret = of_property_read_u32_array(np, "hx,power-gates", gates, n);
	if (ret)
		return ret;

	/* Read-only snapshot of the firmware-owned sub-block window first. */
	hx_isp_dump_subblock(isp);

	/*
	 * Camera rails first, in the kext's order (avdd, avdd2, avdd3, cam0).
	 * These are the D2333 PMU switches at i2c1 0x74; enabling them with no
	 * sensor sequence running only biases the camera connectors.
	 */
	isp->gpio_base = devm_ioremap(dev, (phys_addr_t)HX_GPIO_BASE_PA,
				      HX_GPIO_SIZE);
	if (!isp->gpio_base)
		dev_warn(dev, "camera pins: pinctrl ioremap failed\n");
	hx_isp_cam_pins(isp);
	INIT_DELAYED_WORK(&isp->cam_work, hx_isp_cam_pins_late);
	schedule_delayed_work(&isp->cam_work, msecs_to_jiffies(2000));
	if (hx_isp_enable_rails) {
		static const char * const names[] = {
			"cam-avdd", "cam-avdd2", "cam-avdd3", "cam0",
		};

		supplies = devm_kcalloc(dev, ARRAY_SIZE(names),
					sizeof(*supplies), GFP_KERNEL);
		if (!supplies)
			return -ENOMEM;
		for (i = 0; i < ARRAY_SIZE(names); i++)
			supplies[i].supply = names[i];
		ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(names), supplies);
		if (ret == -EPROBE_DEFER)
			return ret;
		if (ret) {
			dev_warn(dev, "camera rails unavailable (%d), continuing\n",
				 ret);
		} else {
			ret = regulator_bulk_enable(ARRAY_SIZE(names), supplies);
			if (ret)
				dev_warn(dev, "camera rails enable failed: %d\n",
					 ret);
			else {
				dev_info(dev, "camera rails enabled (avdd/avdd2/avdd3/cam0)\n");
				for (i = 0; i < ARRAY_SIZE(names); i++)
					dev_info(dev,
						 "camera rail %s: is_enabled=%d\n",
						 names[i],
						 regulator_is_enabled(supplies[i].consumer));
			}
		}
	}

	for (i = 0; i < n; i++) {
		const struct hx_isp_gate *g = NULL;

		for (j = 0; j < ARRAY_SIZE(hx_isp_gate_table); j++) {
			if (hx_isp_gate_table[j].id == gates[i]) {
				g = &hx_isp_gate_table[j];
				break;
			}
		}
		if (!g) {
			dev_info(dev, "gate 0x%x: no gate register, skipped\n",
				 gates[i]);
			continue;
		}
		ret = hx_isp_gate_on(isp, g->off, g->name);
		if (ret) {
			if (gates[i] == ISP_GATE_SYS_ID) {
				dev_err(dev, "ISP_SYS failed to power on, not reading registers\n");
				return ret;
			}
			dev_warn(dev, "gate 0x%x (%s) failed, continuing\n",
				 gates[i], g->name);
		}
	}

	if (of_property_read_bool(np, "hx,skip-id-read")) {
		dev_info(dev, "hx,skip-id-read set, not touching ISP registers\n");
		return 0;
	}

	hx_isp_dump_subblock(isp);

	msleep(5);
	id = readl(isp->base + ISP_ID_REG);
	dev_info(dev, "ISP ID raw=0x%08x version=%u low16=0x%04x\n",
		 id, id >> 16, id & 0xffff);

	lo = readl(isp->base + ISP_TIME_LO_REG);
	udelay(10);
	hi = readl(isp->base + ISP_TIME_HI_REG);
	dev_info(dev, "ISP time hi=0x%08x lo=0x%08x\n", hi, lo);

	dev_info(dev, "ISP IRQ status=0x%08x enable=0x%08x\n",
		 readl(isp->base + ISP_IRQ_STATUS_REG),
		 readl(isp->base + ISP_IRQ_ENABLE_REG));

	dev_info(dev, "ISP mailbox: %08x %08x %08x %08x %08x %08x %08x %08x\n",
		 readl(isp->base + ISP_MAILBOX_REG + 0x00),
		 readl(isp->base + ISP_MAILBOX_REG + 0x04),
		 readl(isp->base + ISP_MAILBOX_REG + 0x08),
		 readl(isp->base + ISP_MAILBOX_REG + 0x0c),
		 readl(isp->base + ISP_MAILBOX_REG + 0x10),
		 readl(isp->base + ISP_MAILBOX_REG + 0x14),
		 readl(isp->base + ISP_MAILBOX_REG + 0x18),
		 readl(isp->base + ISP_MAILBOX_REG + 0x1c));

	hx_isp_dump_cpu(isp);

	/*
	 * The doorbell IRQ is only unmasked from stage B, but the handler must
	 * be attached first so the first CISP response cannot be missed.
	 */
	isp->irq = platform_get_irq(pdev, 0);
	if (isp->irq < 0) {
		dev_warn(dev, "no ISP IRQ in device tree: %d\n", isp->irq);
		isp->irq = 0;
	} else {
		ret = devm_request_irq(dev, isp->irq, hx_isp_irq, 0,
				       dev_name(dev), isp);
		if (ret) {
			dev_err(dev, "failed to request IRQ %d: %d\n",
				isp->irq, ret);
			isp->irq = 0;
		} else {
			dev_info(dev, "ISP IRQ %d requested\n", isp->irq);
		}
	}

	isp->mdev.minor = MISC_DYNAMIC_MINOR;
	isp->mdev.name = "hx-isp-fw";
	isp->mdev.fops = &hx_isp_fw_fops;
	isp->mdev.mode = 0666;
	ret = misc_register(&isp->mdev);
	if (ret)
		dev_err(dev, "failed to register /dev/hx-isp-fw: %d\n", ret);

	platform_set_drvdata(pdev, isp);

	hx_isp_global = isp;
	{
		struct dentry *dbg = debugfs_create_dir("hx-isp", NULL);

		if (dbg) {
			debugfs_create_file("cmd", 0200, dbg, NULL,
					    &hx_isp_dbg_cmd_fops);
			debugfs_create_file("pins", 0600, dbg, NULL,
					    &hx_isp_dbg_pins_fops);
			debugfs_create_file("pmgr", 0600, dbg, NULL,
					    &hx_isp_dbg_pmgr_fops);
			debugfs_create_file("cmdhex", 0200, dbg, NULL,
					    &hx_isp_dbg_cmdhex_fops);
			debugfs_create_file("h2t", 0200, dbg, NULL,
					    &hx_isp_dbg_h2t_fops);
			debugfs_create_file("smb", 0200, dbg, NULL,
					    &hx_isp_dbg_smb_fops);
			debugfs_create_file("cisp", 0200, dbg, NULL,
					    &hx_isp_dbg_cisp_fops);
		}
	}
	return 0;
}

static const struct of_device_id hx_isp_of_match[] = {
	{ .compatible = "hx,isp-t8010" },
	{ .compatible = "isp,t8010" },
	{ }
};
MODULE_DEVICE_TABLE(of, hx_isp_of_match);

static struct platform_driver hx_isp_driver = {
	.probe = hx_isp_probe,
	.driver = {
		.name = "hx-isp",
		.of_match_table = hx_isp_of_match,
	},
};
module_platform_driver(hx_isp_driver);

MODULE_DESCRIPTION("Minimal ISP bring-up driver for Hx t8010");
MODULE_LICENSE("GPL v2");
