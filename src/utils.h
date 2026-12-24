#pragma once
#ifndef LYRICBAR_UTILS_H
#define LYRICBAR_UTILS_H

#include <deadbeef/deadbeef.h>
#include <curl/curl.h>


#include "main.h"
#include "ui.h"

#ifndef __cplusplus
#include <stdbool.h>
#else

#include <string>
#include <vector>
#include <atomic>

using namespace std;

extern std::atomic<bool> death_signal;

struct id3v2_tag {
	DB_id3v2_tag_t tag{};
	~id3v2_tag() { deadbeef->junk_id3v2_free(&tag); }
};

struct parsed_lyrics{
	std::string lyrics;
	bool sync;
};

struct sync{
	vector<string> synclyrics;
	vector<double> position;
	bool error = false;
};

struct sync_view{
	vector<string_view> synclyrics;
	vector<double> position;
};

struct chopped{
	string past;
	string present;
	string future;
};

// Per-line heights of the currently displayed lyrics. They are filled on the
// GTK main thread by request_sizelines() (see ui.h) and read by the scrolling
// thread, so access goes through these mutex-protected helpers.
void set_linessizes(vector<int> sizes);
vector<int> get_linessizes();

// Number of lyric lines that fit between the header and the vertical target,
// measured from live geometry on the main thread (see remeasure_tick in
// ui.cpp); the scrolling handler keeps exactly this many lines above the
// highlight, so wrapped lines no longer push it down over a long song.

// Height in pixels of one padding (tagSmall) line, calibrated on the main thread.
int get_tiny_h();

string specialforplus(const char* text);

string urlencode(const string &s);

bool is_playing(DB_playItem_t *track);
bool openlyrics_scroll_enabled();
void refresh_scroll_mode();
void refresh_scroll_mode_if_changed();
void display_lyrics(DB_playItem_t *track, const parsed_lyrics &lyrics, unsigned update_generation);

struct lyrics_update_ctx {
	DB_playItem_t *track;
	unsigned generation;
};

unsigned next_lyrics_update_generation();
bool is_current_lyrics_update(unsigned generation);
bool is_listener_generation_current(unsigned generation);
unsigned current_listener_generation();
void cancel_all_lyrics_updates();

void update_lyrics(void *ctx);

void cancel_synced_lyrics_listener();
void reset_synced_scroll_state();

struct parsed_lyrics get_lyrics_from_metadata(DB_playItem_t *track);

void save_meta_data(DB_playItem_t *playing_song, struct parsed_lyrics lyrics);

void save_lyrics(DB_playItem_t *track, struct parsed_lyrics lyrics);

int mkpath(const std::string &name, mode_t mode);

string replace_string(std::string subject, const std::string& search, const std::string& replace);

vector<string> split(string s, string delimiter);

size_t WriteCallback(void *contents, size_t size, size_t nmemb, void *userp);

string text_downloader(curl_slist *slist, string url, string post);

extern "C" {
#endif // __cplusplus
int remove_from_cache_action(DB_plugin_action_t *, ddb_action_context_t ctx);
bool is_cached(const char *artist, const char *title);
void ensure_lyrics_path_exists();

#ifdef __cplusplus
}
#endif

#endif // LYRICBAR_UTILS_H
