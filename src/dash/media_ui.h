// The Videos screen: the videos found on the drives, to be played, and the settings that go with them. Part of main.c, which includes
// it once after the video screen's (video_ui.h): a video chosen here is played by that screen, with the files beside it in the same
// folder.
//
// LB and RB change tab, A plays, X goes to the file explorer, Y opens a file's options, B leaves.

enum { MEDIA_TAB_CONTINUE, MEDIA_TAB_VIDEOS, MEDIA_TAB_SETTINGS, MEDIA_TABS };
enum {
	// The most files kept, the most folders they are in, and how deep the search goes.
	MEDIA_MAX = 3000,
	MEDIA_FOLDERS_MAX = 1200,
	MEDIA_DEPTH = 8,
	MEDIA_SCAN_MS = 90000,
	MEDIA_TOP = 116,
	MEDIA_ROW = 84,
	MEDIA_ROWS = 6,
	MEDIA_RESUME_MAX = 200,
};

static const char *const media_titles[MEDIA_TABS] = { "continue", "videos", "settings" };

typedef struct {
	uint16_t folder;
	uint64_t size;
	char name[FSX_NAME];
} MediaItem;

typedef struct {
	MediaItem *videos;
	int video_count;
	char (*folders)[FSX_PATH];
	int folder_count;
} MediaLibrary;

// What the screen shows, and what the search in the background is making: it is handed over once it is done.
static MediaLibrary media_lib, media_found;
static volatile int media_scan_state;
static int64_t media_scan_deadline;
static bool media_scanned;
enum { SCAN_NONE, SCAN_RUNNING, SCAN_DONE };

// ---- the files on the drives

// Folders that hold the console's own things, or the dashboard's.
static bool media_skip_folder(const char *name, int depth)
{
	static const char *const never[] = { "Metrodash", "PeerPressure", "$SystemUpdate", "System Volume Information", "Cache",
		"Compatibility", "Recycle Bin" };
	for (size_t i = 0; i < sizeof never / sizeof never[0]; i++)
		if (!strcasecmp(name, never[i]))
			return true;
	return depth <= 1 && !strcasecmp(name, "Content");
}

static int media_add_folder(const char *path)
{
	if (media_found.folder_count >= MEDIA_FOLDERS_MAX)
		return -1;
	snprintf(media_found.folders[media_found.folder_count], FSX_PATH, "%s", path);
	return media_found.folder_count++;
}

static void media_walk(const char *dir, int depth)
{
	// The search waits while a video plays, and the time it is given goes on afterwards.
	while (*(volatile bool *)&vid_on) {
		const struct timespec nap = { 0, 200000000 };
		nanosleep(&nap, NULL);
		media_scan_deadline += 200;
	}
	if (depth > MEDIA_DEPTH || apps_now_ms() > media_scan_deadline)
		return;
	FsxDir *const d = fsx_dir_open(dir);
	if (!d)
		return;
	char (*subs)[FSX_NAME] = NULL;
	int sub_count = 0, sub_room = 0;
	int folder_at = -1;
	char name[FSX_NAME];
	while (fsx_dir_next(d, name)) {
		if (name[0] == '.' || name[0] == '$')
			continue;
		char full[FSX_PATH];
		FsxInfo info = { false, 0 };
		if (!fsx_join(full, sizeof full, dir, name) || !fsx_stat(full, &info))
			continue;
		if (info.folder) {
			if (media_skip_folder(name, depth))
				continue;
			if (sub_count == sub_room) {
				char (*bigger)[FSX_NAME] = realloc(subs, (size_t)(sub_room ? sub_room * 2 : 16) * sizeof *subs);
				if (!bigger)
					continue;
				subs = bigger;
				sub_room = sub_room ? sub_room * 2 : 16;
			}
			snprintf(subs[sub_count++], FSX_NAME, "%s", name);
			continue;
		}
		if (!vid_is_video(name) || media_found.video_count >= MEDIA_MAX)
			continue;
		if (folder_at < 0 && (folder_at = media_add_folder(dir)) < 0)
			break;
		MediaItem *const item = &media_found.videos[media_found.video_count++];
		item->folder = (uint16_t)folder_at;
		item->size = info.size;
		snprintf(item->name, sizeof item->name, "%s", name);
	}
	fsx_dir_close(d);
	for (int i = 0; i < sub_count; i++) {
		char full[FSX_PATH];
		if (fsx_join(full, sizeof full, dir, subs[i]))
			media_walk(full, depth + 1);
	}
	free(subs);
}

static int media_compare(const void *a, const void *b)
{
	const MediaItem *const x = a, *const y = b;
	const int by_folder = strcasecmp(media_found.folders[x->folder], media_found.folders[y->folder]);
	return by_folder ? by_folder : strcasecmp(x->name, y->name);
}

static char media_roots[4][8];
static int media_root_count;

static void *media_scan_main(void *argument)
{
	(void)argument;
	media_scan_deadline = apps_now_ms() + MEDIA_SCAN_MS;
	for (int i = 0; i < media_root_count; i++)
		media_walk(media_roots[i], 0);
	qsort(media_found.videos, (size_t)media_found.video_count, sizeof *media_found.videos, media_compare);
	__atomic_store_n(&media_scan_state, SCAN_DONE, __ATOMIC_RELEASE);
	return NULL;
}

static void media_library_free(MediaLibrary *lib)
{
	free(lib->videos);
	free(lib->folders);
	*lib = (MediaLibrary){ 0 };
}

// Starts looking through the drives, if it isn't already.
static void media_scan_start(void)
{
	if (media_scan_state != SCAN_NONE)
		return;
	media_library_free(&media_found);
	media_found.videos = calloc(MEDIA_MAX, sizeof *media_found.videos);
	media_found.folders = calloc(MEDIA_FOLDERS_MAX, sizeof *media_found.folders);
	if (!media_found.videos || !media_found.folders) {
		media_library_free(&media_found);
		return;
	}
	media_root_count = 0;
	for (int i = 0; i < 4; i++)
		if (fm_drive_there[i])
			snprintf(media_roots[media_root_count++], sizeof media_roots[0], "%s/", fm_drive_ids[i]);
	media_scan_state = SCAN_RUNNING;
	pthread_t thread;
	if (pthread_create(&thread, NULL, media_scan_main, NULL) == 0) {
		(void)pthread_detach(thread);
	} else {
		media_scan_state = SCAN_NONE;
		media_library_free(&media_found);
	}
}

// The videos of one folder, for the playlist: their names, in the order of the list.
static int media_folder_videos(const char *folder, char (*out)[FSX_NAME], int max)
{
	int count = 0;
	for (int i = 0; i < media_lib.video_count && count < max; i++)
		if (!strcmp(media_lib.folders[media_lib.videos[i].folder], folder))
			snprintf(out[count++], FSX_NAME, "%s", media_lib.videos[i].name);
	return count;
}

// ---- where a video was stopped

typedef struct {
	uint32_t key, seconds, stamp;
} MediaResume;

static MediaResume media_resumes[MEDIA_RESUME_MAX];
static int media_resume_count;
static uint32_t media_resume_stamp;
static bool media_resume_loaded;
// Set when what was left part way, or the files, changed: the list of what to continue is made again.
static bool media_cont_dirty = true;
// A place was just kept: that file is now the first to continue, and the selection goes to it.
static bool media_cont_played;
// Opened before the first search had finished, with places kept: "continue" is gone to once its list can be made.
static bool media_wants_continue;

static uint32_t media_key(const char *folder, const char *name)
{
	uint32_t sum = 2166136261u;
	for (const char *p = folder; *p; p++)
		sum = (sum ^ (uint8_t)((*p >= 'A' && *p <= 'Z') ? *p + 32 : *p)) * 16777619u;
	sum = (sum ^ '/') * 16777619u;
	for (const char *p = name; *p; p++)
		sum = (sum ^ (uint8_t)((*p >= 'A' && *p <= 'Z') ? *p + 32 : *p)) * 16777619u;
	return sum;
}

static void media_resume_load(void)
{
	if (media_resume_loaded)
		return;
	media_resume_loaded = true;
	FILE *const f = fopen("game:/resume.dat", "rb");
	if (!f)
		return;
	uint32_t head[2];
	if (fread(head, sizeof head[0], 2, f) == 2 && head[0] == 0x314D5352u && head[1] <= MEDIA_RESUME_MAX) {
		media_resume_count = (int)fread(media_resumes, sizeof media_resumes[0], head[1], f);
		for (int i = 0; i < media_resume_count; i++)
			if (media_resumes[i].stamp > media_resume_stamp)
				media_resume_stamp = media_resumes[i].stamp;
	}
	fclose(f);
}

static void media_resume_save(void)
{
	FILE *const f = fopen("game:/resume.dat", "wb");
	if (!f)
		return;
	const uint32_t head[2] = { 0x314D5352u, (uint32_t)media_resume_count };
	fwrite(head, sizeof head[0], 2, f);
	fwrite(media_resumes, sizeof media_resumes[0], (size_t)media_resume_count, f);
	fclose(f);
}

static int media_resume_find(uint32_t key)
{
	for (int i = 0; i < media_resume_count; i++)
		if (media_resumes[i].key == key)
			return i;
	return -1;
}

// Where to start the file again from, in seconds; 0 for the beginning.
static double media_resume_at(const char *folder, const char *name)
{
	media_resume_load();
	const int at = media_resume_find(media_key(folder, name));
	return at >= 0 ? (double)media_resumes[at].seconds : 0.0;
}

// Keeps where a file was left, unless it was left at its start or its end, which are as good as the beginning.
static void media_resume_note(const char *folder, const char *name, double position, double duration)
{
	media_resume_load();
	const uint32_t key = media_key(folder, name);
	int at = media_resume_find(key);
	if (duration <= 0 || position < 10.0 || position > duration - 20.0) {
		if (at < 0)
			return;
		media_resumes[at] = media_resumes[--media_resume_count];
	} else {
		if (at < 0) {
			if (media_resume_count < MEDIA_RESUME_MAX) {
				at = media_resume_count++;
			} else {
				at = 0;
				for (int i = 1; i < media_resume_count; i++)
					if (media_resumes[i].stamp < media_resumes[at].stamp)
						at = i;
			}
		}
		media_resumes[at] = (MediaResume){ key, (uint32_t)position, ++media_resume_stamp };
		media_cont_played = true;
	}
	media_resume_save();
	media_cont_dirty = true;
}

// ---- the screen

enum { MM_NONE, MM_ITEM, MM_RESUME };
enum { MS_RESUME, MS_PICTURE, MS_SUBTITLES, MS_NEXT, MS_NOTES, MS_ROWS };

static int media_tab, media_from, media_dir;
static float media_pan = 1.0f;
static PanStart media_start = { 0.0f, 1.0f };
// The chosen row and the first one shown, of the continue list (0), of the videos in a folder (1) and of the folders (2).
static int media_sel[3], media_first[3], media_setting_sel;
// The videos tab shows the folders first, then the videos of one: which folder is open (its place in the folders' list), or -1.
// The folders in order, where each one's videos start in the list and how many there are.
static int media_in = -1;
static int media_ord[MEDIA_FOLDERS_MAX], media_fstart[MEDIA_FOLDERS_MAX], media_fn[MEDIA_FOLDERS_MAX], media_folders;
// The videos left part way, as places in the library, the latest first.
static int media_cont[MEDIA_RESUME_MAX], media_cont_count;
static int media_menu, media_menu_sel;
static float media_menu_e;

static const MediaItem *media_video(int i)
{
	return i >= 0 && i < media_lib.video_count ? &media_lib.videos[i] : NULL;
}

static const char *media_folder_of(const MediaItem *item)
{
	return media_lib.folders[item->folder];
}

// The list a tab shows: how many it has, and its i'th.
static bool media_folder_list(int tab)
{
	return tab == MEDIA_TAB_VIDEOS && media_in < 0;
}

// Which of the three lists' places a tab is using.
static int media_k(int tab)
{
	return tab == MEDIA_TAB_CONTINUE ? 0 : media_in >= 0 ? 1 : 2;
}

// What a tab lists: the folders, or videos.
static int media_list_count(int tab)
{
	if (tab == MEDIA_TAB_CONTINUE)
		return media_cont_count;
	return media_in >= 0 ? media_fn[media_in] : media_folders;
}

static const MediaItem *media_list_item(int tab, int i)
{
	if (i < 0 || i >= media_list_count(tab) || media_folder_list(tab))
		return NULL;
	return media_video(tab == MEDIA_TAB_CONTINUE ? media_cont[i] : media_fstart[media_in] + i);
}

// The video chosen, or NULL for a folder or when there is none.
static const MediaItem *media_cur(void)
{
	return media_tab == MEDIA_TAB_SETTINGS ? NULL : media_list_item(media_tab, media_sel[media_k(media_tab)]);
}

// Makes the list of what to continue: the files with a place kept, the one stopped at last first.
static void media_continue_build(void)
{
	media_cont_dirty = false;
	media_resume_load();
	media_cont_count = 0;
	uint32_t stamps[MEDIA_RESUME_MAX];
	for (int v = 0; v < media_lib.video_count; v++) {
		const MediaItem *const item = &media_lib.videos[v];
		const uint32_t key = media_key(media_folder_of(item), item->name);
		const int at = media_resume_find(key);
		if (at < 0 || media_cont_count >= MEDIA_RESUME_MAX)
			continue;
		int place = media_cont_count++;
		// Insertion by stamp, the greatest first.
		while (place > 0 && stamps[place - 1] < media_resumes[at].stamp) {
			stamps[place] = stamps[place - 1];
			media_cont[place] = media_cont[place - 1];
			place--;
		}
		stamps[place] = media_resumes[at].stamp;
		media_cont[place] = v;
	}
	if (media_cont_played)
		media_sel[0] = 0;
	media_cont_played = false;
	if (media_sel[0] >= media_cont_count)
		media_sel[0] = media_cont_count ? media_cont_count - 1 : 0;
	media_first[0] = media_sel[0] < MEDIA_ROWS ? 0 : media_sel[0] - MEDIA_ROWS + 1;
}

static void media_open(void)
{
	vid_settings_load();
	media_resume_load();
	if (media_cont_dirty)
		media_continue_build();
	media_tab = media_from = media_cont_count ? MEDIA_TAB_CONTINUE : MEDIA_TAB_VIDEOS;
	media_wants_continue = !media_scanned && media_resume_count > 0;
	media_pan = 1.0f;
	media_menu = MM_NONE;
	// The files of an earlier search are shown while the new one goes on.
	if (media_scan_state == SCAN_NONE)
		media_scan_start();
}

static void media_leave(void)
{
	media_menu = MM_NONE;
}

// Once a frame, whether the screen is open or not: the finished search is put on the screen.
static void media_tick(void)
{
	if (media_cont_dirty && media_scanned)
		media_continue_build();
	if (__atomic_load_n(&media_scan_state, __ATOMIC_ACQUIRE) != SCAN_DONE)
		return;
	media_library_free(&media_lib);
	media_lib = media_found;
	media_found = (MediaLibrary){ 0 };
	media_scan_state = SCAN_NONE;
	media_scanned = true;
	// The folders: the videos are in order of their folder's name, so each folder's are together.
	media_folders = 0;
	for (int v = 0; v < media_lib.video_count; v++) {
		const int f = media_lib.videos[v].folder;
		if (!media_folders || media_ord[media_folders - 1] != f) {
			media_ord[media_folders] = f;
			media_fstart[media_folders] = v;
			media_fn[media_folders] = 0;
			media_folders++;
		}
		media_fn[media_folders - 1]++;
	}
	media_in = -1;
	for (int k = 1; k < 3; k++)
		media_sel[k] = media_first[k] = 0;
	media_continue_build();
	// Not if something has been done in the meantime.
	if (media_wants_continue && media_cont_count && media_tab == MEDIA_TAB_VIDEOS && media_sel[1] == 0) {
		media_tab = media_from = MEDIA_TAB_CONTINUE;
		media_pan = 1.0f;
	}
	media_wants_continue = false;
}

// ---- the pad

static void media_show_in_explorer(const MediaItem *item)
{
	if (!item)
		return;
	apps_leave();
	apps_open(APP_FILES);
	FmTab *const t = &fm_tabs[fm_tab];
	snprintf(t->path, sizeof t->path, "%s", media_folder_of(item));
	snprintf(t->chosen, sizeof t->chosen, "%s", item->name);
	t->sel = t->first = 0;
	fm_load();
}

static void media_play(const MediaItem *item, double start)
{
	if (!item)
		return;
	vid_open_at(media_folder_of(item), item->name, start, true);
}

static void media_choose_video(void)
{
	const MediaItem *const item = media_cur();
	if (!item)
		return;
	const double resume = vid_resume_on ? media_resume_at(media_folder_of(item), item->name) : 0.0;
	if (resume > 0) {
		media_menu = MM_RESUME;
		media_menu_sel = 0;
		sfx_play(SFX_OPEN);
	} else {
		media_play(item, 0.0);
	}
}

static void media_keep_in_view(int k)
{
	if (media_sel[k] < media_first[k])
		media_first[k] = media_sel[k];
	if (media_sel[k] >= media_first[k] + MEDIA_ROWS)
		media_first[k] = media_sel[k] - MEDIA_ROWS + 1;
}

static const char *const media_picture_names[VIDEO_SIZES] = { "Fit", "Fill", "Stretch", "Original" };

static void media_setting_value(int row, char *out, size_t out_bytes)
{
	switch (row) {
	case MS_RESUME: snprintf(out, out_bytes, "%s", vid_resume_on ? "On" : "Off"); break;
	case MS_PICTURE: snprintf(out, out_bytes, "%s", media_picture_names[vid_picture_size]); break;
	case MS_SUBTITLES: snprintf(out, out_bytes, "%s", vid_sub_size_names[vid_sub_size]); break;
	case MS_NEXT: snprintf(out, out_bytes, "%s", vid_auto_next ? "On" : "Off"); break;
	default: snprintf(out, out_bytes, "%s", vid_notes_on ? "On" : "Off"); break;
	}
}

static void media_setting_step(int row, int step)
{
	switch (row) {
	case MS_RESUME: vid_resume_on = !vid_resume_on; break;
	case MS_PICTURE: vid_picture_size = (vid_picture_size + step + VIDEO_SIZES) % VIDEO_SIZES; break;
	case MS_SUBTITLES: vid_sub_size = (vid_sub_size + step + 3) % 3; break;
	case MS_NEXT: vid_auto_next = !vid_auto_next; break;
	default: vid_notes_on = !vid_notes_on; break;
	}
	vid_settings_save();
}

static int media_menu_count(void)
{
	return media_menu == MM_RESUME ? 2 : media_tab == MEDIA_TAB_CONTINUE ? 4 : 3;
}

static void media_menu_pick(void)
{
	const MediaItem *const item = media_cur();
	const int menu = media_menu;
	media_menu = MM_NONE;
	if (!item)
		return;
	if (menu == MM_RESUME)
		media_play(item, media_menu_sel == 0 ? media_resume_at(media_folder_of(item), item->name) : 0.0);
	else if (media_menu_sel == 0)
		media_play(item, vid_resume_on ? media_resume_at(media_folder_of(item), item->name) : 0.0);
	else if (media_menu_sel == 1)
		media_play(item, 0.0);
	else if (media_menu_sel == 2)
		media_show_in_explorer(item);
	else
		media_resume_note(media_folder_of(item), item->name, 0.0, 0.0);
}

static int media_input(const INPUT_GAMEPAD *pad, bool up, bool down, bool left, bool right)
{
	const uint32_t now = pad->buttons;
	const uint32_t pressed = now & ~apps_buttons_before;
	const bool first = apps_buttons_before == 0xFFFFFFFF;
	apps_buttons_before = now;
	if (first)
		return APPS_STAY;
	const bool a = pressed & INPUT_GAMEPAD_A, b = pressed & INPUT_GAMEPAD_B, x = pressed & INPUT_GAMEPAD_X, y = pressed & INPUT_GAMEPAD_Y;
	const bool lb = pressed & INPUT_GAMEPAD_LEFT_SHOULDER, rb = pressed & INPUT_GAMEPAD_RIGHT_SHOULDER;
	if (pop.kind != POP_NONE) {
		if (a || b)
			pop.kind = POP_NONE;
		return APPS_STAY;
	}
	if (media_menu != MM_NONE) {
		const int count = media_menu_count();
		if (b || y) {
			media_menu = MM_NONE;
			sfx_play(SFX_BACK);
		} else if (up && media_menu_sel > 0) {
			media_menu_sel--;
			sfx_play(SFX_LIST);
		} else if (down && media_menu_sel + 1 < count) {
			media_menu_sel++;
			sfx_play(SFX_LIST);
		} else if (a) {
			sfx_play(SFX_SELECT);
			media_menu_pick();
		}
		return APPS_STAY;
	}
	if (b && media_tab == MEDIA_TAB_VIDEOS && media_in >= 0) {
		media_in = -1;
		sfx_play(SFX_BACK);
		return APPS_STAY;
	}
	if (b) {
		sfx_play(SFX_BACK);
		apps_leave();
		return APPS_STAY;
	}
	if ((lb && media_tab > 0) || (rb && media_tab + 1 < MEDIA_TABS)) {
		media_start = pan_cut(media_pan, media_dir, media_from != media_tab);
		media_from = media_tab;
		media_dir = lb ? -1 : 1;
		media_tab += media_dir;
		media_pan = 0.0f;
		sfx_play(SFX_TAB);
		return APPS_STAY;
	}
	if (media_tab == MEDIA_TAB_SETTINGS) {
		if (up && media_setting_sel > 0)
			media_setting_sel--, sfx_play(SFX_LIST);
		if (down && media_setting_sel + 1 < MS_ROWS)
			media_setting_sel++, sfx_play(SFX_LIST);
		if (a || right)
			media_setting_step(media_setting_sel, 1), sfx_play(SFX_SELECT);
		else if (left)
			media_setting_step(media_setting_sel, -1), sfx_play(SFX_SELECT);
		return APPS_STAY;
	}
	const int k = media_k(media_tab);
	const int count = media_list_count(media_tab);
	const int before = media_sel[k];
	if (up && media_sel[k] > 0)
		media_sel[k]--;
	if (down && media_sel[k] + 1 < count)
		media_sel[k]++;
	if (media_sel[k] != before) {
		sfx_play(SFX_LIST);
		media_keep_in_view(k);
	}
	if (x) {
		sfx_play(SFX_OPEN);
			const MediaItem *const item = media_cur();
		if (item) {
			media_show_in_explorer(item);
		} else if (media_folder_list(media_tab) && count) {
			apps_leave();
			apps_open(APP_FILES);
			FmTab *const t = &fm_tabs[fm_tab];
			snprintf(t->path, sizeof t->path, "%s", media_lib.folders[media_ord[media_sel[2]]]);
			t->chosen[0] = 0;
			t->sel = t->first = 0;
			fm_load();
		} else {
			apps_leave();
			apps_open(APP_FILES);
		}
		return APPS_STAY;
	}
	if (count && media_folder_list(media_tab)) {
		// A folder opens, at its first video.
		if (a) {
			media_in = media_sel[2];
			media_sel[1] = media_first[1] = 0;
			sfx_play(SFX_SELECT);
		}
	} else if (count && y) {
		media_menu = MM_ITEM;
		media_menu_sel = 0;
		sfx_play(SFX_OPEN);
	} else if (count && a) {
		sfx_play(SFX_SELECT);
		media_choose_video();
	}
	return APPS_STAY;
}

// ---- drawing

static void media_name_of(const char *file, char *out, size_t out_bytes)
{
	snprintf(out, out_bytes, "%s", file);
	char *const dot = strrchr(out, '.');
	if (dot && strlen(dot) <= 6)
		*dot = 0;
}

// The folders: a row for each, with how many videos it holds.
static void media_draw_folders(void)
{
	const AppsColours k = apps_colours();
	const int32_t left = MARGIN_X, width = (int32_t)screen_w - 2 * MARGIN_X;
	const int sel = media_sel[2], first = media_first[2];
	enum { LINE = 4 };
	const int shown = media_folders - first < MEDIA_ROWS ? media_folders - first : MEDIA_ROWS;
	rect(left, MEDIA_TOP, width, LINE + shown * MEDIA_ROW, k.surface);
	rect(left, MEDIA_TOP, width, LINE, accent_color);
	for (int i = 0; i < shown; i++)
		rect(left, MEDIA_TOP + LINE + (i + 1) * MEDIA_ROW - 1, width, 1, theme.row_line);
	const int32_t at = MEDIA_TOP + LINE + (sel - first) * MEDIA_ROW;
	rect(left, at, width, MEDIA_ROW - 1, sel_fill(SEL_MUSIC, k.pick));
	for (int i = 0; i < shown; i++) {
		const int j = first + i;
		const char *const path = media_lib.folders[media_ord[j]];
		const int32_t y = MEDIA_TOP + LINE + i * MEDIA_ROW + 3;
		const bool lit = apps_lit((float)at, y, MEDIA_ROW);
		const uint32_t ink = lit ? k.pick_ink : k.ink, dim = lit ? k.pick_ink : k.dim;
		rect(left + 16, y + 10, 72, 54, lit ? mix_color(k.pick, 0xFFFFFFFF, 0.22f) : mix_color(k.surface, accent_color, 0.35f));
		icon_draw(ICON_FOLDER, left + 34, y + 21, 32, 32, ink);
		// Its own name, and where it is under that.
		const char *name = strrchr(path, '/');
		char above[FSX_PATH];
		if (name && name[1]) {
			snprintf(above, sizeof above, "%.*s", (int)(name - path) + 1, path);
			name++;
		} else {
			snprintf(above, sizeof above, "%s", "");
			name = path;
		}
		char count_text[32];
		snprintf(count_text, sizeof count_text, "%d video%s", media_fn[j], media_fn[j] == 1 ? "" : "s");
		const int32_t text_w = width - 130 - 170;
		apps_fit(left + 108, y + 10, ink, name, text_w);
		apps_fit(left + 108, y + 38, dim, above, text_w);
		apps_right(left + width - 18, y + 24, lit ? k.pick_ink : k.accent, count_text);
	}
	if (media_folders > MEDIA_ROWS) {
		const int32_t track = MEDIA_ROWS * MEDIA_ROW, bar = track * MEDIA_ROWS / media_folders;
		rect(left + width + 6, MEDIA_TOP + LINE + (track - bar) * first / (media_folders - MEDIA_ROWS), 4, bar,
			mix_color(k.surface, k.ink, 0.35f));
	}
}

static void media_draw_videos(int tab)
{
	if (media_folder_list(tab) && media_folders) {
		media_draw_folders();
		return;
	}
	const AppsColours k = apps_colours();
	const int32_t left = MARGIN_X, width = (int32_t)screen_w - 2 * MARGIN_X;
	const int count = media_list_count(tab);
	if (!count && tab == MEDIA_TAB_CONTINUE) {
		static const char nothing[] = "Nothing to continue. A video you stop part way shows up here.";
		txt(((int32_t)screen_w - text_width(FONT_MEDIUM, nothing)) / 2, (int32_t)screen_h / 2 - 20, 2, COLOR_MUTED, nothing);
		return;
	}
	if (!count) {
		static const char none[] = "No videos found. Press X to look in the file explorer.";
		static const char looking[] = "Looking for videos on your drives...";
		const char *const text = media_scan_state == SCAN_RUNNING && !media_scanned ? looking : none;
		txt(((int32_t)screen_w - text_width(FONT_MEDIUM, text)) / 2, (int32_t)screen_h / 2 - 20, 2, COLOR_MUTED, text);
		return;
	}
	const int sel = media_sel[media_k(tab)];
	const int first = media_first[media_k(tab)];
	enum { LINE = 4 };
	const int shown = count - first < MEDIA_ROWS ? count - first : MEDIA_ROWS;
	rect(left, MEDIA_TOP, width, LINE + shown * MEDIA_ROW, k.surface);
	rect(left, MEDIA_TOP, width, LINE, accent_color);
	for (int i = 0; i < shown; i++)
		rect(left, MEDIA_TOP + LINE + (i + 1) * MEDIA_ROW - 1, width, 1, theme.row_line);
	const int32_t at = MEDIA_TOP + LINE + (sel - first) * MEDIA_ROW;
	rect(left, at, width, MEDIA_ROW - 1, sel_fill(SEL_VIDEOS, k.pick));
	for (int i = 0; i < shown; i++) {
		const MediaItem *const item = media_list_item(tab, first + i);
		const int32_t y = MEDIA_TOP + LINE + i * MEDIA_ROW + 3;
		const bool lit = apps_lit((float)at, y, MEDIA_ROW);
		const uint32_t ink = lit ? k.pick_ink : k.ink, dim = lit ? k.pick_ink : k.dim;
		rect(left + 16, y + 10, 72, 54, lit ? mix_color(k.pick, 0xFFFFFFFF, 0.22f) : mix_color(k.surface, accent_color, 0.35f));
		icon_draw(ICON_PLAY, left + 34, y + 21, 32, 32, lit ? k.pick_ink : k.ink);
		char title[FSX_NAME], line[FSX_PATH + 40], size[32];
		media_name_of(item->name, title, sizeof title);
		const double resume = vid_resume_on ? media_resume_at(media_folder_of(item), item->name) : 0.0;
		const int32_t text_w = width - 130 - (resume > 0 ? 170 : 0);
		apps_fit(left + 108, y + 10, ink, title, text_w);
		apps_size(item->size, size, sizeof size);
		// In a folder the folder is known; the continue list says where each one is.
		if (tab == MEDIA_TAB_CONTINUE)
			snprintf(line, sizeof line, "%s  -  %s", media_folder_of(item), size);
		else
			snprintf(line, sizeof line, "%s", size);
		apps_fit(left + 108, y + 38, dim, line, text_w);
		if (resume > 0) {
			char at_text[24];
			vid_clock_text(at_text, sizeof at_text, resume);
			snprintf(line, sizeof line, "Resume %s", at_text);
			apps_right(left + width - 18, y + 24, lit ? k.pick_ink : k.accent, line);
		}
	}
	// A scroll mark at the edge when there are more rows than fit.
	if (count > MEDIA_ROWS) {
		const int32_t track = MEDIA_ROWS * MEDIA_ROW, bar = track * MEDIA_ROWS / count;
		rect(left + width + 6, MEDIA_TOP + LINE + (track - bar) * first / (count - MEDIA_ROWS), 4, bar, mix_color(k.surface, k.ink, 0.35f));
	}
}

// The settings, laid out as the dashboard's own settings pages are: the list of rows at the left, the chosen one in the accent, and
// a grey panel at its right that says what the chosen row does and what it is set to.
static void media_draw_settings(void)
{
	enum { LIST_W = 441, DESC_W = 441, PANEL_H = 468, SET_ROW = 50, BANDS = 24, ICON_PX = 27, PAGE_TOP = 138 };
	static const float TEXT = 0.93f;
	static const char *const names[MS_ROWS] = { "Resume where I stopped", "Picture size", "Subtitle size", "Play next file",
		"Messages on the screen" };
	static const char *const about[MS_ROWS] = {
		"Opening a video you had started asks whether to go on from where you stopped.",
		"How a video that isn't the screen's shape is shown. Fit keeps all of it, Fill covers the screen, Stretch fills it as it is, "
		"Original shows it at its own size.",
		"How big the subtitles are on the screen.",
		"Goes on to the next video in the folder when one ends.",
		"Short messages on the picture, such as when the subtitles are turned on or off." };
	static const int icons[MS_ROWS] = { ICON_PLAY, ICON_IMAGE, ICON_GRID, ICON_ALBUMS, ICON_SPEAKER };
	const int32_t x0 = ((int32_t)screen_w - LIST_W - DESC_W) / 2, y0 = PAGE_TOP;
	rect(x0, y0, LIST_W, PANEL_H, COLOR_ROW_BG);
	for (int i = 0; i < MS_ROWS; i++) {
		const int32_t y = y0 + i * SET_ROW;
		const bool on = i == media_setting_sel;
		const uint32_t ink = on ? 0xFFFFFFFF : theme.row_text;
		rect(x0, y, LIST_W, SET_ROW - 1, on ? sel_fill(SEL_MEDIA_SETTINGS, accent_dark()) : COLOR_ROW_BG);
		rect(x0, y + SET_ROW - 1, LIST_W, 1, theme.row_line);
		icon_draw(icons[i], x0 + 18, y + (SET_ROW - ICON_PX) / 2, ICON_PX, ICON_PX, ink);
		txt_scaled(x0 + 18 + ICON_PX + 14, y + 32, FONT_MEDIUM, TEXT, ink, names[i]);
		char value[40];
		media_setting_value(i, value, sizeof value);
		const int32_t vw = font_width_scaled(FONT_SMALL, TEXT, value);
		txt_scaled(x0 + LIST_W - 18 - vw, y + 29, FONT_SMALL, TEXT, on ? 0xFFFFFFFF : mix_color(theme.row_text, COLOR_ROW_BG, 0.4f), value);
	}
	for (int b = 0; b < BANDS; b++) {
		const int32_t ya = y0 + PANEL_H * b / BANDS, yb = y0 + PANEL_H * (b + 1) / BANDS;
		rect(x0 + LIST_W, ya, DESC_W, yb - ya, mix_color(theme.desc_top, theme.desc_bottom, (float)b / (BANDS - 1)));
	}
	const int32_t tx = x0 + LIST_W + 25;
	text_zoom = TEXT;
	const int32_t below = draw_wrapped(tx, y0 + 20, DESC_W - 50, 2, 0xFFFFFFFF, about[media_setting_sel], 37) + 12;
	text_zoom = 1.0f;
	char value[40];
	media_setting_value(media_setting_sel, value, sizeof value);
	txt_scaled(tx, below + 15, FONT_SMALL, TEXT, 0xFFE8ECEC, value);
}

static void media_draw_page(int page)
{
	if (page == MEDIA_TAB_SETTINGS)
		media_draw_settings();
	else
		media_draw_videos(page);
}

static void media_draw_menu(void)
{
	media_menu_e += ((media_menu != MM_NONE ? 1.0f : 0.0f) - media_menu_e) * 0.3f;
	if (media_menu_e < 0.02f)
		return;
	FlyItem items[4];
	int n = 0;
	const char *title = "Options";
	const MediaItem *const item = media_cur();
	if (media_menu == MM_RESUME && item) {
		char at_text[24], value[40];
		vid_clock_text(at_text, sizeof at_text, media_resume_at(media_folder_of(item), item->name));
		snprintf(value, sizeof value, "from %s", at_text);
		fly_set(&items[n++], "Resume", value, "", 0, -1);
		fly_set(&items[n++], "Start from the beginning", "", "", 0, -1);
		title = "Go on?";
	} else {
		fly_set(&items[n++], "Play", "", "", 0, -1);
		fly_set(&items[n++], "Play from the beginning", "", "", 0, -1);
		fly_set(&items[n++], "Show in file explorer", "", "", 0, -1);
		if (media_tab == MEDIA_TAB_CONTINUE)
			fly_set(&items[n++], "Remove from this list", "", "", 0, -1);
	}
	static const Hint hints[] = { { ICON_A, false, "Select" }, { ICON_B, false, "Back" } };
	vid_draw_menu(title, items, n, media_menu_sel, 576, hints, 2, media_menu_e);
}

static void media_draw(void)
{
	const int32_t left = MARGIN_X, width = (int32_t)screen_w - 2 * MARGIN_X;
	media_pan = media_pan + 1.0f / 26.0f > 1.0f ? 1.0f : media_pan + 1.0f / 26.0f;
	if (media_pan >= 1.0f)
		media_from = media_tab;
	const float eased = bezier_ease(media_pan, 0.1f, 0.9f, 0.2f, 1.0f);
	draw_titles(media_titles, MEDIA_TABS, (uint32_t)media_from, (uint32_t)media_tab, eased);
	char line[80];
	if (media_scan_state == SCAN_RUNNING)
		snprintf(line, sizeof line, "Looking... %d videos", media_found.video_count);
	else
		snprintf(line, sizeof line, "%d videos in %d folder%s", media_lib.video_count, media_folders, media_folders == 1 ? "" : "s");
	apps_right(left + width - CLOCK_ROOM, 54, COLOR_TEXT, line);
	if (media_pan < 1.0f && media_from != media_tab) {
		const float keep_alpha = g_alpha;
		const int32_t keep_dx = g_dx;
		const float leaving = 1.0f - eased * 1.5f, arriving = eased * 1.3f;
		g_alpha = keep_alpha * media_start.alpha * (leaving < 0.0f ? 0.0f : leaving);
		g_dx = keep_dx + (int32_t)(media_start.dx + (-(float)media_dir * PAN_PIXELS - media_start.dx) * eased);
		if (leaving > 0.0f)
			media_draw_page(media_from);
		g_alpha = keep_alpha * (arriving > 1.0f ? 1.0f : arriving);
		g_dx = keep_dx + (int32_t)((float)media_dir * PAN_PIXELS * (1.0f - eased));
		media_draw_page(media_tab);
		g_alpha = keep_alpha;
		g_dx = keep_dx;
	} else {
		media_draw_page(media_tab);
	}
	if (media_menu == MM_NONE) {
		if (media_tab == MEDIA_TAB_SETTINGS) {
			const AppsHint hints[] = { { HINT_BUMPERS, "Tabs" }, { ICON_A, "Change" }, { ICON_B, "Exit" } };
			apps_hints(hints, 3);
		} else if (media_folder_list(media_tab)) {
			const AppsHint hints[] = { { HINT_BUMPERS, "Tabs" }, { ICON_A, "Open" }, { ICON_X, "File explorer" }, { ICON_B, "Exit" } };
			apps_hints(hints, 4);
		} else {
			const AppsHint hints[] = { { HINT_BUMPERS, "Tabs" }, { ICON_A, "Play" }, { ICON_X, "File explorer" }, { ICON_Y, "Options" },
				{ ICON_B, media_tab == MEDIA_TAB_VIDEOS ? "Folders" : "Exit" } };
			apps_hints(hints, 5);
		}
	}
	media_draw_menu();
}
