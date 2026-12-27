#!/usr/bin/env python3
"""Drive the IronMX headless client and WinPy-powered fixture inside winmx-lab.sh."""
import argparse
from pathlib import Path
import runpy
import subprocess
import tempfile

console = runpy.run_path(str(Path(__file__).with_name("winmx-native-interop.py")))["console"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ironmx")
    parser.add_argument("python2")
    parser.add_argument("winpy")
    parser.add_argument("--transfers", action="store_true")
    parser.add_argument("--sprint010", action="store_true")
    parser.add_argument("--alpha", action="store_true")
    parser.add_argument("--cache", action="store_true")
    args = parser.parse_args()
    peer_path = Path(__file__).with_name("wpn-secondary-peer.py")
    port = "16777"
    command = [args.ironmx, "wpn-secondary", "--allow-unencrypted", "127.0.0.1", port, "IronMX123", "8"]
    # The client must reject missing consent and nonlocal destinations before dialing.
    for bad in (command[:2] + command[3:], command[:3] + ["192.0.2.1"] + command[4:]):
        result = subprocess.run(bad, timeout=3, capture_output=True)
        if result.returncode != 2:
            raise RuntimeError("Unsafe WPN console endpoint or consent was accepted")

    test = tempfile.TemporaryDirectory(dir=Path.cwd())
    profile = Path(test.name) / "profile"
    fixture_options = ["--transfers"] if args.transfers else []
    if args.cache:
        command[3:5] = ["--cache", "127.0.0.1:16778,127.0.0.1:16779"]
        fixture_options.extend(["--cache-port", "16779"])
        result = subprocess.run(command[:4] + ["192.0.2.1:16779"] + command[5:],
                                timeout=3, capture_output=True)
        if result.returncode != 2:
            raise RuntimeError("Non-loopback cache was accepted")
    if args.alpha:
        fixture_options.append("--alpha")
    if args.sprint010:
        folder = Path(test.name) / "shared"
        folder.mkdir()
        file = folder / "sample.dat"
        file.write_bytes(bytes(i % 251 for i in range(8192)))
        subprocess.run([args.ironmx, "--state-dir", str(profile), "add-share", str(folder)], check=True)
        (folder / "excluded.mp3").write_bytes(b"Not published")
        (folder / "subfolder").mkdir()
        (folder / "subfolder" / "excluded.dat").write_bytes(b"Not published")
        subprocess.run([args.ironmx, "--state-dir", str(profile), "share-filter", str(folder), "dat", "flat"],
                       check=True)
        fixture_options.extend(["--publish-file", str(file)])
        command.append("16840")
    with console(args.python2, str(peer_path), args.winpy, port, *fixture_options) as peer:
        peer.expect("fixture listening")
        with console(*command) as client:
            client.expect("IronMX123_00041")
            client.send("search 1 sample")
            client.expect("hit 1 0100007F413B Peer123_00042 [42 bytes]")
            client.expect("Discarded malformed WPN frame")
            client.send("browse 0100007F413B Peer123_00042")
            row = client.expect("browse 0100007F413B Peer123_00042")
            if "42 B 128 kbps" not in row or "44100 Hz" not in row:
                raise RuntimeError("Missing browse size or audio metadata")
            client.expect("browse complete")
            client.send("stop-browse 0100007F413B Peer123_00042")
            client.send("stop 1")
            client.send("rooms")
            client.expect("room FixtureRoom_0100007F413B [2/8] Loopback fixture | local 127.0.0.1:16699")
            outside = client.expect("room ExternalRoom_010200C0413B")
            if " | local " in outside:
                raise RuntimeError("Nonlocal room was marked joinable")
            client.send("stats")
            client.expect("342 bytes/8 frames")
            if args.transfers:
                target = "0100007F413B Peer123_00042 example\\sample.txt"
                client.send("enter-queue " + target)
                client.expect("Peer queue position 3")
                client.expect("Loopback data endpoint 127.0.0.1:16801 as IronMX123_00041")
                client.send("force-push " + target)
                client.expect("Upload requested; local authorization required")
                client.send("confirm-upload " + target)
                client.expect("Loopback data endpoint 127.0.0.1:16802 as IronMX123_00041")
            if args.sprint010:
                client.send("hash-search 12 DE3C46AF8798F4839684E6E91382A11DCA8D8100")
                client.send("stop 12")
                client.send("publish " + str(profile))
                client.expect("1 WPN share records sent, 0 withdrawn")
                client.send("unpublish")
                client.expect("0 WPN share records sent, 1 withdrawn")
                client.send("whois 0100007F413B Peer123_00042")
                client.expect("whois Peer123_00042 | Line 8, online 17 s, 2 files")
            if args.alpha:
                client.send("pm 0100007F413B Peer123_00042 Hello alpha")
                client.expect("primary receipt 0100007F413B Peer123_00042 | SENT")
                client.expect("pm 0100007F413B Peer123_00042 | Reply from fixture")
                client.send("upload-position 0100007F413B Peer123_00042 3 example\\sample.txt")
                client.send("upload-busy 0100007F413B Peer123_00042 2 example\\sample.txt")
                client.expect("Primary reported upload failure")
                assert sum("Reply from fixture" in line for line in client.past) == 1
            client.send("disconnect")
            client.expect("state offline Disconnected")
            client.send("reconnect")
            client.expect("IronMX123_00041")
        peer.expect("PASS loopback fixture using WinPy cipher")
    print("PASS native secondary fixture login, search, browse, rooms, disconnect and reconnect")
    if args.cache:
        print("PASS WinPy-powered cache fixture bootstrap with cache and candidate fallback")
    if args.alpha:
        with console(args.python2, str(peer_path), args.winpy, port, "--retry-test") as peer:
            peer.expect("fixture listening")
            with console(args.ironmx, "wpn-secondary", "--allow-unencrypted", "127.0.0.1",
                         port, "IronMX123", "8", "0", "2") as client:
                client.expect("retry in 1 s")
                client.expect("IronMX123_00041")
                client.send("disconnect")
                client.expect("state offline Disconnected")
            peer.expect("PASS loopback fixture using WinPy cipher")
        print("PASS fixture private messages, deduplicated acknowledgements, upload queue control and bounded reconnect")
    test.cleanup()
    if args.sprint010:
        print("PASS fixture native hash search, WinPy-matched publication, withdrawal and Whois")
    if args.transfers:
        print("PASS fixture WPN request, remote queue, force-push, upload confirmation and data endpoints")


if __name__ == "__main__":
    main()
