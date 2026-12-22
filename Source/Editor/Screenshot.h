// Source/Editor/Screenshot.h
// Screenshot of what the renderer just drew (the `--screenshot` mode): read back the frame and write a PNG.

#pragma once

struct SDL_Renderer;
struct SDL_Surface;

namespace editor
{
	// Writes `picture` to `path` (UTF-8) as a PNG, whole or not at all: a failed write leaves the file that was there.
	// False (logged) when it is not written.
	bool SavePNGFile(SDL_Surface* picture, const char* path);

	// Reads the current render target of `renderer` (call after rendering, before presenting) and writes a PNG.
	bool SaveScreenshot(SDL_Renderer* renderer, const char* path);
} // namespace editor
