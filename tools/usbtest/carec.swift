// carec: record a CoreAudio input (the Groovebox's USB audio) from a Mac,
// straight from the device's IOProc -- no conversion, frames counted
// against the host clock, CoreAudio's sample times checked for jumps.
// (ffmpeg's avfoundation capture under-read the Groovebox at ~42 kHz.)
//
//   carec <device> <seconds> <out.raw>      float32, interleaved, as delivered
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
func channels(_ id: AudioObjectID, _ scope: AudioObjectPropertyScope) -> Int {
    var addr = AudioObjectPropertyAddress(mSelector: kAudioDevicePropertyStreamConfiguration, mScope: scope, mElement: kAudioObjectPropertyElementMain)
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
for id in ids where name(id).lowercased().contains(CommandLine.arguments[1].lowercased()) && channels(id, kAudioObjectPropertyScopeInput) > 0 {
    dev = id; print("device:", name(id))
}
if dev == 0 { print("no input device"); exit(1) }

let secs = Double(CommandLine.arguments[2])!
let path = CommandLine.arguments[3]
FileManager.default.createFile(atPath: path, contents: nil)
let out = FileHandle(forWritingAtPath: path)!
var frames = 0, firstFrames = 0
var firstTime: UInt64 = 0, lastTime: UInt64 = 0
var chunks: [Data] = []
var stimes: [(Double, Int)] = []
let lock = NSLock()
var procID: AudioDeviceIOProcID?
AudioDeviceCreateIOProcIDWithBlock(&procID, dev, nil) { now, input, inTime, output, outTime in
    let abl = UnsafeMutableAudioBufferListPointer(UnsafeMutablePointer(mutating: input))
    guard let b = abl.first, let d = b.mData else { return }
    let n = Int(b.mDataByteSize) / 4 / Int(b.mNumberChannels)
    lock.lock()
    if firstTime == 0 { firstTime = inTime.pointee.mHostTime; firstFrames = frames }
    lastTime = inTime.pointee.mHostTime
    stimes.append((inTime.pointee.mSampleTime, n))
    frames += n
    chunks.append(Data(bytes: d, count: Int(b.mDataByteSize)))
    lock.unlock()
}
AudioDeviceStart(dev, procID)
Thread.sleep(forTimeInterval: secs)
AudioDeviceStop(dev, procID)
var tb = mach_timebase_info_data_t(); mach_timebase_info(&tb)
let span = Double(lastTime - firstTime) * Double(tb.numer) / Double(tb.denom) / 1e9
print(String(format: "frames %d over %.3f s (host time) -> %.1f frames/s", frames - firstFrames, span, Double(frames - firstFrames) / span))
for c in chunks { out.write(c) }
out.closeFile()
var jumps = 0
for i in 1..<stimes.count where abs(stimes[i].0 - (stimes[i - 1].0 + Double(stimes[i - 1].1))) > 0.5 { jumps += 1 }
print("callbacks", stimes.count, "sample-time jumps", jumps)
