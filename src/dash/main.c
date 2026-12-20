// dash: a Metro-style game list for the hard disk's Content folder, with box art.
// D-pad or left stick moves, A launches the selected game, Back leaves to the dashboard.
//
// Launching: XAM starts a package's default.xex only for a title carrying the package's own title ID, so A writes the
// launcher this .xex carries (stub.c) with that ID (stub_<ID>.xex, xexpatch.h) and starts it with the package's details as
// launch data; the launcher calls XamContentLaunchImage.
// Box art: a thread fetches each game's boxartlg.jpg from download.xbox.com over plain HTTP into game:\covers; only
// the title ID is sent. Each JPEG is decoded with stb_image and drawn as a textured quad. XboxUnity's covers, shown by
// default, are in unity_art.h.

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <math.h>
#include <netdb.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "dash_shaders.h"
#include "video.h"
#include "discdlc.h"
#include "fileops.h"
#include "font.h"
#include "fsx.h"
#include "ftp.h"
#include "iso2god.h"
#include "launch_request.h"
#include "logging.h"
#include "qr.h"
#include "sfx.h"
#include "stb_image.h"
#include "torrent.h"
#include "tweb.h"
#include "xexpatch.h"
#include "xsdk/gpu.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/net.h"
#include "xsdk/present.h"
#include "xsdk/shader.h"
#include "xsdk/text.h"
#include "xsdk/texture.h"
#include "xsdk/thread.h"
#include "xsdk/xam.h"
#include "zipiso.h"

enum {
	BUFFERS = 3,
	SWAP_INTERVAL = 1,
	BEGIN_TIMEOUT_MS = 5000,
		// The slots of the game arrays: the games, then the tiles that are no game (the last nine, below). With 64 a drive held only 55
	// games, and a scan dropped the rest; 512 holds 503. A cover's texture is made when it is shown and freed when it has been
	// off screen for long (see COVER_KEEP), so the number of games doesn't set the memory the covers take.
	MAX_GAMES = 512,
	// The last slot of the game arrays is the All games tile's, which is no game.
	ALL_TILE = MAX_GAMES - 1,
	// The GOD installer's tile in the apps tab, which is no game: it opens the installer.
	INSTALLER_TILE = MAX_GAMES - 2,
	// And the disc image installer's.
	INSTALLER2_TILE = MAX_GAMES - 3,
	// The minigames, which are no game either: a tile in the library of all games, and not on the games tab.
	MINIGAMES_TILE = MAX_GAMES - 4,
	// The apps tab's All apps tile, which opens the folder of every app, as the All games tile opens the library.
	ALL_APPS_TILE = MAX_GAMES - 5,
	// The file explorer's tile and the torrents', which open screens of their own.
	FILES_TILE = MAX_GAMES - 6,
	TORRENT_TILE = MAX_GAMES - 7,
	// And the media player's: the videos and pictures on the drives.
	MEDIA_TILE = MAX_GAMES - 8,
	// The last tile of the libraries: the games or apps hidden from the grid, one folder of them.
	HIDDEN_TILE = MAX_GAMES - 9,
	HEADER_BYTES = 0x2000,
	NAME_BYTES = 96,
	ROWS = 2,
	// The art is 219x300 with the banner's top 40 rows cut: 219x260.
	COVER_CROP = 40,
	// A tile is the art at 205x243, the same shape as the cover; the featured one is two tiles tall.
	TILE_W = 205,
	TILE_H = 243,
	// Between tiles, the same as between the settings' ones.
	GAP = 8,
	BIG_W = TILE_W * 2 + GAP,
	BIG_H = TILE_H * 2 + GAP,
	MARGIN_X = 72,
	TOP_Y = 130,
	STICK_DEADZONE = 16000,
	REPEAT_FIRST = 22,
	REPEAT_NEXT = 6,
	BLOCK_W = 80,
	BLOCK_H = 160,
	// A cover's texture; the box art is 219x300.
	TEX_W = 224,
	TEX_H = 320,
	MAX_HTTP = 512 * 1024,
};

// Bigger socket buffers for the FTP server and the cover downloads (docs/GUIDE.md, "Sockets").
const XsdkNetworkLimits xsdk_network_limits = {
	.stream_sockets = 96, .datagram_sockets = 24, .receive_kb = 63, .send_kb = 63,
};

static const uint32_t content_types[] = { 0x00007000, 0x00080000, 0x000D0000, 0x00004000, 0x00005000 };
static const char *const type_dirs[] = { "00007000", "00080000", "000D0000", "00004000", "00005000" };

typedef struct {
	char name[NAME_BYTES];
	char file[43];
	uint32_t title_id;
	uint32_t content_type;
	// A game installed as a folder with a default.xex: its path, and no package.
	char path[200];
	bool folder;
	// A program put on the grid from the file explorer (a game kept in a folder is the other kind): taking its tile off keeps the files.
	bool shortcut;
	// Which disc of how many a package of a game of several is; 0 and 0 for the rest.
	uint8_t disc, discs;
} Game;

static Game games[MAX_GAMES];
static uint32_t game_count;
// The list a scan fills: the dashboard's own, or the one the check in the background builds beside it.
static Game *scan_list = games;
static uint32_t *scan_total = &game_count;
// ---- the packages

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

// UTF-16BE at p, up to chars code units, to UTF-8 in out.
static void utf16be_to_utf8(const uint8_t *p, size_t chars, char *out, size_t out_bytes)
{
	size_t n = 0;
	for (size_t i = 0; i < chars; i++) {
		const uint32_t c = (uint32_t)p[i * 2] << 8 | p[i * 2 + 1];
		if (!c)
			break;
		if (c < 0x80) {
			if (n + 1 >= out_bytes)
				break;
			out[n++] = (char)c;
		} else if (c < 0x800) {
			if (n + 2 >= out_bytes)
				break;
			out[n++] = (char)(0xC0 | c >> 6);
			out[n++] = (char)(0x80 | (c & 0x3F));
		} else {
			if (n + 3 >= out_bytes)
				break;
			out[n++] = (char)(0xE0 | c >> 12);
			out[n++] = (char)(0x80 | ((c >> 6) & 0x3F));
			out[n++] = (char)(0x80 | (c & 0x3F));
		}
	}
	out[n] = 0;
}

static void read_package(const char *path, const char *file_name, uint32_t type)
{
	if ((*scan_total) >= HIDDEN_TILE || strlen(file_name) >= sizeof games[0].file) {
		xsdk_log_write("scan: skipped %s: too many games or a name that is too long", file_name);
		return;
	}
	const int fd = open(path, O_RDONLY);
	if (fd < 0) {
		xsdk_log_write("scan: skipped %s: can't open it, errno %d", file_name, errno);
		return;
	}
	static uint8_t header[HEADER_BYTES];
	const ssize_t got = read(fd, header, sizeof header);
	close(fd);
	if (got < 0x1800 || (memcmp(header, "LIVE", 4) && memcmp(header, "PIRS", 4) && memcmp(header, "CON ", 4))) {
		xsdk_log_write("scan: skipped %s: not a package", file_name);
		return;
	}
	Game *const game = &scan_list[(*scan_total)];
	memset(game, 0, sizeof *game);
	game->title_id = be32(header + 0x360);
	game->content_type = type;
	strcpy(game->file, file_name);
	// The title's name at 0x1691, else the package's display name at 0x411.
	utf16be_to_utf8(header + 0x1691, 0x40, game->name, sizeof game->name);
	if (!game->name[0])
		utf16be_to_utf8(header + 0x411, 0x40, game->name, sizeof game->name);
	if (!game->name[0])
		snprintf(game->name, sizeof game->name, "%08X", (unsigned)game->title_id);
	
	// A game of several discs: each package says which disc it is. The name is the game's, without the disc ("Forza ... Edition 1"
	// and "... Edition 2" are both "Forza ... Edition"), and the discs are one game in the lists.
	const unsigned disc_number = header[0x366], disc_count = header[0x367];
	if (disc_count > 1 && disc_number > 0 && disc_number < 10) {
		game->disc = (uint8_t)disc_number;
		game->discs = (uint8_t)disc_count;
		char *const cut = strstr(game->name, " - Disc");
		if (cut)
			*cut = 0;
		const size_t n = strlen(game->name);
		if (n > 2 && game->name[n - 2] == ' ' && game->name[n - 1] == (char)('0' + disc_number))
			game->name[n - 2] = 0;
	}
	// The system's cache package isn't a game.
	if (game->title_id == 0xFFFE07DF)
		return;
	xsdk_log_write("scan: %08X %s (%s) type %08X", (unsigned)game->title_id, game->name, file_name, (unsigned)type);
	(*scan_total)++;
}

// The title ID in an XEX's execution info, read from its header; 0 if path isn't an XEX2 with one.
static uint32_t xex_title_id(const char *path)
{
	const int fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	enum { HEADER_READ = 64 * 1024 };
	uint8_t *const header = malloc(HEADER_READ);
	uint32_t id = 0;
	const ssize_t got = header ? read(fd, header, HEADER_READ) : -1;
	close(fd);
	if (got > 0x20 && !memcmp(header, "XEX2", 4)) {
		const uint32_t count = be32(header + 0x14);
		for (uint32_t i = 0; i < count && 0x18 + i * 8 + 8 <= (uint32_t)got; i++) {
			if (be32(header + 0x18 + i * 8) == 0x00040006) {
				const uint32_t block = be32(header + 0x18 + i * 8 + 4);
				if (block + 16 <= (uint32_t)got)
					id = be32(header + block + 12);
			}
		}
	}
	free(header);
	return id;
}

// Games kept as folders under root: <root>/<name>/default.xex, named after the folder.
static void scan_folder_games(const char *root)
{
	DIR *const dir = opendir(root);
	if (!dir)
		return;
	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] == '.' || (*scan_total) >= HIDDEN_TILE)
			continue;
		char path[200];
		if (snprintf(path, sizeof path, "%s/%s/default.xex", root, entry->d_name) >= (int)sizeof path)
			continue;
		struct stat info;
		if (stat(path, &info) != 0 || !S_ISREG(info.st_mode))
			continue;
		const uint32_t id = xex_title_id(path);
		if (!id)
			continue;
		Game *const game = &scan_list[(*scan_total)];
		memset(game, 0, sizeof *game);
		game->title_id = id;
		game->folder = true;
		snprintf(game->path, sizeof game->path, "%s", path);
		snprintf(game->name, sizeof game->name, "%.*s", (int)sizeof game->name - 1, entry->d_name);
		xsdk_log_write("scan: %08X %s (folder %s)", (unsigned)id, game->name, path);
		(*scan_total)++;
	}
	closedir(dir);
}

// ---- programs the user put on the grid from the file explorer: game:\shortcuts.txt, a path to a line (an .xex, or an original Xbox
// .xbe on the hard disk). They are tiles like a game kept in a folder, and deleting one only takes it off the grid.
#define SHORTCUTS_FILE "game:/shortcuts.txt"
enum { SHORTCUTS_MAX_BYTES = 64 * 1024 };

static bool path_ends(const char *path, const char *ending)
{
	const size_t length = strlen(path), tail = strlen(ending);
	return length >= tail && strcasecmp(path + length - tail, ending) == 0;
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// The title ID, and the title's name if name isn't NULL, in an original Xbox program's header: its base address is at 0x104, its
// certificate's address at 0x118, and in the certificate the ID is at 8 and the name (40 UTF-16 letters) at 0x0C.
static bool xbe_header_info(const uint8_t *head, size_t got, uint32_t *title_id, char *name, size_t name_bytes)
{
	if (got < 0x200 || memcmp(head, "XBEH", 4) != 0)
		return false;
	const uint32_t base = le32(head + 0x104), cert = le32(head + 0x118);
	if (cert < base || cert - base > got - 0x5C)
		return false;
	const uint8_t *const at = head + (cert - base);
	*title_id = le32(at + 8);
	if (name && name_bytes) {
		size_t n = 0;
		for (size_t i = 0; i < 40 && n + 1 < name_bytes; i++) {
			const uint32_t c = (uint32_t)at[0x0C + i * 2] | (uint32_t)at[0x0D + i * 2] << 8;
			if (!c)
				break;
			name[n++] = c < 0x80 && c >= 0x20 ? (char)c : '?';
		}
		name[n] = 0;
	}
	return true;
}

static bool xbe_file_info(const char *path, uint32_t *title_id, char *name, size_t name_bytes)
{
	const int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	static uint8_t head[0x1000];
	const ssize_t got = read(fd, head, sizeof head);
	close(fd);
	return got > 0 && xbe_header_info(head, (size_t)got, title_id, name, name_bytes);
}

// A name for a program with none of its own: the folder it is in for a default.xex or default.xbe, else the file's.
static void shortcut_name(const char *path, char *out, size_t out_bytes)
{
	char copy[200];
	snprintf(copy, sizeof copy, "%s", path);
	char *file = strrchr(copy, '/');
	if (!file) {
		snprintf(out, out_bytes, "%.*s", (int)out_bytes - 1, copy);
		return;
	}
	*file++ = 0;
	if (strcasecmp(file, "default.xex") == 0 || strcasecmp(file, "default.xbe") == 0) {
		const char *const folder = strrchr(copy, '/');
		snprintf(out, out_bytes, "%.*s", (int)out_bytes - 1, folder ? folder + 1 : copy);
		return;
	}
	char *const dot = strrchr(file, '.');
	if (dot)
		*dot = 0;
	snprintf(out, out_bytes, "%.*s", (int)out_bytes - 1, file);
}

static void scan_shortcuts(void)
{
	const int fd = open(SHORTCUTS_FILE, O_RDONLY);
	if (fd < 0)
		return;
	char *const text = malloc(SHORTCUTS_MAX_BYTES + 1);
	const ssize_t got = text ? read(fd, text, SHORTCUTS_MAX_BYTES) : -1;
	close(fd);
	if (got <= 0) {
		free(text);
		return;
	}
	text[got] = 0;
	char *line = text;
	while (*line && (*scan_total) < HIDDEN_TILE) {
		const size_t length = strcspn(line, "\r\n");
		char *const next = line + length + strspn(line + length, "\r\n");
		line[length] = 0;
		bool listed = false;
		for (uint32_t i = 0; i < (*scan_total) && !listed; i++)
			listed = strcmp(scan_list[i].path, line) == 0;
		struct stat info;
		if (length >= 6 && length < sizeof games[0].path && !listed && stat(line, &info) == 0 && S_ISREG(info.st_mode)) {
			uint32_t id = 0;
			char title[NAME_BYTES] = "";
			if (path_ends(line, ".xbe"))
				(void)xbe_file_info(line, &id, title, sizeof title);
			else
				id = xex_title_id(line);
			Game *const game = &scan_list[(*scan_total)];
			memset(game, 0, sizeof *game);
			game->folder = true;
			game->shortcut = true;
			snprintf(game->path, sizeof game->path, "%s", line);
			if (!id) {
				// A program with no ID has a made-up one in the homebrew's range, from its path.
				uint32_t sum = 2166136261u;
				for (const char *p = line; *p; p++)
					sum = (sum ^ (uint8_t)*p) * 16777619u;
				id = 0xC0DE0000u | (sum & 0xFFFF);
			}
			game->title_id = id;
			if (title[0])
				snprintf(game->name, sizeof game->name, "%.*s", (int)sizeof game->name - 1, title);
			else
				shortcut_name(line, game->name, sizeof game->name);
			xsdk_log_write("scan: %08X %s (shortcut %s)", (unsigned)id, game->name, line);
			(*scan_total)++;
		}
		line = next;
	}
	free(text);
}

static void games_forget(void);

// Puts a program on the grid; NULL if it did, else what to tell the user.
static const char *shortcut_add(const char *path)
{
	const size_t length = strlen(path);
	if (length < 6 || length >= sizeof games[0].path)
		return "The path is too long.";
	if (!path_ends(path, ".xex") && !path_ends(path, ".xbe"))
		return "It isn't a program.";
	if (path_ends(path, ".xbe") && strncmp(path, "hdd:/", 5) != 0)
		return "An original Xbox program has to be on the hard disk.";
	char *const text = malloc(SHORTCUTS_MAX_BYTES + 1);
	if (!text)
		return "Out of memory.";
	size_t have = 0;
	const int fd = open(SHORTCUTS_FILE, O_RDONLY);
	if (fd >= 0) {
		const ssize_t got = read(fd, text, SHORTCUTS_MAX_BYTES);
		have = got > 0 ? (size_t)got : 0;
		close(fd);
	}
	text[have] = 0;
	for (const char *line = text; *line;) {
		const size_t n = strcspn(line, "\r\n");
		if (n == length && strncmp(line, path, n) == 0) {
			free(text);
			return "It is on the dashboard already.";
		}
		line += n + strspn(line + n, "\r\n");
	}
	const char *answer = NULL;
	const int out = open(SHORTCUTS_FILE, O_WRONLY | O_CREAT | O_APPEND, 0666);
	if (out < 0 || have + length + 2 > SHORTCUTS_MAX_BYTES) {
		answer = "It couldn't be saved.";
	} else {
		// On a line of its own, whether or not the file ended with one.
		char line[220];
		const int n = snprintf(line, sizeof line, "%s%s\n", have && text[have - 1] != '\n' ? "\n" : "", path);
		if (write(out, line, (size_t)n) != n)
			answer = "It couldn't be saved.";
	}
	if (out >= 0)
		close(out);
	free(text);
	if (!answer)
		games_forget();
	return answer;
}

// Takes a program off the grid: its line goes, the files stay.
static void shortcut_remove(const char *path)
{
	char *const text = malloc(SHORTCUTS_MAX_BYTES + 1);
	if (!text)
		return;
	const int fd = open(SHORTCUTS_FILE, O_RDONLY);
	const ssize_t got = fd >= 0 ? read(fd, text, SHORTCUTS_MAX_BYTES) : -1;
	if (fd >= 0)
		close(fd);
	if (got <= 0) {
		free(text);
		return;
	}
	text[got] = 0;
	char *const kept = malloc((size_t)got + 2);
	if (!kept) {
		free(text);
		return;
	}
	size_t keep = 0;
	const size_t length = strlen(path);
	for (const char *line = text; *line;) {
		const size_t n = strcspn(line, "\r\n");
		if (!(n == length && strncmp(line, path, n) == 0) && n) {
			memcpy(kept + keep, line, n);
			keep += n;
			kept[keep++] = '\n';
		}
		line += n + strspn(line + n, "\r\n");
	}
	const int out = open(SHORTCUTS_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (out >= 0) {
		(void)write(out, kept, keep);
		close(out);
	}
	free(kept);
	free(text);
}

static void boot_log(const char *format, ...);

// Milliseconds on the monotonic clock, for timing the scan.
static unsigned scan_ms(void)
{
	struct timespec now = { 0, 0 };
	(void)clock_gettime(CLOCK_MONOTONIC, &now);
	return (unsigned)now.tv_sec * 1000u + (unsigned)(now.tv_nsec / 1000000);
}

// Proper names by title ID: game:\names.txt, a line for each, "TITLEID=Name" (# starts a comment). The user may edit it.
#define NAMES_FILE "game:/names.txt"
enum { NAMES_MAX_BYTES = 1024 * 1024 };

// Homebrew (XeXMenu and the like) shares made-up IDs, so its own names are kept.
static bool has_online_name(const Game *game)
{
	return game->title_id != 0 && game->content_type != 0x00080000 && (game->title_id >> 16) != 0xC0DE;
}

// Gives each game in the list the name the file has for its title ID, and says in found (if not NULL) which games have a line.
// The file is read once and gone through once; of two lines for one game, the later counts.
static void apply_names(Game *list, uint32_t count, bool *found)
{
	const int fd = open(NAMES_FILE, O_RDONLY);
	if (fd < 0)
		return;
	struct stat info;
	if (fstat(fd, &info) != 0 || info.st_size <= 0 || info.st_size > NAMES_MAX_BYTES) {
		close(fd);
		return;
	}
	char *const text = malloc((size_t)info.st_size + 1);
	const ssize_t got = text ? read(fd, text, (size_t)info.st_size) : -1;
	close(fd);
	if (got <= 0) {
		free(text);
		return;
	}
	text[got] = 0;
	// An editor's byte order mark isn't part of the first line.
	const char *line = !memcmp(text, "\xEF\xBB\xBF", 3) ? text + 3 : text;
	while (*line) {
		const size_t length = strcspn(line, "\r\n");
		char *end = NULL;
		const uint32_t id = length > 9 && line[8] == '=' ? (uint32_t)strtoul(line, &end, 16) : 0;
		if (id && end == line + 8) {
			for (uint32_t i = 0; i < count; i++) {
				if (list[i].title_id != id || !has_online_name(&list[i]))
					continue;
				size_t n = length - 9;
				if (n >= sizeof list[i].name)
					n = sizeof list[i].name - 1;
				memcpy(list[i].name, line + 9, n);
				list[i].name[n] = 0;
				if (found)
					found[i] = true;
			}
		}
		line += length;
		line += strspn(line, "\r\n");
	}
	free(text);
}
static void sort_games(Game *list, uint32_t count)
{
	for (uint32_t i = 1; i < count; i++) {
		const Game key = list[i];
		uint32_t j = i;
		while (j > 0 && strcasecmp(list[j - 1].name, key.name) > 0) {
			list[j] = list[j - 1];
			j--;
		}
		list[j] = key;
	}
}

static void scan(void)
{
	// Where the scan's time goes: opening folders, looking at files, reading packages (and logging them).
	unsigned opening = 0, looking = 0, reading = 0, mark;
	const unsigned began = scan_ms();
	DIR *const root = opendir("hdd:/Content/0000000000000000");
	if (!root) {
		xsdk_log_write("scan: can't open the Content folder: errno %d", errno);
		return;
	}
	struct dirent *title;
	while ((title = readdir(root)) != NULL) {
		if (strlen(title->d_name) != 8)
			continue;
		// Which kinds of content the title has, from one listing of its folder. Most titles have none or one of them, and a try at
		// opening a folder that isn't there costs a search of the disk and a line in the log.
		bool has[sizeof content_types / sizeof content_types[0]] = { false };
		char folder[160];
		snprintf(folder, sizeof folder, "hdd:/Content/0000000000000000/%s", title->d_name);
		mark = scan_ms();
		DIR *const kinds = opendir(folder);
		if (kinds) {
			struct dirent *kind;
			while ((kind = readdir(kinds)) != NULL)
				for (size_t t = 0; t < sizeof content_types / sizeof content_types[0]; t++)
					has[t] = has[t] || strcasecmp(kind->d_name, type_dirs[t]) == 0;
			closedir(kinds);
		}
		opening += scan_ms() - mark;
		for (size_t t = 0; t < sizeof content_types / sizeof content_types[0]; t++) {
			if (!has[t])
				continue;
			snprintf(folder, sizeof folder, "hdd:/Content/0000000000000000/%s/%s", title->d_name, type_dirs[t]);
			mark = scan_ms();
			DIR *const dir = opendir(folder);
			opening += scan_ms() - mark;
			if (!dir)
				continue;
			struct dirent *entry;
			while ((entry = readdir(dir)) != NULL) {
				if (entry->d_name[0] == '.')
					continue;
				char path[420];
				snprintf(path, sizeof path, "%s/%s", folder, entry->d_name);
				struct stat info;
				mark = scan_ms();
				const int found = stat(path, &info);
				looking += scan_ms() - mark;
				if (found != 0 || !S_ISREG(info.st_mode) || info.st_size < 0x2000)
					continue;
				mark = scan_ms();
				read_package(path, entry->d_name, content_types[t]);
				reading += scan_ms() - mark;
			}
			closedir(dir);
		}
	}
	closedir(root);
	boot_log("scan: Content took %u ms (opening folders %u, looking at files %u, reading packages %u)", scan_ms() - began,
		opening, looking, reading);
	static const char *const game_folders[] = { "hdd:/Games", "usb0:/Games", "usb1:/Games" };
	for (size_t i = 0; i < sizeof game_folders / sizeof game_folders[0]; i++) {
		mark = scan_ms();
		scan_folder_games(game_folders[i]);
		boot_log("scan: %s took %u ms", game_folders[i], scan_ms() - mark);
	}
	scan_shortcuts();
	apply_names(scan_list, (*scan_total), NULL);
	// A stable order: by name.
	sort_games(scan_list, (*scan_total));
	xsdk_log_write("scan: %u games", (unsigned)(*scan_total));
}

// ---- the saved list: a scan takes about fifteen seconds on a full hard disk, so the dashboard starts from the list the last one
// found, and looks again in the background once it is up.
#define GAMES_CACHE "game:/games.cache"
typedef struct {
	uint32_t magic, version, item_bytes, count;
} GamesCacheHeader;
enum { GAMES_CACHE_MAGIC = 0x4D444743, GAMES_CACHE_VERSION = 1 };

// Set when something was installed or deleted: the saved list is then out of date, and mustn't be written again.
static volatile bool games_cache_stale;

static bool games_load(void)
{
	const int fd = open(GAMES_CACHE, O_RDONLY);
	if (fd < 0)
		return false;
	GamesCacheHeader header;
	bool good = read(fd, &header, sizeof header) == (ssize_t)sizeof header && header.magic == GAMES_CACHE_MAGIC &&
		header.version == GAMES_CACHE_VERSION && header.item_bytes == sizeof(Game) && header.count > 0 && header.count <= HIDDEN_TILE;
	if (good)
		good = read(fd, games, header.count * sizeof(Game)) == (ssize_t)(header.count * sizeof(Game));
	close(fd);
	if (!good) {
		memset(games, 0, sizeof games);
		return false;
	}
	for (uint32_t i = 0; i < header.count; i++) {
		games[i].name[sizeof games[i].name - 1] = 0;
		games[i].file[sizeof games[i].file - 1] = 0;
		games[i].path[sizeof games[i].path - 1] = 0;
	}
	game_count = header.count;
	apply_names(games, game_count, NULL);
	sort_games(games, game_count);
	return true;
}

static void games_save(const Game *list, uint32_t count)
{
	const int fd = open(GAMES_CACHE, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return;
	const GamesCacheHeader header = { GAMES_CACHE_MAGIC, GAMES_CACHE_VERSION, sizeof(Game), count };
	const bool good = write(fd, &header, sizeof header) == (ssize_t)sizeof header &&
		write(fd, list, count * sizeof(Game)) == (ssize_t)(count * sizeof(Game));
	close(fd);
	if (!good)
		(void)unlink(GAMES_CACHE);
}

static void games_forget(void)
{
	games_cache_stale = true;
	(void)unlink(GAMES_CACHE);
}

// The drives are looked at only when there is no saved list: the first start ever, and after "Rescan games", an install
// or a delete took the list away. A start from a game or from power-on shows the list as it was.
// ---- launching

// The launcher (stub.c) as the dashboard carries it (stub_data.c).
extern const uint8_t stub_xex[], stub_xex_end[];

// Whether the file at path is already these very bytes.
static bool file_holds(const char *path, const uint8_t *data, size_t size)
{
	struct stat info;
	if (stat(path, &info) != 0 || info.st_size != (off_t)size)
		return false;
	const int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	uint8_t *const have = malloc(size);
	const bool same = have && read(fd, have, size) == (ssize_t)size && memcmp(have, data, size) == 0;
	close(fd);
	free(have);
	return same;
}

// Writes the launcher to path with title_id as its ID; false on any failure. One that is there already, byte for byte, is
// left as it is; one from another build of the dashboard is written over.
static bool make_stub(const char *path, uint32_t title_id, uint32_t media_id, uint32_t version, uint32_t base_version)
{
	const size_t size = (size_t)(stub_xex_end - stub_xex);
	uint8_t *const xex = malloc(size);
	if (!xex)
		return false;
	memcpy(xex, stub_xex, size);
	bool ok = xex_set_identity(xex, size, title_id, media_id, version, base_version) == 0;
	if (ok && !file_holds(path, xex, size)) {
		const int out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
		ok = out >= 0 && write(out, xex, size) == (ssize_t)size;
		if (out >= 0)
			close(out);
		if (!ok)
			xsdk_log_write("stub: can't write %s, errno %d", path, errno);
	}
	free(xex);
	return ok;
}

// The games played, the latest first, kept in game:\last.txt as title IDs in hex, one to a line, so the games tab can list them
// by how recently they were played. (An older file has only the one ID.)
enum { RECENT_MAX = 48 };
// What the list of the games played has for the Autoinstaller, which is an app with no title ID of its own.
#define INSTALLER_RECENT_ID 0xFFFE0001u
#define FILES_RECENT_ID 0xFFFE0011u
#define TORRENT_RECENT_ID 0xFFFE0012u
#define MEDIA_RECENT_ID 0xFFFE0013u
// What the file explorer's and the torrents' screens (apps_ui.h) are called with from further up.
static bool apps_busy(void);
static void apps_shutdown(void);

static int read_recent(uint32_t *ids, int max)
{
	const int fd = open("game:/last.txt", O_RDONLY);
	if (fd < 0)
		return 0;
	char text[RECENT_MAX * 9 + 16];
	const ssize_t got = read(fd, text, sizeof text - 1);
	close(fd);
	if (got <= 0)
		return 0;
	text[got] = 0;
	int count = 0;
	const char *at = text;
	while (*at && count < max) {
		char *end;
		const unsigned long id = strtoul(at, &end, 16);
		if (end == at) {
			at++;
			continue;
		}
		if (id)
			ids[count++] = (uint32_t)id;
		at = end;
	}
	return count;
}

// Puts a game at the head of the list of the games played.
static void save_last_played(uint32_t title_id)
{
	uint32_t ids[RECENT_MAX];
	const int count = read_recent(ids, RECENT_MAX);
	const int fd = open("game:/last.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return;
	char text[RECENT_MAX * 9 + 16];
	size_t length = (size_t)snprintf(text, sizeof text, "%08X\n", (unsigned)title_id);
	int kept = 1;
	for (int i = 0; i < count && kept < RECENT_MAX; i++) {
		if (ids[i] == title_id)
			continue;
		length += (size_t)snprintf(text + length, sizeof text - length, "%08X\n", (unsigned)ids[i]);
		kept++;
	}
	(void)write(fd, text, length);
	close(fd);
}

// How long each game has been played, and when it was last: game:\\played.txt, a line to a game, "TITLEID seconds last" (last is
// the time it was started). Starting a game writes game:\\playing.txt with its ID and the time; when the dashboard comes back after
// the game (not after the console was off) the time away is added to its total.
enum { PLAY_MAX = 160, PLAY_LONGEST = 16 * 3600 };
typedef struct {
	uint32_t id, seconds, last;
} PlayStat;
static PlayStat play_stats[PLAY_MAX];
static int play_count;
static bool play_loaded;

static void play_load(void)
{
	if (play_loaded)
		return;
	play_loaded = true;
	FILE *const f = fopen("game:/played.txt", "r");
	if (!f)
		return;
	char line[64];
	while (play_count < PLAY_MAX && fgets(line, sizeof line, f)) {
		unsigned id, seconds, last;
		if (sscanf(line, "%x %u %u", &id, &seconds, &last) == 3 && id)
			play_stats[play_count++] = (PlayStat){ id, seconds, last };
	}
	fclose(f);
}

static void play_save(void)
{
	FILE *const f = fopen("game:/played.txt", "w");
	if (!f)
		return;
	for (int i = 0; i < play_count; i++)
		fprintf(f, "%08X %u %u\n", (unsigned)play_stats[i].id, (unsigned)play_stats[i].seconds, (unsigned)play_stats[i].last);
	fclose(f);
}

static PlayStat *play_find(uint32_t id, bool add)
{
	play_load();
	for (int i = 0; i < play_count; i++)
		if (play_stats[i].id == id)
			return &play_stats[i];
	if (!add || play_count >= PLAY_MAX)
		return NULL;
	play_stats[play_count] = (PlayStat){ id, 0, 0 };
	return &play_stats[play_count++];
}

// A game is about to start: when, kept for the time it is back.
static void play_note_launch(uint32_t id)
{
	if (id == 0 || id >= 0xFFFE0000u)
		return;
	const time_t now = time(NULL);
	PlayStat *const stat = play_find(id, true);
	if (stat)
		stat->last = (uint32_t)now;
	play_save();
	FILE *const f = fopen("game:/playing.txt", "w");
	if (f) {
		fprintf(f, "%08X %u\n", (unsigned)id, (unsigned)now);
		fclose(f);
	}
}

// The dashboard is back: what the last game was played for is added to its total. With discard, the console was off in between, so
// the time can't be told: it is dropped.
static void play_collect(bool discard)
{
	FILE *const f = fopen("game:/playing.txt", "r");
	if (!f)
		return;
	unsigned id = 0, began = 0;
	const int got = fscanf(f, "%x %u", &id, &began);
	fclose(f);
	(void)unlink("game:/playing.txt");
	if (discard || got != 2 || !id)
		return;
	const time_t now = time(NULL);
	if ((time_t)began > now)
		return;
	uint32_t seconds = (uint32_t)(now - (time_t)began);
	// Under a minute is a game that didn't start, a day is a game left on.
	if (seconds < 60)
		return;
	if (seconds > PLAY_LONGEST)
		seconds = PLAY_LONGEST;
	PlayStat *const stat = play_find(id, true);
	if (!stat)
		return;
	stat->seconds += seconds;
	play_save();
}

static void write_startup_count(int count);

// Everything for starting an original Xbox program, a .xbe on the hard disk, with the emulator (stub.c, way 13): its title ID from
// its header, the launcher for it, and the request that names the folder. false, with the reason in message, if it can't.
static bool xbe_prepare(const char *full, LaunchRequest *request, char *stub, size_t stub_bytes, char *message, size_t message_bytes)
{
	const char *const slash = strrchr(full, '/');
	if (strncmp(full, "hdd:/", 5) != 0 || !slash || slash < full + 5) {
		snprintf(message, message_bytes, "Only on the console's hard disk.");
		return false;
	}
	const char *const name = slash + 1;
	const size_t folder_chars = (size_t)(slash - (full + 5));
	memset(request, 0, sizeof *request);
	if (strlen(name) >= sizeof request->file || 30 + folder_chars >= sizeof request->folder) {
		snprintf(message, message_bytes, "The name is too long.");
		return false;
	}
	uint32_t title_id = 0;
	if (!xbe_file_info(full, &title_id, NULL, 0) || !title_id) {
		snprintf(message, message_bytes, "It isn't an original Xbox program.");
		return false;
	}
	(void)mkdir("game:/stubs", 0777);
	logging_for_launchers();
	snprintf(stub, stub_bytes, "game:\\stubs\\stub_%08X.xex", (unsigned)title_id);
	if (!make_stub(stub, title_id, 0, 0, 0)) {
		snprintf(message, message_bytes, "Can't make the launcher.");
		return false;
	}
	request->magic = REQUEST_MAGIC;
	request->content_type = 0x00005000;
	request->variant = 13;
	request->title_id = title_id;
	strcpy(request->file, name);
	// hdd:/a/b/ is \Device\Harddisk0\Partition1\a\b
	int length = snprintf(request->folder, sizeof request->folder, "\\Device\\Harddisk0\\Partition1\\%.*s", (int)folder_chars, full + 5);
	for (char *c = request->folder; *c; c++)
		if (*c == '/')
			*c = '\\';
	while (length > 0 && request->folder[length - 1] == '\\')
		request->folder[--length] = 0;
	xsdk_log_write("files: .xbe %s, title %08X, folder %s", full, (unsigned)title_id, request->folder);
	return true;
}

// Returns only on failure, with the reason in message.
static void launch(const Game *game, char *message, size_t message_bytes)
{
	const unsigned entered = scan_ms();
	// A game asked for means this start got going, however soon: without this, two quick launches in a row would be taken
	// for two starts that failed, and the console handed back to the stock dashboard.
	write_startup_count(0);
	if (game->folder) {
		// A folder game is a plain .xex: xsdk_launch links a drive to its folder and starts it.
		save_last_played(game->title_id);
		play_note_launch(game->title_id);
		xsdk_log_write("launch: starting %s", game->path);
		if (path_ends(game->path, ".xbe")) {
			LaunchRequest request;
			char stub[48];
			if (xbe_prepare(game->path, &request, stub, sizeof stub, message, message_bytes)) {
				const int rc = xsdk_launch(stub, &request, sizeof request);
				xsdk_log_write("launch: xsdk_launch of %s returned %d, errno %d", stub, rc, errno);
				snprintf(message, message_bytes, "Launch failed: errno %d", errno);
			}
			(void)unlink("game:/playing.txt");
			return;
		}
		const int rc = xsdk_launch(game->path, NULL, 0);
		xsdk_log_write("launch: xsdk_launch returned %d, errno %d", rc, errno);
		snprintf(message, message_bytes, "Launch failed: errno %d", errno);
		(void)unlink("game:/playing.txt");
		return;
	}
	// The launchers, and their logs, have a folder of their own.
	(void)mkdir("game:/stubs", 0777);
	logging_for_launchers();
	char stub[48];
	snprintf(stub, sizeof stub, "game:\\stubs\\stub_%08X.xex", (unsigned)game->title_id);
	// A test switch: game:/launch_variant.txt holds the way (0 to 5) the launcher starts the game (stub.c). Ways 4 and 5 give the
	// launcher the game's own media ID and versions, read from its package, as well as its title ID.
	unsigned way_number = 0;
	{
		FILE *const way = fopen("game:/launch_variant.txt", "r");
		if (way) {
			if (fscanf(way, "%u", &way_number) != 1 || way_number > 12)
				way_number = 0;
			fclose(way);
		}
	}
	// An original Xbox game is started the way Aurora does it (stub.c, way 12) unless another way is chosen
	// in the file.
	if (game->content_type == 0x00005000 && way_number == 0) {
		way_number = 12;
	}
	uint32_t media_id = 0, version = 0, base_version = 0;
	if (way_number == 4 || way_number == 5) {
		char package[160];
		snprintf(package, sizeof package, "hdd:/Content/0000000000000000/%08X/%08X/%s", (unsigned)game->title_id,
			(unsigned)game->content_type, game->file);
		uint8_t header[0x400];
		const int in = open(package, O_RDONLY);
		if (in >= 0 && read(in, header, sizeof header) == (ssize_t)sizeof header) {
			media_id = be32(header + 0x354);
			version = be32(header + 0x358);
			base_version = be32(header + 0x35C);
		}
		if (in >= 0)
			close(in);
		xsdk_log_write("launch: identity from the package: media %08X, version %08X, base %08X", (unsigned)media_id,
			(unsigned)version, (unsigned)base_version);
	}
	// An original Xbox game's launcher keeps the game's own ID: with none, XAM finds no package ("path not found").
	if (!make_stub(stub, game->title_id, media_id, version, base_version)) {
		snprintf(message, message_bytes, "Can't make the launcher for %08X", (unsigned)game->title_id);
		return;
	}
	LaunchRequest request;
	memset(&request, 0, sizeof request);
	request.magic = REQUEST_MAGIC;
	request.content_type = game->content_type;
	strcpy(request.file, game->file);
	// A test switch: game:/launch_variant.txt holds the way (0 to 3) the launcher starts the game (stub.c), and the title
	// update's package is looked for, to be given to it.
	{
		const unsigned number = way_number;
		request.variant = (uint8_t)number;
		request.title_id = game->title_id;
		{
			char package[160];
			struct stat package_info;
			snprintf(package, sizeof package, "hdd:/Content/0000000000000000/%08X/%08X/%s", (unsigned)game->title_id,
				(unsigned)game->content_type, game->file);
			request.package_bytes = stat(package, &package_info) == 0 ? (uint64_t)package_info.st_size : 0;
		}
		char folder[96];
		snprintf(folder, sizeof folder, "hdd:/Content/0000000000000000/%08X/000B0000", (unsigned)game->title_id);
		DIR *const updates = opendir(folder);
		struct dirent *item;
		while (updates && (item = readdir(updates)) != NULL) {
			if (item->d_name[0] != '.' && strlen(item->d_name) < sizeof request.update) {
				strcpy(request.update, item->d_name);
				break;
			}
		}
		if (updates)
			closedir(updates);
		if (number)
			xsdk_log_write("launch: way %u, title update \"%s\"", number, request.update);
	}
	save_last_played(game->title_id);
	play_note_launch(game->title_id);
	xsdk_log_write("launch: starting %s for %s", stub, game->name);
	boot_log("launch: %08X, launcher and records written in %u ms; starting it", (unsigned)game->title_id, scan_ms() - entered);
	const int rc = xsdk_launch(stub, &request, sizeof request);
	xsdk_log_write("launch: xsdk_launch returned %d, errno %d", rc, errno);
	snprintf(message, message_bytes, "Launch failed: errno %d", errno);
	// It never ran, so it has no time to be counted.
	(void)unlink("game:/playing.txt");
}

// ---- the exFAT driver: xsdk's exfat.xex, loaded as a system DLL from beside this .xex (the same steps as its exfat_load title)
static char exfat_status[48] = "";
// What the settings' row that starts the stock dashboard says if it couldn't.
static char stock_note[48] = "";
// Going away: the screen fades to black, the Bluetooth controllers are let go (they turn off), and then the console reboots, or switches off.
static int shutdown_action;
static uint32_t shutdown_frames;
static void write_startup_count(int count);

static void shutdown_begin(int action)
{
	if (shutdown_action)
		return;
	xsdk_log_write("dash: %s of the console was asked for", action == 1 ? "a reboot" : "a power off");
	write_startup_count(0);
	{
		// The controllers are let go first, so they turn off with the console rather than hunt for it.
		HANDLE plugin = 0;
		if (XexGetModuleHandle("bluetooth.xex", &plugin) == 0) {
			const int fd = open("game:/bluetooth_quiet.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
			if (fd >= 0)
				close(fd);
		}
	}
	shutdown_frames = 0;
	shutdown_action = action;
}

// HalReturnToFirmware (ordinal 0x28) with 1, HalRebootRoutine; or the SMC's own shutdown message (0x82, 0x01) through HalSendSMCMessage
// (ordinal 0x29). They come back only if they didn't work.
static void shutdown_finish(void)
{
	apps_shutdown();
	HANDLE kernel = 0;
	void *address = NULL;
	if (XexGetModuleHandle("xboxkrnl.exe", &kernel) == 0) {
		if (shutdown_action == 1 && NT_SUCCESS(XexGetProcedureAddress(kernel, 0x28, &address)) && address) {
			((void (*)(uint32_t))address)(1);
		} else if (shutdown_action == 2 && NT_SUCCESS(XexGetProcedureAddress(kernel, 0x29, &address)) && address) {
			static uint8_t message[16] __attribute__((aligned(16))) = { 0x82, 0x01 };
			((uint32_t (*)(void *, void *))address)(message, NULL);
		}
	}
	xsdk_log_write("dash: the %s did not happen", shutdown_action == 1 ? "reboot" : "power off");
	shutdown_action = 0;
}

// ---- Bluetooth: bluetooth.xex (xsdk's plugins/bluetooth), a plugin loaded only when the user turns Bluetooth on in the settings
//
// The dashboard and the plugin talk through files beside this .xex: bluetooth.txt (the dashboard's: whether it's on and which
// dongle) and bluetooth.status (the plugin's: what it is doing, and the Bluetooth devices the kernel offered it). Nothing of
// it runs while Bluetooth is off.
static bool bt_enabled;
static uint16_t bt_vid, bt_pid;
static char bt_state[64] = "Off";
static char bt_seen[64];
static char bt_address[24], bt_version[48];
// Why it was turned off or couldn't start, for the status row.
static char bt_note[64];
static time_t bt_polled;
// The search's state, and the devices it found.
typedef struct {
	char address[18];
	unsigned class_of_device;
	char name[40];
} BtDevice;
static BtDevice bt_devs[8];
static int bt_dev_count;
static char bt_scan[16] = "idle";
// The controllers that are connected or connecting, and why the last try failed.
typedef struct {
	char address[18];
	char stage[16];
	char name[40];
	char pad[20];
	unsigned reports;
} BtLink;
static BtLink bt_links[4];
static int bt_link_count;
static char bt_failure[96];
// The address of the controller that the failure is about, as the plugin says it ("" if it doesn't).
static char bt_failure_for[18];
static uint32_t bt_pads_address;
// Auto-connect: the plugin searches by itself, pairs with any game controller it finds. A file is the switch.
static bool bt_auto;
// The setting for a DualSense's speaker: a file, off unless it is there.
// The DualSense's speaker: 0 off, 1 on over USB and Bluetooth, 2 on over USB only (nothing over Bluetooth, which keeps the radio free).
static int ds_speaker;
// The Sony controllers that are connected, as the plugin says: each by its own Bluetooth address (12 hex digits), whether
// it is a DualSense or a DualShock 4, and whether it is on a cable.
typedef struct {
	char id[13];
	bool ds5, usb;
} SonyPad;
static SonyPad sony_pads[4];
static int sony_count;
// The page of one of them, a level under the Controller page: whether it is open, whose it is, and the rows to go back to.
static bool pad_sub;
static SonyPad pad_open;
static uint32_t pad_leave_sel, pad_leave_row;
// The lights: a colour and a brightness for each controller that was given one, kept in a file the plugin reads. Green at
// half brightness otherwise. The plugin has the same colours and levels in the same order.
enum { LIGHT_COLOURS = 9, LIGHT_LEVELS = 6, LIGHTS_KEPT = 16, LEVEL_DEFAULT = 3 };
static const char *const light_names[LIGHT_COLOURS] = { "Green", "Blue", "Red", "Pink", "Purple", "Yellow", "Orange", "Cyan",
	"White" };
static const uint32_t light_swatches[LIGHT_COLOURS] = { 0xFF00FF00, 0xFF0000FF, 0xFFFF0000, 0xFFFF00A0, 0xFF8000FF, 0xFFFFD000,
	0xFFFF5000, 0xFF00FFFF, 0xFFFFFFFF };
static const char *const level_names[LIGHT_LEVELS] = { "Disabled", "10%", "25%", "50%", "75%", "100%" };
static struct {
	char id[13];
	int colour, level;
} lights[LIGHTS_KEPT];
static int light_count;
// The Bluetooth page of the settings, one level under Connections: while it is open, Connections' own rows aren't shown.
static void boot_log(const char *format, ...);
static void mark_user_restart(void)
{
	const int fd = open("game:/bootrestart.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd >= 0)
		close(fd);
}
static bool bt_sub;
// Set while a page is being drawn: the list is then the page's own, and not the one the pad is on (Connections' number stands for the
// Bluetooth page while that is open, for the input; drawn as Connections while it slides away, it must still be Connections).
static bool fly_drawing_page;
// The value of a row that opens a deeper settings page: it is drawn as a chevron (two lines meeting at the bottom) on the row's right,
// and no text. Every row that goes one level deeper is given this value.
#define FLY_DEEPER "\x01"
static uint32_t bt_leave_sel;

static void lights_load(void)
{
	light_count = 0;
	char text[LIGHTS_KEPT * 24 + 1] = { 0 };
	const int fd = open("game:/bluetooth_lights.txt", O_RDONLY);
	if (fd < 0)
		return;
	(void)read(fd, text, sizeof text - 1);
	close(fd);
	for (const char *line = text; line && *line && light_count < LIGHTS_KEPT;) {
		char id[13];
		int colour, level;
		if (sscanf(line, "%12s %d %d", id, &colour, &level) == 3 && strlen(id) == 12 && colour >= 0 && colour < LIGHT_COLOURS &&
			level >= 0 && level < LIGHT_LEVELS) {
			memcpy(lights[light_count].id, id, sizeof id);
			lights[light_count].colour = colour;
			lights[light_count++].level = level;
		}
		line = strchr(line, '\n');
		line = line ? line + 1 : NULL;
	}
}

// A controller's light, as set or as it is until it's set.
static void light_of(const char *id, int *colour, int *level)
{
	*colour = 0;
	*level = LEVEL_DEFAULT;
	for (int i = 0; i < light_count; i++)
		if (!strcmp(lights[i].id, id)) {
			*colour = lights[i].colour;
			*level = lights[i].level;
		}
}

static void light_set(const char *id, int colour, int level)
{
	int at = 0;
	while (at < light_count && strcmp(lights[at].id, id))
		at++;
	if (at == light_count) {
		// Full: the one set longest ago goes.
		if (light_count == LIGHTS_KEPT) {
			memmove(&lights[0], &lights[1], (LIGHTS_KEPT - 1) * sizeof lights[0]);
			at = LIGHTS_KEPT - 1;
		} else {
			light_count++;
		}
		snprintf(lights[at].id, sizeof lights[at].id, "%s", id);
	}
	lights[at].colour = colour;
	lights[at].level = level;
	const int fd = open("game:/bluetooth_lights.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return;
	for (int i = 0; i < light_count; i++) {
		char line[40];
		const int n = snprintf(line, sizeof line, "%s %d %d\n", lights[i].id, lights[i].colour, lights[i].level);
		(void)write(fd, line, (size_t)n);
	}
	close(fd);
	// The plugin is told to read it again.
	const int tell = open("game:/bluetooth_relight.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (tell >= 0)
		close(tell);
}

// "DualSense", or "DualSense (A1B2)" when another of its kind is connected: the end of its address tells them apart.
static void pad_name(const SonyPad *pad, char *out, size_t out_bytes)
{
	int alike = 0;
	for (int i = 0; i < sony_count; i++)
		alike += sony_pads[i].ds5 == pad->ds5;
	snprintf(out, out_bytes, alike > 1 ? "%s (%s)" : "%s", pad->ds5 ? "DualSense" : "DualShock", pad->id + 8);
}

static bool bt_plugin_loaded(void)
{
	HANDLE module = 0;
	return XexGetModuleHandle("bluetooth.xex", &module) == 0;
}

static void bt_save(void)
{
	char text[64];
	const int n = snprintf(text, sizeof text, "enabled=%d\ndevice=%04X:%04X\n", bt_enabled ? 1 : 0, (unsigned)bt_vid, (unsigned)bt_pid);
	const int fd = open("game:/bluetooth.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return;
	(void)write(fd, text, (size_t)n);
	close(fd);
}

static void bt_touch(const char *path)
{
	const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd >= 0)
		close(fd);
}

static void bt_load_settings(void)
{
	bt_auto = access("game:/bluetooth_auto.txt", F_OK) == 0;
	ds_speaker = 0;
	if (access("game:/bluetooth_speaker.txt", F_OK) == 0) {
		char mode = 0;
		const int mfd = open("game:/bluetooth_speaker.txt", O_RDONLY);
		if (mfd >= 0) {
			if (read(mfd, &mode, 1) != 1)
				mode = 0;
			close(mfd);
		}
		ds_speaker = mode == 'u' ? 2 : 1;
	}
	lights_load();
	char text[128] = { 0 };
	const int fd = open("game:/bluetooth.txt", O_RDONLY);
	if (fd < 0)
		return;
	(void)read(fd, text, sizeof text - 1);
	close(fd);
	bt_enabled = strstr(text, "enabled=1") != NULL;
	const char *const device = strstr(text, "device=");
	unsigned vid = 0, pid = 0;
	if (device && sscanf(device + 7, "%4x:%4x", &vid, &pid) == 2) {
		bt_vid = (uint16_t)vid;
		bt_pid = (uint16_t)pid;
	}
}

static pthread_mutex_t bt_file_lock = PTHREAD_MUTEX_INITIALIZER;
static char bt_file_text[2560];
// 0 before the first read, 1 read, -1 not there.
static int bt_file_state;

static void *bt_file_thread(void *argument)
{
	(void)argument;
	for (;;) {
		char text[sizeof bt_file_text] = { 0 };
		const int fd = open("game:/bluetooth.status", O_RDONLY);
		if (fd >= 0) {
			(void)read(fd, text, sizeof text - 1);
			close(fd);
		}
		(void)pthread_mutex_lock(&bt_file_lock);
		memcpy(bt_file_text, text, sizeof text);
		bt_file_state = fd >= 0 ? 1 : -1;
		(void)pthread_mutex_unlock(&bt_file_lock);
		sleep(1);
	}
	return NULL;
}

// What the plugin last said, read again at most once a second.
static void bt_poll(void)
{
	const time_t now = time(NULL);
	if (now == bt_polled)
		return;
	bt_polled = now;
	if (!bt_enabled) {
		snprintf(bt_state, sizeof bt_state, "Off");
		// Controllers on cables are the plugin's too, and stay with it while Bluetooth is off.
		if (!bt_plugin_loaded()) {
			sony_count = 0;
			return;
		}
	}
	static bool reading;
	if (!reading) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, bt_file_thread, NULL) == 0) {
			(void)pthread_detach(thread);
			reading = true;
		}
	}
	char text[sizeof bt_file_text];
	(void)pthread_mutex_lock(&bt_file_lock);
	memcpy(text, bt_file_text, sizeof text);
	const int file_state = bt_file_state;
	(void)pthread_mutex_unlock(&bt_file_lock);
	if (file_state == 0)
		return;
	if (file_state < 0) {
		sony_count = 0;
		if (!bt_enabled)
			return;
		if (!bt_plugin_loaded())
			snprintf(bt_state, sizeof bt_state, "Not started");
		else if (!bt_state[0] || !strcmp(bt_state, "Off") || !strcmp(bt_state, "Not started"))
			snprintf(bt_state, sizeof bt_state, "Starting...");
		return;
	}
	if (!strstr(text, "state="))
		return;
	// pad=<address>|<5 or 4>|<usb or bt>, a line for each Sony controller that is connected
	sony_count = 0;
	for (const char *line = strstr(text, "\npad="); line && sony_count < 4; line = strstr(line + 5, "\npad=")) {
		const char *const at = line + 5;
		if (strlen(at) < 17 || at[12] != '|' || at[14] != '|')
			continue;
		SonyPad *const pad = &sony_pads[sony_count++];
		memcpy(pad->id, at, 12);
		pad->id[12] = 0;
		pad->ds5 = at[13] == '5';
		pad->usb = at[15] == 'u';
	}
	if (!bt_enabled)
		return;
	const struct { const char *key; char *out; size_t size; } fields[] = { { "state=", bt_state, sizeof bt_state },
		{ "seen=", bt_seen, sizeof bt_seen }, { "address=", bt_address, sizeof bt_address },
		{ "version=", bt_version, sizeof bt_version }, { "scan=", bt_scan, sizeof bt_scan } };
	for (size_t f = 0; f < sizeof fields / sizeof fields[0]; f++) {
		const char *const at = strstr(text, fields[f].key);
		if (!at)
			continue;
		const char *const value = at + strlen(fields[f].key);
		size_t n = 0;
		while (value[n] && value[n] != '\n' && value[n] != '\r' && n + 1 < fields[f].size) {
			fields[f].out[n] = value[n];
			n++;
		}
		fields[f].out[n] = 0;
	}
	// device=<address>|<class of device in hex>|<name>, a line for each
	const char *const pads = strstr(text, "pads=");
	if (pads)
		bt_pads_address = bt_plugin_loaded() ? (uint32_t)strtoul(pads + 5, NULL, 16) : 0;
	bt_dev_count = 0;
	for (const char *line = strstr(text, "device="); line && bt_dev_count < 8; line = strstr(line + 7, "device=")) {
		BtDevice *const d = &bt_devs[bt_dev_count];
		const char *at = line + 7;
		size_t n = 0;
		while (*at && *at != '|' && *at != '\n' && n + 1 < sizeof d->address)
			d->address[n++] = *at++;
		d->address[n] = 0;
		if (*at != '|')
			continue;
		d->class_of_device = (unsigned)strtoul(at + 1, (char **)&at, 16);
		if (*at != '|')
			continue;
		at++;
		n = 0;
		while (*at && *at != '\n' && *at != '\r' && n + 1 < sizeof d->name)
			d->name[n++] = *at++;
		d->name[n] = 0;
		bt_dev_count++;
	}
	// link=<address>|<stage>|<name>|<last report in hex>|<reports so far>, a line for each controller
	bt_link_count = 0;
	for (const char *line = strstr(text, "link="); line && bt_link_count < 4; line = strstr(line + 5, "link=")) {
		BtLink *const l = &bt_links[bt_link_count];
		const char *at = line + 5;
		char *const fields_out[3] = { l->address, l->stage, l->name };
		const size_t sizes[3] = { sizeof l->address, sizeof l->stage, sizeof l->name };
		bool good = true;
		for (int f = 0; f < 3 && good; f++) {
			size_t n = 0;
			while (*at && *at != '|' && *at != '\n' && n + 1 < sizes[f])
				fields_out[f][n++] = *at++;
			fields_out[f][n] = 0;
			if (*at == '|')
				at++;
			else
				good = false;
		}
		if (!good)
			continue;
		size_t n = 0;
		while (*at && *at != '|' && *at != '\n' && n + 1 < sizeof l->pad)
			l->pad[n++] = *at++;
		l->pad[n] = 0;
		l->reports = *at == '|' ? (unsigned)strtoul(at + 1, NULL, 10) : 0;
		bt_link_count++;
	}
	bt_failure[0] = 0;
	const char *const failure = strstr(text, "failure=");
	if (failure) {
		size_t n = 0;
		for (const char *c = failure + 8; *c && *c != '\n' && *c != '\r' && n + 1 < sizeof bt_failure; c++)
			bt_failure[n++] = *c;
		bt_failure[n] = 0;
	}
	bt_failure_for[0] = 0;
	const char *const failure_for = bt_failure[0] ? strstr(text, "failure_for=") : NULL;
	if (failure_for) {
		size_t n = 0;
		for (const char *c = failure_for + 12; *c && *c != '\n' && *c != '\r' && n + 1 < sizeof bt_failure_for; c++)
			bt_failure_for[n++] = *c;
		bt_failure_for[n] = 0;
	}
}

// A search is asked for: the plugin starts the inquiry, and the status file fills as the devices answer.
static void bt_request_scan(void)
{
	bt_dev_count = 0;
	snprintf(bt_scan, sizeof bt_scan, "searching");
	bt_touch("game:/bluetooth_scan.txt");
	bt_polled = 0;
}

// The controllers' input, read each frame from the plugin's memory: the address is in the status file, and the first words are
// "PAD1" so that a wrong address is never trusted.
typedef struct {
	uint32_t magic;
	volatile uint32_t sequence;
	volatile uint8_t connected[4];
	volatile uint8_t pad[4][9];
	volatile uint8_t rumble[4][2];
	volatile uint8_t primary;
	volatile uint8_t guide_block;
} BtShared;

// The first connected controller's state, in the console's own terms; false if none is.
static bool bt_pad_read(INPUT_GAMEPAD *out)
{
	if (!bt_enabled || bt_pads_address < 0x91440000u || bt_pads_address >= 0x91580000u || (bt_pads_address & 3))
		return false;
	const BtShared *const shared = (const BtShared *)(uintptr_t)bt_pads_address;
	if (shared->magic != 0x50414431u)
		return false;
	for (int i = 0; i < 4; i++) {
		if (!shared->connected[i])
			continue;
		uint8_t p[9];
		for (int k = 0; k < 9; k++)
			p[k] = shared->pad[i][k];
		uint16_t b = 0;
		// The DualShock 4's d-pad is one number, the hat: 0 up, then clockwise by eighths, 8 none.
		const unsigned hat = p[4] & 15;
		if (hat == 7 || hat == 0 || hat == 1)
			b |= INPUT_GAMEPAD_DPAD_UP;
		if (hat >= 1 && hat <= 3)
			b |= INPUT_GAMEPAD_DPAD_RIGHT;
		if (hat >= 3 && hat <= 5)
			b |= INPUT_GAMEPAD_DPAD_DOWN;
		if (hat >= 5 && hat <= 7)
			b |= INPUT_GAMEPAD_DPAD_LEFT;
		if (p[4] & 0x20)
			b |= INPUT_GAMEPAD_A;
		if (p[4] & 0x40)
			b |= INPUT_GAMEPAD_B;
		if (p[4] & 0x10)
			b |= INPUT_GAMEPAD_X;
		if (p[4] & 0x80)
			b |= INPUT_GAMEPAD_Y;
		if (p[5] & 0x01)
			b |= INPUT_GAMEPAD_LEFT_SHOULDER;
		if (p[5] & 0x02)
			b |= INPUT_GAMEPAD_RIGHT_SHOULDER;
		if (p[5] & 0x10)
			b |= INPUT_GAMEPAD_BACK;
		if (p[5] & 0x20)
			b |= INPUT_GAMEPAD_START;
		if (p[5] & 0x40)
			b |= INPUT_GAMEPAD_LEFT_THUMB;
		if (p[5] & 0x80)
			b |= INPUT_GAMEPAD_RIGHT_THUMB;
		if (p[6] & 0x01)
			b |= INPUT_GAMEPAD_GUIDE;
		out->buttons = b;
		out->left_trigger = p[7];
		out->right_trigger = p[8];
		// Sticks: 0 to 255 with 128 in the middle, and up is 0.
		out->thumb_lx = (int16_t)(((int)p[0] - 128) * 256);
		// Up is 0, which is +32768 here: one more than a 16-bit number holds, and it wrapped to full down.
		const int ly = (128 - (int)p[1]) * 256, ry = (128 - (int)p[3]) * 256;
		out->thumb_ly = (int16_t)(ly > 32767 ? 32767 : ly);
		out->thumb_rx = (int16_t)(((int)p[2] - 128) * 256);
		out->thumb_ry = (int16_t)(ry > 32767 ? 32767 : ry);
		return true;
	}
	return false;
}

// Vibration: the strong and the weak motor, 0 to 255. The pad the console knows (a wired one, or the one the HID driver gives)
// is set through XAM; the Bluetooth ones through the plugin, which sends it to the controller.
static void rumble_set(uint32_t strong, uint32_t weak)
{
	// Sent when it changes, and again a few times a second while it runs, not every frame.
	static uint32_t last_strong = 0xFFFF, last_weak = 0xFFFF;
	static int64_t last_ms;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	const int64_t ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
	if (strong == last_strong && weak == last_weak && ms - last_ms < 250)
		return;
	last_strong = strong;
	last_weak = weak;
	last_ms = ms;
	const INPUT_VIBRATION vibration = { (uint16_t)(strong * 257), (uint16_t)(weak * 257) };
	(void)XamInputSetState(0, 0, &vibration);
	if (!bt_enabled || bt_pads_address < 0x91440000u || bt_pads_address >= 0x91580000u || (bt_pads_address & 3))
		return;
	BtShared *const shared = (BtShared *)(uintptr_t)bt_pads_address;
	if (shared->magic != 0x50414431u)
		return;
	for (int i = 0; i < 4; i++) {
		shared->rumble[i][0] = (uint8_t)strong;
		shared->rumble[i][1] = (uint8_t)weak;
	}
}

// While the controller test is open the plugin is asked not to open the Guide from a Bluetooth controller's PS button.
static void bt_set_guide_block(bool on)
{
	if (bt_pads_address < 0x91440000u || bt_pads_address >= 0x91580000u || (bt_pads_address & 3))
		return;
	BtShared *const shared = (BtShared *)(uintptr_t)bt_pads_address;
	if (shared->magic == 0x50414431u)
		shared->guide_block = on ? 1 : 0;
}

// Pairing with, and connecting to, the controller at this address: the plugin reads it from a file.
static void bt_request_pair(const char *address)
{
	bt_failure[0] = 0;
	const int fd = open("game:/bluetooth_pair.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return;
	(void)write(fd, address, strlen(address));
	close(fd);
	bt_polled = 0;
}

static int bt_connected_count(void)
{
	int n = 0;
	for (int i = 0; i < bt_link_count; i++)
		if (!strcmp(bt_links[i].stage, "connected"))
			n++;
	return n;
}

// The rows of the list of devices: the controllers that are connected or connecting, then what the search found.
static bool bt_found_is_linked(int d)
{
	for (int k = 0; k < bt_link_count; k++)
		if (!strcmp(bt_links[k].address, bt_devs[d].address))
			return true;
	return false;
}

// Whether a Sony pad's id (twelve digits) and an address with colons are the same.
static bool bt_same_pad(const char *id, const char *address)
{
	int n = 0;
	for (const char *c = address; *c; c++) {
		if (*c == ':')
			continue;
		const char a = *c >= 'a' && *c <= 'z' ? (char)(*c - 32) : *c;
		if (n >= 12 || id[n] != a)
			return false;
		n++;
	}
	return n == 12;
}

// The pads plugged in by a cable that the list shows a row of: those that aren't a row already (connected, or found by the search).
// Pressing A on one asks for it to connect by Bluetooth once the cable is out.
static int bt_usb_rows(int *which, int max)
{
	int count = 0;
	for (int i = 0; i < sony_count && count < max; i++) {
		if (!sony_pads[i].usb)
			continue;
		bool listed = false;
		for (int k = 0; k < bt_link_count; k++)
			listed = listed || bt_same_pad(sony_pads[i].id, bt_links[k].address);
		for (int d = 0; d < bt_dev_count; d++)
			listed = listed || bt_same_pad(sony_pads[i].id, bt_devs[d].address);
		if (!listed)
			which[count++] = i;
	}
	return count;
}

// The address of a pad, with colons.
static void bt_pad_address(const SonyPad *pad, char *out, size_t bytes)
{
	snprintf(out, bytes, "%.2s:%.2s:%.2s:%.2s:%.2s:%.2s", pad->id, pad->id + 2, pad->id + 4, pad->id + 6, pad->id + 8, pad->id + 10);
}

// The row's device in the search's list, or -1 if the row is a controller that's linked (or a pad on a cable, see bt_usb_rows).
static int bt_row_device(int row)
{
	int usb[4];
	const int usb_count = bt_usb_rows(usb, 4);
	if (row < bt_link_count + usb_count)
		return -1;
	int skip = row - bt_link_count - usb_count;
	for (int d = 0; d < bt_dev_count; d++) {
		if (bt_found_is_linked(d))
			continue;
		if (skip-- == 0)
			return d;
	}
	return -2;
}

static bool bt_is_gamepad(unsigned class_of_device)
{
	// Major class 5 (peripheral), the kind in bits 2 to 5: 1 a joystick, 2 a gamepad.
	return ((class_of_device >> 8) & 0x1F) == 5 && (((class_of_device >> 2) & 0x0F) == 1 || ((class_of_device >> 2) & 0x0F) == 2);
}

static const char *bt_device_kind(const BtDevice *d)
{
	if (strstr(d->name, "DualSense"))
		return "DualSense";
	if (bt_is_gamepad(d->class_of_device))
		return strcmp(d->name, "Wireless Controller") == 0 ? "DualShock 4" : "Game controller";
	return "Other device";
}

// Loads the plugin as the exFAT driver is: a system DLL from beside this .xex, with the thread's process type set to 2 for
// the call.
static void bt_load_plugin(void)
{
	typedef NTSTATUS (*LoadImageCall)(const char *path, uint32_t type, uint32_t version, HANDLE *module);
	if (bt_plugin_loaded())
		return;
	if (XboxKrnlVersion->build != 17559) {
		snprintf(bt_note, sizeof bt_note, "Needs kernel 17559");
		return;
	}
	const char *const self = ExLoadedImageName ? ExLoadedImageName : "";
	const char *const slash = strrchr(self, '\\');
	char path[256];
	if (!slash || snprintf(path, sizeof path, "%.*s\\bluetooth.xex", (int)(slash - self), self) >= (int)sizeof path) {
		snprintf(bt_note, sizeof bt_note, "Can't find its folder");
		return;
	}
	if (access("game:/bluetooth.xex", F_OK) != 0) {
		snprintf(bt_note, sizeof bt_note, "bluetooth.xex is missing");
		return;
	}
	(void)unlink("game:/bluetooth.status");
	HANDLE kernel;
	void *address = NULL;
	if (XexGetModuleHandle("xboxkrnl.exe", &kernel) != 0 || !NT_SUCCESS(XexGetProcedureAddress(kernel, 0x199, &address)) || !address) {
		snprintf(bt_note, sizeof bt_note, "No XexLoadImage");
		return;
	}
	uint32_t region;
	__asm__ volatile("mr %0, 13" : "=r"(region));
	const uint32_t thread = *(volatile uint32_t *)(uintptr_t)(region + 0x100);
	volatile uint8_t *const type = (volatile uint8_t *)(uintptr_t)(thread + 0x73);
	const uint8_t old_type = *type;
	xsdk_log_write("bluetooth: loading %s", path);
	HANDLE module = 0;
	*type = 2;
	const NTSTATUS status = ((LoadImageCall)address)(path, 8, 0, &module);
	*type = old_type;
	xsdk_log_write("bluetooth: XexLoadImage 0x%08X, handle 0x%08X", (unsigned)status, (unsigned)module);
	if (!NT_SUCCESS(status))
		snprintf(bt_note, sizeof bt_note, "Couldn't load it: 0x%08X", (unsigned)status);
}

// ---- debuglink.xex: the debugging plugin (src/plugins/debug_module.c), loaded only when debug.txt is beside the dashboard.
// debug.tries counts the loads that never proved themselves (the plugin removes it once it has run for half a minute): after
// three it is left alone until the file is deleted.
// The settings' "Debugging plugin" row, only there when both files are: nodebug.txt beside the dashboard keeps it from loading.
// Looked up once, as the row is drawn every frame.
static bool debuglink_there, debuglink_off;
// Reboot is the last row but one of that page and Turn off the last, with the debugging row above them when it is there.
static uint32_t reboot_row(void)
{
	return debuglink_there ? 5u : 4u;
}

static void debuglink_start(void)
{
	typedef NTSTATUS (*LoadImageCall)(const char *path, uint32_t type, uint32_t version, HANDLE *module);
	HANDLE module = 0;
	debuglink_there = access("game:/debug.txt", F_OK) == 0 && access("game:/debuglink.xex", F_OK) == 0;
	debuglink_off = access("game:/nodebug.txt", F_OK) == 0;
	if (!debuglink_there || debuglink_off || XexGetModuleHandle("debuglink.xex", &module) == 0 || XboxKrnlVersion->build != 17559)
		return;
	char digit = '0';
	int fd = open("game:/debug.tries", O_RDONLY);
	if (fd >= 0) {
		(void)read(fd, &digit, 1);
		close(fd);
	}
	if (digit >= '3') {
		xsdk_log_write("debuglink: not loaded, the last starts never proved themselves (debug.tries)");
		return;
	}
	digit = digit >= '0' ? (char)(digit + 1) : '1';
	fd = open("game:/debug.tries", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd >= 0) {
		(void)write(fd, &digit, 1);
		close(fd);
	}
	const char *const self = ExLoadedImageName ? ExLoadedImageName : "";
	const char *const slash = strrchr(self, '\\');
	char path[256];
	HANDLE kernel;
	void *address = NULL;
	if (!slash || snprintf(path, sizeof path, "%.*s\\debuglink.xex", (int)(slash - self), self) >= (int)sizeof path ||
		XexGetModuleHandle("xboxkrnl.exe", &kernel) != 0 || !NT_SUCCESS(XexGetProcedureAddress(kernel, 0x199, &address)) || !address)
		return;
	// Loaded as a system DLL, as the Bluetooth plugin is.
	uint32_t region;
	__asm__ volatile("mr %0, 13" : "=r"(region));
	const uint32_t thread = *(volatile uint32_t *)(uintptr_t)(region + 0x100);
	volatile uint8_t *const type = (volatile uint8_t *)(uintptr_t)(thread + 0x73);
	const uint8_t old_type = *type;
	*type = 2;
	const NTSTATUS status = ((LoadImageCall)address)(path, 8, 0, &module);
	*type = old_type;
	xsdk_log_write("debuglink: XexLoadImage 0x%08X", (unsigned)status);
}

// ---- xamdump.xex: a one-off plugin (src/plugins/xamdump_module.c) that copies XAM's and the kernel's loaded code to
// game:\xamdump, to be read on a PC. Loaded when xamdump_on.txt and xamdump.xex are beside the dashboard; the plugin removes the
// switch first thing, so a start that goes wrong on it isn't repeated.
// The same for launchlog.xex (src/plugins/launchlog_module.c), which stays loaded and writes down every start of a title; its
// switch is launchlog_on.txt and stays until it is deleted.
static void test_plugin_start(const char *switch_file, const char *plugin_file, const char *module_name)
{
	typedef NTSTATUS (*LoadImageCall)(const char *path, uint32_t type, uint32_t version, HANDLE *module);
	HANDLE module = 0;
	char switch_path[48], plugin_path[48];
	snprintf(switch_path, sizeof switch_path, "game:/%s", switch_file);
	snprintf(plugin_path, sizeof plugin_path, "game:/%s", plugin_file);
	if (access(switch_path, F_OK) != 0 || access(plugin_path, F_OK) != 0 ||
		XexGetModuleHandle(module_name, &module) == 0 || XboxKrnlVersion->build != 17559)
		return;
	const char *const self = ExLoadedImageName ? ExLoadedImageName : "";
	const char *const slash = strrchr(self, '\\');
	char path[256];
	HANDLE kernel;
	void *address = NULL;
	if (!slash || snprintf(path, sizeof path, "%.*s\\%s", (int)(slash - self), self, plugin_file) >= (int)sizeof path ||
		XexGetModuleHandle("xboxkrnl.exe", &kernel) != 0 || !NT_SUCCESS(XexGetProcedureAddress(kernel, 0x199, &address)) || !address)
		return;
	uint32_t region;
	__asm__ volatile("mr %0, 13" : "=r"(region));
	const uint32_t thread = *(volatile uint32_t *)(uintptr_t)(region + 0x100);
	volatile uint8_t *const type = (volatile uint8_t *)(uintptr_t)(thread + 0x73);
	const uint8_t old_type = *type;
	*type = 2;
	const NTSTATUS status = ((LoadImageCall)address)(path, 8, 0, &module);
	*type = old_type;
	xsdk_log_write("%s: XexLoadImage 0x%08X", module_name, (unsigned)status);
}

static void xamdump_start(void)
{
	test_plugin_start("xamdump_on.txt", "xamdump.xex", "xamdump.xex");
	// launchlog.xex hooks XamLoaderLaunchTitleEx and the console hung twice with it loaded (2026-12-15): not started from here.
	test_plugin_start("launchwatch_on.txt", "launchwatch.xex", "launchwatch.xex");
}

// ---- button presses and launches asked for from the PC, while debuglink is loaded: game:\debug_cmd.txt, one command,
// "press <button> [<button> ...]" or "launch <title ID in hex>", removed once read. Several buttons are pressed one after
// another, a few frames each, as fast hands would.
static bool remote_on;
static uint32_t remote_launch;
// "addons <title ID in hex>": the add-on content on the disc of a game that is installed already is added.
static uint32_t remote_addons;

// Restarts the console after that many seconds, whatever else is going on: so that a test of the Guide from the PC ends
// by itself even if it leaves the screen stuck and the network deaf.
static void *reboot_later(void *argument)
{
	const struct timespec wait = { (time_t)(uintptr_t)argument, 0 };
	nanosleep(&wait, NULL);
	HANDLE kernel = 0;
	void *address = NULL;
	if (XexGetModuleHandle("xboxkrnl.exe", &kernel) == 0 && NT_SUCCESS(XexGetProcedureAddress(kernel, 0x28, &address)) && address)
		((void (*)(uint32_t))address)(1);
	return NULL;
}

static bool remote_reboot_in(unsigned seconds)
{
	pthread_t thread;
	if (pthread_create(&thread, NULL, reboot_later, (void *)(uintptr_t)seconds) != 0)
		return false;
	(void)pthread_detach(thread);
	return true;
}

static void remote_poll(INPUT_GAMEPAD *pad)
{
	static const struct {
		const char *name;
		uint16_t bit;
	} buttons[] = { { "up", INPUT_GAMEPAD_DPAD_UP }, { "down", INPUT_GAMEPAD_DPAD_DOWN }, { "left", INPUT_GAMEPAD_DPAD_LEFT },
		{ "right", INPUT_GAMEPAD_DPAD_RIGHT }, { "start", INPUT_GAMEPAD_START }, { "back", INPUT_GAMEPAD_BACK },
		{ "lb", INPUT_GAMEPAD_LEFT_SHOULDER }, { "rb", INPUT_GAMEPAD_RIGHT_SHOULDER }, { "a", INPUT_GAMEPAD_A },
		{ "b", INPUT_GAMEPAD_B }, { "x", INPUT_GAMEPAD_X }, { "y", INPUT_GAMEPAD_Y } };
	static uint32_t frames, held, gap;
	static uint16_t queue[12];
	static int queued, next;
	if (!remote_on)
		return;
	if (held) {
		held--;
		pad->buttons |= queue[next];
		if (!held) {
			next++;
			gap = 3;
		}
		return;
	}
	if (gap) {
		gap--;
		return;
	}
	if (next < queued) {
		held = 4;
		return;
	}
	if (++frames % 10 != 0 || access("game:/debug_cmd.txt", F_OK) != 0)
		return;
	char text[64] = { 0 };
	const int fd = open("game:/debug_cmd.txt", O_RDONLY);
	if (fd < 0)
		return; // still being written: next time
	const ssize_t got = read(fd, text, sizeof text - 1);
	close(fd);
	if (got <= 0 || !strchr(text, '\n'))
		return;
	(void)unlink("game:/debug_cmd.txt");
	*strchr(text, '\n') = 0;
	xsdk_log_write("remote: %s", text);
	if (!strncmp(text, "launch ", 7)) {
		remote_launch = (uint32_t)strtoul(text + 7, NULL, 16);
		return;
	}
	if (!strncmp(text, "addons ", 7)) {
		remote_addons = (uint32_t)strtoul(text + 7, NULL, 16);
		return;
	}
	if (!strcmp(text, "reboot")) {
		(void)remote_reboot_in(1);
		return;
	}
	// The system's sign-in screen, which is drawn as the Guide is, with the restart set going first.
	if (!strcmp(text, "sysui")) {
		if (remote_reboot_in(90))
			xsdk_log_write("remote: sign-in screen answered %X", (unsigned)XamShowSigninUI(1, 0));
		return;
	}
	if (strncmp(text, "press ", 6))
		return;
	queued = next = 0;
	for (const char *word = strtok(text + 6, " "); word && queued < (int)(sizeof queue / sizeof queue[0]); word = strtok(NULL, " "))
		for (size_t i = 0; i < sizeof buttons / sizeof buttons[0]; i++)
			if (!strcmp(word, buttons[i].name))
				queue[queued++] = buttons[i].bit;
}

// The settings' switch.
static void bt_toggle(void)
{
	bt_note[0] = 0;
	if (!bt_enabled) {
		bt_enabled = true;
		bt_save();
		if (bt_plugin_loaded()) {
			// Already loaded and idle: it is asked to offer the dongle again.
			bt_touch("game:/bluetooth_rescan.txt");
		} else {
			// If this start never proves itself the next start of the dashboard turns Bluetooth off.
			bt_touch("game:/bluetooth.tries");
			bt_load_plugin();
		}
		snprintf(bt_state, sizeof bt_state, "Starting...");
	} else {
		// The plugin stays loaded, idle: it sees the setting, lets go of the dongle and takes nothing. Taking its code out of memory
		// crashed the console; it goes at the next restart of the console.
		bt_enabled = false;
		bt_save();
		(void)unlink("game:/bluetooth.tries");
		snprintf(bt_state, sizeof bt_state, "Off");
	}
	bt_polled = 0;
}

// The dongles the plugin was offered by the kernel, from the status file, for the settings' list.
typedef struct {
	unsigned vid, pid;
} BtDongle;

static int bt_dongles(BtDongle *out, int max)
{
	char list[64];
	snprintf(list, sizeof list, "%s", bt_seen);
	int count = 0;
	for (char *token = strtok(list, ","); token && count < max; token = strtok(NULL, ",")) {
		unsigned vid, pid;
		if (sscanf(token, "%4x:%4x", &vid, &pid) == 2) {
			out[count].vid = vid;
			out[count].pid = pid;
			count++;
		}
	}
	return count;
}

static const char *bt_vendor(unsigned vid)
{
	switch (vid) {
	case 0x0A12:
		return "CSR";
	case 0x0A5C:
		return "Broadcom";
	case 0x0BDA:
		return "Realtek";
	case 0x8087:
		return "Intel";
	default:
		return "USB";
	}
}

// The row of the list the chosen dongle is on: the last, "none", when none is chosen or it isn't among them.
static int bt_current_index(void)
{
	BtDongle dongles[8];
	const int count = bt_dongles(dongles, 8);
	for (int i = 0; i < count; i++)
		if (dongles[i].vid == bt_vid && dongles[i].pid == bt_pid)
			return i;
	return count;
}

// A row of the list is chosen: a dongle, or none. The plugin is asked to have the kernel offer the plugged-in dongle again, so it
// is taken without being unplugged.
static void bt_select(int index)
{
	BtDongle dongles[8];
	const int count = bt_dongles(dongles, 8);
	if (count == 0)
		return;
	if (index < count) {
		bt_vid = (uint16_t)dongles[index].vid;
		bt_pid = (uint16_t)dongles[index].pid;
	} else {
		bt_vid = bt_pid = 0;
	}
	bt_note[0] = 0;
	bt_save();
	if (bt_vid && bt_enabled && bt_plugin_loaded())
		bt_touch("game:/bluetooth_rescan.txt");
}

// At the start of the dashboard: if Bluetooth is on, the plugin is loaded, unless the last time it was never proved to work.
static void bt_start(void)
{
	bt_load_settings();
	if (!bt_enabled)
		return;
	if (bt_plugin_loaded())
		return;
	// The file counts the starts that never proved themselves (the plugin removes it once it has run well for a while): a console
	// restarted a moment after it came up is not a failure, so it takes three in a row to turn Bluetooth off.
	int failed = 0;
	{
		const int fd = open("game:/bluetooth.tries", O_RDONLY);
		if (fd >= 0) {
			char digit = '1';
			if (read(fd, &digit, 1) != 1 || digit < '0' || digit > '9')
				digit = '1';
			failed = digit - '0';
			close(fd);
		}
	}
	if (failed >= 3) {
		bt_enabled = false;
		bt_save();
		(void)unlink("game:/bluetooth.tries");
		snprintf(bt_note, sizeof bt_note, "Turned off: it didn't start properly last times");
		xsdk_log_write("bluetooth: turned off, the last starts never proved themselves");
		return;
	}
	{
		const int fd = open("game:/bluetooth.tries", O_WRONLY | O_CREAT | O_TRUNC, 0666);
		if (fd >= 0) {
			const char digit = (char)('0' + failed + 1);
			(void)write(fd, &digit, 1);
			close(fd);
		}
	}
	bt_load_plugin();
}



static void exfat_load_driver(void)
{
	typedef NTSTATUS (*LoadImageCall)(const char *path, uint32_t type, uint32_t version, HANDLE *module);
	HANDLE module = 0;
	if (XexGetModuleHandle("exfat.xex", &module) == 0) {
		snprintf(exfat_status, sizeof exfat_status, "Already loaded");
		return;
	}
	if (XboxKrnlVersion->build != 17559) {
		snprintf(exfat_status, sizeof exfat_status, "Needs kernel 17559");
		return;
	}
	const char *const self = ExLoadedImageName ? ExLoadedImageName : "";
	const char *const slash = strrchr(self, '\\');
	char path[256];
	if (!slash || snprintf(path, sizeof path, "%.*s\\exfat.xex", (int)(slash - self), self) >= (int)sizeof path) {
		snprintf(exfat_status, sizeof exfat_status, "Can't find the folder");
		return;
	}
	if (access("game:/exfat.xex", F_OK) != 0) {
		snprintf(exfat_status, sizeof exfat_status, "exfat.xex is missing");
		return;
	}
	HANDLE kernel;
	void *address = NULL;
	if (XexGetModuleHandle("xboxkrnl.exe", &kernel) != 0 || !NT_SUCCESS(XexGetProcedureAddress(kernel, 0x199, &address)) || !address) {
		snprintf(exfat_status, sizeof exfat_status, "No XexLoadImage");
		return;
	}
	uint32_t region;
	__asm__ volatile("mr %0, 13" : "=r"(region));
	const uint32_t thread = *(volatile uint32_t *)(uintptr_t)(region + 0x100);
	volatile uint8_t *const type = (volatile uint8_t *)(uintptr_t)(thread + 0x73);
	const uint8_t old_type = *type;
	xsdk_log_write("exfat: loading %s", path);
	module = 0;
	*type = 2;
	const NTSTATUS status = ((LoadImageCall)address)(path, 8, 0, &module);
	*type = old_type;
	xsdk_log_write("exfat: XexLoadImage 0x%08X, handle 0x%08X", (unsigned)status, (unsigned)module);
	if (NT_SUCCESS(status))
		snprintf(exfat_status, sizeof exfat_status, "Loaded: replug the drive");
	else
		snprintf(exfat_status, sizeof exfat_status, "Failed: 0x%08X", (unsigned)status);
}

// ---- the way back to the stock dashboard

static bool file_exists(const char *path);

// startup.cnt counts starts that didn't last REACHED_FRAMES frames: written at each start, emptied once the dashboard has
// been drawing that long. Two in a row means it can't get going, and the third start gives the console back.
static const char startup_file[] = "game:/startup.cnt";

static int read_startup_count(void)
{
	const int fd = open(startup_file, O_RDONLY);
	if (fd < 0)
		return 0;
	char digit = '0';
	(void)read(fd, &digit, 1);
	close(fd);
	return digit >= '0' && digit <= '9' ? digit - '0' : 0;
}

static void write_startup_count(int count)
{
	const int fd = open(startup_file, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return;
	const char digit = (char)('0' + count);
	(void)write(fd, &digit, 1);
	close(fd);
}

// PeerPressure boots into the dashboard named by DashboardPath in its Config.ini, and the stock Microsoft one when it's
// empty. This empties it, after saving the file's first form beside it; only that line changes. Returns true once the
// new file is in place. The path is empty for the stock one.
static bool set_dashboard_path(const char *path)
{
	static const char config[] = "hdd:/PeerPressure/System/Config.ini";
	static const char backup[] = "hdd:/PeerPressure/System/Config.ini.beforedash";
	static const char fresh[] = "hdd:/PeerPressure/System/Config.ini.new";
	const int in = open(config, O_RDONLY);
	if (in < 0) {
		xsdk_log_write("recovery: can't open %s, errno %d", config, errno);
		return false;
	}
	enum { MAX_CONFIG = 64 * 1024 };
	char *const text = malloc(MAX_CONFIG + 64);
	if (!text) {
		close(in);
		return false;
	}
	const ssize_t size = read(in, text, MAX_CONFIG);
	close(in);
	if (size <= 0 || size >= MAX_CONFIG) {
		free(text);
		return false;
	}
	text[size] = 0;
	// The line that starts DashboardPath.
	char *line = NULL;
	for (char *p = text; p && *p;) {
		char *start = p;
		while (*start == ' ' || *start == '\t')
			start++;
		if (!strncasecmp(start, "DashboardPath", 13)) {
			line = p;
			break;
		}
		p = strchr(p, '\n');
		if (p)
			p++;
	}
	if (!line) {
		xsdk_log_write("recovery: no DashboardPath line in the config");
		free(text);
		return false;
	}
	char *end = strchr(line, '\n');
	const size_t before = (size_t)(line - text);
	const char *after = end ? end : text + size;
	char empty[320];
	const int empty_len = snprintf(empty, sizeof empty, "DashboardPath = \"%s\"", path);
	if (empty_len <= 0 || empty_len >= (int)sizeof empty) {
		free(text);
		return false;
	}
	const size_t out_bytes = before + (size_t)empty_len + (size_t)(text + size - after);
	char *const out = malloc(out_bytes + 1);
	if (!out) {
		free(text);
		return false;
	}
	memcpy(out, text, before);
	memcpy(out + before, empty, (size_t)empty_len);
	// A carriage return before the newline stays: the rest of the line is dropped up to it.
	const size_t rest = (size_t)(text + size - after);
	const bool crlf = end && end > line && end[-1] == '\r';
	size_t at = before + (size_t)empty_len;
	if (crlf)
		out[at++] = '\r';
	memcpy(out + at, after, rest);
	const size_t total = at + rest;
	if (!file_exists(backup)) {
		const int b = open(backup, O_WRONLY | O_CREAT | O_TRUNC, 0666);
		if (b >= 0) {
			(void)write(b, text, (size_t)size);
			close(b);
		}
	}
	bool ok = false;
	const int w = open(fresh, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (w >= 0) {
		ok = write(w, out, total) == (ssize_t)total;
		close(w);
	}
	if (ok)
		ok = rename(fresh, config) == 0;
	xsdk_log_write("recovery: DashboardPath set to \"%s\": %s (errno %d)", path, ok ? "yes" : "NO", ok ? 0 : errno);
	free(out);
	free(text);
	return ok;
}

static bool set_stock_dashboard(void)
{
	return set_dashboard_path("");
}

// The console boots Metrodash.xex, the stable copy. A development copy, built with DEV_BUILD defined, is installed as
// Metrodash_unstable.xex and only runs when asked for (tools/dbg.py unstable), which points DashboardPath there for one start:
// the first thing it does is point it back, so a hang or a power cycle lands on the stable copy. It never restarts itself.
// Never define DEV_BUILD in the copy that is installed as Metrodash.xex or released.
#define STABLE_XEX "\\Device\\Harddisk0\\Partition1\\PeerPressure\\Metrodash\\Metrodash.xex"

// ---- box art: download

// 1 once game i's JPEG is in game:\covers; the thread sets it, the frame loop loads it.
static volatile int cover_ready[MAX_GAMES];

static void cover_path(uint32_t title_id, const char *extension, char *out, size_t out_bytes)
{
	snprintf(out, out_bytes, "game:/covers/%08x.%s", (unsigned)title_id, extension);
}

static bool file_exists(const char *path)
{
	struct stat info;
	return stat(path, &info) == 0;
}

// PeerPressure loads the HID driver (DualShock, DualSense and other USB pads) into a title only if
// Hdd1:\PeerPressure\SideLoading\<title id>.ini names it, so each game's and the dashboard's own ID gets one, as the
// ones for XeXMenu and the Microsoft dashboard are. An ini that's already there is left alone.
static void ensure_hid_ini(uint32_t title_id)
{
	// Off: the USB controller driver is being replaced by the plugin's own, so no title gets hiddriver's loader.
	if (!file_exists("game:/hidloader.txt"))
		return;
	char path[96];
	snprintf(path, sizeof path, "hdd:/PeerPressure/SideLoading/%08x.ini", (unsigned)title_id);
	if (file_exists(path))
		return;
	char text[400];
	const int bytes = snprintf(text, sizeof text,
		"; hiddriver360: load USB HID controller support when this title starts (written by the dashboard).\n"
		"[DllConfig]\nTitleID = 0x%08X\nModuleVersion = \"*.*.*.*\"\nFileName = \"HidDriver\\HidLoader.xex\"\n",
		(unsigned)title_id);
	const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0) {
		xsdk_log_write("hid: can't write %s, errno %d", path, errno);
		return;
	}
	const bool ok = write(fd, text, (size_t)bytes) == bytes;
	close(fd);
	xsdk_log_write("hid: %s %s", ok ? "wrote" : "FAILED to write", path);
}

// The art servers' addresses, looked up once: the console's lookups fail now and then, and a screen of previews would
// ask a dozen times.
enum { KNOWN_HOSTS = 6 };
static pthread_mutex_t hosts_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
	char name[40];
	struct sockaddr_in address;
} hosts_known[KNOWN_HOSTS];

static bool host_address(const char *host, struct sockaddr_in *out)
{
	bool found = false;
	(void)pthread_mutex_lock(&hosts_lock);
	for (int i = 0; i < KNOWN_HOSTS && !found; i++)
		if (!strcmp(hosts_known[i].name, host)) {
			*out = hosts_known[i].address;
			found = true;
		}
	(void)pthread_mutex_unlock(&hosts_lock);
	if (found)
		return true;
	struct addrinfo hints;
	memset(&hints, 0, sizeof hints);
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	for (int tries = 0; tries < 3 && !found; tries++) {
		struct addrinfo *res = NULL;
		if (getaddrinfo(host, "80", &hints, &res) == 0 && res && res->ai_addrlen >= sizeof *out) {
			memcpy(out, res->ai_addr, sizeof *out);
			found = true;
		}
		if (res)
			freeaddrinfo(res);
		if (!found)
			nanosleep(&(struct timespec){ 0, 400000000L }, NULL);
	}
	if (!found)
		return false;
	(void)pthread_mutex_lock(&hosts_lock);
	for (int i = 0; i < KNOWN_HOSTS; i++)
		if (!hosts_known[i].name[0]) {
			snprintf(hosts_known[i].name, sizeof hosts_known[i].name, "%s", host);
			hosts_known[i].address = *out;
			break;
		}
	(void)pthread_mutex_unlock(&hosts_lock);
	return true;
}

// After a failed connect: the address may no longer be the server's.
static void host_forget(const char *host)
{
	(void)pthread_mutex_lock(&hosts_lock);
	for (int i = 0; i < KNOWN_HOSTS; i++)
		if (!strcmp(hosts_known[i].name, host))
			hosts_known[i].name[0] = 0;
	(void)pthread_mutex_unlock(&hosts_lock);
}

// GET http://host/path into memory, at most `most` bytes with the headers. 0 for done, with the body (and a zero byte
// after it) in *out for free(); 1 for a server that has no such file; -1 for a network failure or an incomplete answer.
static int http_get(const char *host, const char *path, size_t most, uint8_t **out, size_t *out_length)
{
	*out = NULL;
	*out_length = 0;
	struct timespec began;
	clock_gettime(CLOCK_MONOTONIC, &began);
	struct sockaddr_in address;
	if (!host_address(host, &address)) {
		xsdk_log_write("covers: can't resolve %s", host);
		return -1;
	}
	const int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0)
		return -1;
	const struct timeval timeout = { .tv_sec = 15, .tv_usec = 0 };
	(void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
	(void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
	// Room for more to be on its way at once: a far server is slow with the default.
	const int room = 128 * 1024;
	(void)setsockopt(s, SOL_SOCKET, SO_RCVBUF, &room, sizeof room);
	if (connect(s, (const struct sockaddr *)&address, sizeof address) != 0) {
		xsdk_log_write("covers: can't connect to %s, errno %d", host, errno);
		close(s);
		host_forget(host);
		return -1;
	}
	char request[300];
	const int request_bytes = snprintf(
		request, sizeof request, "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: dash\r\nConnection: close\r\n\r\n", path, host);
	if (send(s, request, (size_t)request_bytes, 0) != request_bytes) {
		close(s);
		return -1;
	}
	uint8_t *const buffer = malloc(most + 1);
	if (!buffer) {
		close(s);
		return -1;
	}
	size_t bytes = 0;
	// Whole only if the server closed the connection: a timeout, a dropped line or a full buffer leaves part of a picture.
	bool whole = false;
	while (bytes < most) {
		const ssize_t got = recv(s, buffer + bytes, most - bytes, 0);
		if (got <= 0) {
			whole = got == 0;
			break;
		}
		bytes += (size_t)got;
	}
	close(s);
	int result = -1;
	if (bytes > 12 && !memcmp(buffer, "HTTP/1.", 7)) {
		const int status = atoi((const char *)buffer + 9);
		size_t body = 0;
		for (size_t i = 0; i + 4 <= bytes; i++) {
			if (!memcmp(buffer + i, "\r\n\r\n", 4)) {
				body = i + 4;
				break;
			}
		}
		// The length the server gave, if it gave one, has to be there.
		for (size_t i = 0; body && i + 16 < body; i++) {
			if (!strncasecmp((const char *)buffer + i, "\nContent-Length:", 16)) {
				if ((size_t)strtoul((const char *)buffer + i + 16, NULL, 10) != bytes - body)
					whole = false;
				break;
			}
		}
		if (status >= 400 && status < 500) {
			// The server doesn't have it.
			result = 1;
		} else if (status == 200 && whole && body && bytes - body >= 2) {
			result = 0;
			*out_length = bytes - body;
			memmove(buffer, buffer + body, *out_length);
			buffer[*out_length] = 0;
			*out = buffer;
		}
		struct timespec ended;
		clock_gettime(CLOCK_MONOTONIC, &ended);
		xsdk_log_write("covers: %s%s -> status %d, %u bytes, result %d, %d ms", host, path, status, (unsigned)bytes, result,
			(int)((ended.tv_sec - began.tv_sec) * 1000 + (ended.tv_nsec - began.tv_nsec) / 1000000));
	}
	if (result != 0)
		free(buffer);
	return result;
}

// The same into a file, through dest.part: a JPEG, or for a ".json" name an answer that starts like one.
static int http_fetch(const char *host, const char *path, const char *dest)
{
	uint8_t *body = NULL;
	size_t length = 0;
	int result = http_get(host, path, MAX_HTTP, &body, &length);
	if (result != 0)
		return result;
	result = -1;
	if (strstr(dest, ".json") ? body[0] == '{' : body[0] == 0xFF && body[1] == 0xD8) {
		char part[96];
		snprintf(part, sizeof part, "%s.part", dest);
		const int out = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
		if (out >= 0) {
			const bool written = write(out, body, length) == (ssize_t)length;
			close(out);
			if (written && rename(part, dest) == 0)
				result = 0;
		}
	}
	free(body);
	return result;
}

#include "unity_art.h"

static volatile bool cover_thread_busy;

// The "Name" of the item with this title ID in XboxUnity's answer, as UTF-8; false if it has none.
static bool parse_name(const char *json, uint32_t title_id, char *out, size_t out_bytes)
{
	char key[32];
	snprintf(key, sizeof key, "\"TitleID\":\"%08X\"", (unsigned)title_id);
	const char *at = strstr(json, key);
	if (!at || !(at = strstr(at, "\"Name\":\"")))
		return false;
	at += 8;
	size_t n = 0;
	while (*at && *at != '"' && n + 4 < out_bytes) {
		if (*at != '\\') {
			out[n++] = *at++;
			continue;
		}
		at++;
		if (*at == 'u') {
			unsigned code = 0;
			if (sscanf(at + 1, "%4x", &code) != 1)
				return false;
			at += 5;
			// The typographic apostrophe as the plain one; the signs (trade mark and the like) are left out.
			if (code == 0x2019)
				out[n++] = '\'';
			else if (code >= 0x20 && code < 0x80)
				out[n++] = (char)code;
			else if (code >= 0x80 && code < 0x800) {
				out[n++] = (char)(0xC0 | code >> 6);
				out[n++] = (char)(0x80 | (code & 0x3F));
			}
		} else if (*at) {
			out[n++] = *at++;
		}
	}
	out[n] = 0;
	return n > 0;
}

// Asks XboxUnity for the names of the games the names file has no line for, by title ID, and adds the lines to it. A title it
// doesn't know is marked so that it isn't asked for again.
static void fetch_names(void)
{
	if (file_exists("game:/skipnames.txt"))
		return;
	static bool known[MAX_GAMES];
	static Game listed[MAX_GAMES];
	memcpy(listed, games, game_count * sizeof(Game));
	apply_names(listed, game_count, known);
	bool changed = false;
	for (uint32_t i = 0; i < game_count; i++) {
		const uint32_t id = games[i].title_id;
		if (known[i] || !has_online_name(&games[i]))
			continue;
		char none[64], answer[64];
		cover_path(id, "nonm", none, sizeof none);
		cover_path(id, "json", answer, sizeof answer);
		if (file_exists(none))
			continue;
		char url[160];
		snprintf(url, sizeof url, "/Resources/Lib/TitleList.php?page=0&count=10&search=%08X&sort=3&direction=1&category=0&filter=0",
			(unsigned)id);
		const int result = http_fetch("xboxunity.net", url, answer);
		if (result < 0)
			break;
		if (result != 0)
			continue;
		static char json[8192];
		memset(json, 0, sizeof json);
		const int fd = open(answer, O_RDONLY);
		if (fd >= 0) {
			(void)read(fd, json, sizeof json - 1);
			close(fd);
		}
		(void)unlink(answer);
		char name[NAME_BYTES] = { 0 };
		if (!parse_name(json, id, name, sizeof name)) {
			const int marker = open(none, O_WRONLY | O_CREAT | O_TRUNC, 0666);
			if (marker >= 0)
				close(marker);
			continue;
		}
		// Added on a line of its own, whether or not the file ended with one (a blank line is passed over).
		char line[NAME_BYTES + 16];
		const int n = snprintf(line, sizeof line, "\r\n%08X=%s\r\n", (unsigned)id, name);
		const int out = open(NAMES_FILE, O_WRONLY | O_CREAT | O_APPEND, 0666);
		if (out >= 0) {
			(void)write(out, line, (size_t)n);
			close(out);
		}
		for (uint32_t j = 0; j < game_count; j++)
			if (games[j].title_id == id && has_online_name(&games[j])) {
				memcpy(games[j].name, name, sizeof name);
				known[j] = true;
				changed = true;
			}
	}
	// The saved list takes the new names, in their order, for the next start.
	if (changed && !games_cache_stale) {
		static Game sorted[MAX_GAMES];
		memcpy(sorted, games, game_count * sizeof(Game));
		sort_games(sorted, game_count);
		games_save(sorted, game_count);
	}
}
static void *cover_thread(void *argument)
{
	(void)argument;
	// Away from the drawing: a thread starts on its creator's hardware thread.
	(void)xsdk_thread_move(5);
	cover_thread_busy = true;
	struct in_addr address;
	int tries = 0;
	while (xsdk_net_address(&address) != 0 && tries++ < 40)
		sleep(1);
	fetch_names();
	// Xbox Live's covers first: they are small, and what a game shows until it has XboxUnity's.
	for (uint32_t i = 0; i < game_count; i++) {
		char jpg[64], none[64];
		cover_path(games[i].title_id, "jpg", jpg, sizeof jpg);
		cover_path(games[i].title_id, "404", none, sizeof none);
		if (file_exists(jpg) || file_exists(none))
			continue;
		char url[160];
		snprintf(url, sizeof url, "/content/images/66acd000-77fe-1000-9115-d802%08x/1033/boxartlg.jpg",
			(unsigned)games[i].title_id);
		const int result = http_fetch("download.xbox.com", url, jpg);
		if (result == 0) {
			cover_ready[i] = 1;
		} else if (result == 1) {
			// Don't ask again for a title the server doesn't have.
			const int marker = open(none, O_WRONLY | O_CREAT | O_TRUNC, 0666);
			if (marker >= 0)
				close(marker);
		}
	}
	// Then XboxUnity's, which is what is shown by default.
	// One bad cover doesn't stop the rest; three failures in a row are taken to mean the site can't be reached.
	for (uint32_t i = 0, failed = 0; i < game_count && failed < 3; i++)
		if (unity_wanted(&games[i]))
			failed = unity_default(games[i].title_id) < 0 ? failed + 1 : 0;
	// Each game's background art, the 1280x720 picture the Xbox 360 dashboard shows behind it, for the launch.
	for (uint32_t i = 0; i < game_count; i++) {
		char bg[64], none[64];
		cover_path(games[i].title_id, "bg", bg, sizeof bg);
		cover_path(games[i].title_id, "bgx", none, sizeof none);
		if (file_exists(bg) || file_exists(none))
			continue;
		char url[160];
		snprintf(url, sizeof url, "/content/images/66acd000-77fe-1000-9115-d802%08x/1033/background.jpg",
			(unsigned)games[i].title_id);
		const int result = http_fetch("download.xbox.com", url, bg);
		if (result == 1) {
			const int marker = open(none, O_WRONLY | O_CREAT | O_TRUNC, 0666);
			if (marker >= 0)
				close(marker);
		}
	}
	cover_thread_busy = false;
	return NULL;
}

// A game's cover and launch art fetched again whatever is there: asked for in the game's details. They come down beside the old
// ones, which are only replaced once the new ones are in, so a failed try leaves the art as it was. Its own art, if the user
// chose one, goes with a new download.
// 0 nothing going on, 1 working, 2 done and the cover has to be loaded again, 3 done and nothing new came.
static volatile int force_state;
static uint32_t force_game_index;
// Only the launch art is wanted.
static bool force_launch_only;
static char force_note[40];

static void *force_art_thread(void *argument)
{
	(void)argument;
	const uint32_t i = force_game_index;
	struct in_addr address;
	int tries = 0;
	while (xsdk_net_address(&address) != 0 && tries++ < 10)
		sleep(1);
	char jpg[64], jpg_new[64], none[64], bg[64], bg_new[64], bg_none[64], custom[64], custom_bg[64];
	cover_path(games[i].title_id, "jpg", jpg, sizeof jpg);
	cover_path(games[i].title_id, "jn", jpg_new, sizeof jpg_new);
	cover_path(games[i].title_id, "404", none, sizeof none);
	cover_path(games[i].title_id, "bg", bg, sizeof bg);
	cover_path(games[i].title_id, "bn", bg_new, sizeof bg_new);
	cover_path(games[i].title_id, "bgx", bg_none, sizeof bg_none);
	cover_path(games[i].title_id, "cc", custom, sizeof custom);
	cover_path(games[i].title_id, "bc", custom_bg, sizeof custom_bg);
	char url[160];
	(void)unlink(jpg_new);
	(void)unlink(bg_new);
	snprintf(url, sizeof url, "/content/images/66acd000-77fe-1000-9115-d802%08x/1033/boxartlg.jpg", (unsigned)games[i].title_id);
	const bool launch_only = force_launch_only;
	const int cover = launch_only ? 1 : http_fetch("download.xbox.com", url, jpg_new);
	if (cover == 0) {
		(void)unlink(jpg);
		(void)rename(jpg_new, jpg);
		(void)unlink(none);
		(void)unlink(custom);
		unity_unmark(games[i].title_id, "xl");
		unity_mark_changed(games[i].title_id);
	}
	// And the default cover, XboxUnity's, afresh.
	const int unity = !launch_only && unity_wanted(&games[i]) ? unity_refetch(games[i].title_id) : 1;
	snprintf(url, sizeof url, "/content/images/66acd000-77fe-1000-9115-d802%08x/1033/background.jpg", (unsigned)games[i].title_id);
	const int back = http_fetch("download.xbox.com", url, bg_new);
	if (back == 0) {
		(void)unlink(bg);
		(void)rename(bg_new, bg);
		(void)unlink(bg_none);
		(void)unlink(custom_bg);
	}
	if (launch_only)
		snprintf(force_note, sizeof force_note, back == 0 ? "Launch art downloaded" : back < 0 ? "Couldn't reach the server" :
			"The server has no launch art for it");
	else if (cover == 0 && back == 0)
		snprintf(force_note, sizeof force_note, "Cover and launch art downloaded");
	else if (cover == 0)
		snprintf(force_note, sizeof force_note, "Cover downloaded, no launch art");
	else if (back == 0)
		snprintf(force_note, sizeof force_note, "Launch art downloaded, no cover");
	else if (unity == 0)
		snprintf(force_note, sizeof force_note, "XboxUnity cover downloaded");
	else if (cover < 0 || back < 0)
		snprintf(force_note, sizeof force_note, "Couldn't reach the server");
	else
		snprintf(force_note, sizeof force_note, "The server has no art for it");
	force_state = cover == 0 || unity == 0 ? 2 : 3;
	return NULL;
}

static void force_art_begin(uint32_t game, bool launch_only)
{
	if (force_state == 1)
		return;
	force_game_index = game;
	force_launch_only = launch_only;
	force_note[0] = 0;
	force_state = 1;
	pthread_t thread;
	if (pthread_create(&thread, NULL, force_art_thread, NULL) == 0) {
		(void)pthread_detach(thread);
	} else {
		snprintf(force_note, sizeof force_note, "Couldn't start");
		force_state = 3;
	}
}

// ---- box art: textures

static uint32_t screen_w, screen_h;
static XsdkShader quad_vs, quad_ps;
static XsdkSamplerState sampler;
static XsdkBlendState quad_blend;
static volatile uint32_t *quad_vertices, *quad_indices;
// 0 not loaded, 1 loaded, 2 unusable.
static int cover_state[MAX_GAMES];
// How far a loaded cover has faded in, 0 to 1.
static float cover_fade[MAX_GAMES];
static XsdkTexture cover_texture[MAX_GAMES];
static float cover_u[MAX_GAMES], cover_v[MAX_GAMES];
// The frame a cover was last asked for by a tile that was on the screen: only those are loaded, and, over COVER_KEEP loaded, the
// ones not wanted for longest are freed (not before COVER_IDLE frames, so the GPU is done with them).
enum { COVER_KEEP = 80, COVER_IDLE = 120 };
static uint32_t cover_frame = 1000;
static uint32_t cover_seen[MAX_GAMES];

static void write_gpu(volatile uint32_t *memory, const void *data, uint32_t size_bytes)
{
	for (uint32_t i = 0; i < size_bytes / 4; i++) {
		uint32_t word;
		memcpy(&word, (const uint8_t *)data + i * 4, 4);
		memory[i] = word;
	}
	xsdk_gpu_invalidate(xsdk_gpu_address(memory), size_bytes);
}

static bool init_quad(void)
{
	NTSTATUS status = xsdk_shader_load(&quad_vs, quad_vert.container, quad_vert.container_bytes);
	if (NT_SUCCESS(status))
		status = xsdk_shader_load(&quad_ps, quad_frag.container, quad_frag.container_bytes);
	static const XsdkVertexElement layout[] = {
		{ .usage = XSDK_USAGE_POSITION, .format = XSDK_VERTEX_FLOAT2, .offset_bytes = 0 },
	};
	if (NT_SUCCESS(status))
		status = xsdk_shader_set_vertex_layout(&quad_vs, layout, 1, (const uint32_t[]){ 8 });
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("dash: loading the shaders failed: 0x%08X", (unsigned)status);
		return false;
	}
	quad_vertices = xsdk_gpu_alloc(32);
	quad_indices = xsdk_gpu_alloc(12);
	if (!quad_vertices || !quad_indices)
		return false;
	static const float corners[8] = { 0, 0, 1, 0, 0, 1, 1, 1 };
	static const uint16_t indices[6] = { 0, 1, 2, 2, 1, 3 };
	write_gpu(quad_vertices, corners, sizeof corners);
	write_gpu(quad_indices, indices, sizeof indices);
	const XsdkSampler sample = { .mag_filter = XSDK_FILTER_LINEAR,
		.min_filter = XSDK_FILTER_LINEAR,
		.mip_filter = XSDK_FILTER_POINT,
		.address_u = XSDK_ADDRESS_CLAMP,
		.address_v = XSDK_ADDRESS_CLAMP };
	xsdk_texture_sampler_state(&sampler, &sample);
	// Alpha blending for the quads, so a cover can fade over what's behind it.
	const XsdkBlend over = { .color_source = XSDK_BLEND_SRC_ALPHA, .color_dest = XSDK_BLEND_ONE_MINUS_SRC_ALPHA,
		.color_op = XSDK_BLEND_OP_ADD, .alpha_source = XSDK_BLEND_ONE, .alpha_dest = XSDK_BLEND_ONE_MINUS_SRC_ALPHA,
		.alpha_op = XSDK_BLEND_OP_ADD, .write_mask = XSDK_WRITE_ALL };
	xsdk_gpu_blend_state(&quad_blend, &over);
	return true;
}

// The featured tile is twice the size of the art, so its cover is scaled up once, with a cubic filter and a touch of
// sharpening, into a texture of its own: better than the GPU's linear filter stretching the small one.
enum { BIGTEX_W = 448, BIGTEX_H = 544 };
static int big_game = -1;
static bool big_ready;
static XsdkTexture big_texture;
static float big_u, big_v;

// A cover read and decoded, and not yet in textures: this much is files and the processor alone, so a thread can do it.
typedef struct {
	// TEX_W by TEX_H texels of the cover and, if one was made, BIGTEX_W by BIGTEX_H of the featured tile's; NULL for none.
	uint32_t *texels, *big;
	// The size of the art in the cover's texels, and the part of the featured tile's texture that is used.
	int w, h;
	float big_u, big_v;
} CoverImage;

// rgba is the decoded w by h art; the rows from COVER_CROP down are scaled to twice their size, into image->big.
static void build_big_cover(const unsigned char *rgba, int w, int h, CoverImage *image)
{
	const int sw = w, sh = h - COVER_CROP, dw = sw * 2, dh = sh * 2;
	if (sh <= 0 || dw > BIGTEX_W || dh > BIGTEX_H)
		return;
	int32_t *const across = malloc((size_t)sh * (size_t)dw * 3 * sizeof *across);
	unsigned char *const scaled = malloc((size_t)dw * (size_t)dh * 3);
	if (!across || !scaled) {
		free(across);
		free(scaled);
		return;
	}
	// A double-size pixel sits a quarter or three quarters of the way between two source pixels, so there are only two
	// sets of cubic (Catmull-Rom) weights, and in 128ths they are exact: whole numbers all the way, which the console does
	// many times faster than the same in floating point.
	static const int weights[2][4] = { { -3, 29, 111, -9 }, { -9, 111, 29, -3 } };
	// Across: every source row to twice the width.
	for (int y = 0; y < sh; y++) {
		const unsigned char *const row = rgba + ((size_t)(y + COVER_CROP) * (size_t)w) * 4;
		int32_t *out = across + (size_t)y * (size_t)dw * 3;
		for (int ox = 0; ox < dw; ox++) {
			const int odd = ox & 1;
			const int first = ox / 2 - (odd ? 1 : 2);
			const int *const k = weights[odd];
			int from[4];
			for (int j = 0; j < 4; j++) {
				const int sx = first + j;
				from[j] = (sx < 0 ? 0 : sx >= sw ? sw - 1 : sx) * 4;
			}
			for (int c = 0; c < 3; c++)
				*out++ = (k[0] * row[from[0] + c] + k[1] * row[from[1] + c] + k[2] * row[from[2] + c] +
					k[3] * row[from[3] + c]);
		}
	}
	// Down: the same on each column.
	for (int oy = 0; oy < dh; oy++) {
		const int odd = oy & 1;
		const int first = oy / 2 - (odd ? 1 : 2);
		const int *const k = weights[odd];
		const int32_t *from[4];
		for (int j = 0; j < 4; j++) {
			const int sy = first + j;
			from[j] = across + (size_t)(sy < 0 ? 0 : sy >= sh ? sh - 1 : sy) * (size_t)dw * 3;
		}
		unsigned char *const out = scaled + (size_t)oy * (size_t)dw * 3;
		for (int i = 0; i < dw * 3; i++) {
			const int sum = k[0] * from[0][i] + k[1] * from[1][i] + k[2] * from[2][i] + k[3] * from[3][i];
			const int value = sum < 0 ? 0 : (sum + 8192) >> 14;
			out[i] = (unsigned char)(value > 255 ? 255 : value);
		}
	}
	free(across);
	// Sharpen: each pixel moves away from the mean of its 3x3 neighbourhood.
	uint32_t *const texels = calloc((size_t)BIGTEX_W * BIGTEX_H, sizeof *texels);
	if (!texels) {
		free(scaled);
		return;
	}
	for (int y = 0; y < dh; y++) {
		for (int x = 0; x < dw; x++) {
			uint32_t pixel = 0xFF000000u;
			for (int c = 0; c < 3; c++) {
				int sum = 0;
				for (int dy = -1; dy <= 1; dy++)
					for (int dx = -1; dx <= 1; dx++) {
						const int nx = x + dx < 0 ? 0 : x + dx >= dw ? dw - 1 : x + dx;
						const int ny = y + dy < 0 ? 0 : y + dy >= dh ? dh - 1 : y + dy;
						sum += scaled[((size_t)ny * (size_t)dw + (size_t)nx) * 3 + (size_t)c];
					}
				const float centre = (float)scaled[((size_t)y * (size_t)dw + (size_t)x) * 3 + (size_t)c];
				float out = centre + 0.35f * (centre - (float)sum / 9.0f);
				out = out < 0.0f ? 0.0f : out > 255.0f ? 255.0f : out;
				pixel |= (uint32_t)out << (16 - 8 * c);
			}
			texels[(size_t)y * BIGTEX_W + (size_t)x] = pixel;
		}
	}
	free(scaled);
	image->big = texels;
	image->big_u = (float)dw / BIGTEX_W;
	image->big_v = (float)dh / BIGTEX_H;
	xsdk_log_write("covers: the featured cover scaled up to %dx%d", dw, dh);
}

// A custom cover is cut to the shape of the art (width to height), scaled to fill it, and drawn as the small cover and, for the
// featured game, the big one. COVER_ART_W/H are the small size; the big one is twice that.
static bool big_made;

// Scales the middle of rgba (w by h), cut to dw:dh in shape, to dw by dh pixels in out (rows out_stride words apart), each
// pixel the mean of a grid of source samples.
static void resample_fill(const unsigned char *rgba, int w, int h, int dw, int dh, uint32_t *out, int out_stride)
{
	float cw = (float)w, ch = (float)h;
	if (cw * (float)dh > ch * (float)dw)
		cw = ch * (float)dw / (float)dh;
	else
		ch = cw * (float)dh / (float)dw;
	const float x0 = ((float)w - cw) * 0.5f, y0 = ((float)h - ch) * 0.5f;
	const float step = cw / (float)dw;
	int n = (int)(step + 0.999f);
	n = n < 1 ? 1 : n > 6 ? 6 : n;
	for (int y = 0; y < dh; y++) {
		for (int x = 0; x < dw; x++) {
			uint32_t sum[3] = { 0, 0, 0 };
			for (int j = 0; j < n; j++) {
				for (int k = 0; k < n; k++) {
					int sx = (int)(x0 + ((float)x + ((float)k + 0.5f) / (float)n) * step);
					int sy = (int)(y0 + ((float)y + ((float)j + 0.5f) / (float)n) * step);
					sx = sx < 0 ? 0 : sx >= w ? w - 1 : sx;
					sy = sy < 0 ? 0 : sy >= h ? h - 1 : sy;
					const unsigned char *const p = rgba + ((size_t)sy * (size_t)w + (size_t)sx) * 4;
					sum[0] += p[0];
					sum[1] += p[1];
					sum[2] += p[2];
				}
			}
			const uint32_t d = (uint32_t)(n * n);
			out[(size_t)y * (size_t)out_stride + (size_t)x] = 0xFF000000u | (sum[0] / d) << 16 | (sum[1] / d) << 8 | sum[2] / d;
		}
	}
}

// The featured game's custom cover, for the big texture.
static void build_big_custom(const unsigned char *rgba, int w, int h, CoverImage *image)
{
	uint32_t *const texels = calloc((size_t)BIGTEX_W * BIGTEX_H, sizeof *texels);
	if (!texels)
		return;
	resample_fill(rgba, w, h, COVER_ART_W * 2, COVER_ART_H * 2, texels, BIGTEX_W);
	image->big = texels;
	image->big_u = (float)(COVER_ART_W * 2) / BIGTEX_W;
	image->big_v = (float)(COVER_ART_H * 2) / BIGTEX_H;
}

// The featured tile's texels into the big texture.
static void upload_big(const CoverImage *image)
{
	if (big_made)
		xsdk_texture_free(&big_texture);
	big_made = false;
	big_ready = false;
	const NTSTATUS status = xsdk_texture_create(&big_texture, XSDK_FORMAT_A8R8G8B8, BIGTEX_W, BIGTEX_H, 1, true);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("covers: the big cover's texture failed: 0x%08X", (unsigned)status);
		return;
	}
	big_made = true;
	xsdk_texture_upload(&big_texture, 0, image->big, BIGTEX_W * sizeof(uint32_t));
	xsdk_gpu_invalidate(big_texture.address, big_texture.size_bytes);
	big_u = image->big_u;
	big_v = image->big_v;
	big_ready = true;
}

// A w by h picture of RGB pixels from the file, as texels, rows stride words apart. Read in one piece: many small
// reads are very slow on the console's drive.
static bool read_rgb(int fd, int w, int h, uint32_t *out, int stride)
{
	const size_t bytes = (size_t)w * (size_t)h * 3;
	uint8_t *const rgb = malloc(bytes);
	const bool good = rgb && read(fd, rgb, bytes) == (ssize_t)bytes;
	for (int y = 0; good && y < h; y++)
		for (int x = 0; x < w; x++) {
			const uint8_t *const p = rgb + ((size_t)y * (size_t)w + (size_t)x) * 3;
			out[(size_t)y * (size_t)stride + (size_t)x] = 0xFF000000u | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
		}
	free(rgb);
	return good;
}

// A saved XboxUnity cover (unity_art.h), which needs no decoding.
static bool unity_read(const char *path, bool featured, CoverImage *image)
{
	const int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	struct stat info;
	char magic[UNITY_HEADER];
	bool good = fstat(fd, &info) == 0 && info.st_size == UNITY_HEADER + UNITY_SMALL_BYTES + UNITY_BIG_BYTES &&
		read(fd, magic, sizeof magic) == (ssize_t)sizeof magic && !memcmp(magic, unity_magic, sizeof magic);
	if (good) {
		image->texels = calloc((size_t)TEX_W * TEX_H, sizeof *image->texels);
		// Below the banner rows the drawing skips, as a custom cover is.
		good = image->texels &&
			read_rgb(fd, COVER_ART_W, COVER_ART_H, image->texels + (size_t)COVER_CROP * TEX_W, TEX_W);
	}
	if (good && featured) {
		image->big = calloc((size_t)BIGTEX_W * BIGTEX_H, sizeof *image->big);
		if (image->big && read_rgb(fd,COVER_ART_W * 2, COVER_ART_H * 2, image->big, BIGTEX_W)) {
			image->big_u = (float)(COVER_ART_W * 2) / BIGTEX_W;
			image->big_v = (float)(COVER_ART_H * 2) / BIGTEX_H;
		} else {
			free(image->big);
			image->big = NULL;
		}
	}
	close(fd);
	if (!good) {
		free(image->texels);
		image->texels = NULL;
		return false;
	}
	image->w = COVER_ART_W;
	image->h = COVER_CROP + COVER_ART_H;
	return true;
}

// Reads and decodes game i's cover (cover_source says which), and with featured the big tile's too; false if there's no
// usable picture. Nothing of the dashboard's is changed, and the graphics processor isn't touched.
static bool cover_decode(uint32_t i, bool featured, CoverImage *image)
{
	memset(image, 0, sizeof *image);
	char path[64];
	int source = cover_source(games[i].title_id, path, sizeof path);
	if (source == 1) {
		if (unity_read(path, featured, image))
			return true;
		xsdk_log_write("covers: %08X: the XboxUnity file is bad", (unsigned)games[i].title_id);
		cover_path(games[i].title_id, "jpg", path, sizeof path);
		source = 2;
	}
	const bool custom = source == 0;
	const int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	struct stat info;
	if (fstat(fd, &info) != 0 || info.st_size < 100 || info.st_size > (custom ? CUSTOM_COVER_MAX : MAX_HTTP)) {
		close(fd);
		return false;
	}
	uint8_t *const jpeg = malloc((size_t)info.st_size);
	const bool read_ok = jpeg && read(fd, jpeg, (size_t)info.st_size) == info.st_size;
	close(fd);
	if (!read_ok) {
		free(jpeg);
		return false;
	}
	int w = 0, h = 0, channels = 0;
	unsigned char *const pixels = stbi_load_from_memory(jpeg, (int)info.st_size, &w, &h, &channels, 4);
	free(jpeg);
	if (!pixels || (!custom && (w > TEX_W || h > TEX_H))) {
		xsdk_log_write("covers: %08X: can't decode (%dx%d)", (unsigned)games[i].title_id, w, h);
		if (pixels)
			stbi_image_free(pixels);
		return false;
	}
	uint32_t *const texels = calloc((size_t)TEX_W * TEX_H, sizeof *texels);
	if (!texels) {
		stbi_image_free(pixels);
		return false;
	}
	if (custom) {
		// Under the banner rows the art would skip, the cover itself.
		resample_fill(pixels, w, h, COVER_ART_W, COVER_ART_H, texels + (size_t)COVER_CROP * TEX_W, TEX_W);
		if (featured)
			build_big_custom(pixels, w, h, image);
		w = COVER_ART_W;
		h = COVER_CROP + COVER_ART_H;
	} else {
		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++) {
				const unsigned char *p = pixels + ((size_t)y * (size_t)w + (size_t)x) * 4;
				texels[(size_t)y * TEX_W + (size_t)x] = 0xFF000000u | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
			}
		if (featured)
			build_big_cover(pixels, w, h, image);
	}
	stbi_image_free(pixels);
	image->texels = texels;
	image->w = w;
	image->h = h;
	return true;
}

// Puts a decoded cover into its textures and frees the memory it was in.
static void cover_upload(uint32_t i, CoverImage *image)
{
	cover_state[i] = 2;
	if (image->big)
		upload_big(image);
	const NTSTATUS status = xsdk_texture_create(&cover_texture[i], XSDK_FORMAT_A8R8G8B8, TEX_W, TEX_H, 1, true);
	if (NT_SUCCESS(status)) {
		xsdk_texture_upload(&cover_texture[i], 0, image->texels, TEX_W * sizeof(uint32_t));
		xsdk_gpu_invalidate(cover_texture[i].address, cover_texture[i].size_bytes);
		cover_u[i] = (float)image->w / TEX_W;
		cover_v[i] = (float)image->h / TEX_H;
		cover_state[i] = 1;
		cover_fade[i] = 0.0f;
		xsdk_log_write("covers: %08X loaded (%dx%d)", (unsigned)games[i].title_id, image->w, image->h);
	} else {
		xsdk_log_write("covers: xsdk_texture_create failed: 0x%08X", (unsigned)status);
	}
	free(image->texels);
	free(image->big);
	memset(image, 0, sizeof *image);
}

// Decodes game i's JPEG into a texture: the custom cover if there is one.
static void load_cover(uint32_t i)
{
	cover_state[i] = 2;
	CoverImage image;
	if (cover_decode(i, (int)i == big_game && !big_ready, &image))
		cover_upload(i, &image);
}

// The console's hardware threads that work beside the frame loop's goes to: a thread starts on its creator's, where it would
// only get the time the frame loop leaves. Two to a core, and the frame loop is on 0; these are the other cores' first.
enum { PLACE_PICTURES = 2, PLACE_ASSETS = 4 };

// The covers the first screen doesn't show are decoded on a thread of their own, one at a time: reading and decoding one takes
// many frames' time. The frame loop asks for one (cover_job_ask) and puts it in its texture when it is done (cover_job_take).
enum { COVER_JOB_IDLE, COVER_JOB_ASKED, COVER_JOB_DONE };
static pthread_mutex_t cover_job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cover_job_wake = PTHREAD_COND_INITIALIZER;
// The lock guards cover_job; the rest is the decoding thread's while it is ASKED and the frame loop's otherwise.
static int cover_job = COVER_JOB_IDLE;
static uint32_t cover_job_game;
static bool cover_job_featured, cover_job_ok;
static CoverImage cover_job_image;
// The frame loop's own: the art of the game being decoded was replaced meanwhile, so what comes back is thrown away.
static bool cover_job_stale;

static void *cover_job_main(void *argument)
{
	(void)argument;
	(void)xsdk_thread_move(PLACE_ASSETS);
	for (;;) {
		(void)pthread_mutex_lock(&cover_job_lock);
		while (cover_job != COVER_JOB_ASKED)
			(void)pthread_cond_wait(&cover_job_wake, &cover_job_lock);
		(void)pthread_mutex_unlock(&cover_job_lock);
		cover_job_ok = cover_decode(cover_job_game, cover_job_featured, &cover_job_image);
		(void)pthread_mutex_lock(&cover_job_lock);
		cover_job = COVER_JOB_DONE;
		(void)pthread_mutex_unlock(&cover_job_lock);
	}
	return NULL;
}

static int cover_job_state(void)
{
	(void)pthread_mutex_lock(&cover_job_lock);
	const int state = cover_job;
	(void)pthread_mutex_unlock(&cover_job_lock);
	return state;
}

// Once a frame: puts a decoded cover into its texture, then asks for the next one that is waiting.
static void cover_evict(void)
{
	unsigned loaded = 0;
	uint32_t oldest = MAX_GAMES;
	for (uint32_t i = 0; i < game_count; i++) {
		if (cover_state[i] != 1)
			continue;
		loaded++;
		if (cover_frame - cover_seen[i] > COVER_IDLE && (oldest == MAX_GAMES || cover_seen[i] < cover_seen[oldest]))
			oldest = i;
	}
	// One a frame: freeing is cheap, and the load is the slow part.
	if (loaded > COVER_KEEP && oldest != MAX_GAMES) {
		xsdk_texture_free(&cover_texture[oldest]);
		cover_state[oldest] = 0;
	}
}

static void cover_job_step(void)
{
	static int started;
	cover_evict();
	if (!started) {
		pthread_t thread;
		started = pthread_create(&thread, NULL, cover_job_main, NULL) == 0 ? 1 : -1;
		if (started > 0)
			(void)pthread_detach(thread);
	}
	const int state = cover_job_state();
	if (state == COVER_JOB_ASKED)
		return;
	if (state == COVER_JOB_DONE) {
		const uint32_t g = cover_job_game;
		if (cover_job_ok && !cover_job_stale) {
			// Another game may have become the featured one meanwhile.
			if (cover_job_image.big && (int)g != big_game) {
				free(cover_job_image.big);
				cover_job_image.big = NULL;
			}
			cover_upload(g, &cover_job_image);
		} else {
			if (cover_job_ok) {
				free(cover_job_image.texels);
				free(cover_job_image.big);
			}
			// Stale: it stays waiting, and is asked for again. No usable picture: not asked again.
			if (!cover_job_stale)
				cover_state[g] = 2;
		}
		(void)pthread_mutex_lock(&cover_job_lock);
		cover_job = COVER_JOB_IDLE;
		(void)pthread_mutex_unlock(&cover_job_lock);
		return;
	}
	for (uint32_t i = 0; i < game_count; i++) {
		if (cover_state[i] != 0 || !cover_ready[i] || cover_frame - cover_seen[i] > 3)
			continue;
		// Without the thread the cover is decoded here, one a frame.
		if (started < 0) {
			load_cover(i);
			return;
		}
		cover_job_game = i;
		cover_job_featured = (int)i == big_game && !big_ready;
		cover_job_stale = false;
		(void)pthread_mutex_lock(&cover_job_lock);
		cover_job = COVER_JOB_ASKED;
		(void)pthread_cond_signal(&cover_job_wake);
		(void)pthread_mutex_unlock(&cover_job_lock);
		return;
	}
}

// ---- the background art of the game being launched

enum { BG_W = 1280, BG_H = 720, BG_MAX_FILE = 12 * 1024 * 1024 };
// BG_IDLE: nothing asked for; BG_LOADING: the thread is decoding it; BG_READY: pixels waiting to be put in the texture;
// BG_SHOWN: in the texture; BG_NONE: there is none, or it failed.
enum { BG_IDLE, BG_LOADING, BG_READY, BG_SHOWN, BG_NONE };
static volatile int bg_state = BG_IDLE;
static uint32_t bg_title;
static uint32_t *bg_pixels;
static XsdkTexture bg_texture;
static bool bg_texture_made;

// The logs the dashboard keeps beside its own go in game:\logs\, made when the first is written.
static void logs_folder(void)
{
	static bool made;
	if (!made) {
		made = true;
		(void)mkdir("game:/logs", 0777);
	}
}

// The launch's messages go to game:\logs\art.log, which is added to, not started again, so they are still there when the dashboard
// comes back after a game: the dashboard's own log starts over each time.
static void art_log(const char *format, ...)
{
	if (!logging_on())
		return;
	char line[200];
	va_list args;
	va_start(args, format);
	const int length = vsnprintf(line, sizeof line - 1, format, args);
	va_end(args);
	const int fd = (logs_folder(), open("game:/logs/art.log", O_WRONLY | O_CREAT | O_APPEND, 0666));
	if (fd < 0 || length <= 0)
		return;
	line[length < (int)sizeof line - 1 ? length : (int)sizeof line - 2] = '\n';
	(void)write(fd, line, (size_t)(length < (int)sizeof line - 1 ? length : (int)sizeof line - 2) + 1);
	close(fd);
}

static void *bg_thread(void *argument)
{
	(void)argument;
	// The launch waits for this picture, so it is decoded on a core of its own.
	(void)xsdk_thread_move(PLACE_PICTURES);
	char path[64];
	cover_path(bg_title, "bg", path, sizeof path);
	int state = BG_NONE;
	const int fd = open(path, O_RDONLY);
	if (fd < 0) {
		art_log("launch art: can't open %s, errno %d", path, errno);
	} else {
		struct stat info;
		uint8_t *jpeg = NULL;
		if (fstat(fd, &info) == 0 && info.st_size > 100 && info.st_size <= BG_MAX_FILE)
			jpeg = malloc((size_t)info.st_size);
		if (!jpeg) {
			art_log("launch art: %s is the wrong size or there's no memory for it", path);
		} else if (read(fd, jpeg, (size_t)info.st_size) != info.st_size) {
			art_log("launch art: can't read %s", path);
		} else {
			int w = 0, h = 0, channels = 0;
			unsigned char *const rgba = stbi_load_from_memory(jpeg, (int)info.st_size, &w, &h, &channels, 4);
			if (!rgba) {
				art_log("launch art: can't decode %s: %s", path, stbi_failure_reason());
			} else {
				uint32_t *out;
				if (w == BG_W && h == BG_H) {
					// In place: each pixel's four bytes become one word, read before it is written over.
					out = (uint32_t *)rgba;
					for (size_t i = 0; i < (size_t)BG_W * BG_H; i++) {
						const uint32_t r = rgba[i * 4], g = rgba[i * 4 + 1], b = rgba[i * 4 + 2];
						out[i] = 0xFF000000u | r << 16 | g << 8 | b;
					}
				} else {
					// Any other picture is scaled to fill the screen, the part that doesn't fit cut off, each pixel the
					// mean of the square of source pixels it covers.
					out = malloc((size_t)BG_W * BG_H * sizeof(uint32_t));
					if (out) {
						const float scale = (float)BG_W / (float)w > (float)BG_H / (float)h ? (float)BG_W / (float)w :
							(float)BG_H / (float)h;
						const float off_x = ((float)w - (float)BG_W / scale) * 0.5f;
						const float off_y = ((float)h - (float)BG_H / scale) * 0.5f;
						int n = (int)(1.0f / scale);
						n = n < 1 ? 1 : n > 4 ? 4 : n;
						for (int y = 0; y < BG_H; y++) {
							for (int x = 0; x < BG_W; x++) {
								uint32_t sum[3] = { 0, 0, 0 };
								for (int j = 0; j < n; j++) {
									for (int i = 0; i < n; i++) {
										int sx = (int)(off_x + ((float)x + ((float)i + 0.5f) / (float)n) / scale);
										int sy = (int)(off_y + ((float)y + ((float)j + 0.5f) / (float)n) / scale);
										sx = sx < 0 ? 0 : sx >= w ? w - 1 : sx;
										sy = sy < 0 ? 0 : sy >= h ? h - 1 : sy;
										const unsigned char *const p = rgba + ((size_t)sy * (size_t)w + (size_t)sx) * 4;
										sum[0] += p[0];
										sum[1] += p[1];
										sum[2] += p[2];
									}
								}
								const uint32_t d = (uint32_t)(n * n);
								out[(size_t)y * BG_W + (size_t)x] = 0xFF000000u | (sum[0] / d) << 16 | (sum[1] / d) << 8 | sum[2] / d;
							}
						}
					}
					stbi_image_free(rgba);
				}
				if (out) {
					bg_pixels = out;
					state = BG_READY;
					art_log("launch art: %s decoded (%dx%d)", path, w, h);
				}
			}
		}
		free(jpeg);
		close(fd);
	}
	// The pixels are seen by the frame loop's core before the state that says they're there.
	__atomic_store_n(&bg_state, state, __ATOMIC_RELEASE);
	return NULL;
}
// Starts decoding a game's background art, as its launch begins.
static void bg_begin(uint32_t game)
{
	bg_title = games[game].title_id;
	bg_state = BG_LOADING;
	pthread_t thread;
	if (pthread_create(&thread, NULL, bg_thread, NULL) == 0) {
		(void)pthread_detach(thread);
	} else {
		art_log("launch art: the thread didn't start, errno %d", errno);
		bg_state = BG_NONE;
	}
}

// Once the thread has the pixels, puts them in the texture.
static void bg_poll(void)
{
	if (__atomic_load_n(&bg_state, __ATOMIC_ACQUIRE) != BG_READY || !bg_pixels)
		return;
	if (!bg_texture_made) {
		const NTSTATUS status = xsdk_texture_create(&bg_texture, XSDK_FORMAT_A8R8G8B8, BG_W, BG_H, 1, true);
		if (!NT_SUCCESS(status)) {
			art_log("launch art: the texture failed: 0x%08X", (unsigned)status);
			stbi_image_free(bg_pixels);
			bg_pixels = NULL;
			bg_state = BG_NONE;
			return;
		}
		bg_texture_made = true;
	}
	xsdk_texture_upload(&bg_texture, 0, bg_pixels, BG_W * sizeof(uint32_t));
	xsdk_gpu_invalidate(bg_texture.address, bg_texture.size_bytes);
	stbi_image_free(bg_pixels);
	bg_pixels = NULL;
	bg_state = BG_SHOWN;
	art_log("launch art: in the texture");
}

// ---- drawing

// What the content on screen is faded and slid by while a tab changes; the header and footer draw with 1 and 0.
static float g_alpha = 1.0f;
static int32_t g_dx;
static int32_t g_dy;
// A zoom over everything drawn, as when a game is launched: a point (x, y) goes to (x * g_zs + g_zox, y * g_zs + g_zoy).
static float g_zs = 1.0f, g_zox, g_zoy;
// A fade over everything drawn, on top of g_alpha: the dashboard fading away as a game starts.
static float g_master = 1.0f;

// The rectangle through the zoom, its edges rounded outward so neighbours still meet.
static void zoom_rect(int32_t *x, int32_t *y, int32_t *w, int32_t *h)
{
	if (g_zs == 1.0f && g_zox == 0.0f && g_zoy == 0.0f)
		return;
	const float x0 = floorf((float)*x * g_zs + g_zox), y0 = floorf((float)*y * g_zs + g_zoy);
	const float x1 = ceilf((float)(*x + *w) * g_zs + g_zox), y1 = ceilf((float)(*y + *h) * g_zs + g_zoy);
	*x = (int32_t)x0;
	*y = (int32_t)y0;
	*w = (int32_t)(x1 - x0);
	*h = (int32_t)(y1 - y0);
}

static uint32_t fade_argb(uint32_t argb)
{
	const uint32_t a = (uint32_t)((float)(argb >> 24) * g_alpha * g_master);
	return a << 24 | (argb & 0x00FFFFFF);
}

// Text sizes by the old bitmap font's scale: 1 small, 2 medium, 3 title. With the TrueType font loaded they're Selawik;
// without it, the bitmap font the SDK has.
static int font_for_scale(uint32_t scale)
{
	return scale == 1 ? FONT_SMALL : scale == 2 ? FONT_MEDIUM : FONT_TITLE;
}

// Text with the transition applied.
// Set while a clip has nothing inside it: everything drawn is skipped (the clip itself is below).
static bool clip_on, clip_empty;

static void txt(int32_t x, int32_t y, uint32_t scale, uint32_t argb, const char *text)
{
	if (clip_on && clip_empty)
		return;
	if (font_ready() && g_zs != 1.0f) {
		// Zoomed: the same text, bigger, on the same baseline (a face's line box is 20, 40, 40 or 60 tall, the baseline at
		// four fifths of it).
		static const float cell[FONT_COUNT] = { 20.0f, 40.0f, 40.0f, 60.0f };
		const int face = font_for_scale(scale);
		font_draw_scaled((int32_t)((float)(x + g_dx) * g_zs + g_zox),
			(int32_t)(((float)(y + g_dy) + 0.8f * cell[face]) * g_zs + g_zoy), face, g_zs, fade_argb(argb), text);
	} else if (font_ready())
		font_draw(x + g_dx, y + g_dy, font_for_scale(scale), fade_argb(argb), text);
	else
		xsdk_text_draw(x + g_dx, y + g_dy, scale, fade_argb(argb), text);
}

// The same in a given face: the light tab face is the one that has no scale of its own.
static void txt_font(int32_t x, int32_t y, int font, uint32_t argb, const char *text)
{
	if (clip_on && clip_empty)
		return;
	if (font_ready() && g_zs != 1.0f) {
		static const float cell[FONT_COUNT] = { 20.0f, 40.0f, 40.0f, 60.0f };
		font_draw_scaled((int32_t)((float)(x + g_dx) * g_zs + g_zox),
			(int32_t)(((float)(y + g_dy) + 0.8f * cell[font]) * g_zs + g_zoy), font, g_zs, fade_argb(argb), text);
	} else if (font_ready())
		font_draw(x + g_dx, y + g_dy, font, fade_argb(argb), text);
	else
		xsdk_text_draw(x + g_dx, y + g_dy, font == FONT_TITLE ? 3 : font == FONT_SMALL ? 1 : 2, fade_argb(argb), text);
}

// Text at a size scale times the face's, on a baseline, with the transition applied.
static void txt_scaled(int32_t x, int32_t baseline, int font, float scale, uint32_t argb, const char *text)
{
	if (clip_on && clip_empty)
		return;
	if (font_ready())
		font_draw_scaled((int32_t)((float)(x + g_dx) * g_zs + g_zox), (int32_t)((float)(baseline + g_dy) * g_zs + g_zoy), font,
			scale * g_zs, fade_argb(argb), text);
}

// An icon with the transition applied.
static void icon_draw(int icon, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t argb)
{
	if (clip_on && clip_empty)
		return;
	int32_t ix = x + g_dx, iy = y + g_dy, iw = w, ih = h;
	zoom_rect(&ix, &iy, &iw, &ih);
	font_icon(icon, ix, iy, iw, ih, fade_argb(argb));
}

// How wide text is, in pixels.
static int32_t text_width(int font, const char *text)
{
	if (font_ready())
		return font_width(font, text);
	return (int32_t)strlen(text) * 10 * (font == FONT_TITLE ? 3 : font == FONT_SMALL ? 1 : 2);
}

static void txt_scrolling(int32_t x, int32_t y, uint32_t scale, uint32_t argb, const char *text, int32_t avail);

// A rectangle, in screen coordinates, that everything drawn is cut to, while a menu's rows slide inside its borders.
static bool clip_on, clip_empty;
static int32_t clip_x, clip_y, clip_w, clip_h;

static void clip_begin(int32_t x, int32_t y, int32_t w, int32_t h)
{
	// What's queued was meant for the whole screen.
	font_flush();
	clip_empty = w <= 0 || h <= 0 || x >= (int32_t)screen_w || y >= (int32_t)screen_h || x + w <= 0 || y + h <= 0;
	if (x < 0) {
		w += x;
		x = 0;
	}
	if (y < 0) {
		h += y;
		y = 0;
	}
	if (x + w > (int32_t)screen_w)
		w = (int32_t)screen_w - x;
	if (y + h > (int32_t)screen_h)
		h = (int32_t)screen_h - y;
	if (w < 1)
		w = 1;
	if (h < 1)
		h = 1;
	clip_on = true;
	clip_x = x;
	clip_y = y;
	clip_w = w;
	clip_h = h;
	xsdk_gpu_set_scissor((uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h);
}

static void clip_end(void)
{
	// The text and icons queued inside are drawn before the clip goes.
	font_flush();
	clip_on = false;
	clip_empty = false;
	xsdk_gpu_set_scissor(0, 0, screen_w, screen_h);
}

static void rect(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t argb)
{
	// What's queued is drawn first, so this lies over it.
	font_flush();
	if (clip_on && clip_empty)
		return;
	x += g_dx;
	y += g_dy;
	zoom_rect(&x, &y, &w, &h);
	argb = fade_argb(argb);
	if (x < 0) {
		w += x;
		x = 0;
	}
	if (y < 0) {
		h += y;
		y = 0;
	}
	if (x + w > (int32_t)screen_w)
		w = (int32_t)screen_w - x;
	if (y + h > (int32_t)screen_h)
		h = (int32_t)screen_h - y;
	if (clip_on) {
		const int32_t x2 = x + w < clip_x + clip_w ? x + w : clip_x + clip_w, y2 = y + h < clip_y + clip_h ? y + h : clip_y + clip_h;
		x = x > clip_x ? x : clip_x;
		y = y > clip_y ? y : clip_y;
		w = x2 - x;
		h = y2 - y;
	}
	if (w <= 0 || h <= 0)
		return;
	// A scissored run of full blocks (U+2588), each 80x160 at scale 8.
	// Up to a screen: 16 columns and 5 rows of 3-byte blocks, with a newline after each row.
	char text[16 * 5 * 3 + 5 + 1];
	char *p = text;
	const int cols = (w + BLOCK_W - 1) / BLOCK_W;
	const int rows = (h + BLOCK_H - 1) / BLOCK_H;
	for (int r = 0; r < rows; r++) {
		for (int c = 0; c < cols; c++) {
			memcpy(p, "\xE2\x96\x88", 3);
			p += 3;
		}
		if (r + 1 < rows)
			*p++ = '\n';
	}
	*p = 0;
	xsdk_gpu_set_scissor((uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h);
	xsdk_text_draw(x, y, 8, argb, text);
	if (clip_on)
		xsdk_gpu_set_scissor((uint32_t)clip_x, (uint32_t)clip_y, (uint32_t)clip_w, (uint32_t)clip_h);
	else
		xsdk_gpu_set_scissor(0, 0, screen_w, screen_h);
}

// The part of a texture from (u0, v0) to (u1, v1) over the rectangle, faded by alpha.
static void draw_quad(const XsdkTexture *texture, int32_t x, int32_t y, int32_t w, int32_t h, float u0, float v0,
	float u1, float v1, float alpha)
{
	font_flush();
	x += g_dx;
	y += g_dy;
	zoom_rect(&x, &y, &w, &h);
	// Text and the quad each set their own shaders, so everything is set again before each quad.
	xsdk_gpu_set_shaders(&quad_vs, &quad_ps);
	xsdk_built_shader_set_literals(&quad_vert);
	xsdk_built_shader_set_literals(&quad_frag);
	const float constants[16] = { (float)x, (float)y, (float)w, (float)h, (float)screen_w, (float)screen_h, 0, 0, u0, v0,
		u1 - u0, v1 - v0, 1, 1, 1, alpha * g_master };
	xsdk_gpu_set_vertex_constants(QUAD_VERT_PUSH, constants, QUAD_VERT_PUSH_REGISTERS);
	xsdk_gpu_set_texture(QUAD_FRAG_SAMPLER_0_0, texture, &sampler);
	xsdk_gpu_set_blend(&quad_blend);
	xsdk_gpu_set_vertices(0, xsdk_gpu_address(quad_vertices), 32);
	xsdk_gpu_draw_indexed(XSDK_PRIMITIVE_TRIANGLE_LIST, xsdk_gpu_address(quad_indices), 6, false);
}

// A cover: the art below the Xbox 360 banner, from just under COVER_CROP rows to the picture's last row.
static void draw_cover(uint32_t i, int32_t x, int32_t y, int32_t w, int32_t h, float alpha)
{
	cover_seen[i] = cover_frame;
	draw_quad(&cover_texture[i], x, y, w, h, 0.0f, ((float)COVER_CROP + 0.5f) / TEX_H, cover_u[i], cover_v[i], alpha);
}

// The featured game's cover, the sharpened double-size copy.
static void draw_big_cover(int32_t x, int32_t y, int32_t w, int32_t h, float alpha)
{
	draw_quad(&big_texture, x, y, w, h, 0.5f / BIGTEX_W, 0.5f / BIGTEX_H, big_u, big_v, alpha);
}

// ---- layout: tabs, a featured tile, the grid, apps and settings

enum {
	COLOR_WARN = 0xFFFFB454,
	// The text on a cover's name bar, which is dark whatever the preset.
	COLOR_BAR_TEXT = 0xFFF2F4F7,
	COLOR_BAR_MUTED = 0xFFC4CBD4,
	TAB_GAMES = 0,
	TAB_APPS,
	TAB_SETTINGS,
	TABS,
	ROW_HEIGHT = 58,
	SETTINGS_WIDTH = 700,
	SETTING_ROWS = 6,
	// The settings rows, in order.
	ROW_COVERS = 2,
	ROW_RESCAN = 3,
	ROW_ACCENT = 4,
	ROW_STOCK = 5,
	XEXMENU_ID = 0xC0DE9999,
};

// The colours a preset sets: the dark blue-grey one by default, or the grey gradient "Original Xbox 360" one.
typedef struct {
	uint32_t bg, panel, panel_high, text, muted, title_dim, bar;
	// The settings: the list's rows and their text and dividers, and the two ends of the description panel's gradient.
	uint32_t row_bg, row_text, row_line, desc_top, desc_bottom;
	// The background's gradient, from its top to its bottom colour; both 0 for the flat colour.
	uint32_t grad_top, grad_bottom;
} Theme;
static const Theme THEME_DARK = { 0xFF181D26, 0xFF232B37, 0xFF232C39, 0xFFF2F4F7, 0xFFA9B2BE, 0xFF808A98, 0xD00A0D12,
	0xFF242C38, 0xFFE9EDF1, 0xFF303A48, 0xFF1C232D, 0xFF1C232D, 0, 0 };
// The stock dashboard's greys: a gradient from dark at the top to light at the bottom, light rows, a grey panel.
static const Theme THEME_XBOX = { 0xFF7F8182, 0xFF5E6566, 0xFF2A3730, 0xFFFFFFFF, 0xFFE4E8E8, 0xFFD2D6D6, 0xD00A0D12,
	0xFFE6EBEA, 0xFF2B3134, 0xFFC3CACA, 0xFF9CA4A5, 0xFF6E7778, 0xFF4B4D4E, 0xFFB7B8B8 };
static Theme theme = { 0xFF181D26, 0xFF232B37, 0xFF232C39, 0xFFF2F4F7, 0xFFA9B2BE, 0xFF808A98, 0xD00A0D12,
	0xFF242C38, 0xFFE9EDF1, 0xFF303A48, 0xFF1C232D, 0xFF1C232D, 0, 0 };
#define COLOR_BG (theme.bg)
#define COLOR_PANEL (theme.panel)
#define COLOR_PANEL_HIGH (theme.panel_high)
#define COLOR_TEXT (theme.text)
#define COLOR_MUTED (theme.muted)
#define COLOR_TITLE_DIM (theme.title_dim)
#define COLOR_BAR (theme.bar)
#define COLOR_ROW_BG (theme.row_bg)

static const char *const tab_names[TABS] = { "games", "apps", "settings" };

// The accent colour: the selected tile's border, the settings' bar and the icons when on. Chosen in the settings and kept
// in game:\accent.txt; the first choice, Xbox green, is the default.
static const uint32_t accent_choices[] = { 0xFF7AC143, 0xFF5AA2FF, 0xFFF0A35E, 0xFFA78BFA, 0xFFF0625F, 0xFFF472B6,
	0xFF2DD4BF, 0xFF0DAA0D, 0xFF8FC1FF };
static const char *const accent_names[] = { "Green", "Blue", "Orange", "Purple", "Red", "Pink", "Teal",
	"Xbox 360 green", "PlayStation blue" };
enum { ACCENT_COUNT = sizeof accent_choices / sizeof accent_choices[0] };
// The backgrounds, each with the colours that go with it.
enum { BG_DARK, BG_XBOX, BG_COUNT };
static const char *const bg_names[BG_COUNT] = { "Dark", "Original Xbox 360" };
static const Theme *const bg_themes[BG_COUNT] = { &THEME_DARK, &THEME_XBOX };
// The presets set both at once.
typedef struct {
	const char *name;
	int accent, bg;
} Preset;
static const Preset presets[] = { { "Default", 0, BG_DARK }, { "Original Xbox 360", 7, BG_XBOX } };
enum { PRESET_COUNT = sizeof presets / sizeof presets[0] };
static int accent_index, bg_index;
static uint32_t accent_color = 0xFF7AC143;
// The tile the little menu of HIDE_PAGE is about.
static uint32_t hide_tile;

static void set_accent(int index)
{
	accent_index = (index % (int)ACCENT_COUNT + (int)ACCENT_COUNT) % (int)ACCENT_COUNT;
	accent_color = accent_choices[accent_index];
}

static void set_background(int index)
{
	bg_index = (index % (int)BG_COUNT + (int)BG_COUNT) % (int)BG_COUNT;
	theme = *bg_themes[bg_index];
}

// The preset the current colours match, or -1.
static int current_preset(void)
{
	for (int i = 0; i < (int)PRESET_COUNT; i++)
		if (presets[i].accent == accent_index && presets[i].bg == bg_index)
			return i;
	return -1;
}

// game:\accent.txt holds "accent,background" as two numbers; an older file has the accent alone, where 7 meant the
// Xbox 360 look.
static void load_accent(void)
{
	const int fd = open("game:/accent.txt", O_RDONLY);
	if (fd < 0)
		return;
	char text[16] = "0";
	const ssize_t got = read(fd, text, sizeof text - 1);
	close(fd);
	text[got > 0 ? got : 0] = 0;
	const int accent = atoi(text);
	const char *const comma = strchr(text, ',');
	set_accent(accent);
	set_background(comma ? atoi(comma + 1) : accent == 7 ? BG_XBOX : BG_DARK);
}

static void save_accent(void)
{
	const int fd = open("game:/accent.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return;
	char text[16];
	const int length = snprintf(text, sizeof text, "%d,%d", accent_index, bg_index);
	(void)write(fd, text, (size_t)length);
	close(fd);
}

// The face buttons shown as an Xbox pad's, or as a DualShock's (cross, circle, square, triangle), kept in game:\buttons.txt.
static bool pad_playstation;

static void load_buttons(void)
{
	const int fd = open("game:/buttons.txt", O_RDONLY);
	if (fd < 0)
		return;
	char digit = '0';
	(void)read(fd, &digit, 1);
	close(fd);
	pad_playstation = digit == '1';
}

static void save_buttons(void)
{
	const int fd = open("game:/buttons.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return;
	const char digit = pad_playstation ? '1' : '0';
	(void)write(fd, &digit, 1);
	close(fd);
}

static int button_icon(int icon)
{
	if (!pad_playstation)
		return icon;
	switch (icon) {
	case ICON_A:
		return ICON_PS_CROSS;
	case ICON_B:
		return ICON_PS_CIRCLE;
	case ICON_X:
		return ICON_PS_SQUARE;
	case ICON_Y:
		return ICON_PS_TRIANGLE;
	default:
		return icon;
	}
}

// Whether the sound effects are on, and how loud they are in percent, kept in game:\sound.txt as "1,70"; they are off
// until chosen in the settings.
static bool sound_on;
static int sound_volume = 70;

static void load_sound(void)
{
	const int fd = open("game:/sound.txt", O_RDONLY);
	if (fd < 0)
		return;
	char text[16] = "0";
	const ssize_t got = read(fd, text, sizeof text - 1);
	close(fd);
	text[got > 0 ? got : 0] = 0;
	sound_on = text[0] == '1';
	if (text[1] == ',') {
		const int v = atoi(text + 2);
		sound_volume = v < 0 ? 0 : v > 100 ? 100 : v;
	}
}

static void save_sound(void)
{
	const int fd = open("game:/sound.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return;
	char text[16];
	const int length = snprintf(text, sizeof text, "%c,%d", sound_on ? '1' : '0', sound_volume);
	(void)write(fd, text, (size_t)length);
	close(fd);
}
// Whether the network has a link, and whether it's a wireless one, as the clock's last look at it found.
static bool net_linked, net_wireless;
// XAM's link bit for a wireless adapter. xsdk and Xenia list only the wired ones (XSDK_NET_LINK_); this one isn't confirmed
// on a console, so the link bits are logged whenever they change.
enum { NET_LINK_WIRELESS = 0x20 };

// The settings: the tile whose page is open (-1 for the grid of tiles) and its chosen row; how far the page has come in,
// by time and then eased, and which page it is while it's coming or going; and what the page needs to know each frame.
static int flyout = -1;
// The frame loop's timing lines are written to the log by a thread of their own: the log is written straight to the drive,
// which now and then takes a tenth of a second. The lock is held only while a line is copied, never while one is written.
enum { LATE_LINES = 8, LATE_BYTES = 240, LATE_SLOW_MS = 40 };
static pthread_mutex_t late_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t late_wake = PTHREAD_COND_INITIALIZER;
static char late_lines[LATE_LINES][LATE_BYTES];
static unsigned late_put, late_taken;

static void *late_log_thread(void *argument)
{
	(void)argument;
	(void)xsdk_thread_move(PLACE_ASSETS);
	for (;;) {
		char line[LATE_BYTES];
		(void)pthread_mutex_lock(&late_lock);
		while (late_taken == late_put)
			(void)pthread_cond_wait(&late_wake, &late_lock);
		memcpy(line, late_lines[late_taken % LATE_LINES], sizeof line);
		late_taken++;
		(void)pthread_mutex_unlock(&late_lock);
		struct timespec before, after;
		(void)clock_gettime(CLOCK_MONOTONIC, &before);
		xsdk_log_write("%s", line);
		(void)clock_gettime(CLOCK_MONOTONIC, &after);
		// To show how often the drawing would have had to wait.
		const long ms = (long)(after.tv_sec - before.tv_sec) * 1000 + (after.tv_nsec - before.tv_nsec) / 1000000;
		if (ms > LATE_SLOW_MS)
			xsdk_log_write("late log: that line took %ld ms to write", ms);
	}
	return NULL;
}

// From the frame loop only. A line is dropped rather than waited for if the drive is that far behind.
static void __attribute__((format(printf, 1, 2))) late_log(const char *format, ...)
{
	if (!logging_on())
		return;
	static int started;
	if (!started) {
		pthread_t thread;
		started = pthread_create(&thread, NULL, late_log_thread, NULL) == 0 ? 1 : -1;
		if (started > 0)
			(void)pthread_detach(thread);
	}
	if (started < 0)
		return;
	(void)pthread_mutex_lock(&late_lock);
	if (late_put - late_taken < LATE_LINES) {
		va_list args;
		va_start(args, format);
		(void)vsnprintf(late_lines[late_put % LATE_LINES], LATE_BYTES, format, args);
		va_end(args);
		late_put++;
		(void)pthread_cond_signal(&late_wake);
	}
	(void)pthread_mutex_unlock(&late_lock);
}

// For the log's line about a slow frame: when its parts began, and what was on.
static unsigned mark_begin, mark_draw, mark_show;
static int flyout_seen, pan_seen;
static uint32_t fly_sel;
static float settings_open_e;
static int settings_page;
static bool ui_pad_connected, ui_confirming;
// The settings' own tab titles, as the dashboard's tabs have them, once a tile's page is open: the tab whose page is open, the
// one left while the pages pan from one to the other, which way, and how far the pan is (by time, and then eased). The tile's
// page and its titles come up from below as far as this, the grid going up as far, as a screen of the apps does.
static int set_tab, set_from, set_dir;
static float set_pan = 1.0f, set_eased = 1.0f;
// A tab can be changed while the last change still pans. The page that then leaves starts from where it had got to, and
// how far it had faded in, so nothing jumps.
enum { PAN_PIXELS = 520 };
typedef struct {
	float dx, alpha;
} PanStart;
static PanStart set_start = { 0.0f, 1.0f };
static float bezier_ease(float t, float x1, float y1, float x2, float y2);
// t is the pan being cut short, dir its direction; moving is false when no page was sliding.
static PanStart pan_cut(float t, int dir, bool moving)
{
	if (!moving || t >= 1.0f)
		return (PanStart){ 0.0f, 1.0f };
	const float e = bezier_ease(t, 0.1f, 0.9f, 0.2f, 1.0f);
	return (PanStart){ (float)dir * PAN_PIXELS * (1.0f - e), e * 1.3f > 1.0f ? 1.0f : e * 1.3f };
}
enum { SETTINGS_SHIFT = 300 };
// The controller's state this frame, for the controller test to draw; and how far the hold of B to leave it has gone (0 to 1).
static INPUT_GAMEPAD ui_pad_state;
static float ctest_hold;
static int64_t ctest_b_since_ms;
static bool ctest_rumbling;
static uint32_t ctest_strong, ctest_weak;
// The menu that opens over everything for a choice (presets, tile colour, background): which it is, and how far it's open.
static int popup_page = 6;
static float popup_e;
// How far the list in the picture menus is slid to the side while it settles after a folder is opened or left.
enum { POPUP_SLIDE = 150 };
static float popup_slide;

// The games tab and the apps tab list indices into games[]; the featured game, the one played last, is first.
static uint32_t game_list[MAX_GAMES];
static uint32_t game_list_count;
static uint32_t app_list[MAX_GAMES];
// Every app, the installers last: what the All apps folder lists. The apps tab shows only the first MAIN_TILES of them.
static uint32_t all_apps[MAX_GAMES];
static uint32_t all_apps_count;
static uint32_t app_list_count;


// Set when the lists change, so the layouts of the games tab and the apps tab are worked out again.
static bool layout_ok[2];

// Every game, the one played last first: what the library lists. The games tab shows only the first MAIN_TILES of them.
static uint32_t all_list[MAX_GAMES];
static uint32_t all_count;
// The ones hidden from the grid are not in those lists: they are behind the Hidden tile at the end of each library.
static uint32_t hidden_games[MAX_GAMES], hidden_apps[MAX_GAMES];
static uint32_t hidden_games_count, hidden_apps_count;
enum { MAIN_TILES = 8 };

// ---- what the user has chosen for tiles: hidden from the main grids (still in All games and All apps), or moved from the
// games to the apps or back. Each is a set of tiles kept in a file of the dashboard's, a number to a line.
enum { KEYS_MAX = 2 * MAX_GAMES };
typedef struct {
	const char *path;
	uint32_t keys[KEYS_MAX];
	int count;
	bool loaded;
} KeySet;
static KeySet hidden_set = { .path = "game:/hidden.txt" };
static KeySet moved_set = { .path = "game:/moved.txt" };

// What a tile is known by from one start to the next: the title's ID; for a folder game, which may share one or have
// none, its path's sum; for the dashboard's own tiles, numbers of their own.
static uint32_t tile_key(uint32_t i)
{
	if (i == INSTALLER_TILE)
		return INSTALLER_RECENT_ID;
	if (i == FILES_TILE)
		return FILES_RECENT_ID;
	if (i == TORRENT_TILE)
		return TORRENT_RECENT_ID;
	if (i == MEDIA_TILE)
		return MEDIA_RECENT_ID;
	if (!games[i].folder && games[i].title_id)
		return games[i].title_id;
	uint32_t sum = 2166136261u;
	for (const char *p = games[i].folder ? games[i].path : games[i].file; *p; p++)
		sum = (sum ^ (uint8_t)*p) * 16777619u;
	return sum;
}

static void keys_load(KeySet *set)
{
	if (set->loaded)
		return;
	set->loaded = true;
	const int fd = open(set->path, O_RDONLY);
	if (fd < 0)
		return;
	static char text[KEYS_MAX * 10 + 1];
	const ssize_t got = read(fd, text, sizeof text - 1);
	close(fd);
	if (got <= 0)
		return;
	text[got] = 0;
	for (char *p = text; *p && set->count < KEYS_MAX;) {
		char *end = p;
		const uint32_t key = (uint32_t)strtoul(p, &end, 16);
		if (end == p)
			break;
		set->keys[set->count++] = key;
		p = end;
		while (*p == '\r' || *p == '\n')
			p++;
	}
}

static bool keys_have(KeySet *set, uint32_t i)
{
	keys_load(set);
	const uint32_t key = tile_key(i);
	for (int k = 0; k < set->count; k++)
		if (set->keys[k] == key)
			return true;
	return false;
}

static void keys_toggle(KeySet *set, uint32_t i)
{
	keys_load(set);
	const uint32_t key = tile_key(i);
	int at = 0;
	while (at < set->count && set->keys[at] != key)
		at++;
	if (at < set->count)
		set->keys[at] = set->keys[--set->count];
	else if (set->count < KEYS_MAX)
		set->keys[set->count++] = key;
	const int fd = open(set->path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return;
	for (int k = 0; k < set->count; k++) {
		char line[12];
		const int n = snprintf(line, sizeof line, "%08X\n", (unsigned)set->keys[k]);
		(void)write(fd, line, (size_t)n);
	}
	close(fd);
}

static bool is_hidden(uint32_t i)
{
	return keys_have(&hidden_set, i);
}

// Whether an installed game or program is on the apps page: XeXMenu to begin with and the rest not, unless moved.
static bool is_app(uint32_t i)
{
	return (games[i].title_id == XEXMENU_ID) != keys_have(&moved_set, i);
}

// Whether a game is a disc after the first of one the lists show already: of the packages of a game of several discs, the lowest
// disc is the one that has a tile.
static bool is_extra_disc(uint32_t i)
{
	if (games[i].discs < 2 || games[i].folder)
		return false;
	for (uint32_t j = 0; j < game_count; j++) {
		if (j != i && !games[j].folder && games[j].title_id == games[i].title_id && games[j].discs > 1 &&
			(games[j].disc < games[i].disc || (games[j].disc == games[i].disc && j < i)))
			return true;
	}
	return false;
}

// Games installed since the last time the lists were built go to the head of the played list, so they show on the games tab
// at once instead of after the ones played. game:\\seen.txt keeps the title IDs listed before; with no such file (the first
// time) everything is taken as known.
static void note_new_games(void)
{
	char text[MAX_GAMES * 9 + 16];
	uint32_t seen[MAX_GAMES];
	uint32_t fresh[RECENT_MAX];
	unsigned seen_count = 0, fresh_count = 0;
	bool had = false;
	const int fd = open("game:/seen.txt", O_RDONLY);
	if (fd >= 0) {
		const ssize_t got = read(fd, text, sizeof text - 1);
		close(fd);
		if (got > 0) {
			had = true;
			text[got] = 0;
			const char *at = text;
			while (*at && seen_count < MAX_GAMES) {
				char *end;
				const unsigned long id = strtoul(at, &end, 16);
				if (end == at) {
					at++;
					continue;
				}
				seen[seen_count++] = (uint32_t)id;
				at = end;
			}
		}
	}
	size_t length = 0;
	for (uint32_t i = 0; i < game_count; i++) {
		if (games[i].title_id == 0 || is_app(i) || is_extra_disc(i))
			continue;
		bool known = false;
		for (unsigned s = 0; s < seen_count && !known; s++)
			known = seen[s] == games[i].title_id;
		for (unsigned s = 0; s < fresh_count && !known; s++)
			known = fresh[s] == games[i].title_id;
		if (!known && had && fresh_count < RECENT_MAX)
			fresh[fresh_count++] = games[i].title_id;
		else if (!known && had)
			continue;
		length += (size_t)snprintf(text + length, sizeof text - length, "%08X\n", (unsigned)games[i].title_id);
	}
	if (!fresh_count && had)
		return;
	const int out = open("game:/seen.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (out >= 0) {
		(void)write(out, text, length);
		close(out);
	}
	// The last of them first, so the first ends up at the head.
	for (unsigned f = fresh_count; f > 0; f--)
		save_last_played(fresh[f - 1]);
}

static void build_lists(void)
{
	note_new_games();
	uint32_t recent[RECENT_MAX];
	const int recent_count = read_recent(recent, RECENT_MAX);
	bool taken[MAX_GAMES] = { false };
	all_count = 0;
	game_list_count = 0;
	app_list_count = 0;
	all_apps_count = 0;
	for (uint32_t i = 0; i < game_count; i++) {
		if (is_extra_disc(i)) {
			taken[i] = true;
		} else if (is_app(i)) {
			all_apps[all_apps_count++] = i;
			taken[i] = true;
		}
	}
	// The games played go first, the latest first; the ones never played after them, in their order.
	for (int r = 0; r < recent_count; r++) {
		for (uint32_t i = 0; i < game_count; i++) {
			if (!taken[i] && games[i].title_id == recent[r]) {
				all_list[all_count++] = i;
				taken[i] = true;
				break;
			}
		}
	}
	for (uint32_t i = 0; i < game_count; i++)
		if (!taken[i])
			all_list[all_count++] = i;
	all_apps[all_apps_count++] = INSTALLER_TILE;
	all_apps[all_apps_count++] = FILES_TILE;
	all_apps[all_apps_count++] = TORRENT_TILE;
	all_apps[all_apps_count++] = MEDIA_TILE;
	// The apps used last go first, as the games do: the ones never used after them, in their order.
	for (uint32_t a = 1; a < all_apps_count; a++) {
		const uint32_t key = all_apps[a];
		int key_rank = RECENT_MAX;
		const uint32_t key_id = key == INSTALLER_TILE ? INSTALLER_RECENT_ID : key == FILES_TILE ? FILES_RECENT_ID :
			key == TORRENT_TILE ? TORRENT_RECENT_ID : key == MEDIA_TILE ? MEDIA_RECENT_ID : games[key].title_id;
		for (int r = 0; r < recent_count; r++)
			if (recent[r] == key_id) {
				key_rank = r;
				break;
			}
		uint32_t b = a;
		while (b > 0) {
			const uint32_t other = all_apps[b - 1];
			const uint32_t other_id = other == INSTALLER_TILE ? INSTALLER_RECENT_ID : other == FILES_TILE ? FILES_RECENT_ID :
				other == TORRENT_TILE ? TORRENT_RECENT_ID : other == MEDIA_TILE ? MEDIA_RECENT_ID : games[other].title_id;
			int other_rank = RECENT_MAX;
			for (int r = 0; r < recent_count; r++)
				if (recent[r] == other_id) {
					other_rank = r;
					break;
				}
			if (other_rank <= key_rank)
				break;
			all_apps[b] = other;
			b--;
		}
		all_apps[b] = key;
	}
	// What is hidden leaves the libraries' lists for the hidden ones.
	hidden_apps_count = 0;
	hidden_games_count = 0;
	{
		uint32_t kept = 0;
		for (uint32_t i = 0; i < all_apps_count; i++) {
			if (is_hidden(all_apps[i]))
				hidden_apps[hidden_apps_count++] = all_apps[i];
			else
				all_apps[kept++] = all_apps[i];
		}
		all_apps_count = kept;
		kept = 0;
		for (uint32_t i = 0; i < all_count; i++) {
			if (is_hidden(all_list[i]))
				hidden_games[hidden_games_count++] = all_list[i];
			else
				all_list[kept++] = all_list[i];
		}
		all_count = kept;
	}
	for (uint32_t i = 0; i < all_apps_count && app_list_count < MAIN_TILES; i++)
		if (!is_hidden(all_apps[i]))
			app_list[app_list_count++] = all_apps[i];
	for (uint32_t j = app_list_count; j > 1; j--)
		app_list[j] = app_list[j - 1];
	// Second, or first when every app is hidden.
	app_list[app_list_count ? 1 : 0] = ALL_APPS_TILE;
	app_list_count++;
	snprintf(games[ALL_APPS_TILE].name, sizeof games[ALL_APPS_TILE].name, "All apps");
	
	snprintf(games[INSTALLER_TILE].name, sizeof games[INSTALLER_TILE].name, "Autoinstaller");
	snprintf(games[FILES_TILE].name, sizeof games[FILES_TILE].name, "File explorer");
	snprintf(games[TORRENT_TILE].name, sizeof games[TORRENT_TILE].name, "Torrents");
	snprintf(games[MEDIA_TILE].name, sizeof games[MEDIA_TILE].name, "Videos");
	snprintf(games[MINIGAMES_TILE].name, sizeof games[MINIGAMES_TILE].name, "Minigames");
	// The games tab has room for a few; the All games tile, beside the featured one in the list, opens the rest.
	for (uint32_t i = 0; i < all_count && game_list_count < MAIN_TILES; i++)
		if (!is_hidden(all_list[i]))
			game_list[game_list_count++] = all_list[i];
	if (all_count || hidden_games_count) {
		for (uint32_t j = game_list_count; j > 1; j--)
			game_list[j] = game_list[j - 1];
		game_list[game_list_count ? 1 : 0] = ALL_TILE;
		game_list_count++;
	}
	layout_ok[0] = layout_ok[1] = false;
	snprintf(games[ALL_TILE].name, sizeof games[ALL_TILE].name, "All games");
}
// ---- the games tab's layout: every tile on the screen at once, in sizes that differ
//
// The tiles sit on a grid of cells the shape of a cover; a tile is 1, 2 or 3 cells on a side. The grid is the biggest that
// has room for them all in the space between the titles and the footer, the sizes are picked at random (the same ones each
// start, since the random numbers come from the games' own IDs), grown until the cells are used up, and packed from the top
// left; the All games tile has the bottom right corner to itself.

#define IS_ALL_TILE(t) ((t) == ALL_TILE || (t) == ALL_APPS_TILE)

typedef struct {
	int32_t x, y, w, h;
} TileRect;
static TileRect layout_rects[2][MAX_GAMES];
// Where each tab's grid starts and how tall it came out.
static int32_t layout_top[2], layout_height[2];

// SHAPE_GAP is the gap the grid's rows and columns are chosen with. With a smaller one the cells come out a little taller,
// and a grid that just fitted would be passed over for a single row.
enum { LAYOUT_MAX_ROWS = 12, LAYOUT_MAX_COLS = 48, LAYOUT_MAX_K = 3, SHAPE_GAP = 14 };

// Packs tiles of sizes[] (cells on a side) into a grid of rows by cols, the All games tile, all_w cells wide and one tall,
// at the bottom right; false if they don't all go in. cell_c and cell_r say where each one's top-left cell is.
static bool layout_taken[LAYOUT_MAX_ROWS][LAYOUT_MAX_COLS];

static bool layout_pack(const uint32_t *list, const int *sizes, int n, int rows, int cols, int all_w, int *cell_c, int *cell_r)
{
	bool (*const taken)[LAYOUT_MAX_COLS] = layout_taken;
	memset(layout_taken, 0, sizeof layout_taken);
	int order[MAX_GAMES];
	int count = 0;
	for (int i = 0; i < n; i++) {
		if (IS_ALL_TILE(list[i])) {
			// A wide tile, one cell tall, in the corner.
			if (all_w > cols)
				return false;
			for (int c = cols - all_w; c < cols; c++)
				taken[rows - 1][c] = true;
			cell_c[i] = cols - all_w;
			cell_r[i] = rows - 1;
		} else {
			order[count++] = i;
		}
	}
	// The biggest first, the others in their order.
	for (int a = 1; a < count; a++) {
		const int key = order[a];
		int b = a;
		while (b > 0 && sizes[order[b - 1]] < sizes[key]) {
			order[b] = order[b - 1];
			b--;
		}
		order[b] = key;
	}
	for (int a = 0; a < count; a++) {
		const int i = order[a], k = sizes[i];
		bool placed = false;
		for (int r = 0; r + k <= rows && !placed; r++) {
			for (int c = 0; c + k <= cols && !placed; c++) {
				bool free_spot = true;
				for (int dr = 0; dr < k && free_spot; dr++)
					for (int dc = 0; dc < k; dc++)
						if (taken[r + dr][c + dc]) {
							free_spot = false;
							break;
						}
				if (!free_spot)
					continue;
				for (int dr = 0; dr < k; dr++)
					for (int dc = 0; dc < k; dc++)
						taken[r + dr][c + dc] = true;
				cell_c[i] = c;
				cell_r[i] = r;
				placed = true;
			}
		}
		if (!placed)
			return false;
	}
	return true;
}

static void compute_layout(int set)
{
	// The apps' grid goes by the games': that one is worked out first.
	if (set == 1 && !layout_ok[0])
		compute_layout(0);
	// The space: across the margins; down from a little above where the tiles used to start to just above the footer.
	const int32_t area_x = MARGIN_X, area_w = (int32_t)screen_w - 2 * MARGIN_X;
	const int32_t top = TOP_Y - 12, max_h = (int32_t)screen_h - 74 - top;
	const uint32_t *const list = set ? app_list : game_list;
	const int n = set ? (int)app_list_count : (int)game_list_count;
	TileRect *const rects = layout_rects[set];
	layout_ok[set] = true;
	if (n <= 0)
		return;
	// The grid: cells with the shape of a cover (0.845 wide to tall) exactly across the space; for each number of rows, the
	// fewest columns that hold every tile and still leave the grid short enough. The biggest cells win.
	// The All games tile, two cells wide, is only in the games tab's list.
	bool has_all = false;
	for (int i = 0; i < n; i++)
		if (IS_ALL_TILE(list[i]))
			has_all = true;
	const int all_w = has_all ? 2 : 0, tiles_n = n - (has_all ? 1 : 0);
	int rows = 1, cols = 1;
	float cw = 0.0f, ch = 0.0f;
	// With six tiles or more the grid has three rows when it can, so that the tiles differ: a big one at the left, a middle one
	// and small ones around it, as the layout was drawn; with fewer, the biggest cells win.
	for (int pass = 0; pass < 2 && cw <= 0.0f; pass++)
	for (int r = 1; r <= LAYOUT_MAX_ROWS; r++) {
		if (pass == 0 && n >= 6 && r != 3)
			continue;
		const int need = tiles_n + all_w + (r > 1 ? 3 : 0);
		int c = (need + r - 1) / r;
		if (c < all_w || c < 1)
			c = all_w > 1 ? all_w : 1;
		for (; c <= LAYOUT_MAX_COLS; c++) {
			const float w = ((float)area_w - (float)(c - 1) * (float)SHAPE_GAP) / (float)c;
			const float total = (float)r * (w / 0.845f) + (float)(r - 1) * (float)SHAPE_GAP;
			if (total <= (float)max_h) {
				if (w > cw) {
					cw = w;
					ch = w / 0.845f;
					rows = r;
					cols = c;
				}
				break;
			}
		}
	}
	// The grid chosen, its cells as big as the gap between the tiles leaves room for, across and down.
	if (cw > 0.0f) {
		const float across = ((float)area_w - (float)(cols - 1) * (float)GAP) / (float)cols;
		const float down = ((float)max_h - (float)(rows - 1) * (float)GAP) / (float)rows * 0.845f;
		cw = across < down ? across : down;
		ch = cw / 0.845f;
	}
	if (cw <= 0.0f) {
		rows = LAYOUT_MAX_ROWS;
		cols = LAYOUT_MAX_COLS;
		cw = ((float)area_w - (float)(cols - 1) * (float)GAP) / (float)cols;
		ch = cw / 0.845f;
	}
	// With only a few tiles the cells don't grow past a good size, and the grid stops short of the right margin.
	if (cw > 300.0f) {
		cw = 300.0f;
		ch = cw / 0.845f;
	}
	// The apps' grid is no taller than the games': its tiles give up height, not width.
	if (set == 1 && layout_height[0] > 0 &&
		(float)rows * ch + (float)(rows - 1) * (float)GAP > (float)layout_height[0])
		ch = ((float)layout_height[0] - (float)(rows - 1) * (float)GAP) / (float)rows;
	// The grid in the middle of the height there is; the apps' starts where the games' does.
	const int32_t grid_h = (int32_t)((float)rows * ch + (float)(rows - 1) * (float)GAP + 0.5f);
	const int32_t area_y = set == 1 && layout_height[0] == grid_h ? layout_top[0] : top + (max_h - grid_h) / 2;
	layout_top[set] = area_y;
	layout_height[set] = grid_h;	int sizes[MAX_GAMES], cell_c[MAX_GAMES], cell_r[MAX_GAMES];
	for (int i = 0; i < n; i++)
		sizes[i] = 1;
	if (!layout_pack(list, sizes, n, rows, cols, all_w, cell_c, cell_r)) {
		// Can't happen for a grid with a cell per tile, but never leave the tiles unplaced.
		for (int i = 0; i < n; i++) {
			cell_c[i] = i % cols;
			cell_r[i] = (i / cols) % rows;
		}
	}
	int free_cells = rows * cols - tiles_n - all_w;
	const int max_k = rows < cols ? rows : cols;
	{
		// Both tabs go by recency: the game played last has the biggest tile, the next ones the middle size, and no tile is
		// bigger than the one before it.
		int prev_size = LAYOUT_MAX_K;
		for (int i = 0; i < n && free_cells > 0; i++) {
			if (IS_ALL_TILE(list[i]))
				continue;
			const int limit = i == 0 ? LAYOUT_MAX_K : (prev_size < 2 ? prev_size : 2);
			while (free_cells > 0) {
				const int k = sizes[i], next = k + 1, cost = next * next - k * k;
				if (next > limit || next > max_k || cost > free_cells)
					break;
				sizes[i] = next;
				int try_c[MAX_GAMES], try_r[MAX_GAMES];
				if (!layout_pack(list, sizes, n, rows, cols, all_w, try_c, try_r)) {
					sizes[i] = k;
					break;
				}
				memcpy(cell_c, try_c, sizeof(int) * (size_t)n);
				memcpy(cell_r, try_r, sizeof(int) * (size_t)n);
				free_cells -= cost;
			}
			prev_size = sizes[i];
		}
	}
	// The All games tile fills the free cells to the left of it in the bottom row, so there's no gap beside it.
	int all_cells = all_w;
	(void)layout_pack(list, sizes, n, rows, cols, all_w, cell_c, cell_r);
	while (cols - all_cells - 1 >= 0 && !layout_taken[rows - 1][cols - all_cells - 1])
		all_cells++;
	// The featured tile takes the biggest slot.
	// (Of the biggest, the one furthest left.)
	int biggest = 0;
	for (int i = 1; i < n; i++) {
		if (IS_ALL_TILE(list[i]))
			continue;
		if (sizes[i] > sizes[biggest] ||
			(sizes[i] == sizes[biggest] && (cell_c[i] < cell_c[biggest] || (cell_c[i] == cell_c[biggest] && cell_r[i] < cell_r[biggest]))))
			biggest = i;
	}
	if (biggest != 0) {
		const int ks = sizes[0], kc = cell_c[0], kr = cell_r[0];
		sizes[0] = sizes[biggest];
		cell_c[0] = cell_c[biggest];
		cell_r[0] = cell_r[biggest];
		sizes[biggest] = ks;
		cell_c[biggest] = kc;
		cell_r[biggest] = kr;
	}
	// Cells to pixels.
	const float pitch_x = cw + (float)GAP, pitch_y = ch + (float)GAP;
	// Against the left margin, with the biggest tile at the left of the top row.
	const int32_t left = area_x;
	for (int i = 0; i < n; i++) {
		const bool wide = IS_ALL_TILE(list[i]);
		const int k = wide ? 1 : sizes[i], kw = wide ? all_cells : k;
		if (wide)
			cell_c[i] = cols - all_cells;
		const int32_t x0 = left + (int32_t)((float)cell_c[i] * pitch_x + 0.5f);
		const int32_t x1 = left + (int32_t)((float)(cell_c[i] + kw) * pitch_x - (float)GAP + 0.5f);
		const int32_t y0 = area_y + (int32_t)((float)cell_r[i] * pitch_y + 0.5f);
		const int32_t y1 = area_y + (int32_t)((float)(cell_r[i] + k) * pitch_y - (float)GAP + 0.5f);
		rects[i].x = x0;
		rects[i].y = y0;
		rects[i].w = x1 - x0;
		rects[i].h = y1 - y0;
	}
}


static void tile_rect(int set, uint32_t pos, int32_t *x, int32_t *y, int32_t *w, int32_t *h)
{
	if (!layout_ok[set])
		compute_layout(set);
	const TileRect *const r = &layout_rects[set][pos < MAX_GAMES ? pos : 0];
	*x = r->x;
	*y = r->y;
	*w = r->w;
	*h = r->h;
}

static void pos_rect(uint32_t pos, int32_t *x, int32_t *y, int32_t *w, int32_t *h)
{
	tile_rect(0, pos, x, y, w, h);
}

// The tile to move to from sel in a direction (dx, dy is one of the four): the nearest one that lies that way, preferring
// those that share rows or columns with the chosen one; -1 if there is none. set is 0 for the games tab, 1 for the apps tab.
static int pos_toward(int set, uint32_t sel, int dx, int dy, uint32_t count)
{
	int32_t sx, sy, sw, sh;
	tile_rect(set, sel, &sx, &sy, &sw, &sh);
	const int32_t scx = sx + sw / 2, scy = sy + sh / 2;
	int best = -1;
	int32_t best_score = 0;
	for (uint32_t i = 0; i < count; i++) {
		if (i == sel)
			continue;
		int32_t x, y, w, h;
		tile_rect(set, i, &x, &y, &w, &h);
		const int32_t cx = x + w / 2, cy = y + h / 2;
		// How far the near edge of the other tile is past the far edge of this one: the tiles of one column (or row) of the
		// grid are then the same distance away, whatever their size.
		const int32_t along = dx > 0 ? x - (sx + sw) : dx < 0 ? sx - (x + w) : dy > 0 ? y - (sy + sh) : sy - (y + h);
		if (along < -8)
			continue;
		// Sharing a row (or column) with the chosen tile counts for a lot; of those, the one whose top (or left) edge lines
		// up best with the chosen tile's goes first, so the upper one is reached before the lower.
		const bool overlap = dx ? (y < sy + sh && sy < y + h) : (x < sx + sw && sx < x + w);
		int32_t across = overlap ? (dx ? y - sy : x - sx) : (dx ? cy - scy : cx - scx);
		across = across < 0 ? -across : across;
		const int32_t score = (along > 0 ? along : 0) + (overlap ? across / 4 : across * 3);
		if (best < 0 || score < best_score) {
			best = (int)i;
			best_score = score;
		}
	}
	return best;
}

// name cut to at most chars characters, with a tilde where it was cut.
static void fit_name(const char *name, size_t chars, char *out, size_t out_bytes)
{
	const size_t room = out_bytes - 2;
	if (chars > room)
		chars = room;
	if (strlen(name) <= chars) {
		snprintf(out, out_bytes, "%.*s", (int)chars, name);
		return;
	}
	snprintf(out, out_bytes, "%.*s~", (int)chars - 1, name);
}

// name cut so that it's at most max_px wide in the face, with "..." where it was cut.
static void fit_px(int font, const char *name, int32_t max_px, char *out, size_t out_bytes)
{
	snprintf(out, out_bytes, "%s", name);
	if (text_width(font, out) <= max_px)
		return;
	size_t length = strlen(out);
	while (length > 1) {
		// Back up a character, not a byte of one.
		length--;
		while (length > 1 && ((unsigned char)out[length] & 0xC0) == 0x80)
			length--;
		char cut[NAME_BYTES + 4];
		snprintf(cut, sizeof cut, "%.*s...", (int)length, name);
		if (text_width(font, cut) <= max_px || length == 1) {
			snprintf(out, out_bytes, "%s", cut);
			return;
		}
	}
}

// A tile's growth runs from 0 when it isn't selected to 1 when it is, along a Bezier curve, so it opens smoothly with
// no bounce. It grows by GROW pixels on each side, and a green glow grows around it.
enum { GROW = 8, TWEEN_FRAMES = 18 };

static float bezier_ease(float t, float x1, float y1, float x2, float y2);

// Seconds since the dashboard started drawing; the tiles come in one after another over the first moments.
static float intro_clock;
// The last tile is in at 1.15 s (intro_begin).
#define INTRO_OVER_S 1.3f

// Makes what's drawn next come in as tile number index: faded and lower at first, along the same curve as a tab's pan,
// each tile a little after the one before. Gives back what it changed, for intro_end.
static void intro_begin(uint32_t index, float *alpha, int32_t *dy)
{
	*alpha = g_alpha;
	*dy = g_dy;
	// Later tiles wait a little longer, but not past the eighth.
	const float wait = 0.05f * (float)(index > 8 ? 8 : index);
	const float p = bezier_ease((intro_clock - 0.10f - wait) / 0.65f, 0.1f, 0.9f, 0.2f, 1.0f);
	g_alpha *= p;
	g_dy += (int32_t)((1.0f - p) * 110.0f);
}

static void intro_end(float alpha, int32_t dy)
{
	g_alpha = alpha;
	g_dy = dy;
}

// A value that moves between 0 and 1 over TWEEN_FRAMES frames; if its target changes on the way it sets off again from
// where it is, so a quick run of moves stays smooth.
typedef struct {
	float value, from, to, clock;
} Tween;

static void tween_aim(Tween *tween, float target)
{
	if (tween->to != target) {
		tween->from = tween->value;
		tween->to = target;
		tween->clock = 0.0f;
	}
}

static void tween_step(Tween *tween)
{
	if (tween->clock >= 1.0f)
		return;
	tween->clock = tween->clock + 1.0f / TWEEN_FRAMES > 1.0f ? 1.0f : tween->clock + 1.0f / TWEEN_FRAMES;
	tween->value = tween->from + (tween->to - tween->from) * bezier_ease(tween->clock, 0.4f, 0.0f, 0.2f, 1.0f);
}

static Tween tile_tween[MAX_GAMES];

// Time for the glow's animation, in seconds, moved on each frame.
static float glow_clock;

// A green glow around a rectangle: a steady one that breathes, and a pulse that spreads outward and fades, again and
// again, so it looks as if it's growing. strength is the tile's growth, 0 to 1; radius how far the glow reaches.
static uint32_t mix_color(uint32_t a, uint32_t b, float t);

// The accent darkened, for fills that carry white text.
static uint32_t accent_dark(void)
{
	return mix_color(accent_color, 0xFF000000, bg_index == BG_XBOX ? 0.14f : 0.42f);
}

// A press of A makes the chosen row of the list in front flash, as the console's own Guide menus do: it lights up and fades back
// in a quarter of a second. Every list draws its chosen row's fill through sel_fill, with its own number. The list drawn last in a
// frame is the one in front (a menu over a page), and the next press of A flashes that one; whatever it opens, the row keeps
// its flash. Tiles aren't lists and don't take part.
enum { SEL_NONE, SEL_SETTINGS, SEL_FLYOUT, SEL_DETAILS, SEL_FILES, SEL_DRIVES, SEL_DOWNLOADS, SEL_PICK, SEL_FILE_WINDOW, SEL_MUSIC,
	SEL_VIDEOS, SEL_MEDIA_SETTINGS, SEL_INSTALL, SEL_PLAY };
enum { ROW_FLASH_MS = 240 };
static int sel_site_drawn, sel_site_front, row_flash_site;
static unsigned row_flash_at;

// Once a frame, before the input: what was drawn last frame is in front now; and when A went down, that list flashes.
static void row_flash_frame(bool pressed)
{
	sel_site_front = sel_site_drawn;
	sel_site_drawn = SEL_NONE;
	if (pressed && sel_site_front != SEL_NONE) {
		row_flash_site = sel_site_front;
		row_flash_at = scan_ms();
	}
}

static uint32_t sel_fill(int site, uint32_t color)
{
	sel_site_drawn = site;
	if (site != row_flash_site)
		return color;
	const unsigned age = scan_ms() - row_flash_at;
	if (age >= ROW_FLASH_MS)
		return color;
	const float left = 1.0f - (float)age / (float)ROW_FLASH_MS;
	return mix_color(color, 0xFFFFFFFF, 0.55f * left * left);
}

// Two small textures, white and black with an alpha that varies: a shine from the top left corner, and a shade towards the
// bottom right. They're stretched over a tile, so the glow is as wide as the tile is.
static XsdkTexture shine_texture, shade_texture;
static bool glass_ready, glass_failed;

static void make_glass(void)
{
	enum { N = 64 };
	static uint32_t pixels[2][N][N];
	for (int y = 0; y < N; y++) {
		for (int x = 0; x < N; x++) {
			// u from the left edge and v from the top, each 0 to 1.
			const float u = (float)x / (float)(N - 1), v = (float)y / (float)(N - 1);
			const float d = sqrtf(u * u + v * v);
			// Both fall to nothing by the texture's own edge: a wide or tall tile draws only a part of the texture, and a
			// glow still there at that part's edge showed as a line.
			float shine = 1.0f - d;
			shine = shine < 0.0f ? 0.0f : shine;
			shine = shine * shine;
			// The same from the opposite corner, for the shade.
			const float du = (float)(N - 1 - x) / (float)(N - 1), dv = (float)(N - 1 - y) / (float)(N - 1);
			float shade = 1.0f - sqrtf(du * du + dv * dv);
			shade = shade < 0.0f ? 0.0f : shade;
			pixels[0][y][x] = (uint32_t)(shine * 0.42f * 255.0f) << 24 | 0x00FFFFFF;
			pixels[1][y][x] = (uint32_t)(shade * 0.24f * 255.0f) << 24;
		}
	}
	XsdkTexture *const textures[2] = { &shine_texture, &shade_texture };
	for (int i = 0; i < 2; i++) {
		if (!NT_SUCCESS(xsdk_texture_create(textures[i], XSDK_FORMAT_A8R8G8B8, N, N, 1, true))) {
			glass_failed = true;
			return;
		}
		xsdk_texture_upload(textures[i], 0, pixels[i], N * sizeof(uint32_t));
		xsdk_gpu_invalidate(textures[i]->address, textures[i]->size_bytes);
	}
	glass_ready = true;
}

// The ring that fills round a button's icon while it is held: every step of it, drawn once into one texture, in the accent
// colour (and again if that is changed).
enum { RING_CELL = 64, RING_COLS = 8, RING_SIDE = RING_CELL * RING_COLS, RING_STEPS = RING_COLS * RING_COLS - 1, RING_DRAWN = 48 };
static XsdkTexture ring_texture;
static uint32_t ring_color;
static bool ring_ready, ring_failed;

static float unit(float v)
{
	return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
}

static void make_ring(void)
{
	uint32_t *const pixels = calloc((size_t)RING_SIDE * RING_SIDE, sizeof(uint32_t));
	if (!pixels || (!ring_ready && !NT_SUCCESS(xsdk_texture_create(&ring_texture, XSDK_FORMAT_A8R8G8B8, RING_SIDE, RING_SIDE, 1, true)))) {
		free(pixels);
		ring_failed = true;
		return;
	}
	// Texels for one pixel on the screen. A button's face is 30 pixels across: the ring starts just inside its edge, so
	// that nothing shows between them.
	const float texel = (float)(RING_CELL - 1) / (float)RING_DRAWN;
	const float turn = 6.2831853f, inner = 14.5f * texel, outer = 19.0f * texel;
	// The icons are drawn half a pixel up and to the left of where they're asked for (font.c), a texture's quad isn't: the
	// ring is drawn that much off the middle of its cell, to be round the icon's middle.
	const float middle = RING_CELL / 2.0f - 0.5f * texel;
	for (int y = 0; y < RING_CELL; y++) {
		for (int x = 0; x < RING_CELL; x++) {
			const float dx = (float)x + 0.5f - middle, dy = (float)y + 0.5f - middle;
			const float r = sqrtf(dx * dx + dy * dy);
			// How much of the pixel the ring covers, smooth at both edges.
			const float cover = unit(r - inner + 0.5f) * unit(outer - r + 0.5f);
			if (cover <= 0.0f)
				continue;
			// The angle from the top, clockwise.
			float angle = atan2f(dx, -dy);
			if (angle < 0.0f)
				angle += turn;
			for (int step = 0; step <= RING_STEPS; step++) {
				const float end = turn * (float)step / (float)RING_STEPS;
				const float filled = step == RING_STEPS ? 1.0f : unit((end - angle) * r + 0.5f) * unit(angle * r + 0.5f);
				// The part still to fill shows faintly.
				const uint32_t alpha = (uint32_t)(cover * (0.25f + 0.75f * filled) * 255.0f);
				pixels[(step / RING_COLS * RING_CELL + y) * RING_SIDE + step % RING_COLS * RING_CELL + x] =
					alpha << 24 | (accent_color & 0x00FFFFFF);
			}
		}
	}
	xsdk_texture_upload(&ring_texture, 0, pixels, RING_SIDE * sizeof(uint32_t));
	xsdk_gpu_invalidate(ring_texture.address, ring_texture.size_bytes);
	free(pixels);
	ring_color = accent_color;
	ring_ready = true;
}

// The ring centred on (cx, cy), filled as far as progress says (0 to 1).
static void draw_hold_ring(int32_t cx, int32_t cy, float progress)
{
	if ((!ring_ready || ring_color != accent_color) && !ring_failed)
		make_ring();
	if (!ring_ready)
		return;
	const int step = (int)(unit(progress) * (float)RING_STEPS + 0.5f);
	const float u = (float)(step % RING_COLS * RING_CELL), v = (float)(step / RING_COLS * RING_CELL);
	draw_quad(&ring_texture, cx - RING_DRAWN / 2, cy - RING_DRAWN / 2, RING_DRAWN, RING_DRAWN, (u + 0.5f) / RING_SIDE,
		(v + 0.5f) / RING_SIDE, (u + RING_CELL - 0.5f) / RING_SIDE, (v + RING_CELL - 0.5f) / RING_SIDE, g_alpha);
}

static void draw_glass(int32_t x, int32_t y, int32_t w, int32_t h)
{
	if (!glass_ready && !glass_failed)
		make_glass();
	if (!glass_ready)
		return;
	// The glow is a square whose side is one and a half times the tile's shorter side, whatever the tile's shape, so a wide tile
	// isn't stretched into a long streak: the part of it that falls inside the tile is drawn.
	const int32_t shorter = w < h ? w : h;
	const int32_t side = shorter * 3 / 2 > 0 ? shorter * 3 / 2 : 1;
	const int32_t qw = w < side ? w : side, qh = h < side ? h : side;
	const float fu = (float)qw / (float)side, fv = (float)qh / (float)side;
	draw_quad(&shade_texture, x + w - qw, y + h - qh, qw, qh, 1.0f - fu, 1.0f - fv, 1.0f, 1.0f, g_alpha);
	draw_quad(&shine_texture, x, y, qw, qh, 0.0f, 0.0f, fu, fv, g_alpha);
}
// A tile that is a fill with an icon in its middle, a little above it, and a name at its bottom left: the settings tiles
// and the All games tile. base_w is the tile's width when it isn't grown, so the icon grows with it.
static void draw_icon_tile(int icon, const char *label, int32_t x, int32_t y, int32_t w, int32_t h, int32_t base_w,
	uint32_t fill, bool glass)
{
	// Glass: the fill gets a little shade towards the bottom right and a white
	// shine that spreads from the top left corner.
	rect(x, y, w, h, fill);
	if (glass)
		draw_glass(x, y, w, h);
	// A tile grows by the same proportion across and down, so the icon and the name grow by that too.
	const float scale = (float)w / (float)base_w;
	const int32_t isz = (int32_t)(64.0f * scale + 0.5f);
	icon_draw(icon, x + (w - isz) / 2, y + (h - isz) / 2 - (int32_t)(16.0f * scale + 0.5f), isz, isz, 0xFFFFFFFF);
	txt_scaled(x + 16, y + h - 16, FONT_MEDIUM, 0.8f * scale, 0xFFFFFFFF, label);
}

// A selected tile's outline, just outside its edge, fading in with its growth.
static void draw_outline(int32_t x, int32_t y, int32_t w, int32_t h, float grow, uint32_t color)
{
	if (grow <= 0.05f)
		return;
	enum { THICK = 3 };
	const uint32_t line = (uint32_t)((grow > 1.0f ? 1.0f : grow) * 255.0f) << 24 | (color & 0x00FFFFFF);
	rect(x - THICK, y - THICK, w + 2 * THICK, THICK, line);
	rect(x - THICK, y + h, w + 2 * THICK, THICK, line);
	rect(x - THICK, y, THICK, h, line);
	rect(x + w, y, THICK, h, line);
}

// A tile that is clicked dips: it shrinks and springs back over a few frames, and what it opens waits until it is on its
// way back. press_frame counts those frames (-1 when none is dipping), press_wait those left before it opens.
enum { PRESS_FRAMES = 16, PRESS_OPENS = 5, PRESS_DEPTH = 18 };
static int press_frame = -1, press_wait, press_tile = -1, press_setting = -1;

// How many pixels smaller, on each side, the dipping tile is now (0 or less).
static int32_t press_offset(void)
{
	if (press_frame < 0)
		return 0;
	return -(int32_t)(sinf(3.14159265f * (float)press_frame / (float)PRESS_FRAMES) * (float)PRESS_DEPTH + 0.5f);
}

// A tile: the cover, or a dark panel with the name where there's none yet. grow is its spring's value: the tile is
// bigger by that much, with a thin border and a name bar that come with it.
static void draw_tile(uint32_t game, int32_t x, int32_t y, int32_t w, int32_t h, float grow, bool selected, bool featured)
{
	const int32_t pad = (int32_t)(grow * GROW + (grow >= 0.0f ? 0.5f : -0.5f)) + ((int)game == press_tile ? press_offset() : 0);
	// Wider by 2 * pad and taller by the same proportion, so the tile keeps its shape as it grows.
	const int32_t pad_y = (int32_t)((float)pad * (float)h / (float)w + (pad >= 0 ? 0.5f : -0.5f));
	const int32_t base_w = w;
	x -= pad;
	y -= pad_y;
	w += 2 * pad;
	h += 2 * pad_y;
	if (x + w + 8 < 0 || x - 8 > (int32_t)screen_w)
		return;
	if (game == ALL_TILE || game == ALL_APPS_TILE) {
		// The All games tile: the accent with an icon and its name, no cover.
		draw_icon_tile(game == ALL_APPS_TILE ? ICON_GRID : ICON_ALBUMS, game == ALL_APPS_TILE ? "All apps" : "All games", x, y, w, h, base_w, mix_color(accent_dark(), accent_color, 0.25f), true);
		draw_outline(x, y, w, h, grow, 0xFFFFFFFF);
		return;
	}
	if (game == HIDDEN_TILE) {
		draw_icon_tile(ICON_HIDE, games[HIDDEN_TILE].name, x, y, w, h, base_w, mix_color(accent_dark(), accent_color, 0.25f), true);
		draw_outline(x, y, w, h, grow, 0xFFFFFFFF);
		return;
	}
	if (game == FILES_TILE || game == TORRENT_TILE || game == MEDIA_TILE) {
		draw_icon_tile(game == FILES_TILE ? ICON_FOLDER : game == MEDIA_TILE ? ICON_PLAY : ICON_MAGNET,
			game == FILES_TILE ? "File explorer" : game == MEDIA_TILE ? "Videos" : "Torrents", x, y, w, h,
			base_w, mix_color(accent_dark(), accent_color, 0.25f), true);
		draw_outline(x, y, w, h, grow, 0xFFFFFFFF);
		return;
	}
	if (game == MINIGAMES_TILE || game == INSTALLER_TILE || games[game].title_id == XEXMENU_ID) {
		// Apps with a tile of their own, not a cover: the accent, an icon and the name.
		const bool installer = game == INSTALLER_TILE;
		draw_icon_tile(game == MINIGAMES_TILE ? ICON_CONTROLLER : installer ? ICON_INSTALL : ICON_XMARK,
			game == MINIGAMES_TILE ? "Minigames" : installer ? "Autoinstaller" : "XeXMenu", x, y, w, h, base_w,
			mix_color(accent_dark(), accent_color, 0.25f), true);
		draw_outline(x, y, w, h, grow, 0xFFFFFFFF);
		return;
	}
	(void)selected;
	char name[NAME_BYTES];
	cover_seen[game] = cover_frame;
	if (cover_state[game] == 1) {
		// A cover fading in shows the panel through it.
		if (cover_fade[game] < 1.0f)
			rect(x, y, w, h, COLOR_PANEL);
		if (featured && big_ready && (int)game == big_game)
			draw_big_cover(x, y, w, h, cover_fade[game] * g_alpha);
		else
			draw_cover(game, x, y, w, h, cover_fade[game] * g_alpha);
	} else {
		rect(x, y, w, h, COLOR_PANEL);
		fit_px(FONT_SMALL, games[game].name, w - 24, name, sizeof name);
		txt(x + 12, y + h / 2 - 10, 1, COLOR_TEXT, name);
	}
	draw_outline(x, y, w, h, grow, accent_color);
}

static const char *const setting_labels[SETTING_ROWS] = { "Controller", "Connections", "Sound", "Customization", "Library",
	"Dashboard" };

// ARGB colours a and b, b by t (0 to 1).
static uint32_t mix_color(uint32_t a, uint32_t b, float t)
{
	t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
	uint32_t out = 0;
	for (int shift = 0; shift < 32; shift += 8) {
		const float from = (float)(a >> shift & 0xFF), to = (float)(b >> shift & 0xFF);
		out |= (uint32_t)(from + (to - from) * t) << shift;
	}
	return out;
}

// Text with {A}, {B}, {X} and {Y} in it stands for the buttons' own icons (the PlayStation symbols with that style on).
static int token_icon(const char *c)
{
	if (c[0] != '{' || c[2] != '}')
		return -1;
	switch (c[1]) {
	case 'A':
		return ICON_A;
	case 'B':
		return ICON_B;
	case 'X':
		return ICON_X;
	case 'Y':
		return ICON_Y;
	default:
		return -1;
	}
}

// The size the lines of text drawn with draw_line and draw_wrapped are, as a part of their face's; the settings' pages draw
// theirs a little smaller.
static float text_zoom = 1.0f;
// What a scrolling text is shown at: the size of its words (1 for the usual), set while a flyout's row draws.
static float scroll_zoom = 1.0f;

static int32_t token_size(int font)
{
	return (int32_t)((float)(font == FONT_MEDIUM ? 26 : 19) * text_zoom + 0.5f);
}

static int32_t zoomed_width(int font, const char *text)
{
	return text_zoom == 1.0f ? text_width(font, text) : font_width_scaled(font, text_zoom, text);
}

static int32_t line_width(int font, const char *text)
{
	int32_t w = 0;
	char seg[256];
	size_t n = 0;
	for (const char *c = text;; c++) {
		const bool token = token_icon(c) >= 0;
		if (token || !*c) {
			seg[n] = 0;
			if (n)
				w += zoomed_width(font, seg);
			n = 0;
			if (!*c)
				break;
			w += token_size(font) + 4;
			c += 2;
			continue;
		}
		if (n + 1 < sizeof seg)
			seg[n++] = *c;
	}
	return w;
}

static void draw_line(int32_t x, int32_t y, int scale, uint32_t color, const char *text)
{
	const int font = scale == 2 ? FONT_MEDIUM : FONT_SMALL;
	char seg[256];
	size_t n = 0;
	for (const char *c = text;; c++) {
		const int icon = token_icon(c);
		if (icon >= 0 || !*c) {
			seg[n] = 0;
			if (n) {
				if (text_zoom == 1.0f)
					txt(x, y, (uint32_t)scale, color, seg);
				else
					// On the same top, the baseline at four fifths of the smaller line box.
					txt_scaled(x, y + (int32_t)(0.8f * (font == FONT_MEDIUM ? 40.0f : 20.0f) * text_zoom + 0.5f), font, text_zoom,
						color, seg);
				x += zoomed_width(font, seg);
			}
			n = 0;
			if (!*c)
				break;
			const int32_t size = token_size(font);
			icon_draw(button_icon(icon), x + 2, y + (scale == 2 ? 3 : 1), size, size, 0xFFFFFFFF);
			x += size + 4;
			c += 2;
			continue;
		}
		if (n + 1 < sizeof seg)
			seg[n++] = *c;
	}
}

// Draws text wrapped to max_w pixels, a line_h apart, from (x, y); returns the y below the last line.
static int32_t draw_wrapped(int32_t x, int32_t y, int32_t max_w, int scale, uint32_t color, const char *text, int32_t line_h)
{
	const int font = scale == 2 ? FONT_MEDIUM : FONT_SMALL;
	char line[256] = "", trial[512], word[64];
	const char *p = text;
	while (*p) {
		const char *e = p;
		while (*e && *e != ' ')
			e++;
		size_t length = (size_t)(e - p);
		if (length >= sizeof word)
			length = sizeof word - 1;
		memcpy(word, p, length);
		word[length] = 0;
		snprintf(trial, sizeof trial, "%s%s%s", line, line[0] ? " " : "", word);
		if (line[0] && line_width(font, trial) > max_w) {
			draw_line(x, y, scale, color, line);
			y += line_h;
			snprintf(line, sizeof line, "%.250s", word);
		} else {
			snprintf(line, sizeof line, "%.250s", trial);
		}
		p = *e ? e + 1 : e;
	}
	if (line[0]) {
		draw_line(x, y, scale, color, line);
		y += line_h;
	}
	return y;
}

// Each settings page keeps its own scroll, so that two pages can be drawn while one changes to the other.
// The torrents' settings are a page of this kind too (apps_ui.h).
enum { BUTTONS_PAGE = 24, VOLUME_PAGE = 25, HIDE_PAGE = 26, PAD_PAGE = 27, TORRENT_PAGE = 28, LIGHT_COLOUR_PAGE = 29, LIGHT_LEVEL_PAGE = 30, WARN_PAGE = 31, SPEAKER_PAGE = 32,
	PAGES = 33 };
// What would end an install in progress, and so is asked about first.
enum { GUARD_NONE, GUARD_LAUNCH, GUARD_XEX, GUARD_REBOOT, GUARD_POWEROFF, GUARD_RESTART, GUARD_STOCK, GUARD_ESCAPE, GUARD_DELETE };
// What the warning is about; what was agreed to and waits for the install to stop; and the menu the warning came over.
static int guard_asked, guard_waiting, guard_back = -1;
static uint32_t guard_back_sel, guard_game;
static char guard_path[600];
static float scroll_rows_of[PAGES], scroll_target_of[PAGES];
static float settings_sub_e;
// Between Connections and its Bluetooth page, or the controllers' page and a controller's own: 26 frames along the curve a
// settings page opens with. 0 is the page above, 1 the one over it. (Defined with the slides, below.)
static void settings_sub_step(void);

// Which of the settings' tabs a page belongs to, for the titles: a tile's own page, and the menus and pages over it.
static int settings_tab_for(int page)
{
	if ((page == 0 && pad_sub) || page == LIGHT_COLOUR_PAGE || page == LIGHT_LEVEL_PAGE || page == SPEAKER_PAGE || page == BUTTONS_PAGE || page == 21)
		return 0;
	if (page == WARN_PAGE)
		return guard_back == 4 || guard_back == 5 ? guard_back : 4;
	if (page == VOLUME_PAGE)
		return 2;
	if (page == 19 || page == 23)
		return 5;
	if (page == 17 || page == 18 || page == 20 || (page == 1 && bt_sub))
		return 1;
	return page >= 9 ? 4 : page >= 6 ? 3 : page;
}
static void draw_settings_page_for(int page, uint32_t forced_sel);
static void settings_scroll_reset(void);

// The settings: a grid of tiles in the accent, centred, each with an icon in its middle and its name; the chosen one grows.
// When one is opened the grid goes down, fading, as that tile's page, the list and the panel beside it, comes down into
// its place, both along a Bezier curve.
static void draw_settings(const float *row_grow)
{
	enum { COLS = 3, TW = 290, TH = 200, TG = 8, ICON_BIG = 64 };
	static const int tile_icons[SETTING_ROWS] = { ICON_CONTROLLER, ICON_SERVER, ICON_SPEAKER, ICON_PALETTE, ICON_ALBUMS,
		ICON_HOME };
	const float e = settings_open_e;
	const float keep_alpha = g_alpha;
	const int32_t keep_dy = g_dy, keep_dx = g_dx;
	if (e < 1.0f) {
		// The grid goes up, fading, as the page comes up from below: as the file explorer's screen comes in.
		g_alpha = keep_alpha * (1.0f - (e * 1.5f > 1.0f ? 1.0f : e * 1.5f));
		g_dy = keep_dy - (int32_t)(e * (float)SETTINGS_SHIFT);
		const int32_t x0 = ((int32_t)screen_w - (COLS * TW + (COLS - 1) * TG)) / 2;
		const int32_t y0 = (110 + 640 - (2 * TH + TG)) / 2;
		// The chosen tile is drawn last, over its neighbours as it grows.
		for (int pass = 0; pass < 2; pass++) {
			for (uint32_t i = 0; i < SETTING_ROWS; i++) {
				const float g = row_grow[i] > 1.0f ? 1.0f : row_grow[i] < 0.0f ? 0.0f : row_grow[i];
				if ((g >= 0.5f) != (pass == 1))
					continue;
				const int32_t pad = (int32_t)(g * GROW + 0.5f) + ((int)i == press_setting ? press_offset() : 0);
				const int32_t pad_y = (int32_t)((float)pad * (float)TH / (float)TW + (pad >= 0 ? 0.5f : -0.5f));
				const int32_t x = x0 + (int32_t)(i % COLS) * (TW + TG) - pad;
				const int32_t y = y0 + (int32_t)(i / COLS) * (TH + TG) - pad_y;
				const int32_t w = TW + 2 * pad, h = TH + 2 * pad_y;
				draw_icon_tile(tile_icons[i], setting_labels[i], x, y, w, h, TW,
					mix_color(accent_dark(), accent_color, 0.15f + 0.45f * g), true);
				draw_outline(x, y, w, h, g, 0xFFFFFFFF);
			}
		}
	}
	// A page of a level under another (Bluetooth under Connections, a controller's own page under the controllers') comes up from
	// below as the one above goes up and fades, as a tile's page comes from the grid: the same 26 frames, the same curve; and back
	// the same way.
	const float sub_e = settings_sub_e;
	if (e <= 0.0f)
		settings_scroll_reset();
	if (e > 0.0f) {
		const float shown = e * 1.3f - 0.15f;
		const float page_alpha = keep_alpha * (shown < 0.0f ? 0.0f : shown > 1.0f ? 1.0f : shown);
		const int32_t page_dy = keep_dy + (int32_t)((1.0f - e) * (float)SETTINGS_SHIFT);
		// A page and the one a level under it: Connections and Bluetooth, or the Controller page and a controller's own.
		const bool pads = settings_page == 0 || settings_page == PAD_PAGE;
		const bool family = settings_page == 1 || settings_page == 22 || pads;
		const int upper = pads ? 0 : 1, lower = pads ? PAD_PAGE : 22;
		const bool under = pads ? pad_sub : bt_sub;
		const uint32_t upper_row = pads ? pad_leave_sel : 2u, lower_row = pads ? pad_leave_row : bt_leave_sel;
		if (family && sub_e > 0.0f && sub_e < 1.0f) {
			// Each is drawn over the other and opaque, so that no text is drawn over other text: what the page coming has not
			// reached is the one above's, and what it has is its own.
			g_alpha = page_alpha * (1.0f - (sub_e * 1.5f > 1.0f ? 1.0f : sub_e * 1.5f));
			g_dy = page_dy - (int32_t)(sub_e * (float)SETTINGS_SHIFT);
			draw_settings_page_for(upper, under ? upper_row : fly_sel);
			// The page coming is a whole opaque sheet from below the screen's edge, so that nothing of the one above shows
			// through it half faded, which flashed.
			g_alpha = page_alpha;
			g_dy = page_dy + (int32_t)((1.0f - sub_e) * (float)screen_h);
			draw_settings_page_for(lower, under ? fly_sel : lower_row);
		} else if (set_pan < 1.0f && set_from != settings_page && set_from >= 0 && set_from < (int)SETTING_ROWS &&
			settings_page < (int)SETTING_ROWS) {
			// Another tab's page comes: the page leaving slides one way and fades, the one arriving slides in from the other,
			// as the dashboard's tabs do.
			const float leaving = 1.0f - set_eased * 1.5f, arriving = set_eased * 1.3f;
			g_dy = page_dy;
			g_alpha = page_alpha * set_start.alpha * (leaving < 0.0f ? 0.0f : leaving);
			g_dx = keep_dx + (int32_t)(set_start.dx + (-(float)set_dir * PAN_PIXELS - set_start.dx) * set_eased);
			if (leaving > 0.0f)
				draw_settings_page_for(set_from, 0u);
			g_alpha = page_alpha * (arriving > 1.0f ? 1.0f : arriving);
			g_dx = keep_dx + (int32_t)((float)set_dir * PAN_PIXELS * (1.0f - set_eased));
			draw_settings_page_for(settings_page, 0xFFFFFFFFu);
			g_dx = keep_dx;
		} else {
			g_alpha = page_alpha;
			g_dy = page_dy;
			if (family) {
				// The frame the switch is made in, the step hasn't moved yet and the row has: each page is drawn with the row it had,
				// not the new one, or its description is wrong for that one frame.
				if (sub_e >= 1.0f)
					draw_settings_page_for(lower, under ? 0xFFFFFFFFu : lower_row);
				else
					draw_settings_page_for(upper, under ? upper_row : 0xFFFFFFFFu);
			} else {
				draw_settings_page_for(settings_page, 0xFFFFFFFFu);
			}
		}
	}
	g_alpha = keep_alpha;
	g_dy = keep_dy;
}
// The background: still one dark colour, with two very soft, large blobs of colour drifting slowly over it, in the accent
// colour and in a blue, so it moves a little without drawing the eye. Each blob is a glow around a single point.
static void draw_background(void)
{
	// The stock dashboard preset has a gradient of its own, still, and no drifting colour.
	if (theme.grad_top) {
		enum { BANDS = 48 };
		for (int b = 0; b < BANDS; b++) {
			const int32_t ya = (int32_t)screen_h * b / BANDS, yb = (int32_t)screen_h * (b + 1) / BANDS;
			rect(0, ya, (int32_t)screen_w, yb - ya, mix_color(theme.grad_top, theme.grad_bottom, (float)b / (BANDS - 1)));
		}
		return;
	}
	const float w = (float)screen_w, h = (float)screen_h, t = glow_clock;
	const uint32_t rgb = accent_color & 0x00FFFFFF;
	const uint32_t blue = mix_color(accent_color, 0xFF3A6FD8, 0.7f) & 0x00FFFFFF;
	font_glow((int32_t)(w * (0.28f + 0.16f * sinf(t * 0.13f))), (int32_t)(h * (0.34f + 0.14f * cosf(t * 0.17f))), 1, 1,
		640, 0x34000000 | rgb);
	font_glow((int32_t)(w * (0.78f + 0.12f * cosf(t * 0.11f))), (int32_t)(h * (0.70f + 0.14f * sinf(t * 0.15f))), 1, 1,
		580, 0x2C000000 | blue);
}
// A cubic Bezier easing as CSS writes it, cubic-bezier(x1, y1, x2, y2): how far along the curve it is when t of the time
// has passed. t and the result run from 0 to 1.
static float bezier_ease(float t, float x1, float y1, float x2, float y2)
{
	if (t <= 0.0f)
		return 0.0f;
	if (t >= 1.0f)
		return 1.0f;
	// Find the curve parameter s whose x is t, by Newton's method, then take its y.
	float s = t;
	for (int i = 0; i < 8; i++) {
		const float inv = 1.0f - s;
		const float x = 3.0f * inv * inv * s * x1 + 3.0f * inv * s * s * x2 + s * s * s - t;
		const float slope = 3.0f * inv * inv * x1 + 6.0f * inv * s * (x2 - x1) + 3.0f * s * s * (1.0f - x2);
		if (fabsf(slope) < 1e-5f)
			break;
		s -= x / slope;
	}
	s = s < 0.0f ? 0.0f : s > 1.0f ? 1.0f : s;
	const float inv = 1.0f - s;
	return 3.0f * inv * inv * s * y1 + 3.0f * inv * s * s * y2 + s * s * s;
}

// The section titles in one strip, which stays put: the title in focus is big and bright and the others small and dim.
// e runs from 0 to 1 as the focus passes from `from` to `to`: the title leaving it shrinks and dims while the one
// arriving grows and brightens, and the others stay where they are, so the strip only stretches as the sizes change.
// The titles' size as a part of the usual, for a strip that is to be smaller (the settings' own).
static float titles_zoom = 1.0f;

static void draw_titles(const char *const *names, uint32_t count, uint32_t from, uint32_t to, float e)
{
	// CLOCK_ROOM is the room the clock at the right takes.
	enum { GAP = 36, BASELINE = 84, ROOM = 110, MOST = 16, KEEP_BEHIND = 140 };
	const float small = 36.0f / 58.0f;
	if (!font_ready()) {
		txt_font(MARGIN_X, 30, FONT_TITLE, COLOR_TEXT, names[to]);
		return;
	}
	// Where each title starts, as the sizes now are.
	float at[MOST], x = (float)MARGIN_X;
	for (uint32_t i = 0; i < count && i < MOST; i++) {
		const float lit = (i == to ? e : 0.0f) + (i == from && from != to ? 1.0f - e : 0.0f);
		at[i] = x;
		x += (float)font_width_scaled(FONT_TITLE, (small + (1.0f - small) * lit) * titles_zoom, names[i]) + GAP;
	}
	// More than the line has room for (the settings' six): the strip slides to keep the title in focus in view, a little of the
	// one before it still showing.
	const float view = (float)screen_w - 2.0f * (float)MARGIN_X - (float)ROOM, total = x - GAP - (float)MARGIN_X;
	float off = 0.0f;
	if (total > view && from < MOST && to < MOST) {
		off = (at[from] + (at[to] - at[from]) * e) - (float)MARGIN_X - (float)KEEP_BEHIND;
		off = off < 0.0f ? 0.0f : off > total - view ? total - view : off;
		// (A little past the end, where the clock isn't, so that the last title is never cut by a rounding.)
		clip_begin(MARGIN_X + g_dx, g_dy, (int32_t)view + 40, 120);
	}
	for (uint32_t i = 0; i < count && i < MOST; i++) {
		const float lit = (i == to ? e : 0.0f) + (i == from && from != to ? 1.0f - e : 0.0f);
		const float scale = (small + (1.0f - small) * lit) * titles_zoom;
		txt_scaled((int32_t)(at[i] - off + 0.5f), BASELINE, FONT_TITLE, scale, mix_color(COLOR_TITLE_DIM, COLOR_TEXT, lit),
			names[i]);
	}
	if (off > 0.0f || total > view)
		clip_end();
}

static void draw_header(uint32_t from, uint32_t to, float e)
{
	draw_titles(tab_names, TABS, from, to, e);
}
// The clock at the top right, above the titles. The network link is looked at with it, for the footer's icon.
static void draw_status(void)
{
	static char clock_text[16] = "";
	static uint32_t link_bits, logged_bits = 0xFFFFFFFF;
	static uint32_t polled;
	if (polled++ % 60 == 0) {
		const time_t now = time(NULL);
		const struct tm *const local = localtime(&now);
		if (local)
			strftime(clock_text, sizeof clock_text, "%H:%M", local);
		if (xsdk_net_link(&link_bits) != 0)
			link_bits = 0;
		if (link_bits != logged_bits) {
			logged_bits = link_bits;
			xsdk_log_write("dash: network link bits 0x%02X", (unsigned)link_bits);
		}
	}
	net_linked = link_bits & XSDK_NET_LINK_ACTIVE;
	net_wireless = link_bits & NET_LINK_WIRELESS;
	// On the line of the section titles, and on the same right margin as the button hints below.
	txt((int32_t)screen_w - MARGIN_X - text_width(FONT_SMALL, clock_text), 54, 1, COLOR_TEXT, clock_text);
}

// What a tab shows, drawn with g_alpha and g_dx as the caller set them: the games or apps tiles, or the settings.

static void draw_tab_content(uint32_t tab, uint32_t sel, int32_t scroll, const float *row_grow)
{
	if (tab == TAB_GAMES) {
		// The selected tile is drawn last, so it's over its neighbours as it grows.
		for (uint32_t pos = 0; pos < game_list_count; pos++) {
			if (pos == sel)
				continue;
			int32_t x, y, w, h;
			pos_rect(pos, &x, &y, &w, &h);
			float ia;
			int32_t iy;
			intro_begin(pos, &ia, &iy);
			draw_tile(game_list[pos], x - scroll, y, w, h, tile_tween[game_list[pos]].value, false, pos == 0);
			intro_end(ia, iy);
		}
		if (game_list_count) {
			int32_t x, y, w, h;
			pos_rect(sel, &x, &y, &w, &h);
			float ia;
			int32_t iy;
			intro_begin(sel, &ia, &iy);
			draw_tile(game_list[sel], x - scroll, y, w, h, tile_tween[game_list[sel]].value, true, sel == 0);
			intro_end(ia, iy);
		}
		if (!game_list_count)
			txt(MARGIN_X, TOP_Y, 2, COLOR_MUTED, "No games found in Hdd1:\\Content");
	} else if (tab == TAB_APPS) {
		for (uint32_t i = 0; i < app_list_count; i++) {
			if (i == sel)
				continue;
			float ia;
			int32_t iy;
			int32_t x, y, w, h;
			tile_rect(1, i, &x, &y, &w, &h);
			intro_begin(i, &ia, &iy);
			draw_tile(app_list[i], x, y, w, h, tile_tween[app_list[i]].value, false, false);
			intro_end(ia, iy);
		}
		if (app_list_count) {
			int32_t x, y, w, h;
			tile_rect(1, sel, &x, &y, &w, &h);
			draw_tile(app_list[sel], x, y, w, h, tile_tween[app_list[sel]].value, true, false);
		}
		if (!app_list_count)
			txt(MARGIN_X, TOP_Y, 2, COLOR_MUTED, "No apps installed");
	} else {
		draw_settings(row_grow);
	}
}

// ---- the button hints
//
// One strip in the bottom left corner, outside every window: whatever is on top says what the buttons do there. The
// dashboard's footer writes its hints first and a window opened over it writes its own after, which replace them, and the
// strip is drawn once at the end of the frame, over the dimming a window puts over the screen.

// The buttons are three quarters the size they were, and their words a good deal larger, so that the two stand as high.
enum { HINT_BUTTON = 30, HINT_FACE = 23, HINT_BUMPER = 35, HINT_ICON_GAP = 7, HINT_BUMPER_GAP = 3, HINT_ITEM_GAP = 22,
	HINTS_MAX = 10 };
static const float HINT_TEXT_SCALE = 1.43f;

// A round button icon (A or Y) with its left edge at x, centred on the line centre; returns how wide it is. The icon's
// face is three quarters of its square.
static int32_t draw_button_icon(int icon, int32_t x, int32_t centre)
{
	// The DualShock discs fill their square, where the Xbox ones leave a margin: drawn three quarters the size they match.
	const int shown = button_icon(icon);
	const int size = shown >= ICON_PS_CROSS && shown <= ICON_PS_TRIANGLE ? HINT_BUTTON * 3 / 4 : HINT_BUTTON;
	icon_draw(shown, x + HINT_FACE / 2 - size / 2, centre - size / 2, size, size, 0xFFFFFFFF);
	return HINT_FACE;
}

// A bumper icon (LB or RB), which fills the width of its square; returns how wide it is.
static int32_t draw_bumper_icon(int icon, int32_t x, int32_t centre)
{
	icon_draw(icon, x, centre - HINT_BUMPER / 2, HINT_BUMPER, HINT_BUMPER, 0xFFFFFFFF);
	return HINT_BUMPER;
}

// A hint's word: white with a black shadow a pixel down and to the right, starting with a capital.
static void hint_text(int32_t x, int32_t centre, const char *s)
{
	const int32_t baseline = centre + 9;
	txt_scaled(x + 1, baseline + 1, FONT_SMALL, HINT_TEXT_SCALE, 0xD0000000, s);
	txt_scaled(x, baseline, FONT_SMALL, HINT_TEXT_SCALE, 0xFFFFFFFF, s);
}

static int32_t hint_width(const char *s)
{
	return font_width_scaled(FONT_SMALL, HINT_TEXT_SCALE, s);
}

typedef struct {
	int icon;
	bool bumpers;
	const char *label;
} Hint;

// The strip of this frame: what the last screen or window to ask for it said.
static struct {
	int icon;
	bool bumpers;
	char label[48];
} hint_strip[HINTS_MAX];
static int hint_strip_count;
// How strongly the strip is drawn: 1, except while the video's bar fades.
static float hint_alpha = 1.0f;
// A window's hints stand under it, at its left edge, rather than in the screen's corner: where, if so.
static bool hint_strip_under;
static int32_t hint_strip_x, hint_strip_bottom;

static void hints_show(const Hint *list, int count)
{
	hint_strip_under = false;
	hint_strip_count = count < HINTS_MAX ? count : HINTS_MAX;
	for (int i = 0; i < hint_strip_count; i++) {
		hint_strip[i].icon = list[i].icon;
		hint_strip[i].bumpers = list[i].bumpers;
		snprintf(hint_strip[i].label, sizeof hint_strip[i].label, "%s", list[i].label);
	}
}

// The same, under a window whose left edge is at x and whose bottom is at bottom: the strip's left edge is the window's.
static void hints_show_under(const Hint *list, int count, int32_t x, int32_t bottom)
{
	hints_show(list, count);
	hint_strip_under = true;
	hint_strip_x = x;
	hint_strip_bottom = bottom;
}

// The line the strip is on and where it starts: under its window, kept on the screen, or in the corner.
static void hint_strip_place(int32_t *x, int32_t *centre)
{
	*x = hint_strip_under ? hint_strip_x : MARGIN_X;
	*centre = (int32_t)screen_h - 36;
	// Close under the window: the buttons are 30 high, so a gap of 9 pixels.
	if (hint_strip_under && hint_strip_bottom + 19 < *centre)
		*centre = hint_strip_bottom + 19;
}

// Where the first button's face is centred, for what draws round it (the controller test's ring).
static void hint_first_centre(int32_t *x, int32_t *y)
{
	hint_strip_place(x, y);
	*x += HINT_FACE / 2;
}

// What the footer says by itself, by where the dashboard is: mode 0 the tabs, 1 a panel, 2 a menu, 3 the library, 4 a screen
// that says its own.
static void hints_footer(int mode)
{
	if (mode == 4)
		return;
	static const Hint normal[] = { { ICON_A, false, "Open" }, { ICON_Y, false, "Options" }, { ICON_LB, true, "Tabs" } };
	static const Hint panel[] = { { ICON_B, false, "Back" } };
	static const Hint choose[] = { { ICON_A, false, "Select" }, { ICON_B, false, "Back" } };
	static const Hint library_hints[] = { { ICON_A, false, "Open" }, { ICON_Y, false, "Options" }, { ICON_B, false, "Back" } };
	static const Hint tile_page[] = { { ICON_A, false, "Select" }, { ICON_B, false, "Back" }, { ICON_LB, true, "Tabs" } };
	// 6 and 7: the tabs and the library where what is chosen has no options.
	static const Hint plain[] = { { ICON_A, false, "Open" }, { ICON_LB, true, "Tabs" } };
	static const Hint library_plain[] = { { ICON_A, false, "Open" }, { ICON_B, false, "Back" } };
	hints_show(mode == 1 ? panel : mode == 2 ? choose : mode == 3 ? library_hints : mode == 5 ? tile_page : mode == 6 ? plain :
		mode == 7 ? library_plain : normal, mode == 1 ? 1 : mode == 0 || mode == 3 || mode == 5 ? 3 : 2);
}

// The strip, from the left margin, on the line the footer's things are centred on. Drawn at full strength: a window's
// dimming and the pages' fading don't reach it.
static void hints_draw(void)
{
	if (!hint_strip_count || !font_ready())
		return;
	int32_t x, centre;
	hint_strip_place(&x, &centre);
	const int32_t keep_dx = g_dx, keep_dy = g_dy;
	const float keep_alpha = g_alpha;
	g_dx = g_dy = 0;
	g_alpha = hint_alpha;
	for (int i = 0; i < hint_strip_count; i++) {
		if (hint_strip[i].bumpers) {
			x += draw_bumper_icon(ICON_LB, x, centre) + HINT_BUMPER_GAP;
			x += draw_bumper_icon(ICON_RB, x, centre) + HINT_ICON_GAP;
		} else {
			x += draw_button_icon(hint_strip[i].icon, x, centre) + HINT_ICON_GAP;
		}
		hint_text(x, centre, hint_strip[i].label);
		x += hint_width(hint_strip[i].label) + HINT_ITEM_GAP;
	}
	g_dx = keep_dx;
	g_dy = keep_dy;
	g_alpha = keep_alpha;
}
static bool install_busy(void);
static float install_part(void);
static int install_waiting(void);
static void ct_circle(int32_t cx, int32_t cy, int32_t r, uint32_t color);

// While something installs: a download icon after the footer's others, a ring round it for how far the one being
// installed has got, and a small number at its corner for how many wait their turn.
static void draw_install_icon(int32_t cx, int32_t cy)
{
	static float zoom;
	zoom += ((install_busy() ? 1.0f : 0.0f) - zoom) * 0.16f;
	if (zoom <= 0.02f)
		return;
	const int32_t size = (int32_t)(22.0f * zoom + 0.5f);
	icon_draw(ICON_INSTALL, cx - size / 2 + 1, cy - size / 2 + 1, size, size, 0x90000000);
	icon_draw(ICON_INSTALL, cx - size / 2, cy - size / 2, size, size, accent_color);
	if (zoom < 0.95f)
		return;
	draw_hold_ring(cx, cy, install_part());
	const int waiting = install_waiting();
	if (waiting > 0) {
		char number[8];
		snprintf(number, sizeof number, "%d", waiting > 99 ? 99 : waiting);
		const int32_t bx = cx + 17, by = cy - 15;
		ct_circle(bx, by, 10, 0xFF000000);
		ct_circle(bx, by, 9, 0xFFFFFFFF);
		txt(bx - text_width(FONT_SMALL, number) / 2, by - 10, 1, 0xFF101418, number);
	}
}

static void draw_footer(bool pad_connected, int mode, const char *message)
{
	static char ftp_line[48];
	if (ftp_is_up() && !ftp_line[0]) {
		struct in_addr address;
		if (xsdk_net_address(&address) == 0) {
			const uint8_t *a = (const uint8_t *)&address.s_addr;
			snprintf(ftp_line, sizeof ftp_line, "ftp://%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
		}
	}
	const int32_t y = (int32_t)screen_h - 44;
	// The line the footer's things are centred on.
	const int32_t centre = (int32_t)screen_h - 36;
	if (font_ready()) {
		// Three icons: the accent colour when the controller is connected, FTP is on and the network has a link, a dark shade of
		// it when not. The network's is the Ethernet port's, or the waves for a wireless link.
		const uint32_t dark = mix_color(accent_color, COLOR_BG, 0.80f);
		const int network_icon = net_linked && net_wireless ? ICON_WIFI : ICON_ETHERNET;
		// At the right, where the button hints were: the three that are always there end at the right margin, and the
		// Bluetooth and install ones come in to their left. A soft black shadow a pixel down and right under each, so
		// they show on the light presets too.
		const int32_t pad_x = (int32_t)screen_w - MARGIN_X - 134;
		icon_draw(ICON_CONTROLLER, pad_x + 1, centre - 16, 34, 34, 0x90000000);
		icon_draw(ICON_SERVER, pad_x + 51, centre - 16, 34, 34, 0x90000000);
		icon_draw(network_icon, pad_x + 101, centre - 16, 34, 34, 0x90000000);
		icon_draw(ICON_CONTROLLER, pad_x, centre - 17, 34, 34, pad_connected ? accent_color : dark);
		icon_draw(ICON_SERVER, pad_x + 50, centre - 17, 34, 34, ftp_is_up() ? accent_color : dark);
		icon_draw(network_icon, pad_x + 100, centre - 17, 34, 34, net_linked ? accent_color : dark);
		// The Bluetooth one: there only while Bluetooth is on, zooming in as it's turned on and out as it's turned off, and
		// flashing while the dongle isn't ready.
		static float bluetooth_zoom;
		bluetooth_zoom += ((bt_enabled ? 1.0f : 0.0f) - bluetooth_zoom) * 0.16f;
		if (bluetooth_zoom > 0.02f) {
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			const float phase = (float)(((int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000) % 1000) / 1000.0f;
			const float pulse = 0.5f + 0.5f * sinf(phase * 6.2831853f);
			const bool ready = !strcmp(bt_state, "ready");
			const uint32_t color = ready ? accent_color : mix_color(dark, accent_color, pulse);
			const int32_t size = (int32_t)(34.0f * bluetooth_zoom + 0.5f);
			const int32_t cx = pad_x - 33, cy = centre;
			icon_draw(ICON_BLUETOOTH, cx - size / 2 + 1, cy - size / 2 + 1, size, size, 0x90000000);
			icon_draw(ICON_BLUETOOTH, cx - size / 2, cy - size / 2, size, size, color);
		}
		// It stands where Bluetooth's would, and moves along to the left as that comes.
		draw_install_icon(pad_x - 31 - (int32_t)(50.0f * bluetooth_zoom + 0.5f), centre);
		hints_footer(mode);
	} else {
		const char *const pad_text = pad_connected ? "controller connected" : "no controller";
		txt(MARGIN_X, y, 1, COLOR_MUTED, pad_text);
		if (ftp_line[0])
			txt(MARGIN_X + text_width(FONT_SMALL, pad_text) + 36, y, 1, COLOR_MUTED, ftp_line);
		static const char hints[] = "A open   Y details   LB RB tabs";
		txt((int32_t)screen_w - MARGIN_X - text_width(FONT_SMALL, hints), y, 1, COLOR_MUTED, hints);
	}
	// Above the hints, which stand at the left.
	if (message[0])
		txt(MARGIN_X, y - 58, 2, !strncmp(message, "Installed", 9) ? accent_color :
			message[0] == 'S' || message[0] == 'R' ? COLOR_WARN : 0xFF6B6BFF, message);
}

// How much room a game takes on the drive, found on a thread when its details open: the files under its folder, or under its package
// and the package's data folder.
typedef struct {
	char path[8][420];
	int count;
	unsigned generation;
} SizeJob;
static volatile unsigned size_generation;
static volatile int size_state;
static volatile uint64_t size_bytes;

static uint64_t size_of_tree(const char *path, int depth)
{
	struct stat info;
	if (stat(path, &info) != 0)
		return 0;
	if (!S_ISDIR(info.st_mode))
		return (uint64_t)info.st_size;
	if (depth > 8)
		return 0;
	DIR *const dir = opendir(path);
	if (!dir)
		return 0;
	uint64_t total = 0;
	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] == '.' && (!entry->d_name[1] || (entry->d_name[1] == '.' && !entry->d_name[2])))
			continue;
		char child[420];
		if (snprintf(child, sizeof child, "%s/%s", path, entry->d_name) >= (int)sizeof child)
			continue;
		total += size_of_tree(child, depth + 1);
	}
	closedir(dir);
	return total;
}

static void *size_main(void *argument)
{
	SizeJob *const job = argument;
	uint64_t total = 0;
	for (int i = 0; i < job->count; i++)
		total += size_of_tree(job->path[i], 0);
	if (job->generation == size_generation) {
		size_bytes = total;
		__sync_synchronize();
		size_state = 2;
	}
	free(job);
	return NULL;
}

// Every folder a game's files are in: its own, or its package and data folder for each disc.
static void size_add_game(SizeJob *job, uint32_t index)
{
	const Game *const game = &games[index];
	if (job->count + 2 > 8 || game->shortcut)
		return;
	if (game->folder) {
		snprintf(job->path[job->count], sizeof job->path[0], "%s", game->path);
		char *const slash = strrchr(job->path[job->count], '/');
		if (slash) {
			*slash = 0;
			job->count++;
		}
		return;
	}
	const char *type_dir = "00007000";
	for (size_t t = 0; t < sizeof content_types / sizeof content_types[0]; t++)
		if (content_types[t] == game->content_type)
			type_dir = type_dirs[t];
	snprintf(job->path[job->count++], sizeof job->path[0], "hdd:/Content/0000000000000000/%08X/%s/%s", (unsigned)game->title_id,
		type_dir, game->file);
	snprintf(job->path[job->count++], sizeof job->path[0], "hdd:/Content/0000000000000000/%08X/%s/%s.data", (unsigned)game->title_id,
		type_dir, game->file);
}

static void size_begin(uint32_t index)
{
	size_generation++;
	size_state = 0;
	SizeJob *const job = calloc(1, sizeof *job);
	if (!job)
		return;
	job->generation = size_generation;
	size_add_game(job, index);
	if (games[index].discs > 1 && !games[index].folder)
		for (uint32_t j = 0; j < game_count; j++)
			if (j != index && !games[j].folder && games[j].title_id == games[index].title_id && games[j].discs > 1)
				size_add_game(job, j);
	size_state = 1;
	pthread_t thread;
	if (pthread_create(&thread, NULL, size_main, job) == 0) {
		(void)pthread_detach(thread);
	} else {
		size_state = 0;
		free(job);
	}
}

// "12.4 GB", "820 MB".
static void size_text(uint64_t bytes, char *out, size_t out_bytes)
{
	if (bytes >= 1000ull * 1000 * 1000)
		snprintf(out, out_bytes, "%.1f GB", (double)bytes / 1e9);
	else
		snprintf(out, out_bytes, "%u MB", (unsigned)(bytes / 1000000));
}

// The details of a game: the panel, which row of its actions is chosen, how far it has come in, and whether the cover and
// the launch art are the game's own or the downloaded ones.
static float detail_e;
// Whether the XboxUnity panel (unity_ui.h) is open over them.
static bool upick_up;
// The first two choices of the panel are not covers of XboxUnity's: a picture chosen from the drives, and Xbox Live's cover.
// What the panel was closed on, for the details to act on.
enum { UPICK_NONE, UPICK_MANUAL, UPICK_LIVE };
static int upick_choice;
// Where its pan puts it and the details, this frame (upick_step).
static int32_t upick_dx, upick_details_dx;
static float upick_alpha, upick_details_alpha = 1.0f;
// Whose button hints are under the panel: the XboxUnity panel's once it is more than half in, the details' otherwise. One
// or the other every frame, or the footer's own would show in the corner.
static bool upick_hinting;
static int detail_sel;
static uint32_t detail_game;
static bool detail_cover_custom, detail_art_custom;

// What the rows of the details' list do.
enum {
	DETAIL_COVER,
	DETAIL_LAUNCH,
	DETAIL_HIDE,
	DETAIL_MOVE,
	DETAIL_UPDATE,
	DETAIL_DELETE,
	DETAIL_ROWS,
};

// The details' title update row (further down, with the installer's update code).
static void tu_check(uint32_t game);
static void tu_press(uint32_t game);
static const char *tu_label(uint32_t game, const char **note);
static void refresh_detail_flags(uint32_t game)
{
	char path[64];
	cover_path(games[game].title_id, "cc", path, sizeof path);
	detail_cover_custom = file_exists(path);
	cover_path(games[game].title_id, "bg", path, sizeof path);
	// A downloaded one is a marker's worth different: custom launch art is any picture the user chose, kept in a ".bc" mark.
	cover_path(games[game].title_id, "bc", path, sizeof path);
	detail_art_custom = file_exists(path);
}

// A panel over the screen laid out like a settings page, at nine tenths of the size and its words at 93 hundredths, with no title
// of its own: the things that can be done to a game's art and files in a list at the left, the chosen one in the accent, and at the
// right, on the grey, the game's cover and what the dashboard knows of it, and what the chosen thing does.
static void draw_details(uint32_t game)
{
	enum { PW = 774, PH = 443, LIST_W = 360, SET_ROW = 49, BANDS = 24, ICON_PX = 27 };
	static const float TEXT = 0.93f;
	const int32_t DESC_W = PW - LIST_W;
	const float keep_alpha = g_alpha;
	const int32_t keep_dy = g_dy;
	// The screen darkens, and the panel rises a little as it fades in.
	g_alpha = keep_alpha * detail_e;
	rect(0, -g_dy, (int32_t)screen_w, (int32_t)screen_h, 0xB8000000);
	g_dy = keep_dy + (int32_t)((1.0f - detail_e) * 40.0f);
	const int32_t keep_dx = g_dx;
	g_dx = keep_dx + upick_details_dx;
	g_alpha *= upick_details_alpha;
	const int32_t px = ((int32_t)screen_w - PW) / 2, py = ((int32_t)screen_h - PH) / 2 - 10;
	// The list at the left.
	rect(px, py, LIST_W, PH, COLOR_ROW_BG);
	const char *update_note = "";
	const char *const update_label = tu_label(game, &update_note);
	const char *const actions[DETAIL_ROWS] = {
		[DETAIL_UPDATE] = update_label,
		[DETAIL_COVER] = "Change cover art",
		[DETAIL_LAUNCH] = "Change launch art",
		[DETAIL_HIDE] = is_hidden(game) ? "Show on the grid" : "Hide from the grid",
		[DETAIL_MOVE] = is_app(game) ? "Move to games" : "Move to apps",
		[DETAIL_DELETE] = games[game].shortcut ? "Remove from the dashboard" : "Delete from the console",
	};
	static const int action_icons[DETAIL_ROWS] = { [DETAIL_COVER] = ICON_IMAGE, [DETAIL_LAUNCH] = ICON_IMAGE, [DETAIL_HIDE] = ICON_HIDE,
		[DETAIL_MOVE] = ICON_GRID, [DETAIL_DELETE] = ICON_TRASH, [DETAIL_UPDATE] = ICON_INSTALL };
	for (int i = 0; i < DETAIL_ROWS; i++) {
		const int32_t y = py + i * SET_ROW;
		const bool on = i == detail_sel;
		const uint32_t ink = on ? 0xFFFFFFFF : theme.row_text;
		rect(px, y, LIST_W, SET_ROW - 1, on ? sel_fill(SEL_DETAILS, accent_dark()) : COLOR_ROW_BG);
		rect(px, y + SET_ROW - 1, LIST_W, 1, theme.row_line);
		icon_draw(action_icons[i], px + 18, y + (SET_ROW - ICON_PX) / 2, ICON_PX, ICON_PX, ink);
		txt_scaled(px + 18 + ICON_PX + 14, y + 32, FONT_MEDIUM, TEXT, ink, actions[i]);
	}	// The grey panel at the right.
	const int32_t rx = px + LIST_W;
	for (int b = 0; b < BANDS; b++) {
		const int32_t ya = py + PH * b / BANDS, yb = py + PH * (b + 1) / BANDS;
		rect(rx, ya, DESC_W, yb - ya, mix_color(theme.desc_top, theme.desc_bottom, (float)b / (BANDS - 1)));
	}
	const int32_t tx = rx + 25;
	// The whole name, on as many lines as it takes; the rest moves down under a long one.
	text_zoom = TEXT;
	const int32_t name_end = draw_wrapped(tx, py + 20, DESC_W - 50, 2, 0xFFFFFFFF, games[game].name, 28);
	text_zoom = 1.0f;
	// The cover, in a frame and as big as the panel lets it be, and under it how much room the game takes, how long it has been
	// played and when it was last.
	enum { FACTS = 3, FACT_STEP = 26 };
	const int32_t cy = name_end + 12 > py + 65 ? name_end + 12 : py + 65;
	int32_t ch = py + PH - 22 - FACTS * FACT_STEP - 12 - cy;
	if (ch > 280)
		ch = 280;
	const int32_t cw = ch * 845 / 1000, cx = tx;
	rect(cx - 2, cy - 2, cw + 4, ch + 4, accent_color);
	rect(cx, cy, cw, ch, COLOR_BG);
	if (cover_state[game] == 1) {
		if (big_ready && (int)game == big_game)
			draw_big_cover(cx, cy, cw, ch, g_alpha);
		else
			draw_cover(game, cx, cy, cw, ch, g_alpha);
	}
	char facts[FACTS][48];
	if (size_state == 2)
		size_text(size_bytes, facts[2], sizeof facts[2]);
	else
		snprintf(facts[2], sizeof facts[2], "...");
	const PlayStat *const played = play_find(games[game].title_id, false);
	if (!played || played->seconds < 60)
		snprintf(facts[0], sizeof facts[0], "%s", played ? "Under a minute" : "Not yet");
	else if (played->seconds < 3600)
		snprintf(facts[0], sizeof facts[0], "%u minutes", (unsigned)(played->seconds / 60));
	else
		snprintf(facts[0], sizeof facts[0], "%.1f hours", (double)played->seconds / 3600.0);
	if (played && played->last) {
		static const char *const months[12] = { "January", "February", "March", "April", "May", "June", "July", "August", "September",
			"October", "November", "December" };
		const time_t when = (time_t)played->last;
		const struct tm *const date = localtime(&when);
		if (date)
			snprintf(facts[1], sizeof facts[1], "%s %d, %d", months[date->tm_mon % 12], date->tm_mday, date->tm_year + 1900);
		else
			snprintf(facts[1], sizeof facts[1], "Not yet");
	} else {
		snprintf(facts[1], sizeof facts[1], "Not yet");
	}
	static const char *const fact_labels[FACTS] = { "Played", "Last launched", "Size" };
	for (int i = 0; i < FACTS; i++) {
		const int32_t line_y = cy + ch + 12 + i * FACT_STEP + 18;
		txt_scaled(tx, line_y, FONT_SMALL, TEXT, mix_color(0xFFFFFFFF, theme.desc_bottom, 0.45f), fact_labels[i]);
		txt_scaled(tx + 130, line_y, FONT_SMALL, TEXT, 0xFFFFFFFF, facts[i]);
	}
	// How the download of the art went, if that's the one chosen; with the title update row chosen, what there is to say of it.
	if (detail_sel == DETAIL_UPDATE && update_note[0])
		txt_scaled(tx, py + PH - 14, FONT_SMALL, TEXT, 0xFFE8ECEC, update_note);
	else if (force_state == 1)
		txt_scaled(tx, py + PH - 14, FONT_SMALL, TEXT, 0xFFE8ECEC, "Downloading launch art...");
	else if (force_note[0])
		txt_scaled(tx, py + PH - 14, FONT_SMALL, TEXT, 0xFFE8ECEC, force_note);
	// What the buttons do, under the panel's left corner.
	if (detail_e > 0.5f && !upick_hinting) {
		static const Hint hints[] = { { ICON_A, false, "Select" }, { ICON_B, false, "Back" } };
		hints_show_under(hints, 2, px, py + PH);
	}
	g_dx = keep_dx;
	g_alpha = keep_alpha;
	g_dy = keep_dy;
}

// ---- deleting a game from the hard drive

// Everything under path, then path itself. A folder's entries are read again until none are left, as taking some out
// can move the others.
static void delete_tree(const char *path, int depth)
{
	struct stat info;
	if (stat(path, &info) != 0)
		return;
	if (!S_ISDIR(info.st_mode)) {
		(void)unlink(path);
		return;
	}
	if (depth > 8)
		return;
	for (int pass = 0; pass < 4; pass++) {
		DIR *const dir = opendir(path);
		if (!dir)
			break;
		int found = 0;
		struct dirent *entry;
		while ((entry = readdir(dir)) != NULL) {
			if (entry->d_name[0] == '.' && (!entry->d_name[1] || (entry->d_name[1] == '.' && !entry->d_name[2])))
				continue;
			char child[420];
			if (snprintf(child, sizeof child, "%s/%s", path, entry->d_name) >= (int)sizeof child)
				continue;
			found++;
			delete_tree(child, depth + 1);
		}
		closedir(dir);
		if (!found)
			break;
	}
	(void)rmdir(path);
}

// Takes a game's files off the drive: a game folder whole, or a package's file and its data folder.
static void delete_one(uint32_t index)
{
	const Game *const game = &games[index];
	char path[420];
	if (game->shortcut) {
		// Only the tile: the program's files are the user's own, in a folder that may hold much else.
		xsdk_log_write("delete: the tile of %s", game->path);
		shortcut_remove(game->path);
		return;
	}
	if (game->folder) {
		// <root>/<name>/default.xex: the folder named after the game goes.
		snprintf(path, sizeof path, "%s", game->path);
		char *const slash = strrchr(path, '/');
		if (!slash)
			return;
		*slash = 0;
		xsdk_log_write("delete: folder %s", path);
		delete_tree(path, 0);
		return;
	}
	const char *type_dir = "00007000";
	for (size_t t = 0; t < sizeof content_types / sizeof content_types[0]; t++)
		if (content_types[t] == game->content_type)
			type_dir = type_dirs[t];
	snprintf(path, sizeof path, "hdd:/Content/0000000000000000/%08X/%s/%s.data", (unsigned)game->title_id, type_dir, game->file);
	xsdk_log_write("delete: %s", path);
	delete_tree(path, 0);
	snprintf(path, sizeof path, "hdd:/Content/0000000000000000/%08X/%s/%s", (unsigned)game->title_id, type_dir, game->file);
	xsdk_log_write("delete: %s", path);
	delete_tree(path, 0);
}

// A game's files off the drive; all the discs of a game of several, as the lists show them as one.
static void delete_game(uint32_t index)
{
	delete_one(index);
	// The saved list still has it: the next start has to look at the drives.
	games_forget();
	if (games[index].discs < 2 || games[index].folder)
		return;
	for (uint32_t j = 0; j < game_count; j++)
		if (j != index && !games[j].folder && games[j].title_id == games[index].title_id && games[j].discs > 1)
			delete_one(j);
}

// ---- input and the frame loop


typedef struct {
	int held;
	uint32_t frames;
} Repeat;

static bool repeat_fire(Repeat *r, bool down)
{
	if (!down) {
		r->held = 0;
		return false;
	}
	if (!r->held) {
		r->held = 1;
		r->frames = 0;
		return true;
	}
	r->frames++;
	return r->frames >= REPEAT_FIRST && (r->frames - REPEAT_FIRST) % REPEAT_NEXT == 0;
}

// Downloads again the covers a first try left out.
static void refresh_covers(void)
{
	if (cover_thread_busy)
		return;
	for (uint32_t i = 0; i < game_count; i++) {
		char none[64];
		cover_path(games[i].title_id, "404", none, sizeof none);
		(void)unlink(none);
		cover_path(games[i].title_id, "bgx", none, sizeof none);
		(void)unlink(none);
		unity_unmark(games[i].title_id, "xun");
	}
	pthread_t thread;
	cover_thread_busy = true;
	if (pthread_create(&thread, NULL, cover_thread, NULL) == 0)
		(void)pthread_detach(thread);
	else
		cover_thread_busy = false;
}

// A page sliding in or out between 0 and 1: each way it runs along the same fast-then-slow curve as a tab's pan, from
// wherever it is, so going back is as quick as coming in.
typedef struct {
	float value, from, to, clock;
} Slide;

static float bezier_ease(float t, float x1, float y1, float x2, float y2);

static void slide_step(Slide *slide, float target)
{
	if (slide->to != target) {
		slide->from = slide->value;
		slide->to = target;
		slide->clock = 0.0f;
	}
	slide->clock = slide->clock + 1.0f / 26.0f > 1.0f ? 1.0f : slide->clock + 1.0f / 26.0f;
	slide->value = slide->from + (slide->to - slide->from) * bezier_ease(slide->clock, 0.1f, 0.9f, 0.2f, 1.0f);
}

// Between a page and the one a level under it: each way along the same curve in the way it moves, so that coming back is as
// quick at the start and as slow at the end as going in, from wherever it is.
static Slide settings_sub_slide = { 0.0f, 0.0f, 0.0f, 1.0f };

static void settings_sub_step(void)
{
	slide_step(&settings_sub_slide, bt_sub || pad_sub ? 1.0f : 0.0f);
	settings_sub_e = settings_sub_slide.value;
}

// Out of the level under at once, with no slide: when another tab's page comes instead.
static void settings_sub_reset(void)
{
	bt_sub = pad_sub = false;
	settings_sub_slide = (Slide){ 0.0f, 0.0f, 0.0f, 1.0f };
	settings_sub_e = 0.0f;
}

// The game's art on a screen of its own, as it comes in (a from 0 to 1): the dashboard is covered, a blurred copy of the cover
// (the cover stretched over the screen) fills it, and the cover itself stands in the middle, settling from a little big.
static void draw_launch_art(uint32_t game, float a)
{
	if (a <= 0.0f)
		return;
	const uint32_t veil = (uint32_t)((a > 1.0f ? 1.0f : a) * 255.0f);
	rect(0, 0, (int32_t)screen_w, (int32_t)screen_h, veil << 24 | (COLOR_BG & 0x00FFFFFF));
	const float s = 1.08f - 0.08f * (a > 1.0f ? 1.0f : a);
	if (bg_state == BG_SHOWN) {
		// The game's own 16:9 background art, filling the screen, settling from a little big.
		const float fa = a > 1.0f ? 1.0f : a;
		const int32_t w = (int32_t)((float)screen_w * s), h = (int32_t)((float)screen_h * s);
		draw_quad(&bg_texture, ((int32_t)screen_w - w) / 2, ((int32_t)screen_h - h) / 2, w, h, 0.0f, 0.0f, 1.0f, 1.0f, fa);
		return;
	}
	const int32_t ah = (int32_t)((float)screen_h * 0.86f * s), aw = ah * 845 / 1000;
	const int32_t x = ((int32_t)screen_w - aw) / 2, y = ((int32_t)screen_h - ah) / 2;
	if (cover_state[game] == 1) {
		draw_cover(game, 0, 0, (int32_t)screen_w, (int32_t)screen_h, 0.30f * a);
		if (big_ready && (int)game == big_game)
			draw_big_cover(x, y, aw, ah, a);
		else
			draw_cover(game, x, y, aw, ah, a);
	} else {
		rect(x, y, aw, ah, veil << 24 | (COLOR_PANEL & 0x00FFFFFF));
		txt(x + 24, y + ah / 2 - 20, 2, veil << 24 | 0x00FFFFFF, games[game].name);
	}
}

// ---- the settings' pages

typedef struct {
	char label[40];
	char value[72];
	char desc[224];
	uint32_t swatch;
	int icon;
	// A longer text the label stands for, shown scrolling on the chosen row; NULL for none. It outlives the menu.
	const char *full;
} FlyItem;

static void fly_set(FlyItem *item, const char *label, const char *value, const char *desc, uint32_t swatch, int icon)
{
	snprintf(item->label, sizeof item->label, "%.39s", label);
	snprintf(item->value, sizeof item->value, "%.71s", value);
	snprintf(item->desc, sizeof item->desc, "%.159s", desc);
	item->swatch = swatch;
	item->icon = icon;
	item->full = NULL;
}

// A value that ends in "ing" has its dots animated: this ends it with a mark, and the row draws one, two or three dots after the word
// (the word keeps its place; the dots are room that is always there).
enum { FLY_DOTS_MARK = 2 };

static void fly_dots(char *value, size_t bytes)
{
	const size_t n = strlen(value);
	if (n >= 4 && n + 1 < bytes && value[n - 3] == 'i' && value[n - 2] == 'n' && value[n - 1] == 'g') {
		value[n] = FLY_DOTS_MARK;
		value[n + 1] = 0;
	}
}

enum { FLY_MAX = 72 };

// ---- choosing a picture for a game's launch screen, from any drive

enum { BR_FILE, BR_DIR, BR_DRIVE, BR_LIVE, BR_SELECT };
typedef struct {
	char name[48];
	char target[256];
	int kind;
} BrowseEntry;
enum { BR_MAX = 100 };
static BrowseEntry br_entries[BR_MAX];
static int br_count;
// The folder being looked at, as "hdd:/Games"; empty for the list of drives.
static char br_path[560];
// The game the picture is for (an index in games[]), and what happened the last time one was chosen.
static int art_game;
// What the picture being chosen is for: 0 the launch art, 1 the cover.
static int art_kind;
static char art_note[64];
// The browser as a way to choose a folder to search for games in (the Autoinstaller's own choice), and the folder chosen.
static bool br_folder_mode;
static char search_root[560];

static bool is_picture_name(const char *name)
{
	const char *const dot = strrchr(name, '.');
	return dot && (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0 || strcasecmp(dot, ".png") == 0);
}

static void browser_add(const char *name, const char *target, int kind)
{
	if (br_count >= BR_MAX)
		return;
	BrowseEntry *const e = &br_entries[br_count++];
	snprintf(e->name, sizeof e->name, "%.47s", name);
	snprintf(e->target, sizeof e->target, "%.255s", target);
	e->kind = kind;
}

// Lists a folder: its folders, then its pictures, each in name order; with no path, the drives that are there.
static void browser_enter(const char *path)
{
	snprintf(br_path, sizeof br_path, "%s", path);
	br_count = 0;
	if (!path[0]) {
		static const char *const roots[][2] = { { "hdd:/", "Hard drive" }, { "usb0:/", "USB drive 1" },
			{ "usb1:/", "USB drive 2" }, { "usb2:/", "USB drive 3" } };
		for (size_t i = 0; i < sizeof roots / sizeof roots[0]; i++) {
			DIR *const dir = opendir(roots[i][0]);
			if (!dir)
				continue;
			closedir(dir);
			browser_add(roots[i][1], roots[i][0], BR_DRIVE);
		}
		// Choosing launch art: Xbox Live's is one more choice, under the drives.
		if (!br_folder_mode && art_kind == 0)
			browser_add("Xbox Live launch art", "", BR_LIVE);
		return;
	}
	DIR *const dir = opendir(path);
	if (!dir)
		return;
	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL && br_count < BR_MAX - (br_folder_mode ? 1 : 0)) {
		if (entry->d_name[0] == '.' || strlen(entry->d_name) >= 256)
			continue;
		char full[600];
		snprintf(full, sizeof full, "%s%s%s", path, path[strlen(path) - 1] == '/' ? "" : "/", entry->d_name);
		struct stat info;
		if (stat(full, &info) != 0)
			continue;
		if (S_ISDIR(info.st_mode))
			browser_add(entry->d_name, entry->d_name, BR_DIR);
		else if (!br_folder_mode && S_ISREG(info.st_mode) && is_picture_name(entry->d_name))
			browser_add(entry->d_name, entry->d_name, BR_FILE);
	}
	closedir(dir);
	// Folders first, then by name.
	for (int i = 1; i < br_count; i++) {
		const BrowseEntry key = br_entries[i];
		int j = i;
		while (j > 0 && ((br_entries[j - 1].kind > key.kind) ||
				(br_entries[j - 1].kind == key.kind && strcasecmp(br_entries[j - 1].name, key.name) > 0))) {
			br_entries[j] = br_entries[j - 1];
			j--;
		}
		br_entries[j] = key;
	}
	// Choosing a folder: the first row searches the one that is open.
	if (br_folder_mode && br_count < BR_MAX) {
		for (int i = br_count; i > 0; i--)
			br_entries[i] = br_entries[i - 1];
		br_count++;
		snprintf(br_entries[0].name, sizeof br_entries[0].name, "Search this folder");
		br_entries[0].target[0] = 0;
		br_entries[0].kind = BR_SELECT;
	}
}

// Goes up one folder, to the list of drives from a drive's top; false when already at the list.
static bool browser_up(void)
{
	if (!br_path[0])
		return false;
	char path[560];
	snprintf(path, sizeof path, "%s", br_path);
	const size_t length = strlen(path);
	if (path[length - 1] == '/') {
		browser_enter("");
		return true;
	}
	char *const slash = strrchr(path, '/');
	if (slash && slash > path && slash[-1] == ':')
		slash[1] = 0;
	else if (slash)
		*slash = 0;
	browser_enter(path);
	return true;
}

// Makes a chosen picture the launch art of a game: copies it over the game's background art. Returns NULL, or what went wrong.
// Has game g's cover loaded again, as a custom one has been chosen or taken away.
static void reload_cover(int g)
{
	if (cover_job_game == (uint32_t)g)
		cover_job_stale = true;
	if (cover_state[g] == 1)
		xsdk_texture_free(&cover_texture[g]);
	cover_state[g] = 0;
	// Ready only if there is a picture to load; otherwise the download thread still has to fetch one.
	char shown[64];
	(void)cover_source(games[g].title_id, shown, sizeof shown);
	cover_ready[g] = file_exists(shown);
	if (g == big_game && big_ready) {
		xsdk_texture_free(&big_texture);
		big_ready = false;
		big_made = false;
	}
}

// Makes a chosen picture the launch art (kind 0) or the cover (kind 1) of a game: copies it over its own. Returns NULL, or
// what went wrong.
static const char *apply_custom_art(int game, const char *path, int kind)
{
	const int in = open(path, O_RDONLY);
	if (in < 0)
		return "Can't open that picture";
	struct stat info;
	uint8_t *data = NULL;
	if (fstat(in, &info) == 0 && info.st_size > 100 && info.st_size <= BG_MAX_FILE)
		data = malloc((size_t)info.st_size);
	const char *problem = NULL;
	if (!data) {
		problem = "That picture is too big";
	} else if (read(in, data, (size_t)info.st_size) != info.st_size) {
		problem = "Can't read that picture";
	} else {
		int w = 0, h = 0, channels = 0;
		if (!stbi_info_from_memory(data, (int)info.st_size, &w, &h, &channels))
			problem = "That isn't a picture the dashboard can read";
		else if (w < 160 || h < 160 || w > 4096 || h > 4096)
			problem = "Pictures must be from 160x160 to 4096x4096";
		else {
			char target[64];
			cover_path(games[game].title_id, kind ? "cc" : "bg", target, sizeof target);
			const int out = open(target, O_WRONLY | O_CREAT | O_TRUNC, 0666);
			if (out < 0 || write(out, data, (size_t)info.st_size) != info.st_size)
				problem = "Can't save the picture";
			if (out >= 0)
				close(out);
			if (!problem && kind)
				reload_cover(game);
			if (!problem && !kind) {
				char mark[64];
				cover_path(games[game].title_id, "bc", mark, sizeof mark);
				const int mf = open(mark, O_WRONLY | O_CREAT | O_TRUNC, 0666);
				if (mf >= 0)
					close(mf);
			}
		}
	}
	free(data);
	close(in);
	return problem;
}

// Has the game show Xbox Live's cover, until the user chooses otherwise.
static void use_live_cover(int game)
{
	const uint32_t id = games[game].title_id;
	(void)pthread_mutex_lock(&unity_lock);
	unity_mark(id, "xl");
	unity_unmark(id, "cc");
	(void)pthread_mutex_unlock(&unity_lock);
	unity_mark_changed(id);
	// Fetched if it never was.
	if (!unity_marked(id, "jpg"))
		refresh_covers();
}

// ---- installing Game on Demand packages from a drive
//
// A package, as downloaded, is a folder named for the title ID with a folder for each kind of content in it (00007000 for the
// game itself, 00000002 for downloadable content, ...). The installer looks for those on the USB drives, lists them with the
// names in their headers, and copies the one chosen to Hdd1:\Content\0000000000000000\.

typedef struct {
	char path[560];
	char name[128];
	uint32_t title_id;
	bool installed;
	// How many discs the package holds: a game of several has a header for each in the folder of the game itself.
	int discs;
	uint64_t bytes;
	// A title update that is a file of its own (path is the file), not a folder of packages.
	bool update;
} GodPkg;
enum { GOD_MAX = 36, GOD_COPY_BUFFER = 1024 * 1024 };
static GodPkg god_pkgs[GOD_MAX];
static volatile int god_count;
static volatile bool god_scanning;
enum { GOD_IDLE, GOD_COPYING, GOD_DONE, GOD_FAILED, GOD_CANCELLED };
static volatile int god_state;
static volatile uint64_t god_total, god_done;
static volatile bool god_cancel;
static char god_message[96];
static GodPkg cur_pkg;
static time_t god_started;
// Where to look: 0 the USB drives, 1 the hard drive; what each drive said last time, and what the first page shows of them.
static int god_where;
static char god_notes[4][64];
static volatile int god_note_count;
static char god_usb_text[64] = "";
static bool is_hex8(const char *s)
{
	if (strlen(s) != 8)
		return false;
	for (int i = 0; i < 8; i++)
		if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f') || (s[i] >= 'A' && s[i] <= 'F')))
			return false;
	return true;
}

static bool is_dir_path(const char *path)
{
	struct stat info;
	return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

// Whether a folder has a folder of its own named with eight hex digits: a content type.
static bool has_type_folder(const char *path)
{
	DIR *const dir = opendir(path);
	if (!dir)
		return false;
	bool found = false;
	struct dirent *entry;
	while (!found && (entry = readdir(dir)) != NULL) {
		if (!is_hex8(entry->d_name))
			continue;
		char sub[600];
		snprintf(sub, sizeof sub, "%s/%s", path, entry->d_name);
		found = is_dir_path(sub);
	}
	closedir(dir);
	return found;
}

// The bytes in every file under a folder.
static uint64_t tree_bytes(const char *path, int depth)
{
	DIR *const dir = opendir(path);
	if (!dir)
		return 0;
	uint64_t total = 0;
	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] == '.')
			continue;
		char sub[560];
		if (snprintf(sub, sizeof sub, "%s/%s", path, entry->d_name) >= (int)sizeof sub)
			continue;
		struct stat info;
		if (stat(sub, &info) != 0)
			continue;
		if (S_ISDIR(info.st_mode)) {
			if (depth < 8)
				total += tree_bytes(sub, depth + 1);
		} else {
			total += (uint64_t)info.st_size;
		}
	}
	closedir(dir);
	return total;
}

// The name and title ID in the header of a package under a title's folder.
static void god_read_name(const char *title_dir, GodPkg *pkg)
{
	DIR *const types = opendir(title_dir);
	if (!types)
		return;
	uint8_t *const header = malloc(0x1800);
	struct dirent *type;
	while (header && pkg->name[0] == 0 && (type = readdir(types)) != NULL) {
		char type_path[600];
		if (!is_hex8(type->d_name) || snprintf(type_path, sizeof type_path, "%s/%s", title_dir, type->d_name) >= (int)sizeof type_path)
			continue;
		DIR *const files = opendir(type_path);
		if (!files)
			continue;
		struct dirent *file;
		while (pkg->name[0] == 0 && (file = readdir(files)) != NULL) {
			char file_path[660];
			if (file->d_name[0] == '.' || snprintf(file_path, sizeof file_path, "%s/%s", type_path, file->d_name) >= (int)sizeof file_path)
				continue;
			struct stat info;
			if (stat(file_path, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0x1800)
				continue;
			const int fd = open(file_path, O_RDONLY);
			if (fd < 0)
				continue;
			const ssize_t got = read(fd, header, 0x1800);
			close(fd);
			if (got < 0x1800 || (memcmp(header, "LIVE", 4) && memcmp(header, "PIRS", 4) && memcmp(header, "CON ", 4)))
				continue;
			pkg->title_id = be32(header + 0x360);
			utf16be_to_utf8(header + 0x1691, 0x40, pkg->name, sizeof pkg->name);
			if (!pkg->name[0])
				utf16be_to_utf8(header + 0x411, 0x40, pkg->name, sizeof pkg->name);
		}
		closedir(files);
	}
	free(header);
	closedir(types);
}

// How many packages' headers are in the folder for a game's own content (00007000): one for each disc.
static int god_count_discs(const char *title_dir)
{
	char type_path[600];
	snprintf(type_path, sizeof type_path, "%s/00007000", title_dir);
	DIR *const dir = opendir(type_path);
	if (!dir)
		return 1;
	int discs = 0;
	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		char file_path[660];
		if (entry->d_name[0] == '.' || snprintf(file_path, sizeof file_path, "%s/%s", type_path, entry->d_name) >= (int)sizeof file_path)
			continue;
		struct stat info;
		if (stat(file_path, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0x1800)
			continue;
		const int fd = open(file_path, O_RDONLY);
		if (fd < 0)
			continue;
		char magic[4] = { 0 };
		const ssize_t got = read(fd, magic, 4);
		close(fd);
		if (got == 4 && (!memcmp(magic, "LIVE", 4) || !memcmp(magic, "PIRS", 4) || !memcmp(magic, "CON ", 4)))
			discs++;
	}
	closedir(dir);
	return discs ? discs : 1;
}

// A file on a drive that is a title update, whatever it is called: its header (LIVE, PIRS or CON) says the content is of type
// 000B0000 (at 0x344) and whose game it is (title ID at 0x360), and has the name of the update at 0x411 and of the game at 0x1691.
// Only files with no extension are looked at (updates are named like tu00000001_00000000), so that a drive of other files isn't
// opened one by one; the exception is a name that starts with "tu" (as the update of Resident Evil 6 downloaded from Live,
// TU_11K620P_000000C000000.00000000001G3, is named, with a dot in it).
enum { UPDATE_TYPE = 0x000B0000, UPDATE_NAME_MAX = 42 };

// The name an update gets on the hard drive. One downloaded under a Live name (TU_...) is not picked up by XAM under it (Resident
// Evil 6, 2026-12-16): it is named tu<version>_00000000, the version from its header, as the updates that do work are. Any other
// name is kept, as is a TU_ one whose header can't be read.
static void update_target_name(const char *file_path, const char *file_name, char out[UPDATE_NAME_MAX + 1])
{
	snprintf(out, UPDATE_NAME_MAX + 1, "%.42s", file_name);
	if (strncasecmp(file_name, "TU_", 3) != 0)
		return;
	const int fd = open(file_path, O_RDONLY);
	if (fd < 0)
		return;
	uint8_t header[0x35C];
	const ssize_t got = read(fd, header, sizeof header);
	close(fd);
	if (got == (ssize_t)sizeof header)
		snprintf(out, UPDATE_NAME_MAX + 1, "tu%08x_00000000", (unsigned)be32(header + 0x358));
}

static bool god_read_update(const char *file_path, const char *file_name, GodPkg *pkg)
{
	if ((strchr(file_name, '.') && strncasecmp(file_name, "tu", 2) != 0) || strlen(file_name) > UPDATE_NAME_MAX)
		return false;
	struct stat info;
	if (stat(file_path, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0x1800)
		return false;
	uint8_t *const header = malloc(0x1800);
	if (!header)
		return false;
	bool found = false;
	const int fd = open(file_path, O_RDONLY);
	if (fd >= 0) {
		const ssize_t got = read(fd, header, 0x1800);
		close(fd);
		if (got == 0x1800 && (!memcmp(header, "LIVE", 4) || !memcmp(header, "PIRS", 4) || !memcmp(header, "CON ", 4)) &&
			be32(header + 0x344) == UPDATE_TYPE && be32(header + 0x360) != 0) {
			pkg->title_id = be32(header + 0x360);
			// Which game and which update: "Minecraft Title Update", or "Halo 3: Title Update 5" where the update's own name doesn't
			// say the game. (The header's version field is only the package's own counter, so no number is shown.)
			char game[96], update[96];
			utf16be_to_utf8(header + 0x1691, 0x40, game, sizeof game);
			utf16be_to_utf8(header + 0x411, 0x40, update, sizeof update);
			if (!update[0])
				snprintf(update, sizeof update, "Title update");
			if (!game[0])
				snprintf(game, sizeof game, "%08X", (unsigned)pkg->title_id);
			if (strstr(update, game))
				snprintf(pkg->name, sizeof pkg->name, "%.100s", update);
			else
				snprintf(pkg->name, sizeof pkg->name, "%.40s: %.80s", game, update);
			pkg->bytes = (uint64_t)info.st_size;
			pkg->update = true;
			found = true;
		}
	}
	free(header);
	return found;
}

// A title update packed as a folder of its own, as downloaded: <title ID>/000B0000/tu..., with no other content type beside it.
// It is a title update and not a game: it is shown as one, the installed check is for its file and not for the game's folder
// (which exists already), and it gets no add-ons. The folder is copied as it is, since it already has the layout of Content.
static bool god_read_update_folder(const char *folder, GodPkg *pkg)
{
	DIR *const types = opendir(folder);
	if (!types)
		return false;
	bool update_type = false, other_type = false;
	struct dirent *type;
	while ((type = readdir(types)) != NULL) {
		char type_path[600];
		if (!is_hex8(type->d_name) || snprintf(type_path, sizeof type_path, "%s/%s", folder, type->d_name) >= (int)sizeof type_path ||
			!is_dir_path(type_path))
			continue;
		if (strtoul(type->d_name, NULL, 16) == UPDATE_TYPE)
			update_type = true;
		else
			other_type = true;
	}
	closedir(types);
	if (!update_type || other_type)
		return false;
	char update_folder[600];
	snprintf(update_folder, sizeof update_folder, "%s/%08X", folder, (unsigned)UPDATE_TYPE);
	DIR *const files = opendir(update_folder);
	if (!files)
		return false;
	bool found = false, renamed = false;
	char found_path[660];
	struct dirent *file;
	while (!found && (file = readdir(files)) != NULL) {
		char file_path[660];
		if (file->d_name[0] == '.' || snprintf(file_path, sizeof file_path, "%s/%s", update_folder, file->d_name) >= (int)sizeof file_path)
			continue;
		if (god_read_update(file_path, file->d_name, pkg)) {
			char name[UPDATE_NAME_MAX + 1], installed[120];
			update_target_name(file_path, file->d_name, name);
			renamed = strcmp(name, file->d_name) != 0;
			snprintf(installed, sizeof installed, "hdd:/Content/0000000000000000/%08X/%08X/%s", (unsigned)pkg->title_id,
				(unsigned)UPDATE_TYPE, name);
			struct stat there;
			pkg->installed = stat(installed, &there) == 0;
			memcpy(found_path, file_path, sizeof found_path);
			found = true;
		}
	}
	closedir(files);
	// One that must be renamed is installed as a file of its own, not as a tree.
	if (found && renamed) {
		if (snprintf(pkg->path, sizeof pkg->path, "%s", found_path) >= (int)sizeof pkg->path)
			return false;
	} else if (found) {
		snprintf(pkg->path, sizeof pkg->path, "%s", folder);
		pkg->bytes = tree_bytes(folder, 0);
	}
	return found;
}

static void god_walk(const char *path, int depth)
{
	DIR *const dir = opendir(path);
	if (!dir)
		return;
	struct dirent *entry;
	while (god_count < GOD_MAX && (entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] == '.')
			continue;
		if (depth == 0 && god_where == 1 &&
			(!strcasecmp(entry->d_name, "Content") || !strcasecmp(entry->d_name, "PeerPressure") ||
				!strcasecmp(entry->d_name, "xsdk") || !strcasecmp(entry->d_name, "Cache")))
			continue;
		char sub[560];
		if (snprintf(sub, sizeof sub, "%s%s%s", path, path[strlen(path) - 1] == '/' ? "" : "/", entry->d_name) >= (int)sizeof sub)
			continue;
		if (!is_dir_path(sub)) {
			GodPkg *const pkg = &god_pkgs[god_count];
			memset(pkg, 0, sizeof *pkg);
			if (god_read_update(sub, entry->d_name, pkg)) {
				snprintf(pkg->path, sizeof pkg->path, "%s", sub);
				pkg->discs = 1;
				char name[UPDATE_NAME_MAX + 1], installed[120];
				update_target_name(sub, entry->d_name, name);
				snprintf(installed, sizeof installed, "hdd:/Content/0000000000000000/%08X/%08X/%s", (unsigned)pkg->title_id,
					(unsigned)UPDATE_TYPE, name);
				struct stat there;
				pkg->installed = stat(installed, &there) == 0;
				__sync_synchronize();
				god_count++;
			}
			continue;
		}
		if (is_hex8(entry->d_name) && has_type_folder(sub)) {
			GodPkg *const pkg = &god_pkgs[god_count];
			memset(pkg, 0, sizeof *pkg);
			if (god_read_update_folder(sub, pkg)) {
				pkg->discs = 1;
				__sync_synchronize();
				god_count++;
				continue;
			}
			memset(pkg, 0, sizeof *pkg);
			snprintf(pkg->path, sizeof pkg->path, "%s", sub);
			god_read_name(sub, pkg);
				pkg->discs = god_count_discs(sub);
			if (!pkg->title_id)
				pkg->title_id = (uint32_t)strtoul(entry->d_name, NULL, 16);
			if (!pkg->name[0])
				snprintf(pkg->name, sizeof pkg->name, "%08X", (unsigned)pkg->title_id);
			char installed[96];
			snprintf(installed, sizeof installed, "hdd:/Content/0000000000000000/%08X", (unsigned)pkg->title_id);
			pkg->installed = is_dir_path(installed);
			pkg->bytes = tree_bytes(sub, 0);
			__sync_synchronize();
			god_count++;
		} else if (depth < 5) {
			god_walk(sub, depth + 1);
		}
	}
	closedir(dir);
}

// Which USB drives open, for the first page.
static void god_probe(void)
{
	int found = 0;
	for (int i = 0; i < 3; i++) {
		char root[16];
		snprintf(root, sizeof root, "usb%d:/", i);
		DIR *const dir = opendir(root);
		if (dir) {
			closedir(dir);
			found++;
		}
	}
	if (found)
		snprintf(god_usb_text, sizeof god_usb_text, "%d found", found);
	else
		snprintf(god_usb_text, sizeof god_usb_text, "None found");
}


static void make_folder(const char *path)
{
	(void)mkdir(path, 0777);
}

// What a copy makes, in order, so that cancelling can take it all away again: the folders it created and the files it wrote,
// and not what was on the drive before (a file that was there already at its full size is skipped, and is left alone).
typedef struct {
	char path[600];
	bool dir;
} GodMade;
enum { GOD_MADE_MAX = 4096 };
static GodMade *god_made;
static int god_made_count;
static bool god_made_full;

static void god_made_add(const char *path, bool dir)
{
	if (!god_made)
		return;
	if (god_made_count >= GOD_MADE_MAX) {
		god_made_full = true;
		return;
	}
	snprintf(god_made[god_made_count].path, sizeof god_made[0].path, "%s", path);
	god_made[god_made_count].dir = dir;
	god_made_count++;
}

// Newest first, so a folder is emptied before it's removed.
static void god_made_remove(void)
{
	for (int i = god_made_count - 1; i >= 0; i--) {
		if (god_made[i].dir)
			(void)rmdir(god_made[i].path);
		else
			(void)unlink(god_made[i].path);
	}
	xsdk_log_write("install: cancelled, %d files and folders removed%s", god_made_count, god_made_full ? " (more were made than were kept track of)" : "");
	god_made_count = 0;
}

// Copies one file, a megabyte at a time; false if it failed or was cancelled (the half-copied file is removed).
static bool god_copy_file(const char *from, const char *to, uint64_t size, uint8_t *buffer)
{
	struct stat existing;
	const bool existed = stat(to, &existing) == 0;
	if (existed && (uint64_t)existing.st_size == size) {
		god_done += size;
		return true;
	}
	const int in = open(from, O_RDONLY);
	if (in < 0) {
		snprintf(god_message, sizeof god_message, "Can't read %.60s", from);
		return false;
	}
	const int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (out < 0) {
		close(in);
		snprintf(god_message, sizeof god_message, "Can't write on the hard drive (error %d)", errno);
		return false;
	}
	// Cancelling takes away only what this copy made, never a file that was there before.
	if (!existed)
		god_made_add(to, false);
	bool ok = true;
	for (;;) {
		if (god_cancel) {
			ok = false;
			break;
		}
		const ssize_t got = read(in, buffer, GOD_COPY_BUFFER);
		if (got < 0) {
			snprintf(god_message, sizeof god_message, "Reading the drive failed (error %d)", errno);
			ok = false;
			break;
		}
		if (got == 0)
			break;
		if (write(out, buffer, (size_t)got) != got) {
			snprintf(god_message, sizeof god_message, errno == ENOSPC ? "The hard drive is full" : "Writing failed (error %d)", errno);
			ok = false;
			break;
		}
		god_done += (uint64_t)got;
	}
	close(in);
	close(out);
	if (!ok)
		(void)unlink(to);
	return ok;
}

static bool god_copy_tree(const char *from, const char *to, uint8_t *buffer, int depth)
{
	if (mkdir(to, 0777) == 0)
		god_made_add(to, true);
	DIR *const dir = opendir(from);
	if (!dir)
		return false;
	bool ok = true;
	struct dirent *entry;
	while (ok && (entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] == '.')
			continue;
		char source[600], target[600];
		struct stat info;
		// A file left out would be a broken game reported as installed.
		if (snprintf(source, sizeof source, "%s/%s", from, entry->d_name) >= (int)sizeof source ||
			snprintf(target, sizeof target, "%s/%s", to, entry->d_name) >= (int)sizeof target || stat(source, &info) != 0) {
			snprintf(god_message, sizeof god_message, "Can't read %.60s", entry->d_name);
			ok = false;
			break;
		}
		if (S_ISDIR(info.st_mode)) {
			if (depth < 8)
				ok = god_copy_tree(source, target, buffer, depth + 1);
		} else {
			ok = god_copy_file(source, target, (uint64_t)info.st_size, buffer);
		}
	}
	closedir(dir);
	return ok;
}

static bool file64_open(const char *path, HANDLE *handle, uint64_t *size);

// The add-on content a disc carries (discdlc.h) is installed after its game: 1 while that goes on, 2 if it stopped short, which
// leaves the game installed and the packages already written.
static volatile int addons_state;

// Installs what the package's disc carries and the hard drive hasn't. A file that is there already is left alone. Returns 0 (added
// says how many were written), -1 with message set, or -2 if cancelled.
static int addons_install(const char *package, volatile uint64_t *total, volatile uint64_t *done, const volatile bool *cancel,
	char *message, int message_bytes, int *added)
{
	*added = 0;
	char data[260];
	if (snprintf(data, sizeof data, "%s.data", package) >= (int)sizeof data || !is_dir_path(data))
		return 0;
	DiscDlcList *const list = malloc(sizeof *list);
	if (!list) {
		snprintf(message, (size_t)message_bytes, "Out of memory");
		return -1;
	}
	if (!discdlc_list(data, list)) {
		// Not the layout that is known: the game is installed, and nothing is claimed about add-ons.
		xsdk_log_write("install: no disc file system could be read in %s", data);
		free(list);
		return 0;
	}
	uint64_t missing = 0;
	for (int i = 0; i < list->count; i++) {
		char path[160];
		snprintf(path, sizeof path, "hdd:/Content/0000000000000000/%s", list->files[i].relative);
		HANDLE handle;
		uint64_t size = 0;
		if (file64_open(path, &handle, &size)) {
			NtClose(handle);
			// One that is there is not written over, whatever its size.
			list->files[i].relative[0] = 0;
		} else {
			missing += list->files[i].bytes;
		}
	}
	int result = 0;
	if (missing) {
		*done = 0;
		*total = missing;
		god_started = time(NULL);
		addons_state = 1;
		make_folder("hdd:/Content");
		make_folder("hdd:/Content/0000000000000000");
	}
	for (int i = 0; result == 0 && i < list->count; i++) {
		const DiscDlcFile *const file = &list->files[i];
		if (!file->relative[0])
			continue;
		char path[160];
		snprintf(path, sizeof path, "hdd:/Content/0000000000000000/%.8s", file->relative);
		make_folder(path);
		snprintf(path, sizeof path, "hdd:/Content/0000000000000000/%.17s", file->relative);
		make_folder(path);
		snprintf(path, sizeof path, "hdd:/Content/0000000000000000/%s", file->relative);
		xsdk_log_write("install: add-on %s (%llu bytes)", file->relative, (unsigned long long)file->bytes);
		result = discdlc_extract(data, file, path, done, cancel, message, message_bytes);
		if (result != 0)
			(void)unlink(path);
		else
			(*added)++;
	}
	xsdk_log_write("install: %d add-on packages written, result %d", *added, result);
	addons_state = result != 0 ? 2 : 0;
	free(list);
	return result;
}

// The same for every game package of a title that has just been copied.
static int addons_install_title(uint32_t title_id)
{
	char folder[96];
	snprintf(folder, sizeof folder, "hdd:/Content/0000000000000000/%08X/00007000", (unsigned)title_id);
	DIR *const dir = opendir(folder);
	if (!dir)
		return 0;
	int result = 0;
	struct dirent *entry;
	while (result == 0 && (entry = readdir(dir)) != NULL) {
		char package[200];
		if (entry->d_name[0] == '.' || snprintf(package, sizeof package, "%s/%.42s", folder, entry->d_name) >= (int)sizeof package ||
			is_dir_path(package))
			continue;
		char reason[64] = "";
		int added = 0;
		result = addons_install(package, &god_total, &god_done, &god_cancel, reason, sizeof reason, &added);
		if (result == -1)
			snprintf(god_message, sizeof god_message, "Game installed. Add-ons: %.60s", reason);
	}
	closedir(dir);
	return result;
}

// A title update: the one file, into the 000B0000 folder of its game, under its own name (a Live name is changed:
// update_target_name).
static bool god_copy_update(const GodPkg *pkg, const char *target, uint8_t *buffer)
{
	const char *const slash = strrchr(pkg->path, '/');
	const char *const file = slash ? slash + 1 : pkg->path;
	char folder[160], to[220], name[UPDATE_NAME_MAX + 1];
	update_target_name(pkg->path, file, name);
	if (snprintf(folder, sizeof folder, "%s/%08X", target, (unsigned)UPDATE_TYPE) >= (int)sizeof folder ||
		snprintf(to, sizeof to, "%s/%s", folder, name) >= (int)sizeof to) {
		snprintf(god_message, sizeof god_message, "The file's name is too long");
		return false;
	}
	if (mkdir(target, 0777) == 0)
		god_made_add(target, true);
	if (mkdir(folder, 0777) == 0)
		god_made_add(folder, true);
	struct stat info;
	if (stat(pkg->path, &info) != 0) {
		snprintf(god_message, sizeof god_message, "Can't read %.60s", file);
		return false;
	}
	return god_copy_file(pkg->path, to, (uint64_t)info.st_size, buffer);
}

// ---- the details' title update row
//
// XAM doesn't apply an update under a Live name (TU_...). The row says whether the game's update on the hard drive is named as
// XAM takes it (tu<version>_<8 digits>), and converts one that isn't: a copy of the original goes to tu_backup in the
// dashboard's folder, then the file is renamed where it is. All of it runs on a thread of its own, one job at a time.
enum { TU_IDLE, TU_CHECKING, TU_NONE, TU_OK, TU_CONVERT, TU_COPYING, TU_DONE, TU_FAILED };
static int tu_state;
static uint32_t tu_title;
static char tu_from[UPDATE_NAME_MAX + 1], tu_to[UPDATE_NAME_MAX + 1];

static bool tu_standard_name(const char *name)
{
	if (strlen(name) != 19 || strncasecmp(name, "tu", 2) != 0 || name[10] != '_')
		return false;
	for (int i = 2; i < 19; i++)
		if (i != 10 && !isxdigit((unsigned char)name[i]))
			return false;
	return true;
}

static void tu_folder(char *path, size_t size)
{
	snprintf(path, size, "hdd:/Content/0000000000000000/%08X/%08X", (unsigned)tu_title, (unsigned)UPDATE_TYPE);
}

// The version in the header of an update of the game, false if the file isn't one.
static bool tu_version(const char *path, uint32_t *version)
{
	uint8_t header[0x364];
	const int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	const ssize_t got = read(fd, header, sizeof header);
	close(fd);
	if (got != (ssize_t)sizeof header || (memcmp(header, "LIVE", 4) && memcmp(header, "PIRS", 4) && memcmp(header, "CON ", 4)) ||
		be32(header + 0x344) != UPDATE_TYPE || be32(header + 0x360) != tu_title)
		return false;
	*version = be32(header + 0x358);
	return true;
}

// What the folder holds: an update to convert only if it is newer than every one that is named right.
static int tu_scan(void)
{
	char folder[96];
	tu_folder(folder, sizeof folder);
	DIR *const dir = opendir(folder);
	if (!dir)
		return TU_NONE;
	bool good = false, other = false;
	uint32_t good_version = 0, other_version = 0;
	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		char path[360];
		uint32_t version;
		if (entry->d_name[0] == '.' || strlen(entry->d_name) > UPDATE_NAME_MAX ||
			snprintf(path, sizeof path, "%s/%.255s", folder, entry->d_name) >= (int)sizeof path || !tu_version(path, &version))
			continue;
		if (tu_standard_name(entry->d_name)) {
			if (!good || version > good_version)
				good_version = version;
			good = true;
		} else if (!other || version > other_version) {
			other = true;
			other_version = version;
			snprintf(tu_from, sizeof tu_from, "%.42s", entry->d_name);
		}
	}
	closedir(dir);
	if (other && (!good || other_version > good_version)) {
		snprintf(tu_to, sizeof tu_to, "tu%08x_00000000", (unsigned)other_version);
		return TU_CONVERT;
	}
	return good ? TU_OK : TU_NONE;
}

// A whole copy, or none: written under another name and renamed when every byte is there.
static bool tu_backup(const char *from, const char *folder, const char *name)
{
	char part[200], to[200];
	snprintf(part, sizeof part, "%s/backup.part", folder);
	snprintf(to, sizeof to, "%s/%s", folder, name);
	enum { CHUNK = 256 * 1024 };
	uint8_t *const buffer = malloc(CHUNK);
	const int in = buffer ? open(from, O_RDONLY) : -1;
	const int out = in >= 0 ? open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666) : -1;
	bool ok = out >= 0;
	uint64_t total = 0;
	while (ok) {
		const ssize_t got = read(in, buffer, CHUNK);
		if (got <= 0) {
			ok = got == 0;
			break;
		}
		ok = write(out, buffer, (size_t)got) == got;
		total += (uint64_t)got;
	}
	if (out >= 0 && close(out) != 0)
		ok = false;
	if (in >= 0)
		close(in);
	free(buffer);
	struct stat info;
	ok = ok && stat(from, &info) == 0 && (uint64_t)info.st_size == total;
	if (ok) {
		(void)unlink(to);
		ok = rename(part, to) == 0;
	}
	if (!ok)
		(void)unlink(part);
	return ok;
}

static bool tu_convert(void)
{
	char folder[96], from[200], to[200], backup[96];
	tu_folder(folder, sizeof folder);
	snprintf(from, sizeof from, "%s/%s", folder, tu_from);
	snprintf(to, sizeof to, "%s/%s", folder, tu_to);
	struct stat there;
	if (stat(to, &there) == 0)
		return false;
	(void)mkdir("hdd:/PeerPressure/Metrodash/tu_backup", 0777);
	snprintf(backup, sizeof backup, "hdd:/PeerPressure/Metrodash/tu_backup/%08X", (unsigned)tu_title);
	(void)mkdir(backup, 0777);
	const bool ok = tu_backup(from, backup, tu_from) && rename(from, to) == 0;
	xsdk_log_write("update: %08X %s to %s: %s", (unsigned)tu_title, tu_from, tu_to, ok ? "converted" : "failed");
	return ok;
}

static void *tu_thread(void *argument)
{
	(void)argument;
	const int result = __atomic_load_n(&tu_state, __ATOMIC_ACQUIRE) == TU_COPYING ? tu_convert() ? TU_DONE : TU_FAILED : tu_scan();
	__atomic_store_n(&tu_state, result, __ATOMIC_RELEASE);
	return NULL;
}

static void tu_start(int job)
{
	__atomic_store_n(&tu_state, job, __ATOMIC_RELEASE);
	pthread_attr_t attributes;
	pthread_t thread;
	pthread_attr_init(&attributes);
	pthread_attr_setstacksize(&attributes, 128 * 1024);
	pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&thread, &attributes, tu_thread, NULL) != 0)
		__atomic_store_n(&tu_state, TU_FAILED, __ATOMIC_RELEASE);
	pthread_attr_destroy(&attributes);
}

// Looks again when the details open. Left alone while a job runs.
static void tu_check(uint32_t game)
{
	const int state = __atomic_load_n(&tu_state, __ATOMIC_ACQUIRE);
	if (state == TU_CHECKING || state == TU_COPYING || games[game].folder)
		return;
	tu_title = games[game].title_id;
	tu_start(TU_CHECKING);
}

static void tu_press(uint32_t game)
{
	if (tu_title == games[game].title_id && __atomic_load_n(&tu_state, __ATOMIC_ACQUIRE) == TU_CONVERT && !games[game].folder)
		tu_start(TU_COPYING);
	else
		tu_check(game);
}

static const char *tu_label(uint32_t game, const char **note)
{
	if (games[game].folder) {
		*note = "Not checked for folder games";
		return "Title update";
	}
	if (tu_title != games[game].title_id)
		return "Title update";
	switch (__atomic_load_n(&tu_state, __ATOMIC_ACQUIRE)) {
	case TU_CHECKING:
		return "Title update: checking...";
	case TU_NONE:
		return "Title update: none";
	case TU_OK:
		return "Title update: compatible";
	case TU_CONVERT:
		*note = "Press A. The original is kept in tu_backup.";
		return "Convert title update";
	case TU_COPYING:
		*note = "Don't turn the console off.";
		return "Converting update...";
	case TU_DONE:
		*note = "The original is in tu_backup.";
		return "Title update: converted";
	case TU_FAILED:
		*note = "Not converted. Press A to check again.";
		return "Conversion failed";
	default:
		return "Title update";
	}
}

static void *god_copy_thread(void *argument)
{
	(void)argument;
	const GodPkg pkg = cur_pkg;
	uint8_t *const buffer = malloc(GOD_COPY_BUFFER);
	god_message[0] = 0;
	if (!buffer) {
		snprintf(god_message, sizeof god_message, "Out of memory");
		god_state = GOD_FAILED;
		return NULL;
	}
	char target[96];
	snprintf(target, sizeof target, "hdd:/Content/0000000000000000/%08X", (unsigned)pkg.title_id);
	make_folder("hdd:/Content");
	make_folder("hdd:/Content/0000000000000000");
	xsdk_log_write("install: %s to %s", pkg.path, target);
	const bool existed = is_dir_path(target);
	god_made = calloc(GOD_MADE_MAX, sizeof *god_made);
	god_made_count = 0;
	god_made_full = false;
	// A title update that is a file of its own is copied into the 000B0000 folder; one packed as a folder is copied as a tree.
	const bool ok = pkg.update && !is_dir_path(pkg.path) ? god_copy_update(&pkg, target, buffer) : god_copy_tree(pkg.path, target, buffer, 0);
	free(buffer);
	if (!ok) {
		// A folder this copy made goes whole; one that was there before (another disc, say) only loses what the copy added.
		if (!existed)
			delete_tree(target, 0);
		else if (god_made)
			god_made_remove();
		xsdk_log_write("install: taken away %s (%s)", target, is_dir_path(target) && !existed ? "STILL THERE" : "gone");
	}
	free(god_made);
	god_made = NULL;
	xsdk_log_write("install: %s (%llu of %llu bytes)", ok ? "done" : god_cancel ? "cancelled" : "failed",
		(unsigned long long)god_done, (unsigned long long)god_total);
	const int addons = ok && !pkg.update ? addons_install_title(pkg.title_id) : 0;
	god_state = ok ? addons == 0 ? GOD_DONE : addons == -2 ? GOD_CANCELLED : GOD_FAILED : god_cancel ? GOD_CANCELLED : GOD_FAILED;
	return NULL;
}

// Starts copying package god_pick.
static void god_install_begin(void)
{
	if (god_state == GOD_COPYING)
		return;
	god_cancel = false;
	addons_state = 0;
	god_done = 0;
	god_total = cur_pkg.update ? cur_pkg.bytes : tree_bytes(cur_pkg.path, 0);
	god_started = time(NULL);
	god_state = GOD_COPYING;
	pthread_t thread;
	if (pthread_create(&thread, NULL, god_copy_thread, NULL) == 0) {
		(void)pthread_detach(thread);
	} else {
		snprintf(god_message, sizeof god_message, "Can't start the copy");
		god_state = GOD_FAILED;
	}
}

// "6.4 GB" or "820 MB".
static void format_size(uint64_t bytes, char *out, size_t out_bytes)
{
	if (bytes >= 1024ull * 1024 * 1024 * 10 / 10)
		snprintf(out, out_bytes, "%.1f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
	else
		snprintf(out, out_bytes, "%u MB", (unsigned)(bytes / (1024ull * 1024)));
}

// ---- installing a disc image: an .iso (or one cut in parts named .iso.0, .iso.1, ...) turned into a Games on Demand package

typedef struct {
	char path[560];
	char name[48];
	// The image's own file name, whole: the file's, or the one it has inside its zip.
	char file[256];
	int parts;
	// Which disc of a game of several the file says it is; 0 if it doesn't.
	int disc;
	// What the image says it is, once looked at: the title and media IDs, and whether its package is on the hard drive already.
	uint32_t title_id, media_id;
	bool known, installed;
	// An original Xbox disc image (it has a default.xbe).
	bool og;
	// The image is inside a zip: which of the zip's images it is. bytes is then the image's size once unpacked.
	bool zip;
	int entry;
	uint64_t bytes;
} IsoItem;
enum { ISO_MAX = 36, ISO_PARTS_MAX = 16 };
static IsoItem iso_items[ISO_MAX];
static volatile int iso_count;

static IsoItem cur_iso;
// The name of the game being installed, whichever kind it is.
static char cur_name[48];
// The same, whole: what scrolls in the progress window.
static char cur_full[256];
// What the install pages are for: 0 the packages on a drive (copied), 1 the disc images (converted).
static int install_kind;
static Iso2GodProgress iso_progress;

static bool ends_with_nocase(const char *s, const char *tail)
{
	const size_t n = strlen(s), m = strlen(tail);
	return n >= m && strcasecmp(s + n - m, tail) == 0;
}

// What an archive is called in the list, from its file's name.
static const char *archive_tag(const char *path)
{
	return ends_with_nocase(path, ".7z") || ends_with_nocase(path, ".7z.0") ? "7Z" :
		ends_with_nocase(path, ".rar") ? "RAR" : "ZIP";
}

// The disc a file's name says it is ("Disc 2", "(Disc 2)", "disk2"), 0 if it doesn't say.
static int iso_disc_number(const char *file)
{
	for (const char *q = file; *q; q++) {
		if (strncasecmp(q, "disc", 4) == 0 || strncasecmp(q, "disk", 4) == 0) {
			const char *d = q + 4;
			while (*d == ' ' || *d == '_' || *d == '-' || *d == '.')
				d++;
			if (*d >= '1' && *d <= '9')
				return *d - '0';
		}
	}
	return 0;
}

static bool name_has_disc(const char *name)
{
	for (const char *q = name; *q; q++)
		if (strncasecmp(q, "disc", 4) == 0 || strncasecmp(q, "disk", 4) == 0)
			return true;
	return false;
}

// The name a disc image's file gives the game: the file's name up to its extension and to a bracketed region or language
// list, as in "Forza Horizon (Europe) (En,Fr)". The disc a game of several is on stays in it, so that the discs differ:
// "Mass Effect (Disc 2)" is "Mass Effect - Disc 2".
static void iso_display_name(const char *file, char *out, size_t out_bytes)
{
	const int disc = iso_disc_number(file);
	snprintf(out, out_bytes, "%.*s", (int)out_bytes - 1, file);
	for (char *p = out; *p; p++) {
		if (p[0] == '.' && strncasecmp(p, ".iso", 4) == 0) {
			*p = 0;
			break;
		}
	}
	char *paren = strstr(out, " (");
	if (paren)
		*paren = 0;
	size_t n = strlen(out);
	while (n && out[n - 1] == ' ')
		out[--n] = 0;
	if (!out[0])
		snprintf(out, out_bytes, "Disc image");
	if (disc && !name_has_disc(out)) {
		if (strlen(out) > out_bytes - 10)
			out[out_bytes - 10] = 0;
		n = strlen(out);
		snprintf(out + n, out_bytes - n, " - Disc %d", disc);
	}
}

static bool file64_open(const char *path, HANDLE *handle, uint64_t *size);
static void zip_scan(const char *path, int parts);
static int parts_count(const char *path);

static void iso_walk(const char *path, int depth)
{
	DIR *const dir = opendir(path);
	if (!dir)
		return;
	struct dirent *entry;
	while (iso_count < ISO_MAX && (entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] == '.')
			continue;
		if (depth == 0 && god_where == 1 &&
			(!strcasecmp(entry->d_name, "Content") || !strcasecmp(entry->d_name, "PeerPressure") ||
				!strcasecmp(entry->d_name, "xsdk") || !strcasecmp(entry->d_name, "Cache")))
			continue;
		char sub[560];
		if (snprintf(sub, sizeof sub, "%s%s%s", path, path[strlen(path) - 1] == '/' ? "" : "/", entry->d_name) >= (int)sizeof sub)
			continue;
		const bool whole = ends_with_nocase(entry->d_name, ".iso");
		const bool first_part = ends_with_nocase(entry->d_name, ".iso.0");
		// A zip that is whole, or the first piece of one that was saved split.
		const bool zipped = ends_with_nocase(entry->d_name, ".zip") || ends_with_nocase(entry->d_name, ".zip.0") ||
			ends_with_nocase(entry->d_name, ".7z") || ends_with_nocase(entry->d_name, ".7z.0") ||
				ends_with_nocase(entry->d_name, ".rar");
		struct stat info;
		const int stat_result = stat(sub, &info);
		// A file past 2 GB can fail to stat with 32-bit sizes: one that is named like an image or a zip is still tried (opened by the
		// kernel below).
		if (stat_result != 0 && !whole && !first_part && !zipped)
			continue;
		if (stat_result == 0 && S_ISDIR(info.st_mode)) {
			if (depth < 4)
				iso_walk(sub, depth + 1);
			continue;
		}
		if (stat_result != 0)
			xsdk_log_write("dash: iso scan: stat failed for %s (error %d), tried anyway", sub, errno);
		if (zipped && strlen(sub) < sizeof iso_items[0].path) {
			zip_scan(sub, ends_with_nocase(sub, ".0") ? parts_count(sub) : 1);
			continue;
		}
		if ((!whole && !first_part) || strlen(sub) >= sizeof iso_items[0].path)
			continue;
		HANDLE probe;
		uint64_t image_bytes = 0;
		if (!file64_open(sub, &probe, &image_bytes)) {
			xsdk_log_write("dash: iso scan: %s could not be opened", sub);
			continue;
		}
		NtClose(probe);
		if (image_bytes < 1024 * 1024) {
			xsdk_log_write("dash: iso scan: %s is only %u bytes, skipped", sub, (unsigned)image_bytes);
			continue;
		}
		IsoItem *const item = &iso_items[iso_count];
		memset(item, 0, sizeof *item);
		snprintf(item->path, sizeof item->path, "%s", sub);
		iso_display_name(entry->d_name, item->name, sizeof item->name);
		snprintf(item->file, sizeof item->file, "%.255s", entry->d_name);
		item->disc = iso_disc_number(entry->d_name);
		item->parts = 1;
		item->bytes = image_bytes;
		if (first_part) {
			// The other parts are beside it: name.iso.1, name.iso.2, ...
			char next[570];
			for (int p = 1; p < ISO_PARTS_MAX; p++) {
				snprintf(next, sizeof next, "%.*s%d", (int)strlen(sub) - 1, sub, p);
				HANDLE part_handle;
				uint64_t part_bytes = 0;
				if (!file64_open(next, &part_handle, &part_bytes))
					break;
				NtClose(part_handle);
				item->parts++;
				item->bytes += part_bytes;
			}
		}
		__sync_synchronize();
		iso_count++;
	}
	closedir(dir);
}

static void iso_inspect_item(IsoItem *item);

// Looks for both kinds on the drives: the packages first, then the disc images, so the first rows of the list stay where they are.
static void *inst_scan_thread(void *argument)
{
	(void)argument;
	god_note_count = 0;
	const int drives = god_where == 0 ? 3 : 1;
	bool opened[3] = { false, false, false };
	int failed[3] = { 0, 0, 0 }, packages[3] = { 0, 0, 0 }, images[3] = { 0, 0, 0 };
	char root[3][560];
	for (int i = 0; i < drives; i++) {
		if (god_where == 0)
			snprintf(root[i], sizeof root[i], "usb%d:/", i);
		else if (god_where == 2)
			snprintf(root[i], sizeof root[i], "%s", search_root);
		else
			snprintf(root[i], sizeof root[i], "hdd:/");
		DIR *const dir = opendir(root[i]);
		if (!dir) {
			failed[i] = errno;
			continue;
		}
		closedir(dir);
		opened[i] = true;
		const int before = god_count;
		god_walk(root[i], 0);
		packages[i] = god_count - before;
	}
	for (int i = 0; i < drives; i++) {
		if (!opened[i])
			continue;
		const int before = iso_count;
		iso_walk(root[i], 0);
		images[i] = iso_count - before;
		// Each image is looked into: its title, and whether it's on the hard drive already.
		for (int k = before; k < iso_count; k++)
			iso_inspect_item(&iso_items[k]);
	}
	for (int i = 0; i < drives; i++) {
		char *const note = god_notes[god_note_count];
		if (god_where == 2 && opened[i])
			snprintf(note, sizeof god_notes[0], "That folder: %d GOD, %d ISO", packages[i], images[i]);
		else if (god_where == 2)
			snprintf(note, sizeof god_notes[0], "That folder can't be read (error %d)", failed[i]);
		else if (god_where == 1)
			snprintf(note, sizeof god_notes[0], "Hard drive: %d GOD, %d ISO", packages[i], images[i]);
		else if (!opened[i])
			snprintf(note, sizeof god_notes[0], "USB %d: nothing readable there (error %d)", i, failed[i]);
		else
			snprintf(note, sizeof god_notes[0], "USB %d: opened, %d GOD, %d ISO", i, packages[i], images[i]);
		god_note_count++;
	}
	god_scanning = false;
	return NULL;
}

static void inst_scan_begin(void)
{
	if (god_scanning)
		return;
	god_count = 0;
	iso_count = 0;
	god_scanning = true;
	pthread_t thread;
	if (pthread_create(&thread, NULL, inst_scan_thread, NULL) == 0)
		(void)pthread_detach(thread);
	else
		god_scanning = false;
}

// A disc image in one or more files, read as one. The POSIX calls have 32-bit file offsets here, which stop at 2 GB, so the
// files are opened and read through the kernel's own calls, which take 64-bit ones.
typedef struct {
	HANDLE handle[ISO_PARTS_MAX];
	uint64_t start[ISO_PARTS_MAX + 1];
	int count;
} IsoFiles;

// "usb0:/dir/file" or "hdd:/dir/file" as the kernel's name for it.
static bool kernel_path(const char *path, char *out, size_t out_bytes)
{
	const char *device;
	const char *rest;
	char mass[24];
	if (!strncasecmp(path, "hdd:", 4)) {
		device = "\\Device\\Harddisk0\\Partition1";
		rest = path + 4;
	} else if (!strncasecmp(path, "usb", 3) && path[3] >= '0' && path[3] <= '2' && path[4] == ':') {
		snprintf(mass, sizeof mass, "\\Device\\Mass%c", path[3]);
		device = mass;
		rest = path + 5;
	} else {
		return false;
	}
	if (snprintf(out, out_bytes, "%s%s", device, rest) >= (int)out_bytes)
		return false;
	for (char *p = out; *p; p++)
		if (*p == '/')
			*p = '\\';
	return true;
}

// Opens a file for reading with the kernel, and says how long it is.
static bool file64_open(const char *path, HANDLE *handle, uint64_t *size)
{
	char kernel[600];
	if (!kernel_path(path, kernel, sizeof kernel))
		return false;
	ANSI_STRING name = { .length = (uint16_t)strlen(kernel), .maximum_length = (uint16_t)(strlen(kernel) + 1), .pointer = kernel };
	OBJECT_ATTRIBUTES attributes = { .root_directory = 0, .name = &name, .attributes = 0 };
	IO_STATUS_BLOCK io;
	if (!NT_SUCCESS(NtCreateFile(handle, GENERIC_READ | SYNCHRONIZE, &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL,
			FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
		return false;
	FILE_NETWORK_OPEN_INFORMATION info;
	if (!NT_SUCCESS(NtQueryInformationFile(*handle, &io, &info, sizeof info, FILE_NETWORK_OPEN_INFORMATION_CLASS))) {
		NtClose(*handle);
		return false;
	}
	*size = info.end_of_file;
	return true;
}

static int64_t iso_files_read(void *context, uint64_t offset, void *buffer, size_t len)
{
	const IsoFiles *const files = context;
	size_t total = 0;
	while (total < len) {
		int part = -1;
		for (int i = 0; i < files->count; i++)
			if (offset >= files->start[i] && offset < files->start[i + 1])
				part = i;
		if (part < 0)
			break;
		const uint64_t room = files->start[part + 1] - offset;
		size_t want = (uint64_t)(len - total) < room ? len - total : (size_t)room;
		if (want > 1024 * 1024)
			want = 1024 * 1024;
		const uint64_t at = offset - files->start[part];
		IO_STATUS_BLOCK io;
		const NTSTATUS status = NtReadFile(files->handle[part], 0, NULL, NULL, &io, (uint8_t *)buffer + total, (uint32_t)want, &at);
		if (status == (NTSTATUS)0xC0000011 || (NT_SUCCESS(status) && io.information == 0))
			break;
		if (!NT_SUCCESS(status))
			return -1;
		total += io.information;
		offset += io.information;
	}
	return (int64_t)total;
}

// How many pieces there are of the file whose first one is path, name.iso.0 or name.zip.0: it and those numbered on from it.
static int parts_count(const char *path)
{
	int parts = 1;
	for (; parts < ISO_PARTS_MAX; parts++) {
		char next[570];
		snprintf(next, sizeof next, "%.*s%d", (int)strlen(path) - 1, path, parts);
		HANDLE handle;
		uint64_t bytes = 0;
		if (!file64_open(next, &handle, &bytes))
			break;
		NtClose(handle);
	}
	return parts;
}

static void parts_close(IsoFiles *files)
{
	for (int p = 0; p < files->count; p++)
		NtClose(files->handle[p]);
	files->count = 0;
}

// Opens a file, or all of its pieces, to be read as one; how long that is, or 0 (and nothing left open) if one can't be.
static uint64_t parts_open(const char *path, int parts, IsoFiles *files)
{
	memset(files, 0, sizeof *files);
	for (int p = 0; p < parts && p < ISO_PARTS_MAX; p++) {
		char piece[570];
		if (parts == 1)
			snprintf(piece, sizeof piece, "%s", path);
		else
			snprintf(piece, sizeof piece, "%.*s%d", (int)strlen(path) - 1, path, p);
		uint64_t size = 0;
		if (!file64_open(piece, &files->handle[p], &size)) {
			parts_close(files);
			return 0;
		}
		files->start[p + 1] = files->start[p] + size;
		files->count = p + 1;
	}
	return files->start[files->count];
}

// ---- disc images inside zips: unpacked and turned into their packages in one pass

enum { ZIP_IMAGES_MAX = 8 };
// Where a package is made while its zip is unpacked; what is left there after a power cut goes at the next such install.
static const char ZIP_WORK_DIR[] = "hdd:/Content/zip_install.tmp";

// The disc images a zip holds join the list.
static void zip_scan(const char *path, int parts)
{
	IsoFiles files;
	const uint64_t size = parts_open(path, parts, &files);
	if (!size) {
		xsdk_log_write("dash: iso scan: %s could not be opened", path);
		return;
	}
	static ZipEntry entries[ZIP_IMAGES_MAX];
	const int count = zip_list_isos(iso_files_read, &files, size, entries, ZIP_IMAGES_MAX);
	parts_close(&files);
	if (count <= 0) {
		xsdk_log_write("dash: iso scan: %s %s", path, count < 0 ? "can't be read as a zip" : "has no .iso inside");
		return;
	}
	for (int e = 0; e < count && iso_count < ISO_MAX; e++) {
		if (entries[e].bytes < 1024 * 1024)
			continue;
		IsoItem *const item = &iso_items[iso_count];
		memset(item, 0, sizeof *item);
		snprintf(item->path, sizeof item->path, "%s", path);
		iso_display_name(entries[e].name, item->name, sizeof item->name);
		snprintf(item->file, sizeof item->file, "%.127s", entries[e].name);
		item->disc = iso_disc_number(entries[e].name);
		item->parts = parts;
		item->zip = true;
		item->entry = e;
		item->bytes = entries[e].bytes;
		iso_count++;
	}
}

// A game the console already lists by name gets that name; a disc of several says which it is.
static void iso_name_from_title(char *name, size_t name_bytes, uint32_t title_id, uint8_t disc_number, uint8_t disc_count)
{
	for (uint32_t g = 0; g < game_count; g++) {
		if (games[g].title_id == title_id && games[g].name[0]) {
			snprintf(name, name_bytes, "%s", games[g].name);
			break;
		}
	}
	if (disc_count > 1 && disc_number > 0) {
		// The disc is the one the image says, whatever the name borrowed or the file's name said.
		char *const cut = strstr(name, " - Disc");
		if (cut)
			*cut = 0;
		if (strlen(name) > name_bytes - 10)
			name[name_bytes - 10] = 0;
		const size_t n = strlen(name);
		snprintf(name + n, name_bytes - n, " - Disc %d", disc_number);
	}
}

static void zip_namer(void *context, uint32_t title_id, uint8_t disc_number, uint8_t disc_count, char *title, size_t title_bytes)
{
	(void)context;
	iso_name_from_title(title, title_bytes, title_id, disc_number, disc_count);
}

static int64_t zip_stream_read(void *context, void *buffer, size_t len, char *message, size_t message_bytes)
{
	ZipPipe *const pipe = context;
	const int64_t got = zip_pipe_read(pipe, buffer, len);
	if (got < 0)
		snprintf(message, message_bytes, "%s", pipe->message);
	return got;
}

static uint32_t zip_unpack_thread(void *context)
{
	zip_pipe_produce(context);
	return 0;
}

// Unpacks the image of a zip into its package; returns as iso2god_convert does.
static int zip_install(const IsoItem *item)
{
	static IsoFiles files;
	static ZipEntry entries[ZIP_IMAGES_MAX];
	static ZipPipe pipe;
	const uint64_t size = parts_open(item->path, item->parts, &files);
	if (!size) {
		snprintf(iso_progress.message, sizeof iso_progress.message, "Can't open the zip");
		return -1;
	}
	int result = -1;
	const int count = zip_list_isos(iso_files_read, &files, size, entries, ZIP_IMAGES_MAX);
	if (item->entry >= count) {
		snprintf(iso_progress.message, sizeof iso_progress.message, "The zip can't be read, or has changed");
	} else if (!zip_pipe_open(&pipe, iso_files_read, &files, &entries[item->entry])) {
		snprintf(iso_progress.message, sizeof iso_progress.message, "Out of memory");
	} else {
		delete_tree(ZIP_WORK_DIR, 0);
		// Unpacking gets a processor core of its own: the hashing and writing go on beside it.
		HANDLE thread;
		if (!NT_SUCCESS(xsdk_thread_create_on(&thread, 512 * 1024, zip_unpack_thread, &pipe, 4))) {
			snprintf(iso_progress.message, sizeof iso_progress.message, "Can't start the unpacking");
		} else {
			const Iso2GodStream stream = { zip_stream_read, &pipe, entries[item->entry].bytes };
			result = iso2god_convert_stream(&stream, ZIP_WORK_DIR, "hdd:/Content/0000000000000000", item->name, zip_namer, NULL,
				&iso_progress);
			zip_pipe_stop(&pipe);
			NtClose(thread);
		}
		zip_pipe_close(&pipe);
		delete_tree(ZIP_WORK_DIR, 0);
	}
	parts_close(&files);
	return result;
}

// Looks into a disc image, as the scan finds it: its title and media IDs are in its executable. With them the package it makes
// is looked for on the hard drive, and a game of that title the console knows by name gives it the name; otherwise the file's
// name stays.
static void iso_inspect_item(IsoItem *item)
{
	// What is in a zip's image is only known once it has been unpacked.
	if (item->zip)
		return;
	static IsoFiles files;
	memset(&files, 0, sizeof files);
	for (int p = 0; p < item->parts; p++) {
		char path[570];
		if (item->parts == 1)
			snprintf(path, sizeof path, "%s", item->path);
		else
			snprintf(path, sizeof path, "%.*s%d", (int)strlen(item->path) - 1, item->path, p);
		uint64_t size = 0;
		if (!file64_open(path, &files.handle[p], &size))
			break;
		files.start[p + 1] = files.start[p] + size;
		files.count = p + 1;
	}
	if (files.count == item->parts) {
		const Iso2GodSource source = { iso_files_read, &files, files.start[files.count] };
		Iso2GodProgress probe;
		memset(&probe, 0, sizeof probe);
		uint32_t title = 0, media = 0;
		uint64_t data_bytes = 0;
		uint8_t disc_number = 0, disc_count = 0;
		if (iso2god_inspect(&source, &probe, &title, &media, &data_bytes, &disc_number, &disc_count) == 0) {
			item->known = true;
			item->title_id = title;
			item->og = probe.content_type == 0x5000;
			item->media_id = media;
			iso_name_from_title(item->name, sizeof item->name, title, disc_number, disc_count);
			if (disc_count > 1 && disc_number > 0)
				item->disc = disc_number;
			char package[200];
			snprintf(package, sizeof package, "hdd:/Content/0000000000000000/%08X/%08X/%08X", (unsigned)title, (unsigned)(probe.content_type ? probe.content_type : 0x7000), (unsigned)media);
			struct stat info;
			item->installed = stat(package, &info) == 0;
		}
	}
	for (int p = 0; p < files.count; p++)
		NtClose(files.handle[p]);
}

// Takes away the package an image's conversion had begun: its data folder and its header, and the folders round them if
// nothing else is in them.
static void iso_remove_package(uint32_t title_id, uint32_t media_id, uint32_t type)
{
	char data[200], path[200];
	snprintf(data, sizeof data, "hdd:/Content/0000000000000000/%08X/%08X/%08X.data", (unsigned)title_id, (unsigned)type, (unsigned)media_id);
	delete_tree(data, 0);
	snprintf(path, sizeof path, "hdd:/Content/0000000000000000/%08X/%08X/%08X", (unsigned)title_id, (unsigned)type, (unsigned)media_id);
	(void)unlink(path);
	snprintf(path, sizeof path, "hdd:/Content/0000000000000000/%08X/%08X", (unsigned)title_id, (unsigned)type);
	(void)rmdir(path);
	snprintf(path, sizeof path, "hdd:/Content/0000000000000000/%08X", (unsigned)title_id);
	(void)rmdir(path);
	xsdk_log_write("install: the package %08X/%08X was taken away (%s)", (unsigned)title_id, (unsigned)media_id,
		is_dir_path(data) ? "its data folder is STILL THERE" : "gone");
}

static void *iso_convert_thread(void *argument)
{
	(void)argument;
	const IsoItem item = cur_iso;
	static IsoFiles files;
	memset(&files, 0, sizeof files);
	god_message[0] = 0;
	int result = -1;
	if (item.zip) {
		xsdk_log_write("install: image %d of zip %s", item.entry, item.path);
		result = zip_install(&item);
		xsdk_log_write("install: zip returned %d after %ld seconds: %s", result, (long)(time(NULL) - god_started),
			iso_progress.message);
		if (result != 0 && iso_progress.message[0])
			snprintf(god_message, sizeof god_message, "%s", iso_progress.message);
		goto out;
	}
	for (int p = 0; p < item.parts; p++) {
		char path[570];
		if (item.parts == 1)
			snprintf(path, sizeof path, "%s", item.path);
		else
			snprintf(path, sizeof path, "%.*s%d", (int)strlen(item.path) - 1, item.path, p);
		uint64_t size = 0;
		if (!file64_open(path, &files.handle[p], &size)) {
			snprintf(god_message, sizeof god_message, "Can't open %.60s", path);
			goto out;
		}
		files.start[p + 1] = files.start[p] + size;
		files.count = p + 1;
	}
	{
		const Iso2GodSource source = { iso_files_read, &files, files.start[files.count] };
		// Converting writes over a package that is there already, and a cancel or a failure then takes it away: so not at all.
		static Iso2GodProgress probe;
		uint32_t title = 0, media = 0;
		uint64_t data_bytes = 0;
		uint8_t disc_number = 0, disc_count = 0;
		if (iso2god_inspect(&source, &probe, &title, &media, &data_bytes, &disc_number, &disc_count) == 0) {
			char package[200];
			snprintf(package, sizeof package, "hdd:/Content/0000000000000000/%08X/%08X/%08X", (unsigned)title, (unsigned)(probe.content_type ? probe.content_type : 0x7000), (unsigned)media);
			struct stat there;
			if (stat(package, &there) == 0 && probe.content_type == 0x5000) {
				snprintf(god_message, sizeof god_message, "Already installed: delete it first");
				result = -1;
				goto out;
			}
			if (stat(package, &there) == 0) {
				// A game installed before its disc's add-ons were: they are what is added now.
				char reason[64] = "";
				int added = 0;
				result = addons_install(package, &iso_progress.total, &iso_progress.done, &iso_progress.cancel, reason, sizeof reason,
					&added);
				if (result == -1) {
					snprintf(god_message, sizeof god_message, "Game installed. Add-ons: %.60s", reason);
				} else if (result == 0 && added == 0) {
					snprintf(god_message, sizeof god_message, "Already installed: delete it first");
					result = -1;
				}
				goto out;
			}
		}
		xsdk_log_write("install: disc image %s as %s", item.path, item.name);
		result = iso2god_convert(&source, "hdd:/Content/0000000000000000", item.name, &iso_progress);
			// Stopped short, by a cancel or by a failure: what was written goes.
			if (result != 0 && iso_progress.started)
				iso_remove_package(iso_progress.title_id, iso_progress.media_id, iso_progress.content_type ? iso_progress.content_type : 0x7000);
		xsdk_log_write("install: image conversion returned %d: %s", result, iso_progress.message);
		if (result != 0 && iso_progress.message[0])
			snprintf(god_message, sizeof god_message, "%s", iso_progress.message);
	}
out:
	// A disc image or a zip that has just become its package: its add-ons follow (an installed one's were done above).
	if (result == 0 && (item.zip || iso_progress.started)) {
		char package[200], reason[64] = "";
		int added = 0;
		snprintf(package, sizeof package, "hdd:/Content/0000000000000000/%08X/%08X/%08X", (unsigned)iso_progress.title_id,
			(unsigned)(iso_progress.content_type ? iso_progress.content_type : 0x7000), (unsigned)iso_progress.media_id);
		// An original Xbox game has no add-ons.
		if (iso_progress.content_type != 0x5000)
			result = addons_install(package, &iso_progress.total, &iso_progress.done, &iso_progress.cancel, reason, sizeof reason, &added);
		if (result == -1)
			snprintf(god_message, sizeof god_message, "Game installed. Add-ons: %.60s", reason);
	}
	for (int p = 0; p < files.count; p++)
		NtClose(files.handle[p]);
	god_state = result == 0 ? GOD_DONE : result == -2 ? GOD_CANCELLED : GOD_FAILED;
	return NULL;
}

static void iso_install_begin(void)
{
	if (god_state == GOD_COPYING)
		return;
	god_cancel = false;
	addons_state = 0;
	memset((void *)&iso_progress, 0, sizeof iso_progress);
	god_started = time(NULL);
	god_state = GOD_COPYING;
	pthread_t thread;
	if (pthread_create(&thread, NULL, iso_convert_thread, NULL) == 0) {
		(void)pthread_detach(thread);
	} else {
		snprintf(god_message, sizeof god_message, "Can't start the conversion");
		god_state = GOD_FAILED;
	}
}

// ---- the queue: the games to install one after another

typedef struct {
	bool iso;
	// An original Xbox disc image.
	bool og;
	char path[560];
	char name[48];
	uint32_t title_id;
	int parts;
	bool zip;
	// A title update that is a file of its own.
	bool update;
	int entry;
	uint64_t bytes;
} QueueItem;
enum { QUEUE_MAX = 72 };
static QueueItem queue[QUEUE_MAX];
// The one being installed, while one is, is the first.
static int queue_count;
static bool queue_running;
static int queue_total, queue_done, queue_failed;

// Row i of the install list: the packages come first, then the disc images.
static bool inst_row_item(int row, QueueItem *out)
{
	memset(out, 0, sizeof *out);
	if (row >= 0 && row < god_count) {
		const GodPkg *const pkg = &god_pkgs[row];
		out->iso = false;
		snprintf(out->path, sizeof out->path, "%s", pkg->path);
		snprintf(out->name, sizeof out->name, "%.47s", pkg->name);
		out->title_id = pkg->title_id;
		out->bytes = pkg->bytes;
		out->update = pkg->update;
		return true;
	}
	if (row >= god_count && row - god_count < iso_count) {
		const IsoItem *const item = &iso_items[row - god_count];
		out->iso = true;
		out->og = item->og;
		snprintf(out->path, sizeof out->path, "%s", item->path);
		snprintf(out->name, sizeof out->name, "%s", item->name);
		out->parts = item->parts;
		out->zip = item->zip;
		out->entry = item->entry;
		out->bytes = item->bytes;
		return true;
	}
	return false;
}

// What the row is called in the list: the kind of file it is.
static const char *inst_tag(const QueueItem *item)
{
	return item->zip ? archive_tag(item->path) : item->iso ? (item->og ? "OG XBOX" : "ISO") : item->update ? "UPDATE" : "GOD";
}

// A row's whole name: a disc image or a zip's by its file's name; a package, whose file is a number, by the game's.
static const char *inst_full_name(int row)
{
	if (row < god_count)
		return god_pkgs[row].name;
	const IsoItem *const item = &iso_items[row - god_count];
	if (item->zip || !ends_with_nocase(item->file, ".iso.0"))
		return item->file;
	static char whole[sizeof item->file];
	snprintf(whole, sizeof whole, "%.*s", (int)strlen(item->file) - 2, item->file);
	return whole;
}

static int queue_index_of(const QueueItem *item)
{
	for (int i = 0; i < queue_count; i++)
		if (queue[i].iso == item->iso && queue[i].entry == item->entry && strcmp(queue[i].path, item->path) == 0)
			return i;
	return -1;
}

// Adds a row's game to the queue, or takes it out again; 1 if added, 0 if removed, -1 if it can't be (the one being installed, or
// a full queue).
static int queue_toggle(int row)
{
	QueueItem item;
	if (!inst_row_item(row, &item))
		return -1;
	const int at = queue_index_of(&item);
	if (at >= 0) {
		if (at == 0 && queue_running)
			return -1;
		for (int j = at; j + 1 < queue_count; j++)
			queue[j] = queue[j + 1];
		queue_count--;
		if (queue_running)
			queue_total--;
		return 0;
	}
	if (queue_count >= QUEUE_MAX)
		return -1;
	queue[queue_count++] = item;
	if (queue_running)
		queue_total++;
	return 1;
}

static void queue_start_head(void)
{
	const QueueItem *const item = &queue[0];
	snprintf(cur_name, sizeof cur_name, "%s", item->name);
	snprintf(cur_full, sizeof cur_full, "%s", item->name);
	// The list may have been searched again since the row was queued: the file's name is its own either way.
	if (item->iso && !item->zip) {
		const char *const slash = strrchr(item->path, '/');
		snprintf(cur_full, sizeof cur_full, "%.255s", slash ? slash + 1 : item->path);
		if (ends_with_nocase(cur_full, ".iso.0"))
			cur_full[strlen(cur_full) - 2] = 0;
	} else {
		for (int row = 0; row < god_count + iso_count; row++) {
			QueueItem other;
			if (inst_row_item(row, &other) && other.iso == item->iso && other.entry == item->entry && !strcmp(other.path, item->path))
				snprintf(cur_full, sizeof cur_full, "%.255s", inst_full_name(row));
		}
	}
	if (item->iso) {
		memset(&cur_iso, 0, sizeof cur_iso);
		snprintf(cur_iso.path, sizeof cur_iso.path, "%s", item->path);
		snprintf(cur_iso.name, sizeof cur_iso.name, "%s", item->name);
		cur_iso.parts = item->parts;
		cur_iso.zip = item->zip;
		cur_iso.entry = item->entry;
		cur_iso.bytes = item->bytes;
		install_kind = 1;
		iso_install_begin();
	} else {
		memset(&cur_pkg, 0, sizeof cur_pkg);
		snprintf(cur_pkg.path, sizeof cur_pkg.path, "%s", item->path);
		snprintf(cur_pkg.name, sizeof cur_pkg.name, "%s", item->name);
		cur_pkg.title_id = item->title_id;
		cur_pkg.bytes = item->bytes;
		cur_pkg.update = item->update;
		install_kind = 0;
		god_install_begin();
	}
}

static void queue_begin(void)
{
	if (queue_running || queue_count == 0 || god_state == GOD_COPYING)
		return;
	queue_total = queue_count;
	queue_done = 0;
	queue_failed = 0;
	queue_running = true;
	queue_start_head();
}

static void *addons_only_thread(void *argument)
{
	const int result = addons_install_title((uint32_t)(uintptr_t)argument);
	if (result == 0)
		snprintf(god_message, sizeof god_message, "Add-on content installed.");
	god_state = result == 0 ? GOD_DONE : result == -2 ? GOD_CANCELLED : GOD_FAILED;
	return NULL;
}

// Every frame: when the install in progress has ended, the next in the queue starts.
static void queue_pump(void)
{
	if (remote_addons && !install_busy()) {
		const uint32_t title_id = remote_addons;
		remote_addons = 0;
		snprintf(cur_name, sizeof cur_name, "Add-on content");
		snprintf(cur_full, sizeof cur_full, "Add-on content");
		install_kind = 0;
		god_cancel = false;
		addons_state = 0;
		god_message[0] = 0;
		god_total = god_done = 0;
		god_state = GOD_COPYING;
		pthread_t thread;
		if (pthread_create(&thread, NULL, addons_only_thread, (void *)(uintptr_t)title_id) == 0)
			(void)pthread_detach(thread);
		else
			god_state = GOD_FAILED;
	}
	if (!queue_running || god_state == GOD_COPYING)
		return;
	const int state = god_state;
	if (state == GOD_DONE) {
		games_forget();
		queue_done++;
	}
	else if (state == GOD_FAILED)
		queue_failed++;
	// The game is there even when its add-ons stopped short.
	if (state != GOD_DONE && addons_state == 2)
		games_forget();
	if (queue_count > 0) {
		for (int j = 0; j + 1 < queue_count; j++)
			queue[j] = queue[j + 1];
		queue_count--;
	}
	// A cancel is for the whole queue.
	if (state == GOD_CANCELLED)
		queue_count = 0;
	if (queue_count > 0)
		queue_start_head();
	else
		queue_running = false;
}

static bool install_busy(void)
{
	return queue_running || god_state == GOD_COPYING;
}

// How far the one being installed has got, 0 to 1, and how many wait behind it.
static float install_part(void)
{
	const uint64_t total = install_kind ? iso_progress.total : god_total;
	const uint64_t done = install_kind ? iso_progress.done : god_done;
	return total ? (float)((double)(done > total ? total : done) / (double)total) : 0.0f;
}

static int install_waiting(void)
{
	return queue_count > 1 ? queue_count - 1 : 0;
}

// Something installed (or failed to) with its window closed: the autoinstaller opens on how it went, once.
static bool install_unseen;

// While something is being installed the console must not go to sleep or switch itself off for lack of input: XAM's inactivity timer is
// reset (xam.xex ordinal 0x1A1, XamResetInactivity) every few seconds.
static void keep_awake(void)
{
	static uint32_t frames;
	static void (*reset)(void);
	static bool looked;
	if (!install_busy() && !apps_busy()) {
		frames = 0;
		return;
	}
	if (frames++ % 120 != 0)
		return;
	if (!looked) {
		looked = true;
		HANDLE xam = 0;
		void *address = NULL;
		if (XexGetModuleHandle("xam.xex", &xam) == 0 && NT_SUCCESS(XexGetProcedureAddress(xam, 0x1A1, &address)) && address)
			reset = (void (*)(void))address;
	}
	if (reset)
		reset();
}

// Whether something was installed and the dashboard needs to start again to show it.
static bool install_restartable(void)
{
	return !install_busy() && queue_done > 0;
}

// ---- the clock set from the internet, once, when asked for in the settings

// What the settings' row says of it, and whether it's being done.
static char time_note[48] = "";
static volatile bool time_syncing;
// NT time (100 ns since 1601) at the start of 1970, and the seconds from 1900, where NTP counts from, to 1970.
static const uint64_t NT_AT_1970 = 116444736000000000ULL;
static const uint64_t NTP_TO_1970 = 2208988800ULL;

static uint64_t monotonic_nt(void)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 10000000ULL + (uint64_t)now.tv_nsec / 100;
}

// Asks one NTP server for the time (SNTP: one datagram each way). On true, *nt is the time now, in NT's count.
static bool ntp_ask(const char *host, uint64_t *nt)
{
	struct addrinfo hints;
	memset(&hints, 0, sizeof hints);
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	struct addrinfo *res = NULL;
	if (getaddrinfo(host, "123", &hints, &res) != 0 || !res) {
		xsdk_log_write("time: can't resolve %s", host);
		return false;
	}
	const int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
	bool good = false;
	if (s >= 0) {
		const struct timeval timeout = { .tv_sec = 3, .tv_usec = 0 };
		(void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
		// Version 4, a client's request. The server hands back the eight bytes sent as the transmit time: an answer without them
		// isn't an answer to this request.
		uint8_t request[48] = { 0x23 }, answer[48];
		const uint64_t sent = monotonic_nt();
		for (int i = 0; i < 8; i++)
			request[40 + i] = (uint8_t)(sent >> (56 - 8 * i));
		if (connect(s, res->ai_addr, res->ai_addrlen) == 0 && send(s, request, sizeof request, 0) == (ssize_t)sizeof request &&
			recv(s, answer, sizeof answer, 0) == (ssize_t)sizeof answer) {
			const uint64_t took = monotonic_nt() - sent;
			uint32_t seconds = 0, fraction = 0;
			for (int i = 0; i < 4; i++) {
				seconds = seconds << 8 | answer[40 + i];
				fraction = fraction << 8 | answer[44 + i];
			}
			// A server's answer (mode 4), from one that is itself synchronised (a leap indicator under 3, a stratum of 1 to 15).
			if ((answer[0] & 7) == 4 && (answer[0] >> 6) != 3 && answer[1] >= 1 && answer[1] <= 15 && seconds != 0 &&
				!memcmp(answer + 24, request + 40, 8)) {
				// NTP's count starts again in 2036.
				const uint64_t since_1900 = seconds + (seconds < 0x80000000u ? 0x100000000ULL : 0);
				// Half the way there and back has passed since the server answered.
				*nt = NT_AT_1970 + (since_1900 - NTP_TO_1970) * 10000000ULL + ((uint64_t)fraction * 10000000ULL >> 32) + took / 2;
				good = true;
			}
		}
		if (!good)
			xsdk_log_write("time: no good answer from %s (errno %d)", host, errno);
		close(s);
	}
	freeaddrinfo(res);
	return good;
}

// Sets the console's clock (UTC): NtSetSystemTime, xboxkrnl.exe ordinal 0xF9.
static bool console_set_time(uint64_t nt)
{
	HANDLE kernel = 0;
	void *address = NULL;
	if (XexGetModuleHandle("xboxkrnl.exe", &kernel) != 0 || !NT_SUCCESS(XexGetProcedureAddress(kernel, 0xF9, &address)) || !address) {
		xsdk_log_write("time: NtSetSystemTime isn't there");
		return false;
	}
	NTSTATUS (*const set)(const uint64_t *, uint64_t *) = (NTSTATUS (*)(const uint64_t *, uint64_t *))address;
	uint64_t before = 0, after = 0;
	const NTSTATUS status = set(&nt, &before);
	KeQuerySystemTime(&after);
	const int64_t moved = ((int64_t)nt - (int64_t)before) / 10000000;
	xsdk_log_write("time: NtSetSystemTime returned 0x%08X, the clock was %lld seconds out", (unsigned)status, (long long)moved);
	// The clock has to read what it was set to, give or take five seconds.
	const int64_t off = (int64_t)after - (int64_t)nt;
	return NT_SUCCESS(status) && off > -50000000 && off < 50000000;
}

// game:\boot.id holds when the console was turned on, by the clock (first_start_since_boot). Setting the clock moves that,
// so it is written again, or the next start would be taken for the first one and restart itself.
static void keep_boot_id(void)
{
	const int fd = open("game:/boot.id", O_WRONLY | O_TRUNC);
	if (fd < 0)
		return;
	struct timespec up = { 0, 0 };
	(void)clock_gettime(CLOCK_MONOTONIC, &up);
	char text[32];
	const int length = snprintf(text, sizeof text, "%lld\n", (long long)time(NULL) - (long long)up.tv_sec);
	(void)write(fd, text, (size_t)length);
	close(fd);
}

// argument: how many rounds of the servers to try, five seconds apart; at the dashboard's start the network may not be up.
static void *time_sync_thread(void *argument)
{
	static const char *const servers[] = { "time.google.com", "pool.ntp.org", "time.cloudflare.com" };
	uint64_t nt = 0;
	bool got = false;
	for (unsigned round = (unsigned)(uintptr_t)argument; round > 0 && !got; round--) {
		for (size_t i = 0; i < sizeof servers / sizeof servers[0] && !got; i++)
			got = ntp_ask(servers[i], &nt);
		if (!got && round > 1)
			(void)xsdk_thread_sleep(5000);
	}
	if (!got) {
		snprintf(time_note, sizeof time_note, "No time server answered");
	} else if (!console_set_time(nt)) {
		snprintf(time_note, sizeof time_note, "The clock couldn't be set");
	} else {
		keep_boot_id();
		const time_t now = time(NULL);
		const struct tm *const local = localtime(&now);
		char text[16] = "";
		if (local)
			strftime(text, sizeof text, "%H:%M", local);
		snprintf(time_note, sizeof time_note, "Synced, %s", text);
	}
	time_syncing = false;
	return NULL;
}

static void time_sync_start(unsigned rounds)
{
	if (time_syncing)
		return;
	time_syncing = true;
	snprintf(time_note, sizeof time_note, "Syncing...");
	pthread_t thread;
	if (pthread_create(&thread, NULL, time_sync_thread, (void *)(uintptr_t)rounds) == 0) {
		(void)pthread_detach(thread);
	} else {
		time_syncing = false;
		snprintf(time_note, sizeof time_note, "Couldn't start");
	}
}

static void time_sync_begin(void)
{
	time_sync_start(1);
}

// A console that was without power starts with its clock in 2005, which also upsets "Last launched" and play times. A
// clock before 2026 is certainly wrong, so it is set from the internet without being asked.
static void time_sync_if_lost(void)
{
	static const time_t EARLIEST = 1767225600; // 1 January 2026
	if (time(NULL) < EARLIEST) {
		xsdk_log_write("time: the clock is behind; setting it from the internet");
		time_sync_start(12);
	}
}

static int tr_setting_items(FlyItem *out);

// The rows of a settings tile's page; returns how many.
static int fly_items(int cat, FlyItem *out, bool pad_connected, bool confirming)
{
	(void)confirming;
	if (cat == 1 && bt_sub && !fly_drawing_page)
		cat = 22;
	if (cat == 0 && pad_sub && !fly_drawing_page)
		cat = PAD_PAGE;
	switch (cat) {
	case 0:
		fly_set(&out[0], "USB controller driver", "On",
			"Use DualShock, DualSense and other USB controllers, through the driver built into the dashboard.", 0,
			ICON_CONTROLLER);
		fly_set(&out[1], "Controller 1", pad_connected ? "Connected" : "Not connected",
			"Whether a controller is connected to the first port.", 0, ICON_CONTROLLER);
		fly_set(&out[2], "Button style", pad_playstation ? "DualShock" : "Xbox",
			"Show the buttons as Xbox ones (A, B, X, Y) or as DualShock ones (cross, circle, square, triangle).",
			0, ICON_CONTROLLER);
		fly_set(&out[3], "Controller test", "",
			"Press every button, move the sticks and pull the triggers, and see them on a drawing of the controller. The triggers also make it vibrate: the left one the strong motor, the right one the weak.",
			0, ICON_CONTROLLER);
		bt_poll();
		for (int i = 0; i < sony_count; i++) {
			char name[24], label[40];
			pad_name(&sony_pads[i], name, sizeof name);
			snprintf(label, sizeof label, "%s settings", name);
			fly_set(&out[4 + i], label, FLY_DEEPER, sony_pads[i].ds5 ?
				"This DualSense's light, and its speaker." : "This DualShock's light.", 0, ICON_CONTROLLER);
		}
		return 4 + sony_count;
	case PAD_PAGE: {
		int colour, level;
		light_of(pad_open.id, &colour, &level);
		fly_set(&out[0], "Light colour", light_names[colour], "The colour of the controller's light.",
			light_swatches[colour], ICON_PALETTE);
		fly_set(&out[1], "Light brightness", level_names[level],
			"How bright the controller's light is. Disabled turns its lights off.", 0, ICON_PALETTE);
		if (!pad_open.ds5)
			return 2;
		fly_set(&out[2], "Controller speaker", ds_speaker == 2 ? "USB only" : ds_speaker == 1 ? "USB and Bluetooth" : "Off",
			"Play the console's sound through the DualSense's speaker. USB only keeps the sound off Bluetooth, which keeps the controls quicker; headphones then work on the cable only. Off leaves the speaker silent, and headphones in the controller still work. Click the right side of the touchpad for louder, the left side for quieter: the speaker and the headphones each keep their own volume.",
			0, ICON_SPEAKER);
		return 3;
	}
	case LIGHT_COLOUR_PAGE:
	case LIGHT_LEVEL_PAGE: {
		int colour, level;
		light_of(pad_open.id, &colour, &level);
		if (cat == LIGHT_COLOUR_PAGE) {
			for (int i = 0; i < LIGHT_COLOURS; i++)
				fly_set(&out[i], light_names[i], i == colour ? "Current" : "", "", light_swatches[i], -1);
			return LIGHT_COLOURS;
		}
		for (int i = 0; i < LIGHT_LEVELS; i++)
			fly_set(&out[i], level_names[i], i == level ? "Current" : "", "", 0, ICON_PALETTE);
		return LIGHT_LEVELS;
	}
	case SPEAKER_PAGE:
		fly_set(&out[0], "USB only", ds_speaker == 2 ? "Current" : "", "The sound goes to the controller on a USB cable only. Nothing is sent over Bluetooth, so the controls are quicker.", 0, ICON_SPEAKER);
		fly_set(&out[1], "USB and Bluetooth", ds_speaker == 1 ? "Current" : "", "The sound goes to the controller on a USB cable, and over Bluetooth too.", 0, ICON_SPEAKER);
		fly_set(&out[2], "Off", ds_speaker == 0 ? "Current" : "", "The speaker stays silent. Headphones in the controller still work.", 0, ICON_SPEAKER);
		return 3;
	case 21:
		return 0;
	case 1: {
		char ftp[72] = "Starting...";
		if (ftp_is_up()) {
			struct in_addr address;
			if (xsdk_net_address(&address) == 0) {
				const uint8_t *a = (const uint8_t *)&address.s_addr;
				snprintf(ftp, sizeof ftp, "ftp://%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
			} else {
				snprintf(ftp, sizeof ftp, "Port 21");
			}
		}
		fly_set(&out[0], net_linked && net_wireless ? "Wi-Fi" : "Ethernet",
			net_linked ? "Connected" : "No cable", "Whether the network has a link, by cable or wireless.", 0,
			net_linked && net_wireless ? ICON_WIFI : ICON_ETHERNET);
		{
	char ftp_value[72];
	if (ftp_is_up())
		snprintf(ftp_value, sizeof ftp_value, "%s\nUser xbox   Password xbox", ftp);
	else
		snprintf(ftp_value, sizeof ftp_value, "%s", ftp);
	fly_set(&out[1], "FTP server", ftp_value, "Copy files to and from the console from your PC, with any FTP program.", 0, ICON_SERVER);
}
		bt_poll();
		fly_set(&out[2], "Bluetooth", FLY_DEEPER,
			"Bluetooth controllers by USB dongle: turn it on, choose the dongle, and connect DualShock and DualSense controllers.", 0,
			ICON_BLUETOOTH);
		return 3;
	}
	case 22: {
		bt_poll();
		char device[16];
		if (bt_vid)
			snprintf(device, sizeof device, "%04X:%04X", (unsigned)bt_vid, (unsigned)bt_pid);
		else
			snprintf(device, sizeof device, "None chosen");
		// The status is in this row's description: what the driver is doing, the dongle's address and version, and what went wrong.
		char status[224];
		snprintf(status, sizeof status, "Status: %s.%s%s%s%s%s%s", bt_state, bt_address[0] ? " Address " : "", bt_address,
			bt_version[0] ? ". " : "", bt_version, bt_note[0] ? ". " : "", bt_note);
		fly_set(&out[0], "Bluetooth", bt_enabled ? "On" : "Off", status, 0, ICON_BLUETOOTH);
		fly_set(&out[1], "Dongle", device,
			"The dongle Bluetooth uses. With Bluetooth on, plug the dongle in so it's found, then pick it from the list.", 0,
			ICON_BLUETOOTH);
		fly_set(&out[2], "Controllers", !strcmp(bt_scan, "idle") ? "" : bt_scan,
			"Search for controllers nearby and list them. Put the controller in pairing mode first: PS and Share (DualShock 4) or PS and Create (DualSense) until the light flashes quickly.",
			0, ICON_BLUETOOTH);
		return 3;
	}
	case 2: {
		char volume[16];
		snprintf(volume, sizeof volume, "%d%%", sound_volume);
		fly_set(&out[0], "Sound effects", sound_on ? "On" : "Off",
			"Play short sounds as you move around the dashboard.", 0, ICON_SPEAKER);
		fly_set(&out[1], "Volume", volume,
			"How loud the sound effects are.", 0, ICON_SPEAKER);
		return 2;
	}
	case 3: {
		const int preset = current_preset();
		fly_set(&out[0], "Presets", preset >= 0 ? presets[preset].name : "Custom",
			"Ready-made looks that set the tile colour and the background together.", 0, ICON_PALETTE);
		fly_set(&out[1], "Tile colour", accent_names[accent_index],
			"The colour of the chosen tile's border, the highlights and the icons.",
			accent_color, -1);
		fly_set(&out[2], "Background", bg_names[bg_index],
			"The colours behind everything.",
			mix_color(theme.grad_top ? theme.grad_top : theme.bg, theme.grad_bottom ? theme.grad_bottom : theme.bg, 0.5f), -1);
		return 3;
	}
	case 9:
		for (int i = 0; i < (int)game_count && i < FLY_MAX; i++)
			fly_set(&out[i], games[i].name, "", "A picture for this game.", 0, -1);
		return game_count ? (int)game_count : 0;
	case 10:
		for (int i = 0; i < br_count; i++)
			fly_set(&out[i], br_entries[i].name,
				br_entries[i].kind == BR_DIR || br_entries[i].kind == BR_DRIVE ? "Open" : "",
				br_entries[i].kind == BR_SELECT ? "Look for games and disc images in the folder that is open." : "", 0,
				br_entries[i].kind == BR_FILE ? ICON_IMAGE : br_entries[i].kind == BR_SELECT ? ICON_HOME : br_entries[i].kind == BR_LIVE ? ICON_IMAGE : ICON_ALBUMS);
		return br_count;
	case 7:
		for (int i = 0; i < (int)ACCENT_COUNT; i++)
			fly_set(&out[i], accent_names[i], i == accent_index ? "Current" : "",
				"Use this colour for the tile borders, the highlights and the icons.", accent_choices[i], -1);
		return (int)ACCENT_COUNT;
	case 8:
		for (int i = 0; i < (int)BG_COUNT; i++)
			fly_set(&out[i], bg_names[i], i == bg_index ? "Current" : "",
				"Use this background, with the panel colours that go with it.",
				mix_color(bg_themes[i]->grad_top ? bg_themes[i]->grad_top : bg_themes[i]->bg,
					bg_themes[i]->grad_bottom ? bg_themes[i]->grad_bottom : bg_themes[i]->bg, 0.5f), -1);
		return (int)BG_COUNT;
	case 6:
		for (int i = 0; i < (int)PRESET_COUNT; i++)
			fly_set(&out[i], presets[i].name, i == current_preset() ? "Current" : "",
				"Use this preset: its tile colour and its background.", accent_choices[presets[i].accent], -1);
		return (int)PRESET_COUNT;
	case 4:
		fly_set(&out[0], "Rescan games", "",
			"Look for games on the hard drive again. The dashboard restarts to do it.", 0, ICON_ALBUMS);
		fly_set(&out[1], "Download missing covers", cover_thread_busy ? "Downloading..." : "",
			"Download the cover art that's still missing for your games.", 0, ICON_IMAGE);
		return 2;
	case 18: {
		bt_poll();
		int n = 0;
		// The controllers that are connected or connecting come first.
		for (int i = 0; i < bt_link_count; i++, n++) {
			char label[64], value[32];
			snprintf(label, sizeof label, "%.40s", bt_links[i].name[0] ? bt_links[i].name : bt_links[i].address);
			snprintf(value, sizeof value, "%s", !strcmp(bt_links[i].stage, "connected") ? "Connected" : bt_links[i].stage);
			if (value[0] >= 'a' && value[0] <= 'z')
				value[0] = (char)(value[0] - 32);
			fly_dots(value, sizeof value);
			fly_set(&out[n], label, value, "", 0, ICON_CONTROLLER);
		}
		// The pads on a cable come next: A on one connects it by Bluetooth once the cable is out.
		bool failure_shown = false;
		int usb[4];
		const int usb_count = bt_usb_rows(usb, 4);
		for (int u = 0; u < usb_count && n < 12; u++) {
			const SonyPad *const pad = &sony_pads[usb[u]];
			char label[40], address[18], value[72];
			pad_name(pad, label, sizeof label);
			bt_pad_address(pad, address, sizeof address);
			const bool failed = bt_failure[0] && !strcmp(bt_failure_for, address);
			failure_shown = failure_shown || failed;
			snprintf(value, sizeof value, "%.60s", failed ? bt_failure : "USB");
			fly_dots(value, sizeof value);
			fly_set(&out[n++], label, value, "", 0, ICON_CONTROLLER);
		}
		// Then what the search found, and A pairs with it. Why the last try with one failed is said at the right of its row.
		for (int i = 0; i < bt_dev_count && n < 12; i++) {
			if (bt_found_is_linked(i))
				continue;
			char label[64], value[72];
			snprintf(label, sizeof label, "%.40s", bt_devs[i].name[0] ? bt_devs[i].name : bt_devs[i].address);
			const bool failed = bt_failure[0] && !strcmp(bt_failure_for, bt_devs[i].address);
			failure_shown = failure_shown || failed;
			snprintf(value, sizeof value, "%.60s", failed ? bt_failure : bt_device_kind(&bt_devs[i]));
			fly_dots(value, sizeof value);
			fly_set(&out[n++], label, value, "", 0, bt_is_gamepad(bt_devs[i].class_of_device) ? ICON_CONTROLLER : ICON_BLUETOOTH);
		}
		// A controller that failed and isn't in the list (it stopped answering the search): its own row, with the address.
		if (bt_failure[0] && !failure_shown && n < 12) {
			char value[72];
			snprintf(value, sizeof value, "%.60s", bt_failure);
			fly_dots(value, sizeof value);
			fly_set(&out[n++], bt_failure_for[0] ? bt_failure_for : "Bluetooth", value, "", 0, ICON_CONTROLLER);
		}
		const bool busy = !strcmp(bt_scan, "searching") || !strcmp(bt_scan, "naming");
		if (n == 0) {
			fly_set(&out[0], busy ? "Looking for controllers" : "Nothing found: is it in pairing mode?", "", "", 0, -1);
			n = 1;
		}
		return n;
	}
	case 17: {
		BtDongle dongles[8];
		const int count = bt_dongles(dongles, 8);
		for (int i = 0; i < count; i++) {
			char label[40], value[24];
			snprintf(label, sizeof label, "%s Bluetooth dongle", bt_vendor(dongles[i].vid));
			if (dongles[i].vid == bt_vid && dongles[i].pid == bt_pid)
				snprintf(value, sizeof value, "Chosen");
			else
				snprintf(value, sizeof value, "%04X:%04X", dongles[i].vid, dongles[i].pid);
			fly_set(&out[i], label, value, "", 0, ICON_BLUETOOTH);
		}
		const char *const refresh_note = "Look for the dongle again, as if it was plugged in again. Needs Bluetooth on.";
		if (count == 0) {
			fly_set(&out[0], "No dongle found yet", "", "", 0, -1);
			fly_set(&out[1], "Refresh", "", refresh_note, 0, ICON_BLUETOOTH);
			return 2;
		}
		fly_set(&out[count], "Use no dongle", bt_vid ? "" : "Chosen", "", 0, -1);
		fly_set(&out[count + 1], "Refresh", "", refresh_note, 0, ICON_BLUETOOTH);
		return count + 2;
	}
	case 20:
		fly_set(&out[0], "Turn Bluetooth off", "", "The connected controllers stop working until Bluetooth is turned on again.", 0, ICON_BLUETOOTH);
		fly_set(&out[1], "Keep it on", "", "", 0, ICON_CHECK);
		return 2;
	case 23:
fly_set(&out[0], "Turn off now", "", "Switches the console off. Anything open is closed.", 0, ICON_POWER);
fly_set(&out[1], "Cancel", "", "", 0, ICON_HOME);
return 2;
case 19:
fly_set(&out[0], "Reboot now", "", "Restarts the console. Anything open is closed.", 0, ICON_POWER);
		fly_set(&out[1], "Cancel", "", "", 0, ICON_HOME);
		return 2;
	case 15: {
		char label[64];
		char shown[40];
		fit_name(games[detail_game].name, 28, shown, sizeof shown);
		snprintf(label, sizeof label, games[detail_game].shortcut ? "Remove %s" : "Delete %s", shown);
		fly_set(&out[0], label, "", games[detail_game].shortcut ? "Takes its tile off the grid. Its files stay." :
			"Removes its files from the hard drive. This can't be undone.", 0, games[detail_game].shortcut ? ICON_REMOVE : ICON_TRASH);
		fly_set(&out[1], "Keep it", "", "", 0, ICON_HOME);
		return 2;
	}
	case 14:
		fly_set(&out[0], "External drives", god_usb_text, "Look on the USB drives.", 0, ICON_ALBUMS);
		fly_set(&out[1], "Internal hard drive", "", "Look in the hard drive's folders, apart from the system's own.", 0, ICON_HOME);
		fly_set(&out[2], "Load exFAT driver", exfat_status, "Lets the console read drives formatted exFAT, so large disc images fit. Load it, then plug the drive in again.", 0, ICON_FOLDER);
		fly_set(&out[3], "Choose a folder", search_root[0] ? "Chosen" : "", "Look for games and disc images in a folder of your own, on any drive.", 0, ICON_FOLDER);
		return 4;
	case 11: {
		const int total = god_count + iso_count;
		if (total == 0) {
			if (god_scanning) {
				fly_set(&out[0], "Searching...", "", "", 0, -1);
				return 1;
			}
			for (int i = 0; i < god_note_count; i++)
				fly_set(&out[i], god_notes[i], "", "", 0, -1);
			if (god_note_count == 0)
				fly_set(&out[0], "No games found", "", "", 0, -1);
			return god_note_count ? god_note_count : 1;
		}
		for (int i = 0; i < total && i < FLY_MAX; i++) {
			QueueItem item;
			(void)inst_row_item(i, &item);
			char size[24], value[48];
			format_size(item.bytes, size, sizeof size);
			const int at = queue_index_of(&item);
			char extra[24] = "";
			if (item.iso && iso_items[i - god_count].disc)
				snprintf(extra, sizeof extra, "  Disc %d", iso_items[i - god_count].disc);
			else if (!item.iso && god_pkgs[i].discs > 1)
				snprintf(extra, sizeof extra, "  %d discs", god_pkgs[i].discs);
			if (at == 0 && queue_running)
				snprintf(value, sizeof value, "Installing%c", FLY_DOTS_MARK);
			else if (at >= 0)
				snprintf(value, sizeof value, "%s  Queued %d", inst_tag(&item), queue_running ? at : at + 1);
			else
				snprintf(value, sizeof value, "%s%s  %s%s", inst_tag(&item), extra, size,
					(item.iso ? iso_items[i - god_count].installed : god_pkgs[i].installed) ? "  Installed" : "");
			fly_set(&out[i], item.name, value, "", 0, at >= 0 ? ICON_CHECK : item.iso ? ICON_DISC : ICON_ALBUMS);
			static char whole[FLY_MAX][256];
			snprintf(whole[i % FLY_MAX], sizeof whole[0], "%.255s", inst_full_name(i));
			out[i].full = whole[i % FLY_MAX];
		}
		return total < FLY_MAX ? total : FLY_MAX;
	}
	case 13:
		return 0;
	case HIDE_PAGE:
		fly_set(&out[0], is_hidden(hide_tile) ? "Show on the apps page" : "Hide from the apps page", "", "", 0, ICON_HIDE);
		fly_set(&out[1], "Cancel", "", "", 0, ICON_HOME);
		return 2;
	case BUTTONS_PAGE:
		fly_set(&out[0], "Xbox", !pad_playstation ? "Current" : "", "A, B, X and Y.", 0, ICON_CONTROLLER);
		fly_set(&out[1], "DualShock", pad_playstation ? "Current" : "", "Cross, circle, square and triangle.", 0, ICON_CONTROLLER);
		return 2;
	case VOLUME_PAGE:
		for (int i = 0; i <= 10; i++) {
			char step[8];
			snprintf(step, sizeof step, "%d%%", i * 10);
			fly_set(&out[i], step, sound_volume == i * 10 ? "Current" : "", "How loud the sound effects are.", 0, ICON_SPEAKER);
		}
		return 11;
	case TORRENT_PAGE:
		return tr_setting_items(out);
	case WARN_PAGE: {
		static const char *const go[] = { "", "Cancel it and start the game", "Cancel it and start the program", "Cancel it and reboot",
			"Cancel it and turn off", "Cancel it and restart", "Cancel it and open stock", "Cancel it and leave", "Cancel it and delete" };
		char waiting[24] = "";
		if (install_waiting() > 0)
			snprintf(waiting, sizeof waiting, "%d queued too", install_waiting());
		fly_set(&out[0], go[guard_asked], waiting, "", 0, guard_asked == GUARD_REBOOT || guard_asked == GUARD_POWEROFF ? ICON_POWER :
			guard_asked == GUARD_LAUNCH || guard_asked == GUARD_XEX ? ICON_PLAY : guard_asked == GUARD_DELETE ? ICON_TRASH : ICON_HOME);
		fly_set(&out[1], "Keep installing", "", "", 0, ICON_INSTALL);
		return 2;
	}
	default:
		fly_set(&out[0], "Restart dashboard", "", "Start the dashboard again.", 0, ICON_HOME);
		fly_set(&out[1], "Open the stock dashboard", stock_note,
			"Start the Microsoft dashboard this once. The console starts this dashboard again the next time.", 0, ICON_HOME);
		fly_set(&out[2], "Sync the time", time_note,
			"Set the console's clock from an internet time server, once. The time zone stays as the console has it.", 0, ICON_SERVER);
		fly_set(&out[3], "Logging", logging_on() ? "On" : "Off",
			"Write log files, which help to find faults. Off writes none, by the dashboard or its drivers. Logs already written are kept.",
			0, ICON_FOLDER);
		if (debuglink_there)
			fly_set(&out[4], "Debugging plugin",
				debuglink_off ? (remote_on ? "Off after a reboot" : "Off") : (remote_on ? "On" : "On after a restart"),
				"Lets one computer on your network read and write the console's files and restart it. Once loaded it stays until the console is rebooted.",
				0, ICON_SERVER);
		// These two stay at the bottom.
		fly_set(&out[reboot_row()], "Reboot console", "", "Restart the whole console. A menu asks first.", 0, ICON_POWER);
		fly_set(&out[reboot_row() + 1u], "Turn off console", "", "Switch the console off. A menu asks first.", 0, ICON_POWER);
		return (int)reboot_row() + 2;
	}
}
// The Microsoft dashboard, once: Config.ini keeps naming this one, so the next start comes back here.
static void stock_start(void)
{
	xsdk_log_write("dash: the stock dashboard was asked for, for this once");
	write_startup_count(0);
	stock_note[0] = 0;
	apps_shutdown();
	if (xsdk_launch("\\Device\\Flash\\dash.xex", NULL, 0) != 0) {
		xsdk_log_write("dash: the stock dashboard didn't start, errno %d", errno);
		snprintf(stock_note, sizeof stock_note, "Couldn't start it (error %d)", errno);
	}
}

// What A does on a flyout's row; true if the dashboard is to be left (it starts again, or the stock one starts).
static bool fly_activate(int cat, int index, bool *confirming)
{
	(void)confirming;
	if (cat == 1 && bt_sub)
		cat = 22;
	switch (cat) {
	case 0:
		return false;
	case LIGHT_COLOUR_PAGE:
	case LIGHT_LEVEL_PAGE: {
		int colour, level;
		light_of(pad_open.id, &colour, &level);
		light_set(pad_open.id, cat == LIGHT_COLOUR_PAGE ? index : colour, cat == LIGHT_LEVEL_PAGE ? index : level);
		return false;
	}
	case SPEAKER_PAGE:
		ds_speaker = index == 0 ? 2 : index == 1 ? 1 : 0;
		if (ds_speaker == 0) {
			(void)unlink("game:/bluetooth_speaker.txt");
		} else {
			const int sfd = open("game:/bluetooth_speaker.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
			if (sfd >= 0) {
				if (ds_speaker == 2)
					(void)!write(sfd, "u", 1);
				close(sfd);
			}
		}
		return false;
	case BUTTONS_PAGE:
		pad_playstation = index == 1;
		save_buttons();
		return false;
	case VOLUME_PAGE:
		sound_volume = index * 10;
		sfx_set_volume(sound_volume);
		sfx_play(SFX_MOVE);
		save_sound();
		return false;
	case 2:
		if (index == 0) {
			sound_on = !sound_on;
			if (sound_on)
				(void)sfx_init();
			else
				sfx_close();
		}
		save_sound();
		return false;
	case 7:
		set_accent(index);
		save_accent();
		return false;
	case 8:
		set_background(index);
		save_accent();
		return false;
	case 6:
		set_accent(presets[index].accent);
		set_background(presets[index].bg);
		save_accent();
		return false;
	case 1:
		return false;
	case 22:
		if (index == 0)
			bt_toggle();
		return false;
	case 4:
		if (index == 0) {
			xsdk_log_write("dash: a rescan was asked for");
			games_forget();
			mark_user_restart();
			write_startup_count(0);
			return true;
		}
		refresh_covers();
		return false;
	case 5:
		if (index == 3) {
			(void)logging_set(!logging_on());
			return false;
		}
		if (index == 2) {
			time_sync_begin();
			return false;
		}
		if (index == 4 && debuglink_there) {
			if (debuglink_off) {
				debuglink_off = unlink("game:/nodebug.txt") != 0;
			} else {
				const int fd = open("game:/nodebug.txt", O_WRONLY | O_CREAT, 0666);
				if (fd >= 0) {
					close(fd);
					debuglink_off = true;
				}
			}
			return false;
		}
		if (index >= 4)
			return false;
		if (index == 0) {
			xsdk_log_write("dash: a restart was asked for");
			mark_user_restart();
			boot_log("exit: a restart was asked for in the settings");
			write_startup_count(0);
			return true;
		}
		stock_start();
		return false;
	default:
		return false;
	}
}

// A settings tile's page: the list of its rows at the left, the chosen one in the accent, and a grey panel at its right
// that says what the chosen row does and what it's set to. The window is nine tenths of the size it was and its words
// 93 hundredths; it has no title of its own, as the settings' tabs at the top name the page.
static void draw_settings_page_for(int page, uint32_t forced_sel)
{
	enum { LIST_W = 441, DESC_W = 441, PANEL_H = 468, SET_ROW = 50, BANDS = 24, ICON_PX = 27, PAGE_TOP = 138 };
	static const float TEXT = 0.93f;
	if (g_alpha < 0.01f || PAGE_TOP + g_dy >= (int32_t)screen_h || PAGE_TOP + PANEL_H + g_dy <= 0)
		return;
	FlyItem items[FLY_MAX];
	fly_drawing_page = true;
	const int count = fly_items(page, items, ui_pad_connected, ui_confirming);
	fly_drawing_page = false;
	// While a choice menu is open over the colours page, the row it was opened from stays chosen here.
	const uint32_t shown_sel = forced_sel != 0xFFFFFFFFu ? forced_sel : flyout == LIGHT_COLOUR_PAGE ? 0u : flyout == LIGHT_LEVEL_PAGE ? 1u : flyout == SPEAKER_PAGE ? 2u : flyout == WARN_PAGE ? guard_back_sel : flyout == BUTTONS_PAGE ? 2u : flyout == VOLUME_PAGE ? 1u : flyout == 17 ? 1u : flyout == 18 ? 2u : flyout == 19 ? reboot_row() : flyout == 23 ? reboot_row() + 1u : flyout == 20 ? 0u : flyout == 21 ? 3u : flyout >= 9 ? 2u : flyout >= 6 ? (uint32_t)(flyout - 6) : fly_sel;
	const uint32_t chosen = shown_sel < (uint32_t)count ? shown_sel : 0;
	const int32_t x0 = ((int32_t)screen_w - LIST_W - DESC_W) / 2, y0 = PAGE_TOP;
	rect(x0, y0, LIST_W, PANEL_H, COLOR_ROW_BG);
	// A page with more rows than fit keeps the same panel and scrolls: the chosen row is kept in view, and the list glides to it.
	enum { VISIBLE_ROWS = PANEL_H / SET_ROW };
	// Each page keeps its own scroll, so that two pages can be drawn while one changes to the other.
	float scroll_rows = scroll_rows_of[page], scroll_target = scroll_target_of[page];
	if ((float)chosen < scroll_target)
		scroll_target = (float)chosen;
	if ((float)chosen > scroll_target + (float)(VISIBLE_ROWS - 1))
		scroll_target = (float)chosen - (float)(VISIBLE_ROWS - 1);
	const float scroll_max = count > VISIBLE_ROWS ? (float)(count - VISIBLE_ROWS) : 0.0f;
	if (scroll_target > scroll_max)
		scroll_target = scroll_max;
	if (scroll_target < 0.0f)
		scroll_target = 0.0f;
	scroll_rows += (scroll_target - scroll_rows) * 0.3f;
	if (fabsf(scroll_target - scroll_rows) < 0.01f)
		scroll_rows = scroll_target;
	scroll_rows_of[page] = scroll_rows;
	scroll_target_of[page] = scroll_target;
	clip_begin(x0 + g_dx, y0 + g_dy, LIST_W, PANEL_H);
	for (int i = 0; i < count; i++) {
		const int32_t y = y0 + (int32_t)(((float)i - scroll_rows) * (float)SET_ROW);
		if (y + SET_ROW < y0 || y > y0 + PANEL_H)
			continue;
		const bool on = (uint32_t)i == chosen;
		const uint32_t ink = on ? 0xFFFFFFFF : theme.row_text;
		rect(x0, y, LIST_W, SET_ROW - 1, on ? sel_fill(SEL_SETTINGS, accent_dark()) : COLOR_ROW_BG);
		rect(x0, y + SET_ROW - 1, LIST_W, 1, theme.row_line);
		int32_t tx = x0 + 18;
		if (items[i].swatch) {
			rect(x0 + 18, y + 14, 22, 22, items[i].swatch);
			tx += 36;
		} else if (items[i].icon >= 0) {
			icon_draw(items[i].icon, x0 + 18, y + (SET_ROW - ICON_PX) / 2, ICON_PX, ICON_PX, ink);
			tx += ICON_PX + 14;
		}
		txt_scaled(tx, y + 32, FONT_MEDIUM, TEXT, ink, items[i].label);
		if (items[i].value[0] == 1) {
			// A chevron, two lines meeting at the bottom, in place of a value: this row opens a page of its own.
			const int32_t chev_x = x0 + LIST_W - 34, chev_y = y + SET_ROW / 2 - 4;
			const uint32_t chevron_color = on ? 0xFFFFFFFF : theme.row_text;
			for (int k = 0; k <= 8; k++) {
				rect(chev_x + k, chev_y + k, 2, 2, chevron_color);
				rect(chev_x + 16 - k, chev_y + k, 2, 2, chevron_color);
			}
			continue;
		}
		char first_line[72];
		snprintf(first_line, sizeof first_line, "%s", items[i].value);
		for (char *c = first_line; *c; c++)
			if (*c == '\n') {
				*c = 0;
				break;
			}
		const int32_t vw = font_ready() ? font_width_scaled(FONT_SMALL, TEXT, first_line) : text_width(FONT_SMALL, first_line);
		if (first_line[0] && vw < 171)
			txt_scaled(x0 + LIST_W - 18 - vw, y + 29, FONT_SMALL, TEXT,
				on ? 0xFFFFFFFF : mix_color(theme.row_text, COLOR_ROW_BG, 0.4f), first_line);
	}
	clip_end();
	if (count > VISIBLE_ROWS) {
		// A thin bar at the list's edge: where the visible rows are in the whole list.
		const int32_t track = PANEL_H - 12;
		const int32_t thumb = track * VISIBLE_ROWS / count;
		const int32_t at = (int32_t)((float)(track - thumb) * (scroll_max > 0.0f ? scroll_rows / scroll_max : 0.0f));
		rect(x0 + LIST_W - 6, y0 + 6, 3, track, mix_color(COLOR_ROW_BG, 0xFFFFFFFF, 0.08f));
		rect(x0 + LIST_W - 6, y0 + 6 + at, 3, thumb, mix_color(accent_color, 0xFFFFFFFF, 0.2f));
	}
	for (int b = 0; b < BANDS; b++) {
		const int32_t ya = y0 + PANEL_H * b / BANDS, yb = y0 + PANEL_H * (b + 1) / BANDS;
		rect(x0 + LIST_W, ya, DESC_W, yb - ya, mix_color(theme.desc_top, theme.desc_bottom, (float)b / (BANDS - 1)));
	}
	const int32_t tx = x0 + LIST_W + 25;
	text_zoom = TEXT;
	const int32_t below = draw_wrapped(tx, y0 + 20, DESC_W - 50, 2, 0xFFFFFFFF, items[chosen].desc, 37) + 12;
	text_zoom = 1.0f;
	// A value of two lines (the FTP address, and its login under it) is written as two lines.
	const char *line = items[chosen].value[0] == 1 ? "" : items[chosen].value;
	int32_t line_y = below;
	while (*line) {
		char text[72];
		size_t n = 0;
		while (line[n] && line[n] != '\n' && n + 1 < sizeof text) {
			text[n] = line[n];
			n++;
		}
		text[n] = 0;
		txt_scaled(tx, line_y + 15, FONT_SMALL, TEXT, page == 5 && ui_confirming ? COLOR_WARN : 0xFFE8ECEC, text);
		line_y += 22;
		line += n;
		if (*line == '\n')
			line++;
	}
}

static void settings_scroll_reset(void)
{
	for (int k = 0; k < 24; k++)
		scroll_rows_of[k] = scroll_target_of[k] = 0.0f;
}

// ---- the games to play while an install runs
//
// Y while it copies opens a small window beside the progress one, which slides to the left to make room: a menu of games,
// and a game in the same window once one is chosen. There is one game so far, Minesweeper; the menu and the window are made
// for more.

enum { PLAY_NONE, PLAY_MENU, PLAY_GAME, PLAY_ADD };
// The list of games to add to the queue, in the same window: which row is chosen, and the first one shown.
static int add_sel, add_first;
static int play_ui = PLAY_NONE;
// What the window shows while it slides away, and how far the window is in, 0 to 1.
static int play_shown = PLAY_MENU;
static float play_slide;
static int play_pick;

static const char *const mini_names[] = { "Minesweeper", "Snake", "Tetris" };
static const char *const mini_notes[] = { "9 x 9, 10 mines", "Eat and grow", "Falling blocks" };
enum { MINI_COUNT = 3 };
// How far the content of the window slides, in pixels, when a game is chosen or left.
enum { PLAY_SWAP = 140 };
static float play_swap;

enum { MS_W = 9, MS_H = 9, MS_MINES = 10, MS_CELL = 36 };
enum { MS_READY, MS_PLAYING, MS_WON, MS_LOST };
typedef struct {
	uint8_t mine, open, flag, near;
} MsCell;
static MsCell ms_board[MS_H][MS_W];
static int ms_cx = MS_W / 2, ms_cy = MS_H / 2, ms_state = MS_READY, ms_flags, ms_opened;
static time_t ms_began;
static unsigned ms_seconds;
static uint32_t ms_seed = 20241120u;

static uint32_t ms_random(void)
{
	ms_seed = ms_seed * 1664525u + 1013904223u;
	return ms_seed >> 8;
}

static void ms_new(void)
{
	memset(ms_board, 0, sizeof ms_board);
	ms_state = MS_READY;
	ms_flags = 0;
	ms_opened = 0;
	ms_seconds = 0;
	ms_cx = MS_W / 2;
	ms_cy = MS_H / 2;
	ms_seed ^= (uint32_t)time(NULL);
}

// The mines go anywhere but on and around the first cell opened, so the first one always opens some room.
static void ms_lay(int sx, int sy)
{
	for (int placed = 0; placed < MS_MINES;) {
		const int x = (int)(ms_random() % MS_W), y = (int)(ms_random() % MS_H);
		if (ms_board[y][x].mine || (abs(x - sx) <= 1 && abs(y - sy) <= 1))
			continue;
		ms_board[y][x].mine = 1;
		placed++;
	}
	for (int y = 0; y < MS_H; y++) {
		for (int x = 0; x < MS_W; x++) {
			int near = 0;
			for (int dy = -1; dy <= 1; dy++)
				for (int dx = -1; dx <= 1; dx++)
					if (x + dx >= 0 && x + dx < MS_W && y + dy >= 0 && y + dy < MS_H && ms_board[y + dy][x + dx].mine)
						near++;
			ms_board[y][x].near = (uint8_t)near;
		}
	}
}

static void ms_end(int state)
{
	ms_state = state;
	ms_seconds = (unsigned)(time(NULL) - ms_began);
	if (state == MS_WON) {
		for (int y = 0; y < MS_H; y++)
			for (int x = 0; x < MS_W; x++)
				if (ms_board[y][x].mine)
					ms_board[y][x].flag = 1;
		ms_flags = MS_MINES;
	}
}

// Opens a cell, and the ones around it while there are no mines near.
static void ms_open(int x, int y)
{
	int stack[MS_W * MS_H * 8];
	int top = 0;
	stack[top++] = y * MS_W + x;
	while (top > 0) {
		const int i = stack[--top];
		const int cx = i % MS_W, cy = i / MS_W;
		MsCell *const cell = &ms_board[cy][cx];
		if (cell->open || cell->flag)
			continue;
		cell->open = 1;
		ms_opened++;
		if (cell->mine) {
			ms_end(MS_LOST);
			return;
		}
		if (cell->near)
			continue;
		for (int dy = -1; dy <= 1; dy++)
			for (int dx = -1; dx <= 1; dx++)
				if (cx + dx >= 0 && cx + dx < MS_W && cy + dy >= 0 && cy + dy < MS_H && !ms_board[cy + dy][cx + dx].open &&
					top < (int)(sizeof stack / sizeof stack[0]))
					stack[top++] = (cy + dy) * MS_W + cx + dx;
	}
	if (ms_opened == MS_W * MS_H - MS_MINES)
		ms_end(MS_WON);
}

static void ms_reveal(void)
{
	if (ms_state == MS_WON || ms_state == MS_LOST || ms_board[ms_cy][ms_cx].flag)
		return;
	if (ms_state == MS_READY) {
		ms_lay(ms_cx, ms_cy);
		ms_began = time(NULL);
		ms_state = MS_PLAYING;
	}
	ms_open(ms_cx, ms_cy);
}

static void ms_flag(void)
{
	MsCell *const cell = &ms_board[ms_cy][ms_cx];
	if ((ms_state != MS_READY && ms_state != MS_PLAYING) || cell->open)
		return;
	cell->flag = !cell->flag;
	ms_flags += cell->flag ? 1 : -1;
}

static void ms_input(bool a_pressed, bool x_edge, bool up, bool down, bool left, bool right)
{
	if (left && ms_cx > 0) {
		ms_cx--;
		sfx_play(SFX_MOVE);
	}
	if (right && ms_cx + 1 < MS_W) {
		ms_cx++;
		sfx_play(SFX_MOVE);
	}
	if (up && ms_cy > 0) {
		ms_cy--;
		sfx_play(SFX_MOVE);
	}
	if (down && ms_cy + 1 < MS_H) {
		ms_cy++;
		sfx_play(SFX_MOVE);
	}
	if (a_pressed) {
		ms_reveal();
		sfx_play(SFX_SELECT);
	}
	if (x_edge) {
		ms_flag();
		sfx_play(SFX_MOVE);
	}
}

// The games' colours were made for dark windows. In a light one (the Original Xbox 360 background) the boards stay dark,
// and the red and green of the messages are deeper.
static bool light_window(void)
{
	const uint32_t c = COLOR_ROW_BG;
	return (((c >> 16 & 0xFF) * 3 + (c >> 8 & 0xFF) * 6 + (c & 0xFF)) / 10) > 160;
}

static uint32_t game_lost_ink(void)
{
	return light_window() ? 0xFFB71C1C : 0xFFFF7070;
}

static uint32_t game_board_color(void)
{
	return light_window() ? 0xFF2B3134 : mix_color(COLOR_ROW_BG, 0xFF000000, 0.40f);
}

static uint32_t game_border_color(void)
{
	return light_window() ? 0xFF6E7778 : mix_color(COLOR_ROW_BG, 0xFFFFFFFF, 0.12f);
}

// ---- Snake: a 16 by 16 board; the snake grows by one for each bit of food and the game is over at a wall or itself

enum { SN_W = 16, SN_H = 16, SN_CELL = 20 };
enum { SN_READY, SN_PLAYING, SN_OVER };
static uint8_t sn_x[SN_W * SN_H], sn_y[SN_W * SN_H];
// The direction is 0 up, 1 right, 2 down, 3 left; sn_want is the one asked for, taken at the next step.
static int sn_len, sn_dir, sn_want, sn_fx, sn_fy, sn_state = SN_READY, sn_score, sn_wait;
static uint32_t sn_seed = 777777u;

static uint32_t sn_random(void)
{
	sn_seed = sn_seed * 1664525u + 1013904223u;
	return sn_seed >> 8;
}

static bool sn_on(int x, int y)
{
	for (int i = 0; i < sn_len; i++)
		if (sn_x[i] == x && sn_y[i] == y)
			return true;
	return false;
}

static void sn_food(void)
{
	if (sn_len >= SN_W * SN_H)
		return;
	for (;;) {
		const int x = (int)(sn_random() % SN_W), y = (int)(sn_random() % SN_H);
		if (!sn_on(x, y)) {
			sn_fx = x;
			sn_fy = y;
			return;
		}
	}
}

static void sn_new(void)
{
	sn_len = 3;
	for (int i = 0; i < sn_len; i++) {
		sn_x[i] = (uint8_t)(SN_W / 2 - i);
		sn_y[i] = (uint8_t)(SN_H / 2);
	}
	sn_dir = sn_want = 1;
	sn_score = 0;
	sn_wait = 0;
	sn_state = SN_READY;
	sn_seed ^= (uint32_t)time(NULL);
	sn_food();
}

static void sn_turn(int dir)
{
	// Straight back into itself isn't a turn.
	if (sn_state == SN_OVER || (dir + 2) % 4 == sn_dir)
		return;
	sn_want = dir;
	sn_state = SN_PLAYING;
}

static void sn_step(void)
{
	sn_dir = sn_want;
	const int nx = sn_x[0] + (sn_dir == 1) - (sn_dir == 3), ny = sn_y[0] + (sn_dir == 2) - (sn_dir == 0);
	if (nx < 0 || nx >= SN_W || ny < 0 || ny >= SN_H) {
		sn_state = SN_OVER;
		return;
	}
	const bool eat = nx == sn_fx && ny == sn_fy;
	// The tail moves off its cell as the head comes on, unless the snake grows.
	const int check = eat ? sn_len : sn_len - 1;
	for (int i = 0; i < check; i++) {
		if (sn_x[i] == nx && sn_y[i] == ny) {
			sn_state = SN_OVER;
			return;
		}
	}
	if (eat)
		sn_len++;
	memmove(&sn_x[1], &sn_x[0], (size_t)(sn_len - 1));
	memmove(&sn_y[1], &sn_y[0], (size_t)(sn_len - 1));
	sn_x[0] = (uint8_t)nx;
	sn_y[0] = (uint8_t)ny;
	if (eat) {
		sn_score++;
		sn_food();
		sfx_play(SFX_SELECT);
	}
}

static void sn_tick(void)
{
	if (sn_state != SN_PLAYING)
		return;
	// Quicker as it grows: ten frames a step at first, four at the quickest.
	const int interval = 10 - sn_score / 3 < 4 ? 4 : 10 - sn_score / 3;
	if (++sn_wait >= interval) {
		sn_wait = 0;
		sn_step();
	}
}

static void sn_input(bool up, bool down, bool left, bool right)
{
	if (up)
		sn_turn(0);
	if (right)
		sn_turn(1);
	if (down)
		sn_turn(2);
	if (left)
		sn_turn(3);
}

static void sn_draw(int32_t gx, int32_t gy, int32_t gw)
{
	enum { TITLE = 50 };
	char text[40];
	const int32_t status_y = gy + TITLE + 10;
	snprintf(text, sizeof text, "Score %d", sn_score);
	txt(gx + 24, status_y, 1, theme.row_text, text);
	const char *const note = sn_state == SN_OVER ? "Game over" : sn_state == SN_READY ? "Steer with the d-pad" : "";
	txt(gx + gw - 24 - text_width(FONT_SMALL, note), status_y, 1, sn_state == SN_OVER ? game_lost_ink() : theme.row_text, note);
	const int32_t bx = gx + (gw - SN_W * SN_CELL) / 2, by = status_y + 34;
	rect(bx - 3, by - 3, SN_W * SN_CELL + 6, SN_H * SN_CELL + 6, game_border_color());
	rect(bx, by, SN_W * SN_CELL, SN_H * SN_CELL, game_board_color());
	rect(bx + sn_fx * SN_CELL + 3, by + sn_fy * SN_CELL + 3, SN_CELL - 6, SN_CELL - 6, 0xFFFF5A5A);
	const uint32_t body = mix_color(accent_color, 0xFF000000, 0.30f);
	for (int i = sn_len - 1; i >= 0; i--)
		rect(bx + sn_x[i] * SN_CELL + 1, by + sn_y[i] * SN_CELL + 1, SN_CELL - 2, SN_CELL - 2, i == 0 ? 0xFFFFFFFF : body);
}

// ---- Tetris: ten columns, twenty rows; A turns the piece, X drops it

enum { TT_W = 10, TT_H = 20, TT_CELL = 17 };
enum { TT_PLAYING, TT_OVER };
static uint8_t tt_grid[TT_H][TT_W];
static int tt_type, tt_rot, tt_px, tt_py, tt_next, tt_state = TT_PLAYING, tt_score, tt_lines, tt_wait;
static uint32_t tt_seed = 424242u;
static bool tt_started;

// Each piece's four cells in a four by four box, as it first appears; a turn is (x, y) to (3 - y, x).
static const int8_t tt_shape[7][4][2] = {
	{ { 0, 1 }, { 1, 1 }, { 2, 1 }, { 3, 1 } },
	{ { 1, 0 }, { 2, 0 }, { 1, 1 }, { 2, 1 } },
	{ { 1, 0 }, { 0, 1 }, { 1, 1 }, { 2, 1 } },
	{ { 1, 0 }, { 2, 0 }, { 0, 1 }, { 1, 1 } },
	{ { 0, 0 }, { 1, 0 }, { 1, 1 }, { 2, 1 } },
	{ { 0, 0 }, { 0, 1 }, { 1, 1 }, { 2, 1 } },
	{ { 2, 0 }, { 0, 1 }, { 1, 1 }, { 2, 1 } },
};
static const uint32_t tt_color[8] = { 0, 0xFF4CCFCF, 0xFFE8D24C, 0xFFB06CFF, 0xFF62D062, 0xFFFF6B6B, 0xFF5A8CFF, 0xFFE8944C };

static int tt_random(void)
{
	tt_seed = tt_seed * 1664525u + 1013904223u;
	return (int)((tt_seed >> 8) % 7u);
}

static void tt_cells(int type, int rot, int px, int py, int out[4][2])
{
	for (int i = 0; i < 4; i++) {
		int x = tt_shape[type][i][0], y = tt_shape[type][i][1];
		for (int r = 0; r < rot; r++) {
			const int t = x;
			x = 3 - y;
			y = t;
		}
		out[i][0] = px + x;
		out[i][1] = py + y;
	}
}

static bool tt_fits(int type, int rot, int px, int py)
{
	int c[4][2];
	tt_cells(type, rot, px, py, c);
	for (int i = 0; i < 4; i++) {
		if (c[i][0] < 0 || c[i][0] >= TT_W || c[i][1] >= TT_H)
			return false;
		if (c[i][1] >= 0 && tt_grid[c[i][1]][c[i][0]])
			return false;
	}
	return true;
}

static void tt_spawn(void)
{
	tt_type = tt_next;
	tt_next = tt_random();
	tt_rot = 0;
	tt_px = 3;
	tt_py = 0;
	tt_wait = 0;
	if (!tt_fits(tt_type, tt_rot, tt_px, tt_py))
		tt_state = TT_OVER;
}

static void tt_new(void)
{
	memset(tt_grid, 0, sizeof tt_grid);
	tt_score = tt_lines = 0;
	tt_state = TT_PLAYING;
	tt_seed ^= (uint32_t)time(NULL);
	tt_next = tt_random();
	tt_spawn();
	tt_started = true;
}

static void tt_lock(void)
{
	int c[4][2];
	tt_cells(tt_type, tt_rot, tt_px, tt_py, c);
	for (int i = 0; i < 4; i++)
		if (c[i][1] >= 0)
			tt_grid[c[i][1]][c[i][0]] = (uint8_t)(tt_type + 1);
	int cleared = 0;
	for (int y = TT_H - 1; y >= 0;) {
		bool full = true;
		for (int x = 0; x < TT_W; x++)
			if (!tt_grid[y][x])
				full = false;
		if (!full) {
			y--;
			continue;
		}
		for (int r = y; r > 0; r--)
			memcpy(tt_grid[r], tt_grid[r - 1], TT_W);
		memset(tt_grid[0], 0, TT_W);
		cleared++;
	}
	if (cleared) {
		static const int points[5] = { 0, 100, 300, 500, 800 };
		tt_score += points[cleared] * (tt_lines / 10 + 1);
		tt_lines += cleared;
		sfx_play(SFX_SELECT);
	}
	tt_spawn();
}

static void tt_tick(void)
{
	if (tt_state != TT_PLAYING)
		return;
	// A row every 36 frames at first, every 4 at the quickest, quicker with each ten lines.
	const int interval = 36 - (tt_lines / 10) * 4 < 4 ? 4 : 36 - (tt_lines / 10) * 4;
	if (++tt_wait < interval)
		return;
	tt_wait = 0;
	if (tt_fits(tt_type, tt_rot, tt_px, tt_py + 1))
		tt_py++;
	else
		tt_lock();
}

static void tt_input(bool a_pressed, bool x_edge, bool down, bool left, bool right)
{
	if (tt_state != TT_PLAYING)
		return;
	if (left && tt_fits(tt_type, tt_rot, tt_px - 1, tt_py)) {
		tt_px--;
		sfx_play(SFX_MOVE);
	}
	if (right && tt_fits(tt_type, tt_rot, tt_px + 1, tt_py)) {
		tt_px++;
		sfx_play(SFX_MOVE);
	}
	if (down && tt_fits(tt_type, tt_rot, tt_px, tt_py + 1)) {
		tt_py++;
		tt_score++;
		tt_wait = 0;
	}
	if (a_pressed) {
		// Turned, and nudged aside if it would touch a wall or a block.
		static const int kicks[5] = { 0, -1, 1, -2, 2 };
		for (int k = 0; k < 5; k++) {
			if (tt_fits(tt_type, (tt_rot + 1) % 4, tt_px + kicks[k], tt_py)) {
				tt_rot = (tt_rot + 1) % 4;
				tt_px += kicks[k];
				sfx_play(SFX_MOVE);
				break;
			}
		}
	}
	if (x_edge) {
		int dropped = 0;
		while (tt_fits(tt_type, tt_rot, tt_px, tt_py + 1)) {
			tt_py++;
			dropped++;
		}
		tt_score += dropped * 2;
		tt_lock();
	}
}

static void tt_draw_cell(int32_t x, int32_t y, uint32_t color)
{
	rect(x, y, TT_CELL - 1, TT_CELL - 1, color);
	rect(x, y, TT_CELL - 1, 2, mix_color(color, 0xFFFFFFFF, 0.35f));
}

static void tt_draw(int32_t gx, int32_t gy, int32_t gw)
{
	enum { TITLE = 50 };
	char text[40];
	const int32_t status_y = gy + TITLE + 16;
	const char *const status = tt_state == TT_OVER ? "Game over" : "Move with the d-pad";
	txt(gx + (gw - text_width(FONT_SMALL, status)) / 2, status_y, 1, tt_state == TT_OVER ? game_lost_ink() : theme.row_text, status);
	// The board and the panel beside it, as one, in the middle of the window.
	enum { PANEL_GAP = 34, PANEL_W = 76 };
	const int32_t bx = gx + (gw - (TT_W * TT_CELL + PANEL_GAP + PANEL_W)) / 2, by = status_y + 30;
	rect(bx - 3, by - 3, TT_W * TT_CELL + 6, TT_H * TT_CELL + 6, game_border_color());
	rect(bx, by, TT_W * TT_CELL, TT_H * TT_CELL, game_board_color());
	// The next piece stands outside the board, so a light window gets a dark box behind it too.
	if (light_window())
		rect(bx + TT_W * TT_CELL + 28, by + 20, 4 * TT_CELL + 12, 4 * TT_CELL + 14, game_board_color());
	for (int y = 0; y < TT_H; y++)
		for (int x = 0; x < TT_W; x++)
			if (tt_grid[y][x])
				tt_draw_cell(bx + x * TT_CELL, by + y * TT_CELL, tt_color[tt_grid[y][x]]);
	if (tt_state == TT_PLAYING) {
		int c[4][2];
		tt_cells(tt_type, tt_rot, tt_px, tt_py, c);
		for (int i = 0; i < 4; i++)
			if (c[i][1] >= 0)
				tt_draw_cell(bx + c[i][0] * TT_CELL, by + c[i][1] * TT_CELL, tt_color[tt_type + 1]);
	}
	// At the side: the next piece, the score, the lines and the level.
	const int32_t sx = bx + TT_W * TT_CELL + 34;
	txt(sx, by, 1, mix_color(theme.row_text, COLOR_ROW_BG, 0.4f), "Next");
	for (int i = 0; i < 4; i++)
		tt_draw_cell(sx + tt_shape[tt_next][i][0] * TT_CELL, by + 28 + tt_shape[tt_next][i][1] * TT_CELL, tt_color[tt_next + 1]);
	txt(sx, by + 124, 1, mix_color(theme.row_text, COLOR_ROW_BG, 0.4f), "Score");
	snprintf(text, sizeof text, "%d", tt_score);
	txt(sx, by + 146, 1, theme.row_text, text);
	txt(sx, by + 186, 1, mix_color(theme.row_text, COLOR_ROW_BG, 0.4f), "Lines");
	snprintf(text, sizeof text, "%d", tt_lines);
	txt(sx, by + 208, 1, theme.row_text, text);
	txt(sx, by + 248, 1, mix_color(theme.row_text, COLOR_ROW_BG, 0.4f), "Level");
	snprintf(text, sizeof text, "%d", tt_lines / 10 + 1);
	txt(sx, by + 270, 1, theme.row_text, text);
	(void)gw;
}

// ---- what the pad and the clock do while the games are open beside the progress window

// A new game of the chosen kind, as the menu starts one that's over or never begun.
static void play_new(void)
{
	if (play_pick == 0)
		ms_new();
	else if (play_pick == 1)
		sn_new();
	else
		tt_new();
}

static bool play_over(void)
{
	if (play_pick == 0)
		return ms_state == MS_WON || ms_state == MS_LOST;
	if (play_pick == 1)
		return sn_state == SN_OVER || sn_len == 0;
	return !tt_started || tt_state == TT_OVER;
}

// Once a frame while a game is on show; the content's slide settles too.
static void play_tick(void)
{
	play_swap *= 0.78f;
	if (play_swap > -0.5f && play_swap < 0.5f)
		play_swap = 0.0f;
	if (play_ui != PLAY_GAME)
		return;
	if (play_pick == 1)
		sn_tick();
	else if (play_pick == 2)
		tt_tick();
}

static void play_input(bool b_edge, bool a_pressed, bool x_edge, bool y_edge, bool up, bool down, bool left, bool right)
{
	if (play_ui == PLAY_ADD) {
		const int total = god_count + iso_count;
		if (b_edge) {
			play_ui = PLAY_NONE;
			sfx_play(SFX_BACK);
		} else if (up && add_sel > 0) {
			add_sel--;
			sfx_play(SFX_LIST);
		} else if (down && add_sel + 1 < total) {
			add_sel++;
			sfx_play(SFX_LIST);
		} else if ((a_pressed || x_edge) && add_sel < total) {
			const int result = queue_toggle(add_sel);
			sfx_play(result >= 0 ? SFX_SELECT : SFX_BACK);
		}
		return;
	}
	if (play_ui == PLAY_MENU) {
		if (b_edge) {
			play_ui = PLAY_NONE;
			sfx_play(SFX_BACK);
		} else if (a_pressed) {
			if (play_over())
				play_new();
			play_ui = PLAY_GAME;
			play_swap = (float)PLAY_SWAP;
			sfx_play(SFX_SELECT);
		} else if (up && play_pick > 0) {
			play_pick--;
			sfx_play(SFX_LIST);
		} else if (down && play_pick + 1 < MINI_COUNT) {
			play_pick++;
			sfx_play(SFX_LIST);
		}
		return;
	}
	if (b_edge) {
		play_ui = PLAY_MENU;
		play_swap = -(float)PLAY_SWAP;
		sfx_play(SFX_BACK);
		return;
	}
	if (y_edge) {
		play_new();
		sfx_play(SFX_OPEN);
		return;
	}
	if (play_pick == 0)
		ms_input(a_pressed, x_edge, up, down, left, right);
	else if (play_pick == 1)
		sn_input(up, down, left, right);
	else
		tt_input(a_pressed, x_edge, down, left, right);
}

// A bomb about 22 pixels across, centred on (x, y): a round black body with a shine, spikes, and a fuse.
static void ms_draw_bomb(int32_t x, int32_t y)
{
	const uint32_t body = 0xFF0C0C0C;
	rect(x - 7, y - 4, 14, 14, body);
	rect(x - 5, y - 6, 10, 18, body);
	rect(x - 9, y, 18, 6, body);
	rect(x - 11, y + 2, 22, 2, body);
	rect(x - 1, y - 9, 2, 22, body);
	rect(x - 10, y - 2, 3, 3, body);
	rect(x + 7, y - 2, 3, 3, body);
	rect(x - 8, y + 9, 3, 3, body);
	rect(x + 5, y + 9, 3, 3, body);
	rect(x - 8, y - 6, 3, 3, body);
	rect(x + 5, y - 6, 3, 3, body);
	// The shine, the fuse and its spark.
	rect(x - 5, y - 2, 4, 4, 0xFFE8E8E8);
	rect(x + 4, y - 10, 5, 2, 0xFFB0B0B0);
	rect(x + 8, y - 13, 3, 3, 0xFFFFB02E);
}

// A flag, centred on (x, y): a pole on a small base and a pennant.
static void ms_draw_flag(int32_t x, int32_t y)
{
	const uint32_t pennant = 0xFFFF5A36;
	rect(x - 1, y - 11, 3, 22, 0xFFE6E6E6);
	rect(x - 7, y + 8, 15, 3, 0xFFE6E6E6);
	rect(x + 2, y - 11, 11, 3, pennant);
	rect(x + 2, y - 8, 9, 3, pennant);
	rect(x + 2, y - 5, 7, 3, pennant);
	rect(x + 2, y - 2, 4, 2, pennant);
}

static void ms_draw(int32_t gx, int32_t gy, int32_t gw)
{
	enum { TITLE = 50 };
	static const uint32_t number_color[9] = { 0, 0xFF6AAEFF, 0xFF62D062, 0xFFFF7070, 0xFFA48CFF, 0xFFE8944C, 0xFF4CCFCF,
		0xFFF0F0F0, 0xFFB0B0B0 };
	char text[40];
	const int32_t status_y = gy + TITLE + 10;
	snprintf(text, sizeof text, "Mines %d", MS_MINES - ms_flags);
	txt(gx + 24, status_y, 1, theme.row_text, text);
	const unsigned seconds = ms_state == MS_PLAYING ? (unsigned)(time(NULL) - ms_began) : ms_seconds;
	snprintf(text, sizeof text, "Time %u", seconds);
	txt(gx + gw - 24 - text_width(FONT_SMALL, text), status_y, 1, theme.row_text, text);
	if (ms_state == MS_WON || ms_state == MS_LOST) {
		const char *const message = ms_state == MS_WON ? "You win" : "Boom";
		txt(gx + (gw - text_width(FONT_SMALL, message)) / 2, status_y, 1,
			ms_state == MS_LOST ? game_lost_ink() : light_window() ? 0xFF1B6E2A : 0xFF7BE07B, message);
	}
	const int32_t bx = gx + (gw - MS_W * MS_CELL) / 2, by = status_y + 36;
	for (int y = 0; y < MS_H; y++) {
		for (int x = 0; x < MS_W; x++) {
			const MsCell *const cell = &ms_board[y][x];
			const int32_t cx = bx + x * MS_CELL, cy = by + y * MS_CELL;
			const bool shown_mine = cell->mine && ms_state == MS_LOST;
			uint32_t fill = cell->open ? mix_color(COLOR_ROW_BG, 0xFF000000, 0.35f) : mix_color(COLOR_ROW_BG, 0xFFFFFFFF, 0.20f);
			if (light_window())
				fill = cell->open ? 0xFF2B3134 : 0xFF6E7778;
			if (shown_mine && cell->open)
				fill = 0xFFB03030;
			rect(cx, cy, MS_CELL - 2, MS_CELL - 2, fill);
			const char *glyph = NULL;
			uint32_t ink = 0xFFFFFFFF;
			if ((cell->open && cell->mine) || (shown_mine && !cell->flag)) {
				ms_draw_bomb(cx + (MS_CELL - 2) / 2, cy + (MS_CELL - 2) / 2);
			} else if (cell->open && cell->near) {
				snprintf(text, sizeof text, "%d", cell->near);
				glyph = text;
				ink = number_color[cell->near];
			} else if (cell->flag) {
				ms_draw_flag(cx + (MS_CELL - 2) / 2, cy + (MS_CELL - 2) / 2);
			}
			if (glyph) {
				txt(cx + (MS_CELL - 2 - text_width(FONT_SMALL, glyph)) / 2, cy + 7, 1, ink, glyph);
				if (cell->open && cell->near && !cell->mine)
					txt(cx + (MS_CELL - 2 - text_width(FONT_SMALL, glyph)) / 2 + 1, cy + 7, 1, ink, glyph);
			}
		}
	}
	// The cursor: a frame in the accent colour around the cell.
	const int32_t kx = bx + ms_cx * MS_CELL, ky = by + ms_cy * MS_CELL;
	rect(kx - 1, ky - 1, MS_CELL, 3, accent_color);
	rect(kx - 1, ky + MS_CELL - 4, MS_CELL, 3, accent_color);
	rect(kx - 1, ky - 1, 3, MS_CELL, accent_color);
	rect(kx + MS_CELL - 4, ky - 1, 3, MS_CELL, accent_color);
}

// The window beside the progress one: a menu of the games, or the game chosen. What's under the title slides in from the right
// when a game is chosen and from the left when it's left.
static void draw_play_window(int32_t gx, int32_t gy, int32_t gw, int32_t gh)
{
	enum { TITLE = 50, ROW = 50 };
	rect(gx, gy, gw, gh, COLOR_ROW_BG);
	rect(gx, gy, gw, TITLE - 2, mix_color(COLOR_ROW_BG, 0xFF000000, 0.55f));
	rect(gx, gy + TITLE - 2, gw, 2, accent_color);
	txt_scaled(gx + 22, gy + 34, FONT_MEDIUM, 0.93f, 0xFFFFFFFF,
		play_shown == PLAY_ADD ? "Add to queue" : play_shown == PLAY_GAME ? mini_names[play_pick] : "Games");
	// The buttons come and go as the other windows' do: once it is more than half in, and gone as soon as it is half out.
	const bool hinting = popup_e > 0.5f && (popup_page == 16 || play_ui != PLAY_NONE);
	const int32_t keep_dx = g_dx;
	const float keep_alpha = g_alpha;
	clip_begin(gx + keep_dx, gy + TITLE + g_dy, gw, gh - TITLE);
	g_dx = keep_dx + (int32_t)play_swap;
	g_alpha = keep_alpha * (1.0f - fabsf(play_swap) / (float)PLAY_SWAP);
	if (play_shown == PLAY_ADD) {
		static const Hint add_hints[] = { { ICON_A, false, "Queue or remove" }, { ICON_B, false, "Back" } };
		const int total = god_count + iso_count;
		enum { ADD_VISIBLE = 7 };
		if (add_sel < add_first)
			add_first = add_sel;
		if (add_sel >= add_first + ADD_VISIBLE)
			add_first = add_sel - ADD_VISIBLE + 1;
		if (total == 0) {
			txt_scaled(gx + 22, gy + TITLE + 42, FONT_MEDIUM, 0.93f, theme.row_text, god_scanning ? "Searching..." : "No games found");
		}
		for (int n = 0; n < ADD_VISIBLE && add_first + n < total; n++) {
			const int i = add_first + n;
			QueueItem item;
			if (!inst_row_item(i, &item))
				continue;
			const int32_t y = gy + TITLE + n * ROW;
			const bool on = i == add_sel;
			const uint32_t ink = on ? 0xFFFFFFFF : theme.row_text;
			const int at = queue_index_of(&item);
			char size[24], value[48];
			format_size(item.bytes, size, sizeof size);
			if (at == 0 && queue_running)
				snprintf(value, sizeof value, "Installing");
			else if (at >= 0)
				snprintf(value, sizeof value, "Queued %d", queue_running ? at : at + 1);
			else
				snprintf(value, sizeof value, "%s  %s%s", inst_tag(&item), size,
					(item.iso ? iso_items[i - god_count].installed : god_pkgs[i].installed) ? "  Installed" : "");
			rect(gx, y, gw, ROW - 1, on ? sel_fill(SEL_INSTALL, accent_dark()) : COLOR_ROW_BG);
			rect(gx, y + ROW - 1, gw, 1, theme.row_line);
			icon_draw(at >= 0 ? ICON_CHECK : item.iso ? ICON_DISC : ICON_ALBUMS, gx + 22, y + (ROW - 27) / 2, 27, 27, ink);
			const int32_t vw = font_width_scaled(FONT_SMALL, 0.93f, value);
			const int32_t room = gw - 22 - 40 - 22 - vw - 16;
			if (on) {
				scroll_zoom = 0.93f;
					txt_scrolling(gx + 22 + 40, y + 2, 2, ink, inst_full_name(i), room);
					scroll_zoom = 1.0f;
			} else {
				char shown[NAME_BYTES + 8];
				fit_px(FONT_MEDIUM, item.name, (int32_t)((float)room / 0.93f), shown, sizeof shown);
				txt_scaled(gx + 22 + 40, y + 32, FONT_MEDIUM, 0.93f, ink, shown);
			}
			txt_scaled(gx + gw - 22 - vw, y + 29, FONT_SMALL, 0.93f, on ? 0xFFFFFFFF : mix_color(theme.row_text, COLOR_ROW_BG, 0.4f), value);
		}
		if (hinting)
			hints_show_under(add_hints, 2, gx, gy + gh);
	} else if (play_shown == PLAY_GAME) {
		static const Hint ms_hints[] = { { ICON_A, false, "Open" }, { ICON_X, false, "Flag" }, { ICON_Y, false, "New" },
			{ ICON_B, false, "Back" } };
		static const Hint sn_hints[] = { { ICON_Y, false, "New" }, { ICON_B, false, "Back" } };
		static const Hint tt_hints[] = { { ICON_A, false, "Turn" }, { ICON_X, false, "Drop" }, { ICON_Y, false, "New" },
			{ ICON_B, false, "Back" } };
		if (play_pick == 0) {
			ms_draw(gx, gy, gw);
			if (hinting)
				hints_show_under(ms_hints, 4, gx, gy + gh);
		} else if (play_pick == 1) {
			sn_draw(gx, gy, gw);
			if (hinting)
				hints_show_under(sn_hints, 2, gx, gy + gh);
		} else {
			tt_draw(gx, gy, gw);
			if (hinting)
				hints_show_under(tt_hints, 4, gx, gy + gh);
		}
	} else {
		static const Hint menu_hints[] = { { ICON_A, false, "Play" }, { ICON_B, false, "Back" } };
		for (int i = 0; i < MINI_COUNT; i++) {
			const int32_t y = gy + TITLE + i * ROW;
			const bool on = i == play_pick;
			const uint32_t ink = on ? 0xFFFFFFFF : theme.row_text;
			rect(gx, y, gw, ROW - 1, on ? sel_fill(SEL_PLAY, accent_dark()) : COLOR_ROW_BG);
			rect(gx, y + ROW - 1, gw, 1, theme.row_line);
			icon_draw(ICON_CONTROLLER, gx + 22, y + (ROW - 27) / 2, 27, 27, ink);
			txt_scaled(gx + 22 + 40, y + 32, FONT_MEDIUM, 0.93f, ink, mini_names[i]);
			const int32_t vw = font_width_scaled(FONT_SMALL, 0.93f, mini_notes[i]);
			txt_scaled(gx + gw - 22 - vw, y + 29, FONT_SMALL, 0.93f, on ? 0xFFFFFFFF : mix_color(theme.row_text, COLOR_ROW_BG, 0.4f), mini_notes[i]);
		}
		if (hinting)
			hints_show_under(menu_hints, 2, gx, gy + gh);
	}
	clip_end();
	g_dx = keep_dx;
	g_alpha = keep_alpha;
}

// A menu of choices over everything: the screen darkens and a list stands in the middle, the chosen row in the accent.
// ---- the controller test: a drawing of the controller, its buttons lit as they're pressed
//
// The shapes are drawn a row at a time: a circle, an ellipse or a rounded box is one rectangle for each row it covers.
static void ct_ellipse(int32_t cx, int32_t cy, int32_t rx, int32_t ry, uint32_t color)
{
	for (int32_t y = -ry; y <= ry; y++) {
		const float t = (float)y / (float)ry;
		const int32_t half = (int32_t)((float)rx * sqrtf(1.0f - t * t) + 0.5f);
		rect(cx - half, cy + y, half * 2, 1, color);
	}
}

static void ct_circle(int32_t cx, int32_t cy, int32_t r, uint32_t color)
{
	ct_ellipse(cx, cy, r, r, color);
}

static void ct_rrect(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t color)
{
	for (int32_t row = 0; row < h; row++) {
		int32_t inset = 0;
		if (row < r) {
			const float t = (float)(r - row) / (float)r;
			inset = r - (int32_t)((float)r * sqrtf(1.0f - t * t) + 0.5f);
		} else if (row >= h - r) {
			const float t = (float)(row - (h - r) + 1) / (float)r;
			inset = r - (int32_t)((float)r * sqrtf(1.0f - t * t) + 0.5f);
		}
		rect(x + inset, y + row, w - 2 * inset, 1, color);
	}
}

typedef struct {
	int16_t x, y;
} CtPoint;

// The right half of the controller's outline, from the middle of its top to the middle of the dip at its bottom, in the
// drawing's own units; the left half is the mirror of it about x = 307.
static const CtPoint ct_half[] = { { 307, 147 }, { 425, 147 }, { 452, 151 }, { 472, 166 }, { 487, 192 }, { 500, 235 }, { 512, 290 },
	{ 521, 340 }, { 523, 385 }, { 516, 418 }, { 503, 436 }, { 484, 446 }, { 460, 447 }, { 437, 440 }, { 418, 426 }, { 404, 408 },
	{ 392, 386 }, { 382, 366 }, { 368, 352 }, { 348, 346 }, { 307, 346 } };
enum { CT_HALF = sizeof ct_half / sizeof ct_half[0] };

// A filled polygon, a row at a time.
static void ct_polygon(const int32_t *px, const int32_t *py, int n, int32_t dx, int32_t dy, uint32_t color)
{
	int32_t y_min = py[0], y_max = py[0];
	for (int i = 1; i < n; i++) {
		if (py[i] < y_min)
			y_min = py[i];
		if (py[i] > y_max)
			y_max = py[i];
	}
	for (int32_t y = y_min; y <= y_max; y++) {
		int32_t xs[24];
		int m = 0;
		for (int i = 0; i < n && m < 24; i++) {
			const int j = (i + 1) % n;
			const int32_t ya = py[i], yb = py[j];
			if (ya == yb || (y < ya && y < yb) || (y >= ya && y >= yb))
				continue;
			xs[m++] = px[i] + (y - ya) * (px[j] - px[i]) / (yb - ya);
		}
		for (int a = 1; a < m; a++)
			for (int c = a; c > 0 && xs[c] < xs[c - 1]; c--) {
				const int32_t t = xs[c];
				xs[c] = xs[c - 1];
				xs[c - 1] = t;
			}
		for (int k = 0; k + 1 < m; k += 2)
			rect(xs[k] + dx, y + dy, xs[k + 1] - xs[k], 1, color);
	}
}

// A button, an outline round it: lit (filled with the accent, a glow round it) while it's pressed.
static void ct_ring(int32_t cx, int32_t cy, int32_t r, uint32_t outline, uint32_t fill, bool pressed)
{
	if (pressed)
		ct_circle(cx, cy, r + 8, (accent_color & 0x00FFFFFF) | 0x55000000);
	ct_circle(cx, cy, r, pressed ? 0xFFFFFFFF : outline);
	ct_circle(cx, cy, r - 2, pressed ? mix_color(accent_color, 0xFFFFFFFF, 0.2f) : fill);
}

static void ct_pill(int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t outline, uint32_t fill, bool pressed)
{
	ct_rrect(x - 2, y - 2, w + 4, h + 4, r + 2, pressed ? 0xFFFFFFFF : outline);
	ct_rrect(x, y, w, h, r, pressed ? mix_color(accent_color, 0xFFFFFFFF, 0.2f) : fill);
}

static void draw_controller_test(void)
{
	enum { W = 860, H = 560, TITLE = 56 };
	const int32_t x0 = ((int32_t)screen_w - W) / 2, y0 = ((int32_t)screen_h - H) / 2;
	const INPUT_GAMEPAD *const p = &ui_pad_state;
	const uint32_t b = p->buttons;
	rect(x0, y0, W, H, COLOR_ROW_BG);
	rect(x0, y0, W, TITLE - 2, mix_color(COLOR_ROW_BG, 0xFF000000, 0.55f));
	rect(x0, y0 + TITLE - 2, W, 2, accent_color);
	txt(x0 + 24, y0 + 6, 2, 0xFFFFFFFF, "Controller test");
	// The drawing is laid out in its own units, and put in the middle of the window.
	const int32_t ox = x0 + W / 2 - 307, oy = y0 + 31;
	const uint32_t edge = 0xFF9DB4D4, line = 0xFFF2F5FA;
	const uint32_t body = mix_color(COLOR_ROW_BG, 0xFFFFFFFF, 0.07f), well = mix_color(COLOR_ROW_BG, 0xFF000000, 0.2f);
	// The shell: a soft shadow under it, an outline, then the body.
	int32_t px[2 * CT_HALF], py[2 * CT_HALF];
	int n = 0;
	for (int i = 0; i < CT_HALF; i++, n++) {
		px[n] = ox + ct_half[i].x;
		py[n] = oy + ct_half[i].y;
	}
	for (int i = CT_HALF - 1; i >= 0; i--, n++) {
		px[n] = ox + 614 - ct_half[i].x;
		py[n] = oy + ct_half[i].y;
	}
	ct_polygon(px, py, n, 0, 14, mix_color(COLOR_ROW_BG, accent_color, 0.12f));
	ct_polygon(px, py, n, 2, 0, edge);
	ct_polygon(px, py, n, -2, 0, edge);
	ct_polygon(px, py, n, 0, 2, edge);
	ct_polygon(px, py, n, 0, -2, edge);
	ct_polygon(px, py, n, 0, 0, body);
	// The triggers, standing above, with how far each is pulled; the bumpers under them.
	const struct { int32_t x; uint32_t value; const char *name; bool left; } trig[2] = { { 211, p->left_trigger, "LT", true },
		{ 374, p->right_trigger, "RT", false } };
	for (int i = 0; i < 2; i++) {
		const int32_t tx = ox + trig[i].x, ty = oy + 57;
		ct_rrect(tx - 2, ty - 2, 34, 48, 12, line);
		ct_rrect(tx, ty, 30, 44, 10, body);
		const int32_t fill = (int32_t)(trig[i].value * 44 / 255);
		for (int32_t row = 44 - fill; row < 44; row++) {
			// The same rounded shape, filled from the bottom.
			int32_t inset = 0;
			if (row < 10) {
				const float t = (float)(10 - row) / 10.0f;
				inset = 10 - (int32_t)(10.0f * sqrtf(1.0f - t * t) + 0.5f);
			} else if (row >= 34) {
				const float t = (float)(row - 33) / 10.0f;
				inset = 10 - (int32_t)(10.0f * sqrtf(1.0f - t * t) + 0.5f);
			}
			rect(tx + inset, ty + row, 30 - 2 * inset, 1, mix_color(accent_color, 0xFFFFFFFF, trig[i].value > 250 ? 0.2f : 0.0f));
		}
		char text[24];
		snprintf(text, sizeof text, "%s  %u%%", trig[i].name, (unsigned)(trig[i].value * 100 / 255));
		const int32_t tw = text_width(FONT_SMALL, text);
		txt(trig[i].left ? tx - 14 - tw : tx + 30 + 14, ty + 14, 1, theme.row_text, text);
	}
	ct_pill(ox + 200, oy + 115, 40, 14, 6, line, body, (b & INPUT_GAMEPAD_LEFT_SHOULDER) != 0);
	ct_pill(ox + 375, oy + 115, 40, 14, 6, line, body, (b & INPUT_GAMEPAD_RIGHT_SHOULDER) != 0);
	txt(ox + 220 - text_width(FONT_SMALL, "LB") / 2, oy + 96, 1, theme.row_text, "LB");
	txt(ox + 395 - text_width(FONT_SMALL, "RB") / 2, oy + 96, 1, theme.row_text, "RB");
	// The wells of the d-pad, the face buttons and the sticks.
	ct_circle(ox + 200, oy + 213, 38, edge);
	ct_circle(ox + 200, oy + 213, 36, body);
	ct_circle(ox + 415, oy + 213, 40, edge);
	ct_circle(ox + 415, oy + 213, 38, body);
	ct_circle(ox + 252, oy + 290, 40, edge);
	ct_circle(ox + 252, oy + 290, 38, well);
	ct_circle(ox + 357, oy + 290, 40, edge);
	ct_circle(ox + 357, oy + 290, 38, well);
	// The d-pad: four buttons round a middle.
	const struct { int32_t x, y; uint32_t mask; } arm[4] = { { 200, 194, INPUT_GAMEPAD_DPAD_UP }, { 200, 232, INPUT_GAMEPAD_DPAD_DOWN },
		{ 181, 213, INPUT_GAMEPAD_DPAD_LEFT }, { 219, 213, INPUT_GAMEPAD_DPAD_RIGHT } };
	for (int i = 0; i < 4; i++)
		ct_ring(ox + arm[i].x, oy + arm[i].y, 13, line, body, (b & arm[i].mask) != 0);
	// The face buttons, with their own symbols.
	const struct { int32_t x, y; int icon; uint32_t mask; } face[4] = { { 415, 192, ICON_Y, INPUT_GAMEPAD_Y }, { 415, 234, ICON_A, INPUT_GAMEPAD_A },
		{ 394, 213, ICON_X, INPUT_GAMEPAD_X }, { 436, 213, ICON_B, INPUT_GAMEPAD_B } };
	for (int i = 0; i < 4; i++) {
		ct_ring(ox + face[i].x, oy + face[i].y, 13, line, body, (b & face[i].mask) != 0);
		icon_draw(button_icon(face[i].icon), ox + face[i].x - 9, oy + face[i].y - 9, 18, 18, 0xFFFFFFFF);
	}
	// Back, Start and the Guide, between them.
	ct_ring(ox + 270, oy + 215, 9, line, body, (b & INPUT_GAMEPAD_BACK) != 0);
	ct_ring(ox + 345, oy + 215, 9, line, body, (b & INPUT_GAMEPAD_START) != 0);
	ct_ring(ox + 307, oy + 183, 10, line, body, (b & INPUT_GAMEPAD_GUIDE) != 0);
	// The sticks: the cap moves in its well as the stick does.
	const struct { int32_t x, y, raw_x, raw_y; bool click; } stick[2] = { { 252, 290, p->thumb_lx, p->thumb_ly, (b & INPUT_GAMEPAD_LEFT_THUMB) != 0 },
		{ 357, 290, p->thumb_rx, p->thumb_ry, (b & INPUT_GAMEPAD_RIGHT_THUMB) != 0 } };
	for (int i = 0; i < 2; i++) {
		const int32_t cx = ox + stick[i].x + stick[i].raw_x * 10 / 32768, cy = oy + stick[i].y - stick[i].raw_y * 10 / 32768;
		ct_ring(cx, cy, 28, line, well, stick[i].click);
		ct_circle(cx, cy, 14, stick[i].click ? mix_color(accent_color, 0xFFFFFFFF, 0.2f) : mix_color(well, 0xFFFFFFFF, 0.08f));
	}
	// The sticks' positions, in numbers, from -100 to 100.
	char text[64];
	snprintf(text, sizeof text, "Left stick   %d, %d", p->thumb_lx * 100 / 32768, p->thumb_ly * 100 / 32768);
	txt(x0 + 36, oy + 300, 1, theme.row_text, text);
	snprintf(text, sizeof text, "Right stick   %d, %d", p->thumb_rx * 100 / 32768, p->thumb_ry * 100 / 32768);
	txt(x0 + W - 36 - text_width(FONT_SMALL, text), oy + 300, 1, theme.row_text, text);
	snprintf(text, sizeof text, "Strong motor   %u%%", (unsigned)(ctest_strong * 100 / 255));
	txt(x0 + 36, oy + 326, 1, theme.row_text, text);
	snprintf(text, sizeof text, "Weak motor   %u%%", (unsigned)(ctest_weak * 100 / 255));
	txt(x0 + W - 36 - text_width(FONT_SMALL, text), oy + 326, 1, theme.row_text, text);
	if (!ui_pad_connected) {
		const char *const none = "No controller connected";
		txt(x0 + (W - text_width(FONT_MEDIUM, none)) / 2, y0 + TITLE + 10, 2, COLOR_WARN, none);
	}
	// What leaves it: B held for a second and a half, with a ring round the button's icon that shows how far.
	static const Hint leave[] = { { ICON_B, false, "Hold to leave" } };
	hints_show_under(leave, 1, x0, y0 + H);
	// Round the middle of the icon's face, where the strip puts the first button.
	if (ctest_hold > 0.0f) {
		int32_t ring_x, ring_y;
		hint_first_centre(&ring_x, &ring_y);
		draw_hold_ring(ring_x, ring_y, ctest_hold);
	}
}

// The flyout menu's title bar: darker than the list, with a thin line of the accent colour under it. top is the menu's
// top left corner.
// The flyout menus are nine tenths of the size they were, their words 93 hundredths.
enum { FLYOUT_TITLE = 50, FLYOUT_ROW = 50, FLYOUT_VISIBLE = 9 };
static const float FLYOUT_TEXT = 0.93f;
static void draw_flyout_title(const char *title, int32_t x0, int32_t y0, int32_t w)
{
	rect(x0, y0, w, FLYOUT_TITLE - 2, mix_color(COLOR_ROW_BG, 0xFF000000, 0.55f));
	rect(x0, y0 + FLYOUT_TITLE - 2, w, 2, accent_color);
	txt_scaled(x0 + 22, y0 + 34, FONT_MEDIUM, FLYOUT_TEXT, 0xFFFFFFFF, title);
}

#include "unity_ui.h"



// A text from (x, y) in avail pixels: the chosen row's, or a window's. One that doesn't fit waits, scrolls to its end,
// waits there and begins again.
static void txt_scrolling(int32_t x, int32_t y, uint32_t scale, uint32_t argb, const char *text, int32_t avail)
{
	enum { WAIT_MS = 900, END_MS = 1200, SPEED = 70, SLOTS = 4 };
	const int font_of = scale == 1 ? FONT_SMALL : FONT_MEDIUM;
	const int32_t width = scroll_zoom == 1.0f ? text_width(font_of, text) : font_width_scaled(font_of, scroll_zoom, text);
	// The text at its size, on the baseline four fifths down the smaller line box.
	const int32_t zoomed_y = y + (int32_t)(0.8f * (font_of == FONT_MEDIUM ? 40.0f : 20.0f) * scroll_zoom + 0.5f);
	if (width <= avail) {
		if (scroll_zoom == 1.0f)
			txt(x, y, scale, argb, text);
		else
			txt_scaled(x, zoomed_y, font_of, scroll_zoom, argb, text);
		return;
	}
	// When each text on screen began: a row's and a window's can show at once.
	static struct {
		char text[256];
		int64_t since, drawn;
	} slots[SLOTS];
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	const int64_t ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
	int slot = 0, oldest = 0;
	while (slot < SLOTS && strncmp(slots[slot].text, text, sizeof slots[0].text - 1)) {
		if (slots[slot].drawn < slots[oldest].drawn)
			oldest = slot;
		slot++;
	}
	// Another text, or the same one come back to, begins at its start.
	if (slot == SLOTS) {
		slot = oldest;
		snprintf(slots[slot].text, sizeof slots[0].text, "%.255s", text);
		slots[slot].since = ms;
	} else if (ms - slots[slot].drawn > 300) {
		slots[slot].since = ms;
	}
	slots[slot].drawn = ms;
	const int64_t over = width - avail, moving = over * 1000 / SPEED;
	const int64_t at = (ms - slots[slot].since) % (WAIT_MS + moving + END_MS);
	const int64_t offset = at < WAIT_MS ? 0 : at - WAIT_MS >= moving ? over : (at - WAIT_MS) * SPEED / 1000;
	// Cut to its room, within whatever is cutting the menu already.
	const bool outer = clip_on;
	const int32_t ox = clip_x, oy = clip_y, ow = clip_w, oh = clip_h;
	int32_t left = x + g_dx, top = y + g_dy, right = left + avail, bottom = top + 44;
	if (outer) {
		clip_end();
		left = left > ox ? left : ox;
		top = top > oy ? top : oy;
		right = right < ox + ow ? right : ox + ow;
		bottom = bottom < oy + oh ? bottom : oy + oh;
	}
	clip_begin(left, top, right - left, bottom - top);
	if (scroll_zoom == 1.0f)
		txt(x - (int32_t)offset, y, scale, argb, text);
	else
		txt_scaled(x - (int32_t)offset, zoomed_y, font_of, scroll_zoom, argb, text);
	clip_end();
	if (outer)
		clip_begin(ox, oy, ow, oh);
}

// Its rows, shown of them from items[first] on, from (x0, y) down; alpha is the menu's own.
static void draw_flyout_rows(const FlyItem *items, int first, int shown, int chosen, int32_t x0, int32_t y, int32_t w, float alpha)
{
	enum { ICON_PX = 27, PAD = 22 };
	// The rows slide in from the side the folder was opened from, and fade in as they settle.
	popup_slide *= 0.78f;
	if (popup_slide > -0.5f && popup_slide < 0.5f)
		popup_slide = 0.0f;
	const int32_t keep_dx = g_dx;
	const float keep_alpha = g_alpha;
	clip_begin(x0 + keep_dx, y + g_dy, w, shown * FLYOUT_ROW);
	g_dx = keep_dx + (int32_t)popup_slide;
	g_alpha = alpha * (1.0f - fabsf(popup_slide) / (float)POPUP_SLIDE);
	scroll_zoom = FLYOUT_TEXT;
	for (int n = 0; n < shown; n++) {
		const int i = first + n;
		const int32_t row = y + n * FLYOUT_ROW;
		const bool on = i == chosen;
		const uint32_t ink = on ? 0xFFFFFFFF : theme.row_text;
		rect(x0, row, w, FLYOUT_ROW - 1, on ? sel_fill(SEL_FLYOUT, accent_dark()) : COLOR_ROW_BG);
		rect(x0, row + FLYOUT_ROW - 1, w, 1, theme.row_line);
		int32_t tx = x0 + PAD;
		if (items[i].swatch) {
			rect(x0 + PAD, row + 14, 22, 22, 0xFFFFFFFF);
			rect(x0 + PAD + 1, row + 15, 20, 20, items[i].swatch);
			tx += 36;
		} else if (items[i].icon >= 0) {
			icon_draw(items[i].icon, x0 + PAD, row + (FLYOUT_ROW - ICON_PX) / 2, ICON_PX, ICON_PX, ink);
			tx += ICON_PX + 13;
		}
		// The value, and its animated dots if it has them: the width is that of the word with all three, so that the word stays still.
		char value_text[80];
		snprintf(value_text, sizeof value_text, "%s", items[i].value);
		const size_t value_len = strlen(value_text);
		const bool dotted = value_len > 0 && value_text[value_len - 1] == FLY_DOTS_MARK;
		int32_t vw;
		if (dotted) {
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			const int phase = (int)(((int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000) / 350 % 3);
			value_text[value_len - 1] = 0;
			char widest[80];
			snprintf(widest, sizeof widest, "%s...", value_text);
			vw = font_width_scaled(FONT_SMALL, FLYOUT_TEXT, widest);
			snprintf(value_text + value_len - 1, sizeof value_text - value_len + 1, "%s", phase == 0 ? "." : phase == 1 ? ".." : "...");
		} else {
			vw = font_width_scaled(FONT_SMALL, FLYOUT_TEXT, value_text);
		}
		const int32_t room = x0 + w - PAD - tx - (value_text[0] ? vw + 16 : 0);
		// The chosen label's top is set so that its baseline is the others', row + 32.
		if (on) {
			txt_scrolling(tx, row + 2, 2, ink, items[i].full ? items[i].full : items[i].label, room);
		} else {
			char fitted[NAME_BYTES + 8];
			// (Fitted by the usual widths: the words are 93 hundredths of those.)
			fit_px(FONT_MEDIUM, items[i].label, (int32_t)((float)room / FLYOUT_TEXT), fitted, sizeof fitted);
			txt_scaled(tx, row + 32, FONT_MEDIUM, FLYOUT_TEXT, ink, fitted);
		}
		if (value_text[0])
			txt_scaled(x0 + w - PAD - vw, row + 29, FONT_SMALL, FLYOUT_TEXT,
				on ? 0xFFFFFFFF : mix_color(theme.row_text, COLOR_ROW_BG, 0.4f), value_text);
	}
	scroll_zoom = 1.0f;
	clip_end();
	g_dx = keep_dx;
	g_alpha = keep_alpha;
}

// ---- what would end an install in progress: asked about first


// Whether it has to wait for an answer: with an install in progress the warning opens, and the caller leaves it be.
static bool guard_blocks(int what)
{
	if (!install_busy())
		return false;
	if (flyout != WARN_PAGE) {
		guard_back = flyout;
		guard_back_sel = fly_sel;
		sfx_play(SFX_OPEN);
	}
	guard_asked = what;
	flyout = WARN_PAGE;
	// On "Keep installing".
	fly_sel = 1;
	popup_slide = 0.0f;
	return true;
}

static void guard_keep(void)
{
	// A question about deleting isn't gone back to: it would only be asked again.
	flyout = guard_back == 15 || guard_back == WARN_PAGE ? -1 : guard_back;
	fly_sel = guard_back_sel;
}

// The install is cancelled, with the queue; what was asked for is done once it has stopped.
static void guard_agree(void)
{
	guard_waiting = guard_asked;
	if (install_busy()) {
		god_cancel = true;
		iso_progress.cancel = true;
		if (queue_count > 1)
			queue_count = 1;
	}
	flyout = 13;
	fly_sel = 0;
}

#include "apps_ui.h"
#include "video_ui.h"
#include "media_ui.h"

static void draw_popup(void)
{
	enum { TITLE = FLYOUT_TITLE, ROW = FLYOUT_ROW, VISIBLE = 9 };
	if (popup_e <= 0.0f)
		return;
	FlyItem items[FLY_MAX];
	const int count = fly_items(popup_page, items, ui_pad_connected, ui_confirming);
	const int chosen = fly_sel < (uint32_t)count ? (int)fly_sel : 0;
	// A long list scrolls to keep the chosen row in view.
	static int first;
	if (chosen < first)
		first = chosen;
	if (chosen >= first + VISIBLE)
		first = chosen - VISIBLE + 1;
	if (first > count - VISIBLE)
		first = count > VISIBLE ? count - VISIBLE : 0;
	const int shown = count < VISIBLE ? count : VISIBLE;
	const int32_t W = (popup_page >= 9 && popup_page < BUTTONS_PAGE) || popup_page == WARN_PAGE ? 576 : 468;
	const float keep_alpha = g_alpha;
	const int32_t keep_dy = g_dy;
	g_alpha = keep_alpha * popup_e;
	g_dy = keep_dy + (int32_t)((1.0f - popup_e) * 30.0f);
	rect(0, -g_dy, (int32_t)screen_w, (int32_t)screen_h, 0xC0000000);
	if (popup_page == 21) {
		draw_controller_test();
		g_alpha = keep_alpha;
		g_dy = keep_dy;
		return;
	}
	if (popup_page == 16) {
		// The minigames from the library: their window in the middle.
		const int32_t window_w = 477, window_h = 459;
		draw_play_window(((int32_t)screen_w - window_w) / 2, ((int32_t)screen_h - window_h) / 2 - 6, window_w, window_h);
		g_dx = 0;
		g_alpha = keep_alpha;
		g_dy = keep_dy;
		return;
	}
	if (popup_page == 13) {
		// The copy's progress: the name, a bar, how far and how fast, and what the buttons do now. The games, when they're
		// asked for, come up beside it as it slides to the left.
		enum { PW = 640, PH = 230, BAR_H = 14, SIDE = 40, WINDOW_GAP = 30 };
		popup_slide = 0.0f;
		const float se = play_slide * play_slide * (3.0f - 2.0f * play_slide);
		const int32_t centred = ((int32_t)screen_w - PW) / 2;
		const int32_t px = centred + (int32_t)((float)(SIDE - centred) * se), py = ((int32_t)screen_h - PH) / 2;
		rect(px, py, PW, PH, COLOR_ROW_BG);
		rect(px, py, PW, 54, mix_color(COLOR_ROW_BG, 0xFF000000, 0.55f));
		rect(px, py + 54, PW, 2, accent_color);
		char title_text[40];
		if (install_busy() && queue_total > 1) {
			const int number = queue_done + queue_failed + 1;
			snprintf(title_text, sizeof title_text, "Installing %d of %d", number < queue_total ? number : queue_total, queue_total);
		} else {
			snprintf(title_text, sizeof title_text, "Installing");
		}
		txt(px + 24, py + 6, 2, 0xFFFFFFFF, title_text);
		char line[120];
		txt_scrolling(px + 24, py + 76, 2, theme.row_text, cur_full[0] ? cur_full : cur_name, PW - 48);
		const uint64_t all_total = install_kind ? iso_progress.total : god_total;
		const uint64_t total = all_total ? all_total : 1;
		const uint64_t shown_done = install_kind ? iso_progress.done : god_done;
		const uint64_t done = shown_done > total ? total : shown_done;
		const int32_t bar_w = PW - 48;
		rect(px + 24, py + 128, bar_w, BAR_H, theme.row_line);
		rect(px + 24, py + 128, (int32_t)((uint64_t)bar_w * done / total), BAR_H, accent_color);
		const int state = install_busy() ? GOD_COPYING : god_state;
		const long elapsed = (long)(time(NULL) - god_started);
		const unsigned mb_done = (unsigned)(done >> 20), mb_total = (unsigned)(all_total >> 20);
		if (state == GOD_COPYING && install_kind && iso_progress.total == 0) {
			snprintf(line, sizeof line, "Reading the disc image...");
		} else if (state == GOD_COPYING && !god_cancel) {
			snprintf(line, sizeof line, "%s%u of %u MB   %u%%   %u MB/s", addons_state == 1 ? "Add-on content: " : "", mb_done, mb_total,
				(unsigned)(done * 100 / total),
				elapsed > 0 ? (unsigned)(mb_done / (unsigned)elapsed) : 0u);
		} else if (god_cancel && state == GOD_COPYING) {
			snprintf(line, sizeof line, "Cancelling, and taking away what was copied...");
		} else if (state == GOD_CANCELLED && addons_state == 2) {
			snprintf(line, sizeof line, "Cancelled. The game is installed, but not all its add-ons.");
		} else if (state == GOD_CANCELLED && queue_done > 0) {
			snprintf(line, sizeof line, "Cancelled. %d installed before that; the rest was dropped.", queue_done);
		} else if (state == GOD_CANCELLED) {
			snprintf(line, sizeof line, "Cancelled. Everything that was copied has been removed.");
		} else if (queue_done > 0 && queue_failed > 0) {
			snprintf(line, sizeof line, "%d installed, %d failed. Restart the dashboard to see them.", queue_done, queue_failed);
		} else if (queue_done > 1) {
			snprintf(line, sizeof line, "%d installed. Restart the dashboard to see them.", queue_done);
		} else if (queue_done == 1) {
			snprintf(line, sizeof line, "Installed. Restart the dashboard to see it.");
		} else {
			snprintf(line, sizeof line, "%s", god_message[0] ? god_message : "The install failed.");
		}
		txt(px + 24, py + 156, 1, theme.row_text, line);
		if (play_ui == PLAY_NONE && !guard_waiting) {
			static const Hint copying_hints[] = { { ICON_A, false, "Background" }, { ICON_B, false, "Cancel" }, { ICON_X, false, "Add to queue" },
				{ ICON_Y, false, "Minigames" } };
			static const Hint done_hints[] = { { ICON_A, false, "Restart the dashboard" }, { ICON_B, false, "Go back" } };
			static const Hint back_hints[] = { { ICON_B, false, "Go back" } };
			if (state == GOD_COPYING)
				hints_show_under(copying_hints, 4, px, py + PH);
			else if (queue_done > 0)
				hints_show_under(done_hints, 2, px, py + PH);
			else
				hints_show_under(back_hints, 1, px, py + PH);
		}
		if (play_ui != PLAY_NONE && state != GOD_COPYING) {
			// The install ended while the games were open: they stay, and this says how to get to the buttons.
			static const Hint leave_done[] = { { ICON_B, false, "Close the window to restart" } };
			static const Hint leave_other[] = { { ICON_B, false, "Close the window" } };
			if (queue_done > 0)
					hints_show_under(leave_done, 1, px, py + PH);
			else
				hints_show_under(leave_other, 1, px, py + PH);
		}
		if (se > 0.004f) {
			const int32_t gx = SIDE + PW + WINDOW_GAP, gw = (int32_t)screen_w - SIDE - gx, gh = 459;
			const int32_t gy = ((int32_t)screen_h - gh) / 2 - 6;
			g_alpha = keep_alpha * popup_e * se;
			g_dx = (int32_t)((1.0f - se) * 140.0f);
			draw_play_window(gx, gy, gw, gh);
		}
		g_dx = 0;
		g_alpha = keep_alpha;
		g_dy = keep_dy;
		return;
	}
	// What the buttons do is in the strip at the screen's corner, not in the window; only the warning has a line of its own.
	const int32_t footer = popup_page == WARN_PAGE ? 42 : 0;
	const int32_t h = TITLE + shown * ROW + footer;
	const int32_t x0 = ((int32_t)screen_w - W) / 2, y0 = ((int32_t)screen_h - h) / 2;
	rect(x0, y0, W, h, COLOR_ROW_BG);
	char title[256];
	if (popup_page == 10 && br_path[0]) {
		// The end of the folder's path, if it's long.
		const size_t length = strlen(br_path);
		snprintf(title, sizeof title, "%s%.40s", length > 40 ? "..." : "", br_path + (length > 40 ? length - 40 : 0));
	} else {
		snprintf(title, sizeof title, "%s", popup_page == LIGHT_COLOUR_PAGE ? "Light colour" : popup_page == LIGHT_LEVEL_PAGE ? "Light brightness" : popup_page == SPEAKER_PAGE ? "Controller speaker" : popup_page == WARN_PAGE ? "A game is being installed" : popup_page == HIDE_PAGE ? games[hide_tile].name : popup_page == BUTTONS_PAGE ? "Button style" : popup_page == VOLUME_PAGE ? "Volume" : popup_page == 6 ? "Presets" : popup_page == 7 ? "Tile colour" :
			popup_page == 8 ? "Background" : popup_page == 9 ? "Choose a game" : popup_page == 14 ? "Where to look" : popup_page == 11 ? "Autoinstaller" : popup_page == 23 ? "Turn off the console?" : popup_page == 20 ? "Turn Bluetooth off?" : popup_page == 19 ? "Reboot the console?" : popup_page == 18 ? "Bluetooth devices" : popup_page == 17 ? "Bluetooth dongle" : popup_page == 15 ? (games[detail_game].shortcut ? "Remove this tile?" : "Delete this game?") : "Choose a picture");
	}
	if (popup_page == 18 && (!strcmp(bt_scan, "searching") || !strcmp(bt_scan, "naming"))) {
		// While it searches: the title's dots go one, two, three and round again.
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		const int phase = (int)(((int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000) / 350 % 3);
		snprintf(title, sizeof title, "Searching%s", phase == 0 ? "." : phase == 1 ? ".." : "...");
	}
	draw_flyout_title(title, x0, y0, W);
	draw_flyout_rows(items, first, shown, chosen, x0, y0 + TITLE, W, keep_alpha * popup_e);
	if (footer) {
		g_alpha = keep_alpha * popup_e;
		const int32_t fy = y0 + TITLE + shown * ROW;
		rect(x0, fy, W, footer, mix_color(COLOR_ROW_BG, 0xFF000000, 0.35f));
		// No buttons to explain here, only what cancelling does.
		txt(x0 + 24, fy + footer / 2 - 10, 1, theme.row_text, "What it has copied so far is removed.");
	}
	// What the buttons do: A installs the game, or starts the queue when there is one; X puts the game on the queue or takes it
	// off; Y goes to how an install is doing. The pages that aren't choices of this kind leave the footer's own.
	if (popup_e > 0.5f && (popup_page == 11 || (popup_page == 10 && br_folder_mode) || popup_page == 18 || popup_page == 19 ||
		popup_page == 20 || popup_page == 23)) {
		char start_label[32];
		Hint hints[5];
		int hint_count = 0;
		if (popup_page == 19 || popup_page == 20 || popup_page == 23) {
			hints[hint_count++] = (Hint){ ICON_A, false, "Choose" };
		} else if (popup_page == 10) {
			hints[hint_count++] = (Hint){ ICON_A, false, "Open, or search the folder" };
		} else if (popup_page == 18) {
			hints[hint_count++] = (Hint){ ICON_A, false, "Pair" };
			hints[hint_count++] = (Hint){ ICON_X, false, "Search again" };
			hints[hint_count++] = (Hint){ ICON_Y, false, bt_auto ? "Auto-connect: on" : "Auto-connect: off" };
		} else {
			if (!install_busy() && queue_count > 0) {
				snprintf(start_label, sizeof start_label, "Start queue (%d)", queue_count);
				hints[hint_count++] = (Hint){ ICON_A, false, start_label };
			} else {
				hints[hint_count++] = (Hint){ ICON_A, false, install_busy() ? "Queue" : "Install" };
			}
			hints[hint_count++] = (Hint){ ICON_X, false, install_busy() || queue_count > 0 ? "Add or remove" : "Queue" };
		}
		if (popup_page < 18 && popup_page != 10 && install_busy())
			hints[hint_count++] = (Hint){ ICON_Y, false, "Progress" };
		hints[hint_count++] = (Hint){ ICON_B, false, "Back" };
		hints_show_under(hints, hint_count, x0, y0 + h);
	} else if (popup_e > 0.5f) {
		// The plain choices say the same: under the window.
		static const Hint choose[] = { { ICON_A, false, "Select" }, { ICON_B, false, "Back" } };
		hints_show_under(choose, 2, x0, y0 + h);
	}
	g_alpha = keep_alpha;
	g_dy = keep_dy;
}
// ---- the library: every game, as a grid of small covers

enum { LIB_COLS = 5, LIB_W = TILE_W, LIB_H = TILE_H, LIB_GAP = GAP, LIB_VISIBLE = 2 };
static uint32_t lib_list[MAX_GAMES];
static uint32_t lib_count;

// Going into the hidden folder and out again swaps one list for the other the way the library comes in: the list that was there
// goes up (dir 1) or down (dir -1) as it fades, and the new one comes from the other side. lib_swap runs from 0 to 1.
static uint32_t lib_old[MAX_GAMES];
static uint32_t lib_old_count, lib_old_sel;
static float lib_old_scroll, lib_swap = 1.0f;
static int lib_swap_dir;

static void lib_snapshot(uint32_t sel, float scroll, int dir)
{
	memcpy(lib_old, lib_list, sizeof lib_old);
	lib_old_count = lib_count;
	lib_old_sel = sel;
	lib_old_scroll = scroll;
	lib_swap = 0.0f;
	lib_swap_dir = dir;
}

// Fills the library's list: the games' or the apps', ending in the Hidden tile if anything is hidden, or the hidden ones.
static void library_fill(bool apps, bool hidden)
{
	lib_count = 0;
	snprintf(games[HIDDEN_TILE].name, sizeof games[HIDDEN_TILE].name, "Hidden");
	if (hidden) {
		const uint32_t *const list = apps ? hidden_apps : hidden_games;
		const uint32_t count = apps ? hidden_apps_count : hidden_games_count;
		for (uint32_t i = 0; i < count; i++)
			lib_list[lib_count++] = list[i];
		return;
	}
	if (apps) {
		for (uint32_t i = 0; i < all_apps_count; i++)
			lib_list[lib_count++] = all_apps[i];
	} else {
		for (uint32_t i = 0; i < all_count; i++)
			lib_list[lib_count++] = all_list[i];
		lib_list[lib_count++] = MINIGAMES_TILE;
	}
	if (apps ? hidden_apps_count : hidden_games_count)
		lib_list[lib_count++] = HIDDEN_TILE;
}

static void lib_tile_rect(uint32_t index, float first_row, int32_t *x, int32_t *y)
{
	*x = ((int32_t)screen_w - (LIB_COLS * LIB_W + (LIB_COLS - 1) * LIB_GAP)) / 2 + (int32_t)(index % LIB_COLS) * (LIB_W + LIB_GAP);
	*y = TOP_Y + (int32_t)(((float)(index / LIB_COLS) - first_row) * (float)(LIB_H + LIB_GAP) + 0.5f);
}

// first_row is a fraction while the rows scroll: the ones going out fade at the top and the ones coming in rise from the
// bottom, all inside a band the shape of the library so that nothing goes over the titles or the footer.
static void draw_library(uint32_t sel, float first_row)
{
	const float keep_alpha = g_alpha;
	const int32_t top = TOP_Y - 30;
	clip_begin(g_dx, top + g_dy, (int32_t)screen_w, TOP_Y + LIB_VISIBLE * (LIB_H + LIB_GAP) + 14 - top);
	for (uint32_t pass = 0; pass < 2; pass++) {
		for (uint32_t i = 0; i < lib_count; i++) {
			const float place = (float)(i / LIB_COLS) - first_row;
			if (place <= -1.0f || place >= (float)LIB_VISIBLE || (i == sel) != (pass == 1))
				continue;
			const float fade = place < 0.0f ? 1.0f + place : place > (float)(LIB_VISIBLE - 1) ? (float)LIB_VISIBLE - place : 1.0f;
			int32_t x, y;
			lib_tile_rect(i, first_row, &x, &y);
			g_alpha = keep_alpha * fade;
			draw_tile(lib_list[i], x, y, LIB_W, LIB_H, tile_tween[lib_list[i]].value, i == sel, false);
		}
	}
	clip_end();
	g_alpha = keep_alpha;
}

static void watch_guide(void);
// A meter of how busy each hardware thread is, on while game:/meter.txt is there when the dashboard starts. On each, a thread
// of the lowest priority there is watches the clock: it runs only when nothing else wants that hardware thread, so the time it
// sees go by in small steps was spare. It is left out of ordinary use, as it keeps the processor from resting.
static volatile uint32_t meter_spare[XSDK_HARDWARE_THREADS];

static inline uint32_t meter_clock(void)
{
	uint32_t ticks;
	__asm__ volatile("mftb %0" : "=r"(ticks));
	return ticks;
}

static void *meter_idle_thread(void *argument)
{
	const uint32_t at = (uint32_t)(uintptr_t)argument;
	(void)xsdk_thread_move(at);
	// At an ordinary priority this loop would take the processor from everything else: not without the lowest.
	if (!NT_SUCCESS(xsdk_thread_set_priority(XSDK_CURRENT_THREAD, XSDK_PRIORITY_MIN, NULL)))
		return NULL;
	// A longer step than this is time something else had: about 4 us of the 50 MHz clock.
	const uint32_t most = 200;
	uint32_t before = meter_clock();
	for (;;) {
		// Waits a moment, and gives the other hardware thread of the core the better share while it does.
		__asm__ volatile("or 1,1,1; or 31,31,31; or 31,31,31; or 31,31,31; or 2,2,2");
		const uint32_t now = meter_clock();
		if (now - before < most)
			meter_spare[at] += now - before;
		before = now;
	}
	return NULL;
}

static void *meter_report_thread(void *argument)
{
	(void)argument;
	uint32_t before[XSDK_HARDWARE_THREADS] = { 0 };
	uint32_t clock_before = meter_clock();
	for (;;) {
		sleep(5);
		const uint32_t now = meter_clock(), span = now - clock_before;
		clock_before = now;
		unsigned busy[XSDK_HARDWARE_THREADS];
		for (int i = 0; i < XSDK_HARDWARE_THREADS; i++) {
			const uint32_t spare = meter_spare[i], gone = spare - before[i];
			before[i] = spare;
			busy[i] = gone >= span ? 0 : (unsigned)(100u - (uint64_t)gone * 100u / span);
		}
		char line[240];
		// What the downloads are doing meanwhile (read as the drawing thread leaves it: a line may be a moment out).
		unsigned down = 0, up = 0, peers = 0, checking = 0;
		for (int i = 0; i < tr_count; i++) {
			down += tr_list[i].down_rate;
			up += tr_list[i].up_rate;
			peers += (unsigned)tr_list[i].peers;
			checking += tr_list[i].state == TORRENT_CHECKING;
		}
		const int length = snprintf(line, sizeof line, "[%u] busy %%: 0:%u 1:%u 2:%u 3:%u 4:%u 5:%u; video %d, screen %d; "
			"down %u KB/s, up %u KB/s, peers %u, checking %u\n", scan_ms() / 1000u, busy[0], busy[1], busy[2], busy[3], busy[4],
			busy[5], (int)vid_on, (int)app_screen, down / 1024, up / 1024, peers, checking);
		const int fd = !logging_on() ? -1 : (logs_folder(), open("game:/logs/cores.log", O_WRONLY | O_CREAT | O_APPEND, 0666));
		if (fd >= 0) {
			(void)write(fd, line, (size_t)length);
			close(fd);
		}
	}
	return NULL;
}

static void meter_start(void)
{
	if (!file_exists("game:/meter.txt"))
		return;
	pthread_t thread;
	for (uint32_t i = 0; i < XSDK_HARDWARE_THREADS; i++)
		if (pthread_create(&thread, NULL, meter_idle_thread, (void *)(uintptr_t)i) == 0)
			(void)pthread_detach(thread);
	if (pthread_create(&thread, NULL, meter_report_thread, NULL) == 0)
		(void)pthread_detach(thread);
}

// Where the frame loop is, for the heartbeat: 1 waiting for a free buffer, 2 drawing, 3 handing the frame over, 4 done.
static volatile unsigned guide_stage, guide_frames;

// ---- the log kept for a freeze: to find, after the console froze, about when it did and what was going on
//
// Every ten seconds a line goes to game:\logs\alive.log and is put on the disk at once: the clock, how long since the last
// line, the frames drawn, the memory, the controllers and the downloads. The last line of a frozen run says when it stopped
// and in what state. Each minute the end of the dashboard's own log is copied to game:\logs\session.log as well. The runs'
// logs are kept, three back (alive.1.log to alive.3.log, session.1.log to session.3.log): a freeze is read after a restart or
// two, and a run too short to say anything (the first start after the console's boot ends in a restart) isn't kept.

enum { ALIVE_SECONDS = 10, ALIVE_BEATS_PER_COPY = 6, ALIVE_COPY_BYTES = 128 * 1024, ALIVE_LOG_MOST = 512 * 1024, ALIVE_KEEP_MIN = 1500 };

// name.log becomes name.1.log, that name.2.log, that name.3.log (which goes). A name.log under min bytes is only removed.
static void alive_shift(const char *stem, off_t min)
{
	char from[96], to[96];
	snprintf(from, sizeof from, "%s.log", stem);
	struct stat info;
	if (stat(from, &info) != 0)
		return;
	if (info.st_size < min) {
		(void)unlink(from);
		return;
	}
	for (int n = 2; n >= 0; n--) {
		if (n == 0)
			snprintf(from, sizeof from, "%s.log", stem);
		else
			snprintf(from, sizeof from, "%s.%d.log", stem, n);
		snprintf(to, sizeof to, "%s.%d.log", stem, n + 1);
		(void)rename(from, to);
	}
}

// One line to the end of a file, and on to the disk before this returns.
static void alive_put(const char *path, const char *line, size_t length)
{
	const int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
	if (fd < 0)
		return;
	(void)write(fd, line, length);
	(void)fsync(fd);
	close(fd);
}

// The end of the dashboard's own log, which its next start begins again, copied where the next start keeps it.
static void alive_copy_log(char *buffer)
{
	const char *const from = xsdk_log_path();
	if (!from)
		return;
	const int in = open(from, O_RDONLY);
	if (in < 0)
		return;
	struct stat info;
	ssize_t got = -1;
	if (fstat(in, &info) == 0) {
		const off_t start = info.st_size > ALIVE_COPY_BYTES ? info.st_size - ALIVE_COPY_BYTES : 0;
		if (lseek(in, start, SEEK_SET) == start)
			got = read(in, buffer, ALIVE_COPY_BYTES);
	}
	close(in);
	if (got <= 0)
		return;
	const int out = open("game:/logs/session.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (out < 0)
		return;
	(void)write(out, buffer, (size_t)got);
	(void)fsync(out);
	close(out);
}

// How many controllers the Bluetooth plugin says are connected (read from its memory, as the pad reads are); -1 if it isn't there.
static int alive_pads(void)
{
	if (!bt_enabled || bt_pads_address < 0x91440000u || bt_pads_address >= 0x91580000u || (bt_pads_address & 3))
		return -1;
	const BtShared *const shared = (const BtShared *)(uintptr_t)bt_pads_address;
	if (shared->magic != 0x50414431u)
		return -1;
	int count = 0;
	for (int i = 0; i < 4; i++)
		count += shared->connected[i] != 0;
	return count;
}

static void *alive_thread(void *argument)
{
	(void)argument;
	(void)xsdk_thread_move(PLACE_ASSETS);
	logs_folder();
	alive_shift("game:/logs/alive", ALIVE_KEEP_MIN);
	alive_shift("game:/logs/session", 0);
	char *const buffer = malloc(ALIVE_COPY_BYTES);
	unsigned long long last_ms = 0;
	unsigned last_frames = 0, beat = 0;
	for (;;) {
		sleep(ALIVE_SECONDS);
		if (!logging_on())
			continue;
		struct timespec now_mono;
		(void)clock_gettime(CLOCK_MONOTONIC, &now_mono);
		const unsigned long long now_ms = (unsigned long long)now_mono.tv_sec * 1000ULL + (unsigned long long)now_mono.tv_nsec / 1000000ULL;
		const unsigned gap = last_ms ? (unsigned)(now_ms - last_ms) : 0;
		last_ms = now_ms;
		const unsigned frames = guide_frames, step = guide_stage;
		const unsigned drawn = frames - last_frames;
		last_frames = frames;
		MM_QUERY_STATISTICS_RESULT memory = { .size = sizeof memory };
		const bool known = NT_SUCCESS(MmQueryStatistics(&memory));
		const struct mallinfo heap = mallinfo();
		// What the downloads are doing (read as the drawing thread leaves it: a moment out at most).
		unsigned down = 0, up = 0, peers = 0, checking = 0;
		const int downloads = tr_count;
		for (int i = 0; i < downloads; i++) {
			down += tr_list[i].down_rate;
			up += tr_list[i].up_rate;
			peers += (unsigned)tr_list[i].peers;
			checking += tr_list[i].state == TORRENT_CHECKING;
		}
		const time_t now = time(NULL);
		struct tm clock;
		char at[16] = "?";
		if (localtime_r(&now, &clock))
			(void)strftime(at, sizeof at, "%H:%M:%S", &clock);
		char line[420];
		const int length = snprintf(line, sizeof line,
			"[%llu.%03u] %s gap %u ms; frames %u (+%u, step %u), screen %d, video %d; MB free: title %u, system %u; "
			"MB used: title heap %u, kernel %u, system cache %u; malloc %u KB; pads %d; downloads %d, down %u up %u KB/s, "
			"peers %u, checking %u; install %d\n",
			now_ms / 1000ULL, (unsigned)(now_ms % 1000ULL), at, gap, frames, drawn, step, (int)app_screen, (int)vid_on,
			known ? (unsigned)(memory.title.available_pages / 256) : 0u, known ? (unsigned)(memory.system.available_pages / 256) : 0u,
			known ? (unsigned)(memory.title.heap_pages / 256) : 0u, known ? (unsigned)(memory.kernel_pages / 256) : 0u,
			known ? (unsigned)(memory.system.cache_pages / 256) : 0u, (unsigned)(heap.uordblks / 1024), alive_pads(), downloads,
			down / 1024, up / 1024, peers, checking, (int)install_busy());
		if (length > 0) {
			alive_put("game:/logs/alive.log", line, (size_t)(length < (int)sizeof line ? length : (int)sizeof line - 1));
			struct stat info;
			// Past 512 KB it becomes alive.1.log (the older ones move on) and a new one starts.
			if (stat("game:/logs/alive.log", &info) == 0 && info.st_size > ALIVE_LOG_MOST)
				alive_shift("game:/logs/alive", 0);
		}
		if (++beat % ALIVE_BEATS_PER_COPY == 0) {
			boot_log("alive: clock %s; frames %u (step %u), screen %d, video %d; free MB title %u, system %u; downloads %d, %u KB/s, "
				"peers %u", at, frames, step, (int)app_screen, (int)vid_on,
				known ? (unsigned)(memory.title.available_pages / 256) : 0u,
				known ? (unsigned)(memory.system.available_pages / 256) : 0u, downloads, down / 1024, peers);
			if (buffer)
				alive_copy_log(buffer);
		}
	}
	return NULL;
}

// A test: game:/dump_xam.txt makes the start copy XAM's code (the module the launching is done by) to game:/xamdump/xam.bin, with
// where it lies in xam.txt, to be read on a PC to see how the stock dashboard's way of starting a game differs from ours. The
// switch goes first, so a start that hangs on it isn't repeated. It reads only what the module's own entry says it holds.
static void *xam_dump_thread(void *unused)
{
	(void)unused;
	(void)unlink("game:/dump_xam.txt");
	(void)mkdir("game:/xamdump", 0777);
	HANDLE module = 0;
	if (XexGetModuleHandle("xam.xex", &module) != 0 || !module) {
		xsdk_log_write("dump: xam.xex has no handle");
		return NULL;
	}
	const LDR_DATA_TABLE_ENTRY *const entry = (const LDR_DATA_TABLE_ENTRY *)(uintptr_t)module;
	const uint32_t base = entry->image_base, size = entry->image_size;
	FILE *const text = fopen("game:/xamdump/xam.txt", "w");
	if (text) {
		fprintf(text, "dll_base %08X image_base %08X image_size %08X full_image_size %08X entry %08X\n", (unsigned)entry->dll_base,
			(unsigned)base, (unsigned)size, (unsigned)entry->full_image_size, (unsigned)entry->entry_point);
		static const uint32_t ordinals[] = { 0x1A4, 0x263, 0x1A5, 0x1A6, 0x1A3 };
		for (size_t i = 0; i < sizeof ordinals / sizeof ordinals[0]; i++) {
			void *address = NULL;
			const NTSTATUS status = XexGetProcedureAddress(module, ordinals[i], &address);
			fprintf(text, "ordinal %X: status %08X address %p\n", (unsigned)ordinals[i], (unsigned)status, address);
		}
		fclose(text);
	}
	xsdk_log_write("dump: xam.xex at %08X, %u bytes", (unsigned)base, (unsigned)size);
	if (!base || !size || size > 32u * 1024 * 1024)
		return NULL;
	FILE *const out = fopen("game:/xamdump/xam.bin", "wb");
	if (!out)
		return NULL;
	for (uint32_t at = 0; at < size; at += 0x1000) {
		const uint32_t take = size - at < 0x1000 ? size - at : 0x1000;
		fwrite((const void *)(uintptr_t)(base + at), 1, take, out);
	}
	fclose(out);
	xsdk_log_write("dump: xam.xex written");
	return NULL;
}

static void alive_start(void)
{
	pthread_t thread;
	struct stat dump_switch;
	if (stat("game:/dump_xam.txt", &dump_switch) == 0 && pthread_create(&thread, NULL, xam_dump_thread, NULL) == 0)
		(void)pthread_detach(thread);
	if (pthread_create(&thread, NULL, alive_thread, NULL) == 0)
		(void)pthread_detach(thread);
}

static void run(void)
{
	uint32_t tab = TAB_GAMES;
	uint32_t selected[TABS] = { 0, 0, 0 };
	// A tile was hidden or shown: the pages' lists are to be made again.
	bool lists_changed = false;
	int32_t scroll = 0;
	char message[64] = "";
	bool confirming = false;
	Repeat left = { 0 }, right = { 0 }, up = { 0 }, down = { 0 };
	bool a_was = true, lb_was = true, rb_was = true, y_was = true, b_was = true;
	// The details panel, and the fade to black before a game starts (-1 for none, then frames since it began).
	bool details = false;
	// The flyout open over the settings (-1 for none) and its chosen row; the library of all games, its chosen game and the
	// first row of the grid in view.

	bool library = false;
		// Whether the library is the apps' (the All apps folder) and not the games'.
		bool library_apps = false;
		// Whether it is the folder of the games or apps hidden from the grid, and where the library was when it was opened.
		bool library_hidden = false;
		uint32_t lib_saved_sel = 0, lib_saved_first = 0;
	uint32_t lib_sel = 0, lib_first = 0;
	// Where the rows of the library are while they scroll to lib_first, in rows.
	float lib_scroll = 0.0f;
	// How far the library has come in, by time and then eased, as the settings page does.
	Slide lib_slide = { 0.0f, 0.0f, 0.0f, 1.0f };
	int launch_fade = -1;
	// The frame of the launch at which the game's art began to come in; -1 while it's still being got ready.
	int art_start = -1;
	uint32_t launch_game = 0;

	enum { LAUNCH_FRAMES = 34, LAUNCH_BLACK_FRAMES = 10 };
	// Changing tab pans: the page there fades out as it slides away and the one coming in slides from the other side, on
	// a Bezier curve, while the titles above trade sizes. pan_t is how far through, 0 to 1; tab_from is the page leaving.
	float pan_t = 0.0f;
	PanStart tab_start = { 0.0f, 1.0f };
	uint32_t tab_from = TAB_GAMES;
	int32_t tab_dir = 0;
	// -1 or 1 once the pad has gone left or right past the last tile, for the next frame to change the tab.
	int32_t edge_tab = 0;
	// A selected tile grows on a spring: when the selection moves to it, it first shrinks a little, then opens past its
	// size and settles. Each page keeps its own selected tile grown.
	float row_grow[SETTING_ROWS] = { 0 };
	Tween row_tween[SETTING_ROWS];
	bool first_frame = true;
	unsigned launch_chosen = 0;
	for (uint32_t frame = 0;; frame++) {
		if (launch_fade < 0)
			launch_chosen = 0;
		else if (!launch_chosen)
			launch_chosen = scan_ms();
		{
			// Every 300 frames, how long the frames take and how soon the sounds start, to the log.
			static struct timespec last_time;
			static uint32_t timed;
			static float total_ms, longest_ms;
			struct timespec now;
			(void)clock_gettime(CLOCK_MONOTONIC, &now);
			if (last_time.tv_sec) {
				const unsigned whole = (unsigned)(now.tv_sec - last_time.tv_sec) * 1000u + (unsigned)((now.tv_nsec - last_time.tv_nsec) / 1000000);
				static uint32_t said;
				static unsigned said_at;
				if (!vid_on && whole > 40 && mark_begin && said < 60 && mark_begin - said_at > 1000) {
					said++;
					said_at = mark_begin;
					// To the dashboard's own log: a line added to boot.log can take a quarter of a second.
					late_log("slow frame: %u ms; before drawing %u, drawing %u, showing %u; screen %d, flyout %d, tab pan %d", whole,
						mark_draw - mark_begin, mark_show - mark_draw, scan_ms() - mark_show, (int)app_screen, flyout_seen, pan_seen);
				}
				const float ms = (float)(now.tv_sec - last_time.tv_sec) * 1000.0f + (float)(now.tv_nsec - last_time.tv_nsec) / 1e6f;
				total_ms += ms;
				longest_ms = ms > longest_ms ? ms : longest_ms;
				timed++;
			}
			last_time = now;
			if (timed >= 300) {
				uint32_t started;
				float avg, worst;
				sfx_stats(&started, &avg, &worst);
				late_log("dash: frames %.1f ms on average, %.1f longest; %u sounds started, %.1f ms on average and %.1f longest after being asked for",
					total_ms / (float)timed, longest_ms, (unsigned)started, avg, worst);
				timed = 0;
				total_ms = longest_ms = 0.0f;
			}
		}
		mark_begin = scan_ms();
		flyout_seen = flyout;
		pan_seen = pan_t > 0.0f && pan_t < 1.0f;
		queue_pump();
		// An install that ended with its window closed says so in the footer for a while.
		{
			static bool installing;
			static uint32_t notice;
			const bool now_installing = install_busy();
			if (now_installing)
				install_unseen = false;
			if (installing && !now_installing && !guard_waiting && flyout != 13) {
				install_unseen = true;
				if (queue_failed > 0 && queue_done == 0)
					snprintf(message, sizeof message, "Install failed: open the Autoinstaller");
				else if (queue_failed > 0)
					snprintf(message, sizeof message, "Installed %d, %d failed. Hold Start to refresh", queue_done, queue_failed);
				else if (queue_done > 1)
					snprintf(message, sizeof message, "Installed %d games. Hold Start to refresh", queue_done);
				else if (queue_done == 1)
					snprintf(message, sizeof message, "Installed %.28s. Hold Start to refresh", cur_name);
				notice = 600;
			}
			if (flyout == 13)
				install_unseen = false;
			installing = now_installing;
			if (notice && --notice == 0 && !strncmp(message, "Install", 7))
				message[0] = 0;
		}
		// What was agreed to over the warning, once the install has stopped.
		if (guard_waiting && !install_busy()) {
			const int what = guard_waiting;
			guard_waiting = GUARD_NONE;
			flyout = -1;
			if (what == GUARD_LAUNCH) {
				library = false;
				launch_game = guard_game;
				launch_fade = 0;
				art_start = -1;
				bg_begin(launch_game);
				sfx_play(SFX_LAUNCH);
			} else if (what == GUARD_XEX) {
				char why[96];
				if (!apps_start(guard_path, why, sizeof why))
					snprintf(message, sizeof message, "The program didn't start");
			} else if (what == GUARD_REBOOT || what == GUARD_POWEROFF) {
				shutdown_begin(what == GUARD_REBOOT ? 1 : 2);
			} else if (what == GUARD_STOCK) {
				stock_start();
			} else if (what == GUARD_ESCAPE) {
				(void)set_stock_dashboard();
				write_startup_count(0);
				return;
			} else if (what == GUARD_RESTART || what == GUARD_DELETE) {
				if (what == GUARD_DELETE)
					delete_game(detail_game);
				xsdk_log_write("dash: a restart was asked for, over an install");
				mark_user_restart();
				write_startup_count(0);
				return;
			}
		}
		if (lists_changed) {
			lists_changed = false;
			build_lists();
			if (library) {
				// The last hidden one shown again leaves the hidden folder empty: back to the library.
				if (library_hidden && !(library_apps ? hidden_apps_count : hidden_games_count)) {
					lib_snapshot(lib_sel, lib_scroll, -1);
					library_hidden = false;
					lib_sel = lib_saved_sel;
					lib_first = lib_saved_first;
					lib_scroll = (float)lib_first;
				}
				library_fill(library_apps, library_hidden);
				if (lib_sel >= lib_count)
					lib_sel = lib_count ? lib_count - 1 : 0;
				if (lib_first > lib_sel / LIB_COLS)
					lib_first = lib_sel / LIB_COLS;
			}
			if (selected[TAB_GAMES] >= game_list_count)
				selected[TAB_GAMES] = game_list_count ? game_list_count - 1 : 0;
			if (selected[TAB_APPS] >= app_list_count)
				selected[TAB_APPS] = app_list_count ? app_list_count - 1 : 0;
			// Another game may be the featured one now: its larger cover is made when it is loaded again.
			const int featured = game_list_count && game_list[0] != ALL_TILE ? (int)game_list[0] : -1;
			if (featured != big_game) {
				if (big_ready) {
					xsdk_texture_free(&big_texture);
					big_ready = false;
				}
				big_game = featured;
				if (featured >= 0)
					reload_cover(featured);
			}
		}
		INPUT_STATE input = { 0 };
		bool pad_connected = XamInputGetState(0, 0, &input) == ERROR_SUCCESS;
		if (!pad_connected)
			input = (INPUT_STATE){ 0 };
		// A Bluetooth controller counts as the controller too: its buttons join, and its sticks and triggers are used when the
		// wired one's are at rest.
		bt_poll();
		INPUT_GAMEPAD bt_input;
		if (bt_pad_read(&bt_input)) {
			INPUT_GAMEPAD *const g = &input.gamepad;
			g->buttons |= bt_input.buttons;
			if (g->thumb_lx > -STICK_DEADZONE && g->thumb_lx < STICK_DEADZONE && g->thumb_ly > -STICK_DEADZONE && g->thumb_ly < STICK_DEADZONE) {
				g->thumb_lx = bt_input.thumb_lx;
				g->thumb_ly = bt_input.thumb_ly;
			}
			if (bt_input.thumb_rx > g->thumb_rx || bt_input.thumb_rx < -g->thumb_rx) {
				g->thumb_rx = bt_input.thumb_rx;
				g->thumb_ry = bt_input.thumb_ry;
			}
			if (bt_input.left_trigger > g->left_trigger)
				g->left_trigger = bt_input.left_trigger;
			if (bt_input.right_trigger > g->right_trigger)
				g->right_trigger = bt_input.right_trigger;
			pad_connected = true;
		}
		// Nothing is pressed while the Guide or a system dialog is on screen, or while the console is going away.
		if (shutdown_action || XamIsUIActive())
	input.gamepad = (INPUT_GAMEPAD){ 0 };
remote_poll(&input.gamepad);
		if (remote_launch && launch_fade < 0) {
			for (uint32_t i = 0; i < game_count; i++)
				if (games[i].title_id == remote_launch) {
					flyout = -1;
					library = false;
					launch_game = i;
					launch_fade = 0;
					art_start = -1;
					bg_begin(launch_game);
					sfx_play(SFX_LAUNCH);
					break;
				}
			remote_launch = 0;
		}
		const INPUT_GAMEPAD *pad = &input.gamepad;
		ui_pad_state = input.gamepad;
		bt_set_guide_block(flyout == 21);
settings_sub_step();
		if (flyout < 0)
			bt_sub = pad_sub = false;
		// A controller's page goes with the controller.
		if (pad_sub) {
			bt_poll();
			int at = 0;
			while (at < sony_count && strcmp(sony_pads[at].id, pad_open.id))
				at++;
			if (at == sony_count) {
				pad_sub = false;
				flyout = 0;
				fly_sel = 0;
			} else {
				pad_open = sony_pads[at];
			}
		}
		// Vibration left on stops with the controller test.
		if (ctest_rumbling && flyout != 21) {
			rumble_set(0, 0);
			ctest_rumbling = false;
		}
		// Hold LB, RB and Back for 3 seconds to hand the console back to the stock dashboard.
		enum { ESCAPE_BUTTONS = INPUT_GAMEPAD_LEFT_SHOULDER | INPUT_GAMEPAD_RIGHT_SHOULDER | INPUT_GAMEPAD_BACK,
			ESCAPE_FRAMES = 180, REACHED_FRAMES = 240 };
		static uint32_t escape_held;
		// Not while the controller test is open: pressing every button there is the point.
		// (Once it has asked over an install, the buttons are let go before it counts again.)
		static bool escape_asked;
		if ((pad->buttons & ESCAPE_BUTTONS) != ESCAPE_BUTTONS)
			escape_asked = false;
		escape_held = !escape_asked && flyout != 21 && (pad->buttons & ESCAPE_BUTTONS) == ESCAPE_BUTTONS ? escape_held + 1 : 0;
		if (escape_held >= ESCAPE_FRAMES) {
			if (guard_blocks(GUARD_ESCAPE)) {
				escape_asked = true;
				escape_held = 0;
				if (app_screen != APP_NONE)
					apps_leave();
			} else {
				xsdk_log_write("recovery: the escape buttons were held");
				(void)set_stock_dashboard();
				write_startup_count(0);
				return;
			}
		}
		if (escape_held > 30)
			snprintf(message, sizeof message, "Switching to the stock dashboard...");
		else if (message[0] == 'S' && escape_held == 0)
			message[0] = 0;
		if (frame == REACHED_FRAMES)
			write_startup_count(0);
		// Hold Start for 1.5 seconds to restart the dashboard, which scans for games again.
		// A press that began on the explorer or the torrents, where it leaves them, counts for nothing more until let go.
		static bool start_of_app;
		if (!(pad->buttons & INPUT_GAMEPAD_START))
			start_of_app = false;
		else if (app_screen != APP_NONE)
			start_of_app = true;
		static uint32_t start_held;
		start_held = !start_of_app && flyout != 21 && (pad->buttons & INPUT_GAMEPAD_START) && !(pad->buttons & INPUT_GAMEPAD_BACK) ? start_held + 1 : 0;
		if (start_held >= 90 && guard_blocks(GUARD_RESTART)) {
			// This press counts for nothing more.
			start_held = 0;
			start_of_app = true;
		}
		if (start_held >= 90) {
			xsdk_log_write("dash: restart asked for with Start");
			mark_user_restart();
			boot_log("exit: a restart was asked for with Start");
			write_startup_count(0);
			return;
		}
		if (start_held > 20 && !(message[0] == 'S' && escape_held > 30))
			snprintf(message, sizeof message, "Restarting the dashboard...");
		else if (start_held == 0 && message[0] == 'R')
			message[0] = 0;

		// Tabs: LB and RB, which with Back held are the escape and not a tab change; or left and right past the last tile.
		const bool lb = pad->buttons & INPUT_GAMEPAD_LEFT_SHOULDER;
		const bool rb = pad->buttons & INPUT_GAMEPAD_RIGHT_SHOULDER;
		const bool back = pad->buttons & INPUT_GAMEPAD_BACK;
		if (!back && !details && !press_wait && app_screen == APP_NONE && flyout < 0 && launch_fade < 0 && (edge_tab || (lb && !lb_was) || (rb && !rb_was))) {
			const int32_t dir = lb && !lb_was ? -1 : rb && !rb_was ? 1 : edge_tab;
			const int32_t next = (int32_t)tab + dir;
			// The pages sit in a row, so there's nothing to the left of the first or the right of the last.
			if (next >= 0 && next < (int32_t)TABS) {
				// A library that's open closes with the change of tab, and doesn't follow to the next one.
				library = false;
				lib_slide = (Slide){ 0.0f, 0.0f, 0.0f, 1.0f };
				tab_start = pan_cut(pan_t, tab_dir, tab_from != tab);
				tab_dir = dir;
				tab_from = tab;
				tab = (uint32_t)next;
				confirming = false;
				message[0] = 0;
				pan_t = 0.0f;
				sfx_play(SFX_TAB);
			}
		}
		edge_tab = 0;
		// The settings' tabs too: LB and RB go from one tile's page to the next, without going back to the grid.
		if (!back && flyout >= 0 && flyout < (int)SETTING_ROWS && !details && !press_wait &&
			app_screen == APP_NONE && launch_fade < 0 && !guard_waiting &&
			((lb && !lb_was) || (rb && !rb_was))) {
			const int dir = lb && !lb_was ? -1 : 1;
			const int next = flyout + dir;
			if (next >= 0 && next < (int)SETTING_ROWS) {
				// From a level under (Bluetooth, a controller's own page) it leaves that level, to the next tab's page.
				settings_sub_reset();
				set_start = pan_cut(set_pan, set_dir, set_from != set_tab);
				set_from = flyout;
				set_dir = dir;
				set_pan = 0.0f;
				flyout = next;
				fly_sel = 0;
				selected[TAB_SETTINGS] = (uint32_t)next;
				confirming = false;
				sfx_play(SFX_TAB);
			}
		}
		lb_was = lb;
		rb_was = rb;

		const bool dl =(pad->buttons & INPUT_GAMEPAD_DPAD_LEFT) || pad->thumb_lx < -STICK_DEADZONE;
		const bool dr = (pad->buttons & INPUT_GAMEPAD_DPAD_RIGHT) || pad->thumb_lx > STICK_DEADZONE;
		const bool du = (pad->buttons & INPUT_GAMEPAD_DPAD_UP) || pad->thumb_ly > STICK_DEADZONE;
		const bool dd = (pad->buttons & INPUT_GAMEPAD_DPAD_DOWN) || pad->thumb_ly < -STICK_DEADZONE;
		bool fire_left = repeat_fire(&left, dl);
		bool fire_right = repeat_fire(&right, dr);
		bool fire_up = repeat_fire(&up, du);
		bool fire_down = repeat_fire(&down, dd);
		const bool a = pad->buttons & INPUT_GAMEPAD_A;
		bool a_pressed = a && !a_was;
		a_was = a;
		row_flash_frame(a_pressed);

		apps_tick(message, sizeof message);
		vid_tick();
		media_tick();
		// The file explorer or the torrents on the screen take the pad.
		const bool in_app = app_screen != APP_NONE;
		if (in_app) {
			if (vid_on)
				vid_input(pad, fire_up, fire_down);
			else if (app_screen == APP_MEDIA)
				(void)media_input(pad, fire_up, fire_down, fire_left, fire_right);
			else if (apps_input(pad, fire_up, fire_down, fire_left, fire_right) == APPS_INSTALLER) {
				flyout = 13;
				fly_sel = 0;
			}
			fire_left = fire_right = fire_up = fire_down = a_pressed = false;
		}

		// A on a tile: it dips first, and the press is passed on once it is coming back up.
		if (press_frame >= 0 && ++press_frame >= PRESS_FRAMES)
			press_frame = -1;
		if (press_wait) {
			fire_left = fire_right = fire_up = fire_down = a_pressed = false;
			if (--press_wait == 0)
				a_pressed = true;
		} else if (a_pressed && !in_app && !details && flyout < 0 && launch_fade < 0) {
			press_tile = press_setting = -1;
			if (library && lib_count)
				press_tile = (int)lib_list[lib_sel];
			else if (tab == TAB_GAMES && game_list_count)
				press_tile = (int)game_list[selected[tab]];
			else if (tab == TAB_APPS && app_list_count)
				press_tile = (int)app_list[selected[tab]];
			else if (tab == TAB_SETTINGS)
				press_setting = (int)selected[tab];
			if (press_tile >= 0 || press_setting >= 0) {
				press_frame = 0;
				press_wait = PRESS_OPENS;
				// No sound here: what the press opens has its own.
				a_pressed = false;
			}
		}
		// While it waits, the other buttons do nothing.
		const bool pressing = press_wait != 0;

		// Y opens the details of the selected game or app; B or Y closes them.
		const bool y_now = pad->buttons & INPUT_GAMEPAD_Y;
		const bool b_now = pad->buttons & INPUT_GAMEPAD_B;
		const bool b_edge = b_now && !b_was;
		const bool details_were_open = details;
		const uint32_t shown_count = tab == TAB_GAMES ? game_list_count : tab == TAB_APPS ? app_list_count : 0;
		if (details && flyout < 0) {
			if (upick_up) {
				// The XboxUnity panel over the details takes the pad.
				if (upick_input(fire_left, fire_right, fire_up, fire_down, a_pressed, b_edge)) {
					refresh_detail_flags(detail_game);
					if (upick_choice == UPICK_MANUAL) {
						// A picture from any drive: the list of drives first.
						art_game = (int)detail_game;
						art_kind = 1;
						browser_enter("");
						flyout = 10;
						fly_sel = 0;
						popup_slide = POPUP_SLIDE;
					} else if (upick_choice == UPICK_LIVE) {
						use_live_cover((int)detail_game);
						refresh_detail_flags(detail_game);
					}
					upick_choice = UPICK_NONE;
				}
			} else if ((y_now && !y_was) || (b_now && !b_was)) {
				details = false;
				sfx_play(SFX_BACK);
			} else {
				if (fire_up && detail_sel > 0) {
					detail_sel--;
					sfx_play(SFX_LIST);
				}
				if (fire_down && detail_sel < DETAIL_ROWS - 1) {
					detail_sel++;
					sfx_play(SFX_LIST);
				}
				if (a_pressed) {
					const int action = detail_sel;
					if (action == DETAIL_COVER) {
						// (0, for a title XboxUnity can't be asked about, leaves only the first two choices.)
						if (upick_open(unity_wanted(&games[detail_game]) ? games[detail_game].title_id : 0))
							sfx_play(SFX_OPEN);
					} else if (action == DETAIL_DELETE) {
						// Asks first: a menu over the details, on "Keep it".
						flyout = 15;
						fly_sel = 1;
						sfx_play(SFX_SELECT);
					} else if (action == DETAIL_MOVE) {
						keys_toggle(&moved_set, detail_game);
						lists_changed = true;
						sfx_play(SFX_SELECT);
					} else if (action == DETAIL_UPDATE) {
						tu_press(detail_game);
						sfx_play(SFX_SELECT);
					} else if (action == DETAIL_HIDE) {
						keys_toggle(&hidden_set, detail_game);
						lists_changed = true;
						sfx_play(SFX_SELECT);
					} else {
						// Launch art: a picture from any drive, or Xbox Live's; the list of drives first.
						art_game = (int)detail_game;
						art_kind = 0;
						browser_enter("");
						flyout = 10;
						fly_sel = 0;
						popup_slide = POPUP_SLIDE;
						sfx_play(SFX_SELECT);
					}
				}
			}
			fire_left = fire_right = fire_up = fire_down = a_pressed = false;
		} else if (details) {
			// A picture menu is open over the details; it takes the pad.
		} else if (y_now && !y_was && !in_app && !pressing && launch_fade < 0 && flyout < 0 && (library ? lib_count > 0 : shown_count > 0) &&
			!(library && (lib_list[lib_sel] == MINIGAMES_TILE || lib_list[lib_sel] == HIDDEN_TILE || lib_list[lib_sel] == INSTALLER_TILE || lib_list[lib_sel] == FILES_TILE ||
				lib_list[lib_sel] == TORRENT_TILE || lib_list[lib_sel] == MEDIA_TILE)) &&
			!(!library && tab == TAB_APPS && (app_list[selected[tab]] == FILES_TILE || app_list[selected[tab]] == TORRENT_TILE || app_list[selected[tab]] == MEDIA_TILE)) &&
			!(!library && tab == TAB_GAMES && game_list[selected[tab]] == ALL_TILE) &&
		!(!library && tab == TAB_APPS && (app_list[selected[tab]] == INSTALLER_TILE || app_list[selected[tab]] == INSTALLER2_TILE || app_list[selected[tab]] == ALL_APPS_TILE))) {
			details = true;
			detail_sel = 0;
			if (force_state != 1)
				force_note[0] = 0;
			detail_game = library ? lib_list[lib_sel] : tab == TAB_GAMES ? game_list[selected[tab]] : app_list[selected[tab]];
			refresh_detail_flags(detail_game);
			size_begin(detail_game);
			tu_check(detail_game);
			sfx_play(SFX_OPEN);
		}
		// Y on one of the dashboard's own tiles: whether it stays on the apps page.
		if (y_now && !y_was && !in_app && !pressing && !details && launch_fade < 0 && flyout < 0 &&
			(library ? lib_count > 0 : tab == TAB_APPS && app_list_count > 0)) {
			const uint32_t under = library ? lib_list[lib_sel] : app_list[selected[tab]];
			if (under == INSTALLER_TILE || under == FILES_TILE || under == TORRENT_TILE || under == MEDIA_TILE) {
				hide_tile = under;
				flyout = HIDE_PAGE;
				fly_sel = 0;
				sfx_play(SFX_OPEN);
			}
		}
		const bool y_edge = y_now && !y_was && !in_app;
		const bool x_now = pad->buttons & INPUT_GAMEPAD_X;
		static bool x_was = false;
		const bool x_edge = x_now && !x_was;
		x_was = x_now;
		y_was = y_now;
		b_was = b_now;
		// A settings tile's flyout takes the pad while it's open; a library that was under one doesn't see the same button.
		const bool flyout_was_open = flyout >= 0;
		// (While an agreed cancel is on its way, the pad waits with it.)
		if (flyout >= 0 && !in_app && !guard_waiting && launch_fade < 0 && (!details || flyout == 10 || flyout == 15 || flyout == WARN_PAGE)) {
			FlyItem items[FLY_MAX];
			const int count = fly_items(flyout, items, pad_connected, confirming);
			// The speaker's row goes with the DualSense.
			if (flyout == 0 && count > 0 && fly_sel >= (uint32_t)count)
				fly_sel = (uint32_t)count - 1;
			if (flyout == 21) {
				// The controller test takes every button; only a hold of B for a second and a half leaves it.
				struct timespec now;
				clock_gettime(CLOCK_MONOTONIC, &now);
				const int64_t ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
				if (pad->buttons & INPUT_GAMEPAD_B) {
					if (ctest_b_since_ms == 0)
						ctest_b_since_ms = ms;
					ctest_hold = (float)(ms - ctest_b_since_ms) / 1500.0f;
				} else {
					ctest_b_since_ms = 0;
					ctest_hold = 0.0f;
				}
				// The triggers drive the motors: the left one the strong, the right one the weak.
				ctest_strong = pad->left_trigger;
				ctest_weak = pad->right_trigger;
				rumble_set(ctest_strong, ctest_weak);
				ctest_rumbling = true;
				if (ctest_hold >= 1.0f) {
					ctest_b_since_ms = 0;
					ctest_hold = 0.0f;
					flyout = 0;
					fly_sel = 3;
					sfx_play(SFX_BACK);
				}
			} else if (flyout == 16) {
				play_input(b_edge, a_pressed, x_edge, y_edge, fire_up, fire_down, fire_left, fire_right);
				if (play_ui == PLAY_NONE)
					flyout = -1;
			} else if (flyout == 13 && play_ui != PLAY_NONE) {
				play_input(b_edge, a_pressed, x_edge, y_edge, fire_up, fire_down, fire_left, fire_right);
			} else if (flyout == 13 && x_edge && install_busy()) {
				// More games for the queue, while this one goes on: their list comes up beside the progress, as the minigames do.
				play_ui = PLAY_ADD;
				play_shown = PLAY_ADD;
				add_sel = 0;
				add_first = 0;
				if (god_count + iso_count == 0 && !god_scanning)
					inst_scan_begin();
				sfx_play(SFX_OPEN);
			} else if (flyout == 11 && x_edge && god_count + iso_count > 0) {
				// X puts the game on the queue, or takes it off.
				const int result = queue_toggle((int)fly_sel);
				sfx_play(result >= 0 ? SFX_SELECT : SFX_BACK);
			} else if (flyout == 18 && y_edge) {
				// Y turns auto-connect on or off.
				bt_auto = !bt_auto;
				if (bt_auto)
					bt_touch("game:/bluetooth_auto.txt");
				else
					(void)unlink("game:/bluetooth_auto.txt");
				sfx_play(SFX_SELECT);
			} else if (flyout == 18 && x_edge) {
				// X searches again, unless a search is going.
				if (strcmp(bt_scan, "searching") && strcmp(bt_scan, "naming")) {
					bt_request_scan();
					sfx_play(SFX_SELECT);
				} else {
					sfx_play(SFX_BACK);
				}
			} else if (flyout == 11 && y_edge && install_busy()) {
				// Y shows how the install is doing.
				flyout = 13;
				fly_sel = 0;
				sfx_play(SFX_SELECT);
			} else if (flyout == 13 && y_edge && install_busy()) {
				play_ui = PLAY_MENU;
				play_shown = PLAY_MENU;
				sfx_play(SFX_OPEN);
			} else if (b_edge) {
				if (flyout == 13) {
					if (install_busy()) {
							god_cancel = true;
							iso_progress.cancel = true;
							// Cancelling is for them all: only the one in progress stays on the queue, to be taken away.
							if (queue_count > 1)
								queue_count = 1;
						} else {
						flyout = -1;
					}
				} else if (flyout == WARN_PAGE) {
					guard_keep();
				} else if (flyout == 0 && pad_sub) {
					pad_leave_row = fly_sel;
					pad_sub = false;
					fly_sel = pad_leave_sel;
				} else if (flyout == SPEAKER_PAGE) {
					fly_sel = 2;
					flyout = 0;
				} else if (flyout == LIGHT_COLOUR_PAGE || flyout == LIGHT_LEVEL_PAGE) {
					fly_sel = flyout == LIGHT_LEVEL_PAGE ? 1u : 0u;
					flyout = 0;
				} else if (flyout == 1 && bt_sub) {
	// Out of the Bluetooth page, back to Connections on its Bluetooth row.
	bt_leave_sel = fly_sel;
bt_sub = false;
fly_sel = 2;
} else if (flyout == 20) {
	flyout = 1;
	fly_sel = 0;
} else if (flyout == HIDE_PAGE) {
	flyout = -1;
} else if (flyout == BUTTONS_PAGE) {
	flyout = 0;
	fly_sel = 2;
} else if (flyout == VOLUME_PAGE) {
	flyout = 2;
	fly_sel = 1;
} else if (flyout == 23) {
	flyout = 5;
	fly_sel = reboot_row() + 1u;
} else if (flyout == 19) {
	flyout = 5;
	fly_sel = reboot_row();
					} else if (flyout == 18) {
	flyout = 1;
	fly_sel = 2;
} else if (flyout == 17) {
	// Back to the row it was opened from.
	flyout = 1;
	fly_sel = 1;
					} else if (flyout == 14 || flyout == 15) {
					flyout = -1;
				} else if (flyout == 11) {
					flyout = 14;
					fly_sel = god_where == 2 ? 3u : (uint32_t)god_where;
					popup_slide = -POPUP_SLIDE;
				} else if (flyout == 10 && browser_up()) {
					// One folder up: the list slides in from the left.
					fly_sel = 0;
					popup_slide = -POPUP_SLIDE;
				} else if (flyout == 10 && br_folder_mode) {
					// Out of choosing a folder, back to where to look.
					br_folder_mode = false;
					flyout = 14;
					fly_sel = 3;
					popup_slide = -POPUP_SLIDE;
				} else if (flyout == 10) {
					// Out of the picture menu, back to the details it was opened from.
					flyout = -1;
				} else if (flyout == 9) {
					flyout = -1;
				} else if (flyout >= 6) {
					// The menus over the customization page go back to it, not out of the settings.
					fly_sel = (uint32_t)(flyout - 6);
					flyout = 3;
				} else {
					flyout = -1;
				}
				confirming = false;
				sfx_play(SFX_BACK);
			} else {
				if (fire_up && fly_sel > 0) {
					fly_sel--;
					confirming = false;
					sfx_play(SFX_LIST);
				}
				if (fire_down && fly_sel + 1 < (uint32_t)count) {
					fly_sel++;
					confirming = false;
					sfx_play(SFX_LIST);
				}
				if (a_pressed && flyout == WARN_PAGE) {
					if (fly_sel == 0)
						guard_agree();
					else
						guard_keep();
					sfx_play(SFX_SELECT);
				} else if (a_pressed && ((flyout == 5 && (fly_sel <= 1 || fly_sel == reboot_row() || fly_sel == reboot_row() + 1u)) || (flyout == 4 && fly_sel == 0)) &&
					guard_blocks(flyout == 4 || fly_sel == 0 ? GUARD_RESTART : fly_sel == 1 ? GUARD_STOCK :
						fly_sel == reboot_row() ? GUARD_REBOOT : GUARD_POWEROFF)) {
					// Asked about first.
				} else if (a_pressed && flyout == 15 && fly_sel == 0 && guard_blocks(GUARD_DELETE)) {
					// The same.
				} else if (a_pressed && flyout == 0 && !pad_sub && fly_sel >= 4 && fly_sel - 4 < (uint32_t)sony_count) {
					pad_open = sony_pads[fly_sel - 4];
					pad_leave_sel = fly_sel;
					pad_leave_row = 0;
					pad_sub = true;
					fly_sel = 0;
					sfx_play(SFX_OPEN);
				} else if (a_pressed && flyout == 0 && pad_sub && fly_sel < 2) {
					// The colour and the brightness are menus, opened on what is chosen.
					int colour, level;
					light_of(pad_open.id, &colour, &level);
					flyout = fly_sel == 0 ? LIGHT_COLOUR_PAGE : LIGHT_LEVEL_PAGE;
					fly_sel = (uint32_t)(flyout == LIGHT_COLOUR_PAGE ? colour : level);
					sfx_play(SFX_SELECT);
				} else if (a_pressed && flyout == HIDE_PAGE) {
					if (fly_sel == 0) {
						keys_toggle(&hidden_set, hide_tile);
						lists_changed = true;
					}
					flyout = -1;
					sfx_play(SFX_SELECT);
				} else if (a_pressed && flyout == 0 && !pad_sub && fly_sel == 2) {
					flyout = BUTTONS_PAGE;
					fly_sel = pad_playstation ? 1 : 0;
					sfx_play(SFX_SELECT);
				} else if (a_pressed && flyout == 2 && fly_sel == 1) {
					flyout = VOLUME_PAGE;
					fly_sel = (uint32_t)(sound_volume / 10);
					sfx_play(SFX_SELECT);
				} else if (a_pressed && flyout == 3) {
					// The presets, the tile colour and the background are menus of their own, opened on the current choice.
					const int row = (int)fly_sel;
					const int current = row == 0 ? current_preset() : row == 1 ? accent_index : bg_index;
					flyout = 6 + row;
					fly_sel = current >= 0 ? (uint32_t)current : 0;
					sfx_play(SFX_SELECT);
				} else if (a_pressed && flyout == 1 && !bt_sub && fly_sel == 2) {
	// Connections' Bluetooth row opens the Bluetooth page.
	bt_sub = true;
	fly_sel = 0;
	sfx_play(SFX_OPEN);
} else if (a_pressed && flyout == 1 && bt_sub && fly_sel == 0 && bt_enabled && bt_connected_count() > 0) {
						// Turning it off with controllers connected: asks first, on "Keep it on".
						flyout = 20;
						fly_sel = 1;
						sfx_play(SFX_OPEN);
					} else if (a_pressed && flyout == 20) {
						if (fly_sel == 0) {
							bt_toggle();
							sfx_play(SFX_SELECT);
						} else {
							sfx_play(SFX_BACK);
}
flyout = 1;
fly_sel = 0;
					} else if (a_pressed && flyout == 0 && pad_sub && fly_sel == 2) {
						flyout = SPEAKER_PAGE;
						fly_sel = ds_speaker == 2 ? 0u : ds_speaker == 1 ? 1u : 2u;
						sfx_play(SFX_SELECT);
					} else if (a_pressed && flyout == 0 && !pad_sub && fly_sel == 3) {
						// The controller test.
						flyout = 21;
						ctest_hold = 0.0f;
						ctest_b_since_ms = 0;
						sfx_play(SFX_OPEN);
					} else if (a_pressed && flyout == 5 && fly_sel == reboot_row() + 1u) {
	// Asks first: a menu over the page, on Cancel.
	flyout = 23;
	fly_sel = 1;
	sfx_play(SFX_OPEN);
} else if (a_pressed && flyout == 23) {
	if (fly_sel == 0) {
		shutdown_begin(2);
	} else {
		sfx_play(SFX_BACK);
	}
	flyout = 5;
	fly_sel = reboot_row() + 1u;
} else if (a_pressed && flyout == 5 && fly_sel == reboot_row()) {
						// Asks first: a menu over the page, on Cancel.
						flyout = 19;
						fly_sel = 1;
						sfx_play(SFX_OPEN);
					} else if (a_pressed && flyout == 19) {
						if (fly_sel == 0) {
shutdown_begin(1);
flyout = 5;
fly_sel = reboot_row();
} else {
							flyout = 5;
							fly_sel = reboot_row();
							sfx_play(SFX_BACK);
						}
					} else if (a_pressed && flyout == 1 && bt_sub && fly_sel == 1) {
						// The dongle: a list of those the kernel offered.
						flyout = 17;
						fly_sel = (uint32_t)bt_current_index();
						sfx_play(SFX_OPEN);
					} else if (a_pressed && flyout == 1 && bt_sub && fly_sel == 2) {
						// A search for devices, with its list.
						if (bt_enabled && !strcmp(bt_state, "ready")) {
							bt_note[0] = 0;
							bt_request_scan();
							flyout = 18;
							fly_sel = 0;
							sfx_play(SFX_OPEN);
						} else {
							snprintf(bt_note, sizeof bt_note, "Turn Bluetooth on and wait for ready first");
							sfx_play(SFX_BACK);
						}
					} else if (a_pressed && flyout == 18) {
						// A device that was found: pair with it and connect (hold its pairing mode until it says connected).
						const int d = bt_row_device((int)fly_sel);
						int usb[4];
						const int usb_count = bt_usb_rows(usb, 4);
						const int usb_row = (int)fly_sel - bt_link_count;
						if (d >= 0 && bt_is_gamepad(bt_devs[d].class_of_device)) {
							bt_request_pair(bt_devs[d].address);
							sfx_play(SFX_SELECT);
						} else if (usb_row >= 0 && usb_row < usb_count) {
							// A pad on a cable: the plugin keeps the wish and connects it when the cable is out.
							char address[18];
							bt_pad_address(&sony_pads[usb[usb_row]], address, sizeof address);
							bt_request_pair(address);
							sfx_play(SFX_SELECT);
						} else {
							sfx_play(SFX_BACK);
						}
					} else if (a_pressed && flyout == 17) {
						BtDongle dongles[8];
						const int dongle_count = bt_dongles(dongles, 8);
						// The last row looks for the dongle again, without plugging it in again.
						const int refresh_row = dongle_count == 0 ? 1 : dongle_count + 1;
						if ((int)fly_sel == refresh_row) {
							if (bt_enabled && bt_plugin_loaded()) {
								bt_touch("game:/bluetooth_rescan.txt");
								bt_polled = 0;
							}
							sfx_play(SFX_SELECT);
						} else if (dongle_count > 0) {
							bt_select((int)fly_sel);
flyout = 1;
fly_sel = 1;
							sfx_play(SFX_SELECT);
						} else {
							sfx_play(SFX_BACK);
						}
					} else if (a_pressed && flyout == 14 && fly_sel == 2) {
						exfat_load_driver();
						sfx_play(SFX_SELECT);
					} else if (a_pressed && flyout == 14 && fly_sel == 3) {
						// A folder of the user's own: browsed from the list of drives.
						br_folder_mode = true;
						browser_enter("");
						flyout = 10;
						fly_sel = 0;
						popup_slide = POPUP_SLIDE;
						sfx_play(SFX_SELECT);
					} else if (a_pressed && flyout == 14) {
					// Where to look is chosen: search there.
					god_where = (int)fly_sel;
					inst_scan_begin();
					flyout = 11;
					fly_sel = 0;
					popup_slide = POPUP_SLIDE;
					sfx_play(SFX_SELECT);
				} else if (a_pressed && flyout == 11) {
						// With games queued and nothing installing, A starts the queue as it is. Otherwise it takes this game: installed at once,
						// or added to the queue that is going.
						QueueItem item;
						if (!install_busy() && queue_count > 0) {
							queue_begin();
							flyout = 13;
							fly_sel = 0;
							sfx_play(SFX_SELECT);
						} else if (inst_row_item((int)fly_sel, &item)) {
							if (queue_index_of(&item) < 0)
								(void)queue_toggle((int)fly_sel);
							if (!install_busy()) {
								queue_begin();
								flyout = 13;
								fly_sel = 0;
							}
							sfx_play(SFX_SELECT);
						}
					} else if (a_pressed && flyout == 13) {
						if (install_restartable()) {
						// A restart scans for games again, and the new one is there.
						xsdk_log_write("dash: a restart was asked for after an install");
			mark_user_restart();
						write_startup_count(0);
						return;
					}
					// Done with: closed. Still going: it goes on with the window closed.
					if (install_busy())
						sfx_play(SFX_BACK);
					flyout = -1;
				} else if (a_pressed && flyout == 15) {
					if (fly_sel == 0) {
						delete_game(detail_game);
						xsdk_log_write("dash: a restart was asked for after a delete");
			mark_user_restart();
						write_startup_count(0);
						return;
					}
					flyout = -1;
					sfx_play(SFX_BACK);
				} else if (a_pressed && flyout == 9) {
					// A game is chosen: look for its picture, starting from the list of drives.
					art_game = (int)fly_sel;
					br_folder_mode = false;
					browser_enter("");
					flyout = 10;
					fly_sel = 0;
					popup_slide = POPUP_SLIDE;
					sfx_play(SFX_SELECT);
				} else if (a_pressed && flyout == 10) {
					if (fly_sel < (uint32_t)br_count) {
						const BrowseEntry entry = br_entries[fly_sel];
						char full[600];
						snprintf(full, sizeof full, "%s%s%s", br_path, br_path[0] && br_path[strlen(br_path) - 1] != '/' ? "/" : "",
							entry.target);
						if (entry.kind == BR_SELECT) {
					// The folder that is open is where to search.
					snprintf(search_root, sizeof search_root, "%s", br_path);
					br_folder_mode = false;
					god_where = 2;
					inst_scan_begin();
					flyout = 11;
					fly_sel = 0;
					popup_slide = POPUP_SLIDE;
					sfx_play(SFX_SELECT);
				} else if (entry.kind == BR_DIR || entry.kind == BR_DRIVE) {
							browser_enter(entry.kind == BR_DRIVE ? entry.target : full);
							fly_sel = 0;
							popup_slide = POPUP_SLIDE;
							sfx_play(SFX_SELECT);
						} else {
							if (entry.kind == BR_LIVE) {
								// Xbox Live's launch art, fetched in place of the one there.
								force_art_begin((uint32_t)art_game, true);
								snprintf(art_note, sizeof art_note, "Downloading");
							} else {
								const char *const problem = apply_custom_art(art_game, full, art_kind);
								snprintf(art_note, sizeof art_note, "%s", problem ? problem : "Saved");
							}
							flyout = -1;
							refresh_detail_flags((uint32_t)art_game);
							sfx_play(SFX_SELECT);
						}
					}
				} else if (a_pressed) {
					if (fly_activate(flyout, (int)fly_sel, &confirming))
						return;
					if (flyout != VOLUME_PAGE)
						sfx_play(SFX_SELECT);
				}
			}
			fire_left = fire_right = fire_up = fire_down = a_pressed = false;
		}
		// Nothing under the menu gets the pad while an agreed cancel is on its way.
		if (guard_waiting)
			fire_left = fire_right = fire_up = fire_down = a_pressed = false;
		// So does the library of all games.
		if (library && !in_app && !pressing && launch_fade < 0 && !details && !details_were_open && !flyout_was_open) {
			if (b_edge && library_hidden) {
				// Out of the hidden folder, to the Hidden tile it was opened from.
				lib_snapshot(lib_sel, lib_scroll, -1);
				library_hidden = false;
				library_fill(library_apps, false);
				lib_sel = lib_saved_sel < lib_count ? lib_saved_sel : lib_count ? lib_count - 1 : 0;
				lib_first = lib_saved_first;
				lib_scroll = (float)lib_first;
				sfx_play(SFX_BACK);
			} else if (b_edge) {
				library = false;
				sfx_play(SFX_BACK);
			} else {
				const uint32_t before = lib_sel;
				if (fire_left && lib_sel % LIB_COLS > 0)
					lib_sel--;
				if (fire_right && lib_sel % LIB_COLS < LIB_COLS - 1 && lib_sel + 1 < lib_count)
					lib_sel++;
				if (fire_up && lib_sel >= LIB_COLS)
					lib_sel -= LIB_COLS;
				if (fire_down) {
					if (lib_sel + LIB_COLS < lib_count)
						lib_sel += LIB_COLS;
					else if (lib_sel / LIB_COLS < (lib_count - 1) / LIB_COLS)
						lib_sel = lib_count - 1;
				}
				const uint32_t row = lib_sel / LIB_COLS;
				if (row < lib_first)
					lib_first = row;
				if (row >= lib_first + LIB_VISIBLE)
					lib_first = row - LIB_VISIBLE + 1;
				if (lib_sel != before)
					sfx_play(SFX_MOVE);
				if (a_pressed && lib_list[lib_sel] == HIDDEN_TILE) {
					lib_saved_sel = lib_sel;
					lib_saved_first = lib_first;
					lib_snapshot(lib_sel, lib_scroll, 1);
					library_hidden = true;
					library_fill(library_apps, true);
					lib_sel = 0;
					lib_first = 0;
					lib_scroll = 0.0f;
					sfx_play(SFX_OPEN);
				} else if (a_pressed && lib_list[lib_sel] == MINIGAMES_TILE) {
					// The games' menu, in a window of its own over the library.
					play_ui = PLAY_MENU;
					play_shown = PLAY_MENU;
					play_swap = 0.0f;
					flyout = 16;
					fly_sel = 0;
					sfx_play(SFX_OPEN);
				} else if (a_pressed && (lib_list[lib_sel] == FILES_TILE || lib_list[lib_sel] == TORRENT_TILE || lib_list[lib_sel] == MEDIA_TILE)) {
					const uint32_t tile = lib_list[lib_sel];
					save_last_played(tile == FILES_TILE ? FILES_RECENT_ID : tile == MEDIA_TILE ? MEDIA_RECENT_ID : TORRENT_RECENT_ID);
					message[0] = 0;
					apps_open(tile == FILES_TILE ? APP_FILES : tile == MEDIA_TILE ? APP_MEDIA : APP_TORRENTS);
					sfx_play(SFX_OPEN);
				} else if (a_pressed && lib_list[lib_sel] == INSTALLER_TILE) {
					save_last_played(INSTALLER_RECENT_ID);
					// An installer from the folder of apps.
					god_probe();
					flyout = install_busy() || install_unseen ? 13 : 14;
					fly_sel = 0;
					sfx_play(SFX_OPEN);
				} else if (a_pressed && guard_blocks(GUARD_LAUNCH)) {
					guard_game = lib_list[lib_sel];
				} else if (a_pressed) {
					launch_game = lib_list[lib_sel];
					launch_fade = 0;
					art_start = -1;
					bg_begin(launch_game);
					sfx_play(SFX_LAUNCH);
				}
			}
			fire_left = fire_right = fire_up = fire_down = a_pressed = false;
		}
		// While the panel is up or a game is starting, the rest of the pad is ignored.
		if (details || launch_fade >= 0)
			fire_left = fire_right = fire_up = fire_down = a_pressed = false;

		uint32_t *const sel = &selected[tab];
		const uint32_t sel_before = *sel;
		if (tab == TAB_GAMES && game_list_count) {
			int target = -1;
			if (fire_left)
				target = pos_toward(0, *sel, -1, 0, game_list_count);
			if (fire_right)
				target = pos_toward(0, *sel, 1, 0, game_list_count);
			if (fire_up)
				target = pos_toward(0, *sel, 0, -1, game_list_count);
			if (fire_down)
				target = pos_toward(0, *sel, 0, 1, game_list_count);
			if (target >= 0)
				*sel = (uint32_t)target;
			if (a_pressed && game_list[*sel] == ALL_TILE) {
				// The All games tile opens the library.
				library = true;
				library_apps = false;
				library_hidden = false;
				lib_swap = 1.0f;
				library_fill(false, false);
				lib_sel = 0;
				lib_first = 0;
				lib_scroll = 0.0f;
				sfx_play(SFX_OPEN);
			} else if (a_pressed && guard_blocks(GUARD_LAUNCH)) {
				guard_game = game_list[*sel];
			} else if (a_pressed) {
				message[0] = 0;
				launch_game = game_list[*sel];
				launch_fade = 0;
					art_start = -1;
					bg_begin(launch_game);

				sfx_play(SFX_LAUNCH);
			}
		} else if (tab == TAB_APPS && app_list_count) {
			int target = -1;
			if (fire_left)
				target = pos_toward(1, *sel, -1, 0, app_list_count);
			if (fire_right)
				target = pos_toward(1, *sel, 1, 0, app_list_count);
			if (fire_up)
				target = pos_toward(1, *sel, 0, -1, app_list_count);
			if (fire_down)
				target = pos_toward(1, *sel, 0, 1, app_list_count);
			if (target >= 0)
				*sel = (uint32_t)target;
			if (a_pressed && app_list[*sel] == ALL_APPS_TILE) {
				// The All apps tile opens the folder of every app.
				library = true;
				library_apps = true;
				library_hidden = false;
				lib_swap = 1.0f;
				library_fill(true, false);
				lib_sel = 0;
				lib_first = 0;
				lib_scroll = 0.0f;
				sfx_play(SFX_OPEN);
			} else if (a_pressed && (app_list[*sel] == FILES_TILE || app_list[*sel] == TORRENT_TILE || app_list[*sel] == MEDIA_TILE)) {
				const uint32_t tile = app_list[*sel];
				save_last_played(tile == FILES_TILE ? FILES_RECENT_ID : tile == MEDIA_TILE ? MEDIA_RECENT_ID : TORRENT_RECENT_ID);
				message[0] = 0;
				apps_open(tile == FILES_TILE ? APP_FILES : tile == MEDIA_TILE ? APP_MEDIA : APP_TORRENTS);
				sfx_play(SFX_OPEN);
			} else if (a_pressed && app_list[*sel] == INSTALLER_TILE) {
				save_last_played(INSTALLER_RECENT_ID);
				// The installer: if it's busy, how it's doing; if not, where to look for games.
				god_probe();
				flyout = install_busy() || install_unseen ? 13 : 14;
				fly_sel = 0;
				sfx_play(SFX_OPEN);
			} else if (a_pressed && guard_blocks(GUARD_LAUNCH)) {
				guard_game = app_list[*sel];
			} else if (a_pressed) {
				message[0] = 0;
				launch_game = app_list[*sel];
				launch_fade = 0;
					art_start = -1;
					bg_begin(launch_game);

				sfx_play(SFX_LAUNCH);
			}
		} else if (tab == TAB_SETTINGS) {
			// The tiles are a grid of three columns; A opens the chosen one's flyout.
			if (fire_left && *sel % 3 > 0)
				(*sel)--;
			if (fire_right && *sel % 3 < 2 && *sel + 1 < SETTING_ROWS)
				(*sel)++;
			if (fire_up && *sel >= 3)
				*sel -= 3;
			if (fire_down && *sel + 3 < SETTING_ROWS)
				*sel += 3;
			if (a_pressed) {
				flyout = (int)*sel;
				fly_sel = 0;
				confirming = false;
				sfx_play(SFX_OPEN);
			}
		}
		if (*sel != sel_before)
			sfx_play(SFX_MOVE);
		// No tile that way: on to the tab on that side. A new press only, so a held direction stops at the last tile.
		else if (!du && !dd && fire_left && !left.frames)
			edge_tab = -1;
		else if (!du && !dd && fire_right && !right.frames)
			edge_tab = 1;

		// The rows of the library glide to the ones that were asked for.
		lib_scroll += ((float)lib_first - lib_scroll) * 0.22f;
		if (lib_scroll - (float)lib_first < 0.003f && (float)lib_first - lib_scroll < 0.003f)
			lib_scroll = (float)lib_first;
		// A forced download of art is over: a new cover is loaded in place of the old.
		if (force_state >= 2) {
			if (force_state == 2)
				reload_cover((int)force_game_index);
			force_state = 0;
			if (details)
				refresh_detail_flags(detail_game);
		}
		// A cover that changed on the drive is loaded in place of the old.
		for (uint32_t i = 0; i < game_count; i++)
			if (__atomic_exchange_n(&unity_changed[i], 0, __ATOMIC_ACQUIRE)) {
				reload_cover((int)i);
				if (details && detail_game == i)
					refresh_detail_flags(i);
			}
		// What can wait until the starting animation is over, so that it doesn't stutter: the covers off the first screen,
		// unfinished downloads and missing art.
		if (intro_clock > INTRO_OVER_S) {
			static bool after_intro;
			if (!after_intro) {
				after_intro = true;
				// Nothing here writes to boot.log, which would stop the drawing.
				apps_startup();
				pthread_t covers;
				if (file_exists("game:/skipcovers.txt")) {
					xsdk_log_write("start: cover downloads skipped (skipcovers.txt)");
				} else if (game_count && !cover_thread_busy) {
					// Marked busy here, so "Download missing covers" can't start a second one before it runs.
					cover_thread_busy = true;
					if (pthread_create(&covers, NULL, cover_thread, NULL) == 0)
						(void)pthread_detach(covers);
					else
						cover_thread_busy = false;
				}
				xsdk_log_write("start: animation over; going on with covers and unfinished downloads");
			}
			cover_job_step();
		}
		// Keep the selected tile on screen: the games tab scrolls sideways.
		if (tab == TAB_GAMES && game_list_count) {
			int32_t x, y, w, h;
			pos_rect(*sel, &x, &y, &w, &h);
			const int32_t left_edge = x - MARGIN_X;
			const int32_t right_edge = x + w - ((int32_t)screen_w - MARGIN_X);
			int32_t target = scroll;
			if (left_edge < scroll)
				target = left_edge;
			if (right_edge > scroll)
				target = right_edge;
			const int32_t step = (target - scroll) / 5;
			scroll += step ? step : (target > scroll) - (target < scroll);
		}

		uint32_t address;
		vid_pre();
		mark_draw = scan_ms();
		guide_stage = 1;
		const NTSTATUS status = xsdk_present_begin(&address, BEGIN_TIMEOUT_MS);
		if (!NT_SUCCESS(status)) {
			xsdk_log_write("dash: xsdk_present_begin failed: 0x%08X", (unsigned)status);
			return;
		}
		guide_stage = 2;
		vid_pace();
		// Move the animations on one frame.
		pan_t = pan_t + 1.0f / 26.0f > 1.0f ? 1.0f : pan_t + 1.0f / 26.0f;
		const float eased = bezier_ease(pan_t, 0.1f, 0.9f, 0.2f, 1.0f);
		if (pan_t >= 1.0f)
			tab_from = tab;
		cover_frame++;
		for (uint32_t i = 0; i < game_count; i++)
			if (cover_state[i] == 1 && cover_fade[i] < 1.0f)
				cover_fade[i] = cover_fade[i] + 0.06f > 1.0f ? 1.0f : cover_fade[i] + 0.06f;
		// Each page's selected tile or row is aimed at 1, all the others at 0, and every one moves along its curve.
		const int game_tile = library && lib_count ? (int)lib_list[lib_sel] : game_list_count ? (int)game_list[selected[TAB_GAMES]] : -1;
		const int app_tile = app_list_count && !(library && library_apps) ? (int)app_list[selected[TAB_APPS]] : -1;
		const int settings_row = (int)selected[TAB_SETTINGS];
		if (first_frame) {
			for (uint32_t i = 0; i < MAX_GAMES; i++) {
				const float v = (int)i == game_tile || (int)i == app_tile ? 1.0f : 0.0f;
				tile_tween[i] = (Tween){ v, v, v, 1.0f };
			}
			for (uint32_t i = 0; i < SETTING_ROWS; i++) {
				const float v = (int)i == settings_row ? 1.0f : 0.0f;
				row_tween[i] = (Tween){ v, v, v, 1.0f };
			}
			first_frame = false;
		}
		for (uint32_t i = 0; i < MAX_GAMES; i++) {
			tween_aim(&tile_tween[i], (int)i == game_tile || (int)i == app_tile ? 1.0f : 0.0f);
			tween_step(&tile_tween[i]);
		}
		for (uint32_t i = 0; i < SETTING_ROWS; i++) {
			tween_aim(&row_tween[i], (int)i == settings_row ? 1.0f : 0.0f);
			tween_step(&row_tween[i]);
			row_grow[i] = row_tween[i].value;
		}
		glow_clock += 1.0f / 60.0f;
		bg_poll();
		if (launch_fade >= 0 && art_start < 0 && launch_fade >= 6 && (bg_state != BG_LOADING || launch_fade > 180)) {
			art_start = launch_fade;
			art_log("launch art: the art starts at frame %d, state %d", launch_fade, (int)bg_state);
		}
		intro_clock += 1.0f / 60.0f;
		if (frame == 1)
			sfx_play(SFX_START);
		// The settings page comes in over 26 frames, like a tab when a tile is opened, and goes out the same way.
		ui_pad_connected = pad_connected;
		ui_confirming = confirming;
		if (flyout >= 0)
			settings_page = (flyout == 0 && pad_sub) || flyout == LIGHT_COLOUR_PAGE || flyout == LIGHT_LEVEL_PAGE || flyout == SPEAKER_PAGE ? PAD_PAGE : flyout == WARN_PAGE ? (guard_back == 4 || guard_back == 5 ? guard_back : 4) : flyout == BUTTONS_PAGE ? 0 : flyout == VOLUME_PAGE ? 2 : flyout == 21 ? 0 : flyout == 19 || flyout == 23 ? 5 : flyout == 17 || flyout == 18 || flyout == 20 || (flyout == 1 && bt_sub) ? 22 : flyout >= 9 ? 4 : flyout >= 6 ? 3 : flyout;
		// The settings' tab the page belongs to, and the pan from the tab that was left, 26 frames along the dashboard's tabs' curve.
		if (flyout >= 0)
			set_tab = settings_tab_for(flyout);
		set_pan = set_pan + 1.0f / 26.0f > 1.0f ? 1.0f : set_pan + 1.0f / 26.0f;
		set_eased = bezier_ease(set_pan, 0.1f, 0.9f, 0.2f, 1.0f);
		if (set_pan >= 1.0f)
			set_from = set_tab;
		if (flyout >= 6)
			popup_page = flyout;
		if (flyout != 13 && flyout != 16)
			play_ui = PLAY_NONE;
		if (play_ui != PLAY_NONE)
			play_shown = play_ui;
		play_tick();
		play_slide += ((play_ui != PLAY_NONE ? 1.0f : 0.0f) - play_slide) * 0.18f;
		if (play_slide < 0.004f)
			play_slide = 0.0f;
		if (play_slide > 0.996f)
			play_slide = 1.0f;
		// A menu that has only just opened doesn't slide its rows: they slide when you go from one page of it to another.
		static int flyout_before = -1;
		if (flyout_before < 6 && flyout >= 6)
			popup_slide = 0.0f;
		flyout_before = flyout;
		popup_e += ((flyout >= 6 ? 1.0f : 0.0f) - popup_e) * 0.35f;
		if (popup_e < 0.01f)
			popup_e = 0.0f;
		static Slide settings_slide = { 0.0f, 0.0f, 0.0f, 1.0f };
		slide_step(&settings_slide, flyout >= 0 ? 1.0f : 0.0f);
		settings_open_e = settings_slide.value;
		slide_step(&lib_slide, library ? 1.0f : 0.0f);
		lib_swap = lib_swap + 1.0f / 26.0f > 1.0f ? 1.0f : lib_swap + 1.0f / 26.0f;
		apps_step();
		const float lib_e = lib_slide.value;
		xsdk_gpu_set_target(screen_w, screen_h);
		font_begin_frame(screen_w, screen_h);
		g_alpha = 1.0f;
		g_dx = 0;
		// Each screen and window says what the buttons do as it's drawn; the last to say it is shown.
		hint_strip_count = 0;
		hint_alpha = 1.0f;
		if (launch_fade >= 0) {
			// The whole dashboard zooms inward about the middle of the screen as it fades away.
			const float zt = (float)(launch_fade > LAUNCH_FRAMES ? LAUNCH_FRAMES : launch_fade) / (float)LAUNCH_FRAMES;
			const float ze = bezier_ease(zt, 0.4f, 0.0f, 0.2f, 1.0f);
			g_zs = 1.0f + 0.6f * ze;
			g_zox = (float)screen_w * 0.5f * (1.0f - g_zs);
			g_zoy = (float)screen_h * 0.5f * (1.0f - g_zs);
			g_master = 1.0f - (ze * 1.3f > 1.0f ? 1.0f : ze * 1.3f);
		}
		// The first frames are filled with the background colour before anything else: eDRAM holds whatever it did until the first
		// resolve clears it, which showed as a flash of artifacts.
		static int first_frames;
		if (first_frames < 4) {
			first_frames++;
			rect(0, 0, (int32_t)screen_w, (int32_t)screen_h, COLOR_BG | 0xFF000000u);
		}
		// A video that has come in covers the whole screen: what is under it isn't drawn.
		if (!(vid_on && vid_e >= 0.5f)) {
		draw_background();
		{
			// The titles and the clock rise first.
			float ia;
			int32_t iy;
			intro_begin(0, &ia, &iy);
			{
	const int32_t keep_header_dy = g_dy;
	const float keep_header_alpha = g_alpha;
	// The tabs' titles go up and fade as a tile's page comes in, as they do for the explorer and the torrents; the settings' own
	// titles come up in their place.
	const float titles_e = tab == TAB_SETTINGS ? settings_open_e : 0.0f;
	g_dy -= (int32_t)(titles_e * 150.0f) + (int32_t)(app_e * 150.0f);
	g_alpha *= 1.0f - (titles_e * 1.5f > 1.0f ? 1.0f : titles_e * 1.5f);
	g_alpha *= 1.0f - (app_e * 1.5f > 1.0f ? 1.0f : app_e * 1.5f);
	draw_header(tab_from, tab, eased);
	g_dy = keep_header_dy;
	g_alpha = keep_header_alpha;
	if (titles_e > 0.0f) {
		const float shown = titles_e * 1.3f - 0.15f;
		g_alpha = keep_header_alpha * (shown < 0.0f ? 0.0f : shown > 1.0f ? 1.0f : shown);
		g_dy = keep_header_dy + (int32_t)((1.0f - titles_e) * (float)SETTINGS_SHIFT);
		// In lower case, and a tenth smaller.
		static const char *const lower_labels[SETTING_ROWS] = { "controller", "connections", "sound", "customization", "library",
			"dashboard" };
		titles_zoom = 0.9f;
		draw_titles(lower_labels, SETTING_ROWS, (uint32_t)set_from, (uint32_t)set_tab, set_eased);
		titles_zoom = 1.0f;
		g_dy = keep_header_dy;
		g_alpha = keep_header_alpha;
	}
}
draw_status();
			intro_end(ia, iy);
		}
		// The page goes up, fading, as the explorer or the torrents come up from below into its place.
		const int32_t app_dy = -(int32_t)(app_e * (float)APPS_SHIFT);
		const float keep_master = g_master;
		g_master *= 1.0f - (app_e * 1.5f > 1.0f ? 1.0f : app_e * 1.5f);
		g_dy = app_dy;
		if (app_e < 0.999f) {
		if ((tab == TAB_GAMES || tab == TAB_APPS) && lib_e > 0.0f) {
			// The games go down, fading, as the library comes down into their place.
			enum { DROP = 170 };
			if (lib_e < 1.0f) {
				g_alpha = 1.0f - (lib_e * 1.5f > 1.0f ? 1.0f : lib_e * 1.5f);
				g_dy = -(int32_t)(lib_e * DROP) + app_dy;
				draw_tab_content(tab, selected[tab], scroll, row_grow);
				}
				g_alpha = lib_e * 1.3f > 1.0f ? 1.0f : lib_e * 1.3f;
			g_dy = (int32_t)((1.0f - lib_e) * DROP) + app_dy;
			if (lib_swap < 1.0f) {
				// The list that was there leaves as the one that replaces it comes in.
				const float se = bezier_ease(lib_swap, 0.1f, 0.9f, 0.2f, 1.0f);
				const float base_alpha = g_alpha;
				const int32_t base_dy = g_dy;
				static uint32_t keep[MAX_GAMES];
				memcpy(keep, lib_list, sizeof keep);
				const uint32_t keep_count = lib_count;
				memcpy(lib_list, lib_old, sizeof lib_list);
				lib_count = lib_old_count;
				g_alpha = base_alpha * (1.0f - (se * 1.5f > 1.0f ? 1.0f : se * 1.5f));
				g_dy = base_dy - (int32_t)((float)lib_swap_dir * se * DROP);
				draw_library(lib_old_sel, lib_old_scroll);
				memcpy(lib_list, keep, sizeof lib_list);
				lib_count = keep_count;
				g_alpha = base_alpha * (se * 1.3f > 1.0f ? 1.0f : se * 1.3f);
				g_dy = base_dy + (int32_t)((float)lib_swap_dir * (1.0f - se) * DROP);
			}
			draw_library(lib_sel, lib_scroll);
			g_dy = 0;
		} else if (pan_t < 1.0f && tab_from != tab) {
			// Panning: the page leaving slides one way and fades, the one arriving slides in from the other.
			const float leaving = 1.0f - eased * 1.5f, arriving = eased * 1.3f;
			g_alpha = tab_start.alpha * (leaving < 0.0f ? 0.0f : leaving);
			g_dx = (int32_t)(tab_start.dx + (-(float)tab_dir * PAN_PIXELS - tab_start.dx) * eased);
			if (g_alpha > 0.0f)
				draw_tab_content(tab_from, selected[tab_from], scroll, row_grow);
			g_alpha = arriving > 1.0f ? 1.0f : arriving;
			g_dx = (int32_t)((float)tab_dir * PAN_PIXELS * (1.0f - eased));
			draw_tab_content(tab, selected[tab], scroll, row_grow);
		} else {
			draw_tab_content(tab, selected[tab], scroll, row_grow);
		}
		}
		g_master = keep_master;
		g_dy = 0;
		g_alpha = 1.0f;
		g_dx = 0;
		{
			// And the footer last.
			float ia;
			int32_t iy;
			intro_begin(6, &ia, &iy);
			// (5: a settings tile's page, which LB and RB change. Y is only offered where it does something.)
			const uint32_t under = library ? (lib_count ? lib_list[lib_sel] : 0) : tab == TAB_GAMES ?
				(game_list_count ? game_list[selected[tab]] : 0) : tab == TAB_APPS && app_list_count ? app_list[selected[tab]] : 0;
			const bool no_options = (!library && tab == TAB_SETTINGS) || under == ALL_TILE || under == ALL_APPS_TILE ||
				under == INSTALLER2_TILE || under == MINIGAMES_TILE || under == HIDDEN_TILE;
			draw_footer(pad_connected, app_e > 0.5f ? 4 :
				flyout >= 0 && flyout < (int)SETTING_ROWS && !details ? 5 :
				flyout >= 0 || details ? 2 : library ? (no_options ? 7 : 3) : no_options ? 6 : 0, message);
			intro_end(ia, iy);
		}
		detail_e += ((details ? 1.0f : 0.0f) - detail_e) * 0.3f;
		if (detail_e < 0.01f)
			detail_e = 0.0f;
		upick_step();
		if (detail_e > 0.0f)
			draw_details(detail_game);
		upick_draw(games[detail_game].name);
		draw_popup();
		apps_draw();
		}
		vid_draw();
		hints_draw();

		g_zs = 1.0f;
		g_zox = g_zoy = 0.0f;
		g_master = 1.0f;
		if (launch_fade >= 0 && art_start >= 0) {
			// The game's art comes in over the fading dashboard, holds a moment, then it all goes black.
			draw_launch_art(launch_game, bezier_ease((float)(launch_fade - art_start) / 22.0f, 0.4f, 0.0f, 0.2f, 1.0f));
			if (launch_fade > art_start + 28) {
				const uint32_t shade = (uint32_t)(launch_fade - art_start - 28) * 255 / LAUNCH_BLACK_FRAMES;
				rect(0, 0, (int32_t)screen_w, (int32_t)screen_h, (shade > 255 ? 255 : shade) << 24);
			}
		}
		if (shutdown_action) {
	// To black over about 0.75 s, held a moment while the controllers go, then the console does it.
	shutdown_frames++;
	const float t = shutdown_frames >= 45 ? 1.0f : (float)shutdown_frames / 45.0f;
	const uint32_t shade = (uint32_t)(255.0f * t * t * (3.0f - 2.0f * t));
	g_alpha = 1.0f;
	g_dx = g_dy = 0;
	rect(0, 0, (int32_t)screen_w, (int32_t)screen_h, (shade > 255 ? 255 : shade) << 24);
	if (shutdown_frames == 100)
		shutdown_finish();
}
keep_awake();
font_flush();
xsdk_gpu_resolve(address, screen_w, screen_h, COLOR_BG);
		mark_show = scan_ms();
		guide_stage = 3;
		xsdk_present_end();
		guide_stage = 4;
		guide_frames++;
		watch_guide();
		vid_pace_end();
		// The screen has been black for a few frames, so every buffer in the swap chain is black when the video mode changes for the
			// game: start it. It returns only when that failed.
		if (launch_fade >= 0 && ++launch_fade > (art_start >= 0 ? art_start : 1 << 20) + 28 + LAUNCH_BLACK_FRAMES + 6) {
			// The sound is closed first, so the next title finds the audio driver free.
			const unsigned ready = scan_ms();
			sfx_close();
			const unsigned quiet = scan_ms();
			apps_shutdown();
			boot_log("launch: %u ms from the choice to the end of the animation, sound closed in %u ms, apps stopped in %u ms",
				ready - launch_chosen, quiet - ready, scan_ms() - quiet);
			launch(&games[launch_game], message, sizeof message);
			apps_startup();
			if (sound_on)
				(void)sfx_init();
			launch_fade = -1;
		}
	}
}

// The Guide button crashed the console in the dashboard that starts as the console boots, and not in one started again after
// it. So the first start after the console is turned on (first_start_since_boot) ends at once, and the dashboard is started
// again, as it is when it's restarted from the settings. A marker file keeps that to one restart.
// A large boot.log makes every line slow to add (a quarter of a second at 770 KB), and the start waits for each: past this
// size it becomes boot.old.log, in place of the one before, and a new one is begun.
enum { BOOT_LOG_MOST = 64 * 1024 };

static void boot_log_trim(void)
{
	struct stat info;
	if (stat("game:/logs/boot.log", &info) != 0 || info.st_size <= BOOT_LOG_MOST)
		return;
	(void)unlink("game:/logs/boot.old.log");
	(void)rename("game:/logs/boot.log", "game:/logs/boot.old.log");
}

// game:\logs\boot.log: what each start did, to find what the console is doing differently in the first dashboard after it boots.
static void boot_log(const char *format, ...)
{
	if (!logging_on())
		return;
	char line[200];
	// Each line starts with the seconds on the monotonic clock, so the time every step takes can be read off.
	struct timespec now = { 0, 0 };
	(void)clock_gettime(CLOCK_MONOTONIC, &now);
	const int stamp = snprintf(line, sizeof line, "[%u.%03u] ", (unsigned)now.tv_sec, (unsigned)(now.tv_nsec / 1000000));
	va_list args;
	va_start(args, format);
	const int rest = vsnprintf(line + stamp, sizeof line - 1 - (size_t)stamp, format, args);
	va_end(args);
	const int length = rest > 0 ? stamp + rest : 0;
	// One line at a time: threads log too, and an append is a look for the file's end and then a write.
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	(void)pthread_mutex_lock(&lock);
	const int fd = (logs_folder(), open("game:/logs/boot.log", O_WRONLY | O_CREAT | O_APPEND, 0666));
	if (fd >= 0) {
		if (length > 0) {
			const int n = length < (int)sizeof line - 1 ? length : (int)sizeof line - 2;
			line[n] = '\n';
			(void)write(fd, line, (size_t)n + 1);
		}
		close(fd);
	}
	(void)pthread_mutex_unlock(&lock);
}

// Set when this start follows a dashboard that restarted itself, which has only just let go of the display.
static bool after_a_dashboard;

// When the console was turned on, by the clock: the time now less how long it has been up. It is kept in game:\\boot.id, and
// every start until the console is turned off works out the same, give or take a second. (A link in the kernel's names was
// used before, but it goes when the title that made it does, so every start was taken for the first one.) A clock that has
// been set in between only means one restart more.
static bool first_start_since_boot(void)
{
	static const char kept[] = "game:/boot.id";
	struct timespec up = { 0, 0 };
	(void)clock_gettime(CLOCK_MONOTONIC, &up);
	const long long booted = (long long)time(NULL) - (long long)up.tv_sec;
	char text[32] = { 0 };
	int fd = open(kept, O_RDONLY);
	if (fd >= 0) {
		(void)read(fd, text, sizeof text - 1);
		close(fd);
		const long long before = strtoll(text, NULL, 10);
		if (booted - before <= 10 && before - booted <= 10) {
			boot_log("start: not the first start since the console was turned on");
			return false;
		}
	}
	const int length = snprintf(text, sizeof text, "%lld\n", booted);
	fd = open(kept, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	// Without it kept, every start would count as the first: better no restart than one every time.
	const bool written = fd >= 0 && write(fd, text, (size_t)length) == length;
	if (fd >= 0)
		close(fd);
	if (!written)
		boot_log("start: boot.id can't be written");
	return written;
}

// A switch for finding out what the Guide button needs: game:/boottest.txt, taken (read and removed) by the next first start
// after the console is turned on, so a console that freezes is back to normal by being turned off and on.
//   off      no restart: the first dashboard runs as it is
//   inplace  no restart: the first dashboard opens the display, shows black, closes it and opens it again
enum { BOOT_NORMAL, BOOT_TEST_OFF, BOOT_TEST_INPLACE };
static int boot_test = BOOT_NORMAL;

static bool take_boot_test(void)
{
	static const char path[] = "game:/boottest.txt";
	const int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	char what[16] = { 0 };
	(void)read(fd, what, sizeof what - 1);
	close(fd);
	(void)unlink(path);
	boot_test = !strncmp(what, "off", 3) ? BOOT_TEST_OFF : !strncmp(what, "inplace", 7) ? BOOT_TEST_INPLACE : BOOT_NORMAL;
	boot_log("guide test: %s", boot_test == BOOT_TEST_OFF ? "off (no restart)" :
		boot_test == BOOT_TEST_INPLACE ? "inplace (display opened twice, no restart)" : "boottest.txt not understood");
	return boot_test != BOOT_NORMAL;
}

static volatile bool guide_seen;

// What the display controller itself says (indices as the SDK's display.c uses them; AMD's names): which surface it shows and
// is told to show, whether an update is held back, and the scaler. The program ran on while a freeze was on screen.
static void log_display(const char *when)
{
	const volatile uint32_t *const r = (const volatile uint32_t *)0x7FC80000;
	boot_log("%s: enable %X ctl %X surf %08X/%08X pitch %u end %ux%u update %X flip %X dbl %X", when, (unsigned)r[0x1840],
		(unsigned)r[0x1841], (unsigned)r[0x1844], (unsigned)r[0x1846], (unsigned)r[0x1848], (unsigned)r[0x184D], (unsigned)r[0x184E],
		(unsigned)r[0x1851], (unsigned)r[0x1852], (unsigned)r[0x183B]);
	boot_log("%s: 2840 %08X crtc %X line %u view %08X scl %X %X %X lock %X lut %X", when, (unsigned)r[0x0A10], (unsigned)r[0x1820],
		(unsigned)r[0x194C], (unsigned)r[0x1961], (unsigned)r[0x1964], (unsigned)r[0x196D], (unsigned)r[0x1971], (unsigned)r[0x1973],
		(unsigned)r[0x1930]);
}

// System calls asked over and over, each on a thread of its own, so that one that stops answering shows by name.
enum { PROBE_TITLE, PROBE_UI, PROBE_SIGNIN, PROBE_PAD, PROBE_NAME, PROBE_DEVICE, PROBES };
static const char *const probe_names[PROBES] = { "title", "ui", "signin", "pad", "name", "device" };
static volatile uint32_t probe_asked[PROBES], probe_answered[PROBES], probe_said[PROBES];
extern volatile uint32_t xsdk_gpu_guide_words[8];

static void *probe_thread(void *argument)
{
	const uint32_t which = (uint32_t)(uintptr_t)argument;
	(void)xsdk_thread_move(PLACE_ASSETS);
	uint32_t (*title)(void) = NULL;
	HANDLE xam = 0;
	void *address = NULL;
	// XamGetCurrentTitleId, which the debugging plugin asks too.
	if (which == PROBE_TITLE && XexGetModuleHandle("xam.xex", &xam) == 0 && NT_SUCCESS(XexGetProcedureAddress(xam, 463, &address)))
		title = (uint32_t (*)(void))address;
	const struct timespec rest = { 0, 100000000L };
	for (;;) {
		probe_asked[which]++;
		uint32_t said = 0;
		if (which == PROBE_TITLE) {
			said = title ? title() : 0;
		} else if (which == PROBE_UI) {
			said = XamIsUIActive();
		} else if (which == PROBE_SIGNIN) {
			said = XamUserGetSigninState(0);
		} else if (which == PROBE_PAD) {
			INPUT_STATE state;
			said = XamInputGetState(0, 0, &state);
		} else if (which == PROBE_NAME) {
			char name[32];
			said = XamUserGetName(0, name, sizeof name);
		} else {
			static CONTENT_DEVICE_DATA data;
			said = XamContentGetDeviceData(1, &data);
		}
		probe_said[which] = said;
		probe_answered[which]++;
		nanosleep(&rest, NULL);
	}
	return NULL;
}

static void log_probes(void)
{
	char line[170];
	int n = 0;
	for (int i = 0; i < PROBES; i++) {
		const uint32_t asked = probe_asked[i], answered = probe_answered[i];
		n += snprintf(line + n, sizeof line - (size_t)n, " %s %u%s=%X", probe_names[i], (unsigned)answered,
			asked != answered ? "+WAITING" : "", (unsigned)probe_said[i]);
		if (n >= (int)sizeof line)
			break;
	}
	boot_log("calls:%s", line);
	const volatile uint32_t *const w = xsdk_gpu_guide_words;
	boot_log("xam draws: at %08X len %X, moved %u times, len changed %u, swaps with %u, surface %08X, value %u done %u",
		(unsigned)w[0], (unsigned)w[1], (unsigned)w[2], (unsigned)w[3], (unsigned)w[5], (unsigned)w[4], (unsigned)w[6],
		(unsigned)w[7]);
}

// From the moment the Guide opens, on a thread of its own: whether the program still runs when the picture has stopped, and
// where the frame loop and the screen got to. Often at first (a freeze came within half a second), then once a second.
static void *guide_beat_thread(void *argument)
{
	(void)argument;
	(void)xsdk_thread_move(PLACE_ASSETS);
	const struct timespec tick = { 0, 100000000L };
	log_display("before");
	for (uint32_t i = 0; i < PROBES; i++) {
		pthread_t probe;
		if (pthread_create(&probe, NULL, probe_thread, (void *)(uintptr_t)i) == 0)
			(void)pthread_detach(probe);
	}
	const struct timespec first = { 0, 500000000L };
	nanosleep(&first, NULL);
	log_probes();
	while (!guide_seen)
		nanosleep(&tick, NULL);
	for (unsigned beat = 0; beat < 90; beat++) {
		XsdkPresentStats s;
		xsdk_present_stats(&s);
		boot_log("beat %u: frames %u stage %u, vblanks %u flips %u missed %u, system %u", beat, guide_frames, guide_stage,
			(unsigned)s.vblanks, (unsigned)s.flips, (unsigned)s.missed, (unsigned)s.system_frames);
		if (beat < 6 || beat % 5 == 0)
			log_probes();
		if (beat % 20 == 0)
			log_display("beat");
		const unsigned waits = beat < 40 ? 1 : 10;
		for (unsigned i = 0; i < waits; i++)
			nanosleep(&tick, NULL);
	}
	return NULL;
}

// While such a test runs, what XAM says about the Guide goes to the boot log, to show how far a freeze got.
static void watch_guide(void)
{
	// Only in a Guide test, or while game:/guidediag.txt is there: on an ordinary start none of this runs.
	static int wanted = -1;
	if (wanted < 0)
		wanted = boot_test || file_exists("game:/guidediag.txt");
	if (!wanted)
		return;
	static bool beating;
	if (!beating) {
		beating = true;
		pthread_t thread;
		if (pthread_create(&thread, NULL, guide_beat_thread, NULL) == 0)
			(void)pthread_detach(thread);
	}
	static bool was_open, was_shown;
	const bool open_now = xsdk_system_ui_open();
	XsdkPresentStats stats;
	xsdk_present_stats(&stats);
	if (open_now != was_open) {
		was_open = open_now;
		guide_seen |= open_now;
		boot_log("guide test: XAM says the Guide is %s", open_now ? "open" : "closed");
	}
	if (stats.system_frames && !was_shown) {
		was_shown = true;
		boot_log("guide test: XAM's picture is on the screen");
	}
}

static bool restart_once_after_boot(void)
{
	static const char marker[] = "game:/bootrestart.txt";
#ifdef DEV_BUILD
	// The development copy never restarts itself: the console hung in that restart three times on 2026-12-15, while it ran
	// with a plugin; it's started on request, after the stable one's own restart has been done.
	after_a_dashboard = true;
	(void)unlink(marker);
	return false;
#endif
	if (file_exists(marker)) {
		(void)unlink(marker);
		after_a_dashboard = true;
		boot_log("start: the marker was there, so this is the restarted one");
		return false;
	}
	if (!first_start_since_boot())
		return false;
	// For debugging the Guide freeze: while game:/norestart.txt is there, no first start restarts.
	if (file_exists("game:/norestart.txt")) {
		after_a_dashboard = true;
		boot_log("start: first start since boot; not restarting (norestart.txt)");
		return false;
	}
	if (take_boot_test()) {
		// The same moment's wait for the display as the restarted dashboard gets.
		after_a_dashboard = true;
		return false;
	}
	const int fd = open(marker, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0) {
		boot_log("start: first start since boot, but the marker can't be written");
		return false;
	}
	close(fd);
	boot_log("start: first start since boot; restarting");
	return true;
}

// ---- getting ready: what the first screen needs, read and worked out on the other cores while the display is waited for and
// opened. Files and the processor only: the graphics processor is the frame loop's thread's, which takes the results after.

typedef struct {
	bool from_cache;
	// The first screen's covers, by game: 0 not one of them, 1 decoded, 2 no usable picture.
	uint8_t cover_got[MAX_GAMES];
	CoverImage cover[MAX_GAMES];
	// How long each part took, for the boot log.
	unsigned games_ms, covers_ms, font_ms, sounds_ms;
} Prepared;
static Prepared prepared;

// The first screen's covers are shared out between this thread and two more: each takes the next one not yet taken.
static uint16_t first_wanted[MAX_GAMES];
static uint32_t first_wanted_count, first_wanted_next;

static void decode_first_covers(void)
{
	for (;;) {
		const uint32_t at = __atomic_fetch_add(&first_wanted_next, 1, __ATOMIC_RELAXED);
		if (at >= first_wanted_count)
			return;
		const uint32_t g = first_wanted[at];
		prepared.cover_got[g] = cover_decode(g, (int)g == big_game, &prepared.cover[g]) ? 1 : 2;
	}
}

static void *decode_covers_thread(void *argument)
{
	(void)xsdk_thread_move((uint32_t)(uintptr_t)argument);
	decode_first_covers();
	return NULL;
}

// The games, their lists, and the covers the first screen shows.
static void prepare_games(void)
{
	unsigned mark = scan_ms();
	prepared.from_cache = games_load();
	if (!prepared.from_cache) {
		scan();
		games_save(games, game_count);
	}
	build_lists();
	// The first game in the games tab gets the big tile.
	big_game = game_list_count && game_list[0] != ALL_TILE ? (int)game_list[0] : -1;
	(void)mkdir("game:/covers", 0777);
	// The dashboard's own ID too: without it the dashboard gets no controller (the launch.ini plugin doesn't reach it), at the
	// price of PeerPressure's "Loaded HidLoader.xex" notification, which it shows for every side-loaded driver.
	if (file_exists("game:/hidloader.txt")) {
		ensure_hid_ini(0x5853444B);
		for (uint32_t i = 0; i < game_count; i++)
			ensure_hid_ini(games[i].title_id);
	}
	for (uint32_t i = 0; i < game_count; i++) {
		char shown[64];
		(void)cover_source(games[i].title_id, shown, sizeof shown);
		cover_ready[i] = file_exists(shown);
	}
	prepared.games_ms = scan_ms() - mark;
	mark = scan_ms();
	for (uint32_t p = 0; p < game_list_count; p++) {
		const uint32_t g = game_list[p];
		if (g < game_count && cover_ready[g])
			first_wanted[first_wanted_count++] = (uint16_t)g;
	}
	pthread_t helpers[2];
	bool helping[2];
	for (int i = 0; i < 2; i++)
		helping[i] = pthread_create(&helpers[i], NULL, decode_covers_thread, (void *)(uintptr_t)(i ? 5 : 3)) == 0;
	decode_first_covers();
	for (int i = 0; i < 2; i++)
		if (helping[i])
			(void)pthread_join(helpers[i], NULL);
	prepared.covers_ms = scan_ms() - mark;
}

// The font's atlas and, if they're on, the sounds.
static void prepare_assets(void)
{
	unsigned mark = scan_ms();
	(void)font_prepare();
	prepared.font_ms = scan_ms() - mark;
	mark = scan_ms();
	if (sound_on)
		sfx_preload();
	prepared.sounds_ms = scan_ms() - mark;
}

static void *prepare_games_thread(void *argument)
{
	(void)argument;
	(void)xsdk_thread_move(PLACE_PICTURES);
	prepare_games();
	return NULL;
}

static void *prepare_assets_thread(void *argument)
{
	(void)argument;
	(void)xsdk_thread_move(PLACE_ASSETS);
	prepare_assets();
	return NULL;
}

// Sleeps until ms milliseconds have gone since began (scan_ms), if they haven't.
static void wait_since(unsigned began, unsigned ms)
{
	const unsigned gone = scan_ms() - began;
	if (gone >= ms)
		return;
	const struct timespec rest = { (time_t)((ms - gone) / 1000u), (long)((ms - gone) % 1000u) * 1000000L };
	nanosleep(&rest, NULL);
}

// A moment for the display of the dashboard that just ended to be given back, before this one opens it. A start from a game
// doesn't wait.
enum { SETTLE_MS = 1000 };

// The GPU, the display and what draws on it, and a few black frames.
static bool open_screen(void)
{
	boot_log("step: opening the GPU");
	NTSTATUS status = xsdk_gpu_open();
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("dash: xsdk_gpu_open failed: 0x%08X", (unsigned)status);
		return false;
	}
	boot_log("step: opening the display");
	status = xsdk_present_open(XSDK_DISPLAY_720P, BUFFERS, SWAP_INTERVAL, &screen_w, &screen_h);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("dash: xsdk_present_open failed: 0x%08X", (unsigned)status);
		return false;
	}
	boot_log("step: display open, opening text");
	status = xsdk_text_open();
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("dash: xsdk_text_open failed: 0x%08X", (unsigned)status);
		return false;
	}
	if (!init_quad())
		return false;
	boot_log("step: drawing the first black frames");
	for (int i = 0; i < 4; i++) {
		uint32_t address;
		if (!NT_SUCCESS(xsdk_present_begin(&address, BEGIN_TIMEOUT_MS)))
			break;
		xsdk_gpu_set_target(screen_w, screen_h);
		font_begin_frame(screen_w, screen_h);
		// Drawn black, not just resolved: until something is drawn, eDRAM holds whatever it did, and a resolve would copy that.
		rect(0, 0, (int32_t)screen_w, (int32_t)screen_h, 0xFF000000);
		font_flush();
		xsdk_gpu_resolve(address, screen_w, screen_h, 0xFF000000);
		xsdk_present_end();
	}
	return true;
}

int main(void)
{
	xsdk_log_write("dash: starting");
	boot_log_trim();
	boot_log("start: the dashboard process started");
	const unsigned began = scan_ms();
	// The first start after boot opens the display, shows black, closes it all and ends, so the console starts the dashboard
	// again: what a restart from the settings does, which is what the Guide button needs.
	const bool boot_cycle = restart_once_after_boot();
	play_collect(boot_cycle);
	load_accent();
	load_buttons();
	// A start that has the Bluetooth plugin to load does it after the moment for the display, as before.
	bt_load_settings();
	if (bt_enabled && !bt_plugin_loaded())
		wait_since(began, SETTLE_MS);
	boot_log("step: settings read, starting Bluetooth");
	bt_start();
	boot_log("step: Bluetooth started");
	// Starts that never got going: the third gives the console back to the stock dashboard.
#ifdef DEV_BUILD
	(void)set_dashboard_path(STABLE_XEX);
#endif
	const int failed_starts = read_startup_count();
	if (failed_starts >= 2) {
#ifdef DEV_BUILD
		// The stable copy beside the development one is tried first; it has the same counting and gives up to the stock one
		// itself. Not for the stable copy: it would start itself again, with the count cleared, for ever.
		if (file_exists("game:/Metrodash.xex")) {
			xsdk_log_write("recovery: %d starts in a row never got going; starting Metrodash.xex",
				failed_starts);
			write_startup_count(0);
			if (xsdk_launch(STABLE_XEX, NULL, 0) == 0)
				return 0;
			xsdk_log_write("recovery: the stable copy didn't start, errno %d", errno);
		}
#endif
		xsdk_log_write("recovery: %d starts in a row never got going; going back to the stock dashboard",
			failed_starts);
		(void)set_stock_dashboard();
		write_startup_count(0);
		return 0;
	}
	write_startup_count(failed_starts + 1);
	debuglink_start();
	xamdump_start();
	{
		HANDLE debuglink = 0;
		remote_on = XexGetModuleHandle("debuglink.xex", &debuglink) == 0;
	}
	// From here a start that doesn't get going is counted, so the loading can begin, beside the wait for the display. A part
	// whose thread doesn't start is done on this one, further down.
	pthread_t games_thread, assets_thread;
	bool games_started = false, assets_started = false;
	if (!boot_cycle) {
		// The sound effects, if they were switched on in the settings; without sfx_init, sfx_play does nothing.
		load_sound();
		sfx_set_volume(sound_volume);
		games_started = pthread_create(&games_thread, NULL, prepare_games_thread, NULL) == 0;
		assets_started = pthread_create(&assets_thread, NULL, prepare_assets_thread, NULL) == 0;
	}
	if (boot_cycle || after_a_dashboard)
		wait_since(began, SETTLE_MS);
	// The display comes next and shows black at once, so the screen isn't left showing what was there before (a game's last
	// frame, say, or video memory's leftovers) while the rest of the games and the font and sounds are got ready.
	if (!open_screen())
		return 1;
	if (boot_test == BOOT_TEST_INPLACE) {
		// What the restart does for the Guide, but in this process: everything is given back and taken again.
		boot_log("guide test: closing the display");
		(void)xsdk_gpu_wait(xsdk_gpu_fence(), 1000);
		xsdk_text_close();
		xsdk_shader_free(&quad_vs);
		xsdk_shader_free(&quad_ps);
		xsdk_gpu_free(quad_vertices);
		xsdk_gpu_free(quad_indices);
		xsdk_present_close();
		const NTSTATUS closed = xsdk_gpu_close();
		boot_log("guide test: closed (0x%08X), opening again", (unsigned)closed);
		if (!NT_SUCCESS(closed) || !open_screen())
			return 1;
	}
	if (boot_cycle) {
		// This start did what it was for, but says nothing about whether the dashboard gets going: the count stays as it was.
		write_startup_count(failed_starts);
		boot_log("start: the first start since boot showed black and ended");
	} else {
		// What was got ready meanwhile; what had no thread for it is done now.
		const unsigned waiting = scan_ms();
		if (games_started)
			(void)pthread_join(games_thread, NULL);
		else
			prepare_games();
		if (assets_started)
			(void)pthread_join(assets_thread, NULL);
		else
			prepare_assets();
		boot_log("step: ready: games %u ms (%s), first covers %u ms, font %u ms, sounds %u ms; waited %u ms more for them",
			prepared.games_ms, prepared.from_cache ? "the saved list" : "scanned", prepared.covers_ms, prepared.font_ms,
			prepared.sounds_ms, scan_ms() - waiting);
		if (file_exists("game:/skipftp.txt")) {
			boot_log("start: FTP skipped (skipftp.txt)");
		} else {
			boot_log("step: starting the FTP server");
			ftp_start();
		}
		time_sync_if_lost();
		// Selawik, if its files are beside the dashboard; the SDK's bitmap font otherwise.
		(void)font_init();
		boot_log("step: starting the sound");
		if (sound_on)
			(void)sfx_init();
		// The covers on the first screen are in before it is first drawn, and don't fade in: loaded one a frame, the tiles
		// showed bare for a moment. The rest (the library's) still come one a frame.
		unsigned first_covers = 0;
		for (uint32_t g = 0; g < game_count; g++) {
			if (prepared.cover_got[g] == 1) {
				cover_upload(g, &prepared.cover[g]);
				if (cover_state[g] == 1) {
					cover_fade[g] = 1.0f;
					first_covers++;
				}
			} else if (prepared.cover_got[g] == 2) {
				cover_state[g] = 2;
			}
		}
		boot_log("step: %u covers of the first screen loaded", first_covers);
		boot_log("start: running, display up");
		xsdk_log_write("dash: the display is %ux%u", (unsigned)screen_w, (unsigned)screen_h);
		// Unfinished downloads go on once the starting animation is over (run); the video screen needs the settings before.
		tr_settings_load();
		meter_start();
		alive_start();
		run();
		apps_shutdown();
	}	sfx_close();
	(void)xsdk_gpu_wait(xsdk_gpu_fence(), 1000);
	for (uint32_t i = 0; i < game_count; i++)
		if (cover_state[i] == 1)
			xsdk_texture_free(&cover_texture[i]);
	font_close();
	xsdk_text_close();
	xsdk_present_close();
	const NTSTATUS status = xsdk_gpu_close();
	if (!NT_SUCCESS(status))
		xsdk_log_write("dash: xsdk_gpu_close failed: 0x%08X", (unsigned)status);
	xsdk_log_write("dash: done");
	boot_log("exit: the dashboard ended normally");
	return 0;
}
