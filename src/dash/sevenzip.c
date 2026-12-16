#include "zipiso.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "lzma/7z.h"
#include "lzma/7zCrc.h"
#include "lzma/Lzma2Dec.h"
#include "lzma/LzmaDec.h"

// Disc images inside a .7z file, found with the LZMA SDK's reader and unpacked one buffer at a time (never the whole folder at
// once, as the SDK's own extractor does: an image can be many times what the console has). Folders with one coder are
// supported: LZMA, LZMA2 or none, which is how an image is packed in practice.

enum {
	PIPE_BYTES = 1024 * 1024,
	PACKED_BYTES = 256 * 1024,
	LOOK_BYTES = 64 * 1024,
	// A header that lists more files than this is not one of a game's.
	FILES_MAX = 1 << 20,
};

static void *sz_alloc(ISzAllocPtr unused, size_t size)
{
	(void)unused;
	return size ? malloc(size) : NULL;
}

static void sz_free(ISzAllocPtr unused, void *address)
{
	(void)unused;
	free(address);
}

static const ISzAlloc allocator = { sz_alloc, sz_free };

// The archive's bytes, through the reader the caller gave.
typedef struct {
	ISeekInStream vt;
	ZipFileRead read;
	void *context;
	uint64_t size, at;
} Source;

static SRes source_read(ISeekInStreamPtr p, void *buffer, size_t *size)
{
	Source *const source = (Source *)p;
	if (source->at >= source->size) {
		*size = 0;
		return SZ_OK;
	}
	const uint64_t room = source->size - source->at;
	const size_t want = (uint64_t)*size < room ? *size : (size_t)room;
	const int64_t got = source->read(source->context, source->at, buffer, want);
	if (got < 0)
		return SZ_ERROR_READ;
	source->at += (uint64_t)got;
	*size = (size_t)got;
	return SZ_OK;
}

static SRes source_seek(ISeekInStreamPtr p, Int64 *position, ESzSeek origin)
{
	Source *const source = (Source *)p;
	int64_t to = *position;
	if (origin == SZ_SEEK_CUR)
		to += (int64_t)source->at;
	else if (origin == SZ_SEEK_END)
		to += (int64_t)source->size;
	if (to < 0 || (uint64_t)to > source->size)
		return SZ_ERROR_PARAM;
	source->at = (uint64_t)to;
	*position = to;
	return SZ_OK;
}

typedef struct {
	Source source;
	CLookToRead2 look;
	CSzArEx db;
	bool open;
} Archive;

static void archive_close(Archive *archive)
{
	if (archive->open)
		SzArEx_Free(&archive->db, &allocator);
	free(archive->look.buf);
	archive->look.buf = NULL;
	archive->open = false;
}

static bool archive_open(Archive *archive, ZipFileRead read, void *context, uint64_t file_bytes)
{
	static bool crc_ready;
	if (!crc_ready) {
		CrcGenerateTable();
		crc_ready = true;
	}
	memset(archive, 0, sizeof *archive);
	archive->source.vt.Read = source_read;
	archive->source.vt.Seek = source_seek;
	archive->source.read = read;
	archive->source.context = context;
	archive->source.size = file_bytes;
	archive->look.buf = malloc(LOOK_BYTES);
	if (!archive->look.buf)
		return false;
	archive->look.bufSize = LOOK_BYTES;
	archive->look.realStream = &archive->source.vt;
	LookToRead2_CreateVTable(&archive->look, 0);
	LookToRead2_INIT(&archive->look)
	SzArEx_Init(&archive->db);
	if (SzArEx_Open(&archive->db, &archive->look.vt, &allocator, &allocator) != SZ_OK) {
		SzArEx_Free(&archive->db, &allocator);
		free(archive->look.buf);
		archive->look.buf = NULL;
		return false;
	}
	archive->open = true;
	return true;
}

// A name from the archive (UTF-16) as UTF-8, cut to fit; its length.
static size_t utf8_of(const uint16_t *from, size_t units, char *out, size_t out_bytes)
{
	size_t n = 0;
	for (size_t i = 0; i < units && from[i]; i++) {
		uint32_t c = from[i];
		if (c >= 0xD800 && c < 0xDC00 && i + 1 < units && from[i + 1] >= 0xDC00 && from[i + 1] < 0xE000) {
			c = 0x10000 + ((c - 0xD800) << 10) + (from[i + 1] - 0xDC00);
			i++;
		}
		const unsigned need = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
		if (n + need + 1 > out_bytes)
			break;
		if (need == 1) {
			out[n++] = (char)c;
		} else if (need == 2) {
			out[n++] = (char)(0xC0 | (c >> 6));
			out[n++] = (char)(0x80 | (c & 0x3F));
		} else if (need == 3) {
			out[n++] = (char)(0xE0 | (c >> 12));
			out[n++] = (char)(0x80 | ((c >> 6) & 0x3F));
			out[n++] = (char)(0x80 | (c & 0x3F));
		} else {
			out[n++] = (char)(0xF0 | (c >> 18));
			out[n++] = (char)(0x80 | ((c >> 12) & 0x3F));
			out[n++] = (char)(0x80 | ((c >> 6) & 0x3F));
			out[n++] = (char)(0x80 | (c & 0x3F));
		}
	}
	out[n] = 0;
	return n;
}

int sz_list_isos(ZipFileRead read, void *context, uint64_t file_bytes, ZipEntry *out, int max)
{
	if (max <= 0)
		return 0;
	Archive *const archive = malloc(sizeof *archive);
	if (!archive)
		return -1;
	if (!archive_open(archive, read, context, file_bytes)) {
		free(archive);
		return -1;
	}
	const CSzArEx *const db = &archive->db;
	int count = 0;
	uint16_t *name = NULL;
	size_t name_units = 0;
	for (UInt32 i = 0; i < db->NumFiles && i < FILES_MAX && count < max; i++) {
		if (SzArEx_IsDir(db, i))
			continue;
		const size_t units = SzArEx_GetFileNameUtf16(db, i, NULL);
		if (units < 6 || units > 4096)
			continue;
		if (units > name_units) {
			uint16_t *const bigger = realloc(name, units * sizeof *name);
			if (!bigger)
				break;
			name = bigger;
			name_units = units;
		}
		SzArEx_GetFileNameUtf16(db, i, name);
		char path[1024];
		const size_t path_length = utf8_of(name, units, path, sizeof path);
		if (path_length < 5 || strncasecmp(path + path_length - 4, ".iso", 4) != 0)
			continue;
		size_t base = path_length;
		while (base > 0 && path[base - 1] != '/' && path[base - 1] != '\\')
			base--;
		// What a Mac adds beside each file isn't the image.
		if (path_length - base < 5 || (path[base] == '.' && path[base + 1] == '_'))
			continue;
		// An image with no folder to hold it (an empty one) has nothing to unpack.
		if (db->FileToFolder[i] == (UInt32)-1)
			continue;
		ZipEntry *const entry = &out[count++];
		memset(entry, 0, sizeof *entry);
		snprintf(entry->name, sizeof entry->name, "%s", path + base);
		if (path_length - base >= sizeof entry->name)
			memcpy(entry->name + sizeof entry->name - 5, ".iso", 5);
		entry->method = ZIP_METHOD_7Z;
		// For this kind of entry: which file of the archive, and how long the archive is.
		entry->local_offset = i;
		entry->packed_bytes = file_bytes;
		entry->bytes = SzArEx_GetFileSize(db, i);
		entry->flags = SzBitWithVals_Check(&db->CRCs, i) ? 0x100 : 0;
		entry->crc = entry->flags ? db->CRCs.Vals[i] : 0;
	}
	free(name);
	archive_close(archive);
	free(archive);
	return count;
}

// Fills dest with the next bytes of the folder's decoded stream.
typedef struct {
	ZipPipe *pipe;
	uint64_t pack_at, pack_left;
	uint8_t *packed;
	size_t packed_have, packed_used;
	bool lzma2, copy;
	CLzma2Dec lzma2_decoder;
	CLzmaDec lzma_decoder;
	const char *problem;
} Folder;

// More of the packed stream into the buffer, once it has been used up.
static bool folder_refill(Folder *folder)
{
	if (folder->packed_used < folder->packed_have)
		return true;
	folder->packed_used = folder->packed_have = 0;
	if (folder->pack_left == 0)
		return true;
	const size_t take = folder->pack_left < PACKED_BYTES ? (size_t)folder->pack_left : PACKED_BYTES;
	if (folder->pipe->read(folder->pipe->context, folder->pack_at, folder->packed, take) != (int64_t)take) {
		folder->problem = "Reading the 7z file failed";
		return false;
	}
	folder->pack_at += take;
	folder->pack_left -= take;
	folder->packed_have = take;
	return true;
}

// Decodes exactly want bytes into dest; false, with the problem set, if the stream stopped short or is damaged.
static bool folder_decode(Folder *folder, uint8_t *dest, size_t want)
{
	size_t done = 0;
	while (done < want) {
		if (folder->pipe->stop)
			return false;
		if (!folder_refill(folder))
			return false;
		if (folder->copy) {
			const size_t have = folder->packed_have - folder->packed_used;
			if (have == 0) {
				folder->problem = "The 7z file ends early";
				return false;
			}
			const size_t take = have < want - done ? have : want - done;
			memcpy(dest + done, folder->packed + folder->packed_used, take);
			folder->packed_used += take;
			done += take;
			continue;
		}
		SizeT out_length = (SizeT)(want - done);
		SizeT in_length = (SizeT)(folder->packed_have - folder->packed_used);
		ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
		const SRes result = folder->lzma2 ?
			Lzma2Dec_DecodeToBuf(&folder->lzma2_decoder, dest + done, &out_length, folder->packed + folder->packed_used, &in_length,
				LZMA_FINISH_ANY, &status) :
			LzmaDec_DecodeToBuf(&folder->lzma_decoder, dest + done, &out_length, folder->packed + folder->packed_used, &in_length,
				LZMA_FINISH_ANY, &status);
		if (result != SZ_OK) {
			folder->problem = "The 7z file is damaged";
			return false;
		}
		folder->packed_used += in_length;
		done += out_length;
		if (out_length == 0 && in_length == 0) {
			// Nothing came out and nothing was taken: the packed stream has ended before the image did.
			if (folder->pack_left == 0 && folder->packed_used >= folder->packed_have) {
				folder->problem = "The 7z file ends early";
				return false;
			}
		}
	}
	return true;
}

const char *sz_unpack(ZipPipe *pipe)
{
	const ZipEntry *const entry = &pipe->entry;
	Archive *const archive = malloc(sizeof *archive);
	Folder *const folder = calloc(1, sizeof *folder);
	if (!archive || !folder) {
		free(archive);
		free(folder);
		return "Out of memory";
	}
	const char *problem = NULL;
	bool decoder_made = false;
	if (!archive_open(archive, pipe->read, pipe->context, entry->packed_bytes)) {
		free(archive);
		free(folder);
		return "The 7z file can't be read";
	}
	const CSzArEx *const db = &archive->db;
	const UInt32 file = (UInt32)entry->local_offset;
	do {
		if (file >= db->NumFiles || db->FileToFolder[file] == (UInt32)-1 || SzArEx_GetFileSize(db, file) != entry->bytes) {
			problem = "The 7z file has changed";
			break;
		}
		const UInt32 folder_index = db->FileToFolder[file];
		CSzFolder description;
		CSzData data;
		data.Data = db->db.CodersData + db->db.FoCodersOffsets[folder_index];
		data.Size = db->db.FoCodersOffsets[(size_t)folder_index + 1] - db->db.FoCodersOffsets[folder_index];
		if (SzGetNextFolderItem(&description, &data) != SZ_OK || data.Size != 0) {
			problem = "The 7z file can't be read";
			break;
		}
		if (description.NumCoders != 1 || description.NumPackStreams != 1) {
			problem = "The 7z file is packed in a way that isn't supported (only LZMA, LZMA2 or none)";
			break;
		}
		const CSzCoderInfo *const coder = &description.Coders[0];
		const Byte *const props = db->db.CodersData + db->db.FoCodersOffsets[folder_index] + coder->PropsOffset;
		const UInt32 first_pack = db->db.FoStartPackStreamIndex[folder_index];
		folder->pipe = pipe;
		folder->pack_at = db->dataPos + db->db.PackPositions[first_pack];
		folder->pack_left = db->db.PackPositions[first_pack + 1] - db->db.PackPositions[first_pack];
		if (coder->MethodID == 0x21 && coder->PropsSize == 1) {
			folder->lzma2 = true;
			Lzma2Dec_CONSTRUCT(&folder->lzma2_decoder)
			if (Lzma2Dec_Allocate(&folder->lzma2_decoder, props[0], &allocator) != SZ_OK) {
				problem = "Out of memory: the 7z file needs a bigger dictionary than the console can hold";
				break;
			}
			decoder_made = true;
			Lzma2Dec_Init(&folder->lzma2_decoder);
		} else if (coder->MethodID == 0x30101 && coder->PropsSize == 5) {
			LzmaDec_CONSTRUCT(&folder->lzma_decoder)
			if (LzmaDec_Allocate(&folder->lzma_decoder, props, coder->PropsSize, &allocator) != SZ_OK) {
				problem = "Out of memory: the 7z file needs a bigger dictionary than the console can hold";
				break;
			}
			decoder_made = true;
			LzmaDec_Init(&folder->lzma_decoder);
		} else if (coder->MethodID == 0) {
			folder->copy = true;
		} else {
			problem = "The 7z file is packed in a way that isn't supported (only LZMA, LZMA2 or none)";
			break;
		}
		folder->packed = malloc(PACKED_BYTES);
		if (!folder->packed) {
			problem = "Out of memory";
			break;
		}
		// The image may follow other files of a solid folder: those are decoded and left out.
		const uint64_t skip = db->UnpackPositions[file] - db->UnpackPositions[db->FolderToFile[folder_index]];
		uint64_t at = 0, left = entry->bytes;
		const uint64_t end = skip + entry->bytes;
		UInt32 crc = CRC_INIT_VAL;
		while (at < end && !problem) {
			uint8_t *const out = zip_pipe_free_buffer(pipe);
			if (!out)
				break;
			const size_t n = end - at < PIPE_BYTES ? (size_t)(end - at) : PIPE_BYTES;
			if (!folder_decode(folder, out, n)) {
				problem = folder->problem;
				break;
			}
			size_t from = 0;
			if (at < skip)
				from = skip - at < n ? (size_t)(skip - at) : n;
			at += n;
			if (from == n)
				continue;
			if (from)
				memmove(out, out + from, n - from);
			const size_t length = n - from;
			crc = CrcUpdate(crc, out, length);
			left -= length;
			// The last buffer is only handed over once the whole file has proved right.
			if (left == 0 && (entry->flags & 0x100) && CRC_GET_DIGEST(crc) != entry->crc) {
				problem = "The 7z file is damaged (its checksum is wrong)";
				break;
			}
			zip_pipe_hand_over(pipe, length);
		}
	} while (0);
	if (decoder_made) {
		if (folder->lzma2)
			Lzma2Dec_Free(&folder->lzma2_decoder, &allocator);
		else
			LzmaDec_Free(&folder->lzma_decoder, &allocator);
	}
	free(folder->packed);
	free(folder);
	archive_close(archive);
	free(archive);
	return problem;
}
