/* 
 * OpenTyrian: A modern cross-platform port of Tyrian
 * Copyright (C) The OpenTyrian Development Team
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */
#include "loudness.h"

#include "file.h"
#include "lds_play.h"
#include "nortsong.h"
#include "opentyr.h"
#include "params.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define OUTPUT_QUALITY 4  // 44.1 kHz
#define WFCORE_AUDIO_RATE 48000
#define WFCORE_AUDIO_PACKET_FRAMES 1024
#define WFCORE_AUDIO_PREBUFFER_PACKETS 8
#define WFCORE_AUDIO_SOCKET_PATH "/tmp/waylandforge-audio.sock"

int audioSampleRate = 0;

bool music_stopped = true;
unsigned int song_playing = 0;

bool audio_disabled = false, music_disabled = false, samples_disabled = false;

static SDL_AudioDeviceID audioDevice = 0;
static SDL_Thread *wfcoreAudioThread = NULL;
static SDL_mutex *wfcoreAudioMutex = NULL;
static SDL_atomic_t wfcoreAudioRunning;

static Uint8 musicVolume = 255;
static Uint8 sampleVolume = 255;

static const float volumeRange = 30.0f;  // dB

// Fixed point Q20.12; needs to be able to store (10 * INT16_MIN/MAX)
static Sint32 volumeFactorTable[256];
#define TO_FIXED(x) ((Sint32)((x) * (1 << 12)))
#define FIXED_TO_INT(x) ((Sint32)((x) >> 12))

// Twice the Loudness update rate (in updates/second).  In Tyrian, Loudness
// updates were performed at the same rate as the game timer, which varied
// depending on the game speed (~69.57 Hz at most game speeds).  We don't have
// the same limitations, so we'll keep the update rate constant, but we do want
// to stick to integer math, so we'll update at 69.5 Hz.
static const int ldsUpdate2Rate = 139;  // 69.5 * 2

static int samplesPerLdsUpdate;
static int samplesPerLdsUpdateFrac;

static int samplesUntilLdsUpdate = 0;
static int samplesUntilLdsUpdateFrac = 0;

static FILE *music_file = NULL;
static Uint32 *song_offset;
static Uint16 song_count = 0;

#define CHANNEL_COUNT 8
static const Sint16 *channelSamples[CHANNEL_COUNT];
static size_t channelSampleCount[CHANNEL_COUNT] = { 0 };
static Uint8 channelVolume[CHANNEL_COUNT];
#define CHANNEL_VOLUME_LEVELS 8

static void audioCallback(void *userdata, Uint8 *stream, int size);
static void init_audio_mixer_state(int sample_rate);
static bool start_wfcore_audio(void);
static void stop_wfcore_audio(void);
static int wfcore_audio_thread_main(void *userdata);
static bool wfcore_send_audio_block(uint32_t frames);
static void lock_audio_state(void);
static void unlock_audio_state(void);
static bool wfcore_send_audio_packet(const float *samples, uint32_t frames);
static bool wfcore_send_all(int fd, const void *buffer, size_t size);
static void write_u16_le(uint8_t *target, uint16_t value);
static void write_u32_le(uint8_t *target, uint32_t value);

static void load_song(unsigned int song_num);

bool init_audio(void)
{
	if (audio_disabled)
		return false;

	if (getenv("OPENTYRIAN_WFCORE") != NULL)
	{
		init_audio_mixer_state(WFCORE_AUDIO_RATE);
		if (!start_wfcore_audio())
		{
			audio_disabled = true;
			return false;
		}
		fprintf(stderr, "WF core audio enabled: %d Hz F32 stereo WFAU\n", audioSampleRate);
		return true;
	}

	SDL_AudioSpec ask, got;

	ask.freq = 11025 * OUTPUT_QUALITY;
	ask.format = AUDIO_S16SYS;
	ask.channels = 1;
	ask.samples = 256 * OUTPUT_QUALITY; // ~23 ms
	ask.callback = audioCallback;

	if (SDL_InitSubSystem(SDL_INIT_AUDIO))
	{
		fprintf(stderr, "error: failed to initialize SDL audio: %s\n", SDL_GetError());
		audio_disabled = true;
		return false;
	}

	int allowedChanges = SDL_AUDIO_ALLOW_FREQUENCY_CHANGE;
#if SDL_VERSION_ATLEAST(2, 0, 9)
	allowedChanges |= SDL_AUDIO_ALLOW_SAMPLES_CHANGE;
#endif
	audioDevice = SDL_OpenAudioDevice(/*device*/ NULL, /*iscapture*/ 0, &ask, &got, allowedChanges);

	if (audioDevice == 0)
	{
		fprintf(stderr, "error: SDL failed to open audio device: %s\n", SDL_GetError());
		audio_disabled = true;
		return false;
	}

	init_audio_mixer_state(got.freq);

	SDL_PauseAudioDevice(audioDevice, 0); // unpause

	return true;
}

static void init_audio_mixer_state(int sample_rate)
{
	audioSampleRate = sample_rate;

	samplesPerLdsUpdate = 2 * (audioSampleRate / ldsUpdate2Rate);
	samplesPerLdsUpdateFrac = 2 * (audioSampleRate % ldsUpdate2Rate);

	volumeFactorTable[0] = 0;
	for (size_t i = 1; i < 256; ++i)
		volumeFactorTable[i] = TO_FIXED(powf(10, (255 - i) * (-volumeRange / (20.0f * 255))));

	opl_init();
}

static void audioCallback(void *userdata, Uint8 *stream, int size)
{
	(void)userdata;

	Sint16 *const samples = (Sint16 *)stream;
	const int samplesCount = size / sizeof (Sint16);

	if (!music_disabled && !music_stopped)
	{
		Sint16 *remaining = samples;
		int remainingCount = samplesCount;
		while (remainingCount > 0)
		{
			if (samplesUntilLdsUpdate == 0)
			{
				lds_update();

				// The number of samples that should be produced per Loudness
				// update is not an integer, but we can only produce an integer
				// number of samples, so we accumulate the fractional samples
				// until it amounts to a whole sample.
				samplesUntilLdsUpdate += samplesPerLdsUpdate;
				samplesUntilLdsUpdateFrac += samplesPerLdsUpdateFrac;
				if (samplesUntilLdsUpdateFrac >= ldsUpdate2Rate)
				{
					samplesUntilLdsUpdate += 1;
					samplesUntilLdsUpdateFrac -= ldsUpdate2Rate;
				}
			}

			int count = MIN(samplesUntilLdsUpdate, remainingCount);

			opl_update(remaining, count);

			remaining += count;
			remainingCount -= count;

			samplesUntilLdsUpdate -= count;
		}
	}
	else
	{
		for (int i = 0; i < samplesCount; ++i)
			samples[i] = 0;
	}

	Sint32 musicVolumeFactor = volumeFactorTable[musicVolume];
	musicVolumeFactor *= 2;  // OPL emulator is too quiet

	if (samples_disabled && !music_disabled)
	{
		// Mix music
		Sint16 *remaining = samples;
		int remainingCount = samplesCount;
		while (remainingCount > 0)
		{
			Sint32 sample = *remaining * musicVolumeFactor;

			sample = FIXED_TO_INT(sample);
			*remaining = MIN(MAX(INT16_MIN, sample), INT16_MAX);

			remaining += 1;
			remainingCount -= 1;
		}
	}
	else if (!samples_disabled)
	{
		Sint32 sampleVolumeFactor = volumeFactorTable[sampleVolume];
		Sint32 sampleVolumeFactors[CHANNEL_VOLUME_LEVELS];
		for (int i = 0; i < CHANNEL_VOLUME_LEVELS; ++i)
			sampleVolumeFactors[i] = sampleVolumeFactor * (i + 1) / CHANNEL_VOLUME_LEVELS;

		// Mix music and channels
		Sint16 *remaining = samples;
		int remainingCount = samplesCount;
		while (remainingCount > 0)
		{
			Sint32 sample = *remaining * musicVolumeFactor;

			for (size_t i = 0; i < CHANNEL_COUNT; ++i)
			{
				if (channelSampleCount[i] > 0)
				{
					sample += *channelSamples[i] * sampleVolumeFactors[channelVolume[i]];

					channelSamples[i] += 1;
					channelSampleCount[i] -= 1;
				}
			}

			sample = FIXED_TO_INT(sample);
			*remaining = MIN(MAX(INT16_MIN, sample), INT16_MAX);

			remaining += 1;
			remainingCount -= 1;
		}
	}
}

void deinit_audio(void)
{
	if (audio_disabled)
		return;

	stop_wfcore_audio();

	if (audioDevice != 0)
	{
		SDL_PauseAudioDevice(audioDevice, 1); // pause
		SDL_CloseAudioDevice(audioDevice);
		audioDevice = 0;
	}

	if (audioDevice != 0 || SDL_WasInit(SDL_INIT_AUDIO))
		SDL_QuitSubSystem(SDL_INIT_AUDIO);

	memset(channelSampleCount, 0, sizeof channelSampleCount);

	lds_free();
}

static bool start_wfcore_audio(void)
{
	wfcoreAudioMutex = SDL_CreateMutex();
	if (wfcoreAudioMutex == NULL)
	{
		fprintf(stderr, "error: failed to create WF core audio mutex: %s\n", SDL_GetError());
		return false;
	}

	SDL_AtomicSet(&wfcoreAudioRunning, 1);
	wfcoreAudioThread = SDL_CreateThread(wfcore_audio_thread_main, "wfcore-audio", NULL);
	if (wfcoreAudioThread == NULL)
	{
		fprintf(stderr, "error: failed to create WF core audio thread: %s\n", SDL_GetError());
		SDL_AtomicSet(&wfcoreAudioRunning, 0);
		SDL_DestroyMutex(wfcoreAudioMutex);
		wfcoreAudioMutex = NULL;
		return false;
	}

	return true;
}

static void stop_wfcore_audio(void)
{
	if (wfcoreAudioThread != NULL)
	{
		SDL_AtomicSet(&wfcoreAudioRunning, 0);
		SDL_WaitThread(wfcoreAudioThread, NULL);
		wfcoreAudioThread = NULL;
	}

	if (wfcoreAudioMutex != NULL)
	{
		SDL_DestroyMutex(wfcoreAudioMutex);
		wfcoreAudioMutex = NULL;
	}
}

static int wfcore_audio_thread_main(void *userdata)
{
	(void)userdata;
	const uint32_t packet_ms = (WFCORE_AUDIO_PACKET_FRAMES * 1000u) / WFCORE_AUDIO_RATE;
	const uint32_t packet_ms_remainder = (WFCORE_AUDIO_PACKET_FRAMES * 1000u) % WFCORE_AUDIO_RATE;
	uint32_t sleep_remainder = 0;
	uint32_t next_tick = SDL_GetTicks();

	for (int i = 0; i < WFCORE_AUDIO_PREBUFFER_PACKETS && SDL_AtomicGet(&wfcoreAudioRunning); i++)
		(void)wfcore_send_audio_block(WFCORE_AUDIO_PACKET_FRAMES);

	while (SDL_AtomicGet(&wfcoreAudioRunning))
	{
		(void)wfcore_send_audio_block(WFCORE_AUDIO_PACKET_FRAMES);

		next_tick += packet_ms;
		sleep_remainder += packet_ms_remainder;
		if (sleep_remainder >= WFCORE_AUDIO_RATE)
		{
			next_tick += 1;
			sleep_remainder -= WFCORE_AUDIO_RATE;
		}
		uint32_t now = SDL_GetTicks();
		if ((int32_t)(next_tick - now) > 0)
		{
			SDL_Delay(next_tick - now);
		}
		else
		{
			next_tick = now;
			SDL_Delay(1);
		}
	}

	return 0;
}

static bool wfcore_send_audio_block(uint32_t frames)
{
	Sint16 mono[WFCORE_AUDIO_PACKET_FRAMES];
	float stereo[WFCORE_AUDIO_PACKET_FRAMES * 2];

	if (frames > WFCORE_AUDIO_PACKET_FRAMES)
		frames = WFCORE_AUDIO_PACKET_FRAMES;

	lock_audio_state();
	audioCallback(NULL, (Uint8 *)mono, (int)(frames * sizeof(*mono)));
	unlock_audio_state();

	for (uint32_t i = 0; i < frames; i++)
	{
		float sample = (float)mono[i] / 32768.0f;
		stereo[i * 2 + 0] = sample;
		stereo[i * 2 + 1] = sample;
	}

	return wfcore_send_audio_packet(stereo, frames);
}

void load_music(void)  // FKA NortSong.loadSong
{
	if (music_file == NULL)
	{
		music_file = dir_fopen_die(data_dir(), "music.mus", "rb");

		fread_u16_die(&song_count, 1, music_file);

		song_offset = malloc((song_count + 1) * sizeof(*song_offset));

		fread_u32_die(song_offset, song_count, music_file);

		song_offset[song_count] = ftell_eof(music_file);
	}
}

static void load_song(unsigned int song_num)  // FKA NortSong.loadSong
{
	if (song_num < song_count)
	{
		unsigned int song_size = song_offset[song_num + 1] - song_offset[song_num];
		lds_load(music_file, song_offset[song_num], song_size);
	}
	else
	{
		fprintf(stderr, "warning: failed to load song %d\n", song_num + 1);
	}
}

void play_song(unsigned int song_num)  // FKA NortSong.playSong
{
	if (audio_disabled)
		return;

	if (song_num != song_playing)
	{
		lock_audio_state();

		music_stopped = true;

		unlock_audio_state();

		load_song(song_num);

		song_playing = song_num;
	}

	lock_audio_state();

	music_stopped = false;

	unlock_audio_state();
}

void restart_song(void)  // FKA Player.selectSong(1)
{
	if (audio_disabled)
		return;

	lock_audio_state();

	lds_rewind();

	music_stopped = false;

	unlock_audio_state();
}

void stop_song(void)  // FKA Player.selectSong(0)
{
	if (audio_disabled)
		return;

	lock_audio_state();

	music_stopped = true;

	unlock_audio_state();
}

void fade_song(void)  // FKA Player.selectSong($C001)
{
	if (audio_disabled)
		return;

	lock_audio_state();

	lds_fade(1);

	unlock_audio_state();
}

void set_volume(Uint8 musicVolume_, Uint8 sampleVolume_)  // FKA NortSong.setVol and Player.setVol
{
	if (audio_disabled)
		return;

	lock_audio_state();

	musicVolume = musicVolume_;
	sampleVolume = sampleVolume_;

	unlock_audio_state();
}

void multiSamplePlay(const Sint16 *samples, size_t sampleCount, Uint8 chan, Uint8 vol)  // FKA Player.multiSamplePlay
{
	assert(chan < CHANNEL_COUNT);
	assert(vol < CHANNEL_VOLUME_LEVELS);

	if (audio_disabled || samples_disabled)
		return;

	lock_audio_state();

	channelSamples[chan] = samples;
	channelSampleCount[chan] = sampleCount;
	channelVolume[chan] = vol;

	unlock_audio_state();
}

static void lock_audio_state(void)
{
	if (wfcoreAudioMutex != NULL)
		SDL_LockMutex(wfcoreAudioMutex);
	else if (audioDevice != 0)
		SDL_LockAudioDevice(audioDevice);
}

static void unlock_audio_state(void)
{
	if (wfcoreAudioMutex != NULL)
		SDL_UnlockMutex(wfcoreAudioMutex);
	else if (audioDevice != 0)
		SDL_UnlockAudioDevice(audioDevice);
}

static bool wfcore_send_audio_packet(const float *samples, uint32_t frames)
{
	static bool reported_enabled;
	static bool reported_error;
	const char *socket_path = getenv("WFAUDIO_SOCKET");
	if (socket_path == NULL || socket_path[0] == '\0')
		socket_path = WFCORE_AUDIO_SOCKET_PATH;

	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return false;

	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
	{
		if (!reported_error)
		{
			fprintf(stderr, "warning: failed to connect WF audio socket '%s': %s\n", socket_path, strerror(errno));
			reported_error = true;
		}
		close(fd);
		return false;
	}

	uint32_t payload_bytes = frames * 2u * (uint32_t)sizeof(float);
	uint8_t header[24] = { 'W', 'F', 'A', 'U' };
	write_u16_le(header + 4, 1);
	write_u16_le(header + 6, 1);
	write_u32_le(header + 8, WFCORE_AUDIO_RATE);
	write_u16_le(header + 12, 2);
	write_u16_le(header + 14, 0);
	write_u32_le(header + 16, frames);
	write_u32_le(header + 20, payload_bytes);

	if (!wfcore_send_all(fd, header, sizeof(header)) ||
	    !wfcore_send_all(fd, samples, payload_bytes))
	{
		if (!reported_error)
		{
			fprintf(stderr, "warning: failed to write WF audio packet: %s\n", strerror(errno));
			reported_error = true;
		}
		close(fd);
		return false;
	}

	close(fd);
	if (!reported_enabled)
	{
		fprintf(stderr, "WF core audio socket connected: %s\n", socket_path);
		reported_enabled = true;
	}
	return true;
}

static bool wfcore_send_all(int fd, const void *buffer, size_t size)
{
	const uint8_t *bytes = buffer;
	while (size > 0)
	{
		ssize_t written = send(fd, bytes, size, MSG_NOSIGNAL);
		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0)
			return false;
		bytes += written;
		size -= (size_t)written;
	}
	return true;
}

static void write_u16_le(uint8_t *target, uint16_t value)
{
	target[0] = (uint8_t)value;
	target[1] = (uint8_t)(value >> 8);
}

static void write_u32_le(uint8_t *target, uint32_t value)
{
	target[0] = (uint8_t)value;
	target[1] = (uint8_t)(value >> 8);
	target[2] = (uint8_t)(value >> 16);
	target[3] = (uint8_t)(value >> 24);
}
