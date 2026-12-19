#include "iso2god.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "god_template.h"

enum {
	SECTOR_BYTES = 0x800,
	BLOCK_BYTES = 0x1000,
	BLOCKS_PER_PART = 0xA1C4,
	BLOCKS_PER_SUBPART = 0xCC,
	SUBPARTS_PER_PART = 0xCB,
	SUBPART_BYTES = BLOCK_BYTES * BLOCKS_PER_SUBPART,
	PART_FULL_BYTES = BLOCK_BYTES * 0xA290,
	MAX_DIR_BYTES = 8 * 1024 * 1024,
	MAX_DIR_DEPTH = 16,
	MAX_FOLDERS = 65536,
};

// ---- SHA-1

typedef struct {
	uint32_t h[5];
	uint64_t length;
	uint8_t block[64];
	size_t used;
} Sha1;

static uint32_t rotl(uint32_t v, int n)
{
	return (v << n) | (v >> (32 - n));
}

static void sha1_block(Sha1 *s, const uint8_t *p)
{
	uint32_t w[80];
	for (int i = 0; i < 16; i++)
		w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
	for (int i = 16; i < 80; i++)
		w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
	for (int i = 0; i < 80; i++) {
		uint32_t f, k;
		if (i < 20) {
			f = (b & c) | (~b & d);
			k = 0x5A827999;
		} else if (i < 40) {
			f = b ^ c ^ d;
			k = 0x6ED9EBA1;
		} else if (i < 60) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8F1BBCDC;
		} else {
			f = b ^ c ^ d;
			k = 0xCA62C1D6;
		}
		const uint32_t t = rotl(a, 5) + f + e + k + w[i];
		e = d;
		d = c;
		c = rotl(b, 30);
		b = a;
		a = t;
	}
	s->h[0] += a;
	s->h[1] += b;
	s->h[2] += c;
	s->h[3] += d;
	s->h[4] += e;
}

static void sha1_init(Sha1 *s)
{
	s->h[0] = 0x67452301;
	s->h[1] = 0xEFCDAB89;
	s->h[2] = 0x98BADCFE;
	s->h[3] = 0x10325476;
	s->h[4] = 0xC3D2E1F0;
	s->length = 0;
	s->used = 0;
}

static void sha1_update(Sha1 *s, const uint8_t *data, size_t n)
{
	s->length += n;
	if (s->used) {
		const size_t take = 64 - s->used < n ? 64 - s->used : n;
		memcpy(s->block + s->used, data, take);
		s->used += take;
		data += take;
		n -= take;
		if (s->used < 64)
			return;
		sha1_block(s, s->block);
		s->used = 0;
	}
	while (n >= 64) {
		sha1_block(s, data);
		data += 64;
		n -= 64;
	}
	if (n) {
		memcpy(s->block, data, n);
		s->used = n;
	}
}

static void sha1_final(Sha1 *s, uint8_t out[20])
{
	const uint64_t bits = s->length * 8;
	static const uint8_t pad = 0x80;
	static const uint8_t zero = 0;
	sha1_update(s, &pad, 1);
	while (s->used != 56)
		sha1_update(s, &zero, 1);
	uint8_t tail[8];
	for (int i = 0; i < 8; i++)
		tail[i] = (uint8_t)(bits >> (56 - 8 * i));
	sha1_update(s, tail, 8);
	for (int i = 0; i < 5; i++) {
		out[i * 4] = (uint8_t)(s->h[i] >> 24);
		out[i * 4 + 1] = (uint8_t)(s->h[i] >> 16);
		out[i * 4 + 2] = (uint8_t)(s->h[i] >> 8);
		out[i * 4 + 3] = (uint8_t)s->h[i];
	}
}

static void sha1(const uint8_t *data, size_t n, uint8_t out[20])
{
	Sha1 s;
	sha1_init(&s);
	sha1_update(&s, data, n);
	sha1_final(&s, out);
}

// ---- the disc image

static uint32_t le16(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int fail(Iso2GodProgress *progress, const char *message)
{
	snprintf(progress->message, sizeof progress->message, "%s", message);
	return -1;
}

typedef struct {
	const Iso2GodSource *source;
	uint64_t root_offset;
	uint32_t root_sector, root_size;
	uint32_t folders;
	// What the directory walk found: the furthest byte any entry reaches, and default.xex.
	uint64_t max_extent;
	bool have_xex, have_xbe;
	uint32_t xex_sector, xex_size;
	uint32_t xbe_sector, xbe_size;
	bool failed;
} Image;

// Where the data volume starts: the first of the four known places with the volume's mark.
static bool image_locate(Image *image)
{
	static const uint64_t offsets[] = { 0, 0xFD90000, 0x18300000, 0x2080000 };
	for (size_t i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
		uint8_t descriptor[28];
		const int64_t got = image->source->read(image->source->context, 0x20 * SECTOR_BYTES + offsets[i], descriptor, sizeof descriptor);
		if (got == (int64_t)sizeof descriptor && !memcmp(descriptor, "MICROSOFT*XBOX*MEDIA", 20)) {
			image->root_offset = offsets[i];
			image->root_sector = le32(descriptor + 20);
			image->root_size = le32(descriptor + 24);
			return true;
		}
	}
	return false;
}

// Walks a directory table and the ones in it, as iso2god-rs's reader does: sector by sector, each sector's entries until a
// padding one or an empty one.
static void walk_directory(Image *image, uint32_t sector, uint32_t size, int depth)
{
	// A damaged image whose folders point back at each other would be walked without end.
	if (++image->folders > MAX_FOLDERS) {
		image->failed = true;
		return;
	}
	if (depth > MAX_DIR_DEPTH || size == 0 || size > MAX_DIR_BYTES) {
		if (size > MAX_DIR_BYTES)
			image->failed = true;
		return;
	}
	const uint32_t sectors = (size + SECTOR_BYTES - 1) / SECTOR_BYTES;
	const size_t bytes = (size_t)sectors * SECTOR_BYTES;
	uint8_t *const table = calloc(bytes + 16, 1);
	if (!table) {
		image->failed = true;
		return;
	}
	const uint64_t at = image->root_offset + (uint64_t)sector * SECTOR_BYTES;
	if (image->source->read(image->source->context, at, table, bytes) < 0) {
		free(table);
		image->failed = true;
		return;
	}
	for (uint32_t s = 0; s < sectors; s++) {
		size_t pos = (size_t)s * SECTOR_BYTES;
		for (;;) {
			if (pos + 14 > bytes)
				break;
			const uint32_t left = le16(table + pos), right = le16(table + pos + 2);
			// The padding at a sector's end is all ones (or zeros). An entry with an empty file or folder is a real one: the
			// entries after it, default.xex perhaps, still count.
			if (left == 0xFFFF && right == 0xFFFF)
				break;
			const uint32_t entry_sector = le32(table + pos + 4), entry_size = le32(table + pos + 8);
			const uint8_t attributes = table[pos + 12], name_length = table[pos + 13];
			if (name_length == 0 || pos + 14 + name_length > bytes)
				break;
			const uint8_t *const name = table + pos + 14;
			pos = (pos + 14 + name_length + 3) & ~(size_t)3;
			const uint64_t extent = (uint64_t)entry_sector * SECTOR_BYTES + entry_size;
			if (entry_size != 0 && extent > image->max_extent)
				image->max_extent = extent;
			if (attributes & 0x10) {
				walk_directory(image, entry_sector, entry_size, depth + 1);
			} else if (depth == 0 && name_length == 11 && !strncasecmp((const char *)name, "default.xex", 11)) {
				image->have_xex = true;
				image->xex_sector = entry_sector;
				image->xex_size = entry_size;
			} else if (depth == 0 && name_length == 11 && !strncasecmp((const char *)name, "default.xbe", 11)) {
				image->have_xbe = true;
				image->xbe_sector = entry_sector;
				image->xbe_size = entry_size;
			}
		}
	}
	free(table);
}

typedef struct {
	uint32_t media_id, version, base_version, title_id;
	uint8_t platform, executable_type, disc_number, disc_count;
	// What a package is of: 0x7000 for a 360 game; 0x5000 for an original Xbox one, which has no media ID (name_id, its title
	// ID, names the files instead, and media_id, which goes in the header, is 0).
	uint32_t content_type, name_id;
} ExecutionInfo;

static int read_execution_info(const Image *image, ExecutionInfo *info, Iso2GodProgress *progress)
{
	enum { HEADER_READ = 0x4000 };
	uint8_t *const header = calloc(HEADER_READ, 1);
	if (!header)
		return fail(progress, "Out of memory");
	const uint64_t at = image->root_offset + (uint64_t)image->xex_sector * SECTOR_BYTES;
	const int64_t got = image->source->read(image->source->context, at, header, HEADER_READ);
	int result = -1;
	if (got < 0x20 || memcmp(header, "XEX2", 4)) {
		fail(progress, "default.xex isn't an Xbox 360 executable");
	} else {
		const uint32_t count = be32(header + 0x14);
		char why[80];
		snprintf(why, sizeof why, "not in %u headers (%d read)", (unsigned)count, (int)got);
		for (uint32_t i = 0; i < count && 0x18 + i * 8 + 8 <= (uint32_t)got; i++) {
			if (be32(header + 0x18 + i * 8) != 0x00040006)
				continue;
			// The block can be anywhere in the file's header, past what was read here: it is fetched from where it is.
			const uint32_t offset = be32(header + 0x18 + i * 8 + 4);
			uint8_t p[20];
			if ((uint64_t)offset + sizeof p > image->xex_size ||
				image->source->read(image->source->context, at + offset, p, sizeof p) != (int64_t)sizeof p) {
				snprintf(why, sizeof why, "can't read 0x%X of %u", (unsigned)offset, (unsigned)image->xex_size);
				continue;
			}
			info->media_id = be32(p);
			info->version = be32(p + 4);
			info->base_version = be32(p + 8);
			info->title_id = be32(p + 12);
			info->platform = p[16];
			info->executable_type = p[17];
			info->disc_number = p[18];
			info->disc_count = p[19];
			info->content_type = 0x7000;
			info->name_id = info->media_id;
			result = 0;
		}
		if (result != 0)
			snprintf(progress->message, sizeof progress->message, "No title info in default.xex: %.60s", why);
	}
	free(header);
	return result;
}

// An original Xbox game's default.xbe: the title ID is in its certificate, which the header says where to find.
static int read_xbe_info(const Image *image, ExecutionInfo *info, Iso2GodProgress *progress)
{
	enum { XBE_READ = 0x2000 };
	uint8_t *const header = calloc(XBE_READ, 1);
	if (!header)
		return fail(progress, "Out of memory");
	const uint64_t at = image->root_offset + (uint64_t)image->xbe_sector * SECTOR_BYTES;
	const int64_t got = image->source->read(image->source->context, at, header, XBE_READ);
	int result = -1;
	if (got < 0x180 || memcmp(header, "XBEH", 4)) {
		fail(progress, "default.xbe isn't an Xbox executable");
	} else {
		const uint32_t base = le32(header + 0x104), cert = le32(header + 0x118);
		if (cert < base || (uint64_t)(cert - base) + 0x10 > (uint64_t)got || le32(header + (cert - base) + 8) == 0) {
			fail(progress, "No title info in default.xbe");
		} else {
			memset(info, 0, sizeof *info);
			info->title_id = le32(header + (cert - base) + 8);
			info->media_id = 0;
			info->name_id = info->title_id;
			info->content_type = 0x5000;
			info->disc_number = 1;
			info->disc_count = 1;
			result = 0;
		}
	}
	free(header);
	return result;
}

static int image_open(const Iso2GodSource *source, Iso2GodProgress *progress, Image *image, ExecutionInfo *info, uint64_t *data_bytes)
{
	memset(image, 0, sizeof *image);
	image->source = source;
	if (!image_locate(image))
		return fail(progress, "That isn't an Xbox 360 disc image");
	walk_directory(image, image->root_sector, image->root_size, 0);
	if (image->failed)
		return fail(progress, "The disc image's file list couldn't be read");
	if (!image->have_xex && !image->have_xbe)
		return fail(progress, "No default.xex or default.xbe in the image");
	memset(info, 0, sizeof *info);
	if (image->have_xex ? read_execution_info(image, info, progress) != 0 : read_xbe_info(image, info, progress) != 0)
		return -1;
	progress->content_type = info->content_type;
	// The data worth keeping: up to the furthest file, the volume descriptor and the root table included.
	uint64_t used = 0x21 * (uint64_t)SECTOR_BYTES;
	const uint64_t root_end = (uint64_t)image->root_sector * SECTOR_BYTES + image->root_size;
	if (root_end > used)
		used = root_end;
	if (image->max_extent > used)
		used = image->max_extent;
	*data_bytes = used;
	return 0;
}

int iso2god_inspect(const Iso2GodSource *source, Iso2GodProgress *progress, uint32_t *title_id, uint32_t *media_id,
	uint64_t *data_bytes, uint8_t *disc_number, uint8_t *disc_count)
{
	Image image;
	ExecutionInfo info;
	if (image_open(source, progress, &image, &info, data_bytes) != 0)
		return -1;
	*title_id = info.title_id;
	*media_id = info.name_id;
	*disc_number = info.disc_number;
	*disc_count = info.disc_count;
	return 0;
}

// ---- writing the package

static bool write_all(int fd, const void *data, size_t n)
{
	const uint8_t *p = data;
	while (n) {
		const ssize_t put = write(fd, p, n);
		if (put <= 0)
			return false;
		p += put;
		n -= (size_t)put;
	}
	return true;
}

static bool read_all(int fd, void *data, size_t n)
{
	uint8_t *p = data;
	while (n) {
		const ssize_t got = read(fd, p, n);
		if (got <= 0)
			return false;
		p += got;
		n -= (size_t)got;
	}
	return true;
}

static void make_folder(const char *path)
{
	(void)mkdir(path, 0777);
}

// The hashes a table holds: those up to the first one that's all zeros.
static size_t hash_list_length(const uint8_t table[4096])
{
	static const uint8_t zeros[20] = { 0 };
	for (size_t at = 0; at + 20 <= 4096; at += 20)
		if (!memcmp(table + at, zeros, 20))
			return at;
	return 4096;
}

static void put_u16_be(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static void put_u32_be(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void put_u24_be(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 16);
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)v;
}

static void put_u32_le(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

// The name as UTF-16 big-endian with its end mark; only the characters a plain name has, the rest become '?'.
static void put_title(uint8_t *header, size_t offset, const char *title)
{
	size_t i = 0;
	for (; title[i] && i < 63; i++)
		put_u16_be(header + offset + i * 2, (uint8_t)title[i] < 0x80 ? (uint8_t)title[i] : '?');
	put_u16_be(header + offset + i * 2, 0);
}

static int finish_package(const char *data_dir, const char *header_path, const ExecutionInfo *info, const char *title,
	uint64_t block_count, uint64_t part_count, uint64_t last_part_bytes, Iso2GodProgress *progress);

int iso2god_convert(const Iso2GodSource *source, const char *dest_root, const char *title, Iso2GodProgress *progress)
{
	Image image;
	ExecutionInfo info;
	uint64_t data_bytes;
	progress->message[0] = 0;
	if (image_open(source, progress, &image, &info, &data_bytes) != 0)
		return -1;
	// Part of a download or of a split image would install and not run.
	if (image.root_offset + data_bytes > source->size)
		return fail(progress, "The disc image is cut short");
	const uint64_t block_count = (data_bytes + BLOCK_BYTES - 1) / BLOCK_BYTES;
	const uint64_t part_count = (block_count + BLOCKS_PER_PART - 1) / BLOCKS_PER_PART;
	progress->done = 0;
	progress->total = data_bytes;

	char title_dir[320], type_dir[336], data_dir[352], header_path[352];
	snprintf(title_dir, sizeof title_dir, "%s/%08X", dest_root, (unsigned)info.title_id);
	snprintf(type_dir, sizeof type_dir, "%s/%08X", title_dir, (unsigned)info.content_type);
	snprintf(data_dir, sizeof data_dir, "%s/%08X.data", type_dir, (unsigned)info.name_id);
	snprintf(header_path, sizeof header_path, "%s/%08X", type_dir, (unsigned)info.name_id);
	make_folder(dest_root);
	make_folder(title_dir);
	make_folder(type_dir);
	make_folder(data_dir);
	progress->title_id = info.title_id;
	progress->media_id = info.name_id;
	progress->started = true;

	uint8_t *const buffer = malloc(SUBPART_BYTES);
	if (!buffer)
		return fail(progress, "Out of memory");
	uint64_t last_part_bytes = 0;
	int result = 0;
	for (uint64_t part = 0; part < part_count && result == 0; part++) {
		char path[384];
		snprintf(path, sizeof path, "%s/Data%04u", data_dir, (unsigned)part);
		const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
		if (fd < 0) {
			result = fail(progress, "Can't create a data file on the hard drive");
			break;
		}
		uint8_t master[4096];
		size_t master_length = 0;
		memset(master, 0, sizeof master);
		uint64_t written = 0;
		if (!write_all(fd, master, sizeof master)) {
			close(fd);
			result = fail(progress, "Writing to the hard drive failed");
			break;
		}
		written += sizeof master;
		uint64_t at = image.root_offset + part * BLOCKS_PER_PART * (uint64_t)BLOCK_BYTES;
		for (uint32_t sub = 0; sub < SUBPARTS_PER_PART; sub++) {
			if (progress->cancel) {
				result = -2;
				break;
			}
			const int64_t got = source->read(source->context, at, buffer, SUBPART_BYTES);
			if (got < 0) {
				result = fail(progress, "Reading the disc image failed");
				break;
			}
			if (got == 0)
				break;
			uint8_t list[4096];
			size_t list_length = 0;
			memset(list, 0, sizeof list);
			for (int64_t chunk = 0; chunk < got; chunk += BLOCK_BYTES) {
				const size_t length = got - chunk < BLOCK_BYTES ? (size_t)(got - chunk) : BLOCK_BYTES;
				sha1(buffer + chunk, length, list + list_length);
				list_length += 20;
			}
			if (!write_all(fd, list, sizeof list) || !write_all(fd, buffer, (size_t)got)) {
				result = fail(progress, errno == ENOSPC ? "The hard drive is full" : "Writing to the hard drive failed");
				break;
			}
			written += sizeof list + (uint64_t)got;
			sha1(list, sizeof list, master + master_length);
			master_length += 20;
			at += (uint64_t)got;
			progress->done += (uint64_t)got;
			if (got < SUBPART_BYTES)
				break;
		}
		if (result == 0 && (lseek(fd, 0, SEEK_SET) != 0 || !write_all(fd, master, sizeof master)))
			result = fail(progress, "Writing to the hard drive failed");
		close(fd);
		last_part_bytes = written;
	}
	free(buffer);
	if (result != 0)
		return result;
	return finish_package(data_dir, header_path, &info, title, block_count, part_count, last_part_bytes, progress);
}

// What follows the data: the parts' tables chained, and the header file.
static int finish_package(const char *data_dir, const char *header_path, const ExecutionInfo *info, const char *title,
	uint64_t block_count, uint64_t part_count, uint64_t last_part_bytes, Iso2GodProgress *progress)
{
	// Each part's table of hashes ends with the hash of the next part's table, from the last part back to the first.
	uint8_t digest[20];
	for (int64_t part = (int64_t)part_count - 1; part >= 0; part--) {
		char path[384];
		snprintf(path, sizeof path, "%s/Data%04u", data_dir, (unsigned)part);
		const int fd = open(path, O_RDWR);
		uint8_t table[4096];
		if (fd < 0 || !read_all(fd, table, sizeof table)) {
			if (fd >= 0)
				close(fd);
			return fail(progress, "Can't read a data file back");
		}
		if (part != (int64_t)part_count - 1) {
			const size_t length = hash_list_length(table);
			if (length + 20 > sizeof table) {
				close(fd);
				return fail(progress, "A data file's hash table is full");
			}
			memcpy(table + length, digest, 20);
			if (lseek(fd, 0, SEEK_SET) != 0 || !write_all(fd, table, sizeof table)) {
				close(fd);
				return fail(progress, "Writing to the hard drive failed");
			}
		}
		close(fd);
		sha1(table, sizeof table, digest);
	}

	// The header file: the template with this image's numbers in it, and its own hash.
	uint8_t *const header = malloc(sizeof GOD_TEMPLATE);
	if (!header)
		return fail(progress, "Out of memory");
	memcpy(header, GOD_TEMPLATE, sizeof GOD_TEMPLATE);
	put_u24_be(header + 0x0392, (uint32_t)block_count);
	put_u16_be(header + 0x0395, 0);
	put_u32_be(header + 0x0344, info->content_type ? info->content_type : 0x7000);
	put_u32_le(header + 0x03A0, (uint32_t)part_count);
	put_u32_be(header + 0x03A4, (uint32_t)((last_part_bytes + (part_count - 1) * (uint64_t)PART_FULL_BYTES) / 0x100));
	put_u32_be(header + 0x0354, info->media_id);
	put_u32_be(header + 0x0360, info->title_id);
	header[0x0364] = info->platform;
	header[0x0365] = info->executable_type;
	header[0x0366] = info->disc_number;
	header[0x0367] = info->disc_count;
	memcpy(header + 0x037D, digest, 20);
	if (title && title[0]) {
		put_title(header, 0x0411, title);
		put_title(header, 0x1691, title);
	}
	header[0x035B] = 0;
	header[0x035F] = 0;
	header[0x0391] = 0;
	uint8_t header_hash[20];
	sha1(header + 0x0344, 0xACBC, header_hash);
	memcpy(header + 0x032C, header_hash, 20);
	const int fd = open(header_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	const bool wrote = fd >= 0 && write_all(fd, header, sizeof GOD_TEMPLATE);
	if (fd >= 0)
		close(fd);
	free(header);
	if (!wrote)
		return fail(progress, "Can't write the package's header file");
	return 0;
}

// ---- a package from an image read once, from start to end

enum { PART_DATA_BYTES = BLOCK_BYTES * BLOCKS_PER_PART };

// The next len bytes of the stream into buffer: how many, or -1 with progress->message set.
static int64_t stream_fill(const Iso2GodStream *stream, uint8_t *buffer, size_t len, Iso2GodProgress *progress)
{
	size_t total = 0;
	while (total < len) {
		const int64_t got = stream->read(stream->context, buffer + total, len - total, progress->message, sizeof progress->message);
		if (got < 0) {
			if (!progress->message[0])
				return fail(progress, "Reading the disc image failed");
			return -1;
		}
		if (got == 0)
			break;
		total += (size_t)got;
		progress->done += (uint64_t)got;
	}
	return (int64_t)total;
}

// The image's data volume, read back out of the parts written so far.
typedef struct {
	const char *data_dir;
	uint64_t root_offset, bytes;
} Written;

static int64_t written_read(void *context, uint64_t offset, void *buffer, size_t len)
{
	const Written *const w = context;
	if (offset < w->root_offset)
		return 0;
	uint64_t at = offset - w->root_offset;
	size_t total = 0;
	while (total < len && at < w->bytes) {
		const uint32_t part = (uint32_t)(at / PART_DATA_BYTES);
		const uint32_t within = (uint32_t)(at % PART_DATA_BYTES);
		const uint32_t sub = within / SUBPART_BYTES, into = within % SUBPART_BYTES;
		// A part is its table of hashes, then for each subpart that subpart's table and data.
		const uint32_t file_at = 4096 + sub * (4096 + SUBPART_BYTES) + 4096 + into;
		uint64_t room = SUBPART_BYTES - into;
		if (room > w->bytes - at)
			room = w->bytes - at;
		const size_t take = len - total < room ? len - total : (size_t)room;
		char path[384];
		snprintf(path, sizeof path, "%s/Data%04u", w->data_dir, (unsigned)part);
		const int fd = open(path, O_RDONLY);
		const bool got = fd >= 0 && lseek(fd, (off_t)file_at, SEEK_SET) == (off_t)file_at &&
			read_all(fd, (uint8_t *)buffer + total, take);
		if (fd >= 0)
			close(fd);
		if (!got)
			return -1;
		total += take;
		at += take;
	}
	return (int64_t)total;
}

// Writes the image's data volume into data_dir's parts as it comes; root_offset and bytes say where it was and how long.
static int write_stream(const Iso2GodStream *stream, const char *data_dir, uint8_t *buffer, Written *written,
	Iso2GodProgress *progress)
{
	// The places image_locate knows, in the order a stream reaches them. Each is further than a subpart past the one before.
	static const uint32_t offsets[] = { 0, 0x2080000, 0xFD90000, 0x18300000 };
	uint64_t consumed = 0;
	int64_t got = 0;
	size_t i = 0;
	for (; i < sizeof offsets / sizeof offsets[0]; i++) {
		while (consumed < offsets[i]) {
			if (progress->cancel)
				return -2;
			const size_t skip = offsets[i] - consumed < SUBPART_BYTES ? (size_t)(offsets[i] - consumed) : SUBPART_BYTES;
			got = stream_fill(stream, buffer, skip, progress);
			if (got < 0)
				return -1;
			if ((size_t)got < skip)
				return fail(progress, "That isn't an Xbox 360 disc image");
			consumed += (uint64_t)got;
		}
		got = stream_fill(stream, buffer, SUBPART_BYTES, progress);
		if (got < 0)
			return -1;
		consumed += (uint64_t)got;
		if (got >= 0x20 * SECTOR_BYTES + 28 && !memcmp(buffer + 0x20 * SECTOR_BYTES, "MICROSOFT*XBOX*MEDIA", 20))
			break;
	}
	if (i == sizeof offsets / sizeof offsets[0])
		return fail(progress, "That isn't an Xbox 360 disc image");
	written->root_offset = offsets[i];
	written->bytes = 0;

	for (uint32_t part = 0; got > 0; part++) {
		// Far more than any disc holds.
		if (part >= 100)
			return fail(progress, "The disc image is too large");
		char path[384];
		snprintf(path, sizeof path, "%s/Data%04u", data_dir, (unsigned)part);
		const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
		if (fd < 0)
			return fail(progress, "Can't create a data file on the hard drive");
		uint8_t master[4096];
		size_t master_length = 0;
		memset(master, 0, sizeof master);
		int result = write_all(fd, master, sizeof master) ? 0 : -1;
		for (uint32_t sub = 0; result == 0 && sub < SUBPARTS_PER_PART && got > 0; sub++) {
			uint8_t list[4096];
			size_t list_length = 0;
			memset(list, 0, sizeof list);
			for (int64_t chunk = 0; chunk < got; chunk += BLOCK_BYTES) {
				const size_t length = got - chunk < BLOCK_BYTES ? (size_t)(got - chunk) : BLOCK_BYTES;
				sha1(buffer + chunk, length, list + list_length);
				list_length += 20;
			}
			if (!write_all(fd, list, sizeof list) || !write_all(fd, buffer, (size_t)got)) {
				result = -1;
				break;
			}
			sha1(list, sizeof list, master + master_length);
			master_length += 20;
			written->bytes += (uint64_t)got;
			if (progress->cancel) {
				result = -2;
				break;
			}
			// A short subpart was the image's end; the read after it has nothing, or says the image was damaged.
			const bool short_one = got < SUBPART_BYTES;
			got = stream_fill(stream, buffer, SUBPART_BYTES, progress);
			if (got < 0)
				result = -3;
			else if (short_one && got > 0)
				result = -1;
		}
		if (result == 0 && (lseek(fd, 0, SEEK_SET) != 0 || !write_all(fd, master, sizeof master)))
			result = -1;
		const int why = errno;
		close(fd);
		if (result == -2)
			return -2;
		if (result == -3)
			return -1;
		if (result != 0)
			return fail(progress, why == ENOSPC ? "The hard drive is full" : "Writing to the hard drive failed");
	}
	return 0;
}

// Puts the finished package where it belongs, in place of one that is there.
static int move_package(const char *work_data, const char *work_header, const char *data_dir, const char *header_path,
	uint64_t part_count, Iso2GodProgress *progress)
{
	(void)unlink(header_path);
	for (uint32_t part = 0; part < 100; part++) {
		char path[384];
		snprintf(path, sizeof path, "%s/Data%04u", data_dir, (unsigned)part);
		if (unlink(path) != 0 && part >= part_count)
			break;
	}
	(void)rmdir(data_dir);
	if (rename(work_data, data_dir) != 0) {
		// A folder that can't be moved: its files one by one.
		make_folder(data_dir);
		for (uint32_t part = 0; part < part_count; part++) {
			char from[384], to[384];
			snprintf(from, sizeof from, "%s/Data%04u", work_data, (unsigned)part);
			snprintf(to, sizeof to, "%s/Data%04u", data_dir, (unsigned)part);
			if (rename(from, to) != 0)
				return fail(progress, "Can't move the package into place");
		}
	}
	if (rename(work_header, header_path) != 0)
		return fail(progress, "Can't move the package into place");
	return 0;
}

int iso2god_convert_stream(const Iso2GodStream *stream, const char *work_dir, const char *dest_root, const char *title,
	Iso2GodNamer namer, void *namer_context, Iso2GodProgress *progress)
{
	progress->message[0] = 0;
	progress->done = 0;
	progress->total = stream->size;
	char work_data[320], work_header[320];
	snprintf(work_data, sizeof work_data, "%s/data", work_dir);
	snprintf(work_header, sizeof work_header, "%s/header", work_dir);
	if (mkdir(work_dir, 0777) != 0 || mkdir(work_data, 0777) != 0)
		return fail(progress, "Can't create a folder on the hard drive");

	uint8_t *const buffer = malloc(SUBPART_BYTES);
	if (!buffer)
		return fail(progress, "Out of memory");
	Written written = { work_data, 0, 0 };
	int result = write_stream(stream, work_data, buffer, &written, progress);
	free(buffer);
	if (result != 0)
		return result;

	// Now the file list and default.xex are there to be read.
	const Iso2GodSource source = { written_read, &written, written.root_offset + written.bytes };
	Image image;
	ExecutionInfo info;
	uint64_t data_bytes;
	if (image_open(&source, progress, &image, &info, &data_bytes) != 0)
		return -1;
	if (data_bytes > written.bytes)
		return fail(progress, "The disc image is cut short");
	progress->title_id = info.title_id;
	progress->media_id = info.name_id;

	// The parts past the game's data hold the disc's filling.
	const uint64_t block_count = (data_bytes + BLOCK_BYTES - 1) / BLOCK_BYTES;
	const uint64_t part_count = (block_count + BLOCKS_PER_PART - 1) / BLOCKS_PER_PART;
	for (uint64_t part = part_count; part * PART_DATA_BYTES < written.bytes; part++) {
		char path[384];
		snprintf(path, sizeof path, "%s/Data%04u", work_data, (unsigned)part);
		if (unlink(path) != 0)
			return fail(progress, "Can't remove a data file that isn't needed");
	}
	uint64_t last = written.bytes - (part_count - 1) * PART_DATA_BYTES;
	if (last > PART_DATA_BYTES)
		last = PART_DATA_BYTES;
	const uint64_t last_part_bytes = 4096 + (last + SUBPART_BYTES - 1) / SUBPART_BYTES * 4096 + last;

	char name[64];
	snprintf(name, sizeof name, "%s", title ? title : "");
	if (namer)
		namer(namer_context, info.title_id, info.disc_number, info.disc_count, name, sizeof name);
	result = finish_package(work_data, work_header, &info, name, block_count, part_count, last_part_bytes, progress);
	if (result != 0)
		return result;

	char title_dir[320], type_dir[336], data_dir[352], header_path[352];
	snprintf(title_dir, sizeof title_dir, "%s/%08X", dest_root, (unsigned)info.title_id);
	snprintf(type_dir, sizeof type_dir, "%s/%08X", title_dir, (unsigned)info.content_type);
	snprintf(data_dir, sizeof data_dir, "%s/%08X.data", type_dir, (unsigned)info.name_id);
	snprintf(header_path, sizeof header_path, "%s/%08X", type_dir, (unsigned)info.name_id);
	make_folder(dest_root);
	make_folder(title_dir);
	make_folder(type_dir);
	return move_package(work_data, work_header, data_dir, header_path, part_count, progress);
}

