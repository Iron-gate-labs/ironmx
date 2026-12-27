#!/usr/bin/env python3
"""Run WPN file-transfer trials in the isolated loopback lab."""
import argparse
from contextlib import contextmanager
from hashlib import sha256
from pathlib import Path
import runpy
import signal
import subprocess
import tempfile
import time

Console = runpy.run_path(str(Path(__file__).with_name("winmx-native-interop.py")))["Console"]


@contextmanager
def console(*command):
    item = Console(command)
    try:
        yield item
    finally:
        if item.process.poll() is None:
            item.process.terminate()
        item.process.wait(timeout=5)
        item.process.stdin.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ironmx")
    parser.add_argument("python2")
    parser.add_argument("winpy")
    args = parser.parse_args()
    peer = Path(__file__).with_name("wpn-transfer-winpy.py")
    with tempfile.TemporaryDirectory(prefix="wpn-transfer-", dir=Path.cwd()) as directory:
        root = Path(directory)
        share = root / "shared"
        share.mkdir()
        content = bytes(i % 251 for i in range(8160))
        file = share / "sample.dat"
        file.write_bytes(content)
        wrong = root / "wrong.dat"
        wrong.write_bytes(bytes([255]) + content[1:])
        wire_name = "shared\\sample.dat"
        digest = sha256(content).hexdigest()

        def command(profile, *parts):
            return [args.ironmx, "wpn-transfer", "--allow-unencrypted", str(root / profile), *map(str, parts)]

        def call(profile, *parts, ok=True):
            result = subprocess.run(command(profile, *parts), text=True, capture_output=True, timeout=35)
            if (result.returncode == 0) != ok:
                raise RuntimeError(result.stdout + result.stderr)
            return result.stdout

        def uploader(port, file=file, drop=0):
            return console(args.python2, str(peer), args.winpy, "serve", str(port),
                           "IronMX123", wire_name, str(file), "--drop-after", str(drop))

        def queue(profile, port, filename, hash=digest):
            call(profile, "queue", port, "IronMX123", "Peer123", wire_name, len(content),
                 "-", hash, root / filename)

        def equal(filename):
            if (root / filename).read_bytes() != content:
                raise RuntimeError(f"Wrong bytes in {filename}")

        subprocess.run([args.ironmx, "--state-dir", str(root / "library"), "add-share", str(share)],
                       check=True, timeout=5)

        queue("priority", 16811, "first.dat")
        queue("priority", 16811, "second.dat")
        call("priority", "move", 2, "earlier")
        assert call("priority", "queue-order").splitlines()[0].startswith("2 ")

        with uploader(16811, drop=1) as external:
            external.expect("listening")
            queue("resume", 16811, "resumed.dat")
            call("resume", "run", 1, 1, 0, ok=False)
            external.expect("served 1 blocks")
            assert "range 0 2040" in call("resume", "sources", 1)
        with uploader(16811, file=wrong) as external:
            external.expect("listening")
            assert "saved overlap" in call("resume", "run", 1, 1, 0, ok=False)
            assert not (root / "resumed.dat").exists()
        # The mismatch quarantines this source. Replace it with a verified candidate.
        with uploader(16812) as replacement:
            replacement.expect("listening")
            call("resume", "add-source", 16812, "IronMX123", "NewPeer123", wire_name,
                 len(content), "-", digest, 1)
            call("resume", "run", 1, 1, 0)
            equal("resumed.dat")

        with uploader(16813) as first, uploader(16814) as second:
            first.expect("listening")
            second.expect("listening")
            queue("group", 16813, "group.dat")
            call("group", "add-source", 16814, "IronMX123", "OtherPeer123", wire_name,
                 len(content), "-", digest, 1)
            started = time.monotonic()
            call("group", "run", 1, 2, 8)
            assert time.monotonic() - started > 0.9, "Incoming cap did not cover both sources"
            first.expect("served 2 blocks")
            second.expect("served 2 blocks")
            assert "range 0 8160" in call("group", "sources", 1)
            equal("group.dat")

        legacy_hash = subprocess.check_output([args.python2, str(peer), args.winpy, "hash", "0", "-",
                                               "-", str(file)], text=True).strip()
        with uploader(16819) as first, uploader(16820) as second:
            first.expect("listening")
            second.expect("listening")
            call("compat", "queue", 16819, "IronMX123", "FirstPeer", wire_name, len(content),
                 legacy_hash, "legacy", root / "legacy.dat")
            call("compat", "add-source", 16820, "IronMX123", "OtherPeer", wire_name, len(content),
                 "11" + legacy_hash[2:], "legacy", 1, ok=False)
            call("compat", "add-source", 16820, "IronMX123", "OtherPeer", wire_name, len(content),
                 legacy_hash, "legacy", 1)
            assert "legacy hash matched" in call("compat", "run", 1, 2, 0)
            equal("legacy.dat")

        with console(*command("library", "serve", 16815, "WinPy123", wire_name, 0)) as host:
            host.expect("listening 16815")
            subprocess.run([args.python2, str(peer), args.winpy, "receive", "16815",
                            "WinPy123", wire_name, str(file)], check=True, timeout=20)
            assert host.process.wait(timeout=5) == 0

        queue("push", 16816, "push.dat")
        with console(*command("push", "receive-push", 1, 16816, 0)) as receiver:
            receiver.expect("listening 16816")
            started = time.monotonic()
            call("library", "push", 16816, "Peer123", wire_name, 8)
            assert time.monotonic() - started > 0.9, "Outgoing cap was not applied"
            receiver.expect("Download complete")
            assert receiver.process.wait(timeout=5) == 0
        equal("push.dat")

        with uploader(16818) as external:
            external.expect("listening")
            queue("cancel", 16818, "cancelled.dat")
            with console(*command("cancel", "run", 1, 1, 1)) as transfer:
                transfer.expect("Waiting for the other user")
                deadline = time.monotonic() + 6
                while "range 0 2040" not in call("cancel", "sources", 1):
                    if time.monotonic() > deadline:
                        raise RuntimeError("No partial range was saved before cancellation")
                    time.sleep(0.08)
                transfer.process.send_signal(signal.SIGINT)
                transfer.expect("Transfer cancelled")
                assert transfer.process.wait(timeout=5) == 1
            assert "range 0 2040" in call("cancel", "sources", 1)
            assert not (root / "cancelled.dat").exists()

        with uploader(16817, file=wrong) as external:
            external.expect("listening")
            queue("sha", 16817, "reject.dat")
            assert "failed SHA-256" in call("sha", "run", 1, 1, 0, ok=False)
            assert not (root / "reject.dat").exists()
            assert "range " not in call("sha", "sources", 1)
        with uploader(16817) as external:
            external.expect("listening")
            call("sha", "retry-source", 1, 1)
            call("sha", "run", 1, 1, 0)
            equal("reject.dat")
    print("PASS WinPy data peers: interrupted recovery, cancellation, overlap mismatch, two-source group and IronMX upload")
    print("PASS IronMX loopback push, queue priority, opt-in legacy grouping and strict mismatch protection")


if __name__ == "__main__":
    main()
