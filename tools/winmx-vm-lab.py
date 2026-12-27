#!/usr/bin/env python3
"""A closed network of virtual machines for the original WinMX 3.53 and IronMX.

Everything runs in namespaces of its own: no network card of this computer, no default
route, no access to the home directory apart from the laboratory folder. It ends with this program.

  winmx-vm-lab.py LAB check                 try the network with a small stand-in machine, no Windows
  winmx-vm-lab.py LAB new VM [GIGABYTES]    make an empty disk (VM is vm1 or vm2)
  winmx-vm-lab.py LAB put VM FILE...        copy files to the exchange disk (machine is off)
  winmx-vm-lab.py LAB get VM FOLDER         copy everything from the exchange disk (machine is off)
  winmx-vm-lab.py LAB save|restore VM NAME  keep the disks, or go back to them (machine is off)
  winmx-vm-lab.py LAB run VM... [cd=ISO]    start the network, two IronMX primaries and the machines
While it runs, from another terminal:
  winmx-vm-lab.py LAB shot VM FILE.png      picture of the screen
  winmx-vm-lab.py LAB click VM X Y [right|double]
  winmx-vm-lab.py LAB key VM ctrl-alt-delete | type VM TEXT
  winmx-vm-lab.py LAB say a|b COMMAND       a line for the console of an IronMX primary
  winmx-vm-lab.py LAB off VM                like the power button
The screen is also at LAB/VM/vnc:  vncviewer LAB/VM/vnc

IRONMX and WPNP name the programs, if they are not ironmx-headless and wpnp.
"""
import json, os, pathlib, shutil, signal, socket, struct, subprocess, sys, time

NAMES = [f"c35{n}.z1301.winmx.com" for n in range(21, 30)]
MACHINES = {"vm1": (51, "52:54:00:12:00:51"), "vm2": (52, "52:54:00:12:00:52")}
IRON = {"a": (21, "IronAlpha"), "b": (22, "IronBeta")}
HERE = pathlib.Path(__file__).resolve()
PART = 1 << 20  # Where the exchange partition begins.


def stop(text):
    sys.exit(f"winmx-vm-lab: {text}")


def run(*command, **more):
    return subprocess.run([str(part) for part in command], check=True, **more)


def folder(vm):
    if vm not in MACHINES:
        stop("the machine is vm1 or vm2")
    return LAB / vm


# ---- Disks

def is_off(vm):
    try:
        qmp(vm)
    except OSError:
        return folder(vm)
    stop(f"{vm} is running")


def new(vm, size="8"):
    place = is_off(vm)
    place.mkdir(exist_ok=True)
    if (place / "disk.img").exists():
        stop(f"{place}/disk.img exists. Remove it yourself, if you no longer need it")
    with open(place / "disk.img", "wb") as disk:
        disk.truncate(int(size) << 30)
    with open(place / "exchange.img", "wb") as disk:
        disk.truncate(256 << 20)
    run("sfdisk", "-q", place / "exchange.img", input=b"start=2048, type=6\n")
    run("mformat", "-i", f"{place}/exchange.img@@{PART}", "-v", "EXCHANGE", "-T", (255 << 20) // 512, "-h", 16, "-s", 63, "-H", 2048, "::")


def put(vm, *files):
    run("mcopy", "-o", "-i", f"{is_off(vm)}/exchange.img@@{PART}", *files, "::")


def get(vm, target):
    pathlib.Path(target).mkdir(parents=True, exist_ok=True)
    run("mcopy", "-s", "-n", "-i", f"{is_off(vm)}/exchange.img@@{PART}", "::", target)


def save(vm, name):
    place = is_off(vm)
    (place / f"saved-{name}").mkdir()
    for disk in ("disk.img", "exchange.img"):
        run("cp", "--reflink=auto", "--sparse=always", place / disk, place / f"saved-{name}" / disk)


def restore(vm, name):
    place = is_off(vm)
    for disk in ("disk.img", "exchange.img"):
        run("cp", "--reflink=auto", "--sparse=always", place / f"saved-{name}" / disk, place / disk)


# ---- Screen, mouse and keyboard

def qmp(vm, *commands):
    line = socket.socket(socket.AF_UNIX)
    line.settimeout(20)
    line.connect(str(folder(vm) / "qmp"))
    stream = line.makefile("rw")
    stream.readline()
    for name, arguments in (("qmp_capabilities", {}), *commands):
        stream.write(json.dumps({"execute": name, "arguments": arguments}) + "\n")
        stream.flush()
        while "return" not in (answer := json.loads(stream.readline())):
            if "error" in answer:
                stop(answer["error"]["desc"])


def shot(vm, target=None):
    qmp(vm, ("screendump", {"filename": "/vm/screen.png", "format": "png"}))
    if target:
        shutil.copyfile(folder(vm) / "screen.png", target)


def click(vm, x, y, kind="left"):
    header = folder(vm) / "screen.png"
    shot(vm)
    width, height = struct.unpack(">II", header.read_bytes()[16:24])
    move = [{"type": "abs", "data": {"axis": axis, "value": int(value) * 32767 // (size - 1)}}
            for axis, value, size in (("x", x, width), ("y", y, height))]
    qmp(vm, ("input-send-event", {"events": move}))
    for _ in range(2 if kind == "double" else 1):
        for down in (True, False):
            time.sleep(0.06)
            button = {"type": "btn", "data": {"button": "right" if kind == "right" else "left", "down": down}}
            qmp(vm, ("input-send-event", {"events": [button]}))


def key(vm, names):
    keys = {"enter": "ret", "escape": "esc", "space": "spc", "win": "meta_l"}
    qmp(vm, ("send-key", {"keys": [{"type": "qcode", "data": keys.get(name, name)} for name in names.split("-")]}))
    time.sleep(0.12)


def type_(vm, text):
    plain = dict(zip(" .-/\\;'=,[]`\n\t", "spc dot minus slash backslash semicolon apostrophe equal comma bracket_left bracket_right grave_accent ret tab".split()))
    shifted = dict(zip('!@#$%^&*()_+:"<>?|~', "1 2 3 4 5 6 7 8 9 0 minus equal semicolon apostrophe comma dot slash backslash grave_accent".split()))
    for letter in text:
        if letter in shifted or letter.isupper():
            key(vm, "shift-" + shifted.get(letter, letter.lower()))
        else:
            key(vm, plain.get(letter, letter))


def off(vm):
    qmp(vm, ("system_powerdown", {}))


def say(which, *words):
    with open(LAB / f"iron-{which}" / "in", "w") as console:
        console.write(" ".join(words) + "\n")


# ---- The closed network

def outside(arguments):
    """Start this program once more, in namespaces that end with it."""
    os.execvp("unshare", ["unshare", "-Urnmpf", "--mount-proc", "--kill-child", sys.executable, "-I", str(HERE), str(LAB), "inside", *arguments])


def box(*more):
    return ["bwrap", "--die-with-parent", "--new-session", "--unshare-ipc", "--unshare-uts", "--unshare-pid", "--clearenv",
            "--ro-bind", "/usr", "/usr", "--symlink", "usr/bin", "/bin", "--symlink", "usr/lib", "/lib", "--symlink", "usr/lib", "/lib64",
            "--dev", "/dev", "--proc", "/proc", "--tmpfs", "/tmp", *map(str, more)]


def host(number):
    ns = f"h{number}"
    run("ip", "netns", "add", ns)
    run("ip", "link", "add", f"v{number}", "type", "veth", "peer", "name", "eth0", "netns", ns)
    run("ip", "link", "set", f"v{number}", "master", "br0", "up")
    run("ip", "-n", ns, "addr", "add", f"198.18.0.{number}/24", "dev", "eth0")
    for card in ("eth0", "lo"):
        run("ip", "-n", ns, "link", "set", card, "up")
    return ["ip", "netns", "exec", ns]


def program(variable, name):
    found = shutil.which(os.environ.get(variable, name))
    return pathlib.Path(found).resolve() if found else stop(f"{name} not found. Set {variable} to its path")


def start(command, log, **more):
    with open(log, "ab") as out:
        return subprocess.Popen([str(part) for part in command], stdout=out, stderr=out, **{"stdin": subprocess.DEVNULL, **more})


def network():
    iron, wpnp = program("IRONMX", "ironmx-headless"), program("WPNP", "wpnp")
    run("mount", "-t", "tmpfs", "none", "/run")
    run("ip", "link", "add", "br0", "type", "bridge")
    run("ip", "link", "set", "br0", "up")
    run("ip", "link", "set", "lo", "up")
    logs = LAB / "logs" / time.strftime("%Y%m%d-%H%M%S")
    logs.mkdir(parents=True)
    (logs / "net.txt").write_text("network 198.18.0.0/24\ncache 198.18.0.2\n")
    (logs / "nodes.txt").write_text("".join(f"198.18.0.{number}\n" for number, _ in IRON.values()))
    cache = host(2)
    start([sys.executable, "-I", HERE, LAB, "capture", logs / "network.pcap"], logs / "capture.log")
    names = ["dnsmasq", "--no-daemon", "--log-queries", "--conf-file=/dev/null", "--no-resolv", "--no-hosts", "--no-ping",
             "--leasefile-ro", "--pid-file=", "--bind-interfaces", "--interface=eth0",
             "--dhcp-range=198.18.0.51,static,1h", "--dhcp-option=3", "--dhcp-option=6,198.18.0.2"]
    names += [f"--dhcp-host={card},198.18.0.{number}" for number, card in MACHINES.values()] + [f"--host-record={name},198.18.0.2" for name in NAMES]
    start([*cache, *names], logs / "names.log")
    start([*cache, *box("--ro-bind", wpnp, "/app", "--ro-bind", logs / "nodes.txt", "/nodes.txt"), "/app", "cache-serve", "--bind", "198.18.0.2", "--nodes", "/nodes.txt"], logs / "cache.log")
    for which, (number, name) in IRON.items():
        place = LAB / f"iron-{which}"
        (place / "files").mkdir(parents=True, exist_ok=True)
        (place / "in").unlink(missing_ok=True)
        os.mkfifo(place / "in", 0o600)
        console = os.open(place / "in", os.O_RDWR)  # Both ways, so it never reads an end.
        start([*host(number), *box("--ro-bind", iron, "/app", "--ro-bind", logs / "net.txt", "/net.txt", "--bind", place, "/iron", "--chdir", "/iron"),
               "/app", "wpn-primary", "--test-network", "/net.txt", name, f"bind=198.18.0.{number}"], logs / f"iron-{which}.log", stdin=console)
    return logs


def machine(vm, logs, devices, processor, extra=()):
    number, card = MACHINES[vm]
    tap = f"tap{number}"
    run("ip", "tuntap", "add", "dev", tap, "mode", "tap", "user", "0")
    run("ip", "link", "set", tap, "master", "br0", "up")
    place = folder(vm)
    for old in ("qmp", "vnc"):
        (place / old).unlink(missing_ok=True)
    quick = os.access("/dev/kvm", os.R_OK | os.W_OK)
    command = [*box("--dev-bind", "/dev/net/tun", "/dev/net/tun", "--dev-bind-try", "/dev/kvm", "/dev/kvm", "--ro-bind-try", "/etc/alternatives", "/etc/alternatives",
                    "--bind", place, "/vm", "--chdir", "/vm", *extra),
               "qemu-system-x86_64", "-nodefaults", "-no-user-config", "-name", vm, "-machine", "pc", "-accel", "kvm" if quick else "tcg", "-cpu", processor,
               "-sandbox", "on,obsolete=deny,elevateprivileges=deny,spawn=deny,resourcecontrol=deny",
               "-netdev", f"tap,id=net,ifname={tap},script=no,downscript=no", "-device", f"rtl8139,netdev=net,mac={card},romfile=",
               "-display", "none", "-qmp", "unix:/vm/qmp,server=on,wait=off", *devices]
    return start(command, logs / f"{vm}.log")


def closed():
    """Nothing here may lead out. Checked from the kernel's own tables, each time."""
    cards = [line.split(":")[1].split("@")[0].strip() for line in subprocess.check_output(["ip", "-o", "link"], text=True).splitlines()]
    strange = [card for card in cards if card != "lo" and card != "br0" and not card.startswith(("tap5", "v2"))]
    spaces = [[]] + [["-n", f"h{number}"] for number in (2, 21, 22)]
    routes = [subprocess.check_output(["ip", *space, version, "route", "show", "default"], text=True) for space in spaces for version in ("-4", "-6")]
    if strange or any(routes):
        stop(f"the network is not closed: {strange} {routes}")
    print("The network is closed: no card of this computer, no default route.", flush=True)


def inside(*arguments):
    if os.getpid() != 1:
        stop("only in namespaces of its own")
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    iso = [a[3:] for a in arguments if a.startswith("cd=")]
    wanted = [a for a in arguments if not a.startswith("cd=")]
    logs = network()
    print(f"Logs: {logs}", flush=True)
    if wanted == ["check"]:
        return stand_in(logs)
    running = {}
    for vm in wanted:
        devices = ["-m", "512", "-vga", "cirrus", "-rtc", "base=localtime", "-usb", "-device", "usb-tablet", "-vnc", "unix:/vm/vnc",
                   "-drive", "file=/vm/disk.img,format=raw,if=ide,index=0", "-drive", "file=/vm/exchange.img,format=raw,if=ide,index=1", "-boot", "order=cd"]
        extra = []
        if iso:
            extra = ["--ro-bind", pathlib.Path(iso[0]).resolve(), "/cd.iso"]
            devices += ["-drive", "file=/cd.iso,format=raw,if=ide,index=2,media=cdrom,readonly=on"]
        running[vm] = machine(vm, logs, devices, "qemu32" if not os.path.exists("/dev/kvm") else "host", extra)
    closed()
    print(f"Running: {', '.join(running)}. Stop with Ctrl+C, after Windows is shut down.", flush=True)
    while any(process.poll() is None for process in running.values()):
        time.sleep(1)
    print("All machines are off.")


# ---- Stand-in

def stand_in(logs):
    version = os.uname().release
    root = LAB / "vm1" / "root"
    shutil.rmtree(root, ignore_errors=True)
    (root / "dev").mkdir(parents=True)
    run("cc", "-O1", "-static", "-Wall", "-Wextra", "-o", root / "init", HERE.with_suffix(".c"))
    for name in ("mii", "ethernet/realtek/8139cp"):
        run("zstd", "-qdf", f"/usr/lib/modules/{version}/kernel/drivers/net/{name}.ko.zst", "-o", root / (name.split("/")[-1] + ".ko"))
    files = "\n".join(str(path.relative_to(root)) for path in sorted(root.rglob("*")))
    with open(LAB / "vm1" / "root.cpio", "wb") as archive:
        subprocess.run(["cpio", "-o", "-H", "newc", "--quiet"], cwd=root, input=files.encode(), stdout=archive, check=True)
    time.sleep(2)
    process = machine("vm1", logs, ["-m", "512", "-serial", "file:/vm/serial.log", "-no-reboot", "-kernel", "/kernel", "-initrd", "/vm/root.cpio",
                                    "-append", "console=ttyS0 quiet panic=-1"], "max", ["--ro-bind", f"/usr/lib/modules/{version}/vmlinuz", "/kernel"])
    closed()
    try:
        process.wait(150)
    except subprocess.TimeoutExpired:
        process.kill()
    text = (LAB / "vm1" / "serial.log").read_text(errors="replace")
    print(text)
    sys.exit(0 if "done" in text and "FAIL" not in text else 1)


def capture(target):
    wire = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3))
    wire.bind(("br0", 0))
    # Every packet, also between other machines.
    wire.setsockopt(263, 1, struct.pack("iHH8s", socket.if_nametoindex("br0"), 1, 0, b""))
    with open(target, "wb") as out:
        out.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1))
        while True:
            packet = wire.recv(65535)
            now = time.time()
            out.write(struct.pack("<IIII", int(now), int(now % 1 * 1e6), len(packet), len(packet)) + packet)
            out.flush()


if len(sys.argv) < 3:
    stop(__doc__)
LAB = pathlib.Path(sys.argv[1]).resolve()
if LAB in (pathlib.Path.home(), pathlib.Path("/"), pathlib.Path.cwd()):
    stop("choose a folder of its own")
if not LAB.exists():
    LAB.mkdir(mode=0o700)
if LAB.stat().st_mode & 0o77:
    stop("the folder has to be private (chmod 700)")
action, rest = sys.argv[2], sys.argv[3:]
if action in ("run", "check"):
    if action == "run":
        for one in [a for a in rest if not a.startswith("cd=")] or stop("which machine?"):
            if not (folder(one) / "disk.img").exists():
                stop(f"{one} has no disk yet")
    else:
        folder("vm1").mkdir(exist_ok=True)
    outside(rest if action == "run" else ["check"])
calls = {"inside": inside, "capture": capture, "new": new, "put": put, "get": get, "save": save, "restore": restore,
         "shot": shot, "click": click, "key": key, "type": type_, "off": off, "say": say}
if action not in calls:
    stop(__doc__)
calls[action](*rest)
