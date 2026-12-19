#ifndef DASH_ISO2GOD_H
#define DASH_ISO2GOD_H

// An Xbox 360 disc image converted to a Games on Demand package: the data in parts of 0xA290000 bytes with SHA-1 hash tables
// between the blocks, and a header file that names the game. This follows iso2god-rs (github.com/iliazeus/iso2god-rs)
// step for step, and its output is the same to the byte: plain C, with the reading and the folders left to the caller, so
// it builds on the console and on a PC.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
	// Reads up to len bytes at offset; returns how many, fewer only at the end of the image, or -1 on a failure.
	int64_t (*read)(void *context, uint64_t offset, void *buffer, size_t len);
	void *context;
	uint64_t size;
} Iso2GodSource;

typedef struct {
	// Bytes of the image read so far and the bytes that will be: the progress a screen shows.
	volatile uint64_t done, total;
	// Set it to stop; the conversion returns at the next subpart.
	volatile bool cancel;
	// Set once the conversion has begun writing: the package it is making, which is what to take away if it stops short.
	volatile bool started;
	// media_id is what the package's files are named for: the media ID of an Xbox 360 game, the title ID of an original Xbox one.
	uint32_t title_id, media_id;
	// The kind of package: 0x7000 (a 360 game) or 0x5000 (an original Xbox game). 0 until the image has been looked into.
	uint32_t content_type;
	// What went wrong, when the conversion returns other than 0.
	char message[96];
} Iso2GodProgress;

// What the image is: its title ID, media ID and the bytes of its data that matter; 0, or -1 with progress->message set.
int iso2god_inspect(const Iso2GodSource *source, Iso2GodProgress *progress, uint32_t *title_id, uint32_t *media_id,
	uint64_t *data_bytes, uint8_t *disc_number, uint8_t *disc_count);

// Converts the image into dest_root/<title id>/00007000/, which is where Hdd1:\Content\0000000000000000\ keeps such
// packages; title is the name the dashboard shows, or NULL for none. Returns 0, -1 for a failure with progress->message
// set, or -2 if it was cancelled (what was written is left, for the caller to remove).
int iso2god_convert(const Iso2GodSource *source, const char *dest_root, const char *title, Iso2GodProgress *progress);

// An image that can only be read once, from start to end (one being unpacked).
typedef struct {
	// The next len bytes; returns how many, fewer only at the end of the image, or -1 on a failure with message set.
	int64_t (*read)(void *context, void *buffer, size_t len, char *message, size_t message_bytes);
	void *context;
	uint64_t size;
} Iso2GodStream;

// Names the game once its image has said what it is; title is what it was given, and may be changed.
typedef void (*Iso2GodNamer)(void *context, uint32_t title_id, uint8_t disc_number, uint8_t disc_count, char *title,
	size_t title_bytes);

// The same package as iso2god_convert's, from a stream. It's made in work_dir (which must not exist), because the image only
// says what it is somewhere inside it, and moved into dest_root once whole; a package already there stays until then.
// progress counts the image's bytes. The caller removes work_dir afterwards, whatever came of it. Returns as
// iso2god_convert does.
int iso2god_convert_stream(const Iso2GodStream *stream, const char *work_dir, const char *dest_root, const char *title,
	Iso2GodNamer namer, void *namer_context, Iso2GodProgress *progress);

#endif
