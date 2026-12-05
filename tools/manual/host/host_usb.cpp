// Host stand-in for usb_device.cpp: a computer always connected, and a
// start that's never the USB drive's -- so Global:USB's B2 asks, and its
// Restart does nothing.
#include "usb_device.h"

namespace UsbDevice
{
void Init() {}
bool Connected() { return true; }
void RestartIntoDisk() {}
bool DiskBoot() { return false; }
void StartDisk() {}
bool DiskReleased() { return false; }
void Restart() {}
} // namespace UsbDevice
