/*
 * VitaSaver 1.0 - screensaver kernel plugin for PS Vita (taiHEN)
 *
 *  - No input for <idle_seconds> (default 30), on the home screen with no
 *    game or app open (not even in the background) -> screensaver starts.
 *  - It shows for the Vita's own standby time (Settings > Power Save
 *    Settings), then the Vita sleeps. Standby Off = until you touch it.
 *  - Any button, stick, front or back touch closes it; apps get none of that
 *    input. L / R while it shows switches the effect (and remembers it).
 *  - Never starts while the Vita sleeps or its screen is off.
 *  - Draws into its own framebuffer on the overlay plane, so it costs the app
 *    nothing. Built without NEON/VFP (-mgeneral-regs-only): safe in a kernel
 *    thread.
 *
 * Config: ux0:data/vitasaver/config.txt (created on first run)
 * Log:    ux0:data/vitasaver/log.txt (start / stop and errors only)
 */
#include <psp2kern/kernel/modulemgr.h>
#include <psp2kern/kernel/threadmgr.h>
#include <psp2kern/kernel/sysmem.h>
#include <psp2kern/kernel/suspend.h>
#include <psp2kern/kernel/iofilemgr.h>
#include <psp2kern/ctrl.h>
#include <psp2kern/display.h>
#include <psp2kern/power.h>
#include <psp2kern/kernel/sysmem/data_transfers.h>
#include <psp2kern/kernel/sysroot.h>
#include <psp2kern/kernel/threadmgr/misc.h>
#include <psp2kern/kernel/processmgr.h>
#include <psp2kern/registrymgr.h>
#include <taihen.h>

#include "vis.h"

#define CFG_DIR  "ux0:data/vitasaver"
#define CFG_PATH "ux0:data/vitasaver/config.txt"
#define LOG_PATH "ux0:data/vitasaver/log.txt"

/* ksceTouchPeek is exported by SceTouchForDriver but not declared in every
 * SDK version, so declare it here with an opaque buffer. */
int ksceTouchPeek(SceUInt32 port, void *pData, SceUInt32 nBufs);
int ksceTouchSetSamplingState(SceUInt32 port, int state);
typedef struct {
	uint64_t timeStamp;
	uint32_t status;
	uint32_t reportNum;
	uint8_t  reports[8 * 16];
} touch_data_t;

/* buttons that count as "user activity" */
#define BTN_L      0x00000100u  /* L trigger */
#define BTN_R      0x00000200u  /* R trigger */
#define BTN_L1     0x00000400u
#define BTN_R1     0x00000800u
#define BTN_LR     (BTN_L | BTN_R | BTN_L1 | BTN_R1)
/* 0x00010000 (PS / "intercepted") is left out on purpose: it can stay set
 * while the system overlay owns the pad, which would block the screensaver. */
#define BTN_MASK   (0x0000FFFFu | 0x00C00000u /* volume */)
#define STICK_DEAD 50

/* an app ticked within this window = it is still asking for it */
#define APP_TICK_WINDOW_US 30000000ull

enum { AFTER_SLEEP = 0, AFTER_SCREEN_OFF, AFTER_NOTHING };
enum { MODE_FIXED = 0, MODE_RANDOM, MODE_CYCLE, MODE_ROTATE };
enum { DRAW_OVERLAY = 0, DRAW_PAINT };

/* ---------- configuration ---------- */
static int cfg_idle_s   = 30;
static int cfg_saver_s  = 0;   /* 0 = auto: until the system's own standby time */
static int cfg_after    = AFTER_SLEEP;
static int cfg_mode     = MODE_ROTATE;
static int cfg_next     = 0;  /* rotate: effect for the next start */
static int cfg_vis      = VIS_NEOUNIVERSE;
static int cfg_cycle_s  = 60;
static int cfg_lr       = 1;
static int cfg_fps      = 30;
enum { Q_LOW = 0, Q_MEDIUM, Q_HIGH };
static int cfg_quality  = Q_HIGH; /* drawing resolution: 480x272 / 640x368 / 720x408 */  /* frame rate cap (the Vita does what it can) */
static int cfg_draw     = DRAW_OVERLAY;
static int cfg_respect  = 1;
static int cfg_block    = 1;
#define CFG_VERSION 4 /* bump when defaults change: older files get them once */
static int cfg_version  = 0;
static int cfg_skip_apps = 1; /* don't start while a game / app is open */

/* ---------- globals ---------- */
static SceUID          g_mem_uid = -1;
static void           *g_mem = NULL;
static uint32_t        g_mem_size = 0;
static const vis_api_t *g_vis = &vis_lo;   /* effect engine of this session */
static SceUID          g_thid = -1;
static volatile int    g_run = 1;
static volatile int    g_active = 0;
static volatile int    g_hold = 0;      /* dismissed, waiting for release */
static volatile int    g_ready = 0;
static volatile uint64_t g_last_idx0_us = 0;
static volatile int    g_blit_lock = 0;
static volatile uint64_t g_tick_screen_us = 0;    /* app asked: keep screen on */
static volatile uint64_t g_tick_nosuspend_us = 0; /* app asked: don't standby */
static volatile int    g_screen_off = 0;  /* panel switched off (power button etc.) */
static volatile int    g_sleeping = 0;    /* system is suspending / suspended */
static volatile uint32_t g_sleep_events = 0, g_wake_events = 0, g_panel_events = 0;
static volatile uint32_t g_last_event = 0;
static volatile uint64_t g_touch_seen_us = 0;  /* last touch seen in an app's touch read */
static volatile uint64_t g_last_frame_us = 0;  /* last frame anyone else showed */
/* who is on screen: the shell (home screen) or an app / game */
static volatile SceUID   g_shell_pid = -1;
static volatile SceUID   g_app_pid = -1;        /* last app that showed a frame */
#define MAX_APPS 16
static volatile SceUID   g_apps[MAX_APPS];       /* apps seen drawing (maybe still open) */
static volatile uint64_t g_app_frame_us = 0;    /* its last frame */
static volatile uint64_t g_shell_frame_us = 0;  /* shell's last frame */

static uint32_t g_row[960];
static uint16_t g_xmap[960];
static unsigned g_xmap_w = 0;
static int      g_xmap_src = 0;

/* own framebuffer (overlay mode) */
#define OVL_W     960
#define OVL_H     544
#define OVL_PITCH 1024
#define OVL_SIZE  ((OVL_PITCH * OVL_H * 4 + 0x3FFFF) & ~0x3FFFF)
static SceUID             g_ovl_uid = -1;
static SceDisplayFrameBuf g_ovl_fb[2];
/* the last frame someone else (the shell) put on plane 1, given back when
 * the screensaver closes: leaving our own frame there made games and apps
 * fail to start afterwards (C1-2569-2) */
static SceDisplayFrameBuf g_plane1_fb;
static volatile int       g_plane1_head = -1;
static int                g_ovl_nbuf = 0;
static volatile int       g_ovl_front = 0;
static volatile int       g_ovl_ok = 0;   /* overlay in use for this session */
static volatile int       g_ovl_shown = 0;
static int                g_head = 0;

/* hooks */
enum {
	H_DISPLAY = 0,
	H_CTRL_PEEK_P, H_CTRL_READ_P, H_CTRL_PEEK_N, H_CTRL_READ_N,
	H_TOUCH_PEEK, H_TOUCH_READ, H_TOUCH_PEEK_R, H_TOUCH_READ_R,
	H_POWER_TICK,
	H_LCD_OFF, H_LCD_ON, H_OLED_OFF, H_OLED_ON,
	/* user-only pad / touch calls (user buffers) */
	H_U_PEEK_P2, H_U_READ_P2, H_U_PEEK_PX, H_U_READ_PX, H_U_PEEK_PX2, H_U_READ_PX2,
	H_U_PEEK_N2, H_U_READ_N2, H_U_TOUCH_PEEK2, H_U_TOUCH_READ2,
	H_COUNT
};
static SceUID         g_hook_uid[H_COUNT];
static tai_hook_ref_t g_hook_ref[H_COUNT];

static inline uint64_t now_us(void) { return (uint64_t)ksceKernelGetSystemTimeWide(); }
static inline int is_self(void) { return g_thid >= 0 && ksceKernelGetThreadId() == g_thid; }
static inline int blocking(void) { return cfg_block && (g_active || g_hold); }

/* ======================================================================
 * Paint mode: paint the screensaver over whatever app is showing
 * ====================================================================== */
static void blit(const SceDisplayFrameBuf *fb)
{
	unsigned w = fb->width, h = fb->height, pitch = fb->pitch;
	if (w == 0 || h == 0 || w > 960 || h > 544 || pitch < w)
		return;
	if (fb->pixelformat != 0) /* only A8B8G8R8 */
		return;

	if (g_xmap_w != w || g_xmap_src != g_vis->w) {
		g_xmap_src = g_vis->w;
		for (unsigned x = 0; x < w; x++) g_xmap[x] = (uint16_t)(x * (unsigned)g_vis->w / w);
		g_xmap_w = w;
	}

	const uint32_t *pal;
	const uint8_t *img = g_vis->front(&pal);
	int last_sy = -1;
	uint8_t *dst = (uint8_t *)fb->base;

	for (unsigned y = 0; y < h; y++) {
		int sy = (int)(y * (unsigned)g_vis->h / h);
		if (sy != last_sy) {
			const uint8_t *src = &img[sy * g_vis->w];
			for (unsigned x = 0; x < w; x++) g_row[x] = pal[src[g_xmap[x]]];
			last_sy = sy;
		}
		if (ksceKernelCopyToUser(dst + (size_t)y * pitch * 4, g_row, w * 4) < 0)
			return; /* not a user buffer we can write - leave it alone */
	}
}

/* ======================================================================
 * Overlay mode: own framebuffer on plane 1 of the primary head
 * ====================================================================== */
static void ovl_alloc(void)
{
	if (g_ovl_nbuf) return;
	/* same memory type the BubbleLock plugin uses for its kernel framebuffer */
	g_ovl_uid = ksceKernelAllocMemBlock("vitasaver_fb", 0x40404006, OVL_SIZE * 2, NULL);
	int n = 2;
	if (g_ovl_uid < 0) {
		g_ovl_uid = ksceKernelAllocMemBlock("vitasaver_fb", 0x40404006, OVL_SIZE, NULL);
		n = 1;
	}
	if (g_ovl_uid < 0) return;
	void *base = NULL;
	if (ksceKernelGetMemBlockBase(g_ovl_uid, &base) < 0 || !base) {
		ksceKernelFreeMemBlock(g_ovl_uid);
		g_ovl_uid = -1;
		return;
	}
	for (int i = 0; i < n; i++) {
		SceDisplayFrameBuf *fb = &g_ovl_fb[i];
		fb->size        = sizeof(*fb);
		fb->base        = (uint8_t *)base + (size_t)i * OVL_SIZE;
		fb->pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
	}
	g_ovl_nbuf = n;
}

/* frame size for this session: 480x272 is scaled 2x by us into 960x544;
 * 640x368 / 720x408 frames are scaled to the screen by the display itself */
static void ovl_set_size(void)
{
	for (int i = 0; i < g_ovl_nbuf; i++) {
		SceDisplayFrameBuf *fb = &g_ovl_fb[i];
		if (g_vis == &vis_lo) {
			fb->width = OVL_W; fb->height = OVL_H; fb->pitch = OVL_PITCH;
		} else {
			fb->width  = (unsigned)g_vis->w;
			fb->height = (unsigned)g_vis->h;
			fb->pitch  = ((unsigned)g_vis->w + 63) & ~63u;
		}
	}
}

/* 480x272 indexed -> 960x544 A8B8G8R8, 2x with smoothing: the in-between
 * pixels and rows are averages of their neighbours (bilinear) */
static uint32_t g_rowA[OVL_W], g_rowB[OVL_W];

static inline uint32_t avg2(uint32_t a, uint32_t b)
{
	return (((a & 0xFEFEFEFEu) >> 1) + ((b & 0xFEFEFEFEu) >> 1)) | 0xFF000000u;
}

static void expand_row(uint32_t *out, const uint8_t *src, const uint32_t *pal)
{
	uint32_t c = pal[src[0]];
	int vw = g_vis->w;
	for (int x = 0; x < vw - 1; x++) {
		uint32_t n = pal[src[x + 1]];
		out[2 * x] = c;
		out[2 * x + 1] = avg2(c, n);
		c = n;
	}
	out[OVL_W - 2] = c;
	out[OVL_W - 1] = c;
}

static void ovl_draw(int b)
{
	const uint32_t *pal;
	const uint8_t *img = g_vis->front(&pal);
	uint32_t *dst = (uint32_t *)g_ovl_fb[b].base;
	int vw = g_vis->w, vh = g_vis->h;
	if (g_vis != &vis_lo) {
		/* full-size frame: just colours, the display scales it */
		unsigned pitch = g_ovl_fb[b].pitch;
		for (int y = 0; y < vh; y++) {
			const uint8_t *src = &img[y * vw];
			uint32_t *d = dst + (size_t)y * pitch;
			for (int x = 0; x < vw; x++) d[x] = pal[src[x]];
		}
		return;
	}
	uint32_t *cur = g_rowA, *nxt = g_rowB;
	expand_row(cur, img, pal);
	for (int sy = 0; sy < vh; sy++) {
		uint32_t *d0 = dst + (size_t)(2 * sy) * OVL_PITCH;
		uint32_t *d1 = d0 + OVL_PITCH;
		if (sy < vh - 1) expand_row(nxt, &img[(sy + 1) * vw], pal);
		else                nxt = cur;
		for (int x = 0; x < OVL_W; x++) {
			d0[x] = cur[x];
			d1[x] = avg2(cur[x], nxt[x]);
		}
		uint32_t *t = cur; cur = nxt; nxt = (t == nxt) ? g_rowA : t;
	}
}

static int ovl_submit(int b)
{
	int r = ksceDisplaySetFrameBufInternal(g_head, 1, &g_ovl_fb[b], SCE_DISPLAY_SETBUF_NEXTFRAME);
	if (r >= 0) { g_ovl_front = b; g_ovl_shown = 1; }
	return r;
}

/* render one frame into the back buffer and show it; 0 = failed */
static int ovl_frame(void)
{
	int b = (g_ovl_nbuf == 2) ? (g_ovl_front ^ 1) : 0;
	ovl_draw(b);
	return ovl_submit(b) >= 0;
}

/* hand the plane back and free our framebuffers. They are 4.5 MB of
 * physical memory: kept while no screensaver shows, games and apps could not
 * start (C1-2569-2 = SCE_KERNEL_ERROR_NO_FREE_PHYSICAL_PAGE). They are only
 * freed once the display no longer shows them: the shell's own plane-1 frame
 * is put back, or else the plane is switched off. */
static void ovl_release(void)
{
	if (!g_ovl_nbuf) return;
	int detached = 0;
	if (g_ovl_shown) {
		if (g_plane1_head == g_head) {
			SceDisplayFrameBuf fb = g_plane1_fb;
			detached = ksceDisplaySetFrameBufInternal(g_head, 1, &fb, SCE_DISPLAY_SETBUF_NEXTFRAME) >= 0;
		}
		if (!detached)
			detached = ksceDisplaySetFrameBufInternal(g_head, 1, NULL, SCE_DISPLAY_SETBUF_NEXTFRAME) >= 0;
		if (!detached) {
			/* last resort, as before: a transparent frame, memory kept */
			int b = (g_ovl_nbuf == 2) ? (g_ovl_front ^ 1) : 0;
			uint32_t *d = (uint32_t *)g_ovl_fb[b].base;
			for (int i = 0; i < OVL_PITCH * OVL_H; i++) d[i] = 0;
			for (int i = 0; i < g_ovl_nbuf; i++) {
				g_ovl_fb[i].width = OVL_W; g_ovl_fb[i].height = OVL_H; g_ovl_fb[i].pitch = OVL_PITCH;
			}
			ovl_submit(b);
		}
		/* let the display switch away from our buffer before freeing it */
		if (!g_screen_off) {
			ksceDisplayWaitVblankStart();
			ksceDisplayWaitVblankStart();
		} else {
			ksceKernelDelayThread(100 * 1000);
		}
		g_ovl_shown = 0;
	} else {
		detached = 1; /* never shown */
	}
	if (detached && g_ovl_uid >= 0) {
		ksceKernelFreeMemBlock(g_ovl_uid);
		g_ovl_uid = -1;
		g_ovl_nbuf = 0;
	}
}

/* ======================================================================
 * Display hook
 * ====================================================================== */
static int SetFrameBufInternal_patched(int head, int index, const SceDisplayFrameBuf *pParam, int sync)
{
	if (is_self())
		return TAI_CONTINUE(int, g_hook_ref[H_DISPLAY], head, index, pParam, sync);

	if (index == 1 && pParam && pParam->base && pParam->size == sizeof(SceDisplayFrameBuf)) {
		g_plane1_fb = *pParam;
		g_plane1_head = head;
	}

	if (pParam && pParam->base) {
		uint64_t now = now_us();
		if (index == 0)
			g_last_idx0_us = now;
		g_last_frame_us = now;
		SceUID pid = ksceKernelGetProcessId();
		if (g_shell_pid < 0) g_shell_pid = ksceKernelSysrootGetShellPid();
		if (pid == g_shell_pid) {
			g_shell_frame_us = now;
		} else if (pid != KERNEL_PID && pid > 0) {
			if (pid != g_app_pid) {
				/* remember it in the open-apps list */
				int have = 0, free_i = -1;
				for (int i = 0; i < MAX_APPS; i++) {
					if (g_apps[i] == pid) { have = 1; break; }
					if (g_apps[i] <= 0 && free_i < 0) free_i = i;
				}
				if (!have && free_i >= 0) g_apps[free_i] = pid;
			}
			g_app_pid = pid;
			g_app_frame_us = now;
		}

		if (g_active && g_ready) {
			if (g_ovl_ok) {
				/* someone else (the shell) updates the overlay plane:
				 * show our frame there instead so it can't cover us */
				if (index == 1 && head == g_head) {
					SceDisplayFrameBuf fb = g_ovl_fb[g_ovl_front];
					return TAI_CONTINUE(int, g_hook_ref[H_DISPLAY], head, index, &fb, sync);
				}
			} else {
				/* paint mode. While an app is drawing the main plane, don't
				 * touch the SceShell overlay plane (it may not be redrawn). */
				int skip = (index != 0) && (now - g_last_idx0_us < 250000);
				if (!skip && !__sync_lock_test_and_set(&g_blit_lock, 1)) {
					blit(pParam);
					__sync_lock_release(&g_blit_lock);
				}
			}
		}
	}
	return TAI_CONTINUE(int, g_hook_ref[H_DISPLAY], head, index, pParam, sync);
}

/* ======================================================================
 * Input hooks: apps see nothing while the screensaver shows
 * (user calls reach these driver functions with kernel-side buffers)
 * ====================================================================== */
static void null_ctrl(SceCtrlData *d, int n, int negative)
{
	for (int i = 0; i < n; i++) {
		d[i].buttons = negative ? 0xFFFFFFFFu : 0;
		d[i].lx = d[i].ly = d[i].rx = d[i].ry = 128;
		d[i].up = d[i].right = d[i].down = d[i].left = 0;
		d[i].lt = d[i].rt = 0;
	}
}

#define CTRL_HOOK(fname, id, negative)                                          \
	static int fname(int port, SceCtrlData *d, int count)                       \
	{                                                                           \
		int ret = TAI_CONTINUE(int, g_hook_ref[id], port, d, count);            \
		if (ret > 0 && ret <= 64 && d && blocking() && !is_self())              \
			null_ctrl(d, ret, negative);                                        \
		return ret;                                                             \
	}
CTRL_HOOK(ctrl_peek_p, H_CTRL_PEEK_P, 0)
CTRL_HOOK(ctrl_read_p, H_CTRL_READ_P, 0)
CTRL_HOOK(ctrl_peek_n, H_CTRL_PEEK_N, 1)
CTRL_HOOK(ctrl_read_n, H_CTRL_READ_N, 1)

/* user-only variants (sceCtrl*2 / Ext / Ext2): the buffer is in user memory */
static void null_ctrl_user(SceCtrlData *d, int n, int negative)
{
	SceCtrlData z;
	for (unsigned i = 0; i < sizeof(z); i++) ((uint8_t *)&z)[i] = 0;
	for (int i = 0; i < n; i++) {
		SceCtrlData cur;
		if (ksceKernelCopyFromUser(&cur, &d[i], sizeof(cur)) < 0) return;
		z.timeStamp = cur.timeStamp;
		null_ctrl(&z, 1, negative);
		if (ksceKernelCopyToUser(&d[i], &z, sizeof(z)) < 0) return;
	}
}

#define CTRL_HOOK_U(fname, id, negative)                                        \
	static int fname(int port, SceCtrlData *d, int count)                       \
	{                                                                           \
		int ret = TAI_CONTINUE(int, g_hook_ref[id], port, d, count);            \
		if (ret > 0 && ret <= 64 && d && blocking() && !is_self())              \
			null_ctrl_user(d, ret, negative);                                   \
		return ret;                                                             \
	}
CTRL_HOOK_U(u_peek_p2,  H_U_PEEK_P2,  0)
CTRL_HOOK_U(u_read_p2,  H_U_READ_P2,  0)
CTRL_HOOK_U(u_peek_px,  H_U_PEEK_PX,  0)
CTRL_HOOK_U(u_read_px,  H_U_READ_PX,  0)
CTRL_HOOK_U(u_peek_px2, H_U_PEEK_PX2, 0)
CTRL_HOOK_U(u_read_px2, H_U_READ_PX2, 0)
CTRL_HOOK_U(u_peek_n2,  H_U_PEEK_N2,  1)
CTRL_HOOK_U(u_read_n2,  H_U_READ_N2,  1)

/* kernel-side buffer (user sceTouchPeek/Read land here with one) */
static void touch_seen(touch_data_t *d, int n)
{
	for (int i = 0; i < n; i++)
		if (d[i].reportNum > 0 && d[i].reportNum <= 8) { g_touch_seen_us = now_us(); return; }
}
static void null_touch(touch_data_t *d, int n)
{
	for (int i = 0; i < n; i++) d[i].reportNum = 0;
}

#define TOUCH_HOOK(fname, id)                                                   \
	static int fname(SceUInt32 port, touch_data_t *d, SceUInt32 n)              \
	{                                                                           \
		int ret = TAI_CONTINUE(int, g_hook_ref[id], port, d, n);                \
		if (ret > 0 && ret <= 64 && d && !is_self()) {                          \
			touch_seen(d, ret);                                                 \
			if (blocking()) null_touch(d, ret);                                 \
		}                                                                       \
		return ret;                                                             \
	}
#define TOUCH_HOOK_R(fname, id)                                                 \
	static int fname(SceUInt32 port, touch_data_t *d, SceUInt32 n, int region)  \
	{                                                                           \
		int ret = TAI_CONTINUE(int, g_hook_ref[id], port, d, n, region);        \
		if (ret > 0 && ret <= 64 && d && !is_self()) {                          \
			touch_seen(d, ret);                                                 \
			if (blocking()) null_touch(d, ret);                                 \
		}                                                                       \
		return ret;                                                             \
	}

/* user-only sceTouchPeek2 / Read2: user buffer, only the header matters */
static void touch_user(touch_data_t *d, int n)
{
	for (int i = 0; i < n; i++) {
		struct { uint64_t ts; uint32_t status; uint32_t num; } h;
		if (ksceKernelCopyFromUser(&h, &d[i], sizeof(h)) < 0) return;
		if (h.num > 0 && h.num <= 8) g_touch_seen_us = now_us();
		if (blocking() && h.num) {
			h.num = 0;
			if (ksceKernelCopyToUser(&d[i], &h, sizeof(h)) < 0) return;
		}
	}
}
#define TOUCH_HOOK_U(fname, id)                                                 \
	static int fname(SceUInt32 port, touch_data_t *d, SceUInt32 n)              \
	{                                                                           \
		int ret = TAI_CONTINUE(int, g_hook_ref[id], port, d, n);                \
		if (ret > 0 && ret <= 64 && d && !is_self())                            \
			touch_user(d, ret);                                                 \
		return ret;                                                             \
	}
TOUCH_HOOK_U(u_touch_peek2, H_U_TOUCH_PEEK2)
TOUCH_HOOK_U(u_touch_read2, H_U_TOUCH_READ2)
TOUCH_HOOK(touch_peek, H_TOUCH_PEEK)
TOUCH_HOOK(touch_read, H_TOUCH_READ)
TOUCH_HOOK_R(touch_peek_r, H_TOUCH_PEEK_R)
TOUCH_HOOK_R(touch_read_r, H_TOUCH_READ_R)

/* ======================================================================
 * Power tick hook (user sceKernelPowerTick): which apps want what
 * ====================================================================== */
static int power_tick_patched(int type)
{
	uint64_t now = now_us();
	switch (type) {
	case 0: /* SCE_KERNEL_POWER_TICK_DEFAULT: cancels every timer */
		g_tick_screen_us = now;
		g_tick_nosuspend_us = now;
		break;
	case 1: /* DISABLE_AUTO_SUSPEND: screen may dim / turn off, no standby */
		g_tick_nosuspend_us = now;
		break;
	case 4: /* DISABLE_OLED_OFF */
	case 6: /* DISABLE_OLED_DIMMING */
		g_tick_screen_us = now;
		break;
	}
	return TAI_CONTINUE(int, g_hook_ref[H_POWER_TICK], type);
}

/* ======================================================================
 * Panel hooks: know when the screen is off (LCD on PCH-2000, OLED on 1000)
 * ====================================================================== */
#define PANEL_HOOK(fname, id, off)                                              \
	static int fname(int a, int b, int c, int d)                                \
	{                                                                           \
		int ret = TAI_CONTINUE(int, g_hook_ref[id], a, b, c, d);                \
		g_screen_off = (off);                                                   \
		g_panel_events++;                                                       \
		return ret;                                                             \
	}
PANEL_HOOK(lcd_off,  H_LCD_OFF,  1)
PANEL_HOOK(lcd_on,   H_LCD_ON,   0)
PANEL_HOOK(oled_off, H_OLED_OFF, 1)
PANEL_HOOK(oled_on,  H_OLED_ON,  0)

/* ======================================================================
 * Sleep / wake: the system calls this before suspending and after resuming
 * ====================================================================== */
static int sysevent_handler(int resume, int eventid, void *args, void *opt)
{
	(void)args; (void)opt;
	g_last_event = (uint32_t)eventid;
	if (!resume) { g_sleeping = 1; g_sleep_events++; }
	else         { g_sleeping = 0; g_wake_events++; }
	return 0;
}

static inline int recent(uint64_t t, uint64_t now)
{
	return t != 0 && now - t < APP_TICK_WINDOW_US;
}

/* ======================================================================
 * Config file
 * ====================================================================== */
static int str_eq(const char *a, const char *b)
{
	while (*a && *b && *a == *b) { a++; b++; }
	return *a == 0 && *b == 0;
}

static int parse_int(const char *s, int def)
{
	int v = 0, any = 0;
	while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; any = 1; }
	return any ? v : def;
}

static const char *vis_keys[VIS_COUNT] = { "neouniverse", "xoo", "waves",
                                           "warp", "swirl", "veins" };

static void apply_kv(const char *k, const char *v)
{
	if (str_eq(k, "idle_seconds"))       { int n = parse_int(v, 60);  cfg_idle_s  = n < 5 ? 5 : n; }
	else if (str_eq(k, "saver_seconds")) {
		if (str_eq(v, "auto")) cfg_saver_s = 0;
		else { int n = parse_int(v, 0); cfg_saver_s = n == 0 ? 0 : n < 5 ? 5 : n; }
	}
	else if (str_eq(k, "cycle_seconds")) { int n = parse_int(v, 60);  cfg_cycle_s = n < 5 ? 5 : n; }
	else if (str_eq(k, "next_effect"))   { cfg_next = parse_int(v, 0) % VIS_COUNT; }
	else if (str_eq(k, "quality")) {
		if (str_eq(v, "low"))         cfg_quality = Q_LOW;
		else if (str_eq(v, "medium")) cfg_quality = Q_MEDIUM;
		else if (str_eq(v, "high"))   cfg_quality = Q_HIGH;
	}
	else if (str_eq(k, "fps"))           { int n = parse_int(v, 60); cfg_fps = n < 10 ? 10 : n > 60 ? 60 : n; }
	else if (str_eq(k, "lr_switch"))     { cfg_lr = parse_int(v, 1) != 0; }
	else if (str_eq(k, "respect_apps"))  { cfg_respect = parse_int(v, 1) != 0; }
	else if (str_eq(k, "block_input"))   { cfg_block = parse_int(v, 1) != 0; }
	else if (str_eq(k, "config_version")) { cfg_version = parse_int(v, 0); }
	else if (str_eq(k, "skip_apps"))     { cfg_skip_apps = parse_int(v, 1) != 0; }
	else if (str_eq(k, "draw")) {
		if (str_eq(v, "overlay"))    cfg_draw = DRAW_OVERLAY;
		else if (str_eq(v, "paint")) cfg_draw = DRAW_PAINT;
	} else if (str_eq(k, "after")) {
		if (str_eq(v, "sleep"))           cfg_after = AFTER_SLEEP;
		else if (str_eq(v, "screen_off")) cfg_after = AFTER_SCREEN_OFF;
		else if (str_eq(v, "nothing"))    cfg_after = AFTER_NOTHING;
	} else if (str_eq(k, "visualization")) {
		if (str_eq(v, "random"))     { cfg_mode = MODE_RANDOM; return; }
		if (str_eq(v, "cycle"))      { cfg_mode = MODE_CYCLE;  return; }
		if (str_eq(v, "rotate"))     { cfg_mode = MODE_ROTATE; return; }
		for (int i = 0; i < VIS_COUNT; i++)
			if (str_eq(v, vis_keys[i])) { cfg_mode = MODE_FIXED; cfg_vis = i; }
	}
}

static int load_config(void)
{
	static char buf[4096];
	SceUID fd = ksceIoOpen(CFG_PATH, SCE_O_RDONLY, 0);
	if (fd < 0) return fd;
	int n = ksceIoRead(fd, buf, sizeof(buf) - 1);
	ksceIoClose(fd);
	if (n < 0) return n;
	buf[n] = 0;

	char *p = buf;
	while (*p) {
		char *line = p;
		while (*p && *p != '\n') p++;
		if (*p) *p++ = 0;
		/* strip comment, CR, spaces */
		char *c = line;
		while (*c && *c != '#' && *c != '\r') c++;
		*c = 0;
		char key[32], val[32];
		int ki = 0, vi = 0, in_val = 0;
		for (c = line; *c; c++) {
			if (*c == ' ' || *c == '\t') continue;
			if (*c == '=' && !in_val) { in_val = 1; continue; }
			char ch = (*c >= 'A' && *c <= 'Z') ? (char)(*c + 32) : *c;
			if (!in_val) { if (ki < 31) key[ki++] = ch; }
			else         { if (vi < 31) val[vi++] = ch; }
		}
		key[ki] = 0; val[vi] = 0;
		if (in_val && ki) apply_kv(key, val);
	}
	return 0;
}

static char *put_str(char *d, const char *s) { while (*s) *d++ = *s++; return d; }
static char *put_int(char *d, int v)
{
	char tmp[12]; int n = 0;
	if (v == 0) tmp[n++] = '0';
	while (v > 0) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
	while (n) *d++ = tmp[--n];
	return d;
}

static void save_config(void)
{
	static char buf[3072];
	char *d = buf;
	d = put_str(d, "config_version=");
	d = put_int(d, CFG_VERSION);
	d = put_str(d, "\n\n# VitaSaver settings. Changes are picked up the next time the\n"
	               "# screensaver starts - no reboot needed.\n\n"
	               "# seconds without input before the screensaver starts\nidle_seconds=");
	d = put_int(d, cfg_idle_s);
	d = put_str(d, "\n\n# how long the screensaver runs before the Vita sleeps:\n"
	               "# auto = as long as the standby time set in Settings > Power Save\n"
	               "# Settings (Off = until you touch it), or a number of seconds\nsaver_seconds=");
	if (cfg_saver_s == 0) d = put_str(d, "auto"); else d = put_int(d, cfg_saver_s);
	d = put_str(d, "\n\n# what happens afterwards: sleep | screen_off | nothing\nafter=");
	d = put_str(d, cfg_after == AFTER_SLEEP ? "sleep" : cfg_after == AFTER_SCREEN_OFF ? "screen_off" : "nothing");
	d = put_str(d, "\n\n# rotate = next effect each time it starts (default)\n"
	               "# cycle  = change effect every cycle_seconds while it shows\n"
	               "# random, or one effect: neouniverse | xoo | waves |\n"
	               "# warp | swirl | veins\nvisualization=");
	d = put_str(d, cfg_mode == MODE_RANDOM ? "random" : cfg_mode == MODE_CYCLE ? "cycle" :
	               cfg_mode == MODE_ROTATE ? "rotate" : vis_keys[cfg_vis]);
	d = put_str(d, "\n\n# rotate: effect shown next time, 0-5 in the order above (kept up to date)\nnext_effect=");
	d = put_int(d, cfg_next);
	d = put_str(d, "\n\n# seconds per effect when visualization=cycle\ncycle_seconds=");
	d = put_int(d, cfg_cycle_s);
	d = put_str(d, "\n\n# picture quality: high = 720x408, medium = 640x368 (both scaled to the\n"
	               "# screen by the display), low = 480x272 (fastest)\nquality=");
	d = put_str(d, cfg_quality == Q_LOW ? "low" : cfg_quality == Q_MEDIUM ? "medium" : "high");
	d = put_str(d, "\n\n# frame rate cap, 10-60 (lower = less battery). 30 is the safe default;\n"
	               "# the plugin always leaves the system time to breathe\nfps=");
	d = put_int(d, cfg_fps);
	d = put_str(d, "\n\n# 1 = L / R switch effect while the screensaver shows (choice is saved)\nlr_switch=");
	d = put_int(d, cfg_lr);
	d = put_str(d, "\n\n# 1 = wait while an app keeps the screen on (videos), and turn the\n"
	               "# screen off instead of sleeping while an app blocks standby (music,\n"
	               "# downloads)\nrespect_apps=");
	d = put_int(d, cfg_respect);
	d = put_str(d, "\n\n# 1 = apps get no buttons / touch while it shows, nor from the press\n"
	               "# that closes it\nblock_input=");
	d = put_int(d, cfg_block);
	d = put_str(d, "\n\n# 1 = don't start while any game or app is open (also in the\n"
	               "# background) - only when nothing but the home screen runs; 0 = always\nskip_apps=");
	d = put_int(d, cfg_skip_apps);
	d = put_str(d, "\n\n# overlay = own screen layer, always animates (default)\n"
	               "# paint   = paint over the app's frames (use if overlay shows nothing)\ndraw=");
	d = put_str(d, cfg_draw == DRAW_PAINT ? "paint" : "overlay");
	d = put_str(d, "\n");

	ksceIoMkdir(CFG_DIR, 0777);
	SceUID fd = ksceIoOpen(CFG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
	if (fd < 0) return;
	ksceIoWrite(fd, buf, (SceSize)(d - buf));
	ksceIoClose(fd);
}

/* ======================================================================
 * Log (ux0:data/vitasaver/log.txt) - written only from our own thread
 * ====================================================================== */
static char *put_hex(char *d, uint32_t v)
{
	static const char hx[] = "0123456789ABCDEF";
	d = put_str(d, "0x");
	for (int i = 28; i >= 0; i -= 4) *d++ = hx[(v >> i) & 15];
	return d;
}

static char g_log[256];
static char *g_logp = g_log;
static void log_begin(void)
{
	uint32_t s = (uint32_t)(now_us() / 1000000ull);
	g_logp = put_str(g_log, "[");
	g_logp = put_int(g_logp, (int)s);
	g_logp = put_str(g_logp, "s] ");
}
static void log_s(const char *t) { if (g_logp - g_log < 200) g_logp = put_str(g_logp, t); }
static void log_i(int v)         { if (g_logp - g_log < 200) g_logp = put_int(g_logp, v < 0 ? 0 : v); }
static void log_x(uint32_t v)    { if (g_logp - g_log < 200) g_logp = put_hex(g_logp, v); }
static void log_end(void)
{
	*g_logp++ = '\n';
	SceUID fd = ksceIoOpen(LOG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
	if (fd < 0) return;
	ksceIoWrite(fd, g_log, (SceSize)(g_logp - g_log));
	ksceIoClose(fd);
}
static void log_line(const char *t) { log_begin(); log_s(t); log_end(); }

/* ======================================================================
 * Input polling (our own calls pass the input hooks untouched)
 * ====================================================================== */
static uint32_t prev_btn = 0;
static int g_any_held = 0;
static int g_last_touch_kind = 0; /* 1 = our own read, 2 = seen in an app's read */
static int g_last_stick = 0;
static uint32_t g_last_pressed = 0;

/* returns: bit0 = activity, bit1 = L pressed (alone), bit2 = R pressed (alone) */
static int poll_input(int saver_on)
{
	SceCtrlData pad;
	touch_data_t td;
	int res = 0;

	for (unsigned i = 0; i < sizeof(pad); i++) ((uint8_t *)&pad)[i] = 0;
	pad.lx = pad.ly = pad.rx = pad.ry = 128;
	ksceCtrlPeekBufferPositive(0, &pad, 1);

	uint32_t btn = pad.buttons & BTN_MASK;
	uint32_t pressed = btn & ~prev_btn;
	prev_btn = btn;

	int stick = (pad.lx < 128 - STICK_DEAD || pad.lx > 128 + STICK_DEAD ||
	             pad.ly < 128 - STICK_DEAD || pad.ly > 128 + STICK_DEAD ||
	             pad.rx < 128 - STICK_DEAD || pad.rx > 128 + STICK_DEAD ||
	             pad.ry < 128 - STICK_DEAD || pad.ry > 128 + STICK_DEAD);

	/* front (0) and back (1) panel, read by us and as seen by apps */
	int touch = 0;
	for (unsigned port = 0; port < 2 && !touch; port++) {
		td.reportNum = 0;
		if (ksceTouchPeek(port, &td, 1) > 0 && td.reportNum > 0 && td.reportNum <= 8)
			touch = 1;
	}
	if (!touch && now_us() - g_touch_seen_us < 150000ull)
		touch = 2;
	g_last_touch_kind = touch;

	g_any_held = (btn || stick || touch);
	g_last_stick = stick;
	g_last_pressed = pressed;

	if (!saver_on) {
		/* anything held or touched counts */
		if (g_any_held) res |= 1;
		return res;
	}

	/* screensaver showing: L / R alone switch effect, anything new dismisses */
	if (cfg_lr && pressed && (pressed & ~BTN_LR) == 0 && (btn & ~BTN_LR) == 0 && !stick && !touch) {
		if (pressed & (BTN_L | BTN_L1)) res |= 2;
		if (pressed & (BTN_R | BTN_R1)) res |= 4;
		return res;
	}
	if ((pressed & ~BTN_LR) || stick || touch || (pressed && !cfg_lr))
		res |= 1;
	return res;
}

/* ======================================================================
 * Main thread
 * ====================================================================== */
static int pick_vis(uint32_t seed)
{
	if (cfg_mode == MODE_FIXED) return cfg_vis;
	if (cfg_mode == MODE_ROTATE) {
		int v = cfg_next % VIS_COUNT;
		cfg_next = (v + 1) % VIS_COUNT;
		save_config();
		return v;
	}
	return (int)(seed % VIS_COUNT);
}

/* any game / app open (foreground or background)? Apps are learned from
 * their frames; ones that have exited are dropped. Returns a pid or 0. */
static SceUID app_open(void)
{
	SceUID found = 0;
	for (int i = 0; i < MAX_APPS; i++) {
		SceUID pid = g_apps[i];
		if (pid <= 0) continue;
		int st = 0;
		if (ksceKernelGetProcessStatus(pid, &st) < 0) { g_apps[i] = 0; continue; }
		if (!found) found = pid;
	}
	return found;
}

static void saver_stop(void)
{
	g_active = 0;
	ovl_release(); /* also frees the buffers if paint mode was used instead */
	g_ovl_ok = 0;
	/* give the drawing memory back: it comes from the small kernel memory
	 * pool, and while we hold it starting a game or app fails (C1-2569-2).
	 * The display hook only reads it while g_active && g_ready, under
	 * g_blit_lock: wait for a blit still running before freeing. */
	g_ready = 0;
	while (__sync_lock_test_and_set(&g_blit_lock, 1))
		ksceKernelDelayThread(1000);
	if (g_mem_uid >= 0) {
		ksceKernelFreeMemBlock(g_mem_uid);
		g_mem_uid = -1; g_mem = NULL; g_mem_size = 0;
	}
	__sync_lock_release(&g_blit_lock);
}

static int g_sysevent_ret = -1;

/* pick the engine for the quality setting, get its memory (falling back to
 * a smaller one if the memory isn't there) and start the effect */
static void saver_engine(int which, uint32_t seed)
{
	static const vis_api_t *const by_q[3] = { &vis_lo, &vis_md, &vis_hi };
	const vis_api_t *v = by_q[cfg_quality < 0 || cfg_quality > 2 ? 2 : cfg_quality];
	for (;;) {
		uint32_t need = (v->mem_size + 0xFFF) & ~0xFFFu;
		if (g_mem_uid >= 0 && g_mem_size >= need) break;
		/* only our thread touches this memory in overlay mode; in paint mode
		 * the display hook reads it, so never free it while it may run */
		if (g_mem_uid >= 0 && !g_active && !g_blit_lock) {
			ksceKernelFreeMemBlock(g_mem_uid);
			g_mem_uid = -1; g_mem = NULL; g_mem_size = 0;
		}
		if (g_mem_uid < 0) {
			SceUID uid = ksceKernelAllocMemBlock("vitasaver_mem", SCE_KERNEL_MEMBLOCK_TYPE_KERNEL_RW, need, NULL);
			void *base = NULL;
			if (uid >= 0 && ksceKernelGetMemBlockBase(uid, &base) >= 0 && base) {
				g_mem_uid = uid; g_mem = base; g_mem_size = need;
				break;
			}
			if (uid >= 0) ksceKernelFreeMemBlock(uid);
		}
		log_begin(); log_s("no memory for "); log_i(v->w); log_s("x"); log_i(v->h); log_end();
		if (v == &vis_lo) { g_mem = NULL; return; }
		v = (v == &vis_hi) ? &vis_md : &vis_lo;
	}
	g_vis = v;
	g_vis->init(g_mem);
	g_ready = 1;
	g_vis->set_master(256);
	g_vis->start(which, seed);
}

static int saver_thread(SceSize args, void *argp)
{
	(void)args; (void)argp;

	/* Let the system finish booting and mount ux0: */
	for (int i = 0; i < 20 && g_run; i++) ksceKernelDelayThread(500 * 1000);

	int tries = 0, loaded = 0;
	while (g_run && !(loaded = load_config() >= 0) && tries++ < 30) {
		if (tries == 3) save_config(); /* first run: write defaults */
		ksceKernelDelayThread(2000 * 1000);
	}
	if (loaded && cfg_version < 3) {
		/* new defaults: 30 s idle, show until the system's standby time */
		cfg_idle_s = 30;
		cfg_saver_s = 0;
	}
	if (loaded && cfg_version < 4)
		cfg_fps = 30; /* 60 can starve the system */
	if (loaded) save_config(); /* adds settings that are new in this version */

	/* fresh log each boot */
	{
		ksceIoMkdir(CFG_DIR, 0777);
		SceUID fd = ksceIoOpen(LOG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
		if (fd >= 0) ksceIoClose(fd);
	}
	log_line("VitaSaver 1.0 started");
	static const char *hook_names[H_COUNT] = {
		"display", "ctrl_peek_p", "ctrl_read_p", "ctrl_peek_n", "ctrl_read_n",
		"touch_peek", "touch_read", "touch_peek_r", "touch_read_r", "power_tick",
		"lcd_off", "lcd_on", "oled_off", "oled_on",
		"u_peek_p2", "u_read_p2", "u_peek_px", "u_read_px", "u_peek_px2", "u_read_px2",
		"u_peek_n2", "u_read_n2", "u_touch_peek2", "u_touch_read2" };
	for (int i = 0; i < H_COUNT; i++) {
		/* only one of the LCD / OLED pairs exists on a given model */
		if (g_hook_uid[i] >= 0 || i == H_LCD_OFF || i == H_LCD_ON ||
		    i == H_OLED_OFF || i == H_OLED_ON) continue;
		log_begin(); log_s("hook "); log_s(hook_names[i]); log_s(" failed: ");
		log_x((uint32_t)g_hook_uid[i]); log_end();
	}
	ksceTouchSetSamplingState(0, 1);
	ksceTouchSetSamplingState(1, 1);

	uint64_t last_input = now_us(), last_loop = last_input;
	uint64_t saver_start = 0, last_tick_pwr = 0, last_cycle = 0;
	int waiting_for_input = 0;
	int app_was_on = 0;
	int standby_s = -1;  /* system standby time (saver_seconds=auto), <=0 = off/unknown */
	uint64_t last_app_check = 0;

	while (g_run) {
		uint64_t now = now_us();

		/* big gap = we were suspended: start fresh */
		if (now - last_loop > 3000000ull) {
			if (g_active) log_line("stopped: resumed after a gap (sleep)");
			saver_stop();
			g_hold = 0;
			waiting_for_input = 0;
			last_input = now;
			prev_btn = 0;
		}
		last_loop = now;

		/* screen off: no screensaver, and the idle time starts again
		 * once it is back on */
		if (g_screen_off || g_sleeping) {
			if (g_active) {
				saver_stop();
				log_line(g_sleeping ? "stopped: system going to sleep" : "stopped: screen turned off");
			}
			g_hold = 0;
			waiting_for_input = 0;
			last_input = now;
			prev_btn = 0;
			ksceKernelDelayThread(200 * 1000);
			continue;
		}

		int in = poll_input(g_active);
		if (g_hold && !g_any_held)
			g_hold = 0;

		if (g_active) {
			uint32_t ms = (uint32_t)((now - saver_start) / 1000);
			if (in & 6) {
				int v = g_vis->current();
				v = (in & 2) ? (v + VIS_COUNT - 1) % VIS_COUNT : (v + 1) % VIS_COUNT;
				g_vis->start(v, (uint32_t)now);
				g_vis->show_label(ms, 2500);
				if (cfg_mode == MODE_ROTATE) {
					cfg_next = (v + 1) % VIS_COUNT; /* carry on from the one picked */
					save_config();
				} else if (cfg_mode != MODE_CYCLE) {
					cfg_mode = MODE_FIXED;
					cfg_vis = v;
					save_config();
				}
				last_cycle = now;
			} else if (in & 1) {
				g_hold = 1; /* keep the closing press away from the app */
				saver_stop();
				last_input = now;
				log_begin(); log_s("closed by ");
				if (g_last_pressed) { log_s("button "); log_x(g_last_pressed); }
				else if (g_last_stick) log_s("stick");
				else if (g_last_touch_kind == 1) log_s("touch");
				else if (g_last_touch_kind == 2) log_s("touch");
				else log_s("input");
				log_end();
			}
		} else if (in & 1) {
			last_input = now;
			waiting_for_input = 0;
		}

		/* an app keeping the screen on counts as activity, as it does
		 * for the Vita's own dimming */
		if (cfg_respect && recent(g_tick_screen_us, now) && g_tick_screen_us > last_input)
			last_input = g_tick_screen_us;

		/* a game / app on screen counts as activity: the idle time only
		 * starts on the home screen */
		if (now - last_app_check >= 1000000ull) {
			last_app_check = now;
			SceUID pid = cfg_skip_apps ? app_open() : 0;
			int app = pid != 0;
			if (app != app_was_on) {
				app_was_on = app;
			}
		}
		if (app_was_on && !g_active) last_input = now;

		if (!g_active && !waiting_for_input && !g_screen_off && !g_sleeping &&
		    now - last_input >= (uint64_t)cfg_idle_s * 1000000ull) {
			load_config(); /* pick up edits without a reboot */
			int first_vis = pick_vis((uint32_t)now);
			saver_engine(first_vis, (uint32_t)now);
			saver_start = now;
			last_cycle = now;
			last_tick_pwr = 0;
			prev_btn = 0xFFFFFFFFu; /* buttons already held don't dismiss */
			poll_input(1);
			g_ovl_ok = 0;
			if (cfg_draw == DRAW_OVERLAY) {
				ovl_alloc();
				if (g_ovl_nbuf) {
					g_head = ksceDisplayGetPrimaryHead();
					if (g_head < 0) g_head = 0;
					ovl_set_size();
					g_vis->render(0);
					g_ovl_ok = ovl_frame();
					if (!g_ovl_ok && g_vis != &vis_lo) {
						/* the display refused a scaled frame: draw at 480x272
						 * and scale it ourselves, as before */
						log_begin(); log_s("display refused a "); log_i(g_vis->w); log_s("x");
						log_i(g_vis->h); log_s(" frame: using quality low"); log_end();
						g_vis = &vis_lo;
						g_vis->init(g_mem);
						g_vis->set_master(256);
						g_vis->start(first_vis, (uint32_t)now);
						ovl_set_size();
						g_vis->render(0);
						g_ovl_ok = ovl_frame();
					}
				}
			}
			g_active = 1;
			log_begin(); log_s("started effect "); log_s(g_vis->name(g_vis->current()));
			log_s(g_ovl_ok ? " (overlay, " : " (paint, ");
			log_i(g_vis->w); log_s("x"); log_i(g_vis->h); log_s(")");
			if (cfg_saver_s == 0) {
				standby_s = -1;
				if (ksceRegMgrGetKeyInt("/CONFIG/POWER_SAVING", "suspend_interval", &standby_s) < 0)
					standby_s = -1;
			}
			log_end();
		}

		if (g_active) {
			uint32_t ms = (uint32_t)((now - saver_start) / 1000);

			/* how long it shows: saver_seconds, or (auto) the standby time set in
			 * Settings; standby Off = until input */
			int dur_s = cfg_saver_s > 0 ? cfg_saver_s : standby_s;
			if (dur_s > 0 && ms >= (uint32_t)dur_s * 1000u) {
				saver_stop();
				waiting_for_input = 1;
				last_input = now;
				ksceKernelDelayThread(50 * 1000); /* let the app redraw once */
				int after = cfg_after;
				/* an app is blocking standby (music, download): don't cut it off */
				if (after == AFTER_SLEEP && cfg_respect && recent(g_tick_nosuspend_us, now))
					after = AFTER_SCREEN_OFF;
				log_begin();
				log_s(after == AFTER_SLEEP ? "time up: sleep" :
				      after == AFTER_SCREEN_OFF ? "time up: screen off" : "time up");
				log_end();
				if (after == AFTER_SLEEP)
					kscePowerRequestSuspend();
				else if (after == AFTER_SCREEN_OFF)
					kscePowerRequestDisplayOff();
				continue;
			}

			if (cfg_mode == MODE_CYCLE && now - last_cycle >= (uint64_t)cfg_cycle_s * 1000000ull) {
				g_vis->start((g_vis->current() + 1) % VIS_COUNT, (uint32_t)now);
				last_cycle = now;
			}

			/* keep the system's own dimming / auto-standby from kicking in.
			 * Not the DEFAULT tick: that one counts as user activity and can
			 * switch an off screen back on. */
			if (now - last_tick_pwr > 1000000ull && !g_screen_off && !g_sleeping) {
				/* we decide when it sleeps (at the end of the screensaver) */
				ksceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
				ksceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_OFF);
				ksceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_OLED_DIMMING);
				last_tick_pwr = now;
			}

			/* fade out over the last 2 s before it ends */
			if (dur_s > 0) {
				uint32_t end = (uint32_t)dur_s * 1000u;
				g_vis->set_master(end - ms < 2000u ? (int)((end - ms) * 256u / 2000u) : 256);
			}

			g_vis->render(ms);
			if (g_ovl_ok && !ovl_frame()) {
				/* overlay refused: fall back to painting for this session */
				g_ovl_ok = 0;
			}
			/* pacing: up to the fps cap, but never hog the CPU - we run
			 * inside the system. Always rest at least half as long as the
			 * frame took to draw, and at least 5 ms. */
			uint64_t spent = now_us() - now;
			uint64_t frame_us = 1000000ull / (uint64_t)cfg_fps;
			uint64_t rest = frame_us > spent ? frame_us - spent : 0;
			uint64_t min_rest = spent / 2 < 5000 ? 5000 : spent / 2;
			if (rest < min_rest) rest = min_rest;
			ksceKernelDelayThread((SceUInt)rest);
		} else {
			ksceKernelDelayThread(g_hold ? 20 * 1000 : 100 * 1000);
		}
	}
	return 0;
}

/* ======================================================================
 * Module entry points
 * ====================================================================== */
static void hook(int id, const char *module, uint32_t lib, uint32_t nid, const void *fn)
{
	g_hook_uid[id] = taiHookFunctionExportForKernel(KERNEL_PID, &g_hook_ref[id], module, lib, nid, fn);
}

static void unhook_all(void)
{
	for (int i = 0; i < H_COUNT; i++) {
		if (g_hook_uid[i] >= 0)
			taiHookReleaseForKernel(g_hook_uid[i], g_hook_ref[i]);
		g_hook_uid[i] = -1;
	}
}

void _start() __attribute__((weak, alias("module_start")));

int module_start(SceSize args, void *argp)
{
	(void)args; (void)argp;
	for (int i = 0; i < H_COUNT; i++) g_hook_uid[i] = -1;

	hook(H_DISPLAY, "SceDisplay", 0x9FED47AC /* SceDisplayForDriver */,
	     0x16466675 /* ksceDisplaySetFrameBufInternal */, SetFrameBufInternal_patched);
	if (g_hook_uid[H_DISPLAY] < 0)
		return SCE_KERNEL_START_FAILED;

	/* the rest are optional: if one fails, that feature is just missing */
	hook(H_CTRL_PEEK_P, "SceCtrl", 0x7823A5D1, 0xEA1D3A34, ctrl_peek_p);
	hook(H_CTRL_READ_P, "SceCtrl", 0x7823A5D1, 0x9B96A1AA, ctrl_read_p);
	hook(H_CTRL_PEEK_N, "SceCtrl", 0x7823A5D1, 0x19895843, ctrl_peek_n);
	hook(H_CTRL_READ_N, "SceCtrl", 0x7823A5D1, 0x8D4E0DD1, ctrl_read_n);
	/* PS TV has SceTouchDummy instead of SceTouch; there the hooks just fail */
	hook(H_TOUCH_PEEK,   "SceTouch", 0xA4A7DAFC, 0xBAD1960B, touch_peek);
	hook(H_TOUCH_READ,   "SceTouch", 0xA4A7DAFC, 0x70C8AACE, touch_read);
	hook(H_TOUCH_PEEK_R, "SceTouch", 0xA4A7DAFC, 0x9B3F7207, touch_peek_r);
	hook(H_TOUCH_READ_R, "SceTouch", 0xA4A7DAFC, 0x9A91F624, touch_read_r);
	/* user sceKernelPowerTick (SceProcessmgr syscall library) */
	hook(H_POWER_TICK, "SceProcessmgr", 0x2DD91812, 0x2252890C, power_tick_patched);

	/* the panel driver that exists hooks; the other just fails */
	hook(H_LCD_OFF,  "SceLcd",  0xFA916D71, 0x1A0A7519, lcd_off);
	hook(H_LCD_ON,   "SceLcd",  0xFA916D71, 0x5F4124AB, lcd_on);
	hook(H_OLED_OFF, "SceOled", 0x60C7478A, 0xBC84602E, oled_off);
	hook(H_OLED_ON,  "SceOled", 0x60C7478A, 0x4C7836C7, oled_on);

	/* user-only pad / touch calls of the SceCtrl / SceTouch syscall libraries */
	hook(H_U_PEEK_P2,  "SceCtrl", 0xD197E3C7, 0x15F81E8C, u_peek_p2);
	hook(H_U_READ_P2,  "SceCtrl", 0xD197E3C7, 0xC4226A3E, u_read_p2);
	hook(H_U_PEEK_PX,  "SceCtrl", 0xD197E3C7, 0xA59454D3, u_peek_px);
	hook(H_U_READ_PX,  "SceCtrl", 0xD197E3C7, 0xE2D99296, u_read_px);
	hook(H_U_PEEK_PX2, "SceCtrl", 0xD197E3C7, 0x860BF292, u_peek_px2);
	hook(H_U_READ_PX2, "SceCtrl", 0xD197E3C7, 0xA7178860, u_read_px2);
	hook(H_U_PEEK_N2,  "SceCtrl", 0xD197E3C7, 0x81A89660, u_peek_n2);
	hook(H_U_READ_N2,  "SceCtrl", 0xD197E3C7, 0x27A0C5FB, u_read_n2);
	hook(H_U_TOUCH_PEEK2, "SceTouch", 0x3E4F4A81, 0x3AD3D0A1, u_touch_peek2);
	hook(H_U_TOUCH_READ2, "SceTouch", 0x3E4F4A81, 0x39401BEA, u_touch_read2);

	g_sysevent_ret = ksceKernelRegisterSysEventHandler("vitasaver_sysevent", sysevent_handler, NULL);

	g_thid = ksceKernelCreateThread("vitasaver", saver_thread, 0x10000100, 0x4000, 0, 0x10000, NULL);
	if (g_thid >= 0)
		ksceKernelStartThread(g_thid, 0, NULL);

	return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize args, void *argp)
{
	(void)args; (void)argp;
	g_run = 0;
	if (g_thid >= 0) {
		ksceKernelWaitThreadEnd(g_thid, NULL, NULL);
		ksceKernelDeleteThread(g_thid);
	}
	g_hold = 0;
	saver_stop();
	unhook_all();
	if (g_ovl_uid >= 0)
		ksceKernelFreeMemBlock(g_ovl_uid);
	if (g_mem_uid >= 0)
		ksceKernelFreeMemBlock(g_mem_uid);
	return SCE_KERNEL_STOP_SUCCESS;
}
