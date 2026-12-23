// midisend: talk MIDI to the Groovebox (or any CoreMIDI port) from a Mac.
//
//   midisend list
//   midisend note <port> <ch 1-16> <note> <vel> <ms>
//   midisend scale <port> <ch 1-16>            C major up, 250 ms each
//   midisend clock <port> <bpm> <seconds>      Start, 24 ppq clock, Stop
//   midisend listen <port> <seconds>           print what arrives; clock BPM per run
//   midisend ed <port>                         the editor protocol (src/editor.h):
//                                              print the settings table, set one back
//   midisend sx <port> <msg>...                send editor SysEx bodies in hex ("38"),
//                                              raw MIDI ("r:903C64"), pauses ("w500");
//                                              prints the editor replies
//
// <port> is any part of the port's name ("pzd"). Build: see README.md.
import CoreMIDI
import Foundation

func name(_ obj: MIDIObjectRef) -> String {
    var s: Unmanaged<CFString>?
    MIDIObjectGetStringProperty(obj, kMIDIPropertyDisplayName, &s)
    return (s?.takeRetainedValue() as String?) ?? "?"
}

let args = CommandLine.arguments
var client = MIDIClientRef()
MIDIClientCreateWithBlock("midisend" as CFString, &client, nil)
var port = MIDIPortRef()
MIDIOutputPortCreate(client, "out" as CFString, &port)

if args.count < 2 || args[1] == "list" {
    print("destinations:")
    for i in 0..<MIDIGetNumberOfDestinations() { print("  " + name(MIDIGetDestination(i))) }
    print("sources:")
    for i in 0..<MIDIGetNumberOfSources() { print("  " + name(MIDIGetSource(i))) }
    exit(0)
}

if args[1] == "listen" {
    var src: MIDIEndpointRef = 0
    for i in 0..<MIDIGetNumberOfSources() {
        let e = MIDIGetSource(i)
        if name(e).lowercased().contains(args[2].lowercased()) { src = e }
    }
    if src == 0 { print("no source"); exit(1) }
    var inPort = MIDIPortRef()
    var clocks: [Double] = []
    let t0 = Date()
    MIDIInputPortCreateWithBlock(client, "in" as CFString, &inPort) { list, _ in
        var p = list.pointee.packet
        for _ in 0..<list.pointee.numPackets {
            let bytes = withUnsafeBytes(of: p.data) { Array($0.prefix(Int(p.length))) }
            let t = Date().timeIntervalSince(t0)
            var i = 0
            while i < bytes.count {
                let b = bytes[i]
                if b == 0xF8 { clocks.append(t); i += 1; continue }
                if b >= 0xF8 {
                    let n = b == 0xFA ? "START" : b == 0xFC ? "STOP" : b == 0xFB ? "CONTINUE" : String(format: "%02X", b)
                    print(String(format: "%7.3f  ", t) + n); i += 1; continue
                }
                let n = (b & 0xF0) == 0xC0 || (b & 0xF0) == 0xD0 ? 2 : 3
                print(String(format: "%7.3f  ", t) + bytes[i..<min(i + n, bytes.count)].map { String(format: "%02X", $0) }.joined(separator: " "))
                i += n
            }
            p = MIDIPacketNext(&p).pointee
        }
        fflush(stdout)
    }
    MIDIPortConnectSource(inPort, src, nil)
    Thread.sleep(forTimeInterval: Double(args[3])!)
    // Each playing stretch on its own (a gap over 0.5 s splits them).
    var runs: [[Double]] = []
    for c in clocks {
        if let l = runs.last?.last, c - l < 0.5 { runs[runs.count - 1].append(c) } else { runs.append([c]) }
    }
    for r in runs where r.count > 25 {
        let per = (r.last! - r.first!) / Double(r.count - 1)
        var worst = 0.0
        for (k, c) in r.enumerated() { worst = max(worst, abs(c - (r.first! + Double(k) * per))) }
        print(String(format: "run %.3f-%.3f  clocks %d  bpm %.2f  worst deviation %.1f ms", r.first!, r.last!, r.count, 60.0 / (per * 24.0), worst * 1000))
    }
    print("clocks \(clocks.count)")
    exit(0)
}

if args[1] == "ed" {
    // Replies, as SysEx bodies after F0 7D 50 5A.
    var replies: [[UInt8]] = []
    var cur: [UInt8] = []
    let lock = NSLock()
    var src: MIDIEndpointRef = 0
    for i in 0..<MIDIGetNumberOfSources() where name(MIDIGetSource(i)).lowercased().contains(args[2].lowercased()) { src = MIDIGetSource(i) }
    var inPort = MIDIPortRef()
    MIDIInputPortCreateWithBlock(client, "in" as CFString, &inPort) { list, _ in
        var p = list.pointee.packet
        for _ in 0..<list.pointee.numPackets {
            let bytes = withUnsafeBytes(of: p.data) { Array($0.prefix(Int(p.length))) }
            lock.lock()
            for b in bytes {
                if b == 0xF0 { cur = [] } else if b == 0xF7 { if cur.count > 3 && cur[0] == 0x7D { replies.append(Array(cur[3...])) }; cur = [] } else if b < 0x80 { cur.append(b) }
            }
            lock.unlock()
            p = MIDIPacketNext(&p).pointee
        }
    }
    MIDIPortConnectSource(inPort, src, nil)
    var dst: MIDIEndpointRef = 0
    for i in 0..<MIDIGetNumberOfDestinations() where name(MIDIGetDestination(i)).lowercased().contains(args[2].lowercased()) { dst = MIDIGetDestination(i) }
    func sx(_ body: [UInt8]) {
        let bytes: [UInt8] = [0xF0, 0x7D, 0x50, 0x5A] + body + [0xF7]
        var list = MIDIPacketList()
        let pk = MIDIPacketListInit(&list)
        _ = MIDIPacketListAdd(&list, MemoryLayout<MIDIPacketList>.size, pk, 0, bytes.count, bytes)
        MIDISend(port, dst, &list)
    }
    func reply(_ cmd: UInt8) -> [UInt8]? {
        for _ in 0..<200 {
            lock.lock()
            if let k = replies.firstIndex(where: { $0.first == cmd }) { let r = replies.remove(at: k); lock.unlock(); return r }
            lock.unlock()
            usleep(5000)
        }
        return nil
    }
    func strings(_ b: ArraySlice<UInt8>) -> [String] {
        b.split(separator: 0, omittingEmptySubsequences: false).map { String(bytes: $0, encoding: .ascii) ?? "" }
    }
    sx([0x01])
    guard let info = reply(0x02) else { print("no hello back"); exit(1) }
    let count = Int(info[2]) | Int(info[3]) << 7
    print("protocol \(info[1]), \(count) settings")
    let kinds = ["level", "number", "choice", "switch"]
    var cutoff = -1
    for i in 0..<count {
        sx([0x03, UInt8(i & 0x7F), UInt8(i >> 7)])
        guard let d = reply(0x04) else { print("no description for \(i)"); exit(1) }
        let kind = Int(d[3]), steps = Int(d[4]) | Int(d[5]) << 7
        let t = strings(d[6...])
        sx([0x05, UInt8(i & 0x7F), UInt8(i >> 7)])
        guard let v = reply(0x06) else { print("no value for \(i)"); exit(1) }
        let val = Int(v[3]) | Int(v[4]) << 7 | Int(v[5]) << 14
        let shown = strings(v[6...]).first ?? ""
        if t.count > 1 && t[0] == "Filter" && t[1] == "Cutoff" { cutoff = i }
        print(String(format: "%2d  %-10@ %-12@ %-6@ steps %-3d value %-8d %@  %@", i, t[0], t.count > 1 ? t[1] : "", kinds[min(kind, 3)], steps, val, shown, t.count > 2 ? t[2] : ""))
    }
    if cutoff >= 0 {
        let target = 250000
        sx([0x07, UInt8(cutoff & 0x7F), UInt8(cutoff >> 7), UInt8(target & 0x7F), UInt8((target >> 7) & 0x7F), UInt8(target >> 14)])
        if let v = reply(0x06) {
            print("set Cutoff to 25%: Pod now says \(strings(v[6...]).first ?? "")")
        }
    }
    print("now turn a knob on the Pod's Supersaw pages for 10 s...")
    Thread.sleep(forTimeInterval: 10)
    lock.lock(); let late = replies; lock.unlock()
    for v in late where v.first == 0x06 {
        let i = Int(v[1]) | Int(v[2]) << 7
        print("  changed on the Pod: setting \(i) -> \(strings(v[6...]).first ?? "")")
    }
    exit(0)
}

func dest(_ sub: String) -> MIDIEndpointRef {
    for i in 0..<MIDIGetNumberOfDestinations() {
        let d = MIDIGetDestination(i)
        if name(d).lowercased().contains(sub.lowercased()) { return d }
    }
    print("no destination matching \(sub)"); exit(1)
}

func send(_ d: MIDIEndpointRef, _ bytes: [UInt8]) {
    var list = MIDIPacketList()
    let p = MIDIPacketListInit(&list)
    _ = MIDIPacketListAdd(&list, MemoryLayout<MIDIPacketList>.size, p, 0, bytes.count, bytes)
    MIDISend(port, d, &list)
}

let d = dest(args[2])
switch args[1] {
case "note":
    let ch = UInt8(Int(args[3])! - 1), n = UInt8(args[4])!, v = UInt8(args[5])!
    send(d, [0x90 | ch, n, v]); usleep(UInt32(args[6])! * 1000); send(d, [0x80 | ch, n, 0])
case "scale":
    let ch = UInt8(Int(args[3])! - 1)
    for n: UInt8 in [60, 62, 64, 65, 67, 69, 71, 72] {
        send(d, [0x90 | ch, n, 100]); usleep(230_000); send(d, [0x80 | ch, n, 0]); usleep(20_000)
    }
case "clock":
    let period = 60.0 / Double(args[3])! / 24.0, secs = Double(args[4])!
    send(d, [0xFA])
    let t0 = Date()
    var k = 0.0
    while Date().timeIntervalSince(t0) < secs {
        send(d, [0xF8]); k += 1
        let wait = t0.addingTimeInterval(k * period).timeIntervalSinceNow
        if wait > 0 { usleep(UInt32(wait * 1_000_000)) }
    }
    send(d, [0xFC])
case "sx":
    // Each argument one message: editor SysEx bodies in hex, wrapped in
    // F0 7D 50 5A .. F7 ("38", "2200013064"); "r:" and hex for raw MIDI
    // ("r:903C64"); "w" and milliseconds for a pause ("w500"). Prints the
    // editor replies that come back, until 300 ms after the last message.
    var src: MIDIEndpointRef = 0
    for i in 0..<MIDIGetNumberOfSources() where name(MIDIGetSource(i)).lowercased().contains(args[2].lowercased()) { src = MIDIGetSource(i) }
    var cur: [UInt8] = []
    var inPort = MIDIPortRef()
    MIDIInputPortCreateWithBlock(client, "in" as CFString, &inPort) { list, _ in
        var p = list.pointee.packet
        for _ in 0..<list.pointee.numPackets {
            let bytes = withUnsafeBytes(of: p.data) { Array($0.prefix(Int(p.length))) }
            for b in bytes {
                if b == 0xF0 { cur = [] } else if b == 0xF7 {
                    if cur.count > 3 && cur[0] == 0x7D { print("< " + cur[3...].map { String(format: "%02X", $0) }.joined()) }
                    cur = []
                } else if b < 0x80 { cur.append(b) }
            }
            p = MIDIPacketNext(&p).pointee
        }
        fflush(stdout)
    }
    if src != 0 { MIDIPortConnectSource(inPort, src, nil) }
    func hex(_ s: Substring) -> [UInt8] {
        let c = Array(s)
        guard c.count % 2 == 0 else { print("odd hex: \(s)"); exit(1) }
        return stride(from: 0, to: c.count, by: 2).map {
            guard let b = UInt8(String(c[$0...$0 + 1]), radix: 16) else { print("not hex: \(s)"); exit(1) }
            return b
        }
    }
    for a in args.dropFirst(3) {
        if a.hasPrefix("w"), let ms = UInt32(a.dropFirst()) { usleep(ms * 1000) }
        else if a.hasPrefix("r:") { send(d, hex(a.dropFirst(2))) }
        else { send(d, [0xF0, 0x7D, 0x50, 0x5A] + hex(Substring(a)) + [0xF7]) }
    }
    usleep(300_000)
default:
    print("unknown command")
}
