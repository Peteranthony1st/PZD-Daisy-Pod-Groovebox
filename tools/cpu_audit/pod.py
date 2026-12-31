# Shared by the CPU audit scripts: talking to the Groovebox's editor protocol
# through tools/usbtest/midisend, and fetching files off its card.
import os, subprocess, time

HERE   = os.path.dirname(os.path.abspath(__file__))
REPO   = os.path.abspath(os.path.join(HERE, "..", ".."))
TOOLS  = os.path.join(REPO, "tools", "usbtest")
VOLUME = "/Volumes/PZD"

DEMOS = ["Demo Song", "Dexed", "Ensemble and Organ", "Grains", "Samplers", "Sidechain", "Supersaw"]


def ms(args):
    """Sends editor messages (hex bodies, wNNN pauses) after a hello; returns the replies."""
    return subprocess.run([os.path.join(TOOLS, "midisend"), "sx", "pzd", "01", "w100"] + list(args),
                          capture_output=True, text=True).stdout


def replies(out, cmd):
    return [bytes.fromhex(l.strip()[2:]) for l in out.splitlines() if l.strip()[2:].startswith(cmd)]


def nums(body):
    """The 21-bit numbers after the command byte."""
    return [body[i] | body[i + 1] << 7 | body[i + 2] << 14 for i in range(1, len(body) - 2, 3)]


def find_setting(path, about):
    """A setting's number by its engine, page and name: they move as settings are added."""
    want = ("\0".join(path.split("|")) + "\0").encode()
    span = [i for i in range(max(0, about - 80), about + 160)]
    for k in range(0, len(span), 20):
        out = ms(sum([["03%02X%02X" % (i % 128, i // 128), "w10"] for i in span[k:k + 20]], []) + ["w200"])
        for r in replies(out, "04"):
            if want in r:
                return r[1] | r[2] << 7
    raise SystemExit("no setting " + path)


def __getattr__(name):  # looked up on first import, from the Groovebox itself
    at = {"LOOPER_SETTING": ("Global|Engines|Looper", 490),  # songs only play with it on
          "MASTER_SETTING": ("Mixer|MAS|Level", 571)}       # 0-1000000
    if name not in at:
        raise AttributeError(name)
    globals()[name] = find_setting(*at[name])
    return globals()[name]


def v21(v):
    return "%02X%02X%02X" % (v & 127, (v >> 7) & 127, (v >> 14) & 127)


def set_setting(i, v):
    return "07%02X%02X%s" % (i % 128, i // 128, v21(v))


def cpu():
    r = replies(ms(["6203", "w300"]), "63")
    v = nums(r[0]) if r else []
    if len(v) < 2: # none, or cut short
        return None, None
    return v[0] / 100, v[1] / 100


def fetch(pattern_prefix, dest):
    """Restarts the Groovebox as a USB drive, copies every file starting with pattern_prefix to dest, ejects."""
    os.makedirs(dest, exist_ok=True)
    ms(["6000", "38", "w1000"])
    for _ in range(40):
        time.sleep(1)
        if os.path.isdir(os.path.join(VOLUME, "SAMPLES")):
            break
    else:
        raise SystemExit("the card did not appear as a drive")
    got = []
    for f in sorted(os.listdir(VOLUME)):
        if f.startswith(pattern_prefix):
            subprocess.run(["cp", os.path.join(VOLUME, f), dest], check=True)
            got.append(f)
    for _ in range(6):
        subprocess.run(["diskutil", "eject", VOLUME], capture_output=True)
        if not os.path.isdir(VOLUME):
            break
        time.sleep(2)
    return got
