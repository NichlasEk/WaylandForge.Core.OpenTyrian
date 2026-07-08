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
#include "video.h"

#include "keyboard.h"
#include "opentyr.h"
#include "palette.h"
#include "video_scale.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

const char *const scaling_mode_names[ScalingMode_MAX] = {
	"Center",
	"Integer",
	"Fit 8:5",
	"Fit 4:3",
};

int fullscreen_display;
ScalingMode scaling_mode = SCALE_INTEGER;
static SDL_Rect last_output_rect = { 0, 0, vga_width, vga_height };

SDL_Surface *VGAScreen, *VGAScreenSeg;
SDL_Surface *VGAScreen2;
SDL_Surface *game_screen;

SDL_Window *main_window = NULL;
static SDL_Renderer *main_window_renderer = NULL;
SDL_PixelFormat *main_window_tex_format = NULL;
static SDL_Texture *main_window_texture = NULL;

static ScalerFunction scaler_function;
static FILE *wfex_file;
static int wfcore_socket_fd = -1;
static uint32_t *wfex_frame;
static size_t wfex_frame_pixels;
static uint64_t wfex_frame_index;
static uint64_t wfex_max_frames;
static uint32_t wfcore_last_buttons;
static uint8_t wfcore_input_buffer[256];
static size_t wfcore_input_buffer_used;
static bool wfcore_mode;

static void init_renderer(void);
static void deinit_renderer(void);
static void init_texture(void);
static void deinit_texture(void);
static void init_wfex_export(void);
static void deinit_wfex_export(void);
static void export_wfex_frame(SDL_Surface *);
static void apply_wfcore_buttons(uint32_t);
static bool write_all(int, const void *, size_t);
static void write_u32_le(FILE *, uint32_t);
static void write_i32_le(FILE *, int32_t);
static void write_u64_le(FILE *, uint64_t);

static int window_get_display_index(void);
static void window_center_in_display(int display_index);
static void calc_dst_render_rect(SDL_Surface *src_surface, SDL_Rect *dst_rect);
static void scale_and_flip(SDL_Surface *);

void init_video(void)
{
	wfcore_mode = getenv("OPENTYRIAN_WFCORE") != NULL;

	if (SDL_WasInit(SDL_INIT_VIDEO))
		return;

	if (SDL_InitSubSystem(SDL_INIT_VIDEO) == -1)
	{
		fprintf(stderr, "error: failed to initialize SDL video: %s\n", SDL_GetError());
		exit(1);
	}

	// Create the software surfaces that the game renders to. These are all 320x200x8 regardless
	// of the window size or monitor resolution.
	VGAScreen = VGAScreenSeg = SDL_CreateRGBSurface(0, vga_width, vga_height, 8, 0, 0, 0, 0);
	VGAScreen2 = SDL_CreateRGBSurface(0, vga_width, vga_height, 8, 0, 0, 0, 0);
	game_screen = SDL_CreateRGBSurface(0, vga_width, vga_height, 8, 0, 0, 0, 0);
	if (wfcore_mode)
	{
		main_window_tex_format = SDL_AllocFormat(SDL_PIXELFORMAT_RGB888);
		if (main_window_tex_format == NULL)
		{
			fprintf(stderr, "error: failed to allocate WF core pixel format: %s\n", SDL_GetError());
			exit(EXIT_FAILURE);
		}
	}
	init_wfex_export();

	// The game code writes to surface->pixels directly without locking, so make sure that we
	// indeed created software surfaces that support this.
	assert(!SDL_MUSTLOCK(VGAScreen));
	assert(!SDL_MUSTLOCK(VGAScreen2));
	assert(!SDL_MUSTLOCK(game_screen));

	JE_clr256(VGAScreen);

	if (wfcore_mode)
	{
		fprintf(stderr, "WF core headless video enabled\n");
		return;
	}

	// Create the window with a temporary initial size, hidden until we set up the
	// scaler and find the true window size
	main_window = SDL_CreateWindow("OpenTyrian",
		SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
		vga_width, vga_height, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN);

	if (main_window == NULL)
	{
		fprintf(stderr, "error: failed to create window: %s\n", SDL_GetError());
		exit(EXIT_FAILURE);
	}

	reinit_fullscreen(fullscreen_display);
	init_renderer();
	init_texture();
	init_scaler(scaler);

	SDL_ShowWindow(main_window);

	SDL_SetRenderDrawColor(main_window_renderer, 0, 0, 0, 255);
	SDL_RenderClear(main_window_renderer);
	SDL_RenderPresent(main_window_renderer);
}

void deinit_video(void)
{
	deinit_wfex_export();
	deinit_texture();
	deinit_renderer();

	if (main_window != NULL)
	{
		SDL_DestroyWindow(main_window);
		main_window = NULL;
	}

	SDL_FreeSurface(VGAScreenSeg);
	SDL_FreeSurface(VGAScreen2);
	SDL_FreeSurface(game_screen);

	SDL_QuitSubSystem(SDL_INIT_VIDEO);
}

static void init_renderer(void)
{
	main_window_renderer = SDL_CreateRenderer(main_window, -1, 0);

	if (main_window_renderer == NULL)
	{
		fprintf(stderr, "error: failed to create renderer: %s\n", SDL_GetError());
		exit(EXIT_FAILURE);
	}
}

static void deinit_renderer(void)
{
	if (main_window_renderer != NULL)
	{
		SDL_DestroyRenderer(main_window_renderer);
		main_window_renderer = NULL;
	}
}

static void init_texture(void)
{
	assert(main_window_renderer != NULL);

	int bpp = 32; // TODOSDL2
	Uint32 format = bpp == 32 ? SDL_PIXELFORMAT_RGB888 : SDL_PIXELFORMAT_RGB565;
	int scaler_w = scalers[scaler].width;
	int scaler_h = scalers[scaler].height;

	main_window_tex_format = SDL_AllocFormat(format);

	main_window_texture = SDL_CreateTexture(main_window_renderer, format, SDL_TEXTUREACCESS_STREAMING, scaler_w, scaler_h);

	if (main_window_texture == NULL)
	{
		fprintf(stderr, "error: failed to create scaler texture %dx%dx%s: %s\n", scaler_w, scaler_h, SDL_GetPixelFormatName(format), SDL_GetError());
		exit(EXIT_FAILURE);
	}
}

static void deinit_texture(void)
{
	if (main_window_texture != NULL)
	{
		SDL_DestroyTexture(main_window_texture);
		main_window_texture = NULL;
	}

	if (main_window_tex_format != NULL)
	{
		SDL_FreeFormat(main_window_tex_format);
		main_window_tex_format = NULL;
	}
}

static int window_get_display_index(void)
{
	return SDL_GetWindowDisplayIndex(main_window);
}

static void window_center_in_display(int display_index)
{
	int win_w, win_h;
	SDL_GetWindowSize(main_window, &win_w, &win_h);

	SDL_Rect bounds;
	SDL_GetDisplayBounds(display_index, &bounds);

	SDL_SetWindowPosition(main_window, bounds.x + (bounds.w - win_w) / 2, bounds.y + (bounds.h - win_h) / 2);
}

void reinit_fullscreen(int new_display)
{
	fullscreen_display = new_display;

	if (wfcore_mode)
	{
		return;
	}

	if (fullscreen_display >= SDL_GetNumVideoDisplays())
	{
		fullscreen_display = 0;
	}

	SDL_SetWindowFullscreen(main_window, SDL_FALSE);
	SDL_SetWindowSize(main_window, scalers[scaler].width, scalers[scaler].height);

	if (fullscreen_display == -1)
	{
		window_center_in_display(window_get_display_index());
	}
	else
	{
		window_center_in_display(fullscreen_display);

		if (SDL_SetWindowFullscreen(main_window, SDL_WINDOW_FULLSCREEN_DESKTOP) != 0)
		{
			reinit_fullscreen(-1);
			return;
		}
	}
}

void video_on_win_resize(void)
{
	int w, h;
	int scaler_w, scaler_h;

	// Tell video to reinit if the window was manually resized by the user.
	// Also enforce a minimum size on the window.

	SDL_GetWindowSize(main_window, &w, &h);
	scaler_w = scalers[scaler].width;
	scaler_h = scalers[scaler].height;

	if (w < scaler_w || h < scaler_h)
	{
		w = w < scaler_w ? scaler_w : w;
		h = h < scaler_h ? scaler_h : h;

		SDL_SetWindowSize(main_window, w, h);
	}
}

void toggle_fullscreen(void)
{
	if (fullscreen_display != -1)
		reinit_fullscreen(-1);
	else
		reinit_fullscreen(SDL_GetWindowDisplayIndex(main_window));
}

bool init_scaler(unsigned int new_scaler)
{
	if (new_scaler >= scalers_count)
		return false;

	if (wfcore_mode)
	{
		scaler = new_scaler;
		return true;
	}

	int w = scalers[new_scaler].width,
	    h = scalers[new_scaler].height;
	int bpp = main_window_tex_format->BitsPerPixel; // TODOSDL2

	deinit_texture();
	init_texture();

	if (fullscreen_display == -1)
	{
		// Changing scalers, when not in fullscreen mode, forces the window
		// to resize to exactly match the scaler's output dimensions.
		SDL_SetWindowSize(main_window, w, h);
		window_center_in_display(window_get_display_index());
	}

	switch (bpp)
	{
	case 32:
		scaler_function = scalers[scaler].scaler32;
		break;
	case 16:
		scaler_function = scalers[scaler].scaler16;
		break;
	default:
		scaler_function = NULL;
		break;
	}

	if (scaler_function == NULL)
	{
		assert(false);
		return false;
	}

	return true;
}

bool set_scaling_mode_by_name(const char *name)
{
	for (int i = 0; i < ScalingMode_MAX; ++i)
	{
		 if (strcmp(name, scaling_mode_names[i]) == 0)
		 {
			 scaling_mode = i;
			 return true;
		 }
	}
	return false;
}

void JE_clr256(SDL_Surface *screen)
{
	SDL_FillRect(screen, NULL, 0);
}

void JE_showVGA(void) 
{ 
	export_wfex_frame(VGAScreen);
	if (!wfcore_mode)
	{
		scale_and_flip(VGAScreen);
	}
}

static void init_wfex_export(void)
{
	const char *path = getenv("OPENTYRIAN_WFEX_PATH");
	const char *socket_path = getenv("WFCORE_SOCKET");
	if (socket_path != NULL && socket_path[0] != '\0')
	{
		wfcore_socket_fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (wfcore_socket_fd < 0)
		{
			fprintf(stderr, "warning: failed to create WF core socket\n");
			return;
		}

		struct sockaddr_un addr;
		memset(&addr, 0, sizeof(addr));
		addr.sun_family = AF_UNIX;
		snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
		if (connect(wfcore_socket_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
		{
			fprintf(stderr, "warning: failed to connect WF core socket '%s': %s\n", socket_path, strerror(errno));
			close(wfcore_socket_fd);
			wfcore_socket_fd = -1;
			return;
		}

		int flags = fcntl(wfcore_socket_fd, F_GETFL, 0);
		if (flags >= 0)
			fcntl(wfcore_socket_fd, F_SETFL, flags | O_NONBLOCK);
		fprintf(stderr, "WF core socket connected: %s\n", socket_path);
	}
	else
	{
		if (path == NULL || path[0] == '\0')
			return;

		wfex_file = fopen(path, "wb");
		if (wfex_file == NULL)
		{
			fprintf(stderr, "warning: failed to open WFEX export '%s'\n", path);
			return;
		}

		fprintf(stderr, "WFEX export enabled: %s\n", path);
	}

	wfex_frame = malloc((size_t)vga_width * (size_t)vga_height * sizeof(*wfex_frame));
	if (wfex_frame == NULL)
	{
		fprintf(stderr, "warning: failed to allocate WFEX frame buffer\n");
		if (wfex_file != NULL)
		{
			fclose(wfex_file);
			wfex_file = NULL;
		}
		if (wfcore_socket_fd >= 0)
		{
			close(wfcore_socket_fd);
			wfcore_socket_fd = -1;
		}
		return;
	}
	wfex_frame_pixels = (size_t)vga_width * (size_t)vga_height;

	const char *max_frames = getenv("OPENTYRIAN_WFEX_MAX_FRAMES");
	wfex_max_frames = max_frames != NULL ? strtoull(max_frames, NULL, 10) : 0;
}

static void deinit_wfex_export(void)
{
	free(wfex_frame);
	wfex_frame = NULL;
	wfex_frame_pixels = 0;
	if (wfex_file != NULL)
	{
		fclose(wfex_file);
		wfex_file = NULL;
	}
	if (wfcore_socket_fd >= 0)
	{
		close(wfcore_socket_fd);
		wfcore_socket_fd = -1;
	}
	wfcore_input_buffer_used = 0;
}

static void export_wfex_frame(SDL_Surface *surface)
{
	if (wfex_file == NULL && wfcore_socket_fd < 0)
		return;
	if (wfex_max_frames != 0 && wfex_frame_index >= wfex_max_frames)
		return;
	wfcorePollInput();

	assert(surface->format->BitsPerPixel == 8);
	size_t required_pixels = (size_t)surface->w * (size_t)surface->h;
	if (required_pixels == 0)
		return;
	if (wfex_frame_pixels < required_pixels)
	{
		uint32_t *new_frame = realloc(wfex_frame, required_pixels * sizeof(*wfex_frame));
		if (new_frame == NULL)
		{
			fprintf(stderr, "warning: failed to resize WFEX frame buffer to %dx%d\n", surface->w, surface->h);
			return;
		}
		wfex_frame = new_frame;
		wfex_frame_pixels = required_pixels;
	}

	Uint8 *pixels = surface->pixels;
	for (int y = 0; y < surface->h; y++)
	{
		Uint8 *row = pixels + y * surface->pitch;
		for (int x = 0; x < surface->w; x++)
		{
			Uint8 r, g, b;
			SDL_GetRGB(rgb_palette[row[x]], main_window_tex_format, &r, &g, &b);
			wfex_frame[y * surface->w + x] = 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
		}
	}

	if (wfcore_socket_fd >= 0)
	{
		uint8_t header[32] = {
			0x57, 0x46, 0x45, 0x58,
			(uint8_t)surface->w, (uint8_t)(surface->w >> 8), (uint8_t)(surface->w >> 16), (uint8_t)(surface->w >> 24),
			(uint8_t)surface->h, (uint8_t)(surface->h >> 8), (uint8_t)(surface->h >> 16), (uint8_t)(surface->h >> 24),
			(uint8_t)surface->w, (uint8_t)(surface->w >> 8), (uint8_t)(surface->w >> 16), (uint8_t)(surface->w >> 24),
		};
		uint64_t index = wfex_frame_index;
		int32_t byte_count = surface->w * surface->h * (int)sizeof(*wfex_frame);
		memcpy(header + 16, &index, sizeof(index));
		memcpy(header + 24, &byte_count, sizeof(byte_count));
		if (!write_all(wfcore_socket_fd, header, sizeof(header)) ||
		    !write_all(wfcore_socket_fd, wfex_frame, (size_t)byte_count))
		{
			close(wfcore_socket_fd);
			wfcore_socket_fd = -1;
			return;
		}
	}
	else
	{
		write_u32_le(wfex_file, 0x58454657u);
		write_i32_le(wfex_file, surface->w);
		write_i32_le(wfex_file, surface->h);
		write_i32_le(wfex_file, surface->w);
		write_u64_le(wfex_file, wfex_frame_index);
		write_i32_le(wfex_file, surface->w * surface->h * (int)sizeof(*wfex_frame));
		write_i32_le(wfex_file, 0);
		fwrite(wfex_frame, sizeof(*wfex_frame), (size_t)surface->w * (size_t)surface->h, wfex_file);
		fflush(wfex_file);
	}
	wfex_frame_index++;
}

void wfcorePollInput(void)
{
	if (wfcore_socket_fd < 0)
		return;

	for (;;)
	{
		if (wfcore_input_buffer_used == sizeof(wfcore_input_buffer))
		{
			wfcore_input_buffer_used = 0;
		}

		ssize_t read_count = recv(
			wfcore_socket_fd,
			wfcore_input_buffer + wfcore_input_buffer_used,
			sizeof(wfcore_input_buffer) - wfcore_input_buffer_used,
			MSG_DONTWAIT);
		if (read_count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;
		if (read_count <= 0)
			break;
		wfcore_input_buffer_used += (size_t)read_count;
	}

	size_t offset = 0;
	while (wfcore_input_buffer_used - offset >= 32)
	{
		const uint8_t *header = wfcore_input_buffer + offset;
		if (memcmp(header, "WFIN", 4) == 0)
		{
			uint32_t buttons;
			memcpy(&buttons, header + 8, sizeof(buttons));
			apply_wfcore_buttons(buttons);
			offset += 32;
			continue;
		}
		offset++;
	}

	if (offset > 0)
	{
		memmove(wfcore_input_buffer, wfcore_input_buffer + offset, wfcore_input_buffer_used - offset);
		wfcore_input_buffer_used -= offset;
	}
}

static void apply_wfcore_buttons(uint32_t buttons)
{
	uint32_t pressed = buttons & ~wfcore_last_buttons;
	keysactive[SDL_SCANCODE_ESCAPE] = (buttons & (1u << 0)) != 0;
	keysactive[SDL_SCANCODE_UP] = (buttons & (1u << 1)) != 0;
	keysactive[SDL_SCANCODE_DOWN] = (buttons & (1u << 2)) != 0;
	keysactive[SDL_SCANCODE_LEFT] = (buttons & (1u << 3)) != 0;
	keysactive[SDL_SCANCODE_RIGHT] = (buttons & (1u << 4)) != 0;
	keysactive[SDL_SCANCODE_RETURN] = (buttons & ((1u << 5) | (1u << 7) | (1u << 11))) != 0;
	keysactive[SDL_SCANCODE_SPACE] = (buttons & ((1u << 6) | (1u << 10))) != 0;
	keysactive[SDL_SCANCODE_LCTRL] = (buttons & (1u << 8)) != 0;
	keysactive[SDL_SCANCODE_LALT] = (buttons & (1u << 9)) != 0;

	if ((pressed & (1u << 0)) != 0) wfcorePushKeyInput(SDL_SCANCODE_ESCAPE);
	if ((pressed & (1u << 1)) != 0) wfcorePushKeyInput(SDL_SCANCODE_UP);
	if ((pressed & (1u << 2)) != 0) wfcorePushKeyInput(SDL_SCANCODE_DOWN);
	if ((pressed & (1u << 3)) != 0) wfcorePushKeyInput(SDL_SCANCODE_LEFT);
	if ((pressed & (1u << 4)) != 0) wfcorePushKeyInput(SDL_SCANCODE_RIGHT);
	if ((pressed & (1u << 5)) != 0) wfcorePushKeyInput(SDL_SCANCODE_RETURN);
	if ((pressed & (1u << 6)) != 0) wfcorePushKeyInput(SDL_SCANCODE_SPACE);
	if ((pressed & (1u << 7)) != 0) wfcorePushKeyInput(SDL_SCANCODE_RETURN);
	if ((pressed & (1u << 8)) != 0) wfcorePushKeyInput(SDL_SCANCODE_LCTRL);
	if ((pressed & (1u << 9)) != 0) wfcorePushKeyInput(SDL_SCANCODE_LALT);
	if ((pressed & (1u << 10)) != 0) wfcorePushKeyInput(SDL_SCANCODE_SPACE);
	if ((pressed & (1u << 11)) != 0) wfcorePushKeyInput(SDL_SCANCODE_RETURN);
	wfcore_last_buttons = buttons;
}

static bool write_all(int fd, const void *buffer, size_t size)
{
	const uint8_t *bytes = buffer;
	while (size > 0)
	{
		ssize_t written = send(fd, bytes, size, 0);
		if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
		{
			SDL_Delay(1);
			continue;
		}
		if (written <= 0)
			return false;
		bytes += written;
		size -= (size_t)written;
	}
	return true;
}

static void write_u32_le(FILE *file, uint32_t value)
{
	uint8_t bytes[4] = {
		(uint8_t)value,
		(uint8_t)(value >> 8),
		(uint8_t)(value >> 16),
		(uint8_t)(value >> 24),
	};
	fwrite(bytes, sizeof(bytes), 1, file);
}

static void write_i32_le(FILE *file, int32_t value)
{
	write_u32_le(file, (uint32_t)value);
}

static void write_u64_le(FILE *file, uint64_t value)
{
	for (int i = 0; i < 8; i++)
		fputc((int)((value >> (i * 8)) & 0xff), file);
}

static void calc_dst_render_rect(SDL_Surface *const src_surface, SDL_Rect *const dst_rect)
{
	// Decides how the logical output texture (after software scaling applied) will fit
	// in the window.

	int win_w, win_h;
	SDL_GetWindowSize(main_window, &win_w, &win_h);

	int maxh_width, maxw_height;

	switch (scaling_mode)
	{
	case SCALE_CENTER:
		SDL_QueryTexture(main_window_texture, NULL, NULL, &dst_rect->w, &dst_rect->h);
		break;
	case SCALE_INTEGER:
		dst_rect->w = src_surface->w;
		dst_rect->h = src_surface->h;
		while (dst_rect->w + src_surface->w <= win_w && dst_rect->h + src_surface->h <= win_h)
		{
			dst_rect->w += src_surface->w;
			dst_rect->h += src_surface->h;
		}
		break;
	case SCALE_ASPECT_8_5:
		maxh_width = win_h * (8.f / 5.f);
		maxw_height = win_w * (5.f / 8.f);

		if (maxh_width > win_w)
		{
			dst_rect->w = win_w;
			dst_rect->h = maxw_height;
		}
		else
		{
			dst_rect->w = maxh_width;
			dst_rect->h = win_h;
		}
		break;
	case SCALE_ASPECT_4_3:
		maxh_width = win_h * (4.f / 3.f);
		maxw_height = win_w * (3.f / 4.f);

		if (maxh_width > win_w)
		{
			dst_rect->w = win_w;
			dst_rect->h = maxw_height;
		}
		else
		{
			dst_rect->w = maxh_width;
			dst_rect->h = win_h;
		}
		break;
	case ScalingMode_MAX:
		assert(false);
		break;
	}

	dst_rect->x = (win_w - dst_rect->w) / 2;
	dst_rect->y = (win_h - dst_rect->h) / 2;
}

static void scale_and_flip(SDL_Surface *src_surface)
{
	assert(src_surface->format->BitsPerPixel == 8);

	// Do software scaling
	assert(scaler_function != NULL);
	scaler_function(src_surface, main_window_texture);

	SDL_Rect dst_rect;
	calc_dst_render_rect(src_surface, &dst_rect);

	// Clear the window and blit the output texture to it
	SDL_SetRenderDrawColor(main_window_renderer, 0, 0, 0, 255);
	SDL_RenderClear(main_window_renderer);
	SDL_RenderCopy(main_window_renderer, main_window_texture, NULL, &dst_rect);
	SDL_RenderPresent(main_window_renderer);

	// Save output rect to be used by mouse functions
	last_output_rect = dst_rect;
}

/** Maps a specified point in game screen coordinates to window coordinates. */
void mapScreenPointToWindow(Sint32 *const inout_x, Sint32 *const inout_y)
{
	*inout_x = (2 * *inout_x + 1) * last_output_rect.w / (2 * VGAScreen->w) + last_output_rect.x;
	*inout_y = (2 * *inout_y + 1) * last_output_rect.h / (2 * VGAScreen->h) + last_output_rect.y;
}

/** Maps a specified point in window coordinates to game screen coordinates. */
void mapWindowPointToScreen(Sint32 *const inout_x, Sint32 *const inout_y)
{
	*inout_x = (2 * (*inout_x - last_output_rect.x) + 1) * VGAScreen->w / (2 * last_output_rect.w);
	*inout_y = (2 * (*inout_y - last_output_rect.y) + 1) * VGAScreen->h / (2 * last_output_rect.h);
}

/** Scales a distance in window coordinates to game screen coordinates. */
void scaleWindowDistanceToScreen(Sint32 *const inout_x, Sint32 *const inout_y)
{
	*inout_x = (2 * *inout_x + 1) * VGAScreen->w / (2 * last_output_rect.w);
	*inout_y = (2 * *inout_y + 1) * VGAScreen->h / (2 * last_output_rect.h);
}
