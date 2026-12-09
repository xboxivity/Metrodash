#ifndef DASH_DISCDLC_H
#define DASH_DISCDLC_H

// Some discs carry add-on packages of their own, in content/0000000000000000/<title id>/<type>/, which the disc's installer
// would copy to the hard drive. Installing the disc as a game leaves them inside its Games on Demand package, where the console
// doesn't look: these are read out of the package here.

#include <stdbool.h>
#include <stdint.h>

enum { DISCDLC_MAX = 64 };

typedef struct {
	// Where the file is in the disc's file system, in bytes, and how long it is.
	uint64_t offset, bytes;
	// "<title id>/<type>/<name>", under Content/0000000000000000.
	char relative[64];
} DiscDlcFile;

typedef struct {
	int count;
	uint64_t bytes;
	DiscDlcFile files[DISCDLC_MAX];
} DiscDlcList;

// The add-on files in the package whose data folder is data_dir; false if its disc's file system can't be read.
bool discdlc_list(const char *data_dir, DiscDlcList *list);

// Writes one of them to path. done grows as it goes; *cancel stops it. Returns 0, -1 for a failure with message set, or -2
// if cancelled; whatever was written is left for the caller to remove.
int discdlc_extract(const char *data_dir, const DiscDlcFile *file, const char *path, volatile uint64_t *done,
	const volatile bool *cancel, char *message, int message_bytes);

#endif
