// debuglink.xex: a plugin that stays loaded across titles and lets one PC on the home network read and write files, see
// what is running, go back to the dashboard and restart the console. The PC's side is tools/dbg.py.
//
// It does nothing unless debug.txt is beside the dashboard:
//     token=<at least 8 characters>
//     allow=<the PC's IPv4 address>        (optional; without it any address with the token is answered)
// This is full control of the console's hard disk, over plain TCP: for a home network only, never forwarded to the internet.
//
// One command a connection, a line "<token> <COMMAND> [arguments]\n"; paths are from the hard disk's root, with / or \, and
// are the rest of the line. The answer is "OK <bytes>\n" and that many bytes, or "ERR <reason>\n".
//     STATUS               the title that is running, the kernel
//     LS <path>            a folder: "d 0 name" or "f <bytes> name" a line
//     GET <from> <path>    the file from byte <from>; a negative <from> is that many bytes from the end
//     PUT <bytes> <path>   then the bytes; replaces the file
//     DEL <path>           a file
//     DASH                 end the title: the console goes back to its dashboard
//     REBOOT               restart the console

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "xsdk/kernel.h"
#include "xsdk/plugin.h"

#define HOME "\\Device\\Harddisk0\\Partition1\\PeerPressure\\Metrodash\\"
#define ROOT "\\Device\\Harddisk0\\Partition1\\"
#define CONFIG_PATH HOME "debug.txt"
#define TRIES_PATH HOME "debug.tries"
#define LOG_FOLDER HOME "logs"
#define LOG_PATH HOME "logs\\debuglink.log"
// The settings' Logging switch (logging.c): while this file is there nothing is written to the log.
#define NOLOG_PATH HOME "nolog.txt"
static bool no_log;
#define xsdk_plugin_log(...) (no_log ? (void)0 : xsdk_plugin_log(__VA_ARGS__))

enum {
	PORT = 7360,
	// The caller type of a system application: its sockets stay when titles change.
	CALLER = 2,
	FAMILY_INET = 2,
	TYPE_STREAM = 1,
	PROTOCOL_TCP = 6,
	LEVEL_SOCKET = 0xFFFF,
	OPTION_REUSE_ADDRESS = 0x0004,
	// Lets the socket talk to a machine that isn't an Xbox (as xsdk's sockets do).
	OPTION_MARK_INSECURE = 0x5801,
	STARTUP_BYTES = 13,
	STARTUP_BYPASS_SECURITY = 0x01,
	WSA_DATA_BYTES = 512,
	WAIT_SECONDS = 15,
	PATH_BYTES = 300,
	LINE_BYTES = 420,
	BLOCK_BYTES = 4096,
};

typedef struct {
	uint16_t family;
	uint16_t port;
	uint32_t address;
	uint8_t zero[8];
} Address;

static char token[64];
static uint32_t allowed;
// One connection at a time, so one block does for everything.
static uint8_t block[BLOCK_BYTES] __attribute__((aligned(16)));
static uint32_t (*current_title)(void);

static void sleep_ms(uint32_t milliseconds)
{
	const int64_t interval = -(int64_t)milliseconds * 10000;
	(void)KeDelayExecutionThread(1, 0, &interval);
}

// ---- files

static ANSI_STRING ansi(const char *text)
{
	const ANSI_STRING string = { (uint16_t)strlen(text), (uint16_t)(strlen(text) + 1), text };
	return string;
}

static NTSTATUS open_file(HANDLE *file, const char *path, uint32_t access, uint32_t disposition, uint32_t options)
{
	const ANSI_STRING name = ansi(path);
	const OBJECT_ATTRIBUTES attributes = { .name = &name };
	IO_STATUS_BLOCK io_status;
	return NtCreateFile(file, access | SYNCHRONIZE, &attributes, &io_status, NULL, FILE_ATTRIBUTE_NORMAL,
		FILE_SHARE_READ | FILE_SHARE_WRITE, disposition, FILE_SYNCHRONOUS_IO_NONALERT | options);
}

static bool file_size(const char *path, uint64_t *bytes)
{
	const ANSI_STRING name = ansi(path);
	const OBJECT_ATTRIBUTES attributes = { .name = &name };
	FILE_NETWORK_OPEN_INFORMATION information;
	if (!NT_SUCCESS(NtQueryFullAttributesFile(&attributes, &information)) || (information.attributes & FILE_ATTRIBUTE_DIRECTORY))
		return false;
	*bytes = information.end_of_file;
	return true;
}

static bool delete_file(const char *path)
{
	HANDLE file;
	if (!NT_SUCCESS(open_file(&file, path, DELETE, FILE_OPEN, FILE_NON_DIRECTORY_FILE)))
		return false;
	IO_STATUS_BLOCK io_status;
	const FILE_DISPOSITION_INFORMATION disposition = { .delete_file = 1 };
	const NTSTATUS status = NtSetInformationFile(file, &io_status, &disposition, sizeof disposition,
		FILE_DISPOSITION_INFORMATION_CLASS);
	(void)NtClose(file);
	return NT_SUCCESS(status);
}

// The device path of a path from the hard disk's root; false if it doesn't fit.
static bool device_path(const char *from, char *out)
{
	uint32_t n = sizeof ROOT - 1;
	memcpy(out, ROOT, n);
	while (*from == '/' || *from == '\\')
		from++;
	for (; *from; from++) {
		if (n + 1 >= PATH_BYTES)
			return false;
		out[n++] = *from == '/' ? '\\' : *from;
	}
	while (n > sizeof ROOT - 1 && out[n - 1] == '\\')
		n--;
	out[n] = 0;
	return true;
}

// ---- the socket

static bool wait_for(int32_t socket, bool writing)
{
	WSA_FD_SET set;
	set.count = 1;
	set.sockets[0] = socket;
	const WSA_TIMEVAL limit = { WAIT_SECONDS, 0 };
	return NetDll_select(CALLER, 0, writing ? NULL : &set, writing ? &set : NULL, NULL, &limit) == 1;
}

static bool send_all(int32_t socket, const void *data, uint32_t length)
{
	const uint8_t *at = data;
	while (length) {
		if (!wait_for(socket, true))
			return false;
		const int32_t sent = NetDll_send(CALLER, socket, at, (int32_t)length, 0);
		if (sent <= 0)
			return false;
		at += sent;
		length -= (uint32_t)sent;
	}
	return true;
}

static int32_t receive(int32_t socket, void *data, uint32_t length)
{
	if (!wait_for(socket, false))
		return -1;
	return NetDll_recv(CALLER, socket, data, (int32_t)length, 0);
}

static void put_text(char *out, uint32_t *n, uint32_t max, const char *text)
{
	while (*text && *n + 1 < max)
		out[(*n)++] = *text++;
	out[*n] = 0;
}

static void put_number(char *out, uint32_t *n, uint32_t max, uint64_t value, uint32_t base)
{
	char digits[24];
	uint32_t count = 0;
	do {
		digits[count++] = "0123456789ABCDEF"[value % base];
		value /= base;
	} while (value);
	while (count && *n + 1 < max)
		out[(*n)++] = digits[--count];
	out[*n] = 0;
}

static bool send_header(int32_t socket, uint64_t bytes)
{
	char line[40];
	uint32_t n = 0;
	put_text(line, &n, sizeof line, "OK ");
	put_number(line, &n, sizeof line, bytes, 10);
	put_text(line, &n, sizeof line, "\n");
	return send_all(socket, line, n);
}

static void send_error(int32_t socket, const char *reason)
{
	(void)send_all(socket, "ERR ", 4);
	(void)send_all(socket, reason, (uint32_t)strlen(reason));
	(void)send_all(socket, "\n", 1);
}

// An error with the kernel's status, in hex.
static void send_status(int32_t socket, const char *reason, NTSTATUS status)
{
	char text[80];
	uint32_t n = 0;
	put_text(text, &n, sizeof text, reason);
	put_text(text, &n, sizeof text, ", status 0x");
	put_number(text, &n, sizeof text, (uint32_t)status, 16);
	send_error(socket, text);
}

// ---- the commands

static void command_status(int32_t socket)
{
	char text[96];
	uint32_t n = 0;
	put_text(text, &n, sizeof text, "title ");
	put_number(text, &n, sizeof text, current_title ? current_title() : 0, 16);
	put_text(text, &n, sizeof text, "\nkernel ");
	put_number(text, &n, sizeof text, XboxKrnlVersion->build, 10);
	put_text(text, &n, sizeof text, "\n");
	if (send_header(socket, n))
		(void)send_all(socket, text, n);
}

// A folder is sent as it is read, so its length isn't known first: "OK -" and the lines, to the end of the connection.
static void command_list(int32_t socket, const char *path)
{
	HANDLE folder;
	char open_path[PATH_BYTES + 1];
	uint32_t length = (uint32_t)strlen(path);
	memcpy(open_path, path, length + 1);
	// The root itself is the partition with its backslash.
	if (length == sizeof ROOT - 2) {
		open_path[length++] = '\\';
		open_path[length] = 0;
	}
	if (!NT_SUCCESS(open_file(&folder, open_path, GENERIC_READ, FILE_OPEN, FILE_DIRECTORY_FILE))) {
		send_error(socket, "no such folder");
		return;
	}
	if (send_all(socket, "OK -\n", 5)) {
		uint32_t restart = 1;
		for (;;) {
			IO_STATUS_BLOCK io_status;
			FILE_DIRECTORY_INFORMATION *const entry = (FILE_DIRECTORY_INFORMATION *)(void *)block;
			if (!NT_SUCCESS(NtQueryDirectoryFile(folder, 0, NULL, NULL, &io_status, entry, 512, NULL, restart)))
				break;
			restart = 0;
			char line[320];
			uint32_t n = 0;
			put_text(line, &n, sizeof line, entry->attributes & FILE_ATTRIBUTE_DIRECTORY ? "d " : "f ");
			put_number(line, &n, sizeof line, entry->end_of_file, 10);
			put_text(line, &n, sizeof line, " ");
			for (uint32_t i = 0; i < entry->file_name_length && n + 2 < sizeof line; i++)
				line[n++] = entry->file_name[i];
			line[n++] = '\n';
			if (!send_all(socket, line, n))
				break;
		}
	}
	(void)NtClose(folder);
}

static void command_get(int32_t socket, int64_t from, const char *path)
{
	// Opened first and sized through the handle: a log that is being written can be read, if its writer shares it.
	HANDLE file;
	const NTSTATUS opened = open_file(&file, path, GENERIC_READ, FILE_OPEN, FILE_NON_DIRECTORY_FILE);
	if (!NT_SUCCESS(opened)) {
		send_status(socket, "can't open it", opened);
		return;
	}
	IO_STATUS_BLOCK sized;
	FILE_NETWORK_OPEN_INFORMATION information;
	const NTSTATUS asked = NtQueryInformationFile(file, &sized, &information, sizeof information,
		FILE_NETWORK_OPEN_INFORMATION_CLASS);
	if (!NT_SUCCESS(asked)) {
		send_status(socket, "can't size it", asked);
		(void)NtClose(file);
		return;
	}
	const uint64_t size = information.end_of_file;
	uint64_t offset = from >= 0 ? (uint64_t)from : (uint64_t)-from < size ? size - (uint64_t)-from : 0;
	if (offset > size)
		offset = size;
	// What the file holds now; a log may grow while it is sent.
	uint64_t left = size - offset;
	if (send_header(socket, left)) {
		while (left) {
			const uint32_t want = left > BLOCK_BYTES ? BLOCK_BYTES : (uint32_t)left;
			IO_STATUS_BLOCK io_status;
			if (!NT_SUCCESS(NtReadFile(file, 0, NULL, NULL, &io_status, block, want, &offset)) || !io_status.information)
				break;
			if (!send_all(socket, block, (uint32_t)io_status.information))
				break;
			offset += io_status.information;
			left -= io_status.information;
		}
	}
	(void)NtClose(file);
}

// got: bytes of the file that came with the command line, at start.
static void command_put(int32_t socket, uint64_t bytes, const char *path, const uint8_t *start, uint32_t got)
{
	HANDLE file;
	if (!NT_SUCCESS(open_file(&file, path, GENERIC_WRITE, FILE_OVERWRITE_IF, FILE_NON_DIRECTORY_FILE))) {
		send_error(socket, "can't write it");
		return;
	}
	uint64_t done = 0;
	bool ok = true;
	IO_STATUS_BLOCK io_status;
	if (got > bytes)
		got = (uint32_t)bytes;
	if (got) {
		ok = NT_SUCCESS(NtWriteFile(file, 0, NULL, NULL, &io_status, start, got, NULL));
		done = got;
	}
	while (ok && done < bytes) {
		const uint32_t want = bytes - done > BLOCK_BYTES ? BLOCK_BYTES : (uint32_t)(bytes - done);
		const int32_t came = receive(socket, block, want);
		ok = came > 0 && NT_SUCCESS(NtWriteFile(file, 0, NULL, NULL, &io_status, block, (uint32_t)came, NULL));
		if (ok)
			done += (uint32_t)came;
	}
	(void)NtClose(file);
	if (ok)
		(void)send_header(socket, 0);
	else
		send_error(socket, "the file is incomplete");
}

static void restart_console(void)
{
	HANDLE kernel = 0;
	void *address = NULL;
	// HalReturnToFirmware, 1 a reboot.
	if (XexGetModuleHandle("xboxkrnl.exe", &kernel) == 0 && NT_SUCCESS(XexGetProcedureAddress(kernel, 0x28, &address)) && address)
		((void (*)(uint32_t))address)(1);
}

static bool read_number(const char **at, int64_t *value)
{
	const char *p = *at;
	const bool negative = *p == '-';
	if (negative)
		p++;
	if (*p < '0' || *p > '9')
		return false;
	int64_t n = 0;
	for (; *p >= '0' && *p <= '9'; p++) {
		if (n > (int64_t)1 << 40)
			return false;
		n = n * 10 + (*p - '0');
	}
	if (*p == ' ')
		p++;
	*at = p;
	*value = negative ? -n : n;
	return true;
}

static void serve(int32_t socket)
{
	char line[LINE_BYTES];
	uint32_t length = 0;
	char *end = NULL;
	while (!end) {
		if (length + 1 >= sizeof line)
			return;
		const int32_t came = receive(socket, line + length, sizeof line - 1 - length);
		if (came <= 0)
			return;
		end = memchr(line + length, '\n', (size_t)came);
		length += (uint32_t)came;
	}
	*end = 0;
	const uint8_t *const rest = (const uint8_t *)end + 1;
	const uint32_t rest_bytes = length - (uint32_t)(end + 1 - line);
	if (end > line && end[-1] == '\r')
		end[-1] = 0;

	// The token, compared whole whatever is wrong with it, and a wrong one answered after a second.
	const uint32_t token_length = (uint32_t)strlen(token);
	uint32_t wrong = strlen(line) <= token_length || line[token_length] != ' ';
	for (uint32_t i = 0; i < token_length && i < strlen(line); i++)
		wrong |= (uint32_t)(line[i] ^ token[i]);
	if (wrong) {
		sleep_ms(1000);
		send_error(socket, "token");
		return;
	}
	const char *at = line + token_length + 1;
	xsdk_plugin_log("debuglink: %s", at);

	char path[PATH_BYTES];
	int64_t number;
	if (!strcmp(at, "STATUS")) {
		command_status(socket);
	} else if (!strncmp(at, "LS ", 3) && device_path(at + 3, path)) {
		command_list(socket, path);
	} else if (!strncmp(at, "GET ", 4)) {
		at += 4;
		if (read_number(&at, &number) && device_path(at, path))
			command_get(socket, number, path);
		else
			send_error(socket, "GET <from> <path>");
	} else if (!strncmp(at, "PUT ", 4)) {
		at += 4;
		if (read_number(&at, &number) && number >= 0 && *at && device_path(at, path))
			command_put(socket, (uint64_t)number, path, rest, rest_bytes);
		else
			send_error(socket, "PUT <bytes> <path>");
	} else if (!strncmp(at, "DEL ", 4) && device_path(at + 4, path)) {
		if (delete_file(path))
			(void)send_header(socket, 0);
		else
			send_error(socket, "not deleted");
	} else if (!strcmp(at, "DASH")) {
		(void)send_header(socket, 0);
		sleep_ms(300);
		XamLoaderLaunchTitle(NULL, 0);
	} else if (!strcmp(at, "REBOOT")) {
		(void)send_header(socket, 0);
		sleep_ms(500);
		restart_console();
	} else {
		send_error(socket, "unknown command");
	}
}

// ---- starting

// "a.b.c.d" as the network carries it (the console's own order), or 0.
static uint32_t parse_address(const char *text)
{
	uint32_t address = 0;
	for (uint32_t part = 0; part < 4; part++) {
		uint32_t value = 0, digits = 0;
		for (; *text >= '0' && *text <= '9' && digits < 3; text++, digits++)
			value = value * 10 + (uint32_t)(*text - '0');
		if (!digits || value > 255 || (part < 3 && *text++ != '.'))
			return 0;
		address = address << 8 | value;
	}
	return address;
}

static bool read_config(void)
{
	HANDLE file;
	if (!NT_SUCCESS(open_file(&file, CONFIG_PATH, GENERIC_READ, FILE_OPEN, FILE_NON_DIRECTORY_FILE)))
		return false;
	char text[256];
	IO_STATUS_BLOCK io_status;
	const NTSTATUS status = NtReadFile(file, 0, NULL, NULL, &io_status, text, sizeof text - 1, NULL);
	(void)NtClose(file);
	if (!NT_SUCCESS(status))
		return false;
	text[io_status.information] = 0;
	for (char *line = text; line && *line;) {
		char *const next = strchr(line, '\n');
		if (next)
			*next = 0;
		if (!strncmp(line, "token=", 6)) {
			uint32_t n = 0;
			for (const char *p = line + 6; *p > ' ' && n + 1 < sizeof token; p++)
				token[n++] = *p;
			token[n] = 0;
		} else if (!strncmp(line, "allow=", 6)) {
			allowed = parse_address(line + 6);
			// An address that can't be read must not mean "anyone".
			if (!allowed)
				return false;
		}
		line = next ? next + 1 : NULL;
	}
	return strlen(token) >= 8;
}

// The listening socket, or -1.
static int32_t listen_socket(void)
{
	const int32_t listener = NetDll_socket(CALLER, FAMILY_INET, TYPE_STREAM, PROTOCOL_TCP);
	if (listener == -1)
		return -1;
	const uint32_t on = 1;
	const Address address = { .family = FAMILY_INET, .port = PORT };
	if (NetDll_setsockopt(CALLER, listener, LEVEL_SOCKET, OPTION_MARK_INSECURE, &on, sizeof on) != 0 ||
		(NetDll_setsockopt(CALLER, listener, LEVEL_SOCKET, OPTION_REUSE_ADDRESS, &on, sizeof on),
		 NetDll_bind(CALLER, listener, &address, sizeof address) != 0) ||
		NetDll_listen(CALLER, listener, 4) != 0) {
		xsdk_plugin_log("debuglink: can't listen, error %d", (int)NetDll_WSAGetLastError());
		(void)NetDll_closesocket(CALLER, listener);
		return -1;
	}
	return listener;
}

void plugin_main(HANDLE module)
{
	(void)module;
	{
		HANDLE folder;
		if (NT_SUCCESS(open_file(&folder, LOG_FOLDER, GENERIC_READ, FILE_OPEN_IF, FILE_DIRECTORY_FILE)))
			(void)NtClose(folder);
	}
	uint64_t size;
	if (file_size(LOG_PATH, &size) && size > 128 * 1024)
		(void)delete_file(LOG_PATH);
	xsdk_plugin_log_open(LOG_PATH);
	{
		uint64_t marker;
		no_log = file_size(NOLOG_PATH, &marker);
	}
	if (!read_config()) {
		xsdk_plugin_log("debuglink: no usable debug.txt; unloading");
		(void)delete_file(TRIES_PATH);
		return;
	}
	{
		HANDLE xam = 0;
		void *address = NULL;
		// XamGetCurrentTitleId.
		if (XexGetModuleHandle("xam.xex", &xam) == 0 && NT_SUCCESS(XexGetProcedureAddress(xam, 463, &address)))
			current_title = (uint32_t (*)(void))address;
	}

	const uint8_t params[STARTUP_BYTES] = { STARTUP_BYTES, STARTUP_BYPASS_SECURITY };
	static uint8_t wsa_data[WSA_DATA_BYTES];
	int32_t listener = -1;
	uint32_t seconds = 0;
	bool proved = false, started = false;
	for (;;) {
		if (listener == -1) {
			// The network may not be up yet when the dashboard loads this.
			if (!started)
				started = NetDll_XNetStartup(CALLER, params) == 0 && NetDll_WSAStartup(CALLER, 0x0202, wsa_data) == 0;
			if (started)
				listener = listen_socket();
			if (listener != -1)
				xsdk_plugin_log("debuglink: listening on port %u", (unsigned)PORT);
			else
				sleep_ms(3000);
		} else {
			WSA_FD_SET set;
			set.count = 1;
			set.sockets[0] = listener;
			const WSA_TIMEVAL limit = { 3, 0 };
			const int32_t ready = NetDll_select(CALLER, 0, &set, NULL, NULL, &limit);
			if (ready == 1) {
				Address from = { 0 };
				int32_t from_length = sizeof from;
				const int32_t client = NetDll_accept(CALLER, listener, &from, &from_length);
				if (client != -1) {
					if (!allowed || from.address == allowed)
						serve(client);
					else
						xsdk_plugin_log("debuglink: refused %08X", (unsigned)from.address);
					(void)NetDll_shutdown(CALLER, client, 1);
					(void)NetDll_closesocket(CALLER, client);
				}
			} else if (ready < 0) {
				(void)NetDll_closesocket(CALLER, listener);
				listener = -1;
				sleep_ms(1000);
			}
		}
		// The switch may have been moved since.
		uint64_t marker;
		no_log = file_size(NOLOG_PATH, &marker);
		// Having run for half a minute, this start has proved itself.
		if (!proved && (seconds += 3) >= 30) {
			(void)delete_file(TRIES_PATH);
			proved = true;
		}
	}
}
