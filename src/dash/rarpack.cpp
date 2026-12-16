// Disc images inside a .rar file, listed and unpacked with unrar (src/dash/unrar, see its license.txt). Only the part of unrar
// that reads archives is used: its file reading is replaced by the reader the caller gives (64-bit offsets), and what comes out
// of the unpacking goes straight into the pipe a buffer at a time, never to a file and never the whole image in memory.
//
// One file of one archive, no password, no volumes: a RAR in several parts has its first image cut, and is refused.

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <unistd.h>

#include "unrar/dll.hpp"
#include "zipiso.h"

// unrar/file.cpp: when this is set, the archive about to be opened is read through it.
extern long long (*RarOpenReader)(void *context, unsigned long long offset, void *buffer, unsigned long len);
extern void *RarOpenContext;
extern long long RarOpenSize;

// Unrar names some calls the console's C library declares but doesn't have. They belong to making files, owners and links, which
// unpacking to memory never does: all of them just fail (the console is its one user, with no accounts).
#ifndef RAR_PC_TEST
extern "C" {
int flock(int, int) { return -1; }
int dup(int) { return -1; }
int utimensat(int, const char *, const void *, int) { return -1; }
int lchown(const char *, uid_t, gid_t) { return -1; }
void *getgrnam(const char *) { return NULL; }
void *getpwnam(const char *) { return NULL; }
uid_t geteuid(void) { return 0; }
}
#endif

namespace {

enum {
	PIPE_BYTES = 1024 * 1024,
	// What unpacking may ask of memory for its window; a bigger one is refused rather than risk the console's memory.
	DICTIONARY_MB = 256,
	HEADERS_MAX = 1 << 20,
};

struct Reader {
	ZipFileRead read;
	void *context;
};

long long reader_thunk(void *context, unsigned long long offset, void *buffer, unsigned long len)
{
	const Reader *const reader = static_cast<const Reader *>(context);
	return reader->read(reader->context, offset, buffer, len);
}

pthread_mutex_t open_lock = PTHREAD_MUTEX_INITIALIZER;

int refuse_callback(UINT, LPARAM, LPARAM, LPARAM)
{
	// A password, another volume or a bigger window than allowed: all refused.
	return -1;
}

struct Sink {
	ZipPipe *pipe;
	uint8_t *buffer;
	size_t fill;
	uint64_t total, bytes;
	bool stopped, overflow;
};

int sink_callback(UINT message, LPARAM user, LPARAM data, LPARAM size)
{
	if (message != UCM_PROCESSDATA)
		return -1;
	Sink *const sink = reinterpret_cast<Sink *>(user);
	const uint8_t *from = reinterpret_cast<const uint8_t *>(data);
	size_t left = static_cast<size_t>(size);
	if (sink->total + left > sink->bytes) {
		sink->overflow = true;
		return -1;
	}
	while (left > 0) {
		if (!sink->buffer) {
			sink->buffer = zip_pipe_free_buffer(sink->pipe);
			if (!sink->buffer) {
				sink->stopped = true;
				return -1;
			}
			sink->fill = 0;
		}
		const size_t room = PIPE_BYTES - sink->fill;
		const size_t take = left < room ? left : room;
		memcpy(sink->buffer + sink->fill, from, take);
		sink->fill += take;
		sink->total += take;
		from += take;
		left -= take;
		// The last buffer is held back until the whole file has proved right.
		if (sink->fill == PIPE_BYTES && sink->total < sink->bytes) {
			zip_pipe_hand_over(sink->pipe, sink->fill);
			sink->buffer = NULL;
		}
	}
	return 1;
}

void *open_archive(Reader *reader, uint64_t size, unsigned mode, UNRARCALLBACK callback, LPARAM user, unsigned *result)
{
	static char name[] = "archive.rar";
	RAROpenArchiveDataEx data;
	memset(&data, 0, sizeof data);
	data.ArcName = name;
	data.OpenMode = mode;
	data.Callback = callback;
	data.UserData = user;
	data.MaxAllocate = DICTIONARY_MB;
	pthread_mutex_lock(&open_lock);
	RarOpenReader = reader_thunk;
	RarOpenContext = reader;
	RarOpenSize = static_cast<long long>(size);
	void *const handle = RAROpenArchiveEx(&data);
	RarOpenReader = NULL;
	pthread_mutex_unlock(&open_lock);
	*result = data.OpenResult;
	return handle;
}

// The name of the file without its folders, as plain characters.
void base_name(const wchar_t *path, char *out, size_t out_bytes)
{
	size_t start = 0, length = 0;
	for (size_t i = 0; path[i]; i++) {
		length = i + 1;
		if (path[i] == L'/' || path[i] == L'\\')
			start = i + 1;
	}
	size_t n = 0;
	for (size_t i = start; i < length && n + 1 < out_bytes; i++)
		out[n++] = path[i] > 0 && path[i] < 0x80 ? static_cast<char>(path[i]) : '_';
	out[n] = 0;
}

bool is_iso(const char *name)
{
	const size_t n = strlen(name);
	return n > 4 && strcasecmp(name + n - 4, ".iso") == 0 && !(name[0] == '.' && name[1] == '_');
}

const char *problem_for(int code)
{
	switch (code) {
	case ERAR_BAD_DATA:
	case ERAR_BAD_ARCHIVE:
		return "The RAR is damaged (its checksum is wrong)";
	case ERAR_MISSING_PASSWORD:
	case ERAR_BAD_PASSWORD:
		return "The RAR is protected by a password";
	case ERAR_NO_MEMORY:
	case ERAR_LARGE_DICT:
	case ERAR_USER_LIMIT:
		return "Out of memory: the RAR needs a bigger window than the console can hold";
	case ERAR_EOPEN:
		return "The RAR is in several parts, which isn't supported";
	default:
		return "The RAR can't be read";
	}
}

} // namespace

extern "C" int rar_list_isos(ZipFileRead read, void *context, uint64_t file_bytes, ZipEntry *out, int max)
{
	Reader reader = { read, context };
	unsigned result = 0;
	void *const handle = open_archive(&reader, file_bytes, RAR_OM_LIST, refuse_callback, 0, &result);
	if (!handle)
		return -1;
	RARHeaderDataEx *const header = static_cast<RARHeaderDataEx *>(calloc(1, sizeof *header));
	if (!header) {
		RARCloseArchive(handle);
		return -1;
	}
	int count = 0;
	bool listed = false;
	for (int index = 0; index < HEADERS_MAX && count < max; index++) {
		if (RARReadHeaderEx(handle, header) != ERAR_SUCCESS)
			break;
		listed = true;
		char name[128];
		base_name(header->FileNameW, name, sizeof name);
		const bool split = (header->Flags & (RHDF_SPLITBEFORE | RHDF_SPLITAFTER)) != 0;
		if (!(header->Flags & RHDF_DIRECTORY) && !(header->Flags & RHDF_ENCRYPTED) && !split && is_iso(name)) {
			ZipEntry *const entry = &out[count++];
			memset(entry, 0, sizeof *entry);
			memcpy(entry->name, name, sizeof entry->name);
			entry->local_offset = static_cast<uint64_t>(index);
			entry->packed_bytes = file_bytes;
			entry->bytes = (static_cast<uint64_t>(header->UnpSizeHigh) << 32) | header->UnpSize;
			entry->method = ZIP_METHOD_RAR;
		}
		if (RARProcessFile(handle, RAR_SKIP, NULL, NULL) != ERAR_SUCCESS)
			break;
	}
	RARCloseArchive(handle);
	free(header);
	return listed ? count : -1;
}

extern "C" const char *rar_unpack(ZipPipe *pipe)
{
	const ZipEntry *const entry = &pipe->entry;
	Reader reader = { pipe->read, pipe->context };
	Sink sink;
	memset(&sink, 0, sizeof sink);
	sink.pipe = pipe;
	sink.bytes = entry->bytes;
	unsigned result = 0;
	void *const handle = open_archive(&reader, entry->packed_bytes, RAR_OM_EXTRACT, sink_callback, reinterpret_cast<LPARAM>(&sink), &result);
	if (!handle)
		return problem_for(static_cast<int>(result));
	RARHeaderDataEx *const header = static_cast<RARHeaderDataEx *>(calloc(1, sizeof *header));
	if (!header) {
		RARCloseArchive(handle);
		return "Out of memory";
	}
	const char *problem = "The RAR has changed";
	for (uint64_t index = 0; index <= entry->local_offset; index++) {
		const int found = RARReadHeaderEx(handle, header);
		if (found != ERAR_SUCCESS)
			break;
		if (index < entry->local_offset) {
			// An earlier file: skipped, which for a solid archive still unpacks it.
			const int skipped = RARProcessFile(handle, RAR_SKIP, NULL, NULL);
			if (skipped != ERAR_SUCCESS) {
				problem = problem_for(skipped);
				break;
			}
			continue;
		}
		const uint64_t size = (static_cast<uint64_t>(header->UnpSizeHigh) << 32) | header->UnpSize;
		if (size != entry->bytes || (header->Flags & RHDF_ENCRYPTED)) {
			problem = header->Flags & RHDF_ENCRYPTED ? "The RAR is protected by a password" : "The RAR has changed";
			break;
		}
		const int done = RARProcessFile(handle, RAR_TEST, NULL, NULL);
		if (sink.stopped) {
			problem = NULL;
		} else if (done != ERAR_SUCCESS || sink.overflow) {
			problem = sink.overflow ? "The RAR is damaged" : problem_for(done);
		} else if (sink.total != sink.bytes || !sink.buffer) {
			problem = "The RAR is damaged (the file ends early)";
		} else {
			// Unrar has checked the file's checksum: the held-back last buffer can go.
			zip_pipe_hand_over(pipe, sink.fill);
			sink.buffer = NULL;
			problem = NULL;
		}
		break;
	}
	RARCloseArchive(handle);
	free(header);
	return problem;
}
