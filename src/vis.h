/*
 * VitaSaver - visualization engine
 * Portable, integer-only (safe to run in a Vita kernel thread).
 * Renders an 8-bit indexed image + 256-colour palette.
 *
 * vis.c is compiled once per drawing resolution (quality setting); each copy
 * exports its functions through one vis_api_t:
 *   vis_lo  480x272  (shown with a software 2x scale)
 *   vis_md  640x368  (scaled to the screen by the display hardware)
 *   vis_hi  720x408  (scaled to the screen by the display hardware)
 */
#pragma once
#include <stdint.h>

#ifndef VIS_W           /* set per build; this default is for tools */
#define VIS_W 720
#define VIS_H 408
#endif
#define VIS_NPIX (VIS_W * VIS_H)
/* working memory needed by init(): 8 planes of VIS_NPIX bytes */
#define VIS_MEM_SIZE (8 * VIS_NPIX)

enum {
	VIS_NEOUNIVERSE = 0,
	VIS_XOO,
	VIS_WAVES,
	VIS_WARP,
	VIS_SWIRL,
	VIS_VEINS,
	VIS_COUNT
};

typedef struct {
	int         w, h;                    /* drawing resolution              */
	uint32_t    mem_size;                /* bytes init() needs              */
	void        (*init)(void *mem);
	void        (*start)(int which, uint32_t seed); /* select effect, reset */
	int         (*current)(void);
	void        (*render)(uint32_t ms);  /* ms = time since the start       */
	void        (*show_label)(uint32_t ms_now, uint32_t duration_ms);
	void        (*set_master)(int bright); /* 0..256, fade-out before sleep */
	const char *(*name)(int which);
	/* latest finished frame (safe to read while the next one is rendered) */
	const uint8_t *(*front)(const uint32_t **palette_abgr);
} vis_api_t;

extern const vis_api_t vis_lo, vis_md, vis_hi;
