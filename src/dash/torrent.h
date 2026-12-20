#ifndef DASH_TORRENT_H
#define DASH_TORRENT_H

// A BitTorrent client: .torrent files and magnet links, peers from HTTP and UDP trackers and the DHT, downloading and
// seeding on one thread. No HTTPS trackers, no IPv6, no encryption. The screen sees it through torrent_snapshot and tells it what to do
// through the calls below, which only leave a note for its thread. Plain C over BSD sockets and fsx, so it runs on a PC too.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>

enum { TORRENT_MAX = 12, TORRENT_NAME = 128, TORRENT_DIR = 300, TORRENT_FILE_MAX = 16 * 1024 * 1024, TORRENT_MAGNET_MAX = 2048 };

// The length of a piece of a file that is saved split: under 4 GB, and a whole number of the drive's clusters. And the
// most the drive takes in one file. (The PC test sets both small.)
#ifndef TORRENT_PART
#define TORRENT_PART 0xFFFF0000ULL
#define TORRENT_BIG 0xFFFFFFFFULL
#endif

// The kinds of file the dashboard itself can read from pieces: disc images and zips.
static inline bool torrent_splittable(const char *path)
{
	const size_t n = strlen(path);
	return n > 4 && (!strcasecmp(path + n - 4, ".iso") || !strcasecmp(path + n - 4, ".zip"));
}

// Whether a file of this size saved into dir is kept in pieces: only with split on, and only on the console's own drive,
// which takes no file of 4 GB or more.
static inline bool torrent_split_file(const char *dir, const char *path, uint64_t size, bool split)
{
	return split && size > TORRENT_BIG && !strncasecmp(dir, "hdd:", 4) && torrent_splittable(path);
}

static inline bool torrent_too_big(const char *dir, const char *path, uint64_t size, bool split)
{
	return size > TORRENT_BIG && !strncasecmp(dir, "hdd:", 4) && !torrent_split_file(dir, path, size, split);
}

typedef enum {
	TORRENT_CHECKING,
	TORRENT_METADATA,
	TORRENT_QUEUED,
	TORRENT_DOWNLOADING,
	TORRENT_PAUSED,
	TORRENT_SEEDING,
	TORRENT_FINISHED,
	TORRENT_FAILED,
	// A magnet link's files are known and wait to be chosen.
	TORRENT_CHOOSING,
} TorrentState;

typedef struct {
	uint8_t hash[20];
	char name[TORRENT_NAME];
	char dir[TORRENT_DIR];
	// Bytes of the files wanted, and of them in pieces there and checked; 0 size while a magnet link's details are fetched.
	uint64_t size, done, uploaded;
	// Files left out because the drive can't hold them.
	int left_out;
	uint32_t down_rate, up_rate;
	int peers, files;
	// While checking: how far, in percent.
	int checked;
	TorrentState state;
	char message[96];
	// Big ISO and zip files of it are saved in pieces.
	bool split;
	// The details are known and no file is selected: it is kept and does nothing.
	bool none_selected;
} TorrentInfo;

typedef struct {
	// Bytes a second, 0 for no limit.
	uint32_t down_limit, up_limit;
	int max_active;
	// Seeding stops once this many tenths of the size have been sent; 0 never; negative: no seeding.
	int ratio_tenths;
	// Whether torrents added (or whose files are chosen) from now on keep big ISO and zip files in pieces.
	bool split;
} TorrentLimits;

typedef struct {
	uint8_t hash[20];
	char name[TORRENT_NAME];
	uint64_t size;
	int files;
	bool magnet;
} TorrentPreview;

// What a .torrent file or a magnet link is, without adding it; false with why not in message.
bool torrent_look(const uint8_t *data, size_t len, TorrentPreview *out, char *message, size_t message_bytes);
bool torrent_look_magnet(const char *uri, TorrentPreview *out, char *message, size_t message_bytes);

// state_dir holds what is needed to go on after a restart. on_thread, if given, is called first on the engine's thread.
bool torrent_start(const char *state_dir, void (*log)(const char *line), void (*on_thread)(void));
// Saves, and ends the thread.
void torrent_stop(void);
bool torrent_running(void);
void torrent_set_limits(const TorrentLimits *limits);
// While held, no pieces are fetched, sent or checked and nobody is connected to; nothing is changed about the torrents.
void torrent_hold(bool hold);

// The torrent's files go into dir. select says which, a '1' or a '0' for each (NULL for all); those too big for the drive
// are left out whatever it says. False if it can't be taken (why in message).
bool torrent_add(const uint8_t *data, size_t len, const char *dir, const char *select, char *message, size_t message_bytes);
// choose: nothing is fetched, once the files are known, until torrent_select has said which.
bool torrent_add_magnet(const char *uri, const char *dir, bool choose, char *message, size_t message_bytes);
// A new choice of files for a torrent that is in the list.
void torrent_select(const uint8_t hash[20], const char *select);
// The same, and the data of the files that remove marks (a '1' each) and the choice leaves out is taken off the drive, with
// the folders that leaves empty.
void torrent_select_delete(const uint8_t hash[20], const char *select, const char *remove);
// Has the thread work out, once a second, how much of each file of a torrent in the list it has, until it's asked about
// another; NULL stops it.
void torrent_watch(const uint8_t hash[20]);
// The bytes had of each file of the watched torrent, in the order torrent_saved_files lists them: how many files, up to max,
// or -1 if that isn't known yet.
int torrent_file_done(const uint8_t hash[20], uint64_t *done, int max);

typedef struct {
	// From the folder it is saved into.
	char path[360];
	// Its name in full, as the torrent says it: the one in path may be cut to what the drives take.
	char name[256];
	uint64_t size;
} TorrentFile;
// The files of a .torrent file: how many (the caller frees *files), or -1.
int torrent_look_files(const uint8_t *data, size_t len, TorrentFile **files);
// The files of a torrent in the list and which are wanted, from what is saved in state_dir; -1 if not known (yet). The
// caller frees both.
int torrent_saved_files(const char *state_dir, const uint8_t hash[20], TorrentFile **files, char **select);

// TORRENT_RECHECK looks at every wanted piece on the drive again and keeps those whose data is right.
typedef enum { TORRENT_PAUSE, TORRENT_RESUME, TORRENT_REMOVE, TORRENT_DELETE, TORRENT_RECHECK } TorrentCommand;
void torrent_command(const uint8_t hash[20], TorrentCommand command);

int torrent_snapshot(TorrentInfo *out, int max);

// Tests only: a peer to try for every torrent, as "a.b.c.d" and a port.
void torrent_test_peer(const char *address, int port);
// Tests only: the one node the DHT starts from.
void torrent_test_dht(const char *address, int port);
// Tests only: the port listened on instead of 6881.
void torrent_test_port(int port);

#endif
