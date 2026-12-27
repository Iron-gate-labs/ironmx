#!/usr/bin/env python3
"""Runs the port mapper against a small router in a private network namespace.

Nothing here reaches a real network or router. Exit status 77 means that this
system does not allow such a namespace.
"""
import http.server, os, re, select, signal, socket, struct, subprocess, sys, threading, time

TAG = "00112233445566778899aabb"


class Router:
    """The rules of one router: {(protocol, outside): [client, inside, text, end]}"""

    def __init__(self, kind):
        self.kind, self.table, self.start = kind, {}, time.monotonic()
        self.lease = 8 if "short" in kind else 7200

    def live(self):
        now = time.monotonic()
        self.table = {k: v for k, v in self.table.items() if v[3] > now}
        return self.table

    def say(self):
        rows = [f"{p}:{o}>{v[0]}:{v[1]}" for (p, o), v in sorted(self.live().items())]
        print("RULES", *rows, flush=True)

    def pmp(self, data, host):
        epoch = int(time.monotonic() - self.start)
        if data[0] == 2 and "pcp" in self.kind:
            life, proto, inside, wish = struct.unpack("!I", data[4:8])[0], data[36], *struct.unpack("!HH", data[40:44])
            code, outside, life = self.grant("tcp" if proto == 6 else "udp", host, inside, wish, life, data[24:36])
            return struct.pack("!BBBBII12x", 2, 129, 0, code, life, epoch) + data[24:42] + struct.pack("!H", outside) + b"\0" * 10 + b"\xff\xff" + socket.inet_aton("45.1.2.3")
        if data[0] == 2:
            return struct.pack("!BBHI", 0, 128, 1, epoch)  # As RFC 6886 asks of older routers.
        if data[1] == 0:
            return struct.pack("!BBHI4s", 0, 128, 0, epoch, socket.inet_aton("45.1.2.3"))
        inside, wish, life = struct.unpack("!HHI", data[4:12])
        code, outside, life = self.grant("udp" if data[1] == 1 else "tcp", host, inside, wish, life, None)
        return struct.pack("!BBHIHHI", 0, 128 + data[1], code, epoch, inside, outside, life)

    def grant(self, proto, host, inside, wish, life, nonce):
        mine = [k for k, v in self.live().items() if k[0] == proto and v[0] == host and v[1] == inside and v[2] == nonce]
        if not life:
            for k in mine:
                del self.table[k]
            return 0, 0, 0
        outside = mine[0][1] if mine else wish
        while (proto, outside) in self.table and (proto, outside) not in mine:
            outside += 1
        life = min(life, self.lease)
        self.table[proto, outside] = [host, inside, nonce, time.monotonic() + life]
        return 0, outside, life

    def soap(self, action, x, host):
        key = (x.get("NewProtocol", "").lower(), int(x.get("NewExternalPort") or 0))
        if action == "GetExternalIPAddress":
            return {"NewExternalIPAddress": "45.1.2.3"}
        if action == "GetStatusInfo":
            return {"NewConnectionStatus": "Connected", "NewLastConnectionError": "ERROR_NONE", "NewUptime": "9"}
        if action == "GetSpecificPortMappingEntry":
            if key not in self.live():
                return 714
            v = self.table[key]
            return {"NewInternalPort": v[1], "NewInternalClient": v[0], "NewEnabled": 1, "NewPortMappingDescription": v[2], "NewLeaseDuration": 0}
        if action == "AddPortMapping":
            if x["NewLeaseDuration"] != "0":
                return 725
            if key in self.live() and self.table[key][0] != x["NewInternalClient"]:
                return 718
            self.table[key] = [x["NewInternalClient"], int(x["NewInternalPort"]), x["NewPortMappingDescription"], 1e18]
            return {}
        if action == "DeletePortMapping":
            return {} if self.table.pop(key, None) else 714
        return 401

    def run(self):
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        udp.bind(("0.0.0.0", 5351))
        inputs = [sys.stdin] if "silent" in self.kind else [sys.stdin, udp]
        if "upnp" in self.kind:
            ssdp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            ssdp.bind(("", 1900))
            ssdp.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton("239.255.255.250") + socket.inet_aton("192.168.1.1"))
            inputs = [sys.stdin, ssdp]
            router, service = self, "urn:schemas-upnp-org:service:WANIPConnection:1"
            device = lambda name, inner: f"<device><deviceType>urn:schemas-upnp-org:device:{name}:1</deviceType><UDN>uuid:{name}</UDN>{inner}</device>"
            page = '<?xml version="1.0"?><root xmlns="urn:schemas-upnp-org:device-1-0">' + device("InternetGatewayDevice", "<deviceList>" + device(
                "WANDevice", "<serviceList><service><serviceType>urn:schemas-upnp-org:service:WANCommonInterfaceConfig:1</serviceType><serviceId>c</serviceId>"
                "<controlURL>/c</controlURL><eventSubURL>/e</eventSubURL><SCPDURL>/s</SCPDURL></service></serviceList><deviceList>" + device("WANConnectionDevice", f"<serviceList><service><serviceType>{service}</serviceType><serviceId>x</serviceId>"
                "<controlURL>/ctl</controlURL><eventSubURL>/e</eventSubURL><SCPDURL>/s</SCPDURL></service></serviceList>") + "</deviceList>") + "</deviceList>") + "</root>"

            class Handler(http.server.BaseHTTPRequestHandler):
                def log_message(self, *_):
                    pass

                def reply(self, code, text):
                    self.send_response(code)
                    self.send_header("Content-Type", "text/xml")
                    self.send_header("Content-Length", str(len(text)))
                    self.end_headers()
                    self.wfile.write(text.encode())

                def do_GET(self):
                    self.reply(200, page)

                def do_POST(self):
                    body = self.rfile.read(int(self.headers["Content-Length"])).decode()
                    action = self.headers["SOAPAction"].strip('"').split("#")[1]
                    out = router.soap(action, dict(re.findall(r"<(New\w+)>([^<]*)</", body)), self.client_address[0])
                    wrap = '<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body>%s</s:Body></s:Envelope>'
                    if isinstance(out, int):
                        self.reply(500, wrap % f"<s:Fault><detail><UPnPError><errorCode>{out}</errorCode></UPnPError></detail></s:Fault>")
                    else:
                        self.reply(200, wrap % (f'<u:{action}Response xmlns:u="{service}">' + "".join(f"<{k}>{v}</{k}>" for k, v in out.items()) + f"</u:{action}Response>"))

            web = http.server.ThreadingHTTPServer(("192.168.1.1", 5000), Handler)
            threading.Thread(target=web.serve_forever, daemon=True).start()
        print("READY", flush=True)
        while True:
            for item in select.select(inputs, [], [])[0]:
                if item is sys.stdin:
                    words = sys.stdin.readline().split()
                    if not words:
                        return
                    if words[0] == "add":  # What another program did.
                        self.table[words[1], int(words[2])] = [words[3], int(words[4]), "Somebody", 1e18]
                    if words[0] == "reboot":
                        self.table, self.start = {}, time.monotonic()
                    self.say()
                    continue
                data, peer = item.recvfrom(2000)
                if item is udp:
                    item.sendto(self.pmp(data, peer[0]), peer)
                elif b"M-SEARCH" in data:
                    kind = re.search(rb"(?i)\nST: *(\S+)", data)[1].decode()
                    if "InternetGatewayDevice:1" in kind:
                        item.sendto(f"HTTP/1.1 200 OK\r\nST: {kind}\r\nUSN: uuid:r::{kind}\r\nLOCATION: http://192.168.1.1:5000/d.xml\r\n\r\n".encode(), peer)


class Case:
    def __init__(self, program, kind, rules=(), udp=0, tcp=6699):
        self.router = subprocess.Popen(["unshare", "-n", sys.executable, "-I", __file__, "--router", kind], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        while os.readlink(f"/proc/{self.router.pid}/ns/net") == os.readlink("/proc/self/ns/net"):
            time.sleep(0.01)
        inside = ["nsenter", "-t", str(self.router.pid), "-n"]
        for line in ("ip link add eth0 type veth peer name lan netns %d" % self.router.pid, "ip addr add 192.168.1.2/24 dev eth0", "ip link set eth0 up"):
            subprocess.run(line.split(), check=True)
        for line in ("ip link set lo up", "ip addr add 192.168.1.1/24 dev lan", "ip link set lan up"):
            subprocess.run(inside + line.split(), check=True)
        subprocess.run("ip route add default via 192.168.1.1".split(), check=True)
        self.router.stdin.write("go\n")
        self.router.stdin.flush()
        assert self.router.stdout.readline() == "READY\n"
        for rule in rules:
            self.tell("add " + rule)
        self.app = subprocess.Popen([program, TAG, str(tcp), str(udp)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.seen = []

    def tell(self, text):
        self.router.stdin.write(text + "\n")
        self.router.stdin.flush()
        return self.router.stdout.readline().split()[1:]

    def until(self, text, limit=15):
        end = time.monotonic() + limit
        while time.monotonic() < end:
            if select.select([self.app.stdout], [], [], 0.1)[0]:
                self.seen.append(self.app.stdout.readline().strip())
                if text in self.seen[-1]:
                    return self.seen[-1]
        raise AssertionError(f"not seen: {text}\n" + "\n".join(self.seen))

    def close(self):
        self.app.communicate("quit\n", timeout=8)
        rules = self.tell("show")
        self.router.stdin.close()
        self.router.wait(5)
        return rules


def same(got, want):
    assert got == want, f"{got} instead of {want}"


def pmp(program):
    case = Case(program, "pmp", ["tcp 6699 192.168.1.9 6699"], udp=6257)
    line = case.until("active")
    assert "method=NAT-PMP tcp=6700 udp=6257 address=45.1.2.3 outside=public" in line and "reached=0" in line, line
    same(case.tell("show"), ["tcp:6699>192.168.1.9:6699", "tcp:6700>192.168.1.2:6699", "udp:6257>192.168.1.2:6257"])
    same(case.close(), ["tcp:6699>192.168.1.9:6699"])


def pcp(program):  # Leases of eight seconds, and a router that forgets everything.
    case = Case(program, "pcp short", ["tcp 6699 192.168.1.2 6699"])
    assert "method=PCP tcp=6700" in case.until("active")
    time.sleep(9)
    same(case.tell("show"), ["tcp:6699>192.168.1.2:6699", "tcp:6700>192.168.1.2:6699"])
    same(case.tell("reboot"), [])
    time.sleep(6)
    same(case.tell("show"), ["tcp:6700>192.168.1.2:6699"])
    same(case.close(), [])


def upnp(program):  # Only accepts entries without an end. A neighbour and a hand-made entry stay.
    case = Case(program, "upnp", ["tcp 6699 192.168.1.9 6699", "udp 6257 192.168.1.2 6257"], udp=6257)
    line = case.until("active")
    assert "method=UPnP tcp=6700 udp=6257 address=45.1.2.3" in line and "will not remove" in line, line
    same(case.close(), ["tcp:6699>192.168.1.9:6699", "udp:6257>192.168.1.2:6257"])


def silent(program):
    case = Case(program, "silent")
    case.until("unavailable")
    same(case.close(), [])


def main():
    if sys.argv[1] == "--router":
        sys.stdin.readline()
        Router(sys.argv[2]).run()
    elif sys.argv[1] == "--inside":
        signal.alarm(45)
        globals()[sys.argv[3]](sys.argv[2])
        print("PASS port mapping:", sys.argv[3])
    else:
        try:
            allowed = subprocess.run(["unshare", "-Urn", "ip", "link", "add", "veth1", "type", "veth", "peer", "name", "veth2"], capture_output=True).returncode == 0
        except FileNotFoundError:
            allowed = False
        if not allowed:
            print("SKIP: no private network namespace here")
            return 77
        runs = [subprocess.Popen(["unshare", "-Urn", "--kill-child", "-pf", "--mount-proc", sys.executable, "-I", __file__, "--inside", os.path.abspath(sys.argv[1]), name])
                for name in ("pmp", "pcp", "upnp", "silent")]
        return max(run.wait() != 0 for run in runs)


if __name__ == "__main__":
    sys.exit(main())
