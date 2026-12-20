// The launcher: what the dashboard writes to game:\stubs\ with a game's title ID patched in (xexpatch.h) and starts to launch
// that game. XAM starts a package's default.xex only for a title carrying the package's own title ID, so this title, which has
// no screen, asks for it and ends. It is a program of its own and not a copy of the dashboard, so the console loads it in a
// moment on the way to the game.

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

#include "launch_request.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/xam.h"

enum { CONTENT_OPEN_EXISTING = 3, UPDATE_TYPE = 0x000B0000, MOUNT_WAIT_MS = 10000 };

// Mounts a package of the hard disk under root (as saves are); XAM's answer.
static uint32_t mount(uint32_t user, const char *root, uint32_t device_id, uint32_t type, const char *file)
{
	XCONTENT_DATA data;
	memset(&data, 0, sizeof data);
	data.device_id = device_id;
	data.content_type = type;
	strncpy(data.file_name, file, sizeof data.file_name - 1);
	uint32_t disposition = 0, license_mask = 0;
	XAM_OVERLAPPED overlapped;
	xsdk_xam_prepare(&overlapped);
	uint32_t result = xsdk_xam_returned(&overlapped,
		XamContentCreateEx(user, root, &data, CONTENT_OPEN_EXISTING, &disposition, &license_mask, 0, 0, &overlapped));
	if (result == ERROR_IO_PENDING)
		result = xsdk_xam_wait(&overlapped, MOUNT_WAIT_MS, NULL);
	xsdk_log_write("stub: mount %s: of %s (type %08X) gave 0x%08X", root, file, (unsigned)type, (unsigned)result);
	return result;
}

// A read-only look at XAM's title update state around the launch, only when the file stubwatch_on.txt is in the dashboard's
// folder (found by the investigation in docs/TECHNICAL.md): the flag "a launch request is being handled" (0x81A82ED8), the
// kernel's update prefix record (0x81A827E0, 8 words), its text (0x81AA2658) and the first words of XAM's update state
// (0x81AA25F0). A line is logged whenever one of them changes, every 20 ms for 6 s. Nothing is written to those addresses.
enum { WATCH_FLAG = 0x81A82ED8, WATCH_RECORD = 0x81A827E0, WATCH_TEXT = 0x81AA2658, WATCH_STATE = 0x81AA25F0, WATCH_TEXT2 = 0x81AA2608, WATCH_ROUNDS = 300 };

static void *watch_thread(void *argument)
{
	(void)argument;
	uint32_t last[8 + 16 + 8 + 1 + 20];
	memset(last, 0xAA, sizeof last);
	for (unsigned round = 0; round < WATCH_ROUNDS; round++) {
		uint32_t now[sizeof last / sizeof last[0]];
		size_t n = 0;
		now[n++] = *(volatile uint32_t *)WATCH_FLAG;
		for (size_t i = 0; i < 8; i++)
			now[n++] = ((volatile uint32_t *)WATCH_RECORD)[i];
		for (size_t i = 0; i < 16; i++)
			now[n++] = ((volatile uint32_t *)WATCH_TEXT)[i];
		for (size_t i = 0; i < 8; i++)
			now[n++] = ((volatile uint32_t *)WATCH_STATE)[i];
		// The record's second text (0x81AA2608, 0x49 bytes long in the first capture).
		for (size_t i = 0; i < 20; i++)
			now[n++] = ((volatile uint32_t *)WATCH_TEXT2)[i];
		if (memcmp(now, last, sizeof now) != 0) {
			memcpy(last, now, sizeof now);
			char text[65], text2[81];
			for (size_t i = 0; i < 64; i++) {
				const char c = (char)(now[9 + i / 4] >> (24 - 8 * (i % 4)));
				text[i] = c >= 32 && c < 127 ? c : '.';
			}
			text[64] = 0;
			for (size_t i = 0; i < 80; i++) {
				const char c = (char)(now[33 + i / 4] >> (24 - 8 * (i % 4)));
				text2[i] = c >= 32 && c < 127 ? c : '.';
			}
			text2[80] = 0;
			xsdk_log_write("watch %3u: flag %u rec %08X %08X %08X %08X %08X %08X %08X %08X state %08X %08X %08X %08X text \"%s\" text2 \"%s\"",
				round, (unsigned)now[0], (unsigned)now[1], (unsigned)now[2], (unsigned)now[3], (unsigned)now[4], (unsigned)now[5],
				(unsigned)now[6], (unsigned)now[7], (unsigned)now[8], (unsigned)now[25], (unsigned)now[26], (unsigned)now[27],
				(unsigned)now[28], text, text2);
		} else if (round % 50 == 0) {
			xsdk_log_write("watch %3u: nothing changed", round);
		}
		const struct timespec rest = { 0, 20 * 1000 * 1000 };
		nanosleep(&rest, NULL);
	}
	return NULL;
}

static void watch_start(void)
{
	FILE *file = fopen("hdd:/PeerPressure/Metrodash/stubwatch_on.txt", "rb");
	if (!file)
		return;
	fclose(file);
	pthread_attr_t attributes;
	pthread_t thread;
	pthread_attr_init(&attributes);
	pthread_attr_setstacksize(&attributes, 64 * 1024);
	pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&thread, &attributes, watch_thread, NULL) != 0)
		xsdk_log_write("stub: the watch thread didn't start");
	pthread_attr_destroy(&attributes);
}

// XAM keeps the title ID of the package it last looked for a title update of (0x81AA276C) and skips the search for a launch of
// that title again. The launcher carries the game's title ID, so launching the launcher fills that word with the game's ID and the
// search for the game itself never runs (found with the launchwatch recorder, 2026-12-16). The word is cleared before the launch
// call when it holds the game's title ID, so that the search runs. The address is from kernel 17559's XAM: on any other build
// nothing is written.
enum { XAM_UPDATE_TITLE = 0x81AA276C, XAM_BUILD = 17559 };

static void cache_reset(uint32_t title_id)
{
	if (XboxKrnlVersion->build != XAM_BUILD)
		return;
	volatile uint32_t *const word = (volatile uint32_t *)XAM_UPDATE_TITLE;
	const uint32_t cached = *word;
	xsdk_log_write("stub: XAM's cached update title is %08X", (unsigned)cached);
	if (cached == title_id && title_id != 0)
		*word = 0;
}

int main(void)
{
	LaunchRequest request;
	memset(&request, 0, sizeof request);
	if (xsdk_launch_data(&request, sizeof request) != sizeof request || request.magic != REQUEST_MAGIC) {
		xsdk_log_write("stub: started without a game to launch");
		return 1;
	}
	uint32_t device_id;
	const uint32_t found = xsdk_save_device(&device_id);
	if (found != ERROR_SUCCESS) {
		xsdk_log_write("stub: no hard disk: 0x%08X", (unsigned)found);
		return 1;
	}
	XCONTENT_DATA data;
	memset(&data, 0, sizeof data);
	data.device_id = device_id;
	data.content_type = request.content_type;
	request.file[sizeof request.file - 1] = 0;
	request.update[sizeof request.update - 1] = 0;
	strcpy(data.file_name, request.file);
	xsdk_log_write("stub: XamContentLaunchImage of %s (device %08X, type %08X), way %u, update \"%s\"", data.file_name,
		(unsigned)device_id, (unsigned)data.content_type, (unsigned)request.variant, request.update);
	static const uint32_t users[] = { 0xFE, 0xFF, 0 };
	// The ways to start a game that has a title update, tried one a launch: the usual way doesn't make the game see its update,
	// though the stock dashboard's does. 1: the game's package is mounted and its default.xex started from the mount. 2: the
	// update is mounted first, and the usual start follows. 3: both mounted and the start from the mount.
	const uint32_t way = request.variant;
	// 4 and 5: the launcher carries the game's media ID and versions (the dashboard does that); 5 mounts the update as 2 does.
	if ((way == 2 || way == 3 || way == 5) && request.update[0])
		(void)mount(users[0], "upd", device_id, UPDATE_TYPE, request.update);
	if (way == 1 || way == 3) {
		// The package refused to mount for user FE (0x65B): the other users are tried.
		for (size_t u = 0; u < sizeof users / sizeof users[0]; u++) {
			xsdk_log_write("stub: mounting the package as user %02X", (unsigned)users[u]);
			if (mount(users[u], "pkg", device_id, request.content_type, request.file) == ERROR_SUCCESS) {
				xsdk_log_write("stub: XamLoaderLaunchTitle of pkg:\\default.xex");
				XamLoaderLaunchTitle("pkg:\\default.xex", 0);
				xsdk_log_write("stub: XamLoaderLaunchTitle returned");
				break;
			}
		}
	}
	// 8 and 9: the way the Emerald dashboard starts an XBLA package: XamContentOpenFile (XAM ordinal 0x269) mounts the package by its
	// path as a drive, user FE, flags 0x4000003, and XLaunchNewImage (XamLoaderLaunchTitle) starts "xbla:\default.xex" from it. 9
	// mounts the update the same way as well.
	// 12: how an original Xbox game is started, as Aurora does it: XAM ordinal 0x257 takes the package's path and the name of the program in
	// it. It mounts the package as the drive XSYSLAUNCH, like XamContentOpenFile, and calls XamLoaderLaunchTitleEx with the name and
	// that drive; for a .xbe the system itself starts the emulator and gives it the launch data. It returns only if that failed.
	if (way == 12) {
		HANDLE xam = 0;
		void *launch_package = NULL;
		if (XexGetModuleHandle("xam.xex", &xam) == 0 && NT_SUCCESS(XexGetProcedureAddress(xam, 0x257, &launch_package)) && launch_package) {
			char path[200];
			snprintf(path, sizeof path, "\\Device\\Harddisk0\\Partition1\\Content\\0000000000000000\\%08X\\%08X\\%s", (unsigned)request.title_id,
				(unsigned)request.content_type, request.file);
			xsdk_log_write("stub: XAM ordinal 0x257 of %s, default.xbe", path);
			const uint32_t result = ((uint32_t (*)(const char *, const char *))launch_package)(path, "default.xbe");
			xsdk_log_write("stub: XAM ordinal 0x257 returned 0x%08X", (unsigned)result);
		} else {
			xsdk_log_write("stub: XAM ordinal 0x257 not found");
		}
		return 1;
	}
	// 13: a .xbe in an ordinary folder (the file explorer's "start with the emulator"), as Aurora starts a file: the hard disk is
	// linked as the drive Hdd1: (this launcher has no such link), the .xbe's name is given as launch data (four zero bytes and the
	// name in 0x2C bytes), and the path "Hdd1:\folder\name.xbe" is started; for a .xbe the system starts the emulator itself.
	// Found by watching Aurora and by trying: XAM ordinal 0x257, which starts an installed package, refuses a folder or a file.
	if (way == 13) {
		request.folder[sizeof request.folder - 1] = 0;
		const char *const tail = request.folder + (strlen(request.folder) > 29 ? 29 : strlen(request.folder));
		const ANSI_STRING link = { 9, 10, "\\??\\Hdd1:" };
		const ANSI_STRING target = { 28, 29, "\\Device\\Harddisk0\\Partition1" };
		(void)ObDeleteSymbolicLink(&link);
		xsdk_log_write("stub: linking \\??\\Hdd1: returned 0x%08X", (unsigned)ObCreateSymbolicLink(&link, &target));
		uint8_t record[0x34];
		memset(record, 0, sizeof record);
		strncpy((char *)record + 4, request.file, 0x2B);
		xsdk_log_write("stub: XamLoaderSetLaunchData returned 0x%08X", (unsigned)XamLoaderSetLaunchData(record, sizeof record));
		char path[sizeof request.folder + 64];
		snprintf(path, sizeof path, "Hdd1:\\%s\\%s", tail, request.file);
		xsdk_log_write("stub: XamLoaderLaunchTitle of %s", path);
		XamLoaderLaunchTitle(path, 0);
		xsdk_log_write("stub: XamLoaderLaunchTitle returned");
		return 1;
	}
	if (way == 8 || way == 9) {
		HANDLE xam = 0;
		void *open_file = NULL;
		if (XexGetModuleHandle("xam.xex", &xam) == 0 && NT_SUCCESS(XexGetProcedureAddress(xam, 0x269, &open_file)) && open_file) {
			typedef uint32_t (*OpenFile)(uint32_t, const char *, const char *, uint32_t, uint32_t, uint32_t, uint32_t *);
			char path[200];
			if (way == 9 && request.update[0]) {
				snprintf(path, sizeof path, "\\Device\\Harddisk0\\Partition1\\Content\\0000000000000000\\%08X\\000B0000\\%s", (unsigned)request.title_id,
					request.update);
				const uint32_t update = ((OpenFile)open_file)(0xFE, "xupd", path, 0x4000003, 0, 0, NULL);
				xsdk_log_write("stub: XamContentOpenFile xupd: %s gave 0x%08X", path, (unsigned)update);
			}
			// Which name of the drive XAM takes isn't known: each is tried until one opens.
			static const char *const forms[] = { "\\Device\\Harddisk0\\Partition1", "\\??\\hdd:", "\\??\\Hdd1:", "\\??\\Harddisk0\\Partition1" };
			uint32_t opened = ERROR_INVALID_PARAMETER;
			for (size_t form = 0; form < sizeof forms / sizeof forms[0] && opened != ERROR_SUCCESS; form++) {
				snprintf(path, sizeof path, "%s\\Content\\0000000000000000\\%08X\\%08X\\%s", forms[form], (unsigned)request.title_id,
					(unsigned)request.content_type, request.file);
				opened = ((OpenFile)open_file)(0xFE, "xbla", path, 0x4000003, 0, 0, NULL);
				xsdk_log_write("stub: XamContentOpenFile xbla: %s gave 0x%08X", path, (unsigned)opened);
			}
			if (opened == ERROR_SUCCESS) {
				xsdk_log_write("stub: XamLoaderLaunchTitle of xbla:\\default.xex");
				XamLoaderLaunchTitle("xbla:\\default.xex", 0);
				xsdk_log_write("stub: XamLoaderLaunchTitle returned");
			}
		} else {
			xsdk_log_write("stub: XamContentOpenFile not found");
		}
	}
	// 6 and 7: XamContentLaunchImageInternalEx (XAM ordinal 0x294, which the dashboard Silverdash360 starts packages with) takes
	// the 0x200-byte internal record instead: device, type, file name at 0x108, title ID at 0x140, length at 0x148. 7 mounts the
	// update first.
	if (way == 7 && request.update[0])
		(void)mount(users[0], "upd", device_id, UPDATE_TYPE, request.update);
	if (way == 6 || way == 7) {
		static uint8_t record[0x200] __attribute__((aligned(16)));
		memset(record, 0, sizeof record);
		memcpy(record + 0x00, &data.device_id, 4);
		memcpy(record + 0x04, &data.content_type, 4);
		memcpy(record + 0x108, request.file, 42);
		memcpy(record + 0x140, &request.title_id, 4);
		memcpy(record + 0x148, &request.package_bytes, 8);
		HANDLE xam = 0;
		void *function = NULL;
		if (XexGetModuleHandle("xam.xex", &xam) == 0 && NT_SUCCESS(XexGetProcedureAddress(xam, 0x294, &function)) && function) {
			xsdk_log_write("stub: XamContentLaunchImageInternalEx at %p", function);
			const uint32_t result = ((uint32_t (*)(const void *, const char *, uint32_t))function)(record, "default.xex", 0);
			xsdk_log_write("stub: XamContentLaunchImageInternalEx returned 0x%08X", (unsigned)result);
		} else {
			xsdk_log_write("stub: XamContentLaunchImageInternalEx not found");
		}
	}
	cache_reset(request.title_id);
	watch_start();
	for (size_t u = 0; u < sizeof users / sizeof users[0]; u++) {
		const uint32_t result = XamContentLaunchImage(users[u], &data, "default.xex");
		// It doesn't return when it works.
		xsdk_log_write("stub: XamContentLaunchImage(user %02X) returned 0x%08X", (unsigned)users[u], (unsigned)result);
	}
	return 1;
}
