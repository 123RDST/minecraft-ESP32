// 微雪 ESP32-S3-Touch-AMOLED-2.16：迷你方块世界（Minecraft 风格体素沙盒）
// 触摸：左下虚拟摇杆移动，右侧拖动转视角，轻点放置方块，按住挖掘；右下圆钮/KEY3 跳跃。

#include <Arduino.h>
#include <Wire.h>
#include <math.h>
#include <string.h>
#include <esp_heap_caps.h>
#include "Arduino_GFX_Library.h"
#include "TouchDrvCSTXXX.hpp"
#include "ESP_I2S.h"
#include "esp_check.h"
#include "es8311.h"

#pragma GCC optimize("O3")

// ---------------- 引脚 ----------------
static const int PIN_LCD_SDIO0 = 4, PIN_LCD_SDIO1 = 5, PIN_LCD_SDIO2 = 6, PIN_LCD_SDIO3 = 7;
static const int PIN_LCD_SCLK = 38, PIN_LCD_RESET = 39, PIN_LCD_CS = 12;
static const int PIN_SDA = 15, PIN_SCL = 14;
static const int TP_INT = 11, TP_RST = 40;
static const int PIN_KEY3 = 18;
static const int PIN_I2S_MCLK = 42, PIN_I2S_BCLK = 9, PIN_I2S_WS = 45, PIN_I2S_DOUT = 8, PIN_I2S_DIN = 10;
static const int PIN_PA = 46;

// ---------------- 基本参数 ----------------
static const int RW = 240, RH = 240;        // 内部渲染分辨率
static const int SCR = 480;                 // 屏幕分辨率（2x 放大）
static const int MAPW = 64, MAPH = 64;
static const int MAXH = 28;

Arduino_DataBus *bus = new Arduino_ESP32QSPI(
    PIN_LCD_CS, PIN_LCD_SCLK, PIN_LCD_SDIO0, PIN_LCD_SDIO1, PIN_LCD_SDIO2, PIN_LCD_SDIO3);
Arduino_CO5300 *gfx = new Arduino_CO5300(
    bus, PIN_LCD_RESET, 0, SCR, SCR, 0, 0, 0, 0);

TouchDrvCST92xx touch;
static bool touchOk = false;

// ---------------- 方块与贴图 ----------------
enum { B_GRASS = 1, B_DIRT, B_STONE, B_SAND, B_WOOD, B_LEAVES, B_PLANK, B_BRICK, B_BEDROCK, B_GRAVEL, B_WATER, B_LAVA, B_TNT,
       B_GLASS, B_SNOW, B_ICE, B_OBSIDIAN, B_COAL_ORE, B_IRON_ORE, B_GOLD_ORE, B_DIAMOND_ORE, B_CACTUS, B_MOSSY, B_GLOWSTONE, B_BOOKSHELF, NB };

static uint16_t *texTop = nullptr;      // [NB][256]
static uint16_t *texSideX = nullptr;    // 朝 X 方向的侧面（稍亮）
static uint16_t *texSideZ = nullptr;    // 朝 Z 方向的侧面（稍暗）

static uint16_t *fb = nullptr;          // 240x240 帧缓冲
static uint16_t *skyBuf = nullptr;      // 预生成天空
static uint16_t *bandBuf = nullptr;

static uint8_t hmap[MAPW * MAPH];       // 每列高度（方块数）
static uint8_t topmap[MAPW * MAPH];     // 每列顶层方块类型
static uint8_t fluidLevel[MAPW * MAPH];  // 0 非流体，8 源，1..7 流动强度
static uint32_t nextFluidMs = 0;
static uint8_t fluidTick = 0;

static const uint8_t CAT_BLOCKS[3][12] = {
  {B_GRASS, B_DIRT, B_STONE, B_SAND, B_GRAVEL, B_SNOW, B_ICE, B_WATER, B_LAVA},
  {B_COAL_ORE, B_IRON_ORE, B_GOLD_ORE, B_DIAMOND_ORE, B_OBSIDIAN, B_MOSSY, B_GLOWSTONE, B_BEDROCK},
  {B_WOOD, B_LEAVES, B_CACTUS, B_PLANK, B_BOOKSHELF, B_GLASS, B_BRICK, B_TNT}
};
static const uint8_t CAT_COUNT[3] = {9, 8, 8};
static const uint8_t CAT_ICON[3] = {B_GRASS, B_DIAMOND_ORE, B_BRICK};
static const int HOTBAR_SLOTS = 6;
static uint8_t HOTBAR[6] = {B_GRASS, B_DIRT, B_STONE, B_SAND, B_WATER, B_TNT};
static int selectedSlot = 0;
static uint8_t currentBlock = B_GRASS;
static bool bagOpen = false;
static uint8_t bagPage = 0;
static const int BAG_X = 14, BAG_Y = 52, BAG_W = 212, BAG_H = 128;
static const int BAG_GX = 18, BAG_GY = 96, BAG_CELL = 34;
static const int BAG_TAB_Y = 74, BAG_TAB_W = 46, BAG_TAB_H = 18;
static const int BAG_TAB_X0 = 20;

static uint16_t tntHotTop[256], tntHotSideX[256], tntHotSideZ[256];
static uint8_t tntLitMap[MAPW * MAPH];   // 已点燃的 TNT 格子
static bool tntFlashOn = false;
static uint32_t tntFlashUntil = 0;
struct TntFuse { int x, z; uint32_t t0; bool active; };
static TntFuse tntFuses[4];

// ---------------- 动物 ----------------
enum { AN_PIG = 0, AN_SHEEP, AN_COW, AN_CHICKEN, AN_COUNT };
static const uint8_t CAT_ANIMALS[4] = {AN_PIG, AN_SHEEP, AN_COW, AN_CHICKEN};
struct Animal {
  float x, z, y;
  float vx, vz, dir, speed;
  uint32_t nextTurn;
  uint32_t hitFlash;
  uint8_t hp;
  uint8_t kind;
  bool alive;
};
static const int MAX_ANIMALS = 16;
static Animal animals[MAX_ANIMALS];
static uint8_t animalNextSlot = 0;
static const uint8_t ITEM_ANIMAL_BASE = 100;
static uint16_t anTex[AN_COUNT][256];   // 16x16 动物像素贴图，0 为透明

struct AnBox {
  float cf, cr, cy, hf, hr, hh, depth;
  uint16_t col;
};
struct AnCam {
  float camX, camY, camZ, fwdX, fwdZ, sp, cp, rx, rz;
};

static void spawnAnimalAt(uint8_t kind, float x, float y, float z) {
  Animal &a = animals[animalNextSlot];
  animalNextSlot = (uint8_t)((animalNextSlot + 1) % MAX_ANIMALS);
  a.x = x; a.z = z; a.y = y;
  a.vx = 0; a.vz = 0; a.speed = 0;
  a.dir = (float)random(0, 6283) * 0.001f;
  a.nextTurn = millis() + 300 + random(0, 1400);
  a.hitFlash = 0;
  a.hp = 3;
  a.kind = kind;
  a.alive = true;
}

static inline uint16_t rgb565(int r, int g, int b) {
  if (r < 0) r = 0; if (r > 255) r = 255;
  if (g < 0) g = 0; if (g > 255) g = 255;
  if (b < 0) b = 0; if (b > 255) b = 255;
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static inline uint16_t hotColor(uint16_t c) {
  int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
  r = (r * 31 / 5 + 255) / 2; g = (g * 255 / 63 + 255 * 3) / 4; b = (b * 255 / 31 + 180) / 2;
  return rgb565(r, g, b);
}

static inline uint32_t hash2(int x, int y, uint32_t s) {
  uint32_t h = (uint32_t)(x * 374761393 + y * 668265263) + s * 1442695041u;
  h = (h ^ (h >> 13)) * 1274126177u;
  return h ^ (h >> 16);
}
static inline int nz(int x, int y, uint32_t seed, int amp) {
  uint32_t h = hash2(x, y, seed);
  return ((int)(h & 1023) - 512) * amp / 512;
}

static void putTex(uint16_t *arr, int b, int i, int r, int g, int bl, float shade) {
  arr[b * 256 + i] = rgb565((int)(r * shade), (int)(g * shade), (int)(bl * shade));
}

// 生成 16x16 程序化像素贴图
static void genTextures() {
  for (int b = 1; b < NB; b++) {
    for (int y = 0; y < 16; y++) {
      for (int x = 0; x < 16; x++) {
        int r = 128, g = 128, bl = 128;
        switch (b) {
          case B_GRASS: {           // 顶面草：深浅草叶像素
            int n = nz(x, y, 3, 20);
            uint32_t h = hash2(x, y, 9);
            r = 78 + n / 2; g = 150 + n; bl = 52 + n / 3;
            if ((h & 7) == 0) { r = 48; g = 108; bl = 34; }
            else if ((h & 15) == 1) { r = 124; g = 190; bl = 70; }
            else if ((h & 31) == 2) { r = 62; g = 126; bl = 40; }
            break;
          }
          case B_DIRT: {
            int n = nz(x, y, 5, 20);
            uint32_t h = hash2(x, y, 11);
            r = 134 + n; g = 94 + n * 3 / 4; bl = 64 + n / 2;
            if ((h & 15) == 0) { r = 96; g = 66; bl = 44; }
            else if ((h & 31) == 1) { r = 160; g = 120; bl = 84; }
            break;
          }
          case B_STONE: {           // 石头：块面 + 裂纹
            int n = nz(x, y, 7, 14);
            int cell = nz(x / 4, y / 4, 13, 10);
            r = g = 122 + n + cell / 2; bl = 128 + n + cell / 2;
            int crack = (x + y * 3 + (hash2(x / 4, y / 4, 13) & 3)) % 13;
            if (crack == 0) { r -= 30; g -= 30; bl -= 30; }
            else if (crack == 1) { r += 14; g += 14; bl += 14; }
            break;
          }
          case B_SAND: {
            int n = nz(x, y, 17, 10);
            int ripple = ((int)(sinf(y * 0.79f + x * 0.25f) * 2.0f));
            r = 224 + n / 2 + ripple; g = 208 + n / 2 + ripple; bl = 156 + n / 2;
            if ((hash2(x, y, 71) & 15) == 0) { r -= 18; g -= 16; bl -= 12; }
            break;
          }
          case B_WOOD: {           // 原木顶面年轮
            int dx = x - 7, dy = y - 7;
            int d = (int)(sqrtf((float)(dx * dx + dy * dy)) * 1.5f);
            int ring = d & 1;
            int n = nz(x, y, 19, 8);
            r = (ring ? 160 : 124) + n; g = (ring ? 120 : 88) + n; bl = (ring ? 70 : 48) + n;
            if (dx == 0 && dy == 0) { r = 102; g = 70; bl = 38; }
            break;
          }
          case B_LEAVES: {         // 树叶：深色缝隙 + 亮叶斑
            int n = nz(x, y, 23, 28);
            r = 42 + n / 2; g = 106 + n; bl = 38 + n / 3;
            uint32_t h = hash2(x / 2, y / 2, 29);
            if ((h & 3) == 0) { r = 22; g = 62; bl = 22; }
            else if ((h & 7) == 1) { r = 90; g = 168; bl = 58; }
            else if ((h & 15) == 2) { r = 64; g = 136; bl = 46; }
            break;
          }
          case B_PLANK: {          // 木板：横板缝 + 错位竖缝 + 钉点
            int n = nz(x, y, 31, 10);
            r = 176 + n; g = 138 + n; bl = 86 + n;
            if ((y & 3) == 0) { r = 108; g = 80; bl = 46; }
            else if (((x + (y >> 2) * 7) & 15) == 0) { r = 120; g = 90; bl = 54; }
            else if ((y & 3) == 1) { r += 12; g += 10; bl += 6; }
            if (((x + (y >> 2) * 7) & 15) == 3 && (y & 3) == 2) { r = 90; g = 66; bl = 38; }
            break;
          }
          case B_BRICK: {          // 红砖：灰浆缝 + 砖面色差
            int n = nz(x / 2, y, 37, 12);
            bool mortar = ((y & 3) == 0) || (((x + (((y >> 2) & 1) ? 4 : 0)) & 7) == 0);
            if (mortar) { r = 190 + n / 2; g = 182 + n / 2; bl = 172 + n / 2; }
            else {
              int tone = (int)((hash2(x / 8, y / 4, 83) & 15) - 7);
              r = 148 + n + tone; g = 66 + n / 2; bl = 52 + n / 2;
              if ((y & 3) == 1) { r += 16; g += 8; }
            }
            break;
          }
          case B_BEDROCK: {
            int n = nz(x / 2, y / 2, 41, 34) + nz(x, y, 43, 16);
            r = 52 + n; g = 52 + n; bl = 58 + n;
            if ((hash2(x / 2, y / 2, 89) & 3) == 0) { r -= 20; g -= 20; bl -= 20; }
            break;
          }
          case B_GRAVEL: {         // 砂砾：大小石子混合
            int n = nz(x, y, 47, 24) + nz(x / 2, y / 2, 53, 26);
            int stone = (int)(hash2(x / 2, y / 2, 97) & 31);
            r = 126 + n; g = 118 + n; bl = 114 + n;
            if (stone < 5) { r += 34; g += 30; bl += 26; }
            else if (stone > 27) { r -= 30; g -= 28; bl -= 26; }
            break;
          }
          case B_WATER: {           // 水：蓝色波纹 + 亮白浪花
            int w = (int)(sinf(x * 0.55f + y * 1.1f) * 8.0f) + nz(x, y, 101, 10);
            r = 34 + w / 3; g = 98 + w; bl = 188 + w;
            if (((x + y * 3) % 11) == 0) { r = 90; g = 160; bl = 230; }
            if ((hash2(x, y, 103) & 15) == 0) { r = 150; g = 210; bl = 245; }
            break;
          }
          case B_LAVA: {            // 岩浆：亮黄热斑 + 暗红结壳
            int n = nz(x, y, 107, 30);
            uint32_t h = hash2(x / 2, y / 2, 109);
            r = 238 + n / 2; g = 108 + n; bl = 20 + n / 4;
            if ((h & 3) == 0) { r = 255; g = 206; bl = 58; }
            else if ((h & 7) == 1) { r = 164; g = 44; bl = 14; }
            else if ((h & 15) == 2) { r = 252; g = 158; bl = 34; }
            break;
          }
          case B_TNT: {             // 炸药顶面：红色外壳 + 中心引线
            int n = nz(x, y, 113, 12);
            r = 196 + n; g = 52 + n / 2; bl = 44 + n / 2;
            if ((x & 3) == 0 || (y & 3) == 0) { r -= 28; g -= 12; bl -= 8; }
            if (x >= 6 && x <= 9 && y >= 6 && y <= 9) { r = 86; g = 70; bl = 58; }
            if (x == 7 || y == 7) { if (x >= 6 && x <= 9 && y >= 6 && y <= 9) { r = 124; g = 104; bl = 86; } }
            break;
          }
          case B_GLASS: {           // 玻璃：浅青透明感 + 白色边框与斜向反光
            int n = nz(x, y, 127, 8);
            r = 176 + n; g = 220 + n; bl = 232 + n;
            if (x == 0 || y == 0 || x == 15 || y == 15) { r = 228; g = 245; bl = 250; }
            else if ((x + y) % 9 == 0) { r = 232; g = 248; bl = 252; }
            else if (x == 3 && y >= 3 && y <= 6) { r = 224; g = 244; bl = 250; }
            break;
          }
          case B_SNOW: {
            int n = nz(x, y, 131, 10);
            r = 232 + n / 2; g = 238 + n / 2; bl = 246 + n / 2;
            if ((hash2(x, y, 137) & 15) == 0) { r -= 28; g -= 20; bl -= 10; }
            break;
          }
          case B_ICE: {
            int n = nz(x, y, 139, 12);
            r = 132 + n; g = 196 + n; bl = 236 + n;
            if (((x * 2 + y * 3) % 13) == 0) { r = 200; g = 232; bl = 248; }
            else if ((x + y) % 7 == 0) { r = 96; g = 164; bl = 214; }
            break;
          }
          case B_OBSIDIAN: {
            int n = nz(x / 2, y / 2, 149, 22) + nz(x, y, 151, 14);
            r = 42 + n / 2; g = 28 + n / 2; bl = 66 + n;
            if ((hash2(x, y, 157) & 15) == 0) { r = 92; g = 62; bl = 142; }
            break;
          }
          case B_COAL_ORE:
          case B_IRON_ORE:
          case B_GOLD_ORE:
          case B_DIAMOND_ORE: {
            int n = nz(x, y, 7, 14);
            int cell = nz(x / 4, y / 4, 13, 10);
            r = g = 120 + n + cell / 2; bl = 126 + n + cell / 2;
            if ((x + y * 3 + (hash2(x / 4, y / 4, 13) & 3)) % 13 == 0) { r -= 30; g -= 30; bl -= 30; }
            uint32_t h = hash2(x / 2, y / 2, (uint32_t)(b * 17 + 11));
            if ((h & 7) == 0) {
              int glint = (h >> 3) & 1;
              if (b == B_COAL_ORE) { r = 34 + glint * 18; g = 34 + glint * 18; bl = 38 + glint * 18; }
              else if (b == B_IRON_ORE) { r = 196 + glint * 24; g = 150 + glint * 20; bl = 108 + glint * 16; }
              else if (b == B_GOLD_ORE) { r = 242 + glint * 13; g = 196 + glint * 28; bl = 52 + glint * 30; }
              else { r = 58 + glint * 24; g = 208 + glint * 28; bl = 218 + glint * 20; }
            }
            break;
          }
          case B_CACTUS: {
            int n = nz(x, y, 163, 12);
            r = 58 + n / 2; g = 140 + n; bl = 62 + n / 2;
            if ((x & 3) == 1) { r -= 20; g -= 34; bl -= 16; }
            else if ((x & 3) == 3) { r += 14; g += 22; bl += 10; }
            if (((x + y) % 7) == 0 && (x & 1) == 0) { r = 190; g = 210; bl = 120; }
            break;
          }
          case B_MOSSY: {
            int n = nz(x, y, 7, 14);
            r = g = 116 + n; bl = 120 + n;
            uint32_t h = hash2(x / 2, y / 2, 167);
            if ((h & 3) == 0) { r = 66 + n / 2; g = 128 + n; bl = 58 + n / 2; }
            else if ((h & 15) == 1) { r = 98 + n / 2; g = 164 + n; bl = 76 + n / 2; }
            break;
          }
          case B_GLOWSTONE: {
            int n = nz(x, y, 173, 20);
            uint32_t h = hash2(x / 2, y / 2, 179);
            r = 244 + n / 4; g = 190 + n / 2; bl = 82 + n / 2;
            if ((h & 3) == 0) { r = 255; g = 238; bl = 152; }
            else if ((h & 7) == 1) { r = 206; g = 136; bl = 48; }
            break;
          }
          case B_BOOKSHELF: {       // 顶/底为木板
            int n = nz(x, y, 31, 10);
            r = 172 + n; g = 132 + n; bl = 80 + n;
            if ((y & 3) == 0) { r = 108; g = 80; bl = 46; }
            break;
          }
        }
        float topShade = (x == 0 || y == 0 || x == 15 || y == 15) ? 0.84f
                       : ((x == 1 || y == 1 || x == 14 || y == 14) ? 0.94f : 1.0f);
        putTex(texTop, b, y * 16 + x, r, g, bl, topShade);
        if (b == B_GRASS) {        // 草侧面：锯齿草皮 + 泥土
          bool grassy = (y < 3) || (y == 3 && ((x * 5 + (hash2(x, y, 61) & 3)) % 4 != 0));
          if (grassy) {
            int n = nz(x, y, 3, 18);
            r = 82 + n / 2; g = 148 + n; bl = 54 + n / 3;
            if (y == 3) { r -= 16; g -= 24; bl -= 12; }
          } else {
            int n = nz(x, y, 5, 22);
            r = 132 + n; g = 94 + n * 3 / 4; bl = 64 + n / 2;
            if ((hash2(x, y, 11) & 15) == 0) { r = 96; g = 66; bl = 44; }
          }
        } else if (b == B_WOOD) {  // 原木侧面树皮：竖向沟槽
          int n = nz(x, y / 2, 67, 14);
          int groove = (x % 4 == 1) ? -16 : ((x % 4 == 3) ? 10 : 0);
          r = 116 + n + groove; g = 88 + n + groove; bl = 54 + n + groove / 2;
        } else if (b == B_PLANK) { // 木板侧面同纹理不变
        } else if (b == B_LEAVES) {
          // 侧面沿用顶面纹理
        } else if (b == B_TNT) {   // 炸药侧面：红色 + 白色带 + TNT 字样
          int n = nz(x, y, 113, 12);
          if (y >= 5 && y <= 10) {
            r = 228; g = 222; bl = 214;
            bool glyph = (y >= 6 && y <= 8) &&
              (((x >= 2 && x <= 4) || (x >= 11 && x <= 13)) ||
               ((x == 7 || x == 8) || (x == 7 + (y - 6)) || (x == 8 + (y - 6))));
            if (glyph) { r = 36; g = 32; bl = 32; }
            else if (y == 5 || y == 10) { r -= 28; g -= 26; bl -= 22; }
          } else {
            r = 196 + n; g = 52 + n / 2; bl = 44 + n / 2;
            if ((x & 3) == 0) { r -= 26; g -= 12; bl -= 8; }
          }
        } else if (b == B_BOOKSHELF) { // 书架侧面：两层彩色书脊 + 木隔板
          if (y == 0 || y == 7 || y == 8 || y == 15 || x == 0 || x == 15) {
            r = 112; g = 82; bl = 46;
          } else {
            int row = (y > 8) ? 1 : 0;
            int bk = (x + row * 3) / 2;
            uint32_t h = hash2(bk, row, 191);
            int pal = h % 5;
            if (pal == 0) { r = 156; g = 56; bl = 52; }
            else if (pal == 1) { r = 54; g = 96; bl = 150; }
            else if (pal == 2) { r = 68; g = 128; bl = 70; }
            else if (pal == 3) { r = 178; g = 142; bl = 60; }
            else { r = 112; g = 70; bl = 134; }
            if ((x & 1) == 0) { r = r * 3 / 4; g = g * 3 / 4; bl = bl * 3 / 4; }
          }
        }
        float sxShade = 1.0f;   // 侧面明暗交给动态光照
        float szShade = 1.0f;
        putTex(texSideX, b, y * 16 + x, r, g, bl, sxShade);
        putTex(texSideZ, b, y * 16 + x, r, g, bl, szShade);
      }
    }
  }
  for (int i = 0; i < 256; i++) {
    tntHotTop[i] = hotColor(texTop[B_TNT * 256 + i]);
    tntHotSideX[i] = hotColor(texSideX[B_TNT * 256 + i]);
    tntHotSideZ[i] = hotColor(texSideZ[B_TNT * 256 + i]);
  }
}
// 生成 16x16 动物像素贴图（正面卡通像：猪/羊/牛/鸡）
static void anRect(int k, int x0, int y0, int x1, int y1, uint16_t c) {
  for (int y = y0; y <= y1; y++) {
    for (int x = x0; x <= x1; x++) {
      if (x >= 0 && x < 16 && y >= 0 && y < 16) anTex[k][y * 16 + x] = c;
    }
  }
}

static void genAnimalTextures() {
  memset(anTex, 0, sizeof(anTex));
  // 猪：粉色身体 + 大鼻头
  {
    uint16_t body = rgb565(238, 152, 164), light = rgb565(250, 186, 196), dark = rgb565(204, 118, 134);
    uint16_t snout = rgb565(220, 128, 146), hoof = rgb565(96, 58, 52), black = rgb565(24, 20, 20);
    anRect(AN_PIG, 2, 5, 13, 12, body);
    anRect(AN_PIG, 2, 5, 13, 6, light);
    anRect(AN_PIG, 2, 11, 13, 12, dark);
    anRect(AN_PIG, 2, 12, 3, 14, dark); anRect(AN_PIG, 5, 12, 6, 14, dark);
    anRect(AN_PIG, 9, 12, 10, 14, dark); anRect(AN_PIG, 12, 12, 13, 14, dark);
    anRect(AN_PIG, 2, 14, 3, 14, hoof); anRect(AN_PIG, 5, 14, 6, 14, hoof);
    anRect(AN_PIG, 9, 14, 10, 14, hoof); anRect(AN_PIG, 12, 14, 13, 14, hoof);
    anRect(AN_PIG, 4, 2, 11, 8, light);
    anRect(AN_PIG, 3, 1, 4, 3, dark); anRect(AN_PIG, 11, 1, 12, 3, dark);
    anRect(AN_PIG, 5, 5, 5, 5, black); anRect(AN_PIG, 10, 5, 10, 5, black);
    anRect(AN_PIG, 6, 6, 9, 8, snout);
    anRect(AN_PIG, 7, 7, 7, 7, dark); anRect(AN_PIG, 8, 7, 8, 7, dark);
  }
  // 羊：蓬松白毛 + 深色脸
  {
    uint16_t wool = rgb565(244, 242, 236), woolSh = rgb565(206, 204, 198);
    uint16_t face = rgb565(84, 72, 64), leg = rgb565(96, 86, 78), hoof = rgb565(48, 42, 38);
    uint16_t nose = rgb565(206, 154, 154), white = rgb565(248, 246, 240);
    anRect(AN_SHEEP, 3, 11, 4, 14, leg); anRect(AN_SHEEP, 11, 11, 12, 14, leg);
    anRect(AN_SHEEP, 3, 14, 4, 14, hoof); anRect(AN_SHEEP, 11, 14, 12, 14, hoof);
    anRect(AN_SHEEP, 1, 5, 14, 10, wool);
    anRect(AN_SHEEP, 2, 4, 13, 11, wool);
    anRect(AN_SHEEP, 3, 3, 5, 3, wool); anRect(AN_SHEEP, 10, 3, 12, 3, wool);
    anRect(AN_SHEEP, 2, 11, 13, 11, woolSh);
    anRect(AN_SHEEP, 3, 4, 4, 5, face); anRect(AN_SHEEP, 11, 4, 12, 5, face);
    anRect(AN_SHEEP, 5, 3, 10, 8, face);
    anRect(AN_SHEEP, 6, 2, 9, 3, wool);
    anRect(AN_SHEEP, 6, 5, 6, 5, white); anRect(AN_SHEEP, 9, 5, 9, 5, white);
    anRect(AN_SHEEP, 7, 6, 8, 6, nose);
  }
  // 牛：棕色花斑 + 白脸 + 牛角
  {
    uint16_t brown = rgb565(124, 82, 54), dark = rgb565(82, 54, 38), white = rgb565(242, 238, 230);
    uint16_t face = rgb565(236, 226, 212), muzzle = rgb565(214, 170, 160), horn = rgb565(210, 204, 188);
    uint16_t black = rgb565(24, 20, 20), hoof = rgb565(42, 36, 32);
    anRect(AN_COW, 3, 11, 4, 14, dark); anRect(AN_COW, 11, 11, 12, 14, dark);
    anRect(AN_COW, 3, 14, 4, 14, hoof); anRect(AN_COW, 11, 14, 12, 14, hoof);
    anRect(AN_COW, 2, 4, 13, 12, brown);
    anRect(AN_COW, 2, 4, 5, 7, white); anRect(AN_COW, 10, 8, 13, 11, white);
    anRect(AN_COW, 6, 9, 8, 12, dark);
    anRect(AN_COW, 3, 2, 4, 3, brown); anRect(AN_COW, 11, 2, 12, 3, brown);
    anRect(AN_COW, 3, 1, 3, 1, horn); anRect(AN_COW, 12, 1, 12, 1, horn);
    anRect(AN_COW, 4, 2, 11, 8, face);
    anRect(AN_COW, 5, 5, 5, 5, black); anRect(AN_COW, 10, 5, 10, 5, black);
    anRect(AN_COW, 6, 6, 9, 8, muzzle);
    anRect(AN_COW, 7, 7, 7, 7, dark); anRect(AN_COW, 8, 7, 8, 7, dark);
  }
  // 鸡：白身 + 红冠 + 黄嘴黄脚
  {
    uint16_t white = rgb565(246, 244, 236), shade = rgb565(200, 198, 188);
    uint16_t red = rgb565(224, 62, 54), beak = rgb565(244, 186, 48), leg = rgb565(232, 168, 40);
    uint16_t black = rgb565(24, 20, 20);
    anRect(AN_CHICKEN, 12, 4, 13, 6, shade);
    anRect(AN_CHICKEN, 3, 5, 12, 11, white);
    anRect(AN_CHICKEN, 2, 6, 4, 9, shade);
    anRect(AN_CHICKEN, 3, 11, 12, 11, shade);
    anRect(AN_CHICKEN, 5, 12, 6, 14, leg); anRect(AN_CHICKEN, 9, 12, 10, 14, leg);
    anRect(AN_CHICKEN, 4, 14, 6, 14, leg); anRect(AN_CHICKEN, 9, 14, 11, 14, leg);
    anRect(AN_CHICKEN, 6, 3, 10, 6, white);
    anRect(AN_CHICKEN, 6, 1, 9, 2, red);
    anRect(AN_CHICKEN, 7, 4, 7, 4, black); anRect(AN_CHICKEN, 9, 4, 9, 4, black);
    anRect(AN_CHICKEN, 7, 5, 8, 6, beak);
    anRect(AN_CHICKEN, 7, 7, 8, 7, red);
  }
}
// ---------------- 地形生成 ----------------
static float hashf(int x, int y, uint32_t s) {
  uint32_t h = hash2(x, y, s);
  return (h & 0xFFFF) / 65535.0f;
}
static float vnoise(float x, float y, uint32_t seed) {
  int xi = (int)floorf(x), yi = (int)floorf(y);
  float fx = x - xi, fy = y - yi;
  fx = fx * fx * (3.0f - 2.0f * fx);
  fy = fy * fy * (3.0f - 2.0f * fy);
  float a = hashf(xi, yi, seed), b = hashf(xi + 1, yi, seed);
  float c = hashf(xi, yi + 1, seed), d = hashf(xi + 1, yi + 1, seed);
  return (a + (b - a) * fx) + ((c + (d - c) * fx) - (a + (b - a) * fx)) * fy;
}

static void genWorld() {
  for (int z = 0; z < MAPH; z++) {
    for (int x = 0; x < MAPW; x++) {
      float n1 = vnoise(x / 13.0f, z / 13.0f, 101);
      float n2 = vnoise(x / 5.5f, z / 5.5f, 202);
      float m = vnoise(x / 21.0f + 40, z / 21.0f + 17, 303);
      float mtn = (m > 0.58f) ? (m - 0.58f) * (m - 0.58f) * 90.0f : 0.0f;
      float hf = 5.0f + n1 * 9.0f + n2 * 3.5f + mtn;
      int h = (int)(hf + 0.5f);
      if (h < 2) h = 2;
      if (h > MAXH - 3) h = MAXH - 3;
      uint8_t t;
      if (h <= 6) t = B_SAND;
      else if (h >= 19) t = B_STONE;
      else if (vnoise(x / 7.0f, z / 7.0f, 404) > 0.72f) t = B_GRAVEL;
      else t = B_GRASS;
      hmap[z * MAPW + x] = (uint8_t)h;
      topmap[z * MAPW + x] = t;
    }
  }
  // 树：3x3 的阶梯状树冠
  for (int z = 3; z < MAPH - 3; z++) {
    for (int x = 3; x < MAPW - 3; x++) {
      int id = z * MAPW + x;
      if (topmap[id] != B_GRASS) continue;
      if ((hash2(x, z, 777) & 63) != 0) continue;
      if (x % 2 == 0 && z % 2 == 0) continue;
      int gh = hmap[id];
      if (gh < 7 || gh > 15) continue;
      bool ok = true;
      for (int dz = -1; dz <= 1 && ok; dz++)
        for (int dx = -1; dx <= 1; dx++)
          if (topmap[(z + dz) * MAPW + (x + dx)] == B_LEAVES) ok = false;
      if (!ok) continue;
      for (int dz = -1; dz <= 1; dz++) {
        for (int dx = -1; dx <= 1; dx++) {
          int nh = gh + ((dx == 0 && dz == 0) ? 5 : ((dx == 0 || dz == 0) ? 4 : 3));
          int j = (z + dz) * MAPW + (x + dx);
          if (hmap[j] < nh) { hmap[j] = (uint8_t)nh; topmap[j] = B_LEAVES; }
        }
      }
    }
  }
}

static void genSky() {
  for (int y = 0; y < RH; y++) {
    float t = (float)y / (RH - 1);
    int r = (int)(78 + (178 - 78) * t);
    int g = (int)(138 + (212 - 138) * t);
    int b = (int)(244 + (248 - 244) * t);
    uint16_t c = rgb565(r, g, b);
    for (int x = 0; x < RW; x++) skyBuf[y * RW + x] = c;
  }
}

// ---------------- 玩家 ----------------
static float px = 32.5f, pz = 32.5f;   // 平面坐标（方块单位）
static float feetY = 10.0f;            // 脚底高度
static float vy = 0.0f;
static bool onGround = true;
static float yaw = 0.6f;               // 朝向
static float pitchRad = 0.0f;          // 俯仰角（弧度，正=抬头）
static float camEyeY = 11.6f;          // 平滑后的眼睛高度
static float vx = 0, vz = 0;

static void spawnPlayer() {
  int best = -1;
  for (int r = 0; r < 20 && best < 0; r++) {
    for (int dz = -r; dz <= r && best < 0; dz++)
      for (int dx = -r; dx <= r && best < 0; dx++) {
        int x = 32 + dx, z = 32 + dz;
        if (x < 2 || x >= MAPW - 2 || z < 2 || z >= MAPH - 2) continue;
        int id = z * MAPW + x;
        if (topmap[id] == B_GRASS) best = id;
      }
  }
  if (best < 0) best = 32 * MAPW + 32;
  int x = best % MAPW, z = best / MAPW;
  px = x + 0.5f; pz = z + 0.5f;
  feetY = hmap[best];
  camEyeY = feetY + 1.62f;
  yaw = 0.7f;
}

static inline int cellIndex(int x, int z) { return z * MAPW + x; }

static bool canStand(float x, float z, float feet) {
  const float R = 0.28f;
  if (x < 1.2f || x > MAPW - 1.2f || z < 1.2f || z > MAPH - 1.2f) return false;
  for (int c = 0; c < 4; c++) {
    float sx = x + ((c & 1) ? R : -R);
    float sz = z + ((c & 2) ? R : -R);
    int ix = (int)floorf(sx), iz = (int)floorf(sz);
    if (ix < 0 || ix >= MAPW || iz < 0 || iz >= MAPH) return false;
    float h = hmap[cellIndex(ix, iz)];
    if (h - feet > 1.06f) return false;   // 高于一格半以上挡路，一格自动迈上去
  }
  return true;
}

// ---------------- 音频（ES8311 音效） ----------------
static const int AUDIO_RATE = 24000;
static const int VOICES = 4;
static const int CHUNK = 240;
static const int CODEC_VOLUME = 58;

struct SfxSample { int16_t *pcm; int len; };
struct Voice { const int16_t *pcm; int len; int pos; float gain; bool active; };
static SfxSample sfx[2];   // 0=挖掉, 1=放置
static Voice voices[VOICES];
static portMUX_TYPE voiceMux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool audioReady = false;
static I2SClass i2s;

static void genSfxOne(int idx, int16_t *pcm, int n) {
  uint32_t r = 0x1234567u + idx * 99991u;
  auto rnd = [&r]() { r ^= r << 13; r ^= r >> 17; r ^= r << 5; return (r & 0xFFFFFF) / 16777216.0f; };
  float *tmp = (float *)malloc(n * sizeof(float));
  float peak = 1e-5f;
  float lp = 0;
  for (int k = 0; k < n; k++) {
    float t = (float)k / AUDIO_RATE;
    float v;
    if (idx == 0) {           // 挖掉：低沉碎裂声
      float nzw = rnd() * 2.0f - 1.0f;
      lp += (nzw - lp) * 0.22f;
      v = lp * 1.3f * expf(-t / 0.022f) + 0.5f * sinf(2 * M_PI * 98.0f * t) * expf(-t / 0.03f);
    } else {                  // 放置：短促木头敲击
      float nzw = rnd() * 2.0f - 1.0f;
      v = 0.55f * sinf(2 * M_PI * 252.0f * t) * expf(-t / 0.028f) +
          0.35f * sinf(2 * M_PI * 404.0f * t) * expf(-t / 0.020f) +
          0.35f * nzw * expf(-t / 0.0025f);
    }
    tmp[k] = v;
    if (fabsf(v) > peak) peak = fabsf(v);
  }
  float sc = 0.88f / peak;
  int fade = AUDIO_RATE / 200;
  for (int k = 0; k < n; k++) {
    float v = tmp[k] * sc;
    if (k > n - fade) v *= (float)(n - k) / fade;
    if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
    pcm[k] = (int16_t)(v * 32767.0f);
  }
  free(tmp);
}

static void genSfx() {
  int n0 = (int)(AUDIO_RATE * 0.11f);
  int n1 = (int)(AUDIO_RATE * 0.085f);
  int16_t *p0 = (int16_t *)heap_caps_malloc(n0 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  int16_t *p1 = (int16_t *)heap_caps_malloc(n1 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  genSfxOne(0, p0, n0);
  genSfxOne(1, p1, n1);
  sfx[0].pcm = p0; sfx[0].len = n0;
  sfx[1].pcm = p1; sfx[1].len = n1;
}

static void playSfx(int idx, float gain) {
  if (!audioReady) return;
  if (gain > 0.7f) gain = 0.7f;
  portENTER_CRITICAL(&voiceMux);
  int slot = -1, oldest = -1;
  for (int i = 0; i < VOICES; i++) {
    if (!voices[i].active) { slot = i; break; }
    if (voices[i].pos > oldest) { oldest = voices[i].pos; slot = i; }
  }
  Voice &vc = voices[slot];
  vc.pcm = sfx[idx].pcm; vc.len = sfx[idx].len; vc.pos = 0; vc.gain = gain; vc.active = true;
  portEXIT_CRITICAL(&voiceMux);
}

static void audioTask(void *arg) {
  int16_t out[CHUNK * 2];
  for (;;) {
    int32_t mix[CHUNK];
    memset(mix, 0, sizeof(mix));
    portENTER_CRITICAL(&voiceMux);
    for (int vi = 0; vi < VOICES; vi++) {
      Voice &vc = voices[vi];
      if (!vc.active) continue;
      int32_t g = (int32_t)(vc.gain * 32768.0f);
      for (int i = 0; i < CHUNK && vc.pos < vc.len; i++, vc.pos++) {
        mix[i] += (int32_t)(((int64_t)vc.pcm[vc.pos] * g) >> 15);
      }
      if (vc.pos >= vc.len) vc.active = false;
    }
    portEXIT_CRITICAL(&voiceMux);
    for (int i = 0; i < CHUNK; i++) {
      int32_t s = mix[i];
      if (s > 32767) s = 32767; else if (s < -32768) s = -32768;
      out[i * 2] = (int16_t)s; out[i * 2 + 1] = (int16_t)s;
    }
    i2s.write((const uint8_t *)out, sizeof(out));
  }
}

static bool initAudio() {
  i2s.setPins(PIN_I2S_BCLK, PIN_I2S_WS, PIN_I2S_DOUT, PIN_I2S_DIN, PIN_I2S_MCLK);
  if (!i2s.begin(I2S_MODE_STD, AUDIO_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO, I2S_STD_SLOT_BOTH)) return false;
  pinMode(PIN_PA, OUTPUT);
  digitalWrite(PIN_PA, HIGH);
  es8311_handle_t h = es8311_create(0, ES8311_ADDRRES_0);
  if (!h) return false;
  es8311_clock_config_t clk = {
      .mclk_inverted = false, .sclk_inverted = false, .mclk_from_mclk_pin = true,
      .mclk_frequency = AUDIO_RATE * 256, .sample_frequency = AUDIO_RATE};
  if (es8311_init(h, &clk, ES8311_RESOLUTION_16, ES8311_RESOLUTION_16) != ESP_OK) return false;
  es8311_sample_frequency_config(h, clk.mclk_frequency, clk.sample_frequency);
  es8311_voice_volume_set(h, CODEC_VOLUME, NULL);
  return true;
}

// ---------------- 渲染 ----------------
static inline uint16_t fogMix(uint16_t c, float wf) {
  int w = (int)wf;
  if (w < 0) w = 0; else if (w > 256) w = 256;
  int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
  r = (r * w + 25 * (256 - w)) >> 8;
  g = (g * w + 54 * (256 - w)) >> 8;
  b = (b * w + 29 * (256 - w)) >> 8;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

static const float FOCAL = 143.0f;
static const float TAN_HALF = 0.8391f;
static const float MAXDIST = 20.0f;
static const float PITCH_MAX = 1.5533f;   // 约 ±89°，坑底也能仰视到头顶开口

// 真 3D 俯仰投影：相机水平距离 t、相对眼睛高度 yUp 的点投影到屏幕行号
static inline bool projRow(float t, float yUp, float cp, float sp, float &row) {
  float depth = t * cp + yUp * sp;
  if (depth <= 0.05f) return false;
  row = RH * 0.5f - FOCAL * (-t * sp + yUp * cp) / depth;
  return true;
}

// 快速近似倒数（软件浮点除法很慢，射线 DDA 每像素省两次除法）
static inline float fastInv(float x) {
  float y;
  uint32_t i;
  memcpy(&i, &x, 4);
  i = 0x7EF311C3u - i;
  memcpy(&y, &i, 4);
  y = y * (2.0f - x * y);
  y = y * (2.0f - x * y);
  return y;
}

// ---------------- 阳光光照模型 ----------------
// 太阳：仰角约 30°，水平方向 (+X,+Z) 偏 X；阴影由高度图沿阳光方向步进计算
static const float SUN_X = 0.675f, SUN_Y = 0.500f, SUN_Z = 0.537f;
static uint8_t lightMap[MAPW * MAPH];   // 每格中心日照强度：255 全日照 → 0 深阴影
static bool lightDirty = true;
static uint8_t fluidAnim = 0;
// 贴图内 16 个纹素相对格心的偏移表：让阴影按像素连续插值，不再整块方块一起亮暗
static int8_t sunOff[16];
static uint8_t sunFrac[16];
static bool sunTabReady = false;

static inline int sunAtTexel(int bx, int bz, int tx, int tz) {
  if (!sunTabReady) {
    sunTabReady = true;
    for (int i = 0; i < 16; i++) {
      int q = i * 16 + 8 - 128;          // (i+0.5)/16 - 0.5，放大 256 倍
      int o = q >> 8;                    // 向下取整：-1 或 0
      sunOff[i] = (int8_t)o;
      sunFrac[i] = (uint8_t)(q - (o << 8));
    }
  }
  int x0 = bx + sunOff[tx], x1 = x0 + 1;
  int z0 = bz + sunOff[tz], z1 = z0 + 1;
  if (x0 < 0) x0 = 0; else if (x0 >= MAPW) x0 = MAPW - 1;
  if (x1 < 0) x1 = 0; else if (x1 >= MAPW) x1 = MAPW - 1;
  if (z0 < 0) z0 = 0; else if (z0 >= MAPH) z0 = MAPH - 1;
  if (z1 < 0) z1 = 0; else if (z1 >= MAPH) z1 = MAPH - 1;
  int fx = sunFrac[tx], fz = sunFrac[tz];
  int c00 = lightMap[z0 * MAPW + x0], c10 = lightMap[z0 * MAPW + x1];
  int c01 = lightMap[z1 * MAPW + x0], c11 = lightMap[z1 * MAPW + x1];
  int r0 = (c00 * (256 - fx) + c10 * fx) >> 8;
  int r1 = (c01 * (256 - fx) + c11 * fx) >> 8;
  return (r0 * (256 - fz) + r1 * fz) >> 8;
}

// 光照着色：亮处接近原色，阴影偏冷蓝（天空漫反射），而不是简单压暗
static inline uint16_t shade565(uint16_t c, int lv) {
  if (lv >= 255) return c;
  if (lv < 0) lv = 0;
  int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
  int mr = 158 + ((lv * 97) >> 8);
  int mg = 178 + ((lv * 77) >> 8);
  int mb = 214 + ((lv * 41) >> 8);
  r = (r * mr + 128) >> 8;
  g = (g * mg + 128) >> 8;
  b = (b * mb + 128) >> 8;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

// 地形投影 + 四邻格环境遮蔽，岩浆/萤石自发光
static void updateLightMap() {
  if (!lightDirty) return;
  lightDirty = false;
  static const int aoDx[4] = {1, -1, 0, 0};
  static const int aoDz[4] = {0, 0, 1, -1};
  for (int z = 0; z < MAPH; z++) {
    for (int x = 0; x < MAPW; x++) {
      int id = z * MAPW + x;
      uint8_t bt = topmap[id];
      if (bt == B_LAVA || bt == B_GLOWSTONE) { lightMap[id] = 255; continue; }
      int h = hmap[id];
      float occ = 0.0f;
      for (float s = 0.4f; s < 16.0f; s += 0.4f) {
        int nx = (int)floorf((float)x + 0.5f + 0.78f * s);
        int nz = (int)floorf((float)z + 0.5f + 0.62f * s);
        if (nx >= MAPW || nz >= MAPH) break;
        int nh = hmap[nz * MAPW + nx];
        float pen = (float)nh - ((float)h + 0.577f * s);
        if (pen > 0.0f) {
          float w = pen * (1.0f - s * 0.04f);
          if (w > occ) occ = w;
        }
      }
      int lm = 255 - (int)(occ * 160.0f);
      int ao = 0;
      for (int k = 0; k < 4; k++) {
        int nx = x + aoDx[k], nz = z + aoDz[k];
        if (nx < 0 || nx >= MAPW || nz < 0 || nz >= MAPH) continue;
        if (hmap[nz * MAPW + nx] > h) ao += 10;
      }
      lm -= ao;
      if (lm < 0) lm = 0; else if (lm > 255) lm = 255;
      lightMap[id] = (uint8_t)lm;
    }
  }
}

// 太阳在屏幕上的位置（天空打底、精确射线漏空处共用）
static int sunCx = 0, sunCy = 0;
static bool sunOn = false;
static const int SUN_R = 54, SUN_R2 = SUN_R * SUN_R;

static void projectSun(float fwdX, float fwdZ, float sp, float cp) {
  float rx = -fwdZ, rz = fwdX;
  float ux = -fwdX * sp, uy = cp, uz = -fwdZ * sp;
  float fx = fwdX * cp, fy = sp, fz = fwdZ * cp;
  float xc = SUN_X * rx + SUN_Z * rz;
  float yc = SUN_X * ux + SUN_Y * uy + SUN_Z * uz;
  float zc = SUN_X * fx + SUN_Y * fy + SUN_Z * fz;
  sunOn = (zc > 0.08f);
  if (!sunOn) return;
  sunCx = (int)(RW * 0.5f + FOCAL * xc / zc);
  sunCy = (int)(RH * 0.5f - FOCAL * yc / zc);
}

// 给单个天空像素叠加太阳光晕
static inline uint16_t sunSkyPx(uint16_t c, int x, int y) {
  if (!sunOn) return c;
  int dx = x - sunCx, dy = y - sunCy;
  int d2 = dx * dx + dy * dy;
  if (d2 >= SUN_R2) return c;
  int a;
  if (d2 < 49) a = 255;
  else { int h = SUN_R2 - d2; a = (h * 5) >> 7; if (a > 160) a = 160; }
  int r = ((c >> 11) & 31) + ((31 * a) >> 8);
  int g = ((c >> 5) & 63) + ((60 * a) >> 8);
  int b = (c & 31) + ((26 * a) >> 8);
  if (r > 31) r = 31; if (g > 63) g = 63; if (b > 31) b = 31;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

static void drawSunGlow() {
  if (!sunOn) return;
  int x0 = sunCx - SUN_R; if (x0 < 0) x0 = 0;
  int x1 = sunCx + SUN_R; if (x1 >= RW) x1 = RW - 1;
  int y0 = sunCy - SUN_R; if (y0 < 0) y0 = 0;
  int y1 = sunCy + SUN_R; if (y1 >= RH) y1 = RH - 1;
  for (int y = y0; y <= y1; y++) {
    uint16_t *row = fb + y * RW;
    for (int x = x0; x <= x1; x++) row[x] = sunSkyPx(row[x], x, y);
  }
}
// ---------------- 动物渲染（真 3D 方块模型） ----------------
// 从眼睛到动物目标点做高度图射线检测，被山或墙挡住就整只不画
static bool animalVisible(float ax, float ay, float az, float camX, float camY, float camZ) {
  float dx = ax - camX, dz = az - camZ;
  float dist = sqrtf(dx * dx + dz * dz);
  if (dist < 1.2f) return true;
  int steps = (int)(dist * 2.5f);
  if (steps < 4) steps = 4; else if (steps > 48) steps = 48;
  for (int i = 1; i < steps; i++) {
    float k = (float)i / (float)steps;
    int ix = (int)floorf(camX + dx * k), iz = (int)floorf(camZ + dz * k);
    if (ix < 0 || ix >= MAPW || iz < 0 || iz >= MAPH) continue;
    float ry = camY + (ay - camY) * k;
    if ((float)hmap[iz * MAPW + ix] > ry + 0.15f) return false;
  }
  return true;
}

static inline bool anProj(const AnCam &c, float wx, float wy, float wz, int &sx, int &sy) {
  float dx = wx - c.camX, dy = wy - c.camY, dz = wz - c.camZ;
  float zc = dx * c.fwdX * c.cp + dy * c.sp + dz * c.fwdZ * c.cp;
  if (zc < 0.18f) return false;
  float xc = dx * c.rx + dz * c.rz;
  float yc = dx * (-c.fwdX * c.sp) + dy * c.cp + dz * (-c.fwdZ * c.sp);
  sx = (int)(RW * 0.5f + FOCAL * xc / zc);
  sy = (int)(RH * 0.5f - FOCAL * yc / zc);
  return true;
}

// 扫描线填充凸四边形
static void fillQuad(const int *xs, const int *ys, uint16_t col) {
  int minY = ys[0], maxY = ys[0];
  for (int i = 1; i < 4; i++) {
    if (ys[i] < minY) minY = ys[i];
    if (ys[i] > maxY) maxY = ys[i];
  }
  if (minY < 0) minY = 0;
  if (maxY >= RH) maxY = RH - 1;
  for (int y = minY; y <= maxY; y++) {
    int xl = 32767, xr = -32768;
    for (int i = 0; i < 4; i++) {
      int j = (i + 1) & 3;
      int y1 = ys[i], y2 = ys[j];
      if (y1 == y2) continue;
      int lo = (y1 < y2) ? y1 : y2, hi = (y1 < y2) ? y2 : y1;
      if (y < lo || y >= hi) continue;
      int x = xs[i] + (int)((int64_t)(xs[j] - xs[i]) * (y - y1) / (y2 - y1));
      if (x < xl) xl = x;
      if (x > xr) xr = x;
    }
    if (xl > xr) continue;
    if (xl < 0) xl = 0;
    if (xr >= RW) xr = RW - 1;
    uint16_t *row = fb + y * RW;
    for (int x = xl; x <= xr; x++) row[x] = col;
  }
}

static void drawAnBox(const AnCam &c, const AnBox &b, float fdirX, float fdirZ, float baseY,
                      float anX, float anZ, int cellLm, float wfog) {
  float rtx = -c.fwdZ, rtz = c.fwdX;
  float wcx = anX + fdirX * b.cf + rtx * b.cr;
  float wcz = anZ + fdirZ * b.cf + rtz * b.cr;
  float wcy = baseY + b.cy;
  int sx[8], sy[8];
  bool ok = true;
  for (int i = 0; i < 8 && ok; i++) {
    float a = (i & 1) ? b.hf : -b.hf;
    float bb = (i & 2) ? b.hr : -b.hr;
    float cc = (i & 4) ? b.hh : -b.hh;
    float wx = wcx + fdirX * a + rtx * bb;
    float wz = wcz + fdirZ * a + rtz * bb;
    float wy = wcy + cc;
    if (!anProj(c, wx, wy, wz, sx[i], sy[i])) { ok = false; break; }
  }
  if (!ok) return;
  static const uint8_t faceIdx[6][4] = {
    {1, 3, 7, 5}, {0, 4, 6, 2}, {2, 6, 7, 3},
    {0, 1, 5, 4}, {4, 5, 7, 6}, {0, 2, 3, 1}
  };
  static const int8_t faceN[6][3] = {
    {1, 0, 0}, {-1, 0, 0}, {0, 1, 0},
    {0, -1, 0}, {0, 0, 1}, {0, 0, -1}
  };
  for (int f = 0; f < 6; f++) {
    float nf = faceN[f][0], nr = faceN[f][1], ny = faceN[f][2];
    float nx = fdirX * nf + rtx * nr;
    float nz = fdirZ * nf + rtz * nr;
    float ext = (nf != 0.0f) ? b.hf : ((nr != 0.0f) ? b.hr : b.hh);
    float fcx = wcx + nx * ext, fcy = wcy + ny * ext, fcz = wcz + nz * ext;
    float vx = c.camX - fcx, vy = c.camY - fcy, vz = c.camZ - fcz;
    if (nx * vx + ny * vy + nz * vz <= 0.0f) continue;
    int dot = (int)((nx * SUN_X + ny * SUN_Y + nz * SUN_Z) * 256.0f);
    if (dot < 0) dot = 0; else if (dot > 256) dot = 256;
    int lv = 92 + ((dot * 200) >> 8);
    int lsh = 140 + ((cellLm * 115) >> 8);
    lv = (lv * lsh) >> 8;
    uint16_t col = shade565(b.col, lv);
    if (wfog < 254.5f) col = fogMix(col, wfog);
    int xs[4], ys[4];
    for (int k = 0; k < 4; k++) { xs[k] = sx[faceIdx[f][k]]; ys[k] = sy[faceIdx[f][k]]; }
    fillQuad(xs, ys, col);
  }
}

static inline uint16_t hurt565(uint16_t c) {
  int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
  r += 10; if (r > 31) r = 31;
  g >>= 1; b >>= 1;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

static void renderAnimals(float camX, float camY, float camZ, float fwdX, float fwdZ, float sp, float cp) {
  AnCam c = {camX, camY, camZ, fwdX, fwdZ, sp, cp, -fwdZ, fwdX};
  // 动物按远到近排序
  int order[MAX_ANIMALS], cnt = 0;
  float depths[MAX_ANIMALS];
  for (int i = 0; i < MAX_ANIMALS; i++) {
    if (!animals[i].alive) continue;
    float dx = animals[i].x - camX, dz = animals[i].z - camZ;
    float d = dx * fwdX + dz * fwdZ;
    if (d < 0.3f || d > MAXDIST + 4.0f) continue;
    order[cnt] = i; depths[cnt] = d; cnt++;
  }
  for (int i = 1; i < cnt; i++) {
    int oi = order[i]; float di = depths[i]; int j = i - 1;
    while (j >= 0 && depths[j] < di) { order[j + 1] = order[j]; depths[j + 1] = depths[j]; j--; }
    order[j + 1] = oi; depths[j + 1] = di;
  }

  for (int oi = 0; oi < cnt; oi++) {
    const Animal &an = animals[order[oi]];
    int ix = (int)floorf(an.x), iz = (int)floorf(an.z);
    if (ix < 0 || ix >= MAPW || iz < 0 || iz >= MAPH) continue;
    int cell = iz * MAPW + ix;
    float baseY = (float)hmap[cell];
    float fdirX = cosf(an.dir), fdirZ = sinf(an.dir);
    if (!animalVisible(an.x, baseY + 0.55f, an.z, camX, camY, camZ)) continue;
    float dx = an.x - camX, dz = an.z - camZ;
    float wfog = 256.0f - (sqrtf(dx * dx + dz * dz) - 7.0f) * 20.0f;
    if (wfog < 0.0f) wfog = 0.0f;
    int lm = lightMap[cell];
    bool hurt = (int32_t)(an.hitFlash - millis()) > 0;

    AnBox bx[14];
    int n = 0;
    auto add = [&](float cf, float cr, float cy, float hf, float hr, float hh, uint16_t col) {
      if (n >= 14) return;
      AnBox &b = bx[n++];
      b.cf = cf; b.cr = cr; b.cy = cy; b.hf = hf; b.hr = hr; b.hh = hh;
      b.col = hurt ? hurt565(col) : col;
      float rtx = -fwdZ, rtz = fwdX;
      float wx = an.x + fdirX * cf + rtx * cr;
      float wz = an.z + fdirZ * cf + rtz * cr;
      b.depth = (wx - camX) * fwdX * cp + ((baseY + cy) - camY) * sp + (wz - camZ) * fwdZ * cp;
    };

    if (an.kind == AN_PIG) {
      uint16_t body = rgb565(238, 152, 164), head = rgb565(250, 184, 196), dark = rgb565(204, 118, 134);
      uint16_t snout = rgb565(214, 118, 138), leg = rgb565(202, 124, 138);
      for (int sx = -1; sx <= 1; sx += 2)
        for (int sz = -1; sz <= 1; sz += 2)
          add(0.26f * sx, 0.17f * sz, 0.15f, 0.06f, 0.06f, 0.15f, leg);
      add(0, 0, 0.40f, 0.42f, 0.23f, 0.18f, body);
      add(0.47f, 0, 0.47f, 0.21f, 0.19f, 0.17f, head);
      add(0.70f, 0, 0.42f, 0.05f, 0.11f, 0.075f, snout);
      add(0.41f, 0.13f, 0.67f, 0.05f, 0.05f, 0.06f, dark);
      add(0.41f, -0.13f, 0.67f, 0.05f, 0.05f, 0.06f, dark);
    } else if (an.kind == AN_SHEEP) {
      uint16_t wool = rgb565(244, 242, 236), face = rgb565(78, 68, 62), ear = rgb565(66, 58, 54);
      uint16_t leg = rgb565(92, 82, 76);
      for (int sx = -1; sx <= 1; sx += 2)
        for (int sz = -1; sz <= 1; sz += 2)
          add(0.25f * sx, 0.15f * sz, 0.17f, 0.055f, 0.055f, 0.17f, leg);
      add(0, 0, 0.50f, 0.40f, 0.26f, 0.21f, wool);
      add(0.46f, 0, 0.55f, 0.17f, 0.15f, 0.16f, face);
      add(0.40f, 0, 0.73f, 0.13f, 0.16f, 0.055f, wool);
      add(0.42f, 0.20f, 0.58f, 0.04f, 0.05f, 0.04f, ear);
      add(0.42f, -0.20f, 0.58f, 0.04f, 0.05f, 0.04f, ear);
    } else if (an.kind == AN_COW) {
      uint16_t brown = rgb565(128, 86, 58), white = rgb565(242, 238, 230);
      uint16_t head = rgb565(238, 228, 214), muzzle = rgb565(212, 168, 158);
      uint16_t horn = rgb565(216, 210, 192), leg = rgb565(84, 56, 40);
      for (int sx = -1; sx <= 1; sx += 2)
        for (int sz = -1; sz <= 1; sz += 2)
          add(0.32f * sx, 0.19f * sz, 0.22f, 0.07f, 0.07f, 0.22f, leg);
      add(0, 0, 0.60f, 0.47f, 0.25f, 0.23f, brown);
      add(-0.12f, 0.255f, 0.64f, 0.15f, 0.025f, 0.11f, white);
      add(-0.12f, -0.255f, 0.64f, 0.15f, 0.025f, 0.11f, white);
      add(0.12f, 0.255f, 0.52f, 0.09f, 0.025f, 0.08f, white);
      add(0.12f, -0.255f, 0.52f, 0.09f, 0.025f, 0.08f, white);
      add(0.54f, 0, 0.68f, 0.19f, 0.17f, 0.17f, head);
      add(0.74f, 0, 0.62f, 0.05f, 0.11f, 0.08f, muzzle);
      add(0.48f, 0.16f, 0.89f, 0.05f, 0.045f, 0.08f, horn);
      add(0.48f, -0.16f, 0.89f, 0.05f, 0.045f, 0.08f, horn);
      add(0.48f, 0.20f, 0.74f, 0.04f, 0.04f, 0.035f, brown);
      add(0.48f, -0.20f, 0.74f, 0.04f, 0.04f, 0.035f, brown);
    } else {
      uint16_t white = rgb565(246, 244, 236), shade = rgb565(214, 212, 204);
      uint16_t red = rgb565(226, 62, 54), beak = rgb565(244, 186, 48), leg = rgb565(232, 168, 40);
      add(0, 0.09f, 0.10f, 0.03f, 0.03f, 0.10f, leg);
      add(0, -0.09f, 0.10f, 0.03f, 0.03f, 0.10f, leg);
      add(0, 0, 0.29f, 0.25f, 0.19f, 0.16f, white);
      add(0, 0.195f, 0.30f, 0.18f, 0.02f, 0.11f, shade);
      add(0, -0.195f, 0.30f, 0.18f, 0.02f, 0.11f, shade);
      add(0.23f, 0, 0.46f, 0.12f, 0.10f, 0.12f, white);
      add(0.37f, 0, 0.45f, 0.055f, 0.045f, 0.035f, beak);
      add(0.21f, 0, 0.61f, 0.08f, 0.028f, 0.035f, red);
      add(-0.27f, 0, 0.38f, 0.07f, 0.09f, 0.11f, shade);
    }

    // 同一只动物的方块由远到近画，保证遮挡关系
    for (int i = 1; i < n; i++) {
      AnBox k = bx[i]; int j = i - 1;
      while (j >= 0 && bx[j].depth < k.depth) { bx[j + 1] = bx[j]; j--; }
      bx[j + 1] = k;
    }
    for (int i = 0; i < n; i++) drawAnBox(c, bx[i], fdirX, fdirZ, baseY, an.x, an.z, lm, wfog);
  }
}

static float pKt[RH], pMw[RH];   // 每帧预计算的反投影系数（顶面距离 / 墙面高度）
static uint16_t rowSky[RH];
static float lastSkyPitch = -99.0f;

static inline uint16_t blend565(uint16_t dst, uint16_t src, int a);
static void renderWorld() {
  updateLightMap();
  float sp = sinf(pitchRad), cp = cosf(pitchRad);
  bool skyDirty = (fabsf(pitchRad - lastSkyPitch) > 0.0005f);
  for (int py = 0; py < RH; py++) {
    float s = (RH * 0.5f - ((float)py + 0.5f)) / FOCAL;
    float denT = s * cp + sp;
    pKt[py] = (fabsf(denT) > 1e-3f) ? (s * sp - cp) / denT : 0.0f;
    float denW = cp - s * sp;
    pMw[py] = (fabsf(denW) > 1e-3f) ? (s * cp + sp) / denW : 0.0f;
    if (skyDirty) {
      // 按该行像素的仰角画天空渐变：地平线浅蓝 → 天顶深蓝
      // 用 atan2 求仰角，并夹到 [0, 90°]：越过天顶的像素保持天顶蓝，不能变成负角度
      float vUp = sp + s * cp;
      float hFwd = cp - s * sp;
      float el;
      if (vUp <= 0.0f) el = 0.0f;
      else if (hFwd <= 1e-3f) el = 1.5708f;
      else el = atanf(vUp / hFwd);
      float k = el / 1.35f;
      if (k < 0) k = 0; else if (k > 1) k = 1;
      k = k * (2.0f - k);
      rowSky[py] = rgb565((int)(198 + (54 - 198) * k), (int)(218 + (116 - 218) * k), (int)(238 + (198 - 238) * k));
    }
  }
  lastSkyPitch = pitchRad;
  // 天空打底
  for (int py = 0; py < RH; py++) {
    uint16_t s = rowSky[py];
    uint32_t ss = ((uint32_t)s << 16) | s;
    uint32_t *p = (uint32_t *)(fb + py * RW);
    for (int x = 0; x < RW / 2; x++) p[x] = ss;
  }

  float camX = px, camZ = pz, camY = camEyeY;
  float fwdX = cosf(yaw), fwdZ = sinf(yaw);
  projectSun(fwdX, fwdZ, sp, cp);
  drawSunGlow();
  float planeX = -fwdZ * TAN_HALF, planeZ = fwdX * TAN_HALF;
  int startX = (int)floorf(camX), startZ = (int)floorf(camZ);
  // 前向列 DDA 的横向比例固定为 a=1，俯视时 a=cp-sy*sp<1 会横向压缩（越低头越严重），
  // 所以 a=1 分界行以下全部改用逐像素精确射线
  int yEnd = RH;   // 前向 DDA 只画 [yLo, yEnd)，精确射线画其余行
  int yLo = 0;
  if (sp < -1e-4f) {
    float syA = (cp - 1.0f) / sp;
    int yA = (int)floorf(RH * 0.5f - syA * FOCAL) + 1;
    if (yA < 0) yA = 0; else if (yA > RH) yA = RH;
    yEnd = yA;
  } else if (sp > 1e-4f) {
    // 大幅抬头时屏幕上方 a=cp-sy*sp 会变负（射线越过天顶朝后），前向 DDA 只能指向正前方会漏出天空，
    // 这部分行改用向上的精确射线
    // 抬头超过约 46° 时上方会逐渐越过天顶（a<1），为避免下半屏前向渲染与上半屏错位，整屏改用向上精确射线；
    // 小幅抬头仍走前向渲染保持流畅
    const float AUP = (pitchRad > 0.8f) ? 1.0f : 0.15f;
    float syB = (cp - AUP) / sp;
    int yB = (int)floorf(RH * 0.5f - syB * FOCAL) + 1;
    if (yB < 0) yB = 0; else if (yB > RH) yB = RH;
    yLo = yB;
  }

  if (yEnd > yLo)
  for (int c = 0; c < RW; c++) {
    float u = ((float)c + 0.5f) / RW * 2.0f - 1.0f;
    float dirX = fwdX + planeX * u;
    float dirZ = fwdZ + planeZ * u;

    int mapX = startX, mapZ = startZ;
    int stepX, stepZ;
    float tDeltaX, tDeltaZ, tMaxX, tMaxZ;
    if (dirX > 1e-5f) { stepX = 1; tDeltaX = 1.0f / dirX; tMaxX = ((float)(mapX + 1) - camX) / dirX; }
    else if (dirX < -1e-5f) { stepX = -1; tDeltaX = -1.0f / dirX; tMaxX = ((float)mapX - camX) / dirX; }
    else { stepX = 0; tDeltaX = 1e9f; tMaxX = 1e9f; }
    if (dirZ > 1e-5f) { stepZ = 1; tDeltaZ = 1.0f / dirZ; tMaxZ = ((float)(mapZ + 1) - camZ) / dirZ; }
    else if (dirZ < -1e-5f) { stepZ = -1; tDeltaZ = -1.0f / dirZ; tMaxZ = ((float)mapZ - camZ) / dirZ; }
    else { stepZ = 0; tDeltaZ = 1e9f; tMaxZ = 1e9f; }

    float tNear = 0.0f;
    int curX = mapX, curZ = mapZ;
    int curId = mapZ * MAPW + mapX;
    int prevH = 0;
    char entryAxis = 0;
    bool first = true;
    int yBuf = yEnd;
    int topMin = RH;   // 本列已实际写入的最上一行，用于更新遮挡线

    for (int it = 0; it < 96 && yBuf > yLo; it++) {
      bool xSide = tMaxX < tMaxZ;
      float tFar = xSide ? tMaxX : tMaxZ;
      if (tNear > MAXDIST) break;
      if (curX < 0 || curX >= MAPW || curZ < 0 || curZ >= MAPH) break;
      int id = curId;
      int h = hmap[id];
      uint8_t bt = topmap[id];
      float tMid = 0.5f * (tNear + tFar);
      float wfog = 256.0f - (tMid - 7.0f) * 20.0f;

      if (h > 0) {
        bool noFog = (wfog >= 254.5f);
        // 顶面（相机高于该面才可见）
        if (camY > (float)h) {
          float ch = camY - (float)h;
          float yUp = -ch;
          float tA = tNear, tB = tFar;
          float dB = tB * cp + yUp * sp;
          if (dB > 0.05f) {
            if (tA * cp + yUp * sp <= 0.05f) tA = (0.05f - yUp * sp) / cp;
            float rA, rB;
            if (projRow(tA, yUp, cp, sp, rA) && projRow(tB, yUp, cp, sp, rB)) {
              float lo = fminf(rA, rB), hi = fmaxf(rA, rB);
              // 上下各多画 1 行，盖住相邻格子浮点舍入产生的缝隙
              int ys = (int)ceilf(lo - 0.5f) - 1; if (ys < yLo) ys = yLo;
              int ye = (int)floorf(hi - 0.5f) + 2;
              if (ye > RH) ye = RH;
              if (ye > yBuf) ye = yBuf;
              if (ys < ye) {
                if (ys < topMin) topMin = ys;
                const uint16_t *tb = (bt == B_TNT && tntLitMap[id] && tntFlashOn) ? tntHotTop : texTop + bt * 256;
                float dx16 = dirX * 16.0f, dz16 = dirZ * 16.0f;
                float cx16 = camX * 16.0f, cz16 = camZ * 16.0f;
                uint16_t *fbcol = fb + ys * RW + c;
                int animV = (bt == B_WATER || bt == B_LAVA) ? fluidAnim : 0;
                if (noFog) {
                  for (int py = ys; py < ye; py++, fbcol += RW) {
                    float tHit = ch * pKt[py];
                    if (tHit < 0.02f) continue;
                    int ui = ((int)(cx16 + dx16 * tHit)) & 15;
                    int tz = ((int)(cz16 + dz16 * tHit)) & 15;
                    int vi = (tz + animV) & 15;
                    uint16_t px = tb[(vi << 4) | ui];
                    int lv = sunAtTexel(curX, curZ, ui, tz);
                    if (lv < 255) px = shade565(px, lv);
                    *fbcol = px;
                  }
                } else {
                  for (int py = ys; py < ye; py++, fbcol += RW) {
                    float tHit = ch * pKt[py];
                    if (tHit < 0.02f) continue;
                    int ui = ((int)(cx16 + dx16 * tHit)) & 15;
                    int tz = ((int)(cz16 + dz16 * tHit)) & 15;
                    int vi = (tz + animV) & 15;
                    uint16_t px = tb[(vi << 4) | ui];
                    int lv = sunAtTexel(curX, curZ, ui, tz);
                    if (lv < 255) px = shade565(px, lv);
                    *fbcol = fogMix(px, wfog);
                  }
                }
              }
            }
          }
        }
        // 正面墙（进入该列时露出的立方体侧面）
        if (!first && h > prevH) {
          float y0 = (float)h - camY, y1 = (float)prevH - camY;
          float d0 = tNear * cp + y0 * sp, d1 = tNear * cp + y1 * sp;
          // 贴近墙时墙顶边可能落入近裁剪面：把被裁掉的端点压到深度=0.05 的平面上，不能整面墙跳过（否则漏出天空缝）
          if (d0 <= 0.05f) {
            if (d1 <= 0.05f || fabsf(sp) < 1e-6f) goto skipWall;
            y0 = (0.05f - tNear * cp) / sp; d0 = 0.05f;
          }
          if (d1 <= 0.05f) {
            y1 = (0.05f - tNear * cp) / sp; d1 = 0.05f;
          }
          {
            float rTop = RH * 0.5f - FOCAL * (-tNear * sp + y0 * cp) / d0;
            float rBot = RH * 0.5f - FOCAL * (-tNear * sp + y1 * cp) / d1;
            float lo = fminf(rTop, rBot), hi = fmaxf(rTop, rBot);
            int ys = (int)ceilf(lo - 0.5f) - 1; if (ys < yLo) ys = yLo;
            int ye = (int)floorf(hi - 0.5f) + 2;
            if (ye > RH) ye = RH;
            if (ye > yBuf) ye = yBuf;
            if (ys < ye) {
              if (ys < topMin) topMin = ys;
              int ui;
              if (entryAxis == 'x') {
                float wz = camZ + dirZ * tNear;
                ui = ((int)((wz - floorf(wz)) * 16.0f)) & 15;
              } else {
                float wx = camX + dirX * tNear;
                ui = ((int)((wx - floorf(wx)) * 16.0f)) & 15;
              }
              bool litFace = (entryAxis == 'x') ? (stepX < 0) : (stepZ < 0);
              const uint16_t *ts = litFace ? texSideX : texSideZ;
              const uint16_t *hotS = litFace ? tntHotSideX : tntHotSideZ;
              bool litTnt = (bt == B_TNT && tntLitMap[id] && tntFlashOn);
              int lmS = lightMap[id];
              int sv = litFace ? (160 + ((lmS * 75) >> 8)) : (95 + ((lmS * 45) >> 8));
              int subBlk = (bt == B_SAND) ? B_SAND : B_DIRT;
              for (int py = ys; py < ye; py++) {
                float yUp = tNear * pMw[py];
                if (tNear * cp + yUp * sp <= 0.05f) continue;
                float dy = (float)h - (camY + yUp);
                if (dy < 0) dy = 0;
                const uint16_t *tbase;
                int vi;
                if (dy < 1.0f) { tbase = litTnt ? hotS : (ts + bt * 256); vi = (int)(dy * 16.0f); }
                else if (dy < 2.0f) { tbase = ts + subBlk * 256; vi = (int)((dy - 1.0f) * 16.0f); }
                else { tbase = ts + B_STONE * 256; vi = (int)((dy - 2.0f) * 16.0f); }
                if (vi < 0) vi = 0; else if (vi > 15) vi = 15;
                uint16_t tc = tbase[vi * 16 + ui];
                if (!litTnt) tc = shade565(tc, sv);
                fb[py * RW + c] = noFog ? tc : fogMix(tc, wfog);
              }
            }
          }
        }
        skipWall: ;
      }
      if (topMin < yBuf) yBuf = topMin;

      prevH = h;
      if (xSide) { curX += stepX; tMaxX += tDeltaX; curId += stepX; entryAxis = 'x'; }
      else { curZ += stepZ; tMaxZ += tDeltaZ; curId += stepZ * MAPW; entryAxis = 'z'; }
      tNear = tFar;
      first = false;
    }

    }

  // 低头模式：每 2 列跑 DDA，奇数列用同一交点重算纹理坐标（清晰且不拉伸）
  if (yEnd < RH) {
    float sx0 = (0.5f - RW * 0.5f) / FOCAL;
    float dsx = 2.0f / FOCAL;
    float stepDx = -dsx * fwdZ, stepDz = dsx * fwdX;
    float halfDx = stepDx * 0.5f, halfDz = stepDz * 0.5f;
    float camX16 = camX * 16.0f, camZ16 = camZ * 16.0f;
    float camYl = camY;
    for (int py = yEnd; py < RH; py++) {
      float sy = (RH * 0.5f - ((float)py + 0.5f)) / FOCAL;
      float dyv = sp + sy * cp;
      uint16_t *rowp = fb + py * RW;
      if (dyv > -1e-3f) continue;
      float invDy = 1.0f / dyv;
      float a = cp - sy * sp;
      float dxh = a * fwdX - sx0 * fwdZ;
      float dzh = a * fwdZ + sx0 * fwdX;
      for (int c = 0; c < RW; c += 2, dxh += stepDx, dzh += stepDz) {
        int ix = startX, iz = startZ;
        int stX, stZ;
        float tdX, tdZ, tmX, tmZ;
        float invDx = fastInv(dxh), invDz = fastInv(dzh);
        if (dxh > 1e-6f) { stX = 1; tdX = invDx; tmX = ((float)(ix + 1) - camX) * invDx; }
        else if (dxh < -1e-6f) { stX = -1; tdX = -invDx; tmX = ((float)ix - camX) * invDx; }
        else { stX = 0; tdX = 1e9f; tmX = 1e9f; }
        if (dzh > 1e-6f) { stZ = 1; tdZ = invDz; tmZ = ((float)(iz + 1) - camZ) * invDz; }
        else if (dzh < -1e-6f) { stZ = -1; tdZ = -invDz; tmZ = ((float)iz - camZ) * invDz; }
        else { stZ = 0; tdZ = 1e9f; tmZ = 1e9f; }
        float tEnter = 0.0f;
        char axis = 'x';
        uint16_t missC = rowSky[py];
        uint16_t tc = missC, tc1 = missC;
        for (int step = 0; step < 22; step++) {
          if (ix < 0 || ix >= MAPW || iz < 0 || iz >= MAPH) break;
          if (tEnter > MAXDIST) break;
          int id2 = iz * MAPW + ix;
          int h = hmap[id2];
          float tExit = (tmX < tmZ) ? tmX : tmZ;
          float ts = ((float)h - camYl) * invDy;
          if (ts <= tExit + 1e-4f) {
            float yAt = camYl + dyv * tEnter;
            if (yAt <= (float)h - 1e-3f) {
              bool litFace = (axis == 'x') ? (dxh < 0.0f) : (dzh < 0.0f);
              const uint16_t *tsArr = litFace ? texSideX : texSideZ;
              uint8_t bt = topmap[id2];
              bool litTnt = (bt == B_TNT && tntLitMap[id2] && tntFlashOn);
              int subBlk = (bt == B_SAND) ? B_SAND : B_DIRT;
              float dy = (float)h - yAt;
              const uint16_t *tbase;
              int vi;
              if (dy < 1.0f) { const uint16_t *hotS = litFace ? tntHotSideX : tntHotSideZ;
                tbase = litTnt ? hotS : (tsArr + bt * 256); vi = (int)(dy * 16.0f); }
              else if (dy < 2.0f) { tbase = tsArr + subBlk * 256; vi = (int)((dy - 1.0f) * 16.0f); }
              else { tbase = tsArr + B_STONE * 256; vi = (int)((dy - 2.0f) * 16.0f); }
              if (vi < 0) vi = 0; else if (vi > 15) vi = 15;
              float wfog = 256.0f - (tEnter - 7.0f) * 20.0f;
              if (axis == 'x') {
                float wz0 = camZ + dzh * tEnter;
                float wz1 = camZ + (dzh + halfDz) * tEnter;
                int ui = ((int)((wz0 - floorf(wz0)) * 16.0f)) & 15;
                int ui1 = ((int)((wz1 - floorf(wz1)) * 16.0f)) & 15;
                tc = tbase[vi * 16 + ui]; tc1 = tbase[vi * 16 + ui1];
              } else {
                float wx0 = camX + dxh * tEnter;
                float wx1 = camX + (dxh + halfDx) * tEnter;
                int ui = ((int)((wx0 - floorf(wx0)) * 16.0f)) & 15;
                int ui1 = ((int)((wx1 - floorf(wx1)) * 16.0f)) & 15;
                tc = tbase[vi * 16 + ui]; tc1 = tbase[vi * 16 + ui1];
              }
              if (!litTnt) {
                int lmS = lightMap[id2];
                int sv = litFace ? (160 + ((lmS * 75) >> 8)) : (95 + ((lmS * 45) >> 8));
                tc = shade565(tc, sv); tc1 = shade565(tc1, sv);
              }
              if (wfog < 254.5f) { tc = fogMix(tc, wfog); tc1 = fogMix(tc1, wfog); }
              break;
            }
            float th = ts;
            uint8_t topBt = topmap[id2];
            const uint16_t *tb = (topBt == B_TNT && tntLitMap[id2] && tntFlashOn) ? tntHotTop : (texTop + topBt * 256);
            int animV = (topBt == B_WATER || topBt == B_LAVA) ? fluidAnim : 0;
            int ui = ((int)(camX16 + dxh * th * 16.0f)) & 15;
            int tz0 = ((int)(camZ16 + dzh * th * 16.0f)) & 15;
            int vi = (tz0 + animV) & 15;
            int ui1 = ((int)(camX16 + (dxh + halfDx) * th * 16.0f)) & 15;
            int tz1 = ((int)(camZ16 + (dzh + halfDz) * th * 16.0f)) & 15;
            int vi1 = (tz1 + animV) & 15;
            tc = tb[vi * 16 + ui]; tc1 = tb[vi1 * 16 + ui1];
            int lm0 = sunAtTexel(ix, iz, ui, tz0);
            int lm1 = sunAtTexel(ix, iz, ui1, tz1);
            if (lm0 < 255) tc = shade565(tc, lm0);
            if (lm1 < 255) tc1 = shade565(tc1, lm1);
            float wfog = 256.0f - (th - 7.0f) * 20.0f;
            if (wfog < 254.5f) { tc = fogMix(tc, wfog); tc1 = fogMix(tc1, wfog); }
            break;
          }
          if (tmX < tmZ) { ix += stX; tEnter = tmX; tmX += tdX; axis = 'x'; }
          else { iz += stZ; tEnter = tmZ; tmZ += tdZ; axis = 'z'; }
        }
        if (tc == missC) { tc = sunSkyPx(missC, c, py); tc1 = sunSkyPx(missC, c + 1, py); }
        rowp[c] = tc;
        rowp[c + 1] = tc1;
      }
    }
  }

  // 大幅抬头：屏幕上方用向上精确射线（同样每 2 列 DDA，奇数列补纹理）
  if (yLo > 0) {
    float sx0 = (0.5f - RW * 0.5f) / FOCAL;
    float dsx = 2.0f / FOCAL;
    float stepDx = -dsx * fwdZ, stepDz = dsx * fwdX;
    float halfDx = stepDx * 0.5f, halfDz = stepDz * 0.5f;
    float camX16 = camX * 16.0f, camZ16 = camZ * 16.0f;
    for (int py = 0; py < yLo; py++) {
      float sy = (RH * 0.5f - ((float)py + 0.5f)) / FOCAL;
      float dyv = sp + sy * cp;
      if (dyv < 1e-3f) continue;
      float invDy = 1.0f / dyv;
      float a = cp - sy * sp;
      float dxh = a * fwdX - sx0 * fwdZ;
      float dzh = a * fwdZ + sx0 * fwdX;
      uint16_t *rowp = fb + py * RW;
      uint16_t skyC = rowSky[py];
      for (int c = 0; c < RW; c += 2, dxh += stepDx, dzh += stepDz) {
        int ix = startX, iz = startZ;
        int stX, stZ;
        float tdX, tdZ, tmX, tmZ;
        float invDx = fastInv(dxh), invDz = fastInv(dzh);
        if (dxh > 1e-6f) { stX = 1; tdX = invDx; tmX = ((float)(ix + 1) - camX) * invDx; }
        else if (dxh < -1e-6f) { stX = -1; tdX = -invDx; tmX = ((float)ix - camX) * invDx; }
        else { stX = 0; tdX = 1e9f; tmX = 1e9f; }
        if (dzh > 1e-6f) { stZ = 1; tdZ = invDz; tmZ = ((float)(iz + 1) - camZ) * invDz; }
        else if (dzh < -1e-6f) { stZ = -1; tdZ = -invDz; tmZ = ((float)iz - camZ) * invDz; }
        else { stZ = 0; tdZ = 1e9f; tmZ = 1e9f; }
        float tEnter = 0.0f;
        char axis = 'x';
        uint16_t tc = skyC, tc1 = skyC;
        for (int step = 0; step < 16; step++) {
          if (ix < 0 || ix >= MAPW || iz < 0 || iz >= MAPH) break;
          if (tEnter > MAXDIST) break;
          if (camY + dyv * tEnter > (float)MAXH) break;
          int id2 = iz * MAPW + ix;
          int h = hmap[id2];
          float yAt = camY + dyv * tEnter;
          if (yAt <= (float)h - 1e-3f && tEnter > 1e-3f) {
            bool litFace = (axis == 'x') ? (dxh < 0.0f) : (dzh < 0.0f);
            const uint16_t *tsArr = litFace ? texSideX : texSideZ;
            uint8_t bt = topmap[id2];
            bool litTnt = (bt == B_TNT && tntLitMap[id2] && tntFlashOn);
            int subBlk = (bt == B_SAND) ? B_SAND : B_DIRT;
            float dy = (float)h - yAt;
            const uint16_t *tbase;
            int vi;
            if (dy < 1.0f) { const uint16_t *hotS = litFace ? tntHotSideX : tntHotSideZ;
                tbase = litTnt ? hotS : (tsArr + bt * 256); vi = (int)(dy * 16.0f); }
            else if (dy < 2.0f) { tbase = tsArr + subBlk * 256; vi = (int)((dy - 1.0f) * 16.0f); }
            else { tbase = tsArr + B_STONE * 256; vi = (int)((dy - 2.0f) * 16.0f); }
            if (vi < 0) vi = 0; else if (vi > 15) vi = 15;
            float wfog = 256.0f - (tEnter - 7.0f) * 20.0f;
            if (axis == 'x') {
              float wz0 = camZ + dzh * tEnter;
              float wz1 = camZ + (dzh + halfDz) * tEnter;
              int ui = ((int)((wz0 - floorf(wz0)) * 16.0f)) & 15;
              int ui1 = ((int)((wz1 - floorf(wz1)) * 16.0f)) & 15;
              tc = tbase[vi * 16 + ui]; tc1 = tbase[vi * 16 + ui1];
            } else {
              float wx0 = camX + dxh * tEnter;
              float wx1 = camX + (dxh + halfDx) * tEnter;
              int ui = ((int)((wx0 - floorf(wx0)) * 16.0f)) & 15;
              int ui1 = ((int)((wx1 - floorf(wx1)) * 16.0f)) & 15;
              tc = tbase[vi * 16 + ui]; tc1 = tbase[vi * 16 + ui1];
            }
            if (!litTnt) {
              int lmS = lightMap[id2];
              int sv = litFace ? (160 + ((lmS * 75) >> 8)) : (95 + ((lmS * 45) >> 8));
              tc = shade565(tc, sv); tc1 = shade565(tc1, sv);
            }
            if (wfog < 254.5f) { tc = fogMix(tc, wfog); tc1 = fogMix(tc1, wfog); }
            break;
          }
          if (tmX < tmZ) { ix += stX; tEnter = tmX; tmX += tdX; axis = 'x'; }
          else { iz += stZ; tEnter = tmZ; tmZ += tdZ; axis = 'z'; }
        }
        if (tc == skyC) { tc = sunSkyPx(skyC, c, py); tc1 = sunSkyPx(skyC, c + 1, py); }
        rowp[c] = tc;
        rowp[c + 1] = tc1;
      }
    }
  }
  renderAnimals(camX, camY, camZ, fwdX, fwdZ, sp, cp);
}
// ---------------- 界面绘制 ----------------
static inline uint16_t blend565(uint16_t dst, uint16_t src, int a) {
  int ia = 255 - a;
  int r = (((dst >> 11) & 31) * ia + ((src >> 11) & 31) * a) / 255;
  int g = (((dst >> 5) & 63) * ia + ((src >> 5) & 63) * a) / 255;
  int b = ((dst & 31) * ia + (src & 31) * a) / 255;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

static void fbCircle(int cx, int cy, int r, uint16_t col, int alpha) {
  for (int dy = -r; dy <= r; dy++) {
    int y = cy + dy;
    if (y < 0 || y >= RH) continue;
    for (int dx = -r; dx <= r; dx++) {
      int x = cx + dx;
      if (x < 0 || x >= RW) continue;
      int d2 = dx * dx + dy * dy;
      if (d2 <= r * r) {
        if (alpha >= 255) fb[y * RW + x] = col;
        else if (d2 >= (r - 1) * (r - 1) || alpha < 200) fb[y * RW + x] = blend565(fb[y * RW + x], col, alpha);
      }
    }
  }
}
static void fbCircleRing(int cx, int cy, int r, int th, uint16_t col, int alpha) {
  for (int dy = -r; dy <= r; dy++) {
    int y = cy + dy;
    if (y < 0 || y >= RH) continue;
    for (int dx = -r; dx <= r; dx++) {
      int x = cx + dx;
      if (x < 0 || x >= RW) continue;
      int d2 = dx * dx + dy * dy;
      int r2 = r * r, ri = (r - th) * (r - th);
      if (d2 <= r2 && d2 >= ri) fb[y * RW + x] = blend565(fb[y * RW + x], col, alpha);
    }
  }
}
static void fbRect(int x, int y, int w, int h, uint16_t col, int alpha) {
  if (alpha >= 255) {
    for (int j = y; j < y + h; j++) {
      if (j < 0 || j >= RH) continue;
      for (int i = x; i < x + w; i++) {
        if (i < 0 || i >= RW) continue;
        fb[j * RW + i] = col;
      }
    }
  } else {
    for (int j = y; j < y + h; j++) {
      if (j < 0 || j >= RH) continue;
      for (int i = x; i < x + w; i++) {
        if (i < 0 || i >= RW) continue;
        fb[j * RW + i] = blend565(fb[j * RW + i], col, alpha);
      }
    }
  }
}

static const int HUD_JOY_X = 50, HUD_JOY_Y = 174, HUD_JOY_R = 34;
static const int HUD_JUMP_X = 208, HUD_JUMP_Y = 190, HUD_JUMP_R = 18;
static const int HOTBAR_W = HOTBAR_SLOTS * 20;
static const int HOTBAR_X = 48;
static const int HOTBAR_Y = 215;
static const int BAG_BTN_X = 172, BAG_BTN_Y = 215, BAG_BTN_W = 20, BAG_BTN_H = 20;

static float joyNX = 0, joyNY = 0;   // -1..1

static void drawUI() {
  // 准星
  uint16_t cc = rgb565(255, 255, 255);
  fbRect(RW / 2 - 4, RH / 2, 9, 1, cc, 210);
  fbRect(RW / 2, RH / 2 - 4, 1, 9, cc, 210);

  // 虚拟摇杆
  fbCircle(HUD_JOY_X, HUD_JOY_Y, HUD_JOY_R, rgb565(20, 26, 36), 120);
  fbCircleRing(HUD_JOY_X, HUD_JOY_Y, HUD_JOY_R, 2, rgb565(160, 200, 230), 190);
  fbCircle(HUD_JOY_X + (int)(joyNX * HUD_JOY_R * 0.62f), HUD_JOY_Y + (int)(joyNY * HUD_JOY_R * 0.62f),
           12, rgb565(90, 170, 220), 200);

  // 跳跃按钮（圆内上箭头）
  fbCircle(HUD_JUMP_X, HUD_JUMP_Y, HUD_JUMP_R, rgb565(25, 34, 46), 150);
  fbCircleRing(HUD_JUMP_X, HUD_JUMP_Y, HUD_JUMP_R, 2, rgb565(170, 210, 240), 200);
  for (int i = 0; i < 8; i++) {
    fbRect(HUD_JUMP_X - i, HUD_JUMP_Y - 6 + i, i * 2 + 1, 1, rgb565(235, 245, 255), 255);
  }

  // 快捷物品栏（6 格）
  for (int s = 0; s < HOTBAR_SLOTS; s++) {
    int x0 = HOTBAR_X + s * 20, y0 = HOTBAR_Y;
    fbRect(x0, y0, 20, 20, rgb565(18, 22, 30), 185);
    uint8_t it = HOTBAR[s];
    if (it >= ITEM_ANIMAL_BASE) {
      int k = (int)it - ITEM_ANIMAL_BASE; if (k < 0 || k >= AN_COUNT) k = 0;
      const uint16_t *at = anTex[k];
      for (int v = 0; v < 16; v++)
        for (int uu = 0; uu < 16; uu++) {
          uint16_t cc = at[v * 16 + uu];
          if (cc) fb[(y0 + 2 + v) * RW + (x0 + 2 + uu)] = cc;
        }
    } else {
      const uint16_t *tb = texTop + it * 256;
      for (int v = 0; v < 16; v++)
        for (int uu = 0; uu < 16; uu++)
          fb[(y0 + 2 + v) * RW + (x0 + 2 + uu)] = tb[v * 16 + uu];
    }
    bool act = (s == selectedSlot);
    uint16_t border = act ? rgb565(255, 226, 90) : rgb565(110, 130, 150);
    int th = act ? 2 : 1;
    fbRect(x0, y0, 20, th, border, 255);
    fbRect(x0, y0 + 20 - th, 20, th, border, 255);
    fbRect(x0, y0, th, 20, border, 255);
    fbRect(x0 + 20 - th, y0, th, 20, border, 255);
  }
  // 背包按钮（棕色小包图标）
  {
    int bx = BAG_BTN_X, by = BAG_BTN_Y;
    fbRect(bx, by, BAG_BTN_W, BAG_BTN_H, rgb565(18, 22, 30), 185);
    fbRect(bx, by, BAG_BTN_W, 1, rgb565(160, 130, 90), 255);
    fbRect(bx, by + BAG_BTN_H - 1, BAG_BTN_W, 1, rgb565(160, 130, 90), 255);
    fbRect(bx, by, 1, BAG_BTN_H, rgb565(160, 130, 90), 255);
    fbRect(bx + BAG_BTN_W - 1, by, 1, BAG_BTN_H, rgb565(160, 130, 90), 255);
    fbRect(bx + 6, by + 4, 8, 2, rgb565(196, 154, 96), 255);
    fbRect(bx + 5, by + 6, 10, 3, rgb565(150, 104, 60), 255);
    fbRect(bx + 4, by + 9, 12, 8, rgb565(126, 82, 48), 255);
    fbRect(bx + 8, by + 11, 4, 3, rgb565(210, 176, 110), 255);
  }
// 背包面板（4 个分类页：自然/矿物/建材/动物）
  if (bagOpen) {
    fbRect(0, 0, RW, RH, rgb565(0, 0, 0), 110);
    fbRect(BAG_X, BAG_Y, BAG_W, BAG_H, rgb565(24, 30, 40), 235);
    fbRect(BAG_X, BAG_Y, BAG_W, 2, rgb565(190, 160, 110), 255);
    fbRect(BAG_X, BAG_Y + BAG_H - 2, BAG_W, 2, rgb565(190, 160, 110), 255);
    fbRect(BAG_X, BAG_Y, 2, BAG_H, rgb565(190, 160, 110), 255);
    fbRect(BAG_X + BAG_W - 2, BAG_Y, 2, BAG_H, rgb565(190, 160, 110), 255);
    // 分类标签栏（图标页签）
    for (int pg = 0; pg < 4; pg++) {
      int tx = BAG_TAB_X0 + pg * (BAG_TAB_W + 4);
      bool act = (pg == bagPage);
      fbRect(tx, BAG_TAB_Y, BAG_TAB_W, BAG_TAB_H, act ? rgb565(52, 66, 84) : rgb565(16, 20, 28), 235);
      uint16_t tc = act ? rgb565(255, 226, 90) : rgb565(95, 110, 128);
      int th = act ? 2 : 1;
      fbRect(tx, BAG_TAB_Y, BAG_TAB_W, th, tc, 255);
      fbRect(tx, BAG_TAB_Y + BAG_TAB_H - th, BAG_TAB_W, th, tc, 255);
      fbRect(tx, BAG_TAB_Y, th, BAG_TAB_H, tc, 255);
      fbRect(tx + BAG_TAB_W - th, BAG_TAB_Y, th, BAG_TAB_H, tc, 255);
      int ix = tx + (BAG_TAB_W - 16) / 2, iy = BAG_TAB_Y + 1;
      if (pg < 3) {
        const uint16_t *tb = texTop + CAT_ICON[pg] * 256;
        for (int v = 0; v < 16; v++)
          for (int uu = 0; uu < 16; uu++)
            fb[(iy + v) * RW + (ix + uu)] = tb[v * 16 + uu];
      } else {
        const uint16_t *at = anTex[AN_PIG];
        for (int v = 0; v < 16; v++)
          for (int uu = 0; uu < 16; uu++) {
            uint16_t cc = at[v * 16 + uu];
            if (cc) fb[(iy + v) * RW + (ix + uu)] = cc;
          }
      }
    }
    // 当前分类物品格子
    int cnt = (bagPage < 3) ? CAT_COUNT[bagPage] : 4;
    for (int i = 0; i < cnt; i++) {
      int col = i % 6, row = i / 6;
      int cx = BAG_GX + col * BAG_CELL, cy = BAG_GY + row * BAG_CELL;
      fbRect(cx, cy, BAG_CELL - 2, BAG_CELL - 2, rgb565(14, 18, 24), 220);
      bool selB = false;
      if (bagPage < 3) {
        uint8_t btype = CAT_BLOCKS[bagPage][i];
        const uint16_t *tb = texTop + btype * 256;
        for (int v = 0; v < 16; v++)
          for (int uu = 0; uu < 16; uu++)
            fb[(cy + 8 + v) * RW + (cx + 8 + uu)] = tb[v * 16 + uu];
        selB = (currentBlock == btype);
      } else {
        uint8_t ak = CAT_ANIMALS[i];
        const uint16_t *at = anTex[ak];
        for (int v = 0; v < 16; v++)
          for (int uu = 0; uu < 16; uu++) {
            uint16_t cc = at[v * 16 + uu];
            if (cc) fb[(cy + 8 + v) * RW + (cx + 8 + uu)] = cc;
          }
        selB = (currentBlock == (uint8_t)(ITEM_ANIMAL_BASE + i));
      }
      uint16_t bcol = selB ? rgb565(255, 226, 90) : rgb565(95, 115, 135);
      int th = selB ? 2 : 1;
      int cw = BAG_CELL - 2;
      fbRect(cx, cy, cw, th, bcol, 255);
      fbRect(cx, cy + cw - th, cw, th, bcol, 255);
      fbRect(cx, cy, th, cw, bcol, 255);
      fbRect(cx + cw - th, cy, th, cw, bcol, 255);
    }
  }
  // TNT 爆炸闪光
  uint32_t nowF = millis();
  if (nowF < tntFlashUntil) {
    int rem = (int)(tntFlashUntil - nowF);
    int a = rem * 180 / 260;
    if (a > 180) a = 180; if (a < 0) a = 0;
    fbRect(0, 0, RW, RH, rgb565(255, 170, 70), a);
  }
}

static const int BAND_ROWS = 80;      // 每次放大 80 行到内部 RAM，再整块发给屏幕

static void upscaleToOut() {
  for (int b = 0; b < SCR; b += BAND_ROWS) {
    uint16_t *dstRow = bandBuf;
    int srcY0 = b >> 1;
    for (int r = 0; r < BAND_ROWS / 2; r++) {
      const uint16_t *s = fb + (srcY0 + r) * RW;
      uint32_t *d = (uint32_t *)dstRow;
      const uint32_t *sp32 = (const uint32_t *)s;
      for (int x = 0; x < RW; x += 2) {
        uint32_t pr = sp32[x >> 1];
        uint16_t c0 = (uint16_t)pr, c1 = (uint16_t)(pr >> 16);
        uint32_t s0 = (uint16_t)((c0 >> 8) | (c0 << 8));
        uint32_t s1 = (uint16_t)((c1 >> 8) | (c1 << 8));
        d[x] = (s0 << 16) | s0;
        d[x + 1] = (s1 << 16) | s1;
      }
      memcpy(dstRow + SCR, dstRow, SCR * 2);
      dstRow += SCR * 2;
    }
    gfx->startWrite();
    gfx->writeAddrWindow(0, b, SCR, BAND_ROWS);
    bus->writeBytes((uint8_t *)bandBuf, (uint32_t)SCR * BAND_ROWS * 2);
    gfx->endWrite();
  }
}

// ---------------- 触摸与交互 ----------------
struct TouchState {
  bool down = false;
  int x = 0, y = 0, lastX = 0, lastY = 0;
  int sx = 0, sy = 0;
  uint32_t t0 = 0;
  int mode = 0;       // 1=摇杆 2=视角 3=物品栏 4=跳跃
  bool moved = false;
  int drag = 0;          // 累计滑动距离，区分轻点和拖视角
  bool heldAct = false;  // 本次按住已触发挖块/攻击
  int pendDX = 0, pendDY = 0; uint32_t pendT = 0;  // 大幅位移连续性判断（区分快滑与脏点）
  uint32_t lastBreak = 0;
  uint8_t missCnt = 0;   // 连续读不到触摸的次数，防抖避免误抬指
} ts;

static bool jumpReq = false;
static uint32_t lastPlaceMs = 0, nowMs = 0;

// 屏幕中心射线拾取，返回 true 并给出命中方块与法线
static bool pickBlock(int &hx, int &hy, int &hz, int &nx, int &ny, int &nz) {
  float dx = cosf(pitchRad) * cosf(yaw), dyv = sinf(pitchRad), dz = cosf(pitchRad) * sinf(yaw);
  float ox = px, oy = camEyeY, oz = pz;
  int prevIx = 9999, prevIy = 0, prevIz = 0;
  for (float t = 0.08f; t < 5.5f; t += 0.025f) {
    float wx = ox + dx * t, wy = oy + dyv * t, wz = oz + dz * t;
    int ix = (int)floorf(wx), iy = (int)floorf(wy), iz = (int)floorf(wz);
    if (ix < 0 || ix >= MAPW || iz < 0 || iz >= MAPH || iy < 0) { prevIx = ix; prevIy = iy; prevIz = iz; continue; }
    int h = hmap[cellIndex(ix, iz)];
    if (iy < h) {
      hx = ix; hy = iy; hz = iz;
      if (prevIx == 9999) return false;
      nx = 0; ny = 0; nz = 0;
      if (prevIx != ix) nx = (prevIx < ix) ? -1 : 1;
      else if (prevIz != iz) nz = (prevIz < iz) ? -1 : 1;
      else ny = (prevIy < iy) ? -1 : 1;
      return true;
    }
    prevIx = ix; prevIy = iy; prevIz = iz;
  }
  return false;
}

static uint8_t nextTopAfterBreak(uint8_t cur, int newH) {
  if (cur == B_GRASS) return B_DIRT;
  if (cur == B_DIRT) return B_STONE;
  if (cur == B_SAND) return B_SAND;
  if (cur == B_SNOW) return B_ICE;
  if (cur == B_STONE || cur == B_BEDROCK || cur == B_GRAVEL || cur == B_GLASS) return B_STONE;
  return B_DIRT;
}

static inline bool fluidBlocked(uint8_t b) {
  return b == B_WOOD || b == B_LEAVES || b == B_PLANK || b == B_BRICK || b == B_BEDROCK ||
         b == B_TNT || b == B_GLASS || b == B_BOOKSHELF || b == B_CACTUS || b == B_OBSIDIAN ||
         b == B_GLOWSTONE;
}

// 水/岩浆流动：源强度 8，每流一格衰减 1，水最多 8 格、岩浆最多 4 格
static void updateFluids() {
  uint32_t now = millis();
  if ((int32_t)(now - nextFluidMs) < 0) return;
  nextFluidMs = now + 220;
  fluidTick++;
  static const int ddx[4] = {1, -1, 0, 0}, ddz[4] = {0, 0, 1, -1};
  int spreads = 0;
  for (int z = 1; z < MAPH - 1 && spreads < 80; z++) {
    for (int x = 1; x < MAPW - 1 && spreads < 80; x++) {
      int id = z * MAPW + x;
      uint8_t lv = fluidLevel[id];
      if (lv <= 1) continue;
      uint8_t b = topmap[id];
      if (b != B_WATER && b != B_LAVA) { fluidLevel[id] = 0; continue; }
      // 水与岩浆接触反应：岩浆源遇水成黑曜石，流动岩浆遇水成石头；水遇岩浆也凝固成石头
      bool reacted = false;
      if (b == B_WATER || (fluidTick % 3) == 0) {
        for (int k = 0; k < 4; k++) {
          int nx = x + ddx[k], nz = z + ddz[k];
          if (nx < 1 || nx >= MAPW - 1 || nz < 1 || nz >= MAPH - 1) continue;
          int nid = nz * MAPW + nx;
          uint8_t nb = topmap[nid];
          if (b == B_WATER && nb == B_LAVA) {
            bool source = (fluidLevel[nid] >= 8);
            topmap[nid] = source ? B_OBSIDIAN : B_STONE;
            fluidLevel[nid] = 0;
            lightDirty = true; reacted = true;
            Serial.printf("Fluid react: W+L -> %s at %d,%d\n", source ? "obsidian" : "stone", nx, nz);
          } else if (b == B_LAVA && nb == B_WATER) {
            topmap[nid] = B_STONE;
            fluidLevel[nid] = 0;
            lightDirty = true; reacted = true;
            Serial.printf("Fluid react: L+W -> stone at %d,%d\n", nx, nz);
          }
        }
      }
      if (reacted) {
        // 岩浆源被水浇灭的格子已变硬；若当前格仍是流体继续正常流动
      }
      if (b == B_LAVA && (fluidTick % 3) != 0) continue;
      int h = hmap[id];
      int maxLv = (b == B_LAVA) ? 4 : 8;
      if (lv > maxLv) lv = (uint8_t)maxLv;
      if (lv <= 1) continue;
      for (int k = 0; k < 4; k++) {
        int nx = x + ddx[k], nz = z + ddz[k];
        if (nx < 1 || nx >= MAPW - 1 || nz < 1 || nz >= MAPH - 1) continue;
        int nid = nz * MAPW + nx;
        uint8_t nb = topmap[nid];
        if (nb == b) {
          if (fluidLevel[nid] < lv - 1) fluidLevel[nid] = (uint8_t)(lv - 1);
          continue;
        }
        if (nb == B_WATER || nb == B_LAVA) continue;
        if (hmap[nid] > h) continue;             // 不能向高处流
        if (fluidBlocked(nb)) continue;
        topmap[nid] = b;
        fluidLevel[nid] = (uint8_t)(lv - 1);
        lightDirty = true;
        spreads++;
        if (spreads >= 80) break;
      }
    }
  }
}

static void breakAtCrosshair() {
  int hx, hy, hz, nx, ny, nz;
  if (!pickBlock(hx, hy, hz, nx, ny, nz)) return;
  int id = cellIndex(hx, hz);
  if (hmap[id] <= 1) return;                 // 最底层基岩挖不掉
  hmap[id]--;
  fluidLevel[id] = 0;
  lightDirty = true;
  topmap[id] = nextTopAfterBreak(topmap[id], hmap[id]);
  playSfx(0, 0.65f);
}

static void igniteTnt(int tx, int tz) {
  int id = cellIndex(tx, tz);
  if (topmap[id] != B_TNT || tntLitMap[id]) return;
  int slot = 0;
  for (int i = 0; i < 4; i++) { if (!tntFuses[i].active) { slot = i; break; } }
  tntLitMap[id] = 1;
  tntFuses[slot].x = tx; tntFuses[slot].z = tz;
  tntFuses[slot].t0 = millis(); tntFuses[slot].active = true;
  playSfx(1, 0.85f);
  Serial.printf("TNT lit %d,%d\n", tx, tz);
}

static void explodeTnt(int cx, int cz) {
  const float R = 3.1f, R2 = R * R;
  uint32_t now = millis();
  int ir = (int)ceilf(R);
  for (int dz = -ir; dz <= ir; dz++) {
    for (int dx = -ir; dx <= ir; dx++) {
      float d2 = (float)(dx * dx + dz * dz);
      if (d2 > R2) continue;
      int tx = cx + dx, tz = cz + dz;
      if (tx < 1 || tx >= MAPW - 1 || tz < 1 || tz >= MAPH - 1) continue;
      int id = cellIndex(tx, tz);
      int h = hmap[id];
      if (h <= 1) continue;                       // 不炸穿基岩
      int depth = (int)(sqrtf(R2 - d2) * 1.15f);
      if (depth < 1) depth = 1;
      int nh = h - depth; if (nh < 1) nh = 1;
      uint8_t old = topmap[id];
      hmap[id] = (uint8_t)nh;
      if (depth >= 2) topmap[id] = B_STONE;
      else topmap[id] = (old == B_SAND) ? B_SAND : B_DIRT;
      tntLitMap[id] = 0;
      fluidLevel[id] = 0;
      lightDirty = true;
    }
  }
  // 爆炸波及动物：半径内直接炸死
  int blastId = cellIndex(cx, cz);
  float blastY = (float)hmap[blastId];
  for (int i = 0; i < MAX_ANIMALS; i++) {
    Animal &a = animals[i];
    if (!a.alive) continue;
    float ex = a.x - ((float)cx + 0.5f), ez = a.z - ((float)cz + 0.5f);
    if (ex * ex + ez * ez <= (R + 0.6f) * (R + 0.6f) && fabsf(a.y - blastY) < 3.5f) {
      a.hp = 0; a.alive = false;
      Serial.printf("Animal killed by TNT kind=%d at %.1f,%.1f\n", a.kind, a.x, a.z);
    }
  }
  tntFlashUntil = now + 260;
  float dpx = px - ((float)cx + 0.5f), dpz = pz - ((float)cz + 0.5f);
  float dp = sqrtf(dpx * dpx + dpz * dpz);
  if (dp < R + 1.2f) {
    vy = 5.2f; onGround = false;
    float kb = 3.6f / (dp + 0.4f);
    vx += dpx * kb; vz += dpz * kb;
  }
  playSfx(0, 1.0f);
  Serial.println("TNT BOOM");
}

static void updateTnt() {
  uint32_t now = millis();
  tntFlashOn = ((now >> 7) & 1) != 0;
  for (int i = 0; i < 4; i++) {
    if (tntFuses[i].active && now - tntFuses[i].t0 >= 2000) {
      int tx = tntFuses[i].x, tz = tntFuses[i].z;
      tntFuses[i].active = false;
      int id = cellIndex(tx, tz);
      tntLitMap[id] = 0;
      explodeTnt(tx, tz);
    }
  }
}

// 在玩家面前 2.6 格地上生成一只动物（兜底/背包直接生成共用）
static void spawnAnimalInFront(uint8_t kind) {
  if (kind >= AN_COUNT) return;
  float fx = px + cosf(yaw) * 2.6f, fz = pz + sinf(yaw) * 2.6f;
  int tx = (int)floorf(fx), tz = (int)floorf(fz);
  if (tx < 2) tx = 2; else if (tx >= MAPW - 2) tx = MAPW - 3;
  if (tz < 2) tz = 2; else if (tz >= MAPH - 2) tz = MAPH - 3;
  float sx = tx + 0.5f, sz = tz + 0.5f;
  // 别和玩家贴脸重叠
  float dpx = sx - px, dpz = sz - pz;
  if (dpx * dpx + dpz * dpz < 1.5f) {
    int adj = (dpx * cosf(yaw) + dpz * sinf(yaw) >= 0.0f) ? 1 : -1;
    int nx = (int)floorf(sx + cosf(yaw) * adj);
    int nz = (int)floorf(sz + sinf(yaw) * adj);
    if (nx >= 1 && nx < MAPW - 1 && nz >= 1 && nz < MAPH - 1) {
      sx = nx + 0.5f; sz = nz + 0.5f;
    }
  }
  int id = cellIndex((int)floorf(sx), (int)floorf(sz));
  spawnAnimalAt(kind, sx, (float)hmap[id], sz);
  playSfx(1, 0.6f);
  Serial.printf("Animal spawn kind=%d at %.1f,%.1f slot=%d\n", kind, sx, sz, (int)animalNextSlot);
}

static void placeAtCrosshair() {
  int hx, hy, hz, nx, ny, nz;
  if (currentBlock >= ITEM_ANIMAL_BASE) {     // 动物物品：在准星目标处生成动物
    int kind = (int)currentBlock - ITEM_ANIMAL_BASE;
    if (kind < 0 || kind >= AN_COUNT) return;
    bool ok = false;
    float sx = 0, sz = 0;
    if (pickBlock(hx, hy, hz, nx, ny, nz)) {
      if (ny > 0) {
        int id = cellIndex(hx, hz);
        sx = hx + 0.5f; sz = hz + 0.5f; ok = true;
      } else if (nx != 0 || nz != 0) {
        int tx = hx + nx, tz = hz + nz;
        if (tx >= 1 && tx < MAPW - 1 && tz >= 1 && tz < MAPH - 1) {
          sx = tx + 0.5f; sz = tz + 0.5f; ok = true;
        }
      }
    }
    if (!ok) { spawnAnimalInFront((uint8_t)kind); return; }
    float dpx = sx - px, dpz = sz - pz;
    if (dpx * dpx + dpz * dpz < 1.2f) { spawnAnimalInFront((uint8_t)kind); return; }
    int id = cellIndex((int)floorf(sx), (int)floorf(sz));
    spawnAnimalAt((uint8_t)kind, sx, (float)hmap[id], sz);
    playSfx(1, 0.6f);
    Serial.printf("Animal spawn kind=%d at %.1f,%.1f slot=%d\n", kind, sx, sz, (int)animalNextSlot);
    return;
  }
  uint8_t sel = currentBlock;
  bool isFluid = (sel == B_WATER || sel == B_LAVA);
  if (!pickBlock(hx, hy, hz, nx, ny, nz)) {  // 没瞄准方块：放在面前 2.5 格的地面上
    int tx = (int)floorf(px + cosf(yaw) * 2.5f), tz = (int)floorf(pz + sinf(yaw) * 2.5f);
    if (tx < 2) tx = 2; else if (tx >= MAPW - 2) tx = MAPW - 3;
    if (tz < 2) tz = 2; else if (tz >= MAPH - 2) tz = MAPH - 3;
    int id = cellIndex(tx, tz);
    if (hmap[id] < MAXH) {
      hmap[id]++; topmap[id] = sel;
      fluidLevel[id] = isFluid ? 8 : 0;
      lightDirty = true;
      playSfx(1, 0.55f);
    }
    return;
  }
  int hitId = cellIndex(hx, hz);
  if (topmap[hitId] == B_TNT && hy == (int)hmap[hitId] - 1) {  // 点 TNT → 点燃
    igniteTnt(hx, hz);
    return;
  }
  if (ny > 0) {                              // 命中顶面 → 叠在上面
    int id = cellIndex(hx, hz);
    if (hmap[id] < MAXH) {
      hmap[id]++; topmap[id] = sel;
      fluidLevel[id] = isFluid ? 8 : 0;
      lightDirty = true;
      playSfx(1, 0.55f);
    }
  } else if (nx != 0 || nz != 0) {           // 命中侧面 → 放到相邻格
    int tx = hx + nx, tz = hz + nz;
    if (tx >= 1 && tx < MAPW - 1 && tz >= 1 && tz < MAPH - 1) {
      int id = cellIndex(tx, tz);
      if ((int)hmap[id] == hy) {
        hmap[id]++; topmap[id] = sel;
        fluidLevel[id] = isFluid ? 8 : 0;
        lightDirty = true;
        playSfx(1, 0.55f);
      }
    }
  }
}

// 对指定动物造成一次伤害；3 次点击死亡
static void damageAnimal(int idx) {
  Animal &a = animals[idx];
  if (a.hp > 0) a.hp--;
  a.hitFlash = millis() + 220;
  float ux = a.x - px, uz = a.z - pz;
  float ul = sqrtf(ux * ux + uz * uz);
  if (ul > 0.01f) {
    ux /= ul; uz /= ul;
    float nx = a.x + ux * 0.16f, nz = a.z + uz * 0.16f;
    int nix = (int)floorf(nx), niz = (int)floorf(nz);
    if (nix >= 1 && nix < MAPW - 1 && niz >= 1 && niz < MAPH - 1) {
      float nh = (float)hmap[niz * MAPW + nix];
      if (fabsf(nh - a.y) < 1.2f) { a.x = nx; a.z = nz; }
    }
  }
  if (a.hp == 0) {
    a.alive = false;
    playSfx(0, 0.8f);
    Serial.printf("Animal died kind=%d\n", a.kind);
  } else {
    playSfx(1, 0.55f);
    Serial.printf("Animal hit kind=%d hp=%d\n", a.kind, a.hp);
  }
}

// 触摸点直接点动物（无需准星对准）：用屏幕包围盒判定
static bool tryAttackAnimalAt(int tapX, int tapY) {
  float cp = cosf(pitchRad), sp = sinf(pitchRad);
  float fwdX = cosf(yaw), fwdZ = sinf(yaw);
  AnCam c = {px, camEyeY, pz, fwdX, fwdZ, sp, cp, -fwdZ, fwdX};
  int best = -1;
  float bestD2 = 1e9f;
  for (int i = 0; i < MAX_ANIMALS; i++) {
    const Animal &an = animals[i];
    if (!an.alive) continue;
    int ix = (int)floorf(an.x), iz = (int)floorf(an.z);
    if (ix < 0 || ix >= MAPW || iz < 0 || iz >= MAPH) continue;
    float baseY = (float)hmap[iz * MAPW + ix];
    if (!animalVisible(an.x, baseY + 0.45f, an.z, c.camX, c.camY, c.camZ)) continue;
    float w = (an.kind == AN_COW) ? 0.72f : 0.62f;
    float hgt = (an.kind == AN_CHICKEN) ? 0.75f : ((an.kind == AN_COW) ? 1.25f : 1.05f);
    int minX = 9999, maxX = -9999, minY = 9999, maxY = -9999;
    bool any = false;
    for (int k = 0; k < 8; k++) {
      float wx = an.x + ((k & 1) ? w : -w);
      float wz = an.z + ((k & 2) ? w : -w);
      float wy = baseY + ((k & 4) ? hgt : 0.0f);
      int sx, sy;
      if (!anProj(c, wx, wy, wz, sx, sy)) { any = false; break; }
      any = true;
      if (sx < minX) minX = sx; if (sx > maxX) maxX = sx;
      if (sy < minY) minY = sy; if (sy > maxY) maxY = sy;
    }
    if (!any) continue;
    int pad = 12;
    if (tapX < minX - pad || tapX > maxX + pad || tapY < minY - pad || tapY > maxY + pad) continue;
    float cx = (minX + maxX) * 0.5f - tapX, cy = (minY + maxY) * 0.5f - tapY;
    float d2 = cx * cx + cy * cy;
    if (d2 < bestD2) { bestD2 = d2; best = i; }
  }
  if (best < 0) return false;
  damageAnimal(best);
  return true;
}

// 准星射线攻击动物（备用）：命中返回 true，此时不放置方块
static bool tryAttackAnimal() {
  float cp = cosf(pitchRad), sp = sinf(pitchRad);
  float dirX = cosf(yaw) * cp, dirY = sp, dirZ = sinf(yaw) * cp;
  float ex = px, ey = camEyeY, ez = pz;
  int best = -1;
  float bestT = 5.4f;
  for (int i = 0; i < MAX_ANIMALS; i++) {
    const Animal &an = animals[i];
    if (!an.alive) continue;
    int ix = (int)floorf(an.x), iz = (int)floorf(an.z);
    if (ix < 0 || ix >= MAPW || iz < 0 || iz >= MAPH) continue;
    float baseY = (float)hmap[iz * MAPW + ix];
    float ty = baseY + ((an.kind == AN_CHICKEN) ? 0.34f : ((an.kind == AN_COW) ? 0.55f : 0.44f));
    float rad = (an.kind == AN_CHICKEN) ? 0.40f : ((an.kind == AN_COW) ? 0.68f : 0.58f);
    float vx = an.x - ex, vy = ty - ey, vz = an.z - ez;
    float t = vx * dirX + vy * dirY + vz * dirZ;
    if (t < 0.15f || t > bestT) continue;
    float d2 = vx * vx + vy * vy + vz * vz - t * t;
    if (d2 > rad * rad) continue;
    if (!animalVisible(an.x, ty, an.z, ex, ey, ez)) continue;
    best = i; bestT = t;
  }
  if (best < 0) return false;
  damageAnimal(best);
  return true;
}

static void pollTouch() {
  if (!touchOk) return;
  int16_t rx[1], ry[1];
  uint8_t n = touch.getPoint(rx, ry, 1);
  bool nowDown = n > 0;
  int x = ts.x, y = ts.y;
  if (nowDown) {
    x = rx[0] / 2; y = ry[0] / 2;
    if (x < 0) x = 0; if (x >= RW) x = RW - 1;
    if (y < 0) y = 0; if (y >= RH) y = RH - 1;
  }
  nowMs = millis();

  // 按住时偶发读空，连续 3 次读空才判定抬指
  if (!nowDown && ts.down) {
    ts.missCnt++;
    if (ts.missCnt < 3) return;
  }

  if (nowDown && !ts.down) {                 // 按下
    ts.missCnt = 0;
    ts.down = true; ts.x = ts.lastX = ts.sx = x; ts.y = ts.lastY = ts.sy = y;
    ts.t0 = nowMs; ts.moved = false; ts.drag = 0; ts.heldAct = false; ts.pendT = 0; ts.mode = 0;
    if (bagOpen) {                           // 背包打开：先判页签，再判物品格
      bool inTab = false;
      if (y >= BAG_TAB_Y && y < BAG_TAB_Y + BAG_TAB_H && x >= BAG_TAB_X0 && x < BAG_TAB_X0 + 4 * (BAG_TAB_W + 4)) {
        int tx = x - BAG_TAB_X0;
        int pg = tx / (BAG_TAB_W + 4), local = tx - pg * (BAG_TAB_W + 4);
        if (pg >= 0 && pg < 4 && local < BAG_TAB_W) {
          bagPage = (uint8_t)pg;
          playSfx(1, 0.4f);
          inTab = true;
        }
      }
      if (inTab) {
        ts.mode = 3;
      } else if (y >= BAG_GY && y < BAG_GY + 2 * BAG_CELL && x >= BAG_GX && x < BAG_GX + 6 * BAG_CELL) {
        int col = (x - BAG_GX) / BAG_CELL, row = (y - BAG_GY) / BAG_CELL;
        int idx = row * 6 + col;
        int cnt = (bagPage < 3) ? CAT_COUNT[bagPage] : 4;
        if (idx >= 0 && idx < cnt) {
          currentBlock = (bagPage < 3) ? CAT_BLOCKS[bagPage][idx] : (uint8_t)(ITEM_ANIMAL_BASE + idx);
          HOTBAR[selectedSlot] = currentBlock;
          playSfx(1, 0.5f);
          Serial.printf("Inv select page=%d idx=%d item=%d\n", bagPage, idx, (int)currentBlock);
          if (bagPage >= 3 && idx >= 0 && idx < AN_COUNT) spawnAnimalInFront((uint8_t)idx);  // 选了动物立刻放一只在面前
        }
        bagOpen = false;
        ts.mode = 3;
      } else {
        bagOpen = false;
        ts.mode = 3;
      }
    } else if (y >= HOTBAR_Y - 2 && x >= HOTBAR_X - 2 && x < HOTBAR_X + HOTBAR_W + 2) {
      int slot = (x - HOTBAR_X) / 20;
      if (slot >= 0 && slot < HOTBAR_SLOTS) { selectedSlot = slot; currentBlock = HOTBAR[slot]; }
      ts.mode = 3;
    } else if (x >= BAG_BTN_X - 2 && x < BAG_BTN_X + BAG_BTN_W + 2 && y >= BAG_BTN_Y - 2 && y < BAG_BTN_Y + BAG_BTN_H + 2) {
      bagOpen = true;
      ts.mode = 3;
    } else {
      int jdx = x - HUD_JUMP_X, jdy = y - HUD_JUMP_Y;
      if (jdx * jdx + jdy * jdy <= (HUD_JUMP_R + 5) * (HUD_JUMP_R + 5)) {
        jumpReq = true; ts.mode = 4;
      } else if (x < 120 && y > 105 && y < HOTBAR_Y) {
        ts.mode = 1;
      } else {
        ts.mode = 2;
      }
    }
  } else if (nowDown && ts.down) {           // 持续按住 / 滑动
    ts.missCnt = 0;
    int dx = x - ts.lastX, dy = y - ts.lastY;
    // 触摸 IC 偶发脏点：位移很大时先不转，下一帧同方向继续动才认为是真实快滑
    if (dx > 45 || dx < -45 || dy > 45 || dy < -45) {
      bool same = ts.pendT != 0 && (uint32_t)(nowMs - ts.pendT) < 140 &&
                  ((dx > 0) == (ts.pendDX > 0)) && ((dy > 0) == (ts.pendDY > 0));
      ts.pendDX = dx; ts.pendDY = dy; ts.pendT = nowMs;
      if (!same) { ts.lastX = x; ts.lastY = y; ts.x = x; ts.y = y; return; }
    } else {
      ts.pendT = 0;
    }
    if (dx > 42) dx = 42; else if (dx < -42) dx = -42;
    if (dy > 42) dy = 42; else if (dy < -42) dy = -42;
    ts.lastX = x; ts.lastY = y; ts.x = x; ts.y = y;
    ts.drag += abs(dx) + abs(dy);
    if (ts.drag > 36) ts.moved = true;
    if (ts.mode == 1) {
      float jx = x - HUD_JOY_X, jy = y - HUD_JOY_Y;
      float len = sqrtf(jx * jx + jy * jy);
      if (len > HUD_JOY_R) { jx *= HUD_JOY_R / len; jy *= HUD_JOY_R / len; }
      joyNX = jx / HUD_JOY_R; joyNY = jy / HUD_JOY_R;
    } else if (ts.mode == 2) {
      yaw += dx * 0.011f;
      pitchRad -= dy * 0.0125f;
      if (pitchRad > PITCH_MAX) pitchRad = PITCH_MAX;
      if (pitchRad < -PITCH_MAX) pitchRad = -PITCH_MAX;
      if (!ts.moved && nowMs - ts.t0 > 480 && nowMs - ts.lastBreak > 320) {
        ts.heldAct = true;
        if (currentBlock >= ITEM_ANIMAL_BASE) breakAtCrosshair();
        else if (!tryAttackAnimalAt(x, y) && !tryAttackAnimal()) breakAtCrosshair();
        ts.lastBreak = nowMs;
      }
    }
  } else if (!nowDown && ts.down) {          // 抬起
    ts.down = false;
    ts.missCnt = 0;
    if (ts.mode == 1) { joyNX = 0; joyNY = 0; }
    else if (ts.mode == 2) {
      if (!ts.moved && !ts.heldAct && nowMs - ts.t0 < 900) {
        bool attacked = false;
        if (currentBlock < ITEM_ANIMAL_BASE) attacked = tryAttackAnimalAt(ts.sx, ts.sy) || tryAttackAnimal();
        if (!attacked && nowMs - lastPlaceMs > 120) {
          placeAtCrosshair(); lastPlaceMs = nowMs;
        }
        Serial.printf("Tap at %d,%d drag=%d dt=%lu cur=%d atk=%d\n", ts.sx, ts.sy, ts.drag, (unsigned long)(nowMs - ts.t0), (int)currentBlock, (int)attacked);
      }
    }
    ts.mode = 0;
  }
}

// ---------------- 玩家更新 ----------------
static void updatePlayer(float dt) {
  // 摇杆 → 期望速度
  float fwdX = cosf(yaw), fwdZ = sinf(yaw);
  float rightX = -fwdZ, rightZ = fwdX;
  float mx = joyNX, my = -joyNY;             // 向上推 = 前进
  float len = sqrtf(mx * mx + my * my);
  if (len < 0.12f) { mx = 0; my = 0; len = 0; }
  if (len > 1.0f) { mx /= len; my /= len; }
  const float SPEED = 4.6f;
  float wishX = (fwdX * my + rightX * mx) * SPEED;
  float wishZ = (fwdZ * my + rightZ * mx) * SPEED;
  float k = dt * 11.0f; if (k > 1.0f) k = 1.0f;
  vx += (wishX - vx) * k;
  vz += (wishZ - vz) * k;

  // 分轴移动 + 碰撞
  float nx = px + vx * dt;
  if (canStand(nx, pz, feetY)) px = nx; else vx = 0;
  float nzp = pz + vz * dt;
  if (canStand(px, nzp, feetY)) pz = nzp; else vz = 0;

  // 脚下地形高度
  float gh = 1.0f;
  int ix = (int)floorf(px), iz = (int)floorf(pz);
  if (ix >= 0 && ix < MAPW && iz >= 0 && iz < MAPH) gh = hmap[cellIndex(ix, iz)];

  if (jumpReq && onGround) { vy = 4.9f; onGround = false; }
  jumpReq = false;

  if (onGround) {
    if (gh >= feetY - 0.02f) { feetY = gh; vy = 0; }    // 平地 / 自动上一格
    else if (feetY - gh > 0.55f) { onGround = false; vy = 0; }  // 踩空下落
    else { feetY = gh; vy = 0; }                         // 小台阶平滑下去
  }
  if (!onGround) {
    vy -= 15.0f * dt;
    feetY += vy * dt;
    if (vy <= 0 && feetY <= gh) { feetY = gh; vy = 0; onGround = true; }
  }
  if (feetY < 0.5f) { feetY = 0.5f; vy = 0; }

  float targetEye = feetY + 1.62f;
  float ck = dt * 16.0f; if (ck > 1.0f) ck = 1.0f;
  camEyeY += (targetEye - camEyeY) * ck;
}

// ---------------- 动物生成与游走 ----------------
static void spawnAnimals() {
  int n = 0;
  for (int tries = 0; tries < 300 && n < 10; tries++) {
    int ax = 4 + random(0, MAPW - 8), az = 4 + random(0, MAPH - 8);
    int id = az * MAPW + ax;
    uint8_t bt = topmap[id];
    if (bt == B_WATER || bt == B_LAVA || bt == B_LEAVES || bt == B_CACTUS || bt == B_TNT || bt == B_BEDROCK) continue;
    int h = hmap[id];
    if (h < 6 || h > 18) continue;
    float dx = ax + 0.5f - px, dz = az + 0.5f - pz;
    float d2 = dx * dx + dz * dz;
    if (d2 > 400.0f || d2 < 36.0f) continue;
    spawnAnimalAt((uint8_t)(n % AN_COUNT), ax + 0.5f, (float)h, az + 0.5f);
    n++;
  }
  Serial.printf("Animals spawned: %d\n", n);
}

static void updateAnimals(float dt) {
  uint32_t now = millis();
  for (int i = 0; i < MAX_ANIMALS; i++) {
    Animal &a = animals[i];
    if (!a.alive) continue;
    if ((int32_t)(now - a.nextTurn) >= 0) {
      a.dir = (float)random(0, 6283) * 0.001f;
      int r = random(0, 3);
      a.speed = (r == 0) ? 0.0f : (0.45f + (float)random(0, 55) * 0.01f);
      a.nextTurn = now + 900 + random(0, 2600);
    }
    if (a.speed <= 0.001f) { a.vx = 0; a.vz = 0; continue; }
    float nx = a.x + cosf(a.dir) * a.speed * dt;
    float nz = a.z + sinf(a.dir) * a.speed * dt;
    if (nx < 2.0f || nx >= MAPW - 2.0f || nz < 2.0f || nz >= MAPH - 2.0f) {
      a.dir += 2.4f; a.nextTurn = now + 400; a.speed = 0; a.vx = 0; a.vz = 0; continue;
    }
    int ix = (int)floorf(nx), iz = (int)floorf(nz);
    int id = iz * MAPW + ix;
    uint8_t bt = topmap[id];
    float nh = (float)hmap[id];
    if (bt == B_WATER || bt == B_LAVA || bt == B_CACTUS || fluidLevel[id] > 0 || nh - a.y > 1.1f || a.y - nh > 1.6f) {
      a.dir += 2.3f + (float)random(0, 120) * 0.01f;
      a.nextTurn = now + 350; a.speed = 0; a.vx = 0; a.vz = 0;
      continue;
    }
    float k = dt * 8.0f; if (k > 1.0f) k = 1.0f;
    a.y += (nh - a.y) * k;
    a.x = nx; a.z = nz;
    a.vx = cosf(a.dir) * a.speed;
    a.vz = sinf(a.dir) * a.speed;
  }
}

// ---------------- 主流程 ----------------
void setup() {
  Serial.begin(115200);
  delay(250);
  Serial.println();
  Serial.println("=== BlockCraft / ESP32-S3-Touch-AMOLED-2.16 ===");

  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);

  gfx->begin(80000000);   // 80MHz QSPI（字节交换已修，速度提升明显）
  bus->writeC8D8(0x36, 0xA0);
  gfx->setBrightness(200);
  gfx->fillScreen(RGB565_BLACK);

  // 触摸
  touch.setPins(TP_RST, TP_INT);
  if (touch.begin(Wire, CST92XX_SLAVE_ADDRESS, PIN_SDA, PIN_SCL)) {
    touch.setMaxCoordinates(SCR, SCR);
    touch.setSwapXY(true);
    touch.setMirrorXY(true, false);
    touchOk = true;
    Serial.printf("Touch OK: %s\n", touch.getModelName());
  } else {
    Serial.println("Touch not found!");
  }
  pinMode(PIN_KEY3, INPUT_PULLUP);

  // 内存
  size_t fbBytes = (size_t)RW * RH * 2;
  // 帧缓冲和贴图放内部 RAM（访问快），失败再退回 PSRAM
  fb = (uint16_t *)heap_caps_malloc(fbBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!fb) fb = (uint16_t *)heap_caps_malloc(fbBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  skyBuf = (uint16_t *)heap_caps_malloc(fbBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  uint16_t *bandRaw = (uint16_t *)heap_caps_malloc((size_t)SCR * BAND_ROWS * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!bandRaw) { Serial.println("band buffer alloc failed"); while (1) delay(1000); }
  bandBuf = bandRaw;
  size_t texBytes = NB * 256 * 2;
  texTop = (uint16_t *)heap_caps_malloc(texBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  texSideX = (uint16_t *)heap_caps_malloc(texBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  texSideZ = (uint16_t *)heap_caps_malloc(texBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!texTop) texTop = (uint16_t *)heap_caps_malloc(texBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!texSideX) texSideX = (uint16_t *)heap_caps_malloc(texBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!texSideZ) texSideZ = (uint16_t *)heap_caps_malloc(texBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!fb || !skyBuf || !bandBuf || !texTop || !texSideX || !texSideZ) {
    Serial.println("PSRAM alloc failed");
    while (1) delay(1000);
  }

  genTextures();
  genAnimalTextures();
  genSky();
  genWorld();
  spawnPlayer();
  spawnAnimals();

  // 音频
  genSfx();
  if (initAudio()) {
    audioReady = true;
    xTaskCreatePinnedToCore(audioTask, "audio", 4096, nullptr, 6, nullptr, 0);
    Serial.println("ES8311 OK");
  } else {
    Serial.println("Audio init failed");
  }

  Serial.println("Left-bottom = move, right drag = look, tap = place, hold = break");
  Serial.printf("spawn=(%.1f, %.1f) ground=%.0f, PSRAM free=%u\n", px, pz, feetY, (unsigned)ESP.getFreePsram());
}

// 串口发送 s → 把当前 240x240 屏幕帧缓冲（RGB565）导出来，电脑端可转成 PNG
static void dumpScreenshot() {
  Serial.println();
  Serial.printf("SHOT %d %d\n", RW, RH);
  const uint8_t *p = (const uint8_t *)fb;
  const uint32_t total = (uint32_t)RW * RH * 2;
  for (uint32_t i = 0; i < total; i++) {
    if ((i & 255) == 0) while (Serial.availableForWrite() < 64) yield();
    Serial.write(p[i]);
  }
  Serial.println();
  Serial.println("SHOTEND");
}

// 串口演示命令：b 开动物背包；w 铺水流/岩浆演示场；a 面前生成一群动物
static void setupFluidDemo() {
  bagOpen = false;
  int bh = (int)feetY;
  int x0 = (int)floorf(px) + 2, z0 = (int)floorf(pz) - 3;
  // 7x7 石墙水池：左半水、右半岩浆，中间矮石墙隔开，远端缺口处相遇
  for (int x = x0 - 1; x <= x0 + 7 && x < MAPW - 1; x++) {
    for (int z = z0 - 1; z <= z0 + 7 && z < MAPH - 1; z++) {
      if (x < 1 || z < 1) continue;
      int id = cellIndex(x, z);
      if (x == x0 - 1) continue;
      bool border = (x == x0 + 7 || z == z0 - 1 || z == z0 + 7);
      bool divider = (z == z0 + 3 && x >= x0 && x <= x0 + 4);
      if (border) { hmap[id] = (uint8_t)(bh + 2); topmap[id] = B_STONE; }
      else if (divider) { hmap[id] = (uint8_t)(bh + 1); topmap[id] = B_STONE; }
      else { hmap[id] = (uint8_t)bh; topmap[id] = B_GRASS; }
      fluidLevel[id] = 0; tntLitMap[id] = 0;
    }
  }
  for (int x = x0 + 1; x <= x0 + 3; x++) {
    for (int z = z0 + 1; z <= z0 + 2; z++) { int id = cellIndex(x, z); topmap[id] = B_WATER; fluidLevel[id] = 8; }
    for (int z = z0 + 4; z <= z0 + 5; z++) { int id = cellIndex(x, z); topmap[id] = B_LAVA; fluidLevel[id] = 8; }
  }
  yaw = 0.0f; pitchRad = -0.33f;
  lightDirty = true; nextFluidMs = millis();
}

static void setupAnimalDemo() {
  bagOpen = false;
  yaw = 0.0f; pitchRad = -0.30f;
  const uint8_t kinds[5] = {AN_PIG, AN_SHEEP, AN_COW, AN_CHICKEN, AN_PIG};
  const float fwd[5]  = {4.2f, 4.4f, 6.0f, 3.8f, 5.2f};
  const float side[5] = {-1.3f, 1.2f, 0.1f, 1.7f, -1.6f};
  for (int i = 0; i < 5; i++) {
    int tx = (int)floorf(px + fwd[i]), tz = (int)floorf(pz + side[i]);
    if (tx < 2 || tx >= MAPW - 2 || tz < 2 || tz >= MAPH - 2) continue;
    int id = cellIndex(tx, tz);
    uint8_t bt = topmap[id];
    if (bt == B_WATER || bt == B_LAVA || fluidLevel[id] > 0) continue;
    spawnAnimalAt(kinds[i], tx + 0.5f, (float)hmap[id], tz + 0.5f);
  }
}

void loop() {
  if (Serial.available()) {
    int ch = Serial.read();
    if (ch == 's' || ch == 'S') dumpScreenshot();
    else if (ch == 'b' || ch == 'B') { bagOpen = true; bagPage = 3; }
    else if (ch == 'n' || ch == 'N') bagOpen = false;
    else if (ch == 'w' || ch == 'W') setupFluidDemo();
    else if (ch == 'a' || ch == 'A') setupAnimalDemo();
  }
  static uint32_t lastUs = micros();
  static uint32_t lastLogMs = 0, frames = 0;
  static uint32_t accWorld = 0, accUi = 0, accBlit = 0, accDraw = 0;

  uint32_t nowUs = micros();
  float dt = (nowUs - lastUs) * 1e-6f;
  lastUs = nowUs;
  if (dt > 0.06f) dt = 0.06f;

  pollTouch();
  if (digitalRead(PIN_KEY3) == LOW) jumpReq = true;

  updateTnt();
  updateFluids();
  updatePlayer(dt);
  updateAnimals(dt);

  fluidAnim = (uint8_t)((millis() / 220) & 15);
  uint32_t tA = micros();
  renderWorld();
  uint32_t tB = micros();
  drawUI();
  uint32_t tB2 = micros();
  upscaleToOut();                  // 放大并送屏
  uint32_t tC = micros();
  accWorld += tB - tA; accDraw += tB2 - tB; accUi += tC - tB2;

  frames++;
  uint32_t now = millis();
  if (now - lastLogMs >= 1000) {
    uint32_t nf = frames;
    uint32_t fps = nf * 1000 / (now - lastLogMs);
    lastLogMs = now;
    frames = 0;
    int ac = 0; for (int i = 0; i < MAX_ANIMALS; i++) if (animals[i].alive) ac++;
    Serial.printf("fps=%lu pos=%.1f,%.1f feet=%.1f yaw=%.2f sel=%d animals=%d ms: world=%lu ui=%lu push=%lu heap=%u\n",
                  (unsigned long)fps, px, pz, feetY, yaw, selectedSlot, ac,
                  (unsigned long)(accWorld / 1000 / nf), (unsigned long)(accDraw / 1000 / nf),
                  (unsigned long)(accUi / 1000 / nf),
                  (unsigned)ESP.getFreeHeap());
    accWorld = accUi = accBlit = accDraw = 0;
  }
}