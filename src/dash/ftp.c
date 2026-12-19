// A small FTP server for the dashboard: one client at a time, passive mode, login xbox / xbox.
// The root lists the drives: /Hdd1 is hdd: (the data partition, where Content lives), /Usb0 to /Usb2 the USB drives,
// /Game the folder the dashboard runs from.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ftp.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/net.h"

enum {
	FTP_PORT = 21,
	PASV_FIRST = 50000,
	PASV_COUNT = 200,
	LINE_BYTES = 600,
	PATH_BYTES = 520,
	CHUNK_BYTES = 64 * 1024,
	IO_TIMEOUT_S = 30,
};

typedef struct {
	const char *name;
	const char *drive;
} Mount;

// The first MOUNTS_PUBLIC are always there. The rest are the partitions that have no drive name, which are given one
// (device_links), and "Device", the kernel's own device tree: they reach the console's system files, so they are only there
// when game:\ftpdevices.txt exists (read when the server starts).
enum { MOUNTS_PUBLIC = 5 };
static bool devices_on;
static const Mount mounts[] = { { "Hdd1", "hdd:" }, { "Usb0", "usb0:" }, { "Usb1", "usb1:" }, { "Usb2", "usb2:" },
	{ "Game", "game:" }, { "SysExt", "sysext:" }, { "SysPart", "syspart:" }, { "Part0", "part0:" }, { "Cache0", "cache0:" },
	{ "Cache1", "cache1:" }, { "Flash", "flash:" }, { "HddX", "hddx:" }, { "Device", "/Device" } };

static const struct {
	const char *link, *device;
} device_links[] = {
	{ "\\??\\sysext:", "\\Device\\Harddisk0\\SystemExtPartition" },
	{ "\\??\\syspart:", "\\Device\\Harddisk0\\SystemPartition" },
	{ "\\??\\part0:", "\\Device\\Harddisk0\\Partition0" },
	{ "\\??\\cache0:", "\\Device\\Harddisk0\\Cache0" },
	{ "\\??\\cache1:", "\\Device\\Harddisk0\\Cache1" },
	{ "\\??\\flash:", "\\Device\\Flash" },
};

static void make_device_links(void)
{
	devices_on = access("game:/ftpdevices.txt", F_OK) == 0;
	if (!devices_on)
		return;
	for (size_t i = 0; i < sizeof device_links / sizeof device_links[0]; i++) {
		const ANSI_STRING link = { (uint16_t)strlen(device_links[i].link), (uint16_t)(strlen(device_links[i].link) + 1),
			device_links[i].link };
		const ANSI_STRING target = { (uint16_t)strlen(device_links[i].device), (uint16_t)(strlen(device_links[i].device) + 1),
			device_links[i].device };
		(void)ObDeleteSymbolicLink(&link);
		const NTSTATUS status = ObCreateSymbolicLink(&link, &target);
		if (!NT_SUCCESS(status))
			xsdk_log_write("ftp: linking %s failed: 0x%08X", device_links[i].link, (unsigned)status);
	}
}

static volatile bool ftp_up;

bool ftp_is_up(void)
{
	return ftp_up;
}

static void reply(int fd, const char *format, ...)
{
	char line[LINE_BYTES + 16];
	va_list args;
	va_start(args, format);
	int n = vsnprintf(line, LINE_BYTES, format, args);
	va_end(args);
	if (n < 0)
		return;
	if (n > LINE_BYTES - 3)
		n = LINE_BYTES - 3;
	line[n++] = '\r';
	line[n++] = '\n';
	(void)send(fd, line, (size_t)n, 0);
}

// Makes an absolute, normalised virtual path from cwd and arg ("a/../b" and "//" folded) into out.
static void join_path(const char *cwd, const char *arg, char *out, size_t out_bytes)
{
	char combined[PATH_BYTES * 2];
	if (arg[0] == '/')
		snprintf(combined, sizeof combined, "%s", arg);
	else
		snprintf(combined, sizeof combined, "%s/%s", cwd, arg);
	char parts[32][96];
	int count = 0;
	char *save = NULL;
	for (char *token = strtok_r(combined, "/", &save); token; token = strtok_r(NULL, "/", &save)) {
		if (!strcmp(token, ".") || !*token)
			continue;
		if (!strcmp(token, "..")) {
			if (count)
				count--;
			continue;
		}
		if (count < 32)
			snprintf(parts[count++], sizeof parts[0], "%s", token);
	}
	size_t n = 0;
	out[0] = 0;
	for (int i = 0; i < count && n + 1 < out_bytes; i++)
		n += (size_t)snprintf(out + n, out_bytes - n, "/%s", parts[i]);
	if (n >= out_bytes)
		out[out_bytes - 1] = 0;
	if (!count)
		snprintf(out, out_bytes, "/");
}

// The console's path for a virtual one: 0 for a real path in real, 1 for the root, -1 for none.
static int real_path(const char *virt, char *real, size_t real_bytes)
{
	if (!strcmp(virt, "/"))
		return 1;
	const char *rest = virt + 1;
	const char *slash = strchr(rest, '/');
	const size_t name_bytes = slash ? (size_t)(slash - rest) : strlen(rest);
	for (size_t i = 0; i < (devices_on ? sizeof mounts / sizeof mounts[0] : (size_t)MOUNTS_PUBLIC); i++) {
		if (strlen(mounts[i].name) == name_bytes && strncasecmp(rest, mounts[i].name, name_bytes) == 0) {
			snprintf(real, real_bytes, "%s/%s", mounts[i].drive, slash ? slash + 1 : "");
			return 0;
		}
	}
	return -1;
}

typedef struct {
	int control;
	int passive;
	bool logged_in;
	bool user_ok;
	char cwd[PATH_BYTES];
	char rename_from[PATH_BYTES];
} Session;

static int open_passive(Session *s)
{
	if (s->passive >= 0) {
		close(s->passive);
		s->passive = -1;
	}
	static unsigned next_port;
	for (unsigned tries = 0; tries < PASV_COUNT; tries++) {
		const unsigned port = PASV_FIRST + (next_port++ % PASV_COUNT);
		const int fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0)
			return -1;
		struct sockaddr_in address;
		memset(&address, 0, sizeof address);
		address.sin_family = AF_INET;
		address.sin_port = htons((uint16_t)port);
		address.sin_addr.s_addr = htonl(INADDR_ANY);
		if (bind(fd, (struct sockaddr *)&address, sizeof address) == 0 && listen(fd, 1) == 0) {
			s->passive = fd;
			return (int)port;
		}
		close(fd);
	}
	return -1;
}

// Waits for the client's data connection.
static int accept_data(Session *s)
{
	if (s->passive < 0)
		return -1;
	struct pollfd p = { .fd = s->passive, .events = POLLIN };
	int fd = -1;
	if (poll(&p, 1, 10000) > 0)
		fd = accept(s->passive, NULL, NULL);
	close(s->passive);
	s->passive = -1;
	if (fd >= 0) {
		const struct timeval timeout = { .tv_sec = IO_TIMEOUT_S, .tv_usec = 0 };
		(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
		(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
	}
	return fd;
}

static void send_all(int fd, const char *data, size_t bytes)
{
	size_t sent = 0;
	while (sent < bytes) {
		const ssize_t n = send(fd, data + sent, bytes - sent, 0);
		if (n <= 0)
			return;
		sent += (size_t)n;
	}
}

static void list_entry(char *out, size_t out_bytes, const char *name, bool dir, off_t size, bool names_only)
{
	if (names_only)
		snprintf(out, out_bytes, "%s\r\n", name);
	else
		snprintf(out, out_bytes, "%crwxr-xr-x 1 xbox xbox %llu Jan 01  2020 %s\r\n", dir ? 'd' : '-',
			(unsigned long long)size, name);
}

static void cmd_list(Session *s, const char *arg, bool names_only)
{
	// "-a" and "-l" flags some clients send before the path.
	while (*arg == '-') {
		while (*arg && *arg != ' ')
			arg++;
		while (*arg == ' ')
			arg++;
	}
	char virt[PATH_BYTES], real[PATH_BYTES];
	join_path(s->cwd, arg, virt, sizeof virt);
	const int kind = real_path(virt, real, sizeof real);
	if (kind < 0) {
		reply(s->control, "550 No such folder");
		return;
	}
	reply(s->control, "150 Here it comes");
	const int data = accept_data(s);
	if (data < 0) {
		reply(s->control, "425 No data connection");
		return;
	}
	char line[PATH_BYTES + 120];
	if (kind == 1) {
		for (size_t i = 0; i < (devices_on ? sizeof mounts / sizeof mounts[0] : (size_t)MOUNTS_PUBLIC); i++) {
			list_entry(line, sizeof line, mounts[i].name, true, 0, names_only);
			send_all(data, line, strlen(line));
		}
	} else {
		DIR *dir = opendir(real);
		if (!dir) {
			close(data);
			reply(s->control, "550 Can't open that folder");
			return;
		}
		struct dirent *entry;
		while ((entry = readdir(dir)) != NULL) {
			if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
				continue;
			char full[PATH_BYTES + 300];
			snprintf(full, sizeof full, "%s/%s", real, entry->d_name);
			struct stat info;
			const bool have = stat(full, &info) == 0;
			list_entry(line, sizeof line, entry->d_name, have && S_ISDIR(info.st_mode), have ? info.st_size : 0,
				names_only);
			send_all(data, line, strlen(line));
		}
		closedir(dir);
	}
	close(data);
	reply(s->control, "226 Done");
}

static void cmd_retr(Session *s, const char *arg)
{
	char virt[PATH_BYTES], real[PATH_BYTES];
	join_path(s->cwd, arg, virt, sizeof virt);
	if (real_path(virt, real, sizeof real) != 0) {
		reply(s->control, "550 No such file");
		return;
	}
	const int file = open(real, O_RDONLY);
	if (file < 0) {
		reply(s->control, "550 Can't open that file");
		return;
	}
	reply(s->control, "150 Sending");
	const int data = accept_data(s);
	if (data < 0) {
		close(file);
		reply(s->control, "425 No data connection");
		return;
	}
	char *const chunk = malloc(CHUNK_BYTES);
	bool ok = chunk != NULL;
	while (ok) {
		const ssize_t n = read(file, chunk, CHUNK_BYTES);
		if (n < 0)
			ok = false;
		if (n <= 0)
			break;
		size_t sent = 0;
		while (sent < (size_t)n) {
			const ssize_t w = send(data, chunk + sent, (size_t)n - sent, 0);
			if (w <= 0) {
				ok = false;
				break;
			}
			sent += (size_t)w;
		}
	}
	free(chunk);
	close(file);
	close(data);
	reply(s->control, ok ? "226 Done" : "426 Transfer failed");
}

static void cmd_stor(Session *s, const char *arg)
{
	char virt[PATH_BYTES], real[PATH_BYTES];
	join_path(s->cwd, arg, virt, sizeof virt);
	if (real_path(virt, real, sizeof real) != 0) {
		reply(s->control, "550 Can't write there");
		return;
	}
	reply(s->control, "150 Receiving");
	const int data = accept_data(s);
	if (data < 0) {
		reply(s->control, "425 No data connection");
		return;
	}
	// The file is emptied only once there is something to fill it with.
	char *const chunk = malloc(CHUNK_BYTES);
	const int file = chunk ? open(real, O_WRONLY | O_CREAT | O_TRUNC, 0666) : -1;
	if (file < 0) {
		free(chunk);
		close(data);
		reply(s->control, "550 Can't create that file");
		return;
	}
	bool ok = true;
	while (ok) {
		const ssize_t n = recv(data, chunk, CHUNK_BYTES, 0);
		if (n < 0)
			ok = false;
		if (n <= 0)
			break;
		if (write(file, chunk, (size_t)n) != n)
			ok = false;
	}
	free(chunk);
	close(file);
	close(data);
	reply(s->control, ok ? "226 Done" : "426 Transfer failed");
}

static bool read_line(int fd, char *line, size_t bytes)
{
	size_t n = 0;
	while (n + 1 < bytes) {
		char c;
		const ssize_t got = recv(fd, &c, 1, 0);
		if (got <= 0)
			return false;
		if (c == '\n')
			break;
		if (c != '\r')
			line[n++] = c;
	}
	line[n] = 0;
	return true;
}

static void session(int control)
{
	Session s;
	memset(&s, 0, sizeof s);
	s.control = control;
	s.passive = -1;
	snprintf(s.cwd, sizeof s.cwd, "/");
	const struct timeval timeout = { .tv_sec = 300, .tv_usec = 0 };
	(void)setsockopt(control, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
	reply(control, "220 Xbox 360 dashboard FTP");
	char line[LINE_BYTES];
	while (read_line(control, line, sizeof line)) {
		char *arg = strchr(line, ' ');
		if (arg)
			*arg++ = 0;
		else
			arg = line + strlen(line);
		for (char *c = line; *c; c++)
			if (*c >= 'a' && *c <= 'z')
				*c = (char)(*c - 'a' + 'A');
		if (!strcmp(line, "USER")) {
			s.user_ok = !strcmp(arg, "xbox");
			reply(control, "331 Password please");
		} else if (!strcmp(line, "PASS")) {
			s.logged_in = s.user_ok && !strcmp(arg, "xbox");
			reply(control, s.logged_in ? "230 Welcome" : "530 Wrong login");
		} else if (!strcmp(line, "QUIT")) {
			reply(control, "221 Bye");
			break;
		} else if (!s.logged_in) {
			reply(control, "530 Log in first");
		} else if (!strcmp(line, "SYST")) {
			reply(control, "215 UNIX Type: L8");
		} else if (!strcmp(line, "FEAT")) {
			static const char features[] = "211-Features:\r\n SIZE\r\n211 End\r\n";
			send_all(control, features, sizeof features - 1);
		} else if (!strcmp(line, "OPTS") || !strcmp(line, "TYPE") || !strcmp(line, "MODE") || !strcmp(line, "STRU") ||
			!strcmp(line, "NOOP")) {
			reply(control, "200 OK");
		} else if (!strcmp(line, "PWD") || !strcmp(line, "XPWD")) {
			reply(control, "257 \"%s\"", s.cwd);
		} else if (!strcmp(line, "CWD") || !strcmp(line, "XCWD") || !strcmp(line, "CDUP")) {
			char virt[PATH_BYTES], real[PATH_BYTES];
			join_path(s.cwd, !strcmp(line, "CDUP") ? ".." : arg, virt, sizeof virt);
			const int kind = real_path(virt, real, sizeof real);
			struct stat info;
			if (kind == 1 || (kind == 0 && stat(real, &info) == 0 && S_ISDIR(info.st_mode))) {
				snprintf(s.cwd, sizeof s.cwd, "%s", virt);
				reply(control, "250 OK");
			} else {
				reply(control, "550 No such folder");
			}
		} else if (!strcmp(line, "PASV")) {
			const int port = open_passive(&s);
			struct in_addr address;
			if (port < 0 || xsdk_net_address(&address) != 0) {
				reply(control, "425 Can't open a data port");
			} else {
				const uint8_t *a = (const uint8_t *)&address.s_addr;
				reply(control, "227 Entering Passive Mode (%u,%u,%u,%u,%d,%d)", a[0], a[1], a[2], a[3], port >> 8,
					port & 255);
			}
		} else if (!strcmp(line, "EPSV") || !strcmp(line, "PORT") || !strcmp(line, "EPRT")) {
			reply(control, "502 Use PASV");
		} else if (!strcmp(line, "LIST")) {
			cmd_list(&s, arg, false);
		} else if (!strcmp(line, "NLST")) {
			cmd_list(&s, arg, true);
		} else if (!strcmp(line, "RETR")) {
			cmd_retr(&s, arg);
		} else if (!strcmp(line, "STOR")) {
			cmd_stor(&s, arg);
		} else if (!strcmp(line, "SIZE") || !strcmp(line, "DELE") || !strcmp(line, "MKD") || !strcmp(line, "XMKD") ||
			!strcmp(line, "RMD") || !strcmp(line, "XRMD") || !strcmp(line, "RNFR") || !strcmp(line, "RNTO")) {
			char virt[PATH_BYTES], real[PATH_BYTES];
			join_path(s.cwd, arg, virt, sizeof virt);
			if (real_path(virt, real, sizeof real) != 0) {
				reply(control, "550 Not allowed there");
				continue;
			}
			struct stat info;
			if (!strcmp(line, "SIZE")) {
				if (stat(real, &info) == 0 && S_ISREG(info.st_mode))
					reply(control, "213 %llu", (unsigned long long)info.st_size);
				else
					reply(control, "550 No such file");
			} else if (!strcmp(line, "DELE")) {
				reply(control, unlink(real) == 0 ? "250 Deleted" : "550 Can't delete");
			} else if (!strcmp(line, "MKD") || !strcmp(line, "XMKD")) {
				reply(control, mkdir(real, 0777) == 0 ? "257 Made" : "550 Can't make that folder");
			} else if (!strcmp(line, "RMD") || !strcmp(line, "XRMD")) {
				reply(control, rmdir(real) == 0 ? "250 Removed" : "550 Can't remove");
			} else if (!strcmp(line, "RNFR")) {
				snprintf(s.rename_from, sizeof s.rename_from, "%s", real);
				reply(control, "350 Now the new name");
			} else {
				const bool done = s.rename_from[0] && rename(s.rename_from, real) == 0;
				s.rename_from[0] = 0;
				reply(control, done ? "250 Renamed" : "550 Can't rename");
			}
		} else {
			reply(control, "502 Not supported");
		}
	}
	if (s.passive >= 0)
		close(s.passive);
	close(control);
}

static void *server_thread(void *argument)
{
	(void)argument;
	struct in_addr address;
	for (int tries = 0; xsdk_net_address(&address) != 0 && tries < 60; tries++)
		sleep(1);
	const int listener = socket(AF_INET, SOCK_STREAM, 0);
	if (listener < 0) {
		xsdk_log_write("ftp: no socket, errno %d", errno);
		return NULL;
	}
	const int yes = 1;
	(void)setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
	struct sockaddr_in bind_address;
	memset(&bind_address, 0, sizeof bind_address);
	bind_address.sin_family = AF_INET;
	bind_address.sin_port = htons(FTP_PORT);
	bind_address.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(listener, (struct sockaddr *)&bind_address, sizeof bind_address) != 0 || listen(listener, 2) != 0) {
		xsdk_log_write("ftp: can't listen on port %d, errno %d", FTP_PORT, errno);
		close(listener);
		return NULL;
	}
	ftp_up = true;
	xsdk_log_write("ftp: listening on port %d", FTP_PORT);
	for (;;) {
		const int client = accept(listener, NULL, NULL);
		if (client < 0) {
			sleep(1);
			continue;
		}
		xsdk_log_write("ftp: client connected");
		session(client);
		xsdk_log_write("ftp: client left");
	}
	return NULL;
}

void ftp_start(void)
{
	make_device_links();
	pthread_t thread;
	if (pthread_create(&thread, NULL, server_thread, NULL) == 0)
		(void)pthread_detach(thread);
}
