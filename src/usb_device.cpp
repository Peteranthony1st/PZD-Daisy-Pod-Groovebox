#include "usb_device.h"
#include <cstring>
#include "stm32h7xx_hal.h"
extern "C"
{
#include "usbd_core.h"
#include "usbd_ctlreq.h"
#include "usbd_ioreq.h"
#include "usbd_msc.h"
#include "ff_gen_drv.h"
}
#include "util/sd_diskio.h"
#include "itcm.h"
#include "sys/system.h"

// libDaisy's (hid/usb.cpp, with the USB interrupt's handler, and
// usbd/usbd_conf.c, the low-level driver) and per/sdmmc.cpp's SD handle.
extern "C" USBD_HandleTypeDef hUsbDeviceFS;
extern "C" PCD_HandleTypeDef  hpcd_USB_OTG_FS;
extern SD_HandleTypeDef       hsd1;

// The USB core's IN endpoint and device registers (as the HAL's own
// USBx_INEP/USBx_DEVICE macros, for the FS core).
#define USBx_INEP_FS(i) \
    ((USB_OTG_INEndpointTypeDef*)(USB_OTG_FS_PERIPH_BASE + USB_OTG_IN_ENDPOINT_BASE + (i)*USB_OTG_EP_REG_SIZE))
#define USBx_OUTEP_FS(i) \
    ((USB_OTG_OUTEndpointTypeDef*)(USB_OTG_FS_PERIPH_BASE + USB_OTG_OUT_ENDPOINT_BASE + (i)*USB_OTG_EP_REG_SIZE))
#define USB_OTG_FS_DEVICE ((USB_OTG_DeviceTypeDef*)(USB_OTG_FS_PERIPH_BASE + USB_OTG_DEVICE_BASE))

namespace
{
// --- Device and strings ----------------------------------------------------

// Two devices, never both at once (see usb_device.h): normally the
// Groovebox -- audio and MIDI -- and with USB disk on, the card as a drive.
// Each has its own PID, so a computer never mixes up the two (Windows keeps
// drivers per VID/PID): ST's VID with the Daisy's own PID, and ST's mass
// storage PID for the drive.
constexpr uint16_t kVid     = 0x0483;
constexpr uint16_t kPid     = 0x5740;
constexpr uint16_t kPidDisk = 0x5720;
volatile bool      g_disk_mode = false; // which device the computer sees

// The card as a drive, asked for across a restart (RestartIntoDisk()): two
// RTC backup registers -- kept through a reset and left alone by the
// bootloader (a flag in the backup SRAM, beside its BootInfo, didn't
// survive) -- a word and its complement, so garbage never reads as a
// request.
constexpr uint32_t kDiskBootWord = 0x55B0D15C;
bool               g_disk_boot   = false; // this start is the drive's

void BackupOn()
{
    PWR->CR1 |= PWR_CR1_DBP;
    while(!(PWR->CR1 & PWR_CR1_DBP))
    {
    }
    RCC->APB4ENR |= RCC_APB4ENR_RTCAPBEN;
    (void)RCC->APB4ENR;
}


alignas(4) uint8_t kDeviceDesc[USB_LEN_DEV_DESC] = {
    USB_LEN_DEV_DESC, USB_DESC_TYPE_DEVICE,
    0x00, 0x02,       // USB 2.0
    0x00, 0x00, 0x00, // class per interface
    USB_MAX_EP0_SIZE,
    LOBYTE(kVid), HIBYTE(kVid), LOBYTE(kPid), HIBYTE(kPid),
    0x01, 0x03, // bcdDevice 3.01: not libDaisy's CDC device
    USBD_IDX_MFC_STR, USBD_IDX_PRODUCT_STR, USBD_IDX_SERIAL_STR,
    USBD_MAX_NUM_CONFIGURATION,
};

alignas(4) uint8_t kLangIdDesc[USB_LEN_LANGID_STR_DESC] = {
    USB_LEN_LANGID_STR_DESC, USB_DESC_TYPE_STRING, 0x09, 0x04, // English (US)
};

alignas(4) uint8_t g_str[USBD_MAX_STR_DESC_SIZ];

uint8_t* DeviceDesc(USBD_SpeedTypeDef, uint16_t* len)
{
    const uint16_t pid = g_disk_mode ? kPidDisk : kPid;
    kDeviceDesc[10]    = LOBYTE(pid);
    kDeviceDesc[11]    = HIBYTE(pid);
    *len               = sizeof(kDeviceDesc);
    return kDeviceDesc;
}
uint8_t* LangIdDesc(USBD_SpeedTypeDef, uint16_t* len)
{
    *len = sizeof(kLangIdDesc);
    return kLangIdDesc;
}
uint8_t* Str(const char* s, uint16_t* len)
{
    USBD_GetString((uint8_t*)s, g_str, len);
    return g_str;
}
uint8_t* MfcDesc(USBD_SpeedTypeDef, uint16_t* len)
{
    return Str("PZD", len);
}
uint8_t* ProductDesc(USBD_SpeedTypeDef, uint16_t* len)
{
    return Str("PZD Groovebox", len);
}
uint8_t* SerialDesc(USBD_SpeedTypeDef, uint16_t* len)
{
    // The chip's unique ID, so each Groovebox is its own drive and port;
    // the drive's ends in D, so a computer never takes it for the
    // Groovebox it saw under the same number a moment before.
    static char hex[26];
    const uint32_t id[3] = {*(uint32_t*)UID_BASE, *(uint32_t*)(UID_BASE + 4),
                            *(uint32_t*)(UID_BASE + 8)};
    for(int w = 0; w < 3; w++)
        for(int n = 0; n < 8; n++)
            hex[w * 8 + n] = "0123456789ABCDEF"[(id[w] >> (28 - 4 * n)) & 0xF];
    hex[24] = g_disk_mode ? 'D' : '\0';
    hex[25] = '\0';
    return Str(hex, len);
}
uint8_t* ConfigDesc(USBD_SpeedTypeDef, uint16_t* len)
{
    return Str("PZD Groovebox", len);
}
uint8_t* InterfaceDesc(USBD_SpeedTypeDef, uint16_t* len)
{
    return Str("PZD Groovebox", len);
}

USBD_DescriptorsTypeDef kDesc = {DeviceDesc, LangIdDesc, MfcDesc, ProductDesc,
                                 SerialDesc, ConfigDesc, InterfaceDesc};

// --- Configurations -------------------------------------------------------
// The Groovebox: audio control (0), audio to the computer (1) and from it
// (2), MIDI (3). The drive: mass storage (0), alone.

constexpr uint8_t  kItfAudio    = 1;    // audio streaming, Groovebox -> computer
constexpr uint8_t  kItfAudioIn  = 2;    // audio streaming, computer -> Groovebox
constexpr uint8_t  kMidiIn      = 0x02; // OUT endpoint: computer -> Groovebox
constexpr uint8_t  kMidiOut     = 0x82; // IN endpoint: Groovebox -> computer
constexpr uint8_t  kAudioOut    = 0x83; // IN endpoint, isochronous: the mix
constexpr uint8_t  kAudioIn     = 0x03; // OUT endpoint, isochronous: into Audio In
constexpr uint8_t  kMidiPacket  = 64;
// 48 kHz, stereo, 24-bit. A 1 ms packet carries 48 frames going out (see
// AudioKick()) and 47, 48 or 49 coming in (the computer's own sizes), so
// 49 at most.
constexpr uint32_t kRate        = 48000;
constexpr uint16_t kAudioPacket = 49 * 2 * 3;
constexpr uint16_t kCfgLen      = 249;

constexpr uint16_t kCfgDiskLen  = 32;

#define PZD_RATE (uint8_t)(kRate & 0xFF), (uint8_t)((kRate >> 8) & 0xFF), (uint8_t)(kRate >> 16)

alignas(4) uint8_t kCfgDesc[kCfgLen] = {
    0x09, USB_DESC_TYPE_CONFIGURATION, LOBYTE(kCfgLen), HIBYTE(kCfgLen),
    0x04, // interfaces
    0x01, 0x00,
    0x80, // bus powered
    0xFA, // 500 mA
    // Interface 0: audio control. The mix (a synthesizer, terminal 1) to
    // USB (2); USB (3) to a line input (4). MIDI's streaming interface
    // belongs to it too.
    0x09, USB_DESC_TYPE_INTERFACE, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00,
    0x0B, 0x24, 0x01, 0x00, 0x01, 0x35, 0x00, 0x03, kItfAudio, kItfAudioIn, 0x03, // 53 bytes
    0x0C, 0x24, 0x02, 0x01, 0x13, 0x07, 0x00, 0x02, 0x03, 0x00, 0x00, 0x00, // in: synth, L R
    0x09, 0x24, 0x03, 0x02, 0x01, 0x01, 0x00, 0x01, 0x00,                   // out: USB <- 1
    0x0C, 0x24, 0x02, 0x03, 0x01, 0x01, 0x00, 0x02, 0x03, 0x00, 0x00, 0x00, // in: USB, L R
    0x09, 0x24, 0x03, 0x04, 0x03, 0x06, 0x00, 0x03, 0x00,                   // out: line <- 3
    // Interface 1: audio to the computer. Alternate 0 sends nothing; 1 the mix
    0x09, USB_DESC_TYPE_INTERFACE, kItfAudio, 0x00, 0x00, 0x01, 0x02, 0x00, 0x00,
    0x09, USB_DESC_TYPE_INTERFACE, kItfAudio, 0x01, 0x01, 0x01, 0x02, 0x00, 0x00,
    0x07, 0x24, 0x01, 0x02, 0x01, 0x01, 0x00, // general: terminal 2, PCM
    0x0B, 0x24, 0x02, 0x01, 0x02, 0x03, 0x18, 0x01, PZD_RATE, // type I: 2 ch, 24-bit
    0x09, USB_DESC_TYPE_ENDPOINT, kAudioOut, 0x05, // isochronous, asynchronous
    LOBYTE(kAudioPacket), HIBYTE(kAudioPacket), 0x01, 0x00, 0x00,
    0x07, 0x25, 0x01, 0x00, 0x00, 0x00, 0x00,
    // Interface 2: audio from the computer. Adaptive, no feedback endpoint:
    // the computer sends at its own rate and the reader adapts to it (see
    // AudioRead()), as macOS accepts; an asynchronous one needs a feedback
    // endpoint, polled only every few frames.
    0x09, USB_DESC_TYPE_INTERFACE, kItfAudioIn, 0x00, 0x00, 0x01, 0x02, 0x00, 0x00,
    0x09, USB_DESC_TYPE_INTERFACE, kItfAudioIn, 0x01, 0x01, 0x01, 0x02, 0x00, 0x00,
    0x07, 0x24, 0x01, 0x03, 0x01, 0x01, 0x00, // general: terminal 3, PCM
    0x0B, 0x24, 0x02, 0x01, 0x02, 0x03, 0x18, 0x01, PZD_RATE,
    0x09, USB_DESC_TYPE_ENDPOINT, kAudioIn, 0x09, // isochronous, adaptive
    LOBYTE(kAudioPacket), HIBYTE(kAudioPacket), 0x01, 0x00, 0x00,
    0x07, 0x25, 0x01, 0x00, 0x00, 0x00, 0x00,
    // Interface 3: MIDI streaming, one cable each way
    0x09, USB_DESC_TYPE_INTERFACE, 0x03, 0x00, 0x02, 0x01, 0x03, 0x00, 0x00,
    0x07, 0x24, 0x01, 0x00, 0x01, 0x41, 0x00, // header, 65 bytes of MS descriptors
    0x06, 0x24, 0x02, 0x01, 0x01, 0x00,       // IN jack, embedded, 1
    0x06, 0x24, 0x02, 0x02, 0x02, 0x00,       // IN jack, external, 2
    0x09, 0x24, 0x03, 0x01, 0x03, 0x01, 0x02, 0x01, 0x00, // OUT jack, embedded, 3 <- 2
    0x09, 0x24, 0x03, 0x02, 0x04, 0x01, 0x01, 0x01, 0x00, // OUT jack, external, 4 <- 1
    0x09, USB_DESC_TYPE_ENDPOINT, kMidiIn, 0x02, kMidiPacket, 0x00, 0x00, 0x00, 0x00,
    0x05, 0x25, 0x01, 0x01, 0x01, // -> embedded IN jack 1
    0x09, USB_DESC_TYPE_ENDPOINT, kMidiOut, 0x02, kMidiPacket, 0x00, 0x00, 0x00, 0x00,
    0x05, 0x25, 0x01, 0x01, 0x03, // <- embedded OUT jack 3
};
static_assert(sizeof(kCfgDesc) == kCfgLen, "configuration length");

alignas(4) uint8_t kCfgDiskDesc[kCfgDiskLen] = {
    0x09, USB_DESC_TYPE_CONFIGURATION, LOBYTE(kCfgDiskLen), HIBYTE(kCfgDiskLen),
    0x01, 0x01, 0x00, 0x80, 0xFA,
    // Interface 0: mass storage, SCSI, bulk-only
    0x09, USB_DESC_TYPE_INTERFACE, 0x00, 0x00, 0x02, 0x08, 0x06, 0x50, 0x00,
    0x07, USB_DESC_TYPE_ENDPOINT, MSC_EPIN_ADDR, 0x02, LOBYTE(MSC_MAX_FS_PACKET),
    HIBYTE(MSC_MAX_FS_PACKET), 0x00,
    0x07, USB_DESC_TYPE_ENDPOINT, MSC_EPOUT_ADDR, 0x02, LOBYTE(MSC_MAX_FS_PACKET),
    HIBYTE(MSC_MAX_FS_PACKET), 0x00,
};

alignas(4) uint8_t kQualifierDesc[USB_LEN_DEV_QUALIFIER_DESC] = {
    USB_LEN_DEV_QUALIFIER_DESC, USB_DESC_TYPE_DEVICE_QUALIFIER, 0x00, 0x02, 0x00, 0x00, 0x00,
    0x40, 0x01, 0x00,
};

uint8_t* CfgDesc(uint16_t* len)
{
    if(g_disk_mode)
    {
        *len = sizeof(kCfgDiskDesc);
        return kCfgDiskDesc;
    }
    *len = sizeof(kCfgDesc);
    return kCfgDesc;
}
uint8_t* QualifierDesc(uint16_t* len)
{
    *len = sizeof(kQualifierDesc);
    return kQualifierDesc;
}

// --- MIDI ------------------------------------------------------------------

UsbMidiTransport::MidiRxParseCallback g_rx_cb  = nullptr;
void*                                 g_rx_ctx = nullptr;
alignas(4) uint8_t                    g_rx_packet[kMidiPacket];

// USB-MIDI 4-byte packets waiting to go out, and the one in flight.
constexpr size_t kTxRing = 1024;
uint8_t          g_tx_ring[kTxRing];
// Bytes, multiples of 4. Head: the control tick only (Tx()); tail: the
// USB interrupt only (MidiKick()) -- the tick preempts USB, so neither
// touches the other's.
volatile size_t g_tx_head = 0, g_tx_tail = 0;
alignas(4) uint8_t g_tx_packet[kMidiPacket];
volatile bool    g_tx_busy = false;

// MIDI bytes per USB-MIDI code index (USB MIDI 1.0, table 4-1).
constexpr uint8_t kCinSize[16] = {0, 0, 2, 3, 3, 1, 2, 3, 3, 3, 3, 3, 2, 2, 3, 1};

void MidiRx(uint32_t len)
{
    uint8_t bytes[kMidiPacket];
    size_t  n = 0;
    for(uint32_t i = 0; i + 4 <= len; i += 4)
    {
        const uint8_t cin = g_rx_packet[i] & 0x0F;
        if(cin < 2) // reserved: a garbled packet
            continue;
        for(uint8_t k = 0; k < kCinSize[cin]; k++)
            bytes[n++] = g_rx_packet[i + 1 + k];
    }
    if(n > 0 && g_rx_cb)
        g_rx_cb(bytes, n, g_rx_ctx);
}

void MidiKick(USBD_HandleTypeDef* pdev)
{
    if(g_tx_busy || g_tx_head == g_tx_tail)
        return;
    size_t n = 0;
    while(g_tx_tail != g_tx_head && n < kMidiPacket)
    {
        g_tx_packet[n++] = g_tx_ring[g_tx_tail];
        g_tx_tail        = (g_tx_tail + 1) % kTxRing;
    }
    g_tx_busy = true;
    USBD_LL_Transmit(pdev, kMidiOut, g_tx_packet, n);
}

void TxPacket(uint8_t cin, uint8_t b0, uint8_t b1, uint8_t b2)
{
    if((g_tx_head + 4) % kTxRing == g_tx_tail)
        return; // full: nobody's reading
    g_tx_ring[g_tx_head]     = cin;
    g_tx_ring[g_tx_head + 1] = b0;
    g_tx_ring[g_tx_head + 2] = b1;
    g_tx_ring[g_tx_head + 3] = b2;
    g_tx_head                = (g_tx_head + 4) % kTxRing;
}

// One MIDI message (status byte first) as USB-MIDI packets, cable 0.
void TxMessage(const uint8_t* m, size_t size)
{
    const uint8_t s = m[0];
    if(s < 0xF0)
    {
        const size_t want = (s & 0xF0) == 0xC0 || (s & 0xF0) == 0xD0 ? 2 : 3;
        if(size == want)
            TxPacket(s >> 4, s, m[1], want == 3 ? m[2] : 0);
    }
    else if(s >= 0xF8) // real-time: CIN 0xF
        TxPacket(0x0F, s, 0, 0);
    else if(s == 0xF2 && size == 3)
        TxPacket(0x03, s, m[1], m[2]);
    else if((s == 0xF1 || s == 0xF3) && size == 2)
        TxPacket(0x02, s, m[1], 0);
    else if(s == 0xF6 && size == 1)
        TxPacket(0x05, s, 0, 0);
    else if(s == 0xF0) // SysEx: 3 bytes a packet, the last says how many
    {
        size_t i = 0;
        for(; i + 3 < size; i += 3)
            TxPacket(0x04, m[i], m[i + 1], m[i + 2]);
        const size_t left = size - i;
        TxPacket((uint8_t)(0x04 + left), m[i], left > 1 ? m[i + 1] : 0, left > 2 ? m[i + 2] : 0);
    }
}

// --- The drive: the SD card, while USB disk is on ---------------------------

// The drive's card, as the USB interrupt sees it: on from StartDisk(),
// off at once when the computer ejects it, latching
// g_released for the main loop (which may be slow to look: the computer
// can follow an eject with other commands that change the MSC state).
volatile bool g_disk_on   = false;
// When the computer last read or wrote the card (HAL ms), to tell an
// eject's stop from a sleep's (see MscDataOut()).
volatile uint32_t g_last_access_ms = 0;
volatile bool g_released  = false;
// The drive has been configured by the computer since StartDisk(): after
// that, the device going unconfigured (the cable out) hands the card back.
volatile bool g_disk_configured = false;
// SD DMA reaches AXI SRAM (not DTCM, where the MSC handle may not be):
// every block goes through here, 32-byte aligned for the cache upkeep.
alignas(32) uint8_t g_blocks[MSC_MEDIA_PACKET];

int8_t StorageInit(uint8_t)
{
    return 0;
}
int8_t StorageCapacity(uint8_t, uint32_t* block_num, uint16_t* block_size)
{
    if(!g_disk_on)
        return -1;
    HAL_SD_CardInfoTypeDef info;
    HAL_SD_GetCardInfo(&hsd1, &info);
    *block_num  = info.LogBlockNbr;
    *block_size = (uint16_t)info.LogBlockSize;
    return 0;
}
int8_t StorageReady(uint8_t)
{
    return g_disk_on ? 0 : -1;
}
int8_t StorageWriteProtected(uint8_t)
{
    return 0;
}
// The drive's SCSI work runs in MscHandler() with the USB interrupt held
// off (its calls into the USB driver mustn't be interrupted by USB's own);
// only the card access itself, the slow part, lets USB back in.
struct UsbLetIn
{
    UsbLetIn() { NVIC_EnableIRQ(OTG_FS_IRQn); }
    ~UsbLetIn() { NVIC_DisableIRQ(OTG_FS_IRQn); }
};

int8_t StorageRead(uint8_t, uint8_t* buf, uint32_t blk, uint16_t count)
{
    UsbLetIn           let_in;
    constexpr uint32_t kMax = sizeof(g_blocks) / 512;
    while(count > 0)
    {
        if(!g_disk_on)
            return -1;
        const uint32_t n = count < kMax ? count : kMax;
        if(SD_Driver.disk_read(0, g_blocks, blk, n) != RES_OK)
            return -1;
        g_last_access_ms = HAL_GetTick();
        memcpy(buf, g_blocks, n * 512);
        buf += n * 512;
        blk += n;
        count -= n;
    }
    return 0;
}
int8_t StorageWrite(uint8_t, uint8_t* buf, uint32_t blk, uint16_t count)
{
    UsbLetIn           let_in;
    constexpr uint32_t kMax = sizeof(g_blocks) / 512;
    while(count > 0)
    {
        if(!g_disk_on)
            return -1;
        const uint32_t n = count < kMax ? count : kMax;
        memcpy(g_blocks, buf, n * 512);
        if(SD_Driver.disk_write(0, g_blocks, blk, n) != RES_OK)
            return -1;
        g_last_access_ms = HAL_GetTick();
        buf += n * 512;
        blk += n;
        count -= n;
    }
    return 0;
}
int8_t StorageMaxLun()
{
    return 0;
}

// SCSI INQUIRY: a removable disk.
int8_t kInquiry[STANDARD_INQUIRY_DATA_LEN] = {
    0x00, (int8_t)0x80, 0x02, 0x02, STANDARD_INQUIRY_DATA_LEN - 5, 0x00, 0x00, 0x00,
    'P', 'Z', 'D', ' ', ' ', ' ', ' ', ' ',                         // vendor
    'G', 'r', 'o', 'o', 'v', 'e', 'b', 'o', 'x', ' ', 'S', 'D', ' ', ' ', ' ', ' ', // product
    '1', '.', '0', ' ',                                             // revision
};

USBD_StorageTypeDef kStorage = {StorageInit,  StorageCapacity, StorageReady,  StorageWriteProtected,
                                StorageRead,  StorageWrite,    StorageMaxLun, kInquiry};

// The drive's state (ST's MSC handle, with its 4 KB transfer buffer),
// fixed here rather than allocated at each switch into disk mode.
USBD_MSC_BOT_HandleTypeDef g_msc;

USBD_MSC_BOT_HandleTypeDef* Msc()
{
    return (USBD_MSC_BOT_HandleTypeDef*)hUsbDeviceFS.pClassDataCmsit[0];
}

// --- Audio to the computer ---------------------------------------------------

// The mix, from the audio callback (AudioWrite(), the writer) to the USB
// interrupt (AudioKick(), the reader): frames in a ring, the indices
// free-running counts.
constexpr uint32_t kRing = 1024; // frames, a power of two
float              g_ring[kRing][2];
volatile uint32_t  g_ring_w = 0, g_ring_r = 0;
// Streaming: the computer chose alternate setting 1 (an app is listening).
volatile uint8_t   g_audio_alt = 0;
volatile bool      g_audio_busy = false; // a packet is in the endpoint
uint32_t           g_audio_sent = 0;     // its frames, taken from the ring
bool               g_audio_collected = false; // the computer has taken one since the start
alignas(4) uint8_t g_audio_packet[kAudioPacket];
// Where the packet in the endpoint began, to read it again if it's missed.
uint32_t           g_audio_r0    = 0;
float              g_audio_frac0 = 0.f;
bool               g_audio_collected_now = false; // one was collected since the last frame start
// How full the ring runs, smoothed: the audio callback writes 64 frames at
// a time, so the raw count saws up and down by a block.
float g_fill = 0.f;
// Where the fill is held: a block and two packets ahead, so a late block
// never runs the ring dry.
constexpr float kFillTarget = 64.f + 2.f * 48.f;
// Every packet is 48 frames, on the computer's clock: the Groovebox's own
// runs a little fast (about 48014 Hz), and packets of 49 now and then to
// make up for it (14 a second) left the computer re-estimating its rate --
// recordings were fine, but live playback (a browser's Listen) could fall
// into repeating until restarted. So the reader resamples instead, a hair
// faster than real time (at most 0.2%, too little to hear), which holds
// the fill -- the same as audio from the computer does (AudioRead()).
float g_out_frac  = 0.f;
float g_out_speed = 1.f;

DSY_ITCM_TEXT
inline float Hermite(float xm1, float x0, float x1, float x2, float t)
{
    const float c1 = 0.5f * (x1 - xm1);
    const float c2 = xm1 - 2.5f * x0 + 2.f * x1 - 0.5f * x2;
    const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
    return ((c3 * t + c2) * t + c1) * t + x0;
}

void AudioKick(USBD_HandleTypeDef* pdev)
{
    if(g_audio_alt != 1 || g_audio_busy)
        return;
    const uint32_t w    = g_ring_w;
    uint32_t       have = w - g_ring_r;
    // A backlog near the ring's size (packets the computer missed, put
    // back): the writer is about to lap the reader, which would read half-
    // written audio from then on. Skip to fresh audio instead: one click,
    // then clean.
    if(have > kRing - 2 * 64)
    {
        g_ring_r    = w - (uint32_t)kFillTarget;
        g_fill      = kFillTarget;
        g_out_frac  = 0.f;
        have        = (uint32_t)kFillTarget;
    }
    g_fill += 0.02f * ((float)have - g_fill);
    float want = 1.f + 0.00002f * (g_fill - kFillTarget);
    want       = want > 1.002f ? 1.002f : (want < 0.998f ? 0.998f : want);
    g_out_speed += 0.05f * (want - g_out_speed);

    // g_ring_r: the oldest frame still needed, one behind the reader's
    // place (the interpolation looks one back and two ahead).
    g_audio_r0    = g_ring_r;
    g_audio_frac0 = g_out_frac;
    uint32_t       rd = g_ring_r + 1;
    constexpr uint32_t n  = 48;
    uint8_t*       p  = g_audio_packet;
    for(uint32_t i = 0; i < n; i++)
    {
        float lr[2] = {0.f, 0.f}; // run dry: silence, not old audio
        if(w - rd >= 3)
        {
            const uint32_t a = (rd - 1) % kRing, b = rd % kRing, c = (rd + 1) % kRing,
                           d = (rd + 2) % kRing;
            for(int ch = 0; ch < 2; ch++)
                lr[ch] = Hermite(g_ring[a][ch], g_ring[b][ch], g_ring[c][ch], g_ring[d][ch], g_out_frac);
            g_out_frac += g_out_speed;
            while(g_out_frac >= 1.f)
            {
                g_out_frac -= 1.f;
                rd++;
            }
        }
        for(int c = 0; c < 2; c++)
        {
            float v = lr[c] > 1.f ? 1.f : (lr[c] < -1.f ? -1.f : lr[c]);
            const int32_t s24 = (int32_t)(v * 8388607.f);
            *p++              = (uint8_t)s24;
            *p++              = (uint8_t)(s24 >> 8);
            *p++              = (uint8_t)(s24 >> 16);
        }
    }
    g_ring_r     = rd - 1;
    g_audio_sent = g_ring_r - g_audio_r0;
    g_audio_busy = true;
    USBD_LL_Transmit(pdev, kAudioOut, g_audio_packet, n * 6);
}

void AudioStart()
{
    // A block and two packets behind the writer: see kFillTarget.
    g_ring_r          = g_ring_w - (uint32_t)kFillTarget;
    g_fill            = kFillTarget;
    g_audio_busy      = false;
    g_audio_sent      = 0;
    g_audio_collected = false;
    g_out_frac        = 0.f;
    g_out_speed       = 1.f;
}

// --- Audio from the computer ----------------------------------------------


// Received packets (the USB interrupt, the writer) to the audio callback
// (AudioRead(), the reader), which adds them to Audio In.
float              g_in_ring[kRing][2];
volatile uint32_t  g_in_w = 0, g_in_r = 0;
volatile uint8_t   g_in_alt     = 0;     // the computer is sending (alternate 1)
volatile bool      g_in_playing = false; // the reader has started on the ring
uint32_t           g_in_dry     = 0;     // blocks in a row that found it empty
alignas(4) uint8_t g_in_packet[kAudioPacket];
// The reader starts once this much is in, and the feedback holds it here:
// a block and four packets, so the computer's own timing jitter doesn't
// run it dry.
constexpr uint32_t kInTarget = 64 + 4 * 48;
void AudioInStart(USBD_HandleTypeDef* pdev)
{
    g_in_playing = false;
    g_in_dry     = 0;
    g_in_r       = g_in_w; // empty: fill to kInTarget, then play
    USBD_LL_PrepareReceive(pdev, kAudioIn, g_in_packet, kAudioPacket);
}

void AudioInReceived(USBD_HandleTypeDef* pdev, uint32_t len)
{
    const uint32_t n = len / 6;
    uint32_t       w = g_in_w;
    const uint8_t* p = g_in_packet;
    for(uint32_t i = 0; i < n && w - g_in_r < kRing; i++, w++) // full: drop the rest
        for(int c = 0; c < 2; c++, p += 3)
        {
            int32_t v = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24);
            g_in_ring[w % kRing][c] = (float)(v >> 8) * (1.f / 8388608.f);
        }
    __DMB();
    g_in_w = w;
    if(g_in_alt == 1)
        USBD_LL_PrepareReceive(pdev, kAudioIn, g_in_packet, kAudioPacket);
}

// --- The class: the drive's requests and endpoints to ST's MSC code, MIDI here

uint8_t ClassInit(USBD_HandleTypeDef* pdev, uint8_t cfgidx)
{
    USB_OTG_FS->GINTMSK &= ~(USB_OTG_GINTMSK_IISOIXFRM | USB_OTG_GINTMSK_PXFRM_IISOOXFRM); // see Init()
    if(g_disk_mode)
    {
        g_disk_configured = true;
        // ST's USBD_MSC_Init() without its malloc(): this runs in the USB
        // interrupt, at every switch into disk mode, and the main loop may
        // be inside malloc() itself -- newlib's isn't safe for that.
        memset(&g_msc, 0, sizeof(g_msc));
        pdev->pClassDataCmsit[0] = &g_msc;
        pdev->pClassData         = &g_msc;
        USBD_LL_OpenEP(pdev, MSC_EPOUT_ADDR, USBD_EP_TYPE_BULK, MSC_MAX_FS_PACKET);
        pdev->ep_out[MSC_EPOUT_ADDR & 0x0F].is_used = 1U;
        USBD_LL_OpenEP(pdev, MSC_EPIN_ADDR, USBD_EP_TYPE_BULK, MSC_MAX_FS_PACKET);
        pdev->ep_in[MSC_EPIN_ADDR & 0x0F].is_used = 1U;
        MSC_BOT_Init(pdev);
        return USBD_OK;
    }
    USBD_LL_OpenEP(pdev, kMidiOut, USBD_EP_TYPE_BULK, kMidiPacket);
    pdev->ep_in[kMidiOut & 0x0F].is_used = 1U;
    USBD_LL_OpenEP(pdev, kMidiIn, USBD_EP_TYPE_BULK, kMidiPacket);
    pdev->ep_out[kMidiIn & 0x0F].is_used = 1U;
    g_tx_busy = false;
    g_tx_head = g_tx_tail = 0;
    USBD_LL_PrepareReceive(pdev, kMidiIn, g_rx_packet, kMidiPacket);
    USBD_LL_OpenEP(pdev, kAudioOut, USBD_EP_TYPE_ISOC, kAudioPacket);
    pdev->ep_in[kAudioOut & 0x0F].is_used = 1U;
    USBD_LL_OpenEP(pdev, kAudioIn, USBD_EP_TYPE_ISOC, kAudioPacket);
    pdev->ep_out[kAudioIn & 0x0F].is_used = 1U;
    g_audio_alt  = 0;
    g_audio_busy = false;
    g_in_alt     = 0;
    g_in_playing = false;
    return USBD_OK;
}

uint8_t ClassDeInit(USBD_HandleTypeDef* pdev, uint8_t cfgidx)
{
    if(g_disk_mode)
    {
        // ST's USBD_MSC_DeInit() without its free() (see ClassInit()).
        USBD_LL_CloseEP(pdev, MSC_EPOUT_ADDR);
        pdev->ep_out[MSC_EPOUT_ADDR & 0x0F].is_used = 0U;
        USBD_LL_CloseEP(pdev, MSC_EPIN_ADDR);
        pdev->ep_in[MSC_EPIN_ADDR & 0x0F].is_used = 0U;
        if(pdev->pClassDataCmsit[0] != nullptr)
        {
            MSC_BOT_DeInit(pdev);
            pdev->pClassDataCmsit[0] = nullptr;
            pdev->pClassData         = nullptr;
        }
        return USBD_OK;
    }
    USBD_LL_CloseEP(pdev, kMidiOut);
    pdev->ep_in[kMidiOut & 0x0F].is_used = 0U;
    USBD_LL_CloseEP(pdev, kMidiIn);
    pdev->ep_out[kMidiIn & 0x0F].is_used = 0U;
    g_tx_busy = false;
    USBD_LL_CloseEP(pdev, kAudioOut);
    pdev->ep_in[kAudioOut & 0x0F].is_used = 0U;
    USBD_LL_CloseEP(pdev, kAudioIn);
    pdev->ep_out[kAudioIn & 0x0F].is_used = 0U;
    g_audio_alt  = 0;
    g_in_alt     = 0;
    g_in_playing = false;
    return USBD_OK;
}

uint8_t ClassSetup(USBD_HandleTypeDef* pdev, USBD_SetupReqTypedef* req)
{
    const uint8_t recipient = req->bmRequest & USB_REQ_RECIPIENT_MASK;
    if(g_disk_mode) // the drive's interface and endpoints: ST's MSC code
        return USBD_MSC.Setup(pdev, req);

    // Audio and MIDI. Standard requests: the audio streaming interface has
    // alternates 0 and 1, the rest only 0.
    static uint8_t zero[2] = {0, 0};
    static uint8_t alt     = 0;
    const bool     audio   = recipient == USB_REQ_RECIPIENT_INTERFACE
                       && LOBYTE(req->wIndex) == kItfAudio;
    const bool     audio_in = recipient == USB_REQ_RECIPIENT_INTERFACE
                          && LOBYTE(req->wIndex) == kItfAudioIn;
    if((req->bmRequest & USB_REQ_TYPE_MASK) == USB_REQ_TYPE_STANDARD)
        switch(req->bRequest)
        {
            case USB_REQ_GET_STATUS: USBD_CtlSendData(pdev, zero, 2); return USBD_OK;
            case USB_REQ_GET_INTERFACE:
                alt = audio ? g_audio_alt : (audio_in ? g_in_alt : 0);
                USBD_CtlSendData(pdev, &alt, 1);
                return USBD_OK;
            case USB_REQ_SET_INTERFACE:
                if(audio && req->wValue <= 1)
                {
                    USBD_LL_FlushEP(pdev, kAudioOut);
                    if(req->wValue == 1)
                        AudioStart();
                    g_audio_alt = (uint8_t)req->wValue; // the next frame starts it
                    return USBD_OK;
                }
                if(audio_in && req->wValue <= 1)
                {
                    g_in_alt  = (uint8_t)req->wValue;
                    if(req->wValue == 1)
                        AudioInStart(pdev);
                    else
                        g_in_playing = false;
                    return USBD_OK;
                }
                if(req->wValue == 0)
                    return USBD_OK;
                break;
            case USB_REQ_CLEAR_FEATURE: return USBD_OK;
            default: break;
        }
    // The audio endpoint's sampling rate (UAC1): one rate, so a SET_CUR is
    // taken and ignored, and GET_CUR says 48 kHz.
    if((req->bmRequest & USB_REQ_TYPE_MASK) == USB_REQ_TYPE_CLASS
       && recipient == USB_REQ_RECIPIENT_ENDPOINT
       && (LOBYTE(req->wIndex) == kAudioOut || LOBYTE(req->wIndex) == kAudioIn))
    {
        static uint8_t rate[3];
        if(req->bRequest == 0x01) // SET_CUR
        {
            USBD_CtlPrepareRx(pdev, rate, req->wLength < 3 ? req->wLength : 3);
            return USBD_OK;
        }
        if(req->bRequest == 0x81) // GET_CUR
        {
            rate[0] = (uint8_t)kRate;
            rate[1] = (uint8_t)(kRate >> 8);
            rate[2] = (uint8_t)(kRate >> 16);
            USBD_CtlSendData(pdev, rate, req->wLength < 3 ? req->wLength : 3);
            return USBD_OK;
        }
    }
    USBD_CtlError(pdev, req);
    return USBD_FAIL;
}

// The drive's endpoint events, handed from the USB interrupt (top
// priority, so audio packets go out on time) to MscHandler() (lowest
// priority, so a card access never holds up audio or the control tick).
// Bulk-only transport does one thing at a time, so a flag each is enough.
volatile bool g_msc_in = false, g_msc_out = false;
// An otherwise unused interrupt (HDMI-CEC), pended by software.
constexpr IRQn_Type kMscIrq = CEC_IRQn;

void MscDataOut(USBD_HandleTypeDef* pdev)
{
    USBD_MSC_BOT_HandleTypeDef* msc    = Msc();
    const bool                  is_cbw = msc && msc->bot_state == USBD_BOT_IDLE;
    USBD_MSC.DataOut(pdev, MSC_EPOUT_ADDR & 0x7F);
    // Let go: an eject (ST's MSC state, LoEj -- Windows, Linux), or a
    // START STOP UNIT with Start=0 while the card's in use. macOS ejects
    // with a plain stop (1B, byte 4 = 00), which ST's code ignores, after
    // unmounting -- which writes the card's clean flag -- and, while one of
    // the device's audio streams runs, not until it stops. It sends the
    // same stop to put an idle disk to sleep (Energy settings, 10 min),
    // with nothing read or written for that long: that's no eject, and
    // the next access wakes it.
    constexpr uint32_t kEjectWithinMs = 5 * 60 * 1000;
    // Byte 4's top half is a power condition: non-zero (Active, Idle,
    // Standby...) is power management, Start and LoEj ignored -- not a stop.
    const bool         stop = is_cbw && msc->cbw.CB[0] == 0x1B && (msc->cbw.CB[4] & 0xF0) == 0
                      && !(msc->cbw.CB[4] & 0x01)
                      && HAL_GetTick() - g_last_access_ms < kEjectWithinMs;
    if(g_disk_on && msc && (stop || msc->scsi_medium_state == SCSI_MEDIUM_EJECTED))
    {
        g_disk_on  = false;
        g_released = true;
    }
}

uint8_t ClassDataIn(USBD_HandleTypeDef* pdev, uint8_t epnum)
{
    if(g_disk_mode)
    {
        g_msc_in = true;
        NVIC_SetPendingIRQ(kMscIrq);
        return USBD_OK;
    }
    if(epnum == (kMidiOut & 0x7F))
        // The next goes at the next frame's start (ClassSof()): one MIDI
        // packet a frame. Sent back to back (three in one frame, a burst
        // of editor replies) they left macOS 26 no longer collecting the
        // audio packets at all, until the stream was reopened -- caught
        // with a log of every USB event, the stall starting the frame
        // after; one a frame, 16 minutes of the same editor traffic
        // without one. Still up to 64 KB/s of MIDI.
        g_tx_busy = false;
    if(epnum == (kAudioOut & 0x7F))
    {
        // Sent: the next one, for the next frame. (Queued at the frame's
        // own start it would go a frame late and every other frame.)
        g_audio_busy          = false;
        g_audio_collected     = true;
        g_audio_collected_now = true;
        AudioKick(pdev);
    }
    return USBD_OK;
}

uint8_t ClassDataOut(USBD_HandleTypeDef* pdev, uint8_t epnum)
{
    if(g_disk_mode)
    {
        g_msc_out = true;
        NVIC_SetPendingIRQ(kMscIrq);
        return USBD_OK;
    }
    if(epnum == kAudioIn)
    {
        AudioInReceived(pdev, USBD_LL_GetRxDataSize(pdev, epnum));
        return USBD_OK;
    }
    if(epnum == kMidiIn)
    {
        MidiRx(USBD_LL_GetRxDataSize(pdev, epnum));
        USBD_LL_PrepareReceive(pdev, kMidiIn, g_rx_packet, kMidiPacket);
    }
    return USBD_OK;
}

// Takes back an IN packet waiting in its endpoint, FIFO and all.
void CancelIn(uint8_t ep)
{
    HAL_PCD_EP_Abort(&hpcd_USB_OTG_FS, ep);
    USB_FlushTxFifo(USB_OTG_FS, ep & 0x0F);
    // Its "disabled" flag answered here: left for the HAL, its flush of the
    // FIFO would come after the next packet is in, and wipe that too.
    USBx_INEP_FS(ep & 0x0F)->DIEPINT = USB_OTG_DIEPINT_EPDISD;
}

// An isochronous IN packet still waiting at a frame's start on the frame
// before (its parity, DIEPCTL bit 16, isn't this frame's), missed its
// slot: cancel it. Done here, with the HAL's own incomplete-isochronous IN
// interrupt off (UsbDevice::Init()): that one cancels every waiting
// isochronous IN packet, including one armed for the coming frame -- with
// the feedback endpoint polled only every 8 ms, every other audio packet.
bool IsoMissed(uint8_t ep, uint32_t frame)
{
    const uint32_t ctl = USBx_INEP_FS(ep & 0x0F)->DIEPCTL;
    if(!(ctl & USB_OTG_DIEPCTL_EPENA) || ((ctl >> 16) & 1U) == (frame & 1U))
        return false;
    CancelIn(ep);
    return true;
}

uint8_t ClassIsoInIncomplete(USBD_HandleTypeDef* pdev, uint8_t epnum);

// The isochronous OUT endpoint, likewise: still waiting at a frame's start
// on the frame before (its packet didn't come, or came too late), it's
// pointed at this frame instead -- nothing disabled, one packet lost. The
// HAL's own incomplete-OUT handling (off, see UsbDevice::Init()) sets a
// global OUT NAK, disables the endpoint and waits for both to take; after
// one late packet during the drive's traffic, neither audio stream ever
// recovered.
bool IsoOutRetarget(uint8_t ep, uint32_t frame)
{
    volatile uint32_t& ctl = USBx_OUTEP_FS(ep & 0x0F)->DOEPCTL;
    if(!(ctl & USB_OTG_DOEPCTL_EPENA) || ((ctl >> 16) & 1U) == (frame & 1U))
        return false;
    ctl |= (frame & 1U) ? USB_OTG_DOEPCTL_SODDFRM : USB_OTG_DOEPCTL_SD0PID_SEVNFRM;
    return true;
}

uint8_t ClassSof(USBD_HandleTypeDef* pdev)
{
    if(g_disk_mode)
        return USBD_OK;
    const uint32_t frame = (USB_OTG_FS_DEVICE->DSTS & USB_OTG_DSTS_FNSOF) >> USB_OTG_DSTS_FNSOF_Pos;
    if(g_in_alt == 1)
        IsoOutRetarget(kAudioIn, frame);
    // Nothing collected for 20 frames though the computer's listening: a
    // stale packet can sit in the FIFO, and nothing then gets sent again
    // until the stream restarts. Flushed and sent afresh, without an abort
    // (which disables the endpoint: ST's errata ES0392 has a re-enabled
    // isochronous IN endpoint sending the transfer before) -- as other
    // Daisy USB audio's watchdog does -- and no aborts for missed frames
    // meanwhile. (macOS 26 can also stop collecting altogether, every
    // packet ready and none asked for, until the stream's reopened:
    // nothing here can help that one.)
    static uint32_t idle = 0;
    if(g_audio_alt != 1 || g_audio_collected_now)
        idle = 0;
    g_audio_collected_now = false;
    if(g_audio_alt == 1 && ++idle >= 20)
    {
        idle = 0;
        USBD_LL_FlushEP(pdev, kAudioOut);
        if(g_audio_busy)
        {
            g_ring_r   = g_audio_r0; // its frames again
            g_out_frac = g_audio_frac0;
        }
        g_audio_busy = false; // AudioKick() below sends one afresh
    }
    else if(g_audio_busy && g_audio_alt == 1 && idle < 4 && IsoMissed(kAudioOut, frame))
        ClassIsoInIncomplete(pdev, kAudioOut & 0x7F);
    MidiKick(pdev);
    AudioKick(pdev);
    return USBD_OK;
}

// An audio packet the computer didn't collect (the HAL has flushed it).
// At the stream's start, before the computer reads any, that costs
// nothing: start again from a fresh fill (keeping the frames would leave
// a backlog to work off). Mid-stream, its frames go back in the ring for
// the next one, or the audio would jump.
uint8_t ClassIsoInIncomplete(USBD_HandleTypeDef*, uint8_t epnum)
{
    if(epnum == (kAudioOut & 0x7F))
    {
        if(!g_audio_collected)
            AudioStart();
        else
        {
            g_ring_r     = g_audio_r0; // read it again from where it began
            g_out_frac   = g_audio_frac0;
            g_audio_sent = 0;
            g_audio_busy = false;
        }
    }
    return USBD_OK;
}

// A received packet missed (an OUT frame with nothing taken): listen again.
uint8_t ClassIsoOutIncomplete(USBD_HandleTypeDef* pdev, uint8_t epnum)
{
    if(epnum == kAudioIn && g_in_alt == 1)
        USBD_LL_PrepareReceive(pdev, kAudioIn, g_in_packet, kAudioPacket);
    return USBD_OK;
}

uint8_t ClassEp0RxReady(USBD_HandleTypeDef*)
{
    return USBD_OK; // a SET_CUR's rate: there's only the one
}

USBD_ClassTypeDef kClass = {
    ClassInit, ClassDeInit,          ClassSetup, nullptr, ClassEp0RxReady, ClassDataIn,
    ClassDataOut, ClassSof, ClassIsoInIncomplete, ClassIsoOutIncomplete, CfgDesc,  CfgDesc,
    CfgDesc,   QualifierDesc,
#if(USBD_SUPPORT_USER_STRING_DESC == 1U)
    nullptr,
#endif
};
} // namespace

extern "C" void CEC_IRQHandler()
{
    if(!g_disk_mode) // no drive this start: nothing of it to run
    {
        g_msc_in = g_msc_out = false;
        return;
    }
    NVIC_DisableIRQ(OTG_FS_IRQn); // see UsbLetIn
    if(g_msc_in)
    {
        g_msc_in = false;
        USBD_MSC.DataIn(&hUsbDeviceFS, MSC_EPIN_ADDR & 0x7F);
    }
    if(g_msc_out)
    {
        g_msc_out = false;
        MscDataOut(&hUsbDeviceFS);
    }
    NVIC_EnableIRQ(OTG_FS_IRQn);
}

namespace UsbDevice
{
void Init()
{
    // Asked for the drive? Taken once: a crash or power cut in disk mode
    // starts the Groovebox next time, not the drive again.
    BackupOn();
    g_disk_boot = RTC->BKP30R == kDiskBootWord && RTC->BKP31R == ~kDiskBootWord;
    RTC->BKP30R = 0;
    g_disk_mode           = g_disk_boot;
    USBD_Init(&hUsbDeviceFS, &kDesc, DEVICE_FS);
    // The USB core's 4 KB of FIFO, in 32-bit words: everything received
    // (shared), then each IN endpoint's own -- control, the drive, MIDI,
    // audio.
    HAL_PCDEx_SetRxFiFo(&hpcd_USB_OTG_FS, 0x100); // two audio packets and more
    HAL_PCDEx_SetTxFiFo(&hpcd_USB_OTG_FS, 0, 0x40);
    HAL_PCDEx_SetTxFiFo(&hpcd_USB_OTG_FS, 1, 0x80);
    HAL_PCDEx_SetTxFiFo(&hpcd_USB_OTG_FS, 2, 0x80);
    HAL_PCDEx_SetTxFiFo(&hpcd_USB_OTG_FS, 3, 0x80); // audio: a 294-byte packet
    USBD_RegisterClass(&hUsbDeviceFS, &kClass);
    USBD_MSC_RegisterStorage(&hUsbDeviceFS, &kStorage);
    // The start-of-frame interrupt (libDaisy leaves it off): ClassSof().
    // The HAL's incomplete-isochronous IN and OUT interrupts off:
    // ClassSof() looks after missed packets itself (IsoMissed(),
    // IsoOutRetarget()).
    hpcd_USB_OTG_FS.Init.Sof_enable = ENABLE;
    USB_OTG_FS->GINTMSK |= USB_OTG_GINTMSK_SOFM;
    USB_OTG_FS->GINTMSK &= ~(USB_OTG_GINTMSK_IISOIXFRM | USB_OTG_GINTMSK_PXFRM_IISOOXFRM);
    if(!g_disk_boot) // the drive starts once the card's handed over (StartDisk())
        USBD_Start(&hUsbDeviceFS);
    HAL_PWREx_EnableUSBVoltageDetector();
    // Top priority, the drive's work at the bottom: see usb_device.h.
    HAL_NVIC_SetPriority(OTG_FS_IRQn, 0, 0);
    HAL_NVIC_SetPriority(kMscIrq, 15, 0);
    HAL_NVIC_EnableIRQ(kMscIrq);
}

bool Connected()
{
    return hUsbDeviceFS.dev_state == USBD_STATE_CONFIGURED;
}

size_t MidiTxFree()
{
    return (g_tx_tail + kTxRing - g_tx_head - 4) % kTxRing;
}

bool DiskBoot()
{
    return g_disk_boot;
}

void StartDisk()
{
    g_released        = false;
    g_disk_configured = false;
    g_disk_on         = true;
    USBD_Start(&hUsbDeviceFS);
}

void RestartIntoDisk()
{
    BackupOn();
    RTC->BKP30R = kDiskBootWord;
    RTC->BKP31R = ~kDiskBootWord;
    __DSB();
    // Through the bootloader without its wait for a firmware upload.
    daisy::System::ResetToBootloader(daisy::System::BootloaderMode::DAISY_SKIP_TIMEOUT);
}

bool DiskReleased()
{
    // Unconfigured for a while -- the cable out, the computer gone. A
    // computer resets a new drive now and then, which unconfigures it for
    // a moment: that's no unplug.
    static uint32_t gone_since = 0;
    if(!g_disk_configured || Connected())
        gone_since = 0;
    else if(gone_since == 0)
        gone_since = HAL_GetTick() | 1U;
    return g_released || (gone_since != 0 && HAL_GetTick() - gone_since > 1500);
}
DSY_ITCM_TEXT
void AudioWrite(const float* l, const float* r, size_t n)
{
    uint32_t w = g_ring_w;
    for(size_t i = 0; i < n; i++, w++)
    {
        g_ring[w % kRing][0] = l[i];
        g_ring[w % kRing][1] = r[i];
    }
    __DMB(); // the frames land before the count that publishes them
    g_ring_w = w;
}

// The reader's place between frames, and how fast it moves through them:
// the computer's clock and the Groovebox's never quite agree, and
// computers follow the feedback only roughly, so the reader adapts itself
// -- a hair faster when the ring fills, slower when it empties (at most
// 0.2%, too little to hear) -- and the fill stays put.
float g_in_frac  = 0.f;
float g_in_speed = 1.f;
float g_in_avg   = (float)kInTarget;

DSY_ITCM_TEXT
void AudioRead(float* l, float* r, size_t n)
{
    if(g_in_alt != 1)
    {
        g_in_playing = false;
        return;
    }
    // g_in_r: the oldest frame still needed, one behind the reader's place
    // (the interpolation looks one back and two ahead).
    if(!g_in_playing)
    {
        if(g_in_w - g_in_r < kInTarget)
            return; // still filling
        g_in_playing = true;
        g_in_frac    = 0.f;
        g_in_speed   = 1.f;
        g_in_avg     = (float)kInTarget;
    }
    uint32_t rd = g_in_r + 1;
    g_in_avg += 0.02f * ((float)(g_in_w - rd) - g_in_avg);
    float want = 1.f + 0.00002f * (g_in_avg - (float)kInTarget);
    want       = want > 1.002f ? 1.002f : (want < 0.998f ? 0.998f : want);
    g_in_speed += 0.05f * (want - g_in_speed);

    // Short: only the missing frames are silent, and it plays on. Empty
    // for a good while (the computer stopped sending): wait to fill again.
    size_t i = 0;
    for(; i < n && g_in_w - rd >= 3; i++)
    {
        const float(*f)[2] = g_in_ring;
        const uint32_t a = (rd - 1) % kRing, b = rd % kRing, c = (rd + 1) % kRing,
                       d = (rd + 2) % kRing;
        l[i] += Hermite(f[a][0], f[b][0], f[c][0], f[d][0], g_in_frac);
        r[i] += Hermite(f[a][1], f[b][1], f[c][1], f[d][1], g_in_frac);
        g_in_frac += g_in_speed;
        while(g_in_frac >= 1.f)
        {
            g_in_frac -= 1.f;
            rd++;
        }
    }
    g_in_r   = rd - 1;
    g_in_dry = i < n ? g_in_dry + 1 : 0;
    if(g_in_dry >= 8)
        g_in_playing = false;
}

void Restart()
{
    NVIC_SystemReset();
}
} // namespace UsbDevice

void UsbMidiTransport::StartRx(MidiRxParseCallback callback, void* context)
{
    g_rx_ctx = context;
    g_rx_cb  = callback;
}

bool UsbMidiTransport::RxActive()
{
    return g_rx_cb != nullptr;
}

void UsbMidiTransport::Tx(uint8_t* buffer, size_t size)
{
    if(!UsbDevice::Connected() || g_disk_mode) // as the drive there's no MIDI
        return;
    // A run of messages: split at each status byte.
    size_t start = 0;
    while(start < size)
    {
        size_t end = start + 1;
        while(end < size && !(buffer[end] & 0x80))
            end++;
        if(buffer[start] == 0xF0 && end < size && buffer[end] == 0xF7)
            end++; // a SysEx ends with its F7, which goes in its last packet
        if(buffer[start] & 0x80)
            TxMessage(buffer + start, end - start);
        start = end;
    }
    // Sent at the next USB frame (ClassSof()), from the USB interrupt.
}
