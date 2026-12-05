// caplay: play a sine to a CoreAudio output (the Groovebox's USB audio)
// from a Mac, from the device's IOProc, frames counted against the host
// clock.
//
//   caplay <device> <seconds> <freq Hz> [level 0..1, default 0.25]
//
// <device> is any part of the device's name ("pzd"). Build: see README.md.
import CoreAudio
import Foundation

func name(_ id: AudioObjectID) -> String {
    var addr = AudioObjectPropertyAddress(mSelector: kAudioObjectPropertyName, mScope: kAudioObjectPropertyScopeGlobal, mElement: kAudioObjectPropertyElementMain)
    var v: CFString = "" as CFString
    var size = UInt32(MemoryLayout<CFString>.size)
    AudioObjectGetPropertyData(id, &addr, 0, nil, &size, &v)
    return v as String
}
func outChannels(_ id: AudioObjectID) -> Int {
    var addr = AudioObjectPropertyAddress(mSelector: kAudioDevicePropertyStreamConfiguration, mScope: kAudioObjectPropertyScopeOutput, mElement: kAudioObjectPropertyElementMain)
    var size: UInt32 = 0
    if AudioObjectGetPropertyDataSize(id, &addr, 0, nil, &size) != 0 { return 0 }
    let p = UnsafeMutableRawPointer.allocate(byteCount: Int(size), alignment: 16)
    defer { p.deallocate() }
    AudioObjectGetPropertyData(id, &addr, 0, nil, &size, p)
    let abl = UnsafeMutableAudioBufferListPointer(p.assumingMemoryBound(to: AudioBufferList.self))
    return abl.reduce(0) { $0 + Int($1.mNumberChannels) }
}

var addr = AudioObjectPropertyAddress(mSelector: kAudioHardwarePropertyDevices, mScope: kAudioObjectPropertyScopeGlobal, mElement: kAudioObjectPropertyElementMain)
var size: UInt32 = 0
AudioObjectGetPropertyDataSize(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &size)
var ids = [AudioObjectID](repeating: 0, count: Int(size) / 4)
AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &size, &ids)
var dev: AudioObjectID = 0
for id in ids where name(id).lowercased().contains(CommandLine.arguments[1].lowercased()) && outChannels(id) > 0 {
    dev = id; print("device:", name(id), "out channels:", outChannels(id))
}
if dev == 0 { print("no output device"); exit(1) }

let secs = Double(CommandLine.arguments[2])!
let inc = 2 * Double.pi * Double(CommandLine.arguments[3])! / 48000
let level = CommandLine.arguments.count > 4 ? Float(CommandLine.arguments[4])! : 0.25
var phase = 0.0
var frames = 0
var t0: UInt64 = 0, t1: UInt64 = 0
var procID: AudioDeviceIOProcID?
AudioDeviceCreateIOProcIDWithBlock(&procID, dev, nil) { now, input, inTime, output, outTime in
    let abl = UnsafeMutableAudioBufferListPointer(output)
    guard let b = abl.first, let d = b.mData?.assumingMemoryBound(to: Float.self) else { return }
    let ch = Int(b.mNumberChannels)
    let n = Int(b.mDataByteSize) / 4 / ch
    for i in 0..<n {
        let v = Float(sin(phase)) * level
        phase += inc
        if phase > 2 * Double.pi { phase -= 2 * Double.pi }
        for c in 0..<ch { d[i * ch + c] = v }
    }
    if t0 == 0 { t0 = outTime.pointee.mHostTime }
    t1 = outTime.pointee.mHostTime
    frames += n
}
AudioDeviceStart(dev, procID)
Thread.sleep(forTimeInterval: secs)
AudioDeviceStop(dev, procID)
var tb = mach_timebase_info_data_t(); mach_timebase_info(&tb)
let span = Double(t1 - t0) * Double(tb.numer) / Double(tb.denom) / 1e9
print(String(format: "played %d frames over %.3f s -> %.1f frames/s", frames, span, Double(frames) / span))
