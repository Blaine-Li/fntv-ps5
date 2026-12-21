/*
 * evo_audio_out.h — media audio output path: decode → resample → AudioOut.
 *
 * Owns the AudioOut port handle, the block ring feeding it, the audio session
 * clock, the audio decode thread, and the audio-track switch. Verbatim move of
 * the audio-out / mix / AUDIO_TRACK_SWITCH regions from main.c — Track A step
 * A3 of docs/modularisation-plan.md.
 *
 * TRANSITIONAL: this module still reads a dozen playback-core globals from
 * main.c (screen, player_paused, video_clock_seconds, the subtitle/resume
 * state used by the track switch, ...) as plain externs, and main.c's
 * start_video_playback / stop_video_playback / seek still poke the audio-out
 * state exported below directly. Step A8 replaces both directions with the
 * evo_pb_*() façade (plan §4).
 */
#ifndef EVO_AUDIO_OUT_H
#define EVO_AUDIO_OUT_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>

#define EVO_AUDIO_MAX_CH    8
#define AUDIO_QUEUE_BLOCKS  64
#define AUDIO_BLOCK_SAMPLES 2048

/*
 * Samples travel as 32-bit float from the resampler to the audio port: a
 * 24-bit lossless track (TrueHD, DTS-HD MA, FLAC) keeps its full resolution
 * instead of being cut to 16 bits. If the console refuses a float port, the
 * output thread converts each block to 16-bit for an S16 port instead
 * (evo_audio_port_float = 0).
 */
typedef float evo_pcm_t;

/* Jelly5: the output's gain (0..1, ramped) and night mode (dynamic range
 * compression with the dialogue lifted), for everything that plays. */
void evo_audio_set_gain(float gain);
void evo_audio_set_night(int on);
/* Jelly5: playback speed, 0.5..2 (the sound time-stretched, the pitch kept). */
void evo_audio_set_speed(float speed);
float evo_audio_speed(void);
/* Jelly5: the speed of the sound being heard now (the picture's clock follows it). */
float evo_audio_play_speed(void);
/* Reset queued sound and clocks after both audio workers have parked or stopped. */
void evo_audio_reset_queue(void);
int evo_audio_queued_blocks(void);
int evo_audio_preroll_ready(void);   /* 1 once first post-open/seek audio PTS is decoded */
unsigned evo_audio_reset_gen(void);  /* bumps on every evo_audio_reset_queue() */
extern int evo_audio_port_float;
extern int evo_audio_output_mode; /* Jelly5: 0 auto, 1 stereo 2.0, 2 surround 7.1 */

/*
 * Short cold-start window after open/seek. The pre-roll barrier aligns v0 and
 * a0 before releasing both timelines together, so only a brief margin is
 * needed to avoid frame-1 jitter.
 */
#define EVO_AV_SYNC_SETTLE_SEC 0.15

/* ---------------------------------------------------------------------------
 * Audio-out session state. Owned by evo_audio_out.c; still written directly by
 * main.c's start_video_playback / stop_video_playback / seek path until A8.
 * ------------------------------------------------------------------------ */
extern int                audio_handle;
extern volatile long long audio_samples_played;
extern volatile double    audio_clock_seconds;
extern int                detected_audio_rate;

/*
 * Seek discard gate, in stream seconds, or -1.0 when no seek is settling.
 *
 * The video path throws away every decoded frame before the seek target
 * (pp_playback_push_frame) because the demuxer has to restart from the
 * keyframe at or before it. Without the same gate here the audio replays that
 * whole run-up, so the moment the picture resumes at the target the audio
 * clock is a GOP behind the video clock and the audio-master pacer in
 * decode_next_video_frame stalls the picture until audio covers the gap.
 * Set by the demux thread's seek; cleared by the first packet that reaches it.
 */
extern volatile double    audio_seek_discard_until;

/* Native audio decoder for the open stream, or NULL when it is on FFmpeg. */
struct evo_adec;
extern struct evo_adec   *g_adec;
extern volatile int       audio_thread_running;
extern pthread_t          audio_thread;
extern volatile int       audio_decode_thread_running;
extern pthread_t          audio_decode_thread;

/* Audio-track switch: the pending stream request and the label of the live
 * track. start_video_playback reads both while selecting streams. */
extern int  prospero_audio_requested_stream;
extern char prospero_audio_active_label[128];

/* Threads (spawned by main.c via pthread_create). */
void *audio_output_thread(void *arg);
void *audio_decode_thread_func(void *arg);

/* Build the "1/3  eng  eac3  6CH"-style label for a given audio stream. */
void prospero_audio_build_label(AVFormatContext *format, int selected_stream,
                                char *output, size_t output_size);

/* Audio track selection lives in evo::PlaybackController::switchAudioTrack()
 * and the AudioTrackPickerScreen; the old cycle entry point is gone. */

#ifdef __cplusplus
}
#endif

#endif /* EVO_AUDIO_OUT_H */
