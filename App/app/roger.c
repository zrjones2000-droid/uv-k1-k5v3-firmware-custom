/* User-editable roger beep: up to ROGER_STEPS notes or rests.
 * Licensed under the Apache License, Version 2.0.
 *
 * Keys: UP/DOWN change value, MENU pitch <-> length, 1..6 pick a step,
 *       * preview on the speaker, hold # reset, EXIT save and leave,
 *       PTT leave without saving.
 */
#include <string.h>

#include "app/roger.h"
#if defined(ENABLE_UART) || defined(ENABLE_USB)
    #include "app/uart.h"
#endif
#ifdef ENABLE_FEAT_F4HWN_K5VIEWER
    #include "k5viewer.h"
#endif
#include "audio.h"
#include "driver/backlight.h"
#include "driver/bk4819-regs.h"
#include "driver/gpio.h"
#include "driver/keyboard.h"
#include "driver/py25q16.h"
#include "driver/st7565.h"
#include "driver/system.h"
#include "external/printf/printf.h"
#include "misc.h"
#include "settings.h"
#include "ui/helper.h"

#define ROGER_ADDR      0x00A1A0u   // unused space in the settings sector
#define ROGER_MAGIC     0x52u
#define ROGER_STEPS     6u

#define FREQ_MIN        300u        // Hz; 0 means a rest
#define FREQ_MAX        3000u
#define FREQ_STEP       10u
#define TICKS_MAX       30u         // length in 10 ms units; 0 means unused

typedef struct {
    uint8_t magic;
    uint8_t ticks[ROGER_STEPS];
    uint8_t pad;
    uint16_t freq[ROGER_STEPS];
} Roger_t;

static void Defaults(Roger_t *r)
{
    memset(r, 0, sizeof(*r));
    r->magic    = ROGER_MAGIC;
    r->freq[0]  = 1540;     // same two notes as the stock ROGER setting
    r->ticks[0] = 8;
    r->freq[1]  = 1310;
    r->ticks[1] = 8;
}

static void Load(Roger_t *r)
{
    PY25Q16_ReadBuffer(ROGER_ADDR, r, sizeof(*r));

    bool ok = r->magic == ROGER_MAGIC;
    for (unsigned int i = 0; ok && i < ROGER_STEPS; i++)
        ok = r->ticks[i] <= TICKS_MAX &&
             (r->freq[i] == 0 || (r->freq[i] >= FREQ_MIN && r->freq[i] <= FREQ_MAX));

    if (!ok)
        Defaults(r);
}

static void PlaySteps(const Roger_t *r)
{
    for (unsigned int i = 0; i < ROGER_STEPS; i++) {
        const unsigned int ms = r->ticks[i] * 10u;
        if (ms == 0)
            continue;
        if (r->freq[i])
            BK4819_PlayToneRaw(r->freq[i], ms);   // leaves TX muted
        else
            SYSTEM_DelayMs(ms);
    }
}

// Same radio setup as the stock two-tone roger (BK4819_PlayRogerNormal).
void ROGER_PlayOnAir(BK4819_FilterBandwidth_t Bandwidth)
{
    Roger_t r;
    Load(&r);

    BK4819_EnterTxMute();
    BK4819_SetAF(BK4819_AF_MUTE);

    const uint8_t gain = (Bandwidth == BK4819_FILTER_BW_WIDE) ? 32u : 67u;

    if (Bandwidth == BK4819_FILTER_BW_WIDE)
        BK4819_SetFilterBandwidth(BK4819_FILTER_BW_NARROW, true);

    BK4819_EnableTXLink();
    SYSTEM_DelayMs(50);
    BK4819_WriteRegister(BK4819_REG_70,
        BK4819_REG_70_ENABLE_TONE1 | (gain << BK4819_REG_70_SHIFT_TONE1_TUNING_GAIN));

    PlaySteps(&r);

    BK4819_WriteRegister(BK4819_REG_70, 0x0000);
    if (Bandwidth == BK4819_FILTER_BW_WIDE)
        BK4819_SetFilterBandwidth(Bandwidth, true);
    BK4819_WriteRegister(BK4819_REG_30, 0xC1FE);
}

// Speaker only, nothing is transmitted.
static void Preview(const Roger_t *r)
{
    BK4819_PrepareToPlayTone(true);
    AUDIO_AudioPathOn();
    SYSTEM_DelayMs(60);     // amplifier warm-up
    PlaySteps(r);
    AUDIO_AudioPathOff();
    BK4819_TurnsOffTones_TurnsOnRX();
}

static void Draw(const Roger_t *r, unsigned int sel, bool editLen)
{
    char s[24];

    UI_DisplayClear();
    UI_StatusClear();
    GUI_DisplaySmallest("ROGER EDITOR", 2, 1, true, true);
    GUI_DisplaySmallest(editLen ? "SET LENGTH" : "SET PITCH", 84, 1, true, true);

    for (unsigned int i = 0; i < ROGER_STEPS; i++) {
        const bool on = i == sel;

        if (r->freq[i])
            sprintf(s, "%c%u %4uHz %3ums", on ? '>' : ' ', i + 1, r->freq[i], r->ticks[i] * 10u);
        else
            sprintf(s, "%c%u   REST %3ums", on ? '>' : ' ', i + 1, r->ticks[i] * 10u);

        UI_PrintStringSmallNormal(s, 2, 0, i);
    }

    UI_PrintStringSmallBold("*PLAY  EXIT:SAVE", 0, 127, 6);

    ST7565_BlitStatusLine();
    ST7565_BlitFullScreen();
#ifdef ENABLE_FEAT_F4HWN_K5VIEWER
    K5VIEWER_Update(false);
#endif
}

static void Change(Roger_t *r, unsigned int sel, bool editLen, int dir)
{
    if (editLen) {
        const int t = r->ticks[sel] + dir;
        if (t >= 0 && t <= (int)TICKS_MAX)
            r->ticks[sel] = t;
        return;
    }

    int f = r->freq[sel];
    if (dir > 0)
        f = (f == 0) ? (int)FREQ_MIN : f + (int)FREQ_STEP;
    else
        f = (f <= (int)FREQ_MIN) ? 0 : f - (int)FREQ_STEP;

    if (f <= (int)FREQ_MAX)
        r->freq[sel] = f;
}

static void WaitRelease(void)
{
    while (KEYBOARD_Poll() != KEY_INVALID || GPIO_IsPttPressed())
        SYSTEM_DelayMs(10);
}

void APP_RunRogerEditor(void)
{
    Roger_t r, saved;
    Load(&r);
    saved = r;

    unsigned int sel     = 0;
    bool         editLen = false;
    bool         redraw  = true;
    KEY_Code_t   prev    = KEY_INVALID;
    unsigned int held    = 0;

    WaitRelease();          // the MENU press that opened the editor

    for (;;) {
#if defined(ENABLE_UART) || defined(ENABLE_USB)
        UART_ServiceCommands();
#endif
#ifdef ENABLE_FEAT_F4HWN_K5VIEWER
        K5VIEWER_ParseInput();
#endif
        if (GPIO_IsPttPressed()) {
            r = saved;
            break;
        }

        if (redraw) {
            Draw(&r, sel, editLen);
            redraw = false;
        }

        const KEY_Code_t key = KEYBOARD_Poll();
        held = (key == prev) ? held + 1 : 0;
        const bool pressed = key != prev;
        const bool repeat  = held > 12 && (held % 3) == 0;   // after ~0.4 s
        prev = key;

        if (key != KEY_INVALID) {
            if (pressed)
                BACKLIGHT_TurnOn();

            if (key == KEY_UP || key == KEY_DOWN) {
                if (pressed || repeat) {
                    // Honour the menu's navigation direction (K1 vs K5 layout)
                    const int dir = (key == KEY_UP) ? 1 : -1;
                    Change(&r, sel, editLen, gEeprom.SET_NAV ? dir : -dir);
                    redraw = true;
                }
            }
            else if (key == KEY_F) {            // '#'
                if (held == 30) {
                    Defaults(&r);
                    redraw = true;
                }
            }
            else if (pressed) {
                if (key == KEY_EXIT)
                    break;
                if (key == KEY_MENU)
                    editLen = !editLen;
                else if (key == KEY_STAR)
                    Preview(&r);
                else if (key >= KEY_1 && key <= KEY_6)
                    sel = key - KEY_1;
                redraw = true;
            }
        }

        SYSTEM_DelayMs(30);
    }

    if (memcmp(&r, &saved, sizeof(r)) != 0)
        PY25Q16_WriteBuffer(ROGER_ADDR, &r, sizeof(r), false);

    WaitRelease();          // do not let EXIT/PTT reach the menu
    gFlagReconfigureVfos = true;
}
