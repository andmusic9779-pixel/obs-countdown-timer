/*
Countdown Timer (MM:SS) for OBS Studio
Copyright (C) 2026

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#include "countdown-source.h"

#include <obs-module.h>
#include <util/platform.h>
#include <plugin-support.h>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <mutex>

/* The text source that draws the digits: OBS's own "Text" source on each
 * platform. GDI+ on Windows, FreeType 2 on macOS and Linux. */
#ifdef _WIN32
#define TEXT_SOURCE_ID "text_gdiplus_v3"
#else
#define TEXT_SOURCE_ID "text_ft2_source_v2"
#endif

#define S_MINUTES "minutes"
#define S_SECONDS "seconds"
#define S_FONT "font"
#define S_COLOR1 "color1"
#define S_COLOR2 "color2"
#define S_OUTLINE "outline"
#define S_DROP_SHADOW "drop_shadow"
#define S_ANTIALIASING "antialiasing"

#define MAX_MINUTES 999
#define MAX_TOTAL_SECONDS (MAX_MINUTES * 60 + 59)
#define NS_PER_SEC INT64_C(1000000000)
#define NS_PER_MS INT64_C(1000000)

#if defined(_WIN32)
#define DEFAULT_FACE "Arial"
#elif defined(__APPLE__)
#define DEFAULT_FACE "Helvetica"
#else
#define DEFAULT_FACE "Sans Serif"
#endif

namespace {

struct countdown_data {
	obs_source_t *self = nullptr;
	obs_source_t *text = nullptr;

	std::mutex mtx;

	/* All fields below are guarded by mtx. */
	int64_t duration_ns = -1;            /* the set time */
	bool running = false;                /* counting down right now */
	bool finished = false;               /* reached 00:00 while running */
	int64_t end_ns = 0;                  /* monotonic clock time of 00:00 while running */
	int64_t paused_remaining_ns = 0;     /* time left while not running */
	obs_data_t *pending_style = nullptr; /* style to hand to the text source on the next tick */
	int64_t shown_secs = -1;             /* seconds currently shown by the text source */
};

int64_t now_ns()
{
	return (int64_t)os_gettime_ns();
}

/* Time left, computed from the clock so the timer never drifts. Caller holds mtx. */
int64_t remaining_locked(const countdown_data *cd, int64_t now)
{
	if (!cd->running)
		return cd->paused_remaining_ns;
	return std::max<int64_t>(0, cd->end_ns - now);
}

/* Stop at 00:00 once the end time has passed. Caller holds mtx. */
void check_finished_locked(countdown_data *cd, int64_t now)
{
	if (cd->running && now >= cd->end_ns) {
		cd->running = false;
		cd->paused_remaining_ns = 0;
		cd->finished = true;
	}
}

void reset_locked(countdown_data *cd)
{
	cd->running = false;
	cd->finished = false;
	cd->paused_remaining_ns = cd->duration_ns;
}

/* Whole seconds to display. Rounds up, so 5:00 shows for the first second and
 * 00:00 appears exactly when the time is up. */
int64_t display_seconds(int64_t remaining)
{
	return (remaining + NS_PER_SEC - 1) / NS_PER_SEC;
}

void format_mmss(int64_t secs, char *buf, size_t size)
{
	snprintf(buf, size, "%02" PRId64 ":%02" PRId64, secs / 60, secs % 60);
}

void copy_font(obs_data_t *settings, obs_data_t *style)
{
	obs_data_t *font = obs_data_get_obj(settings, S_FONT);
	if (font) {
		obs_data_set_obj(style, S_FONT, font);
		obs_data_release(font);
	}
}

/* Settings for the FreeType 2 text source (macOS, Linux). Our settings use the
 * same keys, so they are passed through. */
[[maybe_unused]] obs_data_t *ft2_style(obs_data_t *settings)
{
	obs_data_t *style = obs_data_create();
	copy_font(settings, style);
	obs_data_set_int(style, S_COLOR1, obs_data_get_int(settings, S_COLOR1));
	obs_data_set_int(style, S_COLOR2, obs_data_get_int(settings, S_COLOR2));
	obs_data_set_bool(style, S_OUTLINE, obs_data_get_bool(settings, S_OUTLINE));
	obs_data_set_bool(style, S_DROP_SHADOW, obs_data_get_bool(settings, S_DROP_SHADOW));
	obs_data_set_bool(style, S_ANTIALIASING, obs_data_get_bool(settings, S_ANTIALIASING));
	obs_data_set_bool(style, "word_wrap", false);
	obs_data_set_bool(style, "from_file", false);
	obs_data_set_bool(style, "log_mode", false);
	return style;
}

/* 0xAABBGGRR color with alpha -> 0xBBGGRR color and 0-100 opacity. */
void split_color(uint32_t abgr, int64_t &color, int64_t &opacity)
{
	color = abgr & 0xFFFFFF;
	opacity = ((abgr >> 24) * 100 + 127) / 255;
}

/* Settings for the GDI+ text source (Windows). Colors are converted to its
 * color + opacity pair, and two different colors turn on its top-to-bottom
 * gradient, like the FreeType 2 source. GDI+ has no drop shadow. */
[[maybe_unused]] obs_data_t *gdiplus_style(obs_data_t *settings)
{
	obs_data_t *style = obs_data_create();
	copy_font(settings, style);

	uint32_t c1 = (uint32_t)obs_data_get_int(settings, S_COLOR1);
	uint32_t c2 = (uint32_t)obs_data_get_int(settings, S_COLOR2);
	int64_t color, opacity, color2, opacity2;
	split_color(c1, color, opacity);
	split_color(c2, color2, opacity2);
	obs_data_set_int(style, "color", color);
	obs_data_set_int(style, "opacity", opacity);
	obs_data_set_bool(style, "gradient", c1 != c2);
	obs_data_set_int(style, "gradient_color", color2);
	obs_data_set_int(style, "gradient_opacity", opacity2);
	obs_data_set_double(style, "gradient_dir", 90.0);

	obs_data_set_bool(style, "outline", obs_data_get_bool(settings, S_OUTLINE));
	obs_data_set_int(style, "outline_color", 0x000000);
	obs_data_set_int(style, "outline_opacity", 100);
	obs_data_set_int(style, "outline_size", 4);

	obs_data_set_bool(style, S_ANTIALIASING, obs_data_get_bool(settings, S_ANTIALIASING));
	obs_data_set_bool(style, "read_from_file", false);
	obs_data_set_bool(style, "chatlog", false);
	obs_data_set_bool(style, "extents", false);
	obs_data_set_bool(style, "vertical", false);
	return style;
}

obs_data_t *style_from_settings(obs_data_t *settings)
{
#ifdef _WIN32
	return gdiplus_style(settings);
#else
	return ft2_style(settings);
#endif
}

/* ---------------------------------------------------------------------- */
/* Procedures, called by the control dock (UI thread)                       */

countdown_data *cd_from(void *data)
{
	return static_cast<countdown_data *>(data);
}

void start_locked(countdown_data *cd, int64_t now)
{
	if (cd->running)
		return;
	if (cd->paused_remaining_ns <= 0) /* finished or empty: start over from the set time */
		reset_locked(cd);
	if (cd->paused_remaining_ns <= 0)
		return;
	cd->finished = false;
	cd->end_ns = now + cd->paused_remaining_ns;
	cd->running = true;
}

void pause_locked(countdown_data *cd, int64_t now)
{
	if (!cd->running)
		return;
	cd->paused_remaining_ns = remaining_locked(cd, now);
	cd->running = false;
}

void proc_start(void *data, calldata_t *)
{
	countdown_data *cd = cd_from(data);
	std::lock_guard<std::mutex> lock(cd->mtx);
	int64_t now = now_ns();
	check_finished_locked(cd, now);
	start_locked(cd, now);
}

void proc_pause(void *data, calldata_t *)
{
	countdown_data *cd = cd_from(data);
	std::lock_guard<std::mutex> lock(cd->mtx);
	int64_t now = now_ns();
	check_finished_locked(cd, now);
	pause_locked(cd, now);
}

void proc_toggle(void *data, calldata_t *)
{
	countdown_data *cd = cd_from(data);
	std::lock_guard<std::mutex> lock(cd->mtx);
	int64_t now = now_ns();
	check_finished_locked(cd, now);
	if (cd->running)
		pause_locked(cd, now);
	else
		start_locked(cd, now);
}

void proc_reset(void *data, calldata_t *)
{
	countdown_data *cd = cd_from(data);
	std::lock_guard<std::mutex> lock(cd->mtx);
	reset_locked(cd);
}

void proc_add(void *data, calldata_t *params)
{
	countdown_data *cd = cd_from(data);
	int64_t delta = calldata_int(params, "seconds") * NS_PER_SEC;
	const int64_t max_ns = (int64_t)MAX_TOTAL_SECONDS * NS_PER_SEC;

	std::lock_guard<std::mutex> lock(cd->mtx);
	int64_t now = now_ns();
	check_finished_locked(cd, now);

	int64_t left = std::clamp<int64_t>(remaining_locked(cd, now) + delta, 0, max_ns);
	if (cd->running) {
		if (left <= 0) {
			cd->running = false;
			cd->paused_remaining_ns = 0;
			cd->finished = true;
		} else {
			cd->end_ns = now + left;
		}
	} else {
		cd->paused_remaining_ns = left;
		if (left > 0)
			cd->finished = false;
	}
}

void proc_set(void *data, calldata_t *params)
{
	countdown_data *cd = cd_from(data);
	int64_t secs = std::clamp<int64_t>(calldata_int(params, "seconds"), 0, MAX_TOTAL_SECONDS);

	/* Store the new time in the source's settings so it is saved with the
	 * scene collection and comes back after OBS restarts. */
	obs_data_t *settings = obs_source_get_settings(cd->self);
	obs_data_set_int(settings, S_MINUTES, secs / 60);
	obs_data_set_int(settings, S_SECONDS, secs % 60);
	obs_data_release(settings);

	std::lock_guard<std::mutex> lock(cd->mtx);
	cd->duration_ns = secs * NS_PER_SEC;
	reset_locked(cd);
}

void proc_get_state(void *data, calldata_t *params)
{
	countdown_data *cd = cd_from(data);
	std::lock_guard<std::mutex> lock(cd->mtx);
	int64_t now = now_ns();
	check_finished_locked(cd, now);

	calldata_set_int(params, "remaining_ms", remaining_locked(cd, now) / NS_PER_MS);
	calldata_set_int(params, "duration_ms", cd->duration_ns / NS_PER_MS);
	calldata_set_bool(params, "running", cd->running);
	calldata_set_bool(params, "finished", cd->finished);
}

/* ---------------------------------------------------------------------- */
/* Source callbacks                                                         */

const char *countdown_get_name(void *)
{
	return obs_module_text("CountdownTimer");
}

void countdown_update(void *data, obs_data_t *settings)
{
	countdown_data *cd = cd_from(data);

	int64_t minutes = std::clamp<int64_t>(obs_data_get_int(settings, S_MINUTES), 0, MAX_MINUTES);
	int64_t seconds = std::clamp<int64_t>(obs_data_get_int(settings, S_SECONDS), 0, 59);
	int64_t duration = (minutes * 60 + seconds) * NS_PER_SEC;

	obs_data_t *style = style_from_settings(settings);

	std::lock_guard<std::mutex> lock(cd->mtx);
	/* Changing only the look (font, color...) leaves a running timer alone;
	 * changing the time sets it up again, stopped. */
	if (duration != cd->duration_ns) {
		cd->duration_ns = duration;
		reset_locked(cd);
	}
	if (cd->pending_style)
		obs_data_release(cd->pending_style);
	cd->pending_style = style;
	cd->shown_secs = -1;
}

void *countdown_create(obs_data_t *settings, obs_source_t *source)
{
	countdown_data *cd = new countdown_data();
	cd->self = source;

	countdown_update(cd, settings);

	/* The text itself is drawn by a private FreeType 2 text source, so the
	 * timer looks and renders exactly like OBS's own Text source. */
	obs_data_t *text_settings = style_from_settings(settings);
	char buf[32];
	format_mmss(display_seconds(cd->duration_ns), buf, sizeof(buf));
	obs_data_set_string(text_settings, "text", buf);
	cd->text = obs_source_create_private(TEXT_SOURCE_ID, "countdown_timer_text", text_settings);
	obs_data_release(text_settings);
	if (!cd->text)
		obs_log(LOG_WARNING, "could not create the text source '%s'", TEXT_SOURCE_ID);

	proc_handler_t *ph = obs_source_get_proc_handler(source);
	proc_handler_add(ph, "void countdown_toggle()", proc_toggle, cd);
	proc_handler_add(ph, "void countdown_start()", proc_start, cd);
	proc_handler_add(ph, "void countdown_pause()", proc_pause, cd);
	proc_handler_add(ph, "void countdown_reset()", proc_reset, cd);
	proc_handler_add(ph, "void countdown_add(int seconds)", proc_add, cd);
	proc_handler_add(ph, "void countdown_set(int seconds)", proc_set, cd);
	proc_handler_add(ph,
			 "void countdown_get_state(out int remaining_ms, out int duration_ms, "
			 "out bool running, out bool finished)",
			 proc_get_state, cd);

	return cd;
}

void countdown_destroy(void *data)
{
	countdown_data *cd = cd_from(data);
	obs_source_release(cd->text);
	if (cd->pending_style)
		obs_data_release(cd->pending_style);
	delete cd;
}

/* Runs every frame on the graphics thread, whether or not the source is
 * visible, so the timer keeps counting when its scene is not live. All
 * changes to the text source happen here, on this one thread. */
void countdown_tick(void *data, float)
{
	countdown_data *cd = cd_from(data);
	obs_data_t *style = nullptr;
	int64_t secs;

	{
		std::lock_guard<std::mutex> lock(cd->mtx);
		int64_t now = now_ns();
		check_finished_locked(cd, now);
		secs = display_seconds(remaining_locked(cd, now));
		style = cd->pending_style;
		cd->pending_style = nullptr;
		if (secs == cd->shown_secs && !style)
			return;
		cd->shown_secs = secs;
	}

	if (!cd->text) {
		obs_data_release(style);
		return;
	}

	obs_data_t *update = style ? style : obs_data_create();
	char buf[32];
	format_mmss(secs, buf, sizeof(buf));
	obs_data_set_string(update, "text", buf);
	obs_source_update(cd->text, update);
	obs_data_release(update);
}

void countdown_render(void *data, gs_effect_t *)
{
	countdown_data *cd = cd_from(data);
	if (cd->text)
		obs_source_video_render(cd->text);
}

uint32_t countdown_width(void *data)
{
	countdown_data *cd = cd_from(data);
	return cd->text ? obs_source_get_width(cd->text) : 0;
}

uint32_t countdown_height(void *data)
{
	countdown_data *cd = cd_from(data);
	return cd->text ? obs_source_get_height(cd->text) : 0;
}

void countdown_enum_sources(void *data, obs_source_enum_proc_t cb, void *param)
{
	countdown_data *cd = cd_from(data);
	if (cd->text)
		cb(cd->self, cd->text, param);
}

void countdown_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, S_MINUTES, 5);
	obs_data_set_default_int(settings, S_SECONDS, 0);

	obs_data_t *font = obs_data_create();
	obs_data_set_default_string(font, "face", DEFAULT_FACE);
	obs_data_set_default_int(font, "size", 128);
	obs_data_set_default_int(font, "flags", 0);
	obs_data_set_default_string(font, "style", "");
	obs_data_set_default_obj(settings, S_FONT, font);
	obs_data_release(font);

	obs_data_set_default_int(settings, S_COLOR1, 0xFFFFFFFF);
	obs_data_set_default_int(settings, S_COLOR2, 0xFFFFFFFF);
	obs_data_set_default_bool(settings, S_OUTLINE, false);
	obs_data_set_default_bool(settings, S_DROP_SHADOW, false);
	obs_data_set_default_bool(settings, S_ANTIALIASING, true);
}

obs_properties_t *countdown_properties(void *)
{
	obs_properties_t *props = obs_properties_create();

	obs_properties_t *time = obs_properties_create();
	obs_property_t *p = obs_properties_add_int(time, S_MINUTES, obs_module_text("Minutes"), 0, MAX_MINUTES, 1);
	obs_property_int_set_suffix(p, obs_module_text("MinutesSuffix"));
	p = obs_properties_add_int(time, S_SECONDS, obs_module_text("Seconds"), 0, 59, 1);
	obs_property_int_set_suffix(p, obs_module_text("SecondsSuffix"));
	obs_properties_add_group(props, "time_group", obs_module_text("SetTime"), OBS_GROUP_NORMAL, time);

	obs_properties_add_font(props, S_FONT, obs_module_text("Font"));
	obs_properties_add_color_alpha(props, S_COLOR1, obs_module_text("Color1"));
	obs_properties_add_color_alpha(props, S_COLOR2, obs_module_text("Color2"));
	obs_properties_add_bool(props, S_OUTLINE, obs_module_text("Outline"));
#ifndef _WIN32 /* the Windows text source has no drop shadow */
	obs_properties_add_bool(props, S_DROP_SHADOW, obs_module_text("DropShadow"));
#endif
	obs_properties_add_bool(props, S_ANTIALIASING, obs_module_text("Antialiasing"));

	return props;
}

} // namespace

void register_countdown_source(void)
{
	obs_source_info info = {};
	info.id = COUNTDOWN_SOURCE_ID;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW;
	info.get_name = countdown_get_name;
	info.create = countdown_create;
	info.destroy = countdown_destroy;
	info.update = countdown_update;
	info.get_defaults = countdown_defaults;
	info.get_properties = countdown_properties;
	info.get_width = countdown_width;
	info.get_height = countdown_height;
	info.video_tick = countdown_tick;
	info.video_render = countdown_render;
	info.enum_active_sources = countdown_enum_sources;
	info.enum_all_sources = countdown_enum_sources;
	info.icon_type = OBS_ICON_TYPE_TEXT;
	obs_register_source(&info);
}
