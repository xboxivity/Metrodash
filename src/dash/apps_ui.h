// The file explorer's and the torrent client's screens. Part of main.c, which includes it once: it draws with main.c's own
// calls and uses its installer's queue.

enum { APP_NONE, APP_FILES, APP_TORRENTS, APP_MEDIA };
// The video screen (video_ui.h, which comes after this).
static void vid_open(const char *folder, const char *name);
static bool vid_is_video(const char *name);
static void media_open(void);
static void media_leave(void);
static void media_draw(void);
// What the screens ask main.c for.
enum { APPS_STAY, APPS_INSTALLER };
enum { FM_TABS = 6, FM_ENTRIES = 1500, FM_ROWS = 10, PICK_ROWS = 9, TWEB_PORT = 8080 };
// The room the clock takes at the top right.
enum { CLOCK_ROOM = 100 };

static int app_screen, app_shown;
// How far the screen has come in, 0 to 1.
// How far the page and the screen move past each other, in pixels.
enum { APPS_SHIFT = 300 };
// How far the screen has come up, 0 to 1, on the same curve as the library and the settings pages.
static Slide app_slide = { 0.0f, 0.0f, 0.0f, 1.0f };
static float app_e;
// The screen under a list of files coming up as the list goes out, as the screen itself comes up from the dashboard (apps_draw).
static Slide under_slide = { 1.0f, 1.0f, 1.0f, 1.0f };

static void apps_step(void)
{
	slide_step(&app_slide, app_screen != APP_NONE ? 1.0f : 0.0f);
	app_e = app_slide.value;
	slide_step(&under_slide, 1.0f);
}

typedef struct {
	char name[FSX_NAME];
	bool folder, marked;
	uint64_t size;
} FmEntry;

typedef struct {
	// The folder, "hdd:/..." or "usb0:/...".
	char path[FSX_PATH];
	// The name chosen in it.
	char chosen[FSX_NAME];
	int sel, first;
} FmTab;

static FmTab fm_tabs[FM_TABS];
static int fm_tab_count, fm_tab;
static FmEntry *fm_list;
static int fm_count;
static bool fm_unreadable, fm_cut, fm_in_files, fm_loaded_tabs;
static const char *const fm_drive_ids[4] = { "hdd:", "usb0:", "usb1:", "usb2:" };
static const char *const fm_drive_names[4] = { "Hard drive", "USB 0", "USB 1", "USB 2" };
static bool fm_drive_there[4];
static uint64_t fm_drive_free[4];
static char **fm_clip;
static int fm_clip_count;
static bool fm_clip_move;
static bool fm_op_move;
// A text file being read: its lines.
static char *fm_text;
static int fm_text_lines, fm_text_first;

// The menus and questions of both screens.
// POP_CHOICE: a setting's values. POP_SAVE: where a torrent is to go; POP_FOLDER: a folder of one's own for it.
enum { POP_NONE, POP_MENU, POP_ASK, POP_INFO, POP_PROGRESS, POP_TEXT, POP_CHOICE, POP_SAVE, POP_FOLDER, POP_FILE };
enum { ASK_DELETE, ASK_RUN, ASK_REMOVE, ASK_REMOVE_FILES, ASK_SPLIT, ASK_FILES_DELETE };
enum { DO_COPY, DO_CUT, DO_PASTE, DO_NEW_TAB, DO_RENAME, DO_NEW_FOLDER, DO_INSTALL, DO_SAVE_HERE, DO_DELETE, DO_PROPERTIES,
	DO_CLOSE_TAB, DO_PAUSE, DO_RESUME, DO_REMOVE, DO_REMOVE_FILES, DO_SHOW_FOLDER, DO_EXTRACT, DO_CHOOSE_FILES, DO_SEARCH,
	// In a download's files window: leave a file or folder out and delete what was downloaded of it, leave it out and keep that,
	// or download it after all.
	DO_FILES_DELETE, DO_FILES_DESELECT, DO_FILES_SELECT,
	// Looks at the files of a download on the drive again.
	DO_RECHECK,
	// Puts an .xex or .xbe on the dashboard's grid.
	DO_ADD_TILE };
enum { POP_LINES = 7, POP_OPTIONS = 12 };
typedef struct {
	int kind, what, count, sel, line_count;
	char title[80];
	char lines[POP_LINES][100];
	int options[POP_OPTIONS];
} Popup;
// The one open, and a copy of it that is what fades out once it is closed.
static Popup pop, pop_last;
// The rows of the "save to" menu and of the folder one: what each says, and the folder it stands for ("" for the row
// that opens the folder menu).
// The same rows are the file picker's, where a torrent file is chosen.
enum { PLACES = 72, PLACE_DRIVE = 0, PLACE_HERE, PLACE_FOLDER, PLACE_BROWSE, PLACE_TORRENT, PLACE_NOTHING };
static struct {
	char label[FSX_NAME], value[24], path[TORRENT_DIR];
	int kind;
} places[PLACES];
static int place_count, pop_first;
// The folder the folder menu is in; "" while it lists the drives.
static char browse[TORRENT_DIR];
// The folder the file picker is in, kept for the next time; "" while it lists the drives.
static char from_folder[TORRENT_DIR];

static bool kb_open;
static int kb_for;
static XAM_OVERLAPPED kb_overlapped;
static uint16_t kb_text[64];

// Torrents.
static int tr_tab, tr_sel;
// Changing page pans, as the dashboard's tabs do: the page left, how far it is, and the way.
static int tr_from, tr_dir;
static float tr_pan = 1.0f;
static PanStart tr_left_from = { 0.0f, 1.0f };
static const char *const tr_titles[3] = { "downloads", "add", "settings" };
static TorrentInfo tr_list[TORRENT_MAX];
static int tr_count;
static uint8_t tr_hash[20];
static struct {
	int save, down, up, active, ratio, ask, phone, split;
	char folder[TORRENT_DIR];
	// Downloads wait while a video plays.
	int video_pause;
} tr_set = { 0, 0, 0, 1, 1, 1, 1, 0, "", 0 };
static const uint32_t tr_down_values[] = { 0, 5 * 1024 * 1024, 2 * 1024 * 1024, 1024 * 1024, 500 * 1024 };
static const char *const tr_down_names[] = { "No limit", "5 MB/s", "2 MB/s", "1 MB/s", "500 KB/s" };
static const uint32_t tr_up_values[] = { 500 * 1024, 100 * 1024, 50 * 1024, 1024 * 1024, 0 };
static const char *const tr_up_names[] = { "500 KB/s", "100 KB/s", "50 KB/s", "1 MB/s", "No limit" };
static const int tr_active_values[] = { 1, 3, 5 };
static const int tr_ratio_values[] = { 0, 10, 20, -1 };
static const char *const tr_ratio_names[] = { "Never", "At ratio 1.0", "At ratio 2.0", "At once (no seeding)" };
// Where downloads go: a Downloads folder on a drive, or a folder chosen in the explorer.
enum { SAVE_CHOICES = 5, SAVE_CHOSEN = 4 };
static char tr_pin[8];
static TwebItem tr_sent;
static bool tr_have_sent;

// A row of the tree of a torrent's files: a folder, followed by everything in it, or a file.
typedef struct {
	// The file, or -1 for a folder; and for a folder, the row after the last of what is in it.
	int file, end;
	// Its own name: len bytes from at in the path of path_of.
	int path_of;
	uint16_t at, len;
	uint8_t depth;
	bool open;
} PickNode;
// Choosing which of a torrent's files to download: a screen of its own over the one that asked for it.
static struct {
	bool open;
	// A torrent not added yet (its bytes are in tr_sent), or one in the list.
	bool fresh, sent;
	// Big ISO and zip files can be taken: they will be saved in pieces.
	bool split;
	// The files of a download in a window over the torrents, with how much of each is had, rather than a choice to make; done
	// is each file's bytes had, once the engine has said (done_known).
	bool window, done_known;
	// In the window: only the files that are being downloaded, and the folders with some in them.
	bool only;
	// Rows marked with X, a '1' for each file; and the files the options in the menu are for.
	char *marked, *target;
	uint64_t *done;
	uint8_t hash[20];
	TorrentFile *files;
	char *ticked;
	// Closing: it fades out first, and no button counts meanwhile.
	bool closing;
	PickNode *nodes;
	// The rows in view: those in open folders, or while searching, what is found with the folders it is in.
	int *view;
	int count, node_count, view_count, sel, first, too_big;
	// The folder all the files are in, which the list doesn't repeat.
	size_t skip;
	char name[TORRENT_NAME], dir[TORRENT_DIR], search[48];
} pick;

// ---- moving things: each value goes a part of the way to where it is headed every frame

typedef struct {
	float v;
	bool set;
} Glide;

static float glide(Glide *g, float target)
{
	if (!g->set || fabsf(target - g->v) > 700.0f) {
		g->v = target;
		g->set = true;
	} else {
		g->v += (target - g->v) * 0.32f;
		if (fabsf(target - g->v) < 0.5f)
			g->v = target;
	}
	return g->v;
}

static struct {
	Glide progress;
	// The explorer's list coming in from the side: 1 from the right, -1 from the left, on its way to 0.
	float fm_slide;
	// The same for everything under the tabs, when another tab comes to the front.
	float fm_window;
	// The tabs' places and widths as drawn, and one that is closing.
	float tab_x[FM_TABS], tab_w[FM_TABS], gone_x, gone_w;
	float pop_e, pick_e;
	float done[TORRENT_MAX];
} anim;

static uint32_t apps_buttons_before;

static int64_t apps_now_ms(void)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void apps_size(uint64_t bytes, char *out, size_t out_bytes)
{
	if (bytes >= 1ULL << 30)
		snprintf(out, out_bytes, "%u.%u GB", (unsigned)(bytes >> 30), (unsigned)((bytes & ((1ULL << 30) - 1)) * 10 >> 30));
	else if (bytes >= 1 << 20)
		snprintf(out, out_bytes, "%u.%u MB", (unsigned)(bytes >> 20), (unsigned)((bytes & ((1 << 20) - 1)) * 10 >> 20));
	else if (bytes >= 1024)
		snprintf(out, out_bytes, "%u KB", (unsigned)(bytes >> 10));
	else
		snprintf(out, out_bytes, "%u bytes", (unsigned)bytes);
}

static bool apps_ends(const char *name, const char *ending)
{
	const size_t n = strlen(name), e = strlen(ending);
	return n > e && !strcasecmp(name + n - e, ending);
}

// A zip, whole or the first piece of one saved split.
static bool apps_zip(const char *name)
{
	return apps_ends(name, ".zip") || apps_ends(name, ".zip.0");
}

static void pop_open(int kind, const char *title)
{
	memset(&pop, 0, sizeof pop);
	pop.kind = kind;
	pop_first = 0;
	// A question is a menu of two rows, on "Cancel" to begin with.
	if (kind == POP_ASK) {
		pop.count = 2;
		pop.sel = 1;
	}
	snprintf(pop.title, sizeof pop.title, "%s", title);
}

__attribute__((format(printf, 1, 2))) static void pop_line(const char *format, ...)
{
	if (pop.line_count >= POP_LINES)
		return;
	va_list args;
	va_start(args, format);
	vsnprintf(pop.lines[pop.line_count++], sizeof pop.lines[0], format, args);
	va_end(args);
}

static void pop_info(const char *title, const char *line)
{
	pop_open(POP_INFO, title);
	pop_line("%s", line);
}


static void tr_apply(void)
{
	const TorrentLimits limits = { tr_down_values[tr_set.down], tr_up_values[tr_set.up], tr_active_values[tr_set.active],
		tr_ratio_values[tr_set.ratio], tr_set.split != 0 };
	torrent_set_limits(&limits);
}

static void tr_settings_save(void)
{
	(void)mkdir("game:/torrents", 0777);
	char text[TORRENT_DIR + 100];
	const int n = snprintf(text, sizeof text, "%d %d %d %d %d %d %d %d %d\n%s\n", tr_set.save, tr_set.down, tr_set.up, tr_set.active,
		tr_set.ratio, tr_set.ask, tr_set.phone, tr_set.split, tr_set.video_pause, tr_set.folder);
	const int fd = open("game:/torrents/settings.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd >= 0) {
		(void)write(fd, text, (size_t)n);
		close(fd);
	}
}

static int apps_clamp(int v, int count)
{
	return v < 0 || v >= count ? 0 : v;
}

static void tr_settings_load(void)
{
	// With a USB drive in, downloads go there to begin with.
	DIR *const usb = opendir("usb0:/");
	if (usb) {
		closedir(usb);
		tr_set.save = 1;
	}
	const int fd = open("game:/torrents/settings.txt", O_RDONLY);
	if (fd < 0)
		return;
	char text[TORRENT_DIR + 100];
	const ssize_t got = read(fd, text, sizeof text - 1);
	close(fd);
	if (got <= 0)
		return;
	text[got] = 0;
	// The eighth number came with splitting; the line after the numbers is a folder, which no number reads from.
	// The ninth came with pausing for videos.
	int v[9] = { 0 };
	if (sscanf(text, "%d %d %d %d %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8]) < 7)
		return;
	tr_set.save = apps_clamp(v[0], SAVE_CHOICES);
	tr_set.down = apps_clamp(v[1], 5);
	tr_set.up = apps_clamp(v[2], 5);
	tr_set.active = apps_clamp(v[3], 3);
	tr_set.ratio = apps_clamp(v[4], 4);
	tr_set.ask = v[5] != 0;
	tr_set.phone = v[6] != 0;
	tr_set.split = v[7] != 0;
	tr_set.video_pause = v[8] != 0;
	const char *const line = strchr(text, '\n');
	if (line)
		snprintf(tr_set.folder, sizeof tr_set.folder, "%.*s", (int)strcspn(line + 1, "\r\n"), line + 1);
}

static void tr_log(const char *line)
{
	xsdk_log_write("%s", line);
}

static void tr_on_thread(void)
{
	// A processor core away from the drawing.
	(void)xsdk_thread_move(2);
	// Behind everything else on it: a fast download keeps that hardware thread busy, and a video's decoder, which has a
	// worker there, then waited for it and dropped pictures. Downloads go on in the time that is spare.
	(void)xsdk_thread_set_priority(XSDK_CURRENT_THREAD, -1, NULL);
}

static bool tr_start(void)
{
	if (torrent_running())
		return true;
	(void)mkdir("game:/torrents", 0777);
	tr_apply();
	return torrent_start("game:/torrents", tr_log, tr_on_thread);
}

static bool tr_busy(void)
{
	for (int i = 0; i < tr_count; i++)
		if (tr_list[i].state == TORRENT_DOWNLOADING || tr_list[i].state == TORRENT_METADATA || tr_list[i].state == TORRENT_CHECKING)
			return true;
	return false;
}

// Something that mustn't be cut off by the console going to sleep.
static bool apps_busy(void)
{
	FileOpStatus s;
	fileop_status(&s);
	return s.state == FILEOP_RUNNING || tr_busy();
}

// The folder downloads go into, made if it isn't there, and the engine running.
static bool tr_prepare(const char *dir)
{
	char inside[TORRENT_DIR + 2];
	snprintf(inside, sizeof inside, "%s/x", dir);
	if (!fsx_make_parents(inside)) {
		pop_info("Can't save there", dir);
		return false;
	}
	if (!tr_start()) {
		pop_info("Torrents", "The download engine couldn't start.");
		return false;
	}
	return true;
}

// Takes a .torrent file's bytes, or a link, into the downloads, into dir; select as torrent_add has it. choose: a
// link's files are asked about once they are known.
static bool tr_add(const uint8_t *data, size_t len, bool magnet, const char *select, bool choose, const char *dir)
{
	char message[96] = "";
	if (!tr_prepare(dir))
		return false;
	const bool ok = magnet ? torrent_add_magnet((const char *)data, dir, choose, message, sizeof message)
						   : torrent_add(data, len, dir, select, message, sizeof message);
	if (!ok)
		pop_info("Not added", message);
	else
		tr_tab = 0, tr_sel = tr_count;
	return ok;
}

// ---- choosing files

static void pick_free(void)
{
	if (pick.window)
		torrent_watch(NULL);
	free(pick.files);
	free(pick.ticked);
	free(pick.view);
	free(pick.nodes);
	free(pick.done);
	free(pick.marked);
	free(pick.target);
	memset(&pick, 0, sizeof pick);
}

// One clock for the whole closing, under_slide: the list of files goes out as it runs up (it is 1 - under_slide.value, in the
// place of anim.pick_e) and the screen under comes in with it (apps_under_draw), so that the two move and fade together.
static bool pick_closed(void)
{
	return pick.closing && under_slide.to == 1.0f && under_slide.clock >= 1.0f;
}

// Starts the closing; the frame that finds it done frees the lists (apps_draw).
static void pick_dismiss(void)
{
	if (!pick.open)
		return;
	pick.closing = true;
	// The clock starts: the next step runs it from 0 to 1 on the curve of the screen coming up from the dashboard.
	under_slide.value = under_slide.from = under_slide.to = 0.0f;
	under_slide.clock = 1.0f;
}

static void pick_close(void)
{
	if (pick.open && pick.sent && tr_have_sent) {
		free(tr_sent.data);
		tr_have_sent = false;
	}
	pick_free();
}

static bool apps_contains(const char *text, const char *part)
{
	const size_t n = strlen(part);
	if (!n)
		return true;
	for (; *text; text++)
		if (!strncasecmp(text, part, n))
			return true;
	return false;
}

// Whether the drive can't take one of the files.
static bool pick_big(int file)
{
	return torrent_too_big(pick.dir, pick.files[file].path, pick.files[file].size, pick.split);
}

static bool pick_matches(int file)
{
	return apps_contains(pick.files[file].path + pick.skip, pick.search) || apps_contains(pick.files[file].name, pick.search);
}

// The order of the tree: in each folder the folders first, then the files, each by name.
static int pick_compare(const void *left, const void *right)
{
	const char *a = pick.files[*(const int *)left].path + pick.skip, *b = pick.files[*(const int *)right].path + pick.skip;
	for (;;) {
		const char *const ea = strchr(a, '/'), *const eb = strchr(b, '/');
		if (!ea != !eb)
			return ea ? -1 : 1;
		const size_t la = ea ? (size_t)(ea - a) : strlen(a), lb = eb ? (size_t)(eb - b) : strlen(b);
		int order = strncasecmp(a, b, la < lb ? la : lb);
		if (!order)
			order = (la > lb) - (la < lb);
		// Names alike but for their capitals are still two folders, each with its own files together.
		if (!order)
			order = memcmp(a, b, la);
		if (order || !ea)
			return order;
		a = ea + 1;
		b = eb + 1;
	}
}

static bool pick_tree(void)
{
	enum { LEVELS = 16 };
	int *const order = malloc((size_t)pick.count * sizeof *order);
	size_t room = (size_t)pick.count;
	for (int i = 0; i < pick.count; i++)
		for (const char *p = pick.files[i].path + pick.skip; *p; p++)
			room += *p == '/';
	pick.nodes = calloc(room, sizeof *pick.nodes);
	pick.view = calloc(room, sizeof *pick.view);
	if (!order || !pick.nodes || !pick.view) {
		free(order);
		return false;
	}
	for (int i = 0; i < pick.count; i++)
		order[i] = i;
	qsort(order, (size_t)pick.count, sizeof *order, pick_compare);
	// The folders the last file was in.
	int inside[LEVELS], depth = 0, n = 0;
	for (int k = 0; k < pick.count; k++) {
		const int file = order[k];
		const char *const path = pick.files[file].path + pick.skip;
		size_t at = 0;
		int level = 0;
		const char *slash;
		while (level < LEVELS && (slash = strchr(path + at, '/')) != NULL) {
			const size_t len = (size_t)(slash - path) - at;
			if (level < depth) {
				const PickNode *const f = &pick.nodes[inside[level]];
				// The same folder as the last file's: the path to the end of its name is the same.
				if (f->at == at && f->len == len && !strncmp(pick.files[f->path_of].path + pick.skip, path, at + len)) {
					at += len + 1;
					level++;
					continue;
				}
				while (depth > level)
					pick.nodes[inside[--depth]].end = n;
			}
			inside[level] = n;
			pick.nodes[n++] = (PickNode){ -1, 0, file, (uint16_t)at, (uint16_t)len, (uint8_t)level, false };
			depth = ++level;
			at += len + 1;
		}
		while (depth > level)
			pick.nodes[inside[--depth]].end = n;
		pick.nodes[n] = (PickNode){ file, n + 1, file, (uint16_t)at, (uint16_t)strlen(path + at), (uint8_t)level, false };
		n++;
	}
	while (depth)
		pick.nodes[inside[--depth]].end = n;
	pick.node_count = n;
	free(order);
	// A tree that fits on the screen starts open; a longer one with its folders closed.
	for (int i = 0; i < n; i++)
		pick.nodes[i].open = n <= PICK_ROWS;
	return true;
}

// The rows in view, with the chosen one staying chosen.
static void pick_rows(void)
{
	const int chosen = pick.sel < pick.view_count ? pick.view[pick.sel] : -1;
	pick.view_count = 0;
	pick.sel = 0;
	for (int i = 0; i < pick.node_count;) {
		const PickNode *const node = &pick.nodes[i];
		bool shown = true;
		int next = i + 1;
		if (pick.search[0]) {
			if (node->file >= 0) {
				shown = pick_matches(node->file);
			} else {
				shown = false;
				for (int j = i + 1; j < node->end && !shown; j++)
					shown = pick.nodes[j].file >= 0 && pick_matches(pick.nodes[j].file);
				if (!shown)
					next = node->end;
			}
		} else if (pick.window && pick.only) {
			// Only what is being downloaded: a file if it's ticked, a folder if something in it is, open or shut as it was.
			if (node->file >= 0) {
				shown = pick.ticked[node->file] == '1';
			} else {
				shown = false;
				for (int j = i + 1; j < node->end && !shown; j++)
					shown = pick.nodes[j].file >= 0 && pick.ticked[pick.nodes[j].file] == '1';
				if (!shown || !node->open)
					next = node->end;
			}
		} else if (node->file < 0 && !node->open) {
			next = node->end;
		}
		if (shown) {
			if (i == chosen)
				pick.sel = pick.view_count;
			pick.view[pick.view_count++] = i;
		}
		i = next;
	}
}

static void pick_filter(void)
{
	pick.view_count = 0;
	pick.first = 0;
	pick_rows();
}

// How a folder stands: its size, how many of its files could be ticked and how many are.
static void pick_folder(int node, uint64_t *bytes, int *usable, int *ticked)
{
	*bytes = 0;
	*usable = *ticked = 0;
	for (int j = node + 1; j < pick.nodes[node].end; j++) {
		const int file = pick.nodes[j].file;
		if (file < 0)
			continue;
		*bytes += pick.files[file].size;
		if (!pick_big(file)) {
			(*usable)++;
			*ticked += pick.ticked[file] == '1';
		}
	}
}

// Ticks every file of the rows from to end that the search has in view, or if they all are ticked, none; false if none of
// them can be.
static bool pick_tick(int from, int end)
{
	bool any = false, all = true;
	for (int pass = 0; pass < 2; pass++)
		for (int j = from; j < end; j++) {
			const int file = pick.nodes[j].file;
			if (file < 0 || !pick_matches(file) || pick_big(file))
				continue;
			if (pass) {
				pick.ticked[file] = all ? '0' : '1';
			} else {
				any = true;
				all = all && pick.ticked[file] == '1';
			}
		}
	return any;
}

// What else there is to do about a file that is too big, in the menu that says so.
static void pick_split_hint(void)
{
	if (pick.split)
		return;
	for (int i = 0; i < pick.count; i++)
		if (pick_big(i) && torrent_splittable(pick.files[i].path)) {
			pop_line("ISO and zip files can be saved in pieces:");
			pop_line("turn on Split large files in the settings.");
			return;
		}
}

// Shows the list once the files are in pick.files; says so if some are too big for the drive.
static void pick_begin(void)
{
	// A folder every file is in.
	const char *const slash = strchr(pick.files[0].path, '/');
	if (slash && pick.count > 0) {
		const size_t n = (size_t)(slash - pick.files[0].path) + 1;
		bool all = true;
		for (int i = 1; i < pick.count; i++)
			all = all && !strncmp(pick.files[i].path, pick.files[0].path, n);
		if (all)
			pick.skip = n;
	}
	if (!pick_tree()) {
		pick.open = true;
		pick_close();
		return;
	}
	pick.too_big = 0;
	for (int i = 0; i < pick.count; i++)
		if (pick_big(i)) {
			pick.ticked[i] = '0';
			pick.too_big++;
		}
	pick.open = true;
	anim.pick_e = 0.0f;
	pick_filter();
	if (pick.too_big) {
		pop_open(POP_INFO, "Too big for the hard drive");
		if (pick.too_big == pick.count) {
			pop_line(pick.count == 1 ? "The file is over 4 GB, which the hard drive can't hold." :
									   "Every file is over 4 GB, which the hard drive can't hold.");
			pop_line("There is nothing here that can be downloaded to it.");
		} else {
			pop_line("%d file%s over 4 GB, which the hard drive can't hold.", pick.too_big, pick.too_big == 1 ? " is" : "s are");
			pop_line("Only the smaller ones can be downloaded.");
		}
		pick_split_hint();
		sfx_play(SFX_BACK);
	}
}

// The files of the .torrent file in tr_sent, before it is added to dir.
static void pick_new(const char *dir)
{
	pick_free();
	pick.fresh = pick.sent = true;
	pick.split = tr_set.split != 0;
	pick.count = torrent_look_files(tr_sent.data, tr_sent.len, &pick.files);
	pick.ticked = pick.count > 0 ? malloc((size_t)pick.count + 1) : NULL;
	if (!pick.ticked) {
		pick.open = true;
		pick_close();
		pop_info("Torrent", "Its files couldn't be listed.");
		return;
	}
	memset(pick.ticked, '1', (size_t)pick.count);
	pick.ticked[pick.count] = 0;
	snprintf(pick.name, sizeof pick.name, "%s", tr_sent.look.name);
	snprintf(pick.dir, sizeof pick.dir, "%s", dir);
	pick_begin();
}

// The files of a torrent in the list, to choose again.
static void pick_saved(const TorrentInfo *t)
{
	pick_free();
	memcpy(pick.hash, t->hash, 20);
	pick.split = t->split || tr_set.split;
	snprintf(pick.name, sizeof pick.name, "%s", t->name);
	snprintf(pick.dir, sizeof pick.dir, "%s", t->dir);
	pick.count = torrent_saved_files("game:/torrents", t->hash, &pick.files, &pick.ticked);
	if (pick.count <= 0) {
		pick_free();
		pop_info("Files", "Its files aren't known yet.");
		return;
	}
	pick_begin();
}

static void pick_confirm(void)
{
	// With nothing ticked the torrent is kept and stays idle: it fetches and writes nothing until files are ticked.
	if (!pick.fresh) {
		torrent_select(pick.hash, pick.ticked);
		pick_dismiss();
		return;
	}
	static char dir[TORRENT_DIR];
	memcpy(dir, pick.dir, sizeof dir);
	if (!tr_have_sent || !tr_add(tr_sent.data, tr_sent.len, false, pick.ticked, false, dir))
		return;
	pick_dismiss();
	if (app_screen == APP_FILES)
		pop_info("Torrents", "Added. It is in the Torrents screen.");
}

// ---- a download's files, in a window of their own
//
// A on a download opens its files as a tree of folders, in a window over the list: how much of each file and each folder has been
// downloaded, as qBittorrent shows them, and the options to leave one out and delete what was downloaded of it. The tree is
// the one the choice of files uses; how much each file has is worked out by the torrent's thread, once a second.

// The row an option was asked for.
static int tfw_node;

static const TorrentInfo *tfw_torrent(void)
{
	for (int i = 0; i < tr_count; i++)
		if (!memcmp(tr_list[i].hash, pick.hash, 20))
			return &tr_list[i];
	return NULL;
}

// The nodes of a row's files: itself if it's a file, what's inside it if a folder.
static void tfw_range(int node, int *from, int *to)
{
	const PickNode *const n = &pick.nodes[node];
	*from = n->file >= 0 ? node : node + 1;
	*to = n->file >= 0 ? node + 1 : n->end;
}

// A row's own name: a folder's, or a file's in full.
static void tfw_name(const PickNode *node, char *out, size_t out_bytes)
{
	if (node->file < 0)
		snprintf(out, out_bytes, "%.*s", (int)node->len, pick.files[node->path_of].path + pick.skip + node->at);
	else
		snprintf(out, out_bytes, "%.255s", pick.files[node->file].name);
}

// How much of a file or folder is wanted and how much of that is had, and how many of its files are wanted and how many are
// in it.
static void tfw_progress(int node, uint64_t *size, uint64_t *done, int *wanted, int *files)
{
	int from, to;
	tfw_range(node, &from, &to);
	*size = *done = 0;
	*wanted = *files = 0;
	for (int j = from; j < to; j++) {
		const int f = pick.nodes[j].file;
		if (f < 0)
			continue;
		(*files)++;
		if (pick.ticked[f] != '1')
			continue;
		(*wanted)++;
		*size += pick.files[f].size;
		if (pick.done_known)
			*done += pick.done[f] < pick.files[f].size ? pick.done[f] : pick.files[f].size;
	}
}

static void tfw_open(const TorrentInfo *t)
{
	pick_free();
	memcpy(pick.hash, t->hash, 20);
	pick.split = t->split || tr_set.split;
	snprintf(pick.name, sizeof pick.name, "%s", t->name);
	snprintf(pick.dir, sizeof pick.dir, "%s", t->dir);
	pick.count = torrent_saved_files("game:/torrents", t->hash, &pick.files, &pick.ticked);
	if (pick.count <= 0) {
		pick_free();
		pop_info("Files", "Its files aren't known yet.");
		return;
	}
	// A folder every file is in isn't repeated.
	const char *const slash = strchr(pick.files[0].path, '/');
	if (slash) {
		const size_t n = (size_t)(slash - pick.files[0].path) + 1;
		bool all = true;
		for (int i = 1; i < pick.count; i++)
			all = all && !strncmp(pick.files[i].path, pick.files[0].path, n);
		if (all)
			pick.skip = n;
	}
	pick.done = calloc((size_t)pick.count, sizeof *pick.done);
	pick.marked = calloc((size_t)pick.count + 1, 1);
	pick.target = calloc((size_t)pick.count + 1, 1);
	if (!pick.done || !pick.marked || !pick.target || !pick_tree()) {
		pick_free();
		return;
	}
	pick.window = true;
	// Files the drive can't hold were never wanted.
	for (int i = 0; i < pick.count; i++)
		if (pick_big(i))
			pick.ticked[i] = '0';
	// The folders at the top are open.
	for (int i = 0; i < pick.node_count; i++)
		pick.nodes[i].open = pick.nodes[i].file < 0 && pick.nodes[i].depth == 0;
	pick.open = true;
	// It opens on only the files being downloaded (Back shows them all); on all of them if none is, not on an empty list.
	pick.only = memchr(pick.ticked, '1', (size_t)pick.count) != NULL;
	anim.pick_e = 0.0f;
	torrent_watch(t->hash);
	pick_filter();
}

// Marks the row's files, or if they all are marked already, unmarks them.
static void tfw_mark(int node)
{
	int from, to;
	bool all = true;
	tfw_range(node, &from, &to);
	for (int j = from; j < to; j++)
		if (pick.nodes[j].file >= 0)
			all = all && pick.marked[pick.nodes[j].file] == '1';
	for (int j = from; j < to; j++)
		if (pick.nodes[j].file >= 0)
			pick.marked[pick.nodes[j].file] = all ? '0' : '1';
}

// Whether a row has files and every one is marked; and how many files are marked in all.
static bool tfw_row_marked(int node)
{
	int from, to, files = 0;
	tfw_range(node, &from, &to);
	for (int j = from; j < to; j++)
		if (pick.nodes[j].file >= 0) {
			files++;
			if (pick.marked[pick.nodes[j].file] != '1')
				return false;
		}
	return files > 0;
}

static int tfw_marked_count(void)
{
	int n = 0;
	for (int f = 0; f < pick.count; f++)
		n += pick.marked[f] == '1';
	return n;
}

// The options for what is marked, or if nothing is, for the chosen row: what can be done with those files as they stand.
static void tfw_menu(void)
{
	if (pick.sel >= pick.view_count || pick.count <= 0 || !pick.target)
		return;
	tfw_node = pick.view[pick.sel];
	// The files the options are for.
	const int marked = tfw_marked_count();
	memset(pick.target, '0', (size_t)pick.count);
	if (marked) {
		memcpy(pick.target, pick.marked, (size_t)pick.count);
	} else {
		int from, to;
		tfw_range(tfw_node, &from, &to);
		for (int j = from; j < to; j++)
			if (pick.nodes[j].file >= 0)
				pick.target[pick.nodes[j].file] = '1';
	}
	int on = 0, off = 0;
	for (int f = 0; f < pick.count; f++) {
		if (pick.target[f] != '1' || pick_big(f))
			continue;
		if (pick.ticked[f] == '1')
			on++;
		else
			off++;
	}
	char name[256], shown[80];
	if (marked)
		snprintf(name, sizeof name, "%d file%s marked", marked, marked == 1 ? "" : "s");
	else
		tfw_name(&pick.nodes[tfw_node], name, sizeof name);
	snprintf(shown, sizeof shown, "%.79s", name);
	pop_open(POP_MENU, shown);
	if (on) {
		pop.options[pop.count++] = DO_FILES_DELETE;
		pop.options[pop.count++] = DO_FILES_DESELECT;
	}
	if (off)
		pop.options[pop.count++] = DO_FILES_SELECT;
	if (!pop.count)
		pop_info("Nothing to change", "The drive can't hold this file, so it isn't downloaded.");
}

// Asks first before deleting: the files, how many and how big.
static void tfw_ask_delete(void)
{
	uint64_t size = 0, done = 0;
	int wanted = 0, files = 0;
	for (int f = 0; f < pick.count; f++) {
		if (pick.target[f] != '1')
			continue;
		files++;
		if (pick.ticked[f] != '1')
			continue;
		wanted++;
		size += pick.files[f].size;
		if (pick.done_known)
			done += pick.done[f] < pick.files[f].size ? pick.done[f] : pick.files[f].size;
	}
	char had[32], all[32], name[256];
	apps_size(done, had, sizeof had);
	apps_size(size, all, sizeof all);
	if (tfw_marked_count())
		snprintf(name, sizeof name, "%d files marked", files);
	else
		tfw_name(&pick.nodes[tfw_node], name, sizeof name);
	pop_open(POP_ASK, "Deselect and delete?");
	pop.what = ASK_FILES_DELETE;
	pop_line("%.90s", name);
	pop_line("%d file%s: %s of %s downloaded", wanted, wanted == 1 ? "" : "s", had, all);
	pop_line("Their downloaded data is deleted from the drive.");
	pop_line("They are left out of the download from now on.");
}

// Leaves the files the options were asked for out, deleting what was downloaded of them or not, or wants them again.
static void tfw_apply(int what)
{
	char *const select = malloc((size_t)pick.count + 1), *const remove = malloc((size_t)pick.count + 1);
	if (!select || !remove) {
		free(select);
		free(remove);
		return;
	}
	memcpy(select, pick.ticked, (size_t)pick.count + 1);
	memset(remove, '0', (size_t)pick.count);
	remove[pick.count] = 0;
	for (int f = 0; f < pick.count; f++) {
		if (pick.target[f] != '1')
			continue;
		if (what == DO_FILES_SELECT) {
			if (!pick_big(f))
				select[f] = '1';
		} else {
			select[f] = '0';
			if (what == DO_FILES_DELETE)
				remove[f] = '1';
		}
	}
	// With none left ticked the torrent stays in the list, idle (torrent.c, hold_unwanted).
	torrent_select_delete(pick.hash, select, what == DO_FILES_DELETE ? remove : NULL);
	memcpy(pick.ticked, select, (size_t)pick.count + 1);
	// What was had of them goes at once from the list; the thread's own count follows.
	if (what == DO_FILES_DELETE)
		for (int f = 0; f < pick.count; f++)
			if (pick.target[f] == '1')
				pick.done[f] = 0;
	// Done with: the marks go, and with only the ticked ones shown, the ones just left out go from the list.
	memset(pick.marked, '0', (size_t)pick.count);
	if (pick.only)
		pick_rows();
	free(select);
	free(remove);
}

// ---- where a torrent goes

static void tr_sent_drop(void)
{
	if (tr_have_sent) {
		free(tr_sent.data);
		tr_have_sent = false;
	}
}

static void place_add(int kind, const char *label, const char *value, const char *path)
{
	if (place_count >= PLACES)
		return;
	snprintf(places[place_count].label, sizeof places[0].label, "%.255s", label);
	snprintf(places[place_count].value, sizeof places[0].value, "%.23s", value);
	snprintf(places[place_count].path, sizeof places[0].path, "%.*s", TORRENT_DIR - 1, path);
	places[place_count++].kind = kind;
}

static void fm_probe_drives(void);
static int fm_drive_of(const char *path);

// The menu of places for the torrent in tr_sent, on the one chosen last.
static void save_open(const char *title)
{
	fm_probe_drives();
	place_count = 0;
	int chosen = 0;
	for (int i = 0; i < 4; i++) {
		if (!fm_drive_there[i])
			continue;
		char path[TORRENT_DIR];
		snprintf(path, sizeof path, "%s/Downloads", fm_drive_ids[i]);
		if (tr_set.save == i)
			chosen = place_count;
		place_add(PLACE_DRIVE, fm_drive_names[i], "Downloads", path);
	}
	if (tr_set.folder[0] && fm_drive_there[fm_drive_of(tr_set.folder)]) {
		const char *const slash = strrchr(tr_set.folder, '/');
		if (tr_set.save == SAVE_CHOSEN)
			chosen = place_count;
		place_add(PLACE_FOLDER, slash && slash[1] ? slash + 1 : tr_set.folder, "Your folder", tr_set.folder);
	}
	place_add(PLACE_BROWSE, "Another folder", "Open", "");
	pop_open(POP_SAVE, title);
	pop.count = place_count;
	pop.sel = chosen;
}

static int place_compare(const void *a, const void *b)
{
	return strcasecmp((const char *)a, (const char *)b);
}

// The folder menu at browse: the drives, or "save here" and the folders in it.
static void folder_open(void)
{
	place_count = 0;
	if (!browse[0]) {
		for (int i = 0; i < 4; i++) {
			if (!fm_drive_there[i])
				continue;
			char root[8];
			snprintf(root, sizeof root, "%s/", fm_drive_ids[i]);
			place_add(PLACE_FOLDER, fm_drive_names[i], "Open", root);
		}
	} else {
		place_add(PLACE_HERE, "Save here", "", browse);
		static char names[PLACES][FSX_NAME];
		int n = 0;
		FsxDir *const dir = fsx_dir_open(browse);
		char name[FSX_NAME];
		while (dir && n < PLACES - 1 && fsx_dir_next(dir, name)) {
			char full[FSX_PATH];
			FsxInfo info;
			if (fsx_join(full, sizeof full, browse, name) && fsx_stat(full, &info) && info.folder)
				memcpy(names[n++], name, sizeof names[0]);
		}
		fsx_dir_close(dir);
		qsort(names, (size_t)n, sizeof names[0], place_compare);
		for (int i = 0; i < n; i++) {
			char full[FSX_PATH];
			if (fsx_join(full, sizeof full, browse, names[i]) && strlen(full) < TORRENT_DIR)
				place_add(PLACE_FOLDER, names[i], "Open", full);
		}
	}
	const char *shown = browse[0] ? browse : "Choose a drive";
	if (strlen(shown) > 36)
		shown += strlen(shown) - 36;
	pop_open(POP_FOLDER, shown);
	pop.count = place_count;
}

// A folder up in the folder menu; from the drives, back to the places.
static void folder_back(void)
{
	popup_slide = -POPUP_SLIDE;
	if (!browse[0]) {
		save_open("Save to");
		return;
	}
	char *const slash = strrchr(browse, '/');
	if (!slash || !slash[1])
		browse[0] = 0;
	else if (slash[-1] == ':')
		slash[1] = 0;
	else
		slash[0] = 0;
	folder_open();
}

// The place is chosen: remembered for next time, and the torrent goes on to it.
static void save_chosen(const char *path)
{
	char dir[TORRENT_DIR];
	snprintf(dir, sizeof dir, "%s", path);
	tr_set.save = SAVE_CHOSEN;
	for (int i = 0; i < 4; i++) {
		char usual[TORRENT_DIR];
		snprintf(usual, sizeof usual, "%s/Downloads", fm_drive_ids[i]);
		if (!strcasecmp(usual, dir))
			tr_set.save = i;
	}
	if (tr_set.save == SAVE_CHOSEN)
		memcpy(tr_set.folder, dir, sizeof tr_set.folder);
	tr_settings_save();
	pop.kind = POP_NONE;
	if (!tr_have_sent)
		return;
	if (!tr_sent.magnet) {
		pick_new(dir);
		return;
	}
	(void)tr_add(tr_sent.data, tr_sent.len, true, NULL, true, dir);
	tr_sent_drop();
}

// The file picker at from_folder: the drives, or the folders and torrent files in it.
static void file_open(void)
{
	fm_probe_drives();
	if (from_folder[0] && !fm_drive_there[fm_drive_of(from_folder)])
		from_folder[0] = 0;
	place_count = 0;
	if (!from_folder[0]) {
		for (int i = 0; i < 4; i++) {
			if (!fm_drive_there[i])
				continue;
			char root[8];
			snprintf(root, sizeof root, "%s/", fm_drive_ids[i]);
			place_add(PLACE_FOLDER, fm_drive_names[i], "Open", root);
		}
	} else {
		static char names[PLACES][FSX_NAME];
		// The folders first, then the files, each in order.
		for (int files = 0; files < 2; files++) {
			int n = 0;
			FsxDir *const dir = fsx_dir_open(from_folder);
			char name[FSX_NAME];
			while (dir && n < PLACES && fsx_dir_next(dir, name)) {
				char full[FSX_PATH];
				FsxInfo info;
				if (!fsx_join(full, sizeof full, from_folder, name) || strlen(full) >= TORRENT_DIR)
					continue;
				if (files ? !apps_ends(name, ".torrent") : !fsx_stat(full, &info) || !info.folder)
					continue;
				memcpy(names[n++], name, sizeof names[0]);
			}
			fsx_dir_close(dir);
			qsort(names, (size_t)n, sizeof names[0], place_compare);
			for (int i = 0; i < n; i++) {
				char full[FSX_PATH];
				if (fsx_join(full, sizeof full, from_folder, names[i]))
					place_add(files ? PLACE_TORRENT : PLACE_FOLDER, names[i], files ? "" : "Open", full);
			}
		}
		if (!place_count)
			place_add(PLACE_NOTHING, "No torrent files here", "", "");
	}
	const char *shown = from_folder[0] ? from_folder : "Choose a torrent file";
	if (strlen(shown) > 36)
		shown += strlen(shown) - 36;
	pop_open(POP_FILE, shown);
	pop.count = place_count;
}

// A folder up in the file picker; from the drives it closes.
static void file_back(void)
{
	if (!from_folder[0]) {
		pop.kind = POP_NONE;
		return;
	}
	popup_slide = -POPUP_SLIDE;
	char *const slash = strrchr(from_folder, '/');
	if (!slash || !slash[1])
		from_folder[0] = 0;
	else if (slash[-1] == ':')
		slash[1] = 0;
	else
		slash[0] = 0;
	file_open();
}

// A on a row of the file picker.
static void file_pressed(void)
{
	if (pop.sel >= place_count)
		return;
	const int kind = places[pop.sel].kind;
	if (kind == PLACE_FOLDER) {
		memcpy(from_folder, places[pop.sel].path, sizeof from_folder);
		popup_slide = POPUP_SLIDE;
		file_open();
		return;
	}
	if (kind != PLACE_TORRENT)
		return;
	const FsxFile file = fsx_open(places[pop.sel].path, FSX_READ);
	uint8_t *const data = malloc(TORRENT_FILE_MAX + 1);
	const int64_t got = file != FSX_NONE && data ? fsx_read(file, 0, data, TORRENT_FILE_MAX + 1) : -1;
	fsx_close(file);
	char message[96] = "It couldn't be read.";
	TorrentPreview look;
	if (got <= 0 || !torrent_look(data, (size_t)got, &look, message, sizeof message)) {
		free(data);
		pop_info("Torrent", message);
		return;
	}
	tr_sent_drop();
	tr_sent = (TwebItem){ false, data, (size_t)got, look };
	tr_have_sent = true;
	save_open("Save to");
}

// A on a row of either menu.
static void place_pressed(void)
{
	if (pop.sel >= place_count)
		return;
	const int kind = places[pop.sel].kind;
	if (kind == PLACE_BROWSE) {
		browse[0] = 0;
		popup_slide = POPUP_SLIDE;
		folder_open();
	} else if (pop.kind == POP_FOLDER && kind == PLACE_FOLDER) {
		memcpy(browse, places[pop.sel].path, sizeof browse);
		popup_slide = POPUP_SLIDE;
		folder_open();
	} else {
		save_chosen(places[pop.sel].path);
	}
}

// ---- the explorer

static void fm_probe_drives(void)
{
	for (int i = 0; i < 4; i++) {
		char root[8];
		snprintf(root, sizeof root, "%s/", fm_drive_ids[i]);
		DIR *const dir = opendir(root);
		fm_drive_there[i] = dir != NULL;
		if (dir)
			closedir(dir);
		fm_drive_free[i] = 0;
		if (fm_drive_there[i])
			(void)fsx_free_bytes(root, &fm_drive_free[i]);
	}
}

static int fm_drive_of(const char *path)
{
	for (int i = 0; i < 4; i++)
		if (!strncasecmp(path, fm_drive_ids[i], strlen(fm_drive_ids[i])))
			return i;
	return 0;
}

static bool fm_at_root(const char *path)
{
	const char *const colon = strchr(path, ':');
	return !colon || !colon[1] || !colon[2];
}

static const char *fm_title(const char *path)
{
	if (fm_at_root(path))
		return fm_drive_names[fm_drive_of(path)];
	return strrchr(path, '/') + 1;
}

static int fm_compare(const void *a, const void *b)
{
	const FmEntry *const x = a, *const y = b;
	if (x->folder != y->folder)
		return x->folder ? -1 : 1;
	return strcasecmp(x->name, y->name);
}

// Reads the folder of the tab in front; the chosen name stays chosen.
static void fm_load(void)
{
	FmTab *const t = &fm_tabs[fm_tab];
	if (!fm_list)
		fm_list = malloc(FM_ENTRIES * sizeof *fm_list);
	fm_count = 0;
	fm_cut = false;
	fm_unreadable = true;
	if (!fm_list)
		return;
	// A USB drive that has been taken out: the hard drive instead.
	if (!fm_drive_there[fm_drive_of(t->path)] && fm_drive_there[0]) {
		strcpy(t->path, "hdd:/");
		t->sel = t->first = 0;
		t->chosen[0] = 0;
	}
	// A folder that has gone: the nearest one above it that is there.
	for (;;) {
		FsxDir *const dir = fsx_dir_open(t->path);
		if (dir) {
			fm_unreadable = false;
			char name[FSX_NAME];
			while (fsx_dir_next(dir, name)) {
				if (fm_count == FM_ENTRIES) {
					fm_cut = true;
					break;
				}
				char full[FSX_PATH];
				FsxInfo info = { false, 0 };
				if (!fsx_join(full, sizeof full, t->path, name))
					continue;
				(void)fsx_stat(full, &info);
				FmEntry *const e = &fm_list[fm_count++];
				snprintf(e->name, sizeof e->name, "%s", name);
				e->folder = info.folder;
				e->size = info.size;
				e->marked = false;
			}
			fsx_dir_close(dir);
			break;
		}
		if (fm_at_root(t->path))
			break;
		char *const slash = strrchr(t->path, '/');
		slash[slash[-1] == ':' ? 1 : 0] = 0;
		t->sel = 0;
		t->chosen[0] = 0;
	}
	qsort(fm_list, (size_t)fm_count, sizeof *fm_list, fm_compare);
	for (int i = 0; i < fm_count; i++)
		if (!strcmp(fm_list[i].name, t->chosen))
			t->sel = i;
	if (t->sel >= fm_count)
		t->sel = fm_count ? fm_count - 1 : 0;
}

static void fm_remember(void)
{
	FmTab *const t = &fm_tabs[fm_tab];
	t->chosen[0] = 0;
	if (t->sel >= 0 && t->sel < fm_count)
		snprintf(t->chosen, sizeof t->chosen, "%s", fm_list[t->sel].name);
}

static void fm_go(const char *path, const char *chosen)
{
	FmTab *const t = &fm_tabs[fm_tab];
	char target[FSX_PATH], name[FSX_NAME];
	snprintf(target, sizeof target, "%s", path);
	snprintf(name, sizeof name, "%s", chosen ? chosen : "");
	memcpy(t->path, target, sizeof t->path);
	memcpy(t->chosen, name, sizeof t->chosen);
	t->sel = t->first = 0;
	fm_load();
}

static void fm_up(void)
{
	FmTab *const t = &fm_tabs[fm_tab];
	if (fm_at_root(t->path)) {
		fm_in_files = false;
		return;
	}
	char path[FSX_PATH], name[FSX_NAME];
	snprintf(path, sizeof path, "%s", t->path);
	char *const slash = strrchr(path, '/');
	snprintf(name, sizeof name, "%s", slash + 1);
	slash[slash[-1] == ':' ? 1 : 0] = 0;
	fm_go(path, name);
	anim.fm_slide = -1.0f;
}

static void fm_new_tab(const char *path)
{
	if (fm_tab_count >= FM_TABS) {
		pop_info("Tabs", "There are six tabs already: close one first.");
		return;
	}
	fm_remember();
	fm_tab = fm_tab_count++;
	memset(&fm_tabs[fm_tab], 0, sizeof fm_tabs[0]);
	// It grows out from the one before it.
	anim.tab_w[fm_tab] = 0.0f;
	anim.tab_x[fm_tab] = fm_tab ? anim.tab_x[fm_tab - 1] + anim.tab_w[fm_tab - 1] : (float)MARGIN_X;
	fm_in_files = true;
	fm_go(path, "");
	anim.fm_window = 1.0f;
	anim.fm_slide = 0.0f;
}

static void fm_show_tab(int tab)
{
	if (tab < 0 || tab >= fm_tab_count || tab == fm_tab)
		return;
	fm_remember();
	anim.fm_window = tab > fm_tab ? 1.0f : -1.0f;
	anim.fm_slide = 0.0f;
	fm_tab = tab;
	fm_load();
}

static void fm_close_tab(void)
{
	if (fm_tab_count <= 1)
		return;
	anim.gone_x = anim.tab_x[fm_tab];
	anim.gone_w = anim.tab_w[fm_tab];
	for (int i = fm_tab; i + 1 < fm_tab_count; i++) {
		anim.tab_x[i] = anim.tab_x[i + 1];
		anim.tab_w[i] = anim.tab_w[i + 1];
	}
	anim.fm_window = -1.0f;
	anim.fm_slide = 0.0f;
	memmove(&fm_tabs[fm_tab], &fm_tabs[fm_tab + 1], (size_t)(fm_tab_count - fm_tab - 1) * sizeof fm_tabs[0]);
	fm_tab_count--;
	if (fm_tab >= fm_tab_count)
		fm_tab = fm_tab_count - 1;
	fm_load();
}

// The tabs are kept in game:\explorer.txt: the one in front on the first line, then each folder and the name chosen in it.
static void fm_save_tabs(void)
{
	if (!fm_loaded_tabs || !fm_tab_count)
		return;
	fm_remember();
	FILE *const f = fopen("game:/explorer.txt", "wb");
	if (!f)
		return;
	fprintf(f, "%d\n", fm_tab);
	for (int i = 0; i < fm_tab_count; i++)
		fprintf(f, "%s\n%s\n", fm_tabs[i].path, fm_tabs[i].chosen);
	fclose(f);
}

static void fm_load_tabs(void)
{
	if (fm_loaded_tabs)
		return;
	fm_loaded_tabs = true;
	fm_tab_count = 0;
	fm_in_files = true;
	FILE *const f = fopen("game:/explorer.txt", "rb");
	int front = 0;
	if (f) {
		char line[FSX_PATH + 4];
		if (fgets(line, sizeof line, f))
			front = atoi(line);
		while (fm_tab_count < FM_TABS && fgets(line, sizeof line, f)) {
			line[strcspn(line, "\r\n")] = 0;
			if (!strchr(line, ':'))
				break;
			FmTab *const t = &fm_tabs[fm_tab_count++];
			memset(t, 0, sizeof *t);
			snprintf(t->path, sizeof t->path, "%.*s", FSX_PATH - 1, line);
			if (fgets(line, sizeof line, f)) {
				line[strcspn(line, "\r\n")] = 0;
				snprintf(t->chosen, sizeof t->chosen, "%.*s", FSX_NAME - 1, line);
			}
		}
		fclose(f);
	}
	if (!fm_tab_count) {
		memset(&fm_tabs[0], 0, sizeof fm_tabs[0]);
		strcpy(fm_tabs[0].path, "hdd:/");
		fm_tab_count = 1;
	}
	fm_tab = apps_clamp(front, fm_tab_count);
}

static void fm_clip_forget(void)
{
	for (int i = 0; i < fm_clip_count; i++)
		free(fm_clip[i]);
	free(fm_clip);
	fm_clip = NULL;
	fm_clip_count = 0;
}

// The marked entries, or the chosen one if none is marked.
static int fm_targets(int *out)
{
	int n = 0;
	for (int i = 0; i < fm_count; i++)
		if (fm_list[i].marked)
			out[n++] = i;
	if (!n && fm_tabs[fm_tab].sel < fm_count)
		out[n++] = fm_tabs[fm_tab].sel;
	return n;
}

// What "Delete?" was asked about. Kept from the asking: a copy or move ending behind the question reloads the list, and
// the selection would then point at something else.
static char **fm_ask_paths;
static int fm_ask_count;

static char **fm_target_paths(int *count)
{
	static int index[FM_ENTRIES];
	const int n = fm_targets(index);
	char **const paths = calloc((size_t)n + 1, sizeof *paths);
	*count = 0;
	for (int i = 0; paths && i < n; i++) {
		char full[FSX_PATH];
		if (fsx_join(full, sizeof full, fm_tabs[fm_tab].path, fm_list[index[i]].name) && (paths[*count] = strdup(full)) != NULL)
			(*count)++;
	}
	return paths;
}

static void fm_start_job(FileOpKind kind, char **paths, int count, const char *dest)
{
	if (!fileop_start(kind, (const char *const *)paths, count, dest)) {
		pop_info("Busy", "Another copy or delete is still going.");
		return;
	}
	anim.progress.set = false;
	pop_open(POP_PROGRESS, kind == FILEOP_COPY ? "Copying" : kind == FILEOP_MOVE ? "Moving" : kind == FILEOP_EXTRACT ? "Extracting" : "Deleting");
}

static void fm_keyboard(int purpose, const char *title, const char *start)
{
	static uint16_t title16[48], start16[64], note16[2];
	for (int i = 0; i < 47; i++) {
		title16[i] = (uint8_t)title[i];
		if (!title[i])
			break;
	}
	memset(start16, 0, sizeof start16);
	for (int i = 0; i < 63 && start[i]; i++)
		start16[i] = (uint8_t)start[i];
	memset(kb_text, 0, sizeof kb_text);
	uint32_t user = 0;
	char gamertag[XSDK_XAM_GAMERTAG_BYTES];
	if (xsdk_xam_signed_in_user(&user, gamertag) != ERROR_SUCCESS)
		user = 0;
	const uint32_t result = xsdk_xam_keyboard(user, title16, note16, start16, kb_text, 43, &kb_overlapped);
	if (result == ERROR_IO_PENDING) {
		kb_open = true;
		kb_for = purpose;
	} else {
		xsdk_log_write("files: the keyboard didn't open: %u", (unsigned)result);
		pop_info("Keyboard", "The on-screen keyboard couldn't be opened.");
	}
}

static void fm_keyboard_poll(void)
{
	if (!kb_open)
		return;
	const uint32_t result = xsdk_xam_wait(&kb_overlapped, 0, NULL);
	if (result == ERROR_IO_INCOMPLETE)
		return;
	kb_open = false;
	if (result != ERROR_SUCCESS || kb_overlapped.extended_error != 0)
		return;
	if (kb_for == DO_SEARCH) {
		// An empty search shows everything again.
		if (pick.open) {
			int n = 0;
			for (; n < (int)sizeof pick.search - 1 && kb_text[n]; n++)
				pick.search[n] = kb_text[n] < 0x80 ? (char)kb_text[n] : '?';
			pick.search[n] = 0;
			pick_filter();
		}
		return;
	}
	char typed[64], name[FSX_NAME_MAX + 1];
	int n = 0;
	for (; n < 63 && kb_text[n]; n++)
		typed[n] = kb_text[n] < 0x80 ? (char)kb_text[n] : '_';
	typed[n] = 0;
	if (!typed[0])
		return;
	fsx_safe_name(typed, name);
	char to[FSX_PATH], from[FSX_PATH];
	FmTab *const t = &fm_tabs[fm_tab];
	if (!fsx_join(to, sizeof to, t->path, name))
		return;
	FsxInfo info;
	if (kb_for == DO_NEW_FOLDER) {
		if (fsx_stat(to, &info) || !fsx_mkdir(to))
			pop_info("New folder", "It couldn't be made: is there something of that name already?");
	} else {
		if (t->sel >= fm_count || !fsx_join(from, sizeof from, t->path, fm_list[t->sel].name))
			return;
		if (!strcmp(from, to))
			return;
		if (!fsx_rename(from, to))
			pop_info("Rename", "It couldn't be renamed: is there something of that name already?");
	}
	snprintf(t->chosen, sizeof t->chosen, "%s", name);
	fm_load();
}

// A disc image, or a zip with some in it, onto the installer's queue.
static bool fm_install(const FmEntry *e, int *result)
{
	QueueItem item;
	memset(&item, 0, sizeof item);
	if (!fsx_join(item.path, sizeof item.path, fm_tabs[fm_tab].path, e->name))
		return false;
	item.iso = true;
	item.parts = 1;
	int added = 0;
	if (apps_zip(e->name)) {
		static ZipEntry entries[ZIP_IMAGES_MAX];
		IsoFiles files;
		item.parts = apps_ends(e->name, ".0") ? parts_count(item.path) : 1;
		const uint64_t size = parts_open(item.path, item.parts, &files);
		if (!size)
			return false;
		const int count = zip_list_isos(iso_files_read, &files, size, entries, ZIP_IMAGES_MAX);
		parts_close(&files);
		if (count <= 0) {
			pop_info("Install", "There is no disc image in that zip.");
			return false;
		}
		item.zip = true;
		for (int i = 0; i < count && queue_count < QUEUE_MAX; i++) {
			item.entry = i;
			item.bytes = entries[i].bytes;
			iso_display_name(entries[i].name, item.name, sizeof item.name);
			if (queue_index_of(&item) < 0) {
				queue[queue_count++] = item;
				queue_total += queue_running;
			}
			added++;
		}
	} else {
		item.bytes = e->size;
		// An image in parts: name.iso.0 with name.iso.1 and on beside it.
		if (apps_ends(e->name, ".iso.0")) {
			for (int p = 1; p < ISO_PARTS_MAX; p++) {
				char next[sizeof item.path + 8];
				snprintf(next, sizeof next, "%.*s%d", (int)strlen(item.path) - 1, item.path, p);
				FsxInfo info;
				if (!fsx_stat(next, &info))
					break;
				item.parts++;
				item.bytes += info.size;
			}
		}
		iso_display_name(e->name, item.name, sizeof item.name);
		if (queue_index_of(&item) < 0 && queue_count < QUEUE_MAX) {
			queue[queue_count++] = item;
			queue_total += queue_running;
		}
		added++;
	}
	if (!added)
		return false;
	god_probe();
	if (!install_busy())
		queue_begin();
	*result = APPS_INSTALLER;
	return true;
}

static void fm_read_text(const char *path, const char *title)
{
	enum { TEXT_MAX = 32 * 1024, LINE = 92 };
	free(fm_text);
	fm_text = NULL;
	const FsxFile file = fsx_open(path, FSX_READ);
	if (file == FSX_NONE) {
		pop_info(title, "It couldn't be opened.");
		return;
	}
	static char raw[TEXT_MAX];
	const int64_t got = fsx_read(file, 0, raw, sizeof raw);
	fsx_close(file);
	// Lines of the same length: long ones go on in the next.
	fm_text = calloc((size_t)TEXT_MAX, 2);
	if (!fm_text || got < 0)
		return;
	fm_text_lines = fm_text_first = 0;
	size_t w = 0;
	for (int64_t i = 0; i < got; i++) {
		const unsigned char c = (unsigned char)raw[i];
		if (c == '\n' || w == LINE) {
			fm_text[(size_t)fm_text_lines * (LINE + 1) + w] = 0;
			fm_text_lines++;
			w = 0;
			// Full: checked before anything more is written, short lines included.
			if ((size_t)(fm_text_lines + 1) * (LINE + 1) >= (size_t)TEXT_MAX * 2)
				break;
			if (c == '\n')
				continue;
		}
		if (c != '\r')
			fm_text[(size_t)fm_text_lines * (LINE + 1) + w++] = c == '\t' ? ' ' : c < 0x20 || c >= 0x7F ? '.' : (char)c;
	}
	if ((size_t)(fm_text_lines + 1) * (LINE + 1) <= (size_t)TEXT_MAX * 2)
		fm_text_lines++;
	pop_open(POP_TEXT, title);
}

// A on an entry.
static void fm_open_entry(void)
{
	FmTab *const t = &fm_tabs[fm_tab];
	if (t->sel >= fm_count)
		return;
	const FmEntry *const e = &fm_list[t->sel];
	char full[FSX_PATH];
	if (!fsx_join(full, sizeof full, t->path, e->name))
		return;
	if (e->folder) {
		fm_go(full, "");
		anim.fm_slide = 1.0f;
		return;
	}
	if (apps_ends(e->name, ".torrent")) {
		const FsxFile file = fsx_open(full, FSX_READ);
		uint8_t *const data = malloc(TORRENT_FILE_MAX + 1);
		const int64_t got = file != FSX_NONE && data ? fsx_read(file, 0, data, TORRENT_FILE_MAX + 1) : -1;
		fsx_close(file);
		char message[96] = "It couldn't be read.";
		TorrentPreview look;
		if (got > 0 && torrent_look(data, (size_t)got, &look, message, sizeof message)) {
			if (tr_have_sent)
				free(tr_sent.data);
			tr_sent = (TwebItem){ false, data, (size_t)got, look };
			tr_have_sent = true;
			save_open("Save to");
			return;
		}
		free(data);
		pop_info("Torrent", message);
	} else if (apps_ends(e->name, ".xex")) {
		pop_open(POP_ASK, "Start this program?");
		pop.what = ASK_RUN;
		pop_line("%.90s", e->name);
		pop_line("The dashboard closes; downloads stop until it is back.");
	} else if (apps_ends(e->name, ".xbe")) {
		pop_open(POP_ASK, "Start this original Xbox program?");
		pop.what = ASK_RUN;
		pop_line("%.90s", e->name);
		pop_line("It runs in the emulator with the Xefu files. The dashboard closes.");
	} else if (vid_is_video(e->name)) {
		vid_open(t->path, e->name);
	} else if (apps_ends(e->name, ".txt") || apps_ends(e->name, ".log") || apps_ends(e->name, ".ini") || apps_ends(e->name, ".json") ||
		apps_ends(e->name, ".xml") || apps_ends(e->name, ".cfg") || apps_ends(e->name, ".md")) {
		fm_read_text(full, e->name);
	} else {
		char size[32];
		apps_size(e->size, size, sizeof size);
		pop_info(e->name, size);
		pop_line("Press Y for what can be done with it.");
	}
}

static void fm_menu(void)
{
	FmTab *const t = &fm_tabs[fm_tab];
	int marked = 0;
	for (int i = 0; i < fm_count; i++)
		marked += fm_list[i].marked;
	const FmEntry *const e = t->sel < fm_count ? &fm_list[t->sel] : NULL;
	char title[80];
	if (marked)
		snprintf(title, sizeof title, "%d marked", marked);
	else
		snprintf(title, sizeof title, "%.70s", e ? e->name : "Actions");
	pop_open(POP_MENU, title);
	int *const o = pop.options;
	if (e) {
		o[pop.count++] = DO_COPY;
		o[pop.count++] = DO_CUT;
	}
	if (fm_clip_count)
		o[pop.count++] = DO_PASTE;
	if (e && !marked) {
		if (e->folder)
			o[pop.count++] = DO_NEW_TAB;
		if (!e->folder && (apps_ends(e->name, ".xex") || apps_ends(e->name, ".xbe")))
			o[pop.count++] = DO_ADD_TILE;
		if (!e->folder && (apps_ends(e->name, ".iso") || apps_ends(e->name, ".iso.0") || apps_zip(e->name)))
			o[pop.count++] = DO_INSTALL;
		if (!e->folder && apps_zip(e->name))
			o[pop.count++] = DO_EXTRACT;
		o[pop.count++] = DO_RENAME;
	}
	// Several marked, all of them zips.
	if (marked) {
		bool zips = true;
		for (int i = 0; i < fm_count; i++)
			zips = zips && (!fm_list[i].marked || (!fm_list[i].folder && apps_zip(fm_list[i].name)));
		if (zips)
			o[pop.count++] = DO_EXTRACT;
	}
	o[pop.count++] = DO_NEW_FOLDER;
	if (e) {
		o[pop.count++] = DO_DELETE;
		o[pop.count++] = DO_PROPERTIES;
	}
}

static void fm_do(int what, int *result)
{
	FmTab *const t = &fm_tabs[fm_tab];
	const FmEntry *const e = t->sel < fm_count ? &fm_list[t->sel] : NULL;
	char full[FSX_PATH] = "";
	if (e)
		(void)fsx_join(full, sizeof full, t->path, e->name);
	switch (what) {
	case DO_COPY:
	case DO_CUT:
		fm_clip_forget();
		fm_clip = fm_target_paths(&fm_clip_count);
		fm_clip_move = what == DO_CUT;
		for (int i = 0; i < fm_count; i++)
			fm_list[i].marked = false;
		break;
	case DO_PASTE:
		fm_op_move = fm_clip_move;
		fm_start_job(fm_clip_move ? FILEOP_MOVE : FILEOP_COPY, fm_clip, fm_clip_count, t->path);
		break;
	case DO_EXTRACT: {
		int count = 0;
		char **const paths = fm_target_paths(&count);
		if (paths) {
			fm_op_move = false;
			fm_start_job(FILEOP_EXTRACT, paths, count, t->path);
			for (int i = 0; i < count; i++)
				free(paths[i]);
			free(paths);
		}
		break;
	}
	case DO_NEW_TAB:
		if (e)
			fm_new_tab(full);
		break;
	case DO_RENAME:
		if (e)
			fm_keyboard(DO_RENAME, "Rename", e->name);
		break;
	case DO_NEW_FOLDER:
		fm_keyboard(DO_NEW_FOLDER, "New folder", "New folder");
		break;
	case DO_INSTALL:
		if (e)
			(void)fm_install(e, result);
		break;
	case DO_ADD_TILE:
		if (e) {
			const char *const refused = shortcut_add(full);
			if (refused)
				pop_info("Not added", refused);
			else
				pop_info("Added", "It is on the grid the next time the dashboard starts (Settings, Rescan games, does that now).");
		}
		break;
	case DO_DELETE: {
		static int index[FM_ENTRIES];
		const int n = fm_targets(index);
		pop_open(POP_ASK, "Delete?");
		pop.what = ASK_DELETE;
		for (int i = 0; i < fm_ask_count; i++)
			free(fm_ask_paths[i]);
		free(fm_ask_paths);
		fm_ask_paths = fm_target_paths(&fm_ask_count);
		if (n == 1)
			pop_line("%.90s", fm_list[index[0]].name);
		else
			pop_line("%d things", n);
		pop_line("This can't be undone.");
		break;
	}
	case DO_PROPERTIES:
		if (e) {
			static int index[FM_ENTRIES];
			const int n = fm_targets(index);
			uint64_t bytes = 0;
			int folders = 0;
			for (int i = 0; i < n; i++) {
				bytes += fm_list[index[i]].size;
				folders += fm_list[index[i]].folder;
			}
			pop_open(POP_INFO, "Properties");
			if (n == 1)
				pop_line("%.90s", fm_list[index[0]].name);
			else
				pop_line("%d things, %d of them folders", n, folders);
			char size[32];
			apps_size(bytes, size, sizeof size);
			pop_line(folders ? "Files: %s (what folders hold isn't counted)" : "Size: %s", size);
			pop_line("In %.90s", t->path);
		}
		break;
	default:
		break;
	}
}

static const char *apps_option_name(int what)
{
	static const char *const names[] = { "Copy", "Cut", "Paste", "Open in new tab", "Rename", "New folder", "Install game",
		"Save torrents here", "Delete", "Properties", "Close tab", "Pause", "Resume", "Remove, keep the files",
		"Remove and delete the files", "Show in the file explorer", "Extract here", "Choose files", "Search",
		"Deselect and delete", "Deselect, keep the files", "Download it again", "Force recheck", "Add to the dashboard" };
	return names[what];
}

// ---- both screens

static void apps_open(int which)
{
	app_screen = app_shown = which;
	pop.kind = POP_NONE;
	memset(&anim, 0, sizeof anim);
	// The downloads' bars open already as far as they are: below 0 stands for not drawn yet.
	for (int i = 0; i < TORRENT_MAX; i++)
		anim.done[i] = -1.0f;
	apps_buttons_before = 0xFFFFFFFF;
	fm_probe_drives();
	if (which == APP_FILES) {
		fm_load_tabs();
		fm_load();
	} else if (which == APP_MEDIA) {
		media_open();
	} else {
		tr_tab = tr_from = 0;
		tr_pan = 1.0f;
		(void)tr_start();
	}
}

static void apps_leave(void)
{
	if (app_screen == APP_FILES)
		fm_save_tabs();
	if (app_screen == APP_MEDIA)
		media_leave();
	pick_close();
	if (pop.kind == POP_SAVE || pop.kind == POP_FOLDER)
		tr_sent_drop();
	pop.kind = POP_NONE;
	app_screen = APP_NONE;
}

// At the dashboard's start: downloads left unfinished go on.
static void apps_startup(void)
{
	tr_settings_load();
	DIR *const dir = opendir("game:/torrents");
	bool any = false;
	if (dir) {
		struct dirent *entry;
		while ((entry = readdir(dir)) != NULL)
			any = any || apps_ends(entry->d_name, ".st");
		closedir(dir);
	}
	if (any && !file_exists("game:/skiptorrents.txt"))
		(void)tr_start();
}

// Before the dashboard goes: what is being done is saved and stopped.
static void apps_shutdown(void)
{
	fm_save_tabs();
	fileop_stop();
	tweb_stop();
	torrent_stop();
}

// Every frame: what goes on whether a screen is open or not.
static bool vid_is_on(void);
static void apps_tick(char *message, size_t message_bytes)
{
	// While a video plays, the background jobs are looked at 4 times a second, not every frame: the torrent engine's lock and the
	// file jobs' state are not worth a frame's time then, and nothing on the screen shows them.
	static uint32_t quiet;
	if (vid_is_on() && quiet++ % 15 != 0)
		return;
	tr_count = torrent_snapshot(tr_list, TORRENT_MAX);
	fm_keyboard_poll();
	static uint32_t frames;
	if (frames++ % 60 == 0) {
		// The page for the phone: while the torrents are on the screen or downloading.
		const bool want = tr_set.phone && torrent_running() && (app_screen == APP_TORRENTS || tr_busy());
		if (want && !tweb_running()) {
			if (!tr_pin[0]) {
				uint64_t now = 0;
				KeQuerySystemTime(&now);
				const uint32_t mix = (uint32_t)(now ^ (now >> 17) ^ (uint64_t)apps_now_ms() * 2654435761u);
				snprintf(tr_pin, sizeof tr_pin, "%04u", (unsigned)(mix % 10000));
			}
			if (!tweb_start(TWEB_PORT, tr_pin))
				xsdk_log_write("torrent: the phone page couldn't start, errno %d", errno);
		} else if (!want && tweb_running()) {
			tweb_stop();
		}
	}
	// What a phone sent: taken at once, or asked about once the torrents are on the screen.
	if (!tr_have_sent && pop.kind != POP_FILE && tweb_take(&tr_sent))
		tr_have_sent = true;
	const bool asking = (pick.open && pick.sent) || pop.kind == POP_SAVE || pop.kind == POP_FOLDER;
	if (tr_have_sent && !asking) {
		// Where it goes is asked, once the torrents are on the screen.
		if (app_screen == APP_TORRENTS && pop.kind == POP_NONE && !pick.open)
			save_open("From your phone: save to");
		else if (app_screen == APP_NONE && !message[0])
			snprintf(message, message_bytes, "Sent from your phone: open Torrents to answer");
	}
	// A link's files have become known: shown once, to be chosen.
	static uint8_t offered[TORRENT_MAX][20];
	static int offered_next;
	for (int i = 0; i < tr_count; i++) {
		if (tr_list[i].state != TORRENT_CHOOSING)
			continue;
		bool seen = false;
		for (int k = 0; k < TORRENT_MAX; k++)
			seen = seen || !memcmp(offered[k], tr_list[i].hash, 20);
		if (seen)
			continue;
		if (app_screen == APP_TORRENTS && pop.kind == POP_NONE && !pick.open) {
			memcpy(offered[offered_next++ % TORRENT_MAX], tr_list[i].hash, 20);
			pick_saved(&tr_list[i]);
		} else if (app_screen == APP_NONE && !message[0]) {
			snprintf(message, message_bytes, "A torrent's files are ready: open Torrents");
		}
	}
	// A copy or a delete has ended.
	FileOpStatus s;
	fileop_status(&s);
	if (s.state != FILEOP_IDLE && s.state != FILEOP_RUNNING) {
		fileop_clear();
		if (fm_op_move && s.state == FILEOP_DONE)
			fm_clip_forget();
		fm_op_move = false;
		if (s.state == FILEOP_FAILED && app_screen == APP_NONE) {
			snprintf(message, message_bytes, "File job failed: %.40s", s.message);
		} else if (s.state == FILEOP_FAILED) {
			pop_info("Not everything worked", s.message[0] ? s.message : "Something went wrong.");
		} else if (pop.kind == POP_PROGRESS) {
			pop.kind = POP_NONE;
		}
		if (app_screen == APP_FILES) {
			fm_remember();
			fm_probe_drives();
			fm_load();
		}
	}
}

static void tr_menu(void)
{
	if (tr_sel >= tr_count)
		return;
	const TorrentInfo *const t = &tr_list[tr_sel];
	memcpy(tr_hash, t->hash, 20);
	pop_open(POP_MENU, t->name);
	const bool stopped = t->state == TORRENT_PAUSED || t->state == TORRENT_FAILED || t->state == TORRENT_FINISHED;
	pop.options[pop.count++] = stopped ? DO_RESUME : DO_PAUSE;
	// Its size is that of the files selected: with none selected it is 0, and the files are still to be chosen.
	if (t->size || t->none_selected)
		pop.options[pop.count++] = DO_CHOOSE_FILES;
	if (t->size && t->state != TORRENT_METADATA && t->state != TORRENT_CHOOSING && t->state != TORRENT_CHECKING)
		pop.options[pop.count++] = DO_RECHECK;
	pop.options[pop.count++] = DO_SHOW_FOLDER;
	pop.options[pop.count++] = DO_REMOVE;
	pop.options[pop.count++] = DO_REMOVE_FILES;
}

static void tr_do(int what)
{
	const TorrentInfo *t = NULL;
	for (int i = 0; i < tr_count; i++)
		if (!memcmp(tr_list[i].hash, tr_hash, 20))
			t = &tr_list[i];
	if (!t)
		return;
	if (what == DO_CHOOSE_FILES) {
		pick_saved(t);
	} else if (what == DO_FILES_DELETE) {
		tfw_ask_delete();
	} else if (what == DO_FILES_DESELECT || what == DO_FILES_SELECT) {
		tfw_apply(what);
	} else if (what == DO_PAUSE) {
		torrent_command(tr_hash, TORRENT_PAUSE);
	} else if (what == DO_RESUME) {
		torrent_command(tr_hash, TORRENT_RESUME);
	} else if (what == DO_RECHECK) {
		torrent_command(tr_hash, TORRENT_RECHECK);
	} else if (what == DO_REMOVE || what == DO_REMOVE_FILES) {
		pop_open(POP_ASK, "Remove this download?");
		pop.what = what == DO_REMOVE ? ASK_REMOVE : ASK_REMOVE_FILES;
		pop_line("%.90s", t->name);
		pop_line(what == DO_REMOVE ? "The files stay on the drive." : "Its downloaded files are deleted too.");
	} else if (what == DO_SHOW_FOLDER) {
		char dir[TORRENT_DIR];
		snprintf(dir, sizeof dir, "%s", t->dir);
		app_screen = app_shown = APP_FILES;
		anim.fm_slide = 1.0f;
		fm_load_tabs();
		fm_in_files = true;
		fm_go(dir, "");
	}
}

// Starts a program, closing the dashboard; returns only if it didn't start, and then false.
static bool apps_run(const char *full)
{
	// As launching a game: this start got going.
	write_startup_count(0);
	apps_shutdown();
	sfx_close();
	const int rc = xsdk_launch(full, NULL, 0);
	xsdk_log_write("files: starting %s returned %d, errno %d", full, rc, errno);
	if (sound_on)
		(void)sfx_init();
	apps_startup();
	return false;
}

// Starts an original Xbox program, a .xbe on the console's hard disk, with the emulator (xbe_prepare, main.c, and stub way 13).
// Returns only if it didn't start; message says why.
static bool apps_run_xbe(const char *full, char *message, size_t message_bytes)
{
	LaunchRequest request;
	char stub[48];
	if (!xbe_prepare(full, &request, stub, sizeof stub, message, message_bytes))
		return false;
	write_startup_count(0);
	apps_shutdown();
	sfx_close();
	const int rc = xsdk_launch(stub, &request, sizeof request);
	xsdk_log_write("files: starting %s returned %d, errno %d", stub, rc, errno);
	if (sound_on)
		(void)sfx_init();
	apps_startup();
	snprintf(message, message_bytes, "The launcher didn't start.");
	return false;
}
// What the explorer's and the install guard's start of a file does: a .xbe goes to the emulator, a program starts as it is.
static bool apps_start(const char *full, char *message, size_t message_bytes)
{
	if (apps_ends(full, ".xbe"))
		return apps_run_xbe(full, message, message_bytes);
	snprintf(message, message_bytes, "%s", full);
	return apps_run(full);
}

static void apps_answer(int *result)
{
	(void)result;
	const int what = pop.what;
	pop.kind = POP_NONE;
	if (what == ASK_DELETE) {
		if (fm_ask_paths) {
			fm_start_job(FILEOP_DELETE, fm_ask_paths, fm_ask_count, "");
			for (int i = 0; i < fm_ask_count; i++)
				free(fm_ask_paths[i]);
			free(fm_ask_paths);
			fm_ask_paths = NULL;
			fm_ask_count = 0;
		}
	} else if (what == ASK_RUN) {
		FmTab *const t = &fm_tabs[fm_tab];
		char full[FSX_PATH];
		if (t->sel >= fm_count || !fsx_join(full, sizeof full, t->path, fm_list[t->sel].name))
			return;
		// With an install in progress the explorer is left for the warning over the dashboard.
		if (guard_blocks(GUARD_XEX)) {
			snprintf(guard_path, sizeof guard_path, "%s", full);
			apps_leave();
			return;
		}
		char why[96];
		if (!apps_start(full, why, sizeof why))
			pop_info("It didn't start", why);
	} else if (what == ASK_REMOVE || what == ASK_REMOVE_FILES) {
		torrent_command(tr_hash, what == ASK_REMOVE ? TORRENT_REMOVE : TORRENT_DELETE);
	} else if (what == ASK_SPLIT) {
		tr_set.split = 1;
		tr_settings_save();
		tr_apply();
	} else if (what == ASK_FILES_DELETE) {
		if (pick.open && pick.window)
			tfw_apply(DO_FILES_DELETE);
	}
}

// A setting's values as a menu, and the one it has now.
static int choice_count(int row)
{
	return row == 0 ? 5 : row == 1 ? 5 : row == 2 ? 3 : 4;
}

static int *choice_value(int row)
{
	return row == 0 ? &tr_set.down : row == 1 ? &tr_set.up : row == 2 ? &tr_set.active : &tr_set.ratio;
}

static void tr_change_setting(int row)
{
	if (row == 6) {
		tr_set.video_pause = !tr_set.video_pause;
		tr_settings_save();
		return;
	}
	if (row == 5) {
		if (tr_set.split) {
			tr_set.split = 0;
			tr_settings_save();
			tr_apply();
		} else {
			pop_open(POP_ASK, "Split large files?");
			pop.what = ASK_SPLIT;
			pop_line("ISO and zip files over 4 GB are saved in pieces.");
			pop_line("Only this dashboard can read them: games, other");
			pop_line("apps and FTP see separate pieces.");
		}
		return;
	}
	if (row >= 4) {
		// On or off.
		tr_set.phone = !tr_set.phone;
		tr_settings_save();
		return;
	}
	static const char *const titles[4] = { "Download limit", "Upload limit", "Downloads at once", "Stop seeding" };
	pop_open(POP_CHOICE, titles[row]);
	pop.what = row;
	pop.count = choice_count(row);
	pop.sel = *choice_value(row);
}

// The pad, while a screen is open; the directions come with main.c's repeating.
static int apps_input(const INPUT_GAMEPAD *pad, bool up, bool down, bool left, bool right)
{
	int result = APPS_STAY;
	const uint32_t now = pad->buttons;
	const uint32_t pressed = now & ~apps_buttons_before;
	const bool first = apps_buttons_before == 0xFFFFFFFF;
	apps_buttons_before = now;
	if (first)
		return result;
	// Start leaves the explorer, from wherever in it one is.
	if ((pressed & INPUT_GAMEPAD_START) && app_screen == APP_FILES) {
		sfx_play(SFX_BACK);
		apps_leave();
		return result;
	}
	const bool a = pressed & INPUT_GAMEPAD_A, x = pressed & INPUT_GAMEPAD_X, y = pressed & INPUT_GAMEPAD_Y;
	const bool lb = pressed & INPUT_GAMEPAD_LEFT_SHOULDER, rb = pressed & INPUT_GAMEPAD_RIGHT_SHOULDER;
	const bool back = pressed & INPUT_GAMEPAD_BACK;
	bool b_tap = false;

	if (pop.kind != POP_NONE) {
		if (pressed & INPUT_GAMEPAD_B) {
			if (pop.kind == POP_PROGRESS) {
				fileop_cancel();
			} else if (pop.kind == POP_FOLDER) {
				folder_back();
			} else if (pop.kind == POP_FILE) {
				file_back();
			} else {
				if (pop.kind == POP_SAVE)
					tr_sent_drop();
				pop.kind = POP_NONE;
			}
			sfx_play(SFX_BACK);
		} else if (pop.kind == POP_TEXT) {
			const int most = fm_text_lines > 16 ? fm_text_lines - 16 : 0;
			if (up && fm_text_first > 0)
				fm_text_first--;
			if (down && fm_text_first < most)
				fm_text_first++;
			if (lb)
				fm_text_first = fm_text_first > 15 ? fm_text_first - 15 : 0;
			if (rb)
				fm_text_first = fm_text_first + 15 < most ? fm_text_first + 15 : most;
		} else if (pop.kind == POP_MENU || pop.kind == POP_ASK || pop.kind == POP_CHOICE || pop.kind == POP_SAVE ||
			pop.kind == POP_FOLDER || pop.kind == POP_FILE) {
			if (up && pop.sel > 0)
				pop.sel--, sfx_play(SFX_LIST);
			if (down && pop.sel + 1 < pop.count)
				pop.sel++, sfx_play(SFX_LIST);
			if (a && pop.count) {
				sfx_play(SFX_SELECT);
				if (pop.kind == POP_MENU) {
					const int what = pop.options[pop.sel];
					pop.kind = POP_NONE;
					if (app_screen == APP_FILES)
						fm_do(what, &result);
					else
						tr_do(what);
				} else if (pop.kind == POP_ASK) {
					if (pop.sel == 0)
						apps_answer(&result);
					else
						pop.kind = POP_NONE;
				} else if (pop.kind == POP_CHOICE) {
					// The menu stays, as the dashboard's own do, with the new value marked.
					*choice_value(pop.what) = pop.sel;
					tr_apply();
					tr_settings_save();
				} else if (pop.kind == POP_FILE) {
					file_pressed();
				} else {
					place_pressed();
				}
			}
		} else if (pop.kind == POP_INFO && a) {
			pop.kind = POP_NONE;
			sfx_play(SFX_BACK);
		}
		if (result == APPS_INSTALLER)
			apps_leave();
		return result;
	}

	// Fading out: no button counts.
	if (pick.open && pick.closing)
		return result;

	if (pick.open && pick.window) {
		// A download's files, in their window: the folders open and close, Y or A on a file has the options.
		const int rows = pick.view_count;
		const TorrentInfo *const t = tfw_torrent();
		if (!t || (pressed & INPUT_GAMEPAD_B)) {
			if (t)
				pick_dismiss();
			else
				pick_close();
			sfx_play(SFX_BACK);
			return result;
		}
		if (up && pick.sel > 0) {
			pick.sel--;
			sfx_play(SFX_LIST);
		} else if (down && pick.sel + 1 < rows) {
			pick.sel++;
			sfx_play(SFX_LIST);
		} else if (lb) {
			pick.sel = pick.sel > PICK_ROWS ? pick.sel - PICK_ROWS : 0;
			sfx_play(SFX_LIST);
		} else if (rb && rows) {
			pick.sel = pick.sel + PICK_ROWS < rows ? pick.sel + PICK_ROWS : rows - 1;
			sfx_play(SFX_LIST);
		} else if ((left || right) && pick.sel < rows) {
			PickNode *const node = &pick.nodes[pick.view[pick.sel]];
			if (node->file < 0 && node->open != right) {
				node->open = right;
				pick_rows();
				sfx_play(right ? SFX_OPEN : SFX_BACK);
			} else if (right && node->file < 0 && pick.sel + 1 < rows) {
				pick.sel++;
				sfx_play(SFX_LIST);
			} else if (left && node->depth) {
				// To the folder it is in.
				while (pick.sel > 0 && pick.nodes[pick.view[pick.sel]].depth >= node->depth)
					pick.sel--;
				sfx_play(SFX_LIST);
			}
		} else if (a && pick.sel < rows) {
			tfw_menu();
			sfx_play(SFX_OPEN);
		} else if (back) {
			// Only the files that are being downloaded, or all of them.
			pick.only = !pick.only;
			pick_rows();
			sfx_play(SFX_SELECT);
		} else if (x && pick.sel < rows) {
			// Marks the row, or unmarks it, and moves down, as the file explorer's X does.
			tfw_mark(pick.view[pick.sel]);
			if (pick.sel + 1 < rows)
				pick.sel++;
			sfx_play(SFX_SELECT);
		}
		if (pick.open) {
			if (pick.sel < pick.first)
				pick.first = pick.sel;
			if (pick.sel >= pick.first + PICK_ROWS)
				pick.first = pick.sel - PICK_ROWS + 1;
		}
		return result;
	}

	if (pick.open) {
		const int rows = pick.view_count;
		if (pressed & INPUT_GAMEPAD_B) {
			pick_dismiss();
			sfx_play(SFX_BACK);
		} else if (up && pick.sel > 0) {
			pick.sel--;
			sfx_play(SFX_LIST);
		} else if (down && pick.sel + 1 < rows) {
			pick.sel++;
			sfx_play(SFX_LIST);
		} else if (lb) {
			pick.sel = pick.sel > PICK_ROWS ? pick.sel - PICK_ROWS : 0;
			sfx_play(SFX_LIST);
		} else if (rb && rows) {
			pick.sel = pick.sel + PICK_ROWS < rows ? pick.sel + PICK_ROWS : rows - 1;
			sfx_play(SFX_LIST);
		} else if ((left || right) && pick.sel < rows) {
			PickNode *const node = &pick.nodes[pick.view[pick.sel]];
			const bool folder = node->file < 0;
			if (folder && !pick.search[0] && node->open != right) {
				node->open = right;
				pick_rows();
				sfx_play(right ? SFX_OPEN : SFX_BACK);
			} else if (right && folder && pick.sel + 1 < rows) {
				pick.sel++;
				sfx_play(SFX_LIST);
			} else if (left && node->depth) {
				// To the folder it is in.
				while (pick.sel > 0 && pick.nodes[pick.view[pick.sel]].depth >= node->depth)
					pick.sel--;
				sfx_play(SFX_LIST);
			}
		} else if (a && pick.sel < rows) {
			const int i = pick.view[pick.sel];
			const PickNode *const node = &pick.nodes[i];
			if (!pick_tick(i, node->end)) {
				pop_info("Too big for the hard drive", "A file over 4 GB can't be saved to it.");
				pick_split_hint();
				sfx_play(SFX_BACK);
			} else {
				if (node->file >= 0 && pick.sel + 1 < rows)
					pick.sel++;
				sfx_play(SFX_SELECT);
			}
		} else if (back) {
			// Every file the search has in view ticked, in closed folders too, or if they all are already, none.
			(void)pick_tick(0, pick.node_count);
			sfx_play(SFX_SELECT);
		} else if (x) {
			sfx_play(SFX_SELECT);
			pick_confirm();
		} else if (y) {
			sfx_play(SFX_OPEN);
			fm_keyboard(DO_SEARCH, "Search the files", pick.search);
		}
		if (pick.open) {
			if (pick.sel < pick.first)
				pick.first = pick.sel;
			if (pick.sel >= pick.first + PICK_ROWS)
				pick.first = pick.sel - PICK_ROWS + 1;
		}
		return result;
	}

	b_tap = pressed & INPUT_GAMEPAD_B;
	if (b_tap && app_screen == APP_TORRENTS) {
		sfx_play(SFX_BACK);
		apps_leave();
		return result;
	}

	if (app_screen == APP_FILES) {
		FmTab *const t = &fm_tabs[fm_tab];
		if (lb && fm_tab > 0) {
			fm_show_tab(fm_tab - 1);
			sfx_play(SFX_TAB);
		} else if (rb) {
			// Past the last tab, a new one.
			if (fm_tab + 1 < fm_tab_count)
				fm_show_tab(fm_tab + 1);
			else
				fm_new_tab("hdd:/");
			sfx_play(SFX_TAB);
		} else if (back) {
			fm_close_tab();
			sfx_play(SFX_BACK);
		} else if (!fm_in_files) {
			const int drive = fm_drive_of(t->path);
			int to = -1;
			if (up)
				for (int i = drive - 1; i >= 0 && to < 0; i--)
					to = fm_drive_there[i] ? i : -1;
			if (down)
				for (int i = drive + 1; i < 4 && to < 0; i++)
					to = fm_drive_there[i] ? i : -1;
			if (to >= 0) {
				char root[8];
				snprintf(root, sizeof root, "%s/", fm_drive_ids[to]);
				fm_go(root, "");
				sfx_play(SFX_LIST);
			}
			if (a || right) {
				// A drive's own top folder.
				char root[8];
				snprintf(root, sizeof root, "%s/", fm_drive_ids[fm_drive_of(t->path)]);
				if (a)
					fm_go(root, "");
				fm_in_files = true;
				sfx_play(SFX_SELECT);
			}
		} else {
			if (up && t->sel > 0)
				t->sel--, sfx_play(SFX_LIST);
			if (down && t->sel + 1 < fm_count)
				t->sel++, sfx_play(SFX_LIST);
			if (left) {
				fm_probe_drives();
				fm_in_files = false;
				sfx_play(SFX_LIST);
			} else if (a) {
				sfx_play(SFX_SELECT);
				fm_open_entry();
			} else if (b_tap) {
				sfx_play(SFX_BACK);
				fm_up();
			} else if (x && t->sel < fm_count) {
				fm_list[t->sel].marked = !fm_list[t->sel].marked;
				if (t->sel + 1 < fm_count)
					t->sel++;
				sfx_play(SFX_SELECT);
			} else if (y) {
				sfx_play(SFX_OPEN);
				fm_menu();
			}
		}
		FmTab *const front = &fm_tabs[fm_tab];
		if (front->sel < front->first)
			front->first = front->sel;
		if (front->sel >= front->first + FM_ROWS)
			front->first = front->sel - FM_ROWS + 1;
		if (front->first > 0 && front->first + FM_ROWS > fm_count)
			front->first = fm_count > FM_ROWS ? fm_count - FM_ROWS : 0;
	} else {
		const int rows = tr_tab == 0 ? tr_count : tr_tab == 2 ? 7 : 0;
		if (lb || rb) {
			// The pages sit in a row, so there's nothing to the left of the first or the right of the last.
			const int next = tr_tab + (lb ? -1 : 1);
			if (next >= 0 && next < 3) {
				tr_left_from = pan_cut(tr_pan, tr_dir, tr_from != tr_tab);
				tr_from = tr_tab;
				tr_dir = lb ? -1 : 1;
				tr_tab = next;
				tr_sel = 0;
				tr_pan = 0.0f;
				fm_probe_drives();
				sfx_play(SFX_TAB);
			}
		} else if (up && tr_sel > 0) {
			tr_sel--;
			sfx_play(SFX_LIST);
		} else if (down && tr_sel + 1 < rows) {
			tr_sel++;
			sfx_play(SFX_LIST);
		} else if (tr_tab == 0 && tr_sel < tr_count) {
			const TorrentInfo *const t = &tr_list[tr_sel];
			memcpy(tr_hash, t->hash, 20);
			if (a && (t->state == TORRENT_CHOOSING || t->none_selected)) {
				pick_saved(t);
				sfx_play(SFX_OPEN);
			} else if (a) {
				if (t->size) {
					// Its files, with how much of each is downloaded.
					tfw_open(t);
				} else {
					// Nothing is known of them yet: what is known, as before.
					pop_open(POP_INFO, "Details");
					pop_line("%.90s", t->name);
					pop_line("To download: not known yet, of %d file(s)", t->files);
					pop_line("Connected to %d peers", t->peers);
					pop_line("Saved to %.80s", t->dir);
					if (t->message[0])
						pop_line("%.90s", t->message);
				}
				sfx_play(SFX_OPEN);
			} else if (x) {
				const bool stopped = t->state == TORRENT_PAUSED || t->state == TORRENT_FAILED || t->state == TORRENT_FINISHED;
				torrent_command(t->hash, stopped ? TORRENT_RESUME : TORRENT_PAUSE);
				sfx_play(SFX_SELECT);
			} else if (y) {
				tr_menu();
				sfx_play(SFX_OPEN);
			}
		} else if (tr_tab == 1 && a) {
			sfx_play(SFX_OPEN);
			file_open();
		} else if (tr_tab == 2 && a) {
			tr_change_setting(tr_sel);
			sfx_play(SFX_SELECT);
		}
		if (tr_tab == 0 && tr_sel >= tr_count)
			tr_sel = tr_count ? tr_count - 1 : 0;
	}
	return result;
}

// The torrents' settings, as rows of a settings page.
static int tr_setting_items(FlyItem *out)
{
	static char number[8];
	snprintf(number, sizeof number, "%d", tr_active_values[tr_set.active]);
	fly_set(&out[0], "Download limit", tr_down_names[tr_set.down], "The most that is downloaded a second.", 0, ICON_INSTALL);
	fly_set(&out[1], "Upload limit", tr_up_names[tr_set.up], "The most that is sent to others a second.", 0, ICON_SERVER);
	fly_set(&out[2], "At once", number, "How many downloads run at the same time. The others wait their turn.", 0, ICON_ALBUMS);
	fly_set(&out[3], "Stop seeding", tr_ratio_names[tr_set.ratio],
		"When to stop sending a finished download to others, by how much of its size has been sent.", 0, ICON_CHECK);
	fly_set(&out[4], "Phone page", tr_set.phone ? "On" : "Off",
		"A page on your own network, with a PIN, for sending torrent files and magnet links.", 0, ICON_SERVER);
	fly_set(&out[5], "Split large files", tr_set.split ? "On" : "Off",
		"Saves ISO and zip files over 4 GB to the hard drive in pieces. Only this dashboard can read them.", 0, ICON_CUT);
	fly_set(&out[6], "Pause for videos", tr_set.video_pause ? "On" : "Off",
		"Downloads wait while a video is open, and go on when you leave it.", 0, ICON_PAUSE);
	return 7;
}

// ---- drawing

// The screens' colours: the settings pages' own, which read well on every background.
typedef struct {
	uint32_t surface, side, ink, dim, pick, pick_ink, warn, accent;
} AppsColours;

static AppsColours apps_colours(void)
{
	const uint32_t c = theme.row_bg;
	const bool light = ((c >> 16 & 0xFF) * 3 + (c >> 8 & 0xFF) * 6 + (c & 0xFF)) / 10 > 140;
	AppsColours k;
	k.surface = theme.row_bg;
	k.side = mix_color(theme.row_bg, 0xFF000000, light ? 0.09f : 0.22f);
	k.ink = theme.row_text;
	k.dim = mix_color(theme.row_text, theme.row_bg, light ? 0.28f : 0.38f);
	k.pick = accent_dark();
	k.pick_ink = 0xFFFFFFFF;
	k.warn = light ? 0xFFA84300 : COLOR_WARN;
	k.accent = light ? accent_dark() : accent_color;
	return k;
}

// Whether the moving highlight is mostly over the row at y.
static bool apps_lit(float highlight, int32_t y, int32_t height)
{
	return fabsf(highlight - (float)y) < (float)height / 2.0f;
}

typedef struct {
	int icon;
	const char *label;
} AppsHint;
// The two bumpers together.
enum { HINT_BUMPERS = -2 };

// A screen's own hints, in the strip at the corner, over the dashboard's.
static void apps_hints(const AppsHint *list, int count)
{
	// Until the screen is half way, the dashboard's own are still there.
	if (app_e <= 0.5f)
		return;
	Hint hints[HINTS_MAX];
	if (count > HINTS_MAX)
		count = HINTS_MAX;
	for (int i = 0; i < count; i++)
		hints[i] = (Hint){ list[i].icon == HINT_BUMPERS ? ICON_LB : list[i].icon, list[i].icon == HINT_BUMPERS, list[i].label };
	hints_show(hints, count);
}

static void apps_frame(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color)
{
	rect(x, y, w, 2, color);
	rect(x, y + h - 2, w, 2, color);
	rect(x, y, 2, h, color);
	rect(x + w - 2, y, 2, h, color);
}

static void apps_right(int32_t right, int32_t y, uint32_t color, const char *text)
{
	txt(right - text_width(FONT_SMALL, text), y, 1, color, text);
}

// A line cut to fit.
static void apps_fit(int32_t x, int32_t y, uint32_t color, const char *text, int32_t width)
{
	char shown[NAME_BYTES + 8];
	fit_px(FONT_SMALL, text, width, shown, sizeof shown);
	txt(x, y, 1, color, shown);
}

// What slides in from a side: moved and faded by how far it still has to come.
typedef struct {
	int32_t dx;
	float alpha;
} SlideKeep;

static SlideKeep slide_begin(float *slide, float distance)
{
	const SlideKeep keep = { g_dx, g_alpha };
	g_dx += (int32_t)(*slide * distance);
	g_alpha *= 1.0f - 0.85f * fabsf(*slide);
	*slide *= 0.78f;
	if (fabsf(*slide) < 0.01f)
		*slide = 0.0f;
	return keep;
}

static void slide_end(SlideKeep keep)
{
	g_dx = keep.dx;
	g_alpha = keep.alpha;
}

static const char *fm_kind(const FmEntry *e)
{
	static const struct {
		const char *ending, *kind;
	} kinds[] = { { ".iso", "Disc image" }, { ".iso.0", "Disc image" }, { ".zip", "Zip archive" }, { ".zip.0", "Zip, in pieces" },
		{ ".xex", "Program" },
		{ ".torrent", "Torrent" }, { ".txt", "Text" }, { ".log", "Log" }, { ".ini", "Settings" }, { ".json", "Text" }, { ".xml", "Text" },
		{ ".jpg", "Picture" }, { ".png", "Picture" }, { ".mp4", "Video" }, { ".mkv", "Video" }, { ".avi", "Video" }, { ".wmv", "Video" },
		{ ".mp3", "Music" }, { ".wma", "Music" } };
	if (e->folder)
		return "Folder";
	for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++)
		if (apps_ends(e->name, kinds[i].ending))
			return kinds[i].kind;
	return "File";
}

static int fm_icon(const FmEntry *e)
{
	if (e->folder)
		return ICON_FOLDER;
	if (apps_ends(e->name, ".iso") || apps_ends(e->name, ".iso.0") || apps_zip(e->name))
		return ICON_DISC;
	if (apps_ends(e->name, ".jpg") || apps_ends(e->name, ".png"))
		return ICON_IMAGE;
	if (apps_ends(e->name, ".torrent"))
		return ICON_INSTALL;
	return ICON_ALBUMS;
}

static void fm_draw(void)
{
	enum { SIDE_W = 236, ROW = 46, TABS_Y = 42, PATH_Y = 90, HEAD_Y = 136, LIST_Y = 168, FOOT_Y = 628 };
	const AppsColours k = apps_colours();
	const int32_t left = MARGIN_X, width = (int32_t)screen_w - 2 * MARGIN_X;
	const int32_t cx = left + SIDE_W, cw = width - SIDE_W;
	// The tabs, each gliding to its place; a new one grows and a closed one shrinks away.
	const int32_t share = (width - 44 - CLOCK_ROOM) / (fm_tab_count ? fm_tab_count : 1);
	const int32_t tab_w = share > 220 ? 220 : share;
	if (anim.gone_w > 1.0f) {
		rect((int32_t)anim.gone_x, TABS_Y, (int32_t)anim.gone_w - 4, 42, k.side);
		anim.gone_w *= 0.74f;
	}
	int32_t end = left;
	for (int i = 0; i < fm_tab_count; i++) {
		const float tx = (float)(left + i * tab_w);
		if (anim.tab_x[i] < 1.0f) {
			anim.tab_x[i] = tx;
			anim.tab_w[i] = (float)tab_w;
		}
		anim.tab_x[i] += (tx - anim.tab_x[i]) * 0.3f;
		anim.tab_w[i] += ((float)tab_w - anim.tab_w[i]) * 0.3f;
		const int32_t x = (int32_t)(anim.tab_x[i] + 0.5f), w = (int32_t)(anim.tab_w[i] + 0.5f);
		const bool on = i == fm_tab;
		if (w > 4) {
			rect(x, TABS_Y, w - 4, 42, on ? k.pick : k.side);
			if (on)
				rect(x, TABS_Y, w - 4, 3, accent_color);
		}
		if (w > 60)
			apps_fit(x + 12, TABS_Y + 12, on ? k.pick_ink : k.dim, fm_title(fm_tabs[i].path), w - 28);
		end = x + w;
	}
	if (fm_tab_count < FM_TABS) {
		rect(end, TABS_Y, 40, 42, k.side);
		// A plus drawn, in the middle of its square.
		rect(end + 12, TABS_Y + 20, 16, 2, k.ink);
		rect(end + 19, TABS_Y + 13, 2, 16, k.ink);
	}
	const FmTab *const t = &fm_tabs[fm_tab];
	// Everything under the tabs slides in when another tab comes to the front.
	const SlideKeep window = slide_begin(&anim.fm_window, 120.0f);
	// The panels: the bar with the path, the drives, the list.
	rect(left, PATH_Y, width, 42, k.pick);
	txt(left + 16, PATH_Y + 1, 2, k.pick_ink, "Files");
	rect(left, PATH_Y + 42, SIDE_W, FOOT_Y + 28 - (PATH_Y + 42), k.side);
	rect(cx, PATH_Y + 42, cw, FOOT_Y - (PATH_Y + 42), k.surface);
	// The end of a long path says where one is.
	const char *shown = t->path;
	while (strlen(shown) > 4 && text_width(FONT_SMALL, shown) > cw - (fm_clip_count ? 240 : 40))
		shown++;
	txt(cx + 14, PATH_Y + 11, 1, k.pick_ink, shown);
	if (fm_clip_count) {
		char clip[48];
		snprintf(clip, sizeof clip, "%s: %d", fm_clip_move ? "Cut" : "Copied", fm_clip_count);
		apps_right(left + width - 14, PATH_Y + 11, k.pick_ink, clip);
	}
	// The drives.
	int row = 0, open_row = 0;
	const int open = fm_drive_of(t->path);
	for (int i = 0; i < 4; i++)
		if (fm_drive_there[i]) {
			if (i == open)
				open_row = row;
			row++;
		}
	const int32_t drive_at = HEAD_Y + open_row * 64;
	rect(left, drive_at, SIDE_W, 60, fm_in_files ? k.surface : sel_fill(SEL_DRIVES, k.pick));
	rect(left, drive_at, 4, 60, accent_color);
	row = 0;
	for (int i = 0; i < 4; i++) {
		if (!fm_drive_there[i])
			continue;
		const int32_t y = HEAD_Y + row++ * 64;
		const bool lit = !fm_in_files && apps_lit((float)drive_at, y, 60);
		icon_draw(i ? ICON_SERVER : ICON_ALBUMS, left + 14, y + 14, 30, 30, lit ? k.pick_ink : k.accent);
		txt(left + 56, y + 8, 1, lit ? k.pick_ink : k.ink, fm_drive_names[i]);
		char size[32], free_text[48];
		apps_size(fm_drive_free[i], size, sizeof size);
		snprintf(free_text, sizeof free_text, "%s free", size);
		txt(left + 56, y + 32, 1, lit ? k.pick_ink : k.dim, free_text);
	}
	txt(cx + 60, HEAD_Y + 4, 1, k.dim, "Name");
	txt(cx + cw - 300, HEAD_Y + 4, 1, k.dim, "Type");
	apps_right(cx + cw - 14, HEAD_Y + 4, k.dim, "Size");
	rect(cx, HEAD_Y + 28, cw, 1, theme.row_line);
	// The list slides in when the folder or the tab changes.
	// Cut to the list's own panel, so that nothing sliding goes over the drives or past the edge.
	clip_begin(cx + g_dx, LIST_Y + g_dy, cw, FM_ROWS * ROW);
	const SlideKeep keep = slide_begin(&anim.fm_slide, 70.0f);
	for (int i = 0; i < FM_ROWS && t->first + i < fm_count; i++)
		if (fm_list[t->first + i].marked)
			rect(cx, LIST_Y + i * ROW, cw, ROW - 2, mix_color(accent_color, k.surface, 0.6f));
	const int32_t at = LIST_Y + (t->sel - t->first) * ROW;
	if (fm_count) {
		if (fm_in_files)
			rect(cx, at, cw, ROW - 2, sel_fill(SEL_FILES, k.pick));
		else
			apps_frame(cx, at, cw, ROW - 2, k.dim);
	}
	for (int i = 0; i < FM_ROWS && t->first + i < fm_count; i++) {
		const FmEntry *const e = &fm_list[t->first + i];
		const int32_t y = LIST_Y + i * ROW;
		const bool lit = fm_in_files && apps_lit((float)at, y, ROW);
		const uint32_t ink = lit ? k.pick_ink : k.ink, dim = lit ? k.pick_ink : k.dim;
		// A marked one has a bar at its side too, which the highlight doesn't hide.
		if (e->marked)
			rect(cx, y, 5, ROW - 2, accent_color);
		icon_draw(fm_icon(e), cx + 14, y + 7, 30, 30, lit ? k.pick_ink : e->folder ? k.accent : k.ink);
		apps_fit(cx + 60, y + 12, ink, e->name, cw - 390);
		txt(cx + cw - 300, y + 12, 1, dim, fm_kind(e));
		if (!e->folder) {
			char size[32];
			apps_size(e->size, size, sizeof size);
			apps_right(cx + cw - 14, y + 12, dim, size);
		}
	}
	if (!fm_count)
		txt(cx + 20, LIST_Y + 14, 1, k.dim, fm_unreadable ? "This folder can't be read." : "This folder is empty.");
	slide_end(keep);
	clip_end();
	int marked = 0;
	for (int i = 0; i < fm_count; i++)
		marked += fm_list[i].marked;
	char foot[80];
	if (marked)
		snprintf(foot, sizeof foot, "%d marked", marked);
	else
		snprintf(foot, sizeof foot, "%d item%s%s", fm_count, fm_count == 1 ? "" : "s", fm_cut ? " (the first 1500 only)" : "");
	rect(cx, FOOT_Y, cw, 28, k.side);
	txt(cx + 14, FOOT_Y + 4, 1, k.dim, foot);
	// One thin line between the left side and the right.
	rect(cx - 1, PATH_Y, 1, FOOT_Y + 28 - PATH_Y, theme.row_line);
	slide_end(window);
	const AppsHint in_files[] = { { HINT_BUMPERS, "Tabs" }, { ICON_BACK, "Close tab" }, { ICON_A, "Open" }, { ICON_X, "Mark" },
		{ ICON_Y, "Actions" }, { ICON_B, "Up" }, { ICON_START, "Exit" } };
	const AppsHint in_drives[] = { { HINT_BUMPERS, "Tabs" }, { ICON_A, "Open drive" }, { ICON_START, "Exit" } };
	if (fm_in_files)
		apps_hints(in_files, 7);
	else
		apps_hints(in_drives, 3);
}

static void apps_time_left(unsigned minutes, char *out, size_t out_bytes)
{
	if (minutes < 60)
		snprintf(out, out_bytes, ", about %u min left", minutes);
	else if (minutes % 60)
		snprintf(out, out_bytes, ", about %u h %u min left", minutes / 60, minutes % 60);
	else
		snprintf(out, out_bytes, ", about %u h left", minutes / 60);
}

static void tr_status_text(const TorrentInfo *t, char *out, size_t out_bytes)
{
	char rate[32], left[32] = "";
	apps_size(t->state == TORRENT_SEEDING ? t->up_rate : t->down_rate, rate, sizeof rate);
	switch (t->state) {
	case TORRENT_CHECKING:
		snprintf(out, out_bytes, "Looking at what is on the drive: %d%%", t->checked);
		break;
	case TORRENT_METADATA:
		snprintf(out, out_bytes, "Getting the details from peers (%d connected) %s", t->peers, t->message);
		break;
	case TORRENT_CHOOSING:
		snprintf(out, out_bytes, "Press A to choose its files");
		break;
	case TORRENT_QUEUED:
		snprintf(out, out_bytes, "Waiting for its turn");
		break;
	case TORRENT_DOWNLOADING:
		if (t->down_rate > 1024) {
			const uint64_t seconds = (t->size - t->done) / t->down_rate;
			if (seconds < 100 * 3600)
				apps_time_left((unsigned)(seconds / 60 + 1), left, sizeof left);
		}
		if (!t->peers && t->message[0])
			snprintf(out, out_bytes, "%s", t->message);
		else
			snprintf(out, out_bytes, "%s/s from %d peers%s", rate, t->peers, left);
		break;
	case TORRENT_PAUSED:
		// A torrent kept with no file selected says so (torrent.c, hold_unwanted).
		snprintf(out, out_bytes, "%s", t->none_selected ? "No files selected" : "Paused");
		break;
	case TORRENT_SEEDING:
		snprintf(out, out_bytes, "Downloaded; sending %s/s to %d peers", rate, t->peers);
		break;
	case TORRENT_FINISHED:
		snprintf(out, out_bytes, "Finished");
		break;
	default:
		snprintf(out, out_bytes, "%s", t->message);
		break;
	}
	if (t->left_out && t->state != TORRENT_FAILED) {
		const size_t n = strlen(out);
		snprintf(out + n, out_bytes - n, "  (%d over 4 GB left out)", t->left_out);
	}
}

static void qr_draw(const char *address, int32_t x, int32_t y, int square)
{
	static char made[80];
	static uint8_t modules[QR_SIDE * QR_SIDE];
	static bool good;
	if (strcmp(made, address)) {
		snprintf(made, sizeof made, "%s", address);
		good = qr_make(made, modules);
	}
	if (!good)
		return;
	// The white round it is part of the code.
	const int32_t side = (QR_SIDE + 8) * square;
	rect(x, y, side, side, 0xFFFFFFFF);
	for (int row = 0; row < QR_SIDE; row++)
		for (int column = 0; column < QR_SIDE; column++) {
			if (!modules[row * QR_SIDE + column])
				continue;
			// Dark squares side by side as one.
			int run = 1;
			while (column + run < QR_SIDE && modules[row * QR_SIDE + column + run])
				run++;
			rect(x + (column + 4) * square, y + (row + 4) * square, run * square, square, 0xFF000000);
			column += run - 1;
		}
}

enum { TR_TOP = 116, TR_ROW = 84, TR_ROWS = 6 };

static void tr_draw_page(int page, int sel)
{
	enum { TOP = TR_TOP, ROW = TR_ROW, ROWS = TR_ROWS };
	const AppsColours k = apps_colours();
	const int32_t left = MARGIN_X, width = (int32_t)screen_w - 2 * MARGIN_X;
	char a[32], line[TORRENT_DIR + 64];
	if (page == 0) {
		static int first;
		if (sel < first)
			first = sel;
		if (sel >= first + ROWS)
			first = sel - ROWS + 1;
		if (first >= tr_count)
			first = 0;
		// One panel for the whole list, however few are in it, like the other tabs'.
		enum { LINE = 4 };
		if (tr_count) {
			rect(left, TOP, width, LINE + ROWS * ROW, k.surface);
			rect(left, TOP, width, LINE, accent_color);
		}
		for (int i = 0; i < ROWS && first + i < tr_count; i++)
			rect(left, TOP + LINE + (i + 1) * ROW - 1, width, 1, theme.row_line);
		const int32_t at = TOP + LINE + (sel - first) * ROW;
		if (tr_count)
			rect(left, at, width, ROW - 1, sel_fill(SEL_DOWNLOADS, k.pick));
		for (int i = 0; i < ROWS && first + i < tr_count; i++) {
			const TorrentInfo *const t = &tr_list[first + i];
			// Its lines stand in the middle of the row.
			const int32_t y = TOP + LINE + i * ROW + 3;
			const bool lit = apps_lit((float)at, y, ROW);
			const uint32_t ink = lit ? k.pick_ink : k.ink, dim = lit ? k.pick_ink : k.dim;
			const bool complete = t->size && t->done == t->size;
			icon_draw(t->state == TORRENT_FAILED ? ICON_TRASH : complete ? ICON_CHECK : ICON_INSTALL, left + 18, y + 18, 40, 40,
				lit ? k.pick_ink : t->state == TORRENT_PAUSED ? k.dim : t->state == TORRENT_FAILED ? k.warn : k.accent);
			apps_fit(left + 76, y + 8, ink, t->name, width - 260);
			char status[220];
			tr_status_text(t, status, sizeof status);
			apps_fit(left + 76, y + 32, t->state == TORRENT_FAILED && !lit ? k.warn : dim, status, width - 260);
			const int32_t bar = width - 260;
			// The bar fills smoothly between the engine's reports.
			const float part = t->size ? (float)((double)t->done / (double)t->size) : 0.0f;
			float *const drawn = &anim.done[first + i];
			*drawn = *drawn < 0.0f ? part : *drawn + (part - *drawn) * 0.12f;
			rect(left + 76, y + 60, bar, 6, lit ? mix_color(k.pick, 0xFFFFFFFF, 0.28f) : mix_color(k.surface, k.ink, 0.18f));
			rect(left + 76, y + 60, (int32_t)((float)bar * *drawn), 6, lit ? 0xFFFFFFFF : accent_color);
			snprintf(line, sizeof line, "%d%%", t->size ? (int)(t->done * 100 / t->size) : 0);
			apps_right(left + width - 18, y + 14, ink, line);
			if (t->size) {
				apps_size(t->size, a, sizeof a);
				apps_right(left + width - 18, y + 42, dim, a);
			}
		}
		if (!tr_count) {
			// In the middle of the screen, on the background itself.
			static const char none[] = "No downloads yet. See the Add tab.";
			txt(((int32_t)screen_w - text_width(FONT_MEDIUM, none)) / 2, (int32_t)screen_h / 2 - 20, 2, COLOR_MUTED, none);
		}
	} else if (page == 1) {
		rect(left, TOP, width, 480, k.surface);
		rect(left, TOP, width, 4, accent_color);
		const int32_t tx = left + 36;
		txt(tx, TOP + 28, 2, k.ink, "From your phone or computer");
		if (!tr_set.phone) {
			txt(tx, TOP + 90, 1, k.dim, "The phone page is switched off in Settings.");
		} else {
			struct in_addr address;
			txt(tx, TOP + 84, 1, k.dim, "1. Connect it to the same network as the console.");
			txt(tx, TOP + 116, 1, k.dim, "2. Open this address in its browser:");
			if (tweb_running() && xsdk_net_address(&address) == 0) {
				const uint8_t *const p = (const uint8_t *)&address.s_addr;
				snprintf(line, sizeof line, "http://%u.%u.%u.%u:%d", p[0], p[1], p[2], p[3], TWEB_PORT);
				txt(tx + 24, TOP + 150, 2, k.accent, line);
				txt(tx, TOP + 206, 1, k.dim, "3. Type this PIN:");
				txt_font(tx + 24, TOP + 232, FONT_TITLE, k.ink, tr_pin);
				txt(tx, TOP + 312, 1, k.dim, "Then choose a .torrent file or paste a magnet link.");
				// The code opens the page with the PIN filled in.
				char link[80];
				snprintf(link, sizeof link, "http://%u.%u.%u.%u:%d/#%s", p[0], p[1], p[2], p[3], TWEB_PORT, tr_pin);
				const int32_t qx = left + width - 36 - (QR_SIDE + 8) * 7;
				qr_draw(link, qx, TOP + 40, 7);
				const char *const scan = "Or scan this with your phone";
				txt(qx + ((QR_SIDE + 8) * 7 - text_width(FONT_SMALL, scan)) / 2, TOP + 40 + (QR_SIDE + 8) * 7 + 10, 1, k.dim, scan);
			} else {
				txt(tx + 24, TOP + 150, 2, k.dim, "Starting... (is the network connected?)");
			}
		}
		rect(tx, TOP + 362, width - 72, 1, theme.row_line);
		const int32_t icon_w = draw_button_icon(ICON_A, tx, TOP + 402);
		txt(tx + icon_w + 10, TOP + 392, 1, k.ink, "Import a torrent from files");
	} else {
		draw_settings_page_for(TORRENT_PAGE, (uint32_t)sel);
	}
}

static void tr_draw(void)
{
	const int32_t left = MARGIN_X, width = (int32_t)screen_w - 2 * MARGIN_X;
	tr_pan = tr_pan + 1.0f / 26.0f > 1.0f ? 1.0f : tr_pan + 1.0f / 26.0f;
	if (tr_pan >= 1.0f)
		tr_from = tr_tab;
	const float eased = bezier_ease(tr_pan, 0.1f, 0.9f, 0.2f, 1.0f);
	draw_titles(tr_titles, 3, (uint32_t)tr_from, (uint32_t)tr_tab, eased);
	// The speeds, to the left of the clock.
	uint64_t down = 0, up = 0;
	for (int i = 0; i < tr_count; i++) {
		down += tr_list[i].down_rate;
		up += tr_list[i].up_rate;
	}
	char a[32], b[32], line[TORRENT_DIR + 64];
	apps_size(down, a, sizeof a);
	apps_size(up, b, sizeof b);
	snprintf(line, sizeof line, "Down %s/s    Up %s/s", a, b);
	apps_right(left + width - CLOCK_ROOM, 54, COLOR_TEXT, line);
	if (tr_pan < 1.0f && tr_from != tr_tab) {
		// The page leaving slides one way and fades, the one arriving slides in from the other.
		const float keep_alpha = g_alpha;
		const int32_t keep_dx = g_dx;
		const float leaving = 1.0f - eased * 1.5f, arriving = eased * 1.3f;
		g_alpha = keep_alpha * tr_left_from.alpha * (leaving < 0.0f ? 0.0f : leaving);
		g_dx = keep_dx + (int32_t)(tr_left_from.dx + (-(float)tr_dir * PAN_PIXELS - tr_left_from.dx) * eased);
		if (leaving > 0.0f)
			tr_draw_page(tr_from, 0);
		g_alpha = keep_alpha * (arriving > 1.0f ? 1.0f : arriving);
		g_dx = keep_dx + (int32_t)((float)tr_dir * PAN_PIXELS * (1.0f - eased));
		tr_draw_page(tr_tab, tr_sel);
		g_alpha = keep_alpha;
		g_dx = keep_dx;
	} else {
		tr_draw_page(tr_tab, tr_sel);
	}
	if (tr_tab == 0) {
		const AppsHint hints[] = { { HINT_BUMPERS, "Tabs" }, { ICON_A, "Details" }, { ICON_X, "Pause / resume" }, { ICON_Y, "Options" },
			{ ICON_B, "Exit" } };
		apps_hints(hints, 5);
	} else {
		const AppsHint hints[] = { { HINT_BUMPERS, "Tabs" }, { ICON_A, tr_tab == 1 ? "Find a file" : "Change" }, { ICON_B, "Exit" } };
		apps_hints(hints, 3);
	}
}

static void pick_draw(void)
{
	enum { TOP = 134, ROW = 48, INDENT = 34, TORRENT_FILE_NAME = 256 };
	const AppsColours k = apps_colours();
	const int32_t left = MARGIN_X, width = (int32_t)screen_w - 2 * MARGIN_X;
	if (pick.closing) {
		// The first half of the clock.
		const float gone = under_slide.value * 2.0f;
		anim.pick_e = gone >= 1.0f ? 0.0f : 1.0f - gone;
	} else
		anim.pick_e += (1.0f - anim.pick_e) * 0.25f;
	const float keep_alpha = g_alpha;
	const int32_t keep_dy = g_dy;
	g_alpha *= anim.pick_e;
	g_dy += (int32_t)((1.0f - anim.pick_e) * 50.0f);
	txt(left, 30, 2, COLOR_TEXT, "Choose files");
	apps_fit(left, 80, COLOR_MUTED, pick.name, width - 420);
	uint64_t bytes = 0;
	int ticked = 0;
	for (int i = 0; i < pick.count; i++)
		if (pick.ticked[i] == '1') {
			ticked++;
			bytes += pick.files[i].size;
		}
	char size[32], line[120];
	apps_size(bytes, size, sizeof size);
	snprintf(line, sizeof line, "%d of %d selected, %s", ticked, pick.count, size);
	apps_right(left + width - CLOCK_ROOM, 54, COLOR_TEXT, line);
	if (pick.search[0]) {
		snprintf(line, sizeof line, "Search: %.40s  (%d found)", pick.search, pick.view_count);
		apps_right(left + width, 82, COLOR_TEXT, line);
	} else if (pick.too_big) {
		snprintf(line, sizeof line, "%d over 4 GB can't go to the hard drive", pick.too_big);
		// On a band of its own: the background may be too pale for the warning's colour.
		const int32_t band = text_width(FONT_SMALL, line) + 24;
		rect(left + width - band, 80, band, 30, COLOR_WARN);
		apps_right(left + width - 12, 84, 0xFF1E1400, line);
	}
	rect(left, TOP - 12, width, 4, accent_color);
	rect(left, TOP - 8, width, PICK_ROWS * ROW + 16, k.surface);
	const int32_t at = TOP + (pick.sel - pick.first) * ROW;
	if (pick.view_count)
		rect(left, at, width, ROW - 2, sel_fill(SEL_PICK, k.pick));
	for (int row = 0; row < PICK_ROWS && pick.first + row < pick.view_count; row++) {
		const int n = pick.view[pick.first + row];
		const PickNode *const node = &pick.nodes[n];
		const int32_t y = TOP + row * ROW;
		const bool folder = node->file < 0;
		uint64_t item_bytes;
		int usable, marked;
		if (folder) {
			pick_folder(n, &item_bytes, &usable, &marked);
		} else {
			item_bytes = pick.files[node->file].size;
			usable = !pick_big(node->file);
			marked = pick.ticked[node->file] == '1';
		}
		const bool lit = apps_lit((float)at, y, ROW), big = !usable;
		const uint32_t ink = lit ? k.pick_ink : big ? k.dim : k.ink;
		// Each folder's contents stand further in than it does.
		const int32_t x = left + 14 + node->depth * INDENT;
		if (folder)
			icon_draw(pick.search[0] || node->open ? ICON_EXPANDED : ICON_CHEVRON, x, y + 13, 20, 20, lit ? k.pick_ink : k.dim);
		const int32_t box = x + 30;
		if (marked) {
			rect(box, y + 10, 26, 26, accent_color);
			if (marked == usable)
				icon_draw(ICON_TICK, box + 1, y + 11, 24, 24, 0xFFFFFFFF);
			else
				// Only some of the folder's files: a bar.
				rect(box + 6, y + 21, 14, 4, 0xFFFFFFFF);
		} else {
			apps_frame(box, y + 10, 26, 26, lit ? k.pick_ink : k.dim);
		}
		int32_t name_x = box + 40;
		if (folder) {
			icon_draw(ICON_FOLDER, name_x, y + 8, 30, 30, lit ? k.pick_ink : k.accent);
			name_x += 42;
		}
		char name[TORRENT_FILE_NAME];
		// A file by its name in full; on the drive it may be cut shorter.
		if (folder)
			snprintf(name, sizeof name, "%.*s", (int)node->len, pick.files[node->path_of].path + pick.skip + node->at);
		else
			snprintf(name, sizeof name, "%s", pick.files[node->file].name);
		const int32_t room = left + width - 190 - name_x;
		if (pick.first + row == pick.sel)
			txt_scrolling(name_x, y + 13, 1, ink, name, room);
		else
			apps_fit(name_x, y + 13, ink, name, room);
		if (big)
			apps_right(left + width - 130, y + 13, lit ? k.pick_ink : k.warn, "Too big");
		else if (!folder && torrent_split_file(pick.dir, pick.files[node->file].path, item_bytes, pick.split))
			apps_right(left + width - 130, y + 13, lit ? k.pick_ink : k.dim, "In pieces");
		apps_size(item_bytes, size, sizeof size);
		apps_right(left + width - 20, y + 13, lit ? k.pick_ink : k.dim, size);
	}
	if (!pick.view_count)
		txt(left + 24, TOP + 14, 1, k.dim, "No file's name has that in it. Press Y to search again.");
	g_alpha = keep_alpha;
	g_dy = keep_dy;
	const bool on_folder = pick.sel < pick.view_count && pick.nodes[pick.view[pick.sel]].file < 0;
	const AppsHint hints[] = { { ICON_A, on_folder ? "Select folder" : "Select" }, { ICON_BACK, "All / none" }, { ICON_Y, "Search" },
		{ ICON_X, pick.fresh ? "Download" : "Apply" }, { ICON_B, "Cancel" } };
	apps_hints(hints, 5);
}

// A download's files in their window, over the list of downloads: the torrent's own line first, then the tree, each row with
// its size and how much of it is had.
static void tfw_draw(void)
{
	enum { W = 980, ROW = 44, HEAD = 86, INDENT = 26, ROWS = PICK_ROWS };
	const TorrentInfo *const t = tfw_torrent();
	if (!t) {
		pick_close();
		return;
	}
	const AppsColours k = apps_colours();
	// What the thread has worked out of each file, a few times a second.
	static unsigned polled;
	if (polled++ % 20 == 0) {
		const int n = torrent_file_done(pick.hash, pick.done, pick.count);
		pick.done_known = n == pick.count;
	}
	if (pick.closing)
		anim.pick_e = 1.0f - under_slide.value;
	else
		anim.pick_e += (1.0f - anim.pick_e) * 0.35f;
	const float keep_alpha = g_alpha;
	const int32_t keep_dy = g_dy;
	g_alpha *= anim.pick_e;
	rect(0, 0, (int32_t)screen_w, (int32_t)screen_h, 0xC0000000);
	g_dy += (int32_t)((1.0f - anim.pick_e) * 30.0f);
	const int32_t h = FLYOUT_TITLE + HEAD + ROWS * ROW + 12;
	const int32_t x0 = ((int32_t)screen_w - W) / 2, y0 = ((int32_t)screen_h - h) / 2;
	rect(x0, y0, W, h, COLOR_ROW_BG);
	char title[NAME_BYTES + 8];
	fit_px(FONT_MEDIUM, pick.name, W - 48, title, sizeof title);
	draw_flyout_title(title, x0, y0, W);
	// The download as a whole: how it stands, and what it adds up to.
	char status[220], line[TORRENT_DIR + 120], had[32], all[32], sent[32];
	tr_status_text(t, status, sizeof status);
	apps_fit(x0 + 24, y0 + FLYOUT_TITLE + 8, k.ink, status, W - 48);
	apps_size(t->done, had, sizeof had);
	apps_size(t->size, all, sizeof all);
	apps_size(t->uploaded, sent, sizeof sent);
	snprintf(line, sizeof line, "%s of %s, %d%%   Sent %s   Saved to %.200s", had, all, t->size ? (int)(t->done * 100 / t->size) : 0, sent,
		t->dir);
	apps_fit(x0 + 24, y0 + FLYOUT_TITLE + 34, k.dim, line, W - 48);
	const int32_t head_y = y0 + FLYOUT_TITLE + HEAD - 26;
	char heading[96];
	const int marked_files = tfw_marked_count();
	snprintf(heading, sizeof heading, "Name%s%s%s", pick.only || marked_files ? "   (" : "", pick.only ? "only the files being downloaded" : "",
		marked_files ? (pick.only ? ", marked: " : "marked: ") : "");
	if (marked_files) {
		const size_t n = strlen(heading);
		snprintf(heading + n, sizeof heading - n, "%d)", marked_files);
	} else if (pick.only) {
		const size_t n = strlen(heading);
		snprintf(heading + n, sizeof heading - n, ")");
	}
	txt(x0 + 24, head_y, 1, k.dim, heading);
	apps_right(x0 + W - 24 - 168, head_y, k.dim, "Size");
	apps_right(x0 + W - 24, head_y, k.dim, "Downloaded");
	rect(x0, y0 + FLYOUT_TITLE + HEAD - 2, W, 1, theme.row_line);
	const int32_t top = y0 + FLYOUT_TITLE + HEAD;
	for (int row = 0; row < ROWS && pick.first + row < pick.view_count; row++) {
		const bool on = pick.first + row == pick.sel;
		const int n = pick.view[pick.first + row];
		const PickNode *const node = &pick.nodes[n];
		const int32_t y = top + row * ROW;
		const bool folder = node->file < 0;
		uint64_t size, done;
		int wanted, files;
		tfw_progress(n, &size, &done, &wanted, &files);
		const bool big = !folder && pick_big(node->file);
		const bool left_out = wanted == 0;
		const uint32_t ink = on ? 0xFFFFFFFF : left_out ? k.dim : k.ink;
		const uint32_t dim = on ? 0xFFFFFFFF : k.dim;
		const bool marked_row = tfw_row_marked(n);
		if (on)
			rect(x0, y, W, ROW - 1, sel_fill(SEL_FILE_WINDOW, k.pick));
		else if (marked_row)
			rect(x0, y, W, ROW - 1, mix_color(accent_color, k.surface, 0.6f));
		// A marked one has a bar at its side too, which the highlight doesn't hide.
		if (marked_row)
			rect(x0, y, 5, ROW - 1, accent_color);
		const int32_t x = x0 + 20 + node->depth * INDENT;
		if (folder)
			icon_draw(node->open ? ICON_EXPANDED : ICON_CHEVRON, x, y + 12, 20, 20, dim);
		icon_draw(folder ? ICON_FOLDER : ICON_ALBUMS, x + 26, y + 7, 30, 30, on ? 0xFFFFFFFF : folder && !left_out ? k.accent : ink);
		const int32_t name_x = x + 66;
		char name[256];
		tfw_name(node, name, sizeof name);
		const int32_t room = x0 + W - 24 - 168 - 90 - name_x;
		if (on)
			txt_scrolling(name_x, y + 12, 1, ink, name, room);
		else
			apps_fit(name_x, y + 12, ink, name, room);
		if (left_out) {
			apps_right(x0 + W - 24, y + 12, dim, big ? "Too big" : "Not downloading");
			continue;
		}
		char text[32];
		apps_size(size, text, sizeof text);
		apps_right(x0 + W - 24 - 168, y + 12, dim, text);
		// The bar: how much of what is wanted of it is had, and the share in figures.
		const int32_t bar = 96, bar_x = x0 + W - 24 - 56 - 96;
		const int percent = size ? (int)(done * 100 / size) : 100;
		rect(bar_x, y + 19, bar, 6, on ? mix_color(k.pick, 0xFFFFFFFF, 0.28f) : mix_color(k.surface, k.ink, 0.18f));
		rect(bar_x, y + 19, (int32_t)((uint64_t)bar * (size ? done : 1) / (size ? size : 1)), 6, on ? 0xFFFFFFFF : accent_color);
		snprintf(text, sizeof text, "%d%%", percent);
		apps_right(x0 + W - 24, y + 12, ink, text);
	}
	if (!pick.view_count)
		txt(x0 + 24, top + 14, 1, k.dim, "No files.");
	g_alpha = keep_alpha;
	g_dy = keep_dy;
	if (anim.pick_e > 0.5f) {
		const AppsHint hints[] = { { ICON_A, "Options" }, { ICON_X, "Mark" },
			{ ICON_BACK, pick.only ? "Show all files" : "Only checked files" }, { ICON_B, "Back" } };
		{
			Hint under[4];
			for (int i = 0; i < 4; i++)
				under[i] = (Hint){ hints[i].icon, false, hints[i].label };
			hints_show_under(under, 4, x0, y0 + h);
		}
	}
}

static int apps_option_icon(int what)
{
	static const struct {
		int what, icon;
	} icons[] = { { DO_COPY, ICON_COPY }, { DO_CUT, ICON_CUT }, { DO_PASTE, ICON_PASTE }, { DO_NEW_TAB, ICON_NEWTAB },
		{ DO_RENAME, ICON_RENAME }, { DO_NEW_FOLDER, ICON_NEWFOLDER }, { DO_INSTALL, ICON_INSTALL }, { DO_EXTRACT, ICON_EXTRACT },
		{ DO_SAVE_HERE, ICON_SAVETO }, { DO_DELETE, ICON_TRASH }, { DO_PROPERTIES, ICON_INFO }, { DO_CLOSE_TAB, ICON_CLOSETAB },
		{ DO_PAUSE, ICON_PAUSE }, { DO_RESUME, ICON_PLAY }, { DO_REMOVE, ICON_REMOVE }, { DO_REMOVE_FILES, ICON_TRASH },
		{ DO_SHOW_FOLDER, ICON_FOLDER }, { DO_CHOOSE_FILES, ICON_CHECKLIST }, { DO_FILES_DELETE, ICON_TRASH },
		{ DO_FILES_DESELECT, ICON_REMOVE }, { DO_FILES_SELECT, ICON_CHECK }, { DO_RECHECK, ICON_TICK }, { DO_ADD_TILE, ICON_GRID } };
	for (size_t i = 0; i < sizeof icons / sizeof icons[0]; i++)
		if (icons[i].what == what)
			return icons[i].icon;
	return ICON_ALBUMS;
}

// The rows of a menu, as the dashboard's flyout takes them.
static int pop_items(const Popup *p, FlyItem *out)
{
	if (p->kind == POP_MENU) {
		for (int i = 0; i < p->count; i++)
			fly_set(&out[i], apps_option_name(p->options[i]), "", "", 0, apps_option_icon(p->options[i]));
	} else if (p->kind == POP_ASK) {
		static const char *const yes[] = { "Delete", "Start it", "Remove, keep the files", "Remove and delete the files", "Turn it on",
		"Deselect and delete" };
		fly_set(&out[0], yes[p->what], "", "", 0,
			p->what == ASK_RUN ? ICON_PLAY : p->what == ASK_REMOVE ? ICON_REMOVE : p->what == ASK_SPLIT ? ICON_CHECK : ICON_TRASH);
		fly_set(&out[1], "Cancel", "", "", 0, ICON_HOME);
	} else if (p->kind == POP_CHOICE) {
		for (int i = 0; i < p->count; i++) {
			char number[8] = "";
			if (p->what == 2)
				snprintf(number, sizeof number, "%d", tr_active_values[i]);
			const char *const name = p->what == 0 ? tr_down_names[i] : p->what == 1 ? tr_up_names[i] : p->what == 2 ? number :
				tr_ratio_names[i];
			fly_set(&out[i], name, i == *choice_value(p->what) ? "Current" : "", "", 0, -1);
		}
	} else {
		for (int i = 0; i < p->count && i < place_count; i++) {
			const int kind = places[i].kind;
			fly_set(&out[i], places[i].label, places[i].value, "", 0, kind == PLACE_HERE ? ICON_CHECK : kind == PLACE_DRIVE ? ICON_ALBUMS :
				kind == PLACE_TORRENT ? ICON_MAGNET : kind == PLACE_NOTHING ? -1 : ICON_FOLDER);
			out[i].full = places[i].label;
		}
		return p->count < place_count ? p->count : place_count;
	}
	return p->count;
}

static void pop_draw(void)
{
	if (pop.kind != POP_NONE)
		pop_last = pop;
	anim.pop_e += ((pop.kind != POP_NONE ? 1.0f : 0.0f) - anim.pop_e) * 0.35f;
	if (anim.pop_e < 0.03f) {
		anim.pop_e = 0.0f;
		return;
	}
	const Popup *const p = &pop_last;
	const float keep_alpha = g_alpha;
	const int32_t keep_dy = g_dy;
	g_alpha *= anim.pop_e;
	rect(0, 0, (int32_t)screen_w, (int32_t)screen_h, 0xC0000000);
	g_dy += (int32_t)((1.0f - anim.pop_e) * 30.0f);
	if (p->kind == POP_MENU || p->kind == POP_ASK || p->kind == POP_CHOICE || p->kind == POP_SAVE || p->kind == POP_FOLDER ||
		p->kind == POP_FILE) {
		// The dashboard's own flyout menu.
		static FlyItem items[FLY_MAX];
		const int count = pop_items(p, items);
		const int shown = count < FLYOUT_VISIBLE ? count : FLYOUT_VISIBLE;
		if (p->sel < pop_first)
			pop_first = p->sel;
		if (p->sel >= pop_first + FLYOUT_VISIBLE)
			pop_first = p->sel - FLYOUT_VISIBLE + 1;
		if (pop_first > count - shown)
			pop_first = count - shown;
		// A question that warns of something says what above its two rows.
		const int32_t warning = p->kind == POP_ASK && (p->what == ASK_SPLIT || p->what == ASK_FILES_DELETE) ? p->line_count * 30 + 28 : 0;
		const int32_t w = p->kind == POP_FOLDER || p->kind == POP_FILE || warning ? 576 : 468;
		const int32_t h = FLYOUT_TITLE + warning + shown * FLYOUT_ROW;
		const int32_t x = ((int32_t)screen_w - w) / 2, y = ((int32_t)screen_h - h) / 2;
		rect(x, y, w, h, COLOR_ROW_BG);
		char title[NAME_BYTES + 8];
		fit_px(FONT_MEDIUM, p->title, w - 48, title, sizeof title);
		draw_flyout_title(title, x, y, w);
		for (int i = 0; warning && i < p->line_count; i++)
			apps_fit(x + 24, y + FLYOUT_TITLE + 14 + i * 30, theme.row_text, p->lines[i], w - 48);
		if (warning)
			rect(x, y + FLYOUT_TITLE + warning - 1, w, 1, theme.row_line);
		draw_flyout_rows(items, pop_first, shown, p->sel, x, y + FLYOUT_TITLE + warning, w, keep_alpha * anim.pop_e);
		if (anim.pop_e > 0.5f) {
			static const Hint choose[] = { { ICON_A, false, "Select" }, { ICON_B, false, "Back" } };
			hints_show_under(choose, 2, x, y + h);
		}
		g_alpha = keep_alpha;
		g_dy = keep_dy;
		return;
	}
	// What only says something: the same title bar over it.
	const int32_t w = p->kind == POP_TEXT ? 1060 : 640;
	int32_t h = FLYOUT_TITLE + 24;
	if (p->kind == POP_TEXT)
		h = 640;
	else if (p->kind == POP_PROGRESS)
		h = 230;
	else
		h += p->line_count * 34 + 56;
	const int32_t x = ((int32_t)screen_w - w) / 2, y = ((int32_t)screen_h - h) / 2;
	rect(x, y, w, h, COLOR_ROW_BG);
	char shown[NAME_BYTES + 8];
	fit_px(FONT_MEDIUM, p->title, w - 48, shown, sizeof shown);
	draw_flyout_title(shown, x, y, w);
	int32_t at = y + FLYOUT_TITLE + 18;
	if (p->kind == POP_TEXT) {
		for (int i = 0; i < 16 && fm_text && fm_text_first + i < fm_text_lines; i++)
			txt(x + 24, at + i * 30, 1, theme.row_text, fm_text + (size_t)(fm_text_first + i) * 93);
	} else if (p->kind == POP_PROGRESS) {
		FileOpStatus s;
		fileop_status(&s);
		apps_fit(x + 24, at, theme.row_text, s.name, w - 48);
		rect(x + 24, at + 40, w - 48, 14, theme.row_line);
		if (s.total) {
			const float part = (float)((double)(s.done > s.total ? s.total : s.done) / (double)s.total);
			rect(x + 24, at + 40, (int32_t)glide(&anim.progress, part * (float)(w - 48)), 14, accent_color);
			char done[32], total[32], text[96];
			apps_size(s.done, done, sizeof done);
			apps_size(s.total, total, sizeof total);
			snprintf(text, sizeof text, "%s of %s", done, total);
			txt(x + 24, at + 66, 1, theme.row_text, text);
		}
	} else {
		for (int i = 0; i < p->line_count; i++, at += 34)
			apps_fit(x + 24, at, theme.row_text, p->lines[i], w - 48);
	}
	static const Hint close_it[] = { { ICON_B, false, "Back" } };
	static const Hint cancel_it[] = { { ICON_B, false, "Cancel" } };
	if (anim.pop_e > 0.5f)
		hints_show_under(p->kind == POP_PROGRESS ? cancel_it : close_it, 1, x, y + h);
	g_alpha = keep_alpha;
	g_dy = keep_dy;
}

// The screen in the dashboard's page's place: it comes up from below as the page goes up and out, the clock and the
// footer's icons staying where they are.
// The screen a list of files is over (the file explorer, the media list or the downloads), coming up while under_slide is.
static void apps_under_draw(void)
{
	const float keep_alpha = g_alpha;
	const int32_t keep_dy = g_dy;
	// The second half of the clock: the list of files has gone by then, so the two never show at once.
	float u = under_slide.value * 2.0f - 1.0f;
	u = u < 0.0f ? 0.0f : u;
	if (u <= 0.0f && under_slide.value < 1.0f) {
		g_alpha = keep_alpha;
		return;
	}
	if (u < 1.0f) {
		const float shown = u * 1.3f - 0.15f;
		g_alpha *= shown < 0.0f ? 0.0f : shown > 1.0f ? 1.0f : shown;
		// From above: the list of files goes out downwards, and the screen under it comes down into its place.
		g_dy -= (int32_t)((1.0f - u) * (float)APPS_SHIFT);
	}
	if (app_shown == APP_FILES)
		fm_draw();
	else if (app_shown == APP_MEDIA)
		media_draw();
	else
		tr_draw();
	g_alpha = keep_alpha;
	g_dy = keep_dy;
}

static void apps_draw(void)
{
	if (app_e <= 0.0f)
		return;
	const float keep_alpha = g_alpha;
	const int32_t keep_dx = g_dx, keep_dy = g_dy;
	// Faint while it is still low, over the footer.
	const float shown = app_e * 1.3f - 0.15f;
	g_alpha = shown < 0.0f ? 0.0f : shown > 1.0f ? 1.0f : shown;
	g_dx = 0;
	g_dy = (int32_t)((1.0f - app_e) * (float)APPS_SHIFT);
	// Faded out: the lists go, and the screen under shows from this frame on.
	if (pick.open && pick_closed())
		pick_close();
	if (pick.open && pick.window) {
		// The downloads stay under the window of its files.
		tr_draw();
		tfw_draw();
	} else if (pick.open) {
		if (pick.closing)
			apps_under_draw();
		pick_draw();
	} else {
		apps_under_draw();
	}
	g_dy = 0;
	g_alpha = 1.0f;
	pop_draw();
	g_alpha = keep_alpha;
	g_dx = keep_dx;
	g_dy = keep_dy;
}
