#pragma once
// Host stand-in: the real drawing code (OneBitGraphicsDisplayImpl), over a
// plain 128x64 framebuffer the renderer saves as an image. With a probe
// set (the screen audit, audit.cpp), every frame's drawing is reported to
// it as it happens; the renderer sets none.
#include <cstring>
#include "daisy_seed.h"
#include "hid/disp/display.h"

namespace daisy
{
// What the screen audit hears: each frame's start and end, every pixel
// (with coordinates as asked for, before any clipping -- a negative x
// arrives wrapped past 127), and the shapes and 6x8 text drawn (a
// shape's pixels come between its call and ShapeEnd()).
struct DisplayProbe
{
    virtual ~DisplayProbe() {}
    virtual void FrameStart() {}
    virtual void FrameEnd() {}
    virtual void Pixel(int x, int y, bool on) {}
    virtual void Line(int x1, int y1, int x2, int y2, bool on) {}
    virtual void Rect(int x1, int y1, int x2, int y2, bool fill, bool on) {}
    virtual void Arc(int x, int y, int r, bool on) {}
    virtual void ShapeEnd() {}
    virtual void TextBegin(const char* s, int font_w, int font_h, bool on) {}
    virtual void TextEnd(const char* s, int drawn) {}
};

class HostDisplay : public OneBitGraphicsDisplayImpl<HostDisplay>
{
  public:
    uint16_t Height() const override { return 64; }
    uint16_t Width() const override { return 128; }
    void     Fill(bool on) override
    {
        if(probe)
            probe->FrameStart();
        memset(px, on ? 1 : 0, sizeof(px));
    }
    void DrawPixel(uint_fast8_t x, uint_fast8_t y, bool on) override
    {
        if(probe)
            probe->Pixel(x, y, on);
        if(x < 128 && y < 64)
            px[y][x] = on ? 1 : 0;
    }
    void DrawLine(uint_fast8_t x1, uint_fast8_t y1, uint_fast8_t x2, uint_fast8_t y2, bool on) override
    {
        if(probe)
            probe->Line(x1, y1, x2, y2, on);
        OneBitGraphicsDisplayImpl<HostDisplay>::DrawLine(x1, y1, x2, y2, on);
        if(probe)
            probe->ShapeEnd();
    }
    void DrawRect(uint_fast8_t x1, uint_fast8_t y1, uint_fast8_t x2, uint_fast8_t y2, bool on,
                  bool fill = false) override
    {
        if(probe)
            probe->Rect(x1, y1, x2, y2, fill, on);
        OneBitGraphicsDisplayImpl<HostDisplay>::DrawRect(x1, y1, x2, y2, on, fill);
        if(probe)
            probe->ShapeEnd();
    }
    void DrawArc(uint_fast8_t x, uint_fast8_t y, uint_fast8_t radius, int_fast16_t start_angle,
                 int_fast16_t sweep, bool on) override
    {
        if(probe)
            probe->Arc(x, y, radius, on);
        OneBitGraphicsDisplayImpl<HostDisplay>::DrawArc(x, y, radius, start_angle, sweep, on);
        if(probe)
            probe->ShapeEnd();
    }
    char WriteString(const char* str, FontDef font, bool on) override
    {
        if(!probe)
            return OneBitGraphicsDisplayImpl<HostDisplay>::WriteString(str, font, on);
        probe->TextBegin(str, font.FontWidth, font.FontHeight, on);
        int drawn = 0;
        for(const char* s = str; *s; s++)
            if(WriteChar(*s, font, on) == *s)
                drawn++;
        probe->TextEnd(str, drawn);
        return *str;
    }
    void Update() override
    {
        if(probe)
            probe->FrameEnd();
    }
    bool          UpdateFinished() override { return true; }
    uint8_t       px[64][128] = {};
    DisplayProbe* probe       = nullptr;
};
} // namespace daisy
