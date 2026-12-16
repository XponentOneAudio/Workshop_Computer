// Inkblot: Launchpad USB host driver and LED renderer. Runs entirely on
// core 1.
//
// The driver is taken from 116_Butter_Knife (proven on a Rev 1.1 Computer
// with a Launchpad X). Only the rendering and the main loop are Inkblot's.
//
// The MIDI host class driver follows the one in 33_drumdrum (Pico SDK
// 2.2.0 / TinyUSB 0.18 has no MIDI host driver of its own), adding an
// OUT endpoint so we can light the Launchpad's LEDs and put it into
// Programmer mode.
//
// Launchpad Programmer mode layout (Launchpad X and Mini MK3):
//
//    91 92 93 94 95 96 97 98 | 99 (logo)        <- top row, CC
//    81 82 83 84 85 86 87 88 | 89               <- right column, CC
//    ...                     | ..
//    11 12 13 14 15 16 17 18 | 19
//
// Grid pads send/receive notes 11..88 (row*10 + column, row 1 at the
// bottom). The buttons send/receive CCs. An LED is lit by sending the
// same note/CC back on channel 1 with the palette colour as the value.

#include "launchpad.h"
#include "storage.h"
#include "shared.h"
#include "scenes.h"

#include "tusb.h"
#include "host/usbh_pvt.h"
#include "class/midi/midi.h"
#include "bsp/board_api.h"
#include "pico/time.h"

#include <string.h>

// ── Palette colours (Launchpad default palette) ──────────────────────
enum : uint8_t {
    C_OFF = 0, C_DIM = 1, C_GREY = 2, C_WHITE = 3,
    C_RED = 5, C_RED_DIM = 7,
    C_ORANGE = 9, C_ORANGE_DIM = 11,
    C_YELLOW = 13, C_YELLOW_DIM = 15,
    C_GREEN = 21, C_GREEN_DIM = 23,
    C_CYAN = 37, C_CYAN_DIM = 39,
    C_BLUE = 45, C_BLUE_DIM = 47,
    C_PURPLE = 49, C_PURPLE_DIM = 51,
    C_MAGENTA = 53, C_MAGENTA_DIM = 55,
    C_PINK = 57, C_PINK_DIM = 59,
};

// ── Driver state ─────────────────────────────────────────────────────
static volatile bool s_connected = false;
static bool     s_fresh       = false;  // just configured: send setup
static uint8_t  s_dev_addr    = 0;
static uint8_t  s_ep_in       = 0;
static uint8_t  s_ep_out      = 0;
static uint16_t s_ep_in_size  = 64;
static uint16_t s_ep_out_size = 64;
static uint8_t  s_num_cables  = 1;      // embedded jacks on the OUT endpoint
static int8_t   s_led_cable   = -1;     // learnt from incoming pad messages
static uint8_t  s_last_itf    = TUSB_INDEX_INVALID_8;

static uint8_t  s_rx_buf[64];
static uint8_t  s_tx_buf[64];
static volatile bool s_tx_busy = false;

// Outgoing USB-MIDI event packets waiting for the OUT endpoint.
static uint8_t  s_stage[1024];
static uint16_t s_stage_len = 0;

// LED colour last sent, indexed by note/CC 0..99 (0xFF = unknown).
static uint8_t  s_sent[100];

// ── Event queue producer ─────────────────────────────────────────────
static void PushEvent(uint8_t type, uint8_t d1, uint8_t d2)
{
    uint32_t head = gEvents.head;
    uint32_t next = (head + 1) & (EVENT_QUEUE_SIZE - 1);
    if (next == gEvents.tail) return;   // full: drop
    gEvents.buf[head] = PackEvent(type, d1, d2);
    __dmb();
    gEvents.head = next;
}

// ── Outgoing packets ─────────────────────────────────────────────────
static bool StagePacket(uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3)
{
    if (s_stage_len + 4u > sizeof(s_stage)) return false;
    uint8_t* p = &s_stage[s_stage_len];
    p[0] = b0; p[1] = b1; p[2] = b2; p[3] = b3;
    s_stage_len += 4;
    return true;
}

// Pack a complete SysEx message into USB-MIDI packets on one cable.
static void StageSysex(uint8_t cable, const uint8_t* msg, int len)
{
    int i = 0;
    while (len - i > 3) {
        StagePacket((uint8_t)((cable << 4) | MIDI_CIN_SYSEX_START), msg[i], msg[i + 1], msg[i + 2]);
        i += 3;
    }
    int rem = len - i;
    uint8_t cin = (rem == 1) ? MIDI_CIN_SYSEX_END_1BYTE
                : (rem == 2) ? MIDI_CIN_SYSEX_END_2BYTE
                             : MIDI_CIN_SYSEX_END_3BYTE;
    StagePacket((uint8_t)((cable << 4) | cin),
                msg[i],
                rem > 1 ? msg[i + 1] : 0,
                rem > 2 ? msg[i + 2] : 0);
}

static void FlushOut(void)
{
    if (!s_connected || s_ep_out == 0 || s_tx_busy || s_stage_len == 0) return;
    uint16_t max = s_ep_out_size < sizeof(s_tx_buf) ? s_ep_out_size : (uint16_t)sizeof(s_tx_buf);
    max &= (uint16_t)~3u;
    uint16_t n = s_stage_len < max ? s_stage_len : max;
    memcpy(s_tx_buf, s_stage, n);
    if (!usbh_edpt_claim(s_dev_addr, s_ep_out)) return;
    if (!usbh_edpt_xfer(s_dev_addr, s_ep_out, s_tx_buf, n)) {
        usbh_edpt_release(s_dev_addr, s_ep_out);
        return;
    }
    s_tx_busy = true;
    memmove(s_stage, s_stage + n, s_stage_len - n);
    s_stage_len = (uint16_t)(s_stage_len - n);
}

// ── Incoming packets ─────────────────────────────────────────────────
static void RearmRx(void)
{
    if (!s_connected || s_ep_in == 0) return;
    if (!usbh_edpt_claim(s_dev_addr, s_ep_in)) return;
    uint16_t len = s_ep_in_size > sizeof(s_rx_buf) ? (uint16_t)sizeof(s_rx_buf) : s_ep_in_size;
    if (!usbh_edpt_xfer(s_dev_addr, s_ep_in, s_rx_buf, len)) {
        usbh_edpt_release(s_dev_addr, s_ep_in);
    }
}

// Incoming SysEx is collected here; the only message we care about is the
// Launchpad's reply to a mode readback: F0 00 20 29 02 <dev> 0E <mode> F7.
static uint8_t  s_sx[16];
static uint8_t  s_sx_len = 0;
static volatile int8_t s_lp_mode = -1;   // -1 unknown, 0 Live, 1 Programmer
static volatile bool   s_mode_reply = false;

static void SysexBytes(const uint8_t* b, int n, bool end)
{
    for (int i = 0; i < n; i++) {
        if (b[i] == 0xF0) s_sx_len = 0;
        if (s_sx_len < sizeof(s_sx)) s_sx[s_sx_len++] = b[i];
    }
    if (!end) return;
    if (s_sx_len == 9 && s_sx[0] == 0xF0 && s_sx[1] == 0x00 && s_sx[2] == 0x20 &&
        s_sx[3] == 0x29 && s_sx[4] == 0x02 && (s_sx[5] == 0x0C || s_sx[5] == 0x0D) &&
        s_sx[6] == 0x0E && s_sx[8] == 0xF7) {
        s_lp_mode = (int8_t)s_sx[7];
        s_mode_reply = true;
    }
    s_sx_len = 0;
}

static void HandlePacket(const uint8_t* p)
{
    uint8_t cable = p[0] >> 4;
    uint8_t cin   = p[0] & 0x0F;
    uint8_t d1    = p[2] & 0x7F;
    uint8_t d2    = p[3] & 0x7F;

    if (cin == MIDI_CIN_NOTE_ON || cin == MIDI_CIN_NOTE_OFF) {
        if (cin == MIDI_CIN_NOTE_OFF) d2 = 0;
        uint8_t row = d1 / 10, col = d1 % 10;
        if (row >= 1 && row <= 8 && col >= 1 && col <= 8) {
            s_led_cable = (int8_t)cable;
            PushEvent(EV_PAD, d1, d2);
        }
    } else if (cin == MIDI_CIN_CONTROL_CHANGE) {
        s_led_cable = (int8_t)cable;
        PushEvent(EV_BUTTON, d1, d2);
    } else if (cin == MIDI_CIN_SYSEX_START) {
        SysexBytes(&p[1], 3, false);
    } else if (cin == MIDI_CIN_SYSEX_END_1BYTE) {
        SysexBytes(&p[1], 1, true);
    } else if (cin == MIDI_CIN_SYSEX_END_2BYTE) {
        SysexBytes(&p[1], 2, true);
    } else if (cin == MIDI_CIN_SYSEX_END_3BYTE) {
        SysexBytes(&p[1], 3, true);
    }
    // Aftertouch etc. are ignored.
}

static void ClearDriverState(void)
{
    s_connected   = false;
    s_fresh       = false;
    s_dev_addr    = 0;
    s_ep_in       = 0;
    s_ep_out      = 0;
    s_ep_in_size  = 64;
    s_ep_out_size = 64;
    s_num_cables  = 1;
    s_led_cable   = -1;
    s_last_itf    = TUSB_INDEX_INVALID_8;
    s_tx_busy     = false;
    s_stage_len   = 0;
    s_sx_len      = 0;
    s_lp_mode     = -1;
    s_mode_reply  = false;
}

// ── TinyUSB class driver callbacks ───────────────────────────────────
static bool DrvInit(void)   { ClearDriverState(); return true; }
static bool DrvDeinit(void) { ClearDriverState(); return true; }

static bool DrvOpen(uint8_t rhport, uint8_t dev_addr,
                    tusb_desc_interface_t const* itf_desc, uint16_t max_len)
{
    (void)rhport;
    if (itf_desc->bInterfaceClass != TUSB_CLASS_AUDIO) return false;
    if (itf_desc->bInterfaceSubClass != 1 && itf_desc->bInterfaceSubClass != 3) return false;
    if (s_connected || s_dev_addr != 0) return false;   // one device only

    uint8_t const* p   = (uint8_t const*)itf_desc;
    uint8_t const* end = p + max_len;

    // Find the MIDIStreaming interface.
    uint8_t ms_itf = TUSB_INDEX_INVALID_8;
    while (p < end) {
        if (tu_desc_type(p) == TUSB_DESC_INTERFACE) {
            tusb_desc_interface_t const* itf = (tusb_desc_interface_t const*)p;
            if (itf->bInterfaceClass == TUSB_CLASS_AUDIO && itf->bInterfaceSubClass == 3) {
                ms_itf = itf->bInterfaceNumber;
                p = tu_desc_next(p);
                break;
            }
        }
        p = tu_desc_next(p);
    }
    if (ms_itf == TUSB_INDEX_INVALID_8) return false;

    // Bulk endpoints, and the class-specific endpoint descriptor that
    // follows each one (it says how many virtual cables it carries).
    uint8_t  ep_in = 0, ep_out = 0;
    uint16_t in_size = 64, out_size = 64;
    uint8_t  cables = 1;
    bool     last_was_out = false;
    while (p < end) {
        uint8_t dt = tu_desc_type(p);
        if (dt == TUSB_DESC_INTERFACE) break;
        if (dt == TUSB_DESC_ENDPOINT) {
            tusb_desc_endpoint_t const* ep = (tusb_desc_endpoint_t const*)p;
            last_was_out = false;
            if (ep->bmAttributes.xfer == TUSB_XFER_BULK) {
                if (!tuh_edpt_open(dev_addr, ep)) return false;
                if (tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_IN) {
                    ep_in   = ep->bEndpointAddress;
                    in_size = tu_edpt_packet_size(ep);
                } else {
                    ep_out   = ep->bEndpointAddress;
                    out_size = tu_edpt_packet_size(ep);
                    last_was_out = true;
                }
            }
        } else if (dt == TUSB_DESC_CS_ENDPOINT && last_was_out && p[0] >= 4) {
            cables = p[3] ? p[3] : 1;   // bNumEmbMIDIJack
            if (cables > 16) cables = 16;
        }
        p = tu_desc_next(p);
    }
    if (ep_in == 0) return false;

    s_dev_addr    = dev_addr;
    s_ep_in       = ep_in;
    s_ep_out      = ep_out;
    s_ep_in_size  = in_size;
    s_ep_out_size = out_size;
    s_num_cables  = cables;
    s_last_itf    = ms_itf;
    return true;
}

static bool DrvSetConfig(uint8_t dev_addr, uint8_t itf_num)
{
    (void)itf_num;
    s_connected = true;
    s_fresh     = true;
    RearmRx();
    // Return the highest interface we claimed (see 33_drumdrum).
    usbh_driver_set_config_complete(dev_addr, s_last_itf);
    return true;
}

static bool DrvXferCb(uint8_t dev_addr, uint8_t ep_addr, xfer_result_t result, uint32_t xferred)
{
    (void)dev_addr;
    if (ep_addr == s_ep_out) {
        s_tx_busy = false;
        return true;
    }
    if (ep_addr != s_ep_in) return true;
    if (result == XFER_RESULT_SUCCESS) {
        for (uint32_t i = 0; i + 4 <= xferred; i += 4)
            HandlePacket(&s_rx_buf[i]);
    }
    RearmRx();
    return true;
}

static void DrvClose(uint8_t dev_addr)
{
    if (dev_addr == s_dev_addr) {
        ClearDriverState();
        gS.lpConnected = 0;
        gS.lpProgrammer = 0;
        PushEvent(EV_DISCONNECT, 0, 0);
    }
}

static usbh_class_driver_t const s_drivers[] = {
    { "MIDI", DrvInit, DrvDeinit, DrvOpen, DrvSetConfig, DrvXferCb, DrvClose },
};

extern "C" usbh_class_driver_t const* usbh_app_driver_get_cb(uint8_t* driver_count)
{
    *driver_count = (uint8_t)(sizeof(s_drivers) / sizeof(s_drivers[0]));
    return s_drivers;
}

// ── Programmer mode ──────────────────────────────────────────────────
static void EnterProgrammerMode(void)
{
    // Launchpad X is device 0x0C, Launchpad Mini MK3 is 0x0D. Each
    // ignores the other's message, so send both on every cable.
    static const uint8_t lpx[]  = {0xF0, 0x00, 0x20, 0x29, 0x02, 0x0C, 0x0E, 0x01, 0xF7};
    static const uint8_t mini[] = {0xF0, 0x00, 0x20, 0x29, 0x02, 0x0D, 0x0E, 0x01, 0xF7};
    for (uint8_t c = 0; c < s_num_cables; c++) {
        StageSysex(c, lpx, sizeof(lpx));
        StageSysex(c, mini, sizeof(mini));
    }
}

// Ask the Launchpad which mode it's in (it answers with the same message
// plus the mode byte).
static void RequestMode(void)
{
    static const uint8_t lpx[]  = {0xF0, 0x00, 0x20, 0x29, 0x02, 0x0C, 0x0E, 0xF7};
    static const uint8_t mini[] = {0xF0, 0x00, 0x20, 0x29, 0x02, 0x0D, 0x0E, 0xF7};
    for (uint8_t c = 0; c < s_num_cables; c++) {
        StageSysex(c, lpx, sizeof(lpx));
        StageSysex(c, mini, sizeof(mini));
    }
}

// ── Brightness ───────────────────────────────────────────────────────
static int s_sentBrightness = -1;

static void SendBrightness(uint8_t value)
{
    const uint8_t lpx[]  = {0xF0, 0x00, 0x20, 0x29, 0x02, 0x0C, 0x08, (uint8_t)(value & 0x7F), 0xF7};
    const uint8_t mini[] = {0xF0, 0x00, 0x20, 0x29, 0x02, 0x0D, 0x08, (uint8_t)(value & 0x7F), 0xF7};
    for (uint8_t c = 0; c < s_num_cables; c++) {
        StageSysex(c, lpx, sizeof(lpx));
        StageSysex(c, mini, sizeof(mini));
    }
}

// ── LED rendering ────────────────────────────────────────────────────
// Colours are computed from gS for every LED, then only changes are sent.

static uint8_t  s_want[100];
static uint32_t s_nowMs;          // for blinking

static inline void SetPad(int x, int y, uint8_t colour)   // x, y 0-based, y = 0 bottom
{
    s_want[(y + 1) * 10 + (x + 1)] = colour;
}

// Colour per scene family (row of test scenes), dim and bright.
// Index 8 (FAMILY_RECORDED) = magenta.
static const uint8_t kFamDim[9]    = {C_RED_DIM, C_ORANGE_DIM, C_YELLOW_DIM, C_GREEN_DIM,
                                      C_CYAN_DIM, C_BLUE_DIM, C_PURPLE_DIM, C_PINK_DIM,
                                      C_MAGENTA_DIM};
static const uint8_t kFamBright[9] = {C_RED, C_ORANGE, C_YELLOW, C_GREEN,
                                      C_CYAN, C_BLUE, C_PURPLE, C_PINK, C_MAGENTA};

// Lane colours for the right-hand column: A B C D G1 G2
static const uint8_t kLaneColour[NUM_LANES] = {C_PURPLE, C_PINK, C_CYAN, C_BLUE, C_ORANGE, C_YELLOW};
static const uint8_t kLaneDim[NUM_LANES]    = {C_PURPLE_DIM, C_PINK_DIM, C_CYAN_DIM, C_BLUE_DIM,
                                               C_ORANGE_DIM, C_YELLOW_DIM};

static inline int FamilyIndex(uint8_t f) { return f >= FAMILY_RECORDED ? FAMILY_RECORDED : (f & 7); }

static void RenderScenes(void)
{
    const int playing = gS.playing, queued = gS.queued;
    const bool flash = (s_nowMs / 125) & 1;
    const bool onBeat = gS.beatTick < 12;          // first 16th of each beat
    const uint64_t held = gS.heldPads;
    const bool rec = gS.recordMode;
    const int recScene = gS.recScene;
    const uint8_t recState = gS.recState;      // RS_IDLE / RS_ARMED / RS_RECORDING
    int emptyLit = gS.capacity;                // Record mode: empty pads that still fit a take

    for (int s = 0; s < NUM_SCENES; s++) {
        int x = ScenePadX(s), y = ScenePadY(s);
        const Scene& sc = gScenes[s];
        uint8_t col = C_OFF;
        if (sc.used) {
            int f = FamilyIndex(sc.family);
            col = kFamDim[f];
            if (s == playing)     col = onBeat ? (uint8_t)C_WHITE : kFamBright[f];
            else if (s == queued) col = flash ? kFamBright[f] : (uint8_t)C_OFF;
        } else if (rec && emptyLit > 0) {
            // Empty pads light dim while memory can still hold a take of
            // the current length, so the grid doubles as a fuel gauge.
            col = C_DIM;
            emptyLit--;
        }
        if (rec && s == recScene) {
            if (recState == 2)      col = C_RED;                              // recording
            else if (recState == 1) col = flash ? (uint8_t)C_RED : (uint8_t)C_OFF;  // armed
        }
        if ((held >> (y * 8 + x)) & 1u) col = C_WHITE;
        SetPad(x, y, col);
    }

    // Record-mode knob overlay on the top grid row: the value being set.
    if (rec && gS.overlay) {
        int n = 0; uint8_t c = C_WHITE;
        if (gS.overlay == 1)      { n = gS.recLenIdx + 1;    c = C_RED; }      // free,1,2,4,8,16 bars
        else if (gS.overlay == 2) { n = gS.recStartIdx + 1;  c = C_ORANGE; }   // now, beat, bar, gate
        else                      { n = gS.overdubLevel + 1; c = C_MAGENTA; }  // replace .. heavy overdub
        for (int x = 0; x < 8; x++) SetPad(x, 7, x < n ? (x == n - 1 ? (uint8_t)C_WHITE : c) : (uint8_t)C_OFF);
    }
}

// Settings view (DESIGN.md §11.4): each row is a setting, each column a
// value. The current value is white, the other choices dim in the row colour.
static void SettingRow(int y, int count, int current, uint8_t dimColour)
{
    for (int x = 0; x < 8; x++) {
        uint8_t col = C_OFF;
        if (x < count) col = (x == current) ? (uint8_t)C_WHITE : dimColour;
        SetPad(x, y, col);
    }
}

static void RenderSettings(void)
{
    SettingRow(7, 3, gS.clockSource, C_ORANGE_DIM);   // Auto / Internal / External
    SettingRow(6, 6, gS.ppqnIdx, C_YELLOW_DIM);       // 1 2 4 8 24 48 PPQN
    SettingRow(5, Q_COUNT, gS.quantise, C_GREEN_DIM); // launch quantise
    // Row 4: tracking (pads 1-2) and clock-stop behaviour (pads 5-6)
    for (int x = 0; x < 8; x++) SetPad(x, 4, C_OFF);
    SetPad(0, 4, gS.tracking == 0 ? C_WHITE : C_CYAN_DIM);
    SetPad(1, 4, gS.tracking == 1 ? C_WHITE : C_CYAN_DIM);
    SetPad(4, 4, gS.stopMode == 0 ? C_WHITE : C_RED_DIM);
    SetPad(5, 4, gS.stopMode == 1 ? C_WHITE : C_RED_DIM);
    SettingRow(3, 3, gS.pulse1Role, C_BLUE_DIM);      // Reset / Next / Random
    SettingRow(2, NUM_TEMPO_PRESETS, gS.tempoPreset, C_PURPLE_DIM);
    // Row 1: calibration status (information only). Pad 7 = CV Outs,
    // pad 8 = inputs: green = calibration data found, red = none.
    SettingRow(1, 0, -1, C_OFF);
    // Pad 1: factory reset (needs Shift). Red while Shift is held.
    SetPad(0, 1, gS.shift ? C_RED : C_RED_DIM);
    // Pad 2: was a save loaded at power-up? (green yes, off no)
    SetPad(1, 1, gS.loadedSave ? C_GREEN_DIM : C_OFF);
    SetPad(6, 1, gS.cvOutsCalibrated ? C_GREEN : C_RED);
    SetPad(7, 1, gS.inputsCalibrated ? C_GREEN : C_RED);
    // Row 0: Launchpad brightness, shown as a bar
    for (int x = 0; x < 8; x++)
        SetPad(x, 0, x <= gS.brightness ? (x == gS.brightness ? C_WHITE : C_GREEN_DIM) : C_OFF);

    // While Shift is held, the clock source pads show what is actually
    // driving the clock: external (orange) or internal (white).
    if (gS.shift) SetPad(gS.clockState == CLK_INTERNAL ? 1 : 2, 7, C_ORANGE);
}

static void Render(void)
{
    if (gS.view == VIEW_SETTINGS) RenderSettings();
    else RenderScenes();

    // Saving: a cyan progress bar across the top row of the grid, then
    // green (saved) or red (failed).
    const uint8_t ss = gS.saveState;
    if (ss != SAVE_IDLE) {
        int n = (gS.saveProgress * 8 + 99) / 100;
        for (int x = 0; x < 8; x++) {
            uint8_t c = C_OFF;
            if (ss == SAVE_OK)          c = C_GREEN;
            else if (ss == SAVE_FAILED) c = ((s_nowMs / 125) & 1) ? (uint8_t)C_RED : (uint8_t)C_OFF;
            else                        c = x < n ? (uint8_t)C_CYAN : (uint8_t)C_CYAN_DIM;
            SetPad(x, 7, c);
        }
    }

    const uint32_t btn = gS.heldButtons;

    // Top row
    s_want[CC_UP]      = gS.beatTick < 12 ? C_WHITE : C_DIM;   // tap tempo, flashes on the beat
    s_want[CC_DOWN]    = C_DIM;
    s_want[CC_LEFT]    = C_DIM;
    s_want[CC_RIGHT]   = C_DIM;
    s_want[CC_SESSION] = gS.view == VIEW_SCENES ? C_CYAN : C_CYAN_DIM;
    s_want[CC_NOTE]    = C_OFF;                                // Lane Edit: milestone 6
    s_want[CC_CUSTOM]  = gS.view == VIEW_SETTINGS ? C_YELLOW : C_YELLOW_DIM;
    s_want[CC_CAPTURE] = gS.shift ? C_ORANGE : C_ORANGE_DIM;
    for (int i = 0; i < 4; i++) if ((btn >> i) & 1u) s_want[91 + i] = C_WHITE;

    // Right column: lanes A B C D G1 G2 (red when muted; gates flash when
    // high), then STOP.
    // In Record mode the column shows which lanes are armed (red) instead.
    for (int i = 0; i < NUM_LANES; i++) {
        uint8_t col = kLaneColour[i];
        if (gS.recordMode)                 col = ((gS.armMask >> i) & 1u) ? (uint8_t)C_RED : kLaneDim[i];
        else if ((gS.mutes >> i) & 1u)     col = C_RED_DIM;
        if (i >= NUM_CV_LANES && ((gS.gates >> (i - NUM_CV_LANES)) & 1u)) col = C_WHITE;
        s_want[SideCC(i)] = col;
    }
    s_want[SideCC(SIDE_STOP)] = gS.playing >= 0 ? C_RED : C_RED_DIM;
    s_want[SideCC(SIDE_UNDO)] = gS.canUndo ? C_GREEN_DIM : C_OFF;
    for (int i = 0; i < 8; i++) if ((btn >> (8 + i)) & 1u) s_want[SideCC(i)] = C_WHITE;

    // Logo: beat flash. White = internal clock, orange = external,
    // slow red blink = external clock stopped (frozen). Orange blinking
    // fast = still waiting for Programmer mode.
    uint8_t logo;
    if (ss == SAVE_REQUESTED || ss == SAVE_RUNNING) logo = ((s_nowMs / 100) & 1) ? C_CYAN : C_OFF;
    else if (ss == SAVE_OK)                 logo = C_GREEN;
    else if (ss == SAVE_FAILED)             logo = ((s_nowMs / 125) & 1) ? C_RED : C_OFF;
    else if (!gS.lpProgrammer)                   logo = ((s_nowMs / 250) & 1) ? C_ORANGE : C_OFF;
    else if (gS.clockState == CLK_FROZEN)   logo = ((s_nowMs / 500) & 1) ? C_RED : C_OFF;
    else if (gS.clockState == CLK_EXTERNAL) logo = gS.beatTick < 12 ? C_ORANGE : C_ORANGE_DIM;
    else if (gS.recordMode) {
        // Record mode: recording memory in use, flashing on the beat.
        uint8_t p = gS.poolPercent;
        bool on = gS.beatTick < 12;
        if (p < 75)      logo = on ? C_GREEN : C_GREEN_DIM;
        else if (p < 95) logo = on ? C_ORANGE : C_ORANGE_DIM;
        else             logo = on ? C_RED : C_RED_DIM;
    }
    else                                    logo = gS.beatTick < 12 ? C_WHITE : C_DIM;
    s_want[LOGO_LED] = logo;
}

// Core 1's side of saving (DESIGN.md §9.3). Core 0 sets SAVE_REQUESTED
// once the scenes are safe to read; the result shows for 1.5 s.
static void ServiceSave(uint32_t nowUs)
{
    static uint32_t doneUs;
    uint8_t st = gS.saveState;
    if (st == SAVE_REQUESTED) {
        __dmb();
        StorageBeginSave();
        gS.saveState = SAVE_RUNNING;
    } else if (st == SAVE_RUNNING) {
        int r = StorageStep();
        gS.saveProgress = StorageProgress();
        if (r != 0) {
            gS.saveProgress = 100;
            gS.saveState = r > 0 ? SAVE_OK : SAVE_FAILED;
            doneUs = nowUs;
        }
    } else if (st == SAVE_OK || st == SAVE_FAILED) {
        if (nowUs - doneUs > 1500000u) gS.saveState = SAVE_IDLE;
    }
}

static void SendLedChanges(void)
{
    // Before any pad is pressed we don't know which port the Launchpad
    // listens on in Programmer mode, so light on every cable until then.
    uint8_t first = 0, last = (uint8_t)(s_num_cables - 1);
    if (s_led_cable >= 0) first = last = (uint8_t)s_led_cable;

    for (int i = 11; i <= 99; i++) {
        int row = i / 10, col = i % 10;
        if (col == 0) continue;
        bool isPad = row >= 1 && row <= 8 && col >= 1 && col <= 8;
        if (s_want[i] == s_sent[i]) continue;
        if (s_stage_len + 4u * (last - first + 1) > sizeof(s_stage)) break;
        for (uint8_t cable = first; cable <= last; cable++) {
            if (isPad)
                StagePacket((uint8_t)((cable << 4) | MIDI_CIN_NOTE_ON), 0x90, (uint8_t)i, s_want[i]);
            else
                StagePacket((uint8_t)((cable << 4) | MIDI_CIN_CONTROL_CHANGE), 0xB0, (uint8_t)i, s_want[i]);
        }
        s_sent[i] = s_want[i];
    }
}


// ── Core 1 main loop ─────────────────────────────────────────────────
void LaunchpadCore1Main(void)
{
    board_init();
    tusb_init();

    uint32_t lastRender = 0;
    uint32_t connectTime = 0;
    uint32_t lastModeCheck = 0;
    int      retryIdx = 0;

    // When a Launchpad powers up at the same time as the Computer, it can
    // enumerate before its own firmware is ready and ignore the first
    // "Programmer mode" message. So re-send it (and redraw every LED) a few
    // times while it boots, until it confirms. (From Butter Knife.)
    static const uint32_t kRetryMs[] = {600, 1500, 3000, 5000, 8000};
    const int kNumRetries = (int)(sizeof(kRetryMs) / sizeof(kRetryMs[0]));

    while (true) {
        tuh_task();

        if (s_connected && s_fresh) {
            s_fresh = false;
            connectTime = lastModeCheck = time_us_32();
            retryIdx = 0;
            memset(s_sent, 0xFF, sizeof(s_sent));   // force a full redraw
            s_sentBrightness = -1;
            EnterProgrammerMode();
            RequestMode();
            gS.lpConnected = 1;
            gS.lpProgrammer = 0;
        }

        uint32_t now = time_us_32();
        s_nowMs = now / 1000;

        // Save to flash: one sector per pass, so USB keeps being serviced.
        ServiceSave(now);

        if (s_connected) {
            uint32_t since = now - connectTime;
            if (!(s_lp_mode == 1) && retryIdx < kNumRetries &&
                since > kRetryMs[retryIdx] * 1000u) {
                retryIdx++;
                EnterProgrammerMode();
                memset(s_sent, 0xFF, sizeof(s_sent));
                s_sentBrightness = -1;
                RequestMode();
            }
            // Keep checking afterwards, in case it falls out of Programmer
            // mode (e.g. its settings menu was opened).
            if (now - lastModeCheck > 2000000u) {
                lastModeCheck = now;
                RequestMode();
            }
            if (s_mode_reply) {
                s_mode_reply = false;
                if (s_lp_mode != 1) {
                    gS.lpProgrammer = 0;
                    EnterProgrammerMode();
                    memset(s_sent, 0xFF, sizeof(s_sent));
                    s_sentBrightness = -1;
                } else {
                    gS.lpProgrammer = 1;
                }
            }

            int level = gS.brightness & 7;
            if (level != s_sentBrightness && (now - connectTime) > 100000) {
                s_sentBrightness = level;
                SendBrightness(kBrightnessLevels[level]);
            }
        }

        // Give the Launchpad a moment to switch modes before the first frame.
        if (s_connected && (now - connectTime) > 100000 && (now - lastRender) > 8000) {
            lastRender = now;
            Render();
            SendLedChanges();
        }

        FlushOut();
    }
}
