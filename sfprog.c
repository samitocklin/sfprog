// SPDX-License-Identifier: MIT
/*
 * sfprog - read, decode, back up and program SFP/SFP+ module EEPROMs (SFF-8472)
 * from Linux through i2c-dev, with a read-only ethtool fallback.
 *
 * Build: cc -O2 -Wall -o sfprog sfprog.c      (no dependencies beyond libc + kernel headers)
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <net/if.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/ethtool.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <linux/sockios.h>

#define SFPROG_VERSION "0.1.0"

#define A0 0x50
#define A2 0x51
#define EE_SIZE 256

enum { EXIT_USAGE = 2, EXIT_VERIFY = 3 };
enum backend { BK_NONE, BK_I2C, BK_ETHTOOL, BK_IMAGE };

static int verbose;
static int assume_yes;

/* ------------------------------------------------------------------ util */

__attribute__((noreturn, format(printf, 1, 2)))
static void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("sfprog: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(EXIT_FAILURE);
}

static void warnx(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("sfprog: warning: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static void vlog(const char *fmt, ...)
{
	va_list ap;
	if (!verbose)
		return;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static void msleep(unsigned ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static long parse_num(const char *s, const char *what, long min, long max)
{
	char *end;
	long v;
	errno = 0;
	v = strtol(s, &end, 0);
	if (errno || *end || end == s || v < min || v > max)
		die("invalid %s '%s' (expected %ld..%ld)", what, s, min, max);
	return v;
}

static int read_file(const char *path, uint8_t *buf, size_t max)
{
	FILE *f = fopen(path, "rb");
	size_t n;
	if (!f)
		die("cannot open %s: %s", path, strerror(errno));
	n = fread(buf, 1, max, f);
	if (ferror(f))
		die("read error on %s", path);
	fclose(f);
	return (int)n;
}

static void write_file(const char *path, const uint8_t *buf, size_t len)
{
	FILE *f = fopen(path, "wb");
	if (!f || fwrite(buf, 1, len, f) != len || fclose(f))
		die("cannot write %s: %s", path, strerror(errno));
}

static int file_exists(const char *p)
{
	struct stat st;
	return stat(p, &st) == 0;
}

static void mkdir_p(const char *path)
{
	char tmp[PATH_MAX];
	size_t len = strlen(path);
	if (len >= sizeof(tmp))
		die("path too long");
	memcpy(tmp, path, len + 1);
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = 0;
			if (mkdir(tmp, 0755) && errno != EEXIST)
				die("mkdir %s: %s", tmp, strerror(errno));
			*p = '/';
		}
	}
	if (mkdir(tmp, 0755) && errno != EEXIST)
		die("mkdir %s: %s", tmp, strerror(errno));
}

/* read a small sysfs/devicetree file; returns bytes read or -1 */
static int read_small(const char *path, uint8_t *buf, size_t max)
{
	int fd = open(path, O_RDONLY), n;
	if (fd < 0)
		return -1;
	n = (int)read(fd, buf, max);
	close(fd);
	return n;
}

static int read_phandle(const char *path, uint32_t *ph)
{
	uint8_t b[4];
	if (read_small(path, b, 4) != 4)
		return -1;
	*ph = (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
	return 0;
}

/* ------------------------------------------------------------- device */

struct dev {
	enum backend bk;
	int fd;            /* i2c */
	int smbus_only;    /* adapter lacks plain I2C */
	unsigned long funcs;
	int bus;
	int sock;          /* ethtool */
	char ifname[IFNAMSIZ];
	int eth_len;       /* 256 or 512 */
	char imgdir[PATH_MAX]; /* image backend */
	int chunk;         /* max bytes per write transaction */
	int delay_ms;      /* write cycle time */
};

static int i2c_set_addr(struct dev *d, int addr)
{
	/* FORCE: an SFP may sit behind a bound driver (at24/optoe); we only touch it on request */
	if (ioctl(d->fd, I2C_SLAVE_FORCE, addr) < 0)
		return -1;
	return 0;
}

static int i2c_read(struct dev *d, int addr, int off, uint8_t *buf, int len)
{
	while (len > 0) {
		int n = len > 32 ? 32 : len;
		if (!d->smbus_only) {
			uint8_t o = (uint8_t)off;
			struct i2c_msg m[2] = {
				{ .addr = addr, .flags = 0, .len = 1, .buf = &o },
				{ .addr = addr, .flags = I2C_M_RD, .len = n, .buf = buf },
			};
			struct i2c_rdwr_ioctl_data x = { m, 2 };
			if (ioctl(d->fd, I2C_RDWR, &x) < 0)
				return -1;
		} else {
			union i2c_smbus_data data;
			struct i2c_smbus_ioctl_data a = { I2C_SMBUS_READ, (uint8_t)off, 0, &data };
			if (i2c_set_addr(d, addr) < 0)
				return -1;
			if (d->funcs & I2C_FUNC_SMBUS_READ_I2C_BLOCK) {
				data.block[0] = n;
				a.size = I2C_SMBUS_I2C_BLOCK_DATA;
				if (ioctl(d->fd, I2C_SMBUS, &a) < 0)
					return -1;
				memcpy(buf, &data.block[1], n);
			} else {
				n = 1;
				a.size = I2C_SMBUS_BYTE_DATA;
				if (ioctl(d->fd, I2C_SMBUS, &a) < 0)
					return -1;
				buf[0] = data.byte;
			}
		}
		buf += n;
		off += n;
		len -= n;
	}
	return 0;
}

static int i2c_write_once(struct dev *d, int addr, int off, const uint8_t *buf, int n)
{
	if (!d->smbus_only) {
		uint8_t tmp[1 + 64];
		struct i2c_msg m = { .addr = addr, .flags = 0, .len = n + 1, .buf = tmp };
		struct i2c_rdwr_ioctl_data x = { &m, 1 };
		tmp[0] = (uint8_t)off;
		memcpy(tmp + 1, buf, n);
		return ioctl(d->fd, I2C_RDWR, &x) < 0 ? -1 : 0;
	} else {
		union i2c_smbus_data data;
		struct i2c_smbus_ioctl_data a = { I2C_SMBUS_WRITE, (uint8_t)off, 0, &data };
		if (i2c_set_addr(d, addr) < 0)
			return -1;
		if (n == 1) {
			data.byte = buf[0];
			a.size = I2C_SMBUS_BYTE_DATA;
		} else {
			data.block[0] = n;
			memcpy(&data.block[1], buf, n);
			a.size = I2C_SMBUS_I2C_BLOCK_DATA;
		}
		return ioctl(d->fd, I2C_SMBUS, &a) < 0 ? -1 : 0;
	}
}

/* one write transaction + wait for the internal write cycle (ACK polling) */
static int i2c_write(struct dev *d, int addr, int off, const uint8_t *buf, int n)
{
	uint8_t dummy;
	int tries;
	for (tries = 0; tries < 5; tries++) {
		if (i2c_write_once(d, addr, off, buf, n) == 0)
			break;
		msleep(d->delay_ms);
	}
	if (tries == 5)
		return -1;
	msleep(d->delay_ms);
	for (tries = 0; tries < 50; tries++) {      /* up to ~50 ms extra */
		if (i2c_read(d, addr, off, &dummy, 1) == 0)
			return 0;
		msleep(1);
	}
	return -1;
}

static int eth_read(struct dev *d, int addr, int off, uint8_t *buf, int len)
{
	struct ifreq ifr;
	struct ethtool_eeprom *ee;
	int base = addr == A2 ? 256 : 0;
	if (base + off + len > d->eth_len) {
		errno = ENODATA;
		return -1;
	}
	ee = calloc(1, sizeof(*ee) + len);
	if (!ee)
		return -1;
	ee->cmd = ETHTOOL_GMODULEEEPROM;
	ee->offset = base + off;
	ee->len = len;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", d->ifname);
	ifr.ifr_data = (void *)ee;
	if (ioctl(d->sock, SIOCETHTOOL, &ifr) < 0) {
		free(ee);
		return -1;
	}
	memcpy(buf, ee->data, len);
	free(ee);
	return 0;
}

static int img_rw(struct dev *d, int addr, int off, uint8_t *buf, int len, int wr)
{
	char p[PATH_MAX + 16];
	uint8_t img[EE_SIZE];
	snprintf(p, sizeof(p), "%s/%s.bin", d->imgdir, addr == A2 ? "a2" : "a0");
	memset(img, 0xff, sizeof(img));
	if (file_exists(p))
		read_file(p, img, EE_SIZE);
	else if (!wr) {
		errno = ENODATA;
		return -1;
	}
	if (wr) {
		memcpy(img + off, buf, len);
		write_file(p, img, EE_SIZE);
	} else
		memcpy(buf, img + off, len);
	return 0;
}

static int dev_read(struct dev *d, int addr, int off, uint8_t *buf, int len)
{
	switch (d->bk) {
	case BK_I2C: return i2c_read(d, addr, off, buf, len);
	case BK_ETHTOOL: return eth_read(d, addr, off, buf, len);
	case BK_IMAGE: return img_rw(d, addr, off, buf, len, 0);
	default: errno = ENODEV; return -1;
	}
}

/* write one transaction-sized run (caller splits) */
static int dev_write(struct dev *d, int addr, int off, const uint8_t *buf, int len)
{
	switch (d->bk) {
	case BK_I2C: return i2c_write(d, addr, off, buf, len);
	case BK_IMAGE: return img_rw(d, addr, off, (uint8_t *)buf, len, 1);
	case BK_ETHTOOL:
		errno = EOPNOTSUPP;
		return -1;
	default: errno = ENODEV; return -1;
	}
}

/* --------------------------------------------------- target resolution */

/* phandle -> directory of the platform device / i2c adapter with that of_node */
static int find_by_phandle(const char *classdir, const char *prefix, uint32_t ph, char *out, size_t outlen)
{
	DIR *dir = opendir(classdir);
	struct dirent *e;
	int found = -1;
	if (!dir)
		return -1;
	while ((e = readdir(dir))) {
		char p[PATH_MAX];
		uint32_t v;
		if (prefix && strncmp(e->d_name, prefix, strlen(prefix)))
			continue;
		snprintf(p, sizeof(p), "%s/%s/of_node/phandle", classdir, e->d_name);
		if (read_phandle(p, &v) == 0 && v == ph) {
			snprintf(out, outlen, "%s", e->d_name);
			found = 0;
			break;
		}
	}
	closedir(dir);
	return found;
}

/* i2c bus number of an SFP cage platform device (sff,sfp i2c-bus phandle) or -1 */
static int cage_bus(const char *platdev)
{
	char p[PATH_MAX], name[256];
	uint32_t ph;
	snprintf(p, sizeof(p), "/sys/bus/platform/devices/%s/of_node/i2c-bus", platdev);
	if (read_phandle(p, &ph))
		return -1;
	if (find_by_phandle("/sys/bus/i2c/devices", "i2c-", ph, name, sizeof(name)))
		return -1;
	return atoi(name + 4);
}

/* netdev -> sfp cage platform device name via the "sfp" DT property */
static int iface_cage(const char *ifname, char *cage, size_t len)
{
	char p[PATH_MAX];
	uint32_t ph;
	snprintf(p, sizeof(p), "/sys/class/net/%s/of_node/sfp", ifname);
	if (read_phandle(p, &ph)) {
		/* cage hanging off the PHY (e.g. 88X3310 combo ports): MAC phy-handle -> PHY sfp */
		char phy[256];
		uint32_t php;
		snprintf(p, sizeof(p), "/sys/class/net/%s/of_node/phy-handle", ifname);
		if (read_phandle(p, &php)) {
			snprintf(p, sizeof(p), "/sys/class/net/%s/of_node/phy", ifname);
			if (read_phandle(p, &php))
				return -1;
		}
		if (find_by_phandle("/sys/bus/mdio_bus/devices", NULL, php, phy, sizeof(phy)))
			return -1;
		snprintf(p, sizeof(p), "/sys/bus/mdio_bus/devices/%s/of_node/sfp", phy);
		if (read_phandle(p, &ph))
			return -1;
	}
	return find_by_phandle("/sys/bus/platform/devices", NULL, ph, cage, len);
}

/* netdev that references a cage, or "" */
static void cage_iface(const char *cage, char *ifname, size_t len)
{
	DIR *dir = opendir("/sys/class/net");
	struct dirent *e;
	ifname[0] = 0;
	if (!dir)
		return;
	while ((e = readdir(dir))) {
		char c[256];
		if (e->d_name[0] == '.')
			continue;
		if (iface_cage(e->d_name, c, sizeof(c)) == 0 && !strcmp(c, cage)) {
			snprintf(ifname, len, "%.*s", (int)len - 1, e->d_name);
			break;
		}
	}
	closedir(dir);
}

static int is_sfp_cage(const char *platdev)
{
	char p[PATH_MAX];
	uint8_t c[128];
	int n;
	snprintf(p, sizeof(p), "/sys/bus/platform/devices/%s/of_node/compatible", platdev);
	n = read_small(p, c, sizeof(c) - 1);
	if (n <= 0)
		return 0;
	c[n] = 0;
	for (int i = 0; i < n; i += (int)strlen((char *)c + i) + 1)
		if (!strncmp((char *)c + i, "sff,sfp", 7))
			return 1;
	return 0;
}

static int open_i2c(struct dev *d, int bus)
{
	char p[32];
	snprintf(p, sizeof(p), "/dev/i2c-%d", bus);
	d->fd = open(p, O_RDWR);
	if (d->fd < 0)
		return -1;
	if (ioctl(d->fd, I2C_FUNCS, &d->funcs) < 0)
		d->funcs = I2C_FUNC_I2C;
	d->smbus_only = !(d->funcs & I2C_FUNC_I2C);
	if (d->smbus_only && !(d->funcs & I2C_FUNC_SMBUS_READ_BYTE_DATA)) {
		close(d->fd);
		errno = EOPNOTSUPP;
		return -1;
	}
	d->bus = bus;
	d->bk = BK_I2C;
	if (d->smbus_only && d->chunk > 32)
		d->chunk = 32;
	if (d->smbus_only && !(d->funcs & I2C_FUNC_SMBUS_WRITE_I2C_BLOCK))
		d->chunk = 1;
	vlog("using /dev/i2c-%d (%s)", bus, d->smbus_only ? "SMBus emulation" : "plain I2C");
	return 0;
}

static int open_ethtool(struct dev *d, const char *ifname)
{
	struct ifreq ifr;
	struct ethtool_modinfo mi = { .cmd = ETHTOOL_GMODULEINFO };
	d->sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (d->sock < 0)
		return -1;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
	ifr.ifr_data = (void *)&mi;
	if (ioctl(d->sock, SIOCETHTOOL, &ifr) < 0) {
		close(d->sock);
		return -1;
	}
	snprintf(d->ifname, sizeof(d->ifname), "%s", ifname);
	d->eth_len = mi.eeprom_len > 512 ? 512 : (int)mi.eeprom_len;
	d->bk = BK_ETHTOOL;
	vlog("using ethtool module EEPROM of %s (%d bytes, read-only)", ifname, d->eth_len);
	return 0;
}

struct target {
	const char *iface;
	const char *bus;
	const char *image;
	const char *backend; /* auto|i2c|ethtool */
};

static void open_target(struct dev *d, const struct target *t)
{
	int want_i2c = !t->backend || !strcmp(t->backend, "auto") || !strcmp(t->backend, "i2c");
	int want_eth = !t->backend || !strcmp(t->backend, "auto") || !strcmp(t->backend, "ethtool");
	if (t->backend && !want_i2c && !want_eth)
		die("unknown backend '%s' (auto, i2c, ethtool)", t->backend);

	if (t->image) {
		snprintf(d->imgdir, sizeof(d->imgdir), "%s", t->image);
		mkdir_p(d->imgdir);
		d->bk = BK_IMAGE;
		return;
	}
	if (t->bus) {
		const char *s = t->bus;
		if (!strncmp(s, "/dev/i2c-", 9))
			s += 9;
		if (open_i2c(d, (int)parse_num(s, "bus", 0, 4095)))
			die("cannot open /dev/i2c-%s: %s (modprobe i2c-dev? root?)", s, strerror(errno));
		return;
	}
	if (t->iface) {
		char cage[256];
		int bus = -1;
		if (want_i2c && iface_cage(t->iface, cage, sizeof(cage)) == 0)
			bus = cage_bus(cage);
		if (bus >= 0 && open_i2c(d, bus) == 0) {
			vlog("%s -> cage %s -> i2c-%d", t->iface, cage, bus);
			return;
		}
		if (want_eth && open_ethtool(d, t->iface) == 0) {
			if (want_i2c)
				warnx("%s: no i2c-dev path to the cage found, ethtool fallback is read-only", t->iface);
			return;
		}
		die("%s: no SFP access (no DT sfp cage with i2c-dev and no ethtool module EEPROM)", t->iface);
	}
	die("no target: use -i IFACE, -b BUS or --image DIR (see 'sfprog list')");
}

static void close_target(struct dev *d)
{
	if (d->bk == BK_I2C)
		close(d->fd);
	if (d->bk == BK_ETHTOOL)
		close(d->sock);
}

/* ---------------------------------------------------------- SFF-8472 */

struct field {
	int off, len;
	const char *name;
};

static const struct field a0_fields[] = {
	{ 0, 1, "identifier" }, { 1, 1, "ext identifier" }, { 2, 1, "connector" },
	{ 3, 8, "transceiver codes" }, { 11, 1, "encoding" }, { 12, 1, "BR nominal" },
	{ 13, 1, "rate identifier" }, { 14, 1, "length SMF km" }, { 15, 1, "length SMF 100m" },
	{ 16, 1, "length OM2" }, { 17, 1, "length OM1" }, { 18, 1, "length OM4/copper" },
	{ 19, 1, "length OM3" }, { 20, 16, "vendor name" }, { 36, 1, "ext compliance" },
	{ 37, 3, "vendor OUI" }, { 40, 16, "vendor PN" }, { 56, 4, "vendor rev" },
	{ 60, 2, "wavelength" }, { 62, 1, "FC speed 2" }, { 63, 1, "CC_BASE" },
	{ 64, 2, "options" }, { 66, 1, "BR max" }, { 67, 1, "BR min" },
	{ 68, 16, "vendor SN" }, { 84, 8, "date code" }, { 92, 1, "diag monitoring type" },
	{ 93, 1, "enhanced options" }, { 94, 1, "SFF-8472 compliance" }, { 95, 1, "CC_EXT" },
	{ 96, 32, "vendor specific" }, { 128, 128, "reserved / vendor" }, { 0, 0, NULL }
};

static const struct field a2_fields[] = {
	{ 0, 40, "alarm/warning thresholds" }, { 40, 16, "optional thresholds" },
	{ 56, 36, "external calibration" }, { 92, 3, "reserved" }, { 95, 1, "CC_DMI" },
	{ 96, 10, "A/D values" }, { 106, 4, "optional A/D" }, { 110, 1, "status/control" },
	{ 111, 1, "reserved" }, { 112, 2, "alarm flags" }, { 114, 2, "input eq / output emphasis" },
	{ 116, 2, "warning flags" }, { 118, 2, "ext status/control" }, { 120, 3, "vendor specific" },
	{ 123, 4, "password entry" }, { 127, 1, "page select" }, { 128, 120, "user EEPROM" },
	{ 248, 8, "vendor control" }, { 0, 0, NULL }
};

static const char *field_name(int addr, int off)
{
	const struct field *f = addr == A2 ? a2_fields : a0_fields;
	for (; f->name; f++)
		if (off >= f->off && off < f->off + f->len)
			return f->name;
	return "?";
}

static uint8_t sum8(const uint8_t *b, int from, int to /* inclusive */)
{
	unsigned s = 0;
	for (int i = from; i <= to; i++)
		s += b[i];
	return (uint8_t)s;
}

static int is_sfp(const uint8_t *a0)
{
	return a0[0] == 0x03 || a0[0] == 0x02 || a0[0] == 0x0b;
}

static void fix_checksums(uint8_t *a0)
{
	a0[63] = sum8(a0, 0, 62);
	a0[95] = sum8(a0, 64, 94);
}

static void str_field(const uint8_t *b, int off, int len, char *out)
{
	int i;
	for (i = 0; i < len; i++)
		out[i] = isprint(b[off + i]) ? (char)b[off + i] : '.';
	while (i > 0 && out[i - 1] == ' ')
		i--;
	out[i] = 0;
}

static void set_str_field(uint8_t *b, int off, int len, const char *s, const char *what)
{
	size_t n = strlen(s);
	if (n > (size_t)len)
		die("%s '%s' longer than %d characters", what, s, len);
	for (size_t i = 0; i < n; i++)
		if (!isprint((unsigned char)s[i]))
			die("%s contains non-printable characters", what);
	memset(b + off, ' ', len);
	memcpy(b + off, s, n);
}

static const char *ident_name(uint8_t v)
{
	switch (v) {
	case 0x00: return "unknown";
	case 0x01: return "GBIC";
	case 0x02: return "soldered module";
	case 0x03: return "SFP/SFP+/SFP28";
	case 0x0b: return "DWDM-SFP/SFP+";
	case 0x0c: return "QSFP";
	case 0x0d: return "QSFP+";
	case 0x11: return "QSFP28";
	case 0x18: return "QSFP-DD";
	default: return "other";
	}
}

static const char *conn_name(uint8_t v)
{
	switch (v) {
	case 0x01: return "SC";
	case 0x07: return "LC";
	case 0x0b: return "optical pigtail";
	case 0x0c: return "MPO 1x12";
	case 0x21: return "copper pigtail";
	case 0x22: return "RJ45";
	case 0x23: return "no separable connector";
	default: return "other";
	}
}

static const char *enc_name(uint8_t v)
{
	static const char *n[] = { "unspecified", "8B/10B", "4B/5B", "NRZ", "Manchester",
				   "SONET scrambled", "64B/66B", "256B/257B", "PAM4" };
	return v < sizeof(n) / sizeof(n[0]) ? n[v] : "other";
}

static void print_compliance(FILE *o, const uint8_t *a)
{
	static const struct { int byte, bit; const char *name; } c[] = {
		{ 3, 7, "10GBASE-ER" }, { 3, 6, "10GBASE-LRM" }, { 3, 5, "10GBASE-LR" },
		{ 3, 4, "10GBASE-SR" }, { 6, 7, "BASE-PX" }, { 6, 6, "BASE-BX10" },
		{ 6, 5, "100BASE-FX" }, { 6, 4, "100BASE-LX/LX10" }, { 6, 3, "1000BASE-T" },
		{ 6, 2, "1000BASE-CX" }, { 6, 1, "1000BASE-LX" }, { 6, 0, "1000BASE-SX" },
		{ 8, 3, "active cable" }, { 8, 2, "passive cable" },
	};
	int any = 0;
	fprintf(o, "  compliance    :");
	for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++)
		if (a[c[i].byte] & (1 << c[i].bit)) {
			fprintf(o, " %s", c[i].name);
			any = 1;
		}
	if (a[36])
		fprintf(o, " ext:0x%02x", a[36]);
	if (!any && !a[36])
		fprintf(o, " none declared");
	fprintf(o, "  [");
	for (int i = 3; i <= 10; i++)
		fprintf(o, "%02x%s", a[i], i < 10 ? " " : "]\n");
}

static uint16_t be16(const uint8_t *b) { return (uint16_t)(b[0] << 8 | b[1]); }

static float befloat(const uint8_t *b)
{
	uint32_t u = (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
	float f;
	memcpy(&f, &u, 4);
	return f;
}

static void mw_dbm(FILE *o, double mw)
{
	if (mw > 0)
		fprintf(o, "%.4f mW / %.2f dBm", mw, 10 * log10(mw));
	else
		fprintf(o, "%.4f mW / -inf dBm", mw);
}

static void print_ddm(FILE *o, const uint8_t *a0, const uint8_t *a2)
{
	double t, v, bias, tx, rx;
	int ext = a0[92] & 0x10;
	t = (int16_t)be16(a2 + 96) / 256.0;
	v = be16(a2 + 98);
	bias = be16(a2 + 100);
	tx = be16(a2 + 102);
	rx = be16(a2 + 104);
	if (ext) {
		/* SFF-8472 external calibration: slope u8.8, offset s16, Rx 4th order float poly */
		double r = rx;
		rx = befloat(a2 + 72) + befloat(a2 + 68) * r + befloat(a2 + 64) * r * r +
		     befloat(a2 + 60) * r * r * r + befloat(a2 + 56) * r * r * r * r;
		bias = be16(a2 + 76) / 256.0 * bias + (int16_t)be16(a2 + 78);
		tx = be16(a2 + 80) / 256.0 * tx + (int16_t)be16(a2 + 82);
		t = (be16(a2 + 84) / 256.0 * (int16_t)be16(a2 + 96) + (int16_t)be16(a2 + 86)) / 256.0;
		v = be16(a2 + 88) / 256.0 * v + (int16_t)be16(a2 + 90);
	}
	fprintf(o, "Diagnostics (%s calibration)\n", ext ? "external" : "internal");
	fprintf(o, "  temperature   : %.2f C\n", t);
	fprintf(o, "  supply        : %.4f V\n", v / 10000.0);
	fprintf(o, "  tx bias       : %.3f mA\n", bias * 0.002);
	fprintf(o, "  tx power      : "); mw_dbm(o, tx / 10000.0); fputc('\n', o);
	fprintf(o, "  rx power      : "); mw_dbm(o, rx / 10000.0); fputc('\n', o);
	fprintf(o, "  status (110)  : 0x%02x%s%s%s\n", a2[110],
		a2[110] & 0x80 ? " TX_DISABLE" : "", a2[110] & 0x04 ? " TX_FAULT" : "",
		a2[110] & 0x02 ? " RX_LOS" : "");
}

static void hexrow(FILE *o, const uint8_t *b, int off, int len)
{
	for (int i = 0; i < len; i += 16) {
		fprintf(o, "    %02x:", off + i);
		for (int j = 0; j < 16 && i + j < len; j++)
			fprintf(o, " %02x", b[off + i + j]);
		fprintf(o, "  |");
		for (int j = 0; j < 16 && i + j < len; j++)
			fputc(isprint(b[off + i + j]) ? b[off + i + j] : '.', o);
		fprintf(o, "|\n");
	}
}

static void print_info(FILE *o, const uint8_t *a0, const uint8_t *a2)
{
	char s[20];
	uint8_t cb = sum8(a0, 0, 62), ce = sum8(a0, 64, 94);
	unsigned br = a0[12] == 0xff ? a0[66] * 250u : a0[12] * 100u;

	fprintf(o, "Identity (A0h)\n");
	fprintf(o, "  identifier    : 0x%02x %s\n", a0[0], ident_name(a0[0]));
	fprintf(o, "  connector     : 0x%02x %s\n", a0[2], conn_name(a0[2]));
	print_compliance(o, a0);
	fprintf(o, "  encoding      : %s, BR nominal %u MBd\n", enc_name(a0[11]), br);
	fprintf(o, "  length        : SMF %u km / %u m, OM2 %u m, OM1 %u m, OM3 %u m, OM4/Cu %u\n",
		a0[14], a0[15] * 100, a0[16] * 10, a0[17] * 10, a0[19] * 10, a0[18]);
	if (a0[8] & 0x0c)
		fprintf(o, "  cable spec    : 0x%02x 0x%02x\n", a0[60], a0[61]);
	else
		fprintf(o, "  wavelength    : %u nm\n", be16(a0 + 60));
	str_field(a0, 20, 16, s); fprintf(o, "  vendor        : %s\n", s);
	fprintf(o, "  vendor OUI    : %02x:%02x:%02x\n", a0[37], a0[38], a0[39]);
	str_field(a0, 40, 16, s); fprintf(o, "  part number   : %s\n", s);
	str_field(a0, 56, 4, s);  fprintf(o, "  revision      : %s\n", s);
	str_field(a0, 68, 16, s); fprintf(o, "  serial        : %s\n", s);
	str_field(a0, 84, 8, s);  fprintf(o, "  date code     : %s\n", s);
	fprintf(o, "  options       : 0x%02x%02x  diag 0x%02x  enhanced 0x%02x  SFF-8472 rev code 0x%02x\n",
		a0[64], a0[65], a0[92], a0[93], a0[94]);
	if (a0[92] & 0x04)
		fprintf(o, "  note          : diag needs I2C address change (A2h not at 0x51)\n");
	fprintf(o, "  CC_BASE       : 0x%02x %s", a0[63], cb == a0[63] ? "ok" : "BAD");
	if (cb != a0[63]) fprintf(o, " (expected 0x%02x)", cb);
	fprintf(o, "\n  CC_EXT        : 0x%02x %s", a0[95], ce == a0[95] ? "ok" : "BAD");
	if (ce != a0[95]) fprintf(o, " (expected 0x%02x)", ce);
	fprintf(o, "\n  vendor bytes 96-127 (OEM coding area):\n");
	hexrow(o, a0, 96, 32);
	if (a2 && (a0[92] & 0x40))
		print_ddm(o, a0, a2);
}

/* ------------------------------------------------------------ reading */

/* returns 1 if A2 present */
static int read_module(struct dev *d, uint8_t *a0, uint8_t *a2)
{
	if (dev_read(d, A0, 0, a0, EE_SIZE) < 0)
		die("no module answering at A0h (%s)", strerror(errno));
	if (!is_sfp(a0))
		warnx("identifier 0x%02x (%s) is not SFP; SFF-8472 decode may be wrong", a0[0], ident_name(a0[0]));
	if (!(a0[92] & 0x40))
		return 0;
	if (dev_read(d, A2, 0, a2, EE_SIZE) < 0) {
		warnx("A2h (diagnostics) not readable: %s", strerror(errno));
		return 0;
	}
	return 1;
}

/* ----------------------------------------------------------- commands */

static int cmd_list(int scan)
{
	DIR *dir = opendir("/sys/bus/platform/devices");
	struct dirent *e;
	int n = 0;
	if (dir) {
		while ((e = readdir(dir))) {
			char ifn[IFNAMSIZ], dev[32], vn[20] = "", pn[20] = "";
			struct dev d = { .chunk = 8, .delay_ms = 10 };
			uint8_t a0[96];
			int bus;
			if (e->d_name[0] == '.' || !is_sfp_cage(e->d_name))
				continue;
			bus = cage_bus(e->d_name);
			cage_iface(e->d_name, ifn, sizeof(ifn));
			if (bus >= 0)
				snprintf(dev, sizeof(dev), "/dev/i2c-%d", bus);
			else
				snprintf(dev, sizeof(dev), "-");
			if (bus >= 0 && open_i2c(&d, bus) == 0) {
				if (i2c_read(&d, A0, 0, a0, sizeof(a0)) == 0) {
					str_field(a0, 20, 16, vn);
					str_field(a0, 40, 16, pn);
				} else
					snprintf(vn, sizeof(vn), "(empty)");
				close(d.fd);
			}
			if (!n++)
				printf("%-16s %-8s %-12s %s\n", "CAGE", "IFACE", "I2C", "MODULE");
			printf("%-16s %-8s %-12s %s %s\n", e->d_name, ifn[0] ? ifn : "-", dev, vn, pn);
		}
		closedir(dir);
	}
	if (!n)
		printf("no device-tree SFP cages found\n");

	/* NICs that expose a module EEPROM through ethtool (Intel, Mellanox, ...) */
	dir = opendir("/sys/class/net");
	if (dir) {
		int m = 0;
		while ((e = readdir(dir))) {
			struct dev d = { 0 };
			uint8_t a0[96];
			char vn[20], pn[20];
			if (e->d_name[0] == '.')
				continue;
			if (open_ethtool(&d, e->d_name))
				continue;
			if (eth_read(&d, A0, 0, a0, sizeof(a0)) == 0) {
				str_field(a0, 20, 16, vn);
				str_field(a0, 40, 16, pn);
				if (!m++)
					printf("\nethtool module EEPROM (read-only):\n");
				printf("  %-12s %s %s\n", e->d_name, vn, pn);
			}
			close(d.sock);
		}
		closedir(dir);
	}

	if (scan) {
		/* opt-in: one-byte read at 0x50 on every adapter. Harmless for EEPROMs, but it is
		 * still bus traffic to unknown devices, hence not the default. */
		printf("\nscanning /dev/i2c-* for an SFP at 0x50:\n");
		for (int b = 0; b < 256; b++) {
			struct dev d = { .chunk = 8, .delay_ms = 10 };
			uint8_t a0[56];
			char vn[20], pn[20];
			char p[32];
			snprintf(p, sizeof(p), "/dev/i2c-%d", b);
			if (!file_exists(p) || open_i2c(&d, b))
				continue;
			if (i2c_read(&d, A0, 0, a0, sizeof(a0)) == 0 && is_sfp(a0)) {
				str_field(a0, 20, 16, vn);
				str_field(a0, 40, 16, pn);
				printf("  i2c-%-3d %s %s\n", b, vn, pn);
			}
			close(d.fd);
		}
	}
	return 0;
}

static void safe_name(const char *in, char *out, size_t len)
{
	size_t j = 0;
	for (size_t i = 0; in[i] && j + 1 < len; i++) {
		unsigned char c = (unsigned char)in[i];
		out[j++] = (isalnum(c) || c == '.' || c == '-' || c == '_') ? (char)c : '_';
	}
	while (j > 0 && out[j - 1] == '_')
		j--;
	out[j] = 0;
	if (!j)
		snprintf(out, len, "unknown");
}

static int cmd_info(struct dev *d, const char *file, const char *file2)
{
	uint8_t a0[EE_SIZE], a2[EE_SIZE];
	int has_a2 = 0;
	memset(a0, 0, sizeof(a0));
	if (file) {
		int n = read_file(file, a0, EE_SIZE);
		if (n < 128)
			die("%s: %d bytes, need at least 128", file, n);
		if (file2) {
			memset(a2, 0, sizeof(a2));
			has_a2 = read_file(file2, a2, EE_SIZE) >= 120;
		}
	} else
		has_a2 = read_module(d, a0, a2);
	print_info(stdout, a0, has_a2 ? a2 : NULL);
	return 0;
}

static int cmd_dump(struct dev *d, const char *outdir, const char *store, int force)
{
	uint8_t a0[EE_SIZE], a2[EE_SIZE];
	char dir[PATH_MAX], p[PATH_MAX + 32], vn[20], pn[20], sn[20], s[20];
	int has_a2 = read_module(d, a0, a2);
	time_t now = time(NULL);
	char ts[32];
	FILE *f;

	str_field(a0, 20, 16, s); safe_name(s, vn, sizeof(vn));
	str_field(a0, 40, 16, s); safe_name(s, pn, sizeof(pn));
	str_field(a0, 68, 16, s); safe_name(s, sn, sizeof(sn));
	if (outdir)
		snprintf(dir, sizeof(dir), "%s", outdir);
	else
		snprintf(dir, sizeof(dir), "%s/%s/%s/%s", store ? store : ".", vn, pn, sn);
	snprintf(p, sizeof(p), "%s/a0.bin", dir);
	if (file_exists(p) && !force)
		die("%s already exists (use --force to overwrite)", p);
	mkdir_p(dir);
	write_file(p, a0, EE_SIZE);
	if (has_a2) {
		snprintf(p, sizeof(p), "%s/a2.bin", dir);
		write_file(p, a2, EE_SIZE);
	}
	snprintf(p, sizeof(p), "%s/info.txt", dir);
	if (!(f = fopen(p, "w")))
		die("cannot write %s", p);
	strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
	fprintf(f, "# sfprog %s dump, %s, source %s\n", SFPROG_VERSION, ts,
		d->bk == BK_I2C ? "i2c" : d->bk == BK_ETHTOOL ? "ethtool" : "image");
	print_info(f, a0, has_a2 ? a2 : NULL);
	fclose(f);
	printf("saved %s/{a0.bin%s,info.txt}\n", dir, has_a2 ? ",a2.bin" : "");
	return 0;
}

static int cmd_read(struct dev *d, int addr, int off, int len, const char *out)
{
	uint8_t buf[EE_SIZE];
	if (dev_read(d, addr, off, buf + off, len) < 0)
		die("read failed: %s", strerror(errno));
	if (out && strcmp(out, "-"))
		write_file(out, buf + off, len);
	else if (out)
		fwrite(buf + off, 1, len, stdout);
	else
		hexrow(stdout, buf, off, len);
	return 0;
}

static int confirm(const char *what)
{
	char line[16];
	FILE *tty;
	if (assume_yes)
		return 1;
	tty = fopen("/dev/tty", "r");
	if (!tty)
		die("not a terminal; pass --yes to %s", what);
	fprintf(stderr, "Type 'yes' to %s: ", what);
	if (!fgets(line, sizeof(line), tty))
		line[0] = 0;
	fclose(tty);
	return !strcmp(line, "yes\n");
}

static void parse_hex_bytes(const char *s, uint8_t *out, int n, const char *what)
{
	const char *p = s;
	if (!strncmp(p, "0x", 2) || !strncmp(p, "0X", 2))
		p += 2;
	if ((int)strlen(p) != 2 * n)
		die("%s must be %d hex bytes (e.g. 0x%0*x)", what, n, 2 * n, 0);
	for (int i = 0; i < n; i++) {
		unsigned v;
		if (sscanf(p + 2 * i, "%2x", &v) != 1)
			die("bad hex in %s", what);
		out[i] = (uint8_t)v;
	}
}

static int do_password(struct dev *d, const char *pw)
{
	uint8_t b[4];
	parse_hex_bytes(pw, b, 4, "password");
	vlog("sending password to A2h 123-126");
	if (dev_write(d, A2, 123, b, 4) < 0)
		die("password write failed: %s", strerror(errno));
	return 0;
}

struct wropts {
	int addr, off, len, table;
	const char *password;
	int dry_run, backup;
	const char *backup_dir;
};

static int cmd_write(struct dev *d, const char *file, struct wropts *w)
{
	uint8_t want[EE_SIZE], cur[EE_SIZE], after[EE_SIZE];
	int n, changes = 0, fail = 0, first = -1;
	const char *page = w->addr == A2 ? "A2h" : "A0h";

	if (d->bk == BK_ETHTOOL)
		die("ethtool backend is read-only; writing needs an i2c-dev bus (-b) or a DT cage (-i)");
	memset(want, 0, sizeof(want));
	n = read_file(file, want, EE_SIZE);
	if (w->len < 0)
		/* A0: whole page - OEM coding can live above 127 (HP ProCurve digest at 128-143).
		 * A2: thresholds/calibration only (0-119); user EEPROM via -s 128 -n 120 */
		w->len = (w->addr == A0 ? EE_SIZE : 120) - w->off;
	if (w->off + w->len > EE_SIZE)
		die("range %d+%d past end of EEPROM", w->off, w->len);
	if (n < w->off + w->len)
		die("%s holds %d bytes, range needs %d", file, n, w->off + w->len);
	if (w->addr == A0 && w->off == 0 && w->len >= 96 &&
	    (sum8(want, 0, 62) != want[63] || sum8(want, 64, 94) != want[95]))
		warnx("%s has bad checksums (fix with: sfprog checksum --fix %s)", file, file);
	if (w->addr == A2 && w->off <= 127 && w->off + w->len > 123)
		warnx("range includes A2h 123-127 (password/page select)");

	if (w->password)
		do_password(d, w->password);
	if (w->table >= 0) {
		uint8_t t = (uint8_t)w->table;
		if (dev_write(d, A2, 127, &t, 1) < 0)
			die("page select failed: %s", strerror(errno));
	}
	if (dev_read(d, w->addr, 0, cur, EE_SIZE) < 0)
		die("cannot read current %s: %s", page, strerror(errno));

	if (w->backup) {
		char vn[20], sn[20], s[20], p[PATH_MAX];
		uint8_t a0[EE_SIZE];
		char ts[32];
		time_t now = time(NULL);
		if (w->addr == A0)
			memcpy(a0, cur, EE_SIZE);
		else if (dev_read(d, A0, 0, a0, EE_SIZE) < 0)
			memset(a0, 0, EE_SIZE);
		str_field(a0, 20, 16, s); safe_name(s, vn, sizeof(vn));
		str_field(a0, 68, 16, s); safe_name(s, sn, sizeof(sn));
		strftime(ts, sizeof(ts), "%Y%m%d-%H%M%S", localtime(&now));
		mkdir_p(w->backup_dir);
		snprintf(p, sizeof(p), "%s/%s_%s_%s_%s.bin", w->backup_dir, ts, vn, sn,
			 w->addr == A2 ? "a2" : "a0");
		write_file(p, cur, EE_SIZE);
		printf("backup: %s\n", p);
	}

	printf("%s changes, bytes %d-%d:\n", page, w->off, w->off + w->len - 1);
	for (int i = w->off; i < w->off + w->len; i++)
		if (cur[i] != want[i]) {
			printf("  %3d (0x%02x) %-24s %02x -> %02x  %c -> %c\n", i, i, field_name(w->addr, i),
			       cur[i], want[i], isprint(cur[i]) ? cur[i] : '.', isprint(want[i]) ? want[i] : '.');
			changes++;
		}
	if (!changes) {
		printf("  none, module already matches\n");
		return 0;
	}
	printf("%d byte(s) differ.\n", changes);
	if (w->dry_run) {
		printf("dry run, nothing written\n");
		return 0;
	}
	if (!confirm("write these bytes"))
		die("aborted");

	/* write runs of changed bytes, split at page (chunk) boundaries */
	for (int i = w->off; i < w->off + w->len;) {
		int end, cs = d->chunk;
		if (cur[i] == want[i]) {
			i++;
			continue;
		}
		end = i;
		while (end < w->off + w->len && (end - i) < cs && (end == i || (end % cs) != 0))
			end++;
		/* trim unchanged tail */
		while (end > i + 1 && cur[end - 1] == want[end - 1])
			end--;
		if (first < 0)
			first = i;
		vlog("write %s %d..%d", page, i, end - 1);
		if (dev_write(d, w->addr, i, want + i, end - i) < 0) {
			warnx("write at %d failed: %s", i, strerror(errno));
			fail = 1;
			break;
		}
		i = end;
	}

	if (dev_read(d, w->addr, 0, after, EE_SIZE) < 0)
		die("verify read failed: %s", strerror(errno));
	n = 0;
	for (int i = w->off; i < w->off + w->len; i++)
		if (after[i] != want[i]) {
			if (!n++)
				printf("verify mismatches:\n");
			if (n <= 16)
				printf("  %3d (0x%02x) %-24s want %02x got %02x%s\n", i, i, field_name(w->addr, i),
				       want[i], after[i], after[i] == cur[i] ? " (unchanged)" : "");
		}
	if (n) {
		int untouched = 1;
		for (int i = w->off; i < w->off + w->len; i++)
			if (after[i] != cur[i])
				untouched = 0;
		printf("%d byte(s) did not verify.%s\n", n,
		       untouched ? " Nothing changed: the module is write-protected (try --password)." : "");
		return EXIT_VERIFY;
	}
	if (fail)
		return EXIT_FAILURE;
	printf("written and verified %d byte(s).%s\n", changes,
	       d->bk == BK_I2C ? " Re-seat the module so the kernel/switch re-reads it." : "");
	return 0;
}

static int cmd_checksum(const char *file, int fix)
{
	uint8_t a0[EE_SIZE];
	int n = read_file(file, a0, EE_SIZE), bad;
	uint8_t cb, ce;
	if (n < 96)
		die("%s: %d bytes, need at least 96", file, n);
	cb = sum8(a0, 0, 62);
	ce = sum8(a0, 64, 94);
	bad = (cb != a0[63]) + (ce != a0[95]);
	printf("CC_BASE 0x%02x %s (calc 0x%02x)\nCC_EXT  0x%02x %s (calc 0x%02x)\n",
	       a0[63], cb == a0[63] ? "ok " : "BAD", cb, a0[95], ce == a0[95] ? "ok " : "BAD", ce);
	if (fix && bad) {
		fix_checksums(a0);
		write_file(file, a0, n);
		printf("fixed %s\n", file);
		return 0;
	}
	return bad ? 1 : 0;
}

static int cmd_diff(const char *fa, const char *fb, int addr)
{
	uint8_t a[EE_SIZE], b[EE_SIZE];
	int na, nb, n, d = 0;
	memset(a, 0, sizeof(a));
	memset(b, 0, sizeof(b));
	na = read_file(fa, a, EE_SIZE);
	nb = read_file(fb, b, EE_SIZE);
	n = na < nb ? na : nb;
	if (na != nb)
		warnx("sizes differ (%d vs %d), comparing %d bytes", na, nb, n);
	for (int i = 0; i < n; i++)
		if (a[i] != b[i]) {
			if (!d++)
				printf("%-11s %-24s %-5s %-5s\n", "offset", "field", "A", "B");
			printf("%3d (0x%02x)  %-24s %02x %c  %02x %c\n", i, i, field_name(addr, i), a[i],
			       isprint(a[i]) ? a[i] : '.', b[i], isprint(b[i]) ? b[i] : '.');
		}
	printf("%d byte(s) differ\n", d);
	return d ? 1 : 0;
}

struct edits {
	const char *vendor, *pn, *rev, *sn, *date, *oui;
	int nofix;
};

static int cmd_edit(const char *in, const char *out, const struct edits *e)
{
	uint8_t a0[EE_SIZE];
	int n;
	memset(a0, 0, sizeof(a0));
	n = read_file(in, a0, EE_SIZE);
	if (n < 128)
		die("%s: %d bytes, need at least 128", in, n);
	if (e->vendor) set_str_field(a0, 20, 16, e->vendor, "vendor");
	if (e->pn)     set_str_field(a0, 40, 16, e->pn, "part number");
	if (e->rev)    set_str_field(a0, 56, 4, e->rev, "revision");
	if (e->sn)     set_str_field(a0, 68, 16, e->sn, "serial");
	if (e->date)   set_str_field(a0, 84, 8, e->date, "date code");
	if (e->oui) {
		unsigned x[3];
		if (sscanf(e->oui, "%2x:%2x:%2x", &x[0], &x[1], &x[2]) != 3)
			die("OUI must look like 00:1b:21");
		for (int i = 0; i < 3; i++)
			a0[37 + i] = (uint8_t)x[i];
	}
	if (!e->nofix)
		fix_checksums(a0);
	write_file(out ? out : in, a0, n);
	printf("wrote %s%s\n", out ? out : in, e->nofix ? "" : " (checksums updated)");
	return 0;
}

/* ---------------------------------------------------------------- CLI */

static void usage(FILE *o)
{
	fprintf(o,
"sfprog %s - read, decode, back up and program SFP/SFP+ EEPROMs (SFF-8472)\n"
"\n"
"Usage: sfprog [target] <command> [options]\n"
"\n"
"Target (for commands that talk to a module):\n"
"  -i, --iface IFACE     network interface; resolves its SFP cage to the i2c bus via the\n"
"                        device tree, else falls back to ethtool (read-only)\n"
"  -b, --bus N|DEV       i2c bus number or /dev/i2c-N (e.g. a USB-I2C adapter)\n"
"      --backend B       auto (default), i2c or ethtool\n"
"      --image DIR       use DIR/a0.bin + DIR/a2.bin as a simulated module (testing)\n"
"  -v, --verbose         -y, --yes (no confirmation)   -h, --help   -V, --version\n"
"\n"
"Commands:\n"
"  list [--scan]                  SFP cages, their interface/bus and module; --scan probes\n"
"                                 every /dev/i2c-* for an EEPROM at 0x50\n"
"  info [A0FILE [A2FILE]]         decode identity, checksums and diagnostics\n"
"  dump [DIR] [--store ROOT] [--force]\n"
"                                 save a0.bin, a2.bin, info.txt to DIR or to\n"
"                                 ROOT/<vendor>/<pn>/<serial>/ (default ROOT=.)\n"
"  read [--a2] [-s OFF] [-n LEN] [-o FILE|-]\n"
"                                 raw read; hexdump to stdout unless -o\n"
"  write FILE [--a2] [-s OFF] [-n LEN] [--password HEX] [--table N]\n"
"             [--chunk N] [--delay MS] [--dry-run] [--no-backup] [--backup-dir DIR]\n"
"                                 program bytes from FILE (an image at offset 0).\n"
"                                 Default range A0h 0-255, A2h 0-119. Only differing bytes\n"
"                                 are written; current contents are backed up first,\n"
"                                 result is verified. Exit 3 = did not verify.\n"
"  unlock --password HEX          send a 4-byte SFF-8472 password (A2h 123-126)\n"
"  edit IN [-o OUT] [--vendor S] [--pn S] [--rev S] [--sn S] [--date YYMMDDLL]\n"
"       [--oui XX:XX:XX] [--no-fix]   edit an A0h image file, recompute checksums\n"
"  checksum FILE [--fix]          verify (or fix) CC_BASE/CC_EXT of an A0h image\n"
"  diff A B [--a2]                byte diff of two images with field names\n"
"\n"
"Examples:\n"
"  sfprog list\n"
"  sfprog -i eth1 info\n"
"  sfprog -i eth1 dump --store eeproms\n"
"  sfprog edit eeproms/HP/J9150A/XYZ/a0.bin -o clone.bin --sn MY123\n"
"  sfprog -b 4 write clone.bin --dry-run\n"
"  sfprog -b 4 write clone.bin\n",
	SFPROG_VERSION);
}

enum {
	O_BACKEND = 256, O_IMAGE, O_SCAN, O_STORE, O_FORCE, O_A2, O_PASSWORD, O_TABLE, O_CHUNK,
	O_DELAY, O_DRY, O_NOBACKUP, O_BACKUPDIR, O_VENDOR, O_PN, O_REV, O_SN, O_DATE, O_OUI,
	O_NOFIX, O_FIX
};

int main(int argc, char **argv)
{
	static const struct option lo[] = {
		{ "iface", 1, 0, 'i' }, { "bus", 1, 0, 'b' }, { "backend", 1, 0, O_BACKEND },
		{ "image", 1, 0, O_IMAGE }, { "verbose", 0, 0, 'v' }, { "yes", 0, 0, 'y' },
		{ "help", 0, 0, 'h' }, { "version", 0, 0, 'V' }, { "scan", 0, 0, O_SCAN },
		{ "store", 1, 0, O_STORE }, { "force", 0, 0, O_FORCE }, { "a2", 0, 0, O_A2 },
		{ "offset", 1, 0, 's' }, { "length", 1, 0, 'n' }, { "output", 1, 0, 'o' },
		{ "password", 1, 0, O_PASSWORD }, { "table", 1, 0, O_TABLE }, { "chunk", 1, 0, O_CHUNK },
		{ "delay", 1, 0, O_DELAY }, { "dry-run", 0, 0, O_DRY }, { "no-backup", 0, 0, O_NOBACKUP },
		{ "backup-dir", 1, 0, O_BACKUPDIR }, { "vendor", 1, 0, O_VENDOR }, { "pn", 1, 0, O_PN },
		{ "rev", 1, 0, O_REV }, { "sn", 1, 0, O_SN }, { "date", 1, 0, O_DATE },
		{ "oui", 1, 0, O_OUI }, { "no-fix", 0, 0, O_NOFIX }, { "fix", 0, 0, O_FIX },
		{ 0, 0, 0, 0 }
	};
	struct target t = { 0 };
	struct wropts w = { .addr = A0, .off = 0, .len = -1, .table = -1, .backup = 1,
			    .backup_dir = "sfprog-backup" };
	struct edits ed = { 0 };
	struct dev d = { .bk = BK_NONE, .chunk = 8, .delay_ms = 10 };
	const char *out = NULL, *store = NULL, *cmd;
	int scan = 0, force = 0, fix = 0, c, rc = 0;
	char *pos[4];
	int npos = 0;

	/* options may appear anywhere; non-options collected in order */
	while (optind < argc) {
		c = getopt_long(argc, argv, "-i:b:vyhVs:n:o:", lo, NULL);
		if (c == -1)
			break;
		switch (c) {
		case 1:
			if (npos >= 4)
				die("too many arguments");
			pos[npos++] = optarg;
			break;
		case 'i': t.iface = optarg; break;
		case 'b': t.bus = optarg; break;
		case O_BACKEND: t.backend = optarg; break;
		case O_IMAGE: t.image = optarg; break;
		case 'v': verbose++; break;
		case 'y': assume_yes = 1; break;
		case 'h': usage(stdout); return 0;
		case 'V': printf("sfprog %s\n", SFPROG_VERSION); return 0;
		case O_SCAN: scan = 1; break;
		case O_STORE: store = optarg; break;
		case O_FORCE: force = 1; break;
		case O_A2: w.addr = A2; break;
		case 's': w.off = (int)parse_num(optarg, "offset", 0, 255); break;
		case 'n': w.len = (int)parse_num(optarg, "length", 1, 256); break;
		case 'o': out = optarg; break;
		case O_PASSWORD: w.password = optarg; break;
		case O_TABLE: w.table = (int)parse_num(optarg, "table", 0, 255); break;
		case O_CHUNK: d.chunk = (int)parse_num(optarg, "chunk", 1, 64); break;
		case O_DELAY: d.delay_ms = (int)parse_num(optarg, "delay", 0, 1000); break;
		case O_DRY: w.dry_run = 1; break;
		case O_NOBACKUP: w.backup = 0; break;
		case O_BACKUPDIR: w.backup_dir = optarg; break;
		case O_VENDOR: ed.vendor = optarg; break;
		case O_PN: ed.pn = optarg; break;
		case O_REV: ed.rev = optarg; break;
		case O_SN: ed.sn = optarg; break;
		case O_DATE: ed.date = optarg; break;
		case O_OUI: ed.oui = optarg; break;
		case O_NOFIX: ed.nofix = 1; break;
		case O_FIX: fix = 1; break;
		default: usage(stderr); return EXIT_USAGE;
		}
	}
	if (!npos) {
		usage(stderr);
		return EXIT_USAGE;
	}
	cmd = pos[0];

#define NEED(n) do { if (npos != (n) + 1) die("'%s' takes %d argument(s), see --help", cmd, n); } while (0)
	/* offline commands */
	if (!strcmp(cmd, "checksum")) { NEED(1); return cmd_checksum(pos[1], fix); }
	if (!strcmp(cmd, "diff"))     { NEED(2); return cmd_diff(pos[1], pos[2], w.addr); }
	if (!strcmp(cmd, "edit"))     { NEED(1); return cmd_edit(pos[1], out, &ed); }
	if (!strcmp(cmd, "list"))     { NEED(0); return cmd_list(scan); }
	if (!strcmp(cmd, "info") && npos > 1) {
		if (npos > 3) die("'info' takes at most 2 files");
		return cmd_info(NULL, pos[1], npos > 2 ? pos[2] : NULL);
	}

	if (strcmp(cmd, "info") && strcmp(cmd, "dump") && strcmp(cmd, "read") &&
	    strcmp(cmd, "write") && strcmp(cmd, "unlock"))
		die("unknown command '%s' (see --help)", cmd);
	open_target(&d, &t);
	if (!strcmp(cmd, "info")) rc = cmd_info(&d, NULL, NULL);
	else if (!strcmp(cmd, "dump")) {
		if (npos > 2) die("'dump' takes at most 1 argument");
		rc = cmd_dump(&d, npos > 1 ? pos[1] : NULL, store, force);
	} else if (!strcmp(cmd, "read")) {
		NEED(0);
		if (w.len < 0) w.len = EE_SIZE - w.off;
		if (w.off + w.len > EE_SIZE) die("range past end of EEPROM");
		rc = cmd_read(&d, w.addr, w.off, w.len, out);
	} else if (!strcmp(cmd, "write")) {
		NEED(1);
		rc = cmd_write(&d, pos[1], &w);
	} else if (!strcmp(cmd, "unlock")) {
		NEED(0);
		if (!w.password) die("unlock needs --password");
		rc = do_password(&d, w.password);
		printf("password sent\n");
	} else
		die("unknown command '%s' (see --help)", cmd);
	close_target(&d);
	return rc;
}
