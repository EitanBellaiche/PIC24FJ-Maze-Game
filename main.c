/*
 * PIC24FJ256GA705 ? Maze Game
 * UI: Main menu -> Difficulty / Map select / Start / Top-3
 * Game: Tilt (ADXL345) moves a 5x5 ball; POT scrolls viewport (winY)
 * Timer/HUD; START/FINISH markers; End -> Score screen -> (optional) Name entry -> Top-3
 *
 * Build targets:
 *  - OLED: oledC_* API
 *  - I2C: i2c1_open(), i2cReadSlaveRegister(), i2cWriteSlave()
 *  - POT: ADC on AN8 (RB12)
 *  - Buttons: S1=RA11, S2=RA12 (active-low)
 */

#include <xc.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/* Drivers */
#include "System/system.h"
#include "System/delay.h"
#include "oledDriver/oledC.h"
#include "oledDriver/oledC_colors.h"
#include "oledDriver/oledC_shapes.h"
#include "Accel_i2c.h"

/* ========= Forward Declarations ========= */
static void DrawMenuStatic(void);
static void UpdateMenuHighlight(uint8_t sel);
static void DrawMapMenuStatic(void);
static void UpdateMapMenuHighlight(uint8_t sel);
static void DrawMainMenuStatic(void);
static void UpdateMainMenuHighlight(uint8_t sel);
static inline void StartGameNow(void);
static void DrawMazeWindowAndMap(uint8_t winY);
static void DrawHUD_Game(uint8_t winY);
static void DrawEndScreen(bool win);
static inline uint16_t Pot_ReadRaw(void);
static inline uint8_t ReadPotMenuIndexHyst(uint8_t prev);
static inline uint8_t ReadPotWinY(void);
static void ClearWindow(void);
static void ClearWindowAndMap(void);
static void DrawTextAt(uint8_t sx, uint8_t sy, const char* s, uint16_t color);
static void DrawTop3(void);
static uint16_t CalcScoreMs(void);
static int Top3_Insert(const char* name, uint16_t score);
static int Top3_WouldInsertPos(uint16_t score);
static void DrawScoreScreen(uint16_t score_ms, bool qualifies);

/* ========= ADXL345 ========= */
#define ADXL_ADDR     0x3A
#define REG_DEVID     0x00
#define REG_POWERCTL  0x2D   // Measure=0x08
#define REG_DATAFMT   0x31   // FullRes ±16g = 0x0B
#define REG_DATAX0    0x32   // X0,X1,Y0,Y1,Z0,Z1

/* Mount/orientation mapping */
#define AXIS_SWAP_XY   0     // 0: normal; 1: swap X<->Y
#define AXIS_SIGN_X   -1     // +1 or -1
#define AXIS_SIGN_Y    1

#ifndef CHAR_W
#define CHAR_W 6
#endif

static inline int16_t Accel_ReadAxis(uint8_t regAddr) {
    uint8_t lo = 0, hi = 0;
    for (uint8_t i = 0; i < 3; i++) {
        if (i2cReadSlaveRegister(ADXL_ADDR, regAddr, &lo) == OK) break;
        DELAY_milliseconds(2);
    }
    for (uint8_t i = 0; i < 3; i++) {
        if (i2cReadSlaveRegister(ADXL_ADDR, regAddr + 1, &hi) == OK) break;
        DELAY_milliseconds(2);
    }
    return (int16_t)((hi << 8) | lo);
}

/* ========= World & Viewport ========= */
#define WORLD_W 96
#define WORLD_H 192
#define VIEW_X  0
#define VIEW_Y  0
#define VIEW_W  96
#define VIEW_H  96

/* ========= Debug/Toggles ========= */
#define DEBUG_SMOKE       1
#define REDRAW_ON_CHANGE  1

/* ========= Colors & Markers ========= */
#define WALL_COLOR      OLEDC_COLOR_BLACK
#define BORDER_COLOR    OLEDC_COLOR_BLACK
#define START_COLOR     OLEDC_COLOR_DARKGREEN
#define FINISH_COLOR    OLEDC_COLOR_MAROON
#define BACK_COLOR      OLEDC_COLOR_WHITE

/* ========= Rendering ========= */
#define WALL_THICKNESS  1
#define GAP_L   20
#define GAP_R   20
#define HUD_X   (VIEW_X + 4)
#define HUD_Y   (VIEW_Y + 3)

/* Small rectangle wrapper */
static inline void R(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint16_t color) {
    uint8_t x2 = (uint8_t)(x + (w ? (w - 1) : 0));
    uint8_t y2 = (uint8_t)(y + (h ? (h - 1) : 0));
    oledC_DrawRectangle(x, y, x2, y2, color);
}

/* ========= Buttons ========= */
#define BTN_S1  PORTAbits.RA11
#define BTN_S2  PORTAbits.RA12

#define NAME_MAX 12

/* UI strings */
#define TXT_WIN_TITLE     "Well done!"
#define TXT_LOSE_TITLE    "Time's up!"
#define TXT_ANYKEY_MAIN   "Any key -> Continue"
#define TXT_SCORE_TITLE   "Your Score"
#define TXT_TIME_PREFIX   "Time: "
#define TXT_SCORE_CONT    "Any key -> Name"

static inline void Buttons_Init(void) {
    TRISAbits.TRISA11 = 1;
    TRISAbits.TRISA12 = 1;
}

static inline bool EdgePress(uint8_t *prev, uint8_t now_low_active) {
    bool edge = (*prev == 1 && now_low_active == 0);
    *prev = now_low_active;
    return edge;
}

/* ========= Globals ========= */
static uint16_t s1_hold_ms = 0;
static uint8_t g_lastWinY = 0xFF;
static bool menuDrawn = false;
static bool gameJustEntered = false;
static uint16_t s1_press_ms = 0;
static bool s1_is_down = false;
static bool g_score_qualifies = false;
static uint16_t g_last_win_score = 0;
static bool g_have_pending_score = false;

static void DrawNameEntry_UpdateLetter(uint8_t li);
static void DrawNameEntry_Static(uint16_t score_ms);
static void DrawNameEntry_UpdateName(void);
static inline uint8_t PotToLetterIndex(void);

/* ========= State Machine ========= */
typedef enum {
    STATE_MAIN = 0,
    STATE_MENU,
    STATE_MAPSEL,
    STATE_GAME,
    STATE_WIN,
    STATE_LOSE,
    STATE_TOP3,
    STATE_NAMEENTRY,
    STATE_SCORE
} AppState;

static AppState g_state = STATE_MENU;

/* ========= Difficulty ========= */
typedef struct {
    uint8_t level;
    uint8_t timeSec;
    const char *speedStr;
    float speedFactor;
} Difficulty;

static const Difficulty DIFF_TABLE[3] = {
    {1, 40, "0.8", 0.8f},
    {2, 30, "1.0", 1.0f},
    {3, 20, "1.2", 1.2f},
};
static const Difficulty DIFF_DEFAULT = {2, 30, "1.0", 1.0f};
static Difficulty g_diff;

/* ========= Game Params ========= */
static uint8_t g_winY = 0;

/* Occupancy map for collision (window only) */
static uint8_t winMap[VIEW_H][VIEW_W];

/* Name-entry buffer */
static char g_name_buf[NAME_MAX + 1] = {0};
static uint8_t g_name_len = 0;

/* Letter selection from POT: 0..25 => 'A'..'Z' */
static inline uint8_t PotToLetterIndex(void) {
    uint16_t a = Pot_ReadRaw(); // 0..1023
    uint32_t idx = ((uint32_t)a * 26) / 1024;
    return (idx > 25) ? 25 : (uint8_t)idx;
}

/* ========= Maze Geometry ========= */
#define DOOR_W  12
#define DOOR_A  12
#define DOOR_B  68


/* Grid helpers */
#define CELL 8
#define X(c) ((c) * CELL)          /* no cast here */
#define Y(r) ((r) * CELL)

/* Segment macros ? constant initializer lists (C90-friendly) */
#define H(c0,c1,r)  { X(c0), Y(r),  (uint8_t)(X(c1) - X(c0) + 1), 0 }
#define V(c,r0,r1)  { X(c),  Y(r0), (uint8_t)(Y(r1) - Y(r0) + 1), 1 }

typedef struct { uint8_t x, y, len, vertical; } Seg;

/* Name-entry layout */
#define NE_X        (VIEW_X + 10)
#define NE_TIME_Y   (VIEW_Y + 10)
#define NE_LETTER_Y (VIEW_Y + 28)
#define NE_HINT1_Y  (VIEW_Y + 48)
#define NE_HINT2_Y  (VIEW_Y + 60)
#define NE_NAME_Y   (VIEW_Y + 36)

static void DrawNameEntry_UpdateLetter(uint8_t li) {
    uint8_t lx = (uint8_t)(NE_X + 7 * CHAR_W + 2);
    uint8_t ly = NE_LETTER_Y;
    R(lx, ly, (uint8_t)(CHAR_W + 6), 12, BACK_COLOR);
    char one[2] = {(char)('A' + li), 0};
    oledC_DrawString(lx, ly, 1, 1, (uint8_t*)one, OLEDC_COLOR_MAROON);
}

static void DrawEndScreen(bool win) {
    R(VIEW_X, VIEW_Y, VIEW_W, VIEW_H, BACK_COLOR);
    const char* title = win ? TXT_WIN_TITLE : TXT_LOSE_TITLE;
    oledC_DrawString(VIEW_X + 6, VIEW_Y + 26, 1, 1, (uint8_t*)title, OLEDC_COLOR_BLACK);
    oledC_DrawString(VIEW_X + 6, VIEW_Y + 42, 1, 1, (uint8_t*)"Any key ->", OLEDC_COLOR_NAVY);
    oledC_DrawString(VIEW_X + 6, VIEW_Y + 54, 1, 1, (uint8_t*)"Continue", OLEDC_COLOR_NAVY);
}
/* Map menu highlight: draw only the moving '>' arrow */
static void UpdateMapMenuHighlight(uint8_t sel) {
    const uint8_t rowH = 11;
    /* clear the left gutter so we don't flicker the whole screen */
    R(VIEW_X + 2, VIEW_Y, 10, VIEW_H, OLEDC_COLOR_WHITE);
    uint8_t yNew = VIEW_Y + 16 + sel * rowH;
    oledC_DrawString(VIEW_X + 2, yNew, 1, 1, (uint8_t*)">", OLEDC_COLOR_NAVY);
}

static void DrawScoreScreen(uint16_t score_ms, bool qualifies) {
    oledC_clearScreen();
    R(VIEW_X - 1, VIEW_Y - 1, VIEW_W + 2, VIEW_H + 2, OLEDC_COLOR_SILVER);
    R(VIEW_X, VIEW_Y, VIEW_W, VIEW_H, BACK_COLOR);

    oledC_DrawString(VIEW_X + 12, VIEW_Y + 10, 1, 1, (uint8_t*)"Your Score", OLEDC_COLOR_BLACK);

    unsigned s = score_ms / 1000u;
    unsigned t1 = (score_ms / 100u) % 10u;
    char t[24];
    snprintf(t, sizeof(t), "Time: %u.%us", s, t1);
    oledC_DrawString(VIEW_X + 10, VIEW_Y + 28, 1, 1, (uint8_t*)t, OLEDC_COLOR_NAVY);

    oledC_DrawString(VIEW_X + 10, VIEW_Y + 50, 1, 1, (uint8_t*)"Any key ->", OLEDC_COLOR_DARKGREEN);
    oledC_DrawString(VIEW_X + 10, VIEW_Y + 62, 1, 1,
                     (uint8_t*)(qualifies ? "Name" : "Main"), OLEDC_COLOR_DARKGREEN);
}

/* Name-entry cursor */
static uint8_t g_cursor = 0;

static inline bool both_down(uint8_t s1_now, uint8_t s2_now) {
    return (s1_now == 0 && s2_now == 0); // active-low
}

static void DrawNameEntry_Static(uint16_t score_ms) {
    ClearWindow();
    char t[24];
    unsigned s = score_ms / 1000u;
    unsigned t1 = (score_ms / 100u) % 10u;
    snprintf(t, sizeof(t), "Time: %u.%us", s, t1);
    oledC_DrawString(NE_X, NE_TIME_Y, 1, 1, (uint8_t*)t, OLEDC_COLOR_BLACK);

    oledC_DrawString(NE_X, NE_LETTER_Y, 1, 1, (uint8_t*)"Letter:", OLEDC_COLOR_NAVY);
    oledC_DrawString(NE_X, NE_HINT1_Y, 1, 1, (uint8_t*)"Rotate POT", OLEDC_COLOR_DARKGREEN);

    const uint8_t LINE_H = 12;
    oledC_DrawString(NE_X, NE_HINT2_Y, 1, 1, (uint8_t*)"S1->Next", OLEDC_COLOR_DARKGREEN);
    oledC_DrawString(NE_X, (uint8_t)(NE_HINT2_Y + LINE_H), 1, 1, (uint8_t*)"S2->Prev", OLEDC_COLOR_DARKGREEN);
    oledC_DrawString(NE_X, (uint8_t)(NE_HINT2_Y + 2 * LINE_H), 1, 1, (uint8_t*)"S1+S2: Save", OLEDC_COLOR_DARKGREEN);

    oledC_DrawString(NE_X, NE_NAME_Y, 1, 1, (uint8_t*)"Name:", OLEDC_COLOR_BLACK);
}

/* Draw current name buffer + caret */
static void DrawNameEntry_UpdateName(void) {
    uint8_t nx = (uint8_t)(NE_X + 5 * CHAR_W + 4);
    uint8_t ny = NE_NAME_Y;

    R(nx, ny, (uint8_t)(NAME_MAX * CHAR_W + 8), 12, BACK_COLOR);

    char buf[NAME_MAX + 1];
    memset(buf, ' ', NAME_MAX);
    buf[NAME_MAX] = 0;
    if (g_name_len > NAME_MAX) g_name_len = NAME_MAX;
    memcpy(buf, g_name_buf, g_name_len);

    oledC_DrawString(nx, ny, 1, 1, (uint8_t*)buf, OLEDC_COLOR_NAVY);

    if (g_cursor >= NAME_MAX) g_cursor = NAME_MAX - 1;
    uint8_t cx = (uint8_t)(nx + g_cursor * CHAR_W);
    R(cx, (uint8_t)(ny + 10), (uint8_t)(CHAR_W - 1), 2, OLEDC_COLOR_SILVER);
}

/* ======= Base Maze (Map A) ======= */
static const Seg MAZE_SEGS[] = {
    V(11, 2, 17), V(1, 2, 17),
    H(1,10,2), H(2,6,3), H(7,10,3),
    H(2,6,4), H(7,8,4), H(9,11,4),
    H(3,10,5), H(2,7,6), H(8,11,6),
    H(1,2,7), H(3,10,7),
    H(2,8,8), H(9,11,8),
    H(1,2,9), H(3,7,9), H(8,11,9),
    H(2,10,10), H(1,7,11), H(8,10,11),
    H(1,3,12), H(4,11,12),
    H(1,2,13), H(3,6,13), H(7,11,13),
    H(1,5,14), H(6,11,14),
    H(2,6,15), H(7,9,15),
    H(1,3,16), H(4,10,16),
    H(2,11,17),
    H(3,10,5),
    V(6,3,4), V(7,3,4), V(2,4,6),
    V(7,5,6), V(10,7,9),
    V(3,5,6), V(4,5,7), V(4,9,10), V(7,10,11), V(6,8,9),
    V(10,11,13),
    V(4,13,15), V(2,15,16), V(4,16,17),
    V(2,10,10), V(10,9,9),
};
enum { MAZE_SEGS_COUNT = sizeof(MAZE_SEGS)/sizeof(MAZE_SEGS[0]) };

static inline bool SegEqual(const Seg* a, const Seg* b) {
    return a->x==b->x && a->y==b->y && a->len==b->len && a->vertical==b->vertical;
}

typedef struct { const Seg* del; uint8_t del_count; const Seg* add; uint8_t add_count; } MazePatch;

/* Map B patch */
static const Seg DEL_B[] = { V(7,5,6), V(10,11,13), H(1,7,11) };
static const Seg ADD_B[] = { V(5,6,8), V(9,12,14), H(3,10,5), H(2,7,11) };
static const MazePatch PATCH_B = { DEL_B, sizeof(DEL_B)/sizeof(DEL_B[0]),
                                   ADD_B, sizeof(ADD_B)/sizeof(ADD_B[0]) };

/* Map C patch */
static const Seg DEL_C[] = {
    V(4,13,15), V(2,15,16),
    H(1,7,11), H(2,3,12), H(6,6,13), H(4,5,14), H(5,6,15), H(9,10,16)
};
static const Seg ADD_C[] = {
    V(6,9,12), V(8,7,9), H(1,5,14),
    H(1,5,11), H(7,7,11),
    H(1,1,12), H(3,3,12),
    H(3,4,13), H(6,6,13),
    H(1,3,14), H(5,5,14),
    H(2,4,15), H(6,6,15),
    H(4,7,16), H(9,10,16),
    V(4,13,13), V(4,15,15), V(2,15,15),
    H(1,2,9),
    H(2,2,9)
};
static const MazePatch PATCH_C = { DEL_C, sizeof(DEL_C)/sizeof(DEL_C[0]),
                                   ADD_C, sizeof(ADD_C)/sizeof(ADD_C[0]) };

/* Map D patch */
static const Seg DEL_D[] = {
    H(4,11,12), H(2,8,8), H(9,11,8), H(3,7,9), H(8,11,9),
    H(2,10,10), H(1,2,9)
};
static const Seg ADD_D[] = {
    H(4,7,12), H(9,11,12),
    H(2,5,8), H(7,8,8), H(9,10,8),
    H(3,4,9), H(6,7,9), H(2,2,9), H(8,10,9),
    H(2,5,10), H(7,10,10),
    V(6,8,8), V(10,9,10)
};
static const MazePatch PATCH_D = { DEL_D, sizeof(DEL_D)/sizeof(DEL_D[0]),
                                   ADD_D, sizeof(ADD_D)/sizeof(ADD_D[0]) };

typedef struct { const Seg* segs; size_t count; const char* name; } MazeDef;
static const MazeDef MAZES[4] = {
    { MAZE_SEGS, MAZE_SEGS_COUNT, "Map A"},
    { MAZE_SEGS, MAZE_SEGS_COUNT, "Map B"},
    { MAZE_SEGS, MAZE_SEGS_COUNT, "Map C"},
    { MAZE_SEGS, MAZE_SEGS_COUNT, "Map D"},
};
static const MazeDef* g_maze = &MAZES[0];
static uint8_t g_selectedMap = 0;

static inline bool ShouldDelete(const Seg* s, const Seg* delList, uint8_t n) {
    for (uint8_t i = 0; i < n; i++) if (SegEqual(s, &delList[i])) return true;
    return false;
}

static const MazePatch* Maze_GetPatch(uint8_t mapIndex) {
    switch (mapIndex) {
        case 1: return &PATCH_B;
        case 2: return &PATCH_C;
        case 3: return &PATCH_D;
        default: return NULL;
    }
}

/* ========= Ball ========= */
typedef struct { int16_t x, y, vx, vy; uint8_t r; } Ball;
static Ball g_ball;

/* ========= Top-3 ========= */
typedef struct { char name[NAME_MAX + 1]; uint16_t score_ms; bool used; } ScoreRec;
static ScoreRec g_top3[3] = { { "", 0, false }, { "", 0, false }, { "", 0, false } };

static void DrawTop3(void) {
    ClearWindow();
    oledC_DrawString(VIEW_X + 28, VIEW_Y + 2, 1, 1, (uint8_t*)"Top-3", OLEDC_COLOR_BLACK);
    const uint8_t rowH = 12;
    for (int i = 0; i < 3; i++) {
        uint8_t y = VIEW_Y + 16 + i*rowH;
        R(VIEW_X + 4, (uint8_t)(y - 1), (uint8_t)(VIEW_W - 8), (uint8_t)(rowH + 2), BACK_COLOR);
        char left[24];
        if (g_top3[i].used) snprintf(left, sizeof(left), "%d) %s", i + 1, g_top3[i].name);
        else snprintf(left, sizeof(left), "%d) ---", i + 1);
        oledC_DrawString(VIEW_X + 6, y, 1, 1, (uint8_t*)left, OLEDC_COLOR_NAVY);

        if (g_top3[i].used) {
            unsigned s = g_top3[i].score_ms / 1000;
            unsigned t1 = (g_top3[i].score_ms / 100) % 10;
            char tbuf[12];
            snprintf(tbuf, sizeof(tbuf), "%u.%us", s, t1);
            uint8_t tpx = (uint8_t)(strlen(tbuf) * CHAR_W);
            uint8_t tx = (uint8_t)(VIEW_X + VIEW_W - 2 - tpx);
            oledC_DrawString(tx, y, 1, 1, (uint8_t*)tbuf, OLEDC_COLOR_NAVY);
        }
    }
    oledC_DrawString(VIEW_X + 10, VIEW_Y + 55, 1, 1, (uint8_t*)"S1:2s Back", OLEDC_COLOR_DARKGREEN);
}

static inline bool AnyKeyEdge(uint8_t *s1_prev, uint8_t *s2_prev) {
    uint8_t s1_now = (BTN_S1 == 0) ? 0 : 1;
    uint8_t s2_now = (BTN_S2 == 0) ? 0 : 1;
    bool any = EdgePress(s1_prev, s1_now) || EdgePress(s2_prev, s2_now);
    return any;
}

/* ========= World <-> Screen ========= */
static inline bool WorldToScreen(int16_t wx, int16_t wy, uint8_t winY, uint8_t* sx, uint8_t* sy) {
    int16_t ssy = wy - (int16_t)winY;
    if (wx < 0 || wx >= VIEW_W) return false;
    if (ssy < 0 || ssy >= VIEW_H) return false;
    *sx = (uint8_t)wx; *sy = (uint8_t)ssy; return true;
}

static void DrawBall(uint8_t winY, uint16_t color) {
    uint8_t sx, sy;
    if (!WorldToScreen(g_ball.x, g_ball.y, winY, &sx, &sy)) return;
    int x0 = (int)sx - 2, y0 = (int)sy - 2;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    R((uint8_t)(VIEW_X + x0), (uint8_t)(VIEW_Y + y0), 5, 5, color);
}

/* ========= Timer/Blink ========= */
static uint32_t g_time_ms_left = 0;
static uint16_t g_last_tenths = 0xFFFF;
static bool g_invert = false;
static uint16_t g_blink_acc = 0;

/* Start/Finish world coords */
#define START_X  (WORLD_W - 7)
#define START_Y  (HUD_Y - VIEW_Y)
#define FINISH_X  X(1)
#define FINISH_Y  Y(17)

/* ========= Clear/Draw Helpers ========= */
static void ClearWindow(void) { R(VIEW_X, VIEW_Y, VIEW_W, VIEW_H, BACK_COLOR); }
static void ClearWindowAndMap(void) { ClearWindow(); memset(winMap, 0, sizeof(winMap)); }

static void DrawSegV_Map(uint8_t x, uint16_t y, uint16_t len, uint8_t winY, uint16_t color) {
    int y0 = y, y1 = y + (int)len - 1;
    int vis0 = (y0 < (int)winY) ? (int)winY : y0;
    int vis1 = (y1 > (int)(winY + VIEW_H - 1)) ? (int)(winY + VIEW_H - 1) : y1;
    if (vis0 > vis1) return;
    if (x >= VIEW_W) return;
    uint8_t x0 = x, x1 = (uint8_t)(x0 + (WALL_THICKNESS ? WALL_THICKNESS - 1 : 0));
    if (x1 >= VIEW_W) x1 = VIEW_W - 1;
    uint8_t sy0 = (uint8_t)(vis0 - winY);
    uint8_t h = (uint8_t)(vis1 - vis0 + 1);
    R((uint8_t)(VIEW_X + x0), (uint8_t)(VIEW_Y + sy0), (uint8_t)(x1 - x0 + 1), h, color);
    for (uint8_t dy = 0; dy < h; ++dy) {
        uint8_t sy = (uint8_t)(sy0 + dy);
        for (uint8_t xi = x0; xi <= x1; ++xi) winMap[sy][xi] = 1;
    }
}

static void DrawSegH_Map(int16_t x, uint16_t y, uint16_t len, uint8_t winY, uint16_t color) {
    if (y < winY || y > (uint16_t)(winY + VIEW_H - 1)) return;
    uint8_t sy = (uint8_t)(y - winY);
    int x0 = x; if (x0 < 0) x0 = 0; if (x0 > (VIEW_W - 1)) return;
    int x1 = x + (int)len - 1; if (x1 > (VIEW_W - 1)) x1 = (VIEW_W - 1); if (x1 < x0) return;
    uint8_t y0 = sy, y1 = (uint8_t)(y0 + (WALL_THICKNESS ? WALL_THICKNESS - 1 : 0));
    if (y1 >= VIEW_H) y1 = VIEW_H - 1;
    R((uint8_t)(VIEW_X + x0), (uint8_t)(VIEW_Y + y0), (uint8_t)(x1 - x0 + 1), (uint8_t)(y1 - y0 + 1), color);
    for (uint8_t yy = y0; yy <= y1; ++yy)
        for (int xi = x0; xi <= x1; ++xi) winMap[yy][(uint8_t)xi] = 1;
}

static inline void DrawMarkerClipped(uint8_t cx, uint8_t cy, uint16_t color) {
    int x0 = (int)cx - 2, y0 = (int)cy - 2, x1 = cx + 2, y1 = cy + 2;
    if (x1 < 0 || y1 < 0 || x0 >= VIEW_W || y0 >= VIEW_H) return;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 >= VIEW_W) x1 = VIEW_W - 1; if (y1 >= VIEW_H) y1 = VIEW_H - 1;
    R((uint8_t)(VIEW_X + x0), (uint8_t)(VIEW_Y + y0), (uint8_t)(x1 - x0 + 1), (uint8_t)(y1 - y0 + 1), color);
}

static void DrawTextAt(uint8_t sx, uint8_t sy, const char* s, uint16_t color) {
    R(VIEW_X + sx - 1, VIEW_Y + sy - 1, 36, 10, BACK_COLOR);
    oledC_DrawString(VIEW_X + sx, VIEW_Y + sy, 1, 1, (uint8_t*)s, color);
}

/* Full window draw + winMap fill */
static void DrawMazeWindowAndMap(uint8_t winY) {
    uint16_t BACK = g_invert ? OLEDC_COLOR_BLACK : BACK_COLOR;
    uint16_t WALL = g_invert ? OLEDC_COLOR_WHITE : WALL_COLOR;
    uint16_t BORDER = g_invert ? OLEDC_COLOR_WHITE : BORDER_COLOR;
    uint16_t STARTC = g_invert ? OLEDC_COLOR_WHITE : START_COLOR;
    uint16_t FINISHC = g_invert ? OLEDC_COLOR_WHITE : FINISH_COLOR;

    R(VIEW_X, VIEW_Y, VIEW_W, VIEW_H, BACK);
    memset(winMap, 0, sizeof(winMap));

    DrawSegV_Map(0, 0, WORLD_H, winY, BORDER);
    DrawSegV_Map(VIEW_W - 1, 0, WORLD_H, winY, BORDER);
    DrawSegH_Map(0, 0, WORLD_W, winY, BORDER);
    DrawSegH_Map(0, WORLD_H - 1, WORLD_W, winY, BORDER);

    const MazePatch* patch = Maze_GetPatch(g_selectedMap);
    for (size_t i = 0; i < g_maze->count; ++i) {
        const Seg* s = &g_maze->segs[i];
        if (patch && ShouldDelete(s, patch->del, patch->del_count)) continue;
        if (s->vertical) DrawSegV_Map(s->x, s->y, s->len, winY, WALL);
        else             DrawSegH_Map(s->x, s->y, s->len, winY, WALL);
    }
    if (patch) {
        for (uint8_t i = 0; i < patch->add_count; i++) {
            const Seg* s = &patch->add[i];
            if (s->vertical) DrawSegV_Map(s->x, s->y, s->len, winY, WALL);
            else             DrawSegH_Map(s->x, s->y, s->len, winY, WALL);
        }
    }

    /* START text */
    uint8_t sx, sy;
    if (START_Y >= winY && START_Y < (uint8_t)(winY + VIEW_H)) {
        if (WorldToScreen(START_X, START_Y, winY, &sx, &sy)) {
            if (sx > (uint8_t)(VIEW_W - 32)) sx = (uint8_t)(VIEW_W - 32);
            if (sy < 2) sy = 2;
            R(VIEW_X + sx - 1, VIEW_Y + sy - 1, 36, 10, BACK);
            oledC_DrawString(VIEW_X + sx, VIEW_Y + sy, 1, 1, (uint8_t*)"START", STARTC);
        }
    }
    /* FINISH marker + text */
    if (FINISH_Y >= winY && FINISH_Y < (uint16_t)(winY + VIEW_H)) {
        uint8_t sfx, sfy;
        if (WorldToScreen(FINISH_X, FINISH_Y, winY, &sfx, &sfy)) {
            DrawMarkerClipped(sfx, sfy, FINISHC);
            uint8_t tx = (sfx > 2) ? (uint8_t)(sfx - 2) : 0;
            uint8_t ty = (sfy <= VIEW_H - 12) ? (uint8_t)(sfy + 4) : (VIEW_H - 12);
            R(VIEW_X + (tx > 1 ? tx - 1 : 0), VIEW_Y + (ty > 1 ? ty - 1 : 0), 34, 12, BACK);
            oledC_DrawString(VIEW_X + tx, VIEW_Y + ty, 1, 1, (uint8_t*)"FINISH", FINISHC);
        }
    }
}

/* Compute elapsed time used (ms), clamped to 60s */
static uint16_t CalcScoreMs(void) {
    uint32_t allotted = (uint32_t)g_diff.timeSec * 1000u;
    uint32_t used = (allotted > g_time_ms_left) ? (allotted - g_time_ms_left) : 0;
    if (used > 60000u) used = 60000u;
    return (uint16_t)used;
}

static int Top3_Insert(const char* name, uint16_t score) {
    int pos = -1;
    for (int i = 0; i < 3; i++) {
        if (!g_top3[i].used || score < g_top3[i].score_ms) { pos = i; break; }
    }
    if (pos < 0) return -1;
    for (int j = 2; j > pos; --j) g_top3[j] = g_top3[j - 1];

    ScoreRec r; memset(&r, 0, sizeof(r));
    strncpy(r.name, name, NAME_MAX); r.name[NAME_MAX] = 0;
    r.score_ms = score; r.used = true; g_top3[pos] = r;
    return pos;
}

static void DrawHUD_Game(uint8_t winY) {
    (void)winY;
    uint32_t ms = g_time_ms_left;
    uint16_t tenths_total = (uint16_t)(ms / 100);
    uint16_t secs = (uint16_t)(ms / 1000);
    uint8_t t10 = (uint8_t)(tenths_total % 10);
    char buf[16];
    sprintf(buf, "%u.%u", (unsigned)secs, t10);
    R(HUD_X - 2, HUD_Y - 1, 40, 12, g_invert ? OLEDC_COLOR_BLACK : BACK_COLOR);
    uint16_t txt = g_invert ? OLEDC_COLOR_WHITE : OLEDC_COLOR_NAVY;
    oledC_DrawString(HUD_X, HUD_Y, 1, 1, (uint8_t*)buf, txt);
}

/* ========= ADC1 / POT (AN8/RB12) ========= */
#ifndef POT_AN
#define POT_AN 8
#endif

static void Pot_Init(void) {
#if POT_AN == 8
    ANSBbits.ANSB12 = 1;
    TRISBbits.TRISB12 = 1;
#else
#error "This snippet supports POT_AN==8 (RB12) only."
#endif
    AD1CON1 = 0; AD1CON2 = 0; AD1CON3 = 0;
    AD1CON1bits.FORM = 0;
    AD1CON1bits.SSRC = 0b111;
    AD1CON3bits.ADCS = 2;
    AD1CON3bits.SAMC = 16;
    AD1CHSbits.CH0SA = POT_AN;
    AD1CON1bits.ADON = 1;
}

static inline uint16_t Pot_ReadRaw(void) {
    AD1CHSbits.CH0SA = POT_AN;
    AD1CON1bits.SAMP = 1;
    DELAY_microseconds(5);
    AD1CON1bits.SAMP = 0;
    while (!AD1CON1bits.DONE);
    return (ADC1BUF0 & 0x03FF);
}

/* 3-item hysteresis (Difficulty) */
static inline uint8_t ReadPotMenuIndexHyst(uint8_t prev) {
    uint16_t a = Pot_ReadRaw(); // 0..1023
    const uint16_t T0 = 341, T1 = 682, H = 40;
    if (prev == 0) return (a > T0 + H) ? 1 : 0;
    if (prev == 1) {
        if (a < T0 - H) return 0;
        if (a > T1 + H) return 2;
        return 1;
    }
    return (a < T1 - H) ? 1 : 2;
}

/* Map POT to view Y (0..WORLD_H - VIEW_H), adaptive to min/max sweep */
static inline uint8_t ReadPotWinY(void) {
    static uint16_t a_min = 1023, a_max = 0;
    uint16_t a = Pot_ReadRaw();
    if (a < a_min) a_min = a;
    if (a > a_max) a_max = a;

    uint16_t span = (a_max > a_min) ? (a_max - a_min) : 1;
    uint16_t maxScroll = (WORLD_H - VIEW_H);
    if (maxScroll > 255) maxScroll = 255;

    uint32_t num = (uint32_t)(a - a_min) * maxScroll;
    uint16_t y = (uint16_t)(num / span);
    return (uint8_t)((y / 4) * 4); // step=4px for smoother redraws
}

/* Map selection (4-items) */
static inline uint8_t ReadPotMapIndex(void) {
    uint16_t adc = Pot_ReadRaw();
    uint8_t idx = (uint8_t)((adc * 4) / 1024);
    return (idx > 3) ? 3 : idx;
}
static inline uint8_t ReadPotMapIndexHyst(uint8_t prev) {
    const uint16_t T0 = 256, T1 = 512, T2 = 768, H = 30;
    uint16_t a = Pot_ReadRaw();
    switch (prev) {
        case 0: return (a > T0 + H) ? 1 : 0;
        case 1: if (a < T0 - H) return 0; if (a > T1 + H) return 2; return 1;
        case 2: if (a < T1 - H) return 1; if (a > T2 + H) return 3; return 2;
        default: return (a < T2 - H) ? 2 : 3;
    }
}

/* ========= Main Menu ========= */
static void DrawMapMenuStatic(void) {
    ClearWindow();
    oledC_DrawString(VIEW_X + 22, VIEW_Y + 2, 1, 1, (uint8_t*)"Select Map", OLEDC_COLOR_BLACK);
    const uint8_t rowH = 11;
    for (uint8_t i = 0; i < 4; i++) {
        uint8_t y = VIEW_Y + 16 + i*rowH;
        char line[24]; sprintf(line, "%s", MAZES[i].name);
        oledC_DrawString(VIEW_X + 15, y, 1, 1, (uint8_t*)line, OLEDC_COLOR_NAVY);
    }
    uint8_t yGreen = VIEW_Y + 16 + 4 * rowH + 3;
    uint8_t maxY = VIEW_Y + VIEW_H - 8; if (yGreen > maxY) yGreen = maxY;
    oledC_DrawString(VIEW_X + 12, yGreen, 1, 1, (uint8_t*)"S1/S2: Select", OLEDC_COLOR_DARKGREEN);
}

static void DrawMainMenuStatic(void) {
    ClearWindow();
    oledC_DrawString(VIEW_X + 18, VIEW_Y + 2, 1, 1, (uint8_t*)"Main Menu", OLEDC_COLOR_BLACK);
    const uint8_t rowH = 11;
    const char* items[4] = {"Start", "Difficulty", "Select Map", "Top-3"};
    for (uint8_t i = 0; i < 4; i++) {
        uint8_t y = VIEW_Y + 16 + i*rowH;
        oledC_DrawString(VIEW_X + 12, y, 1, 1, (uint8_t*)items[i], OLEDC_COLOR_NAVY);
    }
    uint8_t yGreen = VIEW_Y + 16 + 4 * rowH + 3;
    uint8_t maxY = VIEW_Y + VIEW_H - 8; if (yGreen > maxY) yGreen = maxY;
    oledC_DrawString(VIEW_X + 12, yGreen, 1, 1, (uint8_t*)"S1/S2: Select", OLEDC_COLOR_DARKGREEN);
}

static void UpdateMainMenuHighlight(uint8_t sel) {
    const uint8_t rowH = 11;
    R(VIEW_X + 2, VIEW_Y, 10, VIEW_H, OLEDC_COLOR_WHITE);
    uint8_t yNew = VIEW_Y + 16 + sel*rowH;
    oledC_DrawString(VIEW_X + 2, yNew, 1, 1, (uint8_t*)">", OLEDC_COLOR_NAVY);
}

static inline uint8_t ReadPotMainIndexHyst(uint8_t prev) {
    const uint16_t T0 = 256, T1 = 512, T2 = 768, H = 30;
    uint16_t a = Pot_ReadRaw();
    switch (prev) {
        case 0: return (a > T0 + H) ? 1 : 0;
        case 1: if (a < T0 - H) return 0; if (a > T1 + H) return 2; return 1;
        case 2: if (a < T1 - H) return 1; if (a > T2 + H) return 3; return 2;
        default: return (a < T2 - H) ? 2 : 3;
    }
}

static void DrawNameEntry_Minimal(uint16_t score_ms) {
    ClearWindow();
    char t[24];
    unsigned s = score_ms / 1000u;
    unsigned t1 = (score_ms / 100u) % 10u;
    snprintf(t, sizeof(t), "Time: %u.%us", s, t1);
    oledC_DrawString(VIEW_X + 10, VIEW_Y + 10, 1, 1, (uint8_t*)t, OLEDC_COLOR_BLACK);

    uint8_t li = PotToLetterIndex();
    char chosen[16];
    snprintf(chosen, sizeof(chosen), "Letter: %c", 'A' + li);
    oledC_DrawString(VIEW_X + 10, VIEW_Y + 28, 1, 1, (uint8_t*)chosen, OLEDC_COLOR_NAVY);

    oledC_DrawString(VIEW_X + 10, VIEW_Y + 46, 1, 1, (uint8_t*)"Rotate POT", OLEDC_COLOR_DARKGREEN);
    oledC_DrawString(VIEW_X + 10, VIEW_Y + 58, 1, 1, (uint8_t*)"S1:Next  S2:Prev", OLEDC_COLOR_DARKGREEN);
    oledC_DrawString(VIEW_X + 10, VIEW_Y + 70, 1, 1, (uint8_t*)"S1+S2:Save  S1:2s Back", OLEDC_COLOR_DARKGREEN);
}

/* ========= Difficulty Menu ========= */
static void DrawMenuStatic(void) {
    ClearWindow();
    oledC_DrawString(VIEW_X + 16, VIEW_Y + 2, 1, 1, (uint8_t*)"Difficulty", OLEDC_COLOR_BLACK);
    const uint8_t rowH = 11;
    for (uint8_t i = 0; i < 3; i++) {
        uint8_t y = VIEW_Y + 16 + i*rowH;
        char line[24];
        sprintf(line, "L%u  %2us  x%s", DIFF_TABLE[i].level, DIFF_TABLE[i].timeSec, DIFF_TABLE[i].speedStr);
        oledC_DrawString(VIEW_X + 7, y, 1, 1, (uint8_t*)line, OLEDC_COLOR_NAVY);
    }
    uint8_t yGreen = VIEW_Y + 20 + 3 * rowH + 3;
    uint8_t maxY = VIEW_Y + VIEW_H - 8; if (yGreen > maxY) yGreen = maxY;
    oledC_DrawString(VIEW_X + 12, yGreen, 1, 1, (uint8_t*)"S1/S2: Select", OLEDC_COLOR_DARKGREEN);
}

static void UpdateMenuHighlight(uint8_t sel) {
    const uint8_t rowH = 11;
    R(VIEW_X + 2, VIEW_Y, 10, VIEW_H, OLEDC_COLOR_WHITE);
    uint8_t yNew = VIEW_Y + 16 + sel*rowH;
    oledC_DrawString(VIEW_X + 2, yNew, 1, 1, (uint8_t*)">", OLEDC_COLOR_NAVY);
}

/* ========= Long-press (S1) ========= */
static inline bool UpdateLongPress(uint16_t dt_ms) {
    if (BTN_S1 == 0) {
        if (s1_hold_ms < 4000) s1_hold_ms += dt_ms;
        if (s1_hold_ms >= 2000) return true;
    } else {
        s1_hold_ms = 0;
    }
    return false;
}

/* ========= Collision ========= */
static inline bool BallVisible(uint8_t winY) { return (g_ball.y >= winY) && (g_ball.y < (int)winY + VIEW_H); }

static bool BallOverlapsWall(uint8_t winY, int16_t wx, int16_t wy) {
    uint8_t sx, sy;
    if (!WorldToScreen(wx, wy, winY, &sx, &sy)) return false;
    int x0 = (int)sx - 2, y0 = (int)sy - 2;
    for (int y = y0; y < y0 + 5; ++y) {
        for (int x = x0; x < x0 + 5; ++x) {
            if (x >= 0 && x < VIEW_W && y >= 0 && y < VIEW_H)
                if (winMap[y][(uint8_t)x]) return true;
        }
    }
    return false;
}

static void TryMoveBall(uint8_t winY, int8_t dx, int8_t dy) {
    int16_t nx = g_ball.x + dx;
    int16_t ny = g_ball.y + dy;
    if (!BallVisible(winY)) return;
    if (!BallOverlapsWall(winY, nx, ny)) {
        DrawBall(winY, BACK_COLOR);
        g_ball.x = nx; g_ball.y = ny;
        DrawBall(winY, OLEDC_COLOR_RED);
    }
}

/* ========= Input / Accelerometer ========= */
static int16_t g_ax_off = 0, g_ay_off = 0;

static inline int16_t clamp16(int16_t v, int16_t lo, int16_t hi) {
    if (v < lo) return lo; if (v > hi) return hi; return v;
}

static void Accel_CalibrateShort(void) {
    int32_t sx = 0, sy = 0;
    for (uint8_t i = 0; i < 16; i++) {
        sx += Accel_ReadAxis(REG_DATAX0);
        sy += Accel_ReadAxis(REG_DATAX0 + 2);
        DELAY_milliseconds(2);
    }
    g_ax_off = (int16_t)(sx / 16);
    g_ay_off = (int16_t)(sy / 16);
}

static inline void GetInputStep(int8_t* dx, int8_t* dy) {
    int16_t rx_raw = Accel_ReadAxis(REG_DATAX0);
    int16_t ry_raw = Accel_ReadAxis(REG_DATAX0 + 2);
    int16_t rx = AXIS_SIGN_X * (AXIS_SWAP_XY ? ry_raw : rx_raw);
    int16_t ry = AXIS_SIGN_Y * (AXIS_SWAP_XY ? rx_raw : ry_raw);
    rx -= g_ax_off; ry -= g_ay_off;

    static int16_t fx = 0, fy = 0;
    fx = fx + ((rx - fx) >> 3);
    fy = fy + ((ry - fy) >> 3);

    const int16_t DEAD = 35;
    int16_t sx = (abs(fx) < DEAD) ? 0 : fx;
    int16_t sy = (abs(fy) < DEAD) ? 0 : fy;

    const int16_t SCALE = 140;
    int16_t sp_num = 1, sp_den = 1;
    switch (g_diff.level) { case 1: sp_num = 4; sp_den = 5; break; case 3: sp_num = 6; sp_den = 5; break; default: break; }

    static int32_t accX = 0, accY = 0;
    const int32_t UNIT = (int32_t)SCALE * sp_den;
    accX += (int32_t)sx * sp_num;
    accY += (int32_t)sy * sp_num;

    int8_t stepX = 0, stepY = 0;
    if (accX) { int32_t qx = accX / UNIT; stepX = (int8_t)qx; accX -= qx*UNIT; }
    if (accY) { int32_t qy = accY / UNIT; stepY = (int8_t)qy; accY -= qy*UNIT; }

    if (stepX > 2) stepX = 2; if (stepX < -2) stepX = -2;
    if (stepY > 2) stepY = 2; if (stepY < -2) stepY = -2;

    if (stepX == 0 && abs(sx) > (DEAD + 20)) stepX = (sx > 0) - (sx < 0);
    if (stepY == 0 && abs(sy) > (DEAD + 20)) stepY = (sy > 0) - (sy < 0);

    *dx = stepX; *dy = stepY;
}

static void Accel_InitMinimal(void) {
    uint8_t devid = 0;
    for (uint8_t i = 0; i < 3; i++) { if (i2cReadSlaveRegister(ADXL_ADDR, REG_DEVID, &devid) == OK && devid == 0xE5) break; DELAY_milliseconds(5); }
    for (uint8_t i = 0; i < 3; i++) { if (i2cWriteSlave(ADXL_ADDR, REG_POWERCTL, 0x08) == OK) break; DELAY_milliseconds(5); }
    for (uint8_t i = 0; i < 3; i++) { if (i2cWriteSlave(ADXL_ADDR, REG_DATAFMT, 0x0B) == OK) break; DELAY_milliseconds(5); }
}

/* ========= Start Game ========= */
static inline void StartGameNow(void) {
    g_selectedMap = (g_selectedMap > 3) ? 0 : g_selectedMap;
    g_maze = &MAZES[g_selectedMap];
    g_lastWinY = 0xFF; g_winY = 0;
    ClearWindow(); s1_hold_ms = 0;
    gameJustEntered = true; menuDrawn = false;
    g_state = STATE_GAME;
}

static int Top3_WouldInsertPos(uint16_t score) {
    for (int i = 0; i < 3; i++) { if (!g_top3[i].used || score < g_top3[i].score_ms) return i; }
    return -1;
}

/* ========= MAIN ========= */
int main(void) {
    SYSTEM_Initialize();
    Buttons_Init();
    Pot_Init();
    i2c1_open();
    Accel_InitMinimal();
    g_diff = DIFF_DEFAULT;
    g_state = STATE_MAIN;

    oledC_setBackground(BACK_COLOR);
    oledC_clearScreen();
    R(VIEW_X - 1, VIEW_Y - 1, VIEW_W + 2, VIEW_H + 2, OLEDC_COLOR_SILVER);

    int8_t lastSel = -1;

    while (1) {

        /* ===== Difficulty Menu ===== */
        if (g_state == STATE_MENU) {
            static uint8_t s1_prev = 1, s2_prev = 1;

            if (!menuDrawn) {
                DrawMenuStatic();
                lastSel = -1; s1_prev = 1; s2_prev = 1;
                menuDrawn = true;
            }

            uint8_t sel = (lastSel < 0) ? 0 : ReadPotMenuIndexHyst((uint8_t)lastSel);
            if (sel != (uint8_t)lastSel) { UpdateMenuHighlight(sel); lastSel = (int8_t)sel; }

            uint8_t s1_now = (BTN_S1 == 0) ? 0 : 1;
            uint8_t s2_now = (BTN_S2 == 0) ? 0 : 1;
            bool pick = EdgePress(&s1_prev, s1_now) || EdgePress(&s2_prev, s2_now);

            if (pick) {
                g_diff = DIFF_TABLE[sel];
                menuDrawn = false; lastSel = -1; s1_hold_ms = 0;
                g_state = STATE_MAPSEL; ClearWindow();
            }
            DELAY_milliseconds(33);

        /* ===== Main Menu ===== */
        } else if (g_state == STATE_MAIN) {
            static bool mainDrawn = false;
            static int8_t lastSelMain = -1;
            static uint8_t s1_prev = 1, s2_prev = 1;

            if (!mainDrawn) {
                DrawMainMenuStatic();
                UpdateMainMenuHighlight(0);
                lastSelMain = 0; s1_prev = 1; s2_prev = 1;
                mainDrawn = true;
            }

            uint8_t sel = (lastSelMain < 0) ? 0 : ReadPotMainIndexHyst((uint8_t)lastSelMain);
            if (sel != (uint8_t)lastSelMain) { UpdateMainMenuHighlight(sel); lastSelMain = (int8_t)sel; }

            uint8_t s1_now = (BTN_S1 == 0) ? 0 : 1;
            uint8_t s2_now = (BTN_S2 == 0) ? 0 : 1;
            bool pick = EdgePress(&s1_prev, s1_now) || EdgePress(&s2_prev, s2_now);

            if (pick) {
                switch (sel) {
                    case 0: StartGameNow(); mainDrawn = false; lastSelMain = -1; DELAY_milliseconds(33); continue;
                    case 1: ClearWindow(); mainDrawn = false; lastSelMain = -1; g_state = STATE_MENU; break;
                    case 2: ClearWindow(); mainDrawn = false; lastSelMain = -1; g_state = STATE_MAPSEL; break;
                    case 3: ClearWindow(); mainDrawn = false; lastSelMain = -1; DrawTop3(); g_state = STATE_TOP3; break;
                }
            }
            DELAY_milliseconds(33);

        /* ===== Map Select ===== */
        } else if (g_state == STATE_MAPSEL) {
            static int8_t lastSelMap = -1;
            static uint8_t s1_prev = 1, s2_prev = 1;

            if (!menuDrawn) {
                DrawMapMenuStatic();
                lastSelMap = -1; s1_prev = 1; s2_prev = 1;
                menuDrawn = true;
            }

            uint8_t sel = (lastSelMap < 0) ? ReadPotMapIndex() : ReadPotMapIndexHyst((uint8_t)lastSelMap);
            if (sel != (uint8_t)lastSelMap) { UpdateMapMenuHighlight(sel); lastSelMap = (int8_t)sel; }

            uint8_t s1_now = (BTN_S1 == 0) ? 0 : 1;
            uint8_t s2_now = (BTN_S2 == 0) ? 0 : 1;
            bool pick = EdgePress(&s1_prev, s1_now) || EdgePress(&s2_prev, s2_now);

            if (pick) {
                g_selectedMap = sel;
                StartGameNow();
                menuDrawn = false; lastSelMap = -1;
                DELAY_milliseconds(33); continue;
            }
            DELAY_milliseconds(33);

        /* ===== Game ===== */
        } else if (g_state == STATE_GAME) {
            if (UpdateLongPress(33)) {
                g_invert = false; g_blink_acc = 0; s1_hold_ms = 0;
                oledC_clearScreen();
                R(VIEW_X - 1, VIEW_Y - 1, VIEW_W + 2, VIEW_H + 2, OLEDC_COLOR_SILVER);
                g_state = STATE_MAIN; DELAY_milliseconds(33); continue;
            }

            if (gameJustEntered) {
                oledC_clearScreen();
                R(VIEW_X - 1, VIEW_Y - 1, VIEW_W + 2, VIEW_H + 2, OLEDC_COLOR_SILVER);
                g_winY = 0; g_lastWinY = 0xFF;
                DrawMazeWindowAndMap(g_winY);

                g_ball.x = START_X - 5;
                g_ball.y = START_Y + 13;
                g_ball.vx = g_ball.vy = 0;
                g_ball.r = 2;

                DrawBall(g_winY, OLEDC_COLOR_RED);
                Accel_CalibrateShort();

                g_time_ms_left = (uint32_t)g_diff.timeSec * 1000u;
                g_last_tenths = 0xFFFF; g_invert = false; g_blink_acc = 0;

                DrawHUD_Game(g_winY);
                g_lastWinY = g_winY; gameJustEntered = false;
                DELAY_milliseconds(33); continue;
            }

            uint8_t newY = ReadPotWinY();
            bool needsRedraw =
#if REDRAW_ON_CHANGE
                    (newY != g_lastWinY);
#else
                    true;
#endif
            g_winY = newY;

            if (needsRedraw) {
                DrawMazeWindowAndMap(g_winY);
                DrawBall(g_winY, OLEDC_COLOR_RED);
                DrawHUD_Game(g_winY);
                g_lastWinY = g_winY;
            }

            int8_t dx, dy; GetInputStep(&dx, &dy);
            if (dx != 0) { int8_t sx = (dx > 0) ? 1 : -1; for (uint8_t i=0;i<(uint8_t)abs(dx);++i) TryMoveBall(g_winY, sx, 0); }
            if (dy != 0) { int8_t sy = (dy > 0) ? 1 : -1; for (uint8_t i=0;i<(uint8_t)abs(dy);++i) TryMoveBall(g_winY, 0, sy); }

            /* WIN check (gate near FINISH) */
            {
                const int y0 = FINISH_Y - 2, y1 = FINISH_Y + 2;
                const int x_gate = X(2);
                if (g_ball.y >= y0 && g_ball.y <= y1 && g_ball.x < x_gate) {
                    g_last_win_score = CalcScoreMs();
                    g_have_pending_score = true;
                    g_score_qualifies = (Top3_WouldInsertPos(g_last_win_score) >= 0);
                    g_state = STATE_WIN; s1_hold_ms = 0;
                    DrawEndScreen(true);
                    DELAY_milliseconds(33); continue;
                }
            }

            /* Timer + blink under 5s */
            const uint16_t dt_ms = 33;
            if (g_time_ms_left > 0) g_time_ms_left = (g_time_ms_left > dt_ms) ? (g_time_ms_left - dt_ms) : 0;

            if (g_time_ms_left == 0) {
                g_state = STATE_LOSE; s1_hold_ms = 0;
                DrawEndScreen(false);
                DELAY_milliseconds(33); continue;
            }

            bool need_full_redraw = false;
            if (g_time_ms_left > 0 && g_time_ms_left <= 5000) {
                g_blink_acc += dt_ms;
                while (g_blink_acc >= 250) { g_blink_acc -= 250; g_invert = !g_invert; need_full_redraw = true; }
            } else {
                if (g_invert) { g_invert = false; need_full_redraw = true; }
                g_blink_acc = 0;
            }

            uint16_t tenths_now = (uint16_t)(g_time_ms_left / 100);
            if (tenths_now != g_last_tenths) { DrawHUD_Game(g_winY); g_last_tenths = tenths_now; }

            if (need_full_redraw) {
                DrawMazeWindowAndMap(g_winY);
                DrawBall(g_winY, g_invert ? OLEDC_COLOR_WHITE : OLEDC_COLOR_RED);
                DrawHUD_Game(g_winY);
                g_lastWinY = g_winY;
            }

            DELAY_milliseconds(33);

        /* ===== WIN ===== */
        } else if (g_state == STATE_WIN) {
            static bool inited = false;
            static uint8_t s1_prev = 1, s2_prev = 1;

            if (!inited) { s1_prev = 1; s2_prev = 1; inited = true; }

            if (AnyKeyEdge(&s1_prev, &s2_prev)) {
                DrawScoreScreen(g_last_win_score, g_score_qualifies);
                g_state = STATE_SCORE; inited = false;
                DELAY_milliseconds(33); continue;
            }
            if (UpdateLongPress(33)) {
                g_invert = false; g_blink_acc = 0; g_lastWinY = 0xFF; s1_hold_ms = 0;
                oledC_clearScreen();
                R(VIEW_X - 1, VIEW_Y - 1, VIEW_W + 2, VIEW_H + 2, OLEDC_COLOR_SILVER);
                g_state = STATE_MAIN; inited = false;
            }
            DELAY_milliseconds(33);

        /* ===== LOSE ===== */
        } else if (g_state == STATE_LOSE) {
            static bool inited = false;
            static uint8_t s1_prev = 1, s2_prev = 1;

            if (!inited) { s1_prev = 1; s2_prev = 1; inited = true; }

            if (AnyKeyEdge(&s1_prev, &s2_prev)) {
                g_invert = false; g_blink_acc = 0; g_lastWinY = 0xFF; s1_hold_ms = 0;
                oledC_clearScreen();
                R(VIEW_X - 1, VIEW_Y - 1, VIEW_W + 2, VIEW_H + 2, OLEDC_COLOR_SILVER);
                g_state = STATE_MAIN; inited = false; DELAY_milliseconds(33); continue;
            }
            if (UpdateLongPress(33)) {
                g_invert = false; g_blink_acc = 0; g_lastWinY = 0xFF; s1_hold_ms = 0;
                oledC_clearScreen();
                R(VIEW_X - 1, VIEW_Y - 1, VIEW_W + 2, VIEW_H + 2, OLEDC_COLOR_SILVER);
                g_state = STATE_MAIN; inited = false;
            }
            DELAY_milliseconds(33);

        /* ===== NAME ENTRY ===== */
        } else if (g_state == STATE_NAMEENTRY) {
            if (!g_have_pending_score) {
                g_state = STATE_MAIN;
                oledC_clearScreen();
                R(VIEW_X - 1, VIEW_Y - 1, VIEW_W + 2, VIEW_H + 2, OLEDC_COLOR_SILVER);
                DELAY_milliseconds(33); continue;
            }

            static bool inited = false;
            static uint8_t last_li = 255;
            static uint8_t s1_prev = 1, s2_prev = 1;
            static uint16_t chord_ms = 0;

            if (!inited) {
                memset(g_name_buf, 0, sizeof(g_name_buf));
                g_name_len = 0; g_cursor = 0;

                oledC_clearScreen();
                R(VIEW_X - 1, VIEW_Y - 1, VIEW_W + 2, VIEW_H + 2, OLEDC_COLOR_SILVER);

                DrawNameEntry_Static(g_last_win_score);

                uint8_t li0 = PotToLetterIndex();
                DrawNameEntry_UpdateLetter(li0);
                DrawNameEntry_UpdateName();
                last_li = li0;

                s1_prev = 1; s2_prev = 1; chord_ms = 0; inited = true;
            }

            uint8_t li = PotToLetterIndex();
            if (li != last_li) {
                DrawNameEntry_UpdateLetter(li);
                if (g_cursor < NAME_MAX) {
                    if (g_cursor >= g_name_len) { g_name_len = g_cursor + 1; g_name_buf[g_cursor] = 0; }
                    g_name_buf[g_cursor] = (char)('A' + li);
                    DrawNameEntry_UpdateName();
                }
                last_li = li;
            }

            uint8_t s1_now = (BTN_S1 == 0) ? 0 : 1;
            uint8_t s2_now = (BTN_S2 == 0) ? 0 : 1;

            if (both_down(s1_now, s2_now)) {
                if (chord_ms < 5000) chord_ms += 33;
                if (chord_ms >= 300) {
                    if (g_name_len == 0) {
                        strncpy(g_name_buf, "YOU", NAME_MAX);
                        g_name_len = (uint8_t)strlen(g_name_buf);
                    }
                    Top3_Insert(g_name_buf, g_last_win_score);
                    g_have_pending_score = false; inited = false;

                    oledC_clearScreen();
                    R(VIEW_X - 1, VIEW_Y - 1, VIEW_W + 2, VIEW_H + 2, OLEDC_COLOR_SILVER);
                    DrawTop3(); g_state = STATE_TOP3;
                    DELAY_milliseconds(33); continue;
                }
            } else {
                chord_ms = 0;
            }

            bool s1_edge = (s1_prev == 1 && s1_now == 0);
            bool s2_edge = (s2_prev == 1 && s2_now == 0);

            if (s1_edge) {
                if (g_cursor + 1 < NAME_MAX) {
                    g_cursor++;
                    if (g_cursor > g_name_len) g_name_len = g_cursor;
                }
                DrawNameEntry_UpdateName();
            }
            if (s2_edge) {
                if (g_cursor > 0) g_cursor--;
                DrawNameEntry_UpdateName();
            }

            s1_prev = s1_now; s2_prev = s2_now;
            DELAY_milliseconds(33);

        /* ===== SCORE SCREEN ===== */
        } else if (g_state == STATE_SCORE) {
            static bool inited = false;
            static uint8_t s1_prev = 1, s2_prev = 1;

            if (!inited) { s1_prev = 1; s2_prev = 1; inited = true; }

            if (AnyKeyEdge(&s1_prev, &s2_prev)) {
                oledC_clearScreen();
                R(VIEW_X - 1, VIEW_Y - 1, VIEW_W + 2, VIEW_H + 2, OLEDC_COLOR_SILVER);
                g_state = g_score_qualifies ? STATE_NAMEENTRY : STATE_MAIN;
                inited = false; DELAY_milliseconds(33); continue;
            }

            if (UpdateLongPress(33)) {
                g_invert = false; g_blink_acc = 0; g_lastWinY = 0xFF; s1_hold_ms = 0;
                oledC_clearScreen();
                R(VIEW_X - 1, VIEW_Y - 1, VIEW_W + 2, VIEW_H + 2, OLEDC_COLOR_SILVER);
                g_state = STATE_MAIN; inited = false;
            }
            DELAY_milliseconds(33);

        /* ===== TOP-3 ===== */
        } else if (g_state == STATE_TOP3) {
            if (UpdateLongPress(33)) {
                s1_hold_ms = 0;
                oledC_clearScreen();
                R(VIEW_X - 1, VIEW_Y - 1, VIEW_W + 2, VIEW_H + 2, OLEDC_COLOR_SILVER);
                g_state = STATE_MAIN;
            }
            DELAY_milliseconds(33);
        }
    }
}
