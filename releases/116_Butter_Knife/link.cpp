// Link mode: USB MIDI device talking to the web editor over SysEx.
//
// Every message is  F0 7D 42 4B <cmd> <args...> F7   (7D = non-commercial
// ID, then "BK"). Numbers are sent as groups of 7-bit bytes, least
// significant first. Binary data is packed 7 bytes → 8 (a leading byte
// holds the top bits of the following seven).
//
// Editor → card
//   01 HELLO                         → 41 INFO
//   02 READ r                        → 42 DATA... then 43 END
//   03 BEGIN r size(3)               → 44 ACK
//   04 DATA r offset(3) packed       → 44 ACK  (one chunk in flight at a time)
//   05 END r                         → 44 ACK  (status 0 = valid and loaded)
//   06 ERASE r                       → 44 ACK
//   07 TRANSPORT 0|1                 → 41 INFO
//   08 FILE sel(0-4) loop(0|1)       → 41 INFO
// Card → editor
//   41 INFO   version, project saved, playing, file sel, file loop,
//             4 × [valid, events(3), length(4), name(16)]
//   42 DATA   r offset(3) packed
//   43 END    r size(3) status
//   44 ACK    cmd status offset(3)
// Regions: 0 = project (patterns, song, settings), 1-4 = MIDI file slots.

#include "link.h"
#include "shared.h"
#include "storage.h"

#include <string.h>
#include "tusb.h"
#include "bsp/board_api.h"
#include "pico/time.h"

namespace {

const uint8_t HDR[] = {0xF0, 0x7D, 0x42, 0x4B};
const uint8_t PROTOCOL_VERSION = 1;

enum : uint8_t {
    CMD_HELLO = 0x01, CMD_READ, CMD_BEGIN, CMD_DATA, CMD_END, CMD_ERASE,
    CMD_TRANSPORT, CMD_FILE,
    RSP_INFO = 0x41, RSP_DATA, RSP_END, RSP_ACK,
};

enum : uint8_t { ST_OK = 0, ST_BAD = 1, ST_FAIL = 2 };

// ── Output ───────────────────────────────────────────────────────────
uint8_t out[640];
uint32_t outLen;

void Begin(uint8_t cmd)
{
    memcpy(out, HDR, sizeof HDR);
    outLen = sizeof HDR;
    out[outLen++] = cmd;
}
void Put(uint8_t b) { out[outLen++] = b & 0x7F; }
void PutNum(uint32_t v, int bytes) { for (int i = 0; i < bytes; i++) { Put((uint8_t)v); v >>= 7; } }

void PutPacked(const uint8_t* d, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += 7) {
        uint32_t k = n - i < 7 ? n - i : 7;
        uint8_t hi = 0;
        for (uint32_t j = 0; j < k; j++) hi |= (uint8_t)((d[i + j] >> 7) << j);
        out[outLen++] = hi;
        for (uint32_t j = 0; j < k; j++) out[outLen++] = d[i + j] & 0x7F;
    }
}

void Send()
{
    out[outLen++] = 0xF7;
    uint32_t sent = 0;
    uint32_t t0 = time_us_32();
    while (sent < outLen && tud_midi_mounted()) {
        sent += tud_midi_stream_write(0, out + sent, outLen - sent);
        if (sent < outLen) {
            tud_task();
            if (time_us_32() - t0 > 500000) break;      // host stopped reading
        }
    }
    tud_task();
}

void PushEvent(uint8_t type, uint8_t d1, uint8_t d2)
{
    uint32_t head = gEvents.head;
    uint32_t next = (head + 1) & (EVENT_QUEUE_SIZE - 1);
    if (next == gEvents.tail) return;
    gEvents.buf[head] = PackEvent(type, d1, d2);
    __dmb();
    gEvents.head = next;
}

void SendInfo()
{
    Begin(RSP_INFO);
    Put(PROTOCOL_VERSION);
    Put(ProjectImageValid());
    Put(gS.playing);
    Put(gS.fileSel);
    Put(gS.fileLoop);
    for (int s = 0; s < FILE_SLOTS; s++) {
        Put((gS.fileValid >> s) & 1u);
        PutNum(gS.fileCount[s], 3);
        PutNum(gS.fileLen[s], 4);
        for (int i = 0; i < 16; i++) Put((uint8_t)gS.fileName[s][i]);
    }
    Send();
}

void Ack(uint8_t cmd, uint8_t status, uint32_t offset = 0)
{
    Begin(RSP_ACK);
    Put(cmd);
    Put(status);
    PutNum(offset, 3);
    Send();
}

// Stop the sequencer (core 0) before its pattern memory is replaced.
void StopAndWait()
{
    PushEvent(EV_TRANSPORT, 0, 0);
    uint32_t t0 = time_us_32();
    while (gS.playing && time_us_32() - t0 < 200000) tud_task();
}

void ReadRegion(int r)
{
    uint32_t size;
    bool ok = true;
    if (r == 0) {
        // Back up what's on the card now, not just the last save.
        ok = ProjectSave();
        size = ok ? ProjectImageSize() : 0;
    } else if (r <= FILE_SLOTS) {
        size = FileImageSize(r - 1);
    } else {
        size = 0;
        ok = false;
    }
    const uint8_t* src = RegionFlash(r);
    for (uint32_t off = 0; off < size; off += 256) {
        uint32_t n = size - off < 256 ? size - off : 256;
        Begin(RSP_DATA);
        Put((uint8_t)r);
        PutNum(off, 3);
        PutPacked(src + off, n);
        Send();
    }
    Begin(RSP_END);
    Put((uint8_t)r);
    PutNum(size, 3);
    Put(ok ? ST_OK : ST_FAIL);
    Send();
}

// ── Input ────────────────────────────────────────────────────────────
uint8_t in[640];
uint32_t inLen;
bool inSysex;

uint32_t GetNum(const uint8_t* p, int bytes)
{
    uint32_t v = 0;
    for (int i = bytes - 1; i >= 0; i--) v = (v << 7) | (p[i] & 0x7F);
    return v;
}

uint32_t Unpack(const uint8_t* p, uint32_t n, uint8_t* dst)
{
    uint32_t o = 0;
    for (uint32_t i = 0; i < n;) {
        uint8_t hi = p[i++];
        for (int j = 0; j < 7 && i < n; j++) dst[o++] = (uint8_t)(p[i++] | (((hi >> j) & 1u) << 7));
    }
    return o;
}

void Handle(const uint8_t* m, uint32_t n)   // m = after the header, n excludes F7
{
    if (n < 1) return;
    const uint8_t cmd = m[0];
    switch (cmd) {
        case CMD_HELLO:
            SendInfo();
            break;
        case CMD_READ:
            if (n >= 2) ReadRegion(m[1]);
            break;
        case CMD_BEGIN: {
            if (n < 5) { Ack(cmd, ST_BAD); break; }
            int r = m[1];
            if (r == 0) StopAndWait();
            else if (gS.fileSel == r) PushEvent(EV_FILE, 0, gS.fileLoop);
            Ack(cmd, RegionBegin(r, GetNum(m + 2, 3)) ? ST_OK : ST_BAD);
            break;
        }
        case CMD_DATA: {
            if (n < 5) { Ack(cmd, ST_BAD); break; }
            uint32_t off = GetNum(m + 2, 3);
            static uint8_t buf[300];
            uint32_t k = Unpack(m + 5, n - 5, buf);
            Ack(cmd, RegionData(off, buf, k) ? ST_OK : ST_BAD, off + k);
            break;
        }
        case CMD_END: {
            bool ok = RegionEnd();
            if (ok && n >= 2 && m[1] == 0) gS.loadDone = 1;   // core 0 resends sounds + mix
            Ack(cmd, ok ? ST_OK : ST_FAIL);
            break;
        }
        case CMD_ERASE:
            if (n >= 2 && m[1] >= 1 && m[1] <= FILE_SLOTS) {
                if (gS.fileSel == m[1]) PushEvent(EV_FILE, 0, gS.fileLoop);
                RegionErase(m[1]);
                Ack(cmd, ST_OK);
            } else {
                Ack(cmd, ST_BAD);
            }
            break;
        case CMD_TRANSPORT:
            if (n >= 2) PushEvent(EV_TRANSPORT, m[1] ? 1 : 0, 0);
            sleep_ms(5);
            SendInfo();
            break;
        case CMD_FILE:
            if (n >= 3 && m[1] <= FILE_SLOTS) PushEvent(EV_FILE, m[1], m[2] ? 1 : 0);
            sleep_ms(5);
            SendInfo();
            break;
        default:
            break;
    }
}

void Feed(uint8_t b)
{
    if (b == 0xF0) { inSysex = true; inLen = 0; }
    if (!inSysex) return;
    if (b == 0xF7) {
        inSysex = false;
        if (inLen > sizeof HDR && memcmp(in, HDR, sizeof HDR) == 0)
            Handle(in + sizeof HDR, inLen - sizeof HDR);
        return;
    }
    if (b & 0x80 && b != 0xF0) { inSysex = false; return; }   // broken message
    if (inLen < sizeof in) in[inLen++] = b;
    else inSysex = false;
}

}  // namespace

void LinkCore1Main(void)
{
    board_init();
    tud_init(0);

    while (true) {
        tud_task();
        gS.lpConnected = tud_midi_mounted();
        uint8_t buf[64];
        while (tud_midi_available()) {
            uint32_t n = tud_midi_stream_read(buf, sizeof buf);
            for (uint32_t i = 0; i < n; i++) Feed(buf[i]);
        }
    }
}
