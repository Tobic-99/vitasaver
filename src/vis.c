/*
 * VitaSaver - visualization engine
 *
 * Original effects written for the Vita, in the spirit of the classic
 * AIMP / Sonique visualizations: NeoUniverse, Xoo, Through the Waves,
 * plus Warp (hyperspace starfield), Swirl and Veins.
 * (The original plugins are Windows x86 DLLs and cannot run on the Vita, so
 * these are re-creations, not ports.)
 *
 * Integer math only: no floating point, so it is safe in a kernel thread.
 */
#include "vis.h"
#include "sintab.h"

#ifndef VIS_API
#define VIS_API vis_hi
#endif

#define W VIS_W
#define H VIS_H
#define CX (W / 2)
#define CY (H / 2)
/* sizes were designed for 480x272: scale them to the real resolution */
#define SC(n) ((n) * W / 480)
#define XS_Q16 (480 * 65536 / W)   /* screen x -> design x, Q16 */
/* thin marks (points, lines) cover less of a bigger picture: brighten them */
#define BOOST(v) clampi((v) * W / 480, 0, 254)

/* ---------- memory planes ---------- */
static uint8_t *fb_prev, *fb_cur;        /* feedback ping-pong          */
static uint8_t *disp[2];                 /* finished frames for display */
static uint16_t *tab_ang;                /* angle, 1024 per turn (2 planes) */
static uint8_t *tab_dep;                 /* tunnel depth                    */
static uint8_t *tab_dist;                /* distance from the centre, 0..255 */
static uint32_t pal_out[2][256];
static volatile int front = 0;

static int      cur_vis = 0;
static uint32_t last_tick = 0;
static uint32_t tick = 0;                /* 60 per second */
static uint32_t label_until = 0;
static uint32_t now_ms = 0;
static uint32_t rng = 0x12345678;
static int      master = 256;            /* overall brightness (fade-out)   */
static int      eff_started = 0;         /* first frame of this effect done */
static uint32_t eff_start_ms = 0;        /* when it started (fade-in)       */

/* ---------- small helpers ---------- */
static inline int isin(int a) { return sin_tab[a & 1023]; }
static inline int icos(int a) { return sin_tab[(a + 256) & 1023]; }
static inline uint32_t rnd(void) { rng = rng * 1664525u + 1013904223u; return rng >> 8; }
static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static uint32_t isqrt(uint32_t n)
{
	uint32_t res = 0, bit = 1u << 30;
	while (bit > n) bit >>= 2;
	while (bit) {
		if (n >= res + bit) { n -= res + bit; res = (res >> 1) + bit; }
		else res >>= 1;
		bit >>= 2;
	}
	return res;
}

static void clear(uint8_t *p, int v)
{
	uint32_t *q = (uint32_t *)p;
	uint32_t w = (uint32_t)v * 0x01010101u;
	for (int i = 0; i < VIS_NPIX / 4; i++) q[i] = w;
}

static void copy(uint8_t *dst, const uint8_t *src)
{
	uint32_t *d = (uint32_t *)dst;
	const uint32_t *s = (const uint32_t *)src;
	for (int i = 0; i < VIS_NPIX / 4; i++) d[i] = s[i];
}

static inline void plot_add(uint8_t *b, int x, int y, int v)
{
	if ((unsigned)x >= W || (unsigned)y >= H) return;
	uint8_t *p = &b[y * W + x];
	int n = *p + v;
	*p = n > 254 ? 254 : n;
}

static void line_add(uint8_t *b, int x0, int y0, int x1, int y1, int v)
{
	int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
	int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
	int err = dx + dy, guard = 2000;
	while (guard--) {
		plot_add(b, x0, y0, v);
		if (x0 == x1 && y0 == y1) break;
		int e2 = 2 * err;
		if (e2 >= dy) { err += dy; x0 += sx; }
		if (e2 <= dx) { err += dx; y0 += sy; }
	}
}

/* ---------- fake "audio" (the Vita gives us no system-wide audio feed) ----- */
static int bass = 0, beat_phase = 0, beat_len = 30;
static int bands[16], band_target[16];

static void audio_step(void)
{
	if (++beat_phase >= beat_len) {
		beat_phase = 0;
		bass = 256;
		beat_len = 24 + (int)(rnd() % 12);
	}
	bass = (bass * 232) >> 8;
	for (int b = 0; b < 16; b++) {
		if ((rnd() & 7) == 0 || beat_phase == 0)
			band_target[b] = (int)(rnd() % 200) * (24 - b) / 24 + (bass >> 2);
		bands[b] += (band_target[b] - bands[b]) >> 2;
	}
}

/* ---------- palettes ---------- */
typedef struct { uint8_t r, g, b; } rgb_t;

static void build_palette(uint32_t *out, const rgb_t *stops, int nstops, int bright)
{
	for (int i = 0; i < 255; i++) {
		int pos = i * (nstops - 1) * 256 / 254;
		int s = pos >> 8, f = pos & 255;
		if (s >= nstops - 1) { s = nstops - 2; f = 256; }
		int r = stops[s].r + ((stops[s + 1].r - stops[s].r) * f >> 8);
		int g = stops[s].g + ((stops[s + 1].g - stops[s].g) * f >> 8);
		int b = stops[s].b + ((stops[s + 1].b - stops[s].b) * f >> 8);
		r = r * bright >> 8; g = g * bright >> 8; b = b * bright >> 8;
		out[i] = 0xFF000000u | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
	}
	out[255] = 0xFFFFFFFFu; /* reserved: label text */
}

static rgb_t mix(rgb_t a, rgb_t b, int f)
{
	rgb_t o = { (uint8_t)(a.r + ((b.r - a.r) * f >> 8)),
	            (uint8_t)(a.g + ((b.g - a.g) * f >> 8)),
	            (uint8_t)(a.b + ((b.b - a.b) * f >> 8)) };
	return o;
}

/* ---------- generic feedback: rotate + zoom + blur + fade ---------- */
/* zoom_q16 > 65536 : image grows outwards (flying forward)
 * zoom_q16 < 65536 : image shrinks towards the centre             */
static void feedback(const uint8_t *src, uint8_t *dst, int zoom_q16, int rot, int fade)
{
	int s = (1 << 24) / (zoom_q16 >> 8);
	int cr = (icos(rot) * s) >> 12;
	int sr = (isin(rot) * s) >> 12;
	for (int y = 0; y < H; y++) {
		int u = (CX << 16) - CX * cr - (y - CY) * sr;
		int v = (CY << 16) - CX * sr + (y - CY) * cr;
		uint8_t *d = &dst[y * W];
		for (int x = 0; x < W; x++, u += cr, v += sr) {
			int sx = u >> 16, sy = v >> 16, val = 0;
			if ((unsigned)sx < W - 1 && (unsigned)sy < H - 1) {
				const uint8_t *p = &src[sy * W + sx];
				val = ((p[0] + p[1] + p[W] + p[W + 1]) >> 2) - fade;
				if (val < 0) val = 0;
			}
			d[x] = (uint8_t)val;
		}
	}
}

/* ======================================================================
 * 1. NeoUniverse - morphing 3D particle constellations, flying forward
 * ====================================================================== */
#define NEO_N 1000
#define NEO_SHAPES 5
static int16_t neo_pts[NEO_SHAPES][NEO_N][3];

static void neo_init_shapes(void)
{
	for (int i = 0; i < NEO_N; i++) {
		/* sphere */
		int z = -100 + 200 * i / (NEO_N - 1);
		int r = (int)isqrt((uint32_t)(10000 - z * z));
		int a = i * 391;
		neo_pts[0][i][0] = (int16_t)(r * icos(a) >> 12);
		neo_pts[0][i][1] = (int16_t)z;
		neo_pts[0][i][2] = (int16_t)(r * isin(a) >> 12);
		/* torus */
		int b = i * 1024 / NEO_N;
		a = (i * 13 * 1024 / NEO_N) & 1023;
		int rr = 70 + (30 * icos(a) >> 12);
		neo_pts[1][i][0] = (int16_t)(rr * icos(b) >> 12);
		neo_pts[1][i][1] = (int16_t)(30 * isin(a) >> 12);
		neo_pts[1][i][2] = (int16_t)(rr * isin(b) >> 12);
		/* 3-arm spiral galaxy */
		int arm = i % 3, t = (i / 3) * 1024 / (NEO_N / 3 + 1);
		int rad = 8 + t * 100 / 1024 + (isin(i * 53) * 6 >> 12);
		a = t * 2 + arm * 341;
		neo_pts[2][i][0] = (int16_t)(rad * icos(a) >> 12);
		neo_pts[2][i][1] = (int16_t)(isin(i * 97) * 8 >> 12);
		neo_pts[2][i][2] = (int16_t)(rad * isin(a) >> 12);
		/* double helix */
		t = i * 1024 / NEO_N;
		a = t * 3 + (i & 1) * 512;
		neo_pts[3][i][0] = (int16_t)(45 * icos(a) >> 12);
		neo_pts[3][i][1] = (int16_t)(-110 + t * 220 / 1024);
		neo_pts[3][i][2] = (int16_t)(45 * isin(a) >> 12);
		/* cube lattice 10x10x10 */
		neo_pts[4][i][0] = (int16_t)((i % 10) * 20 - 90);
		neo_pts[4][i][1] = (int16_t)((i / 10 % 10) * 20 - 90);
		neo_pts[4][i][2] = (int16_t)((i / 100) * 20 - 90);
	}
}

static int neo_order[NEO_SHAPES];

static void neo_frame(uint8_t *src, uint8_t *dst)
{
	feedback(src, dst, 65536 + 2200 + bass * 6, 2, 13);

	int seg = (int)(tick / 480);              /* 8 s per shape */
	int f = (int)(tick % 480);
	int m = f < 300 ? 0 : (f - 300) * 256 / 180; /* hold, then morph */
	m = (m * m * (768 - 2 * m)) >> 16;        /* smoothstep */
	const int16_t (*A)[3] = neo_pts[neo_order[seg % NEO_SHAPES]];
	const int16_t (*B)[3] = neo_pts[neo_order[(seg + 1) % NEO_SHAPES]];

	int ay = (int)tick * 3, ax = 150 + (isin((int)tick) >> 6);
	int cy = icos(ay), sy = isin(ay), cx = icos(ax), sx = isin(ax);
	int scale = 256 + (bass >> 2);

	for (int i = 0; i < NEO_N; i++) {
		int x = A[i][0] + (((B[i][0] - A[i][0]) * m) >> 8);
		int y = A[i][1] + (((B[i][1] - A[i][1]) * m) >> 8);
		int z = A[i][2] + (((B[i][2] - A[i][2]) * m) >> 8);
		x = x * scale >> 8; y = y * scale >> 8; z = z * scale >> 8;
		int x1 = (x * cy - z * sy) >> 12;
		int z1 = (x * sy + z * cy) >> 12;
		int y2 = (y * cx - z1 * sx) >> 12;
		int z2 = ((y * sx + z1 * cx) >> 12) + 300;
		if (z2 < 40) continue;
		int px = CX + x1 * SC(230) / z2;
		int py = CY + y2 * SC(230) / z2;
		int v = BOOST(clampi(200 - (z2 - 170) * 160 / 300, 40, 200));
		/* soft glow: bright core, dimmer cross, faint corners */
		plot_add(dst, px, py, v);
		plot_add(dst, px + 1, py, v >> 1);
		plot_add(dst, px - 1, py, v >> 1);
		plot_add(dst, px, py + 1, v >> 1);
		plot_add(dst, px, py - 1, v >> 1);
		if (z2 < 260 || W > 480) { /* near ones (and all at high res) are bigger */
			plot_add(dst, px + 1, py + 1, v >> 2);
			plot_add(dst, px - 1, py - 1, v >> 2);
			plot_add(dst, px + 1, py - 1, v >> 2);
			plot_add(dst, px - 1, py + 1, v >> 2);
		}
	}
}

static void neo_palette(uint32_t *out, int bright)
{
	static const rgb_t setA[5] = { {0,0,0}, {10,20,90}, {120,30,170}, {255,120,90}, {255,250,230} };
	static const rgb_t setB[5] = { {0,0,0}, {0,60,80}, {30,140,200}, {200,120,255}, {250,240,255} };
	int f = (isin((int)tick / 2) + 4096) >> 5; /* 0..256 */
	rgb_t st[5];
	for (int i = 0; i < 5; i++) st[i] = mix(setA[i], setB[i], f);
	build_palette(out, st, 5, bright);
}

/* ======================================================================
 * 2. Xoo - kaleidoscopic spectrum mandala sucked into the centre
 * ====================================================================== */
static void xoo_frame(uint8_t *src, uint8_t *dst)
{
	feedback(src, dst, 65536 - 2600, -6 + (isin((int)tick * 2) >> 10), 3);

	int base = (int)tick * 2;
	for (int sym = 0; sym < 12; sym++) {
		for (int b = 0; b < 16; b++) {
			int a = base + sym * 1024 / 12 + ((sym & 1) ? -b * 4 : b * 4);
			int r0 = SC(60 + b * 3);
			int r1 = r0 + SC(8 + (bands[b] >> 2));
			int ca = icos(a), sa = isin(a);
			line_add(dst, CX + (r0 * ca >> 12), CY + (r0 * sa >> 12),
			              CX + (r1 * ca >> 12), CY + (r1 * sa >> 12), 120);
		}
	}
	/* pulsing ring */
	int rad = SC(28 + (bass >> 3));
	for (int a = 0; a < 1024; a += 2)
		plot_add(dst, CX + (rad * icos(a) >> 12), CY + (rad * isin(a) >> 12), 200);
}

static void xoo_palette(uint32_t *out, int bright)
{
	static const rgb_t setA[5] = { {0,0,0}, {0,70,60}, {60,200,60}, {240,230,60}, {255,255,240} };
	static const rgb_t setB[5] = { {0,0,0}, {70,0,80}, {230,40,120}, {255,170,40}, {255,250,230} };
	int f = (isin((int)tick / 3) + 4096) >> 5;
	rgb_t st[5];
	for (int i = 0; i < 5; i++) st[i] = mix(setA[i], setB[i], f);
	build_palette(out, st, 5, bright);
}

/* ======================================================================
 * 6. Veins - pulsing, twisting organic tunnel
 * ====================================================================== */
static void tunnel_init_tables(void)
{
	for (int y = 0; y < H; y++) {
		for (int x = 0; x < W; x++) {
			int dx = x - CX, dy = y - CY;
			int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
			/* atan(r) ~ r*pi/4 + 0.273*r*(1-r), r = min/max, in 1024ths of a turn */
			int a;
			if (ax == 0 && ay == 0) a = 0;
			else {
				int mn = ax < ay ? ax : ay, mx = ax < ay ? ay : ax;
				int q = mn * 256 / mx;                             /* r, Q8 */
				a = (128 * q + ((44 * q * (256 - q)) >> 8)) >> 8;  /* 0..128 */
				if (ay > ax) a = 256 - a;
			}
			if (dx < 0) a = 512 - a;
			if (dy < 0) a = 1024 - a;
			int dist = (int)isqrt((uint32_t)(dx * dx + dy * dy)) * 480 / W;
			int i = y * W + x;
			tab_ang[i] = (uint16_t)(a & 1023);
			tab_dep[i] = (uint8_t)((8192 / (dist + 4)) & 255);
			tab_dist[i] = (uint8_t)clampi(dist, 0, 255);
		}
	}
}

static void veins_frame(uint8_t *src, uint8_t *dst)
{
	(void)src;
	int t = (int)tick;
	int heart = 170 + (bass * 85 >> 8);   /* heartbeat brightness */
	int squeeze = bass >> 4;              /* walls contract on the beat */
	for (int i = 0; i < VIS_NPIX; i++) {
		int a = tab_ang[i], d = tab_dep[i];
		int u4 = a + (t << 1) + (isin(d * 8 + t * 6) >> 7);   /* 4x finer */
		int v = d + t * 3 + squeeze;
		/* veins: crossing ridges, sharpened */
		int r1 = isin(u4 * 6 + (isin(v * 4) >> 5)) >> 4;  /* -256..256 */
		int r2 = isin(v * 12 - u4 * 2) >> 4;
		int vein = 256 - (r1 < 0 ? -r1 : r1);              /* 0..256, bright at ridge */
		int flesh = 128 + (r2 >> 1);
		int val = ((vein * vein) >> 9) + (flesh >> 1);     /* ~0..255 */
		int sh = tab_dist[i] * 2;
		val = (val * (sh > 255 ? 255 : sh)) >> 8;
		val = (val * heart) >> 8;
		dst[i] = (uint8_t)(val > 254 ? 254 : val);
	}
}

static void veins_palette(uint32_t *out, int bright)
{
	static const rgb_t st[6] = { {0,0,0}, {40,0,8}, {130,6,20}, {220,40,50}, {255,150,120}, {255,235,215} };
	build_palette(out, st, 6, bright);
}


/* ======================================================================
 * 3. Through the Waves - layered sine ribbons rising like spray
 * ====================================================================== */
static void waves_frame(uint8_t *src, uint8_t *dst)
{
	/* scroll up with a little blur and fade */
	for (int y = 0; y < H - 1; y++) {
		const uint8_t *s = &src[(y + 1) * W];
		uint8_t *d = &dst[y * W];
		d[0] = 0; d[W - 1] = 0;
		for (int x = 1; x < W - 1; x++) {
			int v = ((s[x - 1] + 2 * s[x] + s[x + 1]) >> 2) - 4;
			d[x] = (uint8_t)(v < 0 ? 0 : v);
		}
	}
	for (int x = 0; x < W; x++) dst[(H - 1) * W + x] = 0;

	int t = (int)tick;
	for (int w = 0; w < 5; w++) {
		int base = CY + SC(30 + (w - 2) * 20);
		int amp = SC(14 + w * 4 + (bands[w * 3] >> 3));
		int k1 = 3 + w, k2 = 7 - w, s1 = 5 + w * 2, s2 = 3 + w;
		int prev = -1, inten = 110 + w * 25;
		for (int x = 0; x < W; x++) {
			int xd = (x * XS_Q16) >> 16;                 /* design x */
			int y = base + ((isin(xd * k1 + t * s1) * amp) >> 12)
			             + ((isin(xd * k2 - t * s2 + w * 200) * amp) >> 13);
			if (prev < 0) prev = y;
			int y0 = prev < y ? prev : y, y1 = prev < y ? y : prev;
			for (int yy = y0; yy <= y1 + SC(1); yy++) plot_add(dst, x, yy, inten);
			prev = y;
		}
	}
}

static void waves_palette(uint32_t *out, int bright)
{
	static const rgb_t st[5] = { {0,0,0}, {0,18,60}, {0,90,170}, {40,200,230}, {235,255,255} };
	build_palette(out, st, 5, bright);
}


/* ======================================================================
 * 4. Warp - flying through a starfield at hyperspace speed
 * ====================================================================== */
#define STARS 900
static int st_x[STARS], st_y[STARS], st_z[STARS];

static void warp_spawn(int i, int far)
{
	st_x[i] = (int)(rnd() % 2048) - 1024;
	st_y[i] = (int)(rnd() % 1200) - 600;
	st_z[i] = far ? 1024 - (int)(rnd() % 64) : 16 + (int)(rnd() % 1008);
}

static void warp_init(void)
{
	for (int i = 0; i < STARS; i++) warp_spawn(i, 0);
}

static void warp_frame(uint8_t *src, uint8_t *dst)
{
	int t = (int)tick;
	/* trails: zoom out from the centre, slowly rolling */
	feedback(src, dst, 65536 + 3000 + bass * 4, isin(t) >> 10, 12);
	int speed = 9 + (isin(t * 2) >> 10) + (bass >> 4);    /* surges */
	for (int i = 0; i < STARS; i++) {
		int z0 = st_z[i];
		int z1 = z0 - speed;
		if (z1 <= 12) { warp_spawn(i, 1); continue; }
		st_z[i] = z1;
		int x0 = CX + st_x[i] * SC(160) / z0, y0 = CY + st_y[i] * SC(160) / z0;
		int x1 = CX + st_x[i] * SC(160) / z1, y1 = CY + st_y[i] * SC(160) / z1;
		if ((unsigned)x1 >= W || (unsigned)y1 >= H) { warp_spawn(i, 1); continue; }
		int v = BOOST(clampi(280 - z1 / 5, 70, 254));
		line_add(dst, x0, y0, x1, y1, v);
		if (W > 480) line_add(dst, x0, y0 + 1, x1, y1 + 1, v >> 1);
		plot_add(dst, x1 + 1, y1, v >> 1);
		plot_add(dst, x1, y1 + 1, v >> 1);
	}
}

static void warp_palette(uint32_t *out, int bright)
{
	static const rgb_t setA[5] = { {0,0,0}, {10,10,70}, {50,90,220}, {150,210,255}, {255,255,255} };
	static const rgb_t setB[5] = { {0,0,0}, {40,0,60}, {160,40,200}, {255,150,230}, {255,255,255} };
	int f = (isin((int)tick / 5) + 4096) >> 5;
	rgb_t st[5];
	for (int i = 0; i < 5; i++) st[i] = mix(setA[i], setB[i], f);
	build_palette(out, st, 5, bright);
}

/* ======================================================================
 * 5. Swirl - glowing ribbons dissolving into a liquid whirlpool
 * ====================================================================== */
static int sw_dx[H], sw_dy[W];

/* feedback with zoom + rotation plus a wavy displacement */
static void feedback_warp(const uint8_t *src, uint8_t *dst, int zoom_q16, int rot, int fade, int t)
{
	for (int y = 0; y < H; y++) sw_dx[y] = isin(((y * XS_Q16) >> 16) * 5 + t * 4) * SC(40);  /* ~ +-2.5 px, Q16 */
	for (int x = 0; x < W; x++) sw_dy[x] = isin(((x * XS_Q16) >> 16) * 4 - t * 3) * SC(40);
	int s = (1 << 24) / (zoom_q16 >> 8);
	int cr = (icos(rot) * s) >> 12;
	int sr = (isin(rot) * s) >> 12;
	for (int y = 0; y < H; y++) {
		int u = (CX << 16) - CX * cr - (y - CY) * sr + sw_dx[y];
		int v = (CY << 16) - CX * sr + (y - CY) * cr;
		uint8_t *d = &dst[y * W];
		for (int x = 0; x < W; x++, u += cr, v += sr) {
			int sx = u >> 16, sy = (v + sw_dy[x]) >> 16, val = 0;
			if ((unsigned)sx < W - 1 && (unsigned)sy < H - 1) {
				const uint8_t *p = &src[sy * W + sx];
				val = ((p[0] + p[1] + p[W] + p[W + 1]) >> 2) - fade;
				if (val < 0) val = 0;
			}
			d[x] = (uint8_t)val;
		}
	}
}

static void swirl_frame(uint8_t *src, uint8_t *dst)
{
	int t = (int)tick;
	feedback_warp(src, dst, 65536 + 900 + bass * 3, 4 + (isin(t / 2) >> 10), 6, t);
	/* three Lissajous ribbons */
	for (int k = 0; k < 3; k++) {
		int px = -1, py = -1;
		int r1 = SC(150 + k * 20 + (bands[k * 4] >> 2)), r2 = SC(90 - k * 15);
		for (int i = 0; i <= 256; i++) {
			int a = i * 4;
			int x = CX + ((isin(a * (2 + k) / 2 + t * (3 + k)) * r1) >> 12)
			           + ((icos(a * 3 - t * 2) * SC(30)) >> 12);
			int y = CY + ((icos(a * (3 + k) / 2 + t * 2 + k * 200) * r2) >> 12);
			if (px >= 0) line_add(dst, px, py, x, y, BOOST(70 + k * 25));
			px = x; py = y;
		}
	}
}

static void swirl_palette(uint32_t *out, int bright)
{
	static const rgb_t setA[5] = { {0,0,0}, {50,0,90}, {0,120,210}, {120,255,180}, {255,255,255} };
	static const rgb_t setB[5] = { {0,0,0}, {90,10,30}, {230,60,120}, {255,200,90}, {255,255,240} };
	int f = (isin((int)tick / 3) + 4096) >> 5;
	rgb_t st[5];
	for (int i = 0; i < 5; i++) st[i] = mix(setA[i], setB[i], f);
	build_palette(out, st, 5, bright);
}

/* ---------- tiny 5x7 font for the effect name label ---------- */
static const struct { char c; uint8_t rows[7]; } font[] = {
	{'A',{14,17,17,31,17,17,17}}, {'B',{30,17,17,30,17,17,30}},
	{'C',{14,17,16,16,16,17,14}}, {'D',{30,17,17,17,17,17,30}},
	{'E',{31,16,16,30,16,16,31}}, {'F',{31,16,16,30,16,16,16}},
	{'G',{14,17,16,23,17,17,15}}, {'H',{17,17,17,31,17,17,17}},
	{'I',{14,4,4,4,4,4,14}},      {'J',{7,2,2,2,2,18,12}},
	{'K',{17,18,20,24,20,18,17}}, {'L',{16,16,16,16,16,16,31}},
	{'M',{17,27,21,21,17,17,17}}, {'N',{17,25,21,19,17,17,17}},
	{'O',{14,17,17,17,17,17,14}}, {'P',{30,17,17,30,16,16,16}},
	{'Q',{14,17,17,17,21,18,13}}, {'R',{30,17,17,30,20,18,17}},
	{'S',{15,16,16,14,1,1,30}},   {'T',{31,4,4,4,4,4,4}},
	{'U',{17,17,17,17,17,17,14}}, {'V',{17,17,17,17,17,10,4}},
	{'W',{17,17,17,21,21,21,10}}, {'X',{17,17,10,4,10,17,17}},
	{'Y',{17,17,10,4,4,4,4}},     {'Z',{31,1,2,4,8,16,31}},
	{'<',{2,4,8,16,8,4,2}},       {'>',{8,4,2,1,2,4,8}},
};

static void draw_text(uint8_t *b, const char *s, int y, int scale)
{
	int len = 0;
	while (s[len]) len++;
	int x = CX - (len * 6 * scale) / 2;
	for (; *s; s++, x += 6 * scale) {
		const uint8_t *rows = 0;
		for (unsigned k = 0; k < sizeof(font) / sizeof(font[0]); k++)
			if (font[k].c == *s) rows = font[k].rows;
		if (!rows) continue;
		for (int r = 0; r < 7; r++)
			for (int c = 0; c < 5; c++)
				if (rows[r] & (16 >> c))
					for (int dy = 0; dy < scale; dy++)
						for (int dx = 0; dx < scale; dx++) {
							int px = x + c * scale + dx, py = y + r * scale + dy;
							if ((unsigned)(px + 1) < W && (unsigned)(py + 1) < H)
								b[(py + 1) * W + px + 1] = 0;   /* shadow */
							if ((unsigned)px < W && (unsigned)py < H)
								b[py * W + px] = 255;           /* white  */
						}
	}
}

/* ====================================================================== */

static const char *names[VIS_COUNT] = { "NEOUNIVERSE", "XOO", "THROUGH THE WAVES",
                                        "WARP", "SWIRL", "VEINS" };

static const char *vis_name(int which)
{
	return (which >= 0 && which < VIS_COUNT) ? names[which] : "";
}

static void vis_init(void *mem)
{
	uint8_t *m = (uint8_t *)mem;
	fb_prev   = m; m += VIS_NPIX;
	fb_cur    = m; m += VIS_NPIX;
	disp[0]   = m; m += VIS_NPIX;
	disp[1]   = m; m += VIS_NPIX;
	tab_ang   = (uint16_t *)m; m += 2 * VIS_NPIX;
	tab_dep   = m; m += VIS_NPIX;
	tab_dist  = m;
	clear(fb_prev, 0); clear(fb_cur, 0); clear(disp[0], 0); clear(disp[1], 0);
	for (int i = 0; i < 256; i++) pal_out[0][i] = pal_out[1][i] = 0xFF000000u;
	neo_init_shapes();
	tunnel_init_tables();
}

static void vis_start(int which, uint32_t seed)
{
	cur_vis = (which >= 0 && which < VIS_COUNT) ? which : 0;
	rng ^= seed;
	clear(fb_prev, 0);
	clear(fb_cur, 0);
	tick = 0; last_tick = 0;
	bass = 0; beat_phase = 0;
	for (int b = 0; b < 16; b++) bands[b] = band_target[b] = 0;
	eff_started = 0;
	label_until = 0; /* a label from an earlier session must not linger */
	if (cur_vis == VIS_WARP) warp_init();
	/* random shape order for NeoUniverse */
	for (int i = 0; i < NEO_SHAPES; i++) neo_order[i] = i;
	for (int i = NEO_SHAPES - 1; i > 0; i--) {
		int j = (int)(rnd() % (uint32_t)(i + 1));
		int tmp = neo_order[i]; neo_order[i] = neo_order[j]; neo_order[j] = tmp;
	}
}

static int vis_current(void) { return cur_vis; }

static void vis_set_master(int bright)
{
	master = clampi(bright, 0, 256);
}

static void vis_show_label(uint32_t ms_now, uint32_t duration_ms)
{
	label_until = ms_now + duration_ms;
}

static void vis_render(uint32_t ms)
{
	now_ms = ms;
	if (!eff_started) { eff_started = 1; eff_start_ms = ms; }
	uint32_t target = ms * 60 / 1000;
	uint32_t steps = target - last_tick;
	if (steps > 4) steps = 4;
	if (steps == 0) steps = 1;
	last_tick = target;
	for (uint32_t i = 0; i < steps; i++) audio_step();
	tick = target;

	/* swap feedback buffers */
	uint8_t *t = fb_prev; fb_prev = fb_cur; fb_cur = t;

	int back = front ^ 1;
	/* fade in for 1.2 s whenever an effect starts (also after L / R) */
	uint32_t age = ms - eff_start_ms;
	int bright = age < 1200 ? (int)(age * 256 / 1200) : 256;
	bright = bright * master >> 8;

	switch (cur_vis) {
	case VIS_NEOUNIVERSE: neo_frame(fb_prev, fb_cur);   neo_palette(pal_out[back], bright);   break;
	case VIS_XOO:         xoo_frame(fb_prev, fb_cur);   xoo_palette(pal_out[back], bright);   break;
	case VIS_WAVES:       waves_frame(fb_prev, fb_cur); waves_palette(pal_out[back], bright); break;
	case VIS_WARP:        warp_frame(fb_prev, fb_cur);  warp_palette(pal_out[back], bright);  break;
	case VIS_SWIRL:       swirl_frame(fb_prev, fb_cur); swirl_palette(pal_out[back], bright); break;
	default:              veins_frame(fb_prev, fb_cur); veins_palette(pal_out[back], bright); break;
	}

	copy(disp[back], fb_cur);
	if (ms < label_until) {
		char buf[24];
		const char *n = names[cur_vis];
		int k = 0;
		buf[k++] = '<'; buf[k++] = ' ';
		while (*n && k < 20) buf[k++] = *n++;
		buf[k++] = ' '; buf[k++] = '>'; buf[k] = 0;
		draw_text(disp[back], buf, H - SC(34), W >= 720 ? 3 : 2);
	}
	__sync_synchronize();
	front = back;
}

static const uint8_t *vis_front(const uint32_t **palette_abgr)
{
	int f = front;
	if (palette_abgr) *palette_abgr = pal_out[f];
	return disp[f];
}

const vis_api_t VIS_API = {
	VIS_W, VIS_H, VIS_MEM_SIZE,
	vis_init, vis_start, vis_current, vis_render, vis_show_label,
	vis_set_master, vis_name, vis_front,
};
