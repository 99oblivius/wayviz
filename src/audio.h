/* wayviz — audio capture (native PipeWire).
 *
 * Captures the monitor of the default audio sink (what you hear), i.e. a
 * pw_stream with PW_KEY_STREAM_CAPTURE_SINK = "true", F32 interleaved at
 * the graph rate. Runs on its own pw_thread_loop; the realtime process
 * callback downmixes to mono and pushes into an internal lock-free ring.
 * audio_read() drains from the render thread and never blocks.
 *
 * A specific capture node may be selected instead of the default sink's
 * monitor — see audio_create()'s source parameter and audio_list().
 */
#pragma once
#include <stddef.h>

typedef struct WvzAudio WvzAudio;

/* Connect to PipeWire and start capturing. NULL with *err set on failure.
 *
 * source == NULL  → capture the default sink's monitor (what you hear).
 * source != NULL  → follow a specific audio node. A numeric source matches a
 *                   node's global id or object.serial; a textual source is a
 *                   case-insensitive substring matched against the node name
 *                   then description. Binds ONLY that node — never the default
 *                   mic — waiting while it is absent and re-binding when it
 *                   (re)appears (e.g. a browser that stops and resumes). Each
 *                   process registers a unique node name, so several instances
 *                   can run at once.
 */
WvzAudio *audio_create(const char *source, char **err);
void audio_destroy(WvzAudio *a);

/* Enumerate audio nodes and print an aligned table (id / kind / name /
 * description) to stdout. Connects to PipeWire on its own, never starts
 * capture, and fully cleans up. Returns 0 on success, non-zero with *err set
 * if the PipeWire daemon is unreachable. */
int audio_list(char **err);

/* Drain up to max_samples downmixed mono samples; returns count written. */
size_t audio_read(WvzAudio *a, float *mono, size_t max_samples);

/* Sample rate of the capture stream (valid after first data; default 48000). */
float audio_samplerate(const WvzAudio *a);
