/*
 * Oekaki - EX-word DATAPLUS 6 (SH4A) お絵かきアプリ (exword-template 版)
 *
 * 参考: https://github.com/TheRainbowPhoenix/libdataplus-ex
 *       (タッチ処理の実装を少し改造して参考にしています)
 *
 * oswatch (EX-word DATAPLUS のタッチ状態モニタ) の main.c をもとにしています。
 * 純正OSがタッチ処理で更新している RAM 0x8C026A70 をそのまま使います。
 *   0x8C026A70 : X (生値, 16bit)
 *   0x8C026A72 : Y (生値, 16bit)
 * 実測では生値が 0..約3000 まで動くので、扱いやすいように 1/10 にしてから
 * キャリブレーションします (RAW_DIV)。
 * ペンダウン/アップは PFC_PRCR (0xA405011C) で判定します。
 *   0x1114 = 離れている / 0x1914 = タッチ中 (bit11 が立つ)
 * 座標の変化などは使わず、PRCR の bit11 だけを見ます。
 *
 * 生値は画面座標ではないので、起動時に「タッチ補正(キャリブレーション)UI」を出し、
 * 四隅を押してもらって 生値 -> 画面座標 の変換を作ります。結果は OEKAKI.CAL に保存し、
 * 次回起動時は自動で読み込みます。R キーでいつでも補正し直せます。
 *
 * 操作:
 *   タッチ           描く
 *   ENTER            色を切り替え
 *   UP / DOWN        筆の太さ
 *   LEFT             アンドゥ (直前のストロークを消す)
 *   RIGHT            キャンバスを BMP で保存 (_USER\OEKAKI.BMP)
 *   C                全消去
 *   R                タッチ補正をやり直す
 *   BACK / POWER     終了
 */
#include <string.h>
#include <stdio.h>
#include <syscalls/syscalls.h>
#include <graphics/drawing.h>
#include <graphics/color.h>
#include <graphics/text.h>
#include <graphics/lcdc.h>
#include <sh4a/input/keypad.h>

#define SCREEN_WIDTH   528
#define SCREEN_HEIGHT  320

#define TOUCH_ADDR     0x8C026A70UL    /* { u16 x; u16 y; } 純正OSのタッチ座標 */
#define PFC_PRCR       (*(volatile unsigned short *)0xA405011Cu)
#define PEN_BIT        0x0800u         /* タッチ中に立つ */

#define FB_BYTES       (SCREEN_WIDTH * SCREEN_HEIGHT * 2)
#define UNDO_BASE      0x8C800000UL    /* 外部RAM(アプリ用)。1面分のアンドゥバッファ */
#define CAL_MAGIC      0x4F454332u     /* "OEC2" (スケール変更で形式更新) */
#define CAL_MARGIN     24
#define RAW_DIV        10              /* 生値 0..約3000 を 1/10 に */
#define CAL_MIN_SPAN   12              /* 小さすぎる補正結果は無効 */
#define CAL_STABLE     8               /* 補正中に許す生値のばらつき */

typedef unsigned char  u8;
typedef unsigned short u16;
typedef unsigned long  u32;

enum { MODE_CAL, MODE_DRAW };

typedef struct {
	u32 magic;
	int swap;
	int h0, h1;     /* 画面の左端 / 右端に対応する生値 */
	int v0, v1;     /* 画面の上端 / 下端に対応する生値 */
} cal_t;

static u16 *fb;
static int fh, canvas_h;
static cal_t cal;
static int cal_valid;

/* 補正用に取った4隅の生値 */
static long raw_x[4], raw_y[4];

/* 色 (create_rgb16 の結果を init で埋める) */
static u16 palette[8];
static const char *const color_name[8] = {
	"WHITE", "BLACK", "RED", "GREEN", "BLUE", "YELLOW", "CYAN", "MAGENTA"
};
static int color_idx;

static char msg[64];
static int msg_ttl;

extern char *log_filename(char *name);

/* ------------------------------------------------------------------ */
/* 小物                                                                */
/* ------------------------------------------------------------------ */
static long absl(long a) { return a < 0 ? -a : a; }

/* 符号つき除算。可変除数は unsigned 除算(udivsi3)だけがリンクできるため手動で符号処理 */
static long sdiv(long a, long b)
{
	unsigned long ua = a < 0 ? (unsigned long)(-a) : (unsigned long)a;
	unsigned long ub = b < 0 ? (unsigned long)(-b) : (unsigned long)b;
	long q = ub ? (long)(ua / ub) : 0;
	return ((a < 0) != (b < 0)) ? -q : q;
}

static int clamp_int(int v, int lo, int hi)
{
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

static void set_msg(const char *s)
{
	strncpy(msg, s, sizeof(msg) - 1);
	msg[sizeof(msg) - 1] = 0;
	msg_ttl = 120;
}

static int edge(int now, int *prev)
{
	int e = now && !*prev;
	*prev = now;
	return e;
}

/* ------------------------------------------------------------------ */
/* タッチ読み取り                                                       */
/* ------------------------------------------------------------------ */
static void read_touch(unsigned int *rx, unsigned int *ry)
{
	unsigned long v = *(volatile unsigned long *)TOUCH_ADDR;
	*rx = (unsigned int)(((v >> 16) & 0xFFFF) / RAW_DIV);
	*ry = (unsigned int)((v & 0xFFFF) / RAW_DIV);
}

static int prcr_pen(void)
{
	return (PFC_PRCR & PEN_BIT) ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* キャリブレーション                                                   */
/* ------------------------------------------------------------------ */
static void map_raw(long rx, long ry, int *px, int *py)
{
	long h = cal.swap ? ry : rx;
	long v = cal.swap ? rx : ry;
	long x, y;

	x = CAL_MARGIN + sdiv((h - cal.h0) * (SCREEN_WIDTH - 1 - 2 * CAL_MARGIN),
	                      cal.h1 - cal.h0);
	y = CAL_MARGIN + sdiv((v - cal.v0) * (SCREEN_HEIGHT - 1 - 2 * CAL_MARGIN),
	                      cal.v1 - cal.v0);
	*px = clamp_int((int)x, 0, SCREEN_WIDTH - 1);
	*py = clamp_int((int)y, 0, SCREEN_HEIGHT - 1);
}

static int calibrate_from_corners(void)
{
	long dx = absl(raw_x[1] - raw_x[0]) + absl(raw_x[3] - raw_x[2]);
	long dy = absl(raw_y[1] - raw_y[0]) + absl(raw_y[3] - raw_y[2]);
	const long *h, *v;

	cal.swap = (dy > dx) ? 1 : 0;
	h = cal.swap ? raw_y : raw_x;
	v = cal.swap ? raw_x : raw_y;

	cal.h0 = (int)((h[0] + h[2]) / 2);   /* 左上・左下 */
	cal.h1 = (int)((h[1] + h[3]) / 2);   /* 右上・右下 */
	cal.v0 = (int)((v[0] + v[1]) / 2);   /* 左上・右上 */
	cal.v1 = (int)((v[2] + v[3]) / 2);   /* 左下・右下 */

	if (absl(cal.h1 - cal.h0) < CAL_MIN_SPAN || absl(cal.v1 - cal.v0) < CAL_MIN_SPAN) {
		cal_valid = 0;
		return 0;
	}
	cal.magic = CAL_MAGIC;
	cal_valid = 1;
	return 1;
}

static char *cal_path(void)
{
	return log_filename("_USER\\OEKAKI.CAL");
}

static int cal_load(void)
{
	char *path = cal_path();
	int fd, n;

	fd = sys_open(path, FILE_RD);
	if (fd < 0) {
		path = log_filename("OEKAKI.CAL");
		fd = sys_open(path, FILE_RD);
	}
	if (fd < 0) return 0;
	n = sys_read(fd, &cal, (int)sizeof(cal));
	sys_close(fd);
	if (n != (int)sizeof(cal) || cal.magic != CAL_MAGIC) return 0;
	if (absl(cal.h1 - cal.h0) < CAL_MIN_SPAN || absl(cal.v1 - cal.v0) < CAL_MIN_SPAN) return 0;
	cal_valid = 1;
	return 1;
}

static void cal_save(void)
{
	char *path;
	int fd;

	if (!cal_valid) return;
	path = cal_path();
	sys_delete(path);
	if (sys_create(path, 1) < 0) {
		path = log_filename("OEKAKI.CAL");
		sys_delete(path);
		if (sys_create(path, 1) < 0) return;
	}
	fd = sys_open(path, FILE_WR);
	if (fd < 0) return;
	sys_write(fd, &cal, (int)sizeof(cal));
	sys_close(fd);
}

/* ------------------------------------------------------------------ */
/* 描画                                                                */
/* ------------------------------------------------------------------ */
static int brush = 4;

static void stamp(int cx, int cy)
{
	int i, j, r = brush / 2;

	for (j = -r; j <= r; j++) {
		if (cy + j < 0 || cy + j >= canvas_h) continue;
		for (i = -r; i <= r; i++) {
			if (cx + i < 0 || cx + i >= SCREEN_WIDTH) continue;
			set_pixel((u16)(cx + i), (u16)(cy + j), palette[color_idx]);
		}
	}
}

/* 2点を太い線で結ぶ (点の間をすき間なく埋める) */
static void stroke_line(int x0, int y0, int x1, int y1)
{
	int dx = x1 - x0, dy = y1 - y0;
	int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1;
	int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
	int err = ax - ay;

	for (;;) {
		stamp(x0, y0);
		if (x0 == x1 && y0 == y1) break;
		{
			int e2 = 2 * err;
			if (e2 > -ay) { err -= ay; x0 += sx; }
			if (e2 < ax)  { err += ax; y0 += sy; }
		}
	}
}

static void cross(int cx, int cy, int r, int t)
{
	draw_rect((u16)(cx - r), (u16)(cy - t / 2), (u16)(2 * r + 1), (u16)t);
	draw_rect((u16)(cx - t / 2), (u16)(cy - r), (u16)t, (u16)(2 * r + 1));
}

/* ------------------------------------------------------------------ */
/* BMP 保存                                                             */
/* ------------------------------------------------------------------ */
static void wr16(u8 *p, unsigned int v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void wr32(u8 *p, u32 v)
{
	p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}

static int save_bmp(void)
{
	u8 hdr[54];
	static u8 line[SCREEN_WIDTH * 3];
	char *path;
	int fd, x, y;
	u32 image_size = (u32)SCREEN_WIDTH * 3u * (u32)canvas_h;
	u32 row_size = (u32)SCREEN_WIDTH * 3u;

	memset(hdr, 0, sizeof(hdr));
	hdr[0] = 'B'; hdr[1] = 'M';
	wr32(hdr + 2, 54u + image_size);
	wr32(hdr + 10, 54u);
	wr32(hdr + 14, 40u);
	wr32(hdr + 18, (u32)SCREEN_WIDTH);
	wr32(hdr + 22, (u32)canvas_h);
	wr16(hdr + 26, 1);
	wr16(hdr + 28, 24);
	wr32(hdr + 34, image_size);
	wr32(hdr + 38, 2835u);   /* 72dpi */
	wr32(hdr + 42, 2835u);

	path = log_filename("_USER\\OEKAKI.BMP");
	sys_delete(path);
	if (sys_create(path, 1) < 0) {
		path = log_filename("OEKAKI.BMP");
		sys_delete(path);
		if (sys_create(path, 1) < 0) return 0;
	}
	fd = sys_open(path, FILE_WR);
	if (fd < 0) return 0;
	if (sys_write(fd, hdr, 54) != 54) { sys_close(fd); return 0; }

	for (y = canvas_h - 1; y >= 0; y--) {
		for (x = 0; x < SCREEN_WIDTH; x++) {
			u16 c = fb[y * SCREEN_WIDTH + x];
			unsigned int r = (c >> 11) & 0x1F;
			unsigned int g = (c >> 5) & 0x3F;
			unsigned int b = c & 0x1F;
			line[x * 3 + 0] = (u8)((b << 3) | (b >> 2)); /* B */
			line[x * 3 + 1] = (u8)((g << 2) | (g >> 4)); /* G */
			line[x * 3 + 2] = (u8)((r << 3) | (r >> 2)); /* R */
		}
		if (sys_write(fd, line, (int)row_size) != (int)row_size) {
			sys_close(fd);
			return 0;
		}
	}
	sys_close(fd);
	return 1;
}

/* ------------------------------------------------------------------ */
/* UI                                                                  */
/* ------------------------------------------------------------------ */
static void draw_hud(void)
{
	char buf[96];
	int y = canvas_h;

	set_pen(create_rgb16(0, 0, 0));
	draw_rect(0, (u16)y, SCREEN_WIDTH, (u16)(SCREEN_HEIGHT - y));

	/* 色見本 */
	set_pen(palette[color_idx]);
	draw_rect(2, (u16)(y + 1), 10, 10);

	set_pen(create_rgb16(255, 255, 255));
	sprintf(buf, "%s  size %d   ENTER:color  UP/DOWN:size", color_name[color_idx], brush);
	render_text(16, (u16)y, buf);

	if (msg_ttl > 0) {
		set_pen(create_rgb16(0, 255, 0));
		render_text(0, (u16)(y + fh), msg);
	} else {
		set_pen(create_rgb16(160, 160, 160));
		render_text(0, (u16)(y + fh), "LEFT:undo  RIGHT:save BMP  C:clear  R:calib  BACK:exit");
	}
}

/* キャリブレーション画面 */
static void draw_cal_ui(int stage, long rx, long ry, int pen, int center_dx, int center_dy, int center_seen)
{
	static const int tx[4] = { CAL_MARGIN, SCREEN_WIDTH - 1 - CAL_MARGIN, CAL_MARGIN, SCREEN_WIDTH - 1 - CAL_MARGIN };
	static const int ty[4] = { CAL_MARGIN, CAL_MARGIN, SCREEN_HEIGHT - 1 - CAL_MARGIN, SCREEN_HEIGHT - 1 - CAL_MARGIN };
	static const char *const name[4] = { "TOP-LEFT", "TOP-RIGHT", "BOTTOM-LEFT", "BOTTOM-RIGHT" };
	char buf[96];

	set_pen(create_rgb16(0, 0, 0));
	draw_rect(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT);

	set_pen(create_rgb16(255, 255, 255));
	render_text(0, 104, "TOUCH CALIBRATION");
	if (stage < 4) {
		sprintf(buf, "Touch the cross: %s  (%d/4)", name[stage], stage + 1);
		render_text(0, 116, buf);
		set_pen(create_rgb16(255, 255, 0));
		cross(tx[stage], ty[stage], 14, 3);
	} else {
		render_text(0, 116, "Touch the CENTER cross to check");
		set_pen(create_rgb16(0, 255, 255));
		cross(SCREEN_WIDTH / 2, SCREEN_HEIGHT / 2, 14, 3);
		if (center_seen) {
			sprintf(buf, "error: dx=%d dy=%d px", center_dx, center_dy);
			render_text(0, 180, buf);
			render_text(0, 192, "Lift your finger to start drawing");
		}
	}

	set_pen(pen ? create_rgb16(0, 255, 0) : create_rgb16(150, 150, 150));
	sprintf(buf, "raw/10 X=%u Y=%u  PRCR=%04X %s", (unsigned int)rx, (unsigned int)ry,
	        (unsigned int)PFC_PRCR, pen ? "TOUCH" : "RELEASE");
	render_text(0, 128, buf);
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */
int main(void)
{
	struct font *fnt = get_font();
	int mode, stage = 0, wait_release = 0, nopen = 0;
	int key_armed = 0, released = 0;
	int pe_enter = 0, pe_up = 0, pe_down = 0, pe_left = 0, pe_right = 0;
	int pe_c = 0, pe_r = 0;
	unsigned int rx = 0, ry = 0;
	int pen, pen_prev = 0;
	long sumx = 0, sumy = 0;
	int cnt = 0, sp_min_x = 0, sp_max_x = 0, sp_min_y = 0, sp_max_y = 0;
	int center_dx = 0, center_dy = 0, center_seen = 0;
	long fx = 0, fy = 0;
	int last_px = 0, last_py = 0, have_last = 0, stroke_active = 0;
	int down_wait = 0;
	int undo_valid = 0;

	fh = fnt->height;
	canvas_h = SCREEN_HEIGHT - 2 * fh;
	if (canvas_h < 200) canvas_h = SCREEN_HEIGHT - 24;
	fb = (u16 *)lcdc_get_vram_address();

	palette[0] = create_rgb16(255, 255, 255);
	palette[1] = create_rgb16(0, 0, 0);
	palette[2] = create_rgb16(255, 0, 0);
	palette[3] = create_rgb16(0, 200, 0);
	palette[4] = create_rgb16(0, 100, 255);
	palette[5] = create_rgb16(255, 230, 0);
	palette[6] = create_rgb16(0, 230, 230);
	palette[7] = create_rgb16(255, 0, 255);
	color_idx = 0;
	msg_ttl = 0;

	read_touch(&rx, &ry);

	if (cal_load()) {
		mode = MODE_DRAW;
		set_pen(create_rgb16(0, 0, 0));
		draw_rect(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT);
		lcdc_copy_vram();
		set_msg("CAL loaded. R=recalibrate, touch to draw.");
	} else {
		mode = MODE_CAL;
	}

	for (;;) {
		read_touch(&rx, &ry);

		/* 0x1114=離れている / 0x1914=タッチ中。bit11 だけを見る */
		pen = prcr_pen();

		/* ---------------- キャリブレーション ---------------- */
		if (mode == MODE_CAL) {
			if (stage < 4) {
				if (wait_release) {
					if (!pen) {
						if (++nopen >= 5) { wait_release = 0; nopen = 0; }
					} else nopen = 0;
				} else if (pen) {
					if (cnt == 0) {
						sp_min_x = sp_max_x = (int)rx;
						sp_min_y = sp_max_y = (int)ry;
					}
					if ((int)rx < sp_min_x) sp_min_x = (int)rx;
					if ((int)rx > sp_max_x) sp_max_x = (int)rx;
					if ((int)ry < sp_min_y) sp_min_y = (int)ry;
					if ((int)ry > sp_max_y) sp_max_y = (int)ry;

					if (sp_max_x - sp_min_x > CAL_STABLE || sp_max_y - sp_min_y > CAL_STABLE) {
						/* 指が動きすぎた: その隅は取り直し */
						sumx = sumy = 0; cnt = 0;
						sp_min_x = sp_max_x = (int)rx;
						sp_min_y = sp_max_y = (int)ry;
					} else {
						sumx += (long)rx; sumy += (long)ry; cnt++;
						if (cnt >= 6) {
							raw_x[stage] = sdiv(sumx, cnt);
							raw_y[stage] = sdiv(sumy, cnt);
							sumx = sumy = 0; cnt = 0;
							stage++;
							wait_release = 1;
							nopen = 0;
							if (stage == 4) {
								if (!calibrate_from_corners()) {
									set_msg("CAL FAILED - try again");
									stage = 0;
								} else {
									cal_save();
									center_seen = 0;
								}
							}
						}
					}
				} else {
					sumx = sumy = 0; cnt = 0;
				}
			} else {
				/* 中央で誤差確認。指を離したら描画開始 */
				if (pen) {
					int px, py;
					map_raw((long)rx, (long)ry, &px, &py);
					center_dx = px - SCREEN_WIDTH / 2;
					center_dy = py - SCREEN_HEIGHT / 2;
					center_seen = 1;
				} else if (center_seen) {
					mode = MODE_DRAW;
					pen_prev = 0;
					have_last = 0;
					undo_valid = 0;
					set_pen(create_rgb16(0, 0, 0));
					draw_rect(0, 0, SCREEN_WIDTH, (u16)canvas_h);
					set_msg("CALIBRATED! Touch to draw.");
				}
			}

			draw_cal_ui(stage, (long)rx, (long)ry, pen, center_dx, center_dy, center_seen);

		/* ---------------- お絵かき ---------------- */
		} else {
			if (pen && !pen_prev) {
				/* 1フレーム待ってから開始 (OS が A70 を更新するのを待つ) */
				down_wait = 1;
			} else if (pen && pen_prev && down_wait) {
				/* ストローク開始: アンドゥ用に1面コピー */
				down_wait = 0;
				memcpy((void *)UNDO_BASE, fb, FB_BYTES);
				undo_valid = 1;
				fx = (long)rx;
				fy = (long)ry;
				{
					int px, py;
					map_raw(fx, fy, &px, &py);
					last_px = px; last_py = py;
					have_last = 1;
					stroke_active = (py < canvas_h);
					if (stroke_active) stamp(px, py);
				}
			} else if (pen && pen_prev && have_last) {
				int px, py;
				fx = (fx + (long)rx) / 2;
				fy = (fy + (long)ry) / 2;
				map_raw(fx, fy, &px, &py);
				if (stroke_active && (px != last_px || py != last_py)) {
					stroke_line(last_px, last_py, px, py);
				}
				last_px = px; last_py = py;
			} else if (!pen && pen_prev) {
				down_wait = 0;
				have_last = 0;
				stroke_active = 0;
			}
			pen_prev = pen;

			draw_hud();
		}

		/* ---------------- キー ---------------- */
		keypad_read();
		if (edge(get_key_state(KEY_ENTER), &pe_enter)) {
			color_idx = (color_idx + 1) % 8;
			set_msg(color_name[color_idx]);
		}
		if (edge(get_key_state(KEY_UP), &pe_up)) {
			if (brush < 16) brush++;
			sprintf(msg, "size %d", brush); msg_ttl = 120;
		}
		if (edge(get_key_state(KEY_DOWN), &pe_down)) {
			if (brush > 1) brush--;
			sprintf(msg, "size %d", brush); msg_ttl = 120;
		}
		if (edge(get_key_state(KEY_LEFT), &pe_left) && mode == MODE_DRAW) {
			if (undo_valid) {
				memcpy(fb, (void *)UNDO_BASE, FB_BYTES);
				set_msg("UNDO");
			} else {
				set_msg("nothing to undo");
			}
		}
		if (edge(get_key_state(KEY_RIGHT), &pe_right) && mode == MODE_DRAW) {
			set_pen(create_rgb16(0, 255, 0));
			render_text(0, (u16)(canvas_h + fh), "SAVING...");
			lcdc_copy_vram();
			set_msg(save_bmp() ? "SAVED: _USER\\OEKAKI.BMP" : "SAVE FAILED");
		}
		if (edge(get_key_state(KEY_CHAR_C), &pe_c) && mode == MODE_DRAW) {
			memcpy((void *)UNDO_BASE, fb, FB_BYTES);
			undo_valid = 1;
			set_pen(create_rgb16(0, 0, 0));
			draw_rect(0, 0, SCREEN_WIDTH, (u16)canvas_h);
			set_msg("CLEARED");
		}
		if (edge(get_key_state(KEY_CHAR_R), &pe_r)) {
			mode = MODE_CAL;
			stage = 0; wait_release = 0; nopen = 0;
			sumx = sumy = 0; cnt = 0;
			center_seen = 0;
			cal_valid = 0;
			pen_prev = 0; have_last = 0;
			set_msg("RECALIBRATE");
		}

		/* BACK/POWER は一度離してから押された時だけ終了 */
		if (!get_key_state(KEY_POWER) && !get_key_state(KEY_BACK)) {
			if (++released >= 8) key_armed = 1;
		} else {
			released = 0;
			if (key_armed) break;
		}

		if (msg_ttl > 0) msg_ttl--;
		lcdc_copy_vram();
	}

	return -2;
}
