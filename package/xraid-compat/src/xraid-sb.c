/*
 * xraid-sb: updates the X-RAID superblock the way RAIDiator does, so that a
 * volume written under Linux 6.18 stays what RAIDiator expects
 * (docs/XRAID-FORMAT.md §4.2 and §5.1). The only program of xraid-compat that
 * writes to the disks; it only ever writes the four superblock copies (and,
 * on a replacement disk, its sectors 0-1 and the "WGam" mark; for an
 * expansion, the partition tables).
 *
 *   xraid-sb [--dry-run] dirty DISK DISK   array in use: clean-stop bit (0x84
 *        bit 0) = 0, every section "not in sync" (inited 0, watermark 0), as
 *        RAIDiator while it runs / after a disk failure.
 *   xraid-sb [--dry-run] clean DISK DISK   clean stop: bit 0 = 1, every section
 *        in sync (inited 1, watermark 0).
 *   xraid-sb [--dry-run] fail DISK         DISK survives, the other member
 *        failed: what RAIDiator writes when it fails a disk (state 0,
 *        counters, sections not in sync, dmap, ctime = now), on DISK only.
 *   xraid-sb [--dry-run] [--identify FILE] replace SURVIVOR NEW CHN
 *        NEW (a disk without X-RAID superblock, on table entry CHN: 1 = SATA 0)
 *        takes the place of the other member, as RAIDiator's add_drive: its
 *        entry "ready" (state 8, being rebuilt), its size and ATA IDENTIFY
 *        (diskid), ctime = now, every section not in sync. Written on SURVIVOR,
 *        then on NEW: sectors 0-1 (zeros, the base's partition table from the
 *        superblock if NEW is the base), the four copies (this_disk = its
 *        entry) and the "WGam" mark at N-2, which RAIDiator writes at its next
 *        stop (without it, its linuxrc reinstalls the NAS). --identify: the
 *        IDENTIFY data from FILE instead of the disk (tests).
 *   xraid-sb [--dry-run] rebuilt SOURCE NEW  the copy SOURCE -> NEW is over:
 *        NEW online, counters 2/2/0/0, every section in sync, clean stop.
 *   xraid-sb [--dry-run] expand DISK DISK  both disks larger than the X-RAID
 *        (replaced one after the other): the last section, the extended
 *        partition and a new logical LVM partition up to the new visible size,
 *        the whole mirror to copy again (docs/XRAID-EXPANSION.md). Also writes
 *        the EBRs (both disks) and the base's MBR.
 *
 * Refuses (exit 1, nothing written) unless every copy on every disk is a valid,
 * untorn, consistent two-disk RAID 1 superblock (and, for dirty/clean, the two
 * disks agree, both online). Only 0x84, the counters, ctime, one disk state and
 * the section bytes +4/+7/+8 ever change; this_disk, diskid, set_uuid0 and
 * utime are kept. Per disk, like RAIDiator: copy then main copy (current then
 * backup; for "fail" backup first), O_DIRECT|O_SYNC, fsync (disk cache flush),
 * read back and compared. Nothing is written when nothing changes.
 * Exit: 0 done or unchanged, 1 refused, 2 usage or I/O error.
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/hdreg.h>

#define SB_LEN  0x24E0
#define AREA    (24 * 512)	/* each copy occupies 24 sectors */
#define WGAO    0x5747616Fu
#define WGAM    0x5747616Du

/* N - x: current, current bis, backup, backup bis */
static const unsigned COPY[4] = { 4096, 4072, 4048, 4024 };

struct disk {
	const char *path;
	int fd;
	unsigned long long n;
	unsigned char *c[4];	/* the four copies, AREA bytes each, 4 KiB aligned */
	int chn;		/* this_disk c_chn (table entry), 1 = SATA 0 */
};

static int dry;

static unsigned be32(const unsigned char *p) { return (unsigned)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void put32(unsigned char *p, unsigned v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static int refuse(const char *path, const char *why)
{
	fprintf(stderr, "xraid-sb: %s: %s: nothing written\n", path, why);
	return 1;
}

static int load(struct disk *d, const char *path)
{
	int i;
	off_t t;
	d->path = path;
	if (strchr(path, '\'') || strchr(path, '"') || strchr(path, '\\'))
		return refuse(path, "path refused");
	d->fd = open(path, O_RDONLY);
	if (d->fd < 0 || (t = lseek(d->fd, 0, SEEK_END)) < 0) {
		fprintf(stderr, "xraid-sb: %s: %s\n", path, strerror(errno));
		exit(2);
	}
	d->n = (unsigned long long)t / 512;
	if (d->n < 0x200000)
		return refuse(path, "disk too small for X-RAID");
	for (i = 0; i < 4; i++) {
		if (posix_memalign((void **)&d->c[i], 4096, AREA))
			exit(2);
		if (pread(d->fd, d->c[i], AREA, (off_t)((d->n - COPY[i]) * 512)) != AREA) {
			fprintf(stderr, "xraid-sb: %s: read error\n", path);
			exit(2);
		}
		if (be32(d->c[i]) != WGAO)
			return refuse(path, "a superblock copy is missing (no WGao)");
	}
	/* RAIDiator writes the bis copy then the main one, same bytes */
	if (memcmp(d->c[0], d->c[1], AREA) || memcmp(d->c[2], d->c[3], AREA))
		return refuse(path, "a superblock differs from its copy (interrupted update)");
	return 0;
}

/* structure checks on the current copy (the one RAIDiator reads) */
static int check(struct disk *d)
{
	const unsigned char *s = d->c[0], *t = s + 0x1460, *e;
	unsigned i, alive = 0;
	unsigned long long lsize = 0;
	if (be32(s + 4) || be32(s + 8) != 1 || be32(s + 12) || be32(s + 0x1C) != 1)
		return refuse(d->path, "unknown superblock version");
	if (be32(s + 0x24) != 2 || be32(s + 0x28) != 2 || s[0x33])
		return refuse(d->path, "not a two-disk X-RAID");
	if (be32(s + 0x80))
		return refuse(d->path, "RAIDiator reinstall flag (0x80) set");
	for (i = 0; i < 7; i++) {
		e = s + 0x800 + 32 * i;
		if (!e[6])
			continue;
		if (e[5] != 1)
			return refuse(d->path, "section that is not a mirror");
		alive++;
		lsize += be32(e + 0x18);
	}
	if (!alive || alive != be32(s + 0x100) || lsize != be32(s + 0x48))
		return refuse(d->path, "section table inconsistent with the header");
	d->chn = t[2];
	if (d->chn < 1 || d->chn > 11 || (t[0] ^ t[1]) != 1 || memcmp(t, s + 0x200 + 128 * d->chn, 4))
		return refuse(d->path, "this_disk inconsistent with the disk table");
	if (s[0x30] > 10 || s[0x32] > 10 || s[0x200 + 128 * (s[0x30] + 1)] != 1 || s[0x200 + 128 * (s[0x32] + 1) + 1] != 1)
		return refuse(d->path, "base/mirror of the header differ from the disk table");
	return 0;
}

static unsigned disk_state(const unsigned char *s, int chn) { return be32(s + 0x200 + 128 * chn + 0x10); }
static unsigned disk_present(const unsigned char *s, int chn) { return be32(s + 0x200 + 128 * chn + 0x14); }
/* the other member: the table entry that is base or mirror and is not chn */
static int other(const unsigned char *s, int chn)
{
	int i;
	for (i = 1; i < 12; i++)
		if (i != chn && (s[0x200 + 128 * i] || s[0x200 + 128 * i + 1]))
			return i;
	return -1;
}

static void sections(unsigned char *s, int inited, int dmap)
{
	int i;
	for (i = 0; i < 7; i++) {
		unsigned char *e = s + 0x800 + 32 * i;
		if (!e[6])
			continue;
		e[7] = inited;
		put32(e + 8, 0);
		if (dmap >= 0)
			e[4] = dmap;
	}
}

/* writes the new superblock into the four copies: order[] = copy indexes */
static int store(struct disk *d, const unsigned char *nsb, const int *order)
{
	unsigned char *b;
	int i, w, k;
	if (posix_memalign((void **)&b, 4096, AREA))
		return 2;
	memcpy(b, d->c[0], AREA);
	memcpy(b, nsb, SB_LEN);
	for (k = 0; k < 4 && !memcmp(d->c[k], b, AREA); k++)
		;
	if (k == 4) {
		printf("xraid-sb: %s: unchanged\n", d->path);
		return 0;
	}
	if (dry) {
		printf("xraid-sb: %s: would write the 4 superblock copies\n", d->path);
		return 0;
	}
	w = open(d->path, O_RDWR | O_DIRECT | O_SYNC);
	if (w < 0 && errno == EINVAL)	/* disk images on a file system without O_DIRECT */
		w = open(d->path, O_RDWR | O_SYNC);
	if (w < 0) {
		fprintf(stderr, "xraid-sb: %s: %s\n", d->path, strerror(errno));
		return 2;
	}
	for (i = 0; i < 4; i++)
		if (pwrite(w, b, AREA, (off_t)((d->n - COPY[order[i]]) * 512)) != AREA) {
			fprintf(stderr, "xraid-sb: %s: write error at N-%u\n", d->path, COPY[order[i]]);
			close(w);
			return 2;
		}
	if (fsync(w)) {		/* on a block device: FLUSH CACHE to the disk */
		fprintf(stderr, "xraid-sb: %s: flush failed\n", d->path);
		close(w);
		return 2;
	}
	close(w);
	posix_fadvise(d->fd, 0, 0, POSIX_FADV_DONTNEED);	/* read back from the disk */
	for (i = 0; i < 4; i++)
		if (pread(d->fd, d->c[i], AREA, (off_t)((d->n - COPY[i]) * 512)) != AREA || memcmp(d->c[i], b, AREA)) {
			fprintf(stderr, "xraid-sb: %s: read-back differs at N-%u\n", d->path, COPY[i]);
			return 2;
		}
	printf("xraid-sb: %s: written and checked\n", d->path);
	free(b);
	return 0;
}

/* raw write of len bytes at lba, flushed and read back (sectors 0-1, WGam) */
static int raw(const char *path, unsigned long long lba, const unsigned char *buf, size_t len)
{
	unsigned char *b, *r;
	int w;
	if (dry) {
		printf("xraid-sb: %s: would write %zu bytes at sector %llu\n", path, len, lba);
		return 0;
	}
	if (posix_memalign((void **)&b, 4096, len) || posix_memalign((void **)&r, 4096, len))
		return 2;
	memcpy(b, buf, len);
	w = open(path, O_RDWR | O_DIRECT | O_SYNC);
	if (w < 0 && errno == EINVAL)
		w = open(path, O_RDWR | O_SYNC);
	if (w < 0 || pwrite(w, b, len, (off_t)(lba * 512)) != (ssize_t)len || fsync(w)) {
		fprintf(stderr, "xraid-sb: %s: write error at sector %llu\n", path, lba);
		return 2;
	}
	if (pread(w, r, len, (off_t)(lba * 512)) != (ssize_t)len || memcmp(r, b, len)) {
		fprintf(stderr, "xraid-sb: %s: read-back differs at sector %llu\n", path, lba);
		return 2;
	}
	close(w);
	free(b), free(r);
	return 0;
}

/* visible size of a disk of n sectors, RAIDiator's idedisk_capacity_2
 * (docs/XRAID-FORMAT.md §3.1): N - 20480, except in a band of 16 M sectors
 * above each class value F (from F + 4096), where it is F (e.g. 750 GB:
 * 0x575416F0, 1 TB: 0x746A1288) */
static unsigned visible(unsigned long long n)
{
	static const unsigned F[8] = { 0x746A1288, 0x575416F0, 0x31A00000, 0x22ECB25C,
				       0x1D1C4800, 0x12A18800, 0x0DF93800, 0x0950E800 };
	int i;
	for (i = 0; i < 8; i++)
		if (n >= F[i] + 0x1000ull)
			return n <= F[i] + 0x1000ull + 0xFFFFFF ? F[i] : (unsigned)(n - 0x5000);
	return (unsigned)(n - 0x5000);
}

/* 2.6.17 ide_fixstring: leading blanks stripped, inner runs of blanks
 * compressed, trailing blanks stripped, padded with NULs */
static void fixstring(unsigned char *s, int len)
{
	unsigned char *p = s, *end = s + len;
	while (s != end && *s == ' ')
		++s;
	while (s != end && *s)
		if (*s++ != ' ' || (s != end && *s && *s != ' '))
			*p++ = *(s - 1);
	while (p != end)
		*p++ = 0;
}

/* 6.18 IDENTIFY (HDIO_GET_IDENTITY: words in CPU order, strings in reading
 * order) -> RAIDiator's diskid slot (the 2.6.17 drive->id, calibrated on
 * the NAS's own disks): strings fixed as 2.6.17 does, words 47/49/59/206
 * byte-swapped, 60-61 swapped, 100-103 reversed. The words that describe
 * the drive's current settings (54-58, 63, 88, 255) are taken as 6.18 reads
 * them. */
static void diskid(unsigned char *o, const unsigned char *id)
{
	static const int SWAB[4] = { 47, 49, 59, 206 };
	int i;
	memcpy(o, id, 512);
	fixstring(o + 20, 20);		/* serial: words 10-19 */
	fixstring(o + 46, 8);		/* firmware: 23-26 */
	fixstring(o + 54, 40);		/* model: 27-46 */
	for (i = 0; i < 4; i++)
		o[2 * SWAB[i]] = id[2 * SWAB[i] + 1], o[2 * SWAB[i] + 1] = id[2 * SWAB[i]];
	memcpy(o + 120, id + 122, 2), memcpy(o + 122, id + 120, 2);
	for (i = 0; i < 4; i++)
		memcpy(o + 200 + 2 * i, id + 206 - 2 * i, 2);
}

static const int CUR_FIRST[4] = { 1, 0, 3, 2 }, BACK_FIRST[4] = { 3, 2, 1, 0 };

/* the survivor's superblock, with NEW in the place of the other member */
static int replace(struct disk *sv, const char *npath, int chn, const char *idfile)
{
	static unsigned char nsb[SB_LEN], id[512], lba01[1024], wgam[512];
	struct disk nw;
	struct stat a, b;
	unsigned char *s = nsb, *e;
	unsigned vnew, st;
	int f, i, rc;
	off_t t;

	memcpy(nsb, sv->c[0], SB_LEN);
	f = other(s, sv->chn);
	if (f < 0 || f != chn)
		return refuse(npath, "its channel is not the other member's in the disk table");
	e = s + 0x200 + 128 * f;
	if (disk_state(s, sv->chn) != 1 || !disk_present(s, sv->chn))
		return refuse(sv->path, "the surviving disk is not online");
	st = disk_state(s, f);
	if (disk_present(s, f) != 1 || (st != 0 && st != 1 && st != 8) || e[3] > 7)
		return refuse(sv->path, "the other member's entry is not replaceable (taken out, spare or unknown state)");

	nw.path = npath;
	if (strchr(npath, '\'') || strchr(npath, '"') || strchr(npath, '\\'))
		return refuse(npath, "path refused");
	nw.fd = open(npath, O_RDONLY);
	if (nw.fd < 0 || (t = lseek(nw.fd, 0, SEEK_END)) < 0) {
		fprintf(stderr, "xraid-sb: %s: %s\n", npath, strerror(errno));
		return 2;
	}
	if (!fstat(nw.fd, &a) && !fstat(sv->fd, &b) && a.st_ino == b.st_ino && a.st_dev == b.st_dev && a.st_rdev == b.st_rdev)
		return refuse(npath, "the new disk is the surviving disk");
	nw.n = (unsigned long long)t / 512;
	if (nw.n < 0x200000 || nw.n > 0xFFFFFFFFull)
		return refuse(npath, "size not handled (less than 1 GiB, or 2 TiB and more)");
	vnew = visible(nw.n);
	if (vnew < be32(s + 0x20))
		return refuse(npath, "smaller than the X-RAID's visible size");
	for (i = 0; i < 4; i++) {
		if (posix_memalign((void **)&nw.c[i], 4096, AREA))
			return 2;
		if (pread(nw.fd, nw.c[i], AREA, (off_t)((nw.n - COPY[i]) * 512)) != AREA) {
			fprintf(stderr, "xraid-sb: %s: read error\n", npath);
			return 2;
		}
		/* an X-RAID superblock: only one of this replacement, interrupted */
		if (be32(nw.c[i]) == WGAO && (be32(nw.c[i] + 0x14) != be32(s + 0x14) || nw.c[i][0x1460 + 2] != f
		    || disk_state(nw.c[i], f) != 8))
			return refuse(npath, "the new disk holds an X-RAID superblock (erase its end first if it is really to be reused)");
	}
	if (idfile) {
		FILE *fi = fopen(idfile, "rb");
		if (!fi || fread(id, 1, 512, fi) != 512) {
			fprintf(stderr, "xraid-sb: %s: cannot read IDENTIFY data\n", idfile);
			return 2;
		}
		fclose(fi);
	} else if (ioctl(nw.fd, HDIO_GET_IDENTITY, id)) {
		fprintf(stderr, "xraid-sb: %s: IDENTIFY: %s\n", npath, strerror(errno));
		return 2;
	}

	/* as add_drive: the entry keeps number, roles and partition table */
	put32(e + 0x10, 8);
	put32(e + 0x58, vnew);
	diskid(s + 0x14E0 + 512 * e[3], id);
	if (!(id[2 * 83] << 8 & 0x400))		/* word 83 bit 10: LBA48 */
		s[0x31] = 0;
	put32(s + 0x18, (unsigned)time(NULL));
	s[0x33] = 0;
	put32(s + 0x88, 1), put32(s + 0x8C, 1), put32(s + 0x90, 1), put32(s + 0x94, 0);
	put32(s + 0x84, be32(s + 0x84) & ~1u);	/* in use until the copy is over */
	sections(s, 0, 1 << (sv->chn - 1) | 1 << (f - 1));
	if ((rc = store(sv, nsb, CUR_FIRST)))
		return rc;

	memset(lba01, 0, sizeof(lba01));
	if (e[1])				/* the base: its MBR from p_table */
		memcpy(lba01 + 0x1C0, e + 0x18, 64);
	memcpy(s + 0x1460, e, 128);		/* this_disk of the new disk */
	memset(nw.c[0] + SB_LEN, 0, AREA - SB_LEN);
	memset(wgam, 0, sizeof(wgam));
	put32(wgam, WGAM);
	/* WGam before the copies: never an X-RAID disk without it */
	if ((rc = raw(npath, 0, lba01, sizeof(lba01))) || (rc = raw(npath, nw.n - 2, wgam, sizeof(wgam))))
		return rc;
	return store(&nw, nsb, CUR_FIRST);
}

/* the copy SOURCE -> NEW is over */
static int rebuilt(struct disk *D)
{
	static unsigned char nsb[SB_LEN];
	int i, rc = 0;
	const unsigned char *s = D[0].c[0];
	if (D[0].chn == D[1].chn)
		return refuse(D[1].path, "the two disks are on the same channel");
	if (memcmp(D[0].c[0], D[1].c[0], 0x1460) || memcmp(D[0].c[0] + 0x14E0, D[1].c[0] + 0x14E0, SB_LEN - 0x14E0))
		return refuse(D[1].path, "the superblocks of the two disks differ");
	if (disk_state(s, D[0].chn) != 1 || disk_state(s, D[1].chn) != 8 || !disk_present(s, D[0].chn) || !disk_present(s, D[1].chn))
		return refuse(D[1].path, "not a disk being rebuilt from an online one");
	if (D[0].chn > D[1].chn) {		/* channel order, like RAIDiator */
		struct disk t = D[0];
		D[0] = D[1], D[1] = t;
	}
	for (i = 0; i < 2 && !rc; i++) {
		memcpy(nsb, D[i].c[0], SB_LEN);
		put32(nsb + 0x200 + 128 * D[0].chn + 0x10, 1);
		put32(nsb + 0x200 + 128 * D[1].chn + 0x10, 1);
		put32(nsb + 0x1460 + 0x10, 1);
		put32(nsb + 0x88, 2), put32(nsb + 0x8C, 2), put32(nsb + 0x90, 0), put32(nsb + 0x94, 0);
		put32(nsb + 0x84, be32(nsb + 0x84) | 1);
		sections(nsb, 1, 1 << (D[0].chn - 1) | 1 << (D[1].chn - 1));
		rc = store(&D[i], nsb, CUR_FIRST);
	}
	return rc;
}

static unsigned le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24; }
static void putle32(unsigned char *p, unsigned v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

/* a partition entry: type, LBA start, size; CHS = the overflow triple */
static void pentry(unsigned char *e, const unsigned char *chs, int type, unsigned start, unsigned size)
{
	memset(e, 0, 16);
	memcpy(e + 1, chs, 3), memcpy(e + 5, chs, 3);
	e[4] = type;
	putle32(e + 8, start), putle32(e + 12, size);
}

/* vertical expansion, both disks larger than the X-RAID (RAIDiator's
 * X_RAID_EXPAND then its sfdisk, docs/XRAID-EXPANSION.md): the last section
 * up to V' (smaller visible size of the two), the extended partition up to V'
 * and a new logical partition (type 8e) after p5, in an EBR at the end of p5.
 * The EBRs are written on both disks, the MBR on the base; then the four
 * copies: header size V', l_size, section length, each disk's size, the
 * base's p_table, ctime = now, in use with every section not in sync (the
 * whole mirror is copied again from the base, which also makes the new area
 * identical: unlike RAIDiator, a 6.18 replacement does not erase the disk). */
static int expand(struct disk *D)
{
	static unsigned char nsb[SB_LEN], mbr[512], ebr1[512], ebr2[512];
	unsigned char *s = nsb, *last = NULL, *p3 = NULL, *l;
	unsigned v, s3, p5s, p5e, p6s, i;
	int b, k, rc = 0, redo;

	if (D[0].chn == D[1].chn || D[0].c[0][0x1460 + 1] == D[1].c[0][0x1460 + 1])
		return refuse(D[1].path, "the two disks are not one base and one mirror");
	if (memcmp(D[0].c[0], D[1].c[0], 0x1460) || memcmp(D[0].c[0] + 0x14E0, D[1].c[0] + 0x14E0, SB_LEN - 0x14E0))
		return refuse(D[1].path, "the superblocks of the two disks differ");
	memcpy(nsb, D[0].c[0], SB_LEN);
	for (k = 0; k < 2; k++)
		if (disk_state(s, D[k].chn) != 1 || disk_present(s, D[k].chn) != 1)
			return refuse(D[k].path, "disk not online in the superblock");
	if (be32(s + 0x88) != 2 || be32(s + 0x8C) != 2 || be32(s + 0x90) || be32(s + 0x94))
		return refuse(D[0].path, "RAIDiator counters show a degraded array");
	for (i = 0; i < 7; i++) {
		unsigned char *e = s + 0x800 + 32 * i;
		if (!e[6])
			continue;
		if (!last || be32(e + 0x10) > be32(last + 0x10))
			last = e;
	}
	if (D[0].n > 0xFFFFFFFFull || D[1].n > 0xFFFFFFFFull)
		return refuse(D[0].path, "disks of 2 TiB and more are not handled");
	v = visible(D[0].n) < visible(D[1].n) ? visible(D[0].n) : visible(D[1].n);
	b = D[1].c[0][0x1460 + 1];		/* index of the base in D */

	/* partitions: p3 extended in the MBR, p5 alone in the first EBR, or
	 * already followed by the EBR this command writes (a run interrupted) */
	if (pread(D[b].fd, mbr, 512, 0) != 512 || mbr[510] != 0x55 || mbr[511] != 0xAA)
		return refuse(D[b].path, "no MBR on the base disk");
	for (i = 0; i < 4; i++)
		if (mbr[0x1BE + 16 * i + 4] == 5)
			p3 = mbr + 0x1BE + 16 * i;
	if (!p3)
		return refuse(D[b].path, "no extended partition on the base disk");
	s3 = le32(p3 + 8);
	if (pread(D[b].fd, ebr1, 512, (off_t)s3 * 512) != 512 || ebr1[510] != 0x55 || ebr1[511] != 0xAA || ebr1[0x1BE + 4] != 0x8E)
		return refuse(D[b].path, "the first logical partition is not an LVM one (p5)");
	p5s = s3 + le32(ebr1 + 0x1BE + 8);
	p5e = p5s + le32(ebr1 + 0x1BE + 12);
	p6s = (p5e + 1 + 7) & ~7u;
	l = ebr1 + 0x1BE + 16;
	redo = l[4] == 5 && le32(l + 8) == p5e - s3 && le32(p3 + 12) == v - s3;	/* tables already written */
	if (redo && be32(s + 0x48) == v - 2 && be32(s + 0x20) == v) {
		printf("xraid-sb: already expanded to %u sectors\n", v);
		return 0;
	}
	if ((unsigned long long)v < (unsigned long long)be32(s + 0x48) + 2 + 0x200000)
		return refuse(D[0].path, "less than 1 GiB to add: both disks must be larger than the X-RAID");
	if (last != s + 0x800 + 32 * (be32(s + 0x100) - 1) || be32(last + 0x10) + be32(last + 0x18) > be32(s + 0x20) + 30
	    || (!redo && (unsigned long long)s3 + le32(p3 + 12) > be32(s + 0x20)) || p5e > s3 + le32(p3 + 12))
		return refuse(D[0].path, "layout not handled (the last section or the extended partition does not end at the visible size)");
	if ((l[4] && !redo) || ebr1[0x1BE + 32 + 4] || p6s + 0x4000 > v)
		return refuse(D[b].path, "the extended partition already holds more than p5");

	/* new tables (CHS: the overflow triple of p3's end, as on the real disks) */
	memset(ebr2, 0, 512);
	pentry(ebr2 + 0x1BE, p3 + 5, 0x8E, p6s - p5e, v - p6s);
	ebr2[510] = 0x55, ebr2[511] = 0xAA;
	pentry(l, p3 + 5, 5, p5e - s3, v - p5e);
	putle32(p3 + 12, v - s3);
	for (k = 0; k < 2 && !rc; k++)
		rc = raw(D[k].path, p5e, ebr2, 512);
	for (k = 0; k < 2 && !rc; k++)
		rc = raw(D[k].path, s3, ebr1, 512);
	if (rc || (rc = raw(D[b].path, 0, mbr, 512)))
		return rc;

	/* superblock */
	put32(s + 0x20, v);
	put32(last + 0x18, v - be32(s + 0x48) + be32(last + 0x18) - 2);
	put32(s + 0x48, v - 2);
	for (k = 0; k < 2; k++)
		put32(s + 0x200 + 128 * D[k].chn + 0x58, visible(D[k].n));
	memcpy(s + 0x200 + 128 * D[b].chn + 0x18, mbr + 0x1C0, 64);
	put32(s + 0x18, (unsigned)time(NULL));
	put32(s + 0x84, be32(s + 0x84) & ~1u);
	sections(s, 0, 1 << (D[0].chn - 1) | 1 << (D[1].chn - 1));
	if (D[0].chn > D[1].chn) {		/* channel order, like RAIDiator */
		struct disk t = D[0];
		D[0] = D[1], D[1] = t;
	}
	for (k = 0; k < 2 && !rc; k++) {
		memcpy(s + 0x1460, s + 0x200 + 128 * D[k].chn, 128);
		rc = store(&D[k], nsb, CUR_FIRST);
	}
	if (!rc)
		printf("xraid-sb: expanded to %u sectors, new partition at %u\n", v, p6s);
	return rc;
}

int main(int argc, char **argv)
{
	static struct disk D[2];
	static unsigned char nsb[SB_LEN];
	const char *cmd, *idfile = NULL;
	int nd, i, rc = 0, ready;

	argc--, argv++;
	if (argc && !strcmp(argv[0], "--dry-run"))
		dry = 1, argc--, argv++;
	if (argc > 1 && !strcmp(argv[0], "--identify"))
		idfile = argv[1], argc -= 2, argv += 2;
	if (argc < 2)
		goto usage;
	cmd = argv[0];
	nd = argc - 1;
	if (!strcmp(cmd, "replace")) {
		if (nd != 3 || (strcmp(argv[3], "1") && strcmp(argv[3], "2")))
			goto usage;
		if (load(&D[0], argv[1]) || check(&D[0]))
			return 1;
		return replace(&D[0], argv[2], atoi(argv[3]), idfile);
	}
	if (!(((!strcmp(cmd, "dirty") || !strcmp(cmd, "clean") || !strcmp(cmd, "rebuilt") || !strcmp(cmd, "expand")) && nd == 2) || (!strcmp(cmd, "fail") && nd == 1)))
		goto usage;
	for (i = 0; i < nd; i++)
		if (load(&D[i], argv[i + 1]) || check(&D[i]))
			return 1;
	if (cmd[0] == 'r')
		return rebuilt(D);
	if (cmd[0] == 'e')
		return expand(D);

	if (nd == 1) {		/* fail: the other member failed, recorded on the survivor */
		unsigned char *s = nsb;
		int f;
		memcpy(nsb, D[0].c[0], SB_LEN);
		f = other(s, D[0].chn);
		if (f < 0)
			return refuse(D[0].path, "no other member in the disk table");
		if (disk_state(s, D[0].chn) != 1 || !disk_present(s, D[0].chn))
			return refuse(D[0].path, "the surviving disk is not online");
		if (disk_state(s, f) == 0) {
			printf("xraid-sb: %s: failure already recorded\n", D[0].path);
			return 0;
		}
		put32(s + 0x200 + 128 * f + 0x10, 0);
		put32(s + 0x88, 1);	/* active */
		put32(s + 0x8C, 1);	/* working */
		put32(s + 0x90, 1);	/* failed */
		put32(s + 0x18, (unsigned)time(NULL));
		sections(s, 0, 1 << (D[0].chn - 1));
		return store(&D[0], nsb, BACK_FIRST);
	}

	/* dirty / clean: two disks, one base and one mirror, same configuration */
	if (D[0].chn == D[1].chn || D[0].c[0][0x1460 + 1] == D[1].c[0][0x1460 + 1])
		return refuse(D[1].path, "the two disks are not one base and one mirror");
	if (memcmp(D[0].c[0], D[1].c[0], 0x1460) || memcmp(D[0].c[0] + 0x14E0, D[1].c[0] + 0x14E0, SB_LEN - 0x14E0))
		return refuse(D[1].path, "the superblocks of the two disks differ");
	/* dirty also on a disk being rebuilt (state 8) from an online one: a stop
	 * before the end of the copy then makes RAIDiator copy every section again */
	ready = cmd[0] == 'd' && disk_state(D[0].c[0], D[0].chn) + disk_state(D[0].c[0], D[1].chn) == 9;
	for (i = 0; i < 2; i++)
		if ((disk_state(D[0].c[0], D[i].chn) != 1 && !ready) || disk_present(D[0].c[0], D[i].chn) != 1)
			return refuse(D[i].path, "disk not online in the superblock");
	if (!ready && (be32(D[0].c[0] + 0x88) != 2 || be32(D[0].c[0] + 0x8C) != 2 || be32(D[0].c[0] + 0x90) || be32(D[0].c[0] + 0x94)))
		return refuse(D[0].path, "RAIDiator counters show a degraded array");
	/* channel order, like RAIDiator */
	if (D[0].chn > D[1].chn) {
		struct disk t = D[0];
		D[0] = D[1], D[1] = t;
	}
	for (i = 0; i < 2 && !rc; i++) {
		unsigned st;
		memcpy(nsb, D[i].c[0], SB_LEN);
		st = be32(nsb + 0x84);
		put32(nsb + 0x84, cmd[0] == 'c' ? st | 1 : st & ~1u);
		sections(nsb, cmd[0] == 'c', -1);
		rc = store(&D[i], nsb, CUR_FIRST);
	}
	return rc;
usage:
	fprintf(stderr, "usage: xraid-sb [--dry-run] dirty|clean DISK DISK | fail SURVIVING_DISK\n"
		"       xraid-sb [--dry-run] [--identify FILE] replace SURVIVOR NEW 1|2 | rebuilt SOURCE NEW\n"
		"       xraid-sb [--dry-run] expand DISK DISK\n");
	return 2;
}
