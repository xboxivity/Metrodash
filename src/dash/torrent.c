#ifdef FSX_POSIX
#define _DEFAULT_SOURCE
#endif

#include "torrent.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "fsx.h"

#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0
#endif

enum {
	BLOCK = 16384,
	PEERS_PER_TORRENT = 30,
	// Every connection together: poll takes 64 sockets at once, trackers and the listener among them.
	PEERS_ALL = 46,
	ADDRESSES = 240,
	TRACKERS = 16,
	PIPELINE = 96,
	UPLOADS_QUEUED = 512,
	FILES_MAX = 20000,
	OPEN_FILES = 12,
	ACTIVE_PIECES = 24,
	PIECE_MEMORY = 48 * 1024 * 1024,
	// A piece is held whole in memory until it is checked. Pieces too big for three of them to fit in PIECE_MEMORY get
	// two per torrent, and past PIECE_BUDGET over all torrents only one each.
	PIECE_MAX = 64 * 1024 * 1024,
	PIECE_BUDGET = 192 * 1024 * 1024,
	METADATA_MAX = TORRENT_FILE_MAX,
	METADATA_PIECE = 16384,
	RECEIVE_BYTES = 128 * 1024,
	// Twice the bitfield of a torrent with a million pieces.
	SEND_BYTES = 256 * 1024,
	TRACKER_ANSWER = 64 * 1024,
	UNCHOKED = 4,
	OUR_METADATA_ID = 1,
	// The DHT: the nodes a search keeps, how many are asked at once, and the nodes remembered to start the next one from.
	DHT_NODES = 64,
	DHT_AT_ONCE = 8,
	DHT_KNOWN = 24,
	DHT_STARTS = 4,
};

enum { MSG_CHOKE, MSG_UNCHOKE, MSG_INTERESTED, MSG_NOT_INTERESTED, MSG_HAVE, MSG_BITFIELD, MSG_REQUEST, MSG_PIECE, MSG_CANCEL, MSG_EXTENDED = 20 };

// ---- SHA-1

typedef struct {
	uint32_t h[5];
	uint64_t length;
	uint8_t block[64];
	size_t used;
} Sha;

static void sha_block(uint32_t h[5], const uint8_t *p)
{
	uint32_t w[16];
	for (int i = 0; i < 16; i++)
		w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
	uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
	for (int i = 0; i < 80; i++) {
		if (i >= 16) {
			const uint32_t x = w[(i + 13) & 15] ^ w[(i + 8) & 15] ^ w[(i + 2) & 15] ^ w[i & 15];
			w[i & 15] = x << 1 | x >> 31;
		}
		uint32_t f, k;
		if (i < 20) {
			f = (b & c) | (~b & d);
			k = 0x5A827999;
		} else if (i < 40) {
			f = b ^ c ^ d;
			k = 0x6ED9EBA1;
		} else if (i < 60) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8F1BBCDC;
		} else {
			f = b ^ c ^ d;
			k = 0xCA62C1D6;
		}
		const uint32_t t = (a << 5 | a >> 27) + f + e + k + w[i & 15];
		e = d;
		d = c;
		c = b << 30 | b >> 2;
		b = a;
		a = t;
	}
	h[0] += a;
	h[1] += b;
	h[2] += c;
	h[3] += d;
	h[4] += e;
}

static void sha1(const uint8_t *data, size_t n, uint8_t out[20])
{
	uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
	size_t at = 0;
	for (; n - at >= 64; at += 64)
		sha_block(h, data + at);
	uint8_t tail[128];
	const size_t left = n - at, total = left < 56 ? 64 : 128;
	memset(tail, 0, sizeof tail);
	if (left)
		memcpy(tail, data + at, left);
	tail[left] = 0x80;
	const uint64_t bits = (uint64_t)n * 8;
	for (int i = 0; i < 8; i++)
		tail[total - 1 - i] = (uint8_t)(bits >> (8 * i));
	for (size_t i = 0; i < total; i += 64)
		sha_block(h, tail + i);
	for (int i = 0; i < 20; i++)
		out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}

// ---- bencode, read in place

typedef struct {
	const uint8_t *p;
	size_t len;
} Slice;

// The bytes the value at p takes, 0 if it isn't a whole one.
static size_t be_skip(const uint8_t *p, size_t len, int depth)
{
	if (!len || depth > 32)
		return 0;
	if (p[0] == 'i') {
		for (size_t i = 1; i < len; i++)
			if (p[i] == 'e')
				return i + 1;
		return 0;
	}
	if (p[0] == 'l' || p[0] == 'd') {
		size_t at = 1;
		while (at < len && p[at] != 'e') {
			const size_t n = be_skip(p + at, len - at, depth + 1);
			if (!n)
				return 0;
			at += n;
		}
		return at < len ? at + 1 : 0;
	}
	size_t n = 0, i = 0;
	while (i < len && p[i] >= '0' && p[i] <= '9' && i < 10)
		n = n * 10 + (size_t)(p[i++] - '0');
	if (!i || i >= len || p[i] != ':' || n > len - i - 1)
		return 0;
	return i + 1 + n;
}

static bool be_string(Slice v, Slice *out)
{
	size_t n = 0, i = 0;
	if (!v.p || !v.len || v.p[0] < '0' || v.p[0] > '9')
		return false;
	while (i < v.len && v.p[i] != ':' && i < 10)
		n = n * 10 + (size_t)(v.p[i++] - '0');
	if (i >= v.len || n > v.len - i - 1)
		return false;
	out->p = v.p + i + 1;
	out->len = n;
	return true;
}

static bool be_int(Slice v, int64_t *out)
{
	if (!v.p || v.len < 3 || v.p[0] != 'i')
		return false;
	size_t i = 1;
	const bool negative = v.p[i] == '-';
	i += negative;
	int64_t n = 0;
	for (; i < v.len && v.p[i] >= '0' && v.p[i] <= '9' && n < ((int64_t)1 << 55); i++)
		n = n * 10 + (v.p[i] - '0');
	if (i >= v.len || v.p[i] != 'e')
		return false;
	*out = negative ? -n : n;
	return true;
}

// The next item of a list (or key or value of a dictionary): *at starts at 1.
static bool be_next(Slice list, size_t *at, Slice *item)
{
	if (!list.p || *at >= list.len || list.p[*at] == 'e')
		return false;
	const size_t n = be_skip(list.p + *at, list.len - *at, 1);
	if (!n)
		return false;
	item->p = list.p + *at;
	item->len = n;
	*at += n;
	return true;
}

static Slice be_get(Slice dict, const char *key)
{
	const Slice none = { NULL, 0 };
	if (!dict.p || !dict.len || dict.p[0] != 'd')
		return none;
	size_t at = 1;
	Slice k, v, name;
	while (be_next(dict, &at, &k) && be_next(dict, &at, &v))
		if (be_string(k, &name) && name.len == strlen(key) && !memcmp(name.p, key, name.len))
			return v;
	return none;
}

static Slice be_whole(const uint8_t *p, size_t len)
{
	const Slice s = { p, be_skip(p, len, 0) };
	const Slice none = { NULL, 0 };
	return s.len ? s : none;
}

static bool be_get_int(Slice dict, const char *key, int64_t *out)
{
	return be_int(be_get(dict, key), out);
}

static void slice_text(Slice s, char *out, size_t out_bytes)
{
	const size_t n = s.len < out_bytes - 1 ? s.len : out_bytes - 1;
	memcpy(out, s.p, n);
	out[n] = 0;
}

// ---- the torrent's state

typedef struct {
	// Where it is saved, in names the drives take; and its own name as the torrent says it, to show.
	char *path, *name;
	uint64_t offset, length;
	// Whether the name in path carries a mark.
	bool mark;
} TFile;

typedef struct {
	char url[256], host[128], path[192];
	int port;
	bool udp, resolved;
	struct sockaddr_in address;
	// 0 waiting; 1 connecting (HTTP) or sent the connect (UDP); 2 sent the announce.
	int stage, fd, tries;
	uint64_t next_ms, deadline_ms, connection;
	uint32_t transaction;
	uint8_t *answer;
	size_t answered;
	bool started_sent;
} Tracker;

typedef struct {
	uint32_t ip;
	uint16_t port;
	uint8_t failures;
	bool in_use;
	uint64_t next_ms;
} Address;

typedef struct {
	int index;
	uint8_t *data;
	uint32_t bytes, blocks, received;
	// For each block: 0xFF received, else how many peers it has been asked of.
	uint8_t *asked;
	// The address that sent the last block, to blame a bad piece on.
	uint32_t from;
} Piece;

// A node of the DHT, in one torrent's search for peers.
typedef struct {
	uint8_t id[20];
	uint32_t ip;
	uint16_t port, transaction;
	// 0 not asked, 1 asked, 2 answered, 3 silent. A starting point has no id yet.
	uint8_t stage, token_bytes;
	bool has_id;
	uint8_t token[32];
	uint64_t when;
} DhtNode;

typedef struct {
	DhtNode node[DHT_NODES];
	int count, found;
	bool running;
	uint64_t next_ms;
} DhtSearch;

typedef struct {
	bool used, is_private;
	DhtSearch dht;
	TorrentState state;
	uint8_t hash[20];
	char name[TORRENT_NAME], dir[TORRENT_DIR], message[96];
	char *magnet;
	// The info dictionary, which the hash is of; NULL until a magnet link's is fetched.
	uint8_t *info;
	size_t info_bytes;
	const uint8_t *hashes;
	uint32_t piece_bytes, pieces;
	// Which files are wanted (a byte each); the pieces that hold any of one, and those that lie in wanted files only (the
	// others are written only in part, and so aren't passed on); the wanted files' bytes, pieces, and pieces had.
	uint8_t *wanted, *want, *whole;
	uint64_t wanted_size;
	uint32_t want_count, want_had;
	int left_out;
	// A magnet link whose files are to be chosen once they are known; and a save folder that isn't reachable.
	bool choose, no_drive;
	// Its ISO and zip files over 4 GB are saved to the hard drive in pieces.
	bool split;
	// Names that were cut, or taken, carry a mark (name_files); not so for downloads begun before there were marks.
	bool marked;
	uint64_t size, done, uploaded;
	TFile *files;
	int file_count;
	uint8_t *have;
	// Which stretches of TODO_BYTES bytes of the bitfield hold a wanted piece not yet had, so that the others are passed
	// over: a torrent of half a million pieces, searched whole for every peer on every pass, kept a processor thread busy.
	// Made again each second; NULL until the first time.
	uint8_t *todo;
	uint16_t *available;
	Tracker trackers[TRACKERS];
	int tracker_count;
	Address addresses[ADDRESSES];
	int address_count;
	Piece active[ACTIVE_PIECES];
	int active_count, active_limit;
	// The next piece to look at, and how many wanted ones have been (what the percentage is made of).
	uint32_t check_next, check_done;
	bool paused, dirty, completed_pending;
	// Being checked again on the user's word: what is had is cleared meanwhile, so the state on the drive stays as it was
	// until the check is through (a torrent just added has nothing on the drive to keep).
	bool rechecking;
	// Metadata being fetched from a magnet link's peers.
	uint8_t *meta;
	size_t meta_bytes;
	uint8_t *meta_have;
	uint32_t down_window, up_window, down_rate, up_rate;
	int peer_count;
} Torrent;

typedef struct {
	int fd;
	Torrent *torrent;
	int address;
	// 0 free; 1 connecting; 2 waiting for the handshake; 3 talking.
	int stage;
	bool incoming, choking_us, we_interested, we_choke, they_interested, extended;
	uint8_t *in, *out, *bits;
	size_t in_len, in_cap, out_len, out_sent;
	struct {
		int piece;
		uint32_t block;
		uint64_t when;
	} asked[PIPELINE];
	int asked_count;
	struct {
		uint32_t piece, begin, length;
	} wanted[UPLOADS_QUEUED];
	int wanted_count;
	int metadata_id, metadata_asked;
	uint32_t ip;
	uint64_t last_in_ms, last_out_ms, since_ms, last_block_ms;
	uint32_t down_window, up_window, down_rate, up_rate;
	int bad_pieces;
} Peer;

typedef struct Note {
	struct Note *next;
	int kind;
	uint8_t hash[20];
	TorrentCommand command;
	uint8_t *data;
	size_t len;
	// Which files, a '1' or a '0' each; NULL for all. And for a magnet link, whether to ask once they are known.
	char *select;
	// For a new choice of files: those whose data is taken off the drive, a '1' each; or NULL.
	char *remove;
	bool choose;
	char dir[TORRENT_DIR];
} Note;
enum { NOTE_ADD, NOTE_MAGNET, NOTE_COMMAND, NOTE_SELECT };

static struct {
	Torrent torrents[TORRENT_MAX];
	Peer peers[PEERS_ALL];
	TorrentLimits limits;
	char state_dir[TORRENT_DIR];
	uint8_t peer_id[20];
	void (*log)(const char *);
	void (*on_thread)(void);
	pthread_t thread;
	volatile bool running, stop;
	uint64_t stop_asked;
	int listener, port;
	uint64_t now, last_second, last_snapshot, last_save, last_choke;
	// Bytes that may still be taken and sent in this slice of time, when there is a limit.
	int64_t down_budget, up_budget;
	uint64_t use_clock;
	uint32_t seed;
	struct {
		Torrent *torrent;
		int file, part;
		FsxFile handle;
		bool writable;
		uint64_t used;
	} open[OPEN_FILES];
	uint8_t *check_buffer;
	// The DHT's one socket, our id in it, the nodes that start a search and some that answered lately.
	int dht_fd;
	uint8_t node_id[20];
	struct {
		uint32_t ip;
		uint16_t port;
	} dht_start[DHT_STARTS], dht_known[DHT_KNOWN];
	int dht_starts, dht_known_count, dht_known_next;
	uint64_t dht_resolve_ms;
	uint16_t dht_transaction;
} E;

static pthread_mutex_t shared_lock = PTHREAD_MUTEX_INITIALIZER;
// Under shared_lock: the notes for the thread, what the screen reads, the limits it set.
static Note *notes_first, *notes_last;
static TorrentInfo shown[TORRENT_MAX];
static int shown_count;
// The torrent whose files' progress the screen is looking at, and what the thread last worked out for it.
static bool watching;
static uint8_t watch_hash[20], file_done_hash[20];
static int file_done_count = -1;
static uint64_t file_done_shown[FILES_MAX];
static TorrentLimits wanted_limits = { 0, 0, 3, 10, false };
// Set by torrent_hold; the engine looks at it each pass.
static int held;
static struct {
	uint32_t ip;
	uint16_t port;
} test_peer;
static int test_port;
static struct {
	uint32_t ip;
	uint16_t port;
} test_dht;

static void say(const char *format, ...)
{
	if (!E.log)
		return;
	char line[300];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof line, format, args);
	va_end(args);
	E.log(line);
}

static uint64_t now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static uint32_t random32(void)
{
	E.seed ^= E.seed << 13;
	E.seed ^= E.seed >> 17;
	E.seed ^= E.seed << 5;
	return E.seed;
}

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static bool bit(const uint8_t *bits, uint32_t i)
{
	return bits[i / 8] & (0x80 >> (i % 8));
}

static void bit_set(uint8_t *bits, uint32_t i)
{
	bits[i / 8] |= (uint8_t)(0x80 >> (i % 8));
}

static void hex_of(const uint8_t hash[20], char out[41])
{
	for (int i = 0; i < 20; i++)
		snprintf(out + i * 2, 3, "%02x", hash[i]);
}

// ---- what a .torrent file and a magnet link say

static uint32_t piece_size(const Torrent *t, uint32_t i)
{
	return i + 1 < t->pieces ? t->piece_bytes : (uint32_t)(t->size - (uint64_t)(t->pieces - 1) * t->piece_bytes);
}

static void free_files(Torrent *t)
{
	for (int i = 0; i < t->file_count; i++) {
		free(t->files[i].path);
		free(t->files[i].name);
	}
	free(t->files);
	t->files = NULL;
	t->file_count = 0;
}

// The slot of set (a table of file numbers, one more than them; mask is its size less one) that holds a file saved as
// path, or the empty one where such a file goes. The drives take no notice of capitals.
static int *path_slot(int *set, uint32_t mask, const TFile *files, const char *path)
{
	uint32_t h = 2166136261u;
	for (const char *p = path; *p; p++)
		h = (h ^ (uint32_t)tolower((unsigned char)*p)) * 16777619u;
	for (h &= mask; set[h] && strcasecmp(files[set[h] - 1].path, path); h = (h + 1) & mask) {
	}
	return &set[h];
}

// The files of a torrent that has a list of them, into t->files; their size together into *total.
static const char *take_files(Torrent *t, Slice list, const char *root, uint64_t *total)
{
	uint32_t slots = 16;
	while (slots < (uint32_t)t->file_count * 2)
		slots *= 2;
	// So that thousands of names aren't each compared with all those before.
	int *const set = calloc(slots, sizeof *set);
	if (!set)
		return "Out of memory";
	const char *problem = NULL;
	char raw[FSX_NAME], safe[FSX_NAME_MAX + 1];
	size_t at = 1;
	Slice item;
	for (int i = 0; i < t->file_count && !problem && be_next(list, &at, &item); i++) {
		int64_t length = 0;
		const Slice parts = be_get(item, "path");
		if (!be_get_int(item, "length", &length) || length < 0 || !parts.p || parts.p[0] != 'l') {
			problem = "The torrent is damaged";
			break;
		}
		char path[360];
		size_t n = (size_t)snprintf(path, sizeof path, "%s", root);
		size_t p = 1;
		Slice part, text;
		int levels = 0;
		while (!problem && be_next(parts, &p, &part)) {
			if (!be_string(part, &text) || ++levels > 8) {
				problem = "The torrent's folders are too deep, or damaged";
				break;
			}
			slice_text(text, raw, sizeof raw);
			fsx_safe_name(raw, safe);
			if (n + strlen(safe) + 2 > sizeof path)
				problem = "A file's path is too long";
			else
				n += (size_t)snprintf(path + n, sizeof path - n, "/%s", safe);
		}
		if (!problem && !levels)
			problem = "The torrent is damaged";
		if (problem)
			break;
		// Two names that come out alike (cut short, or differing only in characters that were changed): a number tells them apart.
		int *slot = path_slot(set, slots - 1, t->files, path);
		for (int tries = 1; *slot; tries++) {
			if (tries > 999) {
				problem = "Two files have the same name";
				break;
			}
			char *const slash = strrchr(path, '/');
			char renamed[FSX_NAME_MAX + 24];
			snprintf(renamed, sizeof renamed, "%d_%s", tries, safe);
			char again[FSX_NAME_MAX + 1];
			fsx_safe_name(renamed, again);
			snprintf(slash + 1, sizeof path - (size_t)(slash + 1 - path), "%s", again);
			slot = path_slot(set, slots - 1, t->files, path);
		}
		if (problem)
			break;
		t->files[i].path = strdup(path);
		t->files[i].name = strdup(raw);
		if (!t->files[i].path || !t->files[i].name) {
			problem = "Out of memory";
			break;
		}
		*slot = i + 1;
		t->files[i].offset = *total;
		t->files[i].length = (uint64_t)length;
		*total += (uint64_t)length;
		if (*total > ((uint64_t)1 << 48))
			problem = "The torrent is too large";
	}
	free(set);
	return problem;
}

// Reads an info dictionary into t: the name, the pieces and the files, their names made ones the drives take.
static const char *take_info(Torrent *t, Slice info)
{
	Slice name, hashes;
	int64_t piece_bytes = 0, length = 0;
	if (!info.p || !be_string(be_get(info, "name"), &name) || !be_get_int(info, "piece length", &piece_bytes) ||
		!be_string(be_get(info, "pieces"), &hashes))
		return "That isn't a torrent this can read (version 2 ones aren't supported)";
	if (piece_bytes < 1024 || piece_bytes > PIECE_MAX)
		return "Its pieces are of a size that isn't supported";
	if (!hashes.len || hashes.len % 20)
		return "The torrent is damaged";
	char raw[FSX_NAME], root[FSX_NAME_MAX + 1];
	slice_text(name, raw, sizeof raw);
	fsx_safe_name(raw, root);
	slice_text(name, t->name, sizeof t->name);
	const Slice list = be_get(info, "files");
	uint64_t total = 0;
	int count = 0;
	if (list.p) {
		size_t at = 1;
		Slice item;
		while (be_next(list, &at, &item))
			count++;
		if (count < 1 || count > FILES_MAX)
			return "The torrent has too many files (20000 at the most)";
	} else {
		if (!be_get_int(info, "length", &length) || length <= 0)
			return "The torrent is damaged";
		count = 1;
	}
	t->files = calloc((size_t)count, sizeof *t->files);
	if (!t->files)
		return "Out of memory";
	t->file_count = count;
	if (!list.p) {
		t->files[0].path = strdup(root);
		t->files[0].name = strdup(raw);
		t->files[0].length = (uint64_t)length;
		total = (uint64_t)length;
	} else {
		const char *const problem = take_files(t, list, root, &total);
		if (problem)
			return problem;
	}
	for (int i = 0; i < count; i++)
		if (!t->files[i].path || !t->files[i].name)
			return "Out of memory";
	if (!total || (total + (uint64_t)piece_bytes - 1) / (uint64_t)piece_bytes != hashes.len / 20)
		return "The torrent is damaged (its pieces don't match its size)";
	int64_t private_flag = 0;
	t->is_private = be_get_int(info, "private", &private_flag) && private_flag == 1;
	t->info = malloc(info.len);
	if (!t->info)
		return "Out of memory";
	memcpy(t->info, info.p, info.len);
	t->info_bytes = info.len;
	t->hashes = t->info + (hashes.p - info.p);
	t->piece_bytes = (uint32_t)piece_bytes;
	t->pieces = (uint32_t)(hashes.len / 20);
	t->size = total;
	t->have = calloc((t->pieces + 7) / 8, 1);
	t->available = calloc(t->pieces, sizeof *t->available);
	if (!t->have || !t->available)
		return "Out of memory";
	const int limit = (int)(PIECE_MEMORY / t->piece_bytes);
	t->active_limit = t->piece_bytes > PIECE_MEMORY / 2 ? 2 : limit < 3 ? 3 : limit > ACTIVE_PIECES ? ACTIVE_PIECES : limit;
	return NULL;
}

static void add_tracker(Torrent *t, const char *url)
{
	if (t->tracker_count >= TRACKERS || strlen(url) >= sizeof t->trackers[0].url)
		return;
	const bool udp = !strncasecmp(url, "udp://", 6), http = !strncasecmp(url, "http://", 7);
	if (!udp && !http)
		return;
	for (int i = 0; i < t->tracker_count; i++)
		if (!strcmp(t->trackers[i].url, url))
			return;
	Tracker *const k = &t->trackers[t->tracker_count];
	memset(k, 0, sizeof *k);
	k->fd = -1;
	k->udp = udp;
	snprintf(k->url, sizeof k->url, "%s", url);
	const char *host = url + (udp ? 6 : 7);
	const size_t n = strcspn(host, ":/?");
	if (!n || n >= sizeof k->host)
		return;
	memcpy(k->host, host, n);
	k->host[n] = 0;
	const char *rest = host + n;
	k->port = 80;
	if (*rest == ':') {
		k->port = atoi(rest + 1);
		rest += 1 + strspn(rest + 1, "0123456789");
	}
	snprintf(k->path, sizeof k->path, "%s%s", *rest == '/' ? "" : "/", rest);
	if (k->port > 0 && k->port < 65536)
		t->tracker_count++;
}

static void take_trackers(Torrent *t, Slice top)
{
	char url[256];
	Slice text;
	const Slice tiers = be_get(top, "announce-list");
	if (tiers.p && tiers.p[0] == 'l') {
		size_t at = 1;
		Slice tier, item;
		while (be_next(tiers, &at, &tier)) {
			size_t in = 1;
			while (tier.p[0] == 'l' && be_next(tier, &in, &item))
				if (be_string(item, &text) && text.len < sizeof url) {
					slice_text(text, url, sizeof url);
					add_tracker(t, url);
				}
		}
	}
	if (be_string(be_get(top, "announce"), &text) && text.len < sizeof url) {
		slice_text(text, url, sizeof url);
		add_tracker(t, url);
	}
}

static int hex_value(int c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static void url_decode(const char *from, size_t n, char *out, size_t out_bytes)
{
	size_t w = 0;
	for (size_t i = 0; i < n && w + 1 < out_bytes; i++) {
		if (from[i] == '%' && i + 2 < n && hex_value((unsigned char)from[i + 1]) >= 0 && hex_value((unsigned char)from[i + 2]) >= 0) {
			out[w++] = (char)(hex_value((unsigned char)from[i + 1]) * 16 + hex_value((unsigned char)from[i + 2]));
			i += 2;
		} else {
			out[w++] = from[i] == '+' ? ' ' : from[i];
		}
	}
	out[w] = 0;
}

// A magnet link's hash, name and trackers (into t, if given).
static const char *take_magnet(const char *uri, uint8_t hash[20], char *name, size_t name_bytes, Torrent *t)
{
	if (strncasecmp(uri, "magnet:?", 8) || strlen(uri) >= TORRENT_MAGNET_MAX)
		return "That isn't a magnet link";
	bool have_hash = false;
	int trackers = 0;
	name[0] = 0;
	for (const char *p = uri + 8; *p;) {
		const size_t n = strcspn(p, "&");
		if (n > 12 && !strncasecmp(p, "xt=urn:btih:", 12)) {
			const char *const v = p + 12;
			const size_t length = n - 12;
			if (length == 40) {
				have_hash = true;
				for (int i = 0; i < 20; i++) {
					const int hi = hex_value((unsigned char)v[i * 2]), lo = hex_value((unsigned char)v[i * 2 + 1]);
					if (hi < 0 || lo < 0) {
						have_hash = false;
						break;
					}
					hash[i] = (uint8_t)(hi << 4 | lo);
				}
			} else if (length == 32) {
				// Base 32.
				uint32_t buffer = 0;
				int bits = 0, w = 0;
				have_hash = true;
				for (int i = 0; i < 32; i++) {
					const int c = toupper((unsigned char)v[i]);
					const int value = c >= 'A' && c <= 'Z' ? c - 'A' : c >= '2' && c <= '7' ? c - '2' + 26 : -1;
					if (value < 0) {
						have_hash = false;
						break;
					}
					buffer = buffer << 5 | (uint32_t)value;
					bits += 5;
					if (bits >= 8 && w < 20)
						hash[w++] = (uint8_t)(buffer >> (bits -= 8));
				}
			}
		} else if (n > 3 && !strncasecmp(p, "dn=", 3)) {
			url_decode(p + 3, n - 3, name, name_bytes);
		} else if (n > 3 && !strncasecmp(p, "tr=", 3)) {
			char url[256];
			url_decode(p + 3, n - 3, url, sizeof url);
			if (!strncasecmp(url, "udp://", 6) || !strncasecmp(url, "http://", 7)) {
				trackers++;
				if (t)
					add_tracker(t, url);
			}
		}
		p += n;
		p += *p == '&';
	}
	if (!have_hash)
		return "The magnet link has no hash this can use";
	(void)trackers;
	if (!name[0])
		snprintf(name, name_bytes, "Magnet link %02x%02x%02x%02x", hash[0], hash[1], hash[2], hash[3]);
	return NULL;
}

static void free_torrent(Torrent *t);

bool torrent_look(const uint8_t *data, size_t len, TorrentPreview *out, char *message, size_t message_bytes)
{
	const Slice top = len <= TORRENT_FILE_MAX ? be_whole(data, len) : (Slice){ NULL, 0 };
	const Slice info = be_get(top, "info");
	Torrent *const t = calloc(1, sizeof *t);
	if (!t) {
		snprintf(message, message_bytes, "Out of memory");
		return false;
	}
	const char *const problem = take_info(t, info);
	if (!problem) {
		memset(out, 0, sizeof *out);
		sha1(info.p, info.len, out->hash);
		snprintf(out->name, sizeof out->name, "%s", t->name);
		out->size = t->size;
		out->files = t->file_count;
	} else {
		snprintf(message, message_bytes, "%s", problem);
	}
	free_torrent(t);
	free(t);
	return !problem;
}

bool torrent_look_magnet(const char *uri, TorrentPreview *out, char *message, size_t message_bytes)
{
	memset(out, 0, sizeof *out);
	const char *const problem = take_magnet(uri, out->hash, out->name, sizeof out->name, NULL);
	out->magnet = true;
	if (problem)
		snprintf(message, message_bytes, "%s", problem);
	return !problem;
}

// ---- the files

static uint8_t *read_whole(const char *path, size_t max, size_t *len);

static void close_files(const Torrent *t)
{
	for (int i = 0; i < OPEN_FILES; i++)
		if (E.open[i].torrent && (!t || E.open[i].torrent == t)) {
			fsx_close(E.open[i].handle);
			E.open[i].torrent = NULL;
		}
}

static bool is_split(const Torrent *t, int file)
{
	return torrent_split_file(t->dir, t->files[file].path, t->files[file].length, t->split);
}

// How many files on the drive one of the torrent's is.
static int parts_of(const Torrent *t, int file)
{
	return is_split(t, file) ? (int)((t->files[file].length + TORRENT_PART - 1) / TORRENT_PART) : 1;
}

// What a file is saved as on the drive, without a split one's piece number.
static bool base_path(const Torrent *t, int file, char *out, size_t out_bytes)
{
	if (!fsx_join(out, out_bytes, t->dir, t->files[file].path))
		return false;
	// Downloads begun since names carry marks have it all in the file's path.
	if (t->marked || !is_split(t, file))
		return true;
	// Earlier ones cut a split file's long name here, with the file's number.
	char *const slash = strrchr(out, '/');
	if (!slash)
		return false;
	char *const name = slash + 1;
	const size_t n = strlen(name);
	// What is left of the name's 42 characters beside ".iso" and a piece's number of up to three digits.
	enum { STEM = FSX_NAME_MAX - 4 - 4 };
	if (n - 4 <= STEM)
		return true;
	char ending[8], number[12];
	memcpy(ending, name + n - 4, 5);
	const int digits = snprintf(number, sizeof number, "~%d", file);
	snprintf(name + STEM - digits, out_bytes - (size_t)(name + STEM - digits - out), "%s%s", number, ending);
	return true;
}

// Where part of a file is on the drive. A split one's pieces are name.iso.0, name.iso.1 and on (or .zip.0), which is
// what the installer reads.
static bool data_path(const Torrent *t, int file, int part, char *out, size_t out_bytes)
{
	if (!base_path(t, file, out, out_bytes))
		return false;
	if (!is_split(t, file))
		return true;
	const size_t n = strlen(out);
	return snprintf(out + n, out_bytes - n, ".%d", part) < (int)(out_bytes - n);
}

static FsxFile file_handle(Torrent *t, int file, int part, bool writable)
{
	int slot = 0;
	for (int i = 0; i < OPEN_FILES; i++) {
		if (E.open[i].torrent == t && E.open[i].file == file && E.open[i].part == part) {
			if (!writable || E.open[i].writable) {
				E.open[i].used = ++E.use_clock;
				return E.open[i].handle;
			}
			fsx_close(E.open[i].handle);
			E.open[i].torrent = NULL;
		}
		if (E.open[slot].torrent && (!E.open[i].torrent || E.open[i].used < E.open[slot].used))
			slot = i;
	}
	char path[FSX_PATH];
	if (!data_path(t, file, part, path, sizeof path))
		return FSX_NONE;
	if (writable)
		(void)fsx_make_parents(path);
	const FsxFile handle = fsx_open(path, writable ? FSX_WRITE : FSX_READ);
	if (handle == FSX_NONE)
		return FSX_NONE;
	if (E.open[slot].torrent)
		fsx_close(E.open[slot].handle);
	E.open[slot].torrent = t;
	E.open[slot].file = file;
	E.open[slot].part = part;
	E.open[slot].handle = handle;
	E.open[slot].writable = writable;
	E.open[slot].used = ++E.use_clock;
	return handle;
}

// Reads or writes the bytes at offset of the torrent as a whole, over the files they lie in.
static bool torrent_io(Torrent *t, uint64_t offset, uint8_t *buffer, size_t len, bool write)
{
	int first = 0, last = t->file_count - 1;
	while (first < last) {
		const int middle = (first + last + 1) / 2;
		if (t->files[middle].offset <= offset)
			first = middle;
		else
			last = middle - 1;
	}
	for (int i = first; len && i < t->file_count;) {
		const TFile *const f = &t->files[i];
		if (offset >= f->offset + f->length) {
			i++;
			continue;
		}
		uint64_t in = offset - f->offset;
		size_t take = f->length - in < len ? (size_t)(f->length - in) : len;
		// A split file's bytes are in the piece they fall in, and no further than its end.
		int part = 0;
		if (is_split(t, i)) {
			part = (int)(in / TORRENT_PART);
			in %= TORRENT_PART;
			if (TORRENT_PART - in < take)
				take = (size_t)(TORRENT_PART - in);
		}
		// What a piece holds of a file that isn't wanted is let go.
		if (!(write && t->wanted && !t->wanted[i])) {
			const FsxFile handle = file_handle(t, i, part, write);
			if (handle == FSX_NONE)
				return false;
			if (write ? !fsx_write(handle, in, buffer, take) : fsx_read(handle, in, buffer, take) != (int64_t)take)
				return false;
		}
		buffer += take;
		offset += take;
		len -= take;
	}
	return len == 0;
}

// The files that are empty are made too: nothing is ever written to them.
static void make_empty_files(Torrent *t)
{
	for (int i = 0; i < t->file_count; i++)
		if (!t->files[i].length && t->wanted[i])
			(void)file_handle(t, i, 0, true);
}

// ---- keeping them across restarts

// The console's drives take names of 42 characters: half the hash names the files, the whole of it is inside.
static void state_path(const Torrent *t, const char *ending, char *out, size_t out_bytes)
{
	char hex[41];
	hex_of(t->hash, hex);
	snprintf(out, out_bytes, "%s/%.32s.%s", E.state_dir, hex, ending);
}

static bool write_whole(const char *path, const void *a, size_t a_len, const void *b, size_t b_len)
{
	char part[TORRENT_DIR + 64];
	snprintf(part, sizeof part, "%s_", path);
	FILE *const f = fopen(part, "wb");
	if (!f)
		return false;
	bool ok = fwrite(a, 1, a_len, f) == a_len && (!b_len || fwrite(b, 1, b_len, f) == b_len);
	ok = fclose(f) == 0 && ok;
	// Onto the old one in one step where the drive takes it, so there is never a moment with neither.
	if (ok && rename(part, path) != 0) {
		(void)unlink(path);
		ok = rename(part, path) == 0;
	}
	if (!ok)
		(void)unlink(part);
	return ok;
}

static uint8_t *read_whole(const char *path, size_t max, size_t *len)
{
	FILE *const f = fopen(path, "rb");
	if (!f)
		return NULL;
	uint8_t *const data = malloc(max + 1);
	const size_t got = data ? fread(data, 1, max + 1, f) : 0;
	fclose(f);
	if (!data || got > max) {
		free(data);
		return NULL;
	}
	*len = got;
	return data;
}

// ---- names that no two downloads share

// A set of file paths, as 64-bit hashes of them without regard to capitals; 0 marks an empty slot.
typedef struct {
	uint64_t *slot;
	size_t mask;
} Names;

static uint64_t name_key(const char *path)
{
	uint64_t h = 14695981039346656037ULL;
	for (const char *p = path; *p; p++)
		h = (h ^ (uint64_t)tolower((unsigned char)*p)) * 1099511628211ULL;
	return h ? h : 1;
}

static bool names_make(Names *n, size_t count)
{
	size_t size = 16;
	while (size < count * 2)
		size *= 2;
	n->slot = calloc(size, sizeof *n->slot);
	n->mask = size - 1;
	return n->slot != NULL;
}

static void names_add(Names *n, const char *path)
{
	const uint64_t key = name_key(path);
	size_t i = (size_t)key & n->mask;
	while (n->slot[i] && n->slot[i] != key)
		i = (i + 1) & n->mask;
	n->slot[i] = key;
}

static bool names_have(const Names *n, const char *path)
{
	const uint64_t key = name_key(path);
	for (size_t i = (size_t)key & n->mask; n->slot[i]; i = (i + 1) & n->mask)
		if (n->slot[i] == key)
			return true;
	return false;
}

// The files of every other download in the list.
static bool names_of_others(const Torrent *t, Names *n)
{
	size_t count = 0;
	for (int k = 0; k < TORRENT_MAX; k++)
		if (E.torrents[k].used && &E.torrents[k] != t)
			count += (size_t)E.torrents[k].file_count;
	if (!names_make(n, count))
		return false;
	for (int k = 0; k < TORRENT_MAX; k++) {
		const Torrent *const o = &E.torrents[k];
		for (int i = 0; o->used && o != t && i < o->file_count; i++) {
			char path[FSX_PATH];
			if (base_path(o, i, path, sizeof path))
				names_add(n, path);
		}
	}
	return true;
}

// What removed downloads left on the drives is listed in kept.txt, a line each: the torrent's hash, a tab and the file's
// path without a piece number. So another torrent doesn't take such a name for its own and write over the file.
enum { KEPT_MAX = 4 * 1024 * 1024 };

static void kept_path(char *out, size_t out_bytes)
{
	snprintf(out, out_bytes, "%s/kept.txt", E.state_dir);
}

// The list as it is, ended with a 0; NULL if there is none.
static char *kept_read(size_t *len)
{
	char path[TORRENT_DIR + 64];
	kept_path(path, sizeof path);
	uint8_t *const data = read_whole(path, 2 * KEPT_MAX, len);
	if (data)
		data[*len] = 0;
	return (char *)data;
}

// Takes t's lines out of the list and, if its files are being kept, puts in those that are there; if the drive isn't to
// be looked at, those it wanted.
static void keep_names(const Torrent *t, bool keeping, bool look)
{
	size_t len = 0;
	char *const old = kept_read(&len);
	if (!old && !keeping)
		return;
	char path[TORRENT_DIR + 64], part[TORRENT_DIR + 72];
	kept_path(path, sizeof path);
	snprintf(part, sizeof part, "%s_", path);
	FILE *const f = fopen(part, "wb");
	if (!f) {
		free(old);
		return;
	}
	char hex[41];
	hex_of(t->hash, hex);
	for (size_t at = 0; old && at < len;) {
		const char *const end = memchr(old + at, '\n', len - at);
		if (!end)
			break;
		const size_t n = (size_t)(end - old) + 1 - at;
		// Past its size the oldest are forgotten.
		if (len - at <= KEPT_MAX && (n < 42 || memcmp(old + at, hex, 40)))
			(void)fwrite(old + at, 1, n, f);
		at += n;
	}
	for (int i = 0; keeping && i < t->file_count; i++) {
		char file[FSX_PATH], first[FSX_PATH];
		FsxInfo info;
		if (!base_path(t, i, file, sizeof file) || !data_path(t, i, 0, first, sizeof first))
			continue;
		if (look ? fsx_stat(first, &info) && !info.folder : t->wanted && t->wanted[i])
			fprintf(f, "%s\t%s\n", hex, file);
	}
	if (fclose(f) == 0) {
		if (rename(part, path) != 0) {
			(void)unlink(path);
			(void)rename(part, path);
		}
	} else {
		(void)unlink(part);
	}
	free(old);
}

// A file kept from other downloads; only whether it is listed, not whether it is still there.
static bool names_kept(const Torrent *t, Names *n)
{
	size_t len = 0, lines = 0;
	char *const text = kept_read(&len);
	for (size_t at = 0; text && at < len; at++)
		lines += text[at] == '\n';
	if (!names_make(n, lines)) {
		free(text);
		return false;
	}
	char hex[41];
	hex_of(t->hash, hex);
	for (char *line = text; line && *line;) {
		char *const end = strchr(line, '\n');
		if (!end)
			break;
		*end = 0;
		if (end - line > 41 && line[40] == '\t' && memcmp(line, hex, 40))
			names_add(n, line + 41);
		line = end + 1;
	}
	free(text);
	return true;
}

// The room a file's name has: what would be saved in pieces on its drive, whether splitting is on now or not, leaves
// four characters for a piece's number.
static size_t name_room(const Torrent *t, int file)
{
	return torrent_split_file(t->dir, t->files[file].path, t->files[file].length, true) ? FSX_NAME_MAX - 4 : FSX_NAME_MAX;
}

// The file's path with its name cut to leave room for "~" and six hex digits of mark before the ending.
static void marked_path(const Torrent *t, int file, uint32_t mark, char *out, size_t out_bytes)
{
	char cut[FSX_NAME_MAX + 1];
	(void)fsx_safe_name_max(t->files[file].name, cut, name_room(t, file) - 7);
	const char *dot = strrchr(cut, '.');
	if (!dot || strlen(dot) > 8)
		dot = cut + strlen(cut);
	const char *const path = t->files[file].path, *const slash = strrchr(path, '/');
	snprintf(out, out_bytes, "%.*s%.*s~%06X%s", slash ? (int)(slash - path) + 1 : 0, path, (int)(dot - cut), cut,
		(unsigned)(mark & 0xFFFFFF), dot);
}

// The drive is looked at only where the folder is there: most torrents start with none of theirs.
typedef struct {
	char folder[FSX_PATH];
	bool there;
} Seen;

static bool on_drive(Seen *seen, const char *path, FsxInfo *info)
{
	const char *const slash = strrchr(path, '/');
	const size_t n = slash ? (size_t)(slash - path) : 0;
	if (n && (strncmp(seen->folder, path, n) || seen->folder[n])) {
		memcpy(seen->folder, path, n);
		seen->folder[n] = 0;
		FsxInfo folder;
		seen->there = fsx_stat(seen->folder, &folder) && folder.folder;
	}
	return (!n || seen->there) && fsx_stat(path, info);
}

// Whether something other than this torrent goes by the name path, which file would be saved as.
static bool name_taken(const Torrent *t, int file, const char *path, const Names *others, const Names *kept, Seen *seen)
{
	char full[FSX_PATH], piece[FSX_PATH + 16];
	if (!fsx_join(full, sizeof full, t->dir, path))
		return false;
	if (names_have(others, full))
		return true;
	const bool split = name_room(t, file) < FSX_NAME_MAX;
	FsxInfo info;
	snprintf(piece, sizeof piece, "%s.0", full);
	if (names_have(kept, full) && (on_drive(seen, full, &info) || (split && on_drive(seen, piece, &info))))
		return true;
	if (split) {
		// A piece past this file's last is some longer file's.
		snprintf(piece, sizeof piece, "%s.%d", full, (int)((t->files[file].length + TORRENT_PART - 1) / TORRENT_PART));
		return on_drive(seen, piece, &info);
	}
	// So is a file longer than this one, or a folder.
	return on_drive(seen, full, &info) && (info.folder || info.size > t->files[file].length);
}

// Settles what each file of a torrent is saved as. A name that had to be cut carries a mark made from the torrent's hash
// and the file's number, so that no two torrents, and no two files of one, come to the same; so does a name that
// something else goes by already. saved: which carried a mark when this was settled before ('1' or '0' each), or NULL.
static bool name_files(Torrent *t, const char *saved)
{
	if (!t->marked)
		return true;
	Names others = { NULL, 0 }, kept = { NULL, 0 };
	Seen *const seen = calloc(1, sizeof *seen);
	uint32_t slots = 16;
	while (slots < (uint32_t)t->file_count * 2)
		slots *= 2;
	int *const set = calloc(slots, sizeof *set);
	bool ok = seen && set && (saved || (names_of_others(t, &others) && names_kept(t, &kept)));
	const uint32_t base = (uint32_t)t->hash[0] << 16 | (uint32_t)t->hash[1] << 8 | t->hash[2];
	for (int i = 0; ok && i < t->file_count; i++) {
		TFile *const f = &t->files[i];
		if (saved) {
			f->mark = saved[i] == '1';
		} else {
			char whole[FSX_NAME_MAX + 1], marked[360];
			const char *const slash = strrchr(f->path, '/');
			const size_t room = name_room(t, i);
			f->mark = fsx_safe_name_max(f->name, whole, room) || strlen(slash ? slash + 1 : f->path) > room;
			if (!f->mark) {
				// With a mark on the drive already, it was this torrent that put it there.
				marked_path(t, i, base + (uint32_t)i, marked, sizeof marked);
				char full[FSX_PATH], piece[FSX_PATH + 16];
				FsxInfo info;
				if (fsx_join(full, sizeof full, t->dir, marked)) {
					snprintf(piece, sizeof piece, "%s.0", full);
					f->mark = on_drive(seen, full, &info) || (room < FSX_NAME_MAX && on_drive(seen, piece, &info));
				}
				f->mark = f->mark || name_taken(t, i, f->path, &others, &kept, seen);
			}
		}
	}
	// The plain names first, then the marked ones, none like any other.
	for (int i = 0; ok && i < t->file_count; i++)
		if (!t->files[i].mark)
			*path_slot(set, slots - 1, t->files, t->files[i].path) = i + 1;
	for (int i = 0; ok && i < t->file_count; i++) {
		if (!t->files[i].mark)
			continue;
		char path[360];
		int *slot = NULL;
		for (uint32_t tries = 0; tries < 100 && (!slot || *slot); tries++) {
			marked_path(t, i, base + (uint32_t)i + tries * FILES_MAX, path, sizeof path);
			slot = path_slot(set, slots - 1, t->files, path);
		}
		char *const copy = *slot ? NULL : strdup(path);
		if (!copy) {
			ok = false;
			break;
		}
		free(t->files[i].path);
		t->files[i].path = copy;
		*slot = i + 1;
	}
	free(others.slot);
	free(kept.slot);
	free(set);
	free(seen);
	return ok;
}

static void save_state(Torrent *t)
{
	if (t->rechecking)
		return;
	char path[TORRENT_DIR + 64];
	state_path(t, "st", path, sizeof path);
	char hex[41];
	hex_of(t->hash, hex);
	const size_t cap = TORRENT_MAGNET_MAX + TORRENT_DIR + 2 * FILES_MAX + 300;
	char *const text = malloc(cap);
	if (!text)
		return;
	size_t n = (size_t)snprintf(text, cap, "MDT%d\n%s\n%s\n%d\n%llu\n%d %d\n", t->marked ? 3 : 2, hex, t->dir, t->paused,
		(unsigned long long)t->uploaded, t->choose, t->split);
	for (int f = 0; t->wanted && f < t->file_count; f++)
		text[n++] = t->wanted[f] ? '1' : '0';
	// Version 3 has a line more: which names carry a mark.
	if (t->marked) {
		text[n++] = '\n';
		for (int f = 0; f < t->file_count; f++)
			text[n++] = t->files[f].mark ? '1' : '0';
	}
	n += (size_t)snprintf(text + n, cap - n, "\n%s\n", t->magnet ? t->magnet : "");
	if (!write_whole(path, text, n, t->have, t->have ? (t->pieces + 7) / 8 : 0))
		say("torrent: can't save the state of %s", t->name);
	free(text);
	t->dirty = false;
}

// A .torrent file made from what is known: the trackers and the info dictionary.
static void save_metainfo(const Torrent *t)
{
	if (!t->info)
		return;
	const size_t cap = t->info_bytes + TRACKERS * 300 + 64;
	uint8_t *const out = malloc(cap);
	if (!out)
		return;
	size_t n = (size_t)snprintf((char *)out, cap, "d13:announce-listl");
	for (int i = 0; i < t->tracker_count; i++)
		n += (size_t)snprintf((char *)out + n, cap - n, "l%u:%se", (unsigned)strlen(t->trackers[i].url), t->trackers[i].url);
	n += (size_t)snprintf((char *)out + n, cap - n, "e4:info");
	memcpy(out + n, t->info, t->info_bytes);
	n += t->info_bytes;
	out[n++] = 'e';
	char path[TORRENT_DIR + 64];
	state_path(t, "tf", path, sizeof path);
	if (!write_whole(path, out, n, NULL, 0))
		say("torrent: can't save the torrent file of %s", t->name);
	free(out);
}

// ---- peers: leaving

static void drop_peer(Peer *p, bool failed);

static void drop_all_peers(Torrent *t)
{
	for (int i = 0; i < PEERS_ALL; i++)
		if (E.peers[i].stage && E.peers[i].torrent == t)
			drop_peer(&E.peers[i], false);
}

static void drop_pieces(Torrent *t)
{
	for (int i = 0; i < t->active_count; i++) {
		free(t->active[i].data);
		free(t->active[i].asked);
	}
	t->active_count = 0;
}

static void close_tracker(Tracker *k)
{
	if (k->fd >= 0)
		close(k->fd);
	k->fd = -1;
	k->stage = 0;
	free(k->answer);
	k->answer = NULL;
	k->answered = 0;
}

static void free_torrent(Torrent *t)
{
	if (t->used) {
		drop_all_peers(t);
		close_files(t);
		for (int i = 0; i < t->tracker_count; i++)
			close_tracker(&t->trackers[i]);
	}
	drop_pieces(t);
	free_files(t);
	free(t->info);
	free(t->have);
	free(t->todo);
	free(t->available);
	free(t->magnet);
	free(t->meta);
	free(t->meta_have);
	free(t->wanted);
	free(t->want);
	free(t->whole);
	memset(t, 0, sizeof *t);
}

static void fail_torrent(Torrent *t, const char *why)
{
	say("torrent: %s stopped: %s", t->name, why);
	drop_all_peers(t);
	drop_pieces(t);
	close_files(t);
	t->state = TORRENT_FAILED;
	snprintf(t->message, sizeof t->message, "%s", why);
}

static Torrent *find_torrent(const uint8_t hash[20])
{
	for (int i = 0; i < TORRENT_MAX; i++)
		if (E.torrents[i].used && !memcmp(E.torrents[i].hash, hash, 20))
			return &E.torrents[i];
	return NULL;
}

static Torrent *free_slot(void)
{
	for (int i = 0; i < TORRENT_MAX; i++)
		if (!E.torrents[i].used)
			return &E.torrents[i];
	return NULL;
}

// The bytes of piece i that belong to wanted files.
static uint32_t wanted_bytes(const Torrent *t, uint32_t i)
{
	const uint64_t start = (uint64_t)i * t->piece_bytes, end = start + piece_size(t, i);
	if (bit(t->whole, i))
		return (uint32_t)(end - start);
	int first = 0, last = t->file_count - 1;
	while (first < last) {
		const int middle = (first + last + 1) / 2;
		if (t->files[middle].offset <= start)
			first = middle;
		else
			last = middle - 1;
	}
	uint64_t total = 0;
	for (int f = first; f < t->file_count && t->files[f].offset < end; f++) {
		const uint64_t from = t->files[f].offset > start ? t->files[f].offset : start;
		const uint64_t to = t->files[f].offset + t->files[f].length < end ? t->files[f].offset + t->files[f].length : end;
		if (t->wanted[f] && to > from)
			total += to - from;
	}
	return (uint32_t)total;
}

static void count_had(Torrent *t)
{
	t->want_had = 0;
	t->done = 0;
	for (uint32_t i = 0; i < t->pieces; i++)
		if (bit(t->want, i) && bit(t->have, i)) {
			t->want_had++;
			t->done += wanted_bytes(t, i);
		}
}

// Takes a choice of files (a '1' or a '0' for each; NULL or "" for all), leaving out those the drive can't hold. False
// if nothing is left to download.
static bool apply_selection(Torrent *t, const char *select)
{
	const size_t bytes = (t->pieces + 7) / 8, chosen = select ? strlen(select) : 0;
	if (!t->wanted) {
		t->wanted = malloc((size_t)t->file_count);
		t->want = malloc(bytes);
		t->whole = malloc(bytes);
		if (!t->wanted || !t->want || !t->whole)
			return false;
	}
	memset(t->want, 0, bytes);
	memset(t->whole, 0xFF, bytes);
	t->wanted_size = 0;
	t->left_out = 0;
	for (int f = 0; f < t->file_count; f++) {
		const TFile *const file = &t->files[f];
		bool want = !chosen || (size_t)f >= chosen || select[f] == '1';
		if (want && torrent_too_big(t->dir, file->path, file->length, t->split)) {
			want = false;
			t->left_out++;
		}
		t->wanted[f] = want;
		if (want)
			t->wanted_size += file->length;
		if (!file->length)
			continue;
		const uint32_t first = (uint32_t)(file->offset / t->piece_bytes);
		const uint32_t last = (uint32_t)((file->offset + file->length - 1) / t->piece_bytes);
		for (uint32_t i = first; i <= last; i++) {
			if (want)
				bit_set(t->want, i);
			else
				t->whole[i / 8] &= (uint8_t)~(0x80 >> (i % 8));
		}
	}
	t->want_count = 0;
	for (uint32_t i = 0; i < t->pieces; i++)
		t->want_count += bit(t->want, i);
	count_had(t);
	if (t->left_out)
		snprintf(t->message, sizeof t->message, "%d file%s over 4 GB left out: the hard drive can't hold %s", t->left_out,
			t->left_out == 1 ? "" : "s", t->left_out == 1 ? "it" : "them");
	else
		t->message[0] = 0;
	return t->want_count > 0;
}

static const char NOTHING_WANTED[] = "Nothing to download: every file is left out, or too big for this drive";
// The screen shows this text itself (tr_status_text in apps_ui.h): change it there too.
static const char NOTHING_TICKED[] = "No files selected";

// A torrent with no file wanted: kept as it is and idle (nothing is fetched, written or passed on) until files are ticked. If
// the files were left out because the drive can't hold them, that is told as a failure instead.
static void hold_unwanted(Torrent *t)
{
	if (t->left_out) {
		fail_torrent(t, NOTHING_WANTED);
		return;
	}
	say("torrent: %s kept with no file ticked", t->name);
	drop_all_peers(t);
	drop_pieces(t);
	close_files(t);
	for (int j = 0; j < t->tracker_count; j++)
		close_tracker(&t->trackers[j]);
	t->paused = true;
	t->state = TORRENT_PAUSED;
	snprintf(t->message, sizeof t->message, "%s", NOTHING_TICKED);
}

static bool any_file_there(const Torrent *t)
{
	for (int i = 0; i < t->file_count; i++) {
		if (!t->wanted[i])
			continue;
		for (int part = 0; part < parts_of(t, i); part++) {
			char path[FSX_PATH];
			FsxInfo info;
			if (data_path(t, i, part, path, sizeof path) && fsx_stat(path, &info) && !info.folder && info.size)
				return true;
		}
	}
	return false;
}

// Pieces said to be there whose files aren't (or are too short) aren't.
static void trust_but_verify(Torrent *t)
{
	for (int f = 0; f < t->file_count; f++) {
		// A file not wanted isn't there to be looked at.
		if (!t->files[f].length || !t->wanted[f])
			continue;
		const uint32_t first = (uint32_t)(t->files[f].offset / t->piece_bytes);
		const uint32_t last = (uint32_t)((t->files[f].offset + t->files[f].length - 1) / t->piece_bytes);
		const bool split = is_split(t, f);
		// The file on the drive that was looked at last, and its length.
		int looked = -1;
		uint64_t there = 0;
		for (uint32_t i = first; i <= last; i++) {
			if (!bit(t->have, i))
				continue;
			const uint64_t start = (uint64_t)i * t->piece_bytes, end = start + piece_size(t, i);
			const uint64_t from = start > t->files[f].offset ? start - t->files[f].offset : 0;
			const uint64_t to = end - t->files[f].offset < t->files[f].length ? end - t->files[f].offset : t->files[f].length;
			// Every file on the drive the piece's bytes lie in reaches as far as they do.
			const int low = split ? (int)(from / TORRENT_PART) : 0, high = split ? (int)((to - 1) / TORRENT_PART) : 0;
			for (int part = low; part <= high; part++) {
				if (part != looked) {
					char path[FSX_PATH];
					FsxInfo info = { false, 0 };
					there = data_path(t, f, part, path, sizeof path) && fsx_stat(path, &info) ? info.size : 0;
					looked = part;
				}
				const uint64_t base = split ? (uint64_t)part * TORRENT_PART : 0;
				const uint64_t need = split && to > base + TORRENT_PART ? TORRENT_PART : to - base;
				if (there < need) {
					t->have[i / 8] &= (uint8_t)~(0x80 >> (i % 8));
					break;
				}
			}
		}
	}
}

// What comes after the details are known and the data there is counted.
static void ready(Torrent *t)
{
	count_had(t);
	if (t->paused) {
		t->state = TORRENT_PAUSED;
		return;
	}
	if (!t->want_count) {
		hold_unwanted(t);
		return;
	}
	if (t->want_had == t->want_count) {
		t->state = E.limits.ratio_tenths < 0 ? TORRENT_FINISHED : TORRENT_SEEDING;
		return;
	}
	uint64_t room = 0;
	if (fsx_free_bytes(t->dir, &room) && room < t->wanted_size - t->done) {
		char why[96];
		snprintf(why, sizeof why, "Not enough room: %llu MB are needed, %llu are free",
			(unsigned long long)((t->wanted_size - t->done) >> 20), (unsigned long long)(room >> 20));
		fail_torrent(t, why);
		return;
	}
	make_empty_files(t);
	t->state = TORRENT_QUEUED;
}

// Whether the drive the folder is on is there: a USB drive may be out, or its driver not loaded yet.
static bool drive_there(const char *dir)
{
	char root[TORRENT_DIR];
	snprintf(root, sizeof root, "%s", dir);
	char *const colon = strchr(root, ':');
	if (!colon)
		return true;
	colon[1] = '/';
	colon[2] = 0;
	FsxDir *const open_root = fsx_dir_open(root);
	fsx_dir_close(open_root);
	return open_root != NULL;
}

static const char NO_DRIVE[] = "The drive it is saved to isn't there: connect it, then resume";

static void start_check(Torrent *t)
{
	memset(t->have, 0, (t->pieces + 7) / 8);
	count_had(t);
	t->check_next = 0;
	t->check_done = 0;
	t->state = TORRENT_CHECKING;
}

static void add_torrent(const uint8_t *data, size_t len, const char *dir, const char *select)
{
	const Slice top = be_whole(data, len);
	const Slice info = be_get(top, "info");
	if (!info.p)
		return;
	uint8_t hash[20];
	sha1(info.p, info.len, hash);
	Torrent *t = find_torrent(hash);
	if (t)
		return;
	t = free_slot();
	if (!t)
		return;
	t->used = true;
	memcpy(t->hash, hash, 20);
	snprintf(t->dir, sizeof t->dir, "%s", dir);
	t->split = E.limits.split;
	t->marked = true;
	const char *problem = take_info(t, info);
	if (!problem && !name_files(t, NULL))
		problem = "Out of memory";
	if (problem) {
		say("torrent: refused: %s", problem);
		free_torrent(t);
		return;
	}
	take_trackers(t, top);
	const bool some = apply_selection(t, select);
	say("torrent: added %s, %llu of %llu bytes wanted in %d files, %d trackers, to %s", t->name,
		(unsigned long long)t->wanted_size, (unsigned long long)t->size, t->file_count, t->tracker_count, t->dir);
	if (!some)
		hold_unwanted(t);
	else if (any_file_there(t))
		start_check(t);
	else
		ready(t);
	save_metainfo(t);
	save_state(t);
}

static void add_magnet(const char *uri, const char *dir, bool choose)
{
	uint8_t hash[20];
	char name[TORRENT_NAME];
	if (take_magnet(uri, hash, name, sizeof name, NULL) || find_torrent(hash))
		return;
	Torrent *const t = free_slot();
	if (!t)
		return;
	t->used = true;
	memcpy(t->hash, hash, 20);
	snprintf(t->name, sizeof t->name, "%s", name);
	snprintf(t->dir, sizeof t->dir, "%s", dir);
	t->magnet = strdup(uri);
	t->choose = choose;
	t->split = E.limits.split;
	t->marked = true;
	(void)take_magnet(uri, hash, name, sizeof name, t);
	t->state = TORRENT_METADATA;
	say("torrent: added the magnet link of %s, %d trackers", t->name, t->tracker_count);
	save_state(t);
}

// The torrents saved by an earlier run.
static void load_all(void)
{
	FsxDir *const dir = fsx_dir_open(E.state_dir);
	if (!dir)
		return;
	char name[FSX_NAME];
	while (fsx_dir_next(dir, name)) {
		const size_t n = strlen(name);
		if (n != 35 || strcasecmp(name + 32, ".st"))
			continue;
		char path[TORRENT_DIR + FSX_NAME + 2];
		snprintf(path, sizeof path, "%s/%s", E.state_dir, name);
		size_t len = 0;
		uint8_t *const data = read_whole(path, 1024 * 1024, &len);
		Torrent *const t = free_slot();
		if (!data || !t || len < 5 || (memcmp(data, "MDT1\n", 5) && memcmp(data, "MDT2\n", 5) && memcmp(data, "MDT3\n", 5))) {
			free(data);
			continue;
		}
		const bool second = data[3] != '1', third = data[3] == '3';
		data[len] = 0;
		// The lines (hash, folder, paused, sent, then from version 2 whether to choose and the choice, in version 3 the
		// marked names, and the link), then the bits.
		char *line[8];
		const int need = third ? 8 : second ? 7 : 5;
		size_t at = 5;
		int lines = 0;
		while (lines < need && at < len) {
			uint8_t *const end = memchr(data + at, '\n', len - at);
			if (!end)
				break;
			*end = 0;
			line[lines++] = (char *)data + at;
			at = (size_t)(end - data) + 1;
		}
		if (lines < need || strlen(line[0]) != 40) {
			free(data);
			continue;
		}
		const char *const choice = second ? line[5] : "";
		const char *const link = line[need - 1];
		t->used = true;
		for (int i = 0; i < 20; i++)
			t->hash[i] = (uint8_t)(hex_value((unsigned char)line[0][i * 2]) << 4 | hex_value((unsigned char)line[0][i * 2 + 1]));
		snprintf(t->dir, sizeof t->dir, "%s", line[1]);
		t->paused = atoi(line[2]) != 0;
		t->uploaded = strtoull(line[3], NULL, 10);
		t->choose = second && atoi(line[4]) != 0;
		// After it on the same line, since big files have been splittable.
		const char *const split = second ? strchr(line[4], ' ') : NULL;
		t->split = split && atoi(split) != 0;
		t->marked = third;
		const char *const marks = third ? line[6] : "";
		char metainfo[TORRENT_DIR + 64];
		state_path(t, "tf", metainfo, sizeof metainfo);
		size_t meta_len = 0;
		uint8_t *const meta = read_whole(metainfo, METADATA_MAX + TRACKERS * 300 + 64, &meta_len);
		const Slice top = meta ? be_whole(meta, meta_len) : (Slice){ NULL, 0 };
		const Slice info = be_get(top, "info");
		if (info.p) {
			const char *problem = take_info(t, info);
			if (!problem && !name_files(t, strlen(marks) == (size_t)t->file_count ? marks : NULL))
				problem = "Out of memory";
			if (problem) {
				// Its files may not be named as they were saved: none are to be touched.
				free_files(t);
				snprintf(t->name, sizeof t->name, "%.40s", name);
				t->state = TORRENT_FAILED;
				snprintf(t->message, sizeof t->message, "%s", problem);
			} else {
				take_trackers(t, top);
				if (len - at == (t->pieces + 7) / 8)
					memcpy(t->have, data + at, len - at);
				(void)apply_selection(t, choice);
				if (t->choose) {
					t->state = t->paused ? TORRENT_PAUSED : TORRENT_CHOOSING;
				} else if (!drive_there(t->dir)) {
					// What was had is kept as it is: nothing can be looked at.
					t->no_drive = true;
					t->state = TORRENT_FAILED;
					snprintf(t->message, sizeof t->message, "%s", NO_DRIVE);
				} else {
					trust_but_verify(t);
					ready(t);
				}
			}
		} else if (link[0]) {
			uint8_t hash[20];
			t->magnet = strdup(link);
			(void)take_magnet(link, hash, t->name, sizeof t->name, t);
			t->state = t->paused ? TORRENT_PAUSED : TORRENT_METADATA;
		} else {
			free_torrent(t);
		}
		free(meta);
		free(data);
	}
	fsx_dir_close(dir);
}

static void remove_torrent(Torrent *t, bool delete_data)
{
	char path[TORRENT_DIR + 64];
	state_path(t, "st", path, sizeof path);
	(void)unlink(path);
	state_path(t, "tf", path, sizeof path);
	(void)unlink(path);
	drop_all_peers(t);
	close_files(t);
	// Another download going by one of these names keeps its file (only ones begun before names carried marks can).
	Names others = { NULL, 0 };
	const bool there = t->files && drive_there(t->dir);
	// What stays on the drive is remembered as this torrent's.
	if (t->files)
		keep_names(t, !delete_data || !there, there);
	if (delete_data && there && names_of_others(t, &others)) {
		for (int i = 0; i < t->file_count; i++) {
			char file[FSX_PATH] = "";
			// A file that wasn't chosen was never written: what is there by its name is the user's own.
			if (t->wanted && !t->wanted[i])
				continue;
			if (!base_path(t, i, file, sizeof file) || names_have(&others, file))
				continue;
			for (int part = 0; part < parts_of(t, i); part++) {
				if (data_path(t, i, part, file, sizeof file))
					(void)fsx_remove(file);
			}
			// The folders made for it, as far as they are left empty; never the one it was saved into.
			const size_t keep = strlen(t->dir);
			for (char *slash = strrchr(file, '/'); slash && (size_t)(slash - file) > keep; slash = strrchr(file, '/')) {
				*slash = 0;
				if (!fsx_remove(file))
					break;
			}
		}
	}
	free(others.slot);
	say("torrent: removed %s%s", t->name, delete_data ? " and its files" : "");
	free_torrent(t);
}

// ---- peers: sending

static bool queue_bytes(Peer *p, const void *data, size_t n)
{
	if (p->out_sent == p->out_len)
		p->out_sent = p->out_len = 0;
	if (p->out_len + n > SEND_BYTES) {
		memmove(p->out, p->out + p->out_sent, p->out_len - p->out_sent);
		p->out_len -= p->out_sent;
		p->out_sent = 0;
		if (p->out_len + n > SEND_BYTES)
			return false;
	}
	memcpy(p->out + p->out_len, data, n);
	p->out_len += n;
	return true;
}

static bool queue_message(Peer *p, int id, const void *payload, size_t n)
{
	uint8_t head[5];
	if (p->out_len - p->out_sent + 5 + n > SEND_BYTES)
		return false;
	put32(head, (uint32_t)n + 1);
	head[4] = (uint8_t)id;
	return queue_bytes(p, head, 5) && (!n || queue_bytes(p, payload, n));
}

static void queue_three(Peer *p, int id, uint32_t a, uint32_t b, uint32_t c)
{
	uint8_t payload[12];
	put32(payload, a);
	put32(payload + 4, b);
	put32(payload + 8, c);
	(void)queue_message(p, id, payload, sizeof payload);
}

static void send_handshake(Peer *p)
{
	uint8_t h[68] = { 19 };
	memcpy(h + 1, "BitTorrent protocol", 19);
	// The extension protocol.
	h[25] = 0x10;
	memcpy(h + 28, p->torrent->hash, 20);
	memcpy(h + 48, E.peer_id, 20);
	(void)queue_bytes(p, h, sizeof h);
}

// After both handshakes: our extensions, and what we have.
static void send_greeting(Peer *p)
{
	const Torrent *const t = p->torrent;
	if (p->extended) {
		char text[160];
		uint8_t payload[180] = { 0 };
		int n = snprintf(text, sizeof text, "d1:md11:ut_metadatai%dee", OUR_METADATA_ID);
		if (t->info)
			n += snprintf(text + n, sizeof text - (size_t)n, "13:metadata_sizei%ue", (unsigned)t->info_bytes);
		n += snprintf(text + n, sizeof text - (size_t)n, "4:reqqi500e1:v9:Metrodashe");
		memcpy(payload + 1, text, (size_t)n);
		(void)queue_message(p, MSG_EXTENDED, payload, (size_t)n + 1);
	}
	if (t->info && t->want_had && (t->pieces + 7) / 8 + 5 < SEND_BYTES / 2) {
		static uint8_t give[SEND_BYTES / 2];
		for (uint32_t i = 0; i < (t->pieces + 7) / 8; i++)
			give[i] = t->have[i] & t->whole[i];
		(void)queue_message(p, MSG_BITFIELD, give, (t->pieces + 7) / 8);
	}
}

// ---- pieces

static Piece *active_piece(Torrent *t, int index)
{
	for (int i = 0; i < t->active_count; i++)
		if (t->active[i].index == index)
			return &t->active[i];
	return NULL;
}

static void forget_requests(Peer *p)
{
	for (int i = 0; i < p->asked_count; i++) {
		Piece *const piece = active_piece(p->torrent, p->asked[i].piece);
		if (piece && p->asked[i].block < piece->blocks && piece->asked[p->asked[i].block] != 0xFF && piece->asked[p->asked[i].block])
			piece->asked[p->asked[i].block]--;
	}
	p->asked_count = 0;
}

static void drop_peer(Peer *p, bool failed)
{
	Torrent *const t = p->torrent;
	forget_requests(p);
	if (p->address >= 0 && p->address < t->address_count) {
		Address *const a = &t->addresses[p->address];
		a->in_use = false;
		if (failed && a->failures < 200)
			a->failures++;
		// A peer that failed is tried again much later; one that merely left, in a while.
		a->next_ms = E.now + (failed ? 120000u * a->failures : 60000u);
	}
	if (p->bits && t->available)
		for (uint32_t i = 0; i < t->pieces; i++) {
			if (!p->bits[i / 8]) {
				i |= 7;
				continue;
			}
			if (bit(p->bits, i) && t->available[i])
				t->available[i]--;
		}
	close(p->fd);
	free(p->in);
	free(p->out);
	free(p->bits);
	t->peer_count--;
	memset(p, 0, sizeof *p);
}

static void finish_torrent(Torrent *t)
{
	say("torrent: %s is downloaded", t->name);
	close_files(t);
	t->state = E.limits.ratio_tenths < 0 ? TORRENT_FINISHED : TORRENT_SEEDING;
	t->completed_pending = true;
	for (int i = 0; i < t->tracker_count; i++)
		t->trackers[i].next_ms = E.now;
	// Peers that have it all too are no use to each other any more.
	for (int i = 0; i < PEERS_ALL; i++) {
		Peer *const p = &E.peers[i];
		if (p->stage && p->torrent == t && (t->state == TORRENT_FINISHED || !p->they_interested))
			drop_peer(p, false);
	}
	save_state(t);
}

static void piece_complete(Torrent *t, Piece *piece)
{
	uint8_t digest[20];
	sha1(piece->data, piece->bytes, digest);
	const int index = piece->index;
	const uint32_t from = piece->from;
	const bool good = !memcmp(digest, t->hashes + (size_t)index * 20, 20);
	bool written = false;
	if (good)
		written = torrent_io(t, (uint64_t)index * t->piece_bytes, piece->data, piece->bytes, true);
	// Out of the list; requests for it still out are answered into nothing.
	free(piece->data);
	free(piece->asked);
	*piece = t->active[--t->active_count];
	for (int i = 0; i < PEERS_ALL; i++) {
		Peer *const p = &E.peers[i];
		if (!p->stage || p->torrent != t)
			continue;
		for (int k = p->asked_count - 1; k >= 0; k--)
			if (p->asked[k].piece == index)
				p->asked[k] = p->asked[--p->asked_count];
	}
	if (!good) {
		say("torrent: a piece of %s came wrong and is fetched again", t->name);
		for (int i = 0; i < PEERS_ALL; i++) {
			Peer *const p = &E.peers[i];
			if (p->stage && p->torrent == t && p->ip == from && ++p->bad_pieces >= 3)
				drop_peer(p, true);
		}
		return;
	}
	if (!written) {
		uint64_t room = 0;
		const bool full = fsx_free_bytes(t->dir, &room) && room < piece_size(t, (uint32_t)index);
		fail_torrent(t, full ? "The drive is full" : "Writing failed (a FAT drive can't hold a file over 4 GB)");
		return;
	}
	bit_set(t->have, (uint32_t)index);
	if (bit(t->want, (uint32_t)index)) {
		t->want_had++;
		t->done += wanted_bytes(t, (uint32_t)index);
	}
	t->dirty = true;
	for (int i = 0; i < PEERS_ALL; i++) {
		Peer *const p = &E.peers[i];
		if (p->stage == 3 && p->torrent == t && bit(t->whole, (uint32_t)index)) {
			uint8_t payload[4];
			put32(payload, (uint32_t)index);
			(void)queue_message(p, MSG_HAVE, payload, 4);
		}
	}
	if (t->want_had == t->want_count)
		finish_torrent(t);
}

static bool peer_asked(const Peer *p, int piece, uint32_t block)
{
	for (int i = 0; i < p->asked_count; i++)
		if (p->asked[i].piece == piece && p->asked[i].block == block)
			return true;
	return false;
}

static void ask_block(Peer *p, Piece *piece, uint32_t block)
{
	const uint32_t begin = block * BLOCK, length = piece->bytes - begin < BLOCK ? piece->bytes - begin : BLOCK;
	queue_three(p, MSG_REQUEST, (uint32_t)piece->index, begin, length);
	p->asked[p->asked_count].piece = piece->index;
	p->asked[p->asked_count].block = block;
	p->asked[p->asked_count].when = E.now;
	p->asked_count++;
	if (piece->asked[block] < 200)
		piece->asked[block]++;
}

enum { TODO_BYTES = 64 };

static void note_todo(Torrent *t)
{
	if (!t->have || !t->want || !t->pieces)
		return;
	const uint32_t bytes = (t->pieces + 7) / 8, stretches = (bytes + TODO_BYTES - 1) / TODO_BYTES;
	if (!t->todo)
		t->todo = malloc(stretches);
	if (!t->todo)
		return;
	for (uint32_t s = 0; s < stretches; s++) {
		uint8_t any = 0;
		for (uint32_t at = s * TODO_BYTES; at < (s + 1) * TODO_BYTES && at < bytes; at++)
			any |= (uint8_t)(t->want[at] & ~t->have[at]);
		t->todo[s] = any != 0;
	}
}

// The first byte of the bitfield from at on that is in a stretch worth looking at; bytes if there is none.
static uint32_t next_todo(const Torrent *t, uint32_t at, uint32_t bytes)
{
	if (t->todo)
		while (at < bytes && !t->todo[at / TODO_BYTES])
			at = (at / TODO_BYTES + 1) * TODO_BYTES;
	return at < bytes ? at : bytes;
}

// The first of the pieces this peer has that we neither have nor are fetching. In order, and not the rarest first: the
// console's drives would have to fill a file out up to wherever its first piece landed.
static Piece *new_piece(Torrent *t, const Peer *p)
{
	if (t->active_count >= t->active_limit)
		return NULL;
	if (t->active_count) {
		uint64_t held = piece_size(t, 0);
		for (int k = 0; k < TORRENT_MAX; k++)
			for (int i = 0; E.torrents[k].used && i < E.torrents[k].active_count; i++)
				held += E.torrents[k].active[i].bytes;
		if (held > PIECE_BUDGET)
			return NULL;
	}
	int best = -1;
	// Eight at a time past those with nothing to fetch: a huge torrent has hundreds of thousands.
	const uint32_t bytes = (t->pieces + 7) / 8;
	for (uint32_t at = next_todo(t, 0, bytes); at < bytes && best < 0; at = next_todo(t, at + 1, bytes)) {
		if (!(p->bits[at] & t->want[at] & ~t->have[at]))
			continue;
		for (uint32_t i = at * 8; i < at * 8 + 8 && i < t->pieces && best < 0; i++)
			if (bit(t->want, i) && !bit(t->have, i) && bit(p->bits, i) && !active_piece(t, (int)i))
				best = (int)i;
	}
	if (best < 0)
		return NULL;
	Piece *const piece = &t->active[t->active_count];
	memset(piece, 0, sizeof *piece);
	piece->index = best;
	piece->bytes = piece_size(t, (uint32_t)best);
	piece->blocks = (piece->bytes + BLOCK - 1) / BLOCK;
	piece->data = malloc(piece->bytes);
	piece->asked = calloc(piece->blocks, 1);
	if (!piece->data || !piece->asked) {
		free(piece->data);
		free(piece->asked);
		return NULL;
	}
	t->active_count++;
	return piece;
}

static void fill_requests(Peer *p)
{
	Torrent *const t = p->torrent;
	if (p->stage != 3 || t->state != TORRENT_DOWNLOADING || !p->bits)
		return;
	bool wants = false;
	for (int i = 0; i < t->active_count && !wants; i++)
		wants = bit(p->bits, (uint32_t)t->active[i].index);
	const uint32_t bytes = (t->pieces + 7) / 8;
	for (uint32_t i = next_todo(t, 0, bytes); i < bytes && !wants; i = next_todo(t, i + 1, bytes))
		wants = (p->bits[i] & t->want[i] & ~t->have[i]) != 0;
	if (wants != p->we_interested) {
		p->we_interested = wants;
		(void)queue_message(p, wants ? MSG_INTERESTED : MSG_NOT_INTERESTED, NULL, 0);
	}
	if (!wants || p->choking_us)
		return;
	// As many as fill about a second at its rate.
	int depth = (int)(p->down_rate / BLOCK) + 8;
	depth = depth > PIPELINE ? PIPELINE : depth;
	// First the pieces already begun, then new ones.
	for (int i = 0; i < t->active_count && p->asked_count < depth; i++) {
		Piece *const piece = &t->active[i];
		if (!bit(p->bits, (uint32_t)piece->index))
			continue;
		for (uint32_t b = 0; b < piece->blocks && p->asked_count < depth; b++)
			if (!piece->asked[b])
				ask_block(p, piece, b);
	}
	while (p->asked_count < depth) {
		Piece *const piece = new_piece(t, p);
		if (!piece)
			break;
		for (uint32_t b = 0; b < piece->blocks && p->asked_count < depth; b++)
			ask_block(p, piece, b);
	}
	// Near the end: what is still out with others is asked of this one too.
	if (p->asked_count < 4 && t->want_count - t->want_had <= (uint32_t)t->active_count) {
		for (int i = 0; i < t->active_count && p->asked_count < 8; i++) {
			Piece *const piece = &t->active[i];
			if (!bit(p->bits, (uint32_t)piece->index))
				continue;
			for (uint32_t b = 0; b < piece->blocks && p->asked_count < 8; b++)
				if (piece->asked[b] != 0xFF && piece->asked[b] < 3 && !peer_asked(p, piece->index, b))
					ask_block(p, piece, b);
		}
	}
}

static void took_block(Peer *p, uint32_t index, uint32_t begin, const uint8_t *data, uint32_t length)
{
	Torrent *const t = p->torrent;
	if (begin % BLOCK)
		return;
	const uint32_t block = begin / BLOCK;
	for (int i = 0; i < p->asked_count; i++)
		if (p->asked[i].piece == (int)index && p->asked[i].block == block) {
			p->asked[i] = p->asked[--p->asked_count];
			break;
		}
	p->last_block_ms = E.now;
	Piece *const piece = active_piece(t, (int)index);
	if (!piece || block >= piece->blocks || piece->asked[block] == 0xFF)
		return;
	const uint32_t expected = piece->bytes - begin < BLOCK ? piece->bytes - begin : BLOCK;
	if (length != expected)
		return;
	memcpy(piece->data + begin, data, length);
	piece->asked[block] = 0xFF;
	piece->from = p->ip;
	piece->received++;
	t->down_window += length;
	p->down_window += length;
	// Others asked for the same block needn't send it.
	for (int i = 0; i < PEERS_ALL; i++) {
		Peer *const other = &E.peers[i];
		if (other == p || !other->stage || other->torrent != t)
			continue;
		for (int k = other->asked_count - 1; k >= 0; k--)
			if (other->asked[k].piece == (int)index && other->asked[k].block == block) {
				queue_three(other, MSG_CANCEL, index, begin, length);
				other->asked[k] = other->asked[--other->asked_count];
			}
	}
	if (piece->received == piece->blocks)
		piece_complete(t, piece);
}

// ---- a magnet link's details, from its peers

static void ask_metadata(Peer *p)
{
	Torrent *const t = p->torrent;
	if (t->state != TORRENT_METADATA || !p->metadata_id || !t->meta)
		return;
	const int pieces = (int)((t->meta_bytes + METADATA_PIECE - 1) / METADATA_PIECE);
	// One at a time from each peer, the first still missing from a chance place.
	const int start = (int)(random32() % (uint32_t)pieces);
	for (int n = 0; n < pieces; n++) {
		const int i = (start + n) % pieces;
		if (t->meta_have[i])
			continue;
		char text[64];
		uint8_t payload[80];
		const int len = snprintf(text, sizeof text, "d8:msg_typei0e5:piecei%dee", i);
		payload[0] = (uint8_t)p->metadata_id;
		memcpy(payload + 1, text, (size_t)len);
		(void)queue_message(p, MSG_EXTENDED, payload, (size_t)len + 1);
		p->metadata_asked = i + 1;
		p->last_block_ms = E.now;
		return;
	}
}

static void metadata_whole(Torrent *t)
{
	uint8_t digest[20];
	sha1(t->meta, t->meta_bytes, digest);
	const Slice info = be_whole(t->meta, t->meta_bytes);
	if (memcmp(digest, t->hash, 20) || info.len != t->meta_bytes) {
		say("torrent: the details of %s came wrong", t->name);
		memset(t->meta_have, 0, (t->meta_bytes + METADATA_PIECE - 1) / METADATA_PIECE);
		return;
	}
	// The peers are let go: they were greeted without the pieces, and come back knowing them.
	drop_all_peers(t);
	for (int i = 0; i < t->address_count; i++)
		t->addresses[i].next_ms = E.now;
	const char *problem = take_info(t, info);
	if (!problem && !name_files(t, NULL))
		problem = "Out of memory";
	free(t->meta);
	free(t->meta_have);
	t->meta = t->meta_have = NULL;
	free(t->magnet);
	t->magnet = NULL;
	if (problem) {
		fail_torrent(t, problem);
		free_files(t);
		return;
	}
	say("torrent: the details of %s are in: %llu bytes in %d files", t->name, (unsigned long long)t->size, t->file_count);
	save_metainfo(t);
	const bool some = apply_selection(t, NULL);
	if (t->choose) {
		// The files are shown before anything is fetched.
		t->state = TORRENT_CHOOSING;
	} else if (!some) {
		hold_unwanted(t);
	} else if (any_file_there(t)) {
		start_check(t);
	} else {
		ready(t);
	}
	save_state(t);
}

static void extended_message(Peer *p, const uint8_t *data, size_t len)
{
	Torrent *const t = p->torrent;
	if (len < 1)
		return;
	const int id = data[0];
	const Slice dict = be_whole(data + 1, len - 1);
	if (!dict.p)
		return;
	int64_t value = 0;
	if (id == 0) {
		if (be_get_int(be_get(dict, "m"), "ut_metadata", &value) && value > 0 && value < 256)
			p->metadata_id = (int)value;
		if (t->state == TORRENT_METADATA && p->metadata_id && be_get_int(dict, "metadata_size", &value) && value > 0 &&
			value <= METADATA_MAX) {
			if (!t->meta) {
				t->meta_bytes = (size_t)value;
				t->meta = malloc(t->meta_bytes);
				t->meta_have = calloc((t->meta_bytes + METADATA_PIECE - 1) / METADATA_PIECE, 1);
				if (!t->meta || !t->meta_have) {
					fail_torrent(t, "Out of memory");
					return;
				}
			}
			if ((size_t)value == t->meta_bytes)
				ask_metadata(p);
		}
		return;
	}
	if (id != OUR_METADATA_ID)
		return;
	int64_t type = -1, index = -1;
	if (!be_get_int(dict, "msg_type", &type) || !be_get_int(dict, "piece", &index) || index < 0)
		return;
	if (type == 0 && p->metadata_id) {
		// Asked for a piece of the details.
		if (!t->info || (uint64_t)index * METADATA_PIECE >= t->info_bytes)
			return;
		const size_t at = (size_t)index * METADATA_PIECE;
		const size_t n = t->info_bytes - at < METADATA_PIECE ? t->info_bytes - at : METADATA_PIECE;
		static uint8_t payload[METADATA_PIECE + 128];
		payload[0] = (uint8_t)p->metadata_id;
		const int head = snprintf((char *)payload + 1, 100, "d8:msg_typei1e5:piecei%de10:total_sizei%uee", (int)index,
			(unsigned)t->info_bytes);
		memcpy(payload + 1 + head, t->info + at, n);
		(void)queue_message(p, MSG_EXTENDED, payload, 1 + (size_t)head + n);
	} else if (type == 1 && t->state == TORRENT_METADATA && t->meta) {
		// Checked before multiplying: a peer's huge number would wrap round in 32 bits and pass.
		if ((uint64_t)index >= (t->meta_bytes + METADATA_PIECE - 1) / METADATA_PIECE)
			return;
		const size_t at = (size_t)index * METADATA_PIECE;
		const size_t n = t->meta_bytes - at < METADATA_PIECE ? t->meta_bytes - at : METADATA_PIECE;
		const uint8_t *const bytes = dict.p + dict.len;
		if ((size_t)(data + len - bytes) != n)
			return;
		memcpy(t->meta + at, bytes, n);
		t->meta_have[index] = 1;
		p->metadata_asked = 0;
		bool all = true;
		for (size_t i = 0; i < (t->meta_bytes + METADATA_PIECE - 1) / METADATA_PIECE; i++)
			all = all && t->meta_have[i];
		if (all)
			metadata_whole(t);
		else
			ask_metadata(p);
	}
}

// ---- peers: what they say

// One message; false if the peer is to be dropped. The peer may be gone afterwards (stage 0).
static bool peer_message(Peer *p, int id, const uint8_t *data, size_t len)
{
	Torrent *const t = p->torrent;
	const bool known = t->info != NULL;
	switch (id) {
	case MSG_CHOKE:
		p->choking_us = true;
		forget_requests(p);
		return true;
	case MSG_UNCHOKE:
		p->choking_us = false;
		p->last_block_ms = E.now;
		return true;
	case MSG_INTERESTED: {
		p->they_interested = true;
		// With room, answered at once and not at the next look.
		int open = 0;
		for (int i = 0; i < PEERS_ALL; i++)
			open += E.peers[i].stage == 3 && E.peers[i].torrent == t && !E.peers[i].we_choke;
		if (open < UNCHOKED && p->we_choke && (t->state == TORRENT_SEEDING || t->state == TORRENT_DOWNLOADING)) {
			p->we_choke = false;
			(void)queue_message(p, MSG_UNCHOKE, NULL, 0);
		}
		return true;
	}
	case MSG_NOT_INTERESTED:
		p->they_interested = false;
		return true;
	case MSG_HAVE:
		if (len != 4)
			return false;
		if (known && p->bits) {
			const uint32_t i = get32(data);
			if (i >= t->pieces)
				return false;
			if (!bit(p->bits, i)) {
				bit_set(p->bits, i);
				t->available[i]++;
			}
		}
		return true;
	case MSG_BITFIELD:
		if (known && p->bits) {
			if (len != (t->pieces + 7) / 8)
				return false;
			for (uint32_t i = 0; i < t->pieces; i++)
				if ((data[i / 8] & (0x80 >> (i % 8))) && !bit(p->bits, i)) {
					bit_set(p->bits, i);
					t->available[i]++;
				}
		}
		return true;
	case MSG_REQUEST: {
		if (len != 12)
			return false;
		const uint32_t i = get32(data), begin = get32(data + 4), n = get32(data + 8);
		if (known && !p->we_choke && i < t->pieces && bit(t->have, i) && bit(t->whole, i) && n && n <= BLOCK && begin < piece_size(t, i) &&
			n <= piece_size(t, i) - begin && p->wanted_count < UPLOADS_QUEUED) {
			p->wanted[p->wanted_count].piece = i;
			p->wanted[p->wanted_count].begin = begin;
			p->wanted[p->wanted_count].length = n;
			p->wanted_count++;
		}
		return true;
	}
	case MSG_CANCEL:
		if (len != 12)
			return false;
		for (int k = p->wanted_count - 1; k >= 0; k--)
			if (p->wanted[k].piece == get32(data) && p->wanted[k].begin == get32(data + 4))
				p->wanted[k] = p->wanted[--p->wanted_count];
		return true;
	case MSG_PIECE:
		if (len < 9 || len > BLOCK + 8)
			return false;
		if (known && t->state == TORRENT_DOWNLOADING)
			took_block(p, get32(data), get32(data + 4), data + 8, (uint32_t)len - 8);
		return true;
	case MSG_EXTENDED:
		extended_message(p, data, len);
		return true;
	default:
		return true;
	}
}

// Takes what has arrived apart.
static void peer_input(Peer *p)
{
	size_t at = 0;
	if (p->stage == 2) {
		if (p->in_len < 68)
			return;
		const uint8_t *const h = p->in;
		if (h[0] != 19 || memcmp(h + 1, "BitTorrent protocol", 19) || !memcmp(h + 48, E.peer_id, 20)) {
			drop_peer(p, true);
			return;
		}
		if (memcmp(h + 28, p->torrent->hash, 20)) {
			drop_peer(p, true);
			return;
		}
		p->extended = h[25] & 0x10;
		if (p->incoming)
			send_handshake(p);
		p->stage = 3;
		send_greeting(p);
		if (p->address >= 0)
			p->torrent->addresses[p->address].failures = 0;
		at = 68;
	}
	while (p->stage == 3 && p->in_len - at >= 4) {
		const uint32_t length = get32(p->in + at);
		if (length > p->in_cap - 4) {
			drop_peer(p, true);
			return;
		}
		if (p->in_len - at - 4 < length)
			break;
		if (length && !peer_message(p, p->in[at + 4], p->in + at + 5, length - 1)) {
			drop_peer(p, true);
			return;
		}
		// The message may have ended the connection.
		if (p->stage != 3)
			return;
		at += 4 + length;
	}
	memmove(p->in, p->in + at, p->in_len - at);
	p->in_len -= at;
}

static bool set_nonblocking(int fd)
{
	const int flags = fcntl(fd, F_GETFL, 0);
	return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static Peer *free_peer(void)
{
	for (int i = 0; i < PEERS_ALL; i++)
		if (!E.peers[i].stage)
			return &E.peers[i];
	return NULL;
}

// A connection's own memory; the socket is closed if there isn't any.
static bool start_peer(Peer *p, Torrent *t, int fd)
{
	memset(p, 0, sizeof *p);
	p->in_cap = RECEIVE_BYTES;
	const size_t bitfield = t->pieces ? (t->pieces + 7) / 8 + 16 : 0;
	if (bitfield > p->in_cap)
		p->in_cap = bitfield;
	p->in = malloc(p->in_cap);
	p->out = malloc(SEND_BYTES);
	p->bits = t->pieces ? calloc((t->pieces + 7) / 8, 1) : NULL;
	if (!p->in || !p->out || (t->pieces && !p->bits)) {
		free(p->in);
		free(p->out);
		free(p->bits);
		memset(p, 0, sizeof *p);
		close(fd);
		return false;
	}
	p->fd = fd;
	p->torrent = t;
	p->address = -1;
	p->choking_us = p->we_choke = true;
	p->since_ms = p->last_in_ms = p->last_out_ms = p->last_block_ms = E.now;
	t->peer_count++;
	return true;
}

static void add_address(Torrent *t, uint32_t ip, uint16_t port)
{
	// Not one that can't be a peer.
	if (!port || !ip || ip >> 24 >= 224)
		return;
	for (int i = 0; i < t->address_count; i++)
		if (t->addresses[i].ip == ip && t->addresses[i].port == port)
			return;
	int slot = t->address_count;
	if (slot >= ADDRESSES) {
		// Full: one that kept failing makes way.
		for (slot = 0; slot < ADDRESSES; slot++)
			if (!t->addresses[slot].in_use && t->addresses[slot].failures >= 2)
				break;
		if (slot == ADDRESSES)
			return;
	} else {
		t->address_count++;
	}
	t->addresses[slot] = (Address){ ip, port, 0, false, 0 };
}

static bool wants_peers(const Torrent *t)
{
	return t->state == TORRENT_DOWNLOADING || t->state == TORRENT_METADATA;
}

static void connect_peers(void)
{
	static int turn;
	// A few new ones at a time.
	for (int made = 0, n = 0; n < TORRENT_MAX && made < 4; n++) {
		Torrent *const t = &E.torrents[(turn + n) % TORRENT_MAX];
		if (!t->used || (!wants_peers(t) && t->state != TORRENT_SEEDING))
			continue;
		int connecting = 0;
		for (int i = 0; i < PEERS_ALL; i++)
			connecting += E.peers[i].stage == 1 && E.peers[i].torrent == t;
		for (int i = 0; i < t->address_count && made < 4 && connecting < 12 && t->peer_count < PEERS_PER_TORRENT; i++) {
			Address *const a = &t->addresses[i];
			if (a->in_use || a->next_ms > E.now || a->failures >= 4)
				continue;
			Peer *const p = free_peer();
			if (!p)
				return;
			const int fd = socket(AF_INET, SOCK_STREAM, 0);
			if (fd < 0)
				return;
			if (!set_nonblocking(fd)) {
				close(fd);
				return;
			}
			struct sockaddr_in to;
			memset(&to, 0, sizeof to);
			to.sin_family = AF_INET;
			to.sin_port = htons(a->port);
			to.sin_addr.s_addr = htonl(a->ip);
			if (connect(fd, (struct sockaddr *)&to, sizeof to) != 0 && errno != EINPROGRESS) {
				close(fd);
				a->failures++;
				a->next_ms = E.now + 120000;
				continue;
			}
			if (!start_peer(p, t, fd))
				return;
			p->address = i;
			p->ip = a->ip;
			p->stage = 1;
			a->in_use = true;
			made++;
			connecting++;
		}
	}
	turn++;
}

static void take_incoming(void)
{
	struct sockaddr_in from;
	socklen_t length = sizeof from;
	const int fd = accept(E.listener, (struct sockaddr *)&from, &length);
	if (fd < 0)
		return;
	// Whose it is shows in the handshake.
	uint8_t hash_peek[68];
	(void)fcntl(fd, F_SETFL, 0);
	const struct timeval timeout = { .tv_sec = 0, .tv_usec = 200000 };
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
	size_t got = 0;
	while (got < sizeof hash_peek) {
		const ssize_t n = recv(fd, hash_peek + got, sizeof hash_peek - got, 0);
		if (n <= 0)
			break;
		got += (size_t)n;
	}
	Torrent *const t = got == sizeof hash_peek ? find_torrent(hash_peek + 28) : NULL;
	Peer *const p = free_peer();
	if (!t || !p || t->peer_count >= PEERS_PER_TORRENT ||
		(t->state != TORRENT_DOWNLOADING && t->state != TORRENT_SEEDING && t->state != TORRENT_METADATA) || !set_nonblocking(fd)) {
		close(fd);
		return;
	}
	if (!start_peer(p, t, fd))
		return;
	p->incoming = true;
	p->ip = ntohl(from.sin_addr.s_addr);
	p->stage = 2;
	memcpy(p->in, hash_peek, got);
	p->in_len = got;
	peer_input(p);
}

// Pieces asked of us, as far as the room to send and the limit go.
static void serve(Peer *p)
{
	Torrent *const t = p->torrent;
	while (p->wanted_count && p->out_len - p->out_sent + BLOCK + 13 < SEND_BYTES &&
		(!E.limits.up_limit || E.up_budget > 0)) {
		static uint8_t payload[BLOCK + 8];
		const uint32_t i = p->wanted[0].piece, begin = p->wanted[0].begin, n = p->wanted[0].length;
		memmove(p->wanted, p->wanted + 1, (size_t)(--p->wanted_count) * sizeof p->wanted[0]);
		if (!torrent_io(t, (uint64_t)i * t->piece_bytes + begin, payload + 8, n, false))
			continue;
		put32(payload, i);
		put32(payload + 4, begin);
		if (!queue_message(p, MSG_PIECE, payload, n + 8))
			break;
		t->uploaded += n;
		t->up_window += n;
		p->up_window += n;
		E.up_budget -= n;
		t->dirty = true;
	}
}

// Who may ask us for pieces: the few it is most worth sending to, and one more by chance.
static void choose_unchoked(void)
{
	for (int k = 0; k < TORRENT_MAX; k++) {
		const Torrent *const t = &E.torrents[k];
		if (!t->used)
			continue;
		Peer *list[PEERS_ALL];
		int n = 0;
		for (int i = 0; i < PEERS_ALL; i++)
			if (E.peers[i].stage == 3 && E.peers[i].torrent == t && E.peers[i].they_interested)
				list[n++] = &E.peers[i];
		const bool seeding = t->state == TORRENT_SEEDING;
		for (int i = 1; i < n; i++) {
			Peer *const key = list[i];
			const uint32_t rank = seeding ? key->up_rate : key->down_rate;
			int j = i;
			while (j > 0 && (seeding ? list[j - 1]->up_rate : list[j - 1]->down_rate) < rank) {
				list[j] = list[j - 1];
				j--;
			}
			list[j] = key;
		}
		const int lucky = n > UNCHOKED ? UNCHOKED + (int)(random32() % (uint32_t)(n - UNCHOKED)) : -1;
		for (int i = 0; i < n; i++) {
			const bool open = (i < UNCHOKED || i == lucky) && (seeding || t->state == TORRENT_DOWNLOADING);
			if (open == list[i]->we_choke) {
				list[i]->we_choke = !open;
				(void)queue_message(list[i], open ? MSG_UNCHOKE : MSG_CHOKE, NULL, 0);
				if (!open)
					list[i]->wanted_count = 0;
			}
		}
	}
}

// ---- trackers

static void tracker_failed(Tracker *k, const char *why)
{
	say("torrent: tracker %s: %s", k->host, why);
	close_tracker(k);
	k->tries = k->tries < 6 ? k->tries + 1 : 6;
	k->next_ms = E.now + (uint64_t)(15000 << (k->tries - 1));
}

static void escape(const uint8_t *bytes, size_t n, char *out)
{
	for (size_t i = 0; i < n; i++) {
		// A 0 byte is "found" by strchr at the string's end: written as it is, it would cut the request off.
		if (isalnum(bytes[i]) || (bytes[i] && strchr("-._~", bytes[i]))) {
			*out++ = (char)bytes[i];
		} else {
			snprintf(out, 4, "%%%02X", bytes[i]);
			out += 3;
		}
	}
	*out = 0;
}

static void add_compact(Torrent *t, const uint8_t *p, size_t n)
{
	for (size_t i = 0; i + 6 <= n; i += 6)
		add_address(t, get32(p + i), (uint16_t)(p[i + 4] << 8 | p[i + 5]));
}

static void tracker_done(Torrent *t, Tracker *k, int interval)
{
	close_tracker(k);
	k->tries = 0;
	k->started_sent = true;
	if (interval < 60)
		interval = 60;
	if (interval > 3600)
		interval = 3600;
	// Few peers while downloading: asked again sooner.
	if (t->state == TORRENT_DOWNLOADING && t->address_count < 15 && interval > 300)
		interval = 300;
	k->next_ms = E.now + (uint64_t)interval * 1000;
}

static void http_answer(Torrent *t, Tracker *k)
{
	k->answer[k->answered] = 0;
	const char *const text = (const char *)k->answer;
	if (k->answered < 12 || memcmp(text, "HTTP/1.", 7)) {
		tracker_failed(k, "no HTTP answer");
		return;
	}
	const int status = atoi(text + 9);
	size_t body = 0;
	for (size_t i = 0; i + 4 <= k->answered; i++)
		if (!memcmp(text + i, "\r\n\r\n", 4)) {
			body = i + 4;
			break;
		}
	if (status != 200 || !body) {
		tracker_failed(k, "it refused the request");
		return;
	}
	const Slice dict = be_whole(k->answer + body, k->answered - body);
	Slice reason, peers;
	if (!dict.p) {
		tracker_failed(k, "its answer can't be read");
		return;
	}
	if (be_string(be_get(dict, "failure reason"), &reason)) {
		char why[96];
		slice_text(reason, why, sizeof why);
		snprintf(t->message, sizeof t->message, "Tracker: %.80s", why);
		tracker_failed(k, why);
		return;
	}
	const Slice list = be_get(dict, "peers");
	int found = 0;
	if (be_string(list, &peers)) {
		found = (int)(peers.len / 6);
		add_compact(t, peers.p, peers.len);
	} else if (list.p && list.p[0] == 'l') {
		size_t at = 1;
		Slice item, ip;
		int64_t port = 0;
		while (be_next(list, &at, &item)) {
			if (!be_string(be_get(item, "ip"), &ip) || !be_get_int(item, "port", &port) || port <= 0 || port > 65535 || ip.len > 15)
				continue;
			char dotted[16];
			slice_text(ip, dotted, sizeof dotted);
			unsigned a, b, c, d;
			if (sscanf(dotted, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 && a < 256 && b < 256 && c < 256 && d < 256) {
				add_address(t, a << 24 | b << 16 | c << 8 | d, (uint16_t)port);
				found++;
			}
		}
	}
	int64_t interval = 1800;
	(void)be_get_int(dict, "interval", &interval);
	say("torrent: tracker %s gave %d peers", k->host, found);
	t->message[0] = 0;
	tracker_done(t, k, (int)interval);
}

// Names are looked up on threads of their own: a lookup can take seconds, and on the engine's thread it held up every download
// and the engine's stop, which a game's launch waits for. A thread writes its own slot and nothing else, so nothing has to wait
// for it.
enum { LOOKUPS = 24 };
enum { LOOKUP_FREE, LOOKUP_WAITING, LOOKUP_FOUND, LOOKUP_FAILED };
typedef struct {
	char host[256];
	int port, type;
	int state;
	struct sockaddr_in address;
} Lookup;
static Lookup lookups[LOOKUPS];

static void *lookup_thread(void *argument)
{
	Lookup *const l = argument;
	struct addrinfo hints, *result = NULL;
	memset(&hints, 0, sizeof hints);
	hints.ai_family = AF_INET;
	hints.ai_socktype = l->type;
	char port[8];
	snprintf(port, sizeof port, "%d", l->port & 0xFFFF);
	int state = LOOKUP_FAILED;
	if (getaddrinfo(l->host, port, &hints, &result) == 0 && result) {
		memcpy(&l->address, result->ai_addr, sizeof l->address);
		freeaddrinfo(result);
		state = LOOKUP_FOUND;
	}
	__atomic_store_n(&l->state, state, __ATOMIC_RELEASE);
	return NULL;
}

// 1 and the address; 0 while it is being looked up; -1 if it can't be (and the next time asks again).
static int look_up(const char *host, int port, int type, struct sockaddr_in *address)
{
	Lookup *spare = NULL;
	for (int i = 0; i < LOOKUPS; i++) {
		Lookup *const l = &lookups[i];
		const int state = __atomic_load_n(&l->state, __ATOMIC_ACQUIRE);
		if (state != LOOKUP_FREE && l->port == port && l->type == type && !strcmp(l->host, host)) {
			if (state == LOOKUP_WAITING)
				return 0;
			l->state = LOOKUP_FREE;
			if (state != LOOKUP_FOUND)
				return -1;
			*address = l->address;
			return 1;
		}
		// A slot with an answer nobody came back for can be used again.
		if (state != LOOKUP_WAITING && (!spare || state == LOOKUP_FREE))
			spare = l;
	}
	const size_t length = strlen(host);
	if (!spare)
		return 0;
	if (length >= sizeof spare->host)
		return -1;
	memcpy(spare->host, host, length + 1);
	spare->port = port;
	spare->type = type;
	__atomic_store_n(&spare->state, LOOKUP_WAITING, __ATOMIC_RELEASE);
	pthread_attr_t attributes;
	pthread_attr_init(&attributes);
	pthread_attr_setstacksize(&attributes, 64 * 1024);
	pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
	pthread_t thread;
	const bool started = pthread_create(&thread, &attributes, lookup_thread, spare) == 0;
	pthread_attr_destroy(&attributes);
	if (!started) {
		spare->state = LOOKUP_FREE;
		return -1;
	}
	return 0;
}

static int resolve(Tracker *k)
{
	if (k->resolved)
		return 1;
	const int found = look_up(k->host, k->port, k->udp ? SOCK_DGRAM : SOCK_STREAM, &k->address);
	if (found == 1)
		k->resolved = true;
	return found;
}

static void udp_send(Torrent *t, Tracker *k)
{
	uint8_t packet[98];
	memset(packet, 0, sizeof packet);
	k->transaction = random32();
	size_t n;
	if (k->stage == 1) {
		put32(packet, 0x417);
		put32(packet + 4, 0x27101980);
		put32(packet + 12, k->transaction);
		n = 16;
	} else {
		put32(packet, (uint32_t)(k->connection >> 32));
		put32(packet + 4, (uint32_t)k->connection);
		put32(packet + 8, 1);
		put32(packet + 12, k->transaction);
		memcpy(packet + 16, t->hash, 20);
		memcpy(packet + 36, E.peer_id, 20);
		const uint64_t left = t->wanted_size ? t->wanted_size - t->done : 1;
		const uint64_t values[3] = { t->done, left, t->uploaded };
		for (int i = 0; i < 3; i++) {
			put32(packet + 56 + i * 8, (uint32_t)(values[i] >> 32));
			put32(packet + 60 + i * 8, (uint32_t)values[i]);
		}
		put32(packet + 80, t->completed_pending ? 1 : k->started_sent ? 0 : 2);
		put32(packet + 88, random32());
		put32(packet + 92, 80);
		packet[96] = (uint8_t)(E.port >> 8);
		packet[97] = (uint8_t)E.port;
		n = 98;
	}
	if (send(k->fd, packet, n, SEND_FLAGS) != (ssize_t)n)
		tracker_failed(k, "can't send to it");
}

static void tracker_start(Torrent *t, Tracker *k)
{
	const int found = resolve(k);
	if (found == 0) {
		k->next_ms = E.now + 200;
		return;
	}
	if (found < 0) {
		tracker_failed(k, "its name can't be looked up");
		return;
	}
	k->fd = socket(AF_INET, k->udp ? SOCK_DGRAM : SOCK_STREAM, 0);
	if (k->fd < 0 || !set_nonblocking(k->fd)) {
		tracker_failed(k, "no socket for it");
		return;
	}
	if (connect(k->fd, (struct sockaddr *)&k->address, sizeof k->address) != 0 && errno != EINPROGRESS) {
		tracker_failed(k, "can't connect to it");
		return;
	}
	k->stage = 1;
	k->deadline_ms = E.now + (k->udp ? 8000 : 15000);
	if (k->udp)
		udp_send(t, k);
}

static void http_request(Torrent *t, Tracker *k)
{
	char hash[61], id[61], request[900];
	escape(t->hash, 20, hash);
	escape(E.peer_id, 20, id);
	const uint64_t left = t->wanted_size ? t->wanted_size - t->done : 1;
	const int n = snprintf(request, sizeof request,
		"GET %s%cinfo_hash=%s&peer_id=%s&port=%d&uploaded=%llu&downloaded=%llu&left=%llu&compact=1&numwant=80%s HTTP/1.0\r\n"
		"Host: %s:%d\r\nUser-Agent: Metrodash/1.0\r\nConnection: close\r\n\r\n",
		k->path, strchr(k->path, '?') ? '&' : '?', hash, id, E.port, (unsigned long long)t->uploaded, (unsigned long long)t->done,
		(unsigned long long)left, t->completed_pending ? "&event=completed" : k->started_sent ? "" : "&event=started", k->host, k->port);
	k->answer = malloc(TRACKER_ANSWER + 1);
	if (!k->answer || n >= (int)sizeof request || send(k->fd, request, (size_t)n, SEND_FLAGS) != n) {
		tracker_failed(k, "can't send to it");
		return;
	}
	k->stage = 2;
	k->deadline_ms = E.now + 20000;
}

static void tracker_event(Torrent *t, Tracker *k, short events)
{
	if (!k->udp) {
		if (k->stage == 1 && (events & (POLLOUT | POLLERR))) {
			int error = 0;
			socklen_t length = sizeof error;
			if ((events & POLLERR) || getsockopt(k->fd, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error) {
				tracker_failed(k, "can't connect to it");
				return;
			}
			http_request(t, k);
		} else if (k->stage == 2 && (events & (POLLIN | POLLERR | POLLHUP))) {
			const ssize_t got = recv(k->fd, k->answer + k->answered, TRACKER_ANSWER - k->answered, 0);
			if (got > 0) {
				k->answered += (size_t)got;
				if (k->answered < TRACKER_ANSWER)
					return;
			} else if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
				return;
			}
			http_answer(t, k);
		}
		return;
	}
	if (!(events & (POLLIN | POLLERR)))
		return;
	static uint8_t packet[2048];
	const ssize_t got = recv(k->fd, packet, sizeof packet, 0);
	if (got < 0) {
		if (errno != EAGAIN && errno != EWOULDBLOCK)
			tracker_failed(k, "it didn't answer");
		return;
	}
	if (got < 8 || get32(packet + 4) != k->transaction)
		return;
	const uint32_t action = get32(packet);
	if (action == 3) {
		tracker_failed(k, "it refused the request");
	} else if (k->stage == 1 && action == 0 && got >= 16) {
		k->connection = (uint64_t)get32(packet + 8) << 32 | get32(packet + 12);
		k->stage = 2;
		k->deadline_ms = E.now + 8000;
		udp_send(t, k);
	} else if (k->stage == 2 && action == 1 && got >= 20) {
		add_compact(t, packet + 20, (size_t)got - 20);
		say("torrent: tracker %s gave %d peers", k->host, (int)((got - 20) / 6));
		t->message[0] = 0;
		tracker_done(t, k, (int)get32(packet + 8));
	}
}

static void run_trackers(void)
{
	int busy = 0;
	for (int i = 0; i < TORRENT_MAX; i++)
		for (int j = 0; j < E.torrents[i].tracker_count; j++)
			busy += E.torrents[i].trackers[j].stage != 0;
	for (int i = 0; i < TORRENT_MAX; i++) {
		Torrent *const t = &E.torrents[i];
		if (!t->used)
			continue;
		const bool active = wants_peers(t) || t->state == TORRENT_SEEDING;
		bool announced = false;
		for (int j = 0; j < t->tracker_count; j++) {
			Tracker *const k = &t->trackers[j];
			if (!active) {
				if (k->stage)
					close_tracker(k);
				continue;
			}
			if (k->stage) {
				if (E.now > k->deadline_ms)
					tracker_failed(k, "it didn't answer in time");
			} else if (E.now >= k->next_ms && busy < 6) {
				tracker_start(t, k);
				busy++;
				// A name's lookup holds the thread: one a pass.
				return;
			}
			announced = announced || k->started_sent;
		}
		if (announced)
			t->completed_pending = false;
	}
}

// ---- the DHT (BEP 5): peers found without a tracker, by asking nodes ever nearer to the torrent's hash

static bool nearer(const uint8_t *target, const uint8_t *a, const uint8_t *b)
{
	for (int i = 0; i < 20; i++) {
		const uint8_t x = a[i] ^ target[i], y = b[i] ^ target[i];
		if (x != y)
			return x < y;
	}
	return false;
}

// Keeps the nodes nearest to the target; the starting points, whose ids aren't known, count as the furthest.
static void dht_add(Torrent *t, const uint8_t *id, uint32_t ip, uint16_t port)
{
	DhtSearch *const d = &t->dht;
	if (!port || !ip || ip >> 24 >= 224)
		return;
	for (int i = 0; i < d->count; i++)
		if (d->node[i].ip == ip && d->node[i].port == port)
			return;
	int slot = d->count;
	if (slot >= DHT_NODES) {
		slot = -1;
		for (int i = 0; i < d->count; i++) {
			const DhtNode *const n = &d->node[i];
			if (n->stage == 1)
				continue;
			if (n->stage == 3 || !n->has_id) {
				slot = i;
				break;
			}
			if (slot < 0 || nearer(t->hash, d->node[slot].id, n->id))
				slot = i;
		}
		if (slot < 0 || (d->node[slot].stage != 3 && d->node[slot].has_id && (!id || !nearer(t->hash, id, d->node[slot].id))))
			return;
	} else {
		d->count++;
	}
	DhtNode *const n = &d->node[slot];
	memset(n, 0, sizeof *n);
	if (id) {
		memcpy(n->id, id, 20);
		n->has_id = true;
	}
	n->ip = ip;
	n->port = port;
}

static void dht_send(uint32_t ip, uint16_t port, const uint8_t *data, size_t n)
{
	struct sockaddr_in to;
	memset(&to, 0, sizeof to);
	to.sin_family = AF_INET;
	to.sin_port = htons(port);
	to.sin_addr.s_addr = htonl(ip);
	(void)sendto(E.dht_fd, data, n, SEND_FLAGS, (struct sockaddr *)&to, sizeof to);
}

static size_t put_text(uint8_t *out, size_t at, const char *text)
{
	const size_t n = strlen(text);
	memcpy(out + at, text, n);
	return at + n;
}

static size_t put_bytes(uint8_t *out, size_t at, const void *bytes, size_t n)
{
	at += (size_t)snprintf((char *)out + at, 12, "%u:", (unsigned)n);
	memcpy(out + at, bytes, n);
	return at + n;
}

static void dht_ask(Torrent *t, DhtNode *n)
{
	uint8_t packet[200];
	n->transaction = ++E.dht_transaction;
	const uint8_t transaction[2] = { (uint8_t)(n->transaction >> 8), (uint8_t)n->transaction };
	size_t at = put_text(packet, 0, "d1:ad2:id");
	at = put_bytes(packet, at, E.node_id, 20);
	at = put_text(packet, at, "9:info_hash");
	at = put_bytes(packet, at, t->hash, 20);
	at = put_text(packet, at, "e1:q9:get_peers1:t");
	at = put_bytes(packet, at, transaction, 2);
	at = put_text(packet, at, "1:y1:qe");
	dht_send(n->ip, n->port, packet, at);
	n->stage = 1;
	n->when = E.now;
}

// Tells the nearest nodes that answered that we are a peer of this torrent.
static void dht_announce(Torrent *t)
{
	DhtSearch *const d = &t->dht;
	bool told[DHT_NODES] = { false };
	for (int k = 0; k < 8; k++) {
		int best = -1;
		for (int i = 0; i < d->count; i++)
			if (!told[i] && d->node[i].stage == 2 && d->node[i].token_bytes &&
				(best < 0 || nearer(t->hash, d->node[i].id, d->node[best].id)))
				best = i;
		if (best < 0)
			return;
		told[best] = true;
		const DhtNode *const n = &d->node[best];
		uint8_t packet[300];
		const uint16_t number = ++E.dht_transaction;
		const uint8_t transaction[2] = { (uint8_t)(number >> 8), (uint8_t)number };
		size_t at = put_text(packet, 0, "d1:ad2:id");
		at = put_bytes(packet, at, E.node_id, 20);
		at = put_text(packet, at, "9:info_hash");
		at = put_bytes(packet, at, t->hash, 20);
		at += (size_t)snprintf((char *)packet + at, 32, "4:porti%de5:token", E.port);
		at = put_bytes(packet, at, n->token, n->token_bytes);
		at = put_text(packet, at, "e1:q13:announce_peer1:t");
		at = put_bytes(packet, at, transaction, 2);
		at = put_text(packet, at, "1:y1:qe");
		dht_send(n->ip, n->port, packet, at);
	}
}

// The starting points' names looked up: one a call, as a lookup holds the thread.
static void dht_find_starts(void)
{
	static const struct {
		const char *host, *port;
	} names[DHT_STARTS] = { { "dht.libtorrent.org", "25401" }, { "dht.transmissionbt.com", "6881" },
		{ "router.bittorrent.com", "6881" }, { "router.utorrent.com", "6881" } };
	static int next;
	if (test_dht.port) {
		E.dht_start[0].ip = test_dht.ip;
		E.dht_start[0].port = test_dht.port;
		E.dht_starts = 1;
		return;
	}
	if (E.dht_starts >= DHT_STARTS || E.now < E.dht_resolve_ms)
		return;
	const int which = next % DHT_STARTS;
	struct sockaddr_in a;
	const int found = look_up(names[which].host, atoi(names[which].port), SOCK_DGRAM, &a);
	if (found == 0) {
		E.dht_resolve_ms = E.now + 200;
		return;
	}
	next++;
	if (found == 1) {
		E.dht_start[E.dht_starts].ip = ntohl(a.sin_addr.s_addr);
		E.dht_start[E.dht_starts].port = ntohs(a.sin_port);
		E.dht_starts++;
	}
	// Two to begin with at once, the rest in a while.
	E.dht_resolve_ms = E.now + (E.dht_starts < 2 ? 2000 : 15000);
}

static void run_dht(void)
{
	if (E.dht_fd < 0)
		return;
	bool wanted = false;
	for (int i = 0; i < TORRENT_MAX; i++) {
		const Torrent *const t = &E.torrents[i];
		wanted = wanted || (t->used && !t->is_private && (wants_peers(t) || t->state == TORRENT_SEEDING));
	}
	if (!wanted)
		return;
	dht_find_starts();
	for (int i = 0; i < TORRENT_MAX; i++) {
		Torrent *const t = &E.torrents[i];
		if (!t->used || t->is_private || !(wants_peers(t) || t->state == TORRENT_SEEDING))
			continue;
		DhtSearch *const d = &t->dht;
		if (!d->running) {
			if (E.now < d->next_ms || (E.dht_starts < (test_dht.port ? 1 : 2) && !E.dht_known_count))
				continue;
			memset(d->node, 0, sizeof d->node);
			d->count = d->found = 0;
			d->running = true;
			for (int k = 0; k < E.dht_known_count; k++)
				dht_add(t, NULL, E.dht_known[k].ip, E.dht_known[k].port);
			for (int k = 0; k < E.dht_starts; k++)
				dht_add(t, NULL, E.dht_start[k].ip, E.dht_start[k].port);
		}
		int asking = 0;
		for (int k = 0; k < d->count; k++) {
			if (d->node[k].stage == 1 && E.now - d->node[k].when > 3000)
				d->node[k].stage = 3;
			asking += d->node[k].stage == 1;
		}
		// The nearest not yet asked, a few at once, until the nearest eight have all answered.
		while (asking < DHT_AT_ONCE) {
			int best = -1, closer = 0;
			for (int k = 0; k < d->count; k++) {
				const DhtNode *const n = &d->node[k];
				if (n->stage == 0 && (best < 0 || (n->has_id && (!d->node[best].has_id || nearer(t->hash, n->id, d->node[best].id)))))
					best = k;
			}
			if (best < 0)
				break;
			for (int k = 0; k < d->count; k++)
				closer += d->node[k].stage == 2 && d->node[best].has_id && nearer(t->hash, d->node[k].id, d->node[best].id);
			if (closer >= 8)
				break;
			dht_ask(t, &d->node[best]);
			asking++;
		}
		if (!asking) {
			d->running = false;
			dht_announce(t);
			say("torrent: the DHT search for %s found %d peers", t->name, d->found);
			// Again in a while; sooner while there are hardly any.
			d->next_ms = E.now + (t->peer_count < 3 && wants_peers(t) ? (d->found ? 60000 : 8000) : 600000);
		}
	}
}

static void dht_input(void)
{
	static uint8_t packet[2048];
	struct sockaddr_in from;
	socklen_t length = sizeof from;
	const ssize_t got = recvfrom(E.dht_fd, packet, sizeof packet, 0, (struct sockaddr *)&from, &length);
	if (got <= 0)
		return;
	const Slice top = be_whole(packet, (size_t)got);
	Slice kind, transaction, id;
	if (!be_string(be_get(top, "y"), &kind) || kind.len != 1 || !be_string(be_get(top, "t"), &transaction))
		return;
	const uint32_t ip = ntohl(from.sin_addr.s_addr);
	const uint16_t port = ntohs(from.sin_port);
	if (kind.p[0] == 'q') {
		// Another node asking whether we are here is answered; nothing else is.
		Slice query;
		if (!be_string(be_get(top, "q"), &query) || query.len != 4 || memcmp(query.p, "ping", 4) || transaction.len > 32)
			return;
		uint8_t answer[120];
		size_t at = put_text(answer, 0, "d1:rd2:id");
		at = put_bytes(answer, at, E.node_id, 20);
		at = put_text(answer, at, "e1:t");
		at = put_bytes(answer, at, transaction.p, transaction.len);
		at = put_text(answer, at, "1:y1:re");
		dht_send(ip, port, answer, at);
		return;
	}
	if (kind.p[0] != 'r' || transaction.len != 2)
		return;
	const uint16_t number = (uint16_t)(transaction.p[0] << 8 | transaction.p[1]);
	for (int i = 0; i < TORRENT_MAX; i++) {
		Torrent *const t = &E.torrents[i];
		if (!t->used || !t->dht.running)
			continue;
		for (int k = 0; k < t->dht.count; k++) {
			DhtNode *const n = &t->dht.node[k];
			if (n->stage != 1 || n->transaction != number || n->ip != ip || n->port != port)
				continue;
			const Slice reply = be_get(top, "r");
			if (!be_string(be_get(reply, "id"), &id) || id.len != 20)
				return;
			n->stage = 2;
			n->has_id = true;
			memcpy(n->id, id.p, 20);
			Slice token, nodes, peer;
			if (be_string(be_get(reply, "token"), &token) && token.len <= sizeof n->token) {
				memcpy(n->token, token.p, token.len);
				n->token_bytes = (uint8_t)token.len;
			}
			int slot = 0;
			while (slot < E.dht_known_count && !(E.dht_known[slot].ip == ip && E.dht_known[slot].port == port))
				slot++;
			if (slot == E.dht_known_count) {
				slot = E.dht_known_count < DHT_KNOWN ? E.dht_known_count++ : E.dht_known_next++ % DHT_KNOWN;
				E.dht_known[slot].ip = ip;
				E.dht_known[slot].port = port;
			}
			const Slice values = be_get(reply, "values");
			if (values.p && values.p[0] == 'l') {
				size_t at = 1;
				Slice item;
				while (be_next(values, &at, &item))
					if (be_string(item, &peer) && peer.len == 6) {
						add_compact(t, peer.p, 6);
						t->dht.found++;
					}
			}
			// Last: adding nodes may move the one that answered.
			if (be_string(be_get(reply, "nodes"), &nodes))
				for (size_t at = 0; at + 26 <= nodes.len; at += 26)
					dht_add(t, nodes.p + at, get32(nodes.p + at + 20), (uint16_t)(nodes.p[at + 24] << 8 | nodes.p[at + 25]));
			return;
		}
	}
}

// ---- the thread

// The same choice again, for the message about files left out.
static bool apply_selection_again(Torrent *t)
{
	static char choice[FILES_MAX + 1];
	for (int f = 0; f < t->file_count; f++)
		choice[f] = t->wanted[f] ? '1' : '0';
	choice[t->file_count] = 0;
	const int left_out = t->left_out;
	const bool some = apply_selection(t, choice);
	t->left_out = left_out;
	return some;
}

// Takes the data of a file off the drive, every piece of it, and the folders it leaves empty up to the one the torrent is saved in.
static void delete_file_data(const Torrent *t, int file)
{
	const size_t top = strlen(t->dir);
	for (int part = 0; part < parts_of(t, file); part++) {
		char path[FSX_PATH];
		if (!data_path(t, file, part, path, sizeof path))
			continue;
		(void)fsx_remove(path);
		if (part)
			continue;
		for (;;) {
			char *const slash = strrchr(path, '/');
			if (!slash || (size_t)(slash - path) <= top)
				break;
			*slash = 0;
			// An empty folder goes; one that has anything in it stays, and so do those above it.
			if (!fsx_remove(path))
				break;
		}
	}
}

// A new choice of files, before the first byte or part way. remove, if given, marks files whose data is taken off the drive.
static void select_files(Torrent *t, const char *select, const char *remove)
{
	const bool first = t->choose;
	drop_all_peers(t);
	drop_pieces(t);
	close_files(t);
	if (remove && select && !first) {
		const size_t chosen = strlen(select), marked = strlen(remove);
		for (int f = 0; f < t->file_count && (size_t)f < marked && (size_t)f < chosen; f++)
			if (remove[f] == '1' && select[f] != '1') {
				delete_file_data(t, f);
				// A file taken away that was had: its pieces are fetched again if it is ever wanted.
				if (t->have && t->files[f].length) {
					const uint32_t from = (uint32_t)(t->files[f].offset / t->piece_bytes);
					const uint32_t to = (uint32_t)((t->files[f].offset + t->files[f].length - 1) / t->piece_bytes);
					for (uint32_t i = from; i <= to; i++)
						t->have[i / 8] &= (uint8_t)~(0x80 >> (i % 8));
				}
			}
	}
	// A file wanted now and not before: what its pieces held of it was let go, so they are fetched again.
	if (!first && select)
		for (int f = 0; f < t->file_count && (size_t)f < strlen(select); f++) {
			if (t->wanted[f] || select[f] != '1' || !t->files[f].length)
				continue;
			const uint32_t from = (uint32_t)(t->files[f].offset / t->piece_bytes);
			const uint32_t to = (uint32_t)((t->files[f].offset + t->files[f].length - 1) / t->piece_bytes);
			for (uint32_t i = from; i <= to; i++)
				t->have[i / 8] &= (uint8_t)~(0x80 >> (i % 8));
		}
	t->choose = false;
	t->paused = false;
	// A choice made with splitting on may take big files; one that was being split stays so.
	t->split = t->split || E.limits.split;
	for (int j = 0; j < t->address_count; j++)
		t->addresses[j].next_ms = E.now;
	t->dht.next_ms = E.now;
	t->dht.running = false;
	for (int j = 0; j < t->tracker_count; j++)
		t->trackers[j].next_ms = E.now;
	if (!apply_selection(t, select)) {
		hold_unwanted(t);
	} else if (!drive_there(t->dir)) {
		t->state = TORRENT_FAILED;
		snprintf(t->message, sizeof t->message, "%s", NO_DRIVE);
	} else if (first && any_file_there(t)) {
		start_check(t);
	} else {
		trust_but_verify(t);
		ready(t);
	}
}

static void take_notes(void)
{
	pthread_mutex_lock(&shared_lock);
	Note *note = notes_first;
	notes_first = notes_last = NULL;
	E.limits = wanted_limits;
	pthread_mutex_unlock(&shared_lock);
	while (note) {
		Note *const next = note->next;
		if (note->kind == NOTE_ADD) {
			add_torrent(note->data, note->len, note->dir, note->select);
		} else if (note->kind == NOTE_MAGNET) {
			add_magnet((const char *)note->data, note->dir, note->choose);
		} else if (note->kind == NOTE_SELECT) {
			Torrent *const t = find_torrent(note->hash);
			if (t && t->info && !t->rechecking) {
				select_files(t, note->select, note->remove);
				save_state(t);
			}
		} else {
			Torrent *const t = find_torrent(note->hash);
			if (!t) {
			} else if (note->command == TORRENT_REMOVE || note->command == TORRENT_DELETE) {
				remove_torrent(t, note->command == TORRENT_DELETE);
			} else if (note->command == TORRENT_PAUSE) {
				t->paused = true;
				// A check goes on to its end, and ready() then leaves it paused.
				if (t->state != TORRENT_FAILED && t->state != TORRENT_CHECKING) {
					drop_all_peers(t);
					drop_pieces(t);
					close_files(t);
					for (int j = 0; j < t->tracker_count; j++)
						close_tracker(&t->trackers[j]);
					t->state = TORRENT_PAUSED;
				}
				save_state(t);
			} else if (note->command == TORRENT_RESUME && (t->state == TORRENT_PAUSED || t->state == TORRENT_FAILED ||
					t->state == TORRENT_FINISHED)) {
				t->paused = false;
				t->message[0] = 0;
				for (int j = 0; j < t->tracker_count; j++) {
					t->trackers[j].next_ms = E.now;
					t->trackers[j].tries = 0;
				}
				t->dht.next_ms = E.now;
				t->dht.running = false;
				for (int j = 0; j < t->address_count; j++) {
					t->addresses[j].next_ms = E.now;
					t->addresses[j].failures = 0;
				}
				if (!t->info) {
					t->state = TORRENT_METADATA;
				} else if (t->choose) {
					t->state = TORRENT_CHOOSING;
				} else if (!drive_there(t->dir)) {
					t->state = TORRENT_FAILED;
					snprintf(t->message, sizeof t->message, "%s", NO_DRIVE);
				} else {
					t->no_drive = false;
					(void)apply_selection_again(t);
					trust_but_verify(t);
					ready(t);
				}
				save_state(t);
			} else if (note->command == TORRENT_RECHECK && t->info && t->want && !t->choose && !t->rechecking &&
					t->state != TORRENT_METADATA && t->state != TORRENT_CHOOSING && t->state != TORRENT_CHECKING) {
				if (!drive_there(t->dir)) {
					t->state = TORRENT_FAILED;
					snprintf(t->message, sizeof t->message, "%s", NO_DRIVE);
				} else {
					drop_all_peers(t);
					drop_pieces(t);
					close_files(t);
					t->message[0] = 0;
					t->rechecking = true;
					start_check(t);
				}
			}
		}
		free(note->data);
		free(note->select);
		free(note->remove);
		free(note);
		note = next;
	}
}

// One piece of what is on the drive looked at.
static void check_step(void)
{
	for (int i = 0; i < TORRENT_MAX; i++) {
		Torrent *const t = &E.torrents[i];
		if (!t->used || t->state != TORRENT_CHECKING)
			continue;
		// Pieces of no wanted file aren't looked at.
		while (t->check_next + 1 < t->pieces && !bit(t->want, t->check_next))
			t->check_next++;
		const uint32_t n = piece_size(t, t->check_next);
		uint8_t *const bigger = realloc(E.check_buffer, n);
		if (!bigger) {
			fail_torrent(t, "Out of memory");
			return;
		}
		E.check_buffer = bigger;
		uint8_t digest[20];
		if (torrent_io(t, (uint64_t)t->check_next * t->piece_bytes, E.check_buffer, n, false)) {
			sha1(E.check_buffer, n, digest);
			if (!memcmp(digest, t->hashes + (size_t)t->check_next * 20, 20)) {
				bit_set(t->have, t->check_next);
			}
		}
		t->check_done++;
		if (++t->check_next == t->pieces) {
			close_files(t);
			free(E.check_buffer);
			E.check_buffer = NULL;
			t->rechecking = false;
			ready(t);
			save_state(t);
		}
		return;
	}
}

// Which of those that could download do: the first ones, as many as the setting allows.
static void run_queue(void)
{
	int running = 0;
	const int most = E.limits.max_active > 0 ? E.limits.max_active : 1;
	for (int i = 0; i < TORRENT_MAX; i++) {
		Torrent *const t = &E.torrents[i];
		if (!t->used)
			continue;
		if (t->state == TORRENT_DOWNLOADING || t->state == TORRENT_QUEUED) {
			const bool may = running < most;
			if (may)
				running++;
			if (may && t->state == TORRENT_QUEUED) {
				t->state = TORRENT_DOWNLOADING;
			} else if (!may && t->state == TORRENT_DOWNLOADING) {
				drop_all_peers(t);
				drop_pieces(t);
				t->state = TORRENT_QUEUED;
			}
		}
		if (t->state == TORRENT_SEEDING) {
			const int ratio = E.limits.ratio_tenths;
			if (ratio < 0 || (ratio > 0 && t->uploaded >= t->wanted_size / 10 * (uint64_t)ratio)) {
				drop_all_peers(t);
				close_files(t);
				t->state = TORRENT_FINISHED;
				save_state(t);
			}
		}
	}
}

static void publish(void)
{
	static TorrentInfo list[TORRENT_MAX];
	int n = 0;
	for (int i = 0; i < TORRENT_MAX; i++) {
		const Torrent *const t = &E.torrents[i];
		if (!t->used)
			continue;
		TorrentInfo *const o = &list[n++];
		memset(o, 0, sizeof *o);
		memcpy(o->hash, t->hash, 20);
		memcpy(o->name, t->name, sizeof o->name);
		memcpy(o->dir, t->dir, sizeof o->dir);
		memcpy(o->message, t->message, sizeof o->message);
		if (!t->message[0] && !t->peer_count && wants_peers(t))
			snprintf(o->message, sizeof o->message, "%s", t->address_count ? "Connecting to peers..." : "Looking for peers...");
		o->size = t->info ? t->wanted_size : 0;
		o->done = t->done;
		// What has come of the pieces being fetched counts too: a big one takes a while.
		for (int k = 0; k < t->active_count; k++) {
			const uint64_t come = (uint64_t)t->active[k].received * BLOCK;
			const uint32_t most = wanted_bytes(t, (uint32_t)t->active[k].index);
			o->done += come < most ? come : most;
		}
		// All of it only once the last piece is checked.
		if (t->want_had < t->want_count && o->size && o->done >= o->size)
			o->done = o->size - 1;
		o->left_out = t->left_out;
		if (t->info && t->wanted && !t->choose) {
			o->none_selected = true;
			for (int f = 0; f < t->file_count; f++)
				if (t->wanted[f]) {
					o->none_selected = false;
					break;
				}
		}
		o->split = t->split;
		o->uploaded = t->uploaded;
		o->down_rate = t->down_rate;
		o->up_rate = t->up_rate;
		o->peers = t->peer_count;
		o->files = t->file_count;
		o->state = t->state;
		o->checked = t->state == TORRENT_CHECKING && t->want_count ?
			(int)((uint64_t)(t->check_done < t->want_count ? t->check_done : t->want_count) * 100 / t->want_count) : 0;
	}
	pthread_mutex_lock(&shared_lock);
	memcpy(shown, list, sizeof shown);
	shown_count = n;
	pthread_mutex_unlock(&shared_lock);
}

// The bytes had of each file of the torrent being watched, worked out from the pieces it has.
static void publish_file_progress(void)
{
	static uint64_t work[FILES_MAX];
	uint8_t hash[20];
	pthread_mutex_lock(&shared_lock);
	const bool on = watching;
	memcpy(hash, watch_hash, 20);
	pthread_mutex_unlock(&shared_lock);
	if (!on)
		return;
	const Torrent *const t = find_torrent(hash);
	if (!t || !t->info || !t->have || !t->files || t->file_count <= 0 || t->file_count > FILES_MAX)
		return;
	for (int f = 0; f < t->file_count; f++) {
		const TFile *const file = &t->files[f];
		uint64_t had = 0;
		if (file->length) {
			const uint32_t first = (uint32_t)(file->offset / t->piece_bytes);
			const uint32_t last = (uint32_t)((file->offset + file->length - 1) / t->piece_bytes);
			for (uint32_t i = first; i <= last; i++) {
				if (!bit(t->have, i))
					continue;
				const uint64_t start = (uint64_t)i * t->piece_bytes, end = start + piece_size(t, i);
				const uint64_t from = file->offset > start ? file->offset : start;
				const uint64_t to = file->offset + file->length < end ? file->offset + file->length : end;
				had += to - from;
			}
		}
		work[f] = had;
	}
	pthread_mutex_lock(&shared_lock);
	if (watching && !memcmp(watch_hash, hash, 20)) {
		memcpy(file_done_shown, work, (size_t)t->file_count * sizeof work[0]);
		file_done_count = t->file_count;
		memcpy(file_done_hash, hash, 20);
	}
	pthread_mutex_unlock(&shared_lock);
}

static void every_second(uint64_t passed)
{
	publish_file_progress();
	for (int i = 0; i < TORRENT_MAX; i++) {
		Torrent *const t = &E.torrents[i];
		if (!t->used)
			continue;
		t->down_rate = (uint32_t)((t->down_rate + (uint64_t)t->down_window * 1000 / passed) / 2);
		t->up_rate = (uint32_t)((t->up_rate + (uint64_t)t->up_window * 1000 / passed) / 2);
		t->down_window = t->up_window = 0;
		note_todo(t);
		if (test_peer.port && (wants_peers(t) || t->state == TORRENT_SEEDING))
			add_address(t, test_peer.ip, test_peer.port);
	}
	for (int i = 0; i < PEERS_ALL; i++) {
		Peer *const p = &E.peers[i];
		if (!p->stage)
			continue;
		p->down_rate = (uint32_t)((p->down_rate + (uint64_t)p->down_window * 1000 / passed) / 2);
		p->up_rate = (uint32_t)((p->up_rate + (uint64_t)p->up_window * 1000 / passed) / 2);
		p->down_window = p->up_window = 0;
		if (p->stage < 3 && E.now - p->since_ms > 12000) {
			drop_peer(p, true);
			continue;
		}
		if (p->stage != 3)
			continue;
		if (E.now - p->last_in_ms > 150000) {
			drop_peer(p, false);
			continue;
		}
		// Asked, and nothing for a while: others are asked instead.
		if (p->asked_count && E.now - p->last_block_ms > 25000) {
			drop_peer(p, true);
			continue;
		}
		// While the download is on, one that has had nothing for us for long makes way, if others wait.
		const Torrent *const t = p->torrent;
		if (t->state == TORRENT_DOWNLOADING && t->peer_count >= PEERS_PER_TORRENT - 2 && t->address_count > t->peer_count &&
			E.now - p->last_block_ms > 60000 && E.now - p->since_ms > 60000) {
			drop_peer(p, false);
			continue;
		}
		// Seeding: one that wants nothing from us leaves, and isn't asked back for a long while.
		if (t->state == TORRENT_SEEDING && !p->they_interested && E.now - p->since_ms > 60000) {
			drop_peer(p, true);
			continue;
		}
		if (t->state == TORRENT_METADATA && p->metadata_id && (!p->metadata_asked || E.now - p->last_block_ms > 10000))
			ask_metadata(p);
		if (E.now - p->last_out_ms > 90000 && p->out_len == p->out_sent) {
			static const uint8_t alive[4] = { 0, 0, 0, 0 };
			(void)queue_bytes(p, alive, 4);
		}
	}
}

static void *engine(void *argument)
{
	(void)argument;
	if (E.on_thread)
		E.on_thread();
	E.now = now_ms();
	E.seed = (uint32_t)E.now ^ (uint32_t)time(NULL) ^ 0x9E3779B9;
	memcpy(E.peer_id, "-MD0100-", 8);
	static const char letters[] = "0123456789abcdefghijklmnopqrstuvwxyz";
	for (int i = 8; i < 20; i++)
		E.peer_id[i] = (uint8_t)letters[random32() % 36];
	E.port = test_port ? test_port : 6881;
	E.listener = socket(AF_INET, SOCK_STREAM, 0);
	if (E.listener >= 0) {
		const int one = 1;
		(void)setsockopt(E.listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
		struct sockaddr_in at;
		memset(&at, 0, sizeof at);
		at.sin_family = AF_INET;
		at.sin_port = htons((uint16_t)E.port);
		if (bind(E.listener, (struct sockaddr *)&at, sizeof at) != 0 || listen(E.listener, 8) != 0 || !set_nonblocking(E.listener)) {
			say("torrent: can't listen on port %d (errno %d): connections are only made from here", E.port, errno);
			close(E.listener);
			E.listener = -1;
		}
	}
	for (int i = 0; i < 20; i++)
		E.node_id[i] = (uint8_t)random32();
	E.dht_fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (E.dht_fd >= 0) {
		struct sockaddr_in at;
		memset(&at, 0, sizeof at);
		at.sin_family = AF_INET;
		at.sin_port = htons((uint16_t)E.port);
		if (bind(E.dht_fd, (struct sockaddr *)&at, sizeof at) != 0 || !set_nonblocking(E.dht_fd)) {
			say("torrent: no DHT: can't use UDP port %d (errno %d)", E.port, errno);
			close(E.dht_fd);
			E.dht_fd = -1;
		}
	}
	pthread_mutex_lock(&shared_lock);
	E.limits = wanted_limits;
	pthread_mutex_unlock(&shared_lock);
	load_all();
	publish();
	E.last_second = E.last_save = E.now;
	uint64_t last_slice = E.now;
	while (!E.stop) {
		E.now = now_ms();
		take_notes();
		run_queue();
		// Held (a video is playing, and the setting says so): the peers are let go of, and nothing that costs the disk or the
		// processor is begun. They are connected to again afterwards.
		const bool hold = __atomic_load_n(&held, __ATOMIC_RELAXED);
		if (hold)
			for (int i = 0; i < PEERS_ALL; i++)
				if (E.peers[i].stage)
					drop_peer(&E.peers[i], false);
		if (!hold)
			check_step();
		const uint64_t checked = now_ms();
		if (!hold) {
			connect_peers();
			run_trackers();
		}
		const uint64_t tracked = now_ms();
		if (!hold)
			run_dht();
		const uint64_t searched = now_ms();
		// A pass that held everything up, a stop included.
		if (searched - E.now > 700)
			say("torrent: a slow pass: queue and check %u ms, peers and trackers %u ms, DHT %u ms", (unsigned)(checked - E.now),
				(unsigned)(tracked - checked), (unsigned)(searched - tracked));

		// What may be taken and sent since the last pass.
		const uint64_t slice = E.now - last_slice;
		last_slice = E.now;
		if (E.limits.down_limit) {
			E.down_budget += (int64_t)(E.limits.down_limit * (slice > 500 ? 500 : slice) / 1000);
			if (E.down_budget > E.limits.down_limit / 2 + BLOCK)
				E.down_budget = E.limits.down_limit / 2 + BLOCK;
		}
		if (E.limits.up_limit) {
			E.up_budget += (int64_t)(E.limits.up_limit * (slice > 500 ? 500 : slice) / 1000);
			if (E.up_budget > E.limits.up_limit / 2 + BLOCK)
				E.up_budget = E.limits.up_limit / 2 + BLOCK;
		}

		struct pollfd fds[64];
		Peer *peer_of[64];
		Tracker *tracker_of[64];
		Torrent *torrent_of[64] = { 0 };
		int n = 0;
		if (E.listener >= 0 && !hold) {
			fds[n] = (struct pollfd){ E.listener, POLLIN, 0 };
			peer_of[n] = NULL;
			tracker_of[n++] = NULL;
		}
		const int dht_at = E.dht_fd >= 0 ? n : -1;
		if (E.dht_fd >= 0) {
			fds[n] = (struct pollfd){ E.dht_fd, POLLIN, 0 };
			peer_of[n] = NULL;
			tracker_of[n++] = NULL;
		}
		for (int i = 0; i < PEERS_ALL; i++) {
			Peer *const p = &E.peers[i];
			if (!p->stage)
				continue;
			if (p->stage == 3) {
				fill_requests(p);
				serve(p);
			}
			short events = 0;
			if (p->stage == 1) {
				events = POLLOUT;
			} else {
				if (!E.limits.down_limit || E.down_budget > 0)
					events |= POLLIN;
				if (p->out_len > p->out_sent)
					events |= POLLOUT;
			}
			if (!events)
				continue;
			fds[n] = (struct pollfd){ p->fd, events, 0 };
			peer_of[n] = p;
			tracker_of[n++] = NULL;
		}
		for (int i = 0; i < TORRENT_MAX && n < 64; i++)
			for (int j = 0; j < E.torrents[i].tracker_count && n < 64; j++) {
				Tracker *const k = &E.torrents[i].trackers[j];
				if (!k->stage)
					continue;
				fds[n] = (struct pollfd){ k->fd, (short)(!k->udp && k->stage == 1 ? POLLOUT : POLLIN), 0 };
				peer_of[n] = NULL;
				torrent_of[n] = &E.torrents[i];
				tracker_of[n++] = k;
			}
		bool checking = false;
		for (int i = 0; i < TORRENT_MAX; i++)
			checking = checking || (!hold && E.torrents[i].used && E.torrents[i].state == TORRENT_CHECKING);
		if (n == 0) {
			const struct timespec nap = { 0, checking ? 1000000 : 50000000 };
			nanosleep(&nap, NULL);
		} else if (poll(fds, (unsigned)n, checking ? 0 : 20) < 0) {
			const struct timespec nap = { 0, 20000000 };
			nanosleep(&nap, NULL);
			n = 0;
		}
		E.now = now_ms();
		for (int f = 0; f < n; f++) {
			if (!fds[f].revents)
				continue;
			if (f == dht_at) {
				// What has come, a few datagrams a pass.
				for (int k = 0; k < 16; k++)
					dht_input();
				continue;
			}
			if (tracker_of[f]) {
				// Not if it was closed and opened again since.
				if (tracker_of[f]->stage && tracker_of[f]->fd == fds[f].fd)
					tracker_event(torrent_of[f], tracker_of[f], fds[f].revents);
				continue;
			}
			Peer *const p = peer_of[f];
			if (!p) {
				take_incoming();
				continue;
			}
			// A message handled before this one may have ended this peer.
			if (!p->stage || p->fd != fds[f].fd)
				continue;
			if (p->stage == 1) {
				int error = 0;
				socklen_t length = sizeof error;
				if ((fds[f].revents & (POLLERR | POLLHUP)) || getsockopt(p->fd, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error) {
					drop_peer(p, true);
					continue;
				}
				p->stage = 2;
				p->since_ms = E.now;
				send_handshake(p);
				continue;
			}
			if (fds[f].revents & (POLLIN | POLLERR | POLLHUP)) {
				size_t room = p->in_cap - p->in_len;
				if (E.limits.down_limit && (int64_t)room > E.down_budget)
					room = E.down_budget > 0 ? (size_t)E.down_budget : 0;
				if (room) {
					const ssize_t got = recv(p->fd, p->in + p->in_len, room, 0);
					if (got > 0) {
						p->in_len += (size_t)got;
						p->last_in_ms = E.now;
						if (E.limits.down_limit)
							E.down_budget -= got;
						peer_input(p);
					} else if (got == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
						drop_peer(p, p->stage < 3);
						continue;
					}
				} else if (fds[f].revents & (POLLERR | POLLHUP)) {
					drop_peer(p, false);
					continue;
				}
			}
			if (p->stage && p->fd == fds[f].fd && (fds[f].revents & POLLOUT) && p->out_len > p->out_sent) {
				const ssize_t put = send(p->fd, p->out + p->out_sent, p->out_len - p->out_sent, SEND_FLAGS);
				if (put > 0) {
					p->out_sent += (size_t)put;
					p->last_out_ms = E.now;
				} else if (put < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
					drop_peer(p, false);
				}
			}
		}
		if (E.now - E.last_second >= 1000) {
			every_second(E.now - E.last_second);
			E.last_second = E.now;
		}
		if (E.now - E.last_choke >= 5000) {
			choose_unchoked();
			E.last_choke = E.now;
		}
		if (E.now - E.last_save >= 20000) {
			for (int i = 0; i < TORRENT_MAX; i++)
				if (E.torrents[i].used && E.torrents[i].dirty)
					save_state(&E.torrents[i]);
			E.last_save = E.now;
		}
		if (E.now - E.last_snapshot >= 250) {
			publish();
			E.last_snapshot = E.now;
		}
	}
	const uint64_t leaving = now_ms();
	take_notes();
	for (int i = 0; i < TORRENT_MAX; i++)
		if (E.torrents[i].used) {
			save_state(&E.torrents[i]);
			free_torrent(&E.torrents[i]);
		}
	if (E.listener >= 0)
		close(E.listener);
	if (E.dht_fd >= 0)
		close(E.dht_fd);
	free(E.check_buffer);
	E.check_buffer = NULL;
	say("torrent: stopping: seen %u ms after it was asked, saved and closed in %u ms", (unsigned)(leaving - E.stop_asked),
		(unsigned)(now_ms() - leaving));
	return NULL;
}

// ---- from the other threads

bool torrent_start(const char *state_dir, void (*log)(const char *line), void (*on_thread)(void))
{
	if (E.running)
		return true;
	memset(&E, 0, sizeof E);
	snprintf(E.state_dir, sizeof E.state_dir, "%s", state_dir);
	E.log = log;
	E.on_thread = on_thread;
	(void)fsx_mkdir(E.state_dir);
	pthread_attr_t attributes;
	pthread_attr_init(&attributes);
	pthread_attr_setstacksize(&attributes, 256 * 1024);
	E.running = pthread_create(&E.thread, &attributes, engine, NULL) == 0;
	pthread_attr_destroy(&attributes);
	return E.running;
}

void torrent_stop(void)
{
	if (!E.running)
		return;
	E.stop_asked = now_ms();
	E.stop = true;
	pthread_join(E.thread, NULL);
	E.running = false;
	pthread_mutex_lock(&shared_lock);
	shown_count = 0;
	pthread_mutex_unlock(&shared_lock);
}

bool torrent_running(void)
{
	return E.running;
}

void torrent_hold(bool hold)
{
	__atomic_store_n(&held, hold ? 1 : 0, __ATOMIC_RELAXED);
}

void torrent_set_limits(const TorrentLimits *limits)
{
	pthread_mutex_lock(&shared_lock);
	wanted_limits = *limits;
	pthread_mutex_unlock(&shared_lock);
}

static bool leave_note(Note *note)
{
	pthread_mutex_lock(&shared_lock);
	if (notes_last)
		notes_last->next = note;
	else
		notes_first = note;
	notes_last = note;
	pthread_mutex_unlock(&shared_lock);
	return true;
}

// Whether one more can be taken.
static bool room_for(const uint8_t hash[20], char *message, size_t message_bytes)
{
	bool there = false;
	int count;
	pthread_mutex_lock(&shared_lock);
	count = shown_count;
	for (int i = 0; i < shown_count; i++)
		there = there || !memcmp(shown[i].hash, hash, 20);
	pthread_mutex_unlock(&shared_lock);
	if (there)
		snprintf(message, message_bytes, "It is in the downloads already");
	else if (count >= TORRENT_MAX)
		snprintf(message, message_bytes, "There are %d downloads already: remove one first", TORRENT_MAX);
	return !there && count < TORRENT_MAX;
}

static bool add_note(int kind, const void *data, size_t len, const char *dir, const char *select, bool choose)
{
	Note *const note = calloc(1, sizeof *note);
	if (!note)
		return false;
	note->data = calloc(len + 1, 1);
	note->select = select ? strdup(select) : NULL;
	if (!note->data || (select && !note->select)) {
		free(note->data);
		free(note->select);
		free(note);
		return false;
	}
	memcpy(note->data, data, len);
	note->kind = kind;
	note->len = len;
	note->choose = choose;
	snprintf(note->dir, sizeof note->dir, "%s", dir);
	return leave_note(note);
}

bool torrent_add(const uint8_t *data, size_t len, const char *dir, const char *select, char *message, size_t message_bytes)
{
	TorrentPreview look;
	if (!torrent_look(data, len, &look, message, message_bytes) || !room_for(look.hash, message, message_bytes))
		return false;
	if (!add_note(NOTE_ADD, data, len, dir, select, false)) {
		snprintf(message, message_bytes, "Out of memory");
		return false;
	}
	return true;
}

bool torrent_add_magnet(const char *uri, const char *dir, bool choose, char *message, size_t message_bytes)
{
	TorrentPreview look;
	if (!torrent_look_magnet(uri, &look, message, message_bytes) || !room_for(look.hash, message, message_bytes))
		return false;
	if (!add_note(NOTE_MAGNET, uri, strlen(uri), dir, NULL, choose)) {
		snprintf(message, message_bytes, "Out of memory");
		return false;
	}
	return true;
}

void torrent_select(const uint8_t hash[20], const char *select)
{
	Note *const note = calloc(1, sizeof *note);
	if (!note)
		return;
	note->kind = NOTE_SELECT;
	memcpy(note->hash, hash, 20);
	note->select = strdup(select);
	if (!note->select) {
		free(note);
		return;
	}
	(void)leave_note(note);
}

void torrent_select_delete(const uint8_t hash[20], const char *select, const char *remove)
{
	Note *const note = calloc(1, sizeof *note);
	if (!note)
		return;
	note->kind = NOTE_SELECT;
	memcpy(note->hash, hash, 20);
	note->select = strdup(select);
	note->remove = remove ? strdup(remove) : NULL;
	if (!note->select || (remove && !note->remove)) {
		free(note->select);
		free(note->remove);
		free(note);
		return;
	}
	(void)leave_note(note);
}

void torrent_watch(const uint8_t hash[20])
{
	pthread_mutex_lock(&shared_lock);
	watching = hash != NULL;
	if (hash)
		memcpy(watch_hash, hash, 20);
	file_done_count = -1;
	pthread_mutex_unlock(&shared_lock);
}

int torrent_file_done(const uint8_t hash[20], uint64_t *done, int max)
{
	pthread_mutex_lock(&shared_lock);
	int n = -1;
	if (watching && file_done_count >= 0 && !memcmp(file_done_hash, hash, 20)) {
		n = file_done_count < max ? file_done_count : max;
		memcpy(done, file_done_shown, (size_t)n * sizeof done[0]);
	}
	pthread_mutex_unlock(&shared_lock);
	return n;
}

int torrent_look_files(const uint8_t *data, size_t len, TorrentFile **files)
{
	*files = NULL;
	const Slice top = len <= METADATA_MAX + TRACKERS * 300 + 64 ? be_whole(data, len) : (Slice){ NULL, 0 };
	Torrent *const t = calloc(1, sizeof *t);
	int count = -1;
	if (t && !take_info(t, be_get(top, "info"))) {
		*files = calloc((size_t)t->file_count, sizeof **files);
		if (*files) {
			count = t->file_count;
			for (int i = 0; i < count; i++) {
				snprintf((*files)[i].path, sizeof (*files)[i].path, "%s", t->files[i].path);
				snprintf((*files)[i].name, sizeof (*files)[i].name, "%s", t->files[i].name);
				(*files)[i].size = t->files[i].length;
			}
		}
	}
	if (t)
		free_torrent(t);
	free(t);
	return count;
}

int torrent_saved_files(const char *state_dir, const uint8_t hash[20], TorrentFile **files, char **select)
{
	*files = NULL;
	*select = NULL;
	char hex[41], path[TORRENT_DIR + 64];
	hex_of(hash, hex);
	snprintf(path, sizeof path, "%s/%.32s.tf", state_dir, hex);
	size_t len = 0;
	uint8_t *data = read_whole(path, METADATA_MAX + TRACKERS * 300 + 64, &len);
	const int count = data ? torrent_look_files(data, len, files) : -1;
	free(data);
	if (count < 0)
		return -1;
	*select = calloc((size_t)count + 1, 1);
	if (!*select) {
		free(*files);
		*files = NULL;
		return -1;
	}
	memset(*select, '1', (size_t)count);
	// The choice, from the sixth line of the saved state after its mark.
	snprintf(path, sizeof path, "%s/%.32s.st", state_dir, hex);
	data = read_whole(path, 1024 * 1024, &len);
	if (data && len > 5 && (!memcmp(data, "MDT2\n", 5) || !memcmp(data, "MDT3\n", 5))) {
		size_t at = 5;
		for (int line = 0; line < 5 && at < len; at++)
			line += data[at] == '\n';
		for (int i = 0; i < count && at < len && (data[at] == '0' || data[at] == '1'); i++, at++)
			(*select)[i] = (char)data[at];
	}
	free(data);
	return count;
}

void torrent_command(const uint8_t hash[20], TorrentCommand command)
{
	Note *const note = calloc(1, sizeof *note);
	if (!note)
		return;
	note->kind = NOTE_COMMAND;
	memcpy(note->hash, hash, 20);
	note->command = command;
	(void)leave_note(note);
}

int torrent_snapshot(TorrentInfo *out, int max)
{
	pthread_mutex_lock(&shared_lock);
	const int n = shown_count < max ? shown_count : max;
	memcpy(out, shown, (size_t)n * sizeof *out);
	pthread_mutex_unlock(&shared_lock);
	return n;
}

void torrent_test_peer(const char *address, int port)
{
	unsigned a, b, c, d;
	if (sscanf(address, "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
		test_peer.ip = a << 24 | b << 16 | c << 8 | d;
		test_peer.port = (uint16_t)port;
	}
}

void torrent_test_dht(const char *address, int port)
{
	unsigned a, b, c, d;
	if (sscanf(address, "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
		test_dht.ip = a << 24 | b << 16 | c << 8 | d;
		test_dht.port = (uint16_t)port;
	}
}

void torrent_test_port(int port)
{
	test_port = port;
}
