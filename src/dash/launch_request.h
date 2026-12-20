// What the dashboard hands the launcher (stub.c) as launch data.

#ifndef LAUNCH_REQUEST_H
#define LAUNCH_REQUEST_H

#include <stdint.h>

enum { REQUEST_MAGIC = 0x44415348 };

typedef struct {
	uint32_t magic;
	uint32_t content_type;
	char file[43];
	// How the launcher starts the game (only a test switch sets it: 0 is the usual way, see stub.c).
	uint8_t variant;
	// The game's title update package, if it has one.
	char update[43];
	uint8_t padding[1];
	// For the launch by XAM's internal record (ways 6 and 7): the game's title ID and its package's length.
	uint32_t title_id;
	uint32_t padding2;
	uint64_t package_bytes;
	// For the launch of a .xbe from a folder (way 13): the folder's kernel device path; file holds the .xbe's name.
	char folder[200];
} LaunchRequest;

#endif
