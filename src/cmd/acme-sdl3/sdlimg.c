#include <SDL3/SDL.h>
#include <SDL3_image/SDL_image.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/*
 * Load an image file via SDL3_image and return a freshly malloc'd
 * tightly-packed RGBA32 buffer (byte order R, G, B, A).
 * Caller frees the returned buffer with free().
 */
unsigned char*
sdlimg_load_rgba(const char *path, int *outw, int *outh, char *errbuf, int errsz)
{
	SDL_Surface *raw, *conv;
	unsigned char *dst;
	int y, w, h, rowbytes;

	raw = IMG_Load(path);
	if(raw == NULL){
		if(errbuf && errsz > 0)
			snprintf(errbuf, (size_t)errsz, "%s", SDL_GetError());
		return NULL;
	}

	if(raw->format != SDL_PIXELFORMAT_RGBA32){
		conv = SDL_ConvertSurface(raw, SDL_PIXELFORMAT_RGBA32);
		SDL_DestroySurface(raw);
		if(conv == NULL){
			if(errbuf && errsz > 0)
				snprintf(errbuf, (size_t)errsz, "%s", SDL_GetError());
			return NULL;
		}
	}else
		conv = raw;

	w = conv->w;
	h = conv->h;
	if(w <= 0 || h <= 0){
		SDL_DestroySurface(conv);
		if(errbuf && errsz > 0)
			snprintf(errbuf, (size_t)errsz, "empty image");
		return NULL;
	}

	rowbytes = w * 4;
	dst = (unsigned char*)malloc((size_t)rowbytes * (size_t)h);
	if(dst == NULL){
		SDL_DestroySurface(conv);
		if(errbuf && errsz > 0)
			snprintf(errbuf, (size_t)errsz, "out of memory");
		return NULL;
	}

	if(SDL_MUSTLOCK(conv))
		SDL_LockSurface(conv);
	for(y = 0; y < h; y++)
		memcpy(dst + (size_t)y * rowbytes,
			(const unsigned char*)conv->pixels + (size_t)y * conv->pitch,
			(size_t)rowbytes);
	if(SDL_MUSTLOCK(conv))
		SDL_UnlockSurface(conv);

	SDL_DestroySurface(conv);
	*outw = w;
	*outh = h;
	return dst;
}
