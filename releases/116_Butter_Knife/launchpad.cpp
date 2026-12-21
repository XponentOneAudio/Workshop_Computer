// Launchpad USB host driver and LED renderer. Runs entirely on core 1.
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
#include "shared.h"
#include "storage.h"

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

// ── LED rendering ────────────────────────────────────────────────────
// Colours are computed from gS for every LED, then only changes are sent.

static uint8_t s_want[100];

static inline void SetPad(int r, int c, uint8_t colour)   // r, c 0-based, r=0 bottom
{
    s_want[(r + 1) * 10 + (c + 1)] = colour;
}

static void RenderSeq(void)
{
    const int length = PAT.length;
    const int page   = gS.seqPage;
    const int scale  = gS.scale;
    const int root   = gS.root;
    const int cur    = gS.playing ? gS.step : -1;

    for (int c = 0; c < 8; c++) {
        int s = page * 8 + c;
        bool inLen = s < length;
        for (int r = 0; r < 8; r++) {
            int degree = gS.seqRowOffset + r;
            int note = DegreeToNote(degree, scale, root);
            uint8_t col = C_OFF;
            if (note < 0 || note > 127) {
                col = C_OFF;
            } else if (MaskTest(PAT.seqNotes[s], note)) {
                col = !inLen ? C_RED_DIM
                    : s == cur ? C_WHITE
                    : LockAny(PAT.seqLock[s]) ? C_PURPLE   // has parameter locks
                    : C_CYAN;
            } else if (s == cur) {
                col = C_GREY;
            } else if (inLen && ((note - root) % 12 + 12) % 12 == 0) {
                col = C_BLUE_DIM;       // root rows, to keep your place
            }
            SetPad(r, c, col);
        }
    }
}

static void RenderKeyboard(bool quantised)
{
    const int scale = gS.scale, root = gS.root;
    for (int r = 0; r < 8; r++) {
        for (int c = 0; c < 8; c++) {
            int note = gS.liveBase + c + 5 * r;
            uint8_t col = C_OFF;
            if (note >= 0 && note <= 127) {
                if (MaskTest(gS.melSounding, note))
                    col = quantised ? C_YELLOW : C_GREEN;
                else if (((note - root) % 12 + 12) % 12 == 0)
                    col = C_BLUE;
                else if (NoteInScale(note, scale, root))
                    col = C_DIM;
            }
            SetPad(r, c, col);
        }
    }
}

static void RenderDrums(void)
{
    const int length = PAT.length;
    const int base   = gS.drumPage * 16;
    const int lane   = gS.drumLane;
    const int cur    = gS.playing ? gS.step : -1;
    const uint32_t steps  = PAT.drumSteps[lane];
    const uint32_t accent = PAT.drumAccent[lane];

    // Rows 8-7: steps. Rows 6-5: accents for the same steps.
    for (int i = 0; i < 16; i++) {
        int s = base + i;
        int r = (i < 8) ? 7 : 6;
        int c = i & 7;
        bool on = (steps >> s) & 1u;
        bool acc = (accent >> s) & 1u;
        bool inLen = s < length;
        uint8_t col;
        if (!inLen)        col = on ? C_RED_DIM : C_OFF;
        else if (s == cur) col = on ? C_WHITE : C_GREY;
        else if (on)       col = LockAny(PAT.drumLock[lane][s]) ? C_PINK : C_ORANGE;
        else               col = C_DIM;
        SetPad(r, c, col);

        uint8_t acol;
        if (!inLen)        acol = C_OFF;
        else if (acc && on) acol = C_RED;
        else if (acc)      acol = C_RED_DIM;
        else if (s == cur) acol = C_GREY;
        else               acol = on ? C_DIM : C_OFF;
        SetPad(r - 2, c, acol);
    }

    // Rows 4-1, columns 1-4: drum pads. Columns 5-8: mutes.
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            int l = r * 4 + c;
            bool muted = (gS.drumMute >> l) & 1u;
            uint8_t col;
            if ((gS.drumFlash >> l) & 1u)  col = C_GREEN;
            else if (l == lane)            col = C_WHITE;
            else if (muted)                col = C_RED_DIM;
            else if (PAT.drumSteps[l])      col = C_YELLOW;
            else                           col = C_YELLOW_DIM;
            SetPad(r, c, col);
            SetPad(r, c + 4, muted ? C_RED : C_GREEN_DIM);
        }
    }
}

static void RenderSoundPage(void)
{
    static const uint8_t family[8] = {
        C_RED_DIM, C_ORANGE_DIM, C_YELLOW_DIM, C_GREEN_DIM,
        C_CYAN_DIM, C_BLUE_DIM, C_PURPLE_DIM, C_MAGENTA_DIM,
    };
    int current = (gS.mode == MODE_DRUM) ? gS.drumProgram : gS.melProgram;
    for (int r = 0; r < 8; r++) {
        for (int c = 0; c < 8; c++) {
            int idx = gS.soundBank * 64 + (7 - r) * 8 + c;
            // General MIDI groups programs in families of eight.
            SetPad(r, c, idx == current ? (uint8_t)C_WHITE : family[(idx >> 3) & 7]);
        }
    }
}

static uint32_t s_nowMs;         // for blinking

static uint8_t PatternColour(int p)
{
    if (p == gS.curPat)    return C_WHITE;
    if (p == gS.queuedPat) return (s_nowMs / 125) & 1 ? C_GREEN : C_GREEN_DIM;
    if ((gS.patUsed >> p) & 1u) return C_BLUE_DIM;
    return C_DIM;
}

static void RenderPatternPage(void)
{
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++)
            SetPad(r, c, C_OFF);
    for (int p = 0; p < NUM_PATTERNS; p++)
        SetPad(7 - (p >> 3), p & 7, PatternColour(p));
    // Length of the current pattern, rows 6-3.
    for (int i = 0; i < MAX_STEPS; i++) {
        uint8_t col;
        if (i == PAT.length - 1) col = C_GREEN;
        else if (i < PAT.length) col = C_GREEN_DIM;
        else                    col = C_DIM;
        SetPad(5 - (i >> 3), i & 7, col);
    }
    SetPad(1, 0, C_ORANGE);                                       // Song page
    SetPad(1, 1, gS.songMode ? C_ORANGE : C_ORANGE_DIM);          // Song on
    SetPad(1, 2, gS.songLoop ? C_CYAN : C_CYAN_DIM);              // Loop
    // MIDI files 1-4 (uploaded from the web editor) and File loop.
    for (int f = 0; f < FILE_SLOTS; f++) {
        uint8_t col = C_OFF;
        if (gS.fileSel == f + 1)
            col = gS.fileActive ? ((s_nowMs / 250) & 1 ? C_MAGENTA : C_PINK) : C_MAGENTA;
        else if ((gS.fileValid >> f) & 1u)
            col = C_MAGENTA_DIM;
        SetPad(1, 4 + f, col);
    }
    SetPad(0, 7, gS.fileLoop ? C_MAGENTA : C_MAGENTA_DIM);        // File loop
    bool blink = (s_nowMs / 200) & 1;
    bool busy = gS.job == JOB_SAVE || gS.job == JOB_LOAD;
    uint8_t save = C_RED_DIM, load = C_YELLOW_DIM;
    if (gS.job == JOB_SAVE)  save = blink ? C_RED : C_OFF;
    else if (gS.saveArmed)   save = blink ? C_RED : C_RED_DIM;
    if (gS.job == JOB_LOAD)  load = blink ? C_YELLOW : C_OFF;
    else if (gS.loadArmed)   load = blink ? C_YELLOW : C_YELLOW_DIM;
    SetPad(0, 0, save);
    SetPad(0, 1, load);
    // Result of the last save/reload: green OK, red failed / nothing saved.
    if (!busy && gS.flashResult)
        SetPad(0, 3, gS.flashResult == 1 ? C_GREEN : C_RED);
}

static void RenderSongPage(void)
{
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++)
            SetPad(r, c, C_OFF);
    bool blink = (s_nowMs / 125) & 1;
    // The chain.
    for (int e = 0; e < SONG_MAX; e++) {
        int r = 7 - (e >> 3), c = e & 7;
        uint8_t col = C_OFF;
        if (e < gS.songLen) {
            bool playing = gS.playing && gS.songMode && e == gS.songPos;
            if (e == gS.songCursor) col = playing && blink ? C_WHITE : C_GREEN;
            else if (playing)       col = C_WHITE;
            else                    col = (gS.song[e].pattern & 1) ? C_BLUE_DIM : C_CYAN_DIM;
        } else if (e == gS.songLen && e == gS.songCursor) {
            col = blink ? C_GREEN_DIM : C_OFF;                  // append here
        } else if (e == gS.songLen) {
            col = C_DIM;
        }
        SetPad(r, c, col);
    }
    // Patterns: the selected entry's pattern is lit white.
    int cur = gS.songCursor;
    bool onEntry = cur < gS.songLen;
    for (int p = 0; p < NUM_PATTERNS; p++) {
        uint8_t col = ((gS.patUsed >> p) & 1u) ? C_BLUE_DIM : C_DIM;
        if (onEntry && gS.song[cur].pattern == p) col = C_WHITE;
        SetPad(3 - (p >> 3), p & 7, col);
    }
    // Repeats of the selected entry.
    if (onEntry) {
        int rep = gS.song[cur].repeats;
        for (int c = 0; c < 8; c++)
            SetPad(1, c, c + 1 == rep ? C_YELLOW : (c + 1 < rep ? C_YELLOW_DIM : C_DIM));
    }
    SetPad(0, 0, onEntry ? C_GREEN_DIM : C_OFF);                // Insert
    SetPad(0, 1, onEntry ? C_RED_DIM : C_OFF);                  // Delete
    SetPad(0, 2, gS.songMode ? C_ORANGE : C_ORANGE_DIM);        // Song on
    SetPad(0, 3, gS.songLoop ? C_CYAN : C_CYAN_DIM);            // Loop
    SetPad(0, 4, onEntry ? C_GREEN : C_OFF);                    // Play from here
    SetPad(0, 7, C_GREY);                                       // Back
}

static void UpdatePatUsed(void)
{
    uint16_t used = 0;
    for (int p = 0; p < NUM_PATTERNS; p++)
        if (PatternUsed(gPat[p])) used |= (uint16_t)(1u << p);
    gS.patUsed = used;
}

static void RenderScalePage(void)
{
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++)
            SetPad(r, c, C_OFF);
    for (int c = 0; c < 8; c++)
        SetPad(7, c, c == gS.scale ? C_WHITE : C_PURPLE_DIM);
    // Root note, laid out like a piano: white keys on row 1, black on row 2.
    static const int8_t white[7] = {0, 2, 4, 5, 7, 9, 11};
    static const int8_t black[8] = {-1, 1, 3, -1, 6, 8, 10, -1};
    for (int c = 0; c < 7; c++)
        SetPad(0, c, white[c] == gS.root ? C_BLUE : C_GREY);
    for (int c = 0; c < 8; c++)
        if (black[c] >= 0)
            SetPad(1, c, black[c] == gS.root ? C_BLUE : C_DIM);
}

// Lock editor, shown over the half of the grid the held step pad isn't in.
//
//   top row:  COND  VEL  LEN  MICRO  RTRG%  RTRG#  RATE  CLEAR   (tabs)
//   rows 2-4: up to 24 values for the selected tab; current value white
//
// Condition values: row 2 = 100 88 75 63 50 38 25 13 %, row 3 = 1:2 2:2
// 1:3 2:3 3:3 1:4 2:4 3:4, row 4 = 4:4 1:8 FILL !FILL 1ST !1ST PRE !PRE.
static uint8_t CondColour(int idx)
{
    static const uint8_t prob[8] = {C_GREEN, 17, C_YELLOW, 12, C_ORANGE, 8, C_RED, 4};
    const TrigCond& c = kConds[idx];
    switch (c.type) {
        case COND_PROB:   return prob[idx & 7];
        case COND_RATIO:  return C_PURPLE_DIM;
        case COND_FILL:   return C_BLUE;
        case COND_NFILL:  return C_BLUE_DIM;
        case COND_FIRST:  return C_CYAN;
        case COND_NFIRST: return C_CYAN_DIM;
        case COND_PRE:    return C_MAGENTA;
        default:          return C_MAGENTA_DIM;
    }
}

static const uint8_t kTabOn[8]  = {C_PURPLE, C_GREEN, C_YELLOW, C_CYAN, C_ORANGE, C_PINK, C_MAGENTA, C_RED};
static const uint8_t kTabOff[8] = {C_PURPLE_DIM, C_GREEN_DIM, C_YELLOW_DIM, C_CYAN_DIM,
                                   C_ORANGE_DIM, C_PINK_DIM, C_MAGENTA_DIM, C_RED_DIM};

static uint8_t LockValueColour(int tab, int idx)
{
    switch (tab) {
        case LT_COND:
            return CondColour(idx);
        case LT_MICRO:
            if (idx == MICRO_ZERO) return C_BLUE;          // on the step
            return idx < MICRO_ZERO ? C_CYAN_DIM : C_ORANGE_DIM;   // early / late
        case LT_VEL:
        case LT_LEN:
        case LT_RPROB:
            if (idx == 0) return C_GREY;                   // default / off
            return kTabOff[tab];
        default:
            return kTabOff[tab];
    }
}

static void RenderLockEditor(void)
{
    const int top = gS.holdPickerLow ? 3 : 7;
    const int tab = gS.lockTab;
    for (int c = 0; c < 8; c++)
        SetPad(top, c, c == tab ? kTabOn[c] : kTabOff[c]);

    const int count = LockTabCount(tab);
    const int cur = LockGet(gS.holdLock, tab);
    for (int row = 0; row < 3; row++) {
        for (int c = 0; c < 8; c++) {
            int idx = row * 8 + c;
            uint8_t col = C_OFF;
            if (idx < count) col = idx == cur ? (uint8_t)C_WHITE : LockValueColour(tab, idx);
            SetPad(top - 1 - row, c, col);
        }
    }
}

static int NearestLevel(int p, int v)
{
    int best = 0, bestDist = 1000;
    for (int i = 0; i < 7; i++) {
        int d = kMixLevels[p][i] - v;
        if (d < 0) d = -d;
        if (d < bestDist) { bestDist = d; best = i; }
    }
    return best;
}

static void RenderMixPage(void)
{
    static const uint8_t bright[MIX_NUM] = {C_GREEN, C_CYAN, C_YELLOW, C_BLUE, C_PURPLE, C_ORANGE, C_PINK, C_WHITE};
    static const uint8_t dim[MIX_NUM]    = {C_GREEN_DIM, C_CYAN_DIM, C_YELLOW_DIM, C_BLUE_DIM, C_PURPLE_DIM, C_ORANGE_DIM, C_PINK_DIM, C_DIM};
    const int t = gS.mixTarget;
    const volatile ChanMix& m = gS.mix[t];
    const int values[MIX_NUM] = {m.vol, m.pan, m.expr, m.rev, gS.revDecay, m.bend, m.tune, gS.masterVol};

    for (int p = 0; p < MIX_NUM; p++) {
        int lvl = NearestLevel(p, values[p]);
        bool bipolar = (p == MIX_PAN || p == MIX_TUNE);
        for (int r = 0; r < 7; r++) {
            bool lit = bipolar ? ((r >= 3 && r <= lvl) || (r <= 3 && r >= lvl)) : (r <= lvl);
            uint8_t col = C_OFF;
            if (r == lvl)  col = bright[p];
            else if (lit)  col = dim[p];
            SetPad(r, p, col);
        }
    }
    // Top row: target channel, Hold, Sostenuto, Panic, Reset controllers.
    SetPad(7, 0, t ? C_ORANGE : C_CYAN);
    SetPad(7, 1, m.hold ? C_GREEN : C_GREEN_DIM);
    SetPad(7, 2, m.sost ? C_GREEN : C_GREEN_DIM);
    SetPad(7, 3, C_RED);
    SetPad(7, 4, C_YELLOW_DIM);
    for (int c = 5; c < 8; c++) SetPad(7, c, C_OFF);
}

static void Render(void)
{
    memset(s_want, 0, sizeof(s_want));

    switch (gS.page) {
        case PAGE_SOUND:  RenderSoundPage();  break;
        case PAGE_PATTERN: RenderPatternPage(); break;
        case PAGE_SONG:   RenderSongPage();   break;
        case PAGE_SCALE:  RenderScalePage();  break;
        case PAGE_MIX:    RenderMixPage();    break;
        default:
            switch (gS.mode) {
                case MODE_SEQ:   RenderSeq();             break;
                case MODE_LIVE:  RenderKeyboard(false);   break;
                case MODE_LIVEQ: RenderKeyboard(true);    break;
                default:         RenderDrums();           break;
            }
            if (gS.holdActive) RenderLockEditor();
    }

    // Top row: arrows + mode buttons.
    bool arrowsUD = (gS.page == PAGE_NONE && (gS.mode != MODE_DRUM || gS.holdActive))
                    || gS.page == PAGE_SONG;
    bool arrowsLR = (gS.page == PAGE_NONE && (gS.mode == MODE_SEQ || gS.mode == MODE_DRUM))
                    || gS.page == PAGE_SOUND || gS.page == PAGE_MIX || gS.page == PAGE_SONG;
    s_want[91] = arrowsUD ? C_DIM : C_OFF;
    s_want[92] = arrowsUD ? C_DIM : C_OFF;
    s_want[93] = arrowsLR ? C_DIM : C_OFF;
    s_want[94] = arrowsLR ? C_DIM : C_OFF;
    static const uint8_t modeOn[4]  = {C_CYAN, C_GREEN, C_YELLOW, C_ORANGE};
    static const uint8_t modeOff[4] = {C_CYAN_DIM, C_GREEN_DIM, C_YELLOW_DIM, C_ORANGE_DIM};
    for (int m = 0; m < 4; m++)
        s_want[95 + m] = (gS.mode == m) ? modeOn[m] : modeOff[m];

    // Logo flashes on the beat.
    s_want[99] = (gS.playing && (gS.step & 3) == 0) ? C_WHITE : C_OFF;

    // Right column, top to bottom.
    s_want[89] = gS.playing ? C_GREEN : C_GREEN_DIM;                 // Play
    s_want[79] = gS.rec ? C_RED : C_RED_DIM;                         // Rec
    s_want[69] = gS.clearHeld ? C_ORANGE : C_ORANGE_DIM;             // Clear
    s_want[59] = gS.page == PAGE_SOUND  ? C_PINK   : C_PINK_DIM;     // Sound
    s_want[49] = (gS.page == PAGE_PATTERN || gS.page == PAGE_SONG)
                 ? C_GREEN : (gS.songMode ? C_ORANGE_DIM : C_GREEN_DIM);    // Pattern
    s_want[39] = gS.page == PAGE_SCALE  ? C_PURPLE : C_PURPLE_DIM;   // Scale
    s_want[29] = gS.fillHeld ? C_BLUE : C_BLUE_DIM;                  // Fill
    s_want[19] = gS.page == PAGE_MIX ? C_YELLOW : C_YELLOW_DIM;      // Mix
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
// Work core 0 hands over: anything too slow for its 48 kHz interrupt.
static void RunJob(void)
{
    uint8_t job = gS.job;
    if (job == JOB_NONE) return;
    __dmb();
    switch (job) {
        case JOB_SAVE:
            gS.flashResult = ProjectSave() ? 1 : 2;
            break;
        case JOB_LOAD:
            gS.flashResult = ProjectLoad() ? 1 : 2;
            if (gS.flashResult == 1) gS.loadDone = 1;
            break;
        case JOB_COPY:
            if (gS.jobA < NUM_PATTERNS && gS.jobB < NUM_PATTERNS) {
                const volatile uint32_t* src = (const volatile uint32_t*)&gPat[gS.jobA];
                volatile uint32_t* dst = (volatile uint32_t*)&gPat[gS.jobB];
                for (uint32_t i = 0; i < sizeof(Pattern) / 4; i++) dst[i] = src[i];
            }
            break;
        case JOB_CLEAR:
            if (gS.jobA < NUM_PATTERNS) PatternReset(gPat[gS.jobA]);
            break;
        default:
            break;
    }
    __dmb();
    gS.job = JOB_NONE;
}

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
    // "Programmer mode" message, leaving it in its standalone Note layout.
    // So re-send it (and redraw every LED) a few times while it boots...
    static const uint32_t kRetryMs[] = {600, 1500, 3000, 5000, 8000};
    const int kNumRetries = (int)(sizeof(kRetryMs) / sizeof(kRetryMs[0]));

    while (true) {
        tuh_task();

        if (s_connected && s_fresh) {
            s_fresh = false;
            connectTime = lastModeCheck = time_us_32();
            retryIdx = 0;
            memset(s_sent, 0xFF, sizeof(s_sent));   // force a full redraw
            EnterProgrammerMode();
            gS.lpConnected = 1;
        }

        uint32_t now = time_us_32();
        s_nowMs = now / 1000;

        RunJob();

        if (s_connected) {
            uint32_t since = now - connectTime;
            // ...until it confirms it's in Programmer mode.
            if (!(s_mode_reply && s_lp_mode == 1) && retryIdx < kNumRetries &&
                since > kRetryMs[retryIdx] * 1000u) {
                retryIdx++;
                EnterProgrammerMode();
                memset(s_sent, 0xFF, sizeof(s_sent));
                RequestMode();
            }
            // ...and keep checking afterwards, in case it falls out of
            // Programmer mode (e.g. its settings menu was opened).
            if (now - lastModeCheck > 2000000u) {
                lastModeCheck = now;
                RequestMode();
            }
            if (s_mode_reply) {
                s_mode_reply = false;
                if (s_lp_mode != 1) {
                    EnterProgrammerMode();
                    memset(s_sent, 0xFF, sizeof(s_sent));
                }
            }
        }

        // Give the Launchpad a moment to switch modes before the first frame.
        if (s_connected && (now - connectTime) > 100000 && (now - lastRender) > 8000) {
            lastRender = now;
            if (gS.page == PAGE_PATTERN || gS.page == PAGE_SONG) UpdatePatUsed();
            Render();
            SendLedChanges();
        }

        FlushOut();
    }
}
