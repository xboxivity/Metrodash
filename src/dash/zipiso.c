#include "zipiso.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "zlib/zlib.h"

enum {
	ZIP_END_BYTES = 22,
	ZIP_COMMENT_MAX = 0xFFFF,
	ZIP_LIST_MAX = 4 * 1024 * 1024,
	PIPE_BUFFER_BYTES = 1024 * 1024,
	PACKED_BYTES = 256 * 1024,
	METHOD_STORED = 0,
	METHOD_DEFLATE = 8,
};

static uint32_t le16(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p)
{
	return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

static bool read_exact(ZipFileRead read, void *context, uint64_t offset, void *buffer, size_t len)
{
	return read(context, offset, buffer, len) == (int64_t)len;
}

// Where the list of files is and how long, from the record at the zip's end (and the ZIP64 one before it, for a zip over
// 4 GB).
static bool find_list(ZipFileRead read, void *context, uint64_t file_bytes, uint64_t *list_at, uint64_t *list_bytes)
{
	if (file_bytes < ZIP_END_BYTES)
		return false;
	const size_t tail_bytes = file_bytes < ZIP_END_BYTES + ZIP_COMMENT_MAX ? (size_t)file_bytes : ZIP_END_BYTES + ZIP_COMMENT_MAX;
	const uint64_t tail_at = file_bytes - tail_bytes;
	uint8_t *const tail = malloc(tail_bytes);
	if (!tail)
		return false;
	bool found = false;
	if (read_exact(read, context, tail_at, tail, tail_bytes)) {
		for (size_t i = tail_bytes - ZIP_END_BYTES + 1; i-- > 0;) {
			if (le32(tail + i) != 0x06054B50 || i + ZIP_END_BYTES + le16(tail + i + 20) > tail_bytes)
				continue;
			*list_bytes = le32(tail + i + 12);
			*list_at = le32(tail + i + 16);
			found = true;
			const uint64_t end_at = tail_at + i;
			uint8_t locator[20], record[56];
			if (end_at >= sizeof locator && read_exact(read, context, end_at - sizeof locator, locator, sizeof locator) &&
				le32(locator) == 0x07064B50 && read_exact(read, context, le64(locator + 8), record, sizeof record) &&
				le32(record) == 0x06064B50) {
				*list_bytes = le64(record + 40);
				*list_at = le64(record + 48);
			}
			break;
		}
	}
	free(tail);
	return found && *list_bytes <= ZIP_LIST_MAX && *list_at <= file_bytes && *list_bytes <= file_bytes - *list_at;
}

int zip_walk(ZipFileRead read, void *context, uint64_t file_bytes, ZipVisit visit, void *visitor)
{
	uint64_t list_at = 0, list_bytes = 0;
	if (!find_list(read, context, file_bytes, &list_at, &list_bytes))
		return -1;
	uint8_t *const list = malloc((size_t)list_bytes + 1);
	if (!list)
		return -1;
	if (!read_exact(read, context, list_at, list, (size_t)list_bytes)) {
		free(list);
		return -1;
	}
	int count = 0;
	size_t at = 0;
	while (at + 46 <= list_bytes && le32(list + at) == 0x02014B50) {
		const uint8_t *const p = list + at;
		const size_t name_length = le16(p + 28), extra_length = le16(p + 30), comment_length = le16(p + 32);
		if (at + 46 + name_length + extra_length + comment_length > list_bytes)
			break;
		at += 46 + name_length + extra_length + comment_length;
		const char *const name = (const char *)p + 46;
		ZipEntry entry;
		memset(&entry, 0, sizeof entry);
		entry.flags = (uint16_t)le16(p + 8);
		entry.method = (uint16_t)le16(p + 10);
		entry.crc = le32(p + 16);
		entry.packed_bytes = le32(p + 20);
		entry.bytes = le32(p + 24);
		entry.local_offset = le32(p + 42);
		// The ZIP64 field holds, in this order, those of the three that don't fit in 32 bits.
		const uint8_t *const extra = p + 46 + name_length;
		for (size_t e = 0; e + 4 <= extra_length;) {
			const uint32_t id = le16(extra + e), size = le16(extra + e + 2);
			if (e + 4 + size > extra_length)
				break;
			if (id == 1) {
				const uint8_t *v = extra + e + 4, *const end = v + size;
				if (entry.bytes == 0xFFFFFFFF && v + 8 <= end) {
					entry.bytes = le64(v);
					v += 8;
				}
				if (entry.packed_bytes == 0xFFFFFFFF && v + 8 <= end) {
					entry.packed_bytes = le64(v);
					v += 8;
				}
				if (entry.local_offset == 0xFFFFFFFF && v + 8 <= end)
					entry.local_offset = le64(v);
			}
			e += 4 + size;
		}
		size_t base = name_length;
		while (base > 0 && name[base - 1] != '/' && name[base - 1] != '\\')
			base--;
		snprintf(entry.name, sizeof entry.name, "%.*s", (int)(name_length - base), name + base);
		count++;
		if (!visit(visitor, &entry, name, name_length))
			break;
	}
	free(list);
	return count;
}

typedef struct {
	ZipEntry *out;
	int count, max;
} IsoList;

static bool take_iso(void *visitor, const ZipEntry *entry, const char *path, size_t path_length)
{
	IsoList *const list = visitor;
	if (path_length < 5 || strncasecmp(path + path_length - 4, ".iso", 4) != 0)
		return true;
	size_t base = path_length;
	while (base > 0 && path[base - 1] != '/' && path[base - 1] != '\\')
		base--;
	// What a Mac adds beside each file, in a folder of its own or with a name that begins "._", isn't the image.
	if (path_length - base < 5 || (path[base] == '.' && path[base + 1] == '_'))
		return true;
	ZipEntry *const out = &list->out[list->count++];
	*out = *entry;
	// A long name is cut, but keeps its ending: the name the list shows is made from it.
	if (path_length - base >= sizeof out->name)
		memcpy(out->name + sizeof out->name - 5, ".iso", 5);
	return list->count < list->max;
}

int zip_list_isos(ZipFileRead read, void *context, uint64_t file_bytes, ZipEntry *out, int max)
{
	IsoList list = { out, 0, max };
	if (max <= 0)
		return 0;
	// A 7z or a RAR begins with its signature; anything else is taken for a zip.
	uint8_t first[8];
	if (file_bytes >= sizeof first && read_exact(read, context, 0, first, sizeof first)) {
		static const uint8_t seven[6] = { '7', 'z', 0xBC, 0xAF, 0x27, 0x1C };
		if (memcmp(first, seven, sizeof seven) == 0)
			return sz_list_isos(read, context, file_bytes, out, max);
		// RAR 4 has "Rar!" 1A 07 00, RAR 5 has it with 1A 07 01 00.
		static const uint8_t rar[7] = { 'R', 'a', 'r', '!', 0x1A, 0x07, 0x00 };
		if (memcmp(first, rar, sizeof rar) == 0 || (memcmp(first, rar, 6) == 0 && first[6] == 0x01 && first[7] == 0x00))
			return rar_list_isos(read, context, file_bytes, out, max);
	}
	return zip_walk(read, context, file_bytes, take_iso, &list) < 0 ? -1 : list.count;
}

bool zip_pipe_open(ZipPipe *pipe, ZipFileRead read, void *context, const ZipEntry *entry)
{
	memset(pipe, 0, sizeof *pipe);
	pipe->read = read;
	pipe->context = context;
	pipe->entry = *entry;
	pthread_mutex_init(&pipe->lock, NULL);
	pthread_cond_init(&pipe->changed, NULL);
	for (int i = 0; i < ZIP_PIPE_BUFFERS; i++) {
		pipe->buffer[i] = malloc(PIPE_BUFFER_BYTES);
		if (!pipe->buffer[i]) {
			zip_pipe_close(pipe);
			return false;
		}
	}
	return true;
}

// A buffer to fill, once one is free; NULL if the reader has had enough.
uint8_t *zip_pipe_free_buffer(ZipPipe *pipe)
{
	pthread_mutex_lock(&pipe->lock);
	while (!pipe->stop && pipe->filled - pipe->used >= ZIP_PIPE_BUFFERS)
		pthread_cond_wait(&pipe->changed, &pipe->lock);
	uint8_t *const buffer = pipe->stop ? NULL : pipe->buffer[pipe->filled % ZIP_PIPE_BUFFERS];
	pthread_mutex_unlock(&pipe->lock);
	return buffer;
}

void zip_pipe_hand_over(ZipPipe *pipe, size_t length)
{
	pthread_mutex_lock(&pipe->lock);
	pipe->length[pipe->filled % ZIP_PIPE_BUFFERS] = length;
	pipe->filled++;
	pthread_cond_broadcast(&pipe->changed);
	pthread_mutex_unlock(&pipe->lock);
}

// Unpacks the entry buffer by buffer; the reason for a failure, or NULL.
static const char *unpack(ZipPipe *pipe)
{
	const ZipEntry *const entry = &pipe->entry;
	if (entry->flags & 1)
		return "The zip is protected by a password";
	if (entry->method != METHOD_STORED && entry->method != METHOD_DEFLATE)
		return "The zip is packed in a way that isn't supported (only Deflate)";
	uint8_t local[30];
	if (!read_exact(pipe->read, pipe->context, entry->local_offset, local, sizeof local) || le32(local) != 0x04034B50)
		return "The zip can't be read";
	uint64_t from = entry->local_offset + sizeof local + le16(local + 26) + le16(local + 28);
	uint64_t packed_left = entry->packed_bytes, left = entry->bytes;
	const bool deflated = entry->method == METHOD_DEFLATE;
	if (!deflated && packed_left != left)
		return "The zip is damaged";
	uint8_t *const packed = malloc(PACKED_BYTES);
	z_stream stream;
	memset(&stream, 0, sizeof stream);
	if (!packed || (deflated && inflateInit2(&stream, -MAX_WBITS) != Z_OK)) {
		free(packed);
		return "Out of memory";
	}
	const char *problem = NULL;
	uLong crc = crc32(0, NULL, 0);
	while (left > 0 && !problem) {
		uint8_t *const out = zip_pipe_free_buffer(pipe);
		if (!out)
			break;
		const size_t want = left < PIPE_BUFFER_BYTES ? (size_t)left : PIPE_BUFFER_BYTES;
		if (!deflated) {
			if (!read_exact(pipe->read, pipe->context, from, out, want))
				problem = "Reading the zip failed";
			from += want;
		} else {
			stream.next_out = out;
			stream.avail_out = (uInt)want;
			while (stream.avail_out > 0 && !problem) {
				if (stream.avail_in == 0 && packed_left > 0) {
					const size_t take = packed_left < PACKED_BYTES ? (size_t)packed_left : PACKED_BYTES;
					if (!read_exact(pipe->read, pipe->context, from, packed, take)) {
						problem = "Reading the zip failed";
						break;
					}
					from += take;
					packed_left -= take;
					stream.next_in = packed;
					stream.avail_in = (uInt)take;
				}
				const int result = inflate(&stream, Z_NO_FLUSH);
				if (result == Z_STREAM_END) {
					if (stream.avail_out > 0)
						problem = "The zip is damaged (the file ends early)";
					break;
				}
				if (result != Z_OK)
					problem = "The zip is damaged";
			}
		}
		if (problem)
			break;
		crc = crc32(crc, out, (uInt)want);
		left -= want;
		// The last buffer is only handed over once the whole file has proved right.
		if (left == 0 && (uint32_t)crc != entry->crc) {
			problem = "The zip is damaged (its checksum is wrong)";
			break;
		}
		zip_pipe_hand_over(pipe, want);
	}
	if (deflated)
		inflateEnd(&stream);
	free(packed);
	return problem;
}

void zip_pipe_produce(ZipPipe *pipe)
{
	const uint16_t method = pipe->entry.method;
	const char *const problem = method == ZIP_METHOD_7Z ? sz_unpack(pipe) : method == ZIP_METHOD_RAR ? rar_unpack(pipe) : unpack(pipe);
	pthread_mutex_lock(&pipe->lock);
	if (problem)
		snprintf(pipe->message, sizeof pipe->message, "%s", problem);
	pipe->finished = true;
	pthread_cond_broadcast(&pipe->changed);
	pthread_mutex_unlock(&pipe->lock);
}

int64_t zip_pipe_read(ZipPipe *pipe, void *buffer, size_t len)
{
	size_t total = 0;
	while (total < len) {
		pthread_mutex_lock(&pipe->lock);
		while (pipe->used == pipe->filled && !pipe->finished)
			pthread_cond_wait(&pipe->changed, &pipe->lock);
		const bool empty = pipe->used == pipe->filled;
		const bool failed = empty && pipe->message[0] != 0;
		pthread_mutex_unlock(&pipe->lock);
		if (failed)
			return -1;
		if (empty)
			break;
		// The buffer is the reader's until it's counted as used: it's copied without the lock.
		const uint32_t slot = pipe->used % ZIP_PIPE_BUFFERS;
		const size_t room = pipe->length[slot] - pipe->at;
		const size_t take = len - total < room ? len - total : room;
		memcpy((uint8_t *)buffer + total, pipe->buffer[slot] + pipe->at, take);
		total += take;
		pipe->at += take;
		if (pipe->at == pipe->length[slot]) {
			pthread_mutex_lock(&pipe->lock);
			pipe->used++;
			pipe->at = 0;
			pthread_cond_broadcast(&pipe->changed);
			pthread_mutex_unlock(&pipe->lock);
		}
	}
	return (int64_t)total;
}

void zip_pipe_stop(ZipPipe *pipe)
{
	pthread_mutex_lock(&pipe->lock);
	pipe->stop = true;
	pthread_cond_broadcast(&pipe->changed);
	while (!pipe->finished)
		pthread_cond_wait(&pipe->changed, &pipe->lock);
	pthread_mutex_unlock(&pipe->lock);
}

void zip_pipe_close(ZipPipe *pipe)
{
	for (int i = 0; i < ZIP_PIPE_BUFFERS; i++) {
		free(pipe->buffer[i]);
		pipe->buffer[i] = NULL;
	}
	pthread_cond_destroy(&pipe->changed);
	pthread_mutex_destroy(&pipe->lock);
}
