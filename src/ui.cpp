#include "ui.h"
#include "debug.h"
#include "gettext.h"
#include "utils.h"
#include <deadbeef/deadbeef.h>
#include <atomic>

// Buffer line of the highlighted lyric line, refreshed by apply_lyrics() on
// the main thread; remeasure_tick() walks up from it over live geometry to
// publish how many past lines fit above the target.
static int g_present_line = -1;
static int g_presentpos_pub = -1;
static std::atomic<int> g_tiny_h{1};

int get_tiny_h() {
	return g_tiny_h.load();
}
static gboolean remeasure_tick(gpointer);

#include <vector>
#include <regex>
#include <gtkmm.h>
#include <time.h>
#include <string>
#include <functional>
#include <memory>
#include <mutex>
#include <algorithm>
#include <cmath>

using namespace std;
using namespace Gtk;
using namespace Glib;

struct linessizes{
	int titlesize;
	int artistsize;
	int newlinesize;
};

static DB_playItem_t *last = nullptr;
static std::mutex last_mutex;

// TODO: eliminate all the global objects, as their initialization is not well defined
	
static TextView *lyricView;
static ScrolledWindow *lyricbar;
static Box *lyricbar_container;
static Label *openlyrics_title_label;
static Label *openlyrics_artist_label;
static RefPtr<TextBuffer> refBuffer;
static RefPtr<TextTag> tagItalic, tagBold, tagLarge, tagCenter, tagSmall, tagForegroundColorHighlight,tagForegroundColorRegular, tagLeftmargin, tagRightmargin, tagRegular;
static RefPtr<TextTag> tagForegroundColorPast;
static vector<RefPtr<TextTag>> tagsTitle, tagsArtist, tagsSyncline, tagsNosyncline, tagsPast, tagPadding;

namespace {
struct OpenLyricsViewState {
	unsigned generation = 0;
	bool synced = false;
	string title;
	string artist;
	string unsynced_text;
	vector<string> lines;
	vector<double> timestamps;
	vector<int> line_numbers;
	vector<int> measured_y;
	vector<int> measured_height;
	vector<int> line_offsets;
	vector<int> line_end_offsets;
	bool geometry_ready = false;
	int active_line = -1;
	int first_line = 0;
	int last_line = 0;
	int padding_probe_line = -1;
	int top_padding_lines = 0;
	int bottom_padding_lines = 0;
	bool padding_configured = false;
	int padding_viewport = 0;
	int padding_width = 0;
	int padding_target = 0;
	int padding_line_height = 0;
	bool have_playback = false;
	double position = 0.0;
	double duration = 0.0;
	double manual_offset = 0.0;
	double last_auto_value = 0.0;
	guint measure_source = 0;
	int measure_attempts = 0;
};

struct OpenLyricsScrollSnapshot {
	unsigned generation = 0;
	double position = 0.0;
	double duration = 0.0;
};

OpenLyricsViewState openlyrics_view;
std::atomic<bool> openlyrics_active{false};
bool openlyrics_setting_adjustment = false;
std::mutex openlyrics_scroll_mutex;
OpenLyricsScrollSnapshot openlyrics_scroll_latest;
bool openlyrics_scroll_idle_pending = false;

}

static void build_openlyrics_buffer(int active_line, bool remeasure = true);
static bool update_openlyrics_highlight(int active_line);
static bool position_openlyrics_view();
static bool update_openlyrics_padding();
static void schedule_openlyrics_measure();
static void cancel_openlyrics_ui_now(bool reset_adjustment = false);
static void update_openlyrics_header();
static void on_openlyrics_adjustment_changed(GtkAdjustment *adjustment, gpointer data);
static void drain_openlyrics_scroll_update();
static guint sizes_source = 0;
static unsigned sizes_generation = 0;
static unsigned legacy_view_generation = 0;

bool isValidHexaCode(string str) {
    regex hexaCode("^#([a-fA-F0-9]{6}|[a-fA-F0-9]{3})$");
    return regex_match(str, hexaCode);
}

static void check_playing_track(bool force = false);

static void apply_lyrics(DB_playItem_t *track, string past, string present, string future, string padding, bool synced = false, int presentpos = -1);

// Runs fn on the GTK main thread. GTK3 is not thread-safe and glibmm's
// signal_idle() must not be called from other threads either, so worker
// threads marshal every widget access through GLib's thread-safe idle source.
// Queued GTK callbacks may outlive the worker that queued them. Keep a track
// reference until the idle callback has run (including early-return paths).
static std::shared_ptr<DB_playItem_t> retain_track(DB_playItem_t *track) {
	if (!track || !deadbeef) {
		return {};
	}
	deadbeef->pl_item_ref(track);
	return std::shared_ptr<DB_playItem_t>(track, [](DB_playItem_t *item) {
		if (item && deadbeef) {
			deadbeef->pl_item_unref(item);
		}
	});
}

template <typename F>
static void run_on_main_thread(F fn) {
	auto *call = new std::function<void()>(std::move(fn));
	g_idle_add([](gpointer data) -> gboolean {
		auto *f = static_cast<std::function<void()>*>(data);
		(*f)();
		delete f;
		return G_SOURCE_REMOVE;
	}, call);
}

// OpenLyrics uses a different buffer layout from the legacy three-part
// past/present/future renderer. Keep its state separate so switching modes
// never mixes line numbers or geometry from the two layouts.
static void cancel_openlyrics_ui_now(bool reset_adjustment) {
	bool was_active = openlyrics_active.exchange(false);
	if (openlyrics_view.measure_source != 0) {
		g_source_remove(openlyrics_view.measure_source);
		openlyrics_view.measure_source = 0;
	}
	// Legacy updates also call this cleanup. Do not collapse their GTK
	// adjustment unless an OpenLyrics view is actually being replaced.
	if (!was_active && !reset_adjustment) {
		return;
	}
	if (openlyrics_title_label) {
		openlyrics_title_label->hide();
	}
	if (openlyrics_artist_label) {
		openlyrics_artist_label->hide();
	}
	openlyrics_view = OpenLyricsViewState{};
	openlyrics_setting_adjustment = false;
	if (lyricView) {
		RefPtr<Adjustment> adjustment = lyricView->get_vadjustment();
		if (adjustment) {
			openlyrics_setting_adjustment = true;
			adjustment->set_lower(0);
			adjustment->set_upper(std::max(1.0, adjustment->get_page_size()));
			openlyrics_setting_adjustment = false;
		}
	}
}

static bool openlyrics_line_range(int line_number, int &y, int &height) {
	if (!lyricView || !refBuffer || line_number < 0 ||
		line_number >= refBuffer->get_line_count()) {
		return false;
	}
	if (line_number < static_cast<int>(openlyrics_view.measured_y.size()) &&
		line_number < static_cast<int>(openlyrics_view.measured_height.size())) {
		y = openlyrics_view.measured_y[line_number];
		height = openlyrics_view.measured_height[line_number];
		return height > 0;
	}
	TextBuffer::iterator iter = refBuffer->get_iter_at_line(line_number);
	lyricView->get_line_yrange(iter, y, height);
	return height > 0;
}

static bool measure_openlyrics_buffer() {
	if (!lyricView || !refBuffer) {
		return false;
	}
	int count = refBuffer->get_line_count();
	vector<int> ys(count, 0), heights(count, 0);
	RefPtr<Adjustment> adjustment = lyricView->get_vadjustment();
	double old_value = adjustment ? adjustment->get_value() : 0.0;
	bool old_setting = openlyrics_setting_adjustment;
	openlyrics_setting_adjustment = true;
	if (adjustment) {
		g_signal_handlers_block_by_func(adjustment->gobj(),
			reinterpret_cast<gpointer>(G_CALLBACK(on_openlyrics_adjustment_changed)), nullptr);
	}
	for (int line = 0; line < count; ++line) {
		TextBuffer::iterator iter = refBuffer->get_iter_at_line(line);
		// Doing this in one main-thread turn lays out offscreen lines without
		// allowing the smooth-scroll animation to advance between lines.
		gtk_text_view_scroll_to_iter(lyricView->gobj(), iter.gobj(),
			0.0, FALSE, 0.0, 0.0);
		lyricView->get_line_yrange(iter, ys[line], heights[line]);
	}
	if (adjustment) {
		adjustment->set_value(old_value);
		g_signal_handlers_unblock_by_func(adjustment->gobj(),
			reinterpret_cast<gpointer>(G_CALLBACK(on_openlyrics_adjustment_changed)), nullptr);
		openlyrics_view.last_auto_value = adjustment->get_value();
	}
	openlyrics_setting_adjustment = old_setting;

	// A text view can report zero for lines that have not been laid out yet.
	// Do not turn those into a permanent, possibly incorrect fallback height:
	// leave the cache empty and let the measurement tick retry.
	for (int height : heights) {
		if (height <= 0) {
			openlyrics_view.measured_y.clear();
			openlyrics_view.measured_height.clear();
			return false;
		}
	}
	openlyrics_view.measured_y = std::move(ys);
	openlyrics_view.measured_height = std::move(heights);
	return true;
}

// Vertical anchor for the focused lyric line, shared by the scroll position
// and the blank-line padding. The pixel offset is OpenLyrics-only; legacy
// mode keeps using the percentage alone.
static int openlyrics_anchor_target(int viewport_height) {
	int percent = deadbeef ? deadbeef->conf_get_int("lyricbar.vpostion", 50) : 50;
	int offset = deadbeef ? deadbeef->conf_get_int("lyricbar.openlyrics_voffset", 0) : 0;
	offset = std::max(-500, std::min(500, offset));
	return std::max(0, viewport_height * percent / 100 + offset);
}

static bool openlyrics_set_position(double buffer_y) {
	if (!lyricView || !lyricbar || !refBuffer || !std::isfinite(buffer_y)) {
		return false;
	}
	int viewport_height = lyricView->get_allocation().get_height();
	if (viewport_height <= 0) {
		viewport_height = lyricbar->get_allocation().get_height();
	}
	if (viewport_height <= 0) {
		return false;
	}
	RefPtr<Adjustment> adjustment = lyricView->get_vadjustment();
	if (!adjustment) {
		return false;
	}
	double page_size = adjustment->get_page_size();
	if (page_size <= 0) {
		page_size = viewport_height;
	}

	// The buffer contains measured blank-line padding at both ends. GTK text
	// views must never receive a negative y offset, so use only their natural
	// nonnegative adjustment range here.
	int last_y = 0, last_height = 0;
	if (!openlyrics_line_range(refBuffer->get_line_count() - 1, last_y, last_height)) {
		return false;
	}
	double natural_upper = last_y + last_height + lyricView->get_bottom_margin();
	int target = openlyrics_anchor_target(viewport_height);
	double desired = buffer_y - target + openlyrics_view.manual_offset;
	if (!std::isfinite(desired)) {
		return false;
	}
	double lower = 0.0;
	double maximum = std::max(lower, natural_upper - page_size);
	double value = std::max(lower, std::min(desired, maximum));
	// set_value() also emits value-changed. Mark programmatic changes so a
	// manual scroll offset is not mistaken for one of our own updates.
	openlyrics_setting_adjustment = true;
	adjustment->set_lower(lower);
	adjustment->set_upper(natural_upper);
	adjustment->set_value(value);
	openlyrics_view.last_auto_value = adjustment->get_value();
	openlyrics_setting_adjustment = false;
	return true;
}

static int openlyrics_find_active_line(double position) {
	const vector<double> &timestamps = openlyrics_view.timestamps;
	if (timestamps.empty()) {
		return -1;
	}
	int active = -1;
	while (active + 1 < static_cast<int>(timestamps.size()) &&
		position >= timestamps[active + 1]) {
		++active;
	}
	return active;
}

static double openlyrics_transition_seconds() {
	int speed = deadbeef ? deadbeef->conf_get_int("lyricbar.openlyrics_animation_speed", 100) : 100;
	speed = std::max(1, std::min(500, speed));
	// 100% preserves OpenLyrics' original 500 ms interpolation window.
	return 0.5 * 100.0 / speed;
}

static bool position_openlyrics_view() {
	if (!openlyrics_active.load() || !lyricView || !lyricbar || !refBuffer ||
		!openlyrics_view.have_playback || !openlyrics_view.geometry_ready) {
		return false;
	}

	if (openlyrics_view.synced) {
		if (openlyrics_view.lines.empty()) {
			return openlyrics_set_position(0);
		}
		if (openlyrics_view.line_numbers.size() != openlyrics_view.lines.size()) {
			return false;
		}
		int active = openlyrics_find_active_line(openlyrics_view.position);
		if (active != openlyrics_view.active_line &&
			!update_openlyrics_highlight(active)) {
			return false;
		}
		if (active < 0) {
			int y = 0, height = 0;
			if (!openlyrics_line_range(openlyrics_view.line_numbers.front(), y, height)) {
				return false;
			}
			return openlyrics_set_position(y);
		}

		int y = 0, height = 0;
		if (!openlyrics_line_range(openlyrics_view.line_numbers[active], y, height)) {
			return false;
		}
		double factor = 0.0;
		if (active + 1 < static_cast<int>(openlyrics_view.timestamps.size())) {
			double next = openlyrics_view.timestamps[active + 1];
			double start = std::max(openlyrics_view.timestamps[active], next - openlyrics_transition_seconds());
			if (next > start) {
				factor = (openlyrics_view.position - start) / (next - start);
				factor = std::max(0.0, std::min(1.0, factor));
			}
		}
		return openlyrics_set_position(y + height * factor);
	}

	// Unsynced lyrics use the same track-fraction model as OpenLyrics:
	// interpolate between the first and last lines of the full buffer.
	int first_y = 0, first_height = 0, last_y = 0, last_height = 0;
	if (!openlyrics_line_range(openlyrics_view.first_line, first_y, first_height) ||
		!openlyrics_line_range(openlyrics_view.last_line, last_y, last_height)) {
		return false;
	}
	double fraction = 0.0;
	if (openlyrics_view.duration > 0.0) {
		fraction = openlyrics_view.position / openlyrics_view.duration;
		fraction = std::max(0.0, std::min(1.0, fraction));
	}
	double distance = std::max(0.0, static_cast<double>(last_y - first_y));
	return openlyrics_set_position(first_y + distance * fraction);
}

// Called by the configuration dialog on the GTK main thread. Reuse the
// current buffer and cached lyrics; changing animation speed must not start
// another lyrics search or invalidate the current track generation.
void refresh_openlyrics_animation() {
	if (!openlyrics_active.load() || !lyricView || !lyricbar || !refBuffer) {
		return;
	}
	if (!update_openlyrics_padding() || !position_openlyrics_view()) {
		schedule_openlyrics_measure();
	}
}

static bool update_openlyrics_padding() {
	if (!openlyrics_active.load() || !lyricView || !lyricbar || !refBuffer) {
		return false;
	}
	int viewport = lyricView->get_allocation().get_height();
	if (viewport <= 0) {
		viewport = lyricbar->get_allocation().get_height();
	}
	if (viewport <= 0) {
		return false;
	}
	int target = openlyrics_anchor_target(viewport);
	int width = lyricView->get_allocation().get_width();
	if (openlyrics_view.measured_y.size() != static_cast<size_t>(refBuffer->get_line_count()) ||
		openlyrics_view.measured_height.size() != static_cast<size_t>(refBuffer->get_line_count())) {
		if (!measure_openlyrics_buffer()) {
			return false;
		}
	}
	int probe_y = 0, probe_height = 0;
	if (!openlyrics_line_range(openlyrics_view.padding_probe_line, probe_y, probe_height) ||
		probe_height <= 0) {
		return false;
	}

	if (openlyrics_view.padding_configured &&
		openlyrics_view.padding_viewport == viewport &&
		openlyrics_view.padding_width == width &&
		openlyrics_view.padding_target == target &&
		openlyrics_view.padding_line_height == probe_height) {
		openlyrics_view.geometry_ready = true;
		return true;
	}
	if (openlyrics_view.padding_configured) {
		// Font, anchor, or viewport geometry changed. Start with unpadded
		// content and measure the required padding again.
		openlyrics_view.top_padding_lines = 0;
		openlyrics_view.bottom_padding_lines = 0;
		openlyrics_view.padding_configured = false;
		build_openlyrics_buffer(openlyrics_view.active_line);
		return false;
	}
	if (openlyrics_view.synced && openlyrics_view.lines.empty()) {
		openlyrics_view.padding_configured = true;
		openlyrics_view.padding_viewport = viewport;
		openlyrics_view.padding_width = width;
		openlyrics_view.padding_target = target;
		openlyrics_view.padding_line_height = probe_height;
		openlyrics_view.geometry_ready = true;
		return true;
	}

	int first_buffer_line = openlyrics_view.synced ?
		(openlyrics_view.line_numbers.empty() ? -1 : openlyrics_view.line_numbers.front()) :
		openlyrics_view.first_line;
	int last_buffer_line = openlyrics_view.synced ?
		(openlyrics_view.line_numbers.empty() ? -1 : openlyrics_view.line_numbers.back()) :
		openlyrics_view.last_line;
	int first_y = 0, first_height = 0, last_y = 0, last_height = 0;
	if (!openlyrics_line_range(first_buffer_line, first_y, first_height) ||
		!openlyrics_line_range(last_buffer_line, last_y, last_height)) {
		return false;
	}
	int natural_y = 0, natural_height = 0;
	if (!openlyrics_line_range(refBuffer->get_line_count() - 1, natural_y, natural_height)) {
		return false;
	}
	double natural_upper = std::max(static_cast<double>(viewport),
		static_cast<double>(natural_y + natural_height + lyricView->get_bottom_margin()));
	double maximum = std::max(0.0, natural_upper - viewport);
	int line_height = probe_height;
	// Add blank lines above the first lyric so it can reach the vertical
	// anchor without a negative GTK adjustment. The fixed OpenLyrics header
	// is outside this buffer, so this padding cannot hide the song metadata.
	int top_add = static_cast<int>(std::ceil(
		std::max(0.0, static_cast<double>(target - first_y)) / line_height));
	// Include one line of transition height so the last synced line can also
	// reach the anchor while moving toward the next timestamp.
	double desired_last = last_y + line_height - target;
	int bottom_add = static_cast<int>(std::ceil(
		std::max(0.0, desired_last - maximum) / line_height));
	if (top_add > 0 || bottom_add > 0) {
		openlyrics_view.top_padding_lines += top_add;
		openlyrics_view.bottom_padding_lines += bottom_add;
		build_openlyrics_buffer(openlyrics_view.active_line);
		return false;
	}
	openlyrics_view.padding_configured = true;
	openlyrics_view.padding_viewport = viewport;
	openlyrics_view.padding_width = width;
	openlyrics_view.padding_target = target;
	openlyrics_view.padding_line_height = probe_height;
	openlyrics_view.geometry_ready = true;
	return true;
}

// Change only the highlight tags at a synced-line boundary. Erasing and
// reinserting the whole buffer here resets GTK's layout and makes the sheet
// jump before the next measurement callback runs.
static bool update_openlyrics_highlight(int active_line) {
	if (!refBuffer || !lyricView ||
		openlyrics_view.line_offsets.size() != openlyrics_view.lines.size() ||
		openlyrics_view.line_end_offsets.size() != openlyrics_view.lines.size()) {
		return false;
	}
	if (active_line >= static_cast<int>(openlyrics_view.lines.size())) {
		active_line = static_cast<int>(openlyrics_view.lines.size()) - 1;
	}

	RefPtr<Adjustment> adjustment = lyricView->get_vadjustment();
	double saved_value = adjustment ? adjustment->get_value() : openlyrics_view.last_auto_value;
	bool old_setting = openlyrics_setting_adjustment;
	openlyrics_setting_adjustment = true;
	openlyrics_view.geometry_ready = false;
	openlyrics_view.active_line = active_line;
	if (adjustment) {
		g_signal_handlers_block_by_func(adjustment->gobj(),
			reinterpret_cast<gpointer>(G_CALLBACK(on_openlyrics_adjustment_changed)), nullptr);
	}

	for (size_t i = 0; i < openlyrics_view.lines.size(); ++i) {
		TextBuffer::iterator start = refBuffer->get_iter_at_offset(openlyrics_view.line_offsets[i]);
		TextBuffer::iterator end = refBuffer->get_iter_at_offset(openlyrics_view.line_end_offsets[i]);
		refBuffer->remove_all_tags(start, end);
		const vector<RefPtr<TextTag>> *tags = &tagsNosyncline;
		if (active_line >= 0 && i < static_cast<size_t>(active_line)) {
			tags = &tagsPast;
		}
		else if (active_line >= 0 && i == static_cast<size_t>(active_line)) {
			tags = &tagsSyncline;
		}
		for (const auto &tag : *tags) {
			refBuffer->apply_tag(tag, start, end);
		}
	}

	if (adjustment) {
		adjustment->set_value(saved_value);
		g_signal_handlers_unblock_by_func(adjustment->gobj(),
			reinterpret_cast<gpointer>(G_CALLBACK(on_openlyrics_adjustment_changed)), nullptr);
		openlyrics_view.last_auto_value = adjustment->get_value();
	}
	openlyrics_setting_adjustment = old_setting;

	// Finish layout before returning to GTK's paint loop. If GTK cannot
	// measure every line yet, leave geometry_ready false and retry later.
	if (!measure_openlyrics_buffer()) {
		schedule_openlyrics_measure();
		return false;
	}
	bool ready = update_openlyrics_padding();
	if (!ready) {
		schedule_openlyrics_measure();
	}
	return ready && openlyrics_view.geometry_ready;
}

static gboolean openlyrics_measure_tick(gpointer) {
	unsigned generation = openlyrics_view.generation;
	openlyrics_view.measure_source = 0;
	if (death_signal.load() || !is_listener_generation_current(generation) ||
		!openlyrics_active.load() || !lyricView || !refBuffer) {
		return G_SOURCE_REMOVE;
	}
	if (update_openlyrics_padding() && position_openlyrics_view()) {
		return G_SOURCE_REMOVE;
	}
	++openlyrics_view.measure_attempts;
	if (openlyrics_view.measure_attempts < 50 && openlyrics_view.measure_source == 0) {
		openlyrics_view.measure_source = g_timeout_add(20, openlyrics_measure_tick, nullptr);
	}
	return G_SOURCE_REMOVE;
}

static void schedule_openlyrics_measure() {
	if (!openlyrics_active.load() || openlyrics_view.measure_source != 0 || !lyricView) {
		return;
	}
	openlyrics_view.measure_source = g_timeout_add(20, openlyrics_measure_tick, nullptr);
}

static void on_openlyrics_adjustment_changed(GtkAdjustment *, gpointer) {
	if (death_signal.load() || !openlyrics_active.load() || openlyrics_setting_adjustment || !lyricView) {
		return;
	}
	RefPtr<Adjustment> adjustment = lyricView->get_vadjustment();
	if (!adjustment) {
		return;
	}
	// Preserve earlier manual displacement across successive wheel/drag
	// events; last_auto_value already includes the preceding offset.
	openlyrics_view.manual_offset += adjustment->get_value() - openlyrics_view.last_auto_value;
	if (!position_openlyrics_view()) {
		schedule_openlyrics_measure();
	}
}

static void build_openlyrics_buffer(int active_line, bool remeasure) {
	if (!refBuffer || !lyricView) {
		return;
	}
	RefPtr<Adjustment> adjustment = lyricView->get_vadjustment();
	double saved_value = adjustment ? adjustment->get_value() : openlyrics_view.last_auto_value;
	bool old_setting = openlyrics_setting_adjustment;
	openlyrics_setting_adjustment = true;
	if (adjustment) {
		g_signal_handlers_block_by_func(adjustment->gobj(),
			reinterpret_cast<gpointer>(G_CALLBACK(on_openlyrics_adjustment_changed)), nullptr);
	}
	if (openlyrics_view.measure_source != 0) {
		g_source_remove(openlyrics_view.measure_source);
		openlyrics_view.measure_source = 0;
	}
	openlyrics_view.measure_attempts = 0;
	openlyrics_view.geometry_ready = false;
	openlyrics_view.active_line = active_line;
	openlyrics_view.line_numbers.clear();
	openlyrics_view.line_offsets.clear();
	openlyrics_view.line_end_offsets.clear();
	if (remeasure) {
		openlyrics_view.measured_y.clear();
		openlyrics_view.measured_height.clear();
	}

	refBuffer->erase(refBuffer->begin(), refBuffer->end());

	// The title and artist are fixed widgets outside the scrolled text view.
	// Keeping them out of this buffer lets the first lyric use the full
	// vertical anchor without scrolling the song metadata away.
	// A regular-font blank probe gives us a reliable line height even when
	// the first lyric wraps. Additional blank lines provide room above the
	// first lyric without using a negative GTK text-view offset.
	openlyrics_view.padding_probe_line = refBuffer->get_line_count() - 1;
	for (int i = 0; i <= openlyrics_view.top_padding_lines; ++i) {
		refBuffer->insert_with_tags(refBuffer->end(), " ", tagsNosyncline);
		refBuffer->insert(refBuffer->end(), "\n");
	}

	if (openlyrics_view.synced) {
		if (active_line >= static_cast<int>(openlyrics_view.lines.size())) {
			active_line = static_cast<int>(openlyrics_view.lines.size()) - 1;
			openlyrics_view.active_line = active_line;
		}
		for (size_t i = 0; i < openlyrics_view.lines.size(); ++i) {
			// Record the logical line's starting buffer line before inserting
			// it. This remains correct even if a lyric contains an embedded LF.
			int line_number = refBuffer->get_line_count() - 1;
			int offset_start = refBuffer->get_char_count();
			string line = openlyrics_view.lines[i];
			if (!g_utf8_validate(line.c_str(), -1, nullptr)) {
				line = _("Invalid UTF-8");
			}
			if (active_line >= 0 && i < static_cast<size_t>(active_line)) {
				refBuffer->insert_with_tags(refBuffer->end(), line, tagsPast);
			}
			else if (active_line >= 0 && i == static_cast<size_t>(active_line)) {
				refBuffer->insert_with_tags(refBuffer->end(), line, tagsSyncline);
			}
			else {
				refBuffer->insert_with_tags(refBuffer->end(), line, tagsNosyncline);
			}
			openlyrics_view.line_numbers.push_back(line_number);
			openlyrics_view.line_offsets.push_back(offset_start);
			openlyrics_view.line_end_offsets.push_back(refBuffer->get_char_count());
			if (i + 1 < openlyrics_view.lines.size()) {
				refBuffer->insert(refBuffer->end(), "\n");
			}
		}
	}
	else {
		openlyrics_view.first_line = refBuffer->get_line_count() - 1;
		string text = openlyrics_view.unsynced_text;
		while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
			text.pop_back();
		}
		if (!g_utf8_validate(text.c_str(), -1, nullptr)) {
			text = _("Invalid UTF-8");
		}
		refBuffer->insert_with_tags(refBuffer->end(), text, tagsNosyncline);
		openlyrics_view.last_line = refBuffer->get_line_count() - 1;
	}

	// Bottom padding lets the final lyric reach the same anchor as every
	// other line instead of being stopped by GTK's normal scrollbar maximum.
	refBuffer->insert(refBuffer->end(), "\n");
	for (int i = 0; i < openlyrics_view.bottom_padding_lines; ++i) {
		refBuffer->insert_with_tags(refBuffer->end(), " ", tagsNosyncline);
		refBuffer->insert(refBuffer->end(), "\n");
	}
	if (openlyrics_view.measured_y.size() != static_cast<size_t>(refBuffer->get_line_count()) ||
		openlyrics_view.measured_height.size() != static_cast<size_t>(refBuffer->get_line_count())) {
		openlyrics_view.measured_y.clear();
		openlyrics_view.measured_height.clear();
	}
	if (adjustment) {
		adjustment->set_value(saved_value);
		g_signal_handlers_unblock_by_func(adjustment->gobj(),
			reinterpret_cast<gpointer>(G_CALLBACK(on_openlyrics_adjustment_changed)), nullptr);
		openlyrics_view.last_auto_value = adjustment->get_value();
	}
	openlyrics_setting_adjustment = old_setting;
	schedule_openlyrics_measure();
}

// OpenLyrics keeps the song metadata fixed above the scrolling lyrics. This
// allows blank-line padding to center the first lyric without clipping the
// header, unlike the legacy shared-buffer layout.
static void update_openlyrics_header() {
	if (!lyricView || !openlyrics_title_label || !openlyrics_artist_label) {
		return;
	}
	openlyrics_title_label->set_text(openlyrics_view.title);
	openlyrics_artist_label->set_text(openlyrics_view.artist);

	float fontscale = deadbeef->conf_get_float("lyricbar.fontscale", 1);
	float titleScale = deadbeef->conf_get_float("lyricbar.title.fontscale", 1);
	float artistScale = deadbeef->conf_get_float("lyricbar.artist.fontscale", 1);
	Pango::FontDescription base = lyricView->get_style_context()->get_font();
	string fontDesc = deadbeef->conf_get_str_fast("lyricbar.font", "");
	if (!fontDesc.empty()) {
		Pango::FontDescription configured(fontDesc);
		if (!configured.get_family().empty()) {
			base.set_family(configured.get_family());
		}
	}
	auto scale_font = [&base](Pango::FontDescription &font, double scale) {
		if (base.get_size_is_absolute()) {
			font.set_absolute_size(base.get_size() * scale);
		}
		else {
			font.set_size(std::max(1, static_cast<int>(base.get_size() * scale)));
		}
	};
	Pango::FontDescription title_font = base;
	title_font.set_weight(Pango::WEIGHT_BOLD);
	scale_font(title_font, titleScale * fontscale);
	openlyrics_title_label->override_font(title_font);
	Pango::FontDescription artist_font = base;
	artist_font.set_style(Pango::STYLE_ITALIC);
	scale_font(artist_font, artistScale * fontscale);
	openlyrics_artist_label->override_font(artist_font);

	Gdk::RGBA foreground = lyricView->get_style_context()->get_color();
	Gdk::RGBA background;
	background.set(isValidHexaCode(deadbeef->conf_get_str_fast("lyricbar.backgroundcolor", "#F6F6F6"))
		? deadbeef->conf_get_str_fast("lyricbar.backgroundcolor", "#F6F6F6") : "#F6F6F6");
	openlyrics_title_label->override_color(foreground);
	openlyrics_artist_label->override_color(foreground);
	openlyrics_title_label->override_background_color(background);
	openlyrics_artist_label->override_background_color(background);
}

static void begin_openlyrics_view(const string &title, const string &artist,
	const vector<string> &lines, const vector<double> &timestamps,
	const string &text, bool synced, unsigned generation) {
	// A legacy measurement belongs to the old buffer and must not publish
	// geometry after the OpenLyrics renderer takes over.
	if (sizes_source) {
		g_source_remove(sizes_source);
		sizes_source = 0;
	}
	sizes_generation = generation;
	legacy_view_generation = 0;
	cancel_openlyrics_ui_now(true);
	openlyrics_view.generation = generation;
	openlyrics_view.synced = synced;
	openlyrics_view.title = title;
	openlyrics_view.artist = artist;
	openlyrics_view.lines = lines;
	openlyrics_view.timestamps = timestamps;
	openlyrics_view.unsynced_text = text;
	openlyrics_active.store(true);
	update_openlyrics_header();
	if (openlyrics_title_label) {
		openlyrics_title_label->show();
	}
	if (openlyrics_artist_label) {
		openlyrics_artist_label->show();
	}
	if (lyricbar) {
		lyricbar->set_policy(synced ? POLICY_EXTERNAL : POLICY_AUTOMATIC,
			synced ? POLICY_EXTERNAL : POLICY_AUTOMATIC);
	}
	build_openlyrics_buffer(-1);
}

void set_openlyrics_synced(const string &title, const string &artist,
	const vector<string> &lines, const vector<double> &timestamps, unsigned generation) {
	run_on_main_thread([title, artist, lines, timestamps, generation]() {
		if (!is_listener_generation_current(generation)) {
			return;
		}
		begin_openlyrics_view(title, artist, lines, timestamps, "", true, generation);
	});
}

void set_openlyrics_unsynced(const string &title, const string &artist,
	const string &text, unsigned generation) {
	run_on_main_thread([title, artist, text, generation]() {
		if (!is_listener_generation_current(generation)) {
			return;
		}
		begin_openlyrics_view(title, artist, {}, {}, text, false, generation);
	});
}

// Keep the 5 ms listener, but coalesce snapshots on the GTK side. The worker
// stores only the latest value and queues at most one idle at a time.
void update_openlyrics_scroll(unsigned generation, double position, double duration) {
	bool queue_idle = false;
	{
		std::lock_guard<std::mutex> lock(openlyrics_scroll_mutex);
		if (!is_listener_generation_current(generation) ||
			generation < openlyrics_scroll_latest.generation) {
			return;
		}
		openlyrics_scroll_latest.generation = generation;
		openlyrics_scroll_latest.position = position;
		openlyrics_scroll_latest.duration = duration;
		if (!openlyrics_scroll_idle_pending) {
			openlyrics_scroll_idle_pending = true;
			queue_idle = true;
		}
	}
	if (queue_idle) {
		run_on_main_thread([] { drain_openlyrics_scroll_update(); });
	}
}

static void drain_openlyrics_scroll_update() {
	OpenLyricsScrollSnapshot snapshot;
	{
		std::lock_guard<std::mutex> lock(openlyrics_scroll_mutex);
		if (!openlyrics_scroll_idle_pending) {
			return;
		}
		snapshot = openlyrics_scroll_latest;
		openlyrics_scroll_idle_pending = false;
	}

	const unsigned generation = snapshot.generation;
	const double position = snapshot.position;
	const double duration = snapshot.duration;
	if (!is_listener_generation_current(generation) || !openlyrics_active.load() ||
		openlyrics_view.generation != generation) {
		return;
	}
	double safe_position = std::isfinite(position) ? position : 0.0;
	double safe_duration = std::isfinite(duration) && duration > 0.0 ? duration : 0.0;
	if (openlyrics_view.have_playback &&
		std::abs(safe_position - openlyrics_view.position) > 1.5) {
		openlyrics_view.manual_offset = 0.0;
	}
	openlyrics_view.position = safe_position;
	openlyrics_view.duration = safe_duration;
	openlyrics_view.have_playback = true;
	if (!position_openlyrics_view()) {
		schedule_openlyrics_measure();
	}
}

void cancel_openlyrics_ui(unsigned generation) {
	run_on_main_thread([generation]() {
		if (current_listener_generation() != generation) {
			return;
		}
		cancel_openlyrics_ui_now();
	});
}

// Reads the geometry of the lyrics that are currently in the view: the height
// of half the panel, the first line that must stay on screen, and the height of
// every line. Must run on the GTK main thread, and only makes sense once the
// view has actually laid out the text (see request_sizelines).
static vector<int> measure_sizes (void) {
	if (!lyricView || !lyricbar || !refBuffer) {
		return vector<int>();
	}

	int sumatory = 0;
	int temporaly = 0;
	vector<int>  values;

	deadbeef->pl_lock();
	values.push_back(lyricbar->get_allocation().get_height()*(deadbeef->conf_get_int("lyricbar.vpostion", 50))/100);
	deadbeef->pl_unlock();
	values.push_back(0);
	Gdk::Rectangle rectangle;
	int last_height = 0;
	for (int i = 2; i < refBuffer->get_line_count()-1; i++) {
		lyricView->get_iter_location(refBuffer->get_iter_at_line(i-2), rectangle);
		int height = rectangle.get_y() - temporaly;
		if (height <= 0 && last_height > 0) {
			// Positions are only reported down to the bottom of the visible
			// area, so every line below the fold measures as no height at all.
			// The lyrics timer reads these heights to decide how far to slide a
			// line, and a 0 there stops the smooth scrolling halfway through a
			// long song, so reuse the last height that was really measured.
			height = last_height;
		}
		else if (height > 0) {
			last_height = height;
		}
		values.push_back(height);
		temporaly = rectangle.get_y();
	}

	values[1] = 0;
	if (values.size() >= 7) {
		// Anchor: how many lyric lines fit between the header (title, artist,
		// blank line) and the vertical target. The old loop summed from
		// values[2], which already contains the header heights, while also
		// subtracting title/artist from the target -- the window came out a
		// few lines too tall and left the highlight below its target even
		// before any line wraps.
		int header = values[3] + values[4] + values[5];
		for (unsigned i = 6; i < values.size(); i++) {
			if (sumatory + values[i] > values[0] - header) {
				break;
			}
			sumatory += values[i];
			values[1]++;
		}
	}

	return values;
}

// "Size" lyrics to be able to make lines "dissapear" on top.
// Must run on the GTK main thread: it touches the lyrics TextView.
vector<int> sizelines(DB_playItem_t * track, string lyrics) {
	// Check if widgets are being destroyed

	// Validate widget pointers
	if (!lyricView || !lyricbar || !refBuffer) {
		return vector<int>();
	}

	if (!is_playing(track)) {
		return vector<int>();
	}
	apply_lyrics(track, lyrics,"","","");

	return measure_sizes ();
}

// A GtkTextView lays out text it was just given during the following
// main-loop iteration, so the positions cannot be read back in the same
// callback that filled the view: every line comes back at y=0, and the
// scrolling maths then has no geometry to work with -- the highlight keeps
// moving through the sheet while the sheet itself stays put. Retry until the
// view reports real line positions, and stop after a second in case the panel
// is not visible at all.
static gboolean
measure_lyrics_view (gpointer user_data) {
	int attempt = GPOINTER_TO_INT (user_data);
	sizes_source = 0;
	if (death_signal.load() || sizes_generation != current_listener_generation()) {
		return G_SOURCE_REMOVE;
	}

	if (!lyricView || !lyricbar || !refBuffer) {
		return G_SOURCE_REMOVE;
	}

	vector<int> values = measure_sizes ();
	bool laid_out = values.size() > 3 && (values[2] > 0 || values[3] > 0);

	if (laid_out || attempt >= 20) {
		set_linessizes (values);
		return G_SOURCE_REMOVE;
	}

	sizes_source = g_timeout_add (50, measure_lyrics_view, GINT_TO_POINTER (attempt + 1));
	return G_SOURCE_REMOVE;
}

// Main-thread-safe entry point for sizelines(): worker threads call this
// instead of touching the widget directly, and the result is stored in the
// linessizes global once the main loop runs.
void request_sizelines(DB_playItem_t *track, string lyrics, unsigned generation) {
	if (!generation) {
		generation = current_listener_generation();
	}
	auto track_ref = retain_track(track);
	run_on_main_thread([track_ref, lyrics, generation]{
		DB_playItem_t *track = track_ref.get();
		if (!track || !is_listener_generation_current(generation)) {
			return;
		}
		// This legacy display replaces OpenLyrics even if playback has stopped
		// or the widgets are not ready. Stale callbacks return above instead.
		cancel_openlyrics_ui_now();
		if (!is_playing(track)) {
			return;
		}
		if (!lyricView || !lyricbar || !refBuffer) {
			return;
		}
		sizes_generation = generation;
		legacy_view_generation = generation;
		apply_lyrics(track, lyrics,"","","");

		if (sizes_source) {
			g_source_remove (sizes_source);
		}
		sizes_source = g_timeout_add (20, measure_lyrics_view, GINT_TO_POINTER (0));
	});
}

// Fills the lyrics text buffer. Must run on the GTK main thread.
static void apply_lyrics(DB_playItem_t *track, string past, string present, string future, string padding, bool synced, int presentpos) {
	// Cancel OpenLyrics in this same main-thread transition as the legacy
	// render, including when playback has stopped and rendering is skipped.
	cancel_openlyrics_ui_now();
	if (!refBuffer) {
		return;
	}
	if (!is_playing(track)) {
		return;
	}
	string artist, title;
	deadbeef->pl_lock();
	artist = deadbeef->pl_find_meta(track, "artist") ?: _("Unknown Artist");
	title  = deadbeef->pl_find_meta(track, "title") ?: _("Unknown Title");
	deadbeef->pl_unlock();

	refBuffer->erase(refBuffer->begin(), refBuffer->end());

	refBuffer->insert_with_tags(refBuffer->begin(), title, tagsTitle);

	if (g_utf8_validate(future.c_str(),-1,NULL)){
		refBuffer->insert_with_tags(refBuffer->end(), string{"\n"} + artist + "\n\n", tagsArtist);
		refBuffer->insert_with_tags(refBuffer->end(), padding, tagPadding);
		refBuffer->insert_with_tags(refBuffer->end(),past, synced ? tagsPast : tagsNosyncline);
		refBuffer->insert_with_tags(refBuffer->end(),present, tagsSyncline);
		// The highlighted line is the second-to-last buffer line: present ends
		// with a newline, which leaves an empty line after it (future comes
		// next). Deriving it from the byte offset proved unreliable; counting
		// lines right after the insert is exact.
		g_present_line = present.empty() ? -1 : refBuffer->get_line_count() - 2;
		g_presentpos_pub = presentpos;
		refBuffer->insert_with_tags(refBuffer->end(),future, tagsNosyncline);
	}
	else{
		string error = "Wrong character encoding";
		refBuffer->insert_with_tags(refBuffer->end(), padding, tagPadding);
		refBuffer->insert_with_tags(refBuffer->end(),error, tagsSyncline);
	}
}

void set_lyrics(DB_playItem_t *track, string past, string present, string future, string padding, bool synced, int presentpos, unsigned update_generation, unsigned view_generation) {
	if (!view_generation) {
		return; // Renderers must use an explicit listener generation.
	}
	auto track_ref = retain_track(track);
	run_on_main_thread([track_ref, past, present, future, padding, synced, presentpos, update_generation, view_generation] {
		DB_playItem_t *track = track_ref.get();
		if (!track || (update_generation && !is_current_lyrics_update(update_generation)) ||
			!is_listener_generation_current(view_generation)) {
			return;
		}
		sizes_generation = view_generation;
		legacy_view_generation = view_generation;
		apply_lyrics(track, past, present, future, padding, synced, presentpos);
	});
}

// To have scroll bars or not when lyrics are synced or not.
void sync_or_unsync(bool syncedlyrics, unsigned generation, unsigned update_generation) {
	if (!generation) {
		generation = current_listener_generation();
	}
	run_on_main_thread([syncedlyrics, generation, update_generation]{
		if ((update_generation && !is_current_lyrics_update(update_generation)) ||
			!is_listener_generation_current(generation) || !lyricbar) {
			return;
		}
		if (syncedlyrics == true) {
			lyricbar->set_policy(POLICY_EXTERNAL, POLICY_EXTERNAL);
		}
		else{
			lyricbar->set_policy(POLICY_AUTOMATIC, POLICY_AUTOMATIC);
		}
	});
}

Justification get_justification() {

	int align = deadbeef->conf_get_int("lyricbar.lyrics.alignment", 1);
	switch (align) {
		case 0:
			return JUSTIFY_LEFT;
		case 2:
			return JUSTIFY_RIGHT;
		default:
			return JUSTIFY_CENTER;
	}
}

	void get_tags() {
	// Global font scale (DeaDBeeF preferences) times the per-part scale set in
	// the plugin Config dialog, so both places can be used together.
	float fontscale = deadbeef->conf_get_float("lyricbar.fontscale", 1);
	float titleScale = deadbeef->conf_get_float("lyricbar.title.fontscale", 1);
	float artistScale = deadbeef->conf_get_float("lyricbar.artist.fontscale", 1);
	float lyricsScale = deadbeef->conf_get_float("lyricbar.lyrics.fontscale", 1);

	// Font family from the Config dialog. Only the family is used: the size
	// stays under the font scale controls above.
	string fontDesc = deadbeef->conf_get_str_fast("lyricbar.font", "");
	const char *fontFamily = nullptr;
	PangoFontDescription *fontDescription = nullptr;
	if (!fontDesc.empty()) {
		fontDescription = pango_font_description_from_string(fontDesc.c_str());
		fontFamily = pango_font_description_get_family(fontDescription);
	}

	tagItalic = refBuffer->create_tag();
	tagItalic->property_style() = Pango::STYLE_ITALIC;
	tagItalic->property_scale() = artistScale*fontscale;

	tagRegular = refBuffer->create_tag();
	tagRegular->property_scale() = lyricsScale*fontscale;

	tagLeftmargin = refBuffer->create_tag();
	tagLeftmargin->property_left_margin() = deadbeef->conf_get_float("lyricbar.border", 22)*deadbeef->conf_get_float("lyricbar.fontscale", 1);

	tagRightmargin = refBuffer->create_tag();
	tagRightmargin->property_right_margin() = deadbeef->conf_get_float("lyricbar.border", 22)*deadbeef->conf_get_float("lyricbar.fontscale", 1);

	tagBold = refBuffer->create_tag();
	tagBold->property_scale() = lyricsScale*fontscale;
	tagBold->property_weight() = Pango::WEIGHT_BOLD;

	tagLarge = refBuffer->create_tag();
	tagLarge->property_scale() = titleScale*fontscale;
	tagLarge->property_weight() = Pango::WEIGHT_BOLD;

	if (fontFamily) {
		tagItalic->property_family() = fontFamily;
		tagRegular->property_family() = fontFamily;
		tagBold->property_family() = fontFamily;
		tagLarge->property_family() = fontFamily;
	}
	if (fontDescription) {
		pango_font_description_free(fontDescription);
	}

	tagSmall = refBuffer->create_tag();
	tagSmall->property_scale() = 0.0001;

	tagCenter = refBuffer->create_tag();
	tagCenter->property_justification() = JUSTIFY_CENTER;

	tagForegroundColorHighlight = refBuffer->create_tag();
	tagForegroundColorRegular = refBuffer->create_tag();

	if (isValidHexaCode(deadbeef->conf_get_str_fast("lyricbar.highlightcolor", "#571c1c"))){
		tagForegroundColorHighlight->property_foreground() = deadbeef->conf_get_str_fast("lyricbar.highlightcolor", "#571c1c");
	}
	else{
		tagForegroundColorHighlight->property_foreground() = "#571c1c";
	}

	if (isValidHexaCode(deadbeef->conf_get_str_fast("lyricbar.regularcolor", "#000000"))){
		tagForegroundColorRegular->property_foreground() = deadbeef->conf_get_str_fast("lyricbar.regularcolor", "#000000");
	}
	else{
		tagForegroundColorRegular->property_foreground() = "#000000";
	}

	// Like OpenLyrics' background blend, but retain half the text contrast.
	// A separate tag leaves upcoming and untimestamped lyrics untouched.
	Gdk::RGBA pastColor, backgroundColor;
	pastColor.set(isValidHexaCode(deadbeef->conf_get_str_fast("lyricbar.regularcolor", "#000000"))
		? deadbeef->conf_get_str_fast("lyricbar.regularcolor", "#000000") : "#000000");
	backgroundColor.set(isValidHexaCode(deadbeef->conf_get_str_fast("lyricbar.backgroundcolor", "#F6F6F6"))
		? deadbeef->conf_get_str_fast("lyricbar.backgroundcolor", "#F6F6F6") : "#F6F6F6");
	pastColor.set_rgba((pastColor.get_red() + backgroundColor.get_red()) / 2.0,
		(pastColor.get_green() + backgroundColor.get_green()) / 2.0,
		(pastColor.get_blue() + backgroundColor.get_blue()) / 2.0, 1.0);
	tagForegroundColorPast = refBuffer->create_tag();
	tagForegroundColorPast->property_foreground_rgba() = pastColor;

	tagsTitle = {tagLarge, tagCenter};
	tagsArtist = {tagItalic, tagCenter};

	tagsSyncline = {tagBold, tagForegroundColorHighlight};

	if (deadbeef->conf_get_int("lyricbar.bold", 1) == 1) {
		tagsSyncline = {tagBold, tagForegroundColorHighlight};
		tagsNosyncline = {tagRegular, tagLeftmargin, tagRightmargin, tagForegroundColorRegular};
	}
	else{
		tagsSyncline = {tagRegular, tagForegroundColorHighlight};
		tagsNosyncline = {tagRegular, tagForegroundColorRegular};
    	}

    if (get_justification() == JUSTIFY_LEFT) {
		tagRightmargin->property_right_margin() = deadbeef->conf_get_float("lyricbar.border", 22)*deadbeef->conf_get_float("lyricbar.fontscale", 1);
		tagsNosyncline = {tagRegular, tagRightmargin};
    }
	if (get_justification() == JUSTIFY_RIGHT) {
    	tagLeftmargin->property_left_margin() = deadbeef->conf_get_float("lyricbar.border", 22)*deadbeef->conf_get_float("lyricbar.fontscale", 1);
		tagsNosyncline = {tagRegular, tagLeftmargin};
    }

	tagsPast = tagsNosyncline;
	tagsPast.push_back(tagForegroundColorPast);

	tagPadding = {tagSmall};
	update_openlyrics_header();
}

// Heights are measured once per song, when the lyrics first appear, but GTK
// only lays out the lines that are on screen at that moment: everything below
// the fold fell back to the last measured height. With a large font scale the
// later, longer lyric lines wrap onto two or three display lines and are
// therefore under-measured; the scrolling handler keeps a fixed window of
// lines above the highlight, so every wrapped line that enters the window
// pushes the highlight further down -- it drifts off screen over a long song.
// Instead of patching stale heights, walk up from the highlight over the live
// geometry (those lines are on screen by construction) and publish how many
// of them fit above the target; the scrolling handler keeps that window plus
// one probe line, so the next line is measured before it joins the window.
static gboolean remeasure_tick(gpointer) {
	if (!lyricView || !lyricbar || !refBuffer || death_signal.load()) {
		return G_SOURCE_REMOVE;
	}
	if (openlyrics_active.load() &&
		!is_listener_generation_current(openlyrics_view.generation)) {
		return G_SOURCE_CONTINUE;
	}
	if (openlyrics_active.load()) {
		if (!openlyrics_view.padding_configured) {
			// A hidden panel may exhaust the short measurement retry window.
			// Retry once per second when it becomes visible or playback resumes.
			schedule_openlyrics_measure();
			return G_SOURCE_CONTINUE;
		}
		int width = lyricView->get_allocation().get_width();
		int height = lyricView->get_allocation().get_height();
		if (openlyrics_view.padding_configured &&
			(width != openlyrics_view.padding_width || height != openlyrics_view.padding_viewport)) {
			openlyrics_view.padding_configured = false;
			openlyrics_view.top_padding_lines = 0;
			openlyrics_view.bottom_padding_lines = 0;
			openlyrics_view.measured_y.clear();
			openlyrics_view.measured_height.clear();
			build_openlyrics_buffer(openlyrics_view.active_line);
		}
		return G_SOURCE_CONTINUE;
	}
	if (legacy_view_generation != current_listener_generation()) {
		return G_SOURCE_CONTINUE;
	}
	int pl = g_present_line;
	int presentpos = g_presentpos_pub;
	if (pl < 3 || presentpos < 0) {
		return G_SOURCE_CONTINUE;
	}
	vector<int> sizes = get_linessizes();
	if (sizes.size() < 7) {
		return G_SOURCE_CONTINUE;
	}
	// Panel may have been resized since the initial measure.
	sizes[0] = lyricbar->get_allocation().get_height() * deadbeef->conf_get_int("lyricbar.vpostion", 50) / 100;

	// Live header heights: title, artist and blank line are always laid out.
	Gdk::Rectangle r0, r1, r2, r3;
	lyricView->get_iter_location(refBuffer->get_iter_at_line(0), r0);
	lyricView->get_iter_location(refBuffer->get_iter_at_line(1), r1);
	lyricView->get_iter_location(refBuffer->get_iter_at_line(2), r2);
	lyricView->get_iter_location(refBuffer->get_iter_at_line(3), r3);
	sizes[3] = r1.get_y() - r0.get_y();
	sizes[4] = r2.get_y() - r1.get_y();
	sizes[5] = r3.get_y() - r2.get_y();

	// Refresh the height of every lyric line that is currently laid out. The
	// buffer holds header + padding + past + present + future, so buffer line
	// k maps to lyric index presentpos + (k - pl); lines below the fold report
	// no position and keep their previous value. Patching the shared array is
	// what lets the window grow again: a trimmed-away line keeps the height it
	// had while it was still visible.
	int line_count = refBuffer->get_line_count();
	for (int k = 3; k < line_count - 1; k++) {
		Gdk::Rectangle rk, rk2;
		lyricView->get_iter_location(refBuffer->get_iter_at_line(k), rk);
		lyricView->get_iter_location(refBuffer->get_iter_at_line(k + 1), rk2);
		int h = rk2.get_y() - rk.get_y();
		if (h <= 0) {
			continue;
		}
		Gtk::TextIter it = refBuffer->get_iter_at_line(k);
		bool is_padding = false;
		for (auto tag : it.get_tags()) {
			if (!tagPadding.empty() && tag == tagPadding[0]) {
				is_padding = true;
				break;
			}
		}
		if (is_padding || h <= 4) {
			continue; // padding block, not a lyric line
		}
		int j = presentpos + (k - pl);
		if (j >= 0 && (size_t)(j + 6) < sizes.size()) {
			sizes[j + 6] = h;
		}
	}

	// Window: how many lyric lines above the highlight fit between the header
	// and the vertical target, using the refreshed heights.
	// Calibrate the padding line height: the first padding lines sit at
	// buffer lines 3.. and are always laid out at the top of the view.
	if (line_count > 5) {
		bool pad3 = false, pad4 = false;
		Gtk::TextIter i3 = refBuffer->get_iter_at_line(3);
		for (auto tag : i3.get_tags()) {
			if (!tagPadding.empty() && tag == tagPadding[0]) {
				pad3 = true;
				break;
			}
		}
		Gtk::TextIter i4 = refBuffer->get_iter_at_line(4);
		for (auto tag : i4.get_tags()) {
			if (!tagPadding.empty() && tag == tagPadding[0]) {
				pad4 = true;
				break;
			}
		}
		if (pad3 && pad4) {
			Gdk::Rectangle a, b;
			lyricView->get_iter_location(i3, a);
			lyricView->get_iter_location(i4, b);
			int h = b.get_y() - a.get_y();
			if (h > 0) {
				g_tiny_h.store(h);
			}
		}
	}

	set_linessizes(sizes);
	return G_SOURCE_CONTINUE;
}

extern "C"
GtkWidget *lyricbar_get_text_view() {
	return lyricView ? GTK_WIDGET(lyricView->gobj()) : nullptr;
}

extern "C"

GtkWidget *construct_lyricbar() {
	Gtk::Main::init_gtkmm_internals();
	refBuffer = TextBuffer::create();
	get_tags();
	lyricView = new TextView(refBuffer);
	lyricView->set_editable(false);
	lyricView->set_can_focus(false);
	lyricView->set_name("lyricView");
	lyricView->set_left_margin(2);
	lyricView->set_right_margin(2);
	lyricView->set_justification(get_justification());
    	lyricView->get_vadjustment()->set_value(1000);
	g_signal_connect(lyricView->get_vadjustment()->gobj(), "value-changed",
		G_CALLBACK(on_openlyrics_adjustment_changed), nullptr);
	lyricView->set_wrap_mode(WRAP_WORD_CHAR);
    	if (get_justification() == JUSTIFY_LEFT) {
    		lyricView->set_left_margin(20);
    	}
	lyricView->show();
	lyricbar = new ScrolledWindow();
	lyricbar->add(*lyricView);
	lyricbar->set_name("lyricbar");
	lyricbar->set_policy(POLICY_EXTERNAL, POLICY_EXTERNAL);

	// The outer box keeps OpenLyrics metadata visible while the text view
	// scrolls. Both labels are hidden in legacy mode, so its layout is unchanged.
	lyricbar_container = Gtk::manage(new Box(ORIENTATION_VERTICAL, 0));
	lyricbar_container->set_hexpand(true);
	lyricbar_container->set_vexpand(true);
	lyricbar_container->set_halign(ALIGN_FILL);
	lyricbar_container->set_valign(ALIGN_FILL);
	lyricbar->set_hexpand(true);
	lyricbar->set_vexpand(true);
	openlyrics_title_label = new Label();
	openlyrics_artist_label = new Label();
	openlyrics_title_label->set_halign(ALIGN_FILL);
	openlyrics_artist_label->set_halign(ALIGN_FILL);
	openlyrics_title_label->set_xalign(0.5);
	openlyrics_artist_label->set_xalign(0.5);
	openlyrics_title_label->set_hexpand(true);
	openlyrics_artist_label->set_hexpand(true);
	lyricbar_container->pack_start(*openlyrics_title_label, false, false, 0);
	lyricbar_container->pack_start(*openlyrics_artist_label, false, false, 0);
	lyricbar_container->pack_start(*lyricbar, true, true, 0);
	lyricbar_container->show_all();
	openlyrics_title_label->hide();
	openlyrics_artist_label->hide();


	/**********/

	//Create css config text.
	std::string cssconfig("\
  		#lyricView text {\
  		background-color: ");
	if (isValidHexaCode(deadbeef->conf_get_str_fast("lyricbar.backgroundcolor", "#F6F6F6"))){
		cssconfig.append(deadbeef->conf_get_str_fast("lyricbar.backgroundcolor", "#F6F6F6"));
	}
	else{
		cssconfig.append("#F6F6F6");
	}
	cssconfig.append(";\
		}\
	");

	//load css
	auto data = g_strdup_printf("%s", cssconfig.c_str());

	RefPtr<Gtk::CssProvider> cssProvider = Gtk::CssProvider::create();
	cssProvider->load_from_data(data);
	
	RefPtr<Gtk::StyleContext> styleContext = Gtk::StyleContext::create();
	
	//get default screen
	RefPtr<Gdk::Screen> screen = Gdk::Screen::get_default();
	
	//add provider for screen in all application
	styleContext->add_provider_for_screen(screen, cssProvider, GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

	// Pick up a track that is already playing when this widget appears: with
	// "deadbeef <file>" playback starts before the widget exists, so the
	// SONGSTARTED event is never delivered to it.
	signal_idle().connect_once([]{ check_playing_track(); });
	signal_timeout().connect_once([]{ check_playing_track(); }, 1500);

	// Keep the highlight centred while wrapped lines change the geometry.
	g_timeout_add(1000, remeasure_tick, NULL);

	return GTK_WIDGET(lyricbar_container->gobj());
}




// Thread body: load lyrics, then release the reference taken by
// start_lyrics_update().
static void lyrics_thread(void *ctx_ptr) {
	auto *ctx = static_cast<lyrics_update_ctx *>(ctx_ptr);
	update_lyrics(ctx);
	deadbeef->pl_item_unref(ctx->track);
	delete ctx;
}

// Kick off lyrics loading for a track, unless it is the one already being
// displayed. The track is referenced for the detached worker thread.
static void start_lyrics_update(DB_playItem_t *track, bool force = false) {
	if (!track || deadbeef->pl_get_item_duration(track) <= 0.0) {
		return;
	}
	DB_playItem_t *old = nullptr;
	unsigned generation = 0;
	{
		// Keep deduplication and generation allocation in one order. Otherwise
		// two track events can allocate generations in the opposite order from
		// the order in which they update last.
		lock_guard<mutex> lock(last_mutex);
		if (!force && track == last) {
			return;
		}
		old = last;
		last = track;
		deadbeef->pl_item_ref(last);
		generation = next_lyrics_update_generation();
	}
	if (old) {
		deadbeef->pl_item_unref(old);
	}
	deadbeef->pl_item_ref(track);
	auto *ctx = new lyrics_update_ctx{track, generation};
	auto tid = deadbeef->thread_start(lyrics_thread, ctx);
	deadbeef->thread_detach(tid);
}

static void clear_last_track() {
	DB_playItem_t *old = nullptr;
	{
		lock_guard<mutex> lock(last_mutex);
		old = last;
		last = nullptr;
	}
	if (old) {
		deadbeef->pl_item_unref(old);
	}
}

// Load lyrics for whatever the streamer is currently playing. This recovers the
// track when playback started before this widget was created -- e.g. deadbeef
// was launched with a file (double-click / "deadbeef <file>") -- because gtkui
// only starts delivering events to widgets after its own initialization, by
// which point DB_EV_SONGSTARTED has already been dropped.
static void check_playing_track(bool force) {
	DB_playItem_t *track = deadbeef->streamer_get_playing_track_safe();
	if (track) {
		start_lyrics_update(track, force);
		deadbeef->pl_item_unref(track);
	}
}

extern "C"
int message_handler(struct ddb_gtkui_widget_s*, uint32_t id, uintptr_t ctx, uint32_t, uint32_t) {
	auto event = reinterpret_cast<ddb_event_track_t *>(ctx);
	switch (id) {
		case DB_EV_CONFIGCHANGED:
			debug_out << "CONFIG CHANGED\n";
			// message() is delivered on the player's mainloop thread, which is
			// not the GTK main thread. get_tags() creates and configures
			// Gtk::TextTags and set_justification() touches the view, so both
			// must be marshalled onto the GTK main thread. (glibmm's
			// signal_idle() must not be used from other threads either.)
			run_on_main_thread([]{
				if (!refBuffer) {
					return;
				}
				get_tags();
				if (lyricView) {
					lyricView->set_justification(get_justification());
				}
				refresh_scroll_mode_if_changed();
				if (openlyrics_active.load()) {
					openlyrics_view.padding_configured = false;
					openlyrics_view.top_padding_lines = 0;
					openlyrics_view.bottom_padding_lines = 0;
					build_openlyrics_buffer(openlyrics_view.active_line);
				}
			});
			break;
		case DB_EV_TERMINATE:
			debug_out << "DEADBEEF CLOSED \n";
			lyricbar_request_shutdown();
			break;
//		case DB_EV_TRACKINFOCHANGED:
//			debug_out << "TRACKINFOCHANGED" << "\n";
//			break;
		case DB_EV_PLUGINSLOADED:
		case DB_EV_SONGSTARTED:
			debug_out << "SONG STARTED\n";
			start_lyrics_update(event->track, true);
			break;
		case DB_EV_SONGCHANGED:
			// When deadbeef is launched with a file (double-click / "deadbeef
			// <file>"), playback can start before this widget exists and
			// SONGSTARTED is dropped, so ask the streamer what is playing.
			debug_out << "SONG CHANGED\n";
			check_playing_track();
			break;
		case DB_EV_SONGFINISHED: {
			debug_out << "SONG FINISHED\n";
			DB_playItem_t *old = nullptr;
			{
				lock_guard<mutex> lock(last_mutex);
				if (event && event->track == last) {
					old = last;
					last = nullptr;
				}
			}
			if (old) {
				deadbeef->pl_item_unref(old);
			}
			break;
		}
		case DB_EV_SEEKED:
			debug_out << "SEEKED\n";
			// During FF/RW scrubbing, avoid full reloads that jump the view.
			// Reset scroll state and let the synced listener resync once stable.
			reset_synced_scroll_state();
			break;
		case DB_EV_PLAYLISTCHANGED:
			// Delivered during startup (gtkui sends DB_EV_PLAYLISTCHANGED as
			// soon as it starts accepting messages), so pick up a track that is
			// already playing.
			check_playing_track();
			break;
		case DB_EV_PLAYBACK_STATE_DID_CHANGE: {
			// Avoid reloading lyrics on pause/resume; it can cause a brief jump.
			// Replay/restart is handled by SONG*/SEEKED/SONGFINISHED logic.
			(void)ctx;
			break;
		}
	}

	return 0;
}

extern "C"
void lyricbar_destroy() {
	cancel_all_lyrics_updates();
	clear_last_track();
	cancel_openlyrics_ui_now();
	// A pending measure must not run against the deleted widgets.
	if (sizes_source) {
		g_source_remove (sizes_source);
		sizes_source = 0;
	}
	delete openlyrics_title_label;
	delete openlyrics_artist_label;
	openlyrics_title_label = nullptr;
	openlyrics_artist_label = nullptr;
	delete lyricbar;
	delete lyricView;
	// DeaDBeeF destroys the returned root widget after this callback.
	lyricbar = nullptr;
	lyricView = nullptr;
	lyricbar_container = nullptr;
	tagsArtist.clear();
	tagPadding.clear();
	tagsSyncline.clear();
	tagsNosyncline.clear();
	tagsPast.clear();
	tagForegroundColorPast.reset();
	tagRegular.clear();
	tagsTitle.clear();
	tagLarge.reset();
	tagSmall.reset();
	tagBold.reset();
	tagItalic.reset();
	tagRightmargin.reset();
	tagLeftmargin.reset();
	refBuffer.reset();
}
