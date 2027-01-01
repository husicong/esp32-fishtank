/*
 * ESP32-S3 + ST7789 霓虹赛博鱼缸（黑底 · 时钟 · 霓虹线条生物 · 荧光绿水草）
 *
 * 接线：VCC->3V3  GND->GND  SCL->GPIO12  SDA->GPIO11
 *       RES->GPIO21  DC->GPIO14  CS->GPIO10  BLK->3V3
 *
 * 画风：纯黑深水 + 顶部白色数字时钟 + 霓虹描边的神仙鱼 / 海龟 / 小鱼群 +
 *       底部荧光绿水草 + 气泡 + 微尘。所有生物都是矢量描边，逐帧重画。
 *
 * 渲染结构：
 *   - 320x240 RGB565 帧缓冲 fb（内部 RAM，静态分配）
 *   - 背景 bg（PSRAM）上电预渲染一次：深色渐变 + 底部水色 + 微尘
 *   - 时钟精灵 clkBuf（128x62）：每分钟重绘一次，每帧只做一次 memcpy
 *   - 有什么异常靠 panelSelfHeal 兜底（每秒补唤醒、每 15 秒硬复位）
 */
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <Adafruit_NeoPixel.h>
#include <math.h>
#include <esp_heap_caps.h>

#define PIN_SCK   12
#define PIN_MOSI  11
#define PIN_MISO  13
#define PIN_CS    10
#define PIN_DC    14
#define PIN_RST   21
#define PIN_RGB   48      /* 板载 WS2812（保持熄灭） */

Adafruit_NeoPixel rgb(1, PIN_RGB, NEO_GRB + NEO_KHZ800);
Adafruit_ST7789 tft(&SPI, PIN_CS, PIN_DC, PIN_RST);

#define SCR_W 320
#define SCR_H 240

#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

/* 需要靠前声明的自定义类型（Arduino 自动插原型） */
struct Segs;
struct SmallFish;
struct Bub;
struct Weed;
struct Dash;
struct Speck;

static uint16_t fb[SCR_W * SCR_H];   /* 帧缓冲（内部 RAM） */
static uint16_t *bg = nullptr;       /* 预渲染背景（PSRAM） */

/* ---------- 颜色 ---------- */
static const uint16_t C_BG     = RGB565(4, 6, 11);
static const uint16_t C_WHITE  = RGB565(240, 244, 255);
static const uint16_t C_GLOWW  = RGB565(110, 130, 190);
static const uint16_t C_CYAN   = RGB565(70, 224, 255);
static const uint16_t C_ORANGE = RGB565(255, 176, 74);
static const uint16_t C_RED    = RGB565(255, 92, 62);
static const uint16_t C_YEL    = RGB565(255, 214, 84);
static const uint16_t C_PINK   = RGB565(255, 96, 170);
static const uint16_t C_VIOL   = RGB565(176, 124, 255);
static const uint16_t C_GRN    = RGB565(84, 232, 118);
static const uint16_t C_GRN2   = RGB565(150, 255, 172);
static const uint16_t C_GRN3   = RGB565(44, 190, 96);
static const uint16_t C_TEAL   = RGB565(64, 190, 210);
static const uint16_t C_BUB    = RGB565(150, 226, 255);

/* ================= 基础工具 ================= */

static inline float clampf(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }
static inline float rnd01() { return (float)(esp_random() & 0xFFFFFF) / 16777216.0f; }
static inline float randf(float a, float b) { return a + (b - a) * rnd01(); }

static inline uint16_t rgb565(int r, int g, int b) {
  if (r < 0) r = 0; else if (r > 255) r = 255;
  if (g < 0) g = 0; else if (g > 255) g = 255;
  if (b < 0) b = 0; else if (b > 255) b = 255;
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static inline uint16_t blend565(uint16_t dst, uint16_t src, uint8_t a) {
  if (a == 0) return dst;
  if (a >= 255) return src;
  uint32_t d = dst, s = src, ia = 256 - a;
  uint32_t r = (((d >> 11) & 0x1F) * ia + ((s >> 11) & 0x1F) * a) >> 8;
  uint32_t g = (((d >> 5) & 0x3F) * ia + ((s >> 5) & 0x3F) * a) >> 8;
  uint32_t b = (((d & 0x1F) * ia + (s & 0x1F) * a)) >> 8;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

static inline void blendAt(uint16_t *buf, int bw, int bh, int x, int y, uint16_t c, uint8_t a) {
  if (a == 0) return;
  if ((unsigned)x >= (unsigned)bw || (unsigned)y >= (unsigned)bh) return;
  uint16_t &d = buf[y * bw + x];
  d = blend565(d, c, a);
}

/* 柔边圆点：半径 r，二次衰减做软边（不用 sqrt，省一半以上时间） */
static void plotSoft(uint16_t *buf, int bw, int bh, float x, float y, float r, uint16_t c, uint8_t a) {
  int x0 = (int)floorf(x - r - 0.5f), x1 = (int)ceilf(x + r + 0.5f);
  int y0 = (int)floorf(y - r - 0.5f), y1 = (int)ceilf(y + r + 0.5f);
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 >= bw) x1 = bw - 1;
  if (y1 >= bh) y1 = bh - 1;
  float rr = r + 0.5f;
  float rr2 = rr * rr;
  float inv = 1.7f / rr2;
  for (int yy = y0; yy <= y1; yy++) {
    float dy = (float)yy + 0.5f - y;
    float dy2 = dy * dy;
    for (int xx = x0; xx <= x1; xx++) {
      float dx = (float)xx + 0.5f - x;
      float d2 = dx * dx + dy2;
      if (d2 >= rr2) continue;
      float cov = (rr2 - d2) * inv;
      if (cov > 1.0f) cov = 1.0f;
      blendAt(buf, bw, bh, xx, yy, c, (uint8_t)((float)a * cov));
    }
  }
}

/* 细线：沿主轴步进，双线性权重摊到 4 个相邻像素（无 sqrt，比撒圆点快 5 倍） */
static void strokeThin(uint16_t *buf, int bw, int bh, float x0, float y0, float x1, float y1,
                       uint16_t c, uint8_t a) {
  float dx = x1 - x0, dy = y1 - y0;
  float adx = fabsf(dx), ady = fabsf(dy);
  int steps = (int)(adx > ady ? adx : ady) + 1;
  if (steps > 400) steps = 400;
  float ux = dx / (float)steps, uy = dy / (float)steps;
  for (int i = 0; i <= steps; i++) {
    float x = x0 + ux * i, y = y0 + uy * i;
    int ix = (int)floorf(x), iy = (int)floorf(y);
    float fx = x - (float)ix, fy = y - (float)iy;
    float w00 = (1 - fx) * (1 - fy), w10 = fx * (1 - fy);
    float w01 = (1 - fx) * fy, w11 = fx * fy;
    if (w00 > 0.004f) blendAt(buf, bw, bh, ix,     iy,     c, (uint8_t)(a * w00));
    if (w10 > 0.004f) blendAt(buf, bw, bh, ix + 1, iy,     c, (uint8_t)(a * w10));
    if (w01 > 0.004f) blendAt(buf, bw, bh, ix,     iy + 1, c, (uint8_t)(a * w01));
    if (w11 > 0.004f) blendAt(buf, bw, bh, ix + 1, iy + 1, c, (uint8_t)(a * w11));
  }
}

/* 圆头线段：细线走快速通道，粗线（光晕/鳍）按半径稀疏撒圆点 */
static void strokeSeg(uint16_t *buf, int bw, int bh, float x0, float y0, float x1, float y1,
                      float r, uint16_t c, uint8_t a) {
  if (r <= 1.7f) {
    strokeThin(buf, bw, bh, x0, y0, x1, y1, c, a);
    return;
  }
  float dx = x1 - x0, dy = y1 - y0;
  float len = sqrtf(dx * dx + dy * dy);
  float step = r * 0.65f;
  if (step < 1.0f) step = 1.0f;
  int n = (int)(len / step) + 1;
  for (int i = 0; i <= n; i++) {
    float u = (float)i / (float)n;
    plotSoft(buf, bw, bh, x0 + dx * u, y0 + dy * u, r, c, a);
  }
}

/* 柔边椭圆（可旋转）：小鱼身体、海龟头 */
static void fillEllipseRot(uint16_t *buf, int bw, int bh, float cx, float cy,
                           float rx, float ry, float rot, uint16_t c, uint8_t a) {
  float cr = cosf(rot), sr = sinf(rot);
  float rad = (rx > ry ? rx : ry) + 1.0f;
  int x0 = (int)floorf(cx - rad), x1 = (int)ceilf(cx + rad);
  int y0 = (int)floorf(cy - rad), y1 = (int)ceilf(cy + rad);
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 >= bw) x1 = bw - 1;
  if (y1 >= bh) y1 = bh - 1;
  float irx = 1.0f / (rx * rx), iry = 1.0f / (ry * ry);
  float edgeK = (rx < ry ? rx : ry);
  for (int yy = y0; yy <= y1; yy++) {
    float dy = (float)yy + 0.5f - cy;
    for (int xx = x0; xx <= x1; xx++) {
      float dx = (float)xx + 0.5f - cx;
      float u = dx * cr + dy * sr;
      float v = -dx * sr + dy * cr;
      float q = u * u * irx + v * v * iry;
      if (q >= 1.0f) continue;
      float cov = (1.0f - sqrtf(q)) * edgeK;
      if (cov > 1.0f) cov = 1.0f;
      blendAt(buf, bw, bh, xx, yy, c, (uint8_t)((float)a * cov));
    }
  }
}

/* 局部坐标 → 世界坐标（旋转 + 平移） */
static inline void toWorld(float cx, float cy, float cr, float sr,
                           float lx, float ly, float &wx, float &wy) {
  wx = cx + lx * cr - ly * sr;
  wy = cy + lx * sr + ly * cr;
}

/* ================= 折线段集合 ================= */

#define SEG_MAX 72
struct Segs {
  float x0[SEG_MAX], y0[SEG_MAX], x1[SEG_MAX], y1[SEG_MAX];
  int n;
};

static inline void segsReset(Segs &s) { s.n = 0; }
static inline void segsAdd(Segs &s, float x0, float y0, float x1, float y1) {
  if (s.n < SEG_MAX) {
    s.x0[s.n] = x0; s.y0[s.n] = y0; s.x1[s.n] = x1; s.y1[s.n] = y1;
    s.n++;
  }
}

static const float DEG = 0.0174532925f;

/* 屏幕坐标椭圆弧（角度制，0°=右，90°=下） */
static void segsArc(Segs &s, float cx, float cy, float rx, float ry, float a0, float a1, int steps) {
  float px = cx + rx * cosf(a0 * DEG), py = cy + ry * sinf(a0 * DEG);
  for (int i = 1; i <= steps; i++) {
    float aa = (a0 + (a1 - a0) * (float)i / (float)steps) * DEG;
    float nx = cx + rx * cosf(aa), ny = cy + ry * sinf(aa);
    segsAdd(s, px, py, nx, ny);
    px = nx; py = ny;
  }
}

/* ================= 时钟（矢量笔画数字） ================= */

#define CLK_W 128
#define CLK_H 62
static uint16_t clkBuf[CLK_W * CLK_H];
static int lastClockMin = -1;
static const int clockStartMin = 13 * 60 + 19;   /* 开机显示 13:19，之后按分钟走 */

/* 数字定义在 100x100 的方框里，x 向右、y 向下 */
static void buildDigit(int d, Segs &s) {
  switch (d) {
    case 0:
      segsArc(s, 50, 50, 30, 46, 0, 360, 34);
      break;
    case 1:
      segsAdd(s, 34, 24, 52, 4);
      segsAdd(s, 52, 4, 52, 96);
      segsAdd(s, 28, 96, 76, 96);
      break;
    case 2:
      segsArc(s, 50, 31, 32, 25, 172, 375, 18);
      segsAdd(s, 81, 37, 18, 96);
      segsAdd(s, 18, 96, 84, 96);
      break;
    case 3:
      segsArc(s, 50, 27, 30, 22, 195, 450, 18);
      segsArc(s, 50, 73, 32, 25, 270, 520, 20);
      break;
    case 4:
      segsAdd(s, 66, 4, 14, 66);
      segsAdd(s, 14, 66, 88, 66);
      segsAdd(s, 66, 4, 66, 98);
      break;
    case 5:
      segsAdd(s, 82, 6, 28, 6);
      segsAdd(s, 28, 6, 24, 44);
      segsArc(s, 50, 70, 32, 27, 216, 500, 22);
      break;
    case 6:
      segsArc(s, 50, 50, 30, 44, -50, -250, 24);   /* 上钩：右上→顶→左→底 */
      segsArc(s, 50, 72, 26, 24, 0, 360, 24);      /* 下碗 */
      break;
    case 7:
      segsAdd(s, 16, 6, 86, 6);
      segsAdd(s, 86, 6, 62, 46);
      segsAdd(s, 62, 46, 44, 98);
      break;
    case 8:
      segsArc(s, 50, 26, 26, 22, 0, 360, 26);
      segsArc(s, 50, 73, 31, 25, 0, 360, 26);
      break;
    case 9:
      segsArc(s, 50, 50, 30, 44, 310, 490, 24);    /* 竖钩：右上→右→底→左下 */
      segsArc(s, 50, 28, 26, 24, 0, 360, 24);      /* 上碗 */
      break;
  }
}

static void buildClock(int hh, int mm) {
  for (int i = 0; i < CLK_W * CLK_H; i++) clkBuf[i] = C_BG;
  int dg[4] = { hh / 10, hh % 10, mm / 10, mm % 10 };
  const float xo[4] = { 7.0f, 33.0f, 72.0f, 98.0f };
  const float top = 9.0f, sx = 0.21f, sy = 0.44f;
  Segs s;
  for (int i = 0; i < 4; i++) {
    segsReset(s);
    buildDigit(dg[i], s);
    /* 第一遍：宽而淡的辉光 */
    for (int k = 0; k < s.n; k++) {
      float ax = xo[i] + s.x0[k] * sx, ay = top + s.y0[k] * sy;
      float bx = xo[i] + s.x1[k] * sx, by = top + s.y1[k] * sy;
      strokeSeg(clkBuf, CLK_W, CLK_H, ax, ay, bx, by, 2.6f, C_GLOWW, 42);
    }
    /* 第二遍：细而亮的笔画 */
    for (int k = 0; k < s.n; k++) {
      float ax = xo[i] + s.x0[k] * sx, ay = top + s.y0[k] * sy;
      float bx = xo[i] + s.x1[k] * sx, by = top + s.y1[k] * sy;
      strokeSeg(clkBuf, CLK_W, CLK_H, ax, ay, bx, by, 1.5f, C_WHITE, 255);
    }
  }
  /* 冒号两点 */
  float dotx = 63.0f, doty1 = top + 30.0f * sy, doty2 = top + 70.0f * sy;
  plotSoft(clkBuf, CLK_W, CLK_H, dotx, doty1, 4.2f, C_GLOWW, 42);
  plotSoft(clkBuf, CLK_W, CLK_H, dotx, doty2, 4.2f, C_GLOWW, 42);
  plotSoft(clkBuf, CLK_W, CLK_H, dotx, doty1, 2.6f, C_WHITE, 255);
  plotSoft(clkBuf, CLK_W, CLK_H, dotx, doty2, 2.6f, C_WHITE, 255);
}

static void blitClock(uint16_t *dst, int dstW) {
  int x0 = (SCR_W - CLK_W) / 2, y0 = 12;
  for (int y = 0; y < CLK_H; y++) {
    memcpy(dst + (y0 + y) * dstW + x0, clkBuf + y * CLK_W, CLK_W * 2);
  }
}

/* ================= 背景（预渲染一次） ================= */

static void buildBg() {
  for (int y = 0; y < SCR_H; y++) {
    for (int x = 0; x < SCR_W; x++) {
      int r = 4, g = 6, b = 11;
      if (y > 96) {
        float u = (float)(y - 96) / (float)(SCR_H - 96);
        r += (int)(2.0f * u);
        g += (int)(7.0f * u);
        b += (int)(15.0f * u * u);
      }
      bg[y * SCR_W + x] = rgb565(r, g, b);
    }
  }
  /* 底部水色带 */
  for (int y = 222; y < SCR_H; y++) {
    float u = (float)(y - 222) / (float)(SCR_H - 222);
    for (int x = 0; x < SCR_W; x++) {
      uint16_t d = bg[y * SCR_W + x];
      int r = (int)(((d >> 11) & 0x1F) << 3);
      int g = (int)(((d >> 5) & 0x3F) << 2);
      int b = (int)((d & 0x1F) << 3);
      r -= (int)(2.0f * u);
      g += (int)(6.0f * u);
      b += (int)(16.0f * u);
      bg[y * SCR_W + x] = rgb565(r, g, b);
    }
  }
  /* 稀疏微尘 */
  for (int i = 0; i < 110; i++) {
    int x = (int)(esp_random() % SCR_W);
    int y = (int)(esp_random() % SCR_H);
    uint8_t a = (uint8_t)(10 + (esp_random() % 22));
    blendAt(bg, SCR_W, SCR_H, x, y, rgb565(150, 190, 220), a);
  }
}

/* ================= 小鱼群（实心霓虹小鱼） ================= */

#define NFISH 10
struct SmallFish {
  float x, y, vx, vy, ph, tailW, len, hei;
  uint16_t col;
};
static SmallFish fishes[NFISH];

static void initFish() {
  const uint16_t cols[NFISH] = {
    C_RED, C_YEL, C_CYAN, C_PINK, C_ORANGE, C_VIOL, C_GRN2, C_CYAN, C_RED, C_YEL
  };
  for (int i = 0; i < NFISH; i++) {
    SmallFish &f = fishes[i];
    f.x = randf(24, 296);
    f.y = randf(86, 168);
    float sp = randf(7, 18);
    f.vx = (rnd01() < 0.5f) ? -sp : sp;
    f.vy = randf(-2.5f, 2.5f);
    f.ph = randf(0, 6.28f);
    f.tailW = randf(11, 17);
    f.len = randf(9, 15);
    f.hei = f.len * randf(0.21f, 0.28f);
    f.col = cols[i];
  }
}

static void updateFish(float t, float dt) {
  for (int i = 0; i < NFISH; i++) {
    SmallFish &f = fishes[i];
    f.vy += sinf(t * 0.9f + f.ph) * 6.0f * dt;
    f.vy = clampf(f.vy, -6.0f, 6.0f);
    f.x += f.vx * dt;
    f.y += f.vy * dt;
    if (f.x < 12) { f.x = 12; f.vx = fabsf(f.vx); }
    if (f.x > SCR_W - 12) { f.x = SCR_W - 12; f.vx = -fabsf(f.vx); }
    if (f.y < 82) { f.y = 82; f.vy = fabsf(f.vy); }
    if (f.y > 176) { f.y = 176; f.vy = -fabsf(f.vy); }
  }
}

static void drawFish(float t) {
  for (int i = 0; i < NFISH; i++) {
    const SmallFish &f = fishes[i];
    float ang = atan2f(f.vy * 0.7f, f.vx);
    float cr = cosf(ang), sr = sinf(ang);
    float wig = sinf(t * f.tailW + f.ph) * 0.55f;
    /* 光晕 */
    fillEllipseRot(fb, SCR_W, SCR_H, f.x, f.y, f.len * 0.5f + 2.6f, f.hei + 2.2f, ang, f.col, 32);
    /* 身体 */
    fillEllipseRot(fb, SCR_W, SCR_H, f.x, f.y, f.len * 0.5f, f.hei, ang, f.col, 245);
    /* 尾巴（两片） */
    float wx, wy, w1x, w1y, w2x, w2y;
    toWorld(f.x, f.y, cr, sr, -f.len * 0.44f, 0, wx, wy);
    toWorld(f.x, f.y, cr, sr, -f.len * 0.44f - f.len * 0.34f, -f.hei * (0.95f + wig * 0.5f), w1x, w1y);
    toWorld(f.x, f.y, cr, sr, -f.len * 0.44f - f.len * 0.34f,  f.hei * (0.95f - wig * 0.5f), w2x, w2y);
    strokeSeg(fb, SCR_W, SCR_H, wx, wy, w1x, w1y, 1.0f, f.col, 215);
    strokeSeg(fb, SCR_W, SCR_H, wx, wy, w2x, w2y, 1.0f, f.col, 215);
    /* 眼睛（深色小点） */
    float ex, ey;
    toWorld(f.x, f.y, cr, sr, f.len * 0.26f, -f.hei * 0.18f, ex, ey);
    plotSoft(fb, SCR_W, SCR_H, ex, ey, 0.85f, rgb565(10, 12, 18), 210);
  }
}

/* ================= 霓虹神仙鱼（青色线条 + 飘鳍） ================= */

static void drawAngel(float t) {
  float cx = 212.0f + 38.0f * sinf(t * 0.21f);
  float cy = 112.0f + 9.0f * sinf(t * 0.57f + 1.0f);
  float dir = (cosf(t * 0.21f) >= 0) ? 1.0f : -1.0f;
  const float L = 38.0f, H = 16.0f;
  float tilt = 0.05f * dir * cosf(t * 0.57f + 1.0f);
  float cr = cosf(tilt), sr = sinf(tilt);
  Segs s; segsReset(s);
  float wx, wy;

  /* 身体上下轮廓：从嘴尖 (0,0) 到尾柄 (-L,0) 的叶形 */
  for (int side = -1; side <= 1; side += 2) {
    float px = 0, py = 0;
    for (int i = 0; i <= 10; i++) {
      float u = (float)i / 10.0f;
      float lx = -L * u;
      float ly = side * H * 0.50f * sinf(3.14159265f * powf(u, 0.78f));
      toWorld(cx, cy, cr, sr, dir * lx, ly, wx, wy);
      if (i > 0) segsAdd(s, px, py, wx, wy);
      px = wx; py = wy;
    }
  }

  /* 背鳍：长飘，随波摆动 */
  {
    float fl = sinf(t * 2.1f) * 3.0f;
    float P[] = {
      -L * 0.16f, -H * 0.40f,
      -L * 0.30f, -H * 1.25f + fl,
      -L * 0.52f, -H * 2.05f + fl * 1.4f,
      -L * 0.80f, -H * 2.20f + fl * 1.8f,
      -L * 1.02f, -H * 1.30f + fl * 2.2f,
      -L * 0.86f, -H * 0.34f
    };
    for (int i = 0; i < 5; i++) {
      toWorld(cx, cy, cr, sr, dir * P[2 * i], P[2 * i + 1], wx, wy);
      float nxx, nyy;
      toWorld(cx, cy, cr, sr, dir * P[2 * i + 2], P[2 * i + 3], nxx, nyy);
      segsAdd(s, wx, wy, nxx, nyy);
    }
  }
  /* 腹鳍 */
  {
    float fl = sinf(t * 2.1f + 1.2f) * 2.4f;
    float P[] = {
      -L * 0.18f, H * 0.38f,
      -L * 0.30f, H * 1.05f - fl,
      -L * 0.52f, H * 1.75f - fl * 1.3f,
      -L * 0.80f, H * 1.95f - fl * 1.7f,
      -L * 0.98f, H * 1.10f - fl * 2.0f,
      -L * 0.84f, H * 0.30f
    };
    for (int i = 0; i < 5; i++) {
      toWorld(cx, cy, cr, sr, dir * P[2 * i], P[2 * i + 1], wx, wy);
      float nxx, nyy;
      toWorld(cx, cy, cr, sr, dir * P[2 * i + 2], P[2 * i + 3], nxx, nyy);
      segsAdd(s, wx, wy, nxx, nyy);
    }
  }
  /* 尾鳍：燕尾状两叉 */
  {
    float ft = sinf(t * 2.3f + 0.4f) * 4.2f;
    float P[] = {
      -L * 1.00f, -H * 0.08f,
      -L * 1.36f, -H * 1.05f + ft,
      -L * 1.72f, -H * 1.35f + ft * 1.6f,
      -L * 1.50f, -H * 0.30f + ft * 0.8f,
      -L * 1.30f,  0.00f,
      -L * 1.50f,  H * 0.30f - ft * 0.8f,
      -L * 1.72f,  H * 1.35f - ft * 1.6f,
      -L * 1.36f,  H * 1.05f - ft,
      -L * 1.00f,  H * 0.08f
    };
    for (int i = 0; i < 8; i++) {
      toWorld(cx, cy, cr, sr, dir * P[2 * i], P[2 * i + 1], wx, wy);
      float nxx, nyy;
      toWorld(cx, cy, cr, sr, dir * P[2 * i + 2], P[2 * i + 3], nxx, nyy);
      segsAdd(s, wx, wy, nxx, nyy);
    }
  }
  /* 鳃线 + 小胸鳍 */
  {
    float P[] = { -L * 0.20f, -H * 0.34f, -L * 0.27f, 0.0f, -L * 0.20f, H * 0.34f };
    for (int i = 0; i < 2; i++) {
      toWorld(cx, cy, cr, sr, dir * P[2 * i], P[2 * i + 1], wx, wy);
      float nxx, nyy;
      toWorld(cx, cy, cr, sr, dir * P[2 * i + 2], P[2 * i + 3], nxx, nyy);
      segsAdd(s, wx, wy, nxx, nyy);
    }
    float fp = sinf(t * 3.0f) * 1.4f;
    float Q[] = { -L * 0.30f, H * 0.10f, -L * 0.46f, H * 0.42f + fp, -L * 0.35f, H * 0.16f };
    for (int i = 0; i < 2; i++) {
      toWorld(cx, cy, cr, sr, dir * Q[2 * i], Q[2 * i + 1], wx, wy);
      float nxx, nyy;
      toWorld(cx, cy, cr, sr, dir * Q[2 * i + 2], Q[2 * i + 3], nxx, nyy);
      segsAdd(s, wx, wy, nxx, nyy);
    }
    /* 帆状背鳍内的几道鳍条 */
    float R[] = { -L * 0.30f, -H * 0.55f, -L * 0.34f, -H * 1.20f };
    for (int k = 0; k < 3; k++) {
      float off = -L * 0.14f * (float)k;
      toWorld(cx, cy, cr, sr, dir * (R[0] + off), R[1], wx, wy);
      float nxx, nyy;
      toWorld(cx, cy, cr, sr, dir * (R[2] + off), R[3], nxx, nyy);
      segsAdd(s, wx, wy, nxx, nyy);
    }
  }

  /* 先辉光，后核心 */
  for (int i = 0; i < s.n; i++) {
    strokeSeg(fb, SCR_W, SCR_H, s.x0[i], s.y0[i], s.x1[i], s.y1[i], 2.2f, C_CYAN, 44);
  }
  for (int i = 0; i < s.n; i++) {
    strokeSeg(fb, SCR_W, SCR_H, s.x0[i], s.y0[i], s.x1[i], s.y1[i], 1.25f, C_CYAN, 240);
  }
}

/* ================= 霓虹海龟（橙色描边） ================= */

static void drawTurtle(float t) {
  float cx = 146.0f + 42.0f * sinf(t * 0.17f + 0.6f);
  float cy = 178.0f + 5.0f * sinf(t * 0.47f);
  float dir = (cosf(t * 0.17f + 0.6f) >= 0) ? 1.0f : -1.0f;
  const float RX = 17.0f, RY = 11.0f;
  float tilt = 0.05f * dir * sinf(t * 0.47f);
  float cr = cosf(tilt), sr = sinf(tilt);
  float wx, wy;

  Segs shell, pad;
  segsReset(shell); segsReset(pad);

  /* 龟壳轮廓 */
  {
    float px = 0, py = 0;
    for (int i = 0; i <= 28; i++) {
      float a = (float)i / 28.0f * 6.2831853f;
      toWorld(cx, cy, cr, sr, dir * RX * cosf(a), RY * sinf(a), wx, wy);
      if (i > 0) segsAdd(shell, px, py, wx, wy);
      px = wx; py = wy;
    }
  }
  /* 壳上三条纵向弧纹 */
  for (int k = -1; k <= 1; k++) {
    float off = RX * 0.50f * (float)k;
    float bulge = 3.0f;
    float prevx = 0, prevy = 0;
    for (int j = 0; j <= 6; j++) {
      float u = (float)j / 6.0f;
      float ly = -RY * 0.90f + 2.0f * RY * 0.90f * u;
      float lx = off + bulge * sinf(3.14159265f * u) * (k == 0 ? 1.0f : 0.6f);
      toWorld(cx, cy, cr, sr, dir * lx, ly, wx, wy);
      if (j > 0) segsAdd(shell, prevx, prevy, wx, wy);
      prevx = wx; prevy = wy;
    }
  }
  /* 脖子 + 头 */
  float hx, hy;
  toWorld(cx, cy, cr, sr, dir * (RX + 4.0f), -0.5f, hx, hy);
  {
    float nx, ny;
    toWorld(cx, cy, cr, sr, dir * RX * 0.92f, -1.0f, nx, ny);
    segsAdd(shell, nx, ny, hx, hy);
  }
  fillEllipseRot(fb, SCR_W, SCR_H, hx, hy, 4.6f, 3.6f, tilt, C_ORANGE, 40);
  fillEllipseRot(fb, SCR_W, SCR_H, hx, hy, 3.6f, 2.8f, tilt, C_ORANGE, 245);
  /* 眼睛 */
  {
    float ex, ey;
    toWorld(hx, hy, cr, sr, dir * 1.8f, -0.7f, ex, ey);
    plotSoft(fb, SCR_W, SCR_H, ex, ey, 0.8f, rgb565(10, 12, 18), 215);
  }
  /* 四只鳍（圆头短桨，摆动） */
  {
    float flap = sinf(t * 3.4f) * 2.4f;
    struct Fl { float bx, by, mx, my, tx, ty; };
    Fl fl[4] = {
      {  RX * 0.45f,  RY * 0.78f,  RX * 0.34f,  RY + 2.5f,  RX * 0.10f,  RY + 5.2f + flap },
      {  RX * 0.45f, -RY * 0.78f,  RX * 0.34f, -RY - 2.5f,  RX * 0.10f, -RY - 5.2f - flap },
      { -RX * 0.58f,  RY * 0.76f, -RX * 0.82f,  RY + 1.8f, -RX * 1.08f,  RY + 3.4f + flap * 0.6f },
      { -RX * 0.58f, -RY * 0.76f, -RX * 0.82f, -RY - 1.8f, -RX * 1.08f, -RY - 3.4f - flap * 0.6f },
    };
    for (int i = 0; i < 4; i++) {
      float x0, y0, x1, y1, x2, y2;
      toWorld(cx, cy, cr, sr, dir * fl[i].bx, fl[i].by, x0, y0);
      toWorld(cx, cy, cr, sr, dir * fl[i].mx, fl[i].my, x1, y1);
      toWorld(cx, cy, cr, sr, dir * fl[i].tx, fl[i].ty, x2, y2);
      segsAdd(pad, x0, y0, x1, y1);
      segsAdd(pad, x1, y1, x2, y2);
    }
  }
  /* 壳内淡淡填色 */
  fillEllipseRot(fb, SCR_W, SCR_H, cx, cy, RX - 1.0f, RY - 1.0f, tilt, C_ORANGE, 22);

  /* 辉光 */
  for (int i = 0; i < shell.n; i++) {
    strokeSeg(fb, SCR_W, SCR_H, shell.x0[i], shell.y0[i], shell.x1[i], shell.y1[i], 2.2f, C_ORANGE, 44);
  }
  for (int i = 0; i < pad.n; i++) {
    strokeSeg(fb, SCR_W, SCR_H, pad.x0[i], pad.y0[i], pad.x1[i], pad.y1[i], 3.2f, C_ORANGE, 40);
  }
  /* 核心 */
  for (int i = 0; i < shell.n; i++) {
    strokeSeg(fb, SCR_W, SCR_H, shell.x0[i], shell.y0[i], shell.x1[i], shell.y1[i], 1.25f, C_ORANGE, 240);
  }
  for (int i = 0; i < pad.n; i++) {
    strokeSeg(fb, SCR_W, SCR_H, pad.x0[i], pad.y0[i], pad.x1[i], pad.y1[i], 2.0f, C_ORANGE, 235);
  }
}

/* ================= 气泡 ================= */

#define NBUB 8
struct Bub { float x, y, r, spd, ph; };
static Bub bubs[NBUB];

static void initBubbles() {
  for (int i = 0; i < NBUB; i++) {
    bubs[i].x = randf(30, 290);
    bubs[i].y = randf(88, 236);
    bubs[i].r = randf(1.8f, 3.6f);
    bubs[i].spd = randf(9, 20);
    bubs[i].ph = randf(0, 6.28f);
  }
}

static void updateBubbles(float t, float dt) {
  for (int i = 0; i < NBUB; i++) {
    Bub &b = bubs[i];
    b.y -= b.spd * dt;
    b.x += sinf(t * 1.7f + b.ph) * 6.0f * dt;
    if (b.y < 80) {
      b.y = 238;
      b.x = randf(30, 290);
    }
  }
}

static void drawBubbles() {
  for (int i = 0; i < NBUB; i++) {
    const Bub &b = bubs[i];
    float px = 0, py = 0;
    const int N = 9;
    for (int j = 0; j <= N; j++) {
      float a = (float)j / (float)N * 6.2831853f;
      float cx = b.x + b.r * cosf(a);
      float cy = b.y + b.r * sinf(a);
      if (j > 0) strokeSeg(fb, SCR_W, SCR_H, px, py, cx, cy, 0.75f, C_BUB, 135);
      px = cx; py = cy;
    }
    plotSoft(fb, SCR_W, SCR_H, b.x - b.r * 0.35f, b.y - b.r * 0.35f, 0.7f, C_WHITE, 170);
  }
}

/* ================= 荧光绿水草 ================= */

#define NWEED 11
struct Weed { float bx, h, ph, spd, amp, kk; uint16_t col; };
static Weed weeds[NWEED];

static void initWeeds() {
  const uint16_t cs[3] = { C_GRN, C_GRN2, C_GRN3 };
  for (int i = 0; i < NWEED; i++) {
    Weed &w = weeds[i];
    w.bx = 58.0f + (float)i * (208.0f / (float)(NWEED - 1)) + randf(-5, 5);
    w.h = randf(54, 104);
    w.ph = randf(0, 6.28f);
    w.spd = randf(0.8f, 1.5f);
    w.amp = randf(3.5f, 7.5f);
    w.kk = randf(1.8f, 2.8f);
    w.col = cs[i % 3];
  }
}

static void drawWeeds(float t) {
  for (int i = 0; i < NWEED; i++) {
    const Weed &w = weeds[i];
    const int N = 16;
    float xs[17], ys[17];
    for (int j = 0; j <= N; j++) {
      float s = (float)j / (float)N;
      ys[j] = 240.0f - s * w.h;
      float sway = sinf(w.ph + s * w.kk + t * w.spd) + 0.35f * sinf(t * w.spd * 2.1f + s * 3.1f + w.ph);
      xs[j] = w.bx + sway * w.amp * (0.15f * s + 0.85f * s * s);
    }
    /* 辉光 */
    for (int j = 0; j < N; j++) {
      strokeSeg(fb, SCR_W, SCR_H, xs[j], ys[j], xs[j + 1], ys[j + 1], 2.2f, w.col, 32);
    }
    /* 主茎 */
    for (int j = 0; j < N; j++) {
      strokeSeg(fb, SCR_W, SCR_H, xs[j], ys[j], xs[j + 1], ys[j + 1], 0.95f, w.col, 235);
    }
    /* 小叶片 */
    for (int l = 0; l < 3; l++) {
      float s = 0.32f + 0.24f * (float)l + 0.06f * (float)(i % 2);
      int j = (int)(s * (float)N);
      if (j > N - 2) j = N - 2;
      float sx = xs[j], sy = ys[j];
      float side = (((l + i) & 1) ? 1.0f : -1.0f);
      float ex = sx + side * (4.5f + 2.0f * sinf(t * 1.6f + (float)l + w.ph));
      float ey = sy - 4.0f;
      strokeSeg(fb, SCR_W, SCR_H, sx, sy, ex, ey, 0.9f, w.col, 195);
    }
  }
}

/* ================= 底部水光短横线 / 微尘 ================= */

#define NDASH 7
struct Dash { float x, y, len, spd; };
static Dash dashes[NDASH];

#define NSPECK 16
struct Speck { float bx, by, ph, tw; uint16_t col; };
static Speck specks[NSPECK];

static void initMisc() {
  for (int i = 0; i < NDASH; i++) {
    dashes[i].x = randf(10, 290);
    dashes[i].y = randf(226, 236);
    dashes[i].len = randf(8, 18);
    dashes[i].spd = randf(-6, 6);
  }
  const uint16_t cs[3] = { C_WHITE, C_YEL, C_CYAN };
  for (int i = 0; i < NSPECK; i++) {
    specks[i].bx = randf(14, 306);
    specks[i].by = randf(84, 214);
    specks[i].ph = randf(0, 6.28f);
    specks[i].tw = randf(0.6f, 1.6f);
    specks[i].col = cs[i % 3];
  }
}

static void updateMisc(float dt) {
  for (int i = 0; i < NDASH; i++) {
    Dash &d = dashes[i];
    d.x += d.spd * dt;
    if (d.x > SCR_W + 4) d.x = -d.len;
    if (d.x < -d.len - 4) d.x = SCR_W + 4;
  }
}

static void drawMisc(float t) {
  for (int i = 0; i < NDASH; i++) {
    const Dash &d = dashes[i];
    strokeSeg(fb, SCR_W, SCR_H, d.x, d.y, d.x + d.len, d.y, 0.9f, C_TEAL, 105);
  }
  for (int i = 0; i < NSPECK; i++) {
    const Speck &s = specks[i];
    float x = s.bx + sinf(t * 0.27f + s.ph) * 6.0f;
    float y = s.by + sinf(t * 0.43f + s.ph * 1.7f) * 3.0f;
    uint8_t a = (uint8_t)(110 + 90 * (0.5f + 0.5f * sinf(t * s.tw + s.ph)));
    plotSoft(fb, SCR_W, SCR_H, x, y, 1.0f, s.col, a);
  }
}

/* ================= 渲染 ================= */

static uint32_t prof[10];
#define PROF_MARK(k) { uint32_t _n = micros(); prof[k] += _n - _pt; _pt = _n; }

static void updateWorld(float t, float dt) {
  updateFish(t, dt);
  updateBubbles(t, dt);
  updateMisc(dt);
}

static void renderFrame(float t) {
  uint32_t _pt = micros();
  memcpy(fb, bg, (size_t)SCR_W * SCR_H * 2);
  PROF_MARK(0)

  blitClock(fb, SCR_W);
  PROF_MARK(1)

  drawWeeds(t);
  PROF_MARK(2)

  drawFish(t);
  PROF_MARK(3)

  drawAngel(t);
  PROF_MARK(4)

  drawTurtle(t);
  PROF_MARK(5)

  drawBubbles();
  PROF_MARK(6)

  drawMisc(t);
  PROF_MARK(7)
}

/* ================= 屏幕自救（每秒补唤醒 + 每 15 秒硬复位） ================= */

static uint32_t wakeT = 0, dispT = 0, hardT = 0;

static void panelSelfHeal(unsigned long now) {
  if (now - hardT >= 15000UL) {
    hardT = (uint32_t)now;
    digitalWrite(PIN_RST, LOW);
    delay(6);
    digitalWrite(PIN_RST, HIGH);
    delay(20);
    tft.sendCommand(0x11);                 /* SLPOUT */
    delay(110);
    tft.sendCommand(0x3A, (const uint8_t *)"\x55", 1);
    tft.sendCommand(0x21);                 /* INVON */
    tft.sendCommand(0x13);                 /* NORON */
    tft.sendCommand(0x34);                 /* PTLOFF */
    tft.setRotation(3);
    tft.sendCommand(0x29);                 /* DISPON */
    wakeT = (uint32_t)now;
    dispT = 0;
    return;
  }
  if (now - wakeT >= 1000UL) {
    wakeT = (uint32_t)now;
    tft.sendCommand(0x11);
    tft.sendCommand(0x21);
    tft.sendCommand(0x3A, (const uint8_t *)"\x55", 1);
    tft.sendCommand(0x13);
    tft.sendCommand(0x34);
    tft.setRotation(3);
    dispT = (uint32_t)now;
  }
  if (dispT && (uint32_t)now - dispT >= 150) {
    dispT = 0;
    tft.sendCommand(0x29);
  }
}

/* ================= setup / loop ================= */

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println("neon cyber fishtank booting...");

  SPI.begin(PIN_SCK, PIN_MISO, PIN_MOSI, PIN_CS);
  tft.init(240, 320, SPI_MODE0);
  tft.setSPISpeed(20000000);
  tft.setRotation(3);
  tft.fillScreen(ST77XX_BLACK);
  hardT = millis();
  wakeT = hardT;

  rgb.begin();
  rgb.clear();
  rgb.show();

  size_t bytes = (size_t)SCR_W * SCR_H * 2;
  bg = (uint16_t *)ps_malloc(bytes);
  if (!bg) bg = (uint16_t *)heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  Serial.printf("fb=%p bg=%p\n", (void *)fb, (void *)bg);
  if (!bg) {
    Serial.println("background buffer alloc failed!");
    while (true) delay(1000);
  }

  uint32_t t0 = millis();
  buildBg();
  buildClock((clockStartMin / 60) % 24, clockStartMin % 60);
  lastClockMin = clockStartMin;
  initFish();
  initWeeds();
  initBubbles();
  initMisc();
  Serial.printf("scene built in %lu ms\n", (unsigned long)(millis() - t0));
}

void loop() {
  static uint32_t lastMs = 0;
  static uint32_t fpsT = 0;
  static uint32_t fcnt = 0;
  static uint32_t accUpd = 0, accRen = 0, accPush = 0;
  static uint32_t totalFrames = 0;

  uint32_t now = millis();
  float dt = (float)(now - lastMs) / 1000.0f;
  if (lastMs == 0 || dt > 0.12f || dt <= 0.0f) dt = 0.016f;
  lastMs = now;
  float t = (float)now * 0.001f;

  /* 走时：开机 13:19，之后每分钟 +1，跨天回绕 */
  int minute = (clockStartMin + (int)(now / 60000UL)) % 1440;
  if (minute != lastClockMin) {
    lastClockMin = minute;
    buildClock(minute / 60, minute % 60);
  }

  uint32_t t0 = micros();
  updateWorld(t, dt);
  uint32_t t1 = micros();
  renderFrame(t);
  uint32_t t2 = micros();

  tft.startWrite();
  tft.setAddrWindow(0, 0, SCR_W, SCR_H);
  tft.writePixels(fb, (uint32_t)SCR_W * SCR_H);
  tft.endWrite();
  uint32_t t3 = micros();

  panelSelfHeal(now);

  accUpd += t1 - t0;
  accRen += t2 - t1;
  accPush += t3 - t2;

  fcnt++;
  totalFrames++;
  if (fpsT == 0) fpsT = now;
  if (now - fpsT >= 3000) {
    float n = (float)fcnt;
    Serial.printf("fps=%.1f up=%lus frames=%lu upd=%.1f ren=%.1f push=%.1f ms\n",
                  n * 1000.0f / (float)(now - fpsT),
                  (unsigned long)(now / 1000), (unsigned long)totalFrames,
                  accUpd / 1000.0f / n, accRen / 1000.0f / n, accPush / 1000.0f / n);
    Serial.printf("  bg=%.1f clk=%.1f weed=%.1f fish=%.1f angel=%.1f turtle=%.1f bub=%.1f misc=%.1f\n",
                  prof[0] / 1000.0f / n, prof[1] / 1000.0f / n, prof[2] / 1000.0f / n,
                  prof[3] / 1000.0f / n, prof[4] / 1000.0f / n, prof[5] / 1000.0f / n,
                  prof[6] / 1000.0f / n, prof[7] / 1000.0f / n);
    for (int i = 0; i < 10; i++) prof[i] = 0;
    fcnt = 0;
    accUpd = accRen = accPush = 0;
    fpsT = now;
  }
  yield();
}
