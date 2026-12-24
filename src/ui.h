#pragma once
#ifndef LYRICBAR_UI_H
#define LYRICBAR_UI_H

#include <gtk/gtk.h>
#include <deadbeef/deadbeef.h>

#include "utils.h"

#ifdef __cplusplus

#include <string>
#include <vector>


using namespace std;

bool isValidHexaCode(string str);

void set_lyrics(DB_playItem_t *track, string past, string present, string future, string padding, bool synced = false, int presentpos = -1, unsigned update_generation = 0, unsigned view_generation = 0);

void sync_or_unsync(bool syncedlyrics, unsigned generation = 0, unsigned update_generation = 0);

vector<int> sizelines(DB_playItem_t *track, string lyrics);

void request_sizelines(DB_playItem_t *track, string lyrics, unsigned generation = 0);

void set_openlyrics_synced(const string &title, const string &artist,
                           const vector<string> &lines, const vector<double> &timestamps,
                           unsigned generation);
void set_openlyrics_unsynced(const string &title, const string &artist,
                             const string &text, unsigned generation);
void update_openlyrics_scroll(unsigned generation, double position, double duration);
void cancel_openlyrics_ui(unsigned generation);

void get_tags();
void refresh_openlyrics_animation();

extern "C" {
#endif

GtkWidget *construct_lyricbar();
GtkWidget *lyricbar_get_text_view();

int message_handler(struct ddb_gtkui_widget_s *, uint32_t id, uintptr_t ctx, uint32_t, uint32_t);

void lyricbar_destroy();

#ifdef __cplusplus
}
#endif

#endif // LYRICBAR_UI_H
