#pragma once
#include "daisy_core.h"
#include "dev/oled_ssd130x.h"
#include "per/i2c.h"
#include "sys/system.h"
#include <string.h>

// The frame as it goes out, where the DMA can read it: D2 SRAM, not
// cached (as a static member the section attribute was dropped, and the
// buffer landed in cached AXI SRAM: the DMA sent what the cache hadn't
// written back -- a blank screen). The data control byte, then the 1024
// bytes of the picture. This header is main.cpp's alone.
static uint8_t DMA_BUFFER_MEM_SECTION g_oled_frame[1 + 128 * 64 / 8];

// libDaisy's SSD1306/SSD1309 I2C driver, sending each frame in one DMA
// transfer, plus the panel commands the screen saver needs (contrast,
// panel on/off) -- the stock driver only sends them during Init().
// OledDisplay keeps its driver private, so the one instance registers
// itself for Command().
//
// The stock Update() sends every byte of the frame as its own blocking
// I2C transaction: about 90 ms a frame at 400 kHz, the main loop waiting
// on each byte -- and while the audio callback takes most of the
// processor, every gap between those 1024 transactions stretches, so the
// screen crawls exactly when the Groovebox is busiest. Here the panel is
// put in horizontal addressing once, and a frame is a single transfer
// (the data control byte, then all 1024 bytes) that the DMA runs on its
// own: ~23 ms on the bus whatever the load, the main loop free meanwhile.
class PodOledDriver : public daisy::SSD130xI2c128x64Driver
{
  public:
    void Init(Config config)
    {
        daisy::SSD130xI2c128x64Driver::Init(config);
        address_ = config.transport_config.i2c_address;
        i2c_.Init(config.transport_config.i2c_config); // the same I2C1, for its DMA
        // Horizontal addressing over the whole panel: each frame's bytes
        // then fill it page by page from the top left, in one stream.
        transport_.SendCommand(0x20);
        transport_.SendCommand(0x00);
        g_oled_frame[0] = 0x40; // what follows is display data
        instance_ = this;
    }

    // A new frame, sent only when it differs from the last one. One still
    // on the bus is finished first (frames come at ~30 Hz and a transfer
    // takes ~23 ms, so that's rare and short), so every frame asked for is
    // shown -- a "Loading" drawn just before a long job included.
    void Update()
    {
        while(Busy()) {}
        if(!resend_ && memcmp(g_oled_frame + 1, buffer_, sizeof(buffer_)) == 0)
            return;
        memcpy(g_oled_frame + 1, buffer_, sizeof(buffer_));
        // Back to the top left (column 0-127, page 0-7).
        static const uint8_t kHome[] = {0x00, 0x21, 0x00, 0x7F, 0x22, 0x00, 0x07};
        i2c_.TransmitBlocking(address_, const_cast<uint8_t*>(kHome), sizeof(kHome), kTimeoutMs);
        busy_     = true;
        sent_ms_  = daisy::System::GetNow();
        resend_   = false;
        if(i2c_.TransmitDma(address_, g_oled_frame, sizeof(g_oled_frame), &Done, this)
           != daisy::I2CHandle::Result::OK)
        {
            busy_   = false;
            resend_ = true;
        }
    }

    // Main loop only (it shares the display's I2C bus): after the frame
    // on its way, if there is one.
    static void Command(uint8_t cmd)
    {
        if(!instance_)
            return;
        while(instance_->Busy()) {}
        instance_->transport_.SendCommand(cmd);
    }

  private:
    static constexpr uint32_t kTimeoutMs = 20;
    // A transfer that never finishes (a stuck bus) isn't waited on for
    // ever: after this long the next frame goes anyway.
    static constexpr uint32_t kStuckMs = 100;

    bool Busy()
    {
        if(busy_ && daisy::System::GetNow() - sent_ms_ > kStuckMs)
        {
            busy_   = false;
            resend_ = true;
        }
        return busy_;
    }
    static void Done(void* context, daisy::I2CHandle::Result result)
    {
        PodOledDriver* d = static_cast<PodOledDriver*>(context);
        if(result != daisy::I2CHandle::Result::OK)
            d->resend_ = true; // the panel may hold half a frame: send the next in full
        d->busy_ = false;
    }

    daisy::I2CHandle  i2c_;
    uint8_t           address_ = 0x3C;
    volatile bool     busy_    = false;
    volatile bool     resend_  = true;
    volatile uint32_t sent_ms_ = 0;
    static inline PodOledDriver*                 instance_ = nullptr;
};
