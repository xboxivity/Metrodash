#include "discdlc.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

// The package's layout, as iso2god.c writes it: the data in blocks of 4 KiB, in files of 0xA1C4 of them; each file starts with
// a hash block of its own, and each run of 0xCC data blocks has another before it.
enum {
	SECTOR_BYTES = 0x800,
	BLOCK_BYTES = 0x1000,
	BLOCKS_PER_PART = 0xA1C4,
	BLOCKS_PER_SUBPART = 0xCC,
	COPY_BYTES = 64 * BLOCK_BYTES,
	MAX_TABLE_BYTES = 1024 * 1024,
};

typedef struct {
	const char *data_dir;
	// The data file that is open, and which it is.
	int fd, part;
} Package;

// Reads len bytes at offset of the disc's file system.
static bool package_read(Package *package, uint64_t offset, uint8_t *out, size_t len)
{
	while (len) {
		const uint64_t block = offset / BLOCK_BYTES;
		const int part = (int)(block / BLOCKS_PER_PART);
		const uint32_t in_part = (uint32_t)(block % BLOCKS_PER_PART);
		const uint32_t within = (uint32_t)(offset % BLOCK_BYTES);
		if (part != package->part) {
			char path[300];
			if (package->fd >= 0)
				close(package->fd);
			package->part = -1;
			package->fd = -1;
			if (part > 9999 || snprintf(path, sizeof path, "%s/Data%04d", package->data_dir, part) >= (int)sizeof path)
				return false;
			package->fd = open(path, O_RDONLY);
			if (package->fd < 0)
				return false;
			package->part = part;
		}
		// The file's hash block, the whole runs before this one with theirs, this run's, and the blocks before this one.
		const uint32_t at = BLOCK_BYTES + (in_part / BLOCKS_PER_SUBPART) * (BLOCK_BYTES * (BLOCKS_PER_SUBPART + 1)) + BLOCK_BYTES +
			(in_part % BLOCKS_PER_SUBPART) * BLOCK_BYTES + within;
		// As far as the run goes in one piece.
		size_t want = (size_t)(BLOCKS_PER_SUBPART - in_part % BLOCKS_PER_SUBPART) * BLOCK_BYTES - within;
		if (want > len)
			want = len;
		if (lseek(package->fd, (off_t)at, SEEK_SET) != (off_t)at || read(package->fd, out, want) != (ssize_t)want)
			return false;
		offset += want;
		out += want;
		len -= want;
	}
	return true;
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

typedef struct {
	uint32_t sector, bytes;
	bool folder;
	char name[48];
} Entry;

// A folder's table is a binary tree of entries; this calls each with the ones in it. False if the table can't be read.
static bool folder_walk(Package *package, uint32_t sector, uint32_t bytes, void (*each)(void *context, const Entry *entry),
	void *context)
{
	if (bytes == 0)
		return true;
	if (bytes > MAX_TABLE_BYTES)
		return false;
	uint8_t *const table = malloc(bytes);
	// Entries are on 4-byte boundaries: one mark for each stops a table that points back at itself.
	uint8_t *const seen = calloc(bytes / 4 + 1, 1);
	uint32_t *const stack = malloc((bytes / 4 + 2) * sizeof *stack);
	bool ok = table && seen && stack && package_read(package, (uint64_t)sector * SECTOR_BYTES, table, bytes);
	if (ok) {
		uint32_t depth = 0;
		stack[depth++] = 0;
		seen[0] = 1;
		while (depth) {
			const uint32_t o = stack[--depth];
			if (o + 14 > bytes)
				continue;
			const uint8_t *const e = table + o;
			const uint32_t left = (uint32_t)e[0] | (uint32_t)e[1] << 8, right = (uint32_t)e[2] | (uint32_t)e[3] << 8;
			const uint32_t n = e[13];
			if (left == 0xFFFF)
				continue;
			Entry entry;
			if (n > 0 && n < sizeof entry.name && o + 14 + n <= bytes) {
				entry.sector = le32(e + 4);
				entry.bytes = le32(e + 8);
				entry.folder = (e[12] & 0x10) != 0;
				memcpy(entry.name, e + 14, n);
				entry.name[n] = 0;
				each(context, &entry);
			}
			const uint32_t children[2] = { left * 4, right * 4 };
			for (int c = 0; c < 2; c++)
				if (children[c] && children[c] < bytes && !seen[children[c] / 4]) {
					seen[children[c] / 4] = 1;
					stack[depth++] = children[c];
				}
		}
	}
	free(table);
	free(seen);
	free(stack);
	return ok;
}

typedef struct {
	const char *want;
	Entry found;
	bool there;
} Find;

static void find_each(void *context, const Entry *entry)
{
	Find *const find = context;
	if (entry->folder && strcasecmp(entry->name, find->want) == 0) {
		find->found = *entry;
		find->there = true;
	}
}

// Folders and files of one level, held to be gone through after the table is let go.
typedef struct {
	int count;
	Entry entries[DISCDLC_MAX];
} Level;

static void level_each(void *context, const Entry *entry)
{
	Level *const level = context;
	if (level->count < DISCDLC_MAX)
		level->entries[level->count++] = *entry;
}

static bool is_hex8_name(const char *s)
{
	return strlen(s) == 8 && strspn(s, "0123456789abcdefABCDEF") == 8;
}

// A package's file name: letters and digits only, so that it can't lead anywhere else.
static bool is_package_name(const char *s)
{
	const size_t n = strlen(s);
	return n > 0 && n <= 42 && strspn(s, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") == n;
}

bool discdlc_list(const char *data_dir, DiscDlcList *list)
{
	list->count = 0;
	list->bytes = 0;
	Package package = { data_dir, -1, -1 };
	uint8_t descriptor[28];
	bool ok = package_read(&package, 0x20 * SECTOR_BYTES, descriptor, sizeof descriptor) &&
		memcmp(descriptor, "MICROSOFT*XBOX*MEDIA", 20) == 0;
	uint32_t sector = ok ? le32(descriptor + 20) : 0, bytes = ok ? le32(descriptor + 24) : 0;
	static const char *const path[2] = { "content", "0000000000000000" };
	for (int i = 0; ok && i < 2; i++) {
		Find find = { .want = path[i] };
		ok = folder_walk(&package, sector, bytes, find_each, &find);
		if (!ok || !find.there) {
			// No such folder: a disc with nothing of this kind.
			if (package.fd >= 0)
				close(package.fd);
			return ok;
		}
		sector = find.found.sector;
		bytes = find.found.bytes;
	}
	Level *const levels = malloc(3 * sizeof *levels);
	ok = ok && levels;
	if (ok) {
		Level *const titles = &levels[0], *const types = &levels[1], *const files = &levels[2];
		titles->count = 0;
		ok = folder_walk(&package, sector, bytes, level_each, titles);
		for (int t = 0; ok && t < titles->count; t++) {
			const Entry *const title = &titles->entries[t];
			if (!title->folder || !is_hex8_name(title->name))
				continue;
			types->count = 0;
			ok = folder_walk(&package, title->sector, title->bytes, level_each, types);
			for (int y = 0; ok && y < types->count; y++) {
				const Entry *const type = &types->entries[y];
				if (!type->folder || !is_hex8_name(type->name))
					continue;
				files->count = 0;
				ok = folder_walk(&package, type->sector, type->bytes, level_each, files);
				for (int f = 0; ok && f < files->count && list->count < DISCDLC_MAX; f++) {
					const Entry *const file = &files->entries[f];
					if (file->folder || !is_package_name(file->name))
						continue;
					DiscDlcFile *const out = &list->files[list->count++];
					out->offset = (uint64_t)file->sector * SECTOR_BYTES;
					out->bytes = file->bytes;
					snprintf(out->relative, sizeof out->relative, "%.8s/%.8s/%.42s", title->name, type->name, file->name);
					list->bytes += file->bytes;
				}
			}
		}
	}
	free(levels);
	if (package.fd >= 0)
		close(package.fd);
	return ok;
}

int discdlc_extract(const char *data_dir, const DiscDlcFile *file, const char *path, volatile uint64_t *done,
	const volatile bool *cancel, char *message, int message_bytes)
{
	uint8_t *const buffer = malloc(COPY_BYTES);
	if (!buffer) {
		snprintf(message, (size_t)message_bytes, "Out of memory");
		return -1;
	}
	const int out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (out < 0) {
		snprintf(message, (size_t)message_bytes, "Can't write on the hard drive (error %d)", errno);
		free(buffer);
		return -1;
	}
	Package package = { data_dir, -1, -1 };
	int result = 0;
	uint64_t at = 0;
	while (result == 0 && at < file->bytes) {
		const size_t want = file->bytes - at < COPY_BYTES ? (size_t)(file->bytes - at) : COPY_BYTES;
		if (*cancel) {
			result = -2;
		} else if (!package_read(&package, file->offset + at, buffer, want)) {
			snprintf(message, (size_t)message_bytes, "Reading the game's package failed");
			result = -1;
		} else if (write(out, buffer, want) != (ssize_t)want) {
			snprintf(message, (size_t)message_bytes, errno == ENOSPC ? "The hard drive is full" : "Writing failed (error %d)", errno);
			result = -1;
		} else {
			at += want;
			*done += want;
		}
	}
	if (package.fd >= 0)
		close(package.fd);
	close(out);
	free(buffer);
	return result;
}
