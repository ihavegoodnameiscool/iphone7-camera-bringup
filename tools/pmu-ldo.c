/*
 * pmu-ldo - poke the Apple D2333 PMU over /dev/i2c-* from Android userspace.
 *
 * The PMU speaks the same protocol the Linux hx-pmu-i2c regmap uses:
 * a 16-bit big-endian register address, one 8-bit data byte (reg_bits=16,
 * val_bits=8, default big-endian register format).
 *
 * Built static for aarch64 Android:
 *   aarch64-linux-gnu-gcc -static -O2 -o pmu-ldo pmu-ldo.c
 *
 * Usage:
 *   pmu-ldo scan                    probe /dev/i2c-0..9 for the PMU at 0x74
 *   pmu-ldo r <bus> <reg> [n]       read n (default 1) consecutive 8-bit regs
 *   pmu-ldo w <bus> <reg> <val>     write one byte
 *   pmu-ldo sb <bus> <reg> <mask>   read-modify-write: set mask bits
 *   pmu-ldo cb <bus> <reg> <mask>   read-modify-write: clear mask bits
 *   pmu-ldo ldo <bus> [on|off]      show (and optionally set/clear) the four
 *                                   camera LDO enables and their voltage regs
 *
 * Camera rail mapping from the iOS AppleD2333PMU table (__TEXT+0x890):
 *   idx 0x12 cam_avdd   ctl 0x031b mask 0x01  vreg 0x3300 base 650  step 5
 *   idx 0x1c cam_avdd2  ctl 0x0309 mask 0x01  vreg 0x1801 base 1600 step 10
 *   idx 0x07 cam_avdd3  ctl 0x0311 mask 0x01  vreg 0x2800 base 2400 step 5
 *   idx 0x11 cam0_ldo   ctl 0x031a mask 0x01  vreg 0x3200 base 650  step 5
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>

#define PMU_ADDR 0x74

struct ldo {
	unsigned idx;
	const char *name;
	unsigned ctl;		/* control (enable) register */
	unsigned vreg;		/* voltage-code register */
	unsigned base_mv;
	unsigned step_mv;
	const char *rail;
};

static const struct ldo cam_ldos[] = {
	{ 0x12, "cam_avdd",  0x031b, 0x3300, 650,  5, "AVDD"  },
	{ 0x1c, "cam_avdd2", 0x0309, 0x1801, 1600, 10, "AVDD2" },
	{ 0x07, "cam_avdd3", 0x0311, 0x2800, 2400, 5, "AVDD3" },
	{ 0x11, "cam0_ldo",  0x031a, 0x3200, 650,  5, "CAM0"  },
};

static int pmu_read(int fd, unsigned reg, unsigned char *val)
{
	struct i2c_msg msgs[2];
	unsigned char addr[2] = { reg >> 8, reg & 0xff };

	msgs[0].addr = PMU_ADDR;
	msgs[0].flags = 0;
	msgs[0].len = 2;
	msgs[0].buf = addr;

	msgs[1].addr = PMU_ADDR;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = 1;
	msgs[1].buf = val;

	struct i2c_rdwr_ioctl_data d = { .msgs = msgs, .nmsgs = 2 };
	if (ioctl(fd, I2C_RDWR, &d) < 0)
		return -errno;
	return 0;
}

static int pmu_write(int fd, unsigned reg, unsigned char val)
{
	struct i2c_msg msg;
	unsigned char buf[3] = { reg >> 8, reg & 0xff, val };

	msg.addr = PMU_ADDR;
	msg.flags = 0;
	msg.len = 3;
	msg.buf = buf;

	struct i2c_rdwr_ioctl_data d = { .msgs = &msg, .nmsgs = 1 };
	if (ioctl(fd, I2C_RDWR, &d) < 0)
		return -errno;
	return 0;
}

static int open_bus(int bus)
{
	char path[32];
	int fd;

	snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
	fd = open(path, O_RDWR);
	if (fd < 0)
		fprintf(stderr, "open(%s): %s\n", path, strerror(errno));
	return fd;
}

static int set_bits(int fd, unsigned reg, unsigned char mask, int set)
{
	unsigned char v;
	int r = pmu_read(fd, reg, &v);

	if (r) {
		fprintf(stderr, "read 0x%04x: %s\n", reg, strerror(-r));
		return r;
	}
	unsigned char nv = set ? (v | mask) : (v & ~mask);
	printf("  0x%04x: 0x%02x -> 0x%02x\n", reg, v, nv);
	if (nv == v)
		return 0;
	r = pmu_write(fd, reg, nv);
	if (r) {
		fprintf(stderr, "write 0x%04x: %s\n", reg, strerror(-r));
		return r;
	}
	unsigned char rb = 0;
	if (pmu_read(fd, reg, &rb) == 0)
		printf("  0x%04x readback 0x%02x\n", reg, rb);
	return 0;
}

static int cmd_scan(void)
{
	for (int bus = 0; bus < 10; bus++) {
		int fd = open_bus(bus);
		if (fd < 0)
			continue;
		unsigned char v = 0;
		int r = pmu_read(fd, 0x0000, &v);
		printf("/dev/i2c-%d: PMU probe -> %s (0x%02x)\n", bus,
		       r ? strerror(-r) : "ACK", v);
		if (r == 0) {
			for (unsigned i = 0; i < sizeof(cam_ldos)/sizeof(cam_ldos[0]); i++) {
				const struct ldo *l = &cam_ldos[i];
				unsigned char c = 0, vr = 0;
				r = pmu_read(fd, l->ctl, &c);
				int r2 = pmu_read(fd, l->vreg, &vr);
				printf("  %-10s idx 0x%02x ctl 0x%04x=%s0x%02x vreg 0x%04x=%s0x%02x\n",
				       l->name, l->idx, l->ctl, r ? "ERR" : "",
				       c, l->vreg, r2 ? "ERR" : "", vr);
			}
			close(fd);
			return 0;
		}
		close(fd);
	}
	return 1;
}

static void usage(void)
{
	fprintf(stderr,
		"usage:\n"
		"  pmu-ldo scan\n"
		"  pmu-ldo r <bus> <reg> [n]\n"
		"  pmu-ldo w <bus> <reg> <val>\n"
		"  pmu-ldo sb <bus> <reg> <mask>\n"
		"  pmu-ldo cb <bus> <reg> <mask>\n"
		"  pmu-ldo ldo <bus> [on|off]\n");
}

int main(int argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[1], "scan"))
		return cmd_scan();

	if (argc >= 3 && !strcmp(argv[1], "ldo")) {
		int bus = atoi(argv[2]);
		int fd = open_bus(bus);
		if (fd < 0)
			return 1;
		int mode = 0; /* 0 = show, 1 = on, -1 = off */
		if (argc >= 4) {
			if (!strcmp(argv[3], "on"))
				mode = 1;
			else if (!strcmp(argv[3], "off"))
				mode = -1;
		}
		int rc = 0;
		for (unsigned i = 0; i < sizeof(cam_ldos)/sizeof(cam_ldos[0]); i++) {
			const struct ldo *l = &cam_ldos[i];
			unsigned char c = 0, vr = 0;
			int r = pmu_read(fd, l->ctl, &c);
			int r2 = pmu_read(fd, l->vreg, &vr);
			printf("%-10s idx 0x%02x ctl 0x%04x=%s0x%02x (bit0 %s) "
			       "vreg 0x%04x=%s0x%02x = %umV if code is a voltage\n",
			       l->name, l->idx, l->ctl, r ? "ERR " : "", c,
			       (c & 1) ? "set" : "clear", l->vreg,
			       r2 ? "ERR " : "", vr,
			       l->base_mv + vr * l->step_mv);
			if (!r && mode) {
				if (set_bits(fd, l->ctl, 0x01, mode > 0))
					rc = 1;
			}
		}
		close(fd);
		return rc;
	}

	if (argc >= 4 && !strcmp(argv[1], "r")) {
		int bus = atoi(argv[2]);
		unsigned reg = strtoul(argv[3], 0, 0);
		int n = (argc >= 5) ? atoi(argv[4]) : 1;
		int fd = open_bus(bus);
		if (fd < 0)
			return 1;
		for (int i = 0; i < n; i++) {
			unsigned char v = 0;
			int r = pmu_read(fd, reg + i, &v);
			if (r)
				printf("0x%04x: %s\n", reg + i, strerror(-r));
			else
				printf("0x%04x: 0x%02x\n", reg + i, v);
		}
		close(fd);
		return 0;
	}

	if (argc >= 5 && (!strcmp(argv[1], "w") || !strcmp(argv[1], "sb") ||
			  !strcmp(argv[1], "cb"))) {
		int bus = atoi(argv[2]);
		unsigned reg = strtoul(argv[3], 0, 0);
		unsigned val = strtoul(argv[4], 0, 0);
		int fd = open_bus(bus);
		if (fd < 0)
			return 1;
		int rc = 0;
		if (!strcmp(argv[1], "w")) {
			rc = pmu_write(fd, reg, val & 0xff);
			if (rc)
				fprintf(stderr, "write: %s\n", strerror(-rc));
			else
				printf("wrote 0x%02x to 0x%04x\n", val & 0xff, reg);
		} else {
			rc = set_bits(fd, reg, val & 0xff, argv[1][0] == 's');
		}
		close(fd);
		return rc ? 1 : 0;
	}

	usage();
	return 2;
}
