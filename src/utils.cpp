#include "utils.h"
#include "debug.h"
#include "gettext.h"
#include "sources/lrcspotify.h"
#include "sources/lrclrclib.h"
#include "ui.h"
#include "lyrics_unescape.h"
#include "gettext.h"

#include <sys/stat.h>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <thread>
#include <vector>
#include <string>
#include <cstring>
#include <system_error>
#include <pthread.h>
#include <atomic>
#include <mutex>
#include <cmath>


using namespace std;

//Global variables:

//static const char *home_cache = getenv("XDG_CACHE_HOME");
//static const string lyrics_dir = (home_cache ? string(home_cache) : string(getenv("HOME")) + "/.cache") + "/deadbeef/lyrics/";


// deadbeef connects plugins only during startup; disconnect/stop are shutdown
// paths. Keep this flag terminal so no new lyric updates start after shutdown.
std::atomic<bool> death_signal{false};
std::atomic<unsigned> listener_generation{0};
static std::atomic<unsigned> lyrics_update_generation{0};
static std::mutex display_mutex;
bool lyricstart     = false;
bool syncedlyrics   = false;
std::atomic<int> previous_pad{0};
std::atomic<bool> scrub_detected{false};
// The legacy listener and a new lyric display can overlap briefly while a
// generation change is being processed. Serialize access to their shared
// parsed lyric vector without changing the legacy scrolling algorithm.
static std::mutex legacy_lyrics_mutex;
// Number of lyric lines that fit between the header and the vertical target,
// measured from live geometry on the main thread (see remeasure_tick in
// ui.cpp). The scrolling handler keeps this many lines plus one probe line
// above the highlight, so wrapped lines are measured before they join the
// window and the highlight cannot sink as the song progresses.
static std::atomic<int> g_pub_window{0};
int get_pub_window() {
	return g_pub_window.load();
}
void set_pub_window(int n) {
	g_pub_window.store(n);
}
struct timespec ts  = {0, 50000000};
extern "C" void lyricbar_request_shutdown(void) {
	death_signal.store(true);
	cancel_all_lyrics_updates();
	// lyricbar_stop() can run without destroying the GTK widget. Marshal the
	// OpenLyrics cancellation so its timers and adjustment are stopped too.
	cancel_openlyrics_ui(current_listener_generation());
}
void cancel_synced_lyrics_listener() {
	lock_guard<mutex> lock(display_mutex);
	unsigned generation = ++listener_generation;
	cancel_openlyrics_ui(generation);
}
void reset_synced_scroll_state() {
	previous_pad = -1;
	scrub_detected.store(true);
}
unsigned next_lyrics_update_generation() {
	lock_guard<mutex> lock(display_mutex);
	return ++lyrics_update_generation;
}
bool is_current_lyrics_update(unsigned generation) {
	return lyrics_update_generation.load() == generation;
}
bool is_listener_generation_current(unsigned generation) {
	return !death_signal.load() && listener_generation.load() == generation;
}
unsigned current_listener_generation() {
	return listener_generation.load();
}
static vector<int> linessizes;
static std::mutex linessizes_mutex;
void set_linessizes(vector<int> sizes) {
	std::lock_guard<std::mutex> lock(linessizes_mutex);
	linessizes = std::move(sizes);
}
vector<int> get_linessizes() {
	std::lock_guard<std::mutex> lock(linessizes_mutex);
	return linessizes;
}
struct sync lrc;
struct sync_view lrc_view;
vector<int> linescharactersizes;


// For debug:
bool is_playing(DB_playItem_t *track) {
	DB_playItem_t *pl_track = deadbeef->streamer_get_playing_track_safe();
	if ((pl_track) && (pl_track != track)){
		deadbeef->pl_item_unref(pl_track);
		return false;
	}
	else if (!pl_track){
		return false;
	}
	else{
	deadbeef->pl_item_unref(pl_track);
	return pl_track == track;
	}
}

//---------------------------------------------------------------------
//************ Functions to make scroll on sync lyrics. ***************
//---------------------------------------------------------------------

bool openlyrics_scroll_enabled() {
    return deadbeef && deadbeef->conf_get_int("lyricbar.openlyrics_scroll", 0) != 0;
}

// Functions to bubble sort lyrics and timestamps.
void swap(double *xp, double *yp)
{
    double temp = *xp;
    *xp = *yp;
    *yp = temp;
}

void swaptext(string *xp, string *yp)
{
    string temp = *xp;
    *xp = *yp;
    *yp = temp;
}

// Fuctions to order lyrics and timestamps.
struct sync bubbleSort(vector<double> arr, vector<string> text ,  int n)
{
	if ((arr.size() == 0) || (text.size() != arr.size())){
		vector<double> nullposition;
		vector<string> errortext;
		nullposition.push_back(0);
		errortext.push_back(_("Error with lyrics file or metadata"));
		cout << "Error with lyrics file or metadata \n";
		struct sync error = {errortext, nullposition};
		error.error = true;
		return error;
	}
	else{
    	int i, j;
    	for (i = 0; i < n-1; i++){   
    		// Last i elements are already in place.
    		for (j = 0; j < n-i-1; j++){
        		if (arr[j] > arr[j+1]){
        		    swap(&arr[j], &arr[j+1]);
					swaptext(&text[j], &text[j+1]);
				}
			}
		}
	struct sync retur = {text,arr};
	return retur;
	}
}

// Function to parse synced lyrics:
struct sync lyric2vector( string lyrics){
	//cout << "lyric2vector" "\n";
	vector<string> synclyrics;
	vector<double> position;
	string line;
	int squarebracket;
	int repeats = 0; 
	//If last character is a ] add an space to have same number of lyrics and positions.
	if (!lyrics.empty() && lyrics.back() == ']'){
		lyrics.push_back(' ');
	}
	if (lyrics.length() <= 3){
		position.push_back(0);
		struct sync  emptylyrics = bubbleSort(position, synclyrics, 1);
		return emptylyrics;
	}

	for (unsigned i=0; i < lyrics.length() - 3; ++i){
		if ((lyrics.at(i) == '[') && (lyrics.at(i+3) == ':') && (lyrics.at(i+6) == '.') ) {
  			++repeats;
			position.push_back ((lyrics.at(i + 1) - 48)*600 + (lyrics.at(i + 2) - 48)*60 + (lyrics.at(i + 4) - 48)*10 + (lyrics.at(i + 5) - 48) + (lyrics.at(i + 7) - 48)*0.1 + (lyrics.at(i + 8) - 48)*0.01);
			if ((lyrics.length() > i + 10) && (lyrics.at(i+10) != '[')) {
				line = lyrics.substr(i + 10, lyrics.length() - i - 10);
				squarebracket = line.find_first_of('[');
				if (((lyrics.at(i+8 + squarebracket)) != '\n') && (lyrics.at(i+8 + squarebracket)) != '\r'){
                    line = lyrics.substr(i + 10, squarebracket-1);
				}
				else {
                    line = lyrics.substr(i + 10, squarebracket-2);
				}
				++repeats;
				while (--repeats ) {
					synclyrics.push_back (line);
				}	
			}
		}
	}

	int n = position.size();
	struct sync  goodlyrics = bubbleSort(position, synclyrics, n);

// For debug:
//	for (auto k = goodlyrics.position.begin(); k != goodlyrics.position.end(); ++k)
//    	cout << *k << " ";
//
//	for (auto i = goodlyrics.synclyrics.begin(); i != goodlyrics.synclyrics.end(); ++i)
//    	cout << *i << '\n';
	
	return goodlyrics;
}

// Function to scroll and remark line:
void write_synced( DB_playItem_t *it, unsigned generation){
	if (death_signal.load() || listener_generation.load() != generation) {
		return;
	}
	lock_guard<mutex> lock(legacy_lyrics_mutex);
	if (death_signal.load() || listener_generation.load() != generation) {
		return;
	}
	float pos = deadbeef->streamer_get_playpos();
	int presentpos = 0;
	int minimuntopad = 0;
	int pad = 0;
	string past = "";
	string present = "";
	string future = "";
	string padding = "";
	bool scrub = scrub_detected.exchange(false);

	// The per-line heights are produced on the GTK main thread; take a
	// snapshot so the vector cannot be reallocated under us while we read it.
	vector<int> sizes = get_linessizes();
	
	//If to avoid write again when nothing has changed or DeadBeef is paused.
	if ((lrc.position.size() < 2) || (deadbeef->get_output()->state() == 2)) {
		return;
	}
	
	//Set actual line, and fill future with next lines.
	for (unsigned i = 0; i < lrc.position.size()-2; i++){
		if (lrc.position[i] < pos){
			if (lrc.position[i+1] > pos){
				present = " ";
				present.append(lrc.synclyrics[i]);
				present.append(" ");
				present.append("\n");
				presentpos = i;
			}
		}
		else if (pos < lrc.position[i]){
				future.append(lrc.synclyrics[i]);
				future.append("\n");
		}
	}

	// Window of past lines that fit above the highlight. Computed here from
	// the (main-thread-refreshed) heights instead of using a value published
	// once per second: a lagged window made the padding jump +one line at a
	// line boundary and then -one line a second later, which read as the
	// lyrics jumping forward and back during the first lines of a song.
	int window = 0;
	{
		int header = sizes.size() >= 7 ? sizes[3] + sizes[4] + sizes[5] : 0;
		int budget0 = (sizes.empty() ? 0 : sizes[0]) - header;
		int acc = 0;
		for (int j = presentpos - 1; j >= 0; j--) {
			if ((size_t)(j + 6) >= sizes.size()) {
				break;
			}
			int h = sizes[j + 6];
			if (h <= 4 || acc + h > budget0) {
				break;
			}
			acc += h;
			window++;
		}
	}
	if (window <= 0 && !sizes.empty()) {
		window = sizes[1];
	}
	minimuntopad = presentpos > window ? presentpos - window : 0;

	// Unified padding, in pixels converted to padding lines with the height
	// measured on the main thread:
	//  - gapfill pushes the sheet down so the highlighted line lands on the
	//    target while there is not enough lyric above it (early song). It
	//    shrinks by exactly one line height as each line joins the past, so
	//    the sheet stays continuous across line boundaries instead of
	//    jumping the way the old time-fraction formula did.
	//  - the slide term moves the sheet up by a fraction of the current
	//    line's height while the line is being sung (smooth scroll).
	if (!sizes.empty() && presentpos >= 0 && (size_t)(presentpos+1) < lrc.position.size()) {
		int header = sizes[3] + sizes[4] + sizes[5];
		int budget = sizes[0] - header;
		int sum_past = 0;
		for (int j = minimuntopad; j < presentpos; j++) {
			if (j >= 0 && (size_t)(j + 6) < sizes.size()) {
				sum_past += sizes[j + 6];
			}
		}
		int h_cur = 0;
		if ((size_t)(presentpos + 6) < sizes.size()) {
			h_cur = sizes[presentpos + 6];
		}
		float frac = 0.0f;
		if (lrc.position[presentpos+1] > lrc.position[presentpos]) {
			frac = (float)((lrc.position[presentpos+1] - pos) /
				(lrc.position[presentpos+1] - lrc.position[presentpos]));
			if (frac < 0.0f) {
				frac = 0.0f;
			}
			if (frac > 1.0f) {
				frac = 1.0f;
			}
		}
		int fit = budget - sum_past;
		if (fit < 0) {
			fit = 0;
		}
		// Slide term: the sheet eases up by one line height over the duration
		// of the current line (frac 1 -> 0), the same snap-and-creep the
		// mid-song scroll has always used; the gap-fill absorbs the line
		// that joins the past at the next boundary.
		int pad_px = fit + (int)(frac * h_cur);
		int tiny = get_tiny_h();
		pad = tiny > 0 ? pad_px / tiny : pad_px;
		if (!scrub && pad == previous_pad) {
			return; //If to avoid write again when nothing has changed.
		}
		padding.assign(std::max(0, pad), '\n');
		previous_pad = pad;
	}
	else if (scrub) {
		previous_pad = -1;
	}

	//Removing first past lyrics lines to make scroll.
	for (unsigned i = minimuntopad; i < lrc.position.size()-2 && lrc.position[i+1] < pos; i++){
		past.append(lrc.synclyrics[i] + "\n");
	}
	set_lyrics(it, past, present, future, padding, true, presentpos, 0, generation);
}

// Main loop to update lyrics on real time.
void thread_listener(DB_playItem_t *track, unsigned generation) {
	int not_playing_ms = 0;
	float last_pos = deadbeef->streamer_get_playpos();
	int scrub_cooldown_ms = 0;
	while (!death_signal.load() &&
		listener_generation.load() == generation) {
		if (!is_playing(track)) {
			// On replay/seek/startup there can be a brief gap before the
			// streamer reports this track as playing. Wait a bit before giving up.
			not_playing_ms += 50;
			if (not_playing_ms > 2000) {
				break;
			}
			nanosleep(&ts, NULL);
			continue;
		}
		not_playing_ms = 0;
		if (deadbeef->get_output() && deadbeef->get_output()->state() == 2) {
			nanosleep(&ts, NULL);
			continue;
		}
		nanosleep(&ts, NULL);

		if (death_signal.load() ||
			listener_generation.load() != generation) {
			break;
		}
		if (deadbeef->get_output() && deadbeef->get_output()->state() == 2) {
			continue;
		}

		float pos = deadbeef->streamer_get_playpos();
		float delta = pos - last_pos;
		if (delta < 0) delta = -delta;
		// Large position jumps in a short interval indicate FF/RW/scrubbing.
		// Pause syncing briefly to avoid rapid lyric jumping.
		if (delta > 1.5f) {
			scrub_cooldown_ms = 350;
			last_pos = pos;
			continue;
		}
		last_pos = pos;
		if (scrub_cooldown_ms > 0) {
			scrub_cooldown_ms -= 50;
			continue;
		}

		write_synced(track, generation);
	}

	deadbeef->pl_item_unref(track);
}

// Main loop thread caller.
void chopset_lyrics(DB_playItem_t *track, string lyrics, unsigned generation){
//	cout << "Chopset lyrics" "\n";
	if (death_signal.load() || listener_generation.load() != generation) {
		return;
	}
	// Cancel OpenLyrics even if this legacy display exits before queuing a
	// render. The idle rechecks the generation so it cannot cancel a newer view.
	cancel_openlyrics_ui(generation);
	lock_guard<mutex> lock(legacy_lyrics_mutex);
	if (death_signal.load() || listener_generation.load() != generation) {
		return;
	}
	lrc = lyric2vector(lyrics);
	DB_playItem_t *it = deadbeef->streamer_get_playing_track_safe();

	if (!it) {
		return;
	}
	if (track != it || listener_generation.load() != generation) {
		deadbeef->pl_item_unref(it);
		return;
	}

	float length = deadbeef->pl_get_item_duration(it);
	
    linescharactersizes.clear();
	lrc.position.push_back((float)length -0.2);
	lrc.position.push_back((float)length);
	lrc.synclyrics.push_back("\n");
	lrc.synclyrics.push_back("\n");
	string prelyrics = "";
	
	for (unsigned i = 0; i < lrc.synclyrics.size()-2; i++){
		prelyrics.append(lrc.synclyrics[i] + "\n");
//		linescharactersizes.push_back(lrc.synclyrics[i].size());
	}
//	for (unsigned i = 0; i < linescharactersizes.size()-2; i++){
//	    cout << linescharactersizes[i] << " ";
//	}
	
	linescharactersizes.push_back(1);
	linescharactersizes.push_back(1);
	
	if (track == it){
		// sizelines() touches the lyrics TextView, and GTK is not thread-safe:
		// request_sizelines() marshals the work onto the GTK main thread and
		// stores the result in the linessizes global.
		request_sizelines(track, prelyrics, generation);
	}

	if (listener_generation.load() != generation || death_signal.load()) {
		deadbeef->pl_item_unref(it);
		return;
	}
	previous_pad = 0;
	deadbeef->pl_item_ref(it);
	thread t1(thread_listener, it, generation);
	t1.detach();
	deadbeef->pl_item_unref(it);
}

// OpenLyrics playback controller. The track reference is owned by the
// listener until it exits; the UI receives only value snapshots, never a
// GTK object or an unowned track pointer.
static std::mutex current_lyrics_mutex;
static DB_playItem_t *current_lyrics_track = nullptr;
static string current_lyrics_text;
static bool current_lyrics_sync = false;
static std::atomic<int> scroll_mode_cache{-1};
static const struct timespec openlyrics_ts = {0, 5000000};

static void remember_current_lyrics(DB_playItem_t *track, const parsed_lyrics &lyrics) {
	DB_playItem_t *old = nullptr;
	{
		lock_guard<mutex> lock(current_lyrics_mutex);
		old = current_lyrics_track;
		if (track) {
			deadbeef->pl_item_ref(track);
		}
		current_lyrics_track = track;
		current_lyrics_text = lyrics.lyrics;
		current_lyrics_sync = lyrics.sync;
	}
	if (old) {
		deadbeef->pl_item_unref(old);
	}
}

static void clear_current_lyrics() {
	DB_playItem_t *old = nullptr;
	{
		lock_guard<mutex> lock(current_lyrics_mutex);
		old = current_lyrics_track;
		current_lyrics_track = nullptr;
		current_lyrics_text.clear();
		current_lyrics_sync = false;
	}
	if (old) {
		deadbeef->pl_item_unref(old);
	}
}

void cancel_all_lyrics_updates() {
	lock_guard<mutex> lock(display_mutex);
	++listener_generation;
	++lyrics_update_generation;
	clear_current_lyrics();
}

unsigned prepare_lyrics_update(unsigned update_generation) {
	lock_guard<mutex> lock(display_mutex);
	if (!is_current_lyrics_update(update_generation) || death_signal.load()) {
		return 0;
	}
	unsigned generation = ++listener_generation;
	cancel_openlyrics_ui(generation);
	// Keep the last displayed lyrics cached. A mode toggle can still use them
	// while a same-track reload is in progress; update generation checks keep
	// an older track's callback from being displayed.
	set_linessizes({});
	return generation;
}

static void openlyrics_metadata(DB_playItem_t *track, string &title, string &artist) {
	title.clear();
	artist.clear();
	deadbeef->pl_lock();
	const char *value = deadbeef->pl_find_meta(track, "title");
	if (value) {
		title = value;
	}
	value = deadbeef->pl_find_meta(track, "artist");
	if (value) {
		artist = value;
	}
	deadbeef->pl_unlock();
}

static void openlyrics_listener(DB_playItem_t *track, unsigned generation) {
	bool have_last_pos = false;
	double last_pos = 0.0;
	int scrub_cooldown_ms = 0;
	int not_playing_ms = 0;
	while (!death_signal.load() && listener_generation.load() == generation) {
		if (!is_playing(track)) {
			not_playing_ms += 5;
			if (not_playing_ms > 2000) {
				break;
			}
			nanosleep(&openlyrics_ts, nullptr);
			continue;
		}
		not_playing_ms = 0;
		if (deadbeef->get_output() && deadbeef->get_output()->state() == 2) {
			// Paused playback does not advance, but a seek still must reposition
			// the lyrics. Send only initial/changed snapshots, not a redraw every
			// 16 ms while the position remains unchanged.
			double pos = deadbeef->streamer_get_playpos();
			if (!have_last_pos || std::fabs(pos - last_pos) > 0.001) {
				last_pos = pos;
				have_last_pos = true;
				double duration = deadbeef->pl_get_item_duration(track);
				update_openlyrics_scroll(generation, pos, duration);
			}
			nanosleep(&openlyrics_ts, nullptr);
			continue;
		}

		double pos = deadbeef->streamer_get_playpos();
		if (!have_last_pos) {
			// The first playing sample is a position snapshot, not a seek. In
			// particular, a track started at 00:01 must not enter scrub cooldown.
			last_pos = pos;
			have_last_pos = true;
			double duration = deadbeef->pl_get_item_duration(track);
			update_openlyrics_scroll(generation, pos, duration);
			nanosleep(&openlyrics_ts, nullptr);
			continue;
		}
		double delta = pos - last_pos;
		if (delta < 0) {
			delta = -delta;
		}
		if (delta > 1.5) {
			scrub_cooldown_ms = 350;
			last_pos = pos;
			nanosleep(&openlyrics_ts, nullptr);
			continue;
		}
		last_pos = pos;
		if (scrub_cooldown_ms > 0) {
			scrub_cooldown_ms -= 5;
			nanosleep(&openlyrics_ts, nullptr);
			continue;
		}

		double duration = deadbeef->pl_get_item_duration(track);
		update_openlyrics_scroll(generation, pos, duration);
		nanosleep(&openlyrics_ts, nullptr);
	}
	deadbeef->pl_item_unref(track);
}

static void start_openlyrics_listener(DB_playItem_t *track, unsigned generation) {
	deadbeef->pl_item_ref(track);
	thread listener(openlyrics_listener, track, generation);
	listener.detach();
}

static void start_openlyrics_synced(DB_playItem_t *track, const string &lyrics, unsigned generation) {
	struct sync parsed = lyric2vector(lyrics);
	if (parsed.error || parsed.synclyrics.empty() || parsed.position.size() != parsed.synclyrics.size()) {
		// Keep the legacy parser's error display for malformed input.
		chopset_lyrics(track, lyrics, generation);
		return;
	}
	string title, artist;
	openlyrics_metadata(track, title, artist);
	set_openlyrics_synced(title, artist, parsed.synclyrics, parsed.position, generation);
	start_openlyrics_listener(track, generation);
}

static void start_openlyrics_unsynced(DB_playItem_t *track, const string &lyrics, unsigned generation) {
	string title, artist;
	openlyrics_metadata(track, title, artist);
	set_openlyrics_unsynced(title, artist, lyrics, generation);
	start_openlyrics_listener(track, generation);
}

// display_mutex is held by the caller. The generation has already been
// allocated and all older display/listener generations have been invalidated.
static void display_lyrics_locked(DB_playItem_t *track, const parsed_lyrics &lyrics, unsigned generation, unsigned update_generation) {
	// OpenLyrics begin and the legacy render callbacks own cancellation. Do
	// not queue another cancel here: with an OpenLyrics begin it could run
	// afterward and undo the new view.
	remember_current_lyrics(track, lyrics);
	if (lyrics.sync) {
		if (openlyrics_scroll_enabled()) {
			start_openlyrics_synced(track, lyrics.lyrics, generation);
		}
		else {
			chopset_lyrics(track, lyrics.lyrics, generation);
		}
	}
	else {
		if (openlyrics_scroll_enabled()) {
			start_openlyrics_unsynced(track, lyrics.lyrics, generation);
		}
		else {
			set_lyrics(track, "", "", lyrics.lyrics, "", false, -1, update_generation, generation);
		}
	}
	sync_or_unsync(lyrics.sync, generation, update_generation);
}

void display_lyrics(DB_playItem_t *track, const parsed_lyrics &lyrics, unsigned update_generation) {
	if (!track || !deadbeef) {
		return;
	}
	lock_guard<mutex> lock(display_mutex);
	if (death_signal.load() || !is_current_lyrics_update(update_generation)) {
		return;
	}

	// Allocate one token for the listener and every queued UI callback. A
	// newer display invalidates both, so stale worker/idle callbacks cannot
	// overwrite the new track or scroll mode.
	unsigned generation = ++listener_generation;
	display_lyrics_locked(track, lyrics, generation, update_generation);
}

void refresh_scroll_mode() {
	if (!deadbeef) {
		return;
	}
	scroll_mode_cache.store(deadbeef->conf_get_int("lyricbar.openlyrics_scroll", 0));
	DB_playItem_t *track = nullptr;
	string text;
	bool sync = false;
	lock_guard<mutex> display_lock(display_mutex);
	{
		lock_guard<mutex> lock(current_lyrics_mutex);
		if (!current_lyrics_track || current_lyrics_text.empty()) {
			return;
		}
		track = current_lyrics_track;
		deadbeef->pl_item_ref(track);
		text = current_lyrics_text;
		sync = current_lyrics_sync;
	}
	if (!is_playing(track)) {
		deadbeef->pl_item_unref(track);
		return;
	}

	// Serialize the snapshot and its replacement with ordinary displays. Do
	// not invalidate lyrics_update_generation here: a same-track reload may
	// still be in flight and must be allowed to install its newer text later.
	unsigned generation = ++listener_generation;
	set_linessizes({});
	display_lyrics_locked(track, parsed_lyrics{text, sync}, generation, lyrics_update_generation.load());
	deadbeef->pl_item_unref(track);
}

void refresh_scroll_mode_if_changed() {
	if (!deadbeef) {
		return;
	}
	int mode = deadbeef->conf_get_int("lyricbar.openlyrics_scroll", 0);
	if (scroll_mode_cache.load() != mode) {
		refresh_scroll_mode();
	}
}

//---------------------------------------------------------------------
//*********** /Functions to make scroll on sync lyrics. ***************
//---------------------------------------------------------------------


//---------------------------------------------------------------------
//************ Share functions of lyrics downloaders. *****************
//---------------------------------------------------------------------

//	Function to save lyrics to tag.
void save_meta_data(DB_playItem_t *playing_song, struct parsed_lyrics lyrics){

	deadbeef->pl_lock();
	const char *SYLT = deadbeef->pl_find_meta(playing_song, "SYLT");
	const char *LYRICS = deadbeef->pl_find_meta(playing_song, "LYRICS");
	const char *UNSYNCEDLYRICS = deadbeef->pl_find_meta(playing_song, "UNSYNCEDLYRICS");
	deadbeef->pl_unlock();

	// Be sure it's UTF-8.
	char *safe_lyrics = g_utf8_make_valid(lyrics.lyrics.c_str(), -1);

	if (lyrics.sync == true){	
		if (SYLT){
			deadbeef->pl_delete_meta(playing_song, "SYLT");
		}

		if (LYRICS){
			deadbeef->pl_delete_meta(playing_song, "LYRICS");
		}
		deadbeef->pl_add_meta(playing_song, "LYRICS", safe_lyrics);	
	}
	else{
		if (UNSYNCEDLYRICS){
			deadbeef->pl_delete_meta(playing_song, "UNSYNCEDLYRICS");
		}
		deadbeef->pl_add_meta(playing_song, "UNSYNCEDLYRICS", safe_lyrics);	
	}

	g_free(safe_lyrics);

	deadbeef->pl_lock(); 
	const char *dec = deadbeef->pl_find_meta_raw(playing_song, ":DECODER"); 
	char decoder_id[100];

	if (dec){
		strncpy(decoder_id, dec, sizeof(decoder_id));
	}
	int match = playing_song && dec;
	deadbeef->pl_unlock();

	if (match){
		DB_decoder_t *dec = NULL;
		DB_decoder_t **decoders = deadbeef->plug_get_decoder_list();

		for (int i = 0; decoders[i]; i++){

			if (!strcmp(decoders[i]->plugin.id, decoder_id)){
				dec = decoders[i];

				if (dec->write_metadata) {
					dec->write_metadata(playing_song);
				}
				break;
			}
		}
	}
}


// Function to encode characters to URL hexadecimal.
std::string urlencode(const std::string &s) {
    static const char hexachars[]= "0123456789abcdef";
    std::string converted;
    for(int i=0, ix=s.length(); i<ix; i++) {
        const char& c = s[i];
        if ( (c >= 'A' &&  c <= 'Z') || (c >= 'a' &&  c <= 'z') || (c >= '0' &&  c <= '9') || (c=='-' || c=='_' || c=='.' || c=='~')) {
            converted = converted + c;
        }
        else {
            converted = converted + '%';
            converted = converted + hexachars[(c&0xF0)>>4];
            converted = converted + hexachars[(c&0x0F)];
        }
    }
    return converted;
}

// Function to remove special characters.
string specialforplus(const char* text) {
	string counter = string(text);
	for(unsigned i = 0; i < counter.size(); i++)
    {
        if( (counter[i] < 'A' ||  counter[i] > 'Z') &&  (counter[i] < 'a' ||  counter[i] > 'z') &&  (counter[i] < '0' ||  counter[i] > '9')) {  
            counter[i] = '+';
		}
    }
    return counter;
}
// Function to remove replace substrings.
std::string replace_string(string subject, const string& search, const string& replace) {
    size_t pos = 0;
    while ((pos = subject.find(search, pos)) != string::npos) {
		subject.replace(pos, search.length(), replace);
		pos += replace.length();
    }
    return subject;
}

size_t WriteCallback(void *contents, size_t size, size_t nmemb, void *userp) {
    ((string*)userp)->append((char*)contents, size * nmemb);
    return size * nmemb;
}

// Function to split strings.
vector<string> split(string s, string delimiter) {
    size_t pos_start = 0, pos_end, delim_len = delimiter.length();
    string token;
    vector<string> res;

    while ((pos_end = s.find(delimiter, pos_start)) != string::npos) {
        token = s.substr (pos_start, pos_end - pos_start);
        pos_start = pos_end + delim_len;
        res.push_back (token);
    }
    res.push_back (s.substr (pos_start));
    return res;
}

// Function to parse webpages.
string text_downloader(curl_slist *slist, string url, string post) {
	CURL *curl_handle;
	curl_handle = curl_easy_init();
	string readBuffer = "";
	if (curl_handle) {	
		curl_easy_setopt(curl_handle, CURLOPT_NOPROGRESS, 0L);
		curl_easy_setopt(curl_handle, CURLOPT_XFERINFOFUNCTION,
						 [](void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
							 return death_signal.load() ? 1 : 0;
						 });
		curl_easy_setopt(curl_handle, CURLOPT_TIMEOUT, 600);
		curl_easy_setopt(curl_handle, CURLOPT_SSL_VERIFYPEER, 0);
		curl_easy_setopt(curl_handle, CURLOPT_SSL_VERIFYHOST, 0);
		curl_easy_setopt(curl_handle, CURLOPT_VERBOSE, 0);
		curl_easy_setopt(curl_handle, CURLOPT_HEADER, 0);
		curl_easy_setopt(curl_handle, CURLOPT_ENCODING, NULL);
		curl_easy_setopt(curl_handle, CURLOPT_FOLLOWLOCATION, false);
		curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, slist);
		if (post != ""){
			curl_easy_setopt(curl_handle, CURLOPT_CUSTOMREQUEST, "POST");
		    curl_easy_setopt(curl_handle, CURLOPT_POSTFIELDS, post.c_str());
		}
		else{
		    curl_easy_setopt(curl_handle, CURLOPT_CUSTOMREQUEST, "GET");
		}
		curl_easy_setopt(curl_handle, CURLOPT_URL, url.c_str());
		curl_easy_setopt(curl_handle, CURLOPT_WRITEFUNCTION, WriteCallback);
		curl_easy_setopt(curl_handle, CURLOPT_WRITEDATA, &readBuffer);
		curl_easy_perform(curl_handle);
		curl_easy_cleanup(curl_handle);
	}
	return readBuffer;
}

//---------------------------------------------------------------------
//************ /Share functions of lyrics downloaders. ****************
//---------------------------------------------------------------------

//inline string cached_filename(string artist, string title) {
//	return 0;
//}

extern "C"
bool is_cached(const char *artist, const char *title) {
	return false;
}

//---------------------------------------------------------------------
//****** Lyrics file location *****************************************
//---------------------------------------------------------------------

// Folder with lyrics files. Empty means "next to the audio file".
static string lyrics_folder() {
	const char *dir = deadbeef->conf_get_str_fast("lyricbar.lyrics_dir", "");
	return dir ? dir : "";
}

// File name pattern used inside lyricbar.lyrics_dir, foobar2000 style,
// e.g. "[%artist% - ][%title%]".
static string lyrics_filename_format() {
	const char *fmt = deadbeef->conf_get_str_fast("lyricbar.lyrics_filename_format", "[%artist% - ][%title%]");
	return (fmt && *fmt) ? fmt : "[%artist% - ][%title%]";
}

static string track_meta(DB_playItem_t *track, const char *key) {
	deadbeef->pl_lock();
	const char *value = deadbeef->pl_find_meta(track, key);
	string result = value ? value : "";
	deadbeef->pl_unlock();
	return result;
}

static string trim_spaces(string s) {
	size_t start = s.find_first_not_of(" \t");
	if (start == string::npos) {
		return "";
	}
	size_t end = s.find_last_not_of(" \t");
	return s.substr(start, end - start + 1);
}

// Replaces the characters foobar2000 replaces with '-' in lyrics file names,
// so that both players resolve the same files.
static string sanitize_lyrics_filename(string name) {
	static const char invalid[] = "/\\<>:\"|?*";
	for (size_t i = 0; i < name.size(); i++) {
		if (strchr(invalid, name[i])) {
			name[i] = '-';
		}
	}
	return trim_spaces(name);
}

// Expands %tag% tokens and [optional groups], the way foobar2000 does:
// a [group] is dropped when any %tag% inside it is empty, so
// "[%artist% - ][%title%]" gives "Artist - Title" or just "Title".
static string expand_lyrics_format(const string &format, DB_playItem_t *track, bool &missing) {
	missing = false;
	string out;
	size_t i = 0;
	while (i < format.size()) {
		char c = format[i];
		if (c == '[') {
			int depth = 1;
			string inner;
			size_t j = i + 1;
			while (j < format.size()) {
				if (format[j] == '[') {
					depth++;
				}
				else if (format[j] == ']') {
					depth--;
					if (depth == 0) {
						break;
					}
				}
				inner += format[j];
				j++;
			}
			bool inner_missing = false;
			string expanded = expand_lyrics_format(inner, track, inner_missing);
			if (!inner_missing && !expanded.empty()) {
				out += expanded;
			}
			i = (j < format.size()) ? j + 1 : j;
		}
		else if (c == '%') {
			size_t j = format.find('%', i + 1);
			if (j == string::npos) {
				out += format.substr(i);
				break;
			}
			string token = format.substr(i + 1, j - i - 1);
			if (token == "filename" || token == "filename_base") {
				string uri = track_meta(track, ":URI");
				size_t slash = uri.find_last_of('/');
				string base = (slash == string::npos) ? uri : uri.substr(slash + 1);
				if (token == "filename_base") {
					size_t dot = base.find_last_of('.');
					if (dot != string::npos) {
						base = base.substr(0, dot);
					}
				}
				if (base.empty()) {
					missing = true;
				}
				out += base;
			}
			else {
				string value = track_meta(track, token.c_str());
				if (value.empty()) {
					missing = true;
				}
				out += value;
			}
			i = j + 1;
		}
		else {
			out += c;
			i++;
		}
	}
	return out;
}

static string expand_lyrics_format(const string &format, DB_playItem_t *track) {
	bool missing = false;
	return expand_lyrics_format(format, track, missing);
}

// Path of the lyrics file next to the audio file (track path without extension).
static string sidecar_file_base_path(DB_playItem_t *track) {
	string uri = track_meta(track, ":URI");
	size_t dot = uri.find_last_of('.');
	if (dot != string::npos) {
		uri = uri.substr(0, dot);
	}
	return uri;
}

// Path of the lyrics file for the track, without the .lrc/.txt extension.
static string lyrics_base_path(DB_playItem_t *track) {
	string dir = lyrics_folder();
	if (!dir.empty()) {
		string name = sanitize_lyrics_filename(expand_lyrics_format(lyrics_filename_format(), track));
		if (!name.empty()) {
			while (dir.size() > 1 && dir[dir.size() - 1] == '/') {
				dir.erase(dir.size() - 1);
			}
			return dir + "/" + name;
		}
	}
	return sidecar_file_base_path(track);
}

static bool read_lyrics_file(const string &path, string &lyrics) {
	ifstream infile(path.c_str());
	if (!infile.is_open()) {
		return false;
	}
	string contents, line;
	while (getline(infile, line)) {
		contents += line + "\n";
	}
	// Empty/whitespace-only cache files are not lyrics. In particular, a
	// blank .lrc must not hide a valid .txt or prevent the online lookup.
	if (contents.find_first_not_of(" \t\r\n") == string::npos) {
		return false;
	}
	lyrics = std::move(contents);
	return true;
}

extern "C"
void ensure_lyrics_path_exists() {
	string dir = lyrics_folder();
	if (dir.empty()) {
		return;
	}
	std::error_code error;
	std::filesystem::create_directories(dir, error);
}

//---------------------------------------------------------------------
//****** Main: Try to get lyrics from Metadata,file,LrcLib. **********
//---------------------------------------------------------------------

struct parsed_lyrics get_lyrics_next_to_file(DB_playItem_t *track) {
	string lyrics;
	bool sync = false;

	// Try the configured lyrics folder first, then the file next to the track.
	string configured = lyrics_base_path(track);
	string sidecar = sidecar_file_base_path(track);
	vector<string> bases;
	if (!configured.empty()) {
		bases.push_back(configured);
	}
	if (!sidecar.empty() && sidecar != configured) {
		bases.push_back(sidecar);
	}

	for (size_t i = 0; i < bases.size(); i++) {
		if (read_lyrics_file(bases[i] + ".lrc", lyrics) || read_lyrics_file(bases[i] + ".txt", lyrics)) {
			break;
		}
	}

	if (lyrics.empty()) {
		return {"", false};
	}

	// Files cached by earlier versions may contain JSON-escaped quotes from
	// the downloader; unescape them so the display stays clean.
	lyrics = lyrics_text::unescape_quotes(lyrics);

	bool first_timestamped = false;
	int total_lines = 1;
	int timestamped_lines = 1;
	size_t pos = 0;
	while (pos < lyrics.size()) {
		size_t eol = lyrics.find('\n', pos);
		if (eol == string::npos) {
			eol = lyrics.size();
		}
		string line = lyrics.substr(pos, eol - pos);
		pos = eol + 1;

		if (line.length() > 4) {
			for (size_t i = 0; i + 6 < line.length(); i++) {
				if (line[i] == '[' && line[i + 3] == ':' && line[i + 6] == '.') {
					first_timestamped = true;
					timestamped_lines += 1;
				}
			}
		}
		if (first_timestamped == true) {
			total_lines += 1;
		}
	}
	if ((timestamped_lines * 100 / total_lines > 75) && (total_lines != 1)) {
		sync = true;
	}
	return {lyrics, sync};
}

struct parsed_lyrics get_lyrics_from_metadata(DB_playItem_t *track) {
	syncedlyrics = true;
	deadbeef->pl_lock();
	const char *lyrics = deadbeef->pl_find_meta(track, "lyrics")
							?: deadbeef->pl_find_meta(track, "SYLT");
	if (!lyrics) {
		syncedlyrics = false;
		lyrics = deadbeef->pl_find_meta(track, "unsynced lyrics")
	                  ?: deadbeef->pl_find_meta(track, "UNSYNCEDLYRICS");
		if (!lyrics) {
			lyrics = "";
		}
	}
	deadbeef->pl_unlock();
	string string_lyrics = lyrics;
	// Some providers return JSON-escaped quotes; unescape them so the
	// display does not show a backslash in front of every quotation mark.
	string_lyrics = lyrics_text::unescape_quotes(string_lyrics);
	return {string_lyrics, syncedlyrics};
}


void save_next_to_file(DB_playItem_t *track, struct parsed_lyrics lyrics) {
	string base = lyrics_base_path(track);
	if (base.empty()) {
		debug_out << "Unable to write lyrics file: no path for track\n";
		return;
	}

	size_t slash = base.find_last_of('/');
	if (slash != string::npos) {
		std::error_code error;
		std::filesystem::create_directories(base.substr(0, slash), error);
	}

	string path = base + ((lyrics.sync == true) ? ".lrc" : ".txt");
	ofstream outfile(path.c_str(), ios_base::trunc);//ios_base::app
	if (!outfile.is_open()) {
		debug_out << "Unable to write lyrics file " << path << "\n";
		return;
	}
	outfile << lyrics.lyrics << endl;
	outfile.close();
}

// Saves lyrics picked by the user (search/edit dialogs) to the location
// selected in the config dialog: "Save next to file" writes the lyrics file,
// anything else writes the ID tag.
void save_lyrics(DB_playItem_t *track, struct parsed_lyrics lyrics) {
	if (deadbeef->conf_get_int("save_method", 0) == 1) {
		save_next_to_file(track, lyrics);
	}
	else {
		save_meta_data(track, lyrics);
	}
}

//Sets track info if no lyrics founded.
void set_info(DB_playItem_t *track, unsigned update_generation, unsigned view_generation) {
	string info = "";
	deadbeef->pl_lock();
    int count  = deadbeef->pl_find_meta_int(track, "PLAY_COUNTER", -1);
	if (count == -1){
		count  = deadbeef->pl_find_meta_int(track, "play_count", -1);
	}
    const char *las  = deadbeef->pl_find_meta (track, "LAST_PLAYED");
    const char *firs  = deadbeef->pl_find_meta (track, "FIRST_PLAYED");
    const char *publisher = deadbeef->pl_find_meta (track, "PUBLISHER");
    const char *media = deadbeef->pl_find_meta (track, "MEDIA TYPE");
    const char *catalog_number = deadbeef->pl_find_meta (track, "CATALOGNUMBER");
    const char *release_country = deadbeef->pl_find_meta (track, "MUSICBRAINZ ALBUM RELEASE COUNTRY");
    const char *original_date = deadbeef->pl_find_meta (track, "ORIGINAL_RELEASE_TIME");
    const char *genre = deadbeef->pl_find_meta (track, "GENRE");
    
    
    
    //INVOLVED_PEOPLE_LIST and GENRE are a little more tricky to retrieve.
    DB_metaInfo_t *involved_people_meta = deadbeef->pl_meta_for_key (track, "InvolvedPeople");
    deadbeef->pl_unlock();
    
    deadbeef->pl_lock();
	int playcount = deadbeef->playqueue_get_count();
	deadbeef->pl_unlock();
	
	int bitrate = deadbeef->streamer_get_apx_bitrate();
    
    void *involved_buffer = malloc(100000);
    char *p2 = (char *)involved_buffer;
    *p2 = 0;
    size_t buffer_size = 100000;
    const char *involved_people = NULL;

    if (involved_people_meta != NULL) {
        size_t value_size = involved_people_meta->valuesize;
        if (value_size > buffer_size - 1) {
            value_size = buffer_size - 1;
        }
        memcpy(p2, involved_people_meta->value, value_size);
        char *p = p2;
        for (size_t i = 0; i <= value_size; i++, p++) {
            if (*p == 0) {
                *p = '\n';
            }
        }
        p2[value_size] = 0;
        involved_people = p2;
    }
    
	info.append("\n \n");

	if (count == -1){
		count = 0;
	}
	
	if (count == 1){
		info.append(_("Listened once"));
		info.append(" \n \n");
	}
	else {
			info.append(_("Listened "));
			info.append(to_string(count));
			info.append(_(" times"));
			info.append("\n \n");
	}

	if (firs != NULL) {
		string first = firs;	
		info.append(_("For the first time "));
		info.append(first.substr(0,10));
		info.append("\n");
		info.append(_("at "));
		info.append(first.substr(11, first.length() -1));
		info.append("\n \n");
	}
	else{
		info.append(_("Never listened before"));
		info.append("\n \n");
	}

	if (las != NULL) {
		string last = las;
		info.append(_("For the last time the "));
		info.append(last.substr(0,10));
		info.append("\n");
		info.append(_("at "));
		info.append( last.substr(11, last.length() -1));
		info.append("\n \n");
	}


	info.append("Bitrate: ");
	if (bitrate >= 0) {
		info.append(to_string(bitrate));
		info.append(" kbps\n \n");
	}
	else {
		info.append(_("Unknown"));
		info.append("\n \n");
	}
	if (playcount == 1){
		info.append(_("There is one file in line"));
		info.append("\n \n");
	}
	else{
		info.append(_("There are "));
		info.append(to_string(playcount));
		info.append(_(" files in line"));
		info.append("\n \n");
	}
	
	if (publisher != NULL) {
	    info.append(_("Publisher: "));
	    info.append(publisher);
	    info.append("\n \n");
	}
	
	if (media != NULL && catalog_number != NULL && release_country != NULL) {
	    info.append(media);
	    info.append(" - ");
	    info.append(catalog_number);
	    info.append(" - ");
	    info.append(release_country);
	    info.append("\n \n");
	}
	
	if (original_date != NULL) {
	    info.append(_("Released date: "));
	    info.append(original_date);
	    info.append("\n \n");
	}

	if (genre != NULL) {
	    info.append(_("Genre: "));
	    info.append(genre);
	    info.append("\n \n");
	}

	if (involved_people != NULL) {
	    info.append(_("Creators:"));
	    info.append("\n");
	    vector<string> involved = split(involved_people, " / ");
	    if (involved.size() == 1){
	        involved = split(involved[0], "\n");
	    }
	    if (involved.size() > 1){
	        for(unsigned int i = 0; i < involved.size(); i+=1) {
	            info.append(involved[i]);
	    	    if (i % 2 == 0){
	                info.append(" - ");
	            }
	            else {
	                info.append("\n");
	            }       
	        }
	    }
	    else{
	        info.append(involved[0]);
	    }
	    info.append("\n");
	}

	set_lyrics(track, info, "",  "", "", false, -1, update_generation, view_generation);
	sync_or_unsync(false, view_generation, update_generation);
}

//Main function:
void update_lyrics(void *ctx_ptr) {
	auto *ctx = static_cast<lyrics_update_ctx *>(ctx_ptr);
	DB_playItem_t *track = ctx ? ctx->track : nullptr;
	unsigned generation = ctx ? ctx->generation : 0;
	if (!track) {
		return;
	}
	auto stale = [generation, track]() {
		return !is_current_lyrics_update(generation) || !is_playing(track) || death_signal.load();
	};

	unsigned view_generation = prepare_lyrics_update(generation);
	if (!view_generation) {
		return;
	}
	struct parsed_lyrics meta_lyrics = get_lyrics_from_metadata(track);
	if (stale()) return;
	if (meta_lyrics.lyrics != "") {
		display_lyrics(track, meta_lyrics, generation);
		return;
	}

	const char *artist;
	const char *title;
	{
		deadbeef->pl_lock();
		artist = deadbeef->pl_find_meta(track, "artist") ?: _("Unknown Artist");
		title  = deadbeef->pl_find_meta(track, "title") ?: _("Unknown Title");
		deadbeef->pl_unlock();
	}


	if (artist && title) {
		struct parsed_lyrics cached_lyrics = get_lyrics_next_to_file(track);
		if (stale()) return;

		if (cached_lyrics.lyrics != "") {
			display_lyrics(track, cached_lyrics, generation);
			return;
		}
	}
	if (stale()) return;
	set_lyrics(track, "", "", _("Loading..."), "", false, -1, generation, view_generation);
	sync_or_unsync(false, view_generation, generation);

//	 No lyrics in the tag or cache; try to get some and cache if succeeded.
//	Search for lyrics on LRCLIB:
    if (deadbeef->conf_get_int("lyricbar.autosearch.enable", 1)){
    	struct parsed_lyrics lrclib_lyrics = {"",false};
    	lrclib_lyrics = lrclib(string(title), string(artist), "");
    	if (stale()) return;
    	if (lrclib_lyrics.lyrics != "") {
			display_lyrics(track, lrclib_lyrics, generation);
	    	
	    	if (deadbeef->conf_get_int("save_method", 0) == 0){
	    		save_meta_data(track, lrclib_lyrics);
	    	}
	    	else if (deadbeef->conf_get_int("save_method", 0) == 1){
	    	    save_next_to_file(track, lrclib_lyrics);
	    	}
	    	
	    	return;
    	}
    }
	if (stale()) return;
//	If no lyrics founded in any site, show track info:
	set_info(track, generation, view_generation);
}

//---------------------------------------------------------------------
//****** /Main: Try to get lyrics from Metadata,file,LRCLIB. *********
//---------------------------------------------------------------------


/**
 * Creates the directory tree.
 * @param name the directory path, including trailing slash
 * @return 0 on success; errno after mkdir call if something went wrong
 */

int mkpath(const string &name, mode_t mode) {
	string dir;
	size_t pos = 0;
	while ((pos = name.find_first_of('/', pos)) != string::npos){
		dir = name.substr(0, pos++);
		if (dir.empty())
			continue; // ignore the leading slash
		if (mkdir(dir.c_str(), mode) && errno != EEXIST)
			return errno;
	}
	return 0;
}

int remove_from_cache_action(DB_plugin_action_t *, ddb_action_context_t ctx) {
    bindtextdomain("deadbeef-lyricbar", "gettext");
    textdomain("deadbeef-lyricbar");
  
	if (ctx == DDB_ACTION_CTX_SELECTION) {
		deadbeef->pl_lock();
		ddb_playlist_t *playlist = deadbeef->plt_get_curr();
		if (playlist) {
			DB_playItem_t *current = deadbeef->plt_get_first(playlist, PL_MAIN);
			while (current) {
//				if (deadbeef->pl_is_selected (current)) {
//					const char *artist = deadbeef->pl_find_meta(current, "artist");
//					const char *title  = deadbeef->pl_find_meta(current, "title");
//					if (is_cached(artist, title)){
//						remove(cached_filename(artist, title).c_str());
//					}
//				}
				DB_playItem_t *next = deadbeef->pl_get_next(current, PL_MAIN);
				deadbeef->pl_unlock();
				deadbeef->pl_item_unref(current);
				current = next;
			}
			deadbeef->plt_unref(playlist);
		}
	}
	return 0;
}
