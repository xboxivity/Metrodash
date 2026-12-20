// Four threads of the player's own, beside the ones FFmpeg decodes pictures on:
//   reader   opens the file, reads packets into a queue for pictures and one for sound, takes in the subtitles, and
//            goes to other places when asked
//   picture  decodes pictures and gives them to the screen to keep
//   sound    decodes sound and converts it to the console's 48 kHz into a ring of samples
//   feeder   hands the ring to the console's sound output, and so keeps the time pictures are shown by
// One lock guards what they share, and one condition, told of every change, wakes whoever waits.
//
// Going to another place starts a new run: the reader moves in the file, empties the queues, the ring and the ready
// pictures, and counts the run's number on. The decoders see the number change with their next packet, drop what they
// hold, and whatever they were still carrying of the old run is thrown away as it arrives.

#include "player.h"

#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>

#include "fsx.h"
#include "subs.h"
#include "xsdk/audio.h"
#include "xsdk/thread.h"

enum {
	IO_BYTES = 512 * 1024,
	// Reading ahead stops at this many bytes, or once both queues hold a few seconds.
	QUEUE_PACKETS = 2048,
	READ_BYTES_MAX = 48 * 1024 * 1024,
	PICTURES_ENOUGH = 120,
	SOUNDS_ENOUGH = 200,
	RATE = XSDK_AUDIO_RATE_HZ,
	FRAME = XSDK_AUDIO_FRAME_SAMPLES,
	CHANNELS = XSDK_AUDIO_CHANNELS,
	// Samples a channel the ring holds, two seconds, and what must be there to start: less after going to a place, to
	// be quick about it.
	RING = RATE * 2,
	RING_TO_START = RATE / 2,
	RING_TO_RESUME = RATE / 5,
	PICTURES_TO_RESUME = 4,
	// The longest the driver can be fed ahead, 85 ms, as the decoders keep the console busy.
	AHEAD = XSDK_AUDIO_FRAMES_AHEAD_MAX,
	FEED_WAIT_MS = 100,
	DECODE_THREADS = 6,
	// The largest .srt file read, and the streams looked at for tracks.
	SRT_BYTES_MAX = 4 * 1024 * 1024,
	STREAMS_MAX = 64,
	// The console's hardware threads the player's own go on; the drawing thread has 0.
	PLACE_READER = 1,
	PLACE_SOUND = 3,
	PLACE_PICTURE = 5,
	// Where decoded pictures are copied for the screen; shared with the sound, which has little to do and whose feeder
	// goes first.
	PLACE_KEEPER = 3,
	FEEDER_PRIORITY = 2,
};

// Seconds. A picture due within half a refresh shows now.
static const double HALF_REFRESH = 0.008;
// A picture this far behind isn't worth keeping, but one is kept this often whatever; this far behind, the decoder
// leaves out the pictures nothing else is built from.
static const double LATE = 0.05, KEEP_EVERY = 0.25, VERY_LATE = 0.25;
// Sound whose time is this far from where the ring has got to is padded or cut, and a run's first sound is placed to
// this exactness; further than JUMP, the time is taken from the file.
static const double SYNC_GAP = 0.05, FIRST_GAP = 0.001, JUMP = 10.0;
// How long the time runs on by itself past the last it was set.
static const double RUN_ON = 0.1;
// The sound output takes its frames a few ms early or late; the time moves this much of the way to what each says,
// if that's near, so that pictures keep an even rhythm.
static const double SMOOTH = 0.05, SMOOTH_WITHIN = 0.02;
// Going to a place: it must be at least this far the way asked for, and one from the file's list is taken only if it's
// this near what was asked.
static const double MOVE_AT_LEAST = 1.0, NEAR = 20.0;
// Decoding up to an exact place leaves out what it can until this long before it.
static const double PREROLL_ALL = 1.0;

typedef struct {
	AVPacket *packet[QUEUE_PACKETS];
	int head, count;
	size_t bytes;
} Queue;

enum { SLOT_FREE, SLOT_FILLING, SLOT_READY, SLOT_TAKEN };

typedef struct {
	char name[80];
	// In the file, or -1 for an .srt file beside it.
	int stream;
	CueKind kind;
	double base;
	CueList cues;
} SubtitleTrack;

// A place asked for.
typedef struct {
	bool wanted;
	// Counts the requests, so that one made while another is carried out isn't lost.
	uint32_t number;
	double to, from;
	// To the very place, as for a change of sound track, not to where the file is easiest taken up.
	bool exact;
	int audio_track;
	uint64_t asked_us;
} Request;

struct Player {
	pthread_mutex_t lock;
	pthread_cond_t changed;
	// Also read without the lock, by FFmpeg's interrupt callback.
	int quit;
	bool failed;
	char why[200];
	char path[FSX_PATH];
	char language[8];
	PlayerScreen screen;
	PlayerInfo info;

	// The reader's.
	FsxFile file;
	int64_t at, size;
	AVIOContext *io;
	AVFormatContext *format;
	int video_stream;
	// Each decoder is its own thread's, once open; a new sound decoder waits in audio_next for the next run.
	AVCodecContext *video, *audio, *audio_next;
	// Seconds taken off every time in the file, and the seconds the streams count in; kept here, as the file's own list
	// of streams may move while it's read.
	double zero, video_base, audio_base;

	PlayerTrack audio_track[PLAYER_TRACKS_MAX];
	int audio_stream_of[PLAYER_TRACKS_MAX];
	int audio_tracks, audio_now;
	SubtitleTrack sub[PLAYER_TRACKS_MAX];
	int subs, sub_now;

	Queue pictures, sounds;
	// The file is read to its end; the reader is waiting for room.
	bool read_done, read_full;

	uint32_t run;
	Request request;
	// The run's first picture has said where the run begins; until then its sound waits.
	bool landed;
	// For a run to an exact place: pictures before it are only decoded.
	double skip_until;
	uint64_t run_asked_us;

	uint8_t slot_state[PLAYER_SLOTS_MAX];
	double slot_time[PLAYER_SLOTS_MAX];
	int ready[PLAYER_SLOTS_MAX];
	int ready_head, ready_count;
	// The slot last handed to the drawing thread, or -1.
	int current;
	bool video_done;
	// A decoded picture on its way from the decoding thread to the one that copies it for the screen: one at a time.
	AVFrame *hand;
	double hand_time;
	uint32_t hand_run;
	bool hand_full, hand_busy, hand_end;

	// 0 without sound.
	int channels;
	float *ring;
	uint32_t ring_at, ring_count;
	// The time of the sample after the ring's last.
	double ring_end;
	// sounded: some of this run's sound has been put in the ring.
	bool audio_done, audio_open, starving, sounded;

	// The time was anchor at anchor_us.
	bool started, paused;
	double anchor, paused_at;
	uint64_t anchor_us;

	PlayerStats stats;
	pthread_t reader, picture, sound, feeder;
	bool has_reader, has_picture, has_sound, has_feeder;
};

static uint64_t now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

static void lock(Player *p)
{
	pthread_mutex_lock(&p->lock);
}

static void unlock(Player *p)
{
	pthread_mutex_unlock(&p->lock);
}

static void changed(Player *p)
{
	pthread_cond_broadcast(&p->changed);
}

static void wait_change(Player *p)
{
	pthread_cond_wait(&p->changed, &p->lock);
}

static bool quitting(Player *p)
{
	return __atomic_load_n(&p->quit, __ATOMIC_RELAXED);
}

// The first reason is the one kept.
static void fail(Player *p, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void fail(Player *p, const char *format, ...)
{
	lock(p);
	if (!p->failed && !quitting(p)) {
		va_list list;
		va_start(list, format);
		vsnprintf(p->why, sizeof p->why, format, list);
		va_end(list);
		p->failed = true;
		changed(p);
	}
	unlock(p);
}

static void count_error(Player *p)
{
	lock(p);
	p->stats.errors++;
	unlock(p);
}

// ---- the time, all with the lock held

static double time_now(const Player *p)
{
	if (!p->started)
		return p->paused ? p->paused_at : p->anchor;
	double since = (double)(now_us() - p->anchor_us) / 1e6;
	if (p->paused) {
		// Runs on, as the sound already handed over does, to where it paused.
		const double at = p->anchor + since;
		return at < p->paused_at ? at : p->paused_at;
	}
	if (since > RUN_ON)
		since = RUN_ON;
	return p->anchor + since;
}

static void set_time(Player *p, double time)
{
	p->anchor = time;
	p->anchor_us = now_us();
}

// The time of the next sample the console will be given.
static double ring_head_time(const Player *p)
{
	return p->ring_end - (double)p->ring_count / RATE;
}

// Whether the reader can't get to more of a queue's packets until the other queue is used up, as in a file with its
// sound stored far from its pictures.
static bool cut_off(const Player *p, const Queue *q)
{
	return p->read_full && !q->count;
}

// Whether there's no sound to keep time by: none in the file, none left, or none to be had.
static bool clock_free(const Player *p)
{
	return !p->channels || (p->ring_count < FRAME && (p->audio_done || cut_off(p, &p->sounds)));
}

// Starts the time once there's enough to play without stopping at once.
static void try_start(Player *p)
{
	if (p->started || p->failed || p->request.wanted)
		return;
	const int enough = p->run ? PICTURES_TO_RESUME : p->screen.slots - 3;
	const uint32_t samples = p->run ? RING_TO_RESUME : RING_TO_START;
	const bool pictures = p->video_done || p->ready_count >= enough || cut_off(p, &p->pictures);
	const bool sound = !p->channels || p->audio_done || cut_off(p, &p->sounds) || p->ring_count >= samples;
	if (!pictures || !sound)
		return;
	double first = p->anchor;
	if (p->channels && p->ring_count)
		first = ring_head_time(p);
	else if (p->ready_count)
		first = p->slot_time[p->ready[p->ready_head]];
	p->started = true;
	set_time(p, first);
	if (p->paused)
		p->paused_at = first;
	if (p->run)
		p->stats.seek_ms = (uint32_t)((now_us() - p->run_asked_us) / 1000);
	changed(p);
}

// ---- reading

static int source_read(void *opaque, uint8_t *buffer, int len)
{
	Player *const p = opaque;
	if (quitting(p))
		return AVERROR_EXIT;
	const int64_t got = fsx_read(p->file, (uint64_t)p->at, buffer, (size_t)len);
	if (got < 0)
		return AVERROR(EIO);
	if (!got)
		return AVERROR_EOF;
	p->at += got;
	lock(p);
	p->stats.bytes_read += (uint64_t)got;
	unlock(p);
	return (int)got;
}

static int64_t source_seek(void *opaque, int64_t offset, int whence)
{
	Player *const p = opaque;
	if (whence == AVSEEK_SIZE)
		return p->size;
	whence &= ~AVSEEK_FORCE;
	const int64_t to = whence == SEEK_SET ? offset : whence == SEEK_CUR ? p->at + offset : p->size + offset;
	if (to < 0)
		return AVERROR(EINVAL);
	p->at = to;
	return to;
}

static int interrupted(void *opaque)
{
	return quitting(opaque);
}

static void queue_put(Queue *q, AVPacket *packet)
{
	q->packet[(q->head + q->count) % QUEUE_PACKETS] = packet;
	q->count++;
	q->bytes += (size_t)packet->size;
}

static AVPacket *queue_take(Queue *q)
{
	AVPacket *const packet = q->packet[q->head];
	q->head = (q->head + 1) % QUEUE_PACKETS;
	q->count--;
	q->bytes -= (size_t)packet->size;
	return packet;
}

static void queue_empty(Queue *q)
{
	while (q->count) {
		AVPacket *packet = queue_take(q);
		av_packet_free(&packet);
	}
}

static bool read_enough(const Player *p)
{
	if (p->pictures.count >= QUEUE_PACKETS || p->sounds.count >= QUEUE_PACKETS)
		return true;
	if (p->pictures.bytes + p->sounds.bytes >= READ_BYTES_MAX)
		return true;
	return p->pictures.count >= PICTURES_ENOUGH && (!p->channels || p->sounds.count >= SOUNDS_ENOUGH);
}

// ---- tracks

static const char *tag_of(const AVStream *stream, const char *key)
{
	const AVDictionaryEntry *const entry = av_dict_get(stream->metadata, key, NULL, 0);
	return entry ? entry->value : "";
}

static const char *language_name(const char *code)
{
	static const char *const names[][2] = { { "eng", "English" }, { "ukr", "Ukrainian" }, { "rus", "Russian" },
		{ "ger", "German" }, { "deu", "German" }, { "fre", "French" }, { "fra", "French" }, { "spa", "Spanish" },
		{ "ita", "Italian" }, { "por", "Portuguese" }, { "pol", "Polish" }, { "tur", "Turkish" }, { "dut", "Dutch" },
		{ "nld", "Dutch" }, { "swe", "Swedish" }, { "nor", "Norwegian" }, { "dan", "Danish" }, { "fin", "Finnish" },
		{ "cze", "Czech" }, { "ces", "Czech" }, { "hun", "Hungarian" }, { "gre", "Greek" }, { "ell", "Greek" },
		{ "jpn", "Japanese" }, { "kor", "Korean" }, { "chi", "Chinese" }, { "zho", "Chinese" }, { "ara", "Arabic" } };
	for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
		if (!strcmp(code, names[i][0]))
			return names[i][1];
	return code;
}

// "English", or the track's number, with what else tells it apart.
static void track_name(char *out, size_t out_bytes, const AVStream *stream, int number, const char *what)
{
	const char *const language = tag_of(stream, "language"), *const title = tag_of(stream, "title");
	char first[32];
	if (language[0] && strcmp(language, "und"))
		snprintf(first, sizeof first, "%.30s", language_name(language));
	else
		snprintf(first, sizeof first, "Track %d", number + 1);
	snprintf(out, out_bytes, "%s%s%.10s%s%.30s", first, what[0] ? ", " : "", what, title[0] ? " - " : "", title);
	// A title cut in the middle of a character loses the rest of it.
	size_t length = strlen(out);
	size_t start = length;
	while (start && (out[start - 1] & 0xC0) == 0x80)
		start--;
	if (start && (out[start - 1] & 0xC0) == 0xC0) {
		const unsigned char lead = (unsigned char)out[start - 1];
		const size_t wanted = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
		if (length - start + 1 < wanted)
			out[start - 1] = 0;
	}
}

// The sound tracks that can be decoded, and the one to start with: in the wanted language if there is one, else
// FFmpeg's choice.
static void list_audio(Player *p, int video)
{
	AVFormatContext *const f = p->format;
	const int best = av_find_best_stream(f, AVMEDIA_TYPE_AUDIO, -1, video, NULL, 0);
	int chosen = -1, fallback = 0;
	for (unsigned i = 0; i < f->nb_streams && i < STREAMS_MAX && p->audio_tracks < PLAYER_TRACKS_MAX; i++) {
		const AVStream *const s = f->streams[i];
		if (s->codecpar->codec_type != AVMEDIA_TYPE_AUDIO || !avcodec_find_decoder(s->codecpar->codec_id))
			continue;
		const int n = p->audio_tracks++;
		p->audio_stream_of[n] = (int)i;
		const int channels = s->codecpar->ch_layout.nb_channels;
		char what[24];
		snprintf(what, sizeof what, "%s", channels == 1 ? "mono" : channels == 2 ? "stereo" : channels == 6 ? "5.1" :
			channels == 8 ? "7.1" : "surround");
		track_name(p->audio_track[n].name, sizeof p->audio_track[n].name, s, n, what);
		if (chosen < 0 && p->language[0] && !strcmp(tag_of(s, "language"), p->language))
			chosen = n;
		if ((int)i == best)
			fallback = n;
	}
	p->audio_now = p->audio_tracks ? chosen >= 0 ? chosen : fallback : -1;
}

static bool text_kind(enum AVCodecID codec, CueKind *kind)
{
	switch (codec) {
	case AV_CODEC_ID_SUBRIP:
	case AV_CODEC_ID_TEXT:
	case AV_CODEC_ID_WEBVTT:
		*kind = CUE_PLAIN;
		return true;
	case AV_CODEC_ID_ASS:
	case AV_CODEC_ID_SSA:
		*kind = CUE_ASS;
		return true;
	case AV_CODEC_ID_MOV_TEXT:
		*kind = CUE_MP4;
		return true;
	default:
		return false;
	}
}

static void load_srt(Player *p, const char *path, const char *name)
{
	if (p->subs >= PLAYER_TRACKS_MAX)
		return;
	const FsxFile file = fsx_open(path, FSX_READ);
	if (file == FSX_NONE)
		return;
	const int64_t size = fsx_size(file);
	if (size > 0 && size <= SRT_BYTES_MAX) {
		uint8_t *const data = malloc((size_t)size);
		if (data && fsx_read(file, 0, data, (size_t)size) == size) {
			SubtitleTrack *const t = &p->sub[p->subs];
			*t = (SubtitleTrack){ .stream = -1 };
			cues_load_srt(&t->cues, data, (size_t)size);
			if (t->cues.count) {
				snprintf(t->name, sizeof t->name, "%s", name);
				p->subs++;
			}
		}
		free(data);
	}
	fsx_close(file);
}

// The .srt files beside the video named as it is, "film.srt", or with more after the name, "film.en.srt".
static void list_srt_files(Player *p)
{
	const char *const slash = strrchr(p->path, '/');
	if (!slash)
		return;
	char folder[FSX_PATH], stem[FSX_NAME];
	snprintf(folder, sizeof folder, "%.*s", (int)(slash - p->path), p->path);
	snprintf(stem, sizeof stem, "%.255s", slash + 1);
	char *const dot = strrchr(stem, '.');
	if (dot)
		*dot = 0;
	const size_t length = strlen(stem);
	FsxDir *const dir = fsx_dir_open(folder);
	if (!dir)
		return;
	char name[FSX_NAME];
	while (!quitting(p) && fsx_dir_next(dir, name)) {
		const size_t size = strlen(name);
		if (size < length + 4 || strncasecmp(name, stem, length) || strcasecmp(name + size - 4, ".srt") ||
			name[length] != '.')
			continue;
		char path[FSX_PATH], called[80];
		if (!fsx_join(path, sizeof path, folder, name))
			continue;
		if (size > length + 5)
			snprintf(called, sizeof called, "File: %.*s", (int)(size - length - 5 > 40 ? 40 : size - length - 5),
				name + length + 1);
		else
			snprintf(called, sizeof called, "File");
		load_srt(p, path, called);
	}
	fsx_dir_close(dir);
}

// The file to start with: named for the wanted language ("film.eng.srt" or "film.en.srt"), else for none
// ("film.srt"), else the first.
static int best_file(const Player *p, int files)
{
	int plain = 0;
	for (int i = 0; i < files; i++) {
		const char *const name = p->sub[i].name;
		if (!strcmp(name, "File"))
			plain = i;
		else if (p->language[0] && !strncmp(name, "File: ", 6) &&
			(!strcasecmp(name + 6, p->language) || (strlen(name + 6) == 2 && !strncasecmp(name + 6, p->language, 2))))
			return i;
	}
	return plain;
}

// The .srt files and the file's own text tracks, and the one to start with: a file, else a track in the wanted
// language, else the first.
static void list_subtitles(Player *p)
{
	list_srt_files(p);
	const int files = p->subs;
	AVFormatContext *const f = p->format;
	int chosen = -1;
	for (unsigned i = 0; i < f->nb_streams && i < STREAMS_MAX && p->subs < PLAYER_TRACKS_MAX; i++) {
		const AVStream *const s = f->streams[i];
		CueKind kind;
		if (s->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE || !text_kind(s->codecpar->codec_id, &kind))
			continue;
		SubtitleTrack *const t = &p->sub[p->subs];
		*t = (SubtitleTrack){ .stream = (int)i, .kind = kind, .base = av_q2d(s->time_base) };
		track_name(t->name, sizeof t->name, s, p->subs - files, "");
		if (chosen < 0 && p->language[0] && !strcmp(tag_of(s, "language"), p->language))
			chosen = p->subs;
		p->subs++;
	}
	p->sub_now = !p->subs ? -1 : files ? best_file(p, files) : chosen >= 0 ? chosen : 0;
}

// ---- opening

static AVCodecContext *open_decoder(const AVStream *stream, int threads)
{
	const AVCodec *const codec = avcodec_find_decoder(stream->codecpar->codec_id);
	AVCodecContext *c = codec ? avcodec_alloc_context3(codec) : NULL;
	if (!c || avcodec_parameters_to_context(c, stream->codecpar) < 0) {
		avcodec_free_context(&c);
		return NULL;
	}
	c->pkt_timebase = stream->time_base;
	c->thread_count = threads;
	c->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
	if (avcodec_open2(c, codec, NULL) < 0)
		avcodec_free_context(&c);
	return c;
}

// The channels a track is sent to the console as.
static int channels_for(const AVStream *stream)
{
	XsdkAudioSpeakers speakers = XSDK_AUDIO_SPEAKERS_STEREO;
	(void)xsdk_audio_speakers(&speakers);
	return speakers == XSDK_AUDIO_SPEAKERS_SURROUND && stream->codecpar->ch_layout.nb_channels > 2 ? 6 : 2;
}

static void describe_audio(PlayerInfo *info, const AVStream *stream)
{
	const AVCodecParameters *const par = stream->codecpar;
	const char *const language = tag_of(stream, "language");
	info->audio_channels = channels_for(stream);
	snprintf(info->audio, sizeof info->audio, "%.40s, %d channel%s%s%.12s", avcodec_get_name(par->codec_id),
		par->ch_layout.nb_channels, par->ch_layout.nb_channels == 1 ? "" : "s", language[0] ? ", " : "", language);
}

// Which of the file's streams are read.
static void choose_streams(Player *p)
{
	AVFormatContext *const f = p->format;
	for (unsigned i = 0; i < f->nb_streams; i++) {
		bool wanted = (int)i == p->video_stream ||
			(p->audio_now >= 0 && (int)i == p->audio_stream_of[p->audio_now]);
		for (int s = 0; s < p->subs; s++)
			wanted |= p->sub[s].stream == (int)i;
		f->streams[i]->discard = wanted ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
	}
}

static bool open_file(Player *p)
{
	p->file = fsx_open(p->path, FSX_READ);
	if (p->file == FSX_NONE) {
		fail(p, "The file can't be opened.");
		return false;
	}
	p->size = fsx_size(p->file);
	uint8_t *buffer = av_malloc(IO_BYTES);
	if (buffer)
		p->io = avio_alloc_context(buffer, IO_BYTES, 0, p, source_read, NULL, source_seek);
	if (!p->io) {
		av_free(buffer);
		fail(p, "Out of memory.");
		return false;
	}
	p->format = avformat_alloc_context();
	if (!p->format) {
		fail(p, "Out of memory.");
		return false;
	}
	p->format->pb = p->io;
	p->format->interrupt_callback = (AVIOInterruptCB){ interrupted, p };
	const char *const slash = strrchr(p->path, '/');
	// A failure here frees the context.
	if (avformat_open_input(&p->format, slash ? slash + 1 : p->path, NULL, NULL) < 0 ||
		avformat_find_stream_info(p->format, NULL) < 0) {
		fail(p, "This isn't a video file the player knows.");
		return false;
	}
	AVFormatContext *const f = p->format;
	int video = av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	// A cover picture kept in the file isn't a video.
	if (video >= 0 && (f->streams[video]->disposition & AV_DISPOSITION_ATTACHED_PIC))
		video = -1;
	if (video < 0) {
		fail(p, "There's no video in this file.");
		return false;
	}
	const AVStream *const picture = f->streams[video];
	p->video = open_decoder(picture, DECODE_THREADS);
	if (!p->video) {
		fail(p, "No decoder for this video (%s).", avcodec_get_name(picture->codecpar->codec_id));
		return false;
	}
	lock(p);
	list_audio(p, video);
	unlock(p);
	if (p->audio_now >= 0) {
		p->audio = open_decoder(f->streams[p->audio_stream_of[p->audio_now]], 1);
		if (!p->audio)
			p->audio_now = -1;
	}
	// The files are read without the lock; nothing asks for subtitles before the width is told, below.
	list_subtitles(p);
	p->video_stream = video;
	choose_streams(p);

	PlayerInfo info = { 0 };
	info.width = picture->codecpar->width;
	info.height = picture->codecpar->height;
	info.duration = f->duration != AV_NOPTS_VALUE && f->duration > 0 ? (double)f->duration / AV_TIME_BASE : 0;
	const AVRational rate = picture->avg_frame_rate.num ? picture->avg_frame_rate : picture->r_frame_rate;
	info.frames_a_second = rate.den ? av_q2d(rate) : 0;
	snprintf(info.video, sizeof info.video, "%s", avcodec_get_name(picture->codecpar->codec_id));
	const int audio = p->audio_now >= 0 ? p->audio_stream_of[p->audio_now] : -1;
	if (audio >= 0) {
		describe_audio(&info, f->streams[audio]);
		p->ring = malloc((size_t)RING * CHANNELS * sizeof *p->ring);
		if (!p->ring) {
			fail(p, "Out of memory.");
			return false;
		}
		if (xsdk_audio_open(AHEAD) != STATUS_SUCCESS) {
			fail(p, "The sound output didn't open.");
			return false;
		}
		p->audio_open = true;
	}
	lock(p);
	p->zero = f->start_time != AV_NOPTS_VALUE ? (double)f->start_time / AV_TIME_BASE : 0;
	p->video_base = av_q2d(picture->time_base);
	p->audio_base = audio >= 0 ? av_q2d(f->streams[audio]->time_base) : 0;
	p->info = info;
	p->channels = info.audio_channels;
	unlock(p);
	return true;
}

// ---- going to a place

// The place in the file's list of those it can be taken up from, nearest the asked one the given way, or false.
static bool listed_place(Player *p, double to, int search, double *place)
{
	AVStream *const s = p->format->streams[p->video_stream];
	const int64_t stamp = (int64_t)((to + p->zero) / p->video_base);
	const int index = av_index_search_timestamp(s, stamp, search);
	if (index < 0)
		return false;
	const AVIndexEntry *const entry = avformat_index_get_entry(s, index);
	if (!entry)
		return false;
	*place = (double)entry->timestamp * p->video_base - p->zero;
	return fabs(*place - to) <= NEAR;
}

// Moves in the file; false if it can't. exact becomes true where only decoding can get to the asked place.
static bool move_to(Player *p, const Request *r, bool *exact)
{
	AVFormatContext *const f = p->format;
	const int64_t stamp = (int64_t)((r->to + p->zero) * AV_TIME_BASE);
	// To somewhere before the place: this also has the file's list of places read.
	if (av_seek_frame(f, -1, stamp, AVSEEK_FLAG_BACKWARD) < 0 && av_seek_frame(f, -1, stamp, 0) < 0)
		return false;
	*exact = r->exact;
	if (r->exact)
		return true;
	const bool onward = r->to >= r->from;
	double before = 0, after = 0, place = 0;
	bool found = false;
	if (listed_place(p, r->to, AVSEEK_FLAG_BACKWARD, &before) &&
		(onward ? before >= r->from + MOVE_AT_LEAST : before <= r->from - MOVE_AT_LEAST || before <= MOVE_AT_LEAST)) {
		place = before;
		found = true;
	}
	if (listed_place(p, r->to, 0, &after) &&
		(onward ? after >= r->from + MOVE_AT_LEAST : after <= r->from - MOVE_AT_LEAST) &&
		(!found || fabs(after - r->to) < fabs(place - r->to))) {
		place = after;
		found = true;
	}
	if (!found) {
		// Nothing listed that goes the right way: decode up to the place.
		*exact = true;
		return true;
	}
	const int64_t at = (int64_t)llround((place + p->zero) / p->video_base);
	if (av_seek_frame(f, p->video_stream, at, AVSEEK_FLAG_BACKWARD) < 0)
		*exact = true;
	return true;
}

// Carries out a request, on the reader's thread.
static void go_to(Player *p, const Request *r)
{
	AVCodecContext *decoder = NULL;
	int track = p->audio_now;
	if (r->audio_track != track && r->audio_track >= 0 && r->audio_track < p->audio_tracks) {
		decoder = open_decoder(p->format->streams[p->audio_stream_of[r->audio_track]], 1);
		if (decoder)
			track = r->audio_track;
	}
	const int before = p->audio_now;
	lock(p);
	p->audio_now = track;
	unlock(p);
	choose_streams(p);
	bool exact = false;
	const bool moved = move_to(p, r, &exact);

	lock(p);
	if (!moved) {
		p->audio_now = before;
		p->stats.seeks_failed++;
		if (p->request.number == r->number)
			p->request.wanted = false;
		changed(p);
		unlock(p);
		choose_streams(p);
		avcodec_free_context(&decoder);
		return;
	}
	if (decoder) {
		const AVStream *const stream = p->format->streams[p->audio_stream_of[track]];
		avcodec_free_context(&p->audio_next);
		p->audio_next = decoder;
		p->audio_base = av_q2d(stream->time_base);
		describe_audio(&p->info, stream);
		p->channels = p->info.audio_channels;
	}
	p->run++;
	p->stats.seeks++;
	p->run_asked_us = r->asked_us;
	queue_empty(&p->pictures);
	queue_empty(&p->sounds);
	p->read_done = p->read_full = false;
	while (p->ready_count) {
		p->slot_state[p->ready[p->ready_head]] = SLOT_FREE;
		p->ready_head = (p->ready_head + 1) % PLAYER_SLOTS_MAX;
		p->ready_count--;
	}
	p->video_done = p->audio_done = false;
	p->ring_at = p->ring_count = 0;
	p->ring_end = r->to;
	p->sounded = p->starving = false;
	// An exact run is known to begin at the place asked for; another begins where its first picture says.
	p->landed = exact;
	p->skip_until = exact ? r->to : -1e12;
	p->started = false;
	p->anchor = p->paused_at = r->to;
	if (p->request.number == r->number)
		p->request.wanted = false;
	changed(p);
	unlock(p);
}

// ---- pictures

static bool free_slot(const Player *p, int *slot)
{
	for (int i = 0; i < p->screen.slots; i++)
		if (p->slot_state[i] == SLOT_FREE) {
			*slot = i;
			return true;
		}
	return false;
}

typedef struct {
	uint32_t run;
	// When a picture was last kept, and how long that took.
	uint64_t kept_us;
	double keeping;
} Keeper;

// Hands a decoded picture to the screen to keep, unless it's of an old run, before the run's place, or too late to be
// worth it; false to stop.
static bool deliver(Player *p, const AVFrame *frame, double time, Keeper *k)
{
	lock(p);
	p->stats.decoded++;
	if (k->run != p->run) {
		unlock(p);
		return true;
	}
	if (!p->landed) {
		p->landed = true;
		p->ring_end = p->anchor = p->paused_at = time;
		changed(p);
	}
	if (time < p->skip_until - HALF_REFRESH) {
		unlock(p);
		return true;
	}
	// Late by the time it would be kept, going by how long the last took.
	if (p->started && !p->paused && time < time_now(p) + k->keeping - LATE &&
		(double)(now_us() - k->kept_us) / 1e6 < KEEP_EVERY) {
		p->stats.late++;
		unlock(p);
		return true;
	}
	int slot = 0;
	while (!quitting(p) && k->run == p->run && !free_slot(p, &slot))
		wait_change(p);
	if (quitting(p) || k->run != p->run) {
		const bool go = !quitting(p);
		unlock(p);
		return go;
	}
	p->slot_state[slot] = SLOT_FILLING;
	unlock(p);
	char why[120] = "This picture can't be shown.";
	const uint64_t began = now_us();
	if (!p->screen.store(p->screen.context, slot, frame, why, sizeof why)) {
		fail(p, "%s", why);
		return false;
	}
	k->kept_us = now_us();
	k->keeping = (double)(k->kept_us - began) / 1e6;
	lock(p);
	if (k->run != p->run) {
		p->slot_state[slot] = SLOT_FREE;
	} else {
		p->slot_state[slot] = SLOT_READY;
		p->slot_time[slot] = time;
		p->ready[(p->ready_head + p->ready_count) % PLAYER_SLOTS_MAX] = slot;
		p->ready_count++;
	}
	changed(p);
	unlock(p);
	return true;
}

// The next packet of a queue and the run it's of, or NULL at the file's end, once a run; false to stop. drained is the
// run whose end has been given.
static bool next_packet(Player *p, Queue *q, AVPacket **packet, uint32_t *run, uint32_t drained)
{
	lock(p);
	while (!quitting(p) && !p->failed && !q->count && !(p->read_done && drained != p->run))
		wait_change(p);
	const bool go = !quitting(p) && !p->failed;
	*packet = go && q->count ? queue_take(q) : NULL;
	*run = p->run;
	changed(p);
	unlock(p);
	return go;
}

// Copying a picture for the screen takes 10 ms and more at 1080p. On a thread of its own the decoder goes on being given
// packets meanwhile.
static void *keeper_main(void *argument)
{
	Player *const p = argument;
	(void)xsdk_thread_move(PLACE_KEEPER);
	AVFrame *frame = av_frame_alloc();
	if (!frame) {
		fail(p, "Out of memory.");
		return NULL;
	}
	Keeper k = { .run = 0, .kept_us = now_us() };
	bool go = true;
	while (go) {
		lock(p);
		while (!quitting(p) && !p->failed && !p->hand_full && !p->hand_end)
			wait_change(p);
		if (quitting(p) || p->failed || !p->hand_full) {
			unlock(p);
			break;
		}
		av_frame_move_ref(frame, p->hand);
		const double time = p->hand_time;
		if (p->hand_run != k.run) {
			k.run = p->hand_run;
			k.kept_us = now_us();
		}
		p->hand_full = false;
		p->hand_busy = true;
		changed(p);
		unlock(p);
		go = deliver(p, frame, time, &k);
		av_frame_unref(frame);
		lock(p);
		p->hand_busy = false;
		changed(p);
		unlock(p);
	}
	av_frame_free(&frame);
	return NULL;
}

// Gives the keeper a decoded picture, once it has taken the one before; false to stop.
static bool hand_over(Player *p, AVFrame *frame, double time, uint32_t run)
{
	lock(p);
	while (!quitting(p) && !p->failed && run == p->run && p->hand_full)
		wait_change(p);
	const bool go = !quitting(p) && !p->failed;
	if (go && run == p->run) {
		av_frame_move_ref(p->hand, frame);
		p->hand_time = time;
		p->hand_run = run;
		p->hand_full = true;
		changed(p);
	}
	unlock(p);
	return go;
}

static void *picture_main(void *argument)
{
	Player *const p = argument;
	(void)xsdk_thread_move(PLACE_PICTURE);
	AVCodecContext *const c = p->video;
	AVFrame *frame = av_frame_alloc();
	p->hand = av_frame_alloc();
	pthread_t keeper;
	// With game:/nocopythread.txt the pictures are copied on this thread, as before, to compare the two.
	FILE *const without = fopen("game:/nocopythread.txt", "rb");
	const bool apart = !without;
	if (without)
		fclose(without);
	Keeper here = { .run = 0, .kept_us = now_us() };
	if (!frame || !p->hand || (apart && pthread_create(&keeper, NULL, keeper_main, p))) {
		av_frame_free(&frame);
		av_frame_free(&p->hand);
		fail(p, "Out of memory.");
		return NULL;
	}
	const double step = p->info.frames_a_second > 0 ? 1 / p->info.frames_a_second : 1.0 / 24;
	const double base = p->video_base;
	uint32_t own_run = 0;
	double next = 0;
	uint32_t decoded = 0, drained = UINT32_MAX;
	bool ever = false;
	for (;;) {
		AVPacket *packet;
		uint32_t run;
		if (!next_packet(p, &p->pictures, &packet, &run, drained))
			break;
		if (run != own_run) {
			avcodec_flush_buffers(c);
			own_run = run;
			decoded = 0;
		}
		lock(p);
		const double behind = p->started && !p->paused && decoded ? time_now(p) - next : 0;
		// Well before an exact place, only what later pictures are built from need be decoded.
		const bool preroll = p->skip_until > -1e11 && (!decoded || next < p->skip_until - PREROLL_ALL);
		unlock(p);
		if (preroll || behind > VERY_LATE)
			c->skip_frame = AVDISCARD_NONREF;
		else if (behind < LATE)
			c->skip_frame = AVDISCARD_DEFAULT;
		const bool last = !packet;
		const int sent = avcodec_send_packet(c, packet);
		if (sent < 0 && sent != AVERROR_EOF)
			count_error(p);
		av_packet_free(&packet);
		bool go = true;
		while (go && avcodec_receive_frame(c, frame) >= 0) {
			const double time = frame->best_effort_timestamp != AV_NOPTS_VALUE ?
				(double)frame->best_effort_timestamp * base - p->zero : next;
			next = time + step;
			decoded++;
			ever = true;
			if (apart) {
				go = hand_over(p, frame, time, run);
			} else {
				if (here.run != run) {
					here.run = run;
					here.kept_us = now_us();
				}
				go = deliver(p, frame, time, &here);
			}
			av_frame_unref(frame);
		}
		if (!go)
			break;
		if (last) {
			// The end is the end only once the last picture has been copied.
			lock(p);
			while (!quitting(p) && !p->failed && run == p->run && (p->hand_full || p->hand_busy))
				wait_change(p);
			unlock(p);
			if (!ever && !run)
				fail(p, "None of this video could be decoded.");
			lock(p);
			if (run == p->run) {
				p->video_done = true;
				// A run with no picture lets its sound go on.
				p->landed = true;
				changed(p);
			}
			unlock(p);
			drained = run;
		}
	}
	lock(p);
	p->hand_end = true;
	changed(p);
	unlock(p);
	if (apart)
		pthread_join(keeper, NULL);
	av_frame_free(&p->hand);
	av_frame_free(&frame);
	return NULL;
}

// ---- sound

// Adds count samples a channel to the ring, from the channels of from, or silence; waits for room. The lock held;
// stops early if the run changes, and gives false to stop altogether.
static bool ring_put(Player *p, uint32_t run, float *const *from, int offset, int count)
{
	while (count > 0) {
		while (!quitting(p) && !p->failed && run == p->run && p->ring_count == RING)
			wait_change(p);
		if (quitting(p) || p->failed)
			return false;
		if (run != p->run)
			return true;
		const uint32_t end = (p->ring_at + p->ring_count) % RING;
		uint32_t part = RING - p->ring_count;
		if (part > RING - end)
			part = RING - end;
		if (part > (uint32_t)count)
			part = (uint32_t)count;
		for (int channel = 0; channel < CHANNELS; channel++) {
			float *const to = p->ring + (size_t)channel * RING + end;
			if (from && channel < p->channels)
				memcpy(to, from[channel] + offset, part * sizeof *to);
			else
				memset(to, 0, part * sizeof *to);
		}
		p->ring_count += part;
		p->ring_end += (double)part / RATE;
		offset += (int)part;
		count -= (int)part;
		changed(p);
	}
	return true;
}

// Puts converted sound that belongs at time into the ring, padded or cut to land there.
static bool ring_place(Player *p, uint32_t run, float *const *from, int count, bool timed, double time)
{
	lock(p);
	while (!quitting(p) && !p->failed && run == p->run && !p->landed)
		wait_change(p);
	if (quitting(p) || p->failed || run != p->run) {
		const bool go = !quitting(p) && !p->failed;
		unlock(p);
		return go;
	}
	int offset = 0;
	bool go = true;
	if (timed) {
		const double gap = time - p->ring_end, slack = p->sounded ? SYNC_GAP : FIRST_GAP;
		// Sound that starts long after the picture is waited for in silence; a leap later on is the file's own.
		if (p->sounded && (gap < -JUMP || gap > JUMP)) {
			p->ring_end = time;
		} else if (gap > slack) {
			go = ring_put(p, run, NULL, 0, (int)lround(gap * RATE));
		} else if (gap < -slack) {
			const double cut = -gap * RATE;
			offset = cut < count ? (int)lround(cut) : count;
		}
	}
	if (go && offset < count) {
		go = ring_put(p, run, from, offset, count - offset);
		if (run == p->run)
			p->sounded = true;
	}
	unlock(p);
	return go;
}

typedef struct {
	SwrContext *swr;
	// What swr was made for.
	AVChannelLayout layout;
	int format, rate, channels;
	float *out[CHANNELS];
	int room;
	uint32_t run;
	// Sound of more than two channels played on two: its sum can go past full volume, which the limiter holds back. duck is how
	// much it is turned down now (0 to 1), kept from one frame to the next.
	bool limit;
	float duck;
} Converter;

static void converter_free(Converter *v)
{
	swr_free(&v->swr);
	av_channel_layout_uninit(&v->layout);
	free(v->out[0]);
	*v = (Converter){ 0 };
}

static bool converter_room(Converter *v, int samples)
{
	if (samples <= v->room)
		return true;
	float *const memory = malloc((size_t)samples * (size_t)v->channels * sizeof *memory);
	if (!memory)
		return false;
	free(v->out[0]);
	for (int i = 0; i < v->channels; i++)
		v->out[i] = memory + (size_t)i * (size_t)samples;
	v->room = samples;
	return true;
}

// Converts a frame, or with NULL what the converter still holds, and puts it in the ring; false to stop.
static bool convert(Player *p, Converter *v, const AVFrame *frame, double base)
{
	if (frame && (!v->swr || v->format != frame->format || v->rate != frame->sample_rate ||
			av_channel_layout_compare(&v->layout, &frame->ch_layout))) {
		swr_free(&v->swr);
		av_channel_layout_uninit(&v->layout);
		AVChannelLayout in = { 0 };
		if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC)
			av_channel_layout_default(&in, frame->ch_layout.nb_channels);
		else if (av_channel_layout_copy(&in, &frame->ch_layout) < 0)
			return false;
		const AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO, surround = AV_CHANNEL_LAYOUT_5POINT1_BACK;
		const bool made = swr_alloc_set_opts2(&v->swr, v->channels == 6 ? &surround : &stereo, AV_SAMPLE_FMT_FLTP, RATE,
							  &in, frame->format, frame->sample_rate, 0, NULL) >= 0 &&
			// Mixed down to two channels, the voices (the centre) stay as loud as in a stereo mix: the centre goes in at full volume, not
			// at 0.71, and the mix is not scaled down to stay under full volume (that made voices quiet). The limiter below holds back
			// the peaks that go over.
			av_opt_set_double(v->swr, "center_mix_level", 1.0, 0) >= 0 && av_opt_set_double(v->swr, "surround_mix_level", 0.707, 0) >= 0 &&
			av_opt_set_double(v->swr, "lfe_mix_level", 0.0, 0) >= 0 && av_opt_set_double(v->swr, "rematrix_maxval", 1000.0, 0) >= 0 &&
			swr_init(v->swr) >= 0;
		v->limit = v->channels == 2 && in.nb_channels > 2;
		av_channel_layout_uninit(&in);
		if (!made || av_channel_layout_copy(&v->layout, &frame->ch_layout) < 0) {
			swr_free(&v->swr);
			fail(p, "This sound can't be converted.");
			return false;
		}
		v->format = frame->format;
		v->rate = frame->sample_rate;
	}
	if (!v->swr)
		return true;
	// What the converter holds comes out first, so this frame's first sample lands that much later.
	const int64_t held = swr_get_delay(v->swr, RATE);
	const int most = swr_get_out_samples(v->swr, frame ? frame->nb_samples : 0);
	if (most <= 0)
		return true;
	if (!converter_room(v, most)) {
		fail(p, "Out of memory.");
		return false;
	}
	uint8_t *out[CHANNELS] = { 0 };
	for (int i = 0; i < v->channels; i++)
		out[i] = (uint8_t *)v->out[i];
	const int count = swr_convert(v->swr, out, v->room, frame ? (const uint8_t *const *)frame->extended_data : NULL,
		frame ? frame->nb_samples : 0);
	if (count <= 0)
		return true;
	if (v->limit) {
		// Turned down at once as far as a peak needs, and let back up slowly (about 40 ms at 48 kHz).
		float duck = v->duck;
		for (int i = 0; i < count; i++) {
			const float left = v->out[0][i], right = v->out[1][i];
			const float a = left < 0 ? -left : left, b = right < 0 ? -right : right;
			const float peak = a > b ? a : b;
			const float need = peak > 1.0f ? 1.0f - 1.0f / peak : 0.0f;
			duck = need > duck ? need : duck - duck * 0.0005f;
			v->out[0][i] = left * (1.0f - duck);
			v->out[1][i] = right * (1.0f - duck);
		}
		v->duck = duck;
	}
	const bool timed = frame && frame->best_effort_timestamp != AV_NOPTS_VALUE;
	const double time = timed ? (double)frame->best_effort_timestamp * base - p->zero - (double)held / RATE : 0;
	return ring_place(p, v->run, v->out, count, timed, time);
}

static void *sound_main(void *argument)
{
	Player *const p = argument;
	(void)xsdk_thread_move(PLACE_SOUND);
	AVFrame *frame = av_frame_alloc();
	Converter v = { 0 };
	if (!frame) {
		fail(p, "Out of memory.");
		return NULL;
	}
	double base = p->audio_base;
	v.channels = p->channels;
	uint32_t drained = UINT32_MAX;
	for (;;) {
		AVPacket *packet;
		uint32_t run;
		if (!next_packet(p, &p->sounds, &packet, &run, drained))
			break;
		if (run != v.run) {
			converter_free(&v);
			lock(p);
			if (p->audio_next) {
				avcodec_free_context(&p->audio);
				p->audio = p->audio_next;
				p->audio_next = NULL;
			}
			base = p->audio_base;
			v.channels = p->channels;
			v.run = p->run;
			// The packet taken is of an older run if another has begun since.
			const bool stale = run != p->run;
			unlock(p);
			avcodec_flush_buffers(p->audio);
			if (stale) {
				av_packet_free(&packet);
				continue;
			}
		}
		const bool last = !packet;
		const int sent = avcodec_send_packet(p->audio, packet);
		if (sent < 0 && sent != AVERROR_EOF)
			count_error(p);
		av_packet_free(&packet);
		bool go = true;
		while (go && avcodec_receive_frame(p->audio, frame) >= 0) {
			go = convert(p, &v, frame, base);
			av_frame_unref(frame);
		}
		if (!go)
			break;
		if (last) {
			if (!convert(p, &v, NULL, base))
				break;
			lock(p);
			if (run == p->run) {
				p->audio_done = true;
				changed(p);
			}
			unlock(p);
			drained = run;
		}
	}
	converter_free(&v);
	av_frame_free(&frame);
	return NULL;
}

// Whether there's a frame to hand over now: a whole one, or what's left at the end.
static bool can_feed(const Player *p)
{
	return p->started && !p->paused && !p->failed && !p->request.wanted &&
		(p->ring_count >= FRAME || (p->audio_done && p->ring_count));
}

static void *feeder_main(void *argument)
{
	Player *const p = argument;
	(void)xsdk_thread_move(PLACE_SOUND);
	(void)xsdk_thread_set_priority(XSDK_CURRENT_THREAD, FEEDER_PRIORITY, NULL);
	uint32_t queued = 0;
	for (;;) {
		lock(p);
		while (!quitting(p) && !can_feed(p)) {
			if (p->started && !p->paused && !p->audio_done && !p->starving && !p->request.wanted) {
				p->starving = true;
				p->stats.starved++;
			}
			wait_change(p);
		}
		unlock(p);
		if (quitting(p))
			break;
		float *out;
		const NTSTATUS status = xsdk_audio_next_frame(FEED_WAIT_MS, &out);
		if (status == STATUS_IO_TIMEOUT)
			continue;
		if (status != STATUS_SUCCESS)
			break;
		lock(p);
		if (!can_feed(p)) {
			// The same frame is given again next time.
			unlock(p);
			continue;
		}
		p->starving = false;
		const double head = ring_head_time(p);
		const uint32_t count = p->ring_count < FRAME ? p->ring_count : FRAME;
		for (int channel = 0; channel < CHANNELS; channel++)
			for (uint32_t i = 0; i < FRAME; i++) {
				float sample = i < count ? p->ring[(size_t)channel * RING + (p->ring_at + i) % RING] : 0.0f;
				sample = sample > 1.0f ? 1.0f : sample >= -1.0f ? sample : -1.0f;
				out[channel * FRAME + (int)i] = sample;
			}
		p->ring_at = (p->ring_at + count) % RING;
		p->ring_count -= count;
		// This frame is heard once those queued before it have played.
		XsdkAudioStats stats;
		xsdk_audio_stats(&stats);
		const uint32_t ahead = queued - stats.played;
		double heard = head - (double)ahead * FRAME / RATE;
		const double expected = time_now(p);
		if (fabs(heard - expected) < SMOOTH_WITHIN)
			heard = expected + (heard - expected) * SMOOTH;
		set_time(p, heard);
		xsdk_audio_queue_frame();
		queued++;
		changed(p);
		unlock(p);
	}
	return NULL;
}

// ---- the reader

// A subtitle's packet, into its track.
static void take_subtitle(Player *p, SubtitleTrack *t, const AVPacket *packet)
{
	const int64_t stamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
	if (stamp == AV_NOPTS_VALUE)
		return;
	const double from = (double)stamp * t->base - p->zero;
	const double to = packet->duration > 0 ? from + (double)packet->duration * t->base : from;
	lock(p);
	cues_add_packet(&t->cues, t->kind, from, to, packet->data, (size_t)packet->size);
	unlock(p);
}

static void *reader_main(void *argument)
{
	Player *const p = argument;
	(void)xsdk_thread_move(PLACE_READER);
	if (!open_file(p))
		return NULL;
	p->has_picture = !pthread_create(&p->picture, NULL, picture_main, p);
	if (p->channels) {
		p->has_sound = !pthread_create(&p->sound, NULL, sound_main, p);
		p->has_feeder = !pthread_create(&p->feeder, NULL, feeder_main, p);
	}
	if (!p->has_picture || (p->channels && (!p->has_sound || !p->has_feeder))) {
		fail(p, "A thread didn't start.");
		return NULL;
	}
	for (;;) {
		lock(p);
		while (!quitting(p) && !p->failed && !p->request.wanted && (p->read_done || read_enough(p))) {
			if (!p->read_done && !p->read_full) {
				p->read_full = true;
				changed(p);
			}
			wait_change(p);
		}
		p->read_full = false;
		const bool go = !quitting(p) && !p->failed;
		const Request request = p->request;
		unlock(p);
		if (!go)
			break;
		if (request.wanted) {
			go_to(p, &request);
			continue;
		}
		AVPacket *packet = av_packet_alloc();
		if (!packet) {
			fail(p, "Out of memory.");
			break;
		}
		const int result = av_read_frame(p->format, packet);
		if (result < 0) {
			av_packet_free(&packet);
			if (result == AVERROR(EAGAIN))
				continue;
			if (p->io->error && p->io->error != AVERROR_EOF) {
				fail(p, "Reading the file failed.");
				break;
			}
			lock(p);
			p->read_done = true;
			changed(p);
			unlock(p);
			continue;
		}
		Queue *const q = packet->stream_index == p->video_stream ? &p->pictures :
			p->audio_now >= 0 && packet->stream_index == p->audio_stream_of[p->audio_now] ? &p->sounds : NULL;
		if (!q) {
			for (int i = 0; i < p->subs; i++)
				if (p->sub[i].stream == packet->stream_index)
					take_subtitle(p, &p->sub[i], packet);
			av_packet_free(&packet);
			continue;
		}
		lock(p);
		queue_put(q, packet);
		changed(p);
		unlock(p);
	}
	return NULL;
}

// ---- for the caller

Player *player_open(const char *path, const char *language, const PlayerScreen *screen)
{
	if (screen->slots < PLAYER_SLOTS_MIN || screen->slots > PLAYER_SLOTS_MAX)
		return NULL;
	Player *const p = calloc(1, sizeof *p);
	if (!p)
		return NULL;
	pthread_mutex_init(&p->lock, NULL);
	pthread_cond_init(&p->changed, NULL);
	snprintf(p->path, sizeof p->path, "%s", path);
	snprintf(p->language, sizeof p->language, "%s", language ? language : "");
	p->screen = *screen;
	p->file = FSX_NONE;
	p->current = -1;
	p->video_stream = p->audio_now = p->sub_now = -1;
	p->landed = true;
	p->skip_until = -1e12;
	p->has_reader = !pthread_create(&p->reader, NULL, reader_main, p);
	if (!p->has_reader) {
		player_close(p);
		return NULL;
	}
	return p;
}

void player_close(Player *p)
{
	if (!p)
		return;
	lock(p);
	__atomic_store_n(&p->quit, 1, __ATOMIC_RELAXED);
	changed(p);
	unlock(p);
	// The reader first: it's what starts the others and opens the sound.
	if (p->has_reader)
		pthread_join(p->reader, NULL);
	if (p->has_picture)
		pthread_join(p->picture, NULL);
	if (p->has_sound)
		pthread_join(p->sound, NULL);
	if (p->has_feeder)
		pthread_join(p->feeder, NULL);
	if (p->audio_open)
		(void)xsdk_audio_close();
	queue_empty(&p->pictures);
	queue_empty(&p->sounds);
	avcodec_free_context(&p->video);
	avcodec_free_context(&p->audio);
	avcodec_free_context(&p->audio_next);
	avformat_close_input(&p->format);
	if (p->io) {
		av_freep(&p->io->buffer);
		avio_context_free(&p->io);
	}
	if (p->file != FSX_NONE)
		fsx_close(p->file);
	for (int i = 0; i < PLAYER_TRACKS_MAX; i++)
		cues_free(&p->sub[i].cues);
	free(p->ring);
	pthread_cond_destroy(&p->changed);
	pthread_mutex_destroy(&p->lock);
	free(p);
}

static PlayerState state_of(const Player *p)
{
	if (p->failed)
		return PLAYER_FAILED;
	if (p->request.wanted)
		return PLAYER_SEEKING;
	if (p->video_done && !p->ready_count && (!p->channels || (p->audio_done && !p->ring_count)))
		return PLAYER_ENDED;
	if (!p->started)
		return p->run ? PLAYER_SEEKING : PLAYER_OPENING;
	return p->paused ? PLAYER_PAUSED : PLAYER_PLAYING;
}

PlayerState player_state(Player *p)
{
	lock(p);
	const PlayerState state = state_of(p);
	unlock(p);
	return state;
}

void player_error(Player *p, char *out, size_t out_bytes)
{
	lock(p);
	snprintf(out, out_bytes, "%s", p->why);
	unlock(p);
}

void player_info(Player *p, PlayerInfo *info)
{
	lock(p);
	*info = p->info;
	unlock(p);
}

void player_pause(Player *p, bool pause)
{
	lock(p);
	if (pause && !p->paused) {
		double at = time_now(p);
		set_time(p, at);
		// The sound already handed over plays out, up to the ring's head.
		if (p->started && !clock_free(p) && ring_head_time(p) > at)
			at = ring_head_time(p);
		p->paused_at = at;
		p->paused = true;
	} else if (!pause && p->paused) {
		const double at = time_now(p);
		p->paused = false;
		set_time(p, at);
	}
	changed(p);
	unlock(p);
}

// Where it is or is going to, with the lock held.
static double place_of(const Player *p)
{
	const double at = p->request.wanted ? p->request.to : time_now(p);
	return p->info.duration > 0 && at > p->info.duration ? p->info.duration : at;
}

// Asks the reader for a place. The lock held.
static void ask(Player *p, double to, bool exact, int audio_track)
{
	Request *const r = &p->request;
	const double from = place_of(p);
	// A change of sound track asked for and not yet made keeps its track, whatever place is asked after it.
	if (!r->wanted || audio_track >= 0)
		r->audio_track = audio_track >= 0 ? audio_track : p->audio_now;
	if (p->info.duration > 0 && to > p->info.duration - 2)
		to = p->info.duration - 2;
	r->to = to > 0 ? to : 0;
	r->from = from;
	r->exact = exact;
	r->asked_us = now_us();
	r->number++;
	r->wanted = true;
	changed(p);
}

void player_seek(Player *p, double seconds)
{
	lock(p);
	if (p->info.width && !p->failed)
		ask(p, seconds, false, -1);
	unlock(p);
}

int player_picture(Player *p, double ahead)
{
	lock(p);
	try_start(p);
	if (p->started && !p->request.wanted) {
		if (!p->paused && clock_free(p) && state_of(p) != PLAYER_ENDED)
			set_time(p, time_now(p));
		// The time when what's drawn now shows.
		const double now = time_now(p) + ahead;
		int due = -1;
		while (p->ready_count && p->slot_time[p->ready[p->ready_head]] <= now + HALF_REFRESH) {
			if (due >= 0) {
				p->slot_state[due] = SLOT_FREE;
				p->stats.passed++;
			}
			due = p->ready[p->ready_head];
			p->ready_head = (p->ready_head + 1) % PLAYER_SLOTS_MAX;
			p->ready_count--;
		}
		if (due >= 0) {
			p->current = due;
			p->slot_state[due] = SLOT_TAKEN;
			p->stats.shown++;
			p->stats.last_behind_ms = (int32_t)lround((now - p->slot_time[due]) * 1000);
			if (p->stats.shown > 1 && labs((long)p->stats.last_behind_ms) > labs((long)p->stats.most_behind_ms))
				p->stats.most_behind_ms = p->stats.last_behind_ms;
			changed(p);
		}
	}
	const int current = p->current;
	unlock(p);
	return current;
}

void player_release(Player *p, int slot)
{
	lock(p);
	if (slot >= 0 && slot < p->screen.slots && p->slot_state[slot] == SLOT_TAKEN) {
		p->slot_state[slot] = SLOT_FREE;
		if (p->current == slot)
			p->current = -1;
		changed(p);
	}
	unlock(p);
}

bool player_subtitle(Player *p, double ahead, char *out, size_t out_bytes)
{
	lock(p);
	out[0] = 0;
	const bool showing = p->info.width && p->sub_now >= 0 && p->started && !p->request.wanted &&
		cues_at(&p->sub[p->sub_now].cues, time_now(p) + ahead, out, out_bytes);
	unlock(p);
	return showing;
}

double player_position(Player *p)
{
	lock(p);
	const double at = place_of(p);
	unlock(p);
	return at > 0 ? at : 0;
}

void player_stats(Player *p, PlayerStats *stats)
{
	lock(p);
	*stats = p->stats;
	stats->ready = (uint32_t)p->ready_count;
	stats->audio_buffered_ms = (uint32_t)((uint64_t)p->ring_count * 1000 / RATE);
	stats->read_buffered_kb = (uint32_t)((p->pictures.bytes + p->sounds.bytes) / 1024);
	unlock(p);
}

// The track lists are there once the file is open.
int player_audio_tracks(Player *p, PlayerTrack tracks[PLAYER_TRACKS_MAX], int *current)
{
	lock(p);
	const int count = p->info.width ? p->audio_tracks : 0;
	if (count)
		memcpy(tracks, p->audio_track, (size_t)count * sizeof *tracks);
	*current = !count ? -1 : p->request.wanted ? p->request.audio_track : p->audio_now;
	unlock(p);
	return count;
}

void player_set_audio(Player *p, int track)
{
	lock(p);
	if (p->info.width && p->channels && !p->failed && track >= 0 && track < p->audio_tracks &&
		track != (p->request.wanted ? p->request.audio_track : p->audio_now))
		ask(p, place_of(p), true, track);
	unlock(p);
}

int player_subtitle_tracks(Player *p, PlayerTrack tracks[PLAYER_TRACKS_MAX], int *current)
{
	lock(p);
	const int count = p->info.width ? p->subs : 0;
	for (int i = 0; i < count; i++)
		memcpy(tracks[i].name, p->sub[i].name, sizeof tracks[i].name);
	*current = p->info.width ? p->sub_now : -1;
	unlock(p);
	return count;
}

void player_set_subtitle(Player *p, int track)
{
	lock(p);
	if (p->info.width && track >= -1 && track < p->subs)
		p->sub_now = track;
	unlock(p);
}
