// ---- choosing a game's XboxUnity cover
//
// Included once by main.c. A panel that takes the place of the game's details, panning in as a settings tab does: previews of what XboxUnity has
// in a grid that scrolls, and beside it the highlighted one larger. Nothing is asked for unless the panel is open. One thread does the downloading; what it shares
// with the frame loop is guarded by upick_lock.

enum {
	UPICK_COLS = 3,
	// Rows in view.
	UPICK_ROWS = 2,
	UPICK_PAGE = UPICK_COLS * UPICK_ROWS,
	// While the grid glides a third row shows: a texture for each tile that can be on screen, and some to spare.
	UPICK_TEXTURES = 12,
	// A preview as it is kept, and as it is drawn.
	THUMB_W = 112,
	THUMB_H = 133,
	THUMB_TEX_W = 128,
	THUMB_TEX_H = 160,
	TILE_ART_W = 146,
	TILE_ART_H = 173,
	LARGE_TEX_W = 256,
	LARGE_TEX_H = 288,
	// How long the highlight rests on a cover before its large picture is fetched.
	UPICK_REST_MS = 350,
	// The first choices of the panel are not covers: a picture from the drives, and Xbox Live's cover.
	UPICK_EXTRA = 2,
	UPICK_MAX = UNITY_COVERS + UPICK_EXTRA,
};
enum { LIST_LOADING, LIST_READY, LIST_NONE, LIST_FAILED };
enum { APPLY_NO, APPLY_ASKED, APPLY_DONE, APPLY_FAILED };

static pthread_mutex_t upick_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t upick_wake = PTHREAD_COND_INITIALIZER;
// All of this is guarded by upick_lock. generation goes up each time the panel opens or closes, so that what comes back for
// an earlier opening is thrown away.
static struct {
	unsigned generation;
	bool open;
	uint32_t title_id;
	int list_state, count, selected, apply;
	// The first row in view.
	int top;
	int64_t selected_at;
	UnityCover covers[UPICK_MAX];
	// RGB, THUMB_W by THUMB_H; NULL until it has come. failed: it won't.
	uint8_t *thumbs[UPICK_MAX];
	bool thumb_failed[UPICK_MAX], large_failed[UPICK_MAX];
	UnityArt *large;
	int large_index;
} upick;

// The frame loop's own.
static XsdkTexture upick_textures[UPICK_TEXTURES], upick_large_texture;
static bool upick_textures_made;
// What each texture holds: a cover of an opening (counted from 1).
static unsigned upick_opening, upick_shown_opening[UPICK_TEXTURES], upick_large_opening;
static int upick_shown[UPICK_TEXTURES], upick_large_shown;
// The first row asked for and where the grid is on its way there; each tile's growth.
static Tween upick_grow[UPICK_MAX];
// How far this panel has taken the details' place, as a settings tab's page does another's.
static Slide upick_slide = { 0.0f, 0.0f, 0.0f, 1.0f };
static int upick_first;
static float upick_scroll;

static int64_t upick_now_ms(void)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static uint8_t *upick_fetch_thumb(uint32_t cover_id)
{
	char url[80];
	snprintf(url, sizeof url, "/api/boxartsm/%u", (unsigned)cover_id);
	uint8_t *body = NULL;
	size_t length = 0;
	if (http_get("assets.xboxunity.net", url, MAX_HTTP, &body, &length) != 0)
		return NULL;
	int w = 0, h = 0;
	unsigned char *const rgba = unity_decode(body, length, &w, &h);
	free(body);
	if (!rgba)
		return NULL;
	uint8_t *const thumb = malloc((size_t)THUMB_W * THUMB_H * 3);
	if (thumb)
		unity_front(rgba, w, h, THUMB_W, THUMB_H, thumb);
	stbi_image_free(rgba);
	return thumb;
}

enum { JOB_NONE, JOB_LIST, JOB_APPLY, JOB_THUMB, JOB_LARGE, JOB_REST };

// Two threads, as XboxUnity is slow (a full cover can take ten seconds): one gets the list and the previews, the other the
// large picture and what is chosen.
enum { ROLE_PREVIEWS, ROLE_LARGE };

// What to do next; upick_lock is held. listed is the opening whose list has been asked for.
static int upick_next_job(int role, unsigned listed, int *index)
{
	if (!upick.open)
		return JOB_NONE;
	if (role == ROLE_PREVIEWS && listed != upick.generation)
		return JOB_LIST;
	if (upick.list_state != LIST_READY)
		return JOB_NONE;
	const int sel = upick.selected;
	*index = sel;
	if (role == ROLE_LARGE) {
		if (sel < UPICK_EXTRA)
			return JOB_NONE;
		if (upick.apply == APPLY_ASKED)
			return JOB_APPLY;
		// (Once one is saved the panel is about to close.)
		if (upick.apply == APPLY_DONE || upick.large_index == sel || upick.large_failed[sel])
			return JOB_NONE;
		return upick_now_ms() - upick.selected_at >= UPICK_REST_MS ? JOB_LARGE : JOB_REST;
	}
	// The highlighted one first, then the rest of the page.
	if (sel >= UPICK_EXTRA && !upick.thumbs[sel] && !upick.thumb_failed[sel])
		return JOB_THUMB;
	const int first = upick.top * UPICK_COLS;
	// (And the row below, ready for the next move.)
	for (int i = first < UPICK_EXTRA ? UPICK_EXTRA : first;i < first + UPICK_PAGE + UPICK_COLS && i < upick.count; i++)
		if (!upick.thumbs[i] && !upick.thumb_failed[i]) {
			*index = i;
			return JOB_THUMB;
		}
	return JOB_NONE;
}

static void *upick_thread(void *argument)
{
	const int role = (int)(uintptr_t)argument;
	(void)xsdk_thread_move(role == ROLE_LARGE ? PLACE_ASSETS : PLACE_PICTURES);
	// The previews' thread's alone.
	static UnityCover found[UNITY_COVERS];
	unsigned listed = 0;
	(void)pthread_mutex_lock(&upick_lock);
	for (;;) {
		int index = 0;
		const int job = upick_next_job(role, listed, &index);
		const unsigned generation = upick.generation;
		const uint32_t title_id = upick.title_id;
		if (job == JOB_NONE) {
			(void)pthread_cond_wait(&upick_wake, &upick_lock);
		} else if (job == JOB_REST) {
			(void)pthread_mutex_unlock(&upick_lock);
			nanosleep(&(struct timespec){ 0, 50000000L }, NULL);
			(void)pthread_mutex_lock(&upick_lock);
		} else if (job == JOB_LIST) {
			listed = generation;
			(void)pthread_mutex_unlock(&upick_lock);
			const int count = unity_list(title_id, found, UNITY_COVERS);
			(void)pthread_mutex_lock(&upick_lock);
			if (generation == upick.generation) {
				if (count > 0) {
					memcpy(upick.covers + UPICK_EXTRA, found, (size_t)count * sizeof *found);
					upick.count = UPICK_EXTRA + count;
					upick.selected_at = upick_now_ms();
				}
				upick.list_state = count > 0 ? LIST_READY : count == 0 ? LIST_NONE : LIST_FAILED;
				(void)pthread_cond_broadcast(&upick_wake);
			}
		} else if (job == JOB_THUMB) {
			const uint32_t cover_id = upick.covers[index].id;
			(void)pthread_mutex_unlock(&upick_lock);
			uint8_t *const thumb = upick_fetch_thumb(cover_id);
			(void)pthread_mutex_lock(&upick_lock);
			if (generation != upick.generation) {
				free(thumb);
			} else {
				upick.thumbs[index] = thumb;
				upick.thumb_failed[index] = !thumb;
			}
		} else if (job == JOB_LARGE) {
			const uint32_t cover_id = upick.covers[index].id;
			(void)pthread_mutex_unlock(&upick_lock);
			UnityArt *art = NULL;
			(void)unity_fetch_art(cover_id, &art);
			(void)pthread_mutex_lock(&upick_lock);
			if (generation != upick.generation) {
				free(art);
			} else if (art) {
				free(upick.large);
				upick.large = art;
				upick.large_index = index;
			} else {
				upick.large_failed[index] = true;
			}
		} else {
			// The chosen cover becomes the game's: the large picture already here, or fetched now.
			index = upick.selected;
			const uint32_t cover_id = upick.covers[index].id;
			UnityArt *art = NULL;
			if (upick.large_index == index) {
				art = upick.large;
				upick.large = NULL;
				upick.large_index = -1;
			}
			(void)pthread_mutex_unlock(&upick_lock);
			if (!art)
				(void)unity_fetch_art(cover_id, &art);
			bool saved = false;
			(void)pthread_mutex_lock(&unity_lock);
			(void)pthread_mutex_lock(&upick_lock);
			// Not if the panel was closed meanwhile.
			const bool still = generation == upick.generation;
			(void)pthread_mutex_unlock(&upick_lock);
			if (art && still && unity_save(title_id, art)) {
				unity_mark(title_id, "xum");
				unity_unmark(title_id, "xl");
				unity_unmark(title_id, "xun");
				unity_unmark(title_id, "cc");
				unity_mark_changed(title_id);
				saved = true;
			}
			(void)pthread_mutex_unlock(&unity_lock);
			free(art);
			(void)pthread_mutex_lock(&upick_lock);
			if (generation == upick.generation)
				upick.apply = saved ? APPLY_DONE : APPLY_FAILED;
		}
	}
	return NULL;
}

// Lets go of what the last opening brought; upick_lock is held.
static void upick_forget(void)
{
	for (int i = 0; i < UPICK_MAX; i++) {
		free(upick.thumbs[i]);
		upick.thumbs[i] = NULL;
		upick.thumb_failed[i] = upick.large_failed[i] = false;
	}
	free(upick.large);
	upick.large = NULL;
	upick.large_index = -1;
}

// Opens the panel for a title; false if it couldn't be.
static bool upick_open(uint32_t title_id)
{
	static int started;
	if (!upick_textures_made) {
		for (int i = 0; i < UPICK_TEXTURES; i++)
			if (!NT_SUCCESS(xsdk_texture_create(&upick_textures[i], XSDK_FORMAT_A8R8G8B8, THUMB_TEX_W, THUMB_TEX_H, 1, true)))
				return false;
		if (!NT_SUCCESS(xsdk_texture_create(&upick_large_texture, XSDK_FORMAT_A8R8G8B8, LARGE_TEX_W, LARGE_TEX_H, 1, true)))
			return false;
		upick_textures_made = true;
	}
	// started counts the threads that are running; one that couldn't be made is tried again.
	while (started < 2) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, upick_thread, (void *)(uintptr_t)(started ? ROLE_LARGE : ROLE_PREVIEWS)) != 0)
			return false;
		(void)pthread_detach(thread);
		started++;
	}
	(void)pthread_mutex_lock(&upick_lock);
	upick_forget();
	upick.generation++;
	upick.open = true;
	upick.title_id = title_id;
	upick.list_state = LIST_LOADING;
	upick.count = UPICK_EXTRA;
	upick.selected = upick.top = 0;
	upick.selected_at = upick_now_ms();
	upick_choice = UPICK_NONE;
	upick.apply = APPLY_NO;
	upick_opening++;
	upick_first = 0;
	upick_scroll = 0.0f;
	memset(upick_grow, 0, sizeof upick_grow);
	(void)pthread_cond_broadcast(&upick_wake);
	(void)pthread_mutex_unlock(&upick_lock);
	upick_up = true;
	return true;
}

// The pictures are kept while the panel slides away; upick_draw lets them go once it has.
static void upick_close(void)
{
	(void)pthread_mutex_lock(&upick_lock);
	upick.generation++;
	upick.open = false;
	(void)pthread_mutex_unlock(&upick_lock);
	upick_up = false;
}

// A frame's buttons while the panel is open. Returns true when it has closed itself or been closed.
static bool upick_input(bool left, bool right, bool up, bool down, bool a, bool b)
{
	(void)pthread_mutex_lock(&upick_lock);
	const int apply = upick.apply;
	bool chose = false;
	if (apply == APPLY_NO || apply == APPLY_FAILED) {
		{
			int sel = upick.selected;
			if (left && sel > 0)
				sel--;
			if (right && sel + 1 < upick.count)
				sel++;
			if (up && sel >= UPICK_COLS)
				sel -= UPICK_COLS;
			// Down to a shorter last row goes to its end.
			if (down && sel / UPICK_COLS < (upick.count - 1) / UPICK_COLS)
				sel = sel + UPICK_COLS < upick.count ? sel + UPICK_COLS : upick.count - 1;
			if (sel != upick.selected) {
				upick.selected = sel;
				upick.selected_at = upick_now_ms();
				upick.apply = APPLY_NO;
				sfx_play(SFX_MOVE);
			}
			if (a && sel < UPICK_EXTRA) {
				// Not a cover: the details go on from here.
				upick_choice = sel == 0 ? UPICK_MANUAL : UPICK_LIVE;
				chose = true;
				sfx_play(SFX_SELECT);
			} else if (a) {
				upick.apply = APPLY_ASKED;
				sfx_play(SFX_SELECT);
			}
			(void)pthread_cond_broadcast(&upick_wake);
		}
	}
	(void)pthread_mutex_unlock(&upick_lock);
	if (b)
		sfx_play(SFX_BACK);
	if (b || chose || apply == APPLY_DONE) {
		if (b)
			upick_choice = UPICK_NONE;
		upick_close();
		return true;
	}
	return false;
}

// RGB pixels into the top left of a texture, by way of a buffer of the texture's size.
static void upick_put(XsdkTexture *texture, const uint8_t *rgb, int w, int h, int tex_w, int tex_h, uint32_t *buffer)
{
	for (int y = 0; y < tex_h; y++)
		for (int x = 0; x < tex_w; x++) {
			// The row and column past the picture repeat its edge, for the filter.
			const int sx = x < w ? x : w - 1, sy = y < h ? y : h - 1;
			const uint8_t *const p = rgb + ((size_t)sy * (size_t)w + (size_t)sx) * 3;
			buffer[(size_t)y * (size_t)tex_w + (size_t)x] = 0xFF000000u | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
		}
	xsdk_texture_upload(texture, 0, buffer, (uint32_t)tex_w * sizeof *buffer);
	xsdk_gpu_invalidate(texture->address, texture->size_bytes);
}

// text from x, or centred on it, with its dots coming and going if animated. A centred word stays put while they do.
static void upick_label(int32_t x, int32_t baseline, uint32_t argb, const char *text, bool dots, bool centred)
{
	char full[128];
	snprintf(full, sizeof full, "%s%s", text, dots ? "..." : "");
	if (centred)
		x -= font_width_scaled(FONT_SMALL, 1.0f, full) / 2;
	if (dots) {
		const int phase = (int)(upick_now_ms() / 350 % 3);
		snprintf(full, sizeof full, "%s%s", text, phase == 0 ? "." : phase == 1 ? ".." : "...");
	}
	txt_scaled(x, baseline, FONT_SMALL, 1.0f, argb, full);
}

// One preview of the grid, at (x, y) before it grows; upick_lock is held.
static void upick_tile(int i, int32_t x, int32_t y, float grow)
{
	static uint32_t buffer[THUMB_TEX_W * THUMB_TEX_H];
	enum { SWELL = 5 };
	const int32_t pad = (int32_t)(grow * SWELL + 0.5f), pad_y = (int32_t)(grow * SWELL * TILE_ART_H / TILE_ART_W + 0.5f);
	x -= pad;
	y -= pad_y;
	const int32_t w = TILE_ART_W + 2 * pad, h = TILE_ART_H + 2 * pad_y;
	rect(x, y, w, h, COLOR_BG);
	if (i < UPICK_EXTRA) {
		// A choice that is not a cover: a tile in the accent like the dashboard's own, a symbol that grows with it, and words.
		rect(x, y, w, h, mix_color(COLOR_BG | 0xFF000000u, COLOR_TEXT, 0.14f));
		// All of it grows with the tile: the symbol, the words and the room between them.
		const float k = (float)w / (float)TILE_ART_W;
		const int32_t icon_px = (int32_t)(52.0f * k);
		icon_draw(i == 0 ? ICON_FOLDER : ICON_IMAGE, x + (w - icon_px) / 2, y + h / 2 - (int32_t)(56.0f * k), icon_px, icon_px, COLOR_TEXT);
		const char *const first = i == 0 ? "Choose from" : "Xbox Live", *const second = i == 0 ? "files" : "cover";
		txt_scaled(x + w / 2 - font_width_scaled(FONT_SMALL, k, first) / 2, y + h / 2 + (int32_t)(28.0f * k), FONT_SMALL, k,
			COLOR_TEXT, first);
		txt_scaled(x + w / 2 - font_width_scaled(FONT_SMALL, k, second) / 2, y + h / 2 + (int32_t)(52.0f * k), FONT_SMALL, k,
			COLOR_TEXT, second);
	} else if (upick.thumbs[i]) {
		const int slot = i % UPICK_TEXTURES;
		if (upick_shown_opening[slot] != upick_opening || upick_shown[slot] != i) {
			upick_put(&upick_textures[slot], upick.thumbs[i], THUMB_W, THUMB_H, THUMB_TEX_W, THUMB_TEX_H, buffer);
			upick_shown_opening[slot] = upick_opening;
			upick_shown[slot] = i;
		}
		draw_quad(&upick_textures[slot], x, y, w, h, 0.0f, 0.0f, (float)THUMB_W / THUMB_TEX_W, (float)THUMB_H / THUMB_TEX_H,
			g_alpha);
	} else {
		upick_label(x + w / 2, y + h / 2, 0xFFC0C0C0, upick.thumb_failed[i] ? "No preview" : "", !upick.thumb_failed[i], true);
	}
	draw_outline(x, y, w, h, grow, accent_color);
}

// Once a frame, before the details are drawn: moves the pan, and says where it puts them. The page leaving slides one
// way and fades, the one arriving slides in from the other.
static void upick_step(void)
{
	slide_step(&upick_slide, upick_up ? 1.0f : 0.0f);
	const float e = upick_slide.value;
	upick_hinting = e > 0.5f;
	// Fading by how far the move has got, whichever way it goes.
	const float done = upick_up ? e : 1.0f - e;
	const float leaving = done * 1.5f > 1.0f ? 0.0f : 1.0f - done * 1.5f, arriving = done * 1.3f > 1.0f ? 1.0f : done * 1.3f;
	upick_details_dx = (int32_t)(-(float)PAN_PIXELS * e);
	upick_details_alpha = e <= 0.0f ? 1.0f : upick_up ? leaving : e >= 1.0f ? 0.0f : arriving;
	upick_dx = (int32_t)((float)PAN_PIXELS * (1.0f - e));
	upick_alpha = e >= 1.0f ? 1.0f : upick_up ? arriving : leaving;
}

// Draws the panel while it is up or on its way in or out.
static void upick_draw(const char *name)
{
	// The grid's side at the left, the highlighted cover's at the right.
	enum { PW = 774, PH = 443, LEFT_W = 492, DESC_W = PW - LEFT_W, GAP = 8, BANDS = 24 };
	enum { GRID_W = UPICK_COLS * TILE_ART_W + (UPICK_COLS - 1) * GAP, GRID_H = UPICK_ROWS * TILE_ART_H + (UPICK_ROWS - 1) * GAP };
	static uint32_t large_buffer[LARGE_TEX_W * LARGE_TEX_H];
	static bool holding;
	if (!upick_up && upick_slide.value <= 0.0f) {
		if (holding) {
			(void)pthread_mutex_lock(&upick_lock);
			upick_forget();
			(void)pthread_mutex_unlock(&upick_lock);
			holding = false;
		}
		return;
	}
	holding = true;
	const int32_t px = ((int32_t)screen_w - PW) / 2, py = ((int32_t)screen_h - PH) / 2 - 10;
	const int32_t keep_dx = g_dx;
	const float outer_alpha = g_alpha;
	g_dx = keep_dx + upick_dx;
	g_alpha = outer_alpha * upick_alpha;
	const float keep_alpha = g_alpha;
	const int32_t body = py + FLYOUT_TITLE, body_h = PH - FLYOUT_TITLE;
	rect(px, body, LEFT_W, body_h, COLOR_ROW_BG);
	for (int b = 0; b < BANDS; b++) {
		const int32_t ya = body + body_h * b / BANDS, yb = body + body_h * (b + 1) / BANDS;
		rect(px + LEFT_W, ya, DESC_W, yb - ya, mix_color(theme.desc_top, theme.desc_bottom, (float)b / (BANDS - 1)));
	}

	(void)pthread_mutex_lock(&upick_lock);
	const int state = upick.list_state, count = upick.count, sel = upick.selected, apply = upick.apply;

	// The title bar as a flyout's, with where the highlight is beside the name, and how XboxUnity is getting on.
	char fitted[NAME_BYTES + 8], line[96], place[96];
	snprintf(place, sizeof place, "%d of %d%s", sel + 1, count, state == LIST_LOADING ? "  -  Loading XboxUnity" :
		state == LIST_NONE ? "  -  XboxUnity has none for this game" : state == LIST_FAILED ? "  -  Couldn't reach XboxUnity" : "");
	const int32_t place_w = font_width_scaled(FONT_SMALL, 0.93f, place);
	fit_px(FONT_MEDIUM, name, (int32_t)((float)(PW - 22 - 18 - 22 - place_w) / FLYOUT_TEXT), fitted, sizeof fitted);
	draw_flyout_title(fitted, px, py, PW);
	txt_scaled(px + 22 + font_width_scaled(FONT_MEDIUM, FLYOUT_TEXT, fitted) + 18, py + 33, FONT_SMALL, 0.93f, 0xFFA8B0B0,
		place);

	{
		// The rows glide to keep the highlight in view, as the library's do.
		const int row = sel / UPICK_COLS;
		if (row < upick_first)
			upick_first = row;
		if (row >= upick_first + UPICK_ROWS)
			upick_first = row - UPICK_ROWS + 1;
		upick.top = upick_first;
		upick_scroll += ((float)upick_first - upick_scroll) * 0.22f;
		if (upick_scroll - (float)upick_first < 0.003f && (float)upick_first - upick_scroll < 0.003f)
			upick_scroll = (float)upick_first;
		const int32_t gx = px + (LEFT_W - GRID_W) / 2, gy = body + (body_h - GRID_H) / 2;
		// (Not while it is still wholly off the screen.)
		if (px + g_dx < (int32_t)screen_w) {
			clip_begin(px + g_dx, body + g_dy, LEFT_W, body_h);
			// The highlighted one last, over its neighbours as it grows.
			for (int pass = 0; pass < 2; pass++) {
				for (int i = 0; i < count; i++) {
					if ((i == sel) != (pass == 1))
						continue;
					tween_aim(&upick_grow[i], i == sel ? 1.0f : 0.0f);
					tween_step(&upick_grow[i]);
					const float at = (float)(i / UPICK_COLS) - upick_scroll;
					if (at <= -1.0f || at >= (float)UPICK_ROWS)
						continue;
					const float fade = at < 0.0f ? 1.0f + at : at > (float)(UPICK_ROWS - 1) ? (float)UPICK_ROWS - at : 1.0f;
					g_alpha = keep_alpha * fade;
					upick_tile(i, gx + i % UPICK_COLS * (TILE_ART_W + GAP), gy + (int32_t)(at * (float)(TILE_ART_H + GAP) + 0.5f),
						upick_grow[i].value);
				}
			}
			clip_end();
			g_alpha = keep_alpha;
		}
		// The highlighted one at the right: the large picture once it is here.
		const int32_t lx = px + LEFT_W + (DESC_W - COVER_ART_W) / 2, ly = body + 18;
		if (sel < UPICK_EXTRA) {
			// What the choice does, in place of a cover.
			upick_label(lx, ly + 30, 0xFFFFFFFF, sel == 0 ? "Choose from files" : "Xbox Live cover", false, false);
			upick_label(lx, ly + 62, 0xFFD0D6D6, sel == 0 ? "Choose a picture from" : "Use the cover Xbox Live", false, false);
			upick_label(lx, ly + 86, 0xFFD0D6D6, sel == 0 ? "a drive or USB stick." : "has for this game.", false, false);
		} else {
		rect(lx - 2, ly - 2, COVER_ART_W + 4, COVER_ART_H + 4, accent_color);
		rect(lx, ly, COVER_ART_W, COVER_ART_H, COLOR_BG);
		if (upick.large && upick.large_index == sel) {
			if (upick_large_opening != upick_opening || upick_large_shown != sel) {
				upick_put(&upick_large_texture, upick.large->small, COVER_ART_W, COVER_ART_H, LARGE_TEX_W, LARGE_TEX_H, large_buffer);
				upick_large_opening = upick_opening;
				upick_large_shown = sel;
			}
			draw_quad(&upick_large_texture, lx, ly, COVER_ART_W, COVER_ART_H, 0.0f, 0.0f, (float)COVER_ART_W / LARGE_TEX_W,
				(float)COVER_ART_H / LARGE_TEX_H, g_alpha);
		} else {
			// Until then the preview stands in for it, dimmed.
			const int slot = sel % UPICK_TEXTURES;
			if (upick_shown_opening[slot] == upick_opening && upick_shown[slot] == sel)
				draw_quad(&upick_textures[slot], lx, ly, COVER_ART_W, COVER_ART_H, 0.0f, 0.0f, (float)THUMB_W / THUMB_TEX_W,
					(float)THUMB_H / THUMB_TEX_H, g_alpha * 0.55f);
			upick_label(lx + COVER_ART_W / 2, ly + COVER_ART_H / 2, 0xFFFFFFFF,
				upick.large_failed[sel] ? "Couldn't load it" : "Loading", !upick.large_failed[sel], true);
		}
		const UnityCover *const c = &upick.covers[sel];
		snprintf(line, sizeof line, "%s", c->official ? "Official art" : "Fan made");
		if (c->rating)
			snprintf(line, sizeof line, "%s, rated %d of 5", c->official ? "Official art" : "Fan made", c->rating);
		upick_label(lx, ly + COVER_ART_H + 28, 0xFFFFFFFF, line, false, false);
		snprintf(line, sizeof line, "Uploaded %s", c->date);
		fit_px(FONT_SMALL, line, px + PW - 10 - lx, fitted, sizeof fitted);
		upick_label(lx, ly + COVER_ART_H + 52, 0xFFD0D6D6, fitted, false, false);
		}
		if (apply == APPLY_FAILED)
			upick_label(lx, py + PH - 16, 0xFFFFFFFF, "Couldn't save it", false, false);
		else if (apply == APPLY_ASKED)
			upick_label(lx, py + PH - 16, 0xFFFFFFFF, upick.large_index == sel ? "Saving" : "Downloading", true, false);
	}
	(void)pthread_mutex_unlock(&upick_lock);
	g_dx = keep_dx;
	g_alpha = outer_alpha;
	// The buttons, once more than half in (upick_step).
	if (upick_hinting) {
		static const Hint hints[] = { { ICON_A, false, "Use" }, { ICON_B, false, "Back" } };
		hints_show_under(hints, 2, px, py + PH);
	}
}
