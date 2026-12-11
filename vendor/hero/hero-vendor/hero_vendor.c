/*
 * hero-vendor: the HTC vendor files of hero-art ROM 2, made on the phone from the user's own stock files
 * (RELEASE.md). The release ships none of them: the installer copies the raw stock files to the SD card
 * (<dir>/vendor-raw/), and this program, run by init at post-fs-data, checks each one against
 * /system/etc/hero-vendor.sha256, converts it into /data/hero-vendor/ and bind-mounts the result over the
 * placeholder file in /system. A missing or unknown file only turns its feature off (logged to /dev/kmsg and in
 * hero.vendor.<name>); nothing else is affected.
 *
 *   wifi      Fw1251r1c.bin    -> /system/etc/firmware/ti-connectivity/wl1251-fw.bin  (as is)
 *   acoustic  AudioPara4.csv   -> /system/etc/firmware/msm7k_acoustic.bin             (CSV -> SMEM table)
 *   camera    liboemcamera.so  -> /system/lib/liboemcamera.so                         (un-prelinked)
 *   gpu       libGLES_qcom.so  -> /system/lib/herohwc/libGLES_qcom.so                 (composer patches)
 *   video-*   libOmxCore.so, libmm-adspsvc.so, libOmxH264Dec.so, libOmxVidEnc.so -> /system/lib/ (as is)
 *             libOmxMpeg4Dec.so -> /system/lib/libOmxMpeg4Dec.so                     (text relocations allowed)
 *             (the ADSP video decoders and encoder, VIDEO-DEC.md, VIDEO-ENC.md; 1.0-beta5)
 *
 * Host test modes (stage6/tests/vendor/run.sh): hero-vendor --convert acoustic|camera|gpu|textrel IN OUT [POOL SMI],
 * hero-vendor --sha256 FILE. The conversions are byte-identical to stage6/tools/unprelink.py and
 * stage6/hal/hwc-hero/patch-blob.py, and to the table libhtc_acoustic writes into SMEM on stock.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <cutils/properties.h>
#endif

/* ---------- small helpers ---------- */

struct buf { uint8_t *p; size_t n; };

static FILE *klog;
static void logf_(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	printf("hero-vendor: %s\n", line);
	if (klog) { fprintf(klog, "hero-vendor: %s\n", line); fflush(klog); }
}
#define LOG(...) logf_(__VA_ARGS__)

static void setprop(const char *name, const char *val)
{
#ifdef __ANDROID__
	char key[PROP_NAME_MAX];
	snprintf(key, sizeof(key), "hero.vendor.%s", name);
	property_set(key, val);
#else
	(void)name; (void)val;
#endif
}

static int read_file(const char *path, struct buf *b)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	struct stat st;
	if (fd < 0) return -1;
	if (fstat(fd, &st) < 0 || st.st_size <= 0 || st.st_size > 64 << 20) { close(fd); errno = EINVAL; return -1; }
	b->n = st.st_size;
	b->p = malloc(b->n + 1);
	if (!b->p) { close(fd); return -1; }
	size_t got = 0;
	while (got < b->n) {
		ssize_t r = read(fd, b->p + got, b->n - got);
		if (r <= 0) { free(b->p); b->p = NULL; close(fd); errno = r ? errno : EIO; return -1; }
		got += r;
	}
	b->p[b->n] = 0;
	close(fd);
	return 0;
}

static int write_file(const char *path, const uint8_t *p, size_t n, mode_t mode)
{
	char tmp[512];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
	if (fd < 0) return -1;
	size_t done = 0;
	while (done < n) {
		ssize_t w = write(fd, p + done, n - done);
		if (w <= 0) { close(fd); unlink(tmp); return -1; }
		done += w;
	}
	if (fsync(fd) < 0 || close(fd) < 0) { unlink(tmp); return -1; }
	if (chmod(tmp, mode) < 0 || rename(tmp, path) < 0) { unlink(tmp); return -1; }
	return 0;
}

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }

/* ---------- SHA-256 (FIPS 180-4) ---------- */

static const uint32_t K256[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(uint32_t h[8], const uint8_t *blk)
{
	uint32_t w[64], a, b, c, d, e, f, g, k, t1, t2;
	for (int i = 0; i < 16; i++)
		w[i] = (uint32_t)blk[4 * i] << 24 | blk[4 * i + 1] << 16 | blk[4 * i + 2] << 8 | blk[4 * i + 3];
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = h[0]; b = h[1]; c = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; k = h[7];
	for (int i = 0; i < 64; i++) {
		t1 = k + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
		t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
		k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
	}
	h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}

static void sha256_hex(const uint8_t *p, size_t n, char out[65])
{
	uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
	uint8_t tail[128];
	size_t full = n & ~(size_t)63, rest = n - full;
	for (size_t i = 0; i < full; i += 64) sha256_block(h, p + i);
	memset(tail, 0, sizeof(tail));
	memcpy(tail, p + full, rest);
	tail[rest] = 0x80;
	size_t tl = rest < 56 ? 64 : 128;
	uint64_t bits = (uint64_t)n * 8;
	for (int i = 0; i < 8; i++) tail[tl - 1 - i] = bits >> (8 * i);
	for (size_t i = 0; i < tl; i += 64) sha256_block(h, tail + i);
	for (int i = 0; i < 8; i++) sprintf(out + 8 * i, "%08x", h[i]);
	out[64] = 0;
}

/* ---------- acoustic: AudioPara4.csv -> the 64 KiB SMEM table ---------- */
/*
 * Layout of the table libhtc_acoustic builds from the CSV (found by rebuilding a table dumped from a running stock
 * phone through /dev/htc-acoustic from the stock CSV: identical in all 65536 bytes). Each CSV row is
 * "<section><index>,<name>,<hex>,<hex>,..."; row <index> of a section starts at base + index * stride and holds
 * its values in order, as bytes or little-endian 16-bit words. The table ends with the word 0x12345678.
 */
static const struct { char sec; unsigned base, stride, esize, rows; } AC_LAYOUT[] = {
	{ 'A', 0x0000, 0x080, 1, 24 },
	{ 'U', 0x0c00, 0x080, 1, 24 },
	{ 'F', 0x1800, 0x140, 2, 40 },
	{ 'G', 0x4a00, 0x140, 2, 100 },
	{ 'D', 0xc700, 0x014, 2, 24 },
};
#define AC_SIZE 0x10000
#define AC_MAGIC_OFF 0xc8e0

static int conv_acoustic(const struct buf *in, struct buf *out, const char **why)
{
	uint8_t *t = calloc(1, AC_SIZE);
	char *s = (char *)in->p, *line, *save = NULL;
	int rows = 0, header = 0;
	if (!t) { *why = "out of memory"; return -1; }
	for (line = strtok_r(s, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
		if (!strncmp(line, "Header,", 7)) {
			if (strncmp(line + 7, "Hero_", 5)) { *why = "CSV header is not a Hero table"; goto bad; }
			header = 1;
			continue;
		}
		if (!*line) continue;
		int L = -1;
		for (unsigned i = 0; i < sizeof(AC_LAYOUT) / sizeof(AC_LAYOUT[0]); i++)
			if (line[0] == AC_LAYOUT[i].sec) L = i;
		char *end;
		long idx = strtol(line + 1, &end, 10);
		if (L < 0 || end == line + 1 || *end != ',') { *why = "unexpected CSV line"; goto bad; }
		if (idx < 0 || idx >= (long)AC_LAYOUT[L].rows) { *why = "CSV row index out of range"; goto bad; }
		char *f = strchr(end + 1, ',');		/* skip the row name */
		if (!f) { *why = "CSV row without values"; goto bad; }
		unsigned off = AC_LAYOUT[L].base + idx * AC_LAYOUT[L].stride, n = 0, es = AC_LAYOUT[L].esize;
		for (char *v = f + 1;; ) {
			char *e2;
			while (*v == ' ' || *v == '\t') v++;		/* the stock CSV has "1F40 " */
			unsigned long x = strtoul(v, &e2, 16);
			if (e2 == v && *v != ',' && *v) { *why = "CSV value is not hex"; goto bad; }
			while (*e2 == ' ' || *e2 == '\t') e2++;
			if (*e2 && *e2 != ',') { *why = "CSV value is not hex"; goto bad; }
			if (x >> (8 * es)) { *why = "CSV value too large"; goto bad; }
			if ((n + 1) * es > AC_LAYOUT[L].stride) { *why = "CSV row too long"; goto bad; }
			if (es == 1) t[off + n] = x; else wr16(t + off + 2 * n, x);
			n++;
			if (*e2 != ',') break;
			v = e2 + 1;
		}
		rows++;
	}
	if (!header || !rows) { *why = "no Hero CSV header or rows"; goto bad; }
	wr32(t + AC_MAGIC_OFF, 0x12345678);
	out->p = t; out->n = AC_SIZE;
	return 0;
bad:
	free(t);
	return -1;
}

/* ---------- camera: undo apriori prelinking (port of stage6/tools/unprelink.py) ---------- */

#define PT_LOAD 1
#define PT_DYNAMIC 2
#define DT_NULL 0
#define DT_REL 17
#define DT_RELSZ 18
#define DT_TEXTREL 22
#define DT_RELCOUNT 0x6ffffffa
#define R_ARM_RELATIVE 23

static int conv_unprelink(const struct buf *in, struct buf *out, const char **why)
{
	size_t n = in->n;
	uint8_t *d;
	if (n < 0x40 || memcmp(in->p + n - 4, "PRE ", 4)) { *why = "no PRE trailer: not prelinked"; return -1; }
	if (memcmp(in->p, "\x7f" "ELF", 4) || in->p[4] != 1 || in->p[5] != 1) { *why = "not a 32-bit LE ELF"; return -1; }
	d = malloc(n);
	if (!d) { *why = "out of memory"; return -1; }
	memcpy(d, in->p, n);
	uint32_t base = rd32(d + n - 8);
	uint32_t phoff = rd32(d + 0x1c), shoff = rd32(d + 0x20);
	unsigned phentsize = rd16(d + 0x2a), phnum = rd16(d + 0x2c), shentsize = rd16(d + 0x2e);
	unsigned shnum = rd16(d + 0x30), shstrndx = rd16(d + 0x32);
	/* p[]: file offset of the header, then type offset vaddr paddr filesz memsz flags align */
	uint32_t ld[2][9] = { { 0 } }, dyn[9] = { 0 };
	int nl = 0, hasdyn = 0;
	if (phoff + (uint64_t)phnum * phentsize > n || shoff + (uint64_t)shnum * shentsize > n) { *why = "bad headers"; goto bad; }
	for (unsigned i = 0; i < phnum; i++) {
		uint32_t o = phoff + i * phentsize, p[9];
		p[0] = o;
		for (int j = 0; j < 8; j++) p[1 + j] = rd32(d + o + 4 * j);
		if (p[1] == PT_LOAD) { if (nl == 2) { nl = 3; break; } memcpy(ld[nl++], p, sizeof(p)); }
		if (p[1] == PT_DYNAMIC && !hasdyn) { memcpy(dyn, p, sizeof(p)); hasdyn = 1; }
	}
	if (nl != 2 || !hasdyn) { *why = "expected two PT_LOAD segments and PT_DYNAMIC"; goto bad; }
	uint32_t *rx = ld[0][3] <= ld[1][3] ? ld[0] : ld[1], *rw = rx == ld[0] ? ld[1] : ld[0];
	if ((rx[7] & 2) || !(rw[7] & 2)) { *why = "unexpected segment flags"; goto bad; }
	uint32_t image_end = rw[3] + rw[6];
	uint32_t o_rel = 0, v_rel = 0, o_relsz = 0, v_relsz = 0, o_relcount = 0, relcount = 0;
	int have_rel = 0, have_relsz = 0, have_relcount = 0;
	for (uint32_t o = dyn[2]; o + 8 <= dyn[2] + dyn[5] && o + 8 <= n; o += 8) {
		int32_t tag = (int32_t)rd32(d + o);
		uint32_t val = rd32(d + o + 4);
		if (tag == DT_TEXTREL) { *why = "DT_TEXTREL: pointers in code are not handled"; goto bad; }
		if (tag == DT_REL) { o_rel = o; v_rel = val; have_rel = 1; }
		if (tag == DT_RELSZ) { o_relsz = o; v_relsz = val; have_relsz = 1; }
		if (tag == (int32_t)DT_RELCOUNT) { o_relcount = o; relcount = val; have_relcount = 1; }
		if (tag == DT_NULL) break;
	}
	if (!have_rel || !have_relsz || !have_relcount) { *why = "no DT_REL/DT_RELSZ/DT_RELCOUNT"; goto bad; }
	uint32_t oo = v_rel - rx[3] + rx[2];
	if (oo + (uint64_t)v_relsz > n) { *why = "bad REL table"; goto bad; }
	for (uint32_t i = 0; i < v_relsz; i += 8)
		if ((rd32(d + oo + i + 4) & 0xff) == R_ARM_RELATIVE) { *why = "still has RELATIVE relocations"; goto bad; }
	/* pointers into the image in the writable segment's file-backed part */
	uint32_t nsites = 0, *sites = malloc((rw[5] / 4 + 1) * sizeof(uint32_t));
	if (!sites) { *why = "out of memory"; goto bad; }
	for (uint32_t off = rw[2]; off + 4 <= rw[2] + rw[5] && off + 4 <= n; off += 4) {
		uint32_t v = rd32(d + off);
		if (v >= base && v < base + image_end) { sites[nsites++] = rw[3] + off - rw[2]; wr32(d + off, v - base); }
	}
	if (nsites != relcount) { free(sites); *why = "pointer count differs from DT_RELCOUNT"; goto bad; }
	uint32_t tlen = nsites * 8 + v_relsz;
	uint32_t new_vaddr = (rx[3] + rx[5] + 7) & ~7u, new_off = new_vaddr - rx[3] + rx[2];
	if (new_vaddr + tlen > (rw[3] & ~0xfffu) || new_off + tlen > rw[2]) { free(sites); *why = "no room for the new table"; goto bad; }
	for (uint32_t i = 0; i < tlen; i++)
		if (d[new_off + i]) { free(sites); *why = "padding after the read-only segment is not empty"; goto bad; }
	for (uint32_t i = 0; i < nsites; i++) { wr32(d + new_off + 8 * i, sites[i]); wr32(d + new_off + 8 * i + 4, R_ARM_RELATIVE); }
	free(sites);
	memcpy(d + new_off + nsites * 8, in->p + oo, v_relsz);	/* the original entries, from the input */
	uint32_t newsz = new_vaddr + tlen - rx[3];
	wr32(d + rx[0] + 16, newsz);
	wr32(d + rx[0] + 20, newsz);
	wr32(d + o_rel + 4, new_vaddr);
	wr32(d + o_relsz + 4, tlen);
	wr32(d + o_relcount + 4, nsites);
	/* .rel.dyn section header (tools only) */
	uint32_t strtab = rd32(d + shoff + shstrndx * shentsize + 16);
	for (unsigned i = 0; i < shnum; i++) {
		uint32_t o = shoff + i * shentsize, nm = rd32(d + o);
		if (strtab + nm + 9 <= n && !memcmp(d + strtab + nm, ".rel.dyn", 9)) {
			wr32(d + o + 12, new_vaddr);
			wr32(d + o + 16, new_off);
			wr32(d + o + 20, tlen);
		}
	}
	out->p = d; out->n = n - 8;		/* drop the PRE trailer */
	return 0;
bad:
	free(d);
	return -1;
}

/* ---------- gpu: the composer's patches (port of stage6/hal/hwc-hero/patch-blob.py) ---------- */

#define GLES_STOCK "997132b6c55dc36785a599d1d54652b58650e739f0c3c5314daf50483edea09e"

static int arm_imm(uint32_t v, uint32_t *enc)
{
	for (int rot = 0; rot < 16; rot++) {
		uint32_t x = rot ? ((v << (2 * rot)) | (v >> (32 - 2 * rot))) : v;
		if (x < 256) { *enc = rot << 8 | x; return 0; }
	}
	return -1;
}

static int conv_gles(const struct buf *in, struct buf *out, uint32_t pool, uint32_t smi, const char **why)
{
	char h[65];
	uint32_t ip, is;
	sha256_hex(in->p, in->n, h);
	if (strcmp(h, GLES_STOCK)) { *why = "unrecognized GLES library"; return -1; }
	if ((pool & 0xfff) || pool < 0x12c000 || pool > 0x700000 || arm_imm(pool, &ip)) { *why = "bad pool size"; return -1; }
	if ((smi & 0xfff) || smi > 0x600000 || arm_imm(smi, &is)) { *why = "bad SMI pool size"; return -1; }
	uint8_t *d = malloc(in->n);
	if (!d) { *why = "out of memory"; return -1; }
	memcpy(d, in->p, in->n);
	static const struct { uint32_t off, expect; } guard[] = {
		{ 0x10E70, 0xEBFFFD5C }, { 0x10E74, 0xE3500FFA },			/* oem_init: bl getuid; cmp r0,#1000 */
		{ 0x27AA4, 0xE2500F42 }, { 0x27AA8, 0x03A00008 }, { 0x27AAC, 0x0A000005 },	/* direct-texture branch */
		{ 0x10B94, 0xE5881030 }, { 0x10BEC, 0xE5881044 },			/* reserve stores */
	};
	for (unsigned i = 0; i < sizeof(guard) / sizeof(guard[0]); i++)
		if (rd32(d + guard[i].off) != guard[i].expect) { free(d); *why = "unexpected code in the GLES library"; return -1; }
	const struct { uint32_t off, expect, val; } p[] = {
		{ 0x10E78, 0x0A00003F, 0xE1A00000 },		/* uid: beq deny -> nop */
		{ 0x27AA0, 0xE2470B06, 0xEA000008 },		/* direct565: b 0x27ac8 */
		{ 0x10B88, 0xE3A0194B, 0xE3A01000 | ip },	/* reserve */
		{ 0x10BE0, 0xE3A01000, 0xE3A01000 | is },	/* smireserve */
	};
	for (unsigned i = 0; i < sizeof(p) / sizeof(p[0]); i++) {
		if (rd32(d + p[i].off) != p[i].expect) { free(d); *why = "unexpected code in the GLES library"; return -1; }
		wr32(d + p[i].off, p[i].val);
	}
	out->p = d; out->n = in->n;
	return 0;
}

/* ---------- the phone: check, convert, bind ---------- */

static char *cmdline_value(const char *cmd, const char *key)
{
	size_t kl = strlen(key);
	for (const char *s = cmd; (s = strstr(s, key)); s += kl)
		if ((s == cmd || s[-1] == ' ') && s[kl] == '=') {
			const char *v = s + kl + 1;
			return strndup(v, strcspn(v, " \n"));
		}
	return NULL;
}

static int known_hash(const char *list, const char *name, const char *hex)
{
	/* lines: "<sha256>  <name>" (sha256sum format); several hashes per name are allowed */
	size_t nl = strlen(name);
	for (const char *l = list; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
		if (!strncmp(l, hex, 64) && (l[64] == ' ') && !strncmp(l + 66, name, nl) &&
		    (l[66 + nl] == '\n' || l[66 + nl] == '\r' || l[66 + nl] == 0))
			return 1;
	}
	return 0;
}

/* HTC's libOmxMpeg4Dec.so has DT_TEXTREL (R_ARM_RELATIVE relocations in its read-only segment), which Nougat's
 * linker refuses: make the first LOAD segment writable and turn DT_TEXTREL into DT_DEBUG (stage6/tools/textrel-fix.py,
 * byte-identical). */
static int conv_textrel(const struct buf *in, struct buf *out, const char **why)
{
	const uint8_t *d = in->p;
	if (in->n < 52 || memcmp(d, "\177ELF\1\1", 6) || rd16(d + 16) != 3 || rd16(d + 18) != 40) { *why = "not an ARM shared object"; return -1; }
	uint32_t phoff = rd32(d + 28); unsigned phentsize = rd16(d + 42), phnum = rd16(d + 44);
	if (phoff + (uint64_t)phnum * phentsize > in->n) { *why = "bad program headers"; return -1; }
	long ro = -1; uint32_t doff = 0, dsz = 0;
	for (unsigned i = 0; i < phnum; i++) {
		const uint8_t *ph = d + phoff + i * phentsize;
		if (rd32(ph) == 1 && ro < 0) ro = phoff + i * phentsize;
		if (rd32(ph) == 2) { doff = rd32(ph + 4); dsz = rd32(ph + 16); }
	}
	if (ro < 0 || !dsz || doff + (uint64_t)dsz > in->n) { *why = "no LOAD/DYNAMIC segment"; return -1; }
	long tr = -1; int n = 0;
	for (uint32_t o = doff; o + 8 <= doff + dsz; o += 8) {
		int32_t tag = (int32_t)rd32(d + o);
		if (!tag) break;
		if (tag == 22) { tr = o; n++; }
	}
	if (n != 1) { *why = "expected exactly one DT_TEXTREL"; return -1; }
	out->p = malloc(in->n);
	if (!out->p) { *why = "out of memory"; return -1; }
	memcpy(out->p, d, in->n); out->n = in->n;
	wr32(out->p + ro + 24, rd32(d + ro + 24) | 2);	/* p_flags |= PF_W */
	wr32(out->p + tr, 21);				/* DT_TEXTREL -> DT_DEBUG */
	return 0;
}

enum { K_COPY, K_ACOUSTIC, K_CAMERA, K_GPU, K_TEXTREL };
static const struct item { const char *name, *raw, *out, *target; int kind; } ITEMS[] = {
	{ "wifi", "Fw1251r1c.bin", "wl1251-fw.bin", "/system/etc/firmware/ti-connectivity/wl1251-fw.bin", K_COPY },
	{ "acoustic", "AudioPara4.csv", "msm7k_acoustic.bin", "/system/etc/firmware/msm7k_acoustic.bin", K_ACOUSTIC },
	{ "camera", "liboemcamera.so", "liboemcamera.so", "/system/lib/liboemcamera.so", K_CAMERA },
	{ "gpu", "libGLES_qcom.so", "libGLES_qcom.so", "/system/lib/herohwc/libGLES_qcom.so", K_GPU },
	{ "video-core", "libOmxCore.so", "libOmxCore.so", "/system/lib/libOmxCore.so", K_COPY },
	{ "video-adsp", "libmm-adspsvc.so", "libmm-adspsvc.so", "/system/lib/libmm-adspsvc.so", K_COPY },
	{ "video-h264", "libOmxH264Dec.so", "libOmxH264Dec.so", "/system/lib/libOmxH264Dec.so", K_COPY },
	{ "video-mpeg4", "libOmxMpeg4Dec.so", "libOmxMpeg4Dec.so", "/system/lib/libOmxMpeg4Dec.so", K_TEXTREL },
	{ "video-enc", "libOmxVidEnc.so", "libOmxVidEnc.so", "/system/lib/libOmxVidEnc.so", K_COPY },
};

static int convert(int kind, const struct buf *in, struct buf *out, uint32_t pool, uint32_t smi, const char **why)
{
	switch (kind) {
	case K_COPY:
		out->p = malloc(in->n);
		if (!out->p) { *why = "out of memory"; return -1; }
		memcpy(out->p, in->p, in->n); out->n = in->n;
		return 0;
	case K_ACOUSTIC: {
		struct buf c = { malloc(in->n + 1), in->n };	/* the parser writes into its input */
		if (!c.p) { *why = "out of memory"; return -1; }
		memcpy(c.p, in->p, in->n + 1);
		int r = conv_acoustic(&c, out, why);
		free(c.p);
		return r;
	}
	case K_CAMERA: return conv_unprelink(in, out, why);
	case K_GPU: return conv_gles(in, out, pool, smi, why);
	case K_TEXTREL: return conv_textrel(in, out, why);
	}
	*why = "unknown kind";
	return -1;
}

static int run_phone(void)
{
	struct buf cmd = { NULL, 0 }, list = { NULL, 0 };
	char src[256], stamp[512], path[512], h[65];
	const char *outdir = "/data/hero-vendor";
	int failed = 0;
	klog = fopen("/dev/kmsg", "w");
	if (read_file("/proc/cmdline", &cmd) < 0) { LOG("no /proc/cmdline"); return 1; }
	char *dir = cmdline_value((char *)cmd.p, "hero.dir");
	snprintf(src, sizeof(src), "/hero-sd/%s/vendor-raw", dir ? dir : "hero-s5");
	if (access(src, F_OK)) { LOG("%s absent: nothing to do (development image)", src); return 0; }
	if (read_file("/system/etc/hero-vendor.sha256", &list) < 0) { LOG("no /system/etc/hero-vendor.sha256"); return 1; }
	char *pk = cmdline_value((char *)cmd.p, "msm_hw3d.pool_kb"), *sk = cmdline_value((char *)cmd.p, "msm_hw3d.pool_smi_kb");
	uint32_t pool = pk ? strtoul(pk, NULL, 0) * 1024 : 0, smi = sk ? strtoul(sk, NULL, 0) * 1024 : 0;
	mkdir(outdir, 0755);
	chmod(outdir, 0755);
	for (unsigned i = 0; i < sizeof(ITEMS) / sizeof(ITEMS[0]); i++) {
		const struct item *it = &ITEMS[i];
		struct buf in = { NULL, 0 }, out = { NULL, 0 }, old = { NULL, 0 };
		const char *why = NULL;
		char want[160];
		if (it->kind == K_GPU && !pool) { LOG("%s: GPU composer off (no msm_hw3d pool): skipped", it->name); setprop(it->name, "off"); continue; }
		snprintf(path, sizeof(path), "%s/%s", src, it->raw);
		if (read_file(path, &in) < 0) { LOG("%s: %s missing: feature off", it->name, it->raw); setprop(it->name, "missing"); failed++; continue; }
		sha256_hex(in.p, in.n, h);
		if (!known_hash((char *)list.p, it->raw, h)) {
			LOG("%s: %s sha256 %.16s... is not a known stock file: feature off", it->name, it->raw, h);
			setprop(it->name, "unknown"); free(in.p); failed++; continue;
		}
		/* reuse the converted file when its stamp (input hash + parameters) matches */
		snprintf(want, sizeof(want), "%s %u %u\n", h, it->kind == K_GPU ? pool : 0, it->kind == K_GPU ? smi : 0);
		snprintf(stamp, sizeof(stamp), "%s/%s.src", outdir, it->out);
		snprintf(path, sizeof(path), "%s/%s", outdir, it->out);
		int fresh = read_file(stamp, &old) == 0 && old.n == strlen(want) && !memcmp(old.p, want, old.n) && !access(path, R_OK);
		free(old.p);
		if (!fresh) {
			if (convert(it->kind, &in, &out, pool, smi, &why) < 0) {
				LOG("%s: conversion failed (%s): feature off", it->name, why); setprop(it->name, "failed");
				free(in.p); failed++; continue;
			}
			unlink(stamp);
			if (write_file(path, out.p, out.n, 0644) < 0 || write_file(stamp, (uint8_t *)want, strlen(want), 0644) < 0) {
				LOG("%s: writing %s failed (%s): feature off", it->name, path, strerror(errno)); setprop(it->name, "failed");
				free(in.p); free(out.p); failed++; continue;
			}
			LOG("%s: %s -> %s (%zu bytes)", it->name, it->raw, path, out.n);
			free(out.p);
		}
		free(in.p);
		if (mount(path, it->target, NULL, MS_BIND, NULL) < 0) {
			LOG("%s: bind over %s failed (%s): feature off", it->name, it->target, strerror(errno)); setprop(it->name, "failed");
			failed++; continue;
		}
		LOG("%s: ok%s", it->name, fresh ? " (cached)" : "");
		setprop(it->name, "ok");
	}
	LOG("done, %d feature(s) off", failed);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "--sha256")) {
		struct buf b; char h[65];
		if (read_file(argv[2], &b) < 0) { perror(argv[2]); return 1; }
		sha256_hex(b.p, b.n, h);
		printf("%s  %s\n", h, argv[2]);
		return 0;
	}
	if (argc >= 5 && !strcmp(argv[1], "--convert")) {
		struct buf in, out; const char *why = "?"; int kind;
		if (!strcmp(argv[2], "acoustic")) kind = K_ACOUSTIC;
		else if (!strcmp(argv[2], "camera")) kind = K_CAMERA;
		else if (!strcmp(argv[2], "gpu")) kind = K_GPU;
		else if (!strcmp(argv[2], "textrel")) kind = K_TEXTREL;
		else { fprintf(stderr, "unknown kind %s\n", argv[2]); return 2; }
		uint32_t pool = argc > 5 ? strtoul(argv[5], NULL, 0) : 0, smi = argc > 6 ? strtoul(argv[6], NULL, 0) : 0;
		if (read_file(argv[3], &in) < 0) { perror(argv[3]); return 1; }
		if (convert(kind, &in, &out, pool, smi, &why) < 0) { fprintf(stderr, "%s: %s\n", argv[3], why); return 1; }
		if (write_file(argv[4], out.p, out.n, 0644) < 0) { perror(argv[4]); return 1; }
		return 0;
	}
	if (argc == 1) return run_phone();
	fprintf(stderr, "usage: hero-vendor | hero-vendor --convert acoustic|camera|gpu|textrel IN OUT [POOL SMI] | hero-vendor --sha256 FILE\n");
	return 2;
}
