#ifndef DASH_ZIPISO_H
#define DASH_ZIPISO_H

// Disc images inside a .zip file: finding them, and unpacking one from start to end while another thread uses what has come
// out of it. Plain C with the file's reading left to the caller, so it builds on the console and on a PC.

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Reads up to len bytes of the zip file at offset; returns how many, fewer only at its end, or -1 on a failure.
typedef int64_t (*ZipFileRead)(void *context, uint64_t offset, void *buffer, size_t len);

// Archives that are not zips take the same entries: method says which kind, local_offset is the number of the file in the
// archive and packed_bytes the archive's whole length. A flag 0x100 means crc is known.
enum { ZIP_METHOD_7Z = 0x7A00, ZIP_METHOD_RAR = 0x7A01 };

typedef struct {
	// The file's name inside the zip, without its folders.
	char name[128];
	uint64_t local_offset, packed_bytes, bytes;
	uint32_t crc;
	uint16_t method, flags;
} ZipEntry;

// The .iso files in a zip (or a 7z or a RAR, told apart by the file's first bytes), in the order its list has them: how many
// (up to max are written to out), or -1 if it isn't an archive that can be read.
int zip_list_isos(ZipFileRead read, void *context, uint64_t file_bytes, ZipEntry *out, int max);

// Each entry of the zip in turn, with its whole path inside it (not ended by a zero); false from visit ends the walk.
// How many were visited, or -1 if it isn't a zip that can be read.
typedef bool (*ZipVisit)(void *visitor, const ZipEntry *entry, const char *path, size_t path_length);
int zip_walk(ZipFileRead read, void *context, uint64_t file_bytes, ZipVisit visit, void *visitor);

// ---- unpacking: one thread runs zip_pipe_produce, another takes the bytes with zip_pipe_read

enum { ZIP_PIPE_BUFFERS = 6 };

typedef struct {
	ZipFileRead read;
	void *context;
	ZipEntry entry;
	pthread_mutex_t lock;
	pthread_cond_t changed;
	uint8_t *buffer[ZIP_PIPE_BUFFERS];
	size_t length[ZIP_PIPE_BUFFERS];
	// Buffers filled and buffers used up, counted from the start.
	uint32_t filled, used;
	// How far into the buffer being used the reader is.
	size_t at;
	bool stop, finished;
	// Why unpacking failed; empty if it didn't.
	char message[96];
} ZipPipe;

// For the unpackers of the other archives (sevenzip.c): a buffer to fill once one is free, NULL if the reader has had enough,
// and the handing over of it, length bytes full. Their lists and their unpacking (a reason for failure, or NULL).
uint8_t *zip_pipe_free_buffer(ZipPipe *pipe);
void zip_pipe_hand_over(ZipPipe *pipe, size_t length);
int sz_list_isos(ZipFileRead read, void *context, uint64_t file_bytes, ZipEntry *out, int max);
const char *sz_unpack(ZipPipe *pipe);
// The same for a RAR (rarpack.cpp: the entry's local_offset is the number of its header; packed_bytes the archive's length).
int rar_list_isos(ZipFileRead read, void *context, uint64_t file_bytes, ZipEntry *out, int max);
const char *rar_unpack(ZipPipe *pipe);

bool zip_pipe_open(ZipPipe *pipe, ZipFileRead read, void *context, const ZipEntry *entry);
// The unpacking itself: returns when the whole file is out, on a failure, or soon after zip_pipe_stop.
void zip_pipe_produce(ZipPipe *pipe);
// The next len bytes, fewer only at the end; -1 if unpacking failed (pipe->message says why).
int64_t zip_pipe_read(ZipPipe *pipe, void *buffer, size_t len);
// Tells the producer to stop and waits until it has: only after it was started.
void zip_pipe_stop(ZipPipe *pipe);
void zip_pipe_close(ZipPipe *pipe);

#ifdef __cplusplus
}
#endif

#endif
