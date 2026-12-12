#pragma once
#include <cstddef>
#include <cstdint>

// The Groovebox's USB device on the Daisy Seed's own micro-USB port (the
// one that powers it). Normally "PZD Groovebox", a computer sees two
// functions at once --
//
//   - a USB MIDI port (UsbMidiTransport, below, under libDaisy's
//     MidiHandler like the TRS jack's UART);
//   - a USB sound card both ways (AudioWrite(), AudioRead()).
//
// Started for it (see USB disk, below), it's a USB drive for the SD card
// instead, alone.
//
// It replaces libDaisy's UsbHandle/MidiUsbTransport, whose USB device is
// CDC with MIDI descriptors swapped in and can't carry a second function.
// Its own class (usb_device.cpp) serves the audio and MIDI interfaces, or
// runs ST's mass-storage code (Middlewares/.../Class/MSC) for the drive.
//
// Interrupts: the USB interrupt runs at the top priority (0), above the
// audio callback (lowered to 1 in main.cpp): an audio packet must go out
// in its 1 ms frame, and the audio callback can run for most of one. Its
// own work is a few microseconds. The drive's work -- card reads and
// writes of several ms -- is handed to a software interrupt at the lowest
// priority (15), below the 1 kHz control tick (14) and SysTick (14), so
// it never holds up audio or the sequencer, and the HAL's millisecond
// waits still advance. MIDI out is queued by the tick and sent from the
// USB interrupt at each 1 ms frame.
namespace UsbDevice
{
void Init();

// A computer has the device configured (MIDI can go out).
bool Connected();

// Bytes free in the MIDI out queue (4-byte USB-MIDI packets).
size_t MidiTxFree();

// USB disk. The Pod is one device or the other for a whole start, never
// both and never switching on the fly: normally the Groovebox (MIDI and
// audio); asked for (Global:USB), it restarts as a USB drive for the card
// -- RestartIntoDisk() -- and main.cpp, seeing DiskBoot(), runs only that
// (RunUsbDisk()) until the computer's done, then restarts as the Groovebox.
void RestartIntoDisk();
bool DiskBoot();
// The drive on the bus, once the Groovebox has closed the card.
void StartDisk();
// The computer ejected the drive, or went away (the cable unplugged).
bool DiskReleased();

// The mix to the computer as a USB sound card (stereo, 48 kHz, 24-bit):
// the audio callback hands over each block, as it goes to the codec.
void AudioWrite(const float* l, const float* r, size_t n);

// Audio from the computer (the Groovebox as its USB sound card's output),
// added into the audio callback's Audio In samples, so it goes wherever
// Audio In does.
void AudioRead(float* l, float* r, size_t n);

// Restart the Pod: the bootloader installs a new main.bin from the card.
void Restart();
} // namespace UsbDevice

// libDaisy's MidiHandler<Transport> shape, over the USB MIDI interface.
// Rx arrives in the USB interrupt and goes straight to the parser (as
// libDaisy's own USB transport does); Tx is called from the 1 kHz
// control tick and only queues, sent 64 bytes a packet from the USB
// interrupt.
class UsbMidiTransport
{
  public:
    typedef void (*MidiRxParseCallback)(uint8_t* data, size_t size, void* context);

    struct Config
    {
    };

    void Init(Config) {}
    void StartRx(MidiRxParseCallback callback, void* context);
    bool RxActive();
    void FlushRx() {}
    void Tx(uint8_t* buffer, size_t size);
};
