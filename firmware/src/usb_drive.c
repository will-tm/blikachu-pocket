/*
 * USB drive: a FAT16 volume generated on the fly over USB mass storage.
 *
 * The root lists the ROMs (read straight from their flash extents) and
 * SAVES/ the files of /NAND:/.saves. Nothing on the device changes while
 * the computer has the drive: every sector it writes lands in a write cache
 * in the 3,936 KiB PSRAM workspace, and the free space the volume reports is
 * what that cache can still hold. When the computer ejects the drive (or
 * the user ends USB mode), the final directories are compared with the
 * original listing: new or changed ROMs and saves are imported, removed
 * ones deleted. Files with other extensions and hidden files are ignored.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zephyr/drivers/disk.h>
#include <zephyr/fs/fs.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/class/usbd_msc.h>

#include "libretro/content.h"
#include "libretro/workspace.h"
#include "menu.h"
#include "storage.h"
#include "usb_drive.h"

LOG_MODULE_REGISTER(usb_drive, LOG_LEVEL_INF);

#define DISK_NAME    "VFAT"
#define SAVES_PATH   STORAGE_MOUNT_POINT "/.saves"
#define SECTOR       512
#define SPC          8                      /* sectors per cluster */
#define CLUSTER      (SECTOR * SPC)
#define RESERVED     8
#define ROOT_ENTRIES 512
#define ROOT_SECTORS (ROOT_ENTRIES * 32 / SECTOR)
#define MIN_CLUSTERS 4100                   /* FAT16 needs at least 4085 */
#define MAX_FILES    200
#define NAME_MAX_LEN 64
/* Write-cache slots kept back for directory and FAT updates. */
#define META_SLACK   256

#define HASH_SIZE    16384                  /* power of two, > cache slots */
#define NO_SLOT      0xffff

enum source {
	SRC_ROM,   /* flash extent */
	SRC_SAVE,  /* LittleFS file in .saves */
	SRC_DIR,   /* the SAVES directory */
};

struct vfile {
	char name[NAME_MAX_LEN];
	uint8_t source;
	uint32_t size;
	uint32_t first;     /* first cluster, 0 when empty */
	uint32_t clusters;
	const uint8_t *xip; /* SRC_ROM */
};

/* All state lives in the claimed workspace. */
struct drive {
	struct vfile files[MAX_FILES];
	int count;
	int saves_dir;             /* index of the SAVES directory */
	uint32_t total_clusters;
	uint32_t fat_sectors;
	uint32_t fat_start, root_start, data_start, total_sectors;
	uint8_t root[ROOT_SECTORS * SECTOR];
	uint8_t saves[8 * CLUSTER]; /* SAVES directory clusters */
	uint32_t keys[HASH_SIZE];   /* sector + 1, 0 = empty */
	uint16_t slots[HASH_SIZE];
	uint32_t used, capacity;
	uint8_t cache[][SECTOR];
};

static struct drive *d;
static K_MUTEX_DEFINE(lock);
static atomic_t ejected;
static struct fs_file_t save_file;
static int save_open = -1;

/* ---- name helpers ---- */

static void short_name(int index, const char *name, uint8_t out[11])
{
	const char *dot = strrchr(name, '.');
	char base[9];

	snprintf(base, sizeof(base), "F%07d", index);
	memset(out, ' ', 11);
	memcpy(out, base, 8);
	for (int i = 0; dot && dot[1 + i] && i < 3; i++) {
		out[8 + i] = toupper((unsigned char)dot[1 + i]);
	}
}

static uint8_t lfn_checksum(const uint8_t sn[11])
{
	uint8_t sum = 0;

	for (int i = 0; i < 11; i++) {
		sum = ((sum & 1) << 7) + (sum >> 1) + sn[i];
	}
	return sum;
}

/* Append the LFN entries and the short entry for one file to `dir`. */
static uint8_t *dir_entry(uint8_t *dir, const uint8_t *end, int index, const char *name,
			  uint8_t attr, uint32_t first, uint32_t size)
{
	static const uint8_t pos[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
	uint8_t sn[11];
	size_t len = strlen(name);
	int parts = (len + 12) / 13;

	if (dir + 32 * (parts + 1) > end) {
		return dir;
	}
	short_name(index, name, sn);
	for (int p = parts; p >= 1; p--) {
		uint8_t *e = dir;

		memset(e, 0, 32);
		e[0] = p | (p == parts ? 0x40 : 0);
		e[11] = 0x0f;
		e[13] = lfn_checksum(sn);
		for (int i = 0; i < 13; i++) {
			size_t c = (p - 1) * 13 + i;
			uint16_t ch = c < len ? (uint8_t)name[c] : c == len ? 0 : 0xffff;

			sys_put_le16(ch, e + pos[i]);
		}
		dir += 32;
	}
	memset(dir, 0, 32);
	memcpy(dir, sn, 11);
	dir[11] = attr;
	sys_put_le16(0x5c21, dir + 24);             /* 2026-01-01 */
	sys_put_le16(0x5c21, dir + 16);
	sys_put_le16(first, dir + 26);
	sys_put_le32(size, dir + 28);
	return dir + 32;
}

/* ---- image layout ---- */

static int add_file(const char *name, uint8_t source, uint32_t size, const uint8_t *xip)
{
	struct vfile *f;

	if (d->count == MAX_FILES || strlen(name) >= NAME_MAX_LEN) {
		return -ENOSPC;
	}
	f = &d->files[d->count++];
	snprintf(f->name, sizeof(f->name), "%s", name);
	f->source = source;
	f->size = size;
	f->xip = xip;
	return 0;
}

static void list_files(void)
{
	struct fs_dir_t dir;
	struct fs_dirent ent;

	fs_dir_t_init(&dir);
	if (!fs_opendir(&dir, STORAGE_MOUNT_POINT)) {
		while (!fs_readdir(&dir, &ent) && ent.name[0]) {
			char path[NAME_MAX_LEN + sizeof(STORAGE_MOUNT_POINT)];
			const uint8_t *xip;
			size_t size;

			if (ent.type != FS_DIR_ENTRY_FILE || ent.name[0] == '.' ||
			    !emu_content_extension_supported(ent.name)) {
				continue;
			}
			snprintf(path, sizeof(path), STORAGE_MOUNT_POINT "/%s", ent.name);
			xip = resolve_file_xip(path, &size, NULL);
			if (xip) {
				(void)add_file(ent.name, SRC_ROM, size, xip);
			}
		}
		fs_closedir(&dir);
	}
	fs_dir_t_init(&dir);
	if (!fs_opendir(&dir, SAVES_PATH)) {
		while (!fs_readdir(&dir, &ent) && ent.name[0]) {
			if (ent.type == FS_DIR_ENTRY_FILE && ent.name[0] != '.') {
				(void)add_file(ent.name, SRC_SAVE, ent.size, NULL);
			}
		}
		fs_closedir(&dir);
	}
}

static void build(size_t cache_bytes)
{
	uint32_t next = 2, used = 0;
	uint8_t *e;

	d->saves_dir = d->count;
	(void)add_file("SAVES", SRC_DIR, 0, NULL);

	/* SAVES directory: "." and "..", then one entry set per save. */
	memset(d->saves, 0, sizeof(d->saves));
	e = d->saves + 64;
	for (int i = 0; i < d->count; i++) {
		if (d->files[i].source == SRC_SAVE) {
			e = dir_entry(e, d->saves + sizeof(d->saves) - 32, i, d->files[i].name,
				      0x20, 0, d->files[i].size);
		}
	}
	d->files[d->saves_dir].clusters = DIV_ROUND_UP(e - d->saves, CLUSTER);

	/* Contiguous clusters per file, in listing order. */
	for (int i = 0; i < d->count; i++) {
		struct vfile *f = &d->files[i];

		if (f->source != SRC_DIR) {
			f->clusters = DIV_ROUND_UP(f->size, CLUSTER);
		}
		f->first = f->clusters ? next : 0;
		next += f->clusters;
		used += f->clusters;
	}
	d->total_clusters = MAX(MIN_CLUSTERS, used + cache_bytes / CLUSTER);
	d->fat_sectors = DIV_ROUND_UP((d->total_clusters + 2) * 2, SECTOR);
	d->fat_start = RESERVED;
	d->root_start = d->fat_start + 2 * d->fat_sectors;
	d->data_start = d->root_start + ROOT_SECTORS;
	d->total_sectors = d->data_start + d->total_clusters * SPC;

	/* Fill the SAVES entries' cluster numbers now they are known. */
	e = d->saves;
	memset(e, 0, 64);
	memcpy(e, ".          ", 11);
	e[11] = 0x10;
	sys_put_le16(0x5c21, e + 16);
	sys_put_le16(0x5c21, e + 24);
	sys_put_le16(d->files[d->saves_dir].first, e + 26);
	memcpy(e + 32, "..         ", 11);
	e[32 + 11] = 0x10;
	sys_put_le16(0x5c21, e + 32 + 16);
	sys_put_le16(0x5c21, e + 32 + 24);
	for (uint8_t *p = d->saves + 64; p < d->saves + sizeof(d->saves) && p[0]; p += 32) {
		if (p[11] != 0x0f) {
			int index = atoi((const char *)p + 1);

			sys_put_le16(d->files[index].first, p + 26);
		}
	}

	/* Root: label, Spotlight opt-out, SAVES, ROMs. */
	memset(d->root, 0, sizeof(d->root));
	e = d->root;
	memcpy(e, "BLIKACHU   ", 11);
	e[11] = 0x08;
	e += 32;
	e = dir_entry(e, d->root + sizeof(d->root), MAX_FILES, ".metadata_never_index",
		      0x22, 0, 0);
	e = dir_entry(e, d->root + sizeof(d->root), d->saves_dir, "SAVES", 0x10,
		      d->files[d->saves_dir].first, 0);
	for (int i = 0; i < d->count; i++) {
		if (d->files[i].source == SRC_ROM) {
			e = dir_entry(e, d->root + sizeof(d->root), i, d->files[i].name, 0x20,
				      d->files[i].first, d->files[i].size);
		}
	}
}

/* ---- base image ---- */

static void boot_sector(uint8_t *b)
{
	memset(b, 0, SECTOR);
	memcpy(b, "\xeb\x3c\x90" "BLIKACHU", 11);
	sys_put_le16(SECTOR, b + 11);
	b[13] = SPC;
	sys_put_le16(RESERVED, b + 14);
	b[16] = 2;
	sys_put_le16(ROOT_ENTRIES, b + 17);
	if (d->total_sectors < 0x10000) {
		sys_put_le16(d->total_sectors, b + 19);
	} else {
		sys_put_le32(d->total_sectors, b + 32);
	}
	b[21] = 0xf8;
	sys_put_le16(d->fat_sectors, b + 22);
	sys_put_le16(32, b + 24);
	sys_put_le16(64, b + 26);
	b[36] = 0x80;
	b[38] = 0x29;
	sys_put_le32(0xb11ac400, b + 39);
	memcpy(b + 43, "BLIKACHU   FAT16   ", 19);
	b[510] = 0x55;
	b[511] = 0xaa;
}

static const struct vfile *file_at(uint32_t cluster)
{
	int lo = 0, hi = d->count - 1;

	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		const struct vfile *f = &d->files[mid];

		if (!f->clusters || cluster < f->first) {
			/* Empty files sort by listing order; search them linearly. */
			if (!f->clusters) {
				break;
			}
			hi = mid - 1;
		} else if (cluster >= f->first + f->clusters) {
			lo = mid + 1;
		} else {
			return f;
		}
	}
	for (int i = 0; i < d->count; i++) {
		const struct vfile *f = &d->files[i];

		if (f->clusters && cluster >= f->first && cluster < f->first + f->clusters) {
			return f;
		}
	}
	return NULL;
}

static void fat_sector(uint32_t index, uint8_t *b)
{
	for (int i = 0; i < SECTOR / 2; i++) {
		uint32_t c = index * (SECTOR / 2) + i;
		uint16_t v = 0;
		const struct vfile *f;

		if (c < 2) {
			v = c ? 0xffff : 0xfff8;
		} else if (c < d->total_clusters + 2 && (f = file_at(c))) {
			v = c + 1 < f->first + f->clusters ? c + 1 : 0xffff;
		}
		sys_put_le16(v, b + 2 * i);
	}
}

static void data_sector(uint32_t sector, uint8_t *b)
{
	uint32_t rel = sector - d->data_start;
	uint32_t cluster = rel / SPC + 2;
	const struct vfile *f = file_at(cluster);
	size_t off;

	memset(b, 0, SECTOR);
	if (!f) {
		return;
	}
	off = (size_t)(cluster - f->first) * CLUSTER + (rel % SPC) * SECTOR;
	if (f->source == SRC_DIR) {
		if (off < sizeof(d->saves)) {
			memcpy(b, d->saves + off, SECTOR);
		}
		return;
	}
	if (off >= f->size) {
		return;
	}
	if (f->source == SRC_ROM) {
		memcpy(b, f->xip + off, MIN(SECTOR, f->size - off));
		return;
	}
	/* Saves are read through LittleFS; keep the last one open. */
	int index = f - d->files;

	if (save_open != index) {
		char path[NAME_MAX_LEN + sizeof(SAVES_PATH)];

		if (save_open >= 0) {
			fs_close(&save_file);
			save_open = -1;
		}
		snprintf(path, sizeof(path), SAVES_PATH "/%s", f->name);
		fs_file_t_init(&save_file);
		if (fs_open(&save_file, path, FS_O_READ)) {
			return;
		}
		save_open = index;
	}
	if (!fs_seek(&save_file, off, FS_SEEK_SET)) {
		(void)fs_read(&save_file, b, MIN(SECTOR, f->size - off));
	}
}

static void base_sector(uint32_t sector, uint8_t *b)
{
	if (sector == 0) {
		boot_sector(b);
	} else if (sector < d->fat_start) {
		memset(b, 0, SECTOR);
	} else if (sector < d->root_start) {
		fat_sector((sector - d->fat_start) % d->fat_sectors, b);
	} else if (sector < d->data_start) {
		memcpy(b, d->root + (sector - d->root_start) * SECTOR, SECTOR);
	} else {
		data_sector(sector, b);
	}
}

/* ---- write cache ---- */

static uint32_t *find(uint32_t sector)
{
	uint32_t h = (sector * 2654435761u) & (HASH_SIZE - 1);

	while (d->keys[h] && d->keys[h] != sector + 1) {
		h = (h + 1) & (HASH_SIZE - 1);
	}
	return &d->keys[h];
}

static void read_sector(uint32_t sector, uint8_t *b)
{
	uint32_t *k = find(sector);

	if (*k) {
		memcpy(b, d->cache[d->slots[k - d->keys]], SECTOR);
	} else {
		base_sector(sector, b);
	}
}

static int write_sector(uint32_t sector, const uint8_t *b)
{
	uint32_t *k = find(sector);

	if (!*k) {
		if (d->used == d->capacity) {
			return -ENOSPC;
		}
		*k = sector + 1;
		d->slots[k - d->keys] = d->used++;
	}
	memcpy(d->cache[d->slots[k - d->keys]], b, SECTOR);
	return 0;
}

static bool cluster_written(uint32_t cluster)
{
	uint32_t s = d->data_start + (cluster - 2) * SPC;

	for (int i = 0; i < SPC; i++) {
		if (*find(s + i)) {
			return true;
		}
	}
	return false;
}

/* ---- disk driver ---- */

static int vd_init(struct disk_info *disk)
{
	ARG_UNUSED(disk);
	return 0;
}

static int vd_status(struct disk_info *disk)
{
	ARG_UNUSED(disk);
	return d ? DISK_STATUS_OK : DISK_STATUS_NOMEDIA;
}

static int vd_read(struct disk_info *disk, uint8_t *buf, uint32_t sector, uint32_t count)
{
	ARG_UNUSED(disk);
	k_mutex_lock(&lock, K_FOREVER);
	if (!d || sector + count > d->total_sectors) {
		k_mutex_unlock(&lock);
		return -EIO;
	}
	for (uint32_t i = 0; i < count; i++) {
		read_sector(sector + i, buf + i * SECTOR);
	}
	k_mutex_unlock(&lock);
	return 0;
}

static int vd_write(struct disk_info *disk, const uint8_t *buf, uint32_t sector, uint32_t count)
{
	int rc = 0;

	ARG_UNUSED(disk);
	k_mutex_lock(&lock, K_FOREVER);
	if (!d || sector + count > d->total_sectors) {
		rc = -EIO;
	}
	for (uint32_t i = 0; !rc && i < count; i++) {
		rc = write_sector(sector + i, buf + i * SECTOR);
	}
	k_mutex_unlock(&lock);
	if (rc == -ENOSPC) {
		LOG_WRN("write cache full");
	}
	return rc;
}

static int vd_ioctl(struct disk_info *disk, uint8_t cmd, void *buf)
{
	ARG_UNUSED(disk);
	switch (cmd) {
	case DISK_IOCTL_GET_SECTOR_COUNT:
		*(uint32_t *)buf = d ? d->total_sectors : 0;
		return 0;
	case DISK_IOCTL_GET_SECTOR_SIZE:
		*(uint32_t *)buf = SECTOR;
		return 0;
	case DISK_IOCTL_GET_ERASE_BLOCK_SZ:
		*(uint32_t *)buf = 1;
		return 0;
	case DISK_IOCTL_CTRL_SYNC:
	case DISK_IOCTL_CTRL_INIT:
	case DISK_IOCTL_CTRL_DEINIT:
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct disk_operations ops = {
	.init = vd_init,
	.status = vd_status,
	.read = vd_read,
	.write = vd_write,
	.ioctl = vd_ioctl,
};
static struct disk_info info = {.name = DISK_NAME, .ops = &ops};

static int vd_register(void)
{
	return disk_access_register(&info);
}
SYS_INIT(vd_register, APPLICATION, 50);
USBD_DEFINE_MSC_LUN(vfat, DISK_NAME, "BLikachu", "Pocket", "1.00");

void usbd_msc_on_eject(const char *disk)
{
	if (!strcmp(disk, DISK_NAME)) {
		LOG_INF("ejected by the computer");
		atomic_set(&ejected, 1);
	}
}

/* ---- import on eject ---- */

struct found {
	char name[NAME_MAX_LEN];
	uint32_t first, size;
};

static uint16_t fat_next(uint32_t cluster)
{
	uint8_t b[SECTOR];
	uint32_t off = cluster * 2;

	read_sector(d->fat_start + off / SECTOR, b);
	return sys_get_le16(b + off % SECTOR);
}

/* Visit directory entries (long names assembled) of a directory held in the
 * root region (first == 0) or in a cluster chain. */
static int read_dir(uint32_t first, struct found *out, int max, bool want_dirs)
{
	uint8_t b[SECTOR];
	char lfn[NAME_MAX_LEN] = "";
	int n = 0;
	uint32_t cluster = first, sector = 0;
	uint32_t limit = first ? 64 * SPC : ROOT_SECTORS;

	for (uint32_t i = 0; i < limit; i++) {
		if (first) {
			if (i && i % SPC == 0) {
				cluster = fat_next(cluster);
				if (cluster < 2 || cluster >= 0xfff8) {
					break;
				}
			}
			sector = d->data_start + (cluster - 2) * SPC + i % SPC;
		} else {
			sector = d->root_start + i;
		}
		read_sector(sector, b);
		for (int j = 0; j < SECTOR; j += 32) {
			uint8_t *e = b + j;

			if (e[0] == 0) {
				return n;
			}
			if (e[0] == 0xe5) {
				lfn[0] = '\0';
				continue;
			}
			if (e[11] == 0x0f) {
				static const uint8_t pos[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22,
								24, 28, 30};
				int part = (e[0] & 0x1f) - 1;

				if (e[0] & 0x40) {
					memset(lfn, 0, sizeof(lfn));
				}
				for (int k = 0; k < 13; k++) {
					uint16_t ch = sys_get_le16(e + pos[k]);
					int at = part * 13 + k;

					if (ch && ch != 0xffff && at < NAME_MAX_LEN - 1) {
						lfn[at] = ch < 0x80 ? ch : '_';
					}
				}
				continue;
			}
			if ((e[11] & 0x08) || ((e[11] & 0x10) && !want_dirs) ||
			    (!(e[11] & 0x10) && want_dirs) || n == max) {
				lfn[0] = '\0';
				continue;
			}
			struct found *f = &out[n++];

			if (lfn[0]) {
				snprintf(f->name, sizeof(f->name), "%s", lfn);
			} else {
				/* 8.3 only: "NAME.EXT" in lower case. */
				int k = 0;

				for (int c = 0; c < 8 && e[c] != ' '; c++) {
					f->name[k++] = tolower(e[c]);
				}
				if (e[8] != ' ') {
					f->name[k++] = '.';
					for (int c = 8; c < 11 && e[c] != ' '; c++) {
						f->name[k++] = tolower(e[c]);
					}
				}
				f->name[k] = '\0';
			}
			f->first = sys_get_le16(e + 26);
			f->size = sys_get_le32(e + 28);
			lfn[0] = '\0';
		}
	}
	return n;
}

/* Stream a file's cluster chain into `sink`. */
static int copy_chain(const struct found *f, int (*sink)(const uint8_t *, size_t, void *),
		      void *ctx)
{
	uint8_t b[SECTOR];
	uint32_t cluster = f->first;
	uint32_t left = f->size;
	int rc = 0;

	while (left && !rc) {
		if (cluster < 2 || cluster >= d->total_clusters + 2) {
			return -EIO;
		}
		for (int i = 0; i < SPC && left && !rc; i++) {
			size_t n = MIN(left, SECTOR);

			read_sector(d->data_start + (cluster - 2) * SPC + i, b);
			rc = sink(b, n, ctx);
			left -= n;
		}
		cluster = fat_next(cluster);
	}
	return rc;
}

static int rom_sink(const uint8_t *data, size_t len, void *ctx)
{
	ARG_UNUSED(ctx);
	return storage_rom_stream_write(data, len);
}

static int file_sink(const uint8_t *data, size_t len, void *ctx)
{
	return fs_write(ctx, data, len) == (ssize_t)len ? 0 : -EIO;
}

static bool unchanged(const struct found *f, const struct vfile *v)
{
	if (f->first != v->first || f->size != v->size) {
		return false;
	}
	for (uint32_t c = 0; c < v->clusters; c++) {
		if (cluster_written(v->first + c)) {
			return false;
		}
	}
	return true;
}

static const struct vfile *original(const char *name, uint8_t source)
{
	for (int i = 0; i < d->count; i++) {
		if (d->files[i].source == source && !strcmp(d->files[i].name, name)) {
			return &d->files[i];
		}
	}
	return NULL;
}

static bool listed(const struct found *list, int n, const char *name)
{
	for (int i = 0; i < n; i++) {
		if (!strcmp(list[i].name, name)) {
			return true;
		}
	}
	return false;
}

static void import_rom(const struct found *f, struct usb_drive_result *res)
{
	char path[NAME_MAX_LEN + sizeof(STORAGE_MOUNT_POINT)];
	int rc;

	snprintf(path, sizeof(path), STORAGE_MOUNT_POINT "/%s", f->name);
	rc = storage_rom_stream_begin(path, f->size);
	if (!rc) {
		rc = copy_chain(f, rom_sink, NULL);
		if (rc) {
			storage_rom_stream_abort();
		} else {
			rc = storage_rom_stream_finish();
		}
	}
	LOG_INF("import %s (%u bytes): %d", f->name, f->size, rc);
	rc ? res->failed++ : res->imported++;
}

static void import_save(const struct found *f, struct usb_drive_result *res)
{
	char path[NAME_MAX_LEN + sizeof(SAVES_PATH)];
	struct fs_file_t file;
	int rc;

	snprintf(path, sizeof(path), SAVES_PATH "/%s", f->name);
	fs_file_t_init(&file);
	rc = fs_open(&file, path, FS_O_CREATE | FS_O_WRITE | FS_O_TRUNC);
	if (!rc) {
		rc = copy_chain(f, file_sink, &file);
		int close_rc = fs_close(&file);

		rc = rc ? rc : close_rc;
	}
	LOG_INF("import save %s: %d", f->name, rc);
	rc ? res->failed++ : res->imported++;
}

static void import(struct usb_drive_result *res, struct found *root, struct found *saves)
{
	int nroot = read_dir(0, root, MAX_FILES, false);
	int nsaves = 0;
	struct found dirs[8];
	int ndirs = read_dir(0, dirs, ARRAY_SIZE(dirs), true);

	for (int i = 0; i < ndirs; i++) {
		if (!strcasecmp(dirs[i].name, "SAVES") && dirs[i].first) {
			nsaves = read_dir(dirs[i].first, saves, MAX_FILES, false);
		}
	}
	/* Additions and changes first: a renamed file still reads from the
	 * extent of its old name. */
	for (int i = 0; i < nroot; i++) {
		const struct vfile *v = original(root[i].name, SRC_ROM);

		if (root[i].name[0] == '.' || !emu_content_extension_supported(root[i].name)) {
			res->skipped += root[i].name[0] != '.';
			continue;
		}
		if (!v || !unchanged(&root[i], v)) {
			import_rom(&root[i], res);
		}
	}
	for (int i = 0; i < nsaves; i++) {
		const struct vfile *v = original(saves[i].name, SRC_SAVE);

		if (saves[i].name[0] != '.' && (!v || !unchanged(&saves[i], v))) {
			import_save(&saves[i], res);
		}
	}
	for (int i = 0; i < d->count; i++) {
		const struct vfile *v = &d->files[i];
		char path[NAME_MAX_LEN + sizeof(SAVES_PATH)];

		if (v->source == SRC_ROM && !listed(root, nroot, v->name)) {
			snprintf(path, sizeof(path), STORAGE_MOUNT_POINT "/%s", v->name);
		} else if (v->source == SRC_SAVE && !listed(saves, nsaves, v->name)) {
			snprintf(path, sizeof(path), SAVES_PATH "/%s", v->name);
		} else {
			continue;
		}
		storage_guard_lock();
		int rc = fs_unlink(path);

		storage_guard_unlock();
		LOG_INF("delete %s: %d", path, rc);
		rc ? res->failed++ : res->deleted++;
	}
}

/* ---- control ---- */

int usb_drive_start(void)
{
	size_t room;

	if (d) {
		return -EALREADY;
	}
	if (storage_mount()) {
		return -EIO;
	}
	uint8_t *ws = lr_workspace_claim(LR_WORKSPACE_STAGING);

	if (!ws) {
		return -EBUSY;
	}
	k_mutex_lock(&lock, K_FOREVER);
	d = (struct drive *)ws;
	memset(d, 0, sizeof(*d));
	room = LR_WORKSPACE_BYTES - sizeof(*d);
	d->capacity = MIN(room / SECTOR, NO_SLOT);
	list_files();
	build((d->capacity - META_SLACK) * SECTOR);
	atomic_set(&ejected, 0);
	k_mutex_unlock(&lock);
	usbd_msc_set_medium(DISK_NAME, true);
	LOG_INF("USB drive: %d files, %u clusters, %u KiB write cache", d->count,
		d->total_clusters, d->capacity / 2);
	return 0;
}

bool usb_drive_active(void)
{
	return d != NULL;
}

bool usb_drive_ejected(void)
{
	return atomic_get(&ejected) != 0;
}

int usb_drive_finish(struct usb_drive_result *res)
{
	/* Directory listings for the import live in the now unused part of
	 * the cache area. */
	static struct found *root, *saves;

	memset(res, 0, sizeof(*res));
	if (!d) {
		return -EINVAL;
	}
	usbd_msc_set_medium(DISK_NAME, false);
	k_mutex_lock(&lock, K_FOREVER);
	if (save_open >= 0) {
		fs_close(&save_file);
		save_open = -1;
	}
	if ((d->capacity - d->used) * SECTOR < 2 * MAX_FILES * sizeof(struct found)) {
		root = saves = NULL;
	} else {
		root = (struct found *)d->cache[d->used];
		saves = root + MAX_FILES;
	}
	uint32_t written = d->used;

	if (root && d->used) {
		import(res, root, saves);
	} else if (d->used) {
		res->failed++;
	}
	d = NULL;
	k_mutex_unlock(&lock);
	lr_workspace_release(LR_WORKSPACE_STAGING);
	menu_refresh();
	LOG_INF("USB drive done (%u sectors written): %d imported, %d deleted, %d skipped, "
		"%d failed", written, res->imported, res->deleted, res->skipped, res->failed);
	return 0;
}

static int cmd_usbdrive_start(const struct shell *sh, size_t argc, char **argv)
{
	int rc = usb_drive_start();

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "start: %d", rc);
	return rc;
}

static int cmd_usbdrive_finish(const struct shell *sh, size_t argc, char **argv)
{
	struct usb_drive_result res;
	int rc = usb_drive_finish(&res);

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "finish: %d (imported %d, deleted %d, skipped %d, failed %d)", rc,
		    res.imported, res.deleted, res.skipped, res.failed);
	return rc;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_usbdrive,
	SHELL_CMD(start, NULL, "present ROMs and saves as a USB drive", cmd_usbdrive_start),
	SHELL_CMD(finish, NULL, "remove the drive and apply changes", cmd_usbdrive_finish),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(usbdrive, &sub_usbdrive, "Generated FAT drive over USB", NULL);
